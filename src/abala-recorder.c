/* Abala Recorder - native GTK3 / Cairo screen recorder.
 *
 * Real controls only.  Captures through Denial's screen-record.real (on Denial)
 * or abala-capture (on Linux PCs: Wayland PipeWire portal, X11 x11grab, or lavfi)
 * into the optimized ffmpeg wrapper, which implements the exact video/audio
 * codec, container, bitrate, framerate, source and gain choices.
 * Build from a checkout with: ./install.sh   (or: make && make install)
 *
 * Build:
 *   gcc -O2 -Wall -Wextra -o ~/.local/bin/abala-recorder \
 *       ~/.local/src/abala-recorder.c \
 *       $(pkg-config --cflags --libs gtk+-3.0 cairo pangocairo) -lm
 * Self-tests:
 *   ~/.local/bin/abala-recorder --test       (real captures, every option)
 *   ~/.local/bin/abala-recorder --gui-test   (all widgets + full capture cycle)
 */
#define _GNU_SOURCE
#include <cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <glib-unix.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef ABLA_DEFAULT_LIB_DIR
#define ABLA_DEFAULT_LIB_DIR "/usr/local/lib/abala-recorder"
#endif

static gboolean is_denial_platform(void) {
    static int cached = -1;
    if (cached >= 0) return cached == 1;
    const char *fpc = g_getenv("ABLA_FORCE_PC");
    if (fpc && strcmp(fpc, "1") == 0) { cached = 0; return FALSE; }
    const char *fden = g_getenv("ABLA_FORCE_DENIAL");
    if (fden && strcmp(fden, "1") == 0) { cached = 1; return TRUE; }
    cached = (access("/usr/bin/screen-record.real", X_OK) == 0 ||
              access("/usr/bin/deniald", X_OK) == 0) ? 1 : 0;
    return cached == 1;
}

static const char *home_sub(const char *rel) {
    static char bufs[16][1024];
    static unsigned int idx = 0;
    char *b = bufs[idx++ % 16];
    g_snprintf(b, sizeof(bufs[0]), "%s/%s", g_get_home_dir(), rel);
    return b;
}

static const char *log_path(void) {
    g_mkdir_with_parents(home_sub(".local/state"), 0755);
    return home_sub(".local/state/abala-recorder.log");
}
static const char *asset_dir(void) { return home_sub(".local/share/abala-recorder"); }
static const char *accent_state_path(void) { return home_sub(".local/state/denial/accent-color-v1"); }
static const char *wallpaper_state_path(void) { return home_sub(".local/state/denial/wallpaper"); }
static const char *denial_settings_path(void) { return home_sub(".config/denial/settings.json"); }

static char *find_tool(const char *abs_path, const char *name, const char **slot) {
    if (*slot) return (char *)*slot;
    if (access(abs_path, X_OK) == 0) {
        *slot = abs_path;
    } else {
        char *p = g_find_program_in_path(name);
        *slot = p ? g_strdup(p) : abs_path;
        g_free(p);
    }
    return (char *)*slot;
}
static const char *ffmpeg_bin(void)  { static const char *s = NULL; return find_tool("/usr/bin/ffmpeg", "ffmpeg", &s); }
static const char *ffprobe_bin(void) { static const char *s = NULL; return find_tool("/usr/bin/ffprobe", "ffprobe", &s); }
static char *pactl_bin(void)   { static const char *s = NULL; return find_tool("/usr/bin/pactl", "pactl", &s); }
static char *amixer_bin(void)  { static const char *s = NULL; return find_tool("/usr/bin/amixer", "amixer", &s); }

static const char *lib_dir(void) {
    static char buf[1024];
    static gboolean init = FALSE;
    if (init) return buf;
    const char *env = g_getenv("ABLA_LIB_DIR");
    if (env && *env) {
        g_strlcpy(buf, env, sizeof(buf));
    } else {
        char *d = g_build_filename(g_get_home_dir(), ".local", "lib", "abala-recorder", NULL);
        char *lf = g_build_filename(d, "ffmpeg", NULL);
        if (g_file_test(lf, G_FILE_TEST_EXISTS)) g_strlcpy(buf, d, sizeof(buf));
        else g_strlcpy(buf, ABLA_DEFAULT_LIB_DIR, sizeof(buf));
        g_free(lf); g_free(d);
    }
    init = TRUE;
    return buf;
}

static const char *capture_bin(void) {
    static char buf[1200];
    static gboolean init = FALSE;
    if (init) return buf;
    const char *env = g_getenv("ABLA_CAPTURE");
    if (env && *env) g_strlcpy(buf, env, sizeof(buf));
    else if (is_denial_platform()) g_strlcpy(buf, "/usr/bin/screen-record.real", sizeof(buf));
    else g_snprintf(buf, sizeof(buf), "%s/abala-capture", lib_dir());
    init = TRUE;
    return buf;
}

typedef struct {
    const char *name;
    int width;
    int height;
} Resolution;

static const Resolution RESOLUTIONS[] = {
    {"2160p", 972, 2160},
    {"1440p", 648, 1440},
    {"1080p", 486, 1080},
    {"720p",  324,  720},
    {"640p",  288,  640},
    {"480p",  216,  480},
    {"360p",  162,  360},
};
static const Resolution RESOLUTIONS_PC[] = {
    {"2160p", 3840, 2160},
    {"1440p", 2560, 1440},
    {"1080p", 1920, 1080},
    {"720p",  1280,  720},
    {"540p",   960,  540},
    {"480p",   854,  480},
    {"360p",   640,  360},
};
_Static_assert(sizeof(RESOLUTIONS) / sizeof(RESOLUTIONS[0]) ==
               sizeof(RESOLUTIONS_PC) / sizeof(RESOLUTIONS_PC[0]),
               "phone and PC resolution tables must have same length");
#define NRES (sizeof(RESOLUTIONS) / sizeof(RESOLUTIONS[0]))
static const int FPS_OPTIONS[] = {30, 60, 90, 120};
#define NFPS (sizeof(FPS_OPTIONS) / sizeof(FPS_OPTIONS[0]))
#define BITRATE_MIN 2
#define BITRATE_MAX 100
#define BITRATE_DEFAULT 8
#define KBPS_MIN 32
#define KBPS_MAX 512
#define KBPS_DEFAULT 160
#define MIC_BUILTIN_SRC "alsa_input.platform-sound.HiFi__Mic__source"
#define MIC_EE_SRC "easyeffects_source"

static const char *CONTAINERS[] = {"mp4", "mkv", "mov", "avi", "webm"};
#define NCONTAINER (sizeof(CONTAINERS) / sizeof(CONTAINERS[0]))
static const char *VCODECS[] = {"h264", "hevc", "vp9", "av1"};
#define NVCODEC (sizeof(VCODECS) / sizeof(VCODECS[0]))
static const char *AFORMATS[] = {"aac", "mp3", "wav", "opus", "flac"};
#define NAFORMAT (sizeof(AFORMATS) / sizeof(AFORMATS[0]))
static const char *ASOURCES[] = {"nothing", "device", "mic", "both"};
#define NASOURCE (sizeof(ASOURCES) / sizeof(ASOURCES[0]))
static const char *RATE_CTRLS[] = {"vbr", "cbr", "crf", "lossless"};
#define NRATE_CTRL (sizeof(RATE_CTRLS) / sizeof(RATE_CTRLS[0]))
static const char *PRESETS[] = {"ultrafast", "superfast", "veryfast", "faster", "fast", "medium", "slow"};
#define NPRESET (sizeof(PRESETS) / sizeof(PRESETS[0]))

static gboolean test_mode = FALSE;
static gboolean island_live_test = FALSE;

typedef struct {
    GtkWidget *window;
    GtkWidget *stack;
    GtkWidget *tab_btn[3];
    int active_tab;

    /* Tab 1 */
    GtkWidget *rec_btn, *pause_btn, *exit_btn;
    GtkWidget *status, *timer, *path_label;
    GtkWidget *audio_src, *dev_slider, *mic_slider, *dev_val, *mic_val;
    GtkWidget *dev_row, *mic_row;
    GtkWidget *mic_device, *dev_device, *duck_toggle, *mic_level, *dev_level;
    GList *mic_srcs, *dev_srcs; /* owned source/sink names for combo index >= 1 */

    /* Tab 2 */
    GtkWidget *container, *vcodec, *resolution, *fps, *encoder;
    GtkWidget *bitrate, *aformat, *akbps, *countdown;
    GtkWidget *info, *audio_info;
    GtkWidget *rate_ctrl, *crf, *gop, *preset, *threads, *bframes, *zerolatency;
    GtkWidget *custom_w, *custom_h, *sample_rate, *channels;
    GtkWidget *mic_denoise, *mic_comp, *limiter;
    GtkWidget *custom_row, *crf_val, *gop_val, *threads_val;

    /* Tab 3 */
    GtkWidget *icon_img, *title_img;

    /* Runtime: segment-based recording (each active run is one clean file) */
    GPid pid;
    GPid ffmpeg_pid;
    int log_fd;
    char *current_seg;   /* segment currently capturing or closing */
    GList *segments;     /* finalized segment paths (owned char *) */
    int seg_index;
    char *out_path;      /* final user-selected container */
    char *videos_dir;
    gboolean paused, pausing, saving, recording;
    gboolean ui_done;
    gint64 start_us, accum_us;
    guint timer_src, countdown_src, theme_src, seg_poll_src;
    int countdown_left;

    /* Theme / glass */
    int dark;
    int accent_r, accent_g, accent_b;
    GdkPixbuf *wallpaper;
    int glass_w, glass_h;
    gint64 settings_mtime, runtime_mtime, accent_mtime;
    GtkCssProvider *css_provider;
    GDBusProxy *portal;
    GSettings *gs_interface;

    /* async segment finalization / clean exit */
    GPid cap_sid;
    gint64 finish_deadline_us;
    long last_seg_size;
    int stable_checks;
    gboolean cleaned_up;

    /* temporary playback ducking (exact restore) */
    char *duck_sink;
    int duck_saved_raw;
    gboolean duck_applied;

    /* temporary mic ADC1 power switches (exact restore) */
    char mic_s1[8], mic_s2[8];
    gboolean mic_adc_acquired;

    /* ScreenSaver inhibit held while actively capturing so screen stays on */
    unsigned int ss_cookie;
    gboolean ss_inhibited;

    /* Native Dynamic Island indicator helper (active recording only) */
    GPid island_helper_pid;
    int island_state_pid;
    guint island_sig_src;
} App;

static int g_main_argc = 0;
static char **g_main_argv = NULL;
static char g_island_state[512] = {0};
static char g_island_lock[512] = {0};
static volatile sig_atomic_t g_island_parent_pid = 0;

static void wake_screen(void);
static void ss_inhibit_acquire(App *a);
static void ss_inhibit_release(App *a);
static gboolean session_recorders_only(pid_t sid, int sig);

static void on_stop(App *a);
static gboolean update_timer(gpointer data);
static void apply_visuals(App *a);
static void finish_capture_ui(App *a);
static void cleanup_on_exit(App *a);
static gboolean session_procs(pid_t sid, int sig);
static gboolean session_active(App *a);
static void save_settings(App *a);
static void poll_levels(App *a);
static void island_sync(App *a);
static void island_hide(App *a);
static void island_helper_stop(App *a);

static const char *profile_path(void) {
    const char *rdir = g_getenv("XDG_RUNTIME_DIR");
    if (!rdir || !*rdir) rdir = "/run/user/1000";
    static char buf[512];
    g_snprintf(buf, sizeof(buf), "%s/abala-recorder-profile", rdir);
    return buf;
}

static const char *runtime_settings_path(void) {
    const char *rdir = g_getenv("XDG_RUNTIME_DIR");
    if (!rdir || !*rdir) rdir = "/run/user/1000";
    static char buf[512];
    g_snprintf(buf, sizeof(buf), "%s/denial/settings.json", rdir);
    return buf;
}

static const char *restore_path(void) {
    const char *rdir = g_getenv("XDG_RUNTIME_DIR");
    if (!rdir || !*rdir) rdir = "/run/user/1000";
    static char buf[512];
    g_snprintf(buf, sizeof(buf), "%s/abala-audio-restore", rdir);
    return buf;
}

static gint64 now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (gint64)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static char *videos_dir(void) {
    const char *base = g_get_user_special_dir(G_USER_DIRECTORY_VIDEOS);
    if (!base) base = home_sub("Videos");
    char *dir = g_build_filename(base, "Screen recordings", NULL);
    g_mkdir_with_parents(dir, 0755);
    return dir;
}

static void set_status(App *a, const char *text) {
    gtk_label_set_text(GTK_LABEL(a->status), text);
}

static int combo_index(GtkWidget *w) {
    int i = gtk_combo_box_get_active(GTK_COMBO_BOX(w));
    return i < 0 ? 0 : i;
}

/* ---------- theme and wallpaper accent ---------- */

static char *read_file(const char *path, gsize *len) {
    char *s = NULL;
    if (g_file_get_contents(path, &s, len, NULL)) return s;
    return NULL;
}

static int json_int_after(const char *json, const char *key) {
    const char *p = strstr(json, key);
    if (!p) return -1;
    p = strchr(p, ':');
    if (!p) return -1;
    while (*p == ' ' || *p == '\t') p++;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    return end > p ? (int)v : -1;
}

static gboolean json_str_after(const char *json, const char *key, char *out, size_t cap) {
    if (!json || !key || !out || !cap) return FALSE;
    const char *p = strstr(json, key);
    if (!p) return FALSE;
    p = strchr(p, ':');
    if (!p) return FALSE;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '"') return FALSE;
    p++;
    const char *end = strchr(p, '"');
    if (!end) return FALSE;
    size_t n = (size_t)(end - p);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    return TRUE;
}

static gint64 file_mtime_ns(const char *path) {
    struct stat st;
    if (!path || stat(path, &st) != 0) return 0;
    return (gint64)st.st_mtim.tv_sec * 1000000000LL + (gint64)st.st_mtim.tv_nsec;
}

static void on_portal_signal(GDBusProxy *proxy, gchar *sender, gchar *signal, GVariant *params, gpointer data);
static GVariant *unwrap_variant(GVariant *v) {
    GVariant *cur = g_variant_ref(v);
    while (g_variant_is_of_type(cur, G_VARIANT_TYPE_VARIANT)) {
        GVariant *inner = g_variant_get_variant(cur);
        g_variant_unref(cur);
        cur = inner;
    }
    return cur;
}

static void portal_ensure(App *a) {
    if (a->portal) return;
    a->portal = g_dbus_proxy_new_for_bus_sync(G_BUS_TYPE_SESSION, G_DBUS_PROXY_FLAGS_NONE,
        NULL, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.Settings", NULL, NULL);
    if (a->portal) {
        g_signal_connect(a->portal, "g-signal", G_CALLBACK(on_portal_signal), a);
    }
}

static gboolean portal_read(App *a, const char *key, GVariant **out) {
    *out = NULL;
    portal_ensure(a);
    if (!a->portal) return FALSE;
    GVariant *res = g_dbus_proxy_call_sync(a->portal, "Read",
        g_variant_new("(ss)", "org.freedesktop.appearance", key),
        G_DBUS_CALL_FLAGS_NONE, 1500, NULL, NULL);
    if (!res || !g_variant_is_of_type(res, G_VARIANT_TYPE("(v)"))) {
        if (res) g_variant_unref(res);
        return FALSE;
    }
    GVariant *child = g_variant_get_child_value(res, 0);
    g_variant_unref(res);
    *out = unwrap_variant(child);
    g_variant_unref(child);
    return *out != NULL;
}

static gboolean portal_color_scheme(App *a, guint32 *scheme) {
    GVariant *v = NULL;
    if (!portal_read(a, "color-scheme", &v)) return FALSE;
    gboolean ok = FALSE;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) {
        *scheme = g_variant_get_uint32(v);
        ok = TRUE;
    }
    g_variant_unref(v);
    return ok;
}

static gboolean portal_accent_rgb(App *a, int *r, int *g, int *b) {
    GVariant *v = NULL;
    if (!portal_read(a, "accent-color", &v)) return FALSE;
    gboolean ok = FALSE;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE("(ddd)"))) {
        double rd, gd, bd;
        g_variant_get(v, "(ddd)", &rd, &gd, &bd);
        if (isfinite(rd) && isfinite(gd) && isfinite(bd) &&
            rd >= 0.0 && rd <= 1.0 && gd >= 0.0 && gd <= 1.0 && bd >= 0.0 && bd <= 1.0) {
            *r = (int)lrint(rd * 255.0);
            *g = (int)lrint(gd * 255.0);
            *b = (int)lrint(bd * 255.0);
            ok = TRUE;
        }
    }
    g_variant_unref(v);
    return ok;
}

static void read_accent(App *a) {
    int pr, pg, pb;
    if (portal_accent_rgb(a, &pr, &pg, &pb)) {
        a->accent_r = pr; a->accent_g = pg; a->accent_b = pb;
        a->accent_mtime = file_mtime_ns(accent_state_path());
        return;
    }
    /* Denial stores the wallpaper-extracted accent as DENACNT + 2 version
       bytes + 3 RGB bytes. */
    gsize len = 0;
    char *raw = read_file(accent_state_path(), &len);
    if (raw && len >= 12 && memcmp(raw, "DENACNT", 7) == 0) {
        a->accent_r = (unsigned char)raw[9];
        a->accent_g = (unsigned char)raw[10];
        a->accent_b = (unsigned char)raw[11];
        g_free(raw);
        a->accent_mtime = file_mtime_ns(accent_state_path());
        return;
    }
    g_free(raw);

    char *cfg = read_file(runtime_settings_path(), NULL);
    if (!cfg) cfg = read_file(denial_settings_path(), NULL);
    if (cfg) {
        int argb = json_int_after(cfg, "customAccentColor");
        g_free(cfg);
        if (argb > 0) {
            a->accent_r = (argb >> 16) & 255;
            a->accent_g = (argb >> 8) & 255;
            a->accent_b = argb & 255;
            a->accent_mtime = file_mtime_ns(accent_state_path());
            return;
        }
    }

    char *wp = read_file(wallpaper_state_path(), NULL);
    if (wp) {
        const char *p = strstr(wp, "\"all\"");
        const char *q = p ? strchr(p, ':') : NULL;
        if (q) {
            char path[1024] = {0};
            if (sscanf(q + 1, " \"file:%1023[^\"]", path) == 1 ||
                sscanf(q + 1, " \"%1023[^\"]", path) == 1) {
                GdkPixbuf *px = gdk_pixbuf_new_from_file_at_size(path, 32, 32, NULL);
                if (px) {
                    int w = gdk_pixbuf_get_width(px), h = gdk_pixbuf_get_height(px);
                    int stride = gdk_pixbuf_get_rowstride(px), ch = gdk_pixbuf_get_n_channels(px);
                    const guchar *d = gdk_pixbuf_get_pixels(px);
                    long r = 0, g = 0, b = 0, cnt = 0;
                    for (int y = 0; y < h; y++)
                        for (int x = 0; x < w; x++) {
                            const guchar *q2 = d + y * stride + x * ch;
                            r += q2[0]; g += q2[1]; b += q2[2]; cnt++;
                        }
                    if (cnt) {
                        a->accent_r = (int)(r / cnt);
                        a->accent_g = (int)(g / cnt);
                        a->accent_b = (int)(b / cnt);
                    }
                    g_object_unref(px);
                }
            }
        }
        g_free(wp);
    }
    if (!a->accent_r && !a->accent_g && !a->accent_b) {
        a->accent_r = 156; a->accent_g = 166; a->accent_b = 63;
    }
    a->accent_mtime = file_mtime_ns(accent_state_path());
}

static int pref_to_dark(const char *pref, int *dark) {
    if (!pref) return 0;
    if (strcmp(pref, "preferDark") == 0 || strcmp(pref, "prefer-dark") == 0 ||
        strcmp(pref, "dark") == 0) {
        *dark = 1; return 1;
    }
    if (strcmp(pref, "preferLight") == 0 || strcmp(pref, "prefer-light") == 0 ||
        strcmp(pref, "light") == 0) {
        *dark = 0; return 1;
    }
    return 0;
}

static void read_theme(App *a) {
    int dark = 0, have = 0;
    char pref[64] = {0};

    /* 1. Freedesktop Settings portal (live Denial color-scheme via deniald).
          1 = prefer-dark, 2 = prefer-light, 0 = no-preference. */
    guint32 pscheme = 0;
    if (portal_color_scheme(a, &pscheme)) {
        if (pscheme == 1) { dark = 1; have = 1; }
        else if (pscheme == 2) { dark = 0; have = 1; }
    }

    /* 2. Explicit Denial preference in config files (user config beats defaults). */
    if (!have) {
        const char *paths[] = {denial_settings_path(), runtime_settings_path(), NULL};
        for (int i = 0; paths[i] && !have; i++) {
            char *cfg = read_file(paths[i], NULL);
            if (cfg) {
                if (json_str_after(cfg, "colorSchemePreference", pref, sizeof(pref)))
                    have = pref_to_dark(pref, &dark);
                g_free(cfg);
            }
        }
    }

    /* 3. Standard freedesktop / GNOME interface settings and GTK theme name. */
    if (a->gs_interface) {
        GSettingsSchema *gss = NULL;
        g_object_get(a->gs_interface, "settings-schema", &gss, NULL);
        char *scheme = gss && g_settings_schema_has_key(gss, "color-scheme") ?
            g_settings_get_string(a->gs_interface, "color-scheme") : NULL;
        char *gtk_theme = gss && g_settings_schema_has_key(gss, "gtk-theme") ?
            g_settings_get_string(a->gs_interface, "gtk-theme") : NULL;
        if (!have && scheme) have = pref_to_dark(scheme, &dark);
        if (!have && gtk_theme && *gtk_theme) {
            char *low = g_ascii_strdown(gtk_theme, -1);
            dark = strstr(low, "dark") != NULL;
            have = 1;
            g_free(low);
        }
        g_free(scheme);
        g_free(gtk_theme);
        if (gss) g_settings_schema_unref(gss);
    }

    /* 4. Denial glass appearance, else light (never blind dark). */
    if (!have) {
        char *rt = read_file(runtime_settings_path(), NULL);
        if (rt) {
            char ga[32] = {0};
            const char *gpos = strstr(rt, "\"glass\"");
            if (gpos && json_str_after(gpos, "appearance", ga, sizeof(ga)))
                have = pref_to_dark(ga, &dark);
            g_free(rt);
        }
    }
    a->dark = have ? dark : 0;
    a->settings_mtime = file_mtime_ns(denial_settings_path());
    a->runtime_mtime = file_mtime_ns(runtime_settings_path());
    a->accent_mtime = file_mtime_ns(accent_state_path());
}

static void apply_css(App *a) {
    const char *fg = a->dark ? "#f5f8fc" : "#10141c";
    const char *muted = a->dark ? "#cfd7e3" : "#2a3240";
    const char *hint = a->dark ? "#b6c1d1" : "#3d4757";
    const char *glass = a->dark ? "rgba(14,20,30,0.66)" : "rgba(252,253,255,0.70)";
    const char *card = a->dark ? "rgba(255,255,255,0.06)" : "rgba(16,20,28,0.05)";
    const char *border = a->dark ? "rgba(255,255,255,0.14)" : "rgba(16,20,28,0.14)";
    const char *btn = a->dark ? "rgba(255,255,255,0.10)" : "rgba(16,20,28,0.07)";
    const char *btnhover = a->dark ? "rgba(255,255,255,0.18)" : "rgba(16,20,28,0.13)";
    const char *combo_bg = a->dark ? "rgba(255,255,255,0.10)" : "rgba(16,20,28,0.07)";
    const char *insensitive = a->dark ? "#7c8696" : "#7d8592";
    const char *menu_bg = a->dark ? "#171e2b" : "#f9fbfe";
    const char *danger_bg = a->dark ? "rgba(196,58,58,0.34)" : "rgba(196,58,58,0.16)";
    const char *danger_border = a->dark ? "rgba(224,90,90,0.55)" : "rgba(180,50,50,0.45)";
    const char *accent_bg = a->dark ? "rgba(%d,%d,%d,0.30)" : "rgba(%d,%d,%d,0.24)";

    char *acc_bg = g_strdup_printf(accent_bg, a->accent_r, a->accent_g, a->accent_b);
    char *css = g_strdup_printf(
        "window { background-color: transparent; background-image: none; color: %s; }\n"
        ".glass { background-color: %s;\n"
        "  border: 1px solid rgba(%d,%d,%d,0.60);\n"
        "  border-radius: 20px; padding: 10px;\n"
        "  box-shadow: 0 6px 20px rgba(0,0,0,0.20); }\n"
        ".card { background-color: %s; border: 1px solid %s;\n"
        "  border-radius: 12px; padding: 8px; }\n"
        ".title { font-size: 20px; font-weight: bold; color: %s; }\n"
        ".muted { font-size: 13px; color: %s; }\n"
        ".hint { font-size: 12px; color: %s; }\n"
        ".big { font-size: 16px; font-weight: bold; }\n"
        ".credit { font-size: 13px; color: %s; }\n"
        "label.credit { color: %s; }\n"
        ".credit-bold { font-size: 16px; font-weight: bold; color: %s; }\n"
        "label.credit-bold { color: %s; }\n"
        "label { color: %s; }\n"
        ".muted, label.muted { color: %s; }\n"
        ".hint, label.hint { color: %s; }\n"
        ".title, label.title { color: %s; }\n"
        "button { min-height: 38px; font-size: 14px; border-radius: 10px;\n"
        "  background-color: %s; background-image: none; color: %s;\n"
        "  border: 1px solid %s; box-shadow: none; }\n"
        "button label { color: %s; }\n"
        "button:hover { background-color: %s; color: %s; }\n"
        "button:hover label { color: %s; }\n"
        "button:disabled { color: %s; background-color: %s; }\n"
        "button:disabled label { color: %s; }\n"
        "button.accent { background-color: %s; border: 1px solid rgba(%d,%d,%d,0.65); color: %s; }\n"
        "button.accent label { color: %s; }\n"
        "button.danger { background-color: %s; border: 1px solid %s; color: %s; }\n"
        "button.danger label { color: %s; }\n"
        ".tab { min-height: 44px; border-radius: 11px; font-size: 15px; font-weight: bold; }\n"
        ".tab:checked { background-color: %s; border: 1px solid rgba(%d,%d,%d,0.68); color: %s; font-weight: bold; }\n"
        ".tab:checked label { color: %s; }\n"
        "combobox, combobox button, combobox entry, combobox label {\n"
        "  color: %s; background-color: %s; background-image: none; border-radius: 10px; }\n"
        "combobox button label, combobox entry { color: %s; }\n"
        "combobox arrow { color: %s; }\n"
        "spinbutton, spinbutton entry, spinbutton button, entry {\n"
        "  background-color: %s; background-image: none; color: %s;\n"
        "  border: 1px solid %s; border-radius: 8px; box-shadow: none;\n"
        "  font-size: 14px; min-height: 28px; }\n"
        "spinbutton entry, entry { color: %s; background-color: %s; }\n"
        "spinbutton button { color: %s; background-color: %s; min-width: 26px; min-height: 14px; border-radius: 6px; }\n"
        "menu, .menu { background-color: %s; background-image: none; border: 1px solid %s; color: %s; }\n"
        "menuitem { color: %s; min-height: 28px; }\n"
        "menuitem label { color: %s; }\n"
        "menuitem:hover { background-color: rgba(%d,%d,%d,0.32); color: %s; }\n"
        "menuitem:hover label { color: %s; }\n"
        "scrolledwindow, viewport, stack { background-color: transparent; background-image: none; }\n"
        "scale, scale label, scale value { color: %s; }\n"
        "checkbutton, checkbutton label { color: %s; }\n"
        "tooltip, tooltip label { background-color: %s; color: %s; }\n",
        fg, glass, a->accent_r, a->accent_g, a->accent_b,
        card, border,
        fg, muted, hint,
        fg, fg, fg, fg,
        fg, muted, hint, fg,
        btn, fg, border,
        fg,
        btnhover, fg, fg,
        insensitive, btn, insensitive,
        acc_bg, a->accent_r, a->accent_g, a->accent_b, fg, fg,
        danger_bg, danger_border, fg, fg,
        acc_bg, a->accent_r, a->accent_g, a->accent_b, fg, fg,
        fg, combo_bg, fg, fg,
        combo_bg, fg, border, fg, combo_bg, fg, combo_bg,
        menu_bg, border, fg, fg, fg,
        a->accent_r, a->accent_g, a->accent_b, fg, fg,
        fg, fg,
        menu_bg, fg);

    g_free(acc_bg);
    char *lvl_css = g_strdup_printf(
        "levelbar trough { min-height: 8px; background-color: rgba(128,136,150,0.28); border-radius: 4px; border: none; }\n"
        "levelbar block.filled { background-color: rgba(%d,%d,%d,0.95); min-height: 8px; border-radius: 4px; border: none; }\n",
        a->accent_r, a->accent_g, a->accent_b);
    char *both_css = g_strconcat(css, lvl_css, NULL);
    g_free(css);
    g_free(lvl_css);
    css = both_css;
    if (!a->css_provider) {
        a->css_provider = gtk_css_provider_new();
        GdkScreen *screen = gdk_screen_get_default();
        if (screen) {
            gtk_style_context_add_provider_for_screen(
                screen, GTK_STYLE_PROVIDER(a->css_provider),
                GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 10);
        }
    }
    GError *err = NULL;
    if (!gtk_css_provider_load_from_data(a->css_provider, css, -1, &err)) {
        fprintf(stderr, "CSS error: %s\n", err ? err->message : "?");
        g_clear_error(&err);
    }
    g_free(css);
}

