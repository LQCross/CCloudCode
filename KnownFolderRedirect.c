/*
 * KnownFolderRedirect.c
 *
 * 复刻系统「文件夹属性 -> 位置 -> 移动 / 还原默认」的后台动作，不含界面。
 *
 * 对齐系统行为：
 *   1. 读取当前 Known Folder 路径（SHGetKnownFolderPath）
 *   2. 目标目录不存在则创建（含多级）
 *   3. /move  : 递归把旧目录全部内容迁到新目录（跨卷复制后删源），旧根目录保留为空
 *      /nomove: 只改登记位置，不搬文件（等同面板里只改路径后确定）
 *   4. 调 SHSetKnownFolderPath 写注册表（User Shell Folders / Shell Folders）
 *   5. SHChangeNotify 通知 Explorer 刷新
 *   6. /reset : 还原到用户目录下的默认标准文件夹
 *
 * 编译（MSVC）:
 *   cl /W4 /UTF-8 /O2 KnownFolderRedirect.c /Fe:KFR.exe shell32.lib ole32.lib shlwapi.lib userenv.lib uuid.lib
 * 编译（MinGW）:
 *   gcc -Wall -Wextra -municode -O2 KnownFolderRedirect.c -o KFR.exe -lshell32 -lole32 -lshlwapi -luserenv -luuid
 *
 * 用法:
 *   KFR.exe query  <folder>
 *   KFR.exe move   <folder> <新路径>
 *   KFR.exe link   <folder> <新路径>      (只改路径，不搬文件)
 *   KFR.exe reset  <folder>
 *
 * folder: pictures | documents | desktop | downloads | music | videos
 */

#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <userenv.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <wchar.h>

#if defined(_MSC_VER)
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "uuid.lib")
#endif

/* ---------- 控制台宽字符输出 ---------- */
/*
 * 不走 wprintf：MSVC CRT 宽字符转多字节受 locale/代码页影响，中文易丢成问号或乱码。
 * 控制台句柄直接 WriteConsoleW 写 UTF-16；重定向到文件/管道时转 UTF-8 写。
 */
static void WOut(const wchar_t *fmt, ...)
{
    wchar_t buf[4096];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, sizeof(buf) / sizeof(buf[0]), _TRUNCATE, fmt, ap);
    va_end(ap);

    size_t len = wcslen(buf);
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == NULL || h == INVALID_HANDLE_VALUE) return;

    DWORD mode;
    if (GetConsoleMode(h, &mode)) {
        WriteConsoleW(h, buf, (DWORD)len, NULL, NULL);
    } else {
        int n = WideCharToMultiByte(CP_UTF8, 0, buf, (int)len, NULL, 0, NULL, NULL);
        if (n <= 0) return;
        char *utf = (char *)malloc((size_t)n);
        if (!utf) return;
        WideCharToMultiByte(CP_UTF8, 0, buf, (int)len, utf, n, NULL, NULL);
        DWORD written = 0;
        WriteFile(h, utf, (DWORD)n, &written, NULL);
        free(utf);
    }
}

/* ---------- Known Folder 表 ---------- */
typedef struct {
    const wchar_t *name;
    const KNOWNFOLDERID *id;
    const wchar_t *defaultRel;   /* 默认相对用户目录的真实目录名 */
} FolderEntry;

static const FolderEntry kFolders[] = {
    { L"pictures",  &FOLDERID_Pictures,  L"Pictures"  },
    { L"documents", &FOLDERID_Documents, L"Documents" },
    { L"desktop",   &FOLDERID_Desktop,   L"Desktop"   },
    { L"downloads", &FOLDERID_Downloads, L"Downloads" },
    { L"music",     &FOLDERID_Music,    L"Music"     },
    { L"videos",    &FOLDERID_Videos,    L"Videos"    },
};
#define FOLDER_COUNT (sizeof(kFolders)/sizeof(kFolders[0]))

static const FolderEntry *LookupFolder(const wchar_t *name)
{
    for (size_t i = 0; i < FOLDER_COUNT; ++i) {
        if (_wcsicmp(kFolders[i].name, name) == 0) return &kFolders[i];
    }
    return NULL;
}

/* ---------- 工具 ---------- */

/* 取当前已知文件夹路径，调用者 CoTaskMemFree */
static HRESULT QueryCurrentPath(REFKNOWNFOLDERID id, wchar_t **out)
{
    return SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, NULL, out);
}

