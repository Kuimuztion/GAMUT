# GAMUT

[简体中文](./README.md) | English

**GAMUT** (**G**TK **A**ll-in-one **M**aterial **U**nified **T**iling shell) is a native **C17 / GTK4** desktop shell control center and wallpaper daemon for **Niri (26.04+) + Waybar + Mako**, styled with Material 3 visuals and fully self-contained without external personal scripts. For architecture details and per-file module documentation, see [Documentation/README.md](./Documentation/README.md).

---

## Dependencies

> All paths are resolved dynamically via XDG base directories and `/proc/self/exe`, with no hardcoded user directories or fixed display resolutions.

### Fedora (41 / 42 / 43 / 44 / 45+)

```bash
# 1. Build dependencies
sudo dnf install \
  gcc make pkgconf-pkg-config \
  gtk4-devel gtk4-layer-shell-devel gdk-pixbuf2-devel glib2-devel \
  wayland-devel wayland-protocols-devel libepoxy-devel libpng-devel \
  gstreamer1-devel gstreamer1-plugins-base-devel \
  lz4-devel json-glib-devel librsvg2

# 2. Core runtime dependencies, GStreamer base codecs & fonts
sudo dnf install \
  niri waybar swaybg mako kitty wl-clipboard ImageMagick wireplumber libnotify \
  gstreamer1-plugins-base gstreamer1-plugins-good gstreamer1-plugins-bad-free \
  google-roboto-fonts material-icons-fonts google-noto-sans-cjk-fonts \
  cascadia-code-fonts

# 3. Optional utilities (video codecs, network/BT/disk mounting, backlight/DDC, default apps)
sudo dnf install \
  gstreamer1-plugin-openh264 NetworkManager bluez udisks2 \
  brightnessctl ddcutil pavucontrol dolphin
# With RPM Fusion enabled, gstreamer1-plugin-libav provides broader MP4/HEVC video wallpaper decoding
```

### Arch Linux

```bash
# 1. Build dependencies (`wayland` includes `wayland-scanner`)
sudo pacman -S --needed \
  base-devel pkgconf gtk4 gtk4-layer-shell gdk-pixbuf2 wayland \
  wayland-protocols libepoxy libpng gstreamer gst-plugins-base-libs \
  lz4 json-glib librsvg

# 2. Core runtime dependencies, video codec plugins & fonts
sudo pacman -S --needed \
  niri waybar swaybg mako kitty wl-clipboard imagemagick wireplumber libnotify \
  gst-plugins-base gst-plugins-good gst-libav \
  ttf-roboto noto-fonts-cjk ttf-cascadia-code ttf-material-icons

# 3. Optional utilities (network/BT/disk mounting, backlight/DDC, default apps)
sudo pacman -S --needed \
  networkmanager bluez-utils udisks2 \
  brightnessctl ddcutil pavucontrol dolphin
```

