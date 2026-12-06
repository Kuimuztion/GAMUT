# GAMUT

简体中文 | [English](./README.en.md)

**GAMUT**（**G**TK **A**ll-in-one **M**aterial **U**nified **T**iling shell）是面向 **Niri (26.04+) + Waybar + Mako** 的原生 **C17 / GTK4** 桌面外壳控制中心与壁纸守护进程，采用 Material 3 视觉风格，单仓库自包含，不依赖外部个人脚本。源码架构与模块说明见 [Documentation/README.md](./Documentation/README.md)。

---

## 环境依赖

> 所有路径均通过 XDG 标准目录与 `/proc/self/exe` 动态解析，不包含硬编码的用户目录或固定屏幕分辨率。

### Fedora (41 / 42 / 43 / 44 / 45+)

```bash
# 1. 编译依赖
sudo dnf install \
  gcc make pkgconf-pkg-config \
  gtk4-devel gtk4-layer-shell-devel gdk-pixbuf2-devel glib2-devel \
  wayland-devel wayland-protocols-devel libepoxy-devel libpng-devel \
  gstreamer1-devel gstreamer1-plugins-base-devel \
  lz4-devel json-glib-devel librsvg2

# 2. 核心运行依赖、GStreamer 基础解码器与字体
sudo dnf install \
  niri waybar swaybg mako kitty wl-clipboard ImageMagick wireplumber libnotify \
  gstreamer1-plugins-base gstreamer1-plugins-good gstreamer1-plugins-bad-free \
  google-roboto-fonts material-icons-fonts google-noto-sans-cjk-fonts \
  cascadia-code-fonts

# 3. 可选工具（视频编码解码、网络/蓝牙/磁盘挂载、亮度与外接屏 DDC、默认应用）
sudo dnf install \
  gstreamer1-plugin-openh264 NetworkManager bluez udisks2 \
  brightnessctl ddcutil pavucontrol dolphin
# 若已启用 RPM Fusion，可额外安装 gstreamer1-plugin-libav 以支持更多 MP4/HEVC 视频壁纸编码
```

### Arch Linux

```bash
# 1. 编译依赖（wayland 包已包含 wayland-scanner）
sudo pacman -S --needed \
  base-devel pkgconf gtk4 gtk4-layer-shell gdk-pixbuf2 wayland \
  wayland-protocols libepoxy libpng gstreamer gst-plugins-base-libs \
  lz4 json-glib librsvg

# 2. 核心运行依赖、视频解码插件与字体
sudo pacman -S --needed \
  niri waybar swaybg mako kitty wl-clipboard imagemagick wireplumber libnotify \
  gst-plugins-base gst-plugins-good gst-libav \
  ttf-roboto noto-fonts-cjk ttf-cascadia-code ttf-material-icons

# 3. 可选工具（网络/蓝牙/磁盘挂载、亮度与外接屏 DDC、默认应用）
sudo pacman -S --needed \
  networkmanager bluez-utils udisks2 \
  brightnessctl ddcutil pavucontrol dolphin
```

