#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

#define BLOCK_SIZE 65536

/* 可从源文件复制到目标文件的基本属性（只保留确定可设的位；压缩/加密/稀疏/重解析/临时/脱机等不在内） */
#define COPY_ATTR_MASK (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | \
                        FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED)

static WCHAR g_srcPath[32768];
static WCHAR g_dstPath[32768];
static WCHAR g_workPath[32768];
static WCHAR g_finalSrc[32768];
static WCHAR g_finalDst[32768];
static WCHAR g_msg[65600];

static UINT64 g_srcBuf[BLOCK_SIZE / 8];
static UINT64 g_dstBuf[BLOCK_SIZE / 8];

static UINT64 g_totalRead = 0;
static UINT64 g_totalWrite = 0;
static UINT64 g_totalSrc = 0;
static UINT64 g_skipFiles = 0;
static UINT64 g_skipFolders = 0;
static int g_lastMsgLen = 0;

static volatile LONG g_refresh = 0;
static volatile LONG g_stop = 0;
static volatile LONG64 g_readBytes = 0;

static LARGE_INTEGER g_qpcStart;
static LARGE_INTEGER g_qpcFreq;

static WCHAR g_origTitle[32768];
static BOOL g_titleSaved = FALSE;
static volatile LONG g_titleDisabled = 0;
static volatile LONG g_titleLock = 0;

static HANDLE g_hStdout = NULL;
static HANDLE g_hStderr = NULL;
static BOOL g_stdoutIsConsole = FALSE;
static BOOL g_stderrIsConsole = FALSE;

enum {
    LINK_NONE = 0,
    LINK_SYMLINK,
    LINK_JUNCTION,
    LINK_HARDLINK,
    LINK_REPARSE,     /* 其他重解析点（WOF 压缩、dedup、云占位等），一律跳过 */
    LINK_NOT_EXIST
};

/* 防止编译器在 /O2 下生成对 CRT memcpy/memset 的调用 */
#pragma function(memcpy)
#pragma function(memset)
#pragma optimize("", off)
void* __cdecl memcpy(void* dst, const void* src, size_t n) {
    BYTE* d = (BYTE*)dst;
    const BYTE* s = (const BYTE*)src;
    while (n--) *d++ = *s++;
    return dst;
}
void* __cdecl memset(void* dst, int c, size_t n) {
    BYTE* d = (BYTE*)dst;
    while (n--) *d++ = (BYTE)c;
    return dst;
}
#pragma optimize("", on)

/* ---------- 字符串与格式化 ---------- */

static WCHAR* AppendStr(WCHAR* p, const WCHAR* s) {
    while (*s) *p++ = *s++;
    return p;
}

static WCHAR* AppendChar(WCHAR* p, WCHAR c) {
    *p++ = c;
    return p;
}

static WCHAR* AppendUInt(WCHAR* p, UINT64 v) {
    WCHAR tmp[24];
    int n = 0;
    if (v == 0) {
        *p++ = L'0';
        return p;
    }
    while (v) {
        tmp[n++] = (WCHAR)(L'0' + (int)(v % 10));
        v /= 10;
    }
    while (n > 0) *p++ = tmp[--n];
    return p;
}

/* 补零到 2 位 */
static WCHAR* AppendUInt2(WCHAR* p, UINT64 v) {
    if (v < 10) *p++ = L'0';
    return AppendUInt(p, v);
}

/* 补零到 3 位 */
static WCHAR* AppendUInt3(WCHAR* p, UINT64 v) {
    if (v < 100) *p++ = L'0';
    if (v < 10) *p++ = L'0';
    return AppendUInt(p, v);
}

/* 8 位大写十六进制（不带 0x 前缀） */
static WCHAR* AppendHex8(WCHAR* p, DWORD v) {
    static const WCHAR hex[] = L"0123456789ABCDEF";
    for (int i = 7; i >= 0; i--) {
        *p++ = hex[(v >> (i * 4)) & 0xF];
    }
    return p;
}

static WCHAR* AppendSize(WCHAR* p, UINT64 bytes) {
    UINT64 unit;
    const WCHAR* name;
    if (bytes < 1024ULL) {
        unit = 1;
        name = L"B";
    } else if (bytes >= 1099511627776ULL) {
        unit = 1099511627776ULL;
        name = L"TiB";
    } else if (bytes >= 1073741824ULL) {
        unit = 1073741824ULL;
        name = L"GiB";
    } else if (bytes >= 1048576ULL) {
        unit = 1048576ULL;
        name = L"MiB";
    } else {
        unit = 1024ULL;
        name = L"KiB";
    }
    UINT64 intPart = bytes / unit;
    UINT64 rem = bytes % unit;
    p = AppendUInt(p, intPart);
    if (rem != 0) {
        UINT64 frac = rem * 100ULL / unit;
        p = AppendChar(p, L'.');
        p = AppendUInt2(p, frac);
    }
    p = AppendChar(p, L' ');
    p = AppendStr(p, name);
    return p;
}

static WCHAR* AppendPercentage(WCHAR* p, UINT64 part, UINT64 total);
static WCHAR* AppendDisplayPath(WCHAR* p, const WCHAR* path);

static WCHAR* AppendMsg(WCHAR* p, UINT64 readSize, UINT64 writeSize, UINT64 srcSize) {
    if (srcSize == 0) return AppendStr(p, L"0 B -> 0 B");
    p = AppendSize(p, readSize);
    p = AppendStr(p, L" ( ");
    p = AppendPercentage(p, readSize, srcSize);
    p = AppendStr(p, L" % ) -> ");
    p = AppendSize(p, writeSize);
    p = AppendStr(p, L" ( ");
    p = AppendPercentage(p, writeSize, srcSize);
    p = AppendStr(p, L" % )");
    return p;
}

