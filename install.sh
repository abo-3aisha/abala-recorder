#!/usr/bin/env bash
# Abala Recorder installer.
# Default: per-user install into ~/.local (no sudo required).
# PC (--prefix ~/.local or --system) never touches ~/.local/bin/ffmpeg.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="${HOME}/.local"
USE_SUDO=0
NO_DEPS=0
ASSUME_YES=0
DESTDIR="${DESTDIR:-}"

usage() {
    cat <<EOF
Usage: ./install.sh [options]

Options:
  (default)       Install for current user into ~/.local (no sudo).
  --system        Install system-wide into /usr/local (uses sudo if not root).
  --prefix DIR    Install into custom prefix DIR.
  --no-deps       Do not install system packages (still check and report).
  -y, --yes       Assume yes for dependency installation prompts.
  -h, --help      Show this help.

Environment:
  DESTDIR         Staging directory for packaging (skips HOME changes).
  ABLA_FORCE_PC=1 Force Linux PC mode even on a Denial device.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --system)
            PREFIX="/usr/local"
            [ "$(id -u)" -ne 0 ] && USE_SUDO=1
            shift ;;
        --prefix)
            [ $# -ge 2 ] || { echo "error: --prefix needs a directory" >&2; exit 2; }
            PREFIX="$2"
            shift 2 ;;
        --prefix=*)
            PREFIX="${1#--prefix=}"
            shift ;;
        --no-deps) NO_DEPS=1; shift ;;
        -y|--yes) ASSUME_YES=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "error: unknown option '$1'" >&2; usage >&2; exit 2 ;;
    esac
done

case "$PREFIX" in
    ""|"/"|"."|"..") echo "error: unsafe prefix '$PREFIX'" >&2; exit 2 ;;
esac

