# 整体架构与运行时设计

## 1. 代码分层原则：`CORE_SRCS` vs `UI_SRCS`

在 [Makefile](../Makefile) 中，全部 C 源文件被严格拆分为两层：

1. **`CORE_SRCS`（24 个纯核心模块）**
   - 严禁依赖 GTK4 窗口/控件或 OpenGL 上下文（除 `we_puppet.c` / `we_particles.c` 内部 GL 绘制函数外，所有数据解析与物理步进接口均可脱离窗口系统独立运行）。
   - 直接链接至单元测试可执行文件 `build/test_core`（以及 Debug/ASan/UBSan 变体），保证配置解析、色板算法、无闪顶栏实时槽位、配置文件生成、多发行版包管理与网络/蓝牙后端、快捷键重写、Niri 事件流、二进制资产解码与纯 C `libpng16` 管线均可在无显示服务器的终端环境下自动验证。
2. **`UI_SRCS`（24 个界面、渲染与守护模块）**
   - 负责 GTK4 设置中心、软件与系统控制中心（`--hub`）、Wayland `wlr-layer-shell` 桌面浮层与右上角圆形切壁纸过渡、Material 3 矢量控件（如 12 瓣花瓣表盘）以及 OpenGL 3.3 动态壁纸渲染。
   - 所有头文件均统一放在 `include/` 下，由 `Makefile` 以 `-Iinclude`（而非 `-isystem`）引入，确保项目头文件本身同样受严格告警标志检查；外部依赖与 `build/gen/` 生成头文件则使用 `-isystem` 隔离第三方告警。

---

## 2. 进程拓扑与运行模式

`gamut` 编译为**单一二进制文件**，在 `src/main.c` 入口依据命令行参数路由至不同角色：

```text
                       +-------------------------------------------+
                       |           gamut (统一二进制入口)            |
                       +-------------------------------------------+
                        |             |                 |                 |
       (默认无参/--page) |   (--hub)   | (--shell-daemon)                  | (--wallpaper-daemon)
                        v             v                 v                 v
             +---------------+ +-------------+ +--------------------+ +-----------------------+
             | GTK4 设置中心  | | 软件与控制  | | 统一壳层常驻守护    | | 多屏动态壁纸渲染守护   |
             | (Cairo GSK)   | | 中心(Cairo) | | (Cairo GSK)        | | (OpenGL 3.3 GSK/GL)   |
             +---------------+ +-------------+ +--------------------+ +-----------------------+
                    |                               |  |  |  |  |  |                 |
                    |                               |  |  |  |  |  |          每个显示器 1 个
                    |                               |  |  |  |  |  |       Layer-Shell BACKGROUND
                    |                               |  |  |  |  |  |      GtkGLArea (namespace=
                    |                               |  |  |  |  |  |        "wallpaper")
                    |                               |  |  |  |  |  |
                    |                               |  |  |  |  |  +-- 定时壁纸轮换 + 圆形切壁纸幕布
                    |                               |  |  |  |  +------ 顶栏无闪实时槽位 (bar_live)
                    |                               |  |  |  +---------- 单线程应用图标巡检 (icon_watch)
                    |                               |  |  +-------------- Wayland Gamma 护眼线程
                    |                               |  +------------------ Niri 递归工作区紧缩线程
                    |                               +---------------------- 常驻 Dock/快捷监听 + 懒建浮层
                    |
                    +--- 修改配置 -> settings.ini -> render.c 生成配置 -> 无闪热重载
```