static WCHAR* AppendTime(WCHAR* p, UINT64 ms) {
    UINT64 mmm = ms % 1000ULL;
    ms /= 1000ULL;
    UINT64 ss = ms % 60ULL;
    ms /= 60ULL;
    UINT64 mm = ms % 60ULL;
    ms /= 60ULL;
    UINT64 hh = ms;
    p = AppendUInt(p, hh);
    p = AppendChar(p, L':');
    p = AppendUInt2(p, mm);
    p = AppendChar(p, L':');
    p = AppendUInt2(p, ss);
    p = AppendChar(p, L'.');
    p = AppendUInt3(p, mmm);
    return p;
}

static BOOL StrEq(const WCHAR* a, const WCHAR* b) {
    while (*a && *b) {
        if (*a != *b) return FALSE;
        a++;
        b++;
    }
    return *a == *b;
}

/* ---------- 输出 ---------- */

static void InitStdHandles(void) {
    DWORD mode;
    g_hStdout = GetStdHandle(STD_OUTPUT_HANDLE);
    g_hStderr = GetStdHandle(STD_ERROR_HANDLE);
    g_stdoutIsConsole = (g_hStdout != NULL && g_hStdout != INVALID_HANDLE_VALUE &&
                         GetConsoleMode(g_hStdout, &mode) != 0);
    g_stderrIsConsole = (g_hStderr != NULL && g_hStderr != INVALID_HANDLE_VALUE &&
                         GetConsoleMode(g_hStderr, &mode) != 0);
}

static void WriteOut(HANDLE h, const WCHAR* str, int len) {
    DWORD written;
    BOOL isConsole = (h == g_hStdout) ? g_stdoutIsConsole : g_stderrIsConsole;
    if (isConsole) {
        /* 分块写，避免超长目录行触发旧系统 WriteConsoleW 单次长度限制 */
        const WCHAR* p = str;
        int remain = len;
        while (remain > 0) {
            DWORD chunk = remain > 16384 ? 16384 : (DWORD)remain;
            written = 0;
            if (!WriteConsoleW(h, p, chunk, &written, NULL) || written == 0) break;
            p += written;
            remain -= (int)written;
        }
    } else {
        const WCHAR* p = str;
        int remain = len;
        while (remain > 0) {
            written = 0;
            if (!WriteFile(h, p, (DWORD)remain * sizeof(WCHAR), &written, NULL) || written == 0) break;
            DWORD chars = written / sizeof(WCHAR);
            if (chars == 0) break;
            p += chars;
            remain -= (int)chars;
        }
    }
}

static void WriteStdout(const WCHAR* str, int len) {
    WriteOut(g_hStdout, str, len);
}

static void WriteStderr(const WCHAR* str, int len) {
    WriteOut(g_hStderr, str, len);
}

static void PrintUsage(void) {
    static const WCHAR usage[] =
        L"Usage: copyc <src dir> <dst dir>\r\n"
        L"Note: output is UTF-16LE when stdout/stderr is not a console\r\n"
        L"Note: links/reparse points inside the dirs are skipped; root links are followed\r\n";
    WriteStderr(usage, lstrlenW(usage));
}

static void LockTitle(void) {
    while (InterlockedCompareExchange(&g_titleLock, 1, 0) != 0) {
        Sleep(0);
    }
}

static void UnlockTitle(void) {
    InterlockedExchange(&g_titleLock, 0);
}

static void SaveConsoleTitle(void) {
    LockTitle();
    SetLastError(ERROR_SUCCESS);
    DWORD n = GetConsoleTitleW(g_origTitle, 32768);
    if (n > 0) {
        g_origTitle[32767] = 0; /* 截断时确保终止 */
        g_titleSaved = TRUE;
    } else if (GetLastError() == ERROR_SUCCESS) {
        g_origTitle[0] = 0; /* 原标题为空串，也保存以便还原为空串 */
        g_titleSaved = TRUE;
    }
    UnlockTitle();
}

static void RestoreConsoleTitle(void) {
    LockTitle();
    if (g_titleSaved) {
        InterlockedExchange(&g_titleDisabled, TRUE);
        SetConsoleTitleW(g_origTitle);
        g_titleSaved = FALSE;
    }
    UnlockTitle();
}

static void InternalError(const WCHAR* desc) {
    WCHAR* p = g_msg;
    p = AppendStr(p, L"Error: ");
    p = AppendStr(p, desc);
    p = AppendStr(p, L"\r\n");
    WriteStderr(g_msg, (int)(p - g_msg));
    RestoreConsoleTitle();
    ExitProcess(1);
}

static void Fail(const WCHAR* desc, DWORD code) {
    WCHAR* p = g_msg;
    p = AppendStr(p, L"Error: ");
    p = AppendStr(p, desc);
    p = AppendStr(p, L" failed, code ");
    p = AppendUInt(p, code);
    p = AppendStr(p, L" (0x");
    p = AppendHex8(p, code);
    p = AppendStr(p, L")");
    WCHAR sysBuf[512];
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, code, 0, sysBuf, 512, NULL);
    if (n > 0) {
        while (n > 0 && (sysBuf[n - 1] == L'\r' || sysBuf[n - 1] == L'\n')) n--;
        p = AppendStr(p, L": ");
        for (DWORD i = 0; i < n; i++) *p++ = sysBuf[i];
    }
    p = AppendStr(p, L"\r\n");
    WriteStderr(g_msg, (int)(p - g_msg));
    RestoreConsoleTitle();
    ExitProcess(1);
}

static void FailSourceSizeMismatch(UINT64 expected, UINT64 actual) {
    WCHAR* p = g_msg;
    p = AppendStr(p, L"Error: source file size mismatch: ");
    p = AppendDisplayPath(p, g_srcPath);
    p = AppendStr(p, L"* (expected ");
    p = AppendUInt(p, expected);
    p = AppendStr(p, L", actual ");
    p = AppendUInt(p, actual);
    p = AppendStr(p, L")\r\n");
    WriteStderr(g_msg, (int)(p - g_msg));
    RestoreConsoleTitle();
    ExitProcess(1);
}