/* Load and pre-blur the active wallpaper for a genuine frosted-glass backdrop. */
static void prepare_glass_backdrop(App *a) {
    if (a->wallpaper) { g_object_unref(a->wallpaper); a->wallpaper = NULL; }
    char *wp = read_file(wallpaper_state_path(), NULL);
    if (!wp) return;
    const char *p = strstr(wp, "\"all\"");
    const char *q = p ? strchr(p, ':') : NULL;
    char path[1024] = {0};
    if (q) sscanf(q + 1, " \"file:%1023[^\"]", path);
    g_free(wp);
    if (!*path) return;
    GdkPixbuf *src = gdk_pixbuf_new_from_file_at_size(path, 160, 320, NULL);
    if (!src) return;
    GdkPixbuf *small = gdk_pixbuf_scale_simple(src, 16, 32, GDK_INTERP_BILINEAR);
    g_object_unref(src);
    if (!small) return;
    int w = MAX(320, a->glass_w > 0 ? a->glass_w : 520);
    int h = MAX(680, a->glass_h > 0 ? a->glass_h : 860);
    a->wallpaper = gdk_pixbuf_scale_simple(small, w, h, GDK_INTERP_BILINEAR);
    g_object_unref(small);
}

static void paint_backdrop(App *a, cairo_t *cr, int w, int h) {
    if (w <= 0) w = 520;
    if (h <= 0) h = 860;
    cairo_save(cr);
    /* Opaque base first (SOURCE => alpha is always 1.0, even with DENIAL_OPAQUE_WINDOWS). */
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    if (a->dark) cairo_set_source_rgba(cr, 0.055, 0.075, 0.115, 1.0);
    else cairo_set_source_rgba(cr, 0.955, 0.965, 0.985, 1.0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    if (a->wallpaper) {
        int pw = gdk_pixbuf_get_width(a->wallpaper);
        int ph = gdk_pixbuf_get_height(a->wallpaper);
        if (pw > 0 && ph > 0) {
            cairo_save(cr);
            cairo_scale(cr, (double)w / pw, (double)h / ph);
            gdk_cairo_set_source_pixbuf(cr, a->wallpaper, 0, 0);
            cairo_paint_with_alpha(cr, a->dark ? 0.30 : 0.18);
            cairo_restore(cr);
        }
    }
    /* Accent wash */
    cairo_set_source_rgba(cr, a->accent_r / 255.0, a->accent_g / 255.0,
                          a->accent_b / 255.0, a->dark ? 0.10 : 0.08);
    cairo_paint(cr);

    /* Contrast scrim guarantees white-on-dark / black-on-light everywhere. */
    if (a->dark) cairo_set_source_rgba(cr, 0.05, 0.07, 0.11, 0.70);
    else cairo_set_source_rgba(cr, 0.97, 0.975, 0.99, 0.80);
    cairo_paint(cr);
    cairo_restore(cr);
}

static gboolean on_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    App *a = (App *)g_object_get_data(G_OBJECT(widget), "app");
    int w = gtk_widget_get_allocated_width(widget);
    int h = gtk_widget_get_allocated_height(widget);
    paint_backdrop(a, cr, w, h);
    return FALSE; /* propagate to GtkWindow default draw so children render */
}

static GdkPixbuf *surface_to_pixbuf(cairo_surface_t *s) {
    return gdk_pixbuf_get_from_surface(s, 0, 0,
        cairo_image_surface_get_width(s), cairo_image_surface_get_height(s));
}

static GdkPixbuf *make_icon_pixbuf(App *a) {
    const int S = 200;
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, S, S);
    cairo_t *cr = cairo_create(s);
    double ar = a->accent_r / 255.0, ag = a->accent_g / 255.0, ab = a->accent_b / 255.0;
    double fg = a->dark ? 0.96 : 0.10;

    /* Liquid-glass orb with accent gradient */
    cairo_save(cr);
    cairo_translate(cr, S / 2.0, S / 2.0);
    cairo_arc(cr, 0, 0, 90, 0, 2 * M_PI);
    cairo_clip(cr);
    cairo_pattern_t *g = cairo_pattern_create_linear(-90, -90, 90, 90);
    cairo_pattern_add_color_stop_rgba(g, 0.0, ar * 0.85 + 0.10, ag * 0.85 + 0.10,
                                      ab * 0.85 + 0.10, 0.96);
    cairo_pattern_add_color_stop_rgba(g, 1.0, ar * 0.28 + (a->dark ? 0.05 : 0.35),
                                      ag * 0.28 + (a->dark ? 0.06 : 0.35),
                                      ab * 0.28 + (a->dark ? 0.10 : 0.35), 0.92);
    cairo_set_source(cr, g);
    cairo_paint(cr);
    cairo_pattern_destroy(g);
    /* specular highlight */
    cairo_pattern_t *h = cairo_pattern_create_radial(-38, -46, 4, -20, -24, 95);
    cairo_pattern_add_color_stop_rgba(h, 0, 1, 1, 1, 0.42);
    cairo_pattern_add_color_stop_rgba(h, 1, 1, 1, 1, 0);
    cairo_set_source(cr, h);
    cairo_paint(cr);
    cairo_pattern_destroy(h);
    cairo_restore(cr);

    /* bright rim */
    cairo_arc(cr, S / 2.0, S / 2.0, 89, 0, 2 * M_PI);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.48);
    cairo_set_line_width(cr, 2.5);
    cairo_stroke(cr);

    /* camera body */
    cairo_set_source_rgba(cr, fg, fg, fg, 0.95);
    cairo_set_line_width(cr, 5);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    double x = 52, y = 76, cw = 96, ch = 66, r = 14;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + cw - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + cw - r, y + ch - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + ch - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
    cairo_stroke(cr);
    /* top bump */
    cairo_move_to(cr, 76, 76); cairo_line_to(cr, 84, 64);
    cairo_line_to(cr, 116, 64); cairo_line_to(cr, 124, 76);
    cairo_stroke(cr);
    /* lens */
    cairo_arc(cr, S / 2.0, 109, 19, 0, 2 * M_PI);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
    cairo_set_line_width(cr, 5);
    cairo_stroke(cr);
    cairo_arc(cr, S / 2.0, 109, 6, 0, 2 * M_PI);
    cairo_fill(cr);

    GdkPixbuf *pb = surface_to_pixbuf(s);
    cairo_destroy(cr);
    cairo_surface_destroy(s);
    return pb;
}

static gboolean family_installed(PangoFontMap *fm, const char *want) {
    PangoFontFamily **fams = NULL;
    int n = 0;
    gboolean found = FALSE;
    pango_font_map_list_families(fm, &fams, &n);
    for (int i = 0; i < n && !found; i++) {
        const char *name = pango_font_family_get_name(fams[i]);
        if (name && strcmp(name, want) == 0) found = TRUE;
    }
    g_free(fams);
    return found;
}

static PangoFontDescription *title_font_desc(void) {
    static const char *specs[][2] = {
        {"JetBrainsMono Nerd Font", "JetBrainsMono Nerd Font Bold 36"},
        {"JetBrainsMono Nerd Font Mono", "JetBrainsMono Nerd Font Mono Bold 36"},
        {"JetBrainsMono Nerd Font Propo", "JetBrainsMono Nerd Font Propo Bold 36"},
        {"Monospace", "Monospace Bold 36"}
    };
    PangoFontMap *fm = pango_cairo_font_map_get_default();
    for (size_t i = 0; i < sizeof(specs) / sizeof(specs[0]); i++) {
        if (family_installed(fm, specs[i][0]))
            return pango_font_description_from_string(specs[i][1]);
    }
    return pango_font_description_from_string("Monospace Bold 36");
}

static GdkPixbuf *make_title_pixbuf(App *a) {
    cairo_surface_t *tmp = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 8, 8);
    cairo_t *tc = cairo_create(tmp);
    PangoFontDescription *fd = title_font_desc();
    PangoLayout *layout = pango_cairo_create_layout(tc);
    pango_layout_set_font_description(layout, fd);
    pango_layout_set_text(layout, "Abala Recorder", -1);
    int pw = 0, ph = 0;
    pango_layout_get_pixel_size(layout, &pw, &ph);
    int W = pw + 32, H = ph + 28;
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
    cairo_t *cr = cairo_create(s);
    PangoLayout *l2 = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(l2, fd);
    pango_layout_set_text(l2, "Abala Recorder", -1);
    double fg = a->dark ? 1.0 : 0.06;
    cairo_set_source_rgba(cr, fg, fg, fg, 1.0);
    cairo_move_to(cr, 16, 14);
    pango_cairo_show_layout(cr, l2);
    GdkPixbuf *pb = surface_to_pixbuf(s);
    g_object_unref(l2);
    cairo_destroy(cr);
    cairo_surface_destroy(s);
    g_object_unref(layout);
    cairo_destroy(tc);
    cairo_surface_destroy(tmp);
    pango_font_description_free(fd);
    return pb;
}

static void apply_visuals(App *a) {
    GtkSettings *gs = gtk_settings_get_default();
    if (gs) g_object_set(gs, "gtk-application-prefer-dark-theme", a->dark ? TRUE : FALSE, NULL);
    apply_css(a);
    prepare_glass_backdrop(a);
    GdkPixbuf *icon = make_icon_pixbuf(a);
    GdkPixbuf *title = make_title_pixbuf(a);
    if (a->icon_img) gtk_image_set_from_pixbuf(GTK_IMAGE(a->icon_img), icon);
    if (a->title_img) gtk_image_set_from_pixbuf(GTK_IMAGE(a->title_img), title);
    if (icon) {
        g_mkdir_with_parents(asset_dir(), 0755);
        char *p = g_build_filename(asset_dir(), "icon.png", NULL);
        gdk_pixbuf_save(icon, p, "png", NULL, NULL);
        g_free(p);
    }
    if (title) {
        char *p = g_build_filename(asset_dir(), "title.png", NULL);
        gdk_pixbuf_save(title, p, "png", NULL, NULL);
        g_free(p);
    }
    if (icon && a->window) gtk_window_set_icon(GTK_WINDOW(a->window), icon);
    if (icon) g_object_unref(icon);
    if (title) g_object_unref(title);
    if (a->window) {
        gtk_widget_queue_draw(a->window);
        gtk_widget_reset_style(a->window);
    }
}

static void refresh_visuals(App *a) {
    int od = a->dark, or_ = a->accent_r, og = a->accent_g, ob = a->accent_b;
    read_accent(a);
    read_theme(a);
    if (od != a->dark || or_ != a->accent_r || og != a->accent_g || ob != a->accent_b)
        apply_visuals(a);
}

static void on_portal_signal(GDBusProxy *proxy, gchar *sender, gchar *signal,
                             GVariant *params, gpointer data) {
    (void)proxy; (void)sender;
    App *a = (App *)data;
    if (!g_strcmp0(signal, "SettingChanged")) {
        char *ns = NULL, *key = NULL;
        GVariant *vn = g_variant_get_child_value(params, 0);
        GVariant *vk = g_variant_get_child_value(params, 1);
        ns = g_strdup(g_variant_get_string(vn, NULL));
        key = g_strdup(g_variant_get_string(vk, NULL));
        g_variant_unref(vn);
        g_variant_unref(vk);
        if (g_strcmp0(ns, "org.freedesktop.appearance") == 0 &&
            (g_strcmp0(key, "color-scheme") == 0 || g_strcmp0(key, "accent-color") == 0)) {
            refresh_visuals(a);
        }
        g_free(ns);
        g_free(key);
    }
}

static void on_gs_changed(GSettings *gs, const gchar *key, gpointer data) {
    (void)gs; (void)key;
    refresh_visuals((App *)data);
}

static gboolean theme_poll(gpointer data) {
    App *a = (App *)data;
    refresh_visuals(a);
    island_sync(a);
    return G_SOURCE_CONTINUE;
}

/* ---------- audio ducking (temporary, exact restore) ---------- */

static char *run_capture_out(const char *argv[]) {
    char *out = NULL;
    int status = 0;
    if (g_spawn_sync(NULL, (char **)argv, NULL,
                     G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                     NULL, NULL, &out, NULL, &status, NULL) && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0)
        return out;
    g_free(out);
    return NULL;
}

static gboolean is_media_sink(const char *name) {
    if (!name || !*name) return FALSE;
    if (strstr(name, "Voice_Call") || strstr(name, "voice_call") ||
        strstr(name, "CallAudio") || strstr(name, "callaudio")) return FALSE;
    if (!is_denial_platform()) return strstr(name, ".monitor") == NULL;
    return strstr(name, "HiFi__") || strstr(name, "bluez_output") ||
           strstr(name, "alsa_output") || strstr(name, "usb");
}

static int sink_volume_raw(const char *sink) {
    char *out = run_capture_out((const char *[]){pactl_bin(), "get-sink-volume", sink, NULL});
    if (!out) return -1;
    /* "Volume: front-left: 65536 / 100% ..." or "mono: 65536 / 100%" */
    const char *p = strstr(out, "left:");
    if (!p) p = strstr(out, "mono:");
    int raw = -1;
    if (p && sscanf(p + 5, " %d", &raw) != 1) raw = -1;
    g_free(out);
    return raw;
}

static void save_duck_state(App *a) {
    const char *p = restore_path();
    FILE *f = fopen(p, "w");
    if (f) {
        fprintf(f, "%s %d\n", a->duck_sink ? a->duck_sink : "", a->duck_saved_raw);
        fclose(f);
    }
}

static void begin_duck(App *a, int source_idx, int dev_slider, int mic_slider) {
    a->duck_sink = NULL;
    a->duck_applied = FALSE;
    a->duck_saved_raw = -1;
    if (source_idx == 0) return; /* nothing */

    int duck_pct = 0;
    if (source_idx == 1 || source_idx == 3)
        duck_pct = MAX(0, (dev_slider - 50) * 130 / 50); /* 0..130 (cap later) */
    if (source_idx == 2 || source_idx == 3)
        duck_pct = MAX(duck_pct, MAX(0, (mic_slider - 50) * 130 / 50));
    if (duck_pct > 65) duck_pct = 65;
    if (duck_pct == 0) return;

    char *def = run_capture_out((const char *[]){pactl_bin(), "get-default-sink", NULL});
    if (!def) return;
    g_strstrip(def);
    if (!is_media_sink(def)) { g_free(def); return; }
    int raw = sink_volume_raw(def);
    if (raw < 0) { g_free(def); return; }
    a->duck_sink = def;
    a->duck_saved_raw = raw;
    int new_raw = (int)(raw * (100 - duck_pct) / 100.0);
    char val[32];
    g_snprintf(val, sizeof(val), "%d", new_raw);
    g_spawn_sync(NULL, (char *[]){pactl_bin(), "set-sink-volume", a->duck_sink, val, NULL},
                 NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                 NULL, NULL, NULL, NULL, NULL, NULL);
    a->duck_applied = TRUE;
    save_duck_state(a);
    fprintf(stderr, "duck: %s %d -> %d (%d%%)\n", a->duck_sink, raw, new_raw, duck_pct);
}

static void restore_duck(App *a) {
    if (a->duck_applied && a->duck_sink && a->duck_saved_raw >= 0) {
        char val[32];
        g_snprintf(val, sizeof(val), "%d", a->duck_saved_raw);
        g_spawn_sync(NULL, (char *[]){pactl_bin(), "set-sink-volume", a->duck_sink, val, NULL},
                     NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                     NULL, NULL, NULL, NULL, NULL, NULL);
        fprintf(stderr, "restore: %s -> %d\n", a->duck_sink, a->duck_saved_raw);
    }
    g_free(a->duck_sink);
    a->duck_sink = NULL;
    a->duck_applied = FALSE;
    a->duck_saved_raw = -1;
    unlink(restore_path());
}

static char *device_monitor_source(void) {
    char *def = run_capture_out((const char *[]){pactl_bin(), "get-default-sink", NULL});
    if (def) g_strstrip(def);
    const char *sink = (def && is_media_sink(def)) ? def :
        (is_denial_platform() ? "alsa_output.platform-sound.HiFi__Speaker__sink" : NULL);
    char *mon = sink ? g_strdup_printf("%s.monitor", sink) : g_strdup("default");
    g_free(def);
    return mon;
}

/* ---------- mic ADC power management (exact reversible state) ----------
 * On POCO X3 UCM HiFi, SectionVerb disables ADC1 Switch + ADC1_MIXER Switch
 * and PipeWire opens the mic with api.alsa.soft-mixer=true, so those two
 * capture switches stay off and the DSP returns zero frames (Pulse shows
 * Mute: no yet QUANT=0 RATE=0).  We turn ONLY those two switches on while
 * recording from the built-in mic and restore their exact prior on/off
 * values afterwards, with an atomic on-disk restore file for crash safety.
 * Never touches MUXes, ADC volumes, routing, EasyEffects or CallAudio.
 */
static const char *mic_restore_path(void) {
    const char *rdir = g_getenv("XDG_RUNTIME_DIR");
    if (!rdir || !*rdir) rdir = "/run/user/1000";
    static char buf[512];
    g_snprintf(buf, sizeof(buf), "%s/abala-mic-restore", rdir);
    return buf;
}

static gboolean onoff_str(const char *s) {
    return s && (strcmp(s, "on") == 0 || strcmp(s, "off") == 0);
}

static gboolean amixer_get_switch(const char *name, char *out, size_t cap) {
    if (!is_denial_platform()) return FALSE;
    char arg[96];
    g_snprintf(arg, sizeof(arg), "name=%s", name);
    char *txt = run_capture_out((const char *[]){amixer_bin(), "-c", "0", "cget", arg, NULL});
    if (!txt) return FALSE;
    gboolean ok = FALSE;
    const char *p = strstr(txt, ": values=");
    if (p) {
        p += 9;
        while (*p == ' ') p++;
        char v[16] = {0};
        size_t n = 0;
        while (p[n] && p[n] != '\n' && p[n] != '\r' && n < sizeof(v) - 1) {
            v[n] = p[n];
            n++;
        }
        v[n] = '\0';
        if (onoff_str(v)) {
            g_strlcpy(out, v, cap);
            ok = TRUE;
        }
    }
    g_free(txt);
    return ok;
}

static void amixer_set_switch(const char *name, const char *val) {
    if (!is_denial_platform() || !onoff_str(val)) return;
    char arg[96];
    g_snprintf(arg, sizeof(arg), "name=%s", name);
    GError *err = NULL;
    g_spawn_sync(NULL, (char *[]){amixer_bin(), "-c", "0", "cset", arg, (char *)val, NULL},
                 NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                 G_SPAWN_STDERR_TO_DEV_NULL,
                 NULL, NULL, NULL, NULL, NULL, &err);
    if (err) { fprintf(stderr, "amixer error: %s\n", err->message); g_error_free(err); }
}

static gboolean write_mic_restore(const char *s1, const char *s2) {
    char *tmp = g_strdup_printf("%s.%d", mic_restore_path(), (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) { g_free(tmp); return FALSE; }
    fprintf(f, "%s %s\n", s1, s2);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    gboolean ok = rename(tmp, mic_restore_path()) == 0;
    if (!ok) unlink(tmp);
    g_free(tmp);
    return ok;
}

static gboolean mic_adc_acquire_vals(char *s1, size_t c1, char *s2, size_t c2) {
    if (!is_denial_platform()) {
        if (s1 && c1) s1[0] = '\0';
        if (s2 && c2) s2[0] = '\0';
        return TRUE;
    }
    char v1[8] = {0}, v2[8] = {0};
    if (!amixer_get_switch("ADC1 Switch", v1, sizeof(v1)) ||
        !amixer_get_switch("ADC1_MIXER Switch", v2, sizeof(v2))) {
        fprintf(stderr, "mic ADC: could not read current switch state\n");
        return FALSE;
    }
    if (!write_mic_restore(v1, v2)) {
        fprintf(stderr, "mic ADC: could not write restore state\n");
        return FALSE;
    }
    g_strlcpy(s1, v1, c1);
    g_strlcpy(s2, v2, c2);
    amixer_set_switch("ADC1 Switch", "on");
    amixer_set_switch("ADC1_MIXER Switch", "on");
    fprintf(stderr, "mic ADC: powered on (saved ADC1=%s ADC1_MIXER=%s)\n", v1, v2);
    return TRUE;
}

static void mic_adc_release_vals(const char *s1, const char *s2) {
    if (!is_denial_platform()) { unlink(mic_restore_path()); return; }
    char v1[8] = {0}, v2[8] = {0};
    if (onoff_str(s1) && onoff_str(s2)) {
        g_strlcpy(v1, s1, sizeof(v1));
        g_strlcpy(v2, s2, sizeof(v2));
    } else {
        char *txt = read_file(mic_restore_path(), NULL);
        if (txt) {
            char a[8] = {0}, b[8] = {0};
            if (sscanf(txt, "%7s %7s", a, b) == 2 && onoff_str(a) && onoff_str(b)) {
                g_strlcpy(v1, a, sizeof(v1));
                g_strlcpy(v2, b, sizeof(v2));
            }
            g_free(txt);
        }
    }
    if (v1[0] && v2[0]) {
        amixer_set_switch("ADC1_MIXER Switch", v2);
        amixer_set_switch("ADC1 Switch", v1);
        fprintf(stderr, "mic ADC: restored ADC1=%s ADC1_MIXER=%s\n", v1, v2);
    }
    unlink(mic_restore_path());
}

static void recover_stale_mic(void) {
    if (access(mic_restore_path(), F_OK) != 0) return;
    fprintf(stderr, "mic ADC: recovering stale mic state from earlier run\n");
    mic_adc_release_vals(NULL, NULL);
}

static void mic_adc_acquire(App *a) {
    if (a->mic_adc_acquired) return;
    if (mic_adc_acquire_vals(a->mic_s1, sizeof(a->mic_s1),
                             a->mic_s2, sizeof(a->mic_s2)))
        a->mic_adc_acquired = TRUE;
}

static void mic_adc_release(App *a) {
    if (!a->mic_adc_acquired) return;
    mic_adc_release_vals(a->mic_s1, a->mic_s2);
    a->mic_adc_acquired = FALSE;
    a->mic_s1[0] = a->mic_s2[0] = '\0';
}

static gboolean is_safe_mic_source(const char *name) {
    if (!name || !*name) return FALSE;
    if (g_str_has_suffix(name, ".monitor")) return FALSE;
    return strstr(name, "Voice_Call") == NULL &&
           strstr(name, "voice_call") == NULL &&
           strstr(name, "CallAudio") == NULL &&
           strstr(name, "callaudio") == NULL &&
           strstr(name, "Earpiece") == NULL &&
           strstr(name, "earpiece") == NULL;
}

static gboolean mic_source_needs_adc(const char *src) {
    if (!is_denial_platform()) return FALSE;
    if (!src || !*src) return TRUE;
    return strstr(src, "HiFi__Mic") != NULL ||
           strcmp(src, MIC_EE_SRC) == 0 ||
           strcmp(src, "default") == 0;
}

static gboolean is_safe_dev_sink(const char *name) {
    if (!is_media_sink(name)) return FALSE;
    return strstr(name, "Earpiece") == NULL && strstr(name, "earpiece") == NULL;
}

static char *selected_mic_source(App *a) {
    const char *def = is_denial_platform() ? MIC_BUILTIN_SRC : "default";
    int idx = a->mic_device ? combo_index(a->mic_device) : 0;
    if (idx <= 0) return g_strdup(def);
    const char *s = (const char *)g_list_nth_data(a->mic_srcs, idx - 1);
    return g_strdup(s ? s : def);
}

static char *selected_dev_source(App *a) {
    int idx = a->dev_device ? combo_index(a->dev_device) : 0;
    if (idx <= 0) return device_monitor_source();
    const char *s = (const char *)g_list_nth_data(a->dev_srcs, idx - 1);
    if (s) return g_strdup(s);
    return device_monitor_source();
}

static void eff_resolution(App *a, int *w, int *h, const char **name) {
    const Resolution *res = is_denial_platform() ? RESOLUTIONS : RESOLUTIONS_PC;
    int ri = combo_index(a->resolution);
    if (ri >= 0 && ri < (int)NRES) {
        *w = res[ri].width;
        *h = res[ri].height;
        *name = res[ri].name;
        return;
    }
    int cw = (int)gtk_spin_button_get_value(GTK_SPIN_BUTTON(a->custom_w));
    int ch = (int)gtk_spin_button_get_value(GTK_SPIN_BUTTON(a->custom_h));
    cw = MAX(64, (cw / 2) * 2);
    ch = MAX(64, (ch / 2) * 2);
    *w = cw;
    *h = ch;
    *name = "Custom";
}

/* Populate mic/device dropdowns from PulseAudio/PipeWire without ever
   listing call sinks or monitor sources as microphones. */
static void populate_audio_devices(App *a) {
    char *cur_mic = selected_mic_source(a);
    char *cur_dev = NULL;
    if (a->dev_device && combo_index(a->dev_device) > 0) {
        const char *s = (const char *)g_list_nth_data(a->dev_srcs, combo_index(a->dev_device) - 1);
        cur_dev = g_strdup(s ? s : "");
    } else {
        cur_dev = g_strdup("");
    }

    g_list_free_full(a->mic_srcs, g_free);
    g_list_free_full(a->dev_srcs, g_free);
    a->mic_srcs = NULL;
    a->dev_srcs = NULL;

    char *src_out = run_capture_out((const char *[]){pactl_bin(), "list", "sources", "short", NULL});
    gboolean have_ee_src = FALSE, have_builtin = FALSE;
    GList *extra_mics = NULL;
    if (src_out) {
        char **lines = g_strsplit(src_out, "\n", -1);
        for (char **l = lines; *l; l++) {
            char name[256] = {0};
            if (sscanf(*l, "%*d %255s", name) != 1) continue;
            if (strcmp(name, MIC_BUILTIN_SRC) == 0) have_builtin = TRUE;
            if (strcmp(name, MIC_EE_SRC) == 0) have_ee_src = TRUE;
        }
        (void)have_builtin;
        for (char **l = lines; *l; l++) {
            char name[256] = {0};
            if (sscanf(*l, "%*d %255s", name) != 1) continue;
            if (strcmp(name, MIC_BUILTIN_SRC) == 0 || strcmp(name, MIC_EE_SRC) == 0) continue;
            if (!is_safe_mic_source(name)) continue;
            gboolean dup = FALSE;
            for (GList *it = extra_mics; it; it = it->next)
                if (strcmp((char *)it->data, name) == 0) dup = TRUE;
            if (!dup) extra_mics = g_list_append(extra_mics, g_strdup(name));
        }
        g_strfreev(lines);
        g_free(src_out);
    }

    GtkComboBoxText *mcb = GTK_COMBO_BOX_TEXT(a->mic_device);
    gtk_combo_box_text_remove_all(mcb);
    if (is_denial_platform()) {
        gtk_combo_box_text_append_text(mcb, "Auto: built-in microphone");
        gtk_combo_box_text_append_text(mcb, "Built-in microphone (direct, ADC auto-power)");
        a->mic_srcs = g_list_append(a->mic_srcs, g_strdup(MIC_BUILTIN_SRC));
    } else {
        gtk_combo_box_text_append_text(mcb, "Auto: default microphone (PulseAudio/PipeWire)");
        gtk_combo_box_text_append_text(mcb, "Default microphone (system input)");
        a->mic_srcs = g_list_append(a->mic_srcs, g_strdup("default"));
    }
    if (have_ee_src) {
        gtk_combo_box_text_append_text(mcb, "Microphone (EasyEffects effects chain)");
        a->mic_srcs = g_list_append(a->mic_srcs, g_strdup(MIC_EE_SRC));
    }
    for (GList *it = extra_mics; it; it = it->next) {
        gtk_combo_box_text_append_text(mcb, (const char *)it->data);
        a->mic_srcs = g_list_append(a->mic_srcs, g_strdup((char *)it->data));
    }
    g_list_free_full(extra_mics, g_free);

    char *snk_out = run_capture_out((const char *[]){pactl_bin(), "list", "sinks", "short", NULL});
    GList *sinks = NULL;
    if (snk_out) {
        char **lines = g_strsplit(snk_out, "\n", -1);
        for (char **l = lines; *l; l++) {
            char name[256] = {0};
            if (sscanf(*l, "%*d %255s", name) != 1) continue;
            gboolean ok = is_safe_dev_sink(name) || strcmp(name, "easyeffects_sink") == 0;
            if (!ok) continue;
            if (strstr(name, "Voice_Call") || strstr(name, "voice_call") ||
                strstr(name, "CallAudio") || strstr(name, "callaudio")) continue;
            gboolean dup = FALSE;
            for (GList *it = sinks; it; it = it->next)
                if (strcmp((char *)it->data, name) == 0) dup = TRUE;
            if (!dup) sinks = g_list_append(sinks, g_strdup(name));
        }
        g_strfreev(lines);
        g_free(snk_out);
    }

    GtkComboBoxText *dcb = GTK_COMBO_BOX_TEXT(a->dev_device);
    gtk_combo_box_text_remove_all(dcb);
    gtk_combo_box_text_append_text(dcb, "Auto (default playback monitor)");
    int di = 1, sel_d = 0;
    for (GList *it = sinks; it; it = it->next) {
        const char *name = (const char *)it->data;
        const char *lbl = name;
        char nice[256];
        if (strstr(name, "HiFi__Speaker__sink")) lbl = "Speaker (device loudspeaker)";
        else if (strstr(name, "HiFi__Headphones__sink")) lbl = "Headphones / wired headset";
        else if (strcmp(name, "easyeffects_sink") == 0) lbl = "EasyEffects (processed playback)";
        else {
            g_snprintf(nice, sizeof(nice), "%s", name);
            lbl = nice;
        }
        gtk_combo_box_text_append_text(dcb, lbl);
        a->dev_srcs = g_list_append(a->dev_srcs, g_strdup(name));
        if (cur_dev[0] && strcmp(cur_dev, name) == 0) sel_d = di;
        di++;
    }
    g_list_free_full(sinks, g_free);

    int sel_m = 0, mi = 1;
    for (GList *it = a->mic_srcs; it; it = it->next, mi++) {
        if (strcmp((const char *)it->data, cur_mic) == 0) { sel_m = mi; break; }
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->mic_device), sel_m);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->dev_device), sel_d);
    g_free(cur_mic);
    g_free(cur_dev);
}