### 内存、动画与响应优化机制
- **分配器启动调优**：`src/main.c` 首行即调用 `ms_tune_allocator()`（位于 `src/shell_ipc.c`），通过 `mallopt()` 将 glibc 多线程 Arena 上限固定为 `2`，并将 `M_MMAP_THRESHOLD` 与 `M_TRIM_THRESHOLD` 收紧至 `64 KiB`，使所有 `>= 64 KiB` 的临时图像与画布缓冲在 `free()` 时直接通过 `munmap()` 归还内核；浮层收起与页面退出时主动调用 `ms_trim_heap()`。
- **纯 C `libpng16` 直解管线**：`thumbs.c` 提供 `ms_png_probe_size()` / `ms_png_load_pixbuf()` / `ms_png_load_scaled()` / `ms_png_save_pixbuf()`，全链路 PNG 场景（缩略图、圆形/Material 单色图标、壁纸取色、剪贴板预览、流式壁纸过渡）绕开 Fedora `libglycin-2` 沙盒加载器，大幅削减后台线程与 `memfd` 碎片。
- **浮层懒加载、45 秒空闲回收与延迟渲染**：`--shell-daemon` 冷启动仅常驻 Dock 与剪贴板/通知后台监听（快捷中心延后渲染卡片与图片缩略图至点击展开瞬间，关闭即清空缓存）；日历、应用启动器与右上控制浮层按需首次构建，收起闲置 45 秒后自动卸载控件与图标缓存；设置中心 9 大页面按需构建，离开壁纸/图标管理页即清理画廊纹理。
- **GSK 渲染后端隔离**：除 `--wallpaper-daemon` 明确需要 GPU OpenGL 上下文外，设置中心、软件控制中心与 `--shell-daemon` 默认选择轻量化 Cairo GSK 后端。
- **快捷键 `<5ms` IPC 快速路径**：触发 `--launcher`、`--calendar`、`--notifications`、`--clipboard`、`--devices`、`--network`、`--bluetooth`、`--audio`、`--dock-toggle` 以及静态壁纸过渡 `wallfade:<path>` 时，经 `$XDG_RUNTIME_DIR/material-shell-daemon.sock`（200ms 超时）瞬时唤醒常驻守护执行。
- **零闪烁顶栏热更新 (`bar_live.c`)**：Waybar 模块槽位内容写入 tmpfs（`$XDG_RUNTIME_DIR/material-shell/bar/`），模块显隐与数据刷新经 `SIGRTMIN+10..16` 与 `SIGUSR2` 实时推送，避免频繁重启 Waybar 造成顶栏闪烁。
- **零虚影原生 Dock 位移 & 零停顿圆形切壁纸**：Dock 采用 `120Hz` 单调时钟调用 `gtk_layer_set_margin()` + `wl_surface_commit()` 整体移动 Wayland 表面（支持底部/左侧/右侧三向停靠）；静态壁纸切换经守护内后台线程单图解码（0.02ms JPEG SOF 头探测 + 流式 `libpng16`），在 `LAYER_BOTTOM` 透明幕布上从右上角 `(w, 0)` 平滑扩张为圆形扫过全屏，覆盖完成后静默切换 `swaybg` 并立刻销毁画布（0 MiB 常驻开销）。

---

## 3. 配置与主题同步数据流

```text
壁纸文件 / 动态壁纸静态封面
        │
        ▼ (palette.c: 64x64 HSV 12 桶主色提取 + WCAG 2.1 对比度校准)
struct ms_palette + struct ms_config (config.c: 钳位 + settings.ini 持久化)
        │
        ├──► theme_css.c  ──► GTK4 GtkCssProvider（设置中心与全部壳层浮层瞬时换肤）
        │
        └──► render.c     ──► ~/.config/material-shell/generated/ 或 --deploy 目标目录
                ├── waybar/{colors.css, style.css, config.jsonc, google-logo.svg}
                ├── niri/material-shell.kdl（独立 visual/input/output/layout 覆盖文件）
                └── mako/config
```

- **动态壁纸配色不抖动原则**：切换动态壁纸时，仅针对壁纸静态封面（`preview.jpg/png/gif`）采样**一次** Material 3 色板，绝不逐帧读取动态画面动态跳色。
- **非破坏性 Niri 集成**：`render.c` 始终将动态规则写入独立的 `~/.config/niri/material-shell.kdl`，仅在 `~/.config/niri/config.kdl` 不存在时才生成开箱配置；快捷键管理页 (`keybinds.c`) 仅就地重写 `binds { ... }` 块并在落盘前通过 `niri validate` 校验语法。
- **Locale 无关序列化**：所有写入 CSS、Niri KDL、显示器 mode 及读取 Wallpaper Engine JSON/Shader 的浮点数均使用 `ms_ascii_fmt_double()` / `ms_parse_ascii_floats()`（底层基于 `g_ascii_formatd` / `g_ascii_strtod`），避免在逗号小数 locale（如 `de_DE`、`fr_FR`）下产生非法配置。