static void FailDstSizeMismatch(UINT64 expected, UINT64 actual) {
    WCHAR* p = g_msg;
    p = AppendStr(p, L"Error: destination file size mismatch: ");
    p = AppendDisplayPath(p, g_dstPath);
    p = AppendStr(p, L"* (expected ");
    p = AppendUInt(p, expected);
    p = AppendStr(p, L", actual ");
    p = AppendUInt(p, actual);
    p = AppendStr(p, L")\r\n");
    WriteStderr(g_msg, (int)(p - g_msg));
    RestoreConsoleTitle();
    ExitProcess(1);
}

static WCHAR* AppendPercentage(WCHAR* p, UINT64 part, UINT64 total) {
    if (total == 0) InternalError(L"percentage with zero total");
    if (part > total) InternalError(L"percentage part greater than total");
    if (part == 0) return AppendChar(p, L'0');
    if (part == total) return AppendStr(p, L"100");
    UINT64 p100 = part * 10000ULL / total;
    p = AppendUInt(p, p100 / 100ULL);
    p = AppendChar(p, L'.');
    p = AppendUInt2(p, p100 % 100ULL);
    return p;
}

static void PrintMsgWithPadding(WCHAR* msg, int len) {
    WCHAR* p = msg + len;
    if (len < g_lastMsgLen) {
        int pad = g_lastMsgLen - len;
        for (int i = 0; i < pad; i++) *p++ = L' ';
    }
    *p++ = L'\r';
    WriteStdout(L"    ", 4);
    WriteStdout(msg, (int)(p - msg));
    if (len > g_lastMsgLen) g_lastMsgLen = len;
}

static BOOL CharEqNoCase(WCHAR a, WCHAR b) {
    if (a >= L'a' && a <= L'z') a = (WCHAR)(a - (L'a' - L'A'));
    if (b >= L'a' && b <= L'z') b = (WCHAR)(b - (L'a' - L'A'));
    return a == b;
}

/* 输出显示用路径：去掉内部 \\?\ 前缀（UNC 转为 \\server\share\...；非盘符卷保留原样） */
static WCHAR* AppendDisplayPath(WCHAR* p, const WCHAR* path) {
    if (path[0] == L'\\' && path[1] == L'\\' && path[2] == L'?' && path[3] == L'\\') {
        if (CharEqNoCase(path[4], L'U') && CharEqNoCase(path[5], L'N') &&
            CharEqNoCase(path[6], L'C') && path[7] == L'\\') {
            p = AppendStr(p, L"\\\\");
            return AppendStr(p, path + 8);
        }
        BOOL isDrive = ((path[4] >= L'A' && path[4] <= L'Z') || (path[4] >= L'a' && path[4] <= L'z')) &&
                       path[5] == L':';
        if (isDrive) return AppendStr(p, path + 4);
        return AppendStr(p, path);
    }
    return AppendStr(p, path);
}

/* ---------- 源/目标目录包含关系检查 ---------- */

/* 打开根目录并解析最终路径（跟随重解析点、展开 8.3/大小写/映射盘），
   保留 \\?\ / \\?\UNC\ 前缀并补末尾 '\'；不存在/非目录/失败直接报错退出 */
static void ResolveRootDir(const WCHAR* path, WCHAR* out, const WCHAR* desc) {
    HANDLE h = CreateFileW(path, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) Fail(desc, GetLastError());
    BY_HANDLE_FILE_INFORMATION fi;
    if (!GetFileInformationByHandle(h, &fi)) {
        DWORD err = GetLastError();
        CloseHandle(h);
        Fail(desc, err);
    }
    if (!(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(h);
        Fail(desc, ERROR_DIRECTORY);
    }
    DWORD n = GetFinalPathNameByHandleW(h, out, 32768, VOLUME_NAME_DOS | FILE_NAME_NORMALIZED);
    DWORD err = (n == 0) ? GetLastError() : 0;
    CloseHandle(h);
    if (n == 0) Fail(L"get final directory path", err);
    if (n >= 32768) Fail(L"get final directory path", ERROR_FILENAME_EXCED_RANGE);
    out[n] = 0;

    if (n == 0 || out[n - 1] != L'\\') {
        if (n + 1 > 32767) Fail(L"get final directory path", ERROR_FILENAME_EXCED_RANGE);
        out[n++] = L'\\';
        out[n] = 0;
    }
}

static void FailDirOverlap(void);

static void CopyWideString(WCHAR* dst, const WCHAR* src) {
    while ((*dst++ = *src++) != 0) { }
}

static void CheckDirectoriesOverlap(void) {
    ResolveRootDir(g_srcPath, g_finalSrc, L"open source directory");
    ResolveRootDir(g_dstPath, g_finalDst, L"open destination directory");
    int sl = lstrlenW(g_finalSrc);
    int dl = lstrlenW(g_finalDst);
    /* 两者都已带末尾 '\'，按前缀比较自动满足组件边界 */
    BOOL srcInDst = (dl <= sl) && CompareStringOrdinal(g_finalDst, dl, g_finalSrc, dl, TRUE) == CSTR_EQUAL;
    BOOL dstInSrc = (sl <= dl) && CompareStringOrdinal(g_finalSrc, sl, g_finalDst, sl, TRUE) == CSTR_EQUAL;
    if (srcInDst || dstInSrc) FailDirOverlap();
    /* 根目录是链接时跟随到解析后的真实目录（内部路径改用最终路径） */
    CopyWideString(g_srcPath, g_finalSrc);
    CopyWideString(g_dstPath, g_finalDst);
}

static void FailDirOverlap(void) {
    WCHAR* p = g_msg;
    p = AppendStr(p, L"Error: source and destination directories overlap: ");
    p = AppendDisplayPath(p, g_srcPath);
    p = AppendStr(p, L"* and ");
    p = AppendDisplayPath(p, g_dstPath);
    p = AppendStr(p, L"*\r\n");
    WriteStderr(g_msg, (int)(p - g_msg));
    RestoreConsoleTitle();
    ExitProcess(1);
}

/* ---------- 中断处理 ---------- */

static BOOL WINAPI CtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        RestoreConsoleTitle();
        TerminateProcess(GetCurrentProcess(), (UINT)-1);
        return TRUE;
    }
    return FALSE;
}

