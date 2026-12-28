# AGENTS.md

给所有在此仓库工作的智能体 / 开发者的通用规则。**每次准备 `git commit` / `git push` 前，先读这一节。**

## 提交 / 推送前必做：确认版本号

本项目的版本号**唯一来源**是 `CMakeLists.txt` 中的：

```cmake
project(BGAssistant VERSION x.y LANGUAGES CXX)
```

CMake 会把它注入为 `BGASSISTANT_VERSION`，源码中不得再手写或回退到写死的版本号。

每次 `git commit` / `git push` 前必须停下来确认：

1. 本次改动是否影响用户可见的程序行为（新功能、修复、发布内容）？如果是，**先更新 `CMakeLists.txt` 中的版本号**，再提交。
2. 版本号使用数字分段格式（如 `1.1`、`1.2`、`1.2.3`），自动更新按数字分段比较，兼容 `v1.1` tag。
3. 版本号变化后，同步检查 `README.md`、`BUILD.md` 中出现的版本号说明是否需要一起更新。
4. 仅修改文档、注释、CI/协作规则等且明确不发版时，可以不升版本，但需在 commit message 中体现这是文档/非发版改动。
5. 不要在未确认版本号前直接 commit/push；不要擅自创建 GitHub Release、Tag 或上传二进制。

## 提交范围检查

- 提交前检查 `git status` / `git diff --cached`，只提交与任务相关的文件。
- 不提交临时文件、编译产物、个人配置；`chrome多开示例/`、`home1080.bat` 等未跟踪文件不要顺手带入。
- 提交前做与改动范围相称的静态检查；本机没有 Qt 环境时不要声称编译或测试通过。
- Push 使用当前工作分支，不强制 Push，不覆盖远程已有提交。

## 自动更新相关约定

- 更新模块已合并为 `updatecore.*`（版本/配置/更新门）、`updater.*`（Release 检查/下载/托盘流程）、`selfupdate.*`（`--self-update` 更新模式）。
- 版本号注入点只有 `CMakeLists.txt`；`updatecore.h` 缺少该宏时会直接编译报错。
- 修改程序代码后，记得确认版本号已按上面规则处理。
