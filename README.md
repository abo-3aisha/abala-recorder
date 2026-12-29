# Abala Recorder

A native **GTK3 / Cairo** screen recorder with **real per-source audio controls**, multiple video codecs/containers, hardware or software encoding, and live audio meters.

Originally built for the **Denial Linux phone** (uses Denial's native `screen-record.real`, Venus hardware H.264 encoder, and Dynamic Island recording pill). It now also runs on **Linux PCs** (Wayland or X11).

## Does it work on my PC?

- **Linux PC (Wayland or X11): Yes.** It automatically switches to `abala-capture` instead of Denial's `screen-record.real`, uses CPU encoders (`libx264`, `libx265`, `libvpx-vp9`, `libaom-av1`), PulseAudio/PipeWire audio via `pactl` (never touches `amixer` on PC), landscape resolutions up to 4K, and does **not** show or create the Denial Dynamic Island.
- **Windows / macOS: No.** It is built on Linux technologies (GTK3, PipeWire, PulseAudio `pactl`, X11 `x11grab`, `xdg-desktop-portal`, Linux `/proc`). It is not a Windows or macOS app (and has not been tested under WSL/Wine).

### How screen capture works on PC

| Session type | Backend | What happens on first record |
|---|---|---|
| **Wayland** (`auto`) | `xdg-desktop-portal` ScreenCast + PipeWire + GStreamer (`scripts/abala-portal.py`) | Your desktop's **system screen picker** appears once so you pick a monitor/window. The permission token is cached in `$XDG_RUNTIME_DIR/abala-portal-restore-<uid>` (mode 0600) and reused on resume/next recordings so it doesn't re-prompt every segment. Clicking the desktop's "Stop sharing" ends capture cleanly. |
| **X11** (`auto` fallback, or `ABLA_CAPTURE_SOURCE=x11`) | `ffmpeg -f x11grab` | Starts immediately with **no prompt**, capturing the root X display and scaling to the selected resolution. |
| Tests (`--test`, `--gui-test`) | `ffmpeg -re -f lavfi -i testsrc` | Synthetic moving test pattern (real-time paced), so automated tests never trigger a portal prompt or require a specific display. |

Force a source explicitly with `ABLA_CAPTURE_SOURCE=wayland`, `x11`, `testsrc`, or `auto`.

## Features

- **Three tabs**: Audio, Video, About.
- **Video**: MP4, MKV, MOV, AVI, WebM; H.264, HEVC (H.265), VP9, AV1; 30/60/90/120 fps; bitrate / CRF / lossless rate control; presets, GOP, B-frames, threads, zerolatency; custom scale; presets up to 2160p + Custom resolution.
- **Audio**: device playback (loopback of default output), microphone, or both; per-source gain, volume meters, ducking of media playback, mute/unmute control, mic denoise (`afftdn`), compressor, limiter; AAC, MP3, Opus, WAV, FLAC; sample rate & channel selection.
- **Pause / resume** into segments with clean remuxing on stop; automatic stale-state recovery and exact audio restoration on exit.

## Install on your PC

Requirements are installed automatically by `install.sh` on apt (Debian/Ubuntu), dnf (Fedora), pacman (Arch), zypper (openSUSE), or apk (Alpine) systems.

```bash
tar xzf abala-recorder.tar.gz
cd abala-recorder

# Per-user install into ~/.local (no sudo needed, recommended):
./install.sh

# Or system-wide into /usr/local (uses sudo):
./install.sh --system

# Skip package installation (just check & build):
./install.sh --no-deps
```

Then launch **Abala Recorder** from your application menu or run `~/.local/bin/abala-recorder` (make sure `~/.local/bin` is in your `PATH`).

### Distro notes

- **Fedora**: Fedora's default `ffmpeg` from RPM Fusion free normally includes `libx264`; if your ffmpeg lacks it, enable RPM Fusion free/nonfree and run `sudo dnf install ffmpeg libavcodec-freeworld`. If `ffmpeg` itself is missing, `install.sh` installs it via dnf (RPM Fusion needed for full codec support).
- **openSUSE**: x264/x265 often require the Packman repository (`ffmpeg` from Packman).
- **Wayland portals**: Wayland capture requires `xdg-desktop-portal` **plus** a backend for your desktop:
  - GNOME: `xdg-desktop-portal-gnome`
  - KDE Plasma: `xdg-desktop-portal-kde`
  - wlroots (Sway, river, etc.): `xdg-desktop-portal-wlr` (note: wlr backend supports monitor capture; windows on some compositors vary)
  - Hyprland: `xdg-desktop-portal-hyprland`
  - Generic / X11 fallback backend: `xdg-desktop-portal-gtk`
- **Audio**: `pactl` must be able to talk to your sound server (PulseAudio or PipeWire's `pipewire-pulse` compatibility daemon — standard on modern Fedora, Ubuntu, Arch, etc.).

### Manual build (without install.sh)

```bash
make                    # builds build/abala-recorder and build/abala-capture
sudo make install       # installs into /usr/local (or: make PREFIX=$HOME/.local install)
make test               # capture self-tests
make gui-test           # widget + capture cycle tests
```

## Environment variables

| Variable | Effect |
|---|---|
| `ABLA_CAPTURE_SOURCE` | `auto` (default), `wayland`, `x11`, or `testsrc` (PC only) |
| `ABLA_LIB_DIR` | Override directory containing `ffmpeg` wrapper / `abala-portal.py` |
| `ABLA_CAPTURE` | Override capture binary path |
| `ABLA_FORCE_PC=1` | Force PC behavior (useful for testing PC logic on Denial) |
| `ABLA_FORCE_DENIAL=1` | Force Denial behavior |

## Uninstall

```bash
./uninstall.sh --prefix ~/.local    # or ./uninstall.sh --system
./uninstall.sh --purge              # also remove settings (~/.config/abala-recorder)
```

Uninstalling **never** deletes recorded videos (`~/Videos` is untouched).

## Safety notes

- Settings are stored per-user in `~/.config/abala-recorder/settings.ini`.
- Self-tests (`--test`, `--gui-test`) never read or write your settings file and write test videos to a temporary directory (not `~/Videos`).
- On Linux PC, `amixer` ALSA switch controls are completely disabled — only PulseAudio/PipeWire sink/source levels are read and temporarily ducked with exact restoration on stop/exit.
- On Denial phone, only `ADC1 Switch` / `ADC1_MIXER Switch` mic ADC switches are toggled for mic capture and restored to their exact prior state afterwards. Call audio sinks and call daemons are never touched.

## License

MIT — see [LICENSE](LICENSE).
