# 源码模块与文件职责索引

本文档列出仓库内**全部 48 个 `src/*.c` 源文件**、**全部 47 个 `include/*.h` 头文件**以及安装脚本、协议与测试文件的所属模块、构建分层（`CORE_SRCS` / `UI_SRCS`）与核心职责，方便快速定位代码并理解模块边界。

---

## 模块一：程序入口、配置、色板与配置渲染

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/main.c` | — | `UI_SRCS` | 统一可执行文件入口：首行调优 glibc 分配器，解析全部 CLI 参数（含 `--hub`、`--network`/`--bluetooth`/`--audio`、`--icon-style`、`--wall-fade`），为高频浮层命令提供 `<5ms` Unix IPC 快速路径，按需选择 Cairo/GL GSK 后端并分发至设置中心或各守护模式。 |
| `src/config.c` | `include/config.h` | `CORE_SRCS` | 定义纯值结构体 `struct ms_config`、全局宏常量（`MS_APP_ID` / `MS_PATH_MAX` 等）、默认值（含顶栏模块位标志、Dock 停靠边与图标风格枚举）、严格范围钳位 `ms_config_clamp()`、`settings.ini` 读写及 `config_version` 版本迁移。 |
| `src/i18n.c` | `include/i18n.h` | `CORE_SRCS` | 进程内中/英双语切换（原子整数读写，线程安全），提供 `ms_tr(zh, en)` 宏/函数，仅作用于 GAMUT 自身界面，不篡改系统 `LANG`/`LC_*`。 |
| `src/palette.c` | `include/palette.h` | `CORE_SRCS` | 壁纸 64×64 HSV 12 桶主色采样算法（PNG 走纯 C `libpng16` 快速解码）、Material 3 Expressive 深/浅/自动色板派生及 WCAG 2.1 前景/背景对比度校核（正文 `>= 4.5:1`）。 |
| `src/bar_live.c` | `include/bar_live.h` | `CORE_SRCS` | Waybar 零闪烁热更新数据驱动：在 `$XDG_RUNTIME_DIR/material-shell/bar/`（tmpfs）实时维护时钟、CPU/内存、Niri 三形态工作区与窗题、音频、网络、媒体及顶栏入口槽位，按需发送 `SIGRTMIN+10..16` 通知 Waybar 无感刷新。 |
| `src/render.c` | `include/render.h` | `CORE_SRCS` | 生成并部署全版本 Waybar 兼容配置（省略 `interval` 仅用 `signal` 触发 `waitingWorker()` 与动态 `$XDG_RUNTIME_DIR` 槽位路径）、Niri 26.04+（含 Kitty 透明圆角规则与首次开箱 `config.kdl`）、Mako、内嵌 SVG、内置 Kitty 配置与默认静态壁纸；协调无闪热重载与守护生命周期。 |
| `src/shell_ipc.c` | `include/shell_ipc.h` | `CORE_SRCS` | 统一壳层守护 Unix Socket 客户端（200ms 读写超时，支持 `MS_PATH_MAX` 级路径载荷）、PID 文件路径定位、`ms_tune_allocator()`（`M_ARENA_MAX=2` / `64KiB` mmap 阈值）/ `ms_trim_heap()` 内存控制，以及跨模块共享的 locale 无关浮点与 FBO 尺寸原语。 |
| `src/theme_css.c` | `include/theme_css.h` | `UI_SRCS` | 生成全套 Material 3 GTK4 CSS 样式表（`@define-color a_*` 语义令牌注入，完整适配深色与浅色主题热换肤），并提供 `ms_ui_monitor_logical_size()` 供各窗口自适应显示器逻辑尺寸。 |
| `src/m3_widgets.c` | `include/m3_widgets.h` | `UI_SRCS` | Material 3 Expressive 原生自绘控件库：12 瓣花瓣/扇贝动态模拟表盘（随主题色板实时联动）、波形进度条、加载指示器等共享 Cairo 矢量组件。 |

---

## 模块二：统一壳层守护与桌面浮层

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/shell_daemon.c` | `include/shell_daemon.h` | `UI_SRCS` | 单进程常驻统一壳层守护（`--shell-daemon`）：常驻托管 Dock、左快捷面板后台监听、`bar_live` 槽位、Niri 工作区、Wayland Gamma、图标巡检、定时换壁纸与进程内圆形切壁纸过渡；日历/启动器/右上浮层按需懒建并在收起 45 秒后自动回收。 |
| `src/dock_model.c` | `include/dock_model.h` | `CORE_SRCS` | 任务栏纯数据与算法层（零 GTK 依赖）：按 `app_id` 聚合多窗口、解析 Niri JSON IPC 增量事件流、维护 `dock-order.txt` 持久化顺序与带 4px 迟滞死区的拖拽目标槽位计算。 |
| `src/dock.c` | `include/dock.h` | `UI_SRCS` | 悬浮圆形图标任务栏 UI（支持底部 / 左侧 / 右侧三向停靠）：直连 `$NIRI_SOCKET` 订阅窗口事件、60fps 阻尼拖拽动画、常驻/自动收起/永远隐藏三态显隐；采用 `120Hz` 单调时钟调用 `gtk_layer_set_margin()` + `wl_surface_commit()` 驱动整张表面滑入/滑出，彻底消除残影与虚影。 |
| `src/win_key.c` | `include/win_key.h` | `CORE_SRCS` | Linux `evdev` 只读单按 Win (`Super/Meta`) 键状态机，用于自动收起/永远隐藏任务栏模式下精准区分单按 Win 与 Win 组合键；支持 USB 输入设备热插拔重扫，不记录任何普通键码。 |
| `src/calendar.c` | `include/calendar.h` | `UI_SRCS` | 顶栏下拉大号 6×7 交互式 Material 3 月历弹窗：集成 12 瓣花瓣动态模拟表盘（随主题色热同步），关闭时停表并调用 `ms_trim_heap()` 收缩堆内存。 |
| `src/launcher.c` | `include/launcher.h` | `UI_SRCS` | 居中浮层应用启动器：支持应用搜索过滤、桌面目录 `GFileMonitor` 增量刷新、图标分批空闲加载与关闭即 `ms_trim_heap()` 内存收缩、中文输入法 preedit 兼容及显示器尺寸自适应。 |
| `src/panel_core.c` | `include/panel_core.h` | `CORE_SRCS` | 左上角快捷面板纯数据后端：通知历史解析与去重持久化（`notif-history.ini`）、基于 FNV-1a 的剪贴板文本/图片历史管理及孤儿图片回收、`lsblk`/`findmnt`/USB 设备树快照解析。 |
| `src/quick_panel.c` | `include/quick_panel.h` | `UI_SRCS` | 左上角三合一快捷中心浮层 UI（通知 / 剪贴板 / 设备与分区）：守护冷启动保持 `wl-paste --watch` 与 D-Bus 通知监听在线、延后卡片与图片缩略图渲染至展开瞬间，PNG 预览走纯 C `libpng16`，收起即清空纹理缓存。 |
| `src/right_panel.c` | `include/right_panel.h` | `UI_SRCS` | 右上角快捷控制浮层（网络 / 蓝牙 / PipeWire 音频）：单入口直达对应页签且遵循单页聚焦设计，支持点击顶栏对应胶囊秒开与互斥收起。 |