/* Read tail of wrapper's raw PCM capture files to drive OBS-style meters
   without opening extra Pulse streams or touching routing. */
static double pcm_tail_level(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0.0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 4096) { close(fd); return 0.0; }
    off_t off = st.st_size > 32768 ? st.st_size - 32768 : 0;
    lseek(fd, off, SEEK_SET);
    unsigned char buf[32768];
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n < 2) return 0.0;
    int peak = 0;
    for (ssize_t i = 0; i + 1 < n; i += 2) {
        int v = (int)(int16_t)((unsigned)buf[i] | ((unsigned)buf[i + 1] << 8));
        if (v < 0) v = -v;
        if (v > peak) peak = v;
    }
    double lv = (double)peak / 24000.0;
    return lv > 1.0 ? 1.0 : lv;
}

static void poll_levels(App *a) {
    double dl = 0.0, ml = 0.0;
    if (session_active(a) && !a->saving) {
        GDir *d = g_dir_open("/tmp", 0, NULL);
        time_t best_mt = 0;
        char best_dir[512] = {0};
        if (d) {
            const char *name;
            while ((name = g_dir_read_name(d))) {
                if (strncmp(name, ".abala-w-", 9) != 0) continue;
                char p[600];
                struct stat st;
                g_snprintf(p, sizeof(p), "/tmp/%s", name);
                if (stat(p, &st) == 0 && S_ISDIR(st.st_mode) && st.st_mtime >= best_mt) {
                    best_mt = st.st_mtime;
                    g_strlcpy(best_dir, p, sizeof(best_dir));
                }
            }
            g_dir_close(d);
        }
        if (best_dir[0]) {
            char mp[700], dp[700];
            g_snprintf(dp, sizeof(dp), "%s/dev.pcm", best_dir);
            g_snprintf(mp, sizeof(mp), "%s/mic.pcm", best_dir);
            int si = combo_index(a->audio_src);
            if (si == 1 || si == 3) dl = pcm_tail_level(dp);
            if (si == 2 || si == 3) ml = pcm_tail_level(mp);
        }
    }
    if (a->dev_level) gtk_level_bar_set_value(GTK_LEVEL_BAR(a->dev_level), dl);
    if (a->mic_level) gtk_level_bar_set_value(GTK_LEVEL_BAR(a->mic_level), ml);
}

/* ---------- compatibility helpers ---------- */

/* Verified by real encode + full decode of every combination. */
static gboolean container_allows_vcodec(const char *c, const char *v) {
    if (strcmp(c, "webm") == 0)
        return strcmp(v, "vp9") == 0 || strcmp(v, "av1") == 0;
    if (strcmp(c, "mov") == 0)
        return strcmp(v, "h264") == 0 || strcmp(v, "hevc") == 0;
    if (strcmp(c, "avi") == 0)
        return strcmp(v, "h264") == 0 || strcmp(v, "vp9") == 0 ||
               strcmp(v, "av1") == 0;
    return TRUE; /* mp4, mkv */
}

static gboolean container_allows_aformat(const char *c, const char *f) {
    if (strcmp(c, "webm") == 0)
        return strcmp(f, "opus") == 0;
    if (strcmp(c, "mov") == 0)
        return strcmp(f, "aac") == 0 || strcmp(f, "mp3") == 0 ||
               strcmp(f, "wav") == 0;
    if (strcmp(c, "avi") == 0)
        return strcmp(f, "aac") == 0 || strcmp(f, "mp3") == 0 ||
               strcmp(f, "wav") == 0 || strcmp(f, "flac") == 0;
    return TRUE; /* mp4, mkv */
}

static gboolean hw_allowed(App *a) {
    if (!is_denial_platform()) return FALSE;
    int fps = FPS_OPTIONS[combo_index(a->fps)];
    int vc = combo_index(a->vcodec);
    int ct = combo_index(a->container);
    int rc = a->rate_ctrl ? combo_index(a->rate_ctrl) : 0;
    return fps <= 60 && vc == 0 && rc <= 1 &&
           (strcmp(CONTAINERS[ct], "mp4") == 0 || strcmp(CONTAINERS[ct], "mov") == 0);
}

static double slider_to_db(int val) {
    /* 0 -> -18 dB, 50 -> 0 dB, 100 -> +12 dB */
    return val <= 50 ? -18.0 + (val * 18.0 / 50.0) : (val - 50) * 12.0 / 50.0;
}

static int slider_to_duck(int val) {
    return val <= 50 ? 0 : (val - 50) * 130 / 50;
}

static void update_sliders(App *a) {
    int src = combo_index(a->audio_src);
    int dv = (int)gtk_range_get_value(GTK_RANGE(a->dev_slider));
    int mv = (int)gtk_range_get_value(GTK_RANGE(a->mic_slider));
    int dev_on = (src == 1 || src == 3);
    int mic_on = (src == 2 || src == 3);
    gtk_widget_set_sensitive(a->dev_row, dev_on);
    gtk_widget_set_sensitive(a->mic_row, mic_on);
    double ddb = slider_to_db(dv), mdb = slider_to_db(mv);
    int duck = MAX(slider_to_duck(dev_on ? dv : 50), slider_to_duck(mic_on ? mv : 50));
    if (duck > 65) duck = 65;
    char buf[128];
    g_snprintf(buf, sizeof(buf), "%+.0f dB captured | playback %d%%",
               ddb, 100 - duck);
    gtk_label_set_text(GTK_LABEL(a->dev_val), dev_on ? buf : "off (audio source: no device)");
    g_snprintf(buf, sizeof(buf), "%+.0f dB captured | playback %d%%",
               mdb, 100 - duck);
    gtk_label_set_text(GTK_LABEL(a->mic_val), mic_on ? buf : "off (audio source: no mic)");
}

static void enforce_compat(App *a) {
    const char *ct = CONTAINERS[combo_index(a->container)];
    int vi = combo_index(a->vcodec);
    if (!container_allows_vcodec(ct, VCODECS[vi])) {
        for (int i = 0; i < (int)NVCODEC; i++)
            if (container_allows_vcodec(ct, VCODECS[i])) {
                g_signal_handlers_block_by_func(a->vcodec, enforce_compat, a);
                gtk_combo_box_set_active(GTK_COMBO_BOX(a->vcodec), i);
                g_signal_handlers_unblock_by_func(a->vcodec, enforce_compat, a);
                vi = i;
                break;
            }
    }
    int ai = combo_index(a->aformat);
    if (!container_allows_aformat(ct, AFORMATS[ai])) {
        for (int i = 0; i < (int)NAFORMAT; i++)
            if (container_allows_aformat(ct, AFORMATS[i])) {
                g_signal_handlers_block_by_func(a->aformat, enforce_compat, a);
                gtk_combo_box_set_active(GTK_COMBO_BOX(a->aformat), i);
                g_signal_handlers_unblock_by_func(a->aformat, enforce_compat, a);
                ai = i;
                break;
            }
    }
    int ei = combo_index(a->encoder);
    if (ei == 0 && !hw_allowed(a)) {
        g_signal_handlers_block_by_func(a->encoder, enforce_compat, a);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->encoder), 1);
        g_signal_handlers_unblock_by_func(a->encoder, enforce_compat, a);
        ei = 1;
    }
    gtk_widget_set_sensitive(a->encoder, !session_active(a) && (hw_allowed(a) || ei == 1));
    if (!is_denial_platform())
        gtk_widget_set_tooltip_text(a->encoder, "CPU software encoding (libx264 / libx265 / libvpx-vp9 / libaom-av1)");
    else
        gtk_widget_set_tooltip_text(a->encoder,
            hw_allowed(a) ? "Venus hardware H.264 (MP4/MOV, 30/60 fps, VBR/CBR) or software"
                          : "Venus HW needs H.264 MP4/MOV, <=60 fps and VBR/CBR (CRF/Lossless use CPU x264)");

    int rci = a->rate_ctrl ? combo_index(a->rate_ctrl) : 0;
    gboolean crf_on = (rci == 2) && !session_active(a);
    if (a->crf) gtk_widget_set_sensitive(a->crf, crf_on);
    if (a->crf_val) {
        char cb[128];
        g_snprintf(cb, sizeof(cb), "%d%s", (int)gtk_spin_button_get_value(GTK_SPIN_BUTTON(a->crf)),
                   crf_on ? "" : " (CRF mode only)");
        gtk_label_set_text(GTK_LABEL(a->crf_val), cb);
    }
    if (a->custom_w && a->custom_h) {
        int ri = combo_index(a->resolution);
        gboolean cs = (ri == (int)NRES) && !session_active(a);
        gtk_widget_set_sensitive(a->custom_row, TRUE);
        gtk_widget_set_sensitive(a->custom_w, cs);
        gtk_widget_set_sensitive(a->custom_h, cs);
    }

    const char *af = AFORMATS[ai];
    int lossless = strcmp(af, "wav") == 0 || strcmp(af, "flac") == 0;
    gtk_widget_set_sensitive(a->akbps, !lossless);
    int sr = a->sample_rate && combo_index(a->sample_rate) == 1 ? 44100 : 48000;
    int ch = a->channels && combo_index(a->channels) == 1 ? 1 : 2;
    char abuf[200];
    if (strcmp(af, "wav") == 0)
        g_snprintf(abuf, sizeof(abuf), "WAV PCM 16-bit (%d Hz, %d ch) = %d kbit/s (fixed)",
                   sr, ch, sr * ch * 16 / 1000);
    else if (strcmp(af, "flac") == 0)
        g_snprintf(abuf, sizeof(abuf), "FLAC lossless (%d Hz, %d ch, bitrate varies)", sr, ch);
    else
        g_snprintf(abuf, sizeof(abuf), "Audio quality: %d kbit/s  |  %d Hz, %d ch%s",
                   (int)gtk_range_get_value(GTK_RANGE(a->akbps)), sr, ch,
                   strcmp(af, "opus") == 0 ? " (Opus encodes at 48 kHz)" : "");
    gtk_label_set_text(GTK_LABEL(a->audio_info), abuf);
    update_sliders(a);
}

static void update_info(App *a) {
    enforce_compat(a);
    int w = 0, h = 0;
    const char *rname = "";
    eff_resolution(a, &w, &h, &rname);
    int fi = combo_index(a->fps);
    int ci = combo_index(a->container), vi = combo_index(a->vcodec);
    int ei = combo_index(a->encoder), ai = combo_index(a->aformat);
    int rci = a->rate_ctrl ? combo_index(a->rate_ctrl) : 0;
    static const char *RC_SHORT[] = {"VBR", "CBR", "CRF", "Lossless"};
    int br = (int)gtk_range_get_value(GTK_RANGE(a->bitrate));
    char buf[384];
    const char *enc_name = (ei == 0 && hw_allowed(a)) ? "Venus HW" :
        strcmp(VCODECS[vi], "hevc") == 0 ? "libx265 SW" :
        strcmp(VCODECS[vi], "vp9") == 0 ? "libvpx-vp9 SW" :
        strcmp(VCODECS[vi], "av1") == 0 ? "libaom-av1 SW" : "libx264 SW";
    g_snprintf(buf, sizeof(buf),
        "%s  %dx%d @ %d fps  |  %d Mbit/s (%s)  |  %s / %s  |  %s  |  %s audio",
        rname, w, h, FPS_OPTIONS[fi], br, RC_SHORT[rci], VCODECS[vi], CONTAINERS[ci],
        enc_name, AFORMATS[ai]);
    gtk_label_set_text(GTK_LABEL(a->info), buf);
}

static void on_any_changed(GtkWidget *w, gpointer data) {
    (void)w;
    update_info((App *)data);
}

/* ---------- profile / capture ---------- */

static void write_profile(App *a, const char *temp_out) {
    int fi = combo_index(a->fps);
    int ci = combo_index(a->container), vi = combo_index(a->vcodec);
    int ei = combo_index(a->encoder), ai = combo_index(a->aformat);
    int si = combo_index(a->audio_src);
    int br = (int)gtk_range_get_value(GTK_RANGE(a->bitrate));
    int kbps = (int)gtk_range_get_value(GTK_RANGE(a->akbps));
    int dv = (int)gtk_range_get_value(GTK_RANGE(a->dev_slider));
    int mv = (int)gtk_range_get_value(GTK_RANGE(a->mic_slider));
    int rci = combo_index(a->rate_ctrl), pi = combo_index(a->preset);
    if (ei == 0 && !hw_allowed(a)) ei = 1; /* wrapper also enforces, keep profile honest */
    char *dev_src = selected_dev_source(a);
    char *mic_src = selected_mic_source(a);
    FILE *f = fopen(profile_path(), "w");
    if (f) {
        fprintf(f, "fps=%d\nbitrate=%d\nencoder=%s\nvcodec=%s\ncontainer=%s\n",
                FPS_OPTIONS[fi], br, ei == 0 ? "hw" : "sw",
                VCODECS[vi], CONTAINERS[ci]);
        fprintf(f, "audio_source=%s\ndevice_source=%s\nmic_source=%s\n",
                ASOURCES[si], dev_src, mic_src);
        fprintf(f, "audio_format=%s\naudio_kbps=%d\n", AFORMATS[ai], kbps);
        fprintf(f, "device_gain_db=%d\nmic_gain_db=%d\n",
                (int)round(slider_to_db(dv)), (int)round(slider_to_db(mv)));
        fprintf(f, "rate_ctrl=%s\ncrf=%d\ngop_sec=%d\npreset=%s\nthreads=%d\nbframes=%d\n",
                RATE_CTRLS[rci], gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->crf)),
                gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->gop)),
                PRESETS[pi], gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->threads)),
                gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->bframes)));
        fprintf(f, "zerolatency=%d\nsample_rate=%d\nchannels=%d\n",
                gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->zerolatency)) ? 1 : 0,
                combo_index(a->sample_rate) == 1 ? 44100 : 48000,
                combo_index(a->channels) == 1 ? 1 : 2);
        fprintf(f, "mic_denoise=%d\nmic_comp=%d\nlimiter=%d\n",
                gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->mic_denoise)) ? 1 : 0,
                gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->mic_comp)) ? 1 : 0,
                gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->limiter)) ? 1 : 0);
        if (combo_index(a->resolution) == (int)NRES) {
            int cw, ch;
            const char *rn;
            eff_resolution(a, &cw, &ch, &rn);
            fprintf(f, "scale_w=%d\nscale_h=%d\n", cw, ch);
        }
        fclose(f);
    }
    (void)temp_out;
    g_free(dev_src);
    g_free(mic_src);
}

static gboolean session_active(App *a) {
    return a->recording || a->paused || a->pausing || a->saving ||
           a->pid > 0 || a->current_seg != NULL;
}

/* Lock stream-shape options while segments belong to one output file; keep
   bitrate, audio quality and gain/duck sliders live (applied next segment). */
static void set_session_locked(App *a, gboolean locked) {
    gtk_widget_set_sensitive(a->resolution, !locked);
    gtk_widget_set_sensitive(a->fps, !locked);
    gtk_widget_set_sensitive(a->container, !locked);
    gtk_widget_set_sensitive(a->vcodec, !locked);
    gtk_widget_set_sensitive(a->aformat, !locked);
    gtk_widget_set_sensitive(a->audio_src, !locked);
    gtk_widget_set_sensitive(a->countdown, !locked);
    gtk_widget_set_sensitive(a->encoder,
        !locked && (hw_allowed(a) || combo_index(a->encoder) == 1));
    gtk_widget_set_sensitive(a->akbps,
        strcmp(AFORMATS[combo_index(a->aformat)], "wav") != 0 &&
        strcmp(AFORMATS[combo_index(a->aformat)], "flac") != 0);
    gtk_widget_set_sensitive(a->rate_ctrl, !locked);
    gtk_widget_set_sensitive(a->gop, !locked);
    gtk_widget_set_sensitive(a->preset, !locked);
    gtk_widget_set_sensitive(a->threads, !locked);
    gtk_widget_set_sensitive(a->bframes, !locked);
    gtk_widget_set_sensitive(a->zerolatency, !locked);
    gtk_widget_set_sensitive(a->sample_rate, !locked);
    gtk_widget_set_sensitive(a->channels, !locked);
    gtk_widget_set_sensitive(a->mic_device, !locked);
    gtk_widget_set_sensitive(a->dev_device, !locked);
    gtk_widget_set_sensitive(a->crf, !locked && combo_index(a->rate_ctrl) == 2);
    gboolean cs = !locked && combo_index(a->resolution) == (int)NRES;
    gtk_widget_set_sensitive(a->custom_w, cs);
    gtk_widget_set_sensitive(a->custom_h, cs);
}

static GtkWidget *spin_new_int(int mn, int mx, int val) {
    GtkWidget *s = gtk_spin_button_new_with_range(mn, mx, 1);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(s), 0);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(s), val);
    gtk_widget_set_size_request(s, 86, -1);
    return s;
}

static char *settings_file_path(void) {
    return g_strdup(home_sub(".config/abala-recorder/settings.ini"));
}

static void save_settings(App *a) {
    if (test_mode || !a->window || !a->resolution) return;
    GKeyFile *kf = g_key_file_new();
    g_key_file_set_integer(kf, "video", "container", combo_index(a->container));
    g_key_file_set_integer(kf, "video", "vcodec", combo_index(a->vcodec));
    g_key_file_set_integer(kf, "video", "resolution", combo_index(a->resolution));
    g_key_file_set_integer(kf, "video", "fps", combo_index(a->fps));
    g_key_file_set_integer(kf, "video", "encoder", combo_index(a->encoder));
    g_key_file_set_integer(kf, "video", "rate_ctrl", combo_index(a->rate_ctrl));
    g_key_file_set_integer(kf, "video", "bitrate", (int)gtk_range_get_value(GTK_RANGE(a->bitrate)));
    g_key_file_set_integer(kf, "video", "crf", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->crf)));
    g_key_file_set_integer(kf, "video", "gop", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->gop)));
    g_key_file_set_integer(kf, "video", "threads", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->threads)));
    g_key_file_set_integer(kf, "video", "bframes", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->bframes)));
    g_key_file_set_integer(kf, "video", "preset", combo_index(a->preset));
    g_key_file_set_boolean(kf, "video", "zerolatency", gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->zerolatency)));
    g_key_file_set_integer(kf, "video", "custom_w", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->custom_w)));
    g_key_file_set_integer(kf, "video", "custom_h", gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(a->custom_h)));
    g_key_file_set_integer(kf, "audio", "aformat", combo_index(a->aformat));
    g_key_file_set_integer(kf, "audio", "akbps", (int)gtk_range_get_value(GTK_RANGE(a->akbps)));
    g_key_file_set_integer(kf, "audio", "sample_rate", combo_index(a->sample_rate));
    g_key_file_set_integer(kf, "audio", "channels", combo_index(a->channels));
    g_key_file_set_integer(kf, "audio", "audio_src", combo_index(a->audio_src));
    g_key_file_set_integer(kf, "audio", "dev_slider", (int)gtk_range_get_value(GTK_RANGE(a->dev_slider)));
    g_key_file_set_integer(kf, "audio", "mic_slider", (int)gtk_range_get_value(GTK_RANGE(a->mic_slider)));
    g_key_file_set_boolean(kf, "audio", "mic_denoise", gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->mic_denoise)));
    g_key_file_set_boolean(kf, "audio", "mic_comp", gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->mic_comp)));
    g_key_file_set_boolean(kf, "audio", "limiter", gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->limiter)));
    g_key_file_set_boolean(kf, "audio", "duck_toggle", gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->duck_toggle)));
    g_key_file_set_boolean(kf, "audio", "countdown", gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->countdown)));
    char *ms = selected_mic_source(a);
    char *ds = selected_dev_source(a);
    if (combo_index(a->mic_device) == 0) { g_free(ms); ms = g_strdup(""); }
    if (combo_index(a->dev_device) == 0) { g_free(ds); ds = g_strdup(""); }
    g_key_file_set_string(kf, "audio", "mic_source", ms);
    g_key_file_set_string(kf, "audio", "device_source", ds);
    if (a->videos_dir) g_key_file_set_string(kf, "paths", "videos_dir", a->videos_dir);
    g_free(ms);
    g_free(ds);

    char *dir = g_build_filename(g_get_home_dir(), ".config", "abala-recorder", NULL);
    g_mkdir_with_parents(dir, 0755);
    char *path = settings_file_path();
    GError *err = NULL;
    if (!g_key_file_save_to_file(kf, path, &err)) {
        if (err) { fprintf(stderr, "settings save: %s\n", err->message); g_error_free(err); }
    }
    g_free(path);
    g_free(dir);
    g_key_file_free(kf);
}

static void set_combo_idx(GtkWidget *w, int idx, int max) {
    if (idx < 0) idx = 0;
    if (idx > max) idx = max;
    gtk_combo_box_set_active(GTK_COMBO_BOX(w), idx);
}

static void load_settings(App *a) {
    if (test_mode) return;
    char *path = settings_file_path();
    if (!g_file_test(path, G_FILE_TEST_EXISTS)) { g_free(path); return; }
    GKeyFile *kf = g_key_file_new();
    if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL)) {
        g_key_file_free(kf); g_free(path); return;
    }
    g_free(path);

    /* Block change handlers while restoring so enforce_compat does not
       overwrite choices mid-load. */
    GtkWidget *ws[] = {
        a->container, a->vcodec, a->resolution, a->fps, a->encoder, a->aformat,
        a->audio_src, a->rate_ctrl, a->preset, a->sample_rate, a->channels,
        a->bitrate, a->akbps, a->dev_slider, a->mic_slider, a->crf, a->gop,
        a->threads, a->bframes, a->custom_w, a->custom_h
    };
    for (size_t i = 0; i < sizeof(ws)/sizeof(ws[0]); i++)
        g_signal_handlers_block_by_func(ws[i], G_CALLBACK(on_any_changed), a);

    if (g_key_file_has_key(kf, "video", "container", NULL))
        set_combo_idx(a->container, g_key_file_get_integer(kf, "video", "container", NULL), NCONTAINER - 1);
    if (g_key_file_has_key(kf, "video", "vcodec", NULL))
        set_combo_idx(a->vcodec, g_key_file_get_integer(kf, "video", "vcodec", NULL), NVCODEC - 1);
    if (g_key_file_has_key(kf, "video", "resolution", NULL))
        set_combo_idx(a->resolution, g_key_file_get_integer(kf, "video", "resolution", NULL), NRES);
    if (g_key_file_has_key(kf, "video", "fps", NULL))
        set_combo_idx(a->fps, g_key_file_get_integer(kf, "video", "fps", NULL), NFPS - 1);
    if (g_key_file_has_key(kf, "video", "rate_ctrl", NULL))
        set_combo_idx(a->rate_ctrl, g_key_file_get_integer(kf, "video", "rate_ctrl", NULL), NRATE_CTRL - 1);
    if (g_key_file_has_key(kf, "video", "encoder", NULL))
        set_combo_idx(a->encoder, g_key_file_get_integer(kf, "video", "encoder", NULL), 1);
    if (g_key_file_has_key(kf, "video", "preset", NULL))
        set_combo_idx(a->preset, g_key_file_get_integer(kf, "video", "preset", NULL), NPRESET - 1);
    if (g_key_file_has_key(kf, "video", "bitrate", NULL))
        gtk_range_set_value(GTK_RANGE(a->bitrate), g_key_file_get_integer(kf, "video", "bitrate", NULL));
    if (g_key_file_has_key(kf, "video", "crf", NULL))
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(a->crf), g_key_file_get_integer(kf, "video", "crf", NULL));
    if (g_key_file_has_key(kf, "video", "gop", NULL))
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(a->gop), g_key_file_get_integer(kf, "video", "gop", NULL));
    if (g_key_file_has_key(kf, "video", "threads", NULL))
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(a->threads), g_key_file_get_integer(kf, "video", "threads", NULL));
    if (g_key_file_has_key(kf, "video", "bframes", NULL))
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(a->bframes), g_key_file_get_integer(kf, "video", "bframes", NULL));
    if (g_key_file_has_key(kf, "video", "custom_w", NULL))
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(a->custom_w), g_key_file_get_integer(kf, "video", "custom_w", NULL));
    if (g_key_file_has_key(kf, "video", "custom_h", NULL))
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(a->custom_h), g_key_file_get_integer(kf, "video", "custom_h", NULL));
    if (g_key_file_has_key(kf, "video", "zerolatency", NULL))
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->zerolatency), g_key_file_get_boolean(kf, "video", "zerolatency", NULL));

    if (g_key_file_has_key(kf, "audio", "aformat", NULL))
        set_combo_idx(a->aformat, g_key_file_get_integer(kf, "audio", "aformat", NULL), NAFORMAT - 1);
    if (g_key_file_has_key(kf, "audio", "akbps", NULL))
        gtk_range_set_value(GTK_RANGE(a->akbps), g_key_file_get_integer(kf, "audio", "akbps", NULL));
    if (g_key_file_has_key(kf, "audio", "sample_rate", NULL))
        set_combo_idx(a->sample_rate, g_key_file_get_integer(kf, "audio", "sample_rate", NULL), 1);
    if (g_key_file_has_key(kf, "audio", "channels", NULL))
        set_combo_idx(a->channels, g_key_file_get_integer(kf, "audio", "channels", NULL), 1);
    if (g_key_file_has_key(kf, "audio", "audio_src", NULL))
        set_combo_idx(a->audio_src, g_key_file_get_integer(kf, "audio", "audio_src", NULL), NASOURCE - 1);
    if (g_key_file_has_key(kf, "audio", "dev_slider", NULL))
        gtk_range_set_value(GTK_RANGE(a->dev_slider), g_key_file_get_integer(kf, "audio", "dev_slider", NULL));
    if (g_key_file_has_key(kf, "audio", "mic_slider", NULL))
        gtk_range_set_value(GTK_RANGE(a->mic_slider), g_key_file_get_integer(kf, "audio", "mic_slider", NULL));
    if (g_key_file_has_key(kf, "audio", "mic_denoise", NULL))
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->mic_denoise), g_key_file_get_boolean(kf, "audio", "mic_denoise", NULL));
    if (g_key_file_has_key(kf, "audio", "mic_comp", NULL))
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->mic_comp), g_key_file_get_boolean(kf, "audio", "mic_comp", NULL));
    if (g_key_file_has_key(kf, "audio", "limiter", NULL))
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->limiter), g_key_file_get_boolean(kf, "audio", "limiter", NULL));
    if (g_key_file_has_key(kf, "audio", "duck_toggle", NULL))
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->duck_toggle), g_key_file_get_boolean(kf, "audio", "duck_toggle", NULL));
    if (g_key_file_has_key(kf, "audio", "countdown", NULL))
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->countdown), g_key_file_get_boolean(kf, "audio", "countdown", NULL));

    if (g_key_file_has_key(kf, "audio", "mic_source", NULL)) {
        char *s = g_key_file_get_string(kf, "audio", "mic_source", NULL);
        int sel = 0, i = 1;
        for (GList *it = a->mic_srcs; it; it = it->next, i++)
            if (s && strcmp(s, (const char *)it->data) == 0) { sel = i; break; }
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->mic_device), sel);
        g_free(s);
    }
    if (g_key_file_has_key(kf, "audio", "device_source", NULL)) {
        char *s = g_key_file_get_string(kf, "audio", "device_source", NULL);
        int sel = 0, i = 0;
        for (GList *it = a->dev_srcs; it; it = it->next, i++)
            if (s && strcmp(s, (const char *)it->data) == 0) { sel = i + 1; break; }
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->dev_device), sel);
        g_free(s);
    }
    if (g_key_file_has_key(kf, "paths", "videos_dir", NULL)) {
        char *vd = g_key_file_get_string(kf, "paths", "videos_dir", NULL);
        if (vd && *vd && g_file_test(vd, G_FILE_TEST_IS_DIR)) {
            g_free(a->videos_dir);
            a->videos_dir = g_strdup(vd);
        }
        g_free(vd);
    }

    for (size_t i = 0; i < sizeof(ws)/sizeof(ws[0]); i++)
        g_signal_handlers_unblock_by_func(ws[i], G_CALLBACK(on_any_changed), a);
    g_key_file_free(kf);
    update_info(a);
}

