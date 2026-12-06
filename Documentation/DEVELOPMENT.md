# 开发、扩展与维护指南

本文档汇总 **GAMUT**（**G**TK **A**ll-in-one **M**aterial **U**nified **T**iling shell）的代码风格、构建测试流程以及最常见的二次开发与排障步骤，帮助贡献者快速上手并保持代码库一致性。

---

## 1. 编码规范与工程红线

1. **语言与编译器标准**
   - 统一采用 **C17 (`-std=gnu17`)**，开启全套严格告警：`-Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations -Wundef -Wmisleading-indentation -Wimplicit-fallthrough`。
   - **Release (`-O2`) 与 Debug (`-g -O0`) 构建必须均保持 0 警告**。
2. **排版与行宽（硬性检查）**
   - 采用 Linux 内核风格缩进：`.c` / `.h` / `Makefile` 使用 **8 列 Tab**，大括号遵循 K&R（函数定义 `{` 另起一行，控制语句同行），参见根目录 [.clang-format](../.clang-format) 与 [.editorconfig](../.editorconfig)。
   - **每行显示宽度严格 `<= 80` 列**（Tab 按 8 列展开，中文全角字符按 2 列计算）。提交前必须通过：
     ```bash
     make check-width
     ```
3. **头文件、注释与许可证**
   - 所有项目头文件均放在 `include/` 目录，源文件统一以 `#include "foo.h"` 引用（通过 `Makefile` 的 `-Iinclude` 解析）。
   - 新文件顶部必须包含标准 SPDX 与版权头：
     ```c
     /* SPDX-License-Identifier: GPL-3.0-only */
     /* Copyright (C) 2026 Kuimuztion */
     ```
   - 标识符使用英文，注释使用简体中文；公共头文件中每个导出函数需写明参数契约、返回值（约定成功返回 `0`，失败返回负 `errno`）与线程安全性。
4. **可移植性与健壮性底线**
   - **禁止硬编码用户名、`/home/<user>` 或特定显示器分辨率**：路径一律经 `g_get_home_dir()` / `g_get_user_config_dir()` / `g_get_user_cache_dir()` / `g_get_user_data_dir()` 拼接；窗口与渲染尺寸统一经 `ms_ui_monitor_logical_size()` 与 `ms_fit_fbo_size()` 适配。
   - **禁止 locale 敏感的浮点读写**：生成 CSS / Niri KDL / 配置串或解析外部资产中的小数时，一律使用 `ms_ascii_fmt_double()` 与 `ms_parse_ascii_floats()`，不得直接调用受 `LC_NUMERIC` 影响的 `snprintf("%.2f")` 或 `sscanf("%f")`。
   - **跨线程 UI 更新必须带生命周期守卫**：任何 `GThread` 或异步回调均不得裸传 UI 上下文指针，须使用原子 `refcnt` + `alive` 守卫结构体。
   - **PNG 解码与内存纪律**：PNG 探测/解码/缩放/落盘优先复用 `include/thumbs.h` 提供的纯 C `libpng16` 原语（`ms_png_*`），避免在 Fedora 等启用 `libglycin-2` 沙盒的系统上引入多余线程与 `memfd` 碎片；批量解码或关闭重型列表/浮层后须及时释放纹理缓存并调用 `ms_trim_heap()`。
   - **后台子进程不留僵尸**：无需等待退出码的常驻/脱管子进程使用 `G_SPAWN_DEFAULT` 派生，避免误用 `G_SPAWN_DO_NOT_REAP_CHILD` 导致 `<defunct>` 泄漏。

---

## 2. 常见扩展任务操作手册

### 2.1 新增一个持久化配置项
1. **定义字段**：在 `include/config.h` 的 `struct ms_config` 中添加纯值字段（禁止内嵌堆指针），并补充常量上下限或枚举。
2. **默认值与钳位**：在 `src/config.c` 中：
   - 于 `ms_config_defaults()` 设置安全默认值；
   - 于 `ms_config_clamp()` 校验并钳位合法范围；
   - 于 `ms_config_load_from()` 与 `ms_config_save_to()` 接入 `settings.ini` 读写（如需向后兼容旧配置迁移，可递增 `MS_CONFIG_VERSION`）。
3. **生效与界面联动**：
   - 若影响 Waybar / Niri / Mako 输出，在 `src/render.c` 中生成对应配置项；
   - 在对应的设置页（如 `src/sys_ui.c`、`src/wall_ui.c`、`src/app.c`）绑定控件并触发防抖同步回调。
4. **补充单元测试**：在 `tests/test_core.c` 中验证默认值、越界钳位、INI 读写往返及生成物文本。

### 2.2 新增一个设置中心导航页
1. 在 `include/` 与 `src/` 中成对创建 `include/<name>_ui.h` 与 `src/<name>_ui.c`。
2. 将 `src/<name>_ui.c` 追加到 [Makefile](../Makefile) 的 `UI_SRCS` 列表中。
3. 在 `src/app.c` 中注册左侧 Navigation Rail 条目、按需懒建钩子（不要在启动空闲期预建未访问页面）与 `ms_app_sync` 刷新回调，并在 `src/main.c` 的 `--page` 路由表中补充页名映射；如页面持有大量图片纹理，返回首页时应主动销毁卡片并调用 `ms_trim_heap()`。
4. 遵循 `ms-tile` / `ms-tile-single` / `ms-group-title` CSS 类名（定义在 `src/theme_css.c`），保持 Material 3 视觉统一。

