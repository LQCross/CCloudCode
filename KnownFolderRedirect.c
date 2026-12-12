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
 *      并同步遗留老键名（My Video / My Pictures / My Music / Personal / Desktop），
 *      避免 GUID 键与老键名两套登记分裂。
 *   5. 在目标目录确保默认 desktop.ini（特殊图标 + 本地化显示名），
 *      并刷新 SHChangeNotify 通知 Explorer。
 *   6. /reset : 还原到用户目录下的默认标准文件夹
 *
 * 编译（MSVC）:
 *   cl /W4 /UTF-8 /O2 KnownFolderRedirect.c /Fe:KFR.exe shell32.lib ole32.lib shlwapi.lib advapi32.lib uuid.lib
 * 编译（MinGW）:
 *   gcc -Wall -Wextra -municode -O2 KnownFolderRedirect.c -o KFR.exe -lshell32 -lole32 -lshlwapi -ladvapi32 -luuid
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
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <wchar.h>

#if defined(_MSC_VER)
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "uuid.lib")
#endif

/* ---------- console wide-char output ---------- */
/*
 * Do not use wprintf: MSVC CRT wide->multibyte conversion depends on locale / code page,
 * Chinese chars easily turn into '?' or garbled. WriteConsoleW writes UTF-16 straight
 * to the console handle; when redirected to file/pipe, convert to UTF-8.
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

/* ---------- Known Folder table ---------- */
typedef struct {
    const wchar_t *name;
    const KNOWNFOLDERID *id;
    const wchar_t *defaultRel;
    const wchar_t *legacy;   /* legacy shell-folder value name, NULL if none */
    const wchar_t *ini;      /* default desktop.ini content, NULL if none */
} FolderEntry;

/* Default desktop.ini templates (Windows 10) for the special folder icon and
 * localized display name. Kept as ASCII; written back as UTF-16LE BOM. */
static const wchar_t kIniPictures[] =
    L"[.ShellClassInfo]\r\n"
    L"LocalizedResourceName=@%SystemRoot%\\system32\\shell32.dll,-21779\r\n"
    L"InfoTip=@%SystemRoot%\\system32\\shell32.dll,-12688\r\n"
    L"IconResource=%SystemRoot%\\system32\\imageres.dll,-113\r\n"
    L"IconFile=%SystemRoot%\\system32\\shell32.dll\r\n"
    L"IconIndex=-236\r\n";
static const wchar_t kIniDocuments[] =
    L"[.ShellClassInfo]\r\n"
    L"LocalizedResourceName=@%SystemRoot%\\system32\\shell32.dll,-21770\r\n"
    L"IconResource=%SystemRoot%\\system32\\imageres.dll,-112\r\n"
    L"IconFile=%SystemRoot%\\system32\\shell32.dll\r\n"
    L"IconIndex=-235\r\n";
static const wchar_t kIniDesktop[] =
    L"[.ShellClassInfo]\r\n"
    L"LocalizedResourceName=@%SystemRoot%\\system32\\shell32.dll,-21769\r\n"
    L"IconResource=%SystemRoot%\\system32\\imageres.dll,-183\r\n";
static const wchar_t kIniDownloads[] =
    L"[.ShellClassInfo]\r\n"
    L"LocalizedResourceName=@%SystemRoot%\\system32\\shell32.dll,-21798\r\n"
    L"IconResource=%SystemRoot%\\system32\\imageres.dll,-184\r\n";
static const wchar_t kIniMusic[] =
    L"[.ShellClassInfo]\r\n"
    L"LocalizedResourceName=@%SystemRoot%\\system32\\shell32.dll,-21790\r\n"
    L"InfoTip=@%SystemRoot%\\system32\\shell32.dll,-12689\r\n"
    L"IconResource=%SystemRoot%\\system32\\imageres.dll,-108\r\n"
    L"IconFile=%SystemRoot%\\system32\\shell32.dll\r\n"
    L"IconIndex=-237\r\n";
static const wchar_t kIniVideos[] =
    L"[.ShellClassInfo]\r\n"
    L"LocalizedResourceName=@%SystemRoot%\\system32\\shell32.dll,-21791\r\n"
    L"InfoTip=@%SystemRoot%\\system32\\shell32.dll,-12690\r\n"
    L"IconResource=%SystemRoot%\\system32\\imageres.dll,-189\r\n"
    L"IconFile=%SystemRoot%\\system32\\shell32.dll\r\n"
    L"IconIndex=-238\r\n";