static void on_choose_folder(GtkWidget *w, gpointer data) {
    (void)w;
    App *a = (App *)data;
    GtkWidget *dlg = gtk_file_chooser_dialog_new("Choose recordings folder",
        GTK_WINDOW(a->window), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancel", GTK_RESPONSE_CANCEL, "_Select", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), a->videos_dir);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char *f = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (f && g_file_test(f, G_FILE_TEST_IS_DIR)) {
            g_free(a->videos_dir);
            a->videos_dir = g_strdup(f);
            gtk_label_set_text(GTK_LABEL(a->path_label), a->videos_dir);
            set_status(a, "Output folder updated");
            save_settings(a);
        }
        g_free(f);
    }
    gtk_widget_destroy(dlg);
}

static void on_refresh_devs(GtkWidget *w, gpointer data) {
    (void)w;
    App *a = (App *)data;
    populate_audio_devices(a);
}

static gboolean poll_segment_cb(gpointer data);
static void on_segment_closed(App *a);
static void close_segment_files(App *a);

/* ---------- Native Dynamic Island recording indicator ----------
   Denial's shell (screenRecordingProvider in libapp.so) watches
   $XDG_RUNTIME_DIR/screen-record via inotify and checks the live PID inside.
   Abala runs `screen-record.real capture`, which intentionally skips the
   native toggle state file, so we publish a tiny dedicated helper process
   (never the main GTK process) holding screen-record.lock and whose PID is
   written to $XDG_RUNTIME_DIR/screen-record ONLY while actively recording.
   - Helper unlinks state file on SIGTERM/SIGHUP/SIGINT or parent death
     (PR_SET_PDEATHSIG + parent PID check).
   - External SIGINT (e.g. system `screen-record toggle` / QS tile) forwards
     SIGUSR1 to the app main loop -> clean on_stop() so video is muxed/saved.
   - island_helper_stop only unlinks the state file if its content still equals
     our helper's PID, so it can never clobber a native recorder's state. */

static const char *island_state_path(void) {
    const char *rdir = g_getenv("XDG_RUNTIME_DIR");
    if (!rdir || !*rdir) rdir = "/run/user/1000";
    static char buf[512];
    g_snprintf(buf, sizeof(buf), "%s/screen-record", rdir);
    return buf;
}

static const char *island_lock_path(void) {
    const char *rdir = g_getenv("XDG_RUNTIME_DIR");
    if (!rdir || !*rdir) rdir = "/run/user/1000";
    static char buf[512];
    g_snprintf(buf, sizeof(buf), "%s/screen-record.lock", rdir);
    return buf;
}

static long parse_pid_buf(const char *b, ssize_t n) {
    if (n <= 0) return 0;
    ssize_t i = 0;
    while (i < n && (b[i] == ' ' || b[i] == '\t' || b[i] == '\n')) i++;
    long v = 0;
    int any = 0;
    while (i < n && b[i] >= '0' && b[i] <= '9') {
        v = v * 10 + (b[i] - '0');
        if (v > 100000000L) return 0;
        i++;
        any = 1;
    }
    return any ? v : 0;
}

static pid_t island_read_pid(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char b[32];
    ssize_t n = read(fd, b, sizeof(b));
    close(fd);
    return (pid_t)parse_pid_buf(b, n);
}

/* Async-signal-safe: only unlink if file still holds our own PID. */
static void island_child_unlink_own(void) {
    int fd = open(g_island_state, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char b[32];
    ssize_t n = read(fd, b, sizeof(b));
    close(fd);
    if (parse_pid_buf(b, n) == (long)getpid()) unlink(g_island_state);
}

static void island_child_sig(int sig) {
    island_child_unlink_own();
    if (sig == SIGINT && g_island_parent_pid > 0)
        kill((pid_t)g_island_parent_pid, SIGUSR1);
    _exit(0);
}

static void island_helper_child(size_t argv_span) __attribute__((noreturn));
static void island_helper_child(size_t argv_span) {
    pid_t parent = (pid_t)g_island_parent_pid;
    prctl(PR_SET_PDEATHSIG, SIGTERM, 0UL, 0UL, 0UL);
    if (getppid() != parent) _exit(0);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = island_child_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigset_t unb;
    sigemptyset(&unb);
    sigaddset(&unb, SIGTERM);
    sigaddset(&unb, SIGINT);
    sigaddset(&unb, SIGHUP);
    sigprocmask(SIG_UNBLOCK, &unb, NULL);

    prctl(PR_SET_NAME, "screen-record", 0UL, 0UL, 0UL);
    if (g_main_argv && g_main_argv[0] && argv_span >= 14) {
        memset(g_main_argv[0], 0, argv_span);
        memcpy(g_main_argv[0], "screen-record", 13);
    }

    int lfd = open(g_island_lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lfd >= 0) (void)flock(lfd, LOCK_EX | LOCK_NB);

    int fd = open(g_island_state, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        char b[24], tmp[16];
        int n = 0, ti = 0;
        long v = (long)getpid();
        do { tmp[ti++] = (char)('0' + (v % 10)); v /= 10; } while (v > 0 && ti < 15);
        while (ti > 0 && n < 23) b[n++] = tmp[--ti];
        ssize_t w = write(fd, b, (size_t)n);
        (void)w;
        close(fd);
    }

    for (;;) {
        sleep(2);
        if (getppid() != parent) {
            island_child_unlink_own();
            _exit(0);
        }
    }
}

static void island_helper_start(App *a) {
    if (a->island_helper_pid > 0) {
        int st = 0;
        pid_t hp = (pid_t)a->island_helper_pid;
        pid_t r = waitpid(hp, &st, WNOHANG);
        if (r == 0 && island_read_pid(island_state_path()) == hp)
            return; /* already published and live */
        a->island_helper_pid = 0;
        a->island_state_pid = 0;
    }

    /* Never clobber a live native screen-record session that we don't own. */
    const char *sp = island_state_path();
    if (access(sp, F_OK) == 0) {
        pid_t ex = island_read_pid(sp);
        if (ex > 0 && kill(ex, 0) == 0) return;
    }

    g_snprintf(g_island_state, sizeof(g_island_state), "%s", sp);
    g_snprintf(g_island_lock, sizeof(g_island_lock), "%s", island_lock_path());
    g_island_parent_pid = (volatile sig_atomic_t)getpid();

    size_t span = 0;
    if (g_main_argv && g_main_argc > 0 && g_main_argv[0]) {
        char *endp = g_main_argv[g_main_argc - 1] +
                     strlen(g_main_argv[g_main_argc - 1]) + 1;
        if (endp > g_main_argv[0]) span = (size_t)(endp - g_main_argv[0]);
        if (span > 32768) span = 32768;
    }

    pid_t pid = fork();
    if (pid == 0) {
        island_helper_child(span);
        _exit(0);
    }
    if (pid < 0) return;

    a->island_helper_pid = (GPid)pid;
    a->island_state_pid = (int)pid;
    for (int i = 0; i < 30; i++) {
        if (island_read_pid(sp) == pid) return;
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) break;
        usleep(5000);
    }
    if (island_read_pid(sp) != pid) island_helper_stop(a);
}

static void island_helper_stop(App *a) {
    pid_t saved = (pid_t)a->island_state_pid;
    a->island_state_pid = 0;
    if (a->island_helper_pid > 0) {
        pid_t hp = (pid_t)a->island_helper_pid;
        a->island_helper_pid = 0;
        kill(hp, SIGTERM);
        gint64 end = now_us() + 400000;
        gboolean reaped = FALSE;
        while (now_us() < end) {
            int st = 0;
            pid_t r = waitpid(hp, &st, WNOHANG);
            if (r == hp || (r < 0 && errno == ECHILD)) { reaped = TRUE; break; }
            usleep(5000);
        }
        if (!reaped) {
            kill(hp, SIGKILL);
            for (int i = 0; i < 20; i++) {
                int st = 0;
                pid_t r = waitpid(hp, &st, WNOHANG);
                if (r == hp || (r < 0 && errno == ECHILD)) break;
                usleep(5000);
            }
        }
    }
    if (saved > 0) {
        const char *sp = island_state_path();
        if (island_read_pid(sp) == saved) unlink(sp);
    }
}

static void island_show(App *a) {
    if (test_mode && !island_live_test) return;
    island_helper_start(a);
}

static void island_hide(App *a) {
    if (test_mode && !island_live_test) return;
    island_helper_stop(a);
}

static void island_sync(App *a) {
    if (!is_denial_platform()) return;
    gboolean active = (island_live_test || !test_mode) &&
                      a->recording && !a->paused && !a->pausing &&
                      !a->saving && !a->cleaned_up && a->pid > 0;
    if (active) island_show(a);
    else island_hide(a);
}

static gboolean on_island_stop_signal(gpointer data) {
    App *a = (App *)data;
    if (!test_mode && !a->cleaned_up && a->recording && !a->saving)
        on_stop(a);
    return G_SOURCE_CONTINUE;
}

/* Start a fresh capture segment (used for first start and every Resume).
   Clean pts=0 and leading keyframe per segment; pauses simply close segments
   with SIGINT so 0 capture processes run while paused. */
static void start_segment(App *a) {
    int w = 0, h = 0, fi = combo_index(a->fps);
    const char *rname = NULL;
    eff_resolution(a, &w, &h, &rname);
    int ci = combo_index(a->container);
    int si = combo_index(a->audio_src);
    g_free(a->current_seg);
    a->current_seg = g_strdup_printf("%s/.abala-seg-%d-%d.%s",
                                     a->videos_dir, (int)getpid(), ++a->seg_index,
                                     CONTAINERS[ci]);
    unlink(a->current_seg);

    wake_screen();
    ss_inhibit_acquire(a);
    write_profile(a, a->current_seg);
    if (si == 2 || si == 3) {
        char *msrc = selected_mic_source(a);
        if (mic_source_needs_adc(msrc)) mic_adc_acquire(a);
        g_free(msrc);
    }
    if (!a->duck_toggle || gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->duck_toggle)))
        begin_duck(a, si,
                   (int)gtk_range_get_value(GTK_RANGE(a->dev_slider)),
                   (int)gtk_range_get_value(GTK_RANGE(a->mic_slider)));

    char size[64], fps[32];
    if (is_denial_platform()) g_snprintf(size, sizeof(size), "%d", w);
    else g_snprintf(size, sizeof(size), "%dx%d", w, h);
    g_snprintf(fps, sizeof(fps), "%d", FPS_OPTIONS[fi]);
    char *argv[] = {
        (char *)capture_bin(), "capture", "--size", size, "--fps", fps, "--",
        "-hide_banner", "-loglevel", "warning", "-y", a->current_seg, NULL
    };

    a->log_fd = open(log_path(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
        if (a->log_fd >= 0) {
            dup2(a->log_fd, STDOUT_FILENO);
            dup2(a->log_fd, STDERR_FILENO);
            close(a->log_fd);
        }
        const char *oldpath = getenv("PATH");
        char newpath[4096];
        g_snprintf(newpath, sizeof(newpath), "%s:%s%s%s",
                   lib_dir(), home_sub(".local/bin"), oldpath ? ":" : "",
                   oldpath ? oldpath : "/usr/local/bin:/usr/bin");
        setenv("PATH", newpath, 1);
        setsid();
        if (is_denial_platform()) {
            cpu_set_t cpus;
            CPU_ZERO(&cpus);
            for (int c = 0; c < 8; c++) CPU_SET(c, &cpus);
            sched_setaffinity(0, sizeof(cpus), &cpus);
        }
        execv(capture_bin(), argv);
        _exit(127);
    }
    if (pid < 0) {
        char buf[160];
        g_snprintf(buf, sizeof(buf), "Failed to start: %s", g_strerror(errno));
        set_status(a, buf);
        if (a->log_fd >= 0) { close(a->log_fd); a->log_fd = -1; }
        restore_duck(a);
        mic_adc_release(a);
        ss_inhibit_release(a);
        unlink(profile_path());
        unlink(a->current_seg);
        g_free(a->current_seg); a->current_seg = NULL;
        a->recording = FALSE;
        if (a->segments) {
            a->paused = TRUE;
            set_status(a, "Paused (segment start failed; Resume or Stop)");
            gtk_button_set_label(GTK_BUTTON(a->pause_btn), "Resume");
            gtk_widget_set_sensitive(a->pause_btn, TRUE);
            gtk_widget_set_sensitive(a->rec_btn, TRUE);
        } else {
            a->paused = FALSE;
            finish_capture_ui(a);
        }
        return;
    }
    a->pid = (GPid)pid;
    a->cap_sid = (GPid)pid;
    a->ffmpeg_pid = 0;
    a->recording = TRUE;
    a->paused = FALSE;
    a->pausing = FALSE;
    a->start_us = now_us();
    a->finish_deadline_us = now_us() + 15 * G_USEC_PER_SEC;
    a->last_seg_size = -1;
    a->stable_checks = 0;
    island_sync(a);

    set_session_locked(a, TRUE);
    set_status(a, "Recording...");
    gtk_button_set_label(GTK_BUTTON(a->rec_btn), "Stop and save");
    gtk_widget_set_sensitive(a->rec_btn, TRUE);
    gtk_button_set_label(GTK_BUTTON(a->pause_btn), "Pause");
    gtk_widget_set_sensitive(a->pause_btn, TRUE);
    if (a->out_path) gtk_label_set_text(GTK_LABEL(a->path_label), a->out_path);
    update_timer(a);
    if (!a->timer_src) a->timer_src = g_timeout_add(200, update_timer, a);
    if (!a->seg_poll_src) a->seg_poll_src = g_timeout_add(100, poll_segment_cb, a);
}

static void begin_capture(App *a) {
    int ci = combo_index(a->container);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char stamp[64];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H.%M.%S", &tm);
    char base[1024];
    g_snprintf(base, sizeof(base), "%s/Abala recording %s.%s",
               a->videos_dir, stamp, CONTAINERS[ci]);
    int suffix = 1;
    while (access(base, F_OK) == 0 && suffix < 100) {
        g_snprintf(base, sizeof(base), "%s/Abala recording %s-%d.%s",
                   a->videos_dir, stamp, suffix++, CONTAINERS[ci]);
    }
    g_free(a->out_path);
    a->out_path = g_strdup(base);
    a->segments = NULL;
    a->seg_index = 0;
    a->accum_us = 0;
    a->ui_done = FALSE;
    a->saving = FALSE;
    a->cleaned_up = FALSE;
    gtk_label_set_text(GTK_LABEL(a->timer), "00:00.0");
    save_settings(a);
    start_segment(a);
}

static gboolean update_timer(gpointer data) {
    App *a = (App *)data;
    gint64 active = a->accum_us;
    if (a->recording && !a->paused && a->start_us > 0)
        active += now_us() - a->start_us;
    double sec = MAX(0.0, (double)active / 1e6);
    char buf[64];
    g_snprintf(buf, sizeof(buf), "%02d:%02d.%01d%s",
               (int)(sec / 60), (int)sec % 60, (int)((sec * 10)) % 10,
               (a->paused || a->pausing) ? "  (paused)" : "");
    gtk_label_set_text(GTK_LABEL(a->timer), buf);
    poll_levels(a);
    island_sync(a);
    if (session_active(a) && !a->saving) return G_SOURCE_CONTINUE;
    a->timer_src = 0;
    return G_SOURCE_REMOVE;
}

static gboolean on_countdown(gpointer data) {
    App *a = (App *)data;
    a->countdown_left--;
    if (a->countdown_left > 0) {
        char buf[64];
        g_snprintf(buf, sizeof(buf), "Starting in %d...", a->countdown_left);
        set_status(a, buf);
        return G_SOURCE_CONTINUE;
    }
    a->countdown_src = 0;
    begin_capture(a);
    return G_SOURCE_REMOVE;
}

static void on_record_clicked(GtkWidget *w, gpointer data) {
    (void)w;
    App *a = (App *)data;
    if (a->saving || a->cleaned_up) return;
    if (session_active(a)) {
        on_stop(a);
        return;
    }
    if (a->pid || a->countdown_src) return;
    if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->countdown))) {
        a->countdown_left = 3;
        set_status(a, "Starting in 3...");
        a->countdown_src = g_timeout_add_seconds(1, on_countdown, a);
    } else {
        begin_capture(a);
    }
}

static void on_pause_clicked(GtkWidget *w, gpointer data) {
    (void)w;
    App *a = (App *)data;
    if (a->saving || a->cleaned_up) return;
    if (!a->paused) {
        if (!a->recording || a->pausing || a->pid <= 0 || !a->current_seg) return;
        a->accum_us += now_us() - a->start_us;
        a->recording = FALSE;
        a->pausing = TRUE;
        a->paused = TRUE;
        set_status(a, "Pausing...");
        gtk_button_set_label(GTK_BUTTON(a->pause_btn), "Pause");
        gtk_widget_set_sensitive(a->pause_btn, FALSE);
        kill(a->pid, SIGINT);
        a->finish_deadline_us = now_us() + 15 * G_USEC_PER_SEC;
        a->last_seg_size = -1;
        a->stable_checks = 0;
        update_timer(a);
        if (!a->seg_poll_src) a->seg_poll_src = g_timeout_add(100, poll_segment_cb, a);
    } else {
        start_segment(a);
    }
    island_sync(a);
}

static void on_stop(App *a) {
    if (a->saving || !session_active(a)) return;
    a->saving = TRUE;
    if (a->recording) {
        a->accum_us += now_us() - a->start_us;
        a->recording = FALSE;
    }
    a->paused = FALSE;
    island_sync(a);
    set_status(a, "Saving...");
    gtk_widget_set_sensitive(a->pause_btn, FALSE);
    gtk_widget_set_sensitive(a->rec_btn, FALSE);
    if (a->timer_src) { g_source_remove(a->timer_src); a->timer_src = 0; }
    double sec = MAX(0.0, (double)a->accum_us / 1e6);
    char tbuf[64];
    g_snprintf(tbuf, sizeof(tbuf), "%02d:%02d.%01d",
               (int)(sec / 60), (int)sec % 60, (int)((sec * 10)) % 10);
    gtk_label_set_text(GTK_LABEL(a->timer), tbuf);

    if (a->current_seg) {
        if (a->pid > 0) {
            kill(a->pid, SIGINT);
            a->finish_deadline_us = now_us() + 15 * G_USEC_PER_SEC;
        } else {
            a->finish_deadline_us = MIN(a->finish_deadline_us,
                                        now_us() + 15 * G_USEC_PER_SEC);
        }
        a->pausing = TRUE;
        a->last_seg_size = -1;
        a->stable_checks = 0;
        if (!a->seg_poll_src) a->seg_poll_src = g_timeout_add(100, poll_segment_cb, a);
    } else {
        finish_capture_ui(a);
    }
}

static void close_segment_files(App *a) {
    ss_inhibit_release(a);
    if (a->log_fd >= 0) { close(a->log_fd); a->log_fd = -1; }
    restore_duck(a);
    mic_adc_release(a);
    unlink(profile_path());
    a->pid = 0;
    a->ffmpeg_pid = 0;
    a->recording = FALSE;
    a->pausing = FALSE;
    island_sync(a);
    if (a->current_seg) {
        struct stat st;
        if (stat(a->current_seg, &st) == 0 && st.st_size >= 256) {
            a->segments = g_list_append(a->segments, g_strdup(a->current_seg));
        } else {
            fprintf(stderr, "segment discarded (missing/too small): %s\n",
                    a->current_seg);
            unlink(a->current_seg);
        }
        g_free(a->current_seg);
        a->current_seg = NULL;
    }
}

static gboolean run_remux(char **argv) {
    char *serr = NULL;
    gint status = 0;
    GError *err = NULL;
    gboolean ok = g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH,
                               NULL, NULL, NULL, &serr, &status, &err);
    if (err) { fprintf(stderr, "remux spawn error: %s\n", err->message); g_error_free(err); }
    if (serr && *serr) fprintf(stderr, "remux stderr: %s\n", serr);
    g_free(serr);
    return ok && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* Stream-copy segments into the selected container (concat demuxer handles
   multiple active intervals without timestamp gaps or duplicate DTS). */
static gboolean assemble_output(App *a) {
    if (!a->out_path) return FALSE;
    GList *l = a->segments;
    while (l) {
        GList *next = l->next;
        char *p = (char *)l->data;
        struct stat st;
        if (!p || stat(p, &st) != 0 || st.st_size < 256) {
            if (p) { unlink(p); g_free(p); }
            a->segments = g_list_delete_link(a->segments, l);
        }
        l = next;
    }

    int n = g_list_length(a->segments);
    gboolean ok = FALSE;
    const char *out_ext = strrchr(a->out_path, '.');
    out_ext = out_ext ? out_ext + 1 : "mp4";
    gboolean fast = (strcmp(out_ext, "mp4") == 0 || strcmp(out_ext, "mov") == 0);

    if (n == 1) {
        const char *seg = (const char *)a->segments->data;
        if (rename(seg, a->out_path) == 0) {
            ok = TRUE;
        } else {
            char *argv[14]; int i = 0;
            argv[i++] = (char *)ffmpeg_bin();
            argv[i++] = "-v"; argv[i++] = "error";
            argv[i++] = "-i"; argv[i++] = (char *)seg;
            argv[i++] = "-c"; argv[i++] = "copy";
            if (fast) { argv[i++] = "-movflags"; argv[i++] = "+faststart"; }
            argv[i++] = "-y"; argv[i++] = a->out_path;
            argv[i] = NULL;
            ok = run_remux(argv);
        }
    } else if (n > 1) {
        char *list = g_strdup_printf("%s/.abala-concat-%d.txt",
                                     a->videos_dir, (int)getpid());
        FILE *f = fopen(list, "w");
        if (f) {
            for (GList *it = a->segments; it; it = it->next)
                fprintf(f, "file '%s'\n", (char *)it->data);
            fclose(f);
            char *argv[18]; int i = 0;
            argv[i++] = (char *)ffmpeg_bin();
            argv[i++] = "-v"; argv[i++] = "error";
            argv[i++] = "-f"; argv[i++] = "concat";
            argv[i++] = "-safe"; argv[i++] = "0";
            argv[i++] = "-i"; argv[i++] = list;
            argv[i++] = "-c"; argv[i++] = "copy";
            if (fast) { argv[i++] = "-movflags"; argv[i++] = "+faststart"; }
            argv[i++] = "-y"; argv[i++] = a->out_path;
            argv[i] = NULL;
            ok = run_remux(argv);
        }
        unlink(list);
        g_free(list);
    }

    for (GList *it = a->segments; it; it = it->next) {
        unlink((char *)it->data);
        g_free(it->data);
    }
    g_list_free(a->segments);
    a->segments = NULL;
    return ok;
}

static void finish_capture_ui(App *a) {
    island_hide(a);
    if (a->ui_done) return;
    a->ui_done = TRUE;
    poll_levels(a);
    if (a->timer_src) { g_source_remove(a->timer_src); a->timer_src = 0; }
    if (a->seg_poll_src) { g_source_remove(a->seg_poll_src); a->seg_poll_src = 0; }
    close_segment_files(a);
    gboolean ok = assemble_output(a);
    struct stat st;
    if (ok && a->out_path && stat(a->out_path, &st) == 0 && st.st_size > 0) {
        char buf[128];
        g_snprintf(buf, sizeof(buf), "Saved: %.1f MB", (double)st.st_size / 1048576.0);
        set_status(a, buf);
    } else {
        if (a->out_path) unlink(a->out_path);
        set_status(a, "Stopped - no data (see recorder log)");
    }
    a->recording = FALSE;
    a->paused = FALSE;
    a->pausing = FALSE;
    a->saving = FALSE;
    a->pid = 0;
    a->ffmpeg_pid = 0;
    a->cap_sid = 0;
    a->accum_us = 0;
    a->start_us = 0;
    set_session_locked(a, FALSE);
    enforce_compat(a);
    gtk_widget_set_sensitive(a->rec_btn, TRUE);
    gtk_widget_set_sensitive(a->pause_btn, FALSE);
    gtk_button_set_label(GTK_BUTTON(a->rec_btn), "Start recording");
    gtk_button_set_label(GTK_BUTTON(a->pause_btn), "Pause");
    g_free(a->out_path); a->out_path = NULL;
}

static void on_segment_closed(App *a) {
    close_segment_files(a);
    if (a->saving) {
        finish_capture_ui(a);
        return;
    }
    if (a->paused) {
        set_status(a, "Paused");
        gtk_button_set_label(GTK_BUTTON(a->pause_btn), "Resume");
        gtk_widget_set_sensitive(a->pause_btn, TRUE);
        gtk_widget_set_sensitive(a->rec_btn, TRUE);
        update_timer(a);
        return;
    }
    /* Capture process ended on its own (e.g. screen powered off): keep data. */
    fprintf(stderr, "capture segment ended unexpectedly; preserving segments\n");
    if (a->segments) {
        a->paused = TRUE;
        set_status(a, "Paused (capture ended; Resume or Stop)");
        gtk_button_set_label(GTK_BUTTON(a->pause_btn), "Resume");
        gtk_widget_set_sensitive(a->pause_btn, TRUE);
        gtk_widget_set_sensitive(a->rec_btn, TRUE);
    } else {
        finish_capture_ui(a);
    }
}

/* Single non-blocking poll source: reaps screen-record.real and detects when
   the whole capture session (including ffmpeg trailer write) has finished. */
