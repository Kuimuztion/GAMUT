# Material Shell

简体中文 | [English](./README.en.md)

面向 **Niri (26.04+) + Waybar + Mako** 的原生 **C17 / GTK4** 桌面外壳控制中心与动态主题引擎，采用 **Google Material 3 Expressive + Android 17 磨砂玻璃** 设计语言，零外部脚本依赖，单仓库自包含：

- **Waybar / Niri / Mako 配置全内置**：由 `src/render.c` 直接生成并热部署到 `~/.config/waybar/`、`~/.config/niri/` 与 `~/.config/mako/`（包含内置 SVG、样式表、模糊规则与首次开箱 `config.kdl`），无需额外拷贝零散 dotfiles。
- **圆形图标引擎全内置（整合 4x SSAA 算法）**：`src/icons.c` 原生实现了 4x 超采样（`480×480`、444.84/480 直径比、边缘底板聚类提取与三分支自动判断），**不依赖任何外部个人脚本（如 `~/.local/bin/maff`）**，仅调用系统 ImageMagick（自动兼容 `magick` / `convert`）。

---

## 核心特性

- **统一单进程壳层守护（`--shell-daemon`）**：将底部悬浮任务栏（Dock）、下拉大号日历（`--calendar`）、Material 3 应用启动器（`--launcher`）、Niri 递归工作区守护、夜间护眼色温（`wlr-gamma-control`）与图标合规巡检合并至单常驻进程，通过 Unix Socket / 信号毫秒级响应，内存占用低且零轮询。
- **动态配色与壁纸引擎**：从当前壁纸提取主色并生成 Material 3 Expressive 深/浅/自动色板，联动 Waybar、Niri 焦点环与圆角毛玻璃、Mako 通知与 GTK3/GTK4 主题；缩略图采用后台线程 + FNV-1a 磁盘缓存（`~/.cache/material-shell/thumbs/`）。
- **双顶栏形态与模块管理**：支持 `islands`（三岛悬浮）与 `fullbar`（整条磨砂通栏 + Niri 26.04 原生背景模糊），内置原生 `niri/workspaces`、`niri/window`、`pulseaudio` 音量与麦克风芯片。
- **可视化快捷键管理（「快捷键」页）**：实时读取与编辑 `~/.config/niri/config.kdl` 的 `binds` 块，支持按键实时录制、重复快捷键冲突检测（右上角非抢焦点 Material 通知提示）、文件管理器选择启动目标以及一键恢复默认快捷键。
- **全自动圆形图标引擎（「应用图标风格」页）**：动态读取系统图标主题与 `Inherits` 继承链，支持 15 / 30 / 45 / 60 秒可调巡检周期与 `GFileMonitor` 新应用即时抢占，提供对比预览、单应用覆写与一键还原。
- **原生 Wayland 截屏**：直接基于 `wlr-screencopy-unstable-v1` 协议实现全屏（`--screenshot-screen`）与区域框选（`--screenshot-region`）截图，自动保存至 `~/Pictures/Screenshots/` 并写入剪贴板，带 Material 3 气泡提示（时长与 Mako 通知同步，可选 3s / 5s / 8s / 不通知）。
- **双语界面与开发者选项**：设置中心支持简体中文 / English 实时切换（不影响系统语言）；将「部署到 `~/.config`」「恢复默认」、配置健康检查、守护进程重启与日志查看收纳至「开发者选项」页，防止日常误触。

---

## 环境依赖

> 所有用户路径均通过 XDG 标准目录与 `/proc/self/exe` 动态解析，**无任何硬编码用户名或私有路径**。

### Fedora (41 / 42 / 43 / 44 / 45+)

```bash
# 1. 编译依赖
sudo dnf install \
  gcc make pkgconf-pkg-config \
  gtk4-devel gtk4-layer-shell-devel gdk-pixbuf2-devel wayland-devel librsvg2

# 2. 核心运行依赖与字体
sudo dnf install \
  niri waybar swaybg mako wl-clipboard ImageMagick wireplumber libnotify \
  google-roboto-fonts material-icons-fonts google-noto-sans-cjk-fonts

# 3. 可选工具（亮度/外接屏 DDC/音量面板/默认终端与文件管理器）
sudo dnf install brightnessctl ddcutil pavucontrol kitty dolphin
```