typedef struct {
    UINT64 bytes;
    UINT64 qpc;
} ReadSample;

static void UpdateConsoleTitleSpeed(UINT64 bytesPerSec) {
    LockTitle();
    if (!InterlockedCompareExchange(&g_titleDisabled, 0, 0)) {
        WCHAR buf[64];
        WCHAR* p = buf;
        p = AppendStr(p, L"read ");
        p = AppendSize(p, bytesPerSec);
        p = AppendStr(p, L"/s");
        *p = 0;
        SetConsoleTitleW(buf);
    }
    UnlockTitle();
}

static DWORD WINAPI RefreshThread(LPVOID param) {
    (void)param;
    ReadSample samples[10];
    int count = 0;
    int next = 0;

    /* 初始采样 */
    {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        samples[next].bytes = (UINT64)InterlockedCompareExchange64(&g_readBytes, 0, 0);
        samples[next].qpc = (UINT64)now.QuadPart;
        next = (next + 1) % 10;
        count = 1;
    }

    while (!InterlockedCompareExchange(&g_stop, 0, 0)) {
        Sleep(331);
        InterlockedExchange(&g_refresh, TRUE);

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        samples[next].bytes = (UINT64)InterlockedCompareExchange64(&g_readBytes, 0, 0);
        samples[next].qpc = (UINT64)now.QuadPart;
        next = (next + 1) % 10;
        if (count < 10) count++;

        int newestIdx = (next + 10 - 1) % 10;
        int oldestIdx = (next + 10 - count) % 10;
        UINT64 deltaBytes = samples[newestIdx].bytes - samples[oldestIdx].bytes;
        UINT64 deltaQpc = samples[newestIdx].qpc - samples[oldestIdx].qpc;
        if (deltaQpc > 0 && g_qpcFreq.QuadPart > 0) {
            UINT64 deltaMs = deltaQpc * 1000ULL / (UINT64)g_qpcFreq.QuadPart;
            UINT64 speed = 0;
            if (deltaMs > 0) speed = deltaBytes * 1000ULL / deltaMs;
            UpdateConsoleTitleSpeed(speed);
        }
    }
    return 0;
}

/* ---------- 路径处理 ---------- */

/* 设备命名空间路径（\\.\...、\\?\GLOBALROOT\...、\\?\PIPE\... 等）不是普通目录路径，拒绝 */
static BOOL IsDeviceNamespacePath(const WCHAR* p) {
    if (p[0] == L'\\' && p[1] == L'\\' && p[2] == L'.' && p[3] == L'\\') return TRUE;
    if (p[0] == L'\\' && p[1] == L'\\' && p[2] == L'?' && p[3] == L'\\') {
        const WCHAR* q = p + 4;
        /* UNC 路径 */
        if (CharEqNoCase(q[0], L'U') && CharEqNoCase(q[1], L'N') &&
            CharEqNoCase(q[2], L'C') && q[3] == L'\\') return FALSE;
        /* 盘符路径 */
        if (((q[0] >= L'A' && q[0] <= L'Z') || (q[0] >= L'a' && q[0] <= L'z')) && q[1] == L':') return FALSE;
        /* 卷 GUID 路径 \\?\Volume{GUID}\... */
        if (CharEqNoCase(q[0], L'V') && CharEqNoCase(q[1], L'o') && CharEqNoCase(q[2], L'l') &&
            CharEqNoCase(q[3], L'u') && CharEqNoCase(q[4], L'm') && CharEqNoCase(q[5], L'e') &&
            q[6] == L'{') return FALSE;
        return TRUE;
    }
    return FALSE;
}

static void FailUnsupportedPath(const WCHAR* path) {
    WCHAR* p = g_msg;
    p = AppendStr(p, L"Error: unsupported path (device namespace is not allowed): ");
    p = AppendDisplayPath(p, path);
    p = AppendStr(p, L"*\r\n");
    WriteStderr(g_msg, (int)(p - g_msg));
    RestoreConsoleTitle();
    ExitProcess(1);
}

static void BuildAbsPath(const WCHAR* in, WCHAR* out) {
    if (IsDeviceNamespacePath(in)) FailUnsupportedPath(in);
    DWORD n = GetFullPathNameW(in, 32768, g_workPath, NULL);
    if (n == 0) Fail(L"GetFullPathName", GetLastError());
    if (n >= 32768) Fail(L"GetFullPathName", ERROR_FILENAME_EXCED_RANGE);
    if (IsDeviceNamespacePath(g_workPath)) FailUnsupportedPath(g_workPath);

    BOOL alreadyPrefixed = (n >= 4 && g_workPath[0] == L'\\' && g_workPath[1] == L'\\' &&
                            g_workPath[2] == L'?' && g_workPath[3] == L'\\');
    BOOL isUnc = (!alreadyPrefixed && n >= 2 && g_workPath[0] == L'\\' && g_workPath[1] == L'\\');
    size_t srcStart = alreadyPrefixed ? 0 : (isUnc ? 2 : 0);
    size_t prefixLen = alreadyPrefixed ? 0 : (isUnc ? 8 : 4);
    size_t copyLen = (size_t)n - srcStart;
    size_t len = prefixLen + copyLen;
    if (len > 32767) Fail(L"GetFullPathName", ERROR_FILENAME_EXCED_RANGE);

    WCHAR* p = out;
    if (!alreadyPrefixed) {
        if (isUnc) p = AppendStr(p, L"\\\\?\\UNC\\");
        else p = AppendStr(p, L"\\\\?\\");
    }
    for (DWORD i = (DWORD)srcStart; i < n; i++) *p++ = g_workPath[i];
    if (len == 0 || out[len - 1] != L'\\') {
        if (len + 1 > 32767) Fail(L"GetFullPathName", ERROR_FILENAME_EXCED_RANGE);
        out[len++] = L'\\';
    }
    out[len] = 0;
}