static const FolderEntry kFolders[] = {
    { L"pictures",  &FOLDERID_Pictures,   L"Pictures",  L"My Pictures", kIniPictures },
    { L"documents", &FOLDERID_Documents,  L"Documents", L"Personal",   kIniDocuments },
    { L"desktop",   &FOLDERID_Desktop,   L"Desktop",   L"Desktop",     kIniDesktop   },
    { L"downloads", &FOLDERID_Downloads, L"Downloads", NULL,          kIniDownloads },
    { L"music",     &FOLDERID_Music,      L"Music",     L"My Music",    kIniMusic     },
    { L"videos",    &FOLDERID_Videos,    L"Videos",    L"My Video",    kIniVideos    },
};
#define FOLDER_COUNT (sizeof(kFolders)/sizeof(kFolders[0]))

static const FolderEntry *LookupFolder(const wchar_t *name)
{
    for (size_t i = 0; i < FOLDER_COUNT; ++i) {
        if (_wcsicmp(kFolders[i].name, name) == 0) return &kFolders[i];
    }
    return NULL;
}

/* ---------- helpers ---------- */

/* Read current known folder path; caller CoTaskMemFree */
static HRESULT QueryCurrentPath(REFKNOWNFOLDERID id, wchar_t **out)
{
    return SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, NULL, out);
}

/* Create directory tree recursively */
static BOOL EnsureDirectory(const wchar_t *path)
{
    DWORD rc = SHCreateDirectoryExW(NULL, path, NULL);
    return rc == ERROR_SUCCESS || rc == ERROR_ALREADY_EXISTS;
}

/* Join a + "\" + b into buf */
static void JoinPath(wchar_t *buf, size_t bufChars,
                     const wchar_t *a, const wchar_t *b)
{
    _snwprintf_s(buf, bufChars, _TRUNCATE, L"%s\\%s", a, b);
}

/*
 * Recursively move tree src -> dst.
 * - create dst if missing
 * - recurse into dirs; MoveFileExW for files (cross-volume copy allowed)
 * - keep src root itself (left empty, same as system behavior)
 */
static BOOL MoveTree(const wchar_t *src, const wchar_t *dst)
{
    if (!EnsureDirectory(dst)) {
        WOut(L"  [\u9519\u8BEF] \u65E0\u6CD5\u521B\u5EFA\u76EE\u6807\u76EE\u5F55: %s (err=%lu)\n", dst, GetLastError());
        return FALSE;
    }

    WIN32_FIND_DATAW fd;
    wchar_t pattern[MAX_PATH];
    JoinPath(pattern, MAX_PATH, src, L"*");

    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        WOut(L"  [\u9519\u8BEF] \u679A\u4E3E\u6E90\u76EE\u5F55\u5931\u8D25: %s (err=%lu)\n", src, GetLastError());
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
            DWORD flag = MOVEFILE_COPY_ALLOWED;
            if (!MoveFileExW(from, to, flag | MOVEFILE_REPLACE_EXISTING)) {
                WOut(L"  [\u9519\u8BEF] \u79FB\u52A8\u6587\u4EF6\u5931\u8D25: %s -> %s (err=%lu)\n",
                        from, to, GetLastError());
                ok = FALSE; break;
            }
        }
    } while (FindNextFileW(h, &fd));

    FindClose(h);
    return ok;
}

/* Get user profile dir (%USERPROFILE%) */
static BOOL GetProfileDir(wchar_t *buf, size_t bufChars)
{
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, (DWORD)bufChars);
    return n != 0 && n < bufChars;
}

/* ---------- registry legacy/ cache sync ---------- */

static const wchar_t *kUserShellKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders";
static const wchar_t *kShellKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders";

/* Write one registry value under HKCU; create key if missing. */
static HRESULT WriteRegValue(const wchar_t *subKey, const wchar_t *name,
                             const wchar_t *value, DWORD type)
{
    HKEY hk;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, subKey, 0, KEY_SET_VALUE, &hk);
    if (rc != ERROR_SUCCESS) {
        rc = RegCreateKeyExW(HKEY_CURRENT_USER, subKey, 0, NULL, 0,
                             KEY_SET_VALUE, NULL, &hk, NULL);
    }
    if (rc != ERROR_SUCCESS) return HRESULT_FROM_WIN32(rc);

    rc = RegSetValueExW(hk, name, 0, type,
                        (const BYTE *)value,
                        (DWORD)((wcslen(value) + 1) * sizeof(wchar_t)));
    RegCloseKey(hk);
    return HRESULT_FROM_WIN32(rc);
}