---

## 模块三：Niri 合成器集成与原生 Wayland 截屏

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/niri_ws.c` | `include/niri_ws.h` | `CORE_SRCS` | Niri 递归工作区自动命名与空洞紧缩引擎：保留 1..3 号基础具名工作区，自动前移紧缩 `>=4` 号工作区空洞并清理过期命名；通过 `niri msg --json event-stream` 事件驱动零轮询运行。 |
| `src/keybinds.c` | `include/keybinds.h` | `CORE_SRCS` | `~/.config/niri/config.kdl` `binds` 块解析与安全写回引擎：规范化修饰键顺序以精确查重、保留用户其他 KDL 段落、写盘前执行 `niri validate` 语法校验，维护内置默认快捷键表。 |
| `src/shot_core.c` | `include/shot_core.h` | `CORE_SRCS` | 原生 Wayland `zwlr_screencopy_manager_v1` 零外部依赖抓帧引擎：经 `memfd` 静默获取输出帧，归一化 8 种 32-bit `wl_shm` 像素格式及 `Y_INVERT` 行序为 ARGB32，实现逻辑拖拽裁剪映射、PNG 落盘与 `wl-copy` 写入。 |
| `src/screenshot.c` | `include/screenshot.h` | `UI_SRCS` | 静默全屏截屏与冻结框选截屏覆盖层：框选前先抓帧再铺全屏 Layer-Shell 冻结画面防遮罩入镜；截屏完成提示气泡支持点击穿透并按用户顶栏高度动态偏移。 |

---

## 模块四：应用图标圆形化引擎与缩略图缓存

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/icons.c` | `include/icons.h` | `CORE_SRCS` | 桌面应用图标形态诊断与 4x SSAA 圆形化合成引擎：支持原色圆形与随动态取色着色的 **Material You 单色圆标**双风格（自动区分深/浅色板前景与底盘），PNG 读写走纯 C `libpng16` 并嵌入指纹，解析主题 `Inherits` 继承链与 `.desktop` 覆写/还原。 |
| `src/icon_watch.c` | `include/icon_watch.h` | `CORE_SRCS` | 后台定时巡检与新应用抢占调度器：通过 `icon-verified.ini` 持久化配置/色板/环境签名跳过已合规项，利用 `GFileMonitor` 180ms 防抖将新装应用插队至高优队列并单线程低开销处理。 |
| `src/thumbs.c` | `include/thumbs.h` | `CORE_SRCS` | 纯 C `libpng16` 编解码与探测原语（`ms_png_probe_size` / `load_pixbuf` / `load_scaled` / `save_pixbuf`）+ 线程安全 FNV-1a 磁盘缩略图缓存与等比 Cover 裁切解码器，经线程隔离临时文件原子 `rename()` 落盘。 |

