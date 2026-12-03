# 源码模块与文件职责索引

本文档列出仓库内**全部 40 个 `src/*.c` 源文件**与**全部 39 个 `include/*.h` 头文件**（以及协议与测试文件）的所属模块、构建分层（`CORE_SRCS` / `UI_SRCS`）与核心职责，方便快速定位代码并理解模块边界。

---

## 模块一：程序入口、配置、色板与配置渲染

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/main.c` | — | `UI_SRCS` | 统一可执行文件入口：首行调优 glibc 分配器，解析全部 CLI 参数，为高频浮层命令提供 `<5ms` Unix IPC 快速路径，按需选择 Cairo/GL GSK 后端并分发至设置中心或各守护模式。 |
| `src/config.c` | `include/config.h` | `CORE_SRCS` | 定义纯值结构体 `struct ms_config`、全局宏常量（`MS_APP_ID` / `MS_PATH_MAX` 等）、默认值、严格范围钳位 `ms_config_clamp()`、`settings.ini` 读写及 `config_version` 版本迁移。 |
| `src/i18n.c` | `include/i18n.h` | `CORE_SRCS` | 进程内中/英双语切换（原子整数读写，线程安全），提供 `ms_tr(zh, en)` 宏/函数，仅作用于 Material Shell 自身界面，不篡改系统 `LANG`/`LC_*`。 |
| `src/palette.c` | `include/palette.h` | `CORE_SRCS` | 壁纸 64×64 HSV 12 桶主色采样算法、Material 3 Expressive 深/浅/自动色板派生及 WCAG 2.1 前景/背景对比度校核（正文 `>= 4.5:1`）。 |
| `src/render.c` | `include/render.h` | `CORE_SRCS` | 生成并部署 Waybar（`colors.css` / `style.css` / `config.jsonc` / `google-logo.svg`）、Niri 26.04+（`material-shell.kdl` 与首次开箱 `config.kdl`）与 Mako 配置；部署内嵌自用 SVG 图标；协调 Waybar / `swaybg` / Niri / 守护进程的热重载与启停。 |
| `src/shell_ipc.c` | `include/shell_ipc.h` | `CORE_SRCS` | 统一壳层守护 Unix Socket 客户端（200ms 读写超时）、PID 文件路径定位、`ms_tune_allocator()` / `ms_trim_heap()` 内存控制，以及跨模块共享的 `ms_ascii_fmt_double()`、`ms_parse_ascii_floats()`、`ms_fit_fbo_size()` 基础原语。 |
| `src/theme_css.c` | `include/theme_css.h` | `UI_SRCS` | 生成全套 Material 3 GTK4 CSS 样式表（`@define-color a_*` 语义令牌注入，支持运行时热换肤），并提供 `ms_ui_monitor_logical_size()` 供各窗口自适应显示器逻辑尺寸。 |

---

## 模块二：统一壳层守护与桌面浮层

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/shell_daemon.c` | `include/shell_daemon.h` | `UI_SRCS` | 单进程常驻统一壳层守护（`--shell-daemon`）：在单一 GTK4 进程内整合 Dock、日历、启动器、三合一快捷面板、Niri 工作区线程、Wayland Gamma 线程、应用图标巡检与定时换壁纸；监听 Unix Socket、信号与 `settings.ini` 变更。 |
| `src/dock_model.c` | `include/dock_model.h` | `CORE_SRCS` | 底部任务栏纯数据与算法层（零 GTK 依赖）：按 `app_id` 聚合多窗口、解析 Niri JSON IPC 增量事件流、维护 `dock-order.txt` 持久化顺序与带 4px 迟滞死区的拖拽目标槽位计算。 |
| `src/dock.c` | `include/dock.h` | `UI_SRCS` | 底部悬浮圆形图标任务栏 UI：直连 `$NIRI_SOCKET` 订阅窗口事件（非 Niri 环境回退轮询）、60fps 阻尼拖拽动画、常驻/自动收起/永远隐藏三态显隐与 2px 透明底边感应条；后台图标映射通过 `dock_guard` 防悬空回调。 |
| `src/win_key.c` | `include/win_key.h` | `CORE_SRCS` | Linux `evdev` 只读单按 Win (`Super/Meta`) 键状态机，用于“永远隐藏”任务栏模式下精准区分单按 Win 与 Win 组合键；支持 USB 输入设备热插拔重扫，不记录任何普通键码。 |
| `src/calendar.c` | `include/calendar.h` | `UI_SRCS` | 顶栏下拉大号 6×7 交互式 Material 3 月历弹窗：支持守护预热瞬显（关闭仅隐藏并停表）及独立进程 Toggle 模式。 |
| `src/launcher.c` | `include/launcher.h` | `UI_SRCS` | 居中浮层应用启动器：支持应用搜索过滤、桌面目录 `GFileMonitor` 增量刷新、图标分批空闲加载与 `ms_trim_heap()` 内存收缩、中文输入法 preedit 兼容及显示器尺寸自适应。 |
| `src/panel_core.c` | `include/panel_core.h` | `CORE_SRCS` | 左上角快捷面板纯数据后端：通知历史解析与去重持久化（`notif-history.ini`）、基于 FNV-1a 的剪贴板文本/图片历史管理及孤儿图片回收、`lsblk`/`findmnt`/USB 设备树快照解析。 |
| `src/quick_panel.c` | `include/quick_panel.h` | `UI_SRCS` | 左上角三合一快捷中心浮层 UI（通知 / 剪贴板 / 设备与分区）：D-Bus 监听桌面通知、联动 `makoctl` 勿扰模式、托管 `wl-paste --watch` 捕获剪贴板、图片灯箱预览与 `udisksctl` 挂载/弹出。 |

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
| `src/icons.c` | `include/icons.h` | `CORE_SRCS` | 桌面应用图标形态诊断与 4x SSAA 圆形化合成引擎：72 条径向射线判别四类图标形态（已圆/可直切/需提 Logo/裸 Logo），纯 C 像素级生成 `480×480` 圆形图标并嵌入 `ms3` 指纹，解析当前图标主题 `Inherits` 继承链与用户级 `.desktop` 覆写/还原。 |
| `src/icon_watch.c` | `include/icon_watch.h` | `CORE_SRCS` | 后台定时巡检与新应用抢占调度器：通过 `icon-verified.ini` 持久化配置/环境签名跳过已合规项，利用 `GFileMonitor` 180ms 防抖将新装应用插队至高优队列并双线程处理。 |
| `src/thumbs.c` | `include/thumbs.h` | `CORE_SRCS` | 线程安全 FNV-1a 磁盘缩略图缓存与等比 Cover 裁切解码器：键含路径/纳秒 mtime/尺寸/透明通道，经线程隔离临时文件原子 `rename()` 落盘防止并发写坏。 |