/* 在 path 的 len 处追加 name，可选追加末尾反斜杠；返回新长度 */
static size_t AppendNameChecked(WCHAR* path, size_t len, const WCHAR* name, int addSlash, const WCHAR* desc) {
    int n = lstrlenW(name);
    size_t newLen = len + (size_t)n + (addSlash ? 1 : 0);
    if (newLen > 32767) Fail(desc, ERROR_FILENAME_EXCED_RANGE);
    for (int i = 0; i < n; i++) path[len + i] = name[i];
    if (addSlash) path[len + n] = L'\\';
    path[newLen] = 0;
    return newLen;
}

static const WCHAR* BaseName(const WCHAR* path, size_t len) {
    size_t i = len;
    while (i > 0) {
        i--;
        if (path[i] == L'\\') return path + i + 1;
    }
    return path;
}

static void RestorePaths(size_t srcLen, size_t dstLen) {
    g_srcPath[srcLen] = 0;
    g_dstPath[dstLen] = 0;
}

/* ---------- 链接/重解析点检测 ---------- */

/* 在已打开的句柄上判断类型（不关闭句柄） */
static int CheckHandleType(HANDLE h, BOOL isDir) {
    FILE_ATTRIBUTE_TAG_INFO tag;
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag))) {
        Fail(L"get file attribute tag", GetLastError());
    }
    if (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        if (tag.ReparseTag == IO_REPARSE_TAG_SYMLINK) return LINK_SYMLINK;
        if (tag.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT) return LINK_JUNCTION;
        return LINK_REPARSE;
    }
    if (!isDir) {
        BY_HANDLE_FILE_INFORMATION fi;
        if (!GetFileInformationByHandle(h, &fi)) {
            Fail(L"get file information", GetLastError());
        }
        if (fi.nNumberOfLinks > 1) return LINK_HARDLINK;
    }
    return LINK_NONE;
}

static int IsLink(const WCHAR* path, BOOL isDir) {
    DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT | (isDir ? FILE_FLAG_BACKUP_SEMANTICS : 0);
    HANDLE h = CreateFileW(path, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, flags, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND || err == ERROR_INVALID_NAME) {
            return LINK_NOT_EXIST;
        }
        Fail(isDir ? L"open directory for link check" : L"open file for link check", err);
    }
    int result = CheckHandleType(h, isDir);
    CloseHandle(h);
    return result;
}

/* ---------- 目录创建 ---------- */

static BOOL IsDriveRoot(const WCHAR* p, int len) {
    if (len != 7) return FALSE;
    if (p[0] != L'\\' || p[1] != L'\\' || p[2] != L'?' || p[3] != L'\\') return FALSE;
    if (p[5] != L':' || p[6] != L'\\') return FALSE;
    WCHAR c = p[4];
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

static void EnsureDirectory(const WCHAR* pathWithSlash) {
    int len = lstrlenW(pathWithSlash);
    if (len >= 32768) Fail(L"create directory", ERROR_FILENAME_EXCED_RANGE);
    for (int i = 0; i < len; i++) g_workPath[i] = pathWithSlash[i];
    g_workPath[len] = 0;
    if (len > 1 && g_workPath[len - 1] == L'\\' && !IsDriveRoot(g_workPath, len)) {
        len--;
        g_workPath[len] = 0;
    }
    if (CreateDirectoryW(g_workPath, NULL)) return;
    DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
        DWORD attr = GetFileAttributesW(g_workPath);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) return;
        Fail(L"create directory", ERROR_FILE_EXISTS);
    }
    Fail(L"create directory", err);
}

/* ---------- 文件处理 ---------- */

static const WCHAR* SkipReason(int type) {
    return type == LINK_REPARSE ? L"is reparse point" : L"is link";
}

static void PrintSkipFile(const WCHAR* side, int type) {
    WCHAR* p = g_msg;
    p = AppendStr(p, L"<<skip>> ");
    p = AppendStr(p, side);
    p = AppendStr(p, L" file ");
    p = AppendStr(p, SkipReason(type));
    p = AppendStr(p, L": ");
    p = AppendDisplayPath(p, StrEq(side, L"src") ? g_srcPath : g_dstPath);
    p = AppendStr(p, L"*\r\n");
    WriteStdout(g_msg, (int)(p - g_msg));
}

static void PrintSkipFolder(const WCHAR* side, int type) {
    WCHAR* p = g_msg;
    p = AppendStr(p, L"<<skip>> ");
    p = AppendStr(p, side);
    p = AppendStr(p, L" folder ");
    p = AppendStr(p, SkipReason(type));
    p = AppendStr(p, L": ");
    p = AppendDisplayPath(p, StrEq(side, L"src") ? g_srcPath : g_dstPath);
    p = AppendStr(p, L"*\r\n");
    WriteStdout(g_msg, (int)(p - g_msg));
}

static LARGE_INTEGER MakeLargeInt(UINT64 v) {
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)v;
    return li;
}