/*
 * Keep the GUID entry and the legacy shell-folder value name in sync, in both
 * User Shell Folders (REG_EXPAND_SZ) and the Shell Folders cache (REG_SZ).
 * SHSetKnownFolderPath already writes the GUID entry; this fills the legacy
 * names so the two views cannot diverge.
 */
static void SyncLegacyAndCache(const FolderEntry *e, const wchar_t *path)
{
    LPOLESTR guidStr = NULL;
    if (StringFromCLSID((REFCLSID)e->id, &guidStr) != S_OK || !guidStr) return;

    WriteRegValue(kUserShellKey, guidStr, path, REG_EXPAND_SZ);
    if (e->legacy) WriteRegValue(kUserShellKey, e->legacy, path, REG_EXPAND_SZ);

    WriteRegValue(kShellKey, guidStr, path, REG_SZ);
    if (e->legacy) WriteRegValue(kShellKey, e->legacy, path, REG_SZ);

    CoTaskMemFree(guidStr);
}

/* Write desktop.ini as UTF-16LE with BOM. */
static void WriteIniFile(const wchar_t *path, const wchar_t *content)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_ARCHIVE, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    BYTE bom[2] = { 0xFF, 0xFE };
    DWORD wr = 0;
    WriteFile(h, bom, 2, &wr, NULL);
    WriteFile(h, content, (DWORD)(wcslen(content) * sizeof(wchar_t)), &wr, NULL);
    CloseHandle(h);
}

/*
 * Ensure the target folder carries its special-folder desktop.ini (icon and
 * localized name). An existing ini is left untouched (moved over or custom);
 * only its attributes are corrected. Folder gets the read-only attribute so
 * Explorer processes the ini.
 */
static void EnsureDesktopIni(const FolderEntry *e, const wchar_t *dir)
{
    if (!e->ini) return;
    wchar_t iniPath[MAX_PATH];
    JoinPath(iniPath, MAX_PATH, dir, L"desktop.ini");

    if (GetFileAttributesW(iniPath) == INVALID_FILE_ATTRIBUTES)
        WriteIniFile(iniPath, e->ini);

    SetFileAttributesW(iniPath,
                       FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE);
    DWORD d = GetFileAttributesW(dir);
    if (d != INVALID_FILE_ATTRIBUTES && !(d & FILE_ATTRIBUTE_READONLY))
        SetFileAttributesW(dir, d | FILE_ATTRIBUTE_READONLY);
}

/* ---------- core actions ---------- */

/* Register path only, do not move files */
static HRESULT LinkFolder(const FolderEntry *e, const wchar_t *newPath)
{
    if (!EnsureDirectory(newPath)) {
        WOut(L"[\u9519\u8BEF] \u76EE\u6807\u76EE\u5F55\u65E0\u6CD5\u521B\u5EFA: %s\n", newPath);
        return E_FAIL;
    }
    HRESULT hr = SHSetKnownFolderPath(e->id, KF_FLAG_DONT_UNEXPAND, NULL, newPath);
    if (SUCCEEDED(hr)) {
        SyncLegacyAndCache(e, newPath);
        EnsureDesktopIni(e, newPath);
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, newPath, NULL);
        WOut(L"[\u5B8C\u6210] \u5DF2\u767B\u8BB0\u8DEF\u5F84(\u672A\u642C\u6587\u4EF6): %s\n", newPath);
    } else {
        WOut(L"[\u9519\u8BEF] SHSetKnownFolderPath \u5931\u8D25: 0x%08X\n", (unsigned)hr);
    }
    return hr;
}

