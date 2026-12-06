# GAMUT 开发者与维护文档

本目录面向希望阅读源码、二次开发、排查问题或参与维护 **GAMUT**（**G**TK **A**ll-in-one **M**aterial **U**nified **T**iling shell）的开发者，系统整理了项目的整体架构、全部 48 个 `.c` 源文件与 47 个 `.h` 头文件的模块划分，以及构建、测试与扩展实践。

## 文档索引

| 文档 | 内容说明 | 推荐阅读场景 |
| --- | --- | --- |
| [ARCHITECTURE.md](./ARCHITECTURE.md) | 分层架构（`CORE_SRCS` vs `UI_SRCS`）、进程拓扑、IPC 与信号总线、配置文件及缓存落盘路径、多屏与分数缩放设计 | 首次接手仓库、梳理运行时进程与数据流 |
| [MODULES.md](./MODULES.md) | 全部 48 个 `src/*.c`、47 个 `include/*.h` 与 `scripts/` 的所属模块、职责边界、关键并发守卫与协作关系 | 定位具体功能实现文件、评估改动影响面 |
| [DEVELOPMENT.md](./DEVELOPMENT.md) | C17 编码规范、80 列宽与零警告红线、常见扩展任务操作清单（新增配置项/设置页/核心模块/图标/动态壁纸）与调试排障手册 | 编写新功能、修复 Bug、提交前质量自检 |

## 快速目录映射

```text
GAMUT/
├── include/          # 全部 47 个项目内部头文件（Makefile 通过 -Iinclude 引入）
├── src/              # 全部 48 个 C17 源文件（24 个零 GTK 的 CORE_SRCS 与 24 个 UI_SRCS）
├── scripts/          # 多发行版安装 (install.sh)、仅卸载配置 (uninstall.sh) 与软件中心免密脚本 (setup-pkg-sudo.sh)
├── tests/            # 核心单元测试（test_core.c，直接链接 CORE_SRCS，支持 ASan/UBSan）
├── protocols/        # Wayland 扩展协议 XML（wlr-gamma-control / wlr-screencopy）
├── data/             # 应用 .desktop、SVG 图标、内置 Kitty 配置与默认静态壁纸
├── Documentation/    # 本开发者与维护文档目录（含 assets/ 基准对比图）
└── Makefile          # Release/Debug/Sanitizer 构建、测试、80 列检查与安装规则
```

> 面向终端用户的安装、依赖、配置注意事项与常用命令行参数，请直接参阅根目录的 [README.md](../README.md) 或 [README.en.md](../README.en.md)。