---

## 4. 关键运行时文件路径

所有路径均通过 GLib XDG 标准 API 与 `/proc/self/exe` 动态解析，不含任何硬编码用户目录：

| 路径 | 用途 | 维护模块 |
| --- | --- | --- |
| `~/.config/material-shell/settings.ini` | 全量用户配置与 Steam WE 路径缓存 | `config.c` / `wall_lib.c` |
| `~/.config/material-shell/generated/` | 预览模式生成的 Waybar/Niri/Mako 配置 | `render.c` |
| `~/.config/material-shell/dock-order.txt` | 底部任务栏用户拖拽排序表 | `dock_model.c` |
| `~/.config/material-shell/icon-backups.ini` | 应用 `.desktop` 原始 `Icon=` 备份表（支持一键还原） | `icons.c` |
| `~/.config/material-shell/icon-verified.ini` | 应用图标合规核验持久化缓存（配置/环境签名跳过） | `icon_watch.c` |
| `~/.cache/material-shell/notif-history.ini` | 通知中心持久化历史 | `panel_core.c` |
| `~/.cache/material-shell/thumbs/` | FNV-1a 磁盘缩略图缓存（`libpng16` / 原子 rename 写入） | `thumbs.c` |
| `~/.cache/material-shell/last-wallpaper.txt` | 最近一次应用的静态壁纸路径（判定是否触发圆形扩张过渡） | `render.c` |
| `~/.cache/material-shell/*.pid` | 托管进程 PID 记录（`shell-daemon` / `wallpaper-daemon` / `waybar` / `swaybg` 等） | `render.c` / `wall_lib.c` |
| `$XDG_RUNTIME_DIR/material-shell/bar/` | Waybar 无闪热更新实时槽位文件目录（tmpfs 零磁盘写入） | `bar_live.c` |
| `$XDG_RUNTIME_DIR/material-shell-daemon.sock` | 统一壳层守护 Unix 控制套接字 | `shell_ipc.c` / `shell_daemon.c` |
| `$XDG_RUNTIME_DIR/material-shell-wallpaper.sock` | 动态壁纸守护 Unix 控制套接字 | `wall_lib.c` / `wall_daemon.c` |
| `~/Pictures/Wallpapers/` | 静态壁纸递归扫描默认目录 | `wall_lib.c` |
| `~/Pictures/Screenshots/` | 原生 Wayland 截屏默认保存目录 | `shot_core.c` |

---

## 5. 多分辨率、分数缩放与线程安全约定

1. **多分辨率自适应**：
   - 设置窗口、壁纸灯箱、快捷抽屉与启动器统一通过 `ms_ui_monitor_logical_size()` 获取当前显示器逻辑尺寸，按比例限幅，兼顾 720p/1366×768/高缩放小屏与 2K/4K 大屏。
   - 动态壁纸 FBO 通过 `ms_fit_fbo_size()` 在 4K（3840×2160）与后处理像素上限内保持等比缩放，适配横屏、带鱼屏与竖屏；`wall_daemon.c` 通过 `GtkGLArea::resize` 获取真实物理像素尺寸，兼容 Wayland 分数缩放（1.25x / 1.5x / 1.75x 等）。
2. **后台线程与 UI 生命周期守卫**：
   - 凡从后台 `GThread` 或异步 `GAsyncReadyCallback` 回投主线程更新 GTK 控件的模块（如 `preview.c`、`icon_ui.c`、`sys_ui.c`、`default_apps_ui.c`、`dock.c`、`wall_ui.c`），均采用独立的原子引用计数守卫结构体（`refcnt` + `alive` 标志），窗口销毁时先原子置 `alive = 0` 并释放自身引用，彻底杜绝迟到回调触发 Use-After-Free。
3. **无僵尸子进程管理**：
   - 托管后台进程（`waybar`、`swaybg`、`--dock` 等）统一使用 `G_SPAWN_DEFAULT` 派生，利用 GLib 双 fork 自动回收中间进程并获取真实孙子进程 PID 写入 pidfile，避免长期运行或定时轮换壁纸累积 `<defunct>` 僵尸进程。
