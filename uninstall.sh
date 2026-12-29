#!/usr/bin/env bash
# Uninstall Abala Recorder. Never deletes your recorded videos.
set -euo pipefail

PREFIX="${HOME}/.local"
PURGE=0
ASSUME_YES=0
DESTDIR="${DESTDIR:-}"

usage() {
    cat <<EOF
Usage: ./uninstall.sh [options]

Options:
  --prefix DIR   Prefix to uninstall from (default: ~/.local).
  --system       Uninstall from /usr/local (uses sudo if not root).
  --purge        Also remove ~/.config/abala-recorder and ~/.local/share/abala-recorder.
                 Never removes ~/Videos or any recorded videos.
  -y, --yes      Do not prompt before --purge.
  -h, --help     Show this help.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix) PREFIX="$2"; shift 2 ;;
        --prefix=*) PREFIX="${1#--prefix=}"; shift ;;
        --system) PREFIX="/usr/local"; shift ;;
        --purge) PURGE=1; shift ;;
        -y|--yes) ASSUME_YES=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

case "$PREFIX" in
    ""|"/"|"."|"..") echo "error: unsafe prefix '$PREFIX'" >&2; exit 2 ;;
esac

SUDO=""
case "$PREFIX" in
    "$HOME"/*) ;;
    *) [ "$(id -u)" -ne 0 ] && [ -z "$DESTDIR" ] && SUDO="sudo" ;;
esac

make -C "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)" \
    PREFIX="$PREFIX" DESTDIR="$DESTDIR" uninstall

LIBDIR="$PREFIX/lib/abala-recorder"
DATADIR="$PREFIX/share"
$SUDO rm -f "$DESTDIR$DATADIR/applications/abala-recorder.desktop"
$SUDO rm -f "$DESTDIR$DATADIR/icons/hicolor/256x256/apps/abala-recorder.png"

if [ -z "$DESTDIR" ]; then
    # Only remove Denial shell wrapper if we put it there (never touch PC ~/.local/bin/ffmpeg).
    IS_DENIAL=0
    if [ "${ABLA_FORCE_PC:-0}" != "1" ] && { [ -x /usr/bin/screen-record.real ] || [ "${ABLA_FORCE_DENIAL:-0}" = "1" ]; }; then
        IS_DENIAL=1
    fi
    if [ "$IS_DENIAL" -eq 1 ] && [ -e "$HOME/.local/bin/ffmpeg.abala-bak" ]; then
        mv -f "$HOME/.local/bin/ffmpeg.abala-bak" "$HOME/.local/bin/ffmpeg"
        echo "Restored previous ~/.local/bin/ffmpeg from backup."
    fi
    # Remove assets only if the user config/assets dir was ours (icons regenerated each install).
    if [ "$PURGE" -eq 1 ]; then
        if [ "$ASSUME_YES" -ne 1 ] && [ -t 0 ]; then
            printf "Remove ~/.config/abala-recorder and ~/.local/share/abala-recorder? [y/N] "
            read -r r || r="n"
            case "$r" in y|Y|yes|YES) ;; *) exit 0 ;; esac
        fi
        rm -rf "$HOME/.config/abala-recorder"
        rm -f "$HOME/.local/share/abala-recorder/icon.png" "$HOME/.local/share/abala-recorder/title.png"
        rmdir "$HOME/.local/share/abala-recorder" 2>/dev/null || true
    fi
fi

echo "Uninstalled Abala Recorder from $PREFIX (recorded videos kept)."
