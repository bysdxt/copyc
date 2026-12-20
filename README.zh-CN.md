# copyc (Copy Compared)

[English](README.md) | 简体中文

`copyc` 是一个 Windows 命令行工具，用于将源目录树复制到目标目录。与普通复制不同，它按 **64 KiB 块**比较源文件和目标文件，**只写入内容不同的字节区间**（块内头尾相同的字节不写），以减少 SSD 写入量。

- 语言：C（单文件 [copyc.c](copyc.c)）
- 平台：Windows 10+，支持长路径（最长 32767 宽字符）
- 运行时：不使用 C/C++ CRT（`/NODEFAULTLIB`），仅依赖 Win32 API
- 完整设计规格：[开发文档.md](开发文档.md)

## 特性

- 块比较：满 64 KiB 的块使用 8 字节（`UINT64`）比较，仅末尾不足一块时逐字节比较。
- 每个不同的块只写入 `[firstDiff, lastDiff]` 区间；目标文件比源长时截断到源大小。
- 任一侧是符号链接、Junction、硬链接或其他重解析点（WOF 压缩、dedup、云占位等）时跳过，并在结束时统计跳过数量；根目录本身是链接时跟随到真实目标目录复制。
- 复制源文件的基本属性（只读、隐藏、系统、归档、不索引内容）；目标已存在且只读时先清只读位再写入。不复制时间戳、ACL 和 ADS。
- 拒绝源目录与目标目录相互包含或相同的情况。检测基于规范化后的最终路径（`GetFinalPathNameByHandleW`），可识别本地路径、junction/符号链接、8.3 短名、大小写差异；但指向同一物理目录的别名写法（映射盘与 UNC、`subst` 盘、服务器名别名/DFS 名称）不会被判为包含或相同。
- 读取过程中校验源文件长度：与打开时记录的大小不一致（变短或变长）即报错退出。
- stdout 为真控制台时每 331 ms 刷新进度行，并在控制台标题显示最近读取速度（如 `read 123.45 MiB/s`）；退出或中断时还原原标题。
- 退出统计：读写字节数与百分比、CPU 时间、实际耗时。
- 支持 Ctrl+C / Ctrl+Break / 关闭控制台 / 注销 / 关机立即终止进程（退出码 `-1`）。
- stdout/stderr 被重定向时输出编码为 UTF-16LE。
- 内部统一使用 `\\?\` / `\\?\UNC\` 前缀，无需长路径清单文件。

## 编译

需要 Visual Studio 2022（Community）及 x64 C++ 生成工具。脚本默认从 `C:\Program Files\Microsoft Visual Studio\2022\Community` 调用 `vcvars64.bat`，如 VS 安装在其他位置请修改脚本中的路径。

```bat
build_debug.bat     :: 输出 temp\build\debug\copyc.exe（含 PDB）
build_release.bat   :: 输出 temp\build\release\copyc.exe
```

编译/链接参数：`/W4 /GS- /NODEFAULTLIB /ENTRY:wWinMainCRTStartup /SUBSYSTEM:CONSOLE /STACK:33554432 kernel32.lib shell32.lib`（Debug 额外 `/Od /Zi /DEBUG`；Release 额外 `/O2 /OPT:REF /OPT:ICF`）。

## 用法

```
copyc <src dir> <dst dir>
```

- 参数必须恰好为 2 个，否则向 stderr 打印用法并以退出码 1 退出。
- 命令行传入的 `<src dir>` 和 `<dst dir>` 都必须已存在；`<dst dir>` 下的子目录按需创建，目标根目录本身不创建。
- 设备命名空间路径（`\\.\...`、`\\?\GLOBALROOT\...`、`\\?\PIPE\...` 等）会被明确拒绝并报错；正常的 `\\?\C:\...`、`\\?\UNC\...`、`\\?\Volume{GUID}\...` 路径仍支持。
- 退出码：`0` 成功；`1` 参数错误或运行中任何错误；`-1`（`0xFFFFFFFF`）用户中断或系统关闭通知。
- 任一侧是链接（符号链接、Junction、硬链接）或其他重解析点时跳过并计数，不算错误。
- 安全边界说明：文件级链接检测与使用已复用同一句柄，但目录遍历/创建仍基于完整路径；运行期间父目录被并发替换为 junction/符号链接时未做完全防护。本工具面向本地目录同步，不建议作为不可信环境下的安全边界使用。

输出示例（非控制台，文件内容为 UTF-16LE）：

```
L:\data\src\* => L:\data\dst\*
++a.txt*
    1.50 KiB ( 100 % ) -> 1.50 KiB ( 100 % )
  b.bin*
    1.50 MiB ( 100 % ) -> 0 B ( 0 % )
L:\data\src\sub\* => L:\data\dst\sub\*
  c.txt*
    3 B ( 100 % ) -> 1 B ( 33.33 % )
<<skip>> 0 file(s), 0 folder(s)
<<stat>> read -> write: 1.50 MiB ( 100 % ) -> 1.50 KiB ( 0.09 % )
<<stat>> cpu: 0:00:00.015, elapsed: 0:00:00.005
```

容量单位：`B`、`KiB`、`MiB`、`GiB`、`TiB`。显示路径会去掉内部 `\\?\` 前缀，并在末尾加 `*` 作为结束标记。

## 测试

`temp/` 用于测试数据与构建产物，已被 git 忽略。[copyc.c](copyc.c) 中的 `BLOCK_SIZE` 默认 `65536`，测试时可临时改为 `16` 以便用小文件覆盖多块场景（必须是 8 的倍数，提交前需恢复为 `65536`）。

## 许可证

[MIT](LICENSE) © 2026 bysdxt。使用本项目代码只需在副本或实质性部分中保留版权声明（作者名字）。