---

## 模块五：壁纸库与自研动态壁纸渲染子系统（Beta）

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/wall_lib.c` | `include/wall_lib.h` | `CORE_SRCS` | 静态壁纸递归扫描（`dev:ino` 防符号链接成环）、Steam 431960 Workshop 与 Wallpaper Engine `assets` 自动发现及缓存（目录 FNV-1a 签名增量感知）、动态壁纸守护 IPC 启停与定时随机轮换调度。 |
| `src/wall_fade.c` | `include/wall_fade.h` | `UI_SRCS` | 静态壁纸零停顿右上角圆形扩张过渡渲染器：在 `shell-daemon` 后台线程单图解码新壁纸（0.02ms JPEG SOF 头探测 + 单遍流式 `libpng16` 直译 RGB24），在 `LAYER_BOTTOM` 透明幕布以右上角 `(w, 0)` 为圆心扩张覆盖全屏后静默替换 `swaybg` 并释放画布（0 MiB 常驻）。 |
| `src/wall_daemon.c` | `include/wall_daemon.h` | `UI_SRCS` | 自研多屏 Wayland 动态壁纸守护（`--wallpaper-daemon`）：为每块输出在 `BACKGROUND` 层创建 `"wallpaper"` 命名空间 `GtkGLArea`（同步至 Niri Overview）；支持视频后台预卷无缝接管、场景后台线程准备与 VSync 锁帧。 |
| `src/we_video.c` | `include/we_video.h` | `UI_SRCS` | 无声循环视频壁纸管线：基于 GStreamer `playbin3` 直通 NV12/I420 平面格式、三缓冲无锁槽位交换与双 PBO OpenGL 3.3 异步上传 + BT.709 片元着色器实时转 sRGB。 |
| `src/we_pkg.c` | `include/we_pkg.h` | `CORE_SRCS` | `scene.pkg` (`PKGV`) 按需 `pread()` VFS（拒绝 `..` 目录穿越、单条目 256 MiB 上限）与 `TEX`（`TEXV`/`TEXI`/`TEXB`/`TEXS`）解码器（支持 DXT1/3/5、RGBA8/RG8/R8、LZ4、内置 PNG/JPEG、精灵帧表及最小字节安全边界校验）。 |
| `src/we_shader.c` | `include/we_shader.h` | `CORE_SRCS` | Wallpaper Engine 着色器预处理器与 GLSL 330 Core 转译器：递归内联 `#include`（防循环）、解析 `[COMBO]` / 材质注解并注入 `TEXnFORMAT` 宏、改写旧式 GLSL 语法并注入安全 `mul()` / `ms_pow()`。 |
| `src/we_puppet.c` | `include/we_puppet.h` | `CORE_SRCS` | `MDLV0023` 骨骼蒙皮网格（`MDLV`/`MDLS`/`MDAT`/`MDLA`）二进制解析、关键帧循环插值、GPU 4 骨骼线性混合蒙皮（LBS）与眼部遮罩模板裁剪（`GL_STENCIL_TEST`）渲染；解析与绘制均校验顶点索引与算术溢出。 |
| `src/we_particles.c` | `include/we_particles.h` | `CORE_SRCS` | Wallpaper Engine 粒子物理与 3D 精灵批渲染器：实现 `boxrandom`/`sphererandom` 发射器、HashNoise1D 湍流、解析 3D Perlin CurlNoise 涡旋、控制点引力、重力/阻力积分、拖尾与精灵图集帧混合。 |
| `src/we_scene.c` | `include/we_scene.h` | `UI_SRCS` | Scene 场景图两阶段异步渲染引擎：阶段 1（后台线程）完成 VFS 读取/纹理与骨骼粒子解析/着色器转译并立刻关闭 VFS；阶段 2（主线程 GL）上传纹理、链接程序并复用等比乒乓 FBO 进行多通道合成。 |