# Re-evaluate sudo when a non-standard prefix outside $HOME is requested.
case "$PREFIX" in
    "$HOME"/*) ;;
    *) [ "$(id -u)" -ne 0 ] && [ -z "$DESTDIR" ] && USE_SUDO=1 ;;
esac

IS_DENIAL=0
if [ "${ABLA_FORCE_PC:-0}" = "1" ]; then
    IS_DENIAL=0
elif [ "${ABLA_FORCE_DENIAL:-0}" = "1" ]; then
    IS_DENIAL=1
elif [ -x /usr/bin/screen-record.real ] || [ -x /usr/bin/deniald ]; then
    IS_DENIAL=1
fi

echo "==> Abala Recorder installer"
echo "    Prefix:   $PREFIX"
echo "    Platform: $([ "$IS_DENIAL" -eq 1 ] && echo 'Denial phone' || echo 'Linux PC')"
[ -n "$DESTDIR" ] && echo "    DESTDIR:  $DESTDIR"

have_cmd() { command -v "$1" >/dev/null 2>&1; }

SUDO=""
if [ "$USE_SUDO" -eq 1 ]; then
    if have_cmd sudo; then SUDO="sudo"; else
        echo "error: need root privileges for prefix '$PREFIX' (or install without --system)" >&2
        exit 1
    fi
fi

# ---------------- Dependency check / install ----------------
build_deps_missing=0
have_cmd pkg-config || build_deps_missing=1
if ! have_cmd gcc && ! have_cmd cc && ! have_cmd clang; then build_deps_missing=1; fi
if have_cmd pkg-config && ! pkg-config --exists gtk+-3.0 cairo pangocairo 2>/dev/null; then
    build_deps_missing=1
fi

runtime_missing=0
for tool in ffmpeg ffprobe pactl python3; do
    have_cmd "$tool" || runtime_missing=1
done
python3 -c 'import gi; gi.require_version("Gst", "1.0"); from gi.repository import Gst' 2>/dev/null || runtime_missing=1

if [ "$IS_DENIAL" -eq 0 ]; then
    if have_cmd gst-inspect-1.0; then
        gst-inspect-1.0 pipewiresrc >/dev/null 2>&1 || runtime_missing=1
    else
        runtime_missing=1
    fi
fi

if [ "$build_deps_missing" -eq 1 ] || [ "$runtime_missing" -eq 1 ]; then
    echo "==> Checking system dependencies..."
    [ "$build_deps_missing" -eq 1 ] && echo "    Build dependencies missing (compiler, pkg-config, gtk+-3.0 / cairo / pangocairo dev files)."
    [ "$runtime_missing" -eq 1 ] && echo "    Runtime dependencies missing (ffmpeg/ffprobe, pactl, python3-gi + Gst, or GStreamer pipewiresrc)."

    PM=""
    PKGS=""
    if have_cmd apt-get; then
        PM="apt-get"
        PKGS="build-essential pkg-config libgtk-3-dev ffmpeg pulseaudio-utils python3 python3-gi gir1.2-gstreamer-1.0 gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad xdg-desktop-portal"
    elif have_cmd dnf; then
        PM="dnf"
        PKGS="gcc make pkgconf-pkg-config gtk3-devel ffmpeg pulseaudio-utils python3-gobject gstreamer1-plugins-base gstreamer1-plugins-good gstreamer1-plugins-bad-free xdg-desktop-portal"
    elif have_cmd pacman; then
        PM="pacman"
        PKGS="base-devel pkgconf gtk3 ffmpeg libpulse python-gobject gst-plugins-base gst-plugins-good gst-plugins-bad xdg-desktop-portal"
    elif have_cmd zypper; then
        PM="zypper"
        PKGS="gcc make pkg-config gtk3-devel ffmpeg pulseaudio-utils python3-gobject gstreamer-plugins-base gstreamer-plugins-good gstreamer-plugins-bad xdg-desktop-portal"
    elif have_cmd apk; then
        PM="apk"
        PKGS="build-base pkgconf gtk+3.0-dev ffmpeg pulseaudio-utils py3-gobject3 gst-plugins-base gst-plugins-good gst-plugins-bad xdg-desktop-portal"
    fi

    if [ "$NO_DEPS" -eq 1 ]; then
        echo "    --no-deps given: skipping package installation."
        if [ "$build_deps_missing" -eq 1 ]; then
            echo "error: build dependencies are required to compile Abala Recorder." >&2
            exit 1
        fi
        echo "WARNING: some runtime dependencies appear to be missing; recording may fail." >&2
    elif [ -z "$PM" ]; then
        echo "WARNING: unsupported package manager; please install manually:" >&2
        echo "  compiler, make, pkg-config, GTK3 dev (gtk+-3.0), cairo/pango dev," >&2
        echo "  ffmpeg (with libx264), pulseaudio-utils (pactl), python3-gi, GStreamer + pipewiresrc, xdg-desktop-portal." >&2
        [ "$build_deps_missing" -eq 1 ] && exit 1
    else
        do_install=0
        if [ "$ASSUME_YES" -eq 1 ]; then
            do_install=1
        elif [ -t 0 ]; then
            printf "Install missing packages with %s now? [Y/n] " "$PM"
            read -r reply || reply="n"
            case "$reply" in n|N|no|NO) do_install=0 ;; *) do_install=1 ;; esac
        else
            echo "    Non-interactive shell without -y: skipping package installation."
            do_install=0
        fi
        if [ "$do_install" -eq 1 ]; then
            DSUDO=""
            [ "$(id -u)" -ne 0 ] && DSUDO="sudo"
            case "$PM" in
                apt-get)
                    $DSUDO apt-get update && {
                        $DSUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y $PKGS gstreamer1.0-pipewire ||
                        $DSUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y $PKGS
                    } ;;
                dnf)
                    $DSUDO dnf install -y $PKGS pipewire-gstreamer ||
                    $DSUDO dnf install -y $PKGS ;;
                pacman)
                    $DSUDO pacman -Sy --needed --noconfirm $PKGS gst-plugin-pipewire ||
                    $DSUDO pacman -Sy --needed --noconfirm $PKGS ;;
                zypper)  $DSUDO zypper --non-interactive install $PKGS ;;
                apk)     $DSUDO apk add $PKGS ;;
            esac
        else
            [ "$build_deps_missing" -eq 1 ] && { echo "error: build dependencies missing." >&2; exit 1; }
        fi
    fi
fi

# Helpful notes on Linux codecs & portals (non-fatal).
if [ "$IS_DENIAL" -eq 0 ] && have_cmd ffmpeg; then
    if ! ffmpeg -hide_banner -encoders 2>/dev/null | grep -q 'libx264'; then
        cat >&2 <<'EOF'
NOTE: this ffmpeg build lacks libx264.
  - Fedora: enable RPM Fusion free and run: sudo dnf install ffmpeg libavcodec-freeworld
  - openSUSE: enable Packman and switch codecs, then install ffmpeg-7 / libavcodec.
EOF
    fi
fi
if [ "$IS_DENIAL" -eq 0 ] && ! ls /usr/share/xdg-desktop-portal/portals/*.portal >/dev/null 2>&1; then
    cat >&2 <<'EOF'
NOTE: no xdg-desktop-portal backend found in /usr/share/xdg-desktop-portal/portals/.
Wayland screen capture needs one matching your desktop:
  GNOME -> xdg-desktop-portal-gnome, KDE -> xdg-desktop-portal-kde,
  wlroots -> xdg-desktop-portal-wlr, Hyprland -> xdg-desktop-portal-hyprland,
  generic -> xdg-desktop-portal-gtk.
EOF
fi

# ---------------- Build & install ----------------
echo "==> Building..."
make -C "$SCRIPT_DIR" PREFIX="$PREFIX" all

echo "==> Installing files..."
$SUDO make -C "$SCRIPT_DIR" PREFIX="$PREFIX" DESTDIR="$DESTDIR" install

# Desktop entry + icons
DATADIR="$PREFIX/share"
TMP_ICONS="$(mktemp -d)"
trap 'rm -rf "$TMP_ICONS"' EXIT
"$SCRIPT_DIR/build/abala-recorder" --export-icons "$TMP_ICONS"

$SUDO install -d "$DESTDIR$DATADIR/icons/hicolor/256x256/apps" "$DESTDIR$DATADIR/applications"
$SUDO install -m 644 "$TMP_ICONS/icon.png" "$DESTDIR$DATADIR/icons/hicolor/256x256/apps/abala-recorder.png"

TMP_DESKTOP="$TMP_ICONS/abala-recorder.desktop"
EXEC_LINE="$PREFIX/bin/abala-recorder"
case "$EXEC_LINE" in *[[:space:]]*) EXEC_LINE="\"$EXEC_LINE\"" ;; esac
cat > "$TMP_DESKTOP" <<EOF
[Desktop Entry]
Type=Application
Name=Abala Recorder
GenericName=Screen Recorder
Comment=Screen recorder with per-source audio controls
Exec=$EXEC_LINE
Icon=abala-recorder
Terminal=false
Categories=AudioVideo;Recorder;GTK;
Keywords=screen;record;capture;audio;video;
StartupNotify=true
EOF
$SUDO install -m 644 "$TMP_DESKTOP" "$DESTDIR$DATADIR/applications/abala-recorder.desktop"

# Asset copies in $HOME/.local/share/abala-recorder (skipped for staged DESTDIR installs).
if [ -z "$DESTDIR" ]; then
    mkdir -p "$HOME/.local/share/abala-recorder"
    cp -f "$TMP_ICONS/icon.png" "$TMP_ICONS/title.png" "$HOME/.local/share/abala-recorder/"
    # Refresh icon cache quietly if gtk-update-icon-cache is available.
    if have_cmd gtk-update-icon-cache && [ -d "$HOME/.local/share/icons/hicolor" ]; then
        gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor" >/dev/null 2>&1 || true
    fi
    if [ "$IS_DENIAL" -eq 1 ] && [ -d "$HOME/.local/bin" ]; then
        # Denial shell integration: mirror wrapper into ~/.local/bin/ffmpeg (backup first).
        if [ -e "$HOME/.local/bin/ffmpeg" ] && [ ! -e "$HOME/.local/bin/ffmpeg.abala-bak" ]; then
            cp -p "$HOME/.local/bin/ffmpeg" "$HOME/.local/bin/ffmpeg.abala-bak"
        fi
        cp -f "$SCRIPT_DIR/scripts/ffmpeg-wrapper.sh" "$HOME/.local/bin/ffmpeg"
        chmod 755 "$HOME/.local/bin/ffmpeg"
    fi
fi

echo ""
echo "==> Installed Abala Recorder to $PREFIX"
if [ "$IS_DENIAL" -eq 0 ] && [ -z "$DESTDIR" ]; then
    case ":$PATH:" in
        *":$PREFIX/bin:"*) ;;
        *) echo "    Note: add $PREFIX/bin to your PATH (or launch 'Abala Recorder' from your app menu)." ;;
    esac
    if [ "$PREFIX" = "$HOME/.local" ]; then
        echo "    Binary: $HOME/.local/bin/abala-recorder"
    else
        echo "    Binary: $PREFIX/bin/abala-recorder"
    fi
fi
echo "Done."