static gboolean poll_segment_cb(gpointer data) {
    App *a = (App *)data;
    if (a->cleaned_up || !a->current_seg) {
        a->seg_poll_src = 0;
        return G_SOURCE_REMOVE;
    }

    if (a->pid > 0) {
        int st = 0;
        pid_t r = waitpid(a->pid, &st, WNOHANG);
        if (r == a->pid || (r < 0 && errno == ECHILD)) {
            a->pid = 0;
            a->ffmpeg_pid = 0;
        }
    }

    if (a->pid > 0 && !a->pausing && !a->saving && a->recording)
        return G_SOURCE_CONTINUE;

    gboolean live = a->cap_sid > 0 && session_procs(a->cap_sid, 0);
    if (live) {
        if (now_us() < a->finish_deadline_us) {
            a->stable_checks = 0;
            return G_SOURCE_CONTINUE;
        }
        if (now_us() < a->finish_deadline_us + 5 * G_USEC_PER_SEC) {
            /* Close raw pipe so ffmpeg sees clean EOF and writes trailer. */
            session_recorders_only(a->cap_sid, SIGKILL);
            if (a->pid > 0) { int st; waitpid(a->pid, &st, WNOHANG); a->pid = 0; }
            return G_SOURCE_CONTINUE;
        }
        session_procs(a->cap_sid, SIGKILL);
        if (a->cap_sid > 0) kill(-a->cap_sid, SIGKILL);
        if (a->pid > 0) { int st; waitpid(a->pid, &st, WNOHANG); a->pid = 0; }
    }

    struct stat st;
    long sz = (stat(a->current_seg, &st) == 0) ? (long)st.st_size : -1;
    if (sz > 0 && sz == a->last_seg_size) a->stable_checks++;
    else a->stable_checks = 0;
    a->last_seg_size = sz;
    if (a->stable_checks >= 2 || now_us() > a->finish_deadline_us + 5 * G_USEC_PER_SEC) {
        on_segment_closed(a);
        if (!a->seg_poll_src) return G_SOURCE_REMOVE;
        if (!a->current_seg) { a->seg_poll_src = 0; return G_SOURCE_REMOVE; }
    }
    return G_SOURCE_CONTINUE;
}

/* Stop any active capture synchronously, restore audio/profile state, and save
   recorded segments.  Safe from Exit button, window close, or post-gtk_main. */
static void cleanup_on_exit(App *a) {
    island_hide(a);
    if (a->cleaned_up) return;
    a->cleaned_up = TRUE;
    if (a->timer_src) { g_source_remove(a->timer_src); a->timer_src = 0; }
    if (a->countdown_src) { g_source_remove(a->countdown_src); a->countdown_src = 0; }
    if (a->theme_src) { g_source_remove(a->theme_src); a->theme_src = 0; }
    if (a->seg_poll_src) { g_source_remove(a->seg_poll_src); a->seg_poll_src = 0; }
    if (a->island_sig_src) { g_source_remove(a->island_sig_src); a->island_sig_src = 0; }
    if (a->portal) {
        g_signal_handlers_disconnect_by_func(a->portal, G_CALLBACK(on_portal_signal), a);
        g_object_unref(a->portal);
        a->portal = NULL;
    }
    if (a->gs_interface) {
        g_signal_handlers_disconnect_by_func(a->gs_interface, G_CALLBACK(on_gs_changed), a);
        g_object_unref(a->gs_interface);
        a->gs_interface = NULL;
    }

    gboolean active = session_active(a) || a->segments != NULL || a->current_seg != NULL;
    if (active) {
        a->saving = TRUE;
        if (a->current_seg) {
            if (a->recording) {
                a->accum_us += now_us() - a->start_us;
                a->recording = FALSE;
            }
            if (a->pid > 0) kill(a->pid, SIGINT);
            gint64 deadline = now_us() + 6 * G_USEC_PER_SEC;
            while (a->cap_sid > 0 && session_procs(a->cap_sid, 0) &&
                   now_us() < deadline) {
                if (a->pid > 0) { int st; waitpid(a->pid, &st, WNOHANG); }
                usleep(50000);
            }
            if (a->cap_sid > 0 && session_procs(a->cap_sid, 0)) {
                session_recorders_only(a->cap_sid, SIGKILL);
                gint64 d2 = now_us() + 4 * G_USEC_PER_SEC;
                while (session_procs(a->cap_sid, 0) && now_us() < d2) usleep(50000);
            }
            if (a->cap_sid > 0 && session_procs(a->cap_sid, 0)) {
                session_procs(a->cap_sid, SIGKILL);
                kill(-a->cap_sid, SIGKILL);
                usleep(100000);
            }
            if (a->pid > 0) {
                for (int i = 0; i < 20; i++) {
                    int st = 0;
                    pid_t r = waitpid(a->pid, &st, WNOHANG);
                    if (r == a->pid || (r < 0 && errno == ECHILD)) break;
                    usleep(25000);
                }
            }
        }
        a->paused = FALSE;
        a->pausing = FALSE;
        a->pid = 0;
        close_segment_files(a);
        a->ui_done = FALSE;
        finish_capture_ui(a);
    }
    restore_duck(a);
    mic_adc_release(a);
    ss_inhibit_release(a);
    unlink(profile_path());
    save_settings(a);
}

static void on_exit_clicked(GtkWidget *w, gpointer data) {
    (void)w;
    App *a = (App *)data;
    cleanup_on_exit(a);
    gtk_main_quit();
}

static gboolean on_window_delete(GtkWidget *w, GdkEvent *e, gpointer data) {
    (void)w; (void)e;
    cleanup_on_exit((App *)data);
    return FALSE; /* let GTK emit destroy -> gtk_main_quit */
}

/* If an earlier session crashed while ducking, restore exact saved volume. */
static void recover_stale_duck(void) {
    char *s = read_file(restore_path(), NULL);
    if (!s) return;
    char sink[256] = {0};
    int raw = -1;
    if (sscanf(s, "%255s %d", sink, &raw) == 2 &&
        is_media_sink(sink) && raw >= 0 && raw <= 262144) {
        char val[32];
        g_snprintf(val, sizeof(val), "%d", raw);
        g_spawn_sync(NULL, (char *[]){pactl_bin(), "set-sink-volume", sink, val, NULL},
                     NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                     NULL, NULL, NULL, NULL, NULL, NULL);
    }
    g_free(s);
    unlink(restore_path());
}

static void on_open_folder(GtkWidget *w, gpointer data) {
    (void)w;
    App *a = (App *)data;
    char *uri = g_filename_to_uri(a->videos_dir, NULL, NULL);
    if (uri) {
        GError *err = NULL;
        gtk_show_uri_on_window(GTK_WINDOW(a->window), uri, GDK_CURRENT_TIME, &err);
        if (err) {
            char buf[256];
            g_snprintf(buf, sizeof(buf), "Could not open folder: %s", err->message);
            set_status(a, buf);
            g_error_free(err);
        }
        g_free(uri);
    }
}

/* ---------- UI construction ---------- */

static GtkWidget *label(const char *text, const char *cls) {
    GtkWidget *l = gtk_label_new(text);
    gtk_widget_set_halign(l, GTK_ALIGN_START);
    if (cls) {
        gtk_style_context_add_class(gtk_widget_get_style_context(l), cls);
        if (strcmp(cls, "muted") == 0 || strcmp(cls, "hint") == 0) {
            gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
            gtk_label_set_max_width_chars(GTK_LABEL(l), 42);
        }
    }
    return l;
}

static GtkWidget *card_new(void) {
    GtkWidget *c = gtk_box_new(GTK_ORIENTATION_VERTICAL, 7);
    gtk_style_context_add_class(gtk_widget_get_style_context(c), "card");
    return c;
}

static GtkWidget *combo_new(const char *const *items, int count, int active) {
    GtkWidget *cb = gtk_combo_box_text_new();
    for (int i = 0; i < count; i++)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(cb), items[i]);
    gtk_combo_box_set_active(GTK_COMBO_BOX(cb), active);
    return cb;
}

static void on_tab_clicked(GtkWidget *w, gpointer data);

static void sync_tab_buttons(App *a, int target) {
    for (int i = 0; i < 3; i++) {
        g_signal_handlers_block_by_func(a->tab_btn[i],
                                        G_CALLBACK(on_tab_clicked), a);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->tab_btn[i]), i == target);
        g_signal_handlers_unblock_by_func(a->tab_btn[i],
                                          G_CALLBACK(on_tab_clicked), a);
    }
}

static void on_tab_clicked(GtkWidget *w, gpointer data) {
    App *a = (App *)data;
    int target = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "tab"));
    gboolean forward = target > a->active_tab;
    a->active_tab = target;
    sync_tab_buttons(a, target);
    if (a->stack) {
        gtk_stack_set_transition_type(GTK_STACK(a->stack),
            forward ? GTK_STACK_TRANSITION_TYPE_SLIDE_LEFT
                    : GTK_STACK_TRANSITION_TYPE_SLIDE_RIGHT);
        gtk_stack_set_visible_child_name(GTK_STACK(a->stack),
            target == 0 ? "record" : target == 1 ? "options" : "about");
    }
}

static void build_ui(App *a) {
    a->videos_dir = videos_dir();
    a->log_fd = -1;
    recover_stale_duck();
    recover_stale_mic();
    read_accent(a);
    read_theme(a);

    a->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(a->window), "Abala Recorder");
    int mw = 494, mh = 1097;
    GdkDisplay *gdpy = gdk_display_get_default();
    if (gdpy) {
        GdkMonitor *mon = gdk_display_get_primary_monitor(gdpy);
        if (!mon) mon = gdk_display_get_monitor(gdpy, 0);
        if (mon) {
            GdkRectangle mr;
            gdk_monitor_get_geometry(mon, &mr);
            if (mr.width > 200) mw = mr.width;
            if (mr.height > 400) mh = mr.height;
        }
    }
    int win_w = MIN(468, mw - 16);
    int win_h = MIN(880, mh - 110);
    if (win_w < 360) win_w = 360;
    if (win_h < 620) win_h = 620;
    gtk_window_set_default_size(GTK_WINDOW(a->window), win_w, win_h);
    gtk_window_set_position(GTK_WINDOW(a->window), GTK_WIN_POS_CENTER);
    gtk_container_set_border_width(GTK_CONTAINER(a->window), 8);
    g_object_set_data(G_OBJECT(a->window), "app", a);
    g_signal_connect(a->window, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    g_signal_connect(a->window, "delete-event", G_CALLBACK(on_window_delete), a);
    g_signal_connect(a->window, "draw", G_CALLBACK(on_draw), NULL);
    GdkScreen *screen = gtk_widget_get_screen(a->window);
    GdkVisual *visual = gdk_screen_get_rgba_visual(screen);
    if (visual) {
        gtk_widget_set_visual(a->window, visual);
        gtk_widget_set_app_paintable(a->window, TRUE);
    }
    apply_css(a);
    prepare_glass_backdrop(a);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_add(GTK_CONTAINER(a->window), root);
    GSettingsSchema *gs_schema = g_settings_schema_source_lookup(
        g_settings_schema_source_get_default(), "org.gnome.desktop.interface", TRUE);
    a->gs_interface = gs_schema ? g_settings_new_full(gs_schema, NULL, NULL) : NULL;
    if (gs_schema) g_settings_schema_unref(gs_schema);
    if (a->gs_interface)
        g_signal_connect(a->gs_interface, "changed", G_CALLBACK(on_gs_changed), a);
    portal_ensure(a);
    GtkWidget *glass = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(glass), "glass");
    gtk_box_pack_start(GTK_BOX(root), glass, TRUE, TRUE, 0);

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(glass), header, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(header), label("Abala Recorder", "title"), TRUE, FALSE, 0);
    a->timer = label("00:00.0", "muted");
    gtk_widget_set_halign(a->timer, GTK_ALIGN_END);
    gtk_box_pack_start(GTK_BOX(header), a->timer, FALSE, FALSE, 0);

    a->stack = gtk_stack_new();
    gtk_stack_set_transition_duration(GTK_STACK(a->stack), 220);
    gtk_stack_set_homogeneous(GTK_STACK(a->stack), FALSE);
    gtk_box_pack_start(GTK_BOX(glass), a->stack, TRUE, TRUE, 0);

    /* ---------- TAB 1: Audio ---------- */
    GtkWidget *t1 = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_stack_add_named(GTK_STACK(a->stack), t1, "record");

    a->rec_btn = gtk_button_new_with_label("Start recording");
    gtk_style_context_add_class(gtk_widget_get_style_context(a->rec_btn), "accent big");
    g_signal_connect(a->rec_btn, "clicked", G_CALLBACK(on_record_clicked), a);
    gtk_box_pack_start(GTK_BOX(t1), a->rec_btn, FALSE, FALSE, 0);

    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(t1), row, FALSE, FALSE, 0);
    a->pause_btn = gtk_button_new_with_label("Pause");
    gtk_widget_set_sensitive(a->pause_btn, FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(a->pause_btn), "big");
    gtk_box_set_child_packing(GTK_BOX(row), a->pause_btn, TRUE, TRUE, 0, GTK_PACK_START);
    g_signal_connect(a->pause_btn, "clicked", G_CALLBACK(on_pause_clicked), a);

    a->exit_btn = gtk_button_new_with_label("Exit");
    gtk_style_context_add_class(gtk_widget_get_style_context(a->exit_btn), "danger big");
    gtk_box_set_child_packing(GTK_BOX(row), a->exit_btn, TRUE, TRUE, 0, GTK_PACK_START);
    g_signal_connect(a->exit_btn, "clicked", G_CALLBACK(on_exit_clicked), a);

    a->status = label("Ready", "muted");
    gtk_box_pack_start(GTK_BOX(t1), a->status, FALSE, FALSE, 0);

    GtkWidget *t1_sc = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(t1_sc),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(t1_sc), 0);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(t1_sc), 0);
    gtk_box_pack_start(GTK_BOX(t1), t1_sc, TRUE, TRUE, 0);
    GtkWidget *t1c = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_add(GTK_CONTAINER(t1_sc), t1c);

    GtkWidget *ac = card_new();
    gtk_box_pack_start(GTK_BOX(t1c), ac, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ac), label("Audio source", "muted"), FALSE, FALSE, 0);
    static const char *SRC_LABELS[] = {"nothing", "device", "mic", "mic+device"};
    a->audio_src = combo_new(SRC_LABELS, NASOURCE, 3);
    g_signal_connect(a->audio_src, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(ac), a->audio_src, FALSE, FALSE, 0);

    GtkWidget *mic_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(ac), mic_hdr, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(mic_hdr), label("Microphone input", "muted"), TRUE, FALSE, 0);
    GtkWidget *ref_btn = gtk_button_new_with_label("Refresh");
    gtk_widget_set_tooltip_text(ref_btn, "Re-scan PulseAudio/PipeWire microphones and playback devices");
    g_signal_connect(ref_btn, "clicked", G_CALLBACK(on_refresh_devs), a);
    gtk_box_pack_start(GTK_BOX(mic_hdr), ref_btn, FALSE, FALSE, 0);

    a->mic_device = gtk_combo_box_text_new();
    gtk_widget_set_tooltip_text(a->mic_device,
        "Choose microphone input. Built-in mic automatically powers ADC1 only while recording and restores it exactly after.");
    gtk_box_pack_start(GTK_BOX(ac), a->mic_device, FALSE, FALSE, 0);

    a->dev_row = card_new();
    gtk_box_pack_start(GTK_BOX(ac), a->dev_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(a->dev_row),
        label("Playback device source", "muted"), FALSE, FALSE, 0);
    a->dev_device = gtk_combo_box_text_new();
    gtk_widget_set_tooltip_text(a->dev_device, "Which playback device to record system/game audio from (its monitor).");
    gtk_box_pack_start(GTK_BOX(a->dev_row), a->dev_device, FALSE, FALSE, 0);
    a->dev_level = gtk_level_bar_new();
    gtk_widget_set_tooltip_text(a->dev_level, "Live captured device audio level (during recording)");
    gtk_box_pack_start(GTK_BOX(a->dev_row), a->dev_level, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(a->dev_row),
        label("Device loudness / playback", "muted"), FALSE, FALSE, 0);
    a->dev_slider = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_widget_set_tooltip_text(a->dev_slider, "Audio slider — recorded device loudness / device playback");
    gtk_range_set_value(GTK_RANGE(a->dev_slider), 50);
    gtk_scale_set_draw_value(GTK_SCALE(a->dev_slider), TRUE);
    gtk_box_pack_start(GTK_BOX(a->dev_row), a->dev_slider, FALSE, FALSE, 0);
    a->dev_val = label("", "hint");
    gtk_box_pack_start(GTK_BOX(a->dev_row), a->dev_val, FALSE, FALSE, 0);
    g_signal_connect(a->dev_slider, "value-changed", G_CALLBACK(on_any_changed), a);

    a->mic_row = card_new();
    gtk_box_pack_start(GTK_BOX(ac), a->mic_row, FALSE, FALSE, 0);
    a->mic_level = gtk_level_bar_new();
    gtk_widget_set_tooltip_text(a->mic_level, "Live captured microphone level (during recording) — shows your mic signal is real!");
    gtk_box_pack_start(GTK_BOX(a->mic_row), a->mic_level, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(a->mic_row),
        label("Mic loudness / playback", "muted"), FALSE, FALSE, 0);
    a->mic_slider = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_widget_set_tooltip_text(a->mic_slider, "Mic slider — recorded mic loudness / device playback");
    gtk_range_set_value(GTK_RANGE(a->mic_slider), 50);
    gtk_scale_set_draw_value(GTK_SCALE(a->mic_slider), TRUE);
    gtk_box_pack_start(GTK_BOX(a->mic_row), a->mic_slider, FALSE, FALSE, 0);
    a->mic_val = label("", "hint");
    gtk_box_pack_start(GTK_BOX(a->mic_row), a->mic_val, FALSE, FALSE, 0);
    g_signal_connect(a->mic_slider, "value-changed", G_CALLBACK(on_any_changed), a);

    a->duck_toggle = gtk_check_button_new_with_label("Duck playback while recording (exact volume restore)");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->duck_toggle), TRUE);
    gtk_box_pack_start(GTK_BOX(ac), a->duck_toggle, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ac),
        label("Mic ADC is powered only during mic capture; switches and playback volume are restored exactly on pause/stop/exit.",
              "hint"), FALSE, FALSE, 0);

    GtkWidget *ac2 = card_new();
    gtk_box_pack_start(GTK_BOX(t1c), ac2, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ac2), label("Audio Encoding (OBS-style)", "muted"), FALSE, FALSE, 0);
    static const char *AF_LABELS[] = {"AAC", "MP3", "WAV (PCM)", "Opus", "FLAC"};
    a->aformat = combo_new(AF_LABELS, NAFORMAT, 0);
    g_signal_connect(a->aformat, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(ac2), label("Audio codec / format", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ac2), a->aformat, FALSE, FALSE, 0);
    a->akbps = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
                                        KBPS_MIN, KBPS_MAX, 16);
    gtk_range_set_value(GTK_RANGE(a->akbps), KBPS_DEFAULT);
    gtk_scale_set_draw_value(GTK_SCALE(a->akbps), TRUE);
    gtk_widget_set_tooltip_text(a->akbps, "Audio bitrate 32–512 kbit/s (applies live to next segment)");
    g_signal_connect(a->akbps, "value-changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(ac2), label("Audio bitrate (kbit/s, 32–512)", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ac2), a->akbps, FALSE, FALSE, 0);
    static const char *SR_LABELS[] = {"48000 Hz (video standard)", "44100 Hz (CD / music)"};
    a->sample_rate = combo_new(SR_LABELS, 2, 0);
    g_signal_connect(a->sample_rate, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(ac2), label("Sample rate", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ac2), a->sample_rate, FALSE, FALSE, 0);
    static const char *CH_LABELS[] = {"Stereo (2 channels)", "Mono (1 channel — voice)"};
    a->channels = combo_new(CH_LABELS, 2, 0);
    g_signal_connect(a->channels, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(ac2), label("Audio channels", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(ac2), a->channels, FALSE, FALSE, 0);
    a->audio_info = label("", "hint");
    gtk_label_set_line_wrap(GTK_LABEL(a->audio_info), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(a->audio_info), 38);
    gtk_box_pack_start(GTK_BOX(ac2), a->audio_info, FALSE, FALSE, 0);

    GtkWidget *fc = card_new();
    gtk_box_pack_start(GTK_BOX(t1c), fc, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(fc), label("Audio Filters (OBS-style)", "muted"), FALSE, FALSE, 0);
    a->mic_denoise = gtk_check_button_new_with_label("Mic noise suppression (FFT denoise)");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->mic_denoise), TRUE);
    g_signal_connect(a->mic_denoise, "toggled", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(fc), a->mic_denoise, FALSE, FALSE, 0);
    a->mic_comp = gtk_check_button_new_with_label("Mic compressor (levels loud/quiet voice)");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->mic_comp), FALSE);
    g_signal_connect(a->mic_comp, "toggled", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(fc), a->mic_comp, FALSE, FALSE, 0);
    a->limiter = gtk_check_button_new_with_label("Master limiter (prevents audio clipping)");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->limiter), TRUE);
    g_signal_connect(a->limiter, "toggled", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(fc), a->limiter, FALSE, FALSE, 0);

    a->countdown = gtk_check_button_new_with_label("3-second countdown before recording");
    gtk_box_pack_start(GTK_BOX(t1c), a->countdown, FALSE, FALSE, 0);

    GtkWidget *folder_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(t1c), folder_row, FALSE, FALSE, 0);
    GtkWidget *folder = gtk_button_new_with_label("Open folder");
    g_signal_connect(folder, "clicked", G_CALLBACK(on_open_folder), a);
    gtk_box_set_child_packing(GTK_BOX(folder_row), folder, TRUE, TRUE, 0, GTK_PACK_START);
    GtkWidget *choose_folder = gtk_button_new_with_label("Change folder...");
    g_signal_connect(choose_folder, "clicked", G_CALLBACK(on_choose_folder), a);
    gtk_box_set_child_packing(GTK_BOX(folder_row), choose_folder, TRUE, TRUE, 0, GTK_PACK_START);
    a->path_label = label(a->videos_dir, "hint");
    gtk_label_set_line_wrap(GTK_LABEL(a->path_label), TRUE);
    gtk_box_pack_start(GTK_BOX(t1c), a->path_label, FALSE, FALSE, 0);

    populate_audio_devices(a);

    /* ---------- TAB 2: Video (OBS-style controls, first screen has codecs/bitrate/res) ---------- */
    GtkWidget *t2 = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_stack_add_named(GTK_STACK(a->stack), t2, "options");
    GtkWidget *sc = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sc),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(sc), 0);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(sc), 0);
    gtk_scrolled_window_set_max_content_width(GTK_SCROLLED_WINDOW(sc), 460);
    gtk_box_pack_start(GTK_BOX(t2), sc, TRUE, TRUE, 0);
    GtkWidget *o = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_add(GTK_CONTAINER(sc), o);

    GtkWidget *vc = card_new();
    gtk_box_pack_start(GTK_BOX(o), vc, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vc), label("Video, Codec & Resolution", "muted"), FALSE, FALSE, 0);
    static const char *VCODEC_LABELS[] = {"H.264 (AVC)", "H.265 (HEVC)", "VP9", "AV1"};
    a->vcodec = combo_new(VCODEC_LABELS, NVCODEC, 0);
    g_signal_connect(a->vcodec, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(vc), label("Video codec", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vc), a->vcodec, FALSE, FALSE, 0);
    static const char *ENC_LABELS[] = {"Venus (hardware H.264)", "Software (CPU codecs)"};
    a->encoder = combo_new(ENC_LABELS, 2, 0);
    gtk_widget_set_tooltip_text(a->encoder, is_denial_platform() ?
        "Venus hardware (H.264 VBR/CBR <=60 fps) or Software (x264 / x265 / VP9 / AV1)" :
        "CPU software encoding (libx264 / libx265 / libvpx-vp9 / libaom-av1)");
    g_signal_connect(a->encoder, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(vc), label(is_denial_platform() ? "Encoder (Venus HW or CPU)" : "Encoder (CPU software)", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vc), a->encoder, FALSE, FALSE, 0);

    a->bitrate = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
                                          BITRATE_MIN, BITRATE_MAX, 1);
    gtk_range_set_value(GTK_RANGE(a->bitrate), BITRATE_DEFAULT);
    gtk_scale_set_draw_value(GTK_SCALE(a->bitrate), TRUE);
    gtk_widget_set_tooltip_text(a->bitrate, "Video bitrate in Mbit/s (2–100). Target for VBR, constant for CBR; applies live to next segment.");
    g_signal_connect(a->bitrate, "value-changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(vc), label("Video bitrate (Mbit/s, 2–100)", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vc), a->bitrate, FALSE, FALSE, 0);

    const Resolution *rsrc = is_denial_platform() ? RESOLUTIONS : RESOLUTIONS_PC;
    const char *res_labels[NRES + 1];
    for (size_t ri = 0; ri < NRES; ri++) res_labels[ri] = rsrc[ri].name;
    res_labels[NRES] = "Custom";
    a->resolution = combo_new(res_labels, NRES + 1, 3);
    g_signal_connect(a->resolution, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(vc), label("Resolution (2160p–360p or Custom)", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vc), a->resolution, FALSE, FALSE, 0);

    a->custom_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    a->custom_w = spin_new_int(64, is_denial_platform() ? 1920 : 7680, 360);
    a->custom_h = spin_new_int(64, is_denial_platform() ? 1920 : 4320, 800);
    gtk_widget_set_tooltip_text(a->custom_w, "Custom width (pixels, even)");
    gtk_widget_set_tooltip_text(a->custom_h, "Custom height (pixels, even)");
    gtk_box_pack_start(GTK_BOX(a->custom_row), a->custom_w, TRUE, TRUE, 0);
    GtkWidget *xlab = label("x", "muted");
    gtk_widget_set_halign(xlab, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(a->custom_row), xlab, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(a->custom_row), a->custom_h, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(vc), a->custom_row, FALSE, FALSE, 0);
    g_signal_connect(a->custom_w, "value-changed", G_CALLBACK(on_any_changed), a);
    g_signal_connect(a->custom_h, "value-changed", G_CALLBACK(on_any_changed), a);

    static const char *FPS_LABELS[] = {"30 fps", "60 fps", "90 fps", "120 fps"};
    a->fps = combo_new(FPS_LABELS, NFPS, 1);
    g_signal_connect(a->fps, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(vc), label("Frame rate (fps)", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vc), a->fps, FALSE, FALSE, 0);

    static const char *CONT_LABELS[] = {"MP4", "MKV", "MOV", "AVI", "WebM"};
    a->container = combo_new(CONT_LABELS, NCONTAINER, 0);
    g_signal_connect(a->container, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(vc), label("Container (MP4 / MKV / MOV / AVI / WebM)", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vc), a->container, FALSE, FALSE, 0);

    GtkWidget *rc = card_new();
    gtk_box_pack_start(GTK_BOX(o), rc, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rc), label("Rate Control & Encoder (OBS-style)", "muted"), FALSE, FALSE, 0);

    static const char *RC_LABELS[] = {
        "VBR (variable bitrate)",
        "CBR (constant bitrate — streaming)",
        "CRF (constant quality)",
        "Lossless (archive / editing)"
    };
    a->rate_ctrl = combo_new(RC_LABELS, NRATE_CTRL, 0);
    gtk_widget_set_tooltip_text(a->rate_ctrl, "Rate control like OBS: VBR, CBR, CRF or Lossless. CRF/Lossless auto-use CPU encoder.");
    g_signal_connect(a->rate_ctrl, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(rc), label("Rate control", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rc), a->rate_ctrl, FALSE, FALSE, 0);

    GtkWidget *crf_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(rc), crf_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(crf_row), label("CRF quality (0–51, lower=better)", "hint"), TRUE, FALSE, 0);
    a->crf = spin_new_int(0, 51, 23);
    gtk_widget_set_tooltip_text(a->crf, "Constant Rate Factor (x264/x265/VP9) — used in CRF rate control mode");
    g_signal_connect(a->crf, "value-changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(crf_row), a->crf, FALSE, FALSE, 0);

    GtkWidget *gop_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(rc), gop_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gop_row), label("Keyframe interval / GOP (sec)", "hint"), TRUE, FALSE, 0);
    a->gop = spin_new_int(1, 20, 2);
    gtk_widget_set_tooltip_text(a->gop, "Keyframe interval in seconds (OBS default is 2s; frames = fps x seconds)");
    g_signal_connect(a->gop, "value-changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(gop_row), a->gop, FALSE, FALSE, 0);

    static const char *PRESET_LABELS[] = {
        "ultrafast (max FPS, gaming)", "superfast", "veryfast (smooth gaming)",
        "faster", "fast", "medium", "slow (best compression)"
    };
    a->preset = combo_new(PRESET_LABELS, NPRESET, 2);
    gtk_widget_set_tooltip_text(a->preset, "CPU encoder preset (x264/x265 preset; maps to VP9/AV1 cpu-used). Lower = smoother gaming.");
    g_signal_connect(a->preset, "changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(rc), label("CPU preset (speed vs quality)", "hint"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rc), a->preset, FALSE, FALSE, 0);

    GtkWidget *thr_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(rc), thr_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(thr_row), label("Encoder threads (1–16)", "hint"), TRUE, FALSE, 0);
    a->threads = spin_new_int(1, 16, 4);
    gtk_widget_set_tooltip_text(a->threads, "CPU threads for x264/x265/VP9/AV1 (device has 8 cores)");
    g_signal_connect(a->threads, "value-changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(thr_row), a->threads, FALSE, FALSE, 0);

    GtkWidget *bf_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(rc), bf_row, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bf_row), label("B-frames (0–4, x264/x265)", "hint"), TRUE, FALSE, 0);
    a->bframes = spin_new_int(0, 4, 0);
    gtk_widget_set_tooltip_text(a->bframes, "B-frames for x264/x265 (0 = disabled for lowest latency gaming)");
    g_signal_connect(a->bframes, "value-changed", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(bf_row), a->bframes, FALSE, FALSE, 0);

    a->zerolatency = gtk_check_button_new_with_label("Zero-latency tuning (-tune zerolatency)");
    gtk_widget_set_tooltip_text(a->zerolatency, "Disables lookahead buffering for gaming/streaming (x264/x265)");
    g_signal_connect(a->zerolatency, "toggled", G_CALLBACK(on_any_changed), a);
    gtk_box_pack_start(GTK_BOX(rc), a->zerolatency, FALSE, FALSE, 0);

    a->info = label("", "hint");
    gtk_label_set_line_wrap(GTK_LABEL(a->info), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(a->info), 38);
    gtk_box_pack_start(GTK_BOX(rc), a->info, FALSE, FALSE, 0);

    /* ---------- TAB 3: About ---------- */
    GtkWidget *t3 = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_stack_add_named(GTK_STACK(a->stack), t3, "about");
    GtkWidget *t3_sc = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(t3_sc),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(t3_sc), 0);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(t3_sc), 0);
    gtk_box_pack_start(GTK_BOX(t3), t3_sc, TRUE, TRUE, 0);
    GtkWidget *t3c = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_add(GTK_CONTAINER(t3_sc), t3c);

    a->icon_img = gtk_image_new();
    gtk_widget_set_halign(a->icon_img, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(t3c), a->icon_img, FALSE, FALSE, 4);
    a->title_img = gtk_image_new();
    gtk_widget_set_halign(a->title_img, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(t3c), a->title_img, FALSE, FALSE, 0);

    GtkWidget *by = label("by abo-3aisha", "credit-bold");
    gtk_widget_set_halign(by, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(t3c), by, FALSE, FALSE, 0);
    GtkWidget *oc = label("with opencode", "credit");
    gtk_widget_set_halign(oc, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(t3c), oc, FALSE, FALSE, 4);

    GtkWidget *what = card_new();
    gtk_box_pack_start(GTK_BOX(t3c), what, FALSE, FALSE, 0);
    GtkWidget *wh = label("What I did", "credit-bold");
    gtk_box_pack_start(GTK_BOX(what), wh, FALSE, FALSE, 0);
    static const char *DID[] = {
        "• Built Abala Recorder in native C (GTK3 / Cairo) with opaque glass backdrop and live wallpaper/system accent.",
        "• Live system theme tracking: white text on dark mode, black text on light mode.",
        "• Fixed the broken microphone: POCO X3 UCM left ADC1 + ADC1_MIXER switches off under PipeWire soft-mixer. The recorder now powers only those two capture switches during mic recording and restores their exact prior state (with crash recovery).",
        "• Clean 3-tab layout (Audio, Video, About) sized to fit this phone screen. Audio tab holds audio source/mic/device pickers, live level meters, gain sliders, ducking, audio codec (AAC/MP3/WAV/Opus/FLAC), 32–512 kbit/s audio bitrate, sample rate, channels, mic denoise/compressor/limiter filters and countdown.",
        "• Video tab puts H.264/H.265/VP9/AV1 codecs, Venus HW or CPU encoder, 2–100 Mbit/s video bitrate slider, resolution picker (2160p–360p + Custom W×H), 30/60/90/120 fps and MP4/MKV/MOV/AVI/WebM container right on the first screen.",
        "• Scroll down on Video for OBS rate control (VBR, CBR, CRF 0–51, Lossless), GOP/keyframe interval, CPU preset, threads (1–16), B-frames (0–4), zero-latency tuning and a live encoding summary.",
        "• Dynamic Island shows the native recording indicator ONLY while actively recording and clears immediately on Pause, Stop or Exit (never when idle). Exit mid-recording still saves video and restores audio."
    };
    for (size_t i = 0; i < sizeof(DID)/sizeof(DID[0]); i++) {
        GtkWidget *d = label(DID[i], "credit");
        gtk_label_set_line_wrap(GTK_LABEL(d), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(d), 44);
        gtk_box_pack_start(GTK_BOX(what), d, FALSE, FALSE, 0);
    }

    /* ---------- Bottom tab bar ---------- */
    GtkWidget *tabs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(glass), tabs, FALSE, FALSE, 0);
    static const char *TAB_LABELS[] = {"Audio", "Video", "About"};
    for (int i = 0; i < 3; i++) {
        a->tab_btn[i] = gtk_toggle_button_new_with_label(TAB_LABELS[i]);
        gtk_style_context_add_class(gtk_widget_get_style_context(a->tab_btn[i]), "tab");
        g_object_set_data(G_OBJECT(a->tab_btn[i]), "tab", GINT_TO_POINTER(i));
        gtk_box_pack_start(GTK_BOX(tabs), a->tab_btn[i], TRUE, TRUE, 0);
        gtk_box_set_child_packing(GTK_BOX(tabs), a->tab_btn[i], TRUE, TRUE, 0, GTK_PACK_START);
        g_signal_connect(a->tab_btn[i], "clicked", G_CALLBACK(on_tab_clicked), a);
    }
    a->active_tab = 0;
    sync_tab_buttons(a, 0);

    load_settings(a);
    update_info(a);
    gtk_label_set_text(GTK_LABEL(a->path_label), a->videos_dir);
    apply_visuals(a);
    a->theme_src = g_timeout_add(800, theme_poll, a);
    if (!test_mode)
        a->island_sig_src = g_unix_signal_add(SIGUSR1, on_island_stop_signal, a);
    gtk_widget_show_all(a->window);
}