static void ProcessFile(size_t srcLen, size_t dstLen) {
    (void)dstLen;
    const WCHAR* name = BaseName(g_srcPath, srcLen);
    /* 目标文件原本不存在（将新建）时前缀用 '+'，否则用空格 */
    BOOL dstExists = TRUE;
    DWORD dstAttr = GetFileAttributesW(g_dstPath);
    if (dstAttr == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) dstExists = FALSE;
    }
    WriteStdout(dstExists ? L"  " : L"++", 2);
    WriteStdout(name, lstrlenW(name));
    WriteStdout(L"*\r\n", 3);

    /* 打开源文件，并在同一句柄上完成链接/重解析点/硬链接检测（避免 TOCTOU） */
    HANDLE hSrc = CreateFileW(g_srcPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (hSrc == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND || err == ERROR_INVALID_NAME) {
            Fail(L"open source file", ERROR_FILE_NOT_FOUND);
        }
        Fail(L"open source file", err);
    }
    int srcType = CheckHandleType(hSrc, FALSE);
    if (srcType != LINK_NONE) {
        CloseHandle(hSrc);
        PrintSkipFile(L"src", srcType);
        g_skipFiles++;
        return;
    }

    /* 打开/创建目标文件并在同一句柄上复检类型；只读目标先清只读位再重试 */
    HANDLE hDst = INVALID_HANDLE_VALUE;
    DWORD lastErr = 0;
    for (int tries = 0; tries < 3 && hDst == INVALID_HANDLE_VALUE; tries++) {
        hDst = CreateFileW(g_dstPath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                           NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (hDst != INVALID_HANDLE_VALUE) break;
        lastErr = GetLastError();
        if (lastErr == ERROR_FILE_NOT_FOUND) {
            hDst = CreateFileW(g_dstPath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                               NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            if (hDst != INVALID_HANDLE_VALUE) break;
            lastErr = GetLastError();
            if (lastErr == ERROR_FILE_EXISTS) continue; /* 并发创建，重试打开 */
            CloseHandle(hSrc);
            Fail(L"create destination file", lastErr);
        }
        if (lastErr == ERROR_ACCESS_DENIED && tries == 0) {
            HANDLE hMeta = CreateFileW(g_dstPath, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
            if (hMeta != INVALID_HANDLE_VALUE) {
                int dstType = CheckHandleType(hMeta, FALSE);
                if (dstType != LINK_NONE) {
                    CloseHandle(hMeta);
                    CloseHandle(hSrc);
                    PrintSkipFile(L"dst", dstType);
                    g_skipFiles++;
                    return;
                }
                FILE_BASIC_INFO bi;
                if (!GetFileInformationByHandleEx(hMeta, FileBasicInfo, &bi, sizeof(bi))) {
                    DWORD e = GetLastError();
                    CloseHandle(hMeta);
                    CloseHandle(hSrc);
                    Fail(L"get destination file attributes", e);
                }
                if (bi.FileAttributes & FILE_ATTRIBUTE_READONLY) {
                    bi.FileAttributes &= ~FILE_ATTRIBUTE_READONLY;
                    if (bi.FileAttributes == 0) bi.FileAttributes = FILE_ATTRIBUTE_NORMAL;
                    if (!SetFileInformationByHandle(hMeta, FileBasicInfo, &bi, sizeof(bi))) {
                        DWORD e = GetLastError();
                        CloseHandle(hMeta);
                        CloseHandle(hSrc);
                        Fail(L"clear destination read-only attribute", e);
                    }
                    CloseHandle(hMeta);
                    continue;
                }
                CloseHandle(hMeta);
            }
            CloseHandle(hSrc);
            Fail(L"open destination file", lastErr);
        }
        CloseHandle(hSrc);
        Fail(L"open destination file", lastErr);
    }
    if (hDst == INVALID_HANDLE_VALUE) {
        CloseHandle(hSrc);
        Fail(L"open destination file", lastErr ? lastErr : ERROR_ACCESS_DENIED);
    }
    int dstType = CheckHandleType(hDst, FALSE);
    if (dstType != LINK_NONE) {
        CloseHandle(hDst);
        CloseHandle(hSrc);
        PrintSkipFile(L"dst", dstType);
        g_skipFiles++;
        return;
    }

    LARGE_INTEGER li;
    if (!GetFileSizeEx(hSrc, &li)) Fail(L"get source file size", GetLastError());
    UINT64 srcSize = (UINT64)li.QuadPart;

    UINT64 offset = 0;
    UINT64 readSize = 0;
    UINT64 writeSize = 0;
    BYTE* srcBytes = (BYTE*)g_srcBuf;
    BYTE* dstBytes = (BYTE*)g_dstBuf;

    while (offset < srcSize) {
        UINT64 remain = srcSize - offset;
        DWORD expect = remain >= (UINT64)BLOCK_SIZE ? (DWORD)BLOCK_SIZE : (DWORD)remain;
        DWORD srcRead = 0;
        if (!ReadFile(hSrc, srcBytes, BLOCK_SIZE, &srcRead, NULL)) Fail(L"read source file", GetLastError());
        InterlockedExchangeAdd64(&g_readBytes, (LONG64)srcRead);
        if (srcRead != expect) {
            LARGE_INTEGER cur;
            if (!GetFileSizeEx(hSrc, &cur)) Fail(L"get source file size", GetLastError());
            FailSourceSizeMismatch(srcSize, (UINT64)cur.QuadPart);
        }
        if (!SetFilePointerEx(hDst, MakeLargeInt(offset), NULL, FILE_BEGIN)) Fail(L"seek destination file", GetLastError());
        DWORD dstRead = 0;
        if (!ReadFile(hDst, dstBytes, srcRead, &dstRead, NULL)) Fail(L"read destination file", GetLastError());
        InterlockedExchangeAdd64(&g_readBytes, (LONG64)dstRead);

        int firstDiff = -1;
        int lastDiff = -1;
        DWORD cmpLen = dstRead;
        if (srcRead == BLOCK_SIZE) {
            DWORD nChunks = cmpLen / 8;
            DWORD ci = 0;
            while (ci < nChunks && g_srcBuf[ci] == g_dstBuf[ci]) ci++;
            if (ci < nChunks) {
                DWORD base = ci * 8;
                for (DWORD k = 0; k < 8; k++) {
                    if (srcBytes[base + k] != dstBytes[base + k]) {
                        firstDiff = (int)(base + k);
                        break;
                    }
                }
            } else {
                for (DWORD k = nChunks * 8; k < cmpLen; k++) {
                    if (srcBytes[k] != dstBytes[k]) {
                        firstDiff = (int)k;
                        break;
                    }
                }
            }
            if (dstRead < srcRead) {
                lastDiff = (int)srcRead - 1;
            } else {
                for (int k = (int)cmpLen - 1; k >= (int)(nChunks * 8); k--) {
                    if (srcBytes[k] != dstBytes[k]) {
                        lastDiff = k;
                        break;
                    }
                }
                if (lastDiff < 0) {
                    int j = (int)nChunks - 1;
                    while (j >= 0 && g_srcBuf[j] == g_dstBuf[j]) j--;
                    if (j >= 0) {
                        DWORD base = (DWORD)j * 8;
                        for (int k = 7; k >= 0; k--) {
                            if (srcBytes[base + k] != dstBytes[base + k]) {
                                lastDiff = (int)(base + k);
                                break;
                            }
                        }
                    }
                }
            }
            if (firstDiff < 0 && dstRead < srcRead) firstDiff = (int)dstRead;
        } else {
            for (DWORD i = 0; i < srcRead; i++) {
                BOOL different = (i >= dstRead) || (srcBytes[i] != dstBytes[i]);
                if (different) {
                    if (firstDiff < 0) firstDiff = (int)i;
                    lastDiff = (int)i;
                }
            }
        }

        if (firstDiff >= 0) {
            DWORD writeLen = (DWORD)(lastDiff - firstDiff + 1);
            if (!SetFilePointerEx(hDst, MakeLargeInt(offset + (UINT64)firstDiff), NULL, FILE_BEGIN)) {
                Fail(L"seek destination file", GetLastError());
            }
            DWORD written = 0;
            if (!WriteFile(hDst, srcBytes + firstDiff, writeLen, &written, NULL)) {
                Fail(L"write destination file", GetLastError());
            }
            if (written != writeLen) Fail(L"write destination file", ERROR_WRITE_FAULT);
            writeSize += written;
        }

        readSize += srcRead;
        offset += srcRead;

        if (InterlockedExchange(&g_refresh, FALSE)) {
            WCHAR* mp = g_msg;
            mp = AppendMsg(mp, readSize, writeSize, srcSize);
            PrintMsgWithPadding(g_msg, (int)(mp - g_msg));
        }
    }

    /* 读取阶段结束后再次校验源文件长度 */
    {
        LARGE_INTEGER cur;
        if (!GetFileSizeEx(hSrc, &cur)) Fail(L"get source file size", GetLastError());
        if ((UINT64)cur.QuadPart != srcSize) FailSourceSizeMismatch(srcSize, (UINT64)cur.QuadPart);
    }

    /* 目标文件截断/校验 */
    {
        LARGE_INTEGER dli;
        if (!GetFileSizeEx(hDst, &dli)) Fail(L"get destination file size", GetLastError());
        UINT64 dstSize = (UINT64)dli.QuadPart;
        if (dstSize > srcSize) {
            if (!SetFilePointerEx(hDst, MakeLargeInt(srcSize), NULL, FILE_BEGIN)) {
                Fail(L"seek destination file", GetLastError());
            }
            if (!SetEndOfFile(hDst)) Fail(L"truncate destination file", GetLastError());
        } else if (dstSize < srcSize) {
            FailDstSizeMismatch(srcSize, dstSize);
        }
    }

    /* 在句柄上复制源文件基本属性（不复制时间戳/ACL/ADS，保留目标时间戳） */
    {
        FILE_BASIC_INFO srcInfo, dstInfo;
        if (!GetFileInformationByHandleEx(hSrc, FileBasicInfo, &srcInfo, sizeof(srcInfo))) {
            Fail(L"get source file attributes", GetLastError());
        }
        if (!GetFileInformationByHandleEx(hDst, FileBasicInfo, &dstInfo, sizeof(dstInfo))) {
            Fail(L"get destination file attributes", GetLastError());
        }
        /* 只改掩码内的位，保留目标掩码外的属性（压缩/稀疏/加密等） */
        DWORD desired = (dstInfo.FileAttributes & ~COPY_ATTR_MASK) |
                        (srcInfo.FileAttributes & COPY_ATTR_MASK);
        if (desired & ~FILE_ATTRIBUTE_NORMAL) desired &= ~FILE_ATTRIBUTE_NORMAL;
        if (desired == 0) desired = FILE_ATTRIBUTE_NORMAL;
        if (dstInfo.FileAttributes != desired) {
            dstInfo.FileAttributes = desired;
            if (!SetFileInformationByHandle(hDst, FileBasicInfo, &dstInfo, sizeof(dstInfo))) {
                Fail(L"set destination file attributes", GetLastError());
            }
        }
    }
    CloseHandle(hDst);
    CloseHandle(hSrc);

    /* 文件完成输出：若比上次刷新短，先补空格再换行，避免残留字符 */
    {
        WCHAR* mp = g_msg;
        mp = AppendMsg(mp, readSize, writeSize, srcSize);
        int len = (int)(mp - g_msg);
        if (len < g_lastMsgLen) {
            int pad = g_lastMsgLen - len;
            for (int i = 0; i < pad; i++) *mp++ = L' ';
        }
        WriteStdout(L"    ", 4);
        WriteStdout(g_msg, (int)(mp - g_msg));
        WriteStdout(L"\r\n", 2);
        g_lastMsgLen = 0;
        InterlockedExchange(&g_refresh, FALSE);
    }

    g_totalRead += readSize;
    g_totalWrite += writeSize;
    g_totalSrc += srcSize;
}

/* ---------- 目录处理 ---------- */

static void BuildSearchPath(size_t srcLen) {
    if (srcLen + 1 > 32767) Fail(L"build search path", ERROR_FILENAME_EXCED_RANGE);
    for (size_t i = 0; i < srcLen; i++) g_workPath[i] = g_srcPath[i];
    g_workPath[srcLen] = L'*';
    g_workPath[srcLen + 1] = 0;
}

static void ProcessDirectory(size_t srcLen, size_t dstLen, BOOL isRoot) {
    static WIN32_FIND_DATAW fd;
    /* 先打印目录行 */
    {
        WCHAR* p = g_msg;
        p = AppendDisplayPath(p, g_srcPath);
        p = AppendStr(p, L"* => ");
        p = AppendDisplayPath(p, g_dstPath);
        p = AppendStr(p, L"*\r\n");
        WriteStdout(g_msg, (int)(p - g_msg));
    }

    /* 链接检测 */
    int srcLink = IsLink(g_srcPath, TRUE);
    if (srcLink == LINK_NOT_EXIST) Fail(L"open source directory", ERROR_FILE_NOT_FOUND);
    if (srcLink != LINK_NONE) {
        PrintSkipFolder(L"src", srcLink);
        g_skipFolders++;
        return;
    }
    int dstLink = IsLink(g_dstPath, TRUE);
    if (dstLink != LINK_NONE && dstLink != LINK_NOT_EXIST) {
        PrintSkipFolder(L"dst", dstLink);
        g_skipFolders++;
        return;
    }

    /* 根目录对：目标根目录必须已存在；子目录：按需创建 */
    if (isRoot) {
        if (dstLink == LINK_NOT_EXIST) Fail(L"open destination directory", ERROR_FILE_NOT_FOUND);
        DWORD attr = GetFileAttributesW(g_dstPath);
        if (attr == INVALID_FILE_ATTRIBUTES) Fail(L"open destination directory", GetLastError());
        if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) Fail(L"open destination directory", ERROR_DIRECTORY);
    } else {
        EnsureDirectory(g_dstPath);
    }

    /* 第一遍：文件 */
    BuildSearchPath(srcLen);
    HANDLE h = FindFirstFileW(g_workPath, &fd);
    if (h == INVALID_HANDLE_VALUE) Fail(L"find files", GetLastError());
    for (;;) {
        if (!StrEq(fd.cFileName, L".") && !StrEq(fd.cFileName, L"..") &&
            !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            size_t newSrc = AppendNameChecked(g_srcPath, srcLen, fd.cFileName, 0, L"append source file path");
            size_t newDst = AppendNameChecked(g_dstPath, dstLen, fd.cFileName, 0, L"append destination file path");
            ProcessFile(newSrc, newDst);
            RestorePaths(srcLen, dstLen);
        }
        if (!FindNextFileW(h, &fd)) {
            DWORD err = GetLastError();
            if (err == ERROR_NO_MORE_FILES) break;
            Fail(L"find next file", err);
        }
    }
    CloseHandle(h);

    /* 第二遍：子目录 */
    BuildSearchPath(srcLen);
    h = FindFirstFileW(g_workPath, &fd);
    if (h == INVALID_HANDLE_VALUE) Fail(L"find folders", GetLastError());
    for (;;) {
        if (!StrEq(fd.cFileName, L".") && !StrEq(fd.cFileName, L"..") &&
            (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            size_t newSrc = AppendNameChecked(g_srcPath, srcLen, fd.cFileName, 1, L"append source folder path");
            size_t newDst = AppendNameChecked(g_dstPath, dstLen, fd.cFileName, 1, L"append destination folder path");
            ProcessDirectory(newSrc, newDst, FALSE);
            RestorePaths(srcLen, dstLen);
        }
        if (!FindNextFileW(h, &fd)) {
            DWORD err = GetLastError();
            if (err == ERROR_NO_MORE_FILES) break;
            Fail(L"find next folder", err);
        }
    }
    CloseHandle(h);
}

/* ---------- 入口 ---------- */

void WINAPI wWinMainCRTStartup(void) {
    InitStdHandles();
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == NULL || argc != 3) {
        PrintUsage();
        ExitProcess(1);
    }

    BuildAbsPath(argv[1], g_srcPath);
    BuildAbsPath(argv[2], g_dstPath);
    LocalFree(argv);

    /* 根目录必须存在且是目录；相互包含或相同直接拒绝；根是链接时跟随到真实目录 */
    CheckDirectoriesOverlap();

    if (!SetConsoleCtrlHandler(CtrlHandler, TRUE)) Fail(L"set console control handler", GetLastError());

    if (!QueryPerformanceFrequency(&g_qpcFreq)) Fail(L"query performance frequency", GetLastError());
    QueryPerformanceCounter(&g_qpcStart);

    HANDLE hThread = NULL;
    if (g_stdoutIsConsole) {
        SaveConsoleTitle();
        hThread = CreateThread(NULL, 0, RefreshThread, NULL, 0, NULL);
        if (hThread == NULL) Fail(L"create progress thread", GetLastError());
    }

    ProcessDirectory((size_t)lstrlenW(g_srcPath), (size_t)lstrlenW(g_dstPath), TRUE);

    if (hThread != NULL) {
        InterlockedExchange(&g_stop, TRUE);
        WaitForSingleObject(hThread, INFINITE);
        CloseHandle(hThread);
    }

    /* 跳过统计 */
    {
        WCHAR* p = g_msg;
        p = AppendStr(p, L"<<skip>> ");
        p = AppendUInt(p, g_skipFiles);
        p = AppendStr(p, L" file(s), ");
        p = AppendUInt(p, g_skipFolders);
        p = AppendStr(p, L" folder(s)\r\n");
        WriteStdout(g_msg, (int)(p - g_msg));
    }

    /* 退出统计 */
    LARGE_INTEGER qpcEnd;
    QueryPerformanceCounter(&qpcEnd);
    UINT64 elapsedMs = (UINT64)(qpcEnd.QuadPart - g_qpcStart.QuadPart) * 1000ULL /
                       (UINT64)g_qpcFreq.QuadPart;

    FILETIME creation, exitTime, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernel, &user)) {
        Fail(L"get process times", GetLastError());
    }
    UINT64 k100 = ((UINT64)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
    UINT64 u100 = ((UINT64)user.dwHighDateTime << 32) | user.dwLowDateTime;
    UINT64 cpuMs = (k100 + u100) / 10000ULL;

    {
        WCHAR* p = g_msg;
        p = AppendStr(p, L"<<stat>> read -> write: ");
        p = AppendMsg(p, g_totalRead, g_totalWrite, g_totalSrc);
        p = AppendStr(p, L"\r\n");
        WriteStdout(g_msg, (int)(p - g_msg));
    }
    {
        WCHAR* p = g_msg;
        p = AppendStr(p, L"<<stat>> cpu: ");
        p = AppendTime(p, cpuMs);
        p = AppendStr(p, L", elapsed: ");
        p = AppendTime(p, elapsedMs);
        p = AppendStr(p, L"\r\n");
        WriteStdout(g_msg, (int)(p - g_msg));
    }

    RestoreConsoleTitle();
    ExitProcess(0);
}