---

## 模块五：壁纸库与自研动态壁纸渲染子系统（Beta）

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/wall_lib.c` | `include/wall_lib.h` | `CORE_SRCS` | 静态壁纸递归扫描（`dev:ino` 防符号链接成环）、Steam 431960 Workshop 与 Wallpaper Engine `assets` 自动发现及缓存（目录 FNV-1a 签名增量感知）、动态壁纸守护 IPC 启停与定时随机轮换调度。 |
| `src/wall_daemon.c` | `include/wall_daemon.h` | `UI_SRCS` | 自研多屏 Wayland 动态壁纸守护（`--wallpaper-daemon`）：为每块输出在 `BACKGROUND` 层创建 `"wallpaper"` 命名空间 `GtkGLArea`（同步至 Niri Overview）；支持视频后台预卷无缝接管、场景后台线程准备与 VSync 锁帧。 |
| `src/we_video.c` | `include/we_video.h` | `UI_SRCS` | 无声循环视频壁纸管线：基于 GStreamer `playbin3` 直通 NV12/I420 平面格式、三缓冲无锁槽位交换与双 PBO OpenGL 3.3 异步上传 + BT.709 片元着色器实时转 sRGB。 |
| `src/we_pkg.c` | `include/we_pkg.h` | `CORE_SRCS` | `scene.pkg` (`PKGV`) 按需 `pread()` VFS（拒绝 `..` 目录穿越、单条目 256 MiB 上限）与 `TEX`（`TEXV`/`TEXI`/`TEXB`/`TEXS`）解码器（支持 DXT1/3/5、RGBA8/RG8/R8、LZ4、内置 PNG/JPEG、精灵帧表及最小字节安全边界校验）。 |
| `src/we_shader.c` | `include/we_shader.h` | `CORE_SRCS` | Wallpaper Engine 着色器预处理器与 GLSL 330 Core 转译器：递归内联 `#include`（防循环）、解析 `[COMBO]` / 材质注解并注入 `TEXnFORMAT` 宏、改写旧式 GLSL 语法并注入安全 `mul()` / `ms_pow()`。 |
| `src/we_puppet.c` | `include/we_puppet.h` | `CORE_SRCS` | `MDLV0023` 骨骼蒙皮网格（`MDLV`/`MDLS`/`MDAT`/`MDLA`）二进制解析、关键帧循环插值、GPU 4 骨骼线性混合蒙皮（LBS）与眼部遮罩模板裁剪（`GL_STENCIL_TEST`）渲染；解析与绘制均校验顶点索引与算术溢出。 |
| `src/we_particles.c` | `include/we_particles.h` | `CORE_SRCS` | Wallpaper Engine 粒子物理与 3D 精灵批渲染器：实现 `boxrandom`/`sphererandom` 发射器、HashNoise1D 湍流、解析 3D Perlin CurlNoise 涡旋、控制点引力、重力/阻力积分、拖尾与精灵图集帧混合。 |
| `src/we_scene.c` | `include/we_scene.h` | `UI_SRCS` | Scene 场景图两阶段异步渲染引擎：阶段 1（后台线程）完成 VFS 读取/纹理与骨骼粒子解析/着色器转译并立刻关闭 VFS；阶段 2（主线程 GL）上传纹理、链接程序并复用等比乒乓 FBO 进行多通道合成。 |