> **Arch 字体说明**：界面图标依赖 `Material Icons Round` 连字。若 `ttf-material-icons` 未包含 Round 变体导致图标缺失或底框异常拉长，可安装 `otf-material-icons`（或 AUR `material-symbols-git`），或从 [google/material-design-icons](https://github.com/google/material-design-icons) 下载 `MaterialIconsRound-Regular.otf` 放入 `~/.local/share/fonts/` 后执行 `fc-cache -fv`。

### Debian (Trixie / Sid) / Ubuntu (24.10+)

```bash
# 1. 编译依赖（libwayland-bin 提供 wayland-scanner）
sudo apt update
sudo apt install \
  build-essential pkg-config \
  libgtk-4-dev libgtk4-layer-shell-dev libgdk-pixbuf-2.0-dev \
  libwayland-dev libwayland-bin wayland-protocols libepoxy-dev libpng-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
  liblz4-dev libjson-glib-dev librsvg2-common

# 2. 核心运行依赖、视频解码插件与字体（图标引擎兼容 ImageMagick 6 convert 与 7 magick）
sudo apt install \
  waybar swaybg mako-notifier kitty wl-clipboard imagemagick wireplumber \
  libnotify-bin gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
  gstreamer1.0-libav fonts-roboto fonts-noto-cjk fonts-cascadia-code \
  fonts-material-design-icons-iconfont

# 3. 可选工具
sudo apt install \
  network-manager bluez udisks2 \
  brightnessctl ddcutil pavucontrol dolphin
```

> **Debian / Ubuntu 补充说明**：
> 1. **Niri**：Debian 官方主仓库暂未收录 `niri`，请参照 [niri-wm/niri](https://github.com/niri-wm/niri) 编译或通过社区源安装（建议 26.04+）。
> 2. **Debian 12 (Bookworm) / Ubuntu 24.04 LTS**：默认源缺少 `libgtk4-layer-shell-dev`，需先从 [wmww/gtk4-layer-shell](https://github.com/wmww/gtk4-layer-shell) 源码编译安装。
> 3. **Material Icons Round 字体**：`fonts-material-design-icons-iconfont` 默认仅含标准体，需从 [google/material-design-icons](https://github.com/google/material-design-icons) 下载 `MaterialIconsRound-Regular.otf` 放入 `~/.local/share/fonts/` 并执行 `fc-cache -fv`。

---

## 一键安装脚本（多发行版自动识别）

项目提供 [scripts/install.sh](./scripts/install.sh) 一键完成依赖拉取、编译、整机安装与立即应用：

- 自动解析 `/etc/os-release` 识别 **Arch 系**（Arch / CachyOS / EndeavourOS / Manjaro 等 → `pacman`）、**RHEL/Fedora 系**（Fedora / RHEL / Rocky / Alma / CentOS 等 → `dnf5`/`dnf`）、**Ubuntu/Debian 系**（`apt`）、**Gentoo 系**（`emerge`）、**openSUSE**（`zypper`）、**Void**（`xbps-install`）、**Alpine**（`apk`）与 **Solus**（`eopkg`）。
- 仅在无法自动识别发行版时才提示手动输入包管理器名称（如 `dnf`）；自动识别成功则直接执行。

```bash
git clone git@github.com:Kuimuztion/GAMUT.git
cd GAMUT

# 一键安装依赖、编译至 /usr/local 并立即部署生效
./scripts/install.sh

# 可选：同时为「软件与控制中心」配置免密包管理 sudoers 规则
./scripts/install.sh --setup-sudo

# 可选：先预览将执行的全部命令（不修改系统）
./scripts/install.sh --dry-run

# 仅卸载用户配置并恢复初始桌面外观（不卸载任何已安装的系统依赖包）
./scripts/uninstall.sh
```

> 如仅需单独配置软件与控制中心（`gamut --hub`）的免密包管理权限，可在安装后运行 `./scripts/setup-pkg-sudo.sh`。

---

## 手动编译、测试与安装

```bash
git clone git@github.com:Kuimuztion/GAMUT.git
cd GAMUT

# 编译 Release (-O2)
make -j"$(nproc)"

# 可选：编译 Debug、运行单元测试、消毒器检查与 80 列宽检查
make debug -j"$(nproc)"
make test
make test-debug
make test-san      # AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer
make check-width   # 检查 src/*.c、include/*.h、tests/*.c 的 80 列宽规范（需 python3）

# 安装（默认 PREFIX=/usr/local；也可指定 PREFIX=~/.local 免 sudo 安装）
sudo make install
# 或仅安装到当前用户目录：
make install PREFIX="$HOME/.local"
```

卸载：

```bash
sudo make uninstall
# 或：make uninstall PREFIX="$HOME/.local"
```

---

## 快速上手

```bash
# 1. 部署 Waybar / Niri / Mako / Kitty 配置与内置默认静态壁纸
#    （~/.config/niri/config.kdl 与 kitty 配置仅在缺失时自动生成，不覆盖自定义配置）
gamut --deploy

# 2. 打开设置中心
gamut

# 3. 启动统一壳层守护进程
gamut --shell-daemon
```

常用命令行参数：

```bash
gamut --page icons              # 直接打开指定设置页（如 icons / layout / sys）
gamut --hub [页名]              # 打开软件与系统控制中心（updates/search/remove/network/bluetooth）
gamut --launcher                # 切换应用启动器
gamut --calendar                # 切换下拉日历（含 M3 12 瓣花瓣模拟表盘）
gamut --notifications           # 切换左上角通知中心面板
gamut --clipboard               # 切换左上角剪贴板历史面板
gamut --devices                 # 切换左上角设备与分区面板
gamut --network                 # 切换右上角网络管理浮层
gamut --bluetooth               # 切换右上角蓝牙管理浮层
gamut --audio                   # 切换右上角音频控制浮层
gamut --dock-toggle             # 呼出/收回任务栏（支持底部 / 左侧 / 右侧停靠）
gamut --icon-style <color|material> # 切换原色圆形图标或 Material You 单色圆标
gamut --wallpaper-daemon        # 运行 Wayland 多屏动态壁纸守护
gamut --live-wallpaper <目录>   # 切换指定 Wallpaper Engine 动态壁纸目录
gamut --rotate-wallpaper        # 按当前壁纸模式随机轮换一张壁纸
gamut --screenshot-screen       # 全屏截屏并保存/复制
gamut --screenshot-region       # 框选区域截屏并保存/复制
gamut --auto-icons              # 扫描并生成 480x480 圆形应用图标
gamut --apply-icons             # 扫描并将圆形图标写入 ~/.local/share/applications
gamut --restore-icons           # 还原全部已覆写的菜单图标备份
```

---

## 注意事项

1. **Niri 配置文件分离（不会覆盖已有 `config.kdl`）**：
   - 动态主题、毛玻璃、圆角、间距、输入/显示覆盖及壁纸 Overview 层规则（`place-within-backdrop true`）统一写入 `~/.config/niri/material-shell.kdl`。
   - `~/.config/niri/config.kdl` **仅在不存在时**由 `gamut --deploy` 生成；若已有自己的 `config.kdl`，请在其**末尾**追加以下内容：
     ```kdl
     // 固定基础工作区（配合递归工作区守护使用）
     workspace "1"
     workspace "2"
     workspace "3"

     // 随 Niri 自启顶栏与统一壳层守护
     spawn-at-startup "waybar"
     spawn-at-startup "gamut" "--shell-daemon"

     // 引入 GAMUT 动态生成的视觉、系统与壁纸 Overview 规则（放在末尾）
     include "material-shell.kdl"
     ```
   - 如需改用 GAMUT 生成的默认 `config.kdl`，请先备份旧文件再执行 `--deploy`：
     ```bash
     mv ~/.config/niri/config.kdl ~/.config/niri/config.kdl.bak
     gamut --deploy
     ```
2. **Waybar 与 Mako 配置覆盖提醒**：
   - 执行 `gamut --deploy`（或在「开发与调试」页点击部署）会覆盖 `~/.config/waybar/{config.jsonc,style.css,colors.css,google-logo.svg}` 与 `~/.config/mako/config`，已有自定义配置请提前备份：
     ```bash
     cp -a ~/.config/waybar ~/.config/waybar.bak 2>/dev/null || true
     cp -a ~/.config/mako ~/.config/mako.bak 2>/dev/null || true
     ```
3. **默认静态壁纸、Kitty 终端配置与动态壁纸（Beta）说明**：
   - 源码内置默认静态壁纸（`data/wallpapers/default.png`）与半透明 Catppuccin Mocha 风格 Kitty 终端配置（`data/kitty/{kitty.conf,theme.conf}`）；通过 `./scripts/install.sh` 或 `gamut --deploy` 首次部署时会自动安装至 `~/Pictures/Wallpapers/default.png` 与 `~/.config/kitty/`，并自动提取 Material 3 主题色（已有自定义配置会自动保留或备份为 `.pre-gamut.bak`）。
   - 静态壁纸递归扫描 `~/Pictures/Wallpapers` 及其全部子目录。
   - 动态壁纸会自动探测本地 Steam Wallpaper Engine 创意工坊（AppID `431960`）与内置 `assets` 目录，首次发现后缓存路径至 `settings.ini`，后续仅增量检测新增条目。
   - 动态壁纸功能当前处于 **Beta** 阶段，不依赖第三方壁纸工具；**对于部分场景（Scene）类型的壁纸不一定完美兼容**。
   - 场景壁纸需要支持 OpenGL 3.3 Core 的 GPU 驱动；视频壁纸依赖 GStreamer 解码插件（如播放 MP4 无画面，请确认已安装对应发行版的 `gstreamer1-plugin-libav` / `gst-libav` / `gstreamer1.0-libav` 或 `openh264`）。
   - 定时自动更换壁纸（可选 `2 / 6 / 10 / 20 / 30` 分钟，默认 `10` 分钟）依赖 `--shell-daemon` 保持运行；动态壁纸仅在切换时根据静态封面采样一次主题色。
4. **常驻守护、软件中心免密与可选工具**：
   - 重新编译二进制后，已在后台运行的 `--shell-daemon` 与 `--wallpaper-daemon` 需重启才会加载新可执行文件。
   - 顶栏模块显隐、样式及明暗切换采用零闪烁无感热更新（由 `shell-daemon` 实时槽位与 Waybar `SIGUSR2` 驱动）；任务栏支持**底部 / 左侧 / 右侧**三向停靠与自动隐藏原生 Layer-Shell 平滑滑出；静态壁纸切换自带右上角圆形扩张过渡动画。
   - 软件与系统控制中心（`Mod+H` / `gamut --hub`）自动适配当前发行版的原生包管理器（DNF5 / DNF / Pacman / APT / Zypper / Portage / APK / XBPS）；如需免密码执行更新/安装/卸载，可运行 `./scripts/setup-pkg-sudo.sh` 写入精确范围的 sudoers 规则。
   - 声音输出/麦克风控制依赖 `wireplumber`（`wpctl`），网络依赖 `nmcli`，蓝牙依赖 `bluetoothctl`，亮度依赖 `brightnessctl` / `ddcutil`；缺少可选工具时对应项会自动降级。
5. **快捷键修改范围与应用图标风格/还原**：
   - 「快捷键」页仅就地修改 `~/.config/niri/config.kdl` 中的 `binds { ... }` 块，并在写入前执行 `niri validate` 校验语法。
   - 应用图标支持**原色圆形图标**与随动态取色自动着色的 **Material You 单色圆标**两种风格；覆写 `.desktop` 前会自动把原 `Icon=` 备份到 `~/.config/material-shell/icon-backups.ini`，可随时在设置页一键还原。

---

## 默认 Niri 快捷键（可在「快捷键」页修改）

| 快捷键 | 行为 |
| --- | --- |
| `Mod+Return` | 打开 `kitty` 终端 |
| `Mod+E` | 打开 `nautilus` 文件管理器 |
| `Mod+Shift+E` | 打开 `dolphin` 文件管理器 |
| `Mod+B` | 打开 Google Chrome (`google-chrome-stable`) |
| `Mod+X` | 切换 Material 3 应用启动器 |
| `Mod+H` | 打开软件与系统控制中心（更新 / 安装 / 卸载 / 网络 / 蓝牙） |
| `Mod+Q` | 关闭当前聚焦窗口 |
| `Mod+Left` / `Mod+Right` / `Mod+滚轮` | 切换左/右侧窗口列 |
| `Mod+F` | 最大化/还原当前列宽 |
| `Mod+Shift+F` | 切换全屏 |
| `Mod+O` | 打开/关闭 Niri Overview 概览 |
| `Mod+Shift+Up` / `Mod+Shift+Down` | 切换到上/下一个工作区 |
| `Print` | 全屏截图并自动保存与复制 |
| `Mod+Print` | 区域框选截图并自动保存与复制 |
| `Mod+Shift+/` | 显示快捷键提示层 |

---

## 项目结构与开发者文档

```text
GAMUT/
├── Makefile                 # Release/Debug/Sanitizer 构建、80 列检查与安装规则
├── LICENSE                  # GPL-3.0-only 开源许可证
├── README.md / README.en.md # 中/英文说明文档
├── Documentation/           # 开发者与维护文档（架构、全量模块索引、开发指南）
├── scripts/                 # 多发行版一键安装脚本 (install.sh) 与软件中心免密配置 (setup-pkg-sudo.sh)
├── include/                 # 项目头文件（47 个 .h，构建通过 -Iinclude 引入）
├── src/                     # 项目源文件（48 个 .c，分为 24 个 CORE_SRCS 与 24 个 UI_SRCS）
├── tests/                   # 核心单元测试（test_core.c）
├── protocols/               # wlr-gamma-control & wlr-screencopy Wayland 协议 XML
└── data/                    # 应用 .desktop、SVG 图标、内置 Kitty 配置与默认静态壁纸
```

参与开发或维护请查阅 [Documentation/README.md](./Documentation/README.md)：
- [整体架构与运行时数据流](./Documentation/ARCHITECTURE.md)
- [全部源码文件与头文件模块职责索引](./Documentation/MODULES.md)
- [编码规范、扩展手册与自检清单](./Documentation/DEVELOPMENT.md)

## 开源协议

本项目采用 **GPL-3.0-only** 许可证，详见根目录 [LICENSE](./LICENSE)。
