# Material Shell

[简体中文](./README.md) | English

A native **C17 / GTK4** desktop shell control center and dynamic theming engine for **Niri (26.04+) + Waybar + Mako**, styled after **Google Material 3 Expressive + Android 17 frosted glass**. Everything is self-contained inside this repository with zero external personal scripts:

- **Built-in Waybar, Niri & Mako config generation**: `src/render.c` generates and deploys `~/.config/waybar/`, `~/.config/niri/`, and `~/.config/mako/` directly from C (including embedded SVG assets, stylesheets, blur rules, and a ready-to-use starter `~/.config/niri/config.kdl` on fresh setups).
- **Built-in 4x SSAA circular icon engine**: `src/icons.c` natively implements 4x supersampled (`480×480`) circular Material icon conversion with automatic icon-theme discovery, edge-plate clustering, and 3-branch logo detection—no external scripts required (only system ImageMagick, supporting both `magick` and `convert`).

---

## Key Features

- **Unified Single-Process Shell Daemon (`--shell-daemon`)**: Combines the floating bottom Dock, dropdown Material 3 Calendar (`--calendar`), App Launcher (`--launcher`), recursive Niri workspace manager, Wayland night-light gamma control (`wlr-gamma-control`), and icon compliance watcher into one low-memory event-driven process with instant IPC wakeups.
- **Dynamic Material 3 Wallpaper Engine**: Extracts seed colors from your wallpaper to derive Dark / Light / Auto Material 3 Expressive palettes synchronized across Waybar, Niri focus rings & blur layers, Mako notifications, and GTK3/GTK4 themes. Thumbnails are decoded asynchronously with an FNV-1a disk cache (`~/.cache/material-shell/thumbs/`).
- **Dual Top-Bar Layouts**: Supports both `islands` (floating pill islands) and `fullbar` (frosted full-width bar with native Niri 26.04 background blur), native `niri/workspaces`, `niri/window`, and PipeWire/WirePlumber audio & microphone chips.
- **Visual Keybindings Manager**: Read and edit the `binds` block in `~/.config/niri/config.kdl` directly from the UI with live keystroke recording, duplicate-binding conflict detection (non-focus-stealing Material toast), file-picker command selection, and one-click restore defaults.
- **Automated Circular App Icon Engine**: Resolves the active icon theme and `Inherits` chain dynamically across XDG directories, verifies compliance (`480×480` circular badge), runs configurable periodic checks (`15 / 30 / 45 / 60s`) with instant `GFileMonitor` preemption for newly installed apps, and supports per-app overrides and full restore.
- **Native Wayland Screenshots**: Uses `wlr-screencopy-unstable-v1` directly for instant fullscreen (`--screenshot-screen`) and interactive region (`--screenshot-region`) capture, saving to `~/Pictures/Screenshots/` and copying to the Wayland clipboard with synced notification timeout (`3s / 5s / 8s / Off`).
- **Bilingual UI & Developer Options**: Live Simplified Chinese / English switcher inside Settings (independent of system locale), with destructive/maintenance actions (Deploy, Reset Defaults, health checks, daemon restart, logs) tucked safely under Developer Options.

---

## Dependencies

> All paths are resolved dynamically via XDG base directories and `/proc/self/exe`. There are **no hardcoded usernames or user-specific paths**.

### Fedora (41 / 42 / 43 / 44 / 45+)

```bash
# 1. Build dependencies
sudo dnf install \
  gcc make pkgconf-pkg-config \
  gtk4-devel gtk4-layer-shell-devel gdk-pixbuf2-devel wayland-devel librsvg2

# 2. Core runtime dependencies & fonts
sudo dnf install \
  niri waybar swaybg mako wl-clipboard ImageMagick wireplumber libnotify \
  google-roboto-fonts material-icons-fonts google-noto-sans-cjk-fonts

# 3. Optional utilities (backlight, external DDC/CI monitor, audio mixer, default apps)
sudo dnf install brightnessctl ddcutil pavucontrol kitty dolphin
```

### Arch Linux

```bash
# 1. Build dependencies (`wayland` includes `wayland-scanner`)
sudo pacman -S --needed \
  base-devel pkgconf gtk4 gtk4-layer-shell gdk-pixbuf2 wayland librsvg

# 2. Core runtime dependencies & fonts
sudo pacman -S --needed \
  niri waybar swaybg mako wl-clipboard imagemagick wireplumber libnotify \
  ttf-roboto noto-fonts-cjk ttf-material-icons

# 3. Optional utilities
sudo pacman -S --needed brightnessctl ddcutil pavucontrol kitty dolphin
```