---

## 模块六：系统硬件控制与 XDG 默认应用后端

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/sys_ctrl.c` | `include/sys_ctrl.h` | `CORE_SRCS` | 系统硬件与桌面控制后端：Niri 显示器 JSON 模式解析、全局深浅色同步、背光 `brightnessctl`/外接屏 `ddcutil` 原子合并调节、原生 Wayland `zwlr_gamma_control_v1` 16-bit 硬件 Gamma LUT 护眼色温、PipeWire `wpctl` 声音/麦克风控制、`nmcli` 网络与 sysfs 蓝牙探测、无特权会话操作。 |
| `src/default_apps.c` | `include/default_apps.h` | `CORE_SRCS` | 7 大类默认应用扫描、`~/.config/mimeapps.list` 同步、外部脚本/`.desktop` 导入为 `material-shell-custom-*` 桌面项，以及切换文件管理器时自动同步 `niri-portals.conf`。 |

---

## 模块七：GTK4 设置中心与 9 大导航页

| 源文件 | 头文件 | 分层 | 核心职责与维护要点 |
| --- | --- | --- | --- |
| `src/app.c` | `include/app.h` | `UI_SRCS` | 设置中心主窗口框架：左侧 Material 3 Navigation Rail 调度 9 大页面（首屏秒开 + 其余页面低优先级 idle 预建/点击懒建），托管统一防抖同步总线（CSS 120ms / 布局 260ms）与防自身保存回环逻辑。 |
| `src/preview.c` | `include/preview.h` | `UI_SRCS` | 设置中心顶部 Cairo + Pango 实时桌面与顶栏矢量预览画布，后台线程带序列号与存活守卫异步解码预览壁纸。 |
| `src/wall_ui.c` | `include/wall_ui.h` | `UI_SRCS` | 「外观与壁纸」设置页：home / 静态壁纸 / 动态壁纸 (Beta) 三视图瞬切、定时随机换壁纸下拉选项、Beta 兼容提示横幅与可取消缩略图工作线程池。 |
| `src/icon_ui.c` | `include/icon_ui.h` | `UI_SRCS` | 「应用图标」管理页：系统图标主题状态、巡检策略配置、分类筛选应用列表（分批 idle 渲染 + 纹理缓存）与单图标 4x SSAA 实时预览实验室（通过 `icon_ui_guard` 保护异步线程与文件选择器回调）。 |
| `src/sys_ui.c` | `include/sys_ui.h` | `UI_SRCS` | 「系统」设置页：语言与通知时长、PipeWire 输出/麦克风切换与增益/静音、Niri 多显示器分辨率/刷新率/缩放（`1.00x..3.00x`）、亮度/护眼/鲜艳度、键鼠与 Niri 窗口布局策略、网络/蓝牙状态与开关、本机信息及会话控制；异步探测由引用计数守卫保护。 |
| `src/default_apps_ui.c` | `include/default_apps_ui.h` | `UI_SRCS` | 「默认应用」管理页：后台线程一次性扫描 7 类默认应用，下拉「其他...」优先拉起 XDG Desktop Portal 文件选择器。 |
| `src/keybinds_ui.c` | `include/keybinds_ui.h` | `UI_SRCS` | 「快捷键」管理页与全局右上角非抢焦通知气泡 `ms_show_corner_toast()`：支持实时键鼠组合录制、即时冲突检测告警、增删改查与一键恢复默认。 |
| `src/dev_ui.c` | `include/dev_ui.h` | `UI_SRCS` | 「开发与调试」页：通过 `/proc/<pid>/smaps_rollup` 展示设置中心与守护进程内存占用、缓存统计、安全部署/恢复默认、守护重启、`malloc_trim` 与滚动诊断日志。 |

---

## 协议、资源与测试文件

| 路径 | 职责说明 |
| --- | --- |
| `protocols/wlr-gamma-control-unstable-v1.xml` | 护眼色温与色彩饱和度硬件 Gamma LUT 协议定义（由 `wayland-scanner` 生成至 `build/gen/`）。 |
| `protocols/wlr-screencopy-unstable-v1.xml` | 零外部工具静默截屏协议定义（由 `wayland-scanner` 生成至 `build/gen/`）。 |
| `data/io.github.kuimuztion.material-shell.svg` | 应用主 SVG 图标，构建期自动转为 `build/gen/app_icon_svg.h` 内嵌至二进制。 |
| `data/io.github.kuimuztion.material-shell.desktop` | 应用桌面启动项模板，用于 `make install`。 |
| `data/google-logo.svg` | 顶栏左上角应用菜单参考矢量资源。 |
| `tests/test_core.c` | 针对全部 21 个 `CORE_SRCS` 模块的自动化单元测试套件，支持 Release、Debug 与 ASan/UBSan/LSan 内存检错。 |
