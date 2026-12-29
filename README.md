# Abala Recorder

A native **GTK3 / Cairo** screen recorder with **real per-source audio controls**, multiple video codecs/containers, hardware or software encoding, and live audio meters.

Repo: **https://github.com/abo-3aisha/abala-recorder**

It started on the **Denial Linux phone** (native `screen-record.real` capture, Qualcomm Venus hardware H.264, Dynamic Island recording pill) and also runs on **Linux PCs and Linux gaming handhelds** (Wayland or X11).

---

## 1. What devices are supported?

| Device / OS | Supported? | What it uses |
|---|---|---|
| **Linux PC** (Ubuntu, Debian, Fedora, Arch, openSUSE, Pop!_OS, Mint, CachyOS…) | **Yes** (Wayland & X11) | Wayland: `xdg-desktop-portal` + PipeWire. X11: `ffmpeg -f x11grab`. CPU codecs (`libx264`, `libx265`, `libvpx-vp9`, `libaom-av1`), `pactl` audio. |
| **Steam Deck** (SteamOS, **Desktop Mode**) | **Yes** (Desktop Mode recommended) | Same as Linux PC (`~/.local` user install — no read-only rootfs changes needed for the app itself). **Gaming Mode (Gamescope) is not supported** for capture (portal support is limited); use Desktop Mode or Steam's built-in Game Recording. |
| **Linux handhelds** (ROG Ally / Legion Go / GPD / AYANEO running Bazzite, Arch, Fedora, Ubuntu…) | **Yes** on Linux | Same as Linux PC. On immutable OSes (Bazzite / Silverblue), use user install + `rpm-ostree` or Distrobox for build deps (see [Section 4B](#4b-linux-gaming-handhelds-steam-deck-rog-ally-legion-go-etc)). |
| **Denial Linux phone** | **Yes** (native target) | `/usr/bin/screen-record.real`, Venus hardware encoder, portrait presets, Dynamic Island recording pill, reversible mic ADC switches. |
| **postmarketOS / Alpine Linux phones** (PinePhone, OnePlus 6, etc.) | **Yes** (Wayland + PipeWire needed) | `apk` branch in `install.sh`, `xdg-desktop-portal-wlr` (Phosh/Sway) or `-gtk`, software H.264 encoding (`libx264`). |
| **Mobian (Debian) phones** | **Yes** (with Wayland portal caveats) | `apt` branch, `xdg-desktop-portal-wlr` / `-gtk`, software encoding recommended. |
| **Windows 10/11** (PC or handhelds like ROG Ally on Windows) | **No** | Linux-only tech (GTK3, PipeWire, PulseAudio, `/proc`). Use OBS Studio, ShareX, or Xbox Game Bar (`Win+G`). WSL/Wine are not supported. |
| **macOS** | **No** | Linux-only tech. Use OBS Studio or built-in `Cmd+Shift+5` recording. |
| **Ubuntu Touch / Android / iOS** | **No** | Ubuntu Touch uses Mir/Lomiri + click confinement (not `xdg-desktop-portal`). Android/iOS are not Linux desktop platforms. (Tip: to record an **Android** phone's screen *from your PC*, install `scrcpy` on your PC and run `scrcpy --record=phone.mp4`.) |

---

## 2. The universal GitHub install commands (any supported Linux device)

You need `git` (or you can download the ZIP from GitHub). Open a terminal:

```bash
# 1. Download the source from GitHub
git clone https://github.com/abo-3aisha/abala-recorder.git
cd abala-recorder

# 2. Install (default: per-user into ~/.local — NO sudo needed for the app itself)
./install.sh
```

Don't have `git` on the device? Download the code as a ZIP/tarball on GitHub (`Code` → `Download ZIP`) and extract it, then `cd` into the extracted `abala-recorder-main` folder and run `./install.sh`. Or with `curl`:

```bash
curl -L https://github.com/abo-3aisha/abala-recorder/archive/refs/heads/main.tar.gz -o abala.tar.gz
tar xzf abala.tar.gz && cd abala-recorder-main
./install.sh
```

### `install.sh` options

| Command | What it does |
|---|---|
| `./install.sh` | **Recommended on all devices.** Installs binary to `~/.local/bin/abala-recorder` and helpers to `~/.local/lib/abala-recorder/`. No sudo for the app files. If system packages are missing, asks permission to install them via your package manager (apt / dnf / pacman / zypper / apk — that step uses `sudo`). |
| `./install.sh -y` | Same, but auto-answers **yes** to installing missing system packages (non-interactive). |
| `./install.sh --system` | Installs into `/usr/local` (system-wide, uses `sudo`). **Do NOT use on SteamOS or immutable OSes** (rootfs is read-only). Never touches `~/.local/bin/ffmpeg` on PC. |
| `./install.sh --prefix /some/dir` | Custom install prefix. |
| `./install.sh --no-deps` | Skip package installation completely (still builds and installs Abala). Use when you installed dependencies yourself. |

**After installing:**
- Launch **Abala Recorder** from your app menu, or run:
  ```bash
  ~/.local/bin/abala-recorder
  ```
- If typing `abala-recorder` says "command not found", `~/.local/bin` is not in your `PATH`. Either run the full path above or add this line to `~/.bashrc` / `~/.zshrc` and reopen the terminal:
  ```bash
  export PATH="$HOME/.local/bin:$PATH"
  ```

**Updating to the latest GitHub version later:**
```bash
cd abala-recorder          # the folder you cloned earlier
git pull
./install.sh               # rebuilds and reinstalls into ~/.local
```

**Uninstalling** (never deletes any recorded videos):
```bash
./uninstall.sh                       # removes from ~/.local (add --system if installed with --system)
./uninstall.sh --purge -y            # also removes settings in ~/.config/abala-recorder (still keeps videos)
```

---

## 3. Recording on a PC: Wayland vs X11, audio, codecs

### How screen capture works on PC / handhelds

| Session type | Backend | What to expect |
|---|---|---|
| **Wayland** (`auto` default on Wayland) | `xdg-desktop-portal` ScreenCast + PipeWire + GStreamer (`abala-portal.py`) | Your desktop's **system monitor picker** pops up on the first recording (source type is monitor/display capture; window-only selection isn't enabled yet). Pick a display and click Share. Abala caches a permission token in `$XDG_RUNTIME_DIR/abala-portal-restore-<uid>` (permissions `0600`) so pause/resume and next recordings reuse it instead of asking every time. |
| **X11** (`auto` on X11, or `ABLA_CAPTURE_SOURCE=x11`) | `ffmpeg -f x11grab` | Starts immediately with **no prompt**, captures the root X display and scales to the resolution you chose. |

Things to know on **Wayland**:
- **Different desktops show different pickers** — GNOME, KDE Plasma, Sway/wlroots and Hyprland all have their own system dialog.
- **Desktop's "Stop sharing" button works**: if you stop sharing from your desktop bar/notification, `abala-capture` notices the stream ended, closes the raw pipe cleanly so ffmpeg writes the MP4/MKV trailer, and saves the segment (the GUI shows "Paused (capture ended; Resume or Stop)" or saves and finishes).
- **wlroots (`xdg-desktop-portal-wlr`) token persistence**: some wlroots versions ignore `persist_mode` tokens. Abala automatically retries without the token if the compositor rejects it — the trade-off is the picker may ask again on resume/new segments. Just click Allow/Share again.
- **Force a specific backend** (handy if Wayland gives you trouble on a hybrid XWayland setup):
  ```bash
  ABLA_CAPTURE_SOURCE=x11 abala-recorder       # use X11 grab (X11 sessions / XWayland root)
  ABLA_CAPTURE_SOURCE=wayland abala-recorder   # force portal
  ```

### Wayland portal backends — install the one matching your desktop

Wayland capture needs `xdg-desktop-portal` **and** a backend package for your desktop environment:

| Desktop / Compositor | Backend package to install |
|---|---|
| GNOME / Phosh-based GNOME Shell | `xdg-desktop-portal-gnome` |
| KDE Plasma (default on many Steam Deck Desktop Mode setups) | `xdg-desktop-portal-kde` |
| wlroots (Sway, river, Wayfire, Phosh on some distros, LXQt Wayland) | `xdg-desktop-portal-wlr` |
| Hyprland | `xdg-desktop-portal-hyprland` |
| Generic GTK fallback (works for basic monitor capture) | `xdg-desktop-portal-gtk` |

After installing or switching a portal backend, restart the portal service (or just log out and back in):
```bash
systemctl --user restart xdg-desktop-portal
```

### Audio on PC

- Abala uses `pactl` (PulseAudio control protocol), which works on **PulseAudio** and on **PipeWire's `pipewire-pulse`** compatibility service (standard on modern Ubuntu, Fedora, Arch, Debian).
- Check audio is reachable:
  ```bash
  pactl info
  ```
  If that errors, start PipeWire-Pulse (on most distros: `systemctl --user enable --now pipewire-pulse` or install `pulseaudio`).
- "Device playback" records what you hear (loopback monitor of the default output sink). "Microphone" records your chosen input. "Both" mixes them with separate gain sliders and optional mic denoise/compressor/limiter and ducking.
- On PC, Abala **never touches `amixer` ALSA switches** — only PulseAudio/PipeWire sink/source volumes via `pactl`, and restores your exact speaker volume when pausing/stopping/exiting.

### `libx264` / codec notes by distro

H.264 (`libx264`) is the most compatible format (MP4 + H.264 + AAC plays everywhere). Check yours with:
```bash
ffmpeg -hide_banner -encoders 2>/dev/null | grep libx264
```
If it's missing:
- **Fedora**: Fedora's default `ffmpeg-free` lacks `libx264`. Enable RPM Fusion free and swap to full `ffmpeg`:
  ```bash
  sudo dnf install https://mirrors.rpmfusion.org/free/fedora/rpmfusion-free-release-$(rpm -E %fedora).noarch.rpm
  sudo dnf swap ffmpeg-free ffmpeg --allowerasing
  # if still missing libx264 (or for extra codecs): sudo dnf install libavcodec-freeworld --allowerasing
  ```
- **openSUSE**: x264/x265 need the **Packman** repository (`ffmpeg` from Packman). Use `opi codecs` (if `opi` is installed) or add Packman with YaST/zypper and switch `ffmpeg`.
- **Debian / Ubuntu / Arch**: the standard `ffmpeg` package already includes `libx264` (and `libx265`, VP9, AV1).

---

## 4. Device-specific step-by-step guides

### 4A. Linux PCs and laptops

#### Debian / Ubuntu / Pop!_OS / Linux Mint / elementary OS

```bash
sudo apt update
sudo apt install -y git curl

git clone https://github.com/abo-3aisha/abala-recorder.git
cd abala-recorder
./install.sh            # installs missing build/runtime deps via apt (with sudo), then installs to ~/.local
```
Make sure your desktop's portal backend is installed for Wayland (GNOME/Ubuntu: already included; wlroots/Sway: `sudo apt install xdg-desktop-portal-wlr`).

#### Fedora / Nobara

```bash
sudo dnf install -y git
# Recommended for H.264 support if you don't have RPM Fusion yet (see codec notes above):
sudo dnf install -y https://mirrors.rpmfusion.org/free/fedora/rpmfusion-free-release-$(rpm -E %fedora).noarch.rpm
sudo dnf swap -y ffmpeg-free ffmpeg --allowerasing || true

git clone https://github.com/abo-3aisha/abala-recorder.git
cd abala-recorder
./install.sh
```

#### Arch / Manjaro / EndeavourOS / CachyOS

```bash
sudo pacman -Sy --needed git base-devel
git clone https://github.com/abo-3aisha/abala-recorder.git
cd abala-recorder
./install.sh
```
(`install.sh` installs `ffmpeg`, `gtk3`, `python-gobject`, `gst-plugins-*`, `gst-plugin-pipewire` which provides `pipewiresrc`, and `xdg-desktop-portal` if missing. Install `xdg-desktop-portal-gnome` / `-kde` / `-wlr` / `-hyprland` for your compositor if you don't already have one.)

#### openSUSE (Tumbleweed / Leap)

Enable Packman for `ffmpeg` with `libx264` first (see Section 3), then:
```bash
sudo zypper install git
git clone https://github.com/abo-3aisha/abala-recorder.git
cd abala-recorder
./install.sh
```

---

### 4B. Linux gaming handhelds (Steam Deck, ROG Ally, Legion Go, etc.)

#### Steam Deck (SteamOS 3)

**Use Desktop Mode.** SteamOS Gaming Mode runs **Gamescope**, where `xdg-desktop-portal` screen casting is not reliably supported — Abala capture in Gaming Mode is not supported. In Desktop Mode you get KDE Plasma (Wayland or X11) and full portal/X11 support. (For Gaming Mode recording, Steam's built-in **Game Recording** is built in.)

1. Press **STEAM** → **Power** → **Switch to Desktop**.
2. Open **Konsole** (System menu → System → Konsole, or Application Launcher → search "Konsole").
3. Set a sudo password if you never have (`passwd`), then temporarily allow package installs (SteamOS `/usr` is read-only by default):
   ```bash
   sudo steamos-readonly disable
   ```
4. Install build & runtime dependencies with pacman:
   ```bash
   sudo pacman -Sy --needed --noconfirm \
     git base-devel pkgconf gtk3 ffmpeg libpulse python-gobject \
     gst-plugins-base gst-plugins-good gst-plugins-bad \
     xdg-desktop-portal xdg-desktop-portal-kde
   ```
   *(SteamOS ships PipeWire for its audio/streaming, so `pipewiresrc` is usually already present. If `gst-inspect-1.0 pipewiresrc` fails afterwards, run `sudo pacman -S --needed gst-plugin-pipewire` — or `pipewire` on older SteamOS snapshots.)*
   *(Note: `sudo pacman` writes to SteamOS's rootfs. SteamOS system updates can wipe rootfs packages — your Abala binary in `~/.local` stays, and if a dependency disappears after a big SteamOS update, just re-run step 4.)*
5. Clone from GitHub and install **without `--system`** (so Abala installs only into `~/.local`, never touching read-only `/usr/local`):
   ```bash
   git clone https://github.com/abo-3aisha/abala-recorder.git
   cd abala-recorder
   ./install.sh --no-deps
   ```
6. Run it (inside Konsole):
   ```bash
   ~/.local/bin/abala-recorder
   ```
   Or add `~/.local/bin/abala-recorder` as a Non-Steam game to launch from the GUI (remember to run it in **Desktop Mode** for screen capture).

**Handheld tips (Steam Deck 1280×800 screen, ROG Ally / Legion Go 1920×1200):**
- Choose **1280×720** or **1920×1080** from the resolution dropdown, or use **Custom** to match a 16:10 screen (e.g. `1280x800`, `1920x1200` — keep width and height even numbers).
- CPU encoding at 30 fps (`libx264`, preset `veryfast`/`ultrafast`) is smooth and keeps fan noise/heat down on handhelds; 60 fps works well at 720p/1080p on Ryzen Z1/Z2 and Steam Deck APUs.
- On Wayland (Plasma Wayland Desktop Mode) you need `xdg-desktop-portal-kde` (included in step 4). On X11 Desktop Mode it captures via `x11grab` with no prompt.

#### Bazzite (ROG Ally / Ally X / handheld PCs)

Bazzite is Fedora Atomic (immutable `rpm-ostree` rootfs). It already ships `ffmpeg` **with `libx264`**, PipeWire, `pactl`, and portal backends — so all you need is a way to compile the C code.

**Option 1 — Install build tools with `rpm-ostree` (simple, one reboot):**
```bash
rpm-ostree install gcc make pkgconf-pkg-config gtk3-devel
systemctl reboot
```
After reboot, in a terminal:
```bash
git clone https://github.com/abo-3aisha/abala-recorder.git
cd abala-recorder
./install.sh --no-deps          # user install into ~/.local (do NOT use --system on Bazzite)
```
Check runtime helpers exist: `command -v ffprobe pactl python3 && gst-inspect-1.0 pipewiresrc` (install `python3-gobject` and `pipewire-gstreamer` via `rpm-ostree` too if `gst-inspect-1.0 pipewiresrc` fails).

**Option 2 — Build inside Distrobox (no reboot, zero changes to Bazzite rootfs):**
Distrobox shares your `$HOME` and Wayland/PipeWire sockets with Bazzite, so the app installs into `~/.local` and uses the host's portals and audio:
```bash
distrobox create --name abala-build --image fedora:latest --yes
distrobox enter abala-build
# --- commands below run INSIDE the container ---
sudo dnf install -y git gcc make pkgconf-pkg-config gtk3-devel ffmpeg pulseaudio-utils \
  python3-gobject gstreamer1-plugins-base gstreamer1-plugins-good gstreamer1-plugins-bad-free \
  pipewire-gstreamer xdg-desktop-portal
git clone https://github.com/abo-3aisha/abala-recorder.git
cd abala-recorder
./install.sh --no-deps          # writes to ~/.local, which is shared with the host
exit
# --- back on Bazzite ---
~/.local/bin/abala-recorder
```

#### Other Linux distros on handhelds (CachyOS Handheld, Nobara, Arch Linux, Ubuntu)

Use the normal PC guide for that distro (**Section 4A**) and always stick to the default `./install.sh` user install (`~/.local`) on immutable systems.

---

### 4C. Phones running Linux

#### Denial phone (native target — Dynamic Island, Venus HW encoder)

Denial is auto-detected when `/usr/bin/screen-record.real` or `/usr/bin/deniald` is present (you can force it with `ABLA_FORCE_DENIAL=1`, or force PC logic with `ABLA_FORCE_PC=1`).

On GitHub `main`, one unified source supports both Denial and PC:
- On **Denial**, it uses `/usr/bin/screen-record.real` (passing width only, as Denial expects), **Venus hardware H.264** or software encoders, portrait resolution presets, the **Dynamic Island recording pill** (via the `screen-record` lock/PID protocol), reversible mic `ADC1` / `ADC1_MIXER` switches, and ducking of speaker volume.
- On **PC**, it automatically switches to `abala-capture` + landscape presets + CPU encoders and never touches the Dynamic Island or `amixer`.

To build and install the GitHub version **on a Denial phone**:
```bash
# Optional but recommended: back up your currently working binary first
cp -p ~/.local/bin/abala-recorder ~/.local/bin/abala-recorder.bak 2>/dev/null || true

git clone https://github.com/abo-3aisha/abala-recorder.git
cd abala-recorder
./install.sh
```
What `./install.sh` does on Denial:
- Builds and installs `abala-recorder` to `~/.local/bin/abala-recorder` and helpers to `~/.local/lib/abala-recorder/`.
- Mirrors the `ffmpeg` wrapper to `~/.local/bin/ffmpeg` **after backing up your existing wrapper once** to `~/.local/bin/ffmpeg.abala-bak` (never overwrites an existing `.abala-bak`).
- Uninstalling with `./uninstall.sh` restores `ffmpeg.abala-bak` back to `~/.local/bin/ffmpeg` and **never** deletes videos in `~/Videos/Screen recordings/`.

#### postmarketOS / Alpine Linux phones (Phosh, Plasma Mobile, Sway)

Requires a **Wayland** session and **PipeWire** running (standard on modern postmarketOS Phosh/Plasma Mobile). X11-only sessions fall back to `x11grab`.

1. Enable community repos if `ffmpeg`/`xdg-desktop-portal` aren't found (postmarketOS usually enables `main` + `community` by default).
2. Clone and run the installer (`install.sh` uses `apk` automatically):
   ```bash
   git clone https://github.com/abo-3aisha/abala-recorder.git
   cd abala-recorder
   ./install.sh
   ```
3. Install a Wayland portal backend if `install.sh` warned that none was found:
   ```bash
   # Sway / wlroots compositors:
   sudo apk add xdg-desktop-portal-wlr
   # Phosh or generic GTK fallback (try this if -wlr doesn't show a picker):
   sudo apk add xdg-desktop-portal-gtk
   ```
   Also make sure `pipewire` and a `pipewiresrc` GStreamer plugin are present (`apk add pipewire gst-plugins-bad` — check with `gst-inspect-1.0 pipewiresrc`).
4. Run `~/.local/bin/abala-recorder` from a terminal or app menu.

**Phone capture tips on postmarketOS/Mobian:**
- Non-Denial phones encode with **CPU (`libx264`)** — keep to **720p or lower at 30 fps** on slower phone SoCs (SDM845, SD720G, RK3399, Allwinner A64) for smooth capture without overheating.
- PC mode defaults to landscape presets, but **Custom** resolution lets you type a portrait size matching your phone screen (e.g. `1080x1920` or `720x1440` — use even numbers).
- On first recording, your phone's Wayland portal dialog will appear on screen — tap **Share / Allow** to start.

#### Mobian (Debian on PinePhone / Librem 5 / OnePlus 6T)

Follow the Debian PC steps (**4A**), and install a wlroots portal backend if Phosh doesn't pull one in (`sudo apt install xdg-desktop-portal-wlr`). Use software `libx264` encoding at modest resolutions.

#### Ubuntu Touch / Android phones / iPhones

- **Ubuntu Touch**: **not supported.** Lomiri uses Mir and click-package confinement rather than `xdg-desktop-portal` ScreenCast, and the rootfs is read-only.
- **Android**: Abala Recorder cannot run as an Android app or record Android's screen from Termux (Android's display is not exposed through Linux Wayland/PipeWire/X11). If you want to record an **Android** phone's screen, do it **from your PC** over USB with `scrcpy`:
  ```bash
  # On your Linux PC:
  sudo apt install scrcpy     # or: sudo dnf install scrcpy / sudo pacman -S scrcpy
  scrcpy --record=phone-recording.mp4
  ```
  (Enable USB debugging in Android Developer Options first.)
- **iPhone / iPad (iOS/iPadOS)**: not supported — use Control Center's built-in Screen Recording.

---

### 4D. Windows and macOS computers

- **Windows 10 / 11 (desktop, laptop, or gaming handheld like ROG Ally on Windows)**:
  - Abala Recorder **does not run on Windows** (including WSL or Wine).
  - Built-in options: **Xbox Game Bar** (`Win + G`) or `Win + Alt + R` to record the active game/app window.
  - Full-featured alternatives: **OBS Studio** (free, open source, full control over codecs/mic/desktop audio) or **ShareX** (lightweight desktop/region capture).
- **macOS**:
  - Abala Recorder **does not run on macOS**.
  - Built-in option: press **`Cmd + Shift + 5`** → choose **Record Entire Screen** or **Record Selected Portion**.
  - Full-featured alternative: **OBS Studio**.

---

## 5. Features

- **Three tabs**: Audio, Video, About.
- **Video**: MP4, MKV, MOV, AVI, WebM; H.264, HEVC (H.265), VP9, AV1; 30/60/90/120 fps; bitrate / CRF / lossless rate control; presets, GOP, B-frames, threads, zerolatency; custom scale; presets up to 2160p + Custom resolution (up to 7680×4320 on PC, auto-even dimensions).
- **Audio**: device playback loopback, microphone, or both; per-source gain, volume meters, ducking of media playback, mic denoise (`afftdn`), compressor, limiter; AAC, MP3, Opus, WAV, FLAC; sample rate and channel selection.
- **Pause / resume** into segments with clean concat/remuxing on stop; automatic stale-state recovery and exact audio restoration on exit.

## 6. Manual build & self-tests (without `install.sh`)

```bash
make                    # builds build/abala-recorder and build/abala-capture
make PREFIX=$HOME/.local install   # user install (or: sudo make install into /usr/local)
make test               # capture self-tests (27 landscape combinations on PC, 33 on Denial)
make gui-test           # widget + pause/resume/stop/exit capture-cycle tests
```
Clean a build with `make clean`. Remove an installed tree with `make PREFIX=... uninstall` (or `./uninstall.sh`).

## 7. Environment variables

| Variable | Effect |
|---|---|
| `ABLA_CAPTURE_SOURCE` | `auto` (default), `wayland`, `x11`, or `testsrc` (PC capture backend selection) |
| `ABLA_LIB_DIR` | Override directory containing the `ffmpeg` wrapper / `abala-portal.py` / `abala-capture` |
| `ABLA_CAPTURE` | Override capture binary path (defaults to `screen-record.real` on Denial, `<lib_dir>/abala-capture` on PC) |
| `ABLA_PORTAL_SCRIPT` | Override path to `abala-portal.py` |
| `ABLA_FORCE_PC=1` | Force PC behavior even on a Denial device |
| `ABLA_FORCE_DENIAL=1` | Force Denial behavior |
| `ABLA_REAL_FFMPEG` / `ABLA_REAL_FFPROBE` | Override real ffmpeg/ffprobe binaries used by the wrapper (defaults to `/usr/bin/ffmpeg` and `/usr/bin/ffprobe`, falling back to `PATH`) |

## 8. Safety notes

- Settings live per-user in `~/.config/abala-recorder/settings.ini`.
- Self-tests (`--test`, `--gui-test`) never read or write your settings file and write test videos to a temporary directory in `/tmp` (never `~/Videos`).
- On Linux PC, `amixer` ALSA switches are completely disabled — only `pactl` sink/source levels are read and temporarily ducked, with exact restoration on stop/exit.
- On Denial phone, only `ADC1 Switch` / `ADC1_MIXER Switch` mic ADC switches are toggled for mic capture and restored to their exact prior state afterwards. Call audio sinks and call daemons are never touched.
- Uninstalling (`./uninstall.sh` or `make uninstall`) **never** deletes recorded videos.

## License

MIT — see [LICENSE](LICENSE).
