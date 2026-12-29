/* abala-capture - PC (non-Denial) screen capture producer for Abala Recorder.
 *
 * Mimics the contract of `screen-record.real capture`:
 *   abala-capture capture --size WxH --fps FPS -- <ffmpeg output args...>
 *
 * - Process name is set to "screen-record" (13 chars, fits Linux comm) so
 *   Abala's session_recorders_only() pipe-close fallback works identically.
 * - Spawns the consumer via execvp("ffmpeg", ...):
 *     ffmpeg -f rawvideo -pix_fmt bgr0 -video_size WxH -framerate FPS -i pipe:0 <args>
 *   With Abala's lib_dir() first in PATH (and next to this binary when installed
 *   together), "ffmpeg" resolves to Abala's ffmpeg wrapper, which applies codecs,
 *   audio capture and muxing.
 * - Spawns a real-time raw bgr0 frame producer in its OWN process group:
 *     testsrc : ffmpeg -re -f lavfi -i testsrc=...   (deterministic tests)
 *     x11     : ffmpeg -f x11grab ...                (X11 / XWayland screens)
 *     wayland : python3 abala-portal.py W H FPS      (xdg-desktop-portal PipeWire)
 * - Clean stop on SIGINT/SIGTERM/SIGHUP (or parent death -> SIGTERM):
 *   stops and reaps the producer, closes our pipe write end so the consumer
 *   sees clean EOF and writes a valid trailer, then reaps the consumer.
 * - Also stops cleanly if the producer exits on its own (e.g. user clicks the
 *   desktop's "Stop sharing" button -> portal Closed signal, or x11grab error).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void exe_dir(char *buf, size_t cap) {
    ssize_t n = readlink("/proc/self/exe", buf, cap - 1);
    if (n < 0) {
        snprintf(buf, cap, ".");
        return;
    }
    buf[n] = '\0';
    char *slash = strrchr(buf, '/');
    if (slash) *slash = '\0';
    else snprintf(buf, cap, ".");
}

static void find_portal_script(const char *dir, char *out, size_t cap) {
    const char *env = getenv("ABLA_PORTAL_SCRIPT");
    if (env && *env) {
        snprintf(out, cap, "%s", env);
        return;
    }
    char cand[PATH_MAX];
    snprintf(cand, sizeof(cand), "%s/abala-portal.py", dir);
    if (access(cand, R_OK) == 0) {
        snprintf(out, cap, "%s", cand);
        return;
    }
    const char *ld = getenv("ABLA_LIB_DIR");
    if (ld && *ld) {
        snprintf(cand, sizeof(cand), "%s/abala-portal.py", ld);
        if (access(cand, R_OK) == 0) {
            snprintf(out, cap, "%s", cand);
            return;
        }
    }
    snprintf(out, cap, "%s/abala-portal.py", dir);
}

int main(int argc, char **argv) {
    prctl(PR_SET_NAME, "screen-record", 0, 0, 0);
    pid_t orig_ppid = getppid();
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() != orig_ppid) _exit(1);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    const char *size_arg = NULL;
    int fps = 30;
    int dash = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { dash = i; break; }
        if ((strcmp(argv[i], "--size") == 0 || strcmp(argv[i], "-s") == 0) && i + 1 < argc)
            size_arg = argv[++i];
        else if ((strcmp(argv[i], "--fps") == 0 || strcmp(argv[i], "-r") == 0) && i + 1 < argc)
            fps = atoi(argv[++i]);
    }

    int w = 0, h = 0;
    if (size_arg) {
        if (strchr(size_arg, 'x')) sscanf(size_arg, "%dx%d", &w, &h);
        else {
            w = atoi(size_arg);
            h = (w * 20 / 9 + 1) & ~1;
        }
    }
    if (w <= 0) w = 1280;
    if (h <= 0) h = (w * 9 / 16);
    w = w < 16 ? 16 : (w > 8192 ? 8192 : w);
    h = h < 16 ? 16 : (h > 8192 ? 8192 : h);
    w &= ~1;
    h &= ~1;
    if (fps < 1) fps = 30;
    if (fps > 240) fps = 240;

    char dir[PATH_MAX] = ".";
    exe_dir(dir, sizeof(dir));
    char portal_script[PATH_MAX];
    find_portal_script(dir, portal_script, sizeof(portal_script));

    /* Choose capture source: explicit env or session auto-detection. */
    const char *src_env = getenv("ABLA_CAPTURE_SOURCE");
    const char *src = NULL;
    if (src_env && *src_env && strcmp(src_env, "auto") != 0) {
        src = src_env;
    } else {
        const char *st = getenv("XDG_SESSION_TYPE");
        int wayland = (st && strcmp(st, "wayland") == 0) ||
                      (getenv("WAYLAND_DISPLAY") && (!st || strcmp(st, "x11") != 0));
        int have_portal = access(portal_script, R_OK) == 0;
        if (wayland && have_portal) src = "wayland";
        else if (getenv("DISPLAY") && *getenv("DISPLAY")) src = "x11";
        else if (have_portal) src = "wayland";
        else src = "testsrc";
    }
    if (strcmp(src, "wayland") != 0 && strcmp(src, "x11") != 0 &&
        strcmp(src, "testsrc") != 0) {
        fprintf(stderr, "abala-capture: unknown ABLA_CAPTURE_SOURCE '%s', using testsrc\n", src);
        src = "testsrc";
    }

    /* Put the ffmpeg wrapper's directory first in PATH when present:
       1) ABLA_LIB_DIR, 2) directory containing this binary (installed lib_dir). */
    const char *oldpath = getenv("PATH");
    if (!oldpath) oldpath = "/usr/local/bin:/usr/bin:/bin";
    char p1[PATH_MAX * 2];
    snprintf(p1, sizeof(p1), "%s:%s", dir, oldpath);
    const char *ld = getenv("ABLA_LIB_DIR");
    char p2[PATH_MAX * 3];
    if (ld && *ld) snprintf(p2, sizeof(p2), "%s:%s", ld, p1);
    else snprintf(p2, sizeof(p2), "%s", p1);
    setenv("PATH", p2, 1);

    fprintf(stderr, "abala-capture: source=%s size=%dx%d fps=%d\n", src, w, h, fps);
    fflush(stderr);

    int pfd[2];
    if (pipe(pfd) < 0) {
        perror("abala-capture pipe");
        return 1;
    }

    char wh[32], fps_str[16], ws[16], hs[16];
    snprintf(wh, sizeof(wh), "%dx%d", w, h);
    snprintf(fps_str, sizeof(fps_str), "%d", fps);
    snprintf(ws, sizeof(ws), "%d", w);
    snprintf(hs, sizeof(hs), "%d", h);

    /* Consumer: ffmpeg -f rawvideo -pix_fmt bgr0 -video_size WxH -framerate FPS -i pipe:0 <after --> */
    int extra_n = (dash >= 0) ? (argc - dash - 1) : 0;
    char **cargs = calloc((size_t)(12 + extra_n + 1), sizeof(char *));
    if (!cargs) { perror("calloc"); return 1; }
    int ci = 0;
    cargs[ci++] = (char *)"ffmpeg";
    cargs[ci++] = (char *)"-f";
    cargs[ci++] = (char *)"rawvideo";
    cargs[ci++] = (char *)"-pix_fmt";
    cargs[ci++] = (char *)"bgr0";
    cargs[ci++] = (char *)"-video_size";
    cargs[ci++] = wh;
    cargs[ci++] = (char *)"-framerate";
    cargs[ci++] = fps_str;
    cargs[ci++] = (char *)"-i";
    cargs[ci++] = (char *)"pipe:0"; /* index 10 -> args[pipe_idx-2] == args[8] == fps */
    for (int k = 0; k < extra_n; k++) cargs[ci++] = argv[dash + 1 + k];
    cargs[ci] = NULL;

    pid_t cons_pid = fork();
    if (cons_pid < 0) {
        perror("abala-capture fork consumer");
        close(pfd[0]); close(pfd[1]);
        free(cargs);
        return 1;
    }
    if (cons_pid == 0) {
        /* Own process group (same session) so signals aimed at abala-capture's
           process group (kill(-pid, SIGINT)) never reach ffmpeg: ffmpeg stops
           via clean EOF on its stdin pipe and writes a valid container trailer,
           matching screen-record.real's process layout. */
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        dup2(pfd[0], STDIN_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        execvp("ffmpeg", cargs);
        perror("abala-capture execvp ffmpeg");
        _exit(127);
    }

    /* Consumer child closed both pipe fds after dup2: it holds only the read end. */
    close(pfd[0]);

    pid_t prod_pid = fork();
    if (prod_pid < 0) {
        perror("abala-capture fork producer");
        close(pfd[1]);
        kill(cons_pid, SIGTERM);
        int st;
        waitpid(cons_pid, &st, 0);
        free(cargs);
        return 1;
    }
    if (prod_pid == 0) {
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);

        if (strcmp(src, "testsrc") == 0) {
            char src_desc[128];
            snprintf(src_desc, sizeof(src_desc), "testsrc=size=%dx%d:rate=%d", w, h, fps);
            char *pargs[] = {
                (char *)"ffmpeg", (char *)"-hide_banner", (char *)"-loglevel", (char *)"error",
                (char *)"-nostdin", (char *)"-re",
                (char *)"-f", (char *)"lavfi", (char *)"-i", src_desc,
                (char *)"-vf", (char *)"format=bgr0",
                (char *)"-f", (char *)"rawvideo", (char *)"-pix_fmt", (char *)"bgr0",
                (char *)"pipe:1", NULL
            };
            execvp("ffmpeg", pargs);
        } else if (strcmp(src, "x11") == 0) {
            const char *dpy = getenv("DISPLAY");
            if (!dpy || !*dpy) dpy = ":0";
            char scale_f[160];
            snprintf(scale_f, sizeof(scale_f),
                     "scale=%d:%d:flags=fast_bilinear,format=bgr0", w, h);
            char *pargs[] = {
                (char *)"ffmpeg", (char *)"-hide_banner", (char *)"-loglevel", (char *)"error",
                (char *)"-nostdin",
                (char *)"-f", (char *)"x11grab", (char *)"-framerate", fps_str,
                (char *)"-i", (char *)dpy,
                (char *)"-vf", scale_f,
                (char *)"-f", (char *)"rawvideo", (char *)"-pix_fmt", (char *)"bgr0",
                (char *)"pipe:1", NULL
            };
            execvp("ffmpeg", pargs);
        } else {
            char *pargs[] = {
                (char *)"python3", portal_script, ws, hs, fps_str, NULL
            };
            execvp("python3", pargs);
        }
        perror("abala-capture exec producer");
        _exit(127);
    }

    /* Parent keeps pfd[1] open during capture and closes it on stop for EOF. */

    int consumer_status = 0;
    int consumer_done = 0;
    int prod_status = 0;
    int prod_reaped = 0;
    while (!g_stop && !consumer_done) {
        pid_t r = waitpid(cons_pid, &consumer_status, WNOHANG);
        if (r == cons_pid || (r < 0 && errno == ECHILD)) {
            consumer_done = 1;
            break;
        }
        r = waitpid(prod_pid, &prod_status, WNOHANG);
        if (r == prod_pid || (r < 0 && errno == ECHILD)) {
            /* Producer ended on its own (e.g. portal Closed from desktop's
               "Stop sharing", or capture backend error). Close raw pipe so
               consumer muxes what was captured and exits cleanly. */
            prod_reaped = 1;
            g_stop = 1;
            break;
        }
        usleep(50000);
    }

    /* Stop producer process group and reap it (if not already reaped). */
    if (!prod_reaped) {
        kill(-prod_pid, SIGTERM);
        kill(prod_pid, SIGTERM);
        long long pend = now_ms() + 600;
        while (now_ms() < pend) {
            pid_t r = waitpid(prod_pid, &prod_status, WNOHANG);
            if (r == prod_pid || (r < 0 && errno == ECHILD)) { prod_reaped = 1; break; }
            usleep(10000);
        }
        if (!prod_reaped) {
            kill(-prod_pid, SIGKILL);
            kill(prod_pid, SIGKILL);
            while (waitpid(prod_pid, &prod_status, 0) < 0 && errno == EINTR) {}
            prod_reaped = 1;
        }
    } else {
        /* Leader already reaped; clean up any orphaned members of its group. */
        kill(-prod_pid, SIGKILL);
    }

    /* Deliver clean EOF to the consumer wrapper so it muxes and exits. */
    close(pfd[1]);

    if (!consumer_done) {
        long long start = now_ms();
        long long deadline = start + 30000;
        int sent_sigint = 0;
        while (now_ms() < deadline) {
            pid_t r = waitpid(cons_pid, &consumer_status, WNOHANG);
            if (r == cons_pid || (r < 0 && errno == ECHILD)) {
                consumer_done = 1;
                break;
            }
            if (!sent_sigint && now_ms() > start + 10000) {
                kill(cons_pid, SIGINT);
                sent_sigint = 1;
            }
            usleep(50000);
        }
        if (!consumer_done) {
            kill(cons_pid, SIGKILL);
            while (waitpid(cons_pid, &consumer_status, 0) < 0 && errno == EINTR) {}
        }
    }

    /* Reap any remaining direct children (none expected). */
    while (waitpid(-1, NULL, WNOHANG) > 0) {}

    free(cargs);
    return WIFEXITED(consumer_status) ? WEXITSTATUS(consumer_status) : 0;
}