/* 多级创建目录 */
static BOOL EnsureDirectory(const wchar_t *path)
{
    DWORD rc = SHCreateDirectoryExW(NULL, path, NULL);
    return rc == ERROR_SUCCESS || rc == ERROR_ALREADY_EXISTS;
}

/* 拼接 a + "\" + b，输出到 buf */
static void JoinPath(wchar_t *buf, size_t bufChars,
                     const wchar_t *a, const wchar_t *b)
{
    _snwprintf_s(buf, bufChars, _TRUNCATE, L"%s\\%s", a, b);
}

/*
 * 递归搬目录树：src -> dst
 * - dst 不存在则创建
 * - 目录递归下移；文件 MoveFileExW（跨卷自动 copy-on-move）
 * - 不删除 src 根目录本身（与系统一致，旧根留空）
 * 返回 TRUE 全部成功。
 */
static BOOL MoveTree(const wchar_t *src, const wchar_t *dst)
{
    if (!EnsureDirectory(dst)) {
        WOut(L"  [错误] 无法创建目标目录: %s (err=%lu)\n", dst, GetLastError());
        return FALSE;
    }

    WIN32_FIND_DATAW fd;
    wchar_t pattern[MAX_PATH];
    JoinPath(pattern, MAX_PATH, src, L"*");

    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        WOut(L"  [错误] 枚举源目录失败: %s (err=%lu)\n", src, GetLastError());
        return FALSE;
    }

    BOOL ok = TRUE;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;

        wchar_t from[MAX_PATH], to[MAX_PATH];
        JoinPath(from, MAX_PATH, src, fd.cFileName);
        JoinPath(to,   MAX_PATH, dst, fd.cFileName);

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!MoveTree(from, to)) { ok = FALSE; break; }
        } else {
            DWORD flag = MOVEFILE_COPY_ALLOWED;          /* 允许跨卷 */
            /* 已存在目标先覆盖搬移 */
            if (!MoveFileExW(from, to, flag | MOVEFILE_REPLACE_EXISTING)) {
                WOut(L"  [错误] 移动文件失败: %s -> %s (err=%lu)\n",
                        from, to, GetLastError());
                ok = FALSE; break;
            }
        }
    } while (FindNextFileW(h, &fd));

    FindClose(h);
    return ok;
}

/* 取用户配置目录 C:\Users\<user> */
static BOOL GetProfileDir(wchar_t *buf, size_t bufChars)
{
    DWORD n = (DWORD)bufChars;
    return GetUserProfileDirectoryW(NULL, buf, &n);
}

/* ---------- 核心动作 ---------- */

/* 只改登记位置，不搬文件 */
static HRESULT LinkFolder(const FolderEntry *e, const wchar_t *newPath)
{
    if (!EnsureDirectory(newPath)) {
        WOut(L"[错误] 目标目录无法创建: %s\n", newPath);
        return E_FAIL;
    }
    HRESULT hr = SHSetKnownFolderPath(e->id, KF_FLAG_DONT_UNEXPAND, NULL, newPath);
    if (SUCCEEDED(hr)) {
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, newPath, NULL);
        WOut(L"[完成] 已登记路径(未搬文件): %s\n", newPath);
    } else {
        WOut(L"[错误] SHSetKnownFolderPath 失败: 0x%08X\n", (unsigned)hr);
    }
    return hr;
}