---

## 模块六：系统硬件控制、网络蓝牙、包管理与默认应用后端

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/sys_ctrl.c` | `include/sys_ctrl.h` | `CORE_SRCS` | 系统硬件与桌面控制后端：Niri 显示器 JSON 模式解析、全局深浅色同步、背光 `brightnessctl`/外接屏 `ddcutil` 原子合并调节、原生 Wayland `zwlr_gamma_control_v1` 16-bit 硬件 Gamma LUT 护眼色温、PipeWire `wpctl` 声音/麦克风控制与无特权会话操作。 |
| `src/net_bt_core.c` | `include/net_bt_core.h` | `CORE_SRCS` | 网络（`nmcli` Wi-Fi 扫描、密码连接、断开/遗忘、开关控制）与蓝牙（`bluetoothctl` 扫描、配对、信任、连接/断开与电源状态解析）纯 C 异步数据后端。 |
| `src/pkg_core.c` | `include/pkg_core.h` | `CORE_SRCS` | 多发行版原生包管理器统一后端：自动探测 DNF5 / DNF / Pacman / APT / Zypper / Portage / APK / XBPS，支持可更新列表、关键词搜索（同步识别已安装状态）、已装包列表查询及非交互 `sudo -n` / `pkexec` 提权事务流式输出。 |
| `src/default_apps.c` | `include/default_apps.h` | `CORE_SRCS` | 7 大类默认应用扫描、`~/.config/mimeapps.list` 同步、外部脚本/`.desktop` 导入为 `material-shell-custom-*` 桌面项，以及切换文件管理器时自动同步 `niri-portals.conf`。 |

---

## 模块七：GTK4 设置中心与软件与系统控制中心

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/app.c` | `include/app.h` | `UI_SRCS` | 设置中心主窗口框架：左侧 Material 3 Navigation Rail 调度 9 大页面（全部按需懒建，零启动预建膨胀；含顶栏全部模块显隐与三向 Dock 停靠配置），托管统一防抖同步总线与防自身保存回环逻辑。 |
| `src/preview.c` | `include/preview.h` | `UI_SRCS` | 设置中心顶部 Cairo + Pango 实时桌面与顶栏矢量预览画布，后台线程带序列号与存活守卫异步解码预览壁纸。 |
| `src/wall_ui.c` | `include/wall_ui.h` | `UI_SRCS` | 「外观与壁纸」设置页：home / 静态壁纸 / 动态壁纸 (Beta) 三视图瞬切，点击壁纸先行触发 `<1ms` IPC 圆形过渡并复用 `240×135` 缩略图取色，返回首页即释放画廊纹理并裁剪堆内存。 |
| `src/icon_ui.c` | `include/icon_ui.h` | `UI_SRCS` | 「应用图标」管理页：支持原色圆形 / Material You 单色圆标一键切换、巡检策略、分类筛选列表与 4x SSAA 预览实验室，返回概览即释放列表与纹理缓存。 |
| `src/sys_ui.c` | `include/sys_ui.h` | `UI_SRCS` | 「系统」设置页：语言与通知时长、PipeWire 输出/麦克风切换与增益/静音、Niri 多显示器分辨率/刷新率/缩放（`1.00x..3.00x`）、亮度/护眼/鲜艳度、键鼠与 Niri 窗口布局策略、网络/蓝牙状态、本机信息及会话控制。 |
| `src/net_bt_ui.c` | `include/net_bt_ui.h` | `UI_SRCS` | 可复用的 Material 3 网络与蓝牙管理视图组件，同时嵌入右上角快捷控制浮层（`right_panel.c`）与软件与系统控制中心（`hub_ui.c`）。 |
| `src/hub_ui.c` | `include/hub_ui.h` | `UI_SRCS` | 独立软件与系统控制中心窗口（`Mod+H` / `--hub`）：采用 Material 3 Expressive 控件集成应用更新、搜索安装（含实时进度与已装态回显）、应用卸载以及网络/蓝牙管理，页签切换默认静默按需刷新。 |
| `src/default_apps_ui.c` | `include/default_apps_ui.h` | `UI_SRCS` | 「默认应用」管理页：后台线程一次性扫描 7 类默认应用，下拉「其他...」优先拉起 XDG Desktop Portal 文件选择器。 |
| `src/keybinds_ui.c` | `include/keybinds_ui.h` | `UI_SRCS` | 「快捷键」管理页与全局右上角非抢焦通知气泡 `ms_show_corner_toast()`：支持实时键鼠组合录制、即时冲突检测告警、增删改查与一键恢复默认。 |
| `src/dev_ui.c` | `include/dev_ui.h` | `UI_SRCS` | 「开发与调试」页：通过 `/proc/<pid>/smaps_rollup` 展示设置中心与守护进程内存占用、缓存统计、安全部署/恢复默认、守护重启、`malloc_trim` 与滚动诊断日志。 |