### Arch Linux

```bash
# 1. 编译依赖（wayland 包已自带 wayland-scanner）
sudo pacman -S --needed \
  base-devel pkgconf gtk4 gtk4-layer-shell gdk-pixbuf2 wayland librsvg

# 2. 核心运行依赖与字体
sudo pacman -S --needed \
  niri waybar swaybg mako wl-clipboard imagemagick wireplumber libnotify \
  ttf-roboto noto-fonts-cjk ttf-material-icons

# 3. 可选工具
sudo pacman -S --needed brightnessctl ddcutil pavucontrol kitty dolphin
```

> **Arch 字体提示**：Material Shell 图标连字依赖 `Material Icons Round`。如果 `ttf-material-icons` 未包含 Round 变体导致图标显示为英文词，可安装 `otf-material-icons`（或 AUR `material-symbols-git`），或从 [google/material-design-icons](https://github.com/google/material-design-icons) 下载 `MaterialIconsRound-Regular.otf` 放入 `~/.local/share/fonts/` 后执行 `fc-cache -fv`。

### Debian (Trixie / Sid) / Ubuntu (24.10+)

```bash
# 1. 编译依赖（libwayland-bin 提供 wayland-scanner）
sudo apt update
sudo apt install \
  build-essential pkg-config \
  libgtk-4-dev libgtk4-layer-shell-dev libgdk-pixbuf-2.0-dev \
  libwayland-dev libwayland-bin librsvg2-common

# 2. 核心运行依赖与字体（图标引擎自动兼容 ImageMagick 6 的 convert 与 7 的 magick）
sudo apt install \
  waybar swaybg mako-notifier wl-clipboard imagemagick wireplumber \
  libnotify-bin fonts-roboto fonts-noto-cjk fonts-material-design-icons-iconfont

# 3. 可选工具
sudo apt install brightnessctl ddcutil pavucontrol kitty dolphin
```

> **Debian / Ubuntu 补充说明**：
> 1. **Niri**：Debian 官方主仓库暂未收录 `niri`，请参照 [niri-wm/niri](https://github.com/niri-wm/niri) 使用 Cargo 源码编译或通过社区 OBS 源安装（建议使用 26.04+ 以支持原生层模糊）。
> 2. **Debian 12 (Bookworm) / Ubuntu 24.04 LTS**：软件源中暂缺 `libgtk4-layer-shell-dev`，需先从 [wmww/gtk4-layer-shell](https://github.com/wmww/gtk4-layer-shell) 源码编译安装。
> 3. **Material Icons Round 字体**：Debian 的 `fonts-material-design-icons-iconfont` 默认仅含标准体，请从 [google/material-design-icons](https://github.com/google/material-design-icons) 下载 `MaterialIconsRound-Regular.otf` 放入 `~/.local/share/fonts/` 并执行 `fc-cache -fv`。

---

## 编译、测试与安装

```bash
git clone git@github.com:Kuimuztion/material-shell.git
cd material-shell

# 编译 Release (-O2)
make

# 可选：编译 Debug 版本与运行完整测试 / 代码规范检查
make debug
make test
make test-debug
make test-san      # AddressSanitizer + UndefinedBehaviorSanitizer
make check-width   # 检查 80 显示列宽规范（需要 python3）

# 安装到系统路径（默认 PREFIX=/usr/local，也可指定 PREFIX=~/.local 免 sudo 安装）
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
# 1. 首次部署：自动生成并写入 ~/.config/waybar、~/.config/niri/material-shell.kdl 与 ~/.config/mako/config
#    （仅当 ~/.config/niri/config.kdl 尚不存在时，才会自动生成完整开箱 config.kdl）
material-shell --deploy

# 2. 打开 Material Shell 设置中心
material-shell

# 3. 启动统一单进程壳层守护（含 Dock / 日历 / 启动器 / 工作区 / 护眼 / 图标巡检）
material-shell --shell-daemon
```

## 注意事项（已有配置用户必读）

1. **Niri 配置文件分离策略（不会覆盖已有 `config.kdl`）**：
   - Material Shell 将动态配色、毛玻璃模糊、圆角、间距及输入/显示覆盖全部独立写入 `~/.config/niri/material-shell.kdl`，由程序全权管理。
   - 用户的 `~/.config/niri/config.kdl` **仅在文件不存在时**由 `material-shell --deploy` 自动生成；若你**已有**自己的 `config.kdl`，`--deploy` **不会覆盖它**，请手动在你的 `config.kdl` **末尾**（默认 `input`/`layout`/`window-rule` 之后）追加以下 4 行以启用联动：
     ```kdl
     // 固定基础工作区（配合递归工作区守护使用）
     workspace "1"
     workspace "2"
     workspace "3"

     // 随 Niri 自启顶栏与统一壳层守护
     spawn-at-startup "waybar"
     spawn-at-startup "material-shell" "--shell-daemon"

     // 引入 Material Shell 动态生成的视觉与系统配置（放在末尾以确保覆盖默认规则）
     include "material-shell.kdl"
     ```
   - 如果你希望直接采用 Material Shell 提供的完整开箱 `config.kdl`，可先备份再重新部署：
     ```bash
     mv ~/.config/niri/config.kdl ~/.config/niri/config.kdl.bak
     material-shell --deploy
     ```
2. **Waybar 与 Mako 配置覆盖提醒**：
   - 执行 `material-shell --deploy`（或在「开发者选项」点击部署）会**覆盖写入** `~/.config/waybar/{config.jsonc,style.css,colors.css,google-logo.svg}` 与 `~/.config/mako/config`。如果你之前已有自定义的 Waybar / Mako 配置，请务必提前备份：
     ```bash
     cp -a ~/.config/waybar ~/.config/waybar.bak 2>/dev/null || true
     cp -a ~/.config/mako ~/.config/mako.bak 2>/dev/null || true
     ```
3. **快捷键页面修改范围**：
   - 设置中心「快捷键」页仅就地更新 `~/.config/niri/config.kdl` 中的 `binds { ... }` 块，并在写入前先调用 `niri validate` 做语法校验，不会改动 `config.kdl` 中的其他段落；点击「恢复默认快捷键」会重置 `binds` 块，请注意确认。
4. **应用图标覆写与无损还原**：
   - 启用「应用图标风格」写入菜单前，程序会自动把原 `.desktop` 的 `Icon=` 字段备份到 `~/.config/material-shell/icon-backups.ini`，随时可在设置页一键全部还原。

常用命令行参数：

```bash
material-shell --page icons          # 直接打开应用图标风格页
material-shell --launcher            # 切换弹出 Material 3 应用启动器
material-shell --calendar            # 切换弹出大号 Material 3 日历
material-shell --screenshot-screen   # 立即全屏截图并保存/复制
material-shell --screenshot-region   # 框选区域截图并保存/复制
material-shell --auto-icons          # 扫描并生成合规 480x480 圆形图标
material-shell --apply-icons         # 扫描并将圆形图标写入 ~/.local/share/applications
```

---

## 默认 Niri 快捷键（可在「快捷键」页可视化修改）

| 快捷键 | 行为 |
| --- | --- |
| `Mod+Return` | 打开 `kitty` 终端 |
| `Mod+E` | 打开 `nautilus` 文件管理器 |
| `Mod+Shift+E` | 打开 `dolphin` 文件管理器 |
| `Mod+B` | 打开 Google Chrome (`google-chrome-stable`) |
| `Mod+X` | 切换 Material 3 应用启动器 |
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

## 项目结构

```text
material-shell/
├── Makefile                 # 构建、ASan/UBSan 测试、80 列检查与安装规则
├── LICENSE                  # GPL-3.0-only 开源许可证
├── README.md / README.en.md # 中/英文说明文档
├── data/                    # 应用 .desktop 与 SVG 图标
├── protocols/               # wlr-gamma-control & wlr-screencopy Wayland 协议 XML
├── src/                     # 核心 C17 模块（配色/配置渲染/图标引擎/守护进程/GTK4 UI）
└── tests/                   # 核心单元测试（test_core.c）
```

## 开源协议

本项目采用 **GPL-3.0-only** 许可证，详见根目录 [LICENSE](./LICENSE)。