/* Move files then register path (equivalent to the panel Move button) */
static HRESULT MoveFolder(const FolderEntry *e, const wchar_t *newPath)
{
    wchar_t *oldPath = NULL;
    HRESULT hr = QueryCurrentPath(e->id, &oldPath);
    if (FAILED(hr)) {
        WOut(L"[\u9519\u8BEF] \u8BFB\u53D6\u5F53\u524D\u8DEF\u5F84\u5931\u8D25: 0x%08X\n", (unsigned)hr);
        return hr;
    }

    WOut(L"[\u5F53\u524D] %s\n", oldPath);
    WOut(L"[\u76EE\u6807] %s\n", newPath);

    if (_wcsicmp(oldPath, newPath) == 0) {
        WOut(L"[\u63D0\u793A] \u65B0\u65E7\u8DEF\u5F84\u76F8\u540C\uFF0C\u65E0\u9700\u64CD\u4F5C\u3002\n");
        CoTaskMemFree(oldPath);
        return S_OK;
    }

    /* Guard: new path must not be a subdir of old path (avoid nesting loop) */
    if (PathIsPrefixW(oldPath, newPath)) {
        WOut(L"[\u9519\u8BEF] \u65B0\u8DEF\u5F84\u4E0D\u80FD\u4F4D\u4E8E\u539F\u6587\u4EF6\u5939\u5185\u90E8: %s\n", newPath);
        CoTaskMemFree(oldPath);
        return E_INVALIDARG;
    }

    /* 1. move content first */
    if (!MoveTree(oldPath, newPath)) {
        WOut(L"[\u4E2D\u6B62] \u6587\u4EF6\u8FC1\u79FB\u672A\u5B8C\u6210\uFF0C\u6CE8\u518C\u8868\u672A\u6539\u52A8\u3002\n");
        CoTaskMemFree(oldPath);
        return E_FAIL;
    }

    /* 2. register path only after move succeeds */
    hr = SHSetKnownFolderPath(e->id, KF_FLAG_DONT_UNEXPAND, NULL, newPath);
    if (FAILED(hr)) {
        WOut(L"[\u8B66\u544A] \u6587\u4EF6\u5DF2\u8FC1\u79FB\uFF0C\u4F46\u5199\u6CE8\u518C\u8868\u5931\u8D25: 0x%08X\n", (unsigned)hr);
        CoTaskMemFree(oldPath);
        return hr;
    }
    SyncLegacyAndCache(e, newPath);
    EnsureDesktopIni(e, newPath);

    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, newPath, NULL);
    SHChangeNotify(SHCNE_MKDIR,      SHCNF_PATHW, newPath, NULL);

    WOut(L"[\u5B8C\u6210] \u8FC1\u79FB\u5E76\u767B\u8BB0\u6210\u529F\u3002\u65E7\u76EE\u5F55\u4FDD\u7559\u4E3A\u7A7A: %s\n", oldPath);
    CoTaskMemFree(oldPath);
    return S_OK;
}

/* Restore default (equivalent to the panel Restore Default button) */
static HRESULT ResetFolder(const FolderEntry *e)
{
    wchar_t profile[MAX_PATH], defPath[MAX_PATH];
    if (!GetProfileDir(profile, MAX_PATH)) {
        WOut(L"[\u9519\u8BEF] \u53D6\u7528\u6237\u76EE\u5F55\u5931\u8D25: %lu\n", GetLastError());
        return E_FAIL;
    }
    JoinPath(defPath, MAX_PATH, profile, e->defaultRel);

    wchar_t *oldPath = NULL;
    QueryCurrentPath(e->id, &oldPath);

    WOut(L"[\u5F53\u524D] %s\n", oldPath ? oldPath : L"(\u672A\u77E5)");
    WOut(L"[\u9ED8\u8BA4] %s\n", defPath);

    /* Restore default only rewrites the registered path; files are not moved back */
    HRESULT hr = SHSetKnownFolderPath(e->id, KF_FLAG_DONT_UNEXPAND, NULL, defPath);
    if (SUCCEEDED(hr)) {
        SyncLegacyAndCache(e, defPath);
        EnsureDesktopIni(e, defPath);
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, defPath, NULL);
        WOut(L"[\u5B8C\u6210] \u5DF2\u8FD8\u539F\u9ED8\u8BA4\u4F4D\u7F6E\u3002\n");
    } else {
        WOut(L"[\u9519\u8BEF] \u8FD8\u539F\u5931\u8D25: 0x%08X\n", (unsigned)hr);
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
        WOut(L"%-10s -> (\u8BFB\u53D6\u5931\u8D25 0x%08X)\n", e->name, (unsigned)hr);
    }
}

static void Usage(void)
{
    WOut(L"KnownFolderRedirect - \u590D\u523B\u7CFB\u7EDF\u6587\u4EF6\u5939\u4F4D\u7F6E\u91CD\u5B9A\u5411\n");
    WOut(L"\u7528\u6CD5:\n");
    WOut(L"  KFR.exe query  <folder>\n");
    WOut(L"  KFR.exe move   <folder> <\u65B0\u8DEF\u5F84>\n");
    WOut(L"  KFR.exe link   <folder> <\u65B0\u8DEF\u5F84>\n");
    WOut(L"  KFR.exe reset  <folder>\n");
    WOut(L"folder: pictures | documents | desktop | downloads | music | videos\n");
}

int wmain(int argc, wchar_t **argv)
{
    SetConsoleOutputCP(CP_UTF8);

    if (argc < 3) { Usage(); return 1; }

    const FolderEntry *e = LookupFolder(argv[2]);
    if (!e) {
        WOut(L"[\u9519\u8BEF] \u672A\u77E5\u6587\u4EF6\u5939: %s\n", argv[2]);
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
