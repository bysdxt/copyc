# AGENTS.md

本文件记录协助开发本项目的助手需要了解的信息。

## 项目概况

- `copyc`（Copy Compared）：Windows 命令行工具，将源目录复制到目标目录，按 64KB 块比较，仅写入内容不同的字节区间以减少 SSD 写入量。
- 实现语言：C/C++，VS 编译；仅依赖 Win32 API，不使用 CRT（`/NODEFAULTLIB`）。
- 唯一权威设计文档：[开发文档.md](开发文档.md)。任何实现、测试、文档修改前先读该文档，文档与代码必须保持一致。

## 当前状态

- 阶段：文档已确认，已开始实现。源码：[copyc.c](copyc.c)（单文件，UTF-8 带 BOM，含中文注释）。
- 构建环境：VS 2022 Community（`C:\Program Files\Microsoft Visual Studio\2022\Community`），x64。
- 构建脚本：`build_debug.bat`（输出 `temp\build\debug\copyc.exe`，含 PDB）、`build_release.bat`（输出 `temp\build\release\copyc.exe`）。
- 编译参数：`/W4 /GS- /NODEFAULTLIB /ENTRY:wWinMainCRTStartup /SUBSYSTEM:CONSOLE /STACK:33554432 kernel32.lib shell32.lib`（主线程栈 32MB 预留，应对最坏约 16K 层目录递归及 Win32 API 栈开销）；Debug 为 `/Od /Zi /DEBUG`，Release 为 `/O2 /OPT:REF /OPT:ICF`。
- 因 `/NODEFAULTLIB`，源码内自带 `memcpy`/`memset` 实现并用 `#pragma function` 禁用内建，避免编译器生成 CRT 调用。
- 不生成清单文件：所有文件系统 API 均使用 `\\?\` / `\\?\UNC\` 前缀，无需 `longPathAware` 清单（已实测 400+ 字符输入路径可正常处理）。

## 目录约定

- `开发文档.md`：设计与规格说明。
- `temp/`：用于后续项目测试的临时目录（测试用源/目标目录、测试数据等放在这里）。
- 本项目已初始化 git 仓库。

## 关键需求记录

- 读取源文件时，若当前长度与打开时记录的 `srcSize` 不一致——变短（读不到预期数据）或变长（能读到更多数据）——均按错误处理：打印错误信息后退出（退出码 1，不打印退出统计）。
  - 检测点与错误格式见 [开发文档.md](开发文档.md) 6.2、8、12 节，测试要点见 13 节第 19、20 条。
  - 错误格式：`Error: source file size mismatch: <src file path> (expected <srcSize>, actual <curSize>)\r\n`。
- 块大小为常量 `BLOCK_SIZE`（默认 65536），测试时可临时改为 16 便于覆盖多块场景，提交前必须恢复 65536。
- 用户中断（Ctrl+C、关闭控制台等）：控制台控制处理函数中直接 `TerminateProcess(GetCurrentProcess(), (UINT)-1)`，退出码 -1，不打印统计。

## 工作约定

- 交流语言：中文。
- 用户偏好自行运行测试/验证命令；除非确有必要或用户要求，不要主动执行测试命令。
- 不要修改或删除 `开发文档.md` 中已确认的规格，除非用户要求；发现新的不明确点先向用户确认，再同步更新文档。
- 修改代码时保持文档同步更新（规格以文档为准）。
- 每完成一轮文件修改后直接执行 `git commit`（不 push），保留存档方便用户 diff 查看改动；提交前检查 `git status` 确认包含预期文件。