/* ----------------------------- self-tests ----------------------------- */

typedef struct {
    int size, fps, bitrate, sw;
    const char *container, *vcodec, *audio_source, *audio_format;
    int audio_kbps, dev_gain, mic_gain;
    const char *extra_profile; /* optional appended key=value lines */
    int custom_h;              /* 0 -> expected height = size * 20 / 9 */
    int exp_sr, exp_ch;        /* 0 -> do not check encoded audio sr/ch */
    const char *must1, *must2, *must3, *must4; /* extra wrapper cmd substrings */
} TestCase;

static void read_all(FILE *p, char *buf, size_t cap) {
    size_t total = 0;
    while (total + 1 < cap) {
        size_t n = fread(buf + total, 1, cap - 1 - total, p);
        total += n;
        if (n == 0) break;
    }
    buf[total] = '\0';
}

/* Signal (sig > 0) or count (sig == 0) every live process in this session.
   screen-record.real creates the session; ffmpeg sets its own process group
   within it, so session membership is the only reliable way to reach both. */
static gboolean session_procs(pid_t sid, int sig) {
    GDir *d = g_dir_open("/proc", 0, NULL);
    if (!d) return FALSE;
    gboolean found = FALSE;
    const char *name;
    while ((name = g_dir_read_name(d))) {
        pid_t p = (pid_t)atoi(name);
        if (p <= 0 || p == getpid()) continue;
        char path[64], buf[512];
        g_snprintf(path, sizeof(path), "/proc/%d/stat", (int)p);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(buf, sizeof(buf), f)) {
            char *rp = strrchr(buf, ')');
            if (rp) {
                char state = 0;
                long ppid = 0, pgrp = 0, psid = 0;
                if (sscanf(rp + 2, " %c %ld %ld %ld", &state, &ppid, &pgrp, &psid) == 4 &&
                    psid == (long)sid && state != 'Z' && state != 'X') {
                    found = TRUE;
                    if (sig > 0) kill(p, sig);
                }
            }
        }
        fclose(f);
    }
    g_dir_close(d);
    return found;
}

/* Signal only screen-record processes in this session (never ffmpeg), so the
   rawvideo pipe closes and ffmpeg receives clean EOF to finalize the file. */
static gboolean session_recorders_only(pid_t sid, int sig) {
    GDir *d = g_dir_open("/proc", 0, NULL);
    if (!d) return FALSE;
    gboolean found = FALSE;
    const char *name;
    while ((name = g_dir_read_name(d))) {
        pid_t p = (pid_t)atoi(name);
        if (p <= 0 || p == getpid()) continue;
        char path[64], buf[512];
        g_snprintf(path, sizeof(path), "/proc/%d/stat", (int)p);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(buf, sizeof(buf), f)) {
            char *lp = strchr(buf, '(');
            char *rp = strrchr(buf, ')');
            if (lp && rp && rp > lp + 1) {
                char state = 0;
                long ppid = 0, pgrp = 0, psid = 0;
                if (sscanf(rp + 2, " %c %ld %ld %ld", &state, &ppid, &pgrp, &psid) == 4 &&
                    psid == (long)sid && state != 'Z' && state != 'X') {
                    char comm[32] = {0};
                    size_t n = (size_t)(rp - lp - 1);
                    if (n >= sizeof(comm)) n = sizeof(comm) - 1;
                    memcpy(comm, lp + 1, n);
                    if (strncmp(comm, "screen-record", 13) == 0) {
                        found = TRUE;
                        if (sig > 0) kill(p, sig);
                    }
                }
            }
        }
        fclose(f);
    }
    g_dir_close(d);
    return found;
}

static int run_capture(const TestCase *t, const char *out, int seconds,
                       const char *extra_profile) {
    char size[64], fps[32], prof[512], cmd[2400];
    char ms1[8] = {0}, ms2[8] = {0};
    gboolean mic_acq = FALSE;
    gboolean want_mic = t->audio_source &&
        (strcmp(t->audio_source, "mic") == 0 || strcmp(t->audio_source, "both") == 0);
    if (want_mic) {
        mic_acq = mic_adc_acquire_vals(ms1, sizeof(ms1), ms2, sizeof(ms2));
        if (!mic_acq) return -3;
    }
    const char *rdir = g_getenv("XDG_RUNTIME_DIR");
    if (!rdir || !*rdir) rdir = "/run/user/1000";
    g_snprintf(prof, sizeof(prof), "%s/abala-recorder-profile", rdir);
    FILE *pf = fopen(prof, "w");
    if (pf) {
        fprintf(pf, "fps=%d\nbitrate=%d\nencoder=%s\nvcodec=%s\ncontainer=%s\n",
                t->fps, t->bitrate, (!is_denial_platform() || t->sw) ? "sw" : "hw",
                t->vcodec ? t->vcodec : "h264",
                t->container ? t->container : "mp4");
        fprintf(pf, "audio_source=%s\n", t->audio_source ? t->audio_source : "none");
        char *dsrc = device_monitor_source();
        char *msrc = g_strdup(is_denial_platform() ? MIC_BUILTIN_SRC : "default");
        fprintf(pf, "device_source=%s\nmic_source=%s\n", dsrc, msrc);
        g_free(dsrc); g_free(msrc);
        fprintf(pf, "audio_format=%s\naudio_kbps=%d\ndevice_gain_db=%d\nmic_gain_db=%d\n",
                t->audio_format ? t->audio_format : "aac", t->audio_kbps,
                t->dev_gain, t->mic_gain);
        if (extra_profile) fputs(extra_profile, pf);
        fclose(pf);
    }
    if (is_denial_platform()) g_snprintf(size, sizeof(size), "%d", t->size);
    else {
        int th = t->custom_h > 0 ? t->custom_h : (t->size * 9 / 16) / 2 * 2;
        if (th < 64) th = 64;
        g_snprintf(size, sizeof(size), "%dx%d", t->size, th);
    }
    g_snprintf(fps, sizeof(fps), "%d", t->fps);
    g_snprintf(cmd, sizeof(cmd),
               "PATH=\"%s:%s:$PATH\" exec '%s' "
               "capture --size '%s' --fps %s -- -hide_banner -loglevel warning -y '%s'",
               lib_dir(), home_sub(".local/bin"), capture_bin(), size, fps, out);
    char log[512];
    g_snprintf(log, sizeof(log), "%s/.abala-test-log-%d", out, (int)getpid());
    int log_fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        if (is_denial_platform()) {
            cpu_set_t cpus;
            CPU_ZERO(&cpus);
            for (int c = 0; c < 8; c++) CPU_SET(c, &cpus);
            sched_setaffinity(0, sizeof(cpus), &cpus);
        }
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        if (log_fd >= 0) {
            dup2(log_fd, STDOUT_FILENO);
            dup2(log_fd, STDERR_FILENO);
            close(log_fd);
        }
        execl("/bin/sh", "sh", "-c", cmd, NULL);
        _exit(127);
    }
    if (log_fd >= 0) close(log_fd);
    if (pid < 0) {
        unlink(prof); unlink(log);
        if (mic_acq) mic_adc_release_vals(ms1, ms2);
        return -1;
    }
    sleep(seconds);
    /* Signal screen-record's process group only (ffmpeg has its own pgid), so
       ffmpeg gets clean stdin EOF and writes a valid container trailer. */
    kill(-pid, SIGINT);
    for (int i = 0; i < 150; i++) {
        int st = 0;
        waitpid(pid, &st, WNOHANG);
        if (!session_procs(pid, 0)) break;
        usleep(100000);
    }
    /* Confirm no live process remains and file size is stable (2 x 100ms). */
    long last_sz = -1;
    int stable = 0;
    for (int i = 0; i < 30 && stable < 2; i++) {
        usleep(100000);
        struct stat st;
        long sz = stat(out, &st) == 0 ? (long)st.st_size : -1;
        if (!session_procs(pid, 0) && sz > 0 && sz == last_sz) stable++;
        else stable = 0;
        last_sz = sz;
    }
    session_procs(pid, SIGKILL);
    kill(-pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, WNOHANG);
    char buf[8192] = {0};
    int lfd = open(log, O_RDONLY);
    if (lfd >= 0) {
        size_t total = 0;
        while (total + 1 < sizeof(buf)) {
            ssize_t n = read(lfd, buf + total, sizeof(buf) - 1 - total);
            if (n <= 0) break;
            total += (size_t)n;
        }
        buf[total] = '\0';
        close(lfd);
    }
    unlink(log);
    unlink(prof);
    if (mic_acq) mic_adc_release_vals(ms1, ms2);
    if (strstr(buf, "VIDIOC_STREAMON failed") ||
        strstr(buf, "No NAL unit found")) {
        fprintf(stderr, "  encoder warning: %s\n", buf);
        return -2;
    }
    return 0;
}

static void last_wrapper_cmd(char *out, size_t cap) {
    out[0] = '\0';
    char *txt = read_file("/tmp/.abala-last-cmds", NULL);
    if (!txt) return;
    g_strlcpy(out, txt, cap);
    g_strstrip(out);
    g_free(txt);
}

static int verify_output(const char *path, int width, int height, int fps,
                         const char *vcodec, const char *container,
                         const char *audio_source, const char *audio_format,
                         int audio_kbps) {
    (void)audio_kbps;
    char cmd[1024], out[2048] = {0};
    g_snprintf(cmd, sizeof(cmd),
               "%s -v error -show_entries "
               "format=format_name:stream=codec_type,codec_name,width,height,avg_frame_rate "
               "-of csv=p=0 '%s'", ffprobe_bin(), path);
    const char *want_codec = strcmp(vcodec, "hevc") == 0 ? "hevc" :
                             strcmp(vcodec, "vp9") == 0 ? "vp9" :
                             strcmp(vcodec, "av1") == 0 ? "av1" : "h264";
    const char *ac = strcmp(audio_format, "wav") == 0 ? "pcm_s16le" :
                     strcmp(audio_format, "mp3") == 0 ? "mp3" :
                     strcmp(audio_format, "opus") == 0 ? "opus" :
                     strcmp(audio_format, "flac") == 0 ? "flac" : "aac";
    gboolean want_audio = strcmp(audio_source, "none") != 0;

    /* Container header/track index becomes fully visible once muxing closes. */
    for (int attempt = 0; attempt < 20; attempt++) {
        out[0] = '\0';
        FILE *p = popen(cmd, "r");
        if (p) { read_all(p, out, sizeof(out)); pclose(p); }
        gboolean v_ok = strstr(out, want_codec) != NULL;
        gboolean a_ok = want_audio ? (strstr(out, ac) != NULL)
                                   : (strstr(out, ",audio,") == NULL);
        if (v_ok && a_ok) break;
        usleep(150000);
    }

    int ok = 1;
    if (!strstr(out, want_codec)) { fprintf(stderr, "  missing %s: %s\n", want_codec, out); ok = 0; }
    char wh[32];
    g_snprintf(wh, sizeof(wh), ",%d,%d,", width, height);
    if (!strstr(out, wh)) { fprintf(stderr, "  wrong dimensions (want %s): %s\n", wh, out); ok = 0; }
    if (strcmp(container, "mkv") == 0 || strcmp(container, "webm") == 0) {
        if (!strstr(out, "matroska")) { fprintf(stderr, "  not Matroska/WebM\n"); ok = 0; }
    } else if (strcmp(container, "avi") == 0) {
        if (!strstr(out, "avi")) { fprintf(stderr, "  not AVI\n"); ok = 0; }
    } else if (!strstr(out, "mov,mp4")) {
        fprintf(stderr, "  not MP4/MOV\n"); ok = 0;
    }
    if (!want_audio) {
        if (strstr(out, ",audio,")) { fprintf(stderr, "  unexpected audio stream\n"); ok = 0; }
    } else {
        if (!strstr(out, ac)) {
            fprintf(stderr, "  missing audio codec %s: [%s]\n", ac, out);
            ok = 0;
        }
    }
    char out2[2048];
    g_strlcpy(out2, out, sizeof(out2));
    char *save = NULL;
    int video_fps_ok = 0;
    for (char *tok = strtok_r(out2, "\n", &save); tok; tok = strtok_r(NULL, "\n", &save)) {
        g_strstrip(tok);
        if (!strstr(tok, want_codec)) continue;
        char *last = strrchr(tok, ',');
        if (!last) continue;
        double num = 0, den = 1;
        if (sscanf(last + 1, "%lf/%lf", &num, &den) == 2 && den > 0) {
            double actual = num / den;
            if (actual > fps - 1.5 && actual < fps + 1.5) video_fps_ok = 1;
        }
    }
    if (!video_fps_ok) { fprintf(stderr, "  wrong fps (want %d)\n", fps); ok = 0; }
    return ok ? 0 : -1;
}

static int verify_wrapper_args(const TestCase *t) {
    char line[16384];
    last_wrapper_cmd(line, sizeof(line));
    if (!*line) { fprintf(stderr, "  empty wrapper log\n"); return -1; }
    char want[128];
    int ok = 1;
    const char *ep = t->extra_profile ? t->extra_profile : "";
    gboolean is_crf = strstr(ep, "rate_ctrl=crf") != NULL;
    gboolean is_ll = strstr(ep, "rate_ctrl=lossless") != NULL;
    if (is_crf) {
        int crf_v = 23;
        const char *cp = strstr(ep, "crf=");
        if (cp) crf_v = atoi(cp + 4);
        if (strcmp(t->vcodec, "vp9") == 0)
            g_snprintf(want, sizeof(want), "-crf %d -b:v 0", crf_v);
        else
            g_snprintf(want, sizeof(want), "-crf %d", crf_v);
        if (!strstr(line, want)) {
            fprintf(stderr, "  CRF mismatch (want %s)\n", want); ok = 0;
        }
    } else if (is_ll) {
        if (strcmp(t->vcodec, "h264") == 0) {
            if (!strstr(line, "-qp 0")) {
                fprintf(stderr, "  lossless -qp 0 missing\n"); ok = 0;
            }
        } else if (strcmp(t->vcodec, "vp9") == 0 && !strstr(line, "-lossless 1")) {
            fprintf(stderr, "  vp9 -lossless 1 missing\n"); ok = 0;
        }
    } else {
        g_snprintf(want, sizeof(want), "-b:v %dM", t->bitrate);
        if (!strstr(line, want)) {
            fprintf(stderr, "  video bitrate mismatch (want %s)\n", want); ok = 0;
        }
    }
    if (t->audio_source && strcmp(t->audio_source, "none") != 0) {
        if (t->audio_kbps > 0 && strcmp(t->audio_format, "wav") != 0 &&
            strcmp(t->audio_format, "flac") != 0) {
            g_snprintf(want, sizeof(want), "-b:a %dk", t->audio_kbps);
            if (!strstr(line, want)) {
                fprintf(stderr, "  audio kbps mismatch (want %s)\n", want); ok = 0;
            }
        }
        if (t->dev_gain != 0 &&
            (strcmp(t->audio_source, "device") == 0 || strcmp(t->audio_source, "both") == 0)) {
            g_snprintf(want, sizeof(want), "volume=%ddB", t->dev_gain);
            if (!strstr(line, want)) {
                fprintf(stderr, "  device gain mismatch (want %s)\n", want); ok = 0;
            }
        }
        if (t->mic_gain != 0 &&
            (strcmp(t->audio_source, "mic") == 0 || strcmp(t->audio_source, "both") == 0)) {
            g_snprintf(want, sizeof(want), "volume=%ddB", t->mic_gain);
            if (!strstr(line, want)) {
                fprintf(stderr, "  mic gain mismatch (want %s)\n", want); ok = 0;
            }
        }
    }
    const char *musts[] = {t->must1, t->must2, t->must3, t->must4};
    for (int i = 0; i < 4; i++) {
        if (musts[i] && !strstr(line, musts[i])) {
            fprintf(stderr, "  wrapper missing expected flag '%s'\n", musts[i]);
            ok = 0;
        }
    }
    return ok ? 0 : -1;
}

/* Verify encoded audio sample rate, channels, and (for mic) real non-silent
   PCM samples after decoding. */
static int verify_audio_extra(const char *path, int exp_sr, int exp_ch, gboolean check_peak) {
    int ok = 1;
    if (exp_sr > 0 || exp_ch > 0) {
        char cmd[1200], out[512] = {0};
        g_snprintf(cmd, sizeof(cmd),
                   "%s -v error -select_streams a:0 -show_entries stream=sample_rate,channels "
                   "-of csv=p=0 '%s'", ffprobe_bin(), path);
        FILE *p = popen(cmd, "r");
        if (p) { read_all(p, out, sizeof(out)); pclose(p); }
        int sr = 0, ch = 0;
        if (sscanf(out, "%d,%d", &sr, &ch) != 2 ||
            (exp_sr > 0 && sr != exp_sr) || (exp_ch > 0 && ch != exp_ch)) {
            fprintf(stderr, "  audio sr/ch mismatch (want %d/%d, got [%s])\n", exp_sr, exp_ch, out);
            ok = 0;
        }
    }
    if (check_peak) {
        char cmd[1200];
        g_snprintf(cmd, sizeof(cmd),
                   "%s -v error -nostdin -i '%s' -map 0:a:0 -ac 1 -ar 16000 -f s16le - 2>/dev/null", ffmpeg_bin(), path);
        FILE *p = popen(cmd, "r");
        int peak = 0;
        long total = 0;
        unsigned char buf[16384];
        if (p) {
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), p)) > 0 && total < 64 * 1024 * 1024) {
                for (size_t i = 0; i + 1 < n; i += 2) {
                    int v = (int)(int16_t)((unsigned)buf[i] | ((unsigned)buf[i + 1] << 8));
                    if (v < 0) v = -v;
                    if (v > peak) peak = v;
                }
                total += (long)n;
            }
            pclose(p);
        }
        fprintf(stderr, "  mic audio peak=%d bytes=%ld %s\n", peak, total, peak > 50 ? "OK" : "FAIL (silent)");
        if (total < 16000 || peak <= 50) ok = 0;
    }
    return ok ? 0 : -1;
}

static void wake_screen(void) {
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!bus) { g_clear_error(&err); return; }
    g_dbus_connection_call_sync(bus, "org.freedesktop.ScreenSaver",
        "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver",
        "SimulateUserActivity", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    g_object_unref(bus);
}