> **Arch Font Note**: Material Shell uses `Material Icons Round` ligatures. If icons appear as raw English words with `ttf-material-icons`, install `otf-material-icons` (or `material-symbols-git` from the AUR), or download `MaterialIconsRound-Regular.otf` from [google/material-design-icons](https://github.com/google/material-design-icons) into `~/.local/share/fonts/` and run `fc-cache -fv`.

### Debian (Trixie / Sid) / Ubuntu (24.10+)

```bash
# 1. Build dependencies (`libwayland-bin` provides `wayland-scanner`)
sudo apt update
sudo apt install \
  build-essential pkg-config \
  libgtk-4-dev libgtk4-layer-shell-dev libgdk-pixbuf-2.0-dev \
  libwayland-dev libwayland-bin librsvg2-common

# 2. Core runtime dependencies & fonts (icon engine supports both IM7 `magick` and IM6 `convert`)
sudo apt install \
  waybar swaybg mako-notifier wl-clipboard imagemagick wireplumber \
  libnotify-bin fonts-roboto fonts-noto-cjk fonts-material-design-icons-iconfont

# 3. Optional utilities
sudo apt install brightnessctl ddcutil pavucontrol kitty dolphin
```

> **Debian / Ubuntu Notes**:
> 1. **Niri**: `niri` is not yet in Debian's main repositories. Build it from [niri-wm/niri](https://github.com/niri-wm/niri) via Cargo or use a community OBS repository (26.04+ is recommended for native layer blur).
> 2. **Debian 12 (Bookworm) / Ubuntu 24.04 LTS**: `libgtk4-layer-shell-dev` is not packaged by default; build and install [wmww/gtk4-layer-shell](https://github.com/wmww/gtk4-layer-shell) from source first.
> 3. **Material Icons Round Font**: `fonts-material-design-icons-iconfont` ships the classic style only. Download `MaterialIconsRound-Regular.otf` from [google/material-design-icons](https://github.com/google/material-design-icons) into `~/.local/share/fonts/` and run `fc-cache -fv`.

---

## Build, Test & Install

```bash
git clone git@github.com:Kuimuztion/material-shell.git
cd material-shell

# Build Release (-O2)
make

# Optional: Debug build, unit tests, sanitizers & style check
make debug
make test
make test-debug
make test-san      # AddressSanitizer + UndefinedBehaviorSanitizer
make check-width   # Verify 80 display-column limit (requires python3)

# Install system-wide (default PREFIX=/usr/local)
sudo make install
# Or install to your user prefix without sudo:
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
# 1. First-time deploy: generates ~/.config/waybar, ~/.config/niri/material-shell.kdl & ~/.config/mako/config
#    (Only creates ~/.config/niri/config.kdl if it does not already exist)
material-shell --deploy

# 2. Open the Material Shell Settings UI
material-shell

# 3. Start the unified single-process shell daemon (Dock, Calendar, Launcher, Workspaces, Night Light, Icon Watch)
material-shell --shell-daemon
```

## Important Notes (For Users with Existing Configs)

1. **Non-Destructive Niri Config Split (`config.kdl` is never overwritten)**:
   - Material Shell writes all dynamic colors, layer blur rules, window radius/gaps, and input/display overrides to a dedicated `~/.config/niri/material-shell.kdl` file.
   - `~/.config/niri/config.kdl` is **only generated when missing**. If you already have your own `config.kdl`, `--deploy` will **leave it untouched**. To integrate Material Shell, append the following lines near the **end** of your `~/.config/niri/config.kdl` (after your default `input`/`layout`/`window-rule` blocks so overrides take effect):
     ```kdl
     // Base named workspaces (for recursive workspace management)
     workspace "1"
     workspace "2"
     workspace "3"

     // Autostart Waybar and the unified Material Shell daemon
     spawn-at-startup "waybar"
     spawn-at-startup "material-shell" "--shell-daemon"

     // Include Material Shell's generated theme & system settings
     include "material-shell.kdl"
     ```
   - If you prefer to start fresh with Material Shell's full starter `config.kdl`, back up yours first and re-run `--deploy`:
     ```bash
     mv ~/.config/niri/config.kdl ~/.config/niri/config.kdl.bak
     material-shell --deploy
     ```
2. **Waybar & Mako Config Overwrite Warning**:
   - Running `material-shell --deploy` (or clicking Deploy in Developer Options) **overwrites** `~/.config/waybar/{config.jsonc,style.css,colors.css,google-logo.svg}` and `~/.config/mako/config`. Back up your existing configs beforehand if you want to keep them:
     ```bash
     cp -a ~/.config/waybar ~/.config/waybar.bak 2>/dev/null || true
     cp -a ~/.config/mako ~/.config/mako.bak 2>/dev/null || true
     ```
3. **Keybindings Page Scope**:
   - The Keybindings page only updates the `binds { ... }` block inside `~/.config/niri/config.kdl` and validates syntax via `niri validate` before atomically saving—all other sections of your `config.kdl` remain untouched. Using *Restore Defaults* resets the `binds` block.
4. **App Icon Overrides & Restore**:
   - Before modifying any `.desktop` entry in `~/.local/share/applications/`, the original `Icon=` value is backed up to `~/.config/material-shell/icon-backups.ini`, allowing one-click full restoration from Settings at any time.

Useful CLI flags:

```bash
material-shell --page icons          # Open App Icon Style page directly
material-shell --launcher            # Toggle the Material 3 App Launcher
material-shell --calendar            # Toggle the Material 3 Calendar popup
material-shell --screenshot-screen   # Instant fullscreen screenshot (save + clipboard)
material-shell --screenshot-region   # Interactive region screenshot (save + clipboard)
material-shell --auto-icons          # Scan and generate 480x480 circular app icons
material-shell --apply-icons         # Scan and apply icons to ~/.local/share/applications
```

---

## Default Niri Keybindings (Editable via the Keybindings Page)

| Shortcut | Action |
| --- | --- |
| `Mod+Return` | Open `kitty` terminal |
| `Mod+E` | Open `nautilus` file manager |
| `Mod+Shift+E` | Open `dolphin` file manager |
| `Mod+B` | Open Google Chrome (`google-chrome-stable`) |
| `Mod+X` | Toggle Material 3 App Launcher |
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

## Project Layout

```text
material-shell/
├── Makefile                 # Build, ASan/UBSan tests, width check & install targets
├── LICENSE                  # GPL-3.0-only license
├── README.md / README.en.md # Chinese & English documentation
├── data/                    # Desktop entry & SVG application icon
├── protocols/               # wlr-gamma-control & wlr-screencopy Wayland XML protocols
├── src/                     # Core C17 modules (palette, render, icon engine, daemon, GTK4 UI)
└── tests/                   # Core unit tests (test_core.c)
```

## License

Licensed under **GPL-3.0-only**. See [LICENSE](./LICENSE) for the full text.