/* 搬文件 + 改登记位置（面板「移动」按钮等价动作） */
static HRESULT MoveFolder(const FolderEntry *e, const wchar_t *newPath)
{
    wchar_t *oldPath = NULL;
    HRESULT hr = QueryCurrentPath(e->id, &oldPath);
    if (FAILED(hr)) {
        WOut(L"[错误] 读取当前路径失败: 0x%08X\n", (unsigned)hr);
        return hr;
    }

    WOut(L"[当前] %s\n", oldPath);
    WOut(L"[目标] %s\n", newPath);

    if (_wcsicmp(oldPath, newPath) == 0) {
        WOut(L"[提示] 新旧路径相同，无需操作。\n");
        CoTaskMemFree(oldPath);
        return S_OK;
    }

    /* 防护：新路径不能是旧路径的子目录（避免嵌套循环搬移） */
    if (PathIsPrefixW(oldPath, newPath)) {
        WOut(L"[错误] 新路径不能位于原文件夹内部: %s\n", newPath);
        CoTaskMemFree(oldPath);
        return E_INVALIDARG;
    }

    /* 1. 先搬内容 */
    if (!MoveTree(oldPath, newPath)) {
        WOut(L"[中止] 文件迁移未完成，注册表未改动。\n");
        CoTaskMemFree(oldPath);
        return E_FAIL;
    }

    /* 2. 搬成功后才改登记位置 */
    hr = SHSetKnownFolderPath(e->id, KF_FLAG_DONT_UNEXPAND, NULL, newPath);
    if (FAILED(hr)) {
        WOut(L"[警告] 文件已迁移，但写注册表失败: 0x%08X\n", (unsigned)hr);
        CoTaskMemFree(oldPath);
        return hr;
    }

    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, newPath, NULL);
    SHChangeNotify(SHCNE_MKDIR,      SHCNF_PATHW, newPath, NULL);

    WOut(L"[完成] 迁移并登记成功。旧目录保留为空: %s\n", oldPath);
    CoTaskMemFree(oldPath);
    return S_OK;
}

/* 还原默认（面板「还原默认值」按钮等价动作） */
static HRESULT ResetFolder(const FolderEntry *e)
{
    wchar_t profile[MAX_PATH], defPath[MAX_PATH];
    if (!GetProfileDir(profile, MAX_PATH)) {
        WOut(L"[错误] 取用户目录失败: %lu\n", GetLastError());
        return E_FAIL;
    }
    JoinPath(defPath, MAX_PATH, profile, e->defaultRel);

    wchar_t *oldPath = NULL;
    QueryCurrentPath(e->id, &oldPath);

    WOut(L"[当前] %s\n", oldPath ? oldPath : L"(未知)");
    WOut(L"[默认] %s\n", defPath);

    /* 系统「还原默认」只把登记位置写回默认目录，不强制搬回文件 */
    HRESULT hr = SHSetKnownFolderPath(e->id, KF_FLAG_DONT_UNEXPAND, NULL, defPath);
    if (SUCCEEDED(hr)) {
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, defPath, NULL);
        WOut(L"[完成] 已还原默认位置。\n");
    } else {
        WOut(L"[错误] 还原失败: 0x%08X\n", (unsigned)hr);
    }

    if (oldPath) CoTaskMemFree(oldPath);
    return hr;
}

static void PrintQuery(const FolderEntry *e)
{
    wchar_t *p = NULL;
    HRESULT hr = QueryCurrentPath(e->id, &p);
    if (SUCCEEDED(hr)) {
        WOut(L"%-10s -> %s\n", e->name, p);
        CoTaskMemFree(p);
    } else {
        WOut(L"%-10s -> (读取失败 0x%08X)\n", e->name, (unsigned)hr);
    }
}

static void Usage(void)
{
    WOut(L"KnownFolderRedirect - 复刻系统文件夹位置重定向\n");
    WOut(L"用法:\n");
    WOut(L"  KFR.exe query  <folder>\n");
    WOut(L"  KFR.exe move   <folder> <新路径>\n");
    WOut(L"  KFR.exe link   <folder> <新路径>\n");
    WOut(L"  KFR.exe reset  <folder>\n");
    WOut(L"folder: pictures | documents | desktop | downloads | music | videos\n");
}

int wmain(int argc, wchar_t **argv)
{
    SetConsoleOutputCP(CP_UTF8);

    if (argc < 3) { Usage(); return 1; }

    const FolderEntry *e = LookupFolder(argv[2]);
    if (!e) {
        WOut(L"[错误] 未知文件夹: %s\n", argv[2]);
        Usage(); return 1;
    }

    if (_wcsicmp(argv[1], L"query") == 0) {
        PrintQuery(e);
        return 0;
    }
    if (_wcsicmp(argv[1], L"reset") == 0) {
        return FAILED(ResetFolder(e)) ? 1 : 0;
    }
    if (_wcsicmp(argv[1], L"link") == 0) {
        if (argc < 4) { Usage(); return 1; }
        return FAILED(LinkFolder(e, argv[3])) ? 1 : 0;
    }
    if (_wcsicmp(argv[1], L"move") == 0) {
        if (argc < 4) { Usage(); return 1; }
        return FAILED(MoveFolder(e, argv[3])) ? 1 : 0;
    }

    Usage();
    return 1;
}