static void ss_inhibit_acquire(App *a) {
    if (a->ss_inhibited) return;
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!bus) { g_clear_error(&err); return; }
    GVariant *res = g_dbus_connection_call_sync(bus, "org.freedesktop.ScreenSaver",
        "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "Inhibit",
        g_variant_new("(ss)", "abala-recorder", "Recording screen"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
    if (res) {
        g_variant_get(res, "(u)", &a->ss_cookie);
        g_variant_unref(res);
        a->ss_inhibited = TRUE;
    } else {
        g_clear_error(&err);
    }
    g_object_unref(bus);
}

static void ss_inhibit_release(App *a) {
    if (!a->ss_inhibited) return;
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (bus) {
        g_dbus_connection_call_sync(bus, "org.freedesktop.ScreenSaver",
            "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "UnInhibit",
            g_variant_new("(u)", a->ss_cookie), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
        g_object_unref(bus);
    } else {
        g_clear_error(&err);
    }
    a->ss_inhibited = FALSE;
    a->ss_cookie = 0;
}

static int self_test_pc(void) {
    /* Deterministic landscape tests: lavfi testsrc in real time (-re) -> no
       Wayland portal prompt / X11 dependency, exact frame rate on any CPU. */
    setenv("ABLA_CAPTURE_SOURCE", "testsrc", 0);
    App ss = {0};
    ss_inhibit_acquire(&ss);
    wake_screen();
    TestCase cases[] = {
        {640, 30,  6, 1, "mp4",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 60,  8, 1, "mp4",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {480, 30, 50, 1, "mp4",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mkv",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mp4",  "h264", "device", "aac",192,   6,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mkv",  "h264", "mic",    "mp3",128,   0, -6, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mkv",  "h264", "both",   "wav",  0,   3, -3, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mkv",  "h264", "device", "flac", 0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mp4",  "h264", "device", "opus",160,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mp4",  "h264", "mic",    "wav",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mp4",  "h264", "mic",    "flac", 0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mov",  "hevc", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mov",  "h264", "device", "wav",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "avi",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "avi",  "vp9",  "device", "flac", 0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "webm", "vp9",  "mic",    "opus",96,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "webm", "av1",  "none",   "opus", 0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {640, 30,  8, 1, "mp4",  "av1",  "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {960, 30, 12, 1, "mp4",  "h264", "none",   "aac",  0,   0,  0,
         "rate_ctrl=cbr\ngop_sec=2\npreset=veryfast\nthreads=4\nbframes=2\n",
         0, 0, 0, "-minrate 12M", "-preset veryfast", "-bf 2", "-g 60"},
        {640, 30,  8, 1, "mkv",  "h264", "device", "aac",128,   0,  0,
         "rate_ctrl=crf\ncrf=28\ngop_sec=1\npreset=medium\nthreads=4\nzerolatency=1\n",
         0, 0, 0, "-crf 28", "-tune zerolatency", "-g 30", NULL},
        {640, 30,  8, 1, "mkv",  "h264", "none",   "aac",  0,   0,  0,
         "rate_ctrl=lossless\npreset=ultrafast\nthreads=2\n",
         0, 0, 0, "-qp 0", NULL, NULL, NULL},
        {640, 30,  8, 1, "webm", "vp9",  "none",   "opus",96,   0,  0,
         "rate_ctrl=crf\ncrf=32\npreset=veryfast\nthreads=4\n",
         0, 0, 0, "-crf 32 -b:v 0", "-cpu-used 7", NULL, NULL},
        {640, 30,  8, 1, "mp4",  "hevc", "none",   "aac",128,   0,  0,
         "rate_ctrl=crf\ncrf=30\npreset=ultrafast\nthreads=4\nzerolatency=0\n",
         0, 0, 0, "-crf 30", "-preset ultrafast", NULL, NULL},
        {640, 30,  8, 1, "mp4",  "h264", "mic",    "aac",160,   0,  3,
         "sample_rate=48000\nchannels=1\nmic_denoise=1\nmic_comp=1\nlimiter=1\n",
         0, 48000, 1, "afftdn=nr=12", "acompressor", "alimiter=limit=0.95:level=false", "-ar 48000 -ac 1"},
        {640, 30,  8, 1, "mp4",  "h264", "device", "mp3",192,   0,  0,
         "sample_rate=44100\nchannels=1\n",
         0, 44100, 1, "-ar 44100 -ac 1", NULL, NULL, NULL},
        {400, 30,  8, 1, "mp4",  "h264", "none",   "aac",  0,   0,  0,
         "scale_w=400\nscale_h=224\npreset=ultrafast\nthreads=4\n",
         224, 0, 0, "scale=400:224", NULL, NULL, NULL},
    };
    char dir[512];
    const char *tmp = g_getenv("TMPDIR");
    g_snprintf(dir, sizeof(dir), "%s/abala-pctest-XXXXXX", tmp ? tmp : "/tmp");
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    int fails = 0, ncases = (int)(sizeof(cases) / sizeof(cases[0]));
    int total = ncases + 1;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const TestCase *t = &cases[i];
        char path[1024];
        g_snprintf(path, sizeof(path), "%s/case-%02d.%s", dir, (int)i, t->container);
        int ew = t->size;
        int eh = t->custom_h > 0 ? t->custom_h : (t->size * 9 / 16) / 2 * 2;
        fprintf(stderr, "[%d/%d] %dx%d@%d %dM %s/%s %s %s ... ",
                (int)i + 1, ncases, ew, eh, t->fps, t->bitrate,
                t->vcodec, t->container, t->audio_source ? t->audio_source : "none", t->audio_format);
        fflush(stderr);
        int rc = run_capture(t, path, 3, t->extra_profile);
        if (rc != 0) {
            fprintf(stderr, "FAIL capture rc=%d\n", rc);
            unlink(path); fails++; continue;
        }
        if (verify_output(path, ew, eh, t->fps,
                          t->vcodec, t->container, t->audio_source,
                          t->audio_format, t->audio_kbps) != 0 ||
            verify_wrapper_args(t) != 0 ||
            verify_audio_extra(path, t->exp_sr, t->exp_ch, FALSE) != 0) {
            fprintf(stderr, "FAIL verify\n");
            unlink(path); fails++; continue;
        }
        struct stat st;
        stat(path, &st);
        fprintf(stderr, "OK (%.0f KB)\n", st.st_size / 1024.0);
        unlink(path);
    }
    rmdir(dir);
    unlink(profile_path());
    gboolean clean = access(mic_restore_path(), F_OK) != 0;
    fprintf(stderr, "PC no-ADC / clean state after all tests: %s\n", clean ? "OK" : "FAIL");
    if (!clean) fails++;
    fprintf(stderr, "Self-test: %d/%d passed\n", total - fails, total);
    unlink("/tmp/.abala-last-cmds");
    ss_inhibit_release(&ss);
    return fails ? 1 : 0;
}

static int self_test(void) {
    test_mode = TRUE;
    if (!is_denial_platform()) return self_test_pc();
    recover_stale_mic();
    char init_s1[8] = {0}, init_s2[8] = {0};
    amixer_get_switch("ADC1 Switch", init_s1, sizeof(init_s1));
    amixer_get_switch("ADC1_MIXER Switch", init_s2, sizeof(init_s2));
    App ss = {0};
    ss_inhibit_acquire(&ss);
    wake_screen();
    TestCase cases[] = {
        {324, 30,  2, 0, "mp4",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {324, 30, 50, 0, "mp4",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {162, 90,  8, 1, "mp4",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {162,120,  8, 1, "mp4",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {324, 90, 10, 1, "mkv",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {486, 90,  8, 1, "mp4",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {324,120,  8, 1, "mkv",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "mkv",  "h264", "device", "aac",192,   6,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "mkv",  "h264", "mic",    "mp3",128,   0, -6, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "mkv",  "h264", "both",   "wav",  0,   3, -3, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "mkv",  "h264", "device", "flac", 0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "mp4",  "h264", "device", "opus",160,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "mp4",  "h264", "mic",    "wav",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "mp4",  "h264", "mic",    "flac", 0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "mov",  "hevc", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "mov",  "h264", "device", "wav",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "avi",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30,  8, 1, "avi",  "vp9",  "device", "flac", 0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {162, 30,  8, 1, "webm", "vp9",  "mic",    "opus",96,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {162, 30,  8, 1, "webm", "av1",  "none",   "opus", 0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {162, 30,  8, 1, "mp4",  "av1",  "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {648, 30, 10, 0, "mp4",  "h264", "none",   "aac",  0,   0,  0, NULL, 0, 0, 0, NULL, NULL, NULL, NULL},
        {216, 30, 12, 1, "mp4",  "h264", "none",   "aac",  0,   0,  0,
         "rate_ctrl=cbr\ngop_sec=2\npreset=veryfast\nthreads=4\nbframes=2\n",
         0, 0, 0, "-minrate 12M", "-preset veryfast", "-bf 2", "-g 60"},
        {216, 30,  8, 1, "mkv",  "h264", "device", "aac",128,   0,  0,
         "rate_ctrl=crf\ncrf=28\ngop_sec=1\npreset=medium\nthreads=4\nzerolatency=1\n",
         0, 0, 0, "-crf 28", "-tune zerolatency", "-g 30", NULL},
        {216, 30,  8, 1, "mkv",  "h264", "none",   "aac",  0,   0,  0,
         "rate_ctrl=lossless\npreset=ultrafast\nthreads=2\n",
         0, 0, 0, "-qp 0", NULL, NULL, NULL},
        {162, 30,  8, 1, "webm", "vp9",  "none",   "opus",96,   0,  0,
         "rate_ctrl=crf\ncrf=32\npreset=veryfast\nthreads=4\n",
         0, 0, 0, "-crf 32 -b:v 0", "-cpu-used 7", NULL, NULL},
        {216, 30,  8, 1, "mp4",  "hevc", "none",   "aac",128,   0,  0,
         "rate_ctrl=crf\ncrf=30\npreset=ultrafast\nthreads=4\nzerolatency=0\n",
         0, 0, 0, "-crf 30", "-preset ultrafast", NULL, NULL},
        {216, 30,  8, 1, "mp4",  "h264", "mic",    "aac",160,   0,  3,
         "sample_rate=48000\nchannels=1\nmic_denoise=1\nmic_comp=1\nlimiter=1\n",
         0, 48000, 1, "afftdn=nr=12", "acompressor", "alimiter=limit=0.95:level=false", "-ar 48000 -ac 1"},
        {216, 30,  8, 1, "mp4",  "h264", "device", "mp3",192,   0,  0,
         "sample_rate=44100\nchannels=1\n",
         0, 44100, 1, "-ar 44100 -ac 1", NULL, NULL, NULL},
        {200, 30,  8, 1, "mp4",  "h264", "none",   "aac",  0,   0,  0,
         "scale_w=200\nscale_h=400\npreset=ultrafast\nthreads=4\n",
         400, 0, 0, "scale=200:400", NULL, NULL, NULL},
        {216, 30,  8, 1, "mp4",  "h264", "mic",    "aac",400,   0,  0,
         "mic_source=easyeffects_source\nsample_rate=48000\nchannels=2\n",
         0, 48000, 2, "-b:a 400k", "easyeffects_source", NULL, NULL},
        {216, 60,100, 1, "mp4",  "h264", "both",   "aac",160,   0,  0,
         "preset=superfast\nthreads=4\ngop_sec=1\nbframes=0\nlimiter=1\n",
         0, 0, 0, "-b:v 100M", "-preset superfast", "-g 60", NULL},
    };
    char dir[512];
    const char *tmp = g_getenv("TMPDIR");
    g_snprintf(dir, sizeof(dir), "%s/abala-selftest-XXXXXX", tmp ? tmp : "/tmp");
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    int fails = 0, ncases = (int)(sizeof(cases) / sizeof(cases[0]));
    int total = ncases + 1; /* +1 final ADC exact-restore check */
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const TestCase *t = &cases[i];
        wake_screen();
        char path[1024];
        g_snprintf(path, sizeof(path), "%s/case-%02d.%s", dir, (int)i, t->container);
        int eh = t->custom_h > 0 ? t->custom_h : t->size * 20 / 9;
        gboolean is_mic = t->audio_source &&
            (strcmp(t->audio_source, "mic") == 0 || strcmp(t->audio_source, "both") == 0);
        fprintf(stderr, "[%d/%d] %dx%d@%d %dM %s/%s %s %s ... ",
                (int)i + 1, ncases, t->size, eh, t->fps, t->bitrate,
                t->vcodec, t->container, t->audio_source ? t->audio_source : "none", t->audio_format);
        fflush(stderr);
        int rc = run_capture(t, path, 3, t->extra_profile);
        if (rc != 0) {
            fprintf(stderr, "FAIL capture rc=%d\n", rc);
            unlink(path); fails++; continue;
        }
        if (verify_output(path, t->size, eh, t->fps,
                          t->vcodec, t->container, t->audio_source,
                          t->audio_format, t->audio_kbps) != 0 ||
            verify_wrapper_args(t) != 0 ||
            verify_audio_extra(path, t->exp_sr, t->exp_ch, is_mic) != 0) {
            fprintf(stderr, "FAIL verify\n");
            unlink(path); fails++; continue;
        }
        struct stat st;
        stat(path, &st);
        fprintf(stderr, "OK (%.0f KB)\n", st.st_size / 1024.0);
        unlink(path);
    }
    rmdir(dir);
    unlink(profile_path());
    {
        char now1[8] = {0}, now2[8] = {0};
        amixer_get_switch("ADC1 Switch", now1, sizeof(now1));
        amixer_get_switch("ADC1_MIXER Switch", now2, sizeof(now2));
        gboolean adc_ok = strcmp(now1, init_s1) == 0 && strcmp(now2, init_s2) == 0 &&
                          access(mic_restore_path(), F_OK) != 0;
        fprintf(stderr, "Mic ADC restore after all tests: ADC1=%s(was %s) ADC1_MIXER=%s(was %s) %s\n",
                now1, init_s1, now2, init_s2, adc_ok ? "OK" : "FAIL");
        if (!adc_ok) {
            fails++;
            mic_adc_release_vals(init_s1, init_s2);
        }
    }
    fprintf(stderr, "Self-test: %d/%d passed\n", total - fails, total);
    unlink("/tmp/.abala-last-cmds");
    ss_inhibit_release(&ss);
    return fails ? 1 : 0;
}

static double stream_duration(const char *path) {
    char cmd[1024];
    g_snprintf(cmd, sizeof(cmd),
               "%s -v error -show_entries format=duration -of csv=p=0 '%s'", ffprobe_bin(), path);
    FILE *p = popen(cmd, "r");
    char buf[128] = {0};
    if (p) { read_all(p, buf, sizeof(buf)); pclose(p); }
    return g_strtod(buf, NULL);
}

typedef struct {
    App *a;
    gint64 deadline_us, seg_started_us, pause_obs_us;
    double min_expected_dur;
    double max_expected_dur;
    int step, phase;
    int *fails;
    char sink[256];
    int saved_raw;
    char paused_timer[64];
} GuiCycle;

static void gui_begin_cycle(GuiCycle *c, int step) {
    App *a = c->a;
    c->step = step;
    if (step == 0) {
        /* Default user path: MP4 + H.264 + Venus HW + mic+device + device duck */
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->container), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->vcodec), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->fps), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->encoder), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->resolution), 3);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->aformat), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->audio_src), 3);
        gtk_range_set_value(GTK_RANGE(a->bitrate), 8);
        gtk_range_set_value(GTK_RANGE(a->dev_slider), 60);
        gtk_range_set_value(GTK_RANGE(a->mic_slider), 50);
        c->min_expected_dur = 2.3;
        c->max_expected_dur = 5.5;
    } else if (step == 1) {
        /* WebM + VP9 + mic Opus with pause/resume segment concat */
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->container), 4);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->vcodec), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->aformat), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->resolution), 6);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->fps), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->audio_src), 2);
        gtk_range_set_value(GTK_RANGE(a->dev_slider), 50);
        gtk_range_set_value(GTK_RANGE(a->mic_slider), 50);
        const char *ct = CONTAINERS[combo_index(a->container)];
        const char *vc = VCODECS[combo_index(a->vcodec)];
        const char *af = AFORMATS[combo_index(a->aformat)];
        fprintf(stderr, "WebM compat auto-selected: v=%s a=%s\n", vc, af);
        if (strcmp(ct, "webm") != 0 || strcmp(vc, "vp9") != 0 || strcmp(af, "opus") != 0) {
            fprintf(stderr, "FAIL webm auto-compat (%s/%s/%s)\n", ct, vc, af);
            (*c->fails)++;
        }
        c->min_expected_dur = 2.3;
        c->max_expected_dur = 5.5;
    } else {
        /* Exit-during-recording: device audio with strong playback duck */
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->container), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->vcodec), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->fps), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->encoder), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->resolution), 5); /* 216x480 */
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->aformat), 0);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->audio_src), 1);
        gtk_range_set_value(GTK_RANGE(a->bitrate), 8);
        gtk_range_set_value(GTK_RANGE(a->dev_slider), 70); /* playback 48% */
        gtk_range_set_value(GTK_RANGE(a->mic_slider), 50);
        c->min_expected_dur = 1.0;
        c->max_expected_dur = 5.0;
    }
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(a->countdown), FALSE);
    a->active_tab = 0;
    sync_tab_buttons(a, 0);
    gtk_stack_set_visible_child_name(GTK_STACK(a->stack), "record");
    g_signal_emit_by_name(a->rec_btn, "clicked");
    c->seg_started_us = now_us();
    c->deadline_us = now_us() + 45 * G_USEC_PER_SEC;
    c->phase = (step < 2) ? 1 : 6;
    if (!a->recording || a->pid <= 0) {
        fprintf(stderr, "FAIL cycle %d did not start recording\n", step);
        (*c->fails)++;
    }
    if (gtk_widget_get_sensitive(a->resolution) ||
        gtk_widget_get_sensitive(a->fps) ||
        gtk_widget_get_sensitive(a->container) ||
        gtk_widget_get_sensitive(a->vcodec) ||
        gtk_widget_get_sensitive(a->aformat) ||
        gtk_widget_get_sensitive(a->audio_src)) {
        fprintf(stderr, "FAIL stream options not locked during capture\n");
        (*c->fails)++;
    }
    if (!gtk_widget_get_sensitive(a->bitrate)) {
        fprintf(stderr, "FAIL bitrate should stay editable during capture\n");
        (*c->fails)++;
    }
}

static void verify_cycle_result(GuiCycle *c) {
    App *a = c->a;
    const char *st = gtk_label_get_text(GTK_LABEL(a->status));
    const char *ext = c->step == 0 ? ".mp4" : ".webm";
    char *found = NULL;
    gboolean seg_left = FALSE;
    GDir *dir = g_dir_open(a->videos_dir, 0, NULL);
    if (dir) {
        const char *name;
        while ((name = g_dir_read_name(dir))) {
            if (strncmp(name, ".abala-seg-", 11) == 0 ||
                strncmp(name, ".abala-concat-", 14) == 0) seg_left = TRUE;
            if (name[0] != '.' && g_str_has_suffix(name, ext) && !found)
                found = g_build_filename(a->videos_dir, name, NULL);
        }
        g_dir_close(dir);
    }
    gboolean ok = (strncmp(st, "Saved:", 6) == 0) && found != NULL &&
                  !seg_left && a->segments == NULL && a->current_seg == NULL;
    fprintf(stderr, "GUI cycle %d pause/resume/stop/save: %s (%s, seg_left=%d)\n",
            c->step, ok ? "OK" : "FAIL", st, seg_left);
    if (!ok) (*c->fails)++;
    if (found) {
        char *cmd = g_strdup_printf("%s -v error -i '%s' -f null - 2>&1", ffmpeg_bin(), found);
        FILE *p = popen(cmd, "r");
        char derr[512] = {0};
        if (p) { read_all(p, derr, sizeof(derr)); pclose(p); }
        double dur = stream_duration(found);
        gboolean dec_ok = (*derr == '\0');
        gboolean dur_ok = (dur >= c->min_expected_dur && dur <= c->max_expected_dur);
        fprintf(stderr, "  decode=%s duration=%.2fs (expect %.1f..%.1f)%s\n",
                dec_ok ? "OK" : derr, dur, c->min_expected_dur, c->max_expected_dur,
                dur_ok ? "" : " FAIL");
        if (!dec_ok || !dur_ok) (*c->fails)++;
        g_free(cmd);

        char *cmd2 = g_strdup_printf(
            "%s -v error -show_entries stream=codec_name -of csv=p=0 '%s'", ffprobe_bin(), found);
        FILE *p2 = popen(cmd2, "r");
        char sbuf[256] = {0};
        if (p2) { read_all(p2, sbuf, sizeof(sbuf)); pclose(p2); }
        const char *vc = c->step == 0 ? "h264" : "vp9";
        const char *ac = c->step == 0 ? "aac" : "opus";
        if (!strstr(sbuf, vc) || !strstr(sbuf, ac)) {
            fprintf(stderr, "  FAIL expected %s+%s streams, got: %s\n", vc, ac, sbuf);
            (*c->fails)++;
        } else {
            fprintf(stderr, "  streams %s+%s OK\n", vc, ac);
        }
        g_free(cmd2);
        unlink(found);
        g_free(found);
    }
    if (!gtk_widget_get_sensitive(a->resolution) ||
        !gtk_widget_get_sensitive(a->container) ||
        !gtk_widget_get_sensitive(a->audio_src) ||
        !gtk_widget_get_sensitive(a->rec_btn) ||
        gtk_widget_get_sensitive(a->pause_btn)) {
        fprintf(stderr, "FAIL control lock state after save\n");
        (*c->fails)++;
    }
    if (c->sink[0] && c->saved_raw >= 0) {
        int now_raw = sink_volume_raw(c->sink);
        fprintf(stderr, "Duck restore cycle %d: saved=%d now=%d %s\n",
                c->step, c->saved_raw, now_raw,
                now_raw == c->saved_raw ? "OK" : "FAIL");
        if (now_raw != c->saved_raw) {
            (*c->fails)++;
            char val[32]; g_snprintf(val, sizeof(val), "%d", c->saved_raw);
            g_spawn_sync(NULL, (char *[]){pactl_bin(), "set-sink-volume", c->sink, val, NULL},
                         NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
        }
    }
}

static gboolean gui_poll_cb(gpointer data) {
    GuiCycle *c = (GuiCycle *)data;
    App *a = c->a;
    const char *st = gtk_label_get_text(GTK_LABEL(a->status));
    gint64 now = now_us();

    if (c->phase != 7 && now > c->deadline_us) {
        fprintf(stderr, "FAIL GUI timeout in phase %d (status=%s recording=%d paused=%d pausing=%d saving=%d pid=%d)\n",
                c->phase, st, a->recording, a->paused, a->pausing, a->saving, (int)a->pid);
        (*c->fails)++;
        cleanup_on_exit(a);
        gtk_main_quit();
        return G_SOURCE_REMOVE;
    }

    if (c->phase == 1) {
        if (now - c->seg_started_us < 1600 * 1000LL) return G_SOURCE_CONTINUE;
        g_signal_emit_by_name(a->pause_btn, "clicked");
        const char *st_now = gtk_label_get_text(GTK_LABEL(a->status));
        if (!a->paused || !a->pausing || strcmp(st_now, "Pausing...") != 0 ||
            gtk_widget_get_sensitive(a->pause_btn)) {
            fprintf(stderr, "FAIL pause click did not enter Pausing... (%s)\n", st_now);
            (*c->fails)++;
        }
        c->phase = 2;
        return G_SOURCE_CONTINUE;
    }

    if (c->phase == 2) {
        if (!(a->paused && !a->pausing && !a->recording && a->pid == 0 &&
              !a->current_seg && strcmp(st, "Paused") == 0))
            return G_SOURCE_CONTINUE;
        gboolean live = a->cap_sid > 0 && session_procs(a->cap_sid, 0);
        gboolean resume_lbl = strcmp(gtk_button_get_label(GTK_BUTTON(a->pause_btn)), "Resume") == 0;
        gboolean pause_sens = gtk_widget_get_sensitive(a->pause_btn);
        fprintf(stderr, "Cycle %d fully paused: procs_alive=%d pause_btn='%s' sens=%d status='%s'\n",
                c->step, live, gtk_button_get_label(GTK_BUTTON(a->pause_btn)), pause_sens, st);
        if (live || !resume_lbl || !pause_sens) (*c->fails)++;
        if (c->step == 0 && c->sink[0]) {
            int now_raw = sink_volume_raw(c->sink);
            fprintf(stderr, "Volume restored while paused: saved=%d now=%d %s\n",
                    c->saved_raw, now_raw, now_raw == c->saved_raw ? "OK" : "FAIL");
            if (now_raw != c->saved_raw) (*c->fails)++;
        }
        g_strlcpy(c->paused_timer, gtk_label_get_text(GTK_LABEL(a->timer)), sizeof(c->paused_timer));
        c->pause_obs_us = now;
        c->phase = 3;
        return G_SOURCE_CONTINUE;
    }

    if (c->phase == 3) {
        if (now - c->pause_obs_us < 700 * 1000LL) return G_SOURCE_CONTINUE;
        if (strcmp(gtk_label_get_text(GTK_LABEL(a->timer)), c->paused_timer) != 0 ||
            !strstr(c->paused_timer, "(paused)")) {
            fprintf(stderr, "FAIL timer not frozen while paused: '%s' vs '%s'\n",
                    gtk_label_get_text(GTK_LABEL(a->timer)), c->paused_timer);
            (*c->fails)++;
        }
        if (c->step == 0) gtk_range_set_value(GTK_RANGE(a->bitrate), 10);
        g_signal_emit_by_name(a->pause_btn, "clicked"); /* Resume */
        gboolean ok = a->recording && !a->paused && a->pid > 0 &&
                      g_list_length(a->segments) == 1;
        char *prof = read_file(profile_path(), NULL);
        gboolean prof_ok = (c->step != 0) || (prof && strstr(prof, "bitrate=10") != NULL);
        g_free(prof);
        fprintf(stderr, "Resume from paused: new segment started=%s segments=%u live bitrate applied=%s\n",
                ok ? "OK" : "FAIL", g_list_length(a->segments), prof_ok ? "OK" : "FAIL");
        if (!ok || !prof_ok) (*c->fails)++;
        c->seg_started_us = now_us();
        c->phase = 4;
        return G_SOURCE_CONTINUE;
    }

    if (c->phase == 4) {
        if (now - c->seg_started_us < 1700 * 1000LL) return G_SOURCE_CONTINUE;
        g_signal_emit_by_name(a->rec_btn, "clicked"); /* Stop and save */
        if (!a->saving || gtk_widget_get_sensitive(a->rec_btn)) {
            fprintf(stderr, "FAIL Stop and save did not enter saving state\n");
            (*c->fails)++;
        }
        c->phase = 5;
        return G_SOURCE_CONTINUE;
    }

    if (c->phase == 5) {
        if (!(a->ui_done && !a->saving && a->pid == 0)) return G_SOURCE_CONTINUE;
        verify_cycle_result(c);
        if (c->step == 0) {
            gui_begin_cycle(c, 1);
        } else {
            gui_begin_cycle(c, 2);
            c->phase = 6;
        }
        return G_SOURCE_CONTINUE;
    }

    if (c->phase == 6) {
        if (now - c->seg_started_us < 2000 * 1000LL) return G_SOURCE_CONTINUE;
        int during_raw = (c->sink[0] && c->saved_raw >= 0) ? sink_volume_raw(c->sink) : c->saved_raw;
        gboolean ducked = (c->sink[0] && c->saved_raw >= 0) ? (during_raw < c->saved_raw) : TRUE;
        fprintf(stderr, "Before Exit during recording: sink raw=%d (saved %d) ducked=%s\n",
                during_raw, c->saved_raw, ducked ? "yes" : "no");
        if (!ducked) (*c->fails)++;
        g_signal_emit_by_name(a->exit_btn, "clicked"); /* saves synchronously then quits */
        const char *st_now = gtk_label_get_text(GTK_LABEL(a->status));
        gboolean saved = a->ui_done && strncmp(st_now, "Saved:", 6) == 0;
        fprintf(stderr, "Exit during recording saved data: %s (%s)\n", saved ? "OK" : "FAIL", st_now);
        if (!saved) (*c->fails)++;
        c->phase = 7;
        return G_SOURCE_REMOVE;
    }

    return G_SOURCE_REMOVE;
}

/* Average luminance of the strongest-contrast pixels in an image (text ink). */
static double title_ink_luma(GdkPixbuf *pb, gboolean want_bright) {
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    int stride = gdk_pixbuf_get_rowstride(pb), ch = gdk_pixbuf_get_n_channels(pb);
    const guchar *d = gdk_pixbuf_get_pixels(pb);
    double sum = 0; long cnt = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const guchar *p = d + y * stride + x * ch;
            double lum = (0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2]) / 255.0;
            double alpha = ch == 4 ? p[3] / 255.0 : 1.0;
            if (want_bright && alpha > 0.85 && lum > 0.85) { sum += lum; cnt++; }
            if (!want_bright && alpha > 0.85 && lum < 0.15) { sum += lum; cnt++; }
        }
    }
    return cnt > 50 ? sum / cnt : -1.0;
}

