# copyc (Copy Compared)

English | [简体中文](README.zh-CN.md)

`copyc` is a Windows command-line tool that copies a source directory tree to a target directory. Unlike a plain copy, it compares source and target files in **64 KiB blocks** and writes **only the byte ranges that differ** (identical leading/trailing bytes inside a block are skipped), reducing SSD write wear.

- Language: C (single file, [copyc.c](copyc.c))
- Platform: Windows 10+, long path support (up to 32767 wide chars)
- Runtime: no C/C++ CRT (`/NODEFAULTLIB`), Win32 API only
- Full design specification (Chinese): [开发文档.md](开发文档.md)

## Features

- Block-wise comparison: full 64 KiB blocks use 8-byte (`UINT64`) comparison, only the last partial block is compared byte by byte.
- Writes only `[firstDiff, lastDiff]` within each differing block; truncates the target when it is longer than the source.
- Skips symbolic links, junctions, hard links and other reparse points (WOF compression, dedup, cloud placeholders, etc.) on either side and prints skip statistics. Root directories that are links are followed to their real target directory.
- Copies basic file attributes (read-only, hidden, system, archive, not-content-indexed) from source to target; an existing read-only target has its read-only bit cleared before writing. Timestamps, ACLs and alternate data streams are not copied.
- Rejects overlapping source and target directories (one contains the other, or they are equal). Detection uses normalized final paths (`GetFinalPathNameByHandleW`), so local paths, junctions/symlinks, 8.3 short names and case differences are handled; alias forms pointing to the same physical directory (mapped drive vs UNC, `subst` drives, server-name aliases/DFS names) are not detected as overlapping.
- Source file length is verified during reading; if it changes (shorter or longer than recorded at open), the tool reports an error and exits.
- Progress line refresh every 331 ms when stdout is a real console, with console title showing recent read throughput (e.g. `read 123.45 MiB/s`); original title is restored on exit or interruption.
- Summary statistics: total read/written bytes and percentages, CPU time and elapsed time.
- Ctrl+C / Ctrl+Break / console close / logoff / shutdown terminate the process immediately (exit code `-1`).
- When stdout/stderr is redirected, output is UTF-16LE.
- `\\?\` / `\\?\UNC\` prefixes are used internally, so no long-path manifest is required.

## Build

Requires Visual Studio 2022 (Community) with the x64 C++ build tools. The scripts call `vcvars64.bat` from the default installation path (`C:\Program Files\Microsoft Visual Studio\2022\Community`); adjust the path in the scripts if VS is installed elsewhere.

```bat
build_debug.bat     :: outputs temp\build\debug\copyc.exe (with PDB)
build_release.bat   :: outputs temp\build\release\copyc.exe
```

Compiler/linker flags: `/W4 /GS- /NODEFAULTLIB /ENTRY:wWinMainCRTStartup /SUBSYSTEM:CONSOLE /STACK:33554432 kernel32.lib shell32.lib` (Debug adds `/Od /Zi /DEBUG`; Release adds `/O2 /OPT:REF /OPT:ICF`).

## Usage

```
copyc <src dir> <dst dir>
```

- Exactly 2 arguments are required; otherwise the usage text is printed to stderr and the process exits with code 1.
- Both `<src dir>` and `<dst dir>` must already exist. Subdirectories under `<dst dir>` are created as needed; the target root directory itself is not created.
- Device namespace paths (`\\.\...`, `\\?\GLOBALROOT\...`, `\\?\PIPE\...`, etc.) are rejected with an error; normal `\\?\C:\...`, `\\?\UNC\...` and `\\?\Volume{GUID}\...` paths are supported.
- Exit codes: `0` success; `1` argument error or any runtime error; `-1` (`0xFFFFFFFF`) user interruption or system close notification.
- Links (symbolic links, junctions, hard links) and other reparse points on either side are skipped and counted, not treated as errors.
- Security note: file-level link checks and use share the same handle, but directory traversal/creation is path-based; concurrent replacement of a parent directory with a junction/symlink during a run is not fully guarded against. Intended for local directory sync, not as a security boundary against untrusted concurrent modification.

Example output (non-console, UTF-16LE on disk):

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

Size units are `B`, `KiB`, `MiB`, `GiB`, `TiB`. Displayed paths omit the internal `\\?\` prefix and end with `*` as a marker.

## Testing

`temp/` is used for test data and build outputs and is ignored by git. `BLOCK_SIZE` in [copyc.c](copyc.c) is defined as `65536`; it may be temporarily changed to `16` to exercise multi-block cases with small files (must be a multiple of 8, and must be restored to `65536` before committing).

## License

[MIT](LICENSE) © 2026 bysdxt. Using the code only requires keeping the copyright notice (author's name) in copies/substantial portions.