> **Arch Font Note**: UI icons rely on `Material Icons Round` ligatures. If `ttf-material-icons` omits the Round variant and icons appear missing or stretched, install `otf-material-icons` (or `material-symbols-git` from the AUR), or download `MaterialIconsRound-Regular.otf` from [google/material-design-icons](https://github.com/google/material-design-icons) into `~/.local/share/fonts/` and run `fc-cache -fv`.

### Debian (Trixie / Sid) / Ubuntu (24.10+)

```bash
# 1. Build dependencies (`libwayland-bin` provides `wayland-scanner`)
sudo apt update
sudo apt install \
  build-essential pkg-config \
  libgtk-4-dev libgtk4-layer-shell-dev libgdk-pixbuf-2.0-dev \
  libwayland-dev libwayland-bin wayland-protocols libepoxy-dev libpng-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
  liblz4-dev libjson-glib-dev librsvg2-common

# 2. Core runtime dependencies, video codec plugins & fonts (supports IM7 `magick` and IM6 `convert`)
sudo apt install \
  waybar swaybg mako-notifier kitty wl-clipboard imagemagick wireplumber \
  libnotify-bin gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
  gstreamer1.0-libav fonts-roboto fonts-noto-cjk fonts-cascadia-code \
  fonts-material-design-icons-iconfont

# 3. Optional utilities
sudo apt install \
  network-manager bluez udisks2 \
  brightnessctl ddcutil pavucontrol dolphin
```

> **Debian / Ubuntu Notes**:
> 1. **Niri**: `niri` is not yet in Debian's main repositories. Build it from [niri-wm/niri](https://github.com/niri-wm/niri) via Cargo or use a community repository (26.04+ recommended).
> 2. **Debian 12 (Bookworm) / Ubuntu 24.04 LTS**: `libgtk4-layer-shell-dev` is not packaged by default; build and install [wmww/gtk4-layer-shell](https://github.com/wmww/gtk4-layer-shell) from source first.
> 3. **Material Icons Round Font**: `fonts-material-design-icons-iconfont` ships the classic style only. Download `MaterialIconsRound-Regular.otf` from [google/material-design-icons](https://github.com/google/material-design-icons) into `~/.local/share/fonts/` and run `fc-cache -fv`.

---

## One-Click Multi-Distro Installer

Use [scripts/install.sh](./scripts/install.sh) to automatically install dependencies, build, install system-wide, and apply GAMUT right away:

- Auto-detects the distro via `/etc/os-release`: **Arch family** (`pacman`), **RHEL/Fedora family** (`dnf5`/`dnf`), **Ubuntu/Debian family** (`apt`), **Gentoo family** (`emerge`), **openSUSE** (`zypper`), **Void** (`xbps-install`), **Alpine** (`apk`), and **Solus** (`eopkg`).
- Only prompts interactively for a package manager name (e.g. `dnf`) if auto-detection fails; skips the prompt automatically when detected.

```bash
git clone git@github.com:Kuimuztion/GAMUT.git
cd GAMUT

# Install dependencies, build, install to /usr/local, and apply immediately
./scripts/install.sh

# Optional: also configure passwordless sudo rules for the Software & Control Hub
./scripts/install.sh --setup-sudo

# Optional: preview every command without mutating the system
./scripts/install.sh --dry-run

# Uninstall configs only & restore initial desktop state (keeps all installed dependencies)
./scripts/uninstall.sh
```

> To configure passwordless package management for `gamut --hub` separately after installation, run `./scripts/setup-pkg-sudo.sh`.

---

## Manual Build, Test & Install

```bash
git clone git@github.com:Kuimuztion/GAMUT.git
cd GAMUT

# Build Release (-O2)
make -j"$(nproc)"

# Optional: Debug build, unit tests, sanitizers & 80-column style check
make debug -j"$(nproc)"
make test
make test-debug
make test-san      # AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer
make check-width   # Check 80 display-column limit across src/*.c, include/*.h & tests/*.c (requires python3)

# Install (default PREFIX=/usr/local; use PREFIX="$HOME/.local" for user-local install)
sudo make install
# Or install without sudo:
make install PREFIX="$HOME/.local"
```

Uninstall:

```bash
sudo make uninstall
# Or: make uninstall PREFIX="$HOME/.local"
```

---

## Quick Start

```bash
# 1. Deploy Waybar / Niri / Mako / Kitty configs and the bundled default static wallpaper
#    (~/.config/niri/config.kdl and kitty configs are only provisioned when missing)
gamut --deploy

# 2. Open the Settings UI
gamut

# 3. Start the unified shell daemon
gamut --shell-daemon
```

Common CLI flags:

```bash
gamut --page icons              # Open a specific settings page directly (e.g. icons, layout, sys)
gamut --hub [tab]               # Open Software & Control Hub (updates/search/remove/network/bluetooth)
gamut --launcher                # Toggle the App Launcher
gamut --calendar                # Toggle the Calendar popup (with M3 12-petal analog clock)
gamut --notifications           # Toggle the top-left Notification Center panel
gamut --clipboard               # Toggle the top-left Clipboard History panel
gamut --devices                 # Toggle the top-left Drives & Devices panel
gamut --network                 # Toggle the top-right Network popup
gamut --bluetooth               # Toggle the top-right Bluetooth popup
gamut --audio                   # Toggle the top-right Audio control popup
gamut --dock-toggle             # Show/hide the Dock (supports bottom / left / right edges)
gamut --icon-style <color|material> # Switch between colored circular and Material You monochrome icons
gamut --wallpaper-daemon        # Run the multi-monitor Wayland live wallpaper daemon
gamut --live-wallpaper <dir>    # Switch to a Wallpaper Engine workshop directory
gamut --rotate-wallpaper        # Pick a random wallpaper in the active mode
gamut --screenshot-screen       # Fullscreen screenshot (save + clipboard)
gamut --screenshot-region       # Region screenshot (save + clipboard)
gamut --auto-icons              # Scan and generate 480x480 circular app icons
gamut --apply-icons             # Scan and apply icons to ~/.local/share/applications
gamut --restore-icons           # Restore all backed-up desktop menu icons
```

---

## Important Notes

1. **Non-Destructive Niri Config Split (`config.kdl` is never overwritten)**:
   - Dynamic theme rules, layer blur, window geometry, input/output overrides, and the wallpaper Overview backdrop rule (`place-within-backdrop true`) are written exclusively to `~/.config/niri/material-shell.kdl`.
   - `~/.config/niri/config.kdl` is **only generated when missing**. If you already maintain your own `config.kdl`, append the following lines near the **end** of the file:
     ```kdl
     // Base named workspaces (for recursive workspace management)
     workspace "1"
     workspace "2"
     workspace "3"

     // Autostart Waybar and the unified GAMUT daemon
     spawn-at-startup "waybar"
     spawn-at-startup "gamut" "--shell-daemon"

     // Include GAMUT's generated theme, system & wallpaper Overview rules
     include "material-shell.kdl"
     ```
   - To switch to GAMUT's default `config.kdl`, back up yours first and re-run `--deploy`:
     ```bash
     mv ~/.config/niri/config.kdl ~/.config/niri/config.kdl.bak
     gamut --deploy
     ```
2. **Waybar & Mako Config Overwrite Warning**:
   - Running `gamut --deploy` (or clicking Deploy in Developer Options) overwrites `~/.config/waybar/{config.jsonc,style.css,colors.css,google-logo.svg}` and `~/.config/mako/config`. Back up existing configs beforehand if needed:
     ```bash
     cp -a ~/.config/waybar ~/.config/waybar.bak 2>/dev/null || true
     cp -a ~/.config/mako ~/.config/mako.bak 2>/dev/null || true
     ```
3. **Bundled Default Wallpaper, Kitty Terminal Config & Live Wallpapers (Beta)**:
   - The repository bundles a default static wallpaper (`data/wallpapers/default.png`) and a translucent Catppuccin Mocha Kitty terminal preset (`data/kitty/{kitty.conf,theme.conf}`). Fresh installs via `./scripts/install.sh` or `gamut --deploy` automatically provision them to `~/Pictures/Wallpapers/default.png` and `~/.config/kitty/` and sample the initial Material 3 palette (existing custom configs are preserved or backed up as `.pre-gamut.bak`).
   - Static wallpapers are scanned recursively from `~/Pictures/Wallpapers` and all subdirectories.
   - Live wallpapers automatically detect local Steam Wallpaper Engine Workshop items (AppID `431960`) and bundled `assets`, caching the detected path in `settings.ini` and checking incrementally for new entries afterward.
   - Live wallpaper support is **Beta** and requires no third-party wallpaper tools; **some Scene-type Wallpaper Engine wallpapers may not be fully compatible**.
   - Scene wallpapers require an OpenGL 3.3 Core capable GPU driver; video wallpapers rely on GStreamer decoder plugins (if an MP4 plays blank, verify `gstreamer1-plugin-libav` / `gst-libav` / `gstreamer1.0-libav` or `openh264` is installed).
   - Scheduled random wallpaper rotation (`2 / 6 / 10 / 20 / 30` minutes; default `10` minutes) requires `--shell-daemon` to be running. Live wallpapers extract Material 3 theme colors once from their static cover image upon selection.
4. **Background Daemons, Software Hub & Optional Utilities**:
   - After rebuilding from source, restart any already-running `--shell-daemon` or `--wallpaper-daemon` processes to load the newly compiled binary.
   - Top bar module visibility, styling, and light/dark theme switches update seamlessly without flickering via live slots in `--shell-daemon` and Waybar `SIGUSR2`. The Dock supports **bottom / left / right** edge docking with smooth native layer-shell edge sliding, and static wallpaper switches animate via a top-right circular reveal wipe.
   - The Software & Control Hub (`Mod+H` / `gamut --hub`) automatically detects the host package manager (DNF5 / DNF / Pacman / APT / Zypper / Portage / APK / XBPS). Run `./scripts/setup-pkg-sudo.sh` to grant tightly scoped passwordless sudo rules if desired.
   - Audio output/microphone controls use `wireplumber` (`wpctl`), network uses `nmcli`, Bluetooth uses `bluetoothctl`, and display brightness uses `brightnessctl` / `ddcutil`. Missing optional tools degrade gracefully.
5. **Keybindings Scope & Icon Styles / Restoration**:
   - The Keybindings page only updates the `binds { ... }` block inside `~/.config/niri/config.kdl` after verifying syntax via `niri validate`.
   - App icons support both **colored circular** and dynamic-palette **Material You monochrome circular** styles. Before overriding any `.desktop` entry in `~/.local/share/applications/`, the original `Icon=` field is backed up to `~/.config/material-shell/icon-backups.ini` for one-click restoration.

---

## Default Niri Keybindings (Editable via the Keybindings Page)

| Shortcut | Action |
| --- | --- |
| `Mod+Return` | Open `kitty` terminal |
| `Mod+E` | Open `nautilus` file manager |
| `Mod+Shift+E` | Open `dolphin` file manager |
| `Mod+B` | Open Google Chrome (`google-chrome-stable`) |
| `Mod+X` | Toggle Material 3 App Launcher |
| `Mod+H` | Open Software & Control Hub (Updates / Search / Remove / Network / Bluetooth) |
| `Mod+Q` | Close focused window |
| `Mod+Left` / `Mod+Right` / `Mod+Wheel` | Focus column left / right |
| `Mod+F` | Toggle maximize column |
| `Mod+Shift+F` | Toggle fullscreen |
| `Mod+O` | Toggle Niri Overview |
| `Mod+Shift+Up` / `Mod+Shift+Down` | Focus previous / next workspace |
| `Print` | Fullscreen screenshot (save + copy) |
| `Mod+Print` | Region screenshot (save + copy) |
| `Mod+Shift+/` | Show hotkey overlay |

---

## Project Layout & Developer Documentation

```text
GAMUT/
├── Makefile                 # Release/Debug/Sanitizer builds, width check & install targets
├── LICENSE                  # GPL-3.0-only license
├── README.md / README.en.md # Chinese & English documentation
├── Documentation/           # Architecture, full module index & development guide
├── scripts/                 # Multi-distro installer (install.sh) & passwordless sudo setup (setup-pkg-sudo.sh)
├── include/                 # Project C headers (47 .h files, passed via -Iinclude)
├── src/                     # Project C17 sources (48 .c files: 24 CORE_SRCS & 24 UI_SRCS)
├── tests/                   # Core unit tests (test_core.c)
├── protocols/               # wlr-gamma-control & wlr-screencopy Wayland XML protocols
└── data/                    # Desktop entry, SVG icon, bundled Kitty preset & default wallpaper
```

For contributors and maintainers, see [Documentation/README.md](./Documentation/README.md):
- [Architecture & Runtime Data Flow](./Documentation/ARCHITECTURE.md)
- [Full Source & Header Module Index](./Documentation/MODULES.md)
- [Development, Extension & Verification Guide](./Documentation/DEVELOPMENT.md)

## License

Licensed under **GPL-3.0-only**. See [LICENSE](./LICENSE) for the full text.