static int gui_test(void) {
    test_mode = TRUE;
    if (!is_denial_platform()) setenv("ABLA_CAPTURE_SOURCE", "testsrc", 0);
    recover_stale_mic();
    char init_s1[8] = {0}, init_s2[8] = {0};
    amixer_get_switch("ADC1 Switch", init_s1, sizeof(init_s1));
    amixer_get_switch("ADC1_MIXER Switch", init_s2, sizeof(init_s2));
    App a;
    memset(&a, 0, sizeof(a));
    gtk_init(NULL, NULL);
    char tmp[] = "/tmp/abala-guitest-XXXXXX";
    if (!mkdtemp(tmp)) { perror("mkdtemp"); return 1; }
    build_ui(&a);
    ss_inhibit_acquire(&a);
    wake_screen();
    g_free(a.videos_dir);
    a.videos_dir = g_strdup(tmp);
    int fails = 0;

    /* New Audio & Video widgets present and populated */
    GtkTreeModel *mm = gtk_combo_box_get_model(GTK_COMBO_BOX(a.mic_device));
    GtkTreeModel *dm = gtk_combo_box_get_model(GTK_COMBO_BOX(a.dev_device));
    int nmic = gtk_tree_model_iter_n_children(mm, NULL);
    int ndev = gtk_tree_model_iter_n_children(dm, NULL);
    fprintf(stderr, "Device pickers: mic items=%d, playback items=%d\n", nmic, ndev);
    if (nmic < 2 || ndev < 1 || !a.rate_ctrl || !a.crf || !a.preset ||
        !a.mic_level || !a.dev_level || !a.duck_toggle) {
        fprintf(stderr, "FAIL new widgets missing/empty\n"); fails++;
    }
    /* Custom resolution + CRF enablement logic */
    gtk_combo_box_set_active(GTK_COMBO_BOX(a.resolution), NRES);
    if (gtk_widget_get_sensitive(a.custom_w) != TRUE) {
        fprintf(stderr, "FAIL custom W should be sensitive for Custom resolution\n"); fails++;
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(a.resolution), 3);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a.rate_ctrl), 2); /* CRF */
    if (gtk_widget_get_sensitive(a.crf) != TRUE || hw_allowed(&a)) {
        fprintf(stderr, "FAIL CRF spin / HW gating in CRF mode\n"); fails++;
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(a.rate_ctrl), 0); /* back to VBR */
    gtk_combo_box_set_active(GTK_COMBO_BOX(a.encoder), 0);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a.container), 0);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a.vcodec), 0);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a.fps), 1);
    if (gtk_widget_get_sensitive(a.crf) != FALSE) {
        fprintf(stderr, "FAIL CRF spin should be disabled in VBR mode\n"); fails++;
    }

    /* Tab 3: icon + title images must be real, non-empty images */
    GdkPixbuf *ipb = gtk_image_get_pixbuf(GTK_IMAGE(a.icon_img));
    GdkPixbuf *tpb = gtk_image_get_pixbuf(GTK_IMAGE(a.title_img));
    if (!ipb || gdk_pixbuf_get_width(ipb) < 64) {
        fprintf(stderr, "FAIL icon image empty\n"); fails++;
    } else {
        fprintf(stderr, "About icon: %dx%d OK\n",
                gdk_pixbuf_get_width(ipb), gdk_pixbuf_get_height(ipb));
    }
    if (!tpb || gdk_pixbuf_get_width(tpb) < 100) {
        fprintf(stderr, "FAIL nerd-font title image empty\n"); fails++;
    } else {
        fprintf(stderr, "About title image: %dx%d OK\n",
                gdk_pixbuf_get_width(tpb), gdk_pixbuf_get_height(tpb));
    }
    fprintf(stderr, "Theme: %s, accent #%02x%02x%02x\n",
            a.dark ? "dark (white fonts)" : "light (black fonts)",
            a.accent_r, a.accent_g, a.accent_b);

    /* Tab navigation w/ smooth transition */
    for (int i = 0; i < 3; i++) {
        g_signal_emit_by_name(a.tab_btn[i], "clicked");
        if (a.active_tab != i) { fprintf(stderr, "FAIL tab %d\n", i); fails++; }
        const char *name = gtk_stack_get_visible_child_name(GTK_STACK(a.stack));
        const char *want = i == 0 ? "record" : i == 1 ? "options" : "about";
        if (strcmp(name, want) != 0) { fprintf(stderr, "FAIL tab child %s\n", name); fails++; }
        GtkWidget *tp = gtk_widget_get_parent(a.tab_btn[i]);
        if (!tp || !gtk_widget_get_parent(tp)) {
            fprintf(stderr, "FAIL tab button %d not packed in tab bar\n", i); fails++;
        }
    }

    /* Tab 1: audio sources + sliders */
    for (int i = 0; i < (int)NASOURCE; i++) {
        gtk_combo_box_set_active(GTK_COMBO_BOX(a.audio_src), i);
        gboolean dev_on = gtk_widget_get_sensitive(a.dev_row);
        gboolean mic_on = gtk_widget_get_sensitive(a.mic_row);
        gboolean want_dev = (i == 1 || i == 3), want_mic = (i == 2 || i == 3);
        if (dev_on != want_dev || mic_on != want_mic) {
            fprintf(stderr, "FAIL slider sensitivity for source %s\n", ASOURCES[i]); fails++;
        }
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(a.audio_src), 3);
    gtk_range_set_value(GTK_RANGE(a.dev_slider), 100);
    if (!strstr(gtk_label_get_text(GTK_LABEL(a.dev_val)), "35%")) {
        fprintf(stderr, "FAIL dev slider label: %s\n",
                gtk_label_get_text(GTK_LABEL(a.dev_val))); fails++;
    }
    gtk_range_set_value(GTK_RANGE(a.mic_slider), 0);
    if (!strstr(gtk_label_get_text(GTK_LABEL(a.mic_val)), "-18 dB")) {
        fprintf(stderr, "FAIL mic slider label: %s\n",
                gtk_label_get_text(GTK_LABEL(a.mic_val))); fails++;
    }
    gtk_range_set_value(GTK_RANGE(a.dev_slider), 50);
    gtk_range_set_value(GTK_RANGE(a.mic_slider), 50);

    /* Tab 2: every container/vcodec/aformat obeys verified muxer matrix */
    for (int i = 0; i < (int)NCONTAINER; i++) {
        gtk_combo_box_set_active(GTK_COMBO_BOX(a.container), i);
        const char *ct = CONTAINERS[i];
        int vi = combo_index(a.vcodec), ai = combo_index(a.aformat);
        if (!container_allows_vcodec(ct, VCODECS[vi]) ||
            !container_allows_aformat(ct, AFORMATS[ai])) {
            fprintf(stderr, "FAIL compat for container %s\n", ct); fails++;
        }
        for (int v = 0; v < (int)NVCODEC; v++) {
            for (int af = 0; af < (int)NAFORMAT; af++) {
                gtk_combo_box_set_active(GTK_COMBO_BOX(a.vcodec), v);
                gtk_combo_box_set_active(GTK_COMBO_BOX(a.aformat), af);
                if (!container_allows_vcodec(ct, VCODECS[combo_index(a.vcodec)]) ||
                    !container_allows_aformat(ct, AFORMATS[combo_index(a.aformat)])) {
                    fprintf(stderr, "FAIL matrix cell %s/%s/%s\n", ct,
                            VCODECS[combo_index(a.vcodec)], AFORMATS[combo_index(a.aformat)]);
                    fails++;
                }
            }
        }
    }
    /* Confirm unsupported pairs never appear as active selection */
    struct { const char *ct; const char *bad_v; const char *bad_a; } bads[] = {
        {"avi", "hevc", "opus"}, {"mov", "vp9", "flac"}, {"webm", "h264", "aac"}
    };
    for (size_t i = 0; i < sizeof(bads)/sizeof(bads[0]); i++) {
        for (int c = 0; c < (int)NCONTAINER; c++)
            if (strcmp(CONTAINERS[c], bads[i].ct) == 0)
                gtk_combo_box_set_active(GTK_COMBO_BOX(a.container), c);
        for (int v = 0; v < (int)NVCODEC; v++)
            if (strcmp(VCODECS[v], bads[i].bad_v) == 0)
                gtk_combo_box_set_active(GTK_COMBO_BOX(a.vcodec), v);
        for (int af = 0; af < (int)NAFORMAT; af++)
            if (strcmp(AFORMATS[af], bads[i].bad_a) == 0)
                gtk_combo_box_set_active(GTK_COMBO_BOX(a.aformat), af);
        if (!container_allows_vcodec(CONTAINERS[combo_index(a.container)], VCODECS[combo_index(a.vcodec)]) ||
            !container_allows_aformat(CONTAINERS[combo_index(a.container)], AFORMATS[combo_index(a.aformat)])) {
            fprintf(stderr, "FAIL incompatible pair remained selected in %s\n", bads[i].ct);
            fails++;
        }
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(a.container), 0);
    for (int i = 0; i < (int)NAFORMAT; i++) {
        gtk_combo_box_set_active(GTK_COMBO_BOX(a.aformat), i);
        int ai = combo_index(a.aformat);
        gboolean want_sens = !(strcmp(AFORMATS[ai], "wav") == 0 || strcmp(AFORMATS[ai], "flac") == 0);
        if (gtk_widget_get_sensitive(a.akbps) != want_sens) {
            fprintf(stderr, "FAIL kbps sensitivity for %s\n", AFORMATS[ai]); fails++;
        }
        gtk_range_set_value(GTK_RANGE(a.akbps), 96);
        if (!strstr(gtk_label_get_text(GTK_LABEL(a.audio_info)), "96 kbit/s") &&
            strcmp(AFORMATS[ai], "wav") != 0 && strcmp(AFORMATS[ai], "flac") != 0) {
            fprintf(stderr, "FAIL kbps label for %s\n", AFORMATS[ai]); fails++;
        }
    }
    const int brs[] = {BITRATE_MIN, 25, BITRATE_MAX};
    for (size_t i = 0; i < 3; i++) {
        gtk_range_set_value(GTK_RANGE(a.bitrate), brs[i]);
        char want[32];
        g_snprintf(want, sizeof(want), "%d Mbit/s", brs[i]);
        if (!strstr(gtk_label_get_text(GTK_LABEL(a.info)), want)) {
            fprintf(stderr, "FAIL bitrate %s\n", want); fails++;
        }
    }
    for (int i = 0; i < (int)NFPS; i++) {
        gtk_combo_box_set_active(GTK_COMBO_BOX(a.fps), i);
        char want[32];
        g_snprintf(want, sizeof(want), "%d fps", FPS_OPTIONS[i]);
        if (!strstr(gtk_label_get_text(GTK_LABEL(a.info)), want)) {
            fprintf(stderr, "FAIL fps %s\n", want); fails++;
        }
        if (FPS_OPTIONS[i] >= 90 && combo_index(a.encoder) != 1) {
            fprintf(stderr, "FAIL 90/120 must use software encoder\n"); fails++;
        }
    }

    /* Theme check: dark -> white title font pixels, light -> black title pixels */
    int saved_dark = a.dark;
    a.dark = 1;
    apply_visuals(&a);
    GdkPixbuf *dark_t = gtk_image_get_pixbuf(GTK_IMAGE(a.title_img));
    double dlum = dark_t ? title_ink_luma(dark_t, TRUE) : -1;
    a.dark = 0;
    apply_visuals(&a);
    GdkPixbuf *light_t = gtk_image_get_pixbuf(GTK_IMAGE(a.title_img));
    double llum = light_t ? title_ink_luma(light_t, FALSE) : -1;
    fprintf(stderr, "Theme title pixels: dark-mode white luma=%.3f, light-mode black luma=%.3f\n",
            dlum, llum);
    if (dlum < 0.85 || llum < 0.0 || llum > 0.15) {
        fprintf(stderr, "FAIL title font color theming\n"); fails++;
    }
    a.dark = saved_dark;
    apply_visuals(&a);

    /* Real GUI capture cycles: pause/resume/stop (MP4 & WebM) + Exit mid-record */
    char *def_sink = run_capture_out((const char *[]){pactl_bin(), "get-default-sink", NULL});
    GuiCycle c;
    memset(&c, 0, sizeof(c));
    c.a = &a;
    c.fails = &fails;
    if (def_sink) {
        g_strstrip(def_sink);
        g_strlcpy(c.sink, def_sink, sizeof(c.sink));
        c.saved_raw = sink_volume_raw(c.sink);
        g_free(def_sink);
    }
    wake_screen();
    gui_begin_cycle(&c, 0);
    c.phase = 1;
    g_timeout_add(200, gui_poll_cb, &c);
    gtk_main();

    /* Verify Exit-cycle artifact left in test dir decodes cleanly */
    char *exit_file = NULL;
    gboolean leftover_hidden = FALSE;
    GDir *dcheck = g_dir_open(tmp, 0, NULL);
    if (dcheck) {
        const char *name;
        while ((name = g_dir_read_name(dcheck))) {
            if (name[0] == '.') leftover_hidden = TRUE;
            else if (!exit_file) exit_file = g_build_filename(tmp, name, NULL);
        }
        g_dir_close(dcheck);
    }
    gboolean exit_ok = exit_file != NULL && !leftover_hidden;
    if (exit_file) {
        char *cmd = g_strdup_printf("%s -v error -i '%s' -f null - 2>&1", ffmpeg_bin(), exit_file);
        FILE *p = popen(cmd, "r");
        char derr[512] = {0};
        if (p) { read_all(p, derr, sizeof(derr)); pclose(p); }
        double dur = stream_duration(exit_file);
        char *cmd2 = g_strdup_printf("%s -v error -show_entries stream=codec_name -of csv=p=0 '%s'", ffprobe_bin(), exit_file);
        FILE *p2 = popen(cmd2, "r");
        char sbuf[256] = {0};
        if (p2) { read_all(p2, sbuf, sizeof(sbuf)); pclose(p2); }
        fprintf(stderr, "Exit-cycle file decode clean=%d dur=%.2fs streams=[%s] leftover_hidden=%d\n",
                *derr == '\0', dur, sbuf, leftover_hidden);
        if (*derr != '\0' || dur < 1.0 || dur > 5.5 ||
            !strstr(sbuf, "h264") || !strstr(sbuf, "aac")) exit_ok = FALSE;
        g_free(cmd); g_free(cmd2);
        unlink(exit_file);
        g_free(exit_file);
    }
    if (exit_ok) fprintf(stderr, "Exit-during-recording verification OK\n");
    else { fprintf(stderr, "FAIL Exit-during-recording verification\n"); fails++; }
    rmdir(tmp);

    if (c.sink[0] && c.saved_raw >= 0) {
        int now_raw = sink_volume_raw(c.sink);
        fprintf(stderr, "Final volume restore after Exit: saved=%d now=%d %s\n",
                c.saved_raw, now_raw, now_raw == c.saved_raw ? "OK" : "FAIL");
        if (now_raw != c.saved_raw) fails++;
    }
    if (access(profile_path(), F_OK) == 0 || access(restore_path(), F_OK) == 0 ||
        access(mic_restore_path(), F_OK) == 0) {
        fprintf(stderr, "FAIL profile/restore file left behind after Exit\n"); fails++;
    }
    {
        char now1[8] = {0}, now2[8] = {0};
        amixer_get_switch("ADC1 Switch", now1, sizeof(now1));
        amixer_get_switch("ADC1_MIXER Switch", now2, sizeof(now2));
        gboolean ok = strcmp(now1, init_s1) == 0 && strcmp(now2, init_s2) == 0;
        fprintf(stderr, "Final ADC1 restore after GUI cycles: %s/%s (was %s/%s) %s\n",
                now1, now2, init_s1, init_s2, ok ? "OK" : "FAIL");
        if (!ok) { fails++; mic_adc_release_vals(init_s1, init_s2); }
    }
    fprintf(stderr, "GUI total failures: %d\n", fails);
    ss_inhibit_release(&a);
    return fails ? 1 : 0;
}


/* Render dark/light snapshots of all three tabs via gtk_widget_draw.
   One tab per timeout tick lets GTK complete layout allocation cleanly. */
typedef struct { App *a; const char *dir; int idx; } SnapCtx;

static gboolean snap_step_cb(gpointer data) {
    SnapCtx *sc = (SnapCtx *)data;
    App *a = sc->a;
    if (sc->idx >= 6) { gtk_main_quit(); return G_SOURCE_REMOVE; }
    gboolean dark = sc->idx < 3;
    int t = sc->idx % 3;
    a->dark = dark ? 1 : 0;
    read_accent(a);
    apply_visuals(a);

    gtk_stack_set_transition_duration(GTK_STACK(a->stack), 0);
    sync_tab_buttons(a, t);
    a->active_tab = t;
    const char *names[] = {"record", "options", "about"};
    gtk_stack_set_visible_child_name(GTK_STACK(a->stack), names[t]);

    gtk_widget_show_all(a->window);
    gtk_window_set_default_size(GTK_WINDOW(a->window), 520, 920);
    for (int pass = 0; pass < 8; pass++) {
        while (gtk_events_pending()) gtk_main_iteration();
        g_main_context_iteration(NULL, FALSE);
    }

    const int W = 520, H = 920;
    GtkAllocation wa = {0, 0, W, H};
    gtk_widget_size_allocate(a->window, &wa);
    for (int pass = 0; pass < 4; pass++) {
        while (gtk_events_pending()) gtk_main_iteration();
        g_main_context_iteration(NULL, FALSE);
        gtk_widget_size_allocate(a->window, &wa);
    }

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
    cairo_t *cr = cairo_create(surf);
    paint_backdrop(a, cr, W, H);
    gtk_widget_draw(a->window, cr);
    cairo_destroy(cr);

    char path[1024];
    g_snprintf(path, sizeof(path), "%s/%s-tab%d.png", sc->dir, dark ? "dark" : "light", t + 1);
    cairo_surface_write_to_png(surf, path);
    cairo_surface_destroy(surf);
    if (t == 1) {
        int vx = 0, vy = 0, bx = 0, by = 0, rx = 0, ry = 0, cx = 0, cy = 0;
        GtkAllocation vc_a, br_a, rs_a, ct_a, st_a;
        gtk_widget_translate_coordinates(a->vcodec, a->stack, 0, 0, &vx, &vy);
        gtk_widget_translate_coordinates(a->bitrate, a->stack, 0, 0, &bx, &by);
        gtk_widget_translate_coordinates(a->resolution, a->stack, 0, 0, &rx, &ry);
        gtk_widget_translate_coordinates(a->container, a->stack, 0, 0, &cx, &cy);
        gtk_widget_get_allocation(a->vcodec, &vc_a);
        gtk_widget_get_allocation(a->bitrate, &br_a);
        gtk_widget_get_allocation(a->resolution, &rs_a);
        gtk_widget_get_allocation(a->container, &ct_a);
        gtk_widget_get_allocation(a->stack, &st_a);
        fprintf(stderr, "Tab2 rel-to-stack: vcodec=%d..%d bitrate=%d..%d res=%d..%d cont=%d..%d stack_h=%d\n",
                vy, vy + vc_a.height, by, by + br_a.height,
                ry, ry + rs_a.height, cy, cy + ct_a.height, st_a.height);
    }
    fprintf(stderr, "snapshot written: %s (%dx%d alloc, dark=%d)\n",
            path, gtk_widget_get_allocated_width(a->window),
            gtk_widget_get_allocated_height(a->window), a->dark);
    sc->idx++;
    g_timeout_add(100, snap_step_cb, sc);
    return G_SOURCE_REMOVE;
}

static int snapshot_mode(const char *dir) {
    g_mkdir_with_parents(dir, 0755);
    App a;
    memset(&a, 0, sizeof(a));
    gtk_init(NULL, NULL);
    build_ui(&a);
    if (a.theme_src) { g_source_remove(a.theme_src); a.theme_src = 0; }
    gtk_widget_show_all(a.window);
    SnapCtx sc = {&a, dir, 0};
    g_timeout_add(200, snap_step_cb, &sc);
    gtk_main();
    refresh_visuals(&a);
    cleanup_on_exit(&a);
    return 0;
}

/* ---------- live Dynamic Island verification (isolated /tmp, no settings) ---------- */
typedef struct {
    App a;
    char dir[256];
    char tmp[128];
    int step;
    int polls;
} LiveIslandCtx;

static void live_shot(const char *dir, const char *name) {
    char path[512];
    g_snprintf(path, sizeof(path), "%s/%s.png", dir, name);
    char *argv[] = { (char *)"/usr/bin/grim", path, NULL };
    int status = 0;
    g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                 NULL, NULL, &status, NULL);
    fprintf(stderr, "LIVE grim %s rc=%d\n", name,
            WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

static gboolean live_step_cb(gpointer data) {
    LiveIslandCtx *lc = (LiveIslandCtx *)data;
    App *a = &lc->a;
    gboolean st_exists = access(island_state_path(), F_OK) == 0;
    pid_t st_pid = island_read_pid(island_state_path());

    if (lc->step == 0) {
        live_shot(lc->dir, "00-idle");
        fprintf(stderr, "LIVE idle: st_exists=%d paused=%d rec=%d\n", st_exists, a->paused, a->recording);
        begin_capture(a);
        lc->step = 1;
        g_timeout_add(3500, live_step_cb, lc);
        return G_SOURCE_REMOVE;
    }
    if (lc->step == 1) {
        live_shot(lc->dir, "01-recording");
        fprintf(stderr, "LIVE recording1: st_exists=%d st_pid=%d helper=%d rec=%d paused=%d\n",
                st_exists, (int)st_pid, (int)a->island_helper_pid, a->recording, a->paused);
        on_pause_clicked(NULL, a);
        lc->step = 2;
        g_timeout_add(3000, live_step_cb, lc);
        return G_SOURCE_REMOVE;
    }
    if (lc->step == 2) {
        /* Only screenshot once segment close finished (fully paused). */
        if (a->pausing && lc->polls++ < 20) {
            g_timeout_add(250, live_step_cb, lc);
            return G_SOURCE_REMOVE;
        }
        st_exists = access(island_state_path(), F_OK) == 0;
        live_shot(lc->dir, "02-paused");
        fprintf(stderr, "LIVE paused: st_exists=%d paused=%d pausing=%d pause_label='%s'\n",
                st_exists, a->paused, a->pausing,
                gtk_button_get_label(GTK_BUTTON(a->pause_btn)));
        on_pause_clicked(NULL, a);
        lc->polls = 0;
        lc->step = 3;
        g_timeout_add(3000, live_step_cb, lc);
        return G_SOURCE_REMOVE;
    }
    if (lc->step == 3) {
        live_shot(lc->dir, "03-resumed");
        fprintf(stderr, "LIVE recording2: st_exists=%d st_pid=%d rec=%d paused=%d\n",
                st_exists, (int)st_pid, a->recording, a->paused);
        on_stop(a);
        lc->step = 4;
        lc->polls = 0;
        g_timeout_add(1000, live_step_cb, lc);
        return G_SOURCE_REMOVE;
    }
    if (lc->step == 4) {
        if (a->saving && lc->polls++ < 30) {
            g_timeout_add(300, live_step_cb, lc);
            return G_SOURCE_REMOVE;
        }
        st_exists = access(island_state_path(), F_OK) == 0;
        live_shot(lc->dir, "04-stopped");
        fprintf(stderr, "LIVE stopped: st_exists=%d rec=%d saving=%d status='%s'\n",
                st_exists, a->recording, a->saving,
                gtk_label_get_text(GTK_LABEL(a->status)));
        cleanup_on_exit(a);
        lc->step = 5;
        g_timeout_add(1500, live_step_cb, lc);
        return G_SOURCE_REMOVE;
    }

    st_exists = access(island_state_path(), F_OK) == 0;
    live_shot(lc->dir, "05-after-exit");
    fprintf(stderr, "LIVE after-exit: st_exists=%d helper=%d cleaned=%d\n",
            st_exists, (int)a->island_helper_pid, a->cleaned_up);

    /* Clean up the temporary test recordings and directory. */
    GDir *gd = g_dir_open(lc->tmp, 0, NULL);
    if (gd) {
        const char *nm;
        while ((nm = g_dir_read_name(gd)) != NULL) {
            char fp[512];
            g_snprintf(fp, sizeof(fp), "%s/%s", lc->tmp, nm);
            unlink(fp);
        }
        g_dir_close(gd);
    }
    rmdir(lc->tmp);
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}

static int island_live_mode(const char *dir) {
    LiveIslandCtx lc;
    memset(&lc, 0, sizeof(lc));
    g_snprintf(lc.dir, sizeof(lc.dir), "%s", dir);
    g_mkdir_with_parents(lc.dir, 0755);
    g_snprintf(lc.tmp, sizeof(lc.tmp), "%s", "/tmp/abala-isl-XXXXXX");
    if (!mkdtemp(lc.tmp)) { perror("mkdtemp"); return 1; }

    build_ui(&lc.a);
    g_free(lc.a.videos_dir);
    lc.a.videos_dir = g_strdup(lc.tmp);
    gtk_label_set_text(GTK_LABEL(lc.a.path_label), lc.a.videos_dir);
    gtk_combo_box_set_active(GTK_COMBO_BOX(lc.a.audio_src), 0); /* no audio capture */
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(lc.a.duck_toggle), FALSE);
    gtk_combo_box_set_active(GTK_COMBO_BOX(lc.a.resolution), 4);
    gtk_combo_box_set_active(GTK_COMBO_BOX(lc.a.fps), 0);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(lc.a.countdown), FALSE);
    g_timeout_add(1500, live_step_cb, &lc);
    gtk_main();
    cleanup_on_exit(&lc.a);
    return 0;
}

static int island_self_test(void) {
    const char *sp = island_state_path();
    int rc = 0;
    if (access(sp, F_OK) == 0) {
        fprintf(stderr, "island-test: state file already exists (%s), aborting safely\n", sp);
        return 2;
    }
    App a;
    memset(&a, 0, sizeof(a));
    island_helper_start(&a);
    pid_t hp = (pid_t)a.island_helper_pid;
    long st_pid = (long)island_read_pid(sp);
    char cmd[256] = {0}, comm[64] = {0}, p[128];
    snprintf(p, sizeof(p), "/proc/%d/cmdline", (int)hp);
    int fd = open(p, O_RDONLY);
    if (fd >= 0) { ssize_t n = read(fd, cmd, sizeof(cmd) - 1); close(fd); (void)n; }
    snprintf(p, sizeof(p), "/proc/%d/comm", (int)hp);
    fd = open(p, O_RDONLY);
    if (fd >= 0) { ssize_t n = read(fd, comm, sizeof(comm) - 1); close(fd); comm[strcspn(comm, "\n")] = 0; (void)n; }

    int lfd = open(island_lock_path(), O_RDWR);
    int lock_busy = 0;
    if (lfd >= 0) {
        lock_busy = (flock(lfd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) ? 1 : 0;
        flock(lfd, LOCK_UN);
        close(lfd);
    }
    fprintf(stderr, "island-test active: helper=%d state_pid=%ld cmdline='%s' comm='%s' lock_held=%d\n",
            (int)hp, st_pid, cmd, comm, lock_busy);
    if (hp <= 0 || st_pid != hp || strcmp(cmd, "screen-record") != 0 ||
        strcmp(comm, "screen-record") != 0 || !lock_busy) rc = 1;

    island_helper_stop(&a);
    gboolean gone = access(sp, F_OK) != 0;
    int lfd2 = open(island_lock_path(), O_RDWR);
    int lock_free_now = 0;
    if (lfd2 >= 0) {
        lock_free_now = (flock(lfd2, LOCK_EX | LOCK_NB) == 0) ? 1 : 0;
        if (lock_free_now) flock(lfd2, LOCK_UN);
        close(lfd2);
    }
    fprintf(stderr, "island-test stopped: state_gone=%d lock_free=%d\n", gone, lock_free_now);
    if (!gone || !lock_free_now) rc = 1;
    return rc;
}

static int export_icons(const char *dir) {
    g_mkdir_with_parents(dir, 0755);
    App a;
    memset(&a, 0, sizeof(a));
    a.dark = TRUE;
    a.accent_r = 156; a.accent_g = 166; a.accent_b = 63;
    GdkPixbuf *icon = make_icon_pixbuf(&a);
    GdkPixbuf *title = make_title_pixbuf(&a);
    char *ip = g_build_filename(dir, "icon.png", NULL);
    char *tp = g_build_filename(dir, "title.png", NULL);
    gboolean ok = icon && gdk_pixbuf_save(icon, ip, "png", NULL, NULL) &&
                  title && gdk_pixbuf_save(title, tp, "png", NULL, NULL);
    g_free(ip); g_free(tp);
    if (icon) g_object_unref(icon);
    if (title) g_object_unref(title);
    fprintf(stderr, "%s: exported icon.png and title.png to %s\n",
            ok ? "OK" : "FAIL", dir);
    return ok ? 0 : 1;
}

static void print_usage(void) {
    printf("Abala Recorder - GTK3 screen recorder with per-source audio controls\n\n"
           "Usage: abala-recorder [options]\n"
           "  (no options)          launch the GUI\n"
           "  --version             print version\n"
           "  --export-icons <dir>  render icon.png and title.png headlessly\n"
           "  --test                run capture self-tests\n"
           "  --gui-test            run widget + capture-cycle tests\n\n"
           "Capture backend: Denial screen-record.real on Denial; abala-capture on Linux PCs\n"
           "(ABLA_CAPTURE_SOURCE=auto|wayland|x11|testsrc, auto by default).\n");
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--version") == 0) {
        printf("Abala Recorder 1.1.0\n");
        return 0;
    }
    if (argc > 1 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        print_usage();
        return 0;
    }
    if (argc > 2 && strcmp(argv[1], "--export-icons") == 0) return export_icons(argv[2]);
    g_main_argc = argc;
    g_main_argv = argv;
    if (argc > 1 && strcmp(argv[1], "--island-test") == 0) return island_self_test();
    if (argc > 2 && strcmp(argv[1], "--island-live") == 0) {
        const char *ldir = argv[2];
        gtk_init(&argc, &argv);
        test_mode = TRUE;
        island_live_test = TRUE;
        return island_live_mode(ldir);
    }
    if (argc > 1 && strcmp(argv[1], "--test") == 0) { test_mode = TRUE; return self_test(); }
    if (argc > 1 && strcmp(argv[1], "--gui-test") == 0) { test_mode = TRUE; return gui_test(); }
    if (argc > 2 && strcmp(argv[1], "--snapshots") == 0) { test_mode = TRUE; return snapshot_mode(argv[2]); }
    App a;
    memset(&a, 0, sizeof(a));
    gtk_init(&argc, &argv);
    build_ui(&a);
    gtk_main();
    cleanup_on_exit(&a);
    return 0;
}