### 2.3 新增一个零 GTK 核心模块并接入测试
1. 创建 `include/<mod>.h` 与 `src/<mod>.c`，确保仅依赖标准 C、GLib/GIO/GdkPixbuf/Wayland/LZ4/JSON-GLib 等基础库，不引入 `<gtk/gtk.h>`。
2. 将 `src/<mod>.c` 追加到 [Makefile](../Makefile) 的 `CORE_SRCS`。
3. 在 `tests/test_core.c` 中 `#include "<mod>.h"` 并编写独立测试函数（凡写入用户配置的测试必须在临时目录或 `fork()` 隔离 XDG 环境变量下运行，绝不触碰开发者真实 `~/.config`）。
4. 运行 `make test-san` 确认在 AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer 下零报错、零泄漏。

### 2.4 新增或修改设置页图标（防底框拉长）
GAMUT 界面小图标使用 `Material Icons Round` 字体的 OpenType 连字特性。**如果填写了该字体未收录的连字名，Pango 会回退为多个空白占位字形，导致图标圆底框被横向撑宽且看不见图标**。

新增图标前建议用以下单行命令验证目标连字在 `Material Icons Round` 下只渲染为 **1 个字形**：

```bash
python3 -c '
import gi, cairo
gi.require_version("Pango", "1.0"); gi.require_version("PangoCairo", "1.0")
from gi.repository import Pango, PangoCairo
cr = cairo.Context(cairo.ImageSurface(cairo.FORMAT_ARGB32, 300, 60))
l = PangoCairo.create_layout(cr)
l.set_font_description(Pango.FontDescription("Material Icons Round 18"))
for name in ["center_focus_strong", "view_carousel"]:
    l.set_text(name, -1)
    run = l.get_iter().get_run_readonly()
    print(name, "glyphs=", len(run.glyphs.glyphs), "px=", l.get_pixel_size())
'
```

> 注意：不要给 `Material Icons Round` 的 `GtkLabel` 设置 `max-width-chars` 或 `ellipsize`，否则 Pango 会在连字替换前截断英文名称导致图标失效。

### 2.5 调试与维护动态壁纸子系统（Beta）
- **两阶段加载边界**：涉及磁盘 I/O、LZ4 解压、JSON 解析、着色器预处理与骨骼/粒子反序列化的代码应放在 `ms_we_scene_prep_create()`（后台线程可安全执行）；OpenGL 纹理上传、着色器编译链接与 VAO/FBO 创建必须严格留在主线程 GL 上下文（`ms_we_scene_create_from_prep()`）。
- **二进制资产防御**：Wallpaper Engine 创意工坊包内容不可信，所有偏移、长度、纹理最小字节（`ms_we_tex_min_bytes()`）、顶点索引与子网格范围均须在上传 GPU 前做溢出与越界校验。
- **单独前台运行调试**：可直接停止旧守护后在前台运行 `./gamut --wallpaper-daemon` 观察标准错误输出，或使用 `G_MESSAGES_DEBUG=all` 与 `GST_DEBUG=2` 定位 GStreamer 解码管线问题。

---

## 3. 构建、测试与提交前自检清单

每次修改代码后，请按顺序执行以下验证：

```bash
# 1. 检查全仓 80 显示列宽规范（覆盖 src/*.c、include/*.h、tests/*.c）
make check-width

# 2. 全量清理并以 Release (-O2) 与 Debug (-g -O0) 确认零警告编译
make clean && make -j"$(nproc)"
make debug -j"$(nproc)"

# 3. 运行 Release / Debug / Sanitizer 三套单元测试
make test
make test-debug
make test-san

# 4. 可选：在逗号小数 locale 下复验无格式破坏
LC_ALL=de_DE.UTF-8 ./build/test_core

# 5. 若改动了 Niri KDL 生成逻辑，使用 niri 校验语法
niri validate -c ~/.config/material-shell/generated/niri/material-shell.kdl

# 6. 若改动了多发行版安装脚本，检查语法、shellcheck 与 dry-run 识别
bash -n scripts/install.sh && shellcheck -S warning scripts/install.sh
./scripts/install.sh --dry-run --yes
```

---

## 4. 常见问题与调试技巧

- **设置页修改已生效，但后台守护仍跑旧版本**：重新编译后，旧的 `--shell-daemon` 或 `--wallpaper-daemon` 进程不会自动替换镜像，请在设置中心「开发与调试」页重启守护，或在终端重启对应进程。
- **排查常驻内存**：打开设置中心「开发与调试」页查看 `smaps_rollup` 统计的 PSS/RSS，或使用 `cat /proc/$(cat ~/.cache/material-shell/shell-daemon.pid)/smaps_rollup`。
- **排查配置异常**：检查 `~/.config/material-shell/settings.ini` 与 `~/.config/niri/material-shell.kdl` 是否被外部工具改动，设置中心「开发与调试」页内置一键健康检查与日志视图。