---

## 脚本、协议、资源与测试文件

| 路径 | 职责说明 |
| --- | --- |
| `scripts/install.sh` | 多发行版一键安装脚本：自动解析 `/etc/os-release` 识别 8 大发行版系（含 `librsvg`、`kitty` 与 Cascadia Code 字体）、部署 Kitty 配置与默认静态壁纸、补全已有 Niri `config.kdl` 自启项、以 `KillMode=process` 托管启动守护避免波及子应用，支持 `--dry-run` / `--setup-sudo` / `--prefix`。 |
| `scripts/uninstall.sh` | 仅配置卸载脚本：保留全部已装系统依赖包，停止壳层相关服务、无损还原 `.pre-gamut.bak` 与 `.desktop` 图标备份、清理 Waybar/Niri/Mako/Kitty/GTK3&4/默认壁纸与运行状态并刷新会话恢复初始外观，支持 `--dry-run` / `-y` / `--keep-wallpaper` / `--remove-bin`。 |
| `scripts/setup-pkg-sudo.sh` | 为「软件与控制中心」写入精确白名单范围的 `/etc/sudoers.d/` 免密包管理配置（含 `visudo -c` 校验与一键撤销）。 |
| `protocols/wlr-gamma-control-unstable-v1.xml` | 护眼色温与色彩饱和度硬件 Gamma LUT 协议定义（由 `wayland-scanner` 生成至 `build/gen/`）。 |
| `protocols/wlr-screencopy-unstable-v1.xml` | 零外部工具静默截屏协议定义（由 `wayland-scanner` 生成至 `build/gen/`）。 |
| `data/io.github.kuimuztion.material-shell.svg` | 应用主 SVG 图标，构建期自动转为 `build/gen/app_icon_svg.h` 内嵌至二进制。 |
| `data/io.github.kuimuztion.material-shell.desktop` | 应用桌面启动项模板，用于 `make install`。 |
| `data/google-logo.svg` | 顶栏左上角应用菜单参考矢量资源。 |
| `data/kitty/kitty.conf`、`theme.conf` | 内置 Kitty 终端配置与 Catppuccin Mocha 配色主题（Cascadia Code + 半透明磨砂窗口，安装至 `<PREFIX>/share/gamut/kitty/`）。 |
| `data/wallpapers/default.png` | 内置默认 4K 静态壁纸（安装至 `<PREFIX>/share/gamut/wallpapers/default.png`，首次部署自动复制至 `~/Pictures/Wallpapers/default.png` 并提取主题色）。 |
| `tests/test_core.c` | 针对全部 24 个 `CORE_SRCS` 模块的自动化单元测试套件（含 `libpng16`、多发行版包管理、网络蓝牙解析、顶栏实时槽位等），支持 Release、Debug 与 ASan/UBSan/LSan 内存检错。 |
