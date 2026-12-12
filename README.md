# CCloudCode

Windows 用户 Shell 文件夹（Known Folder）位置重定向工具，C / Win32 原生实现。
复刻系统「文件夹属性 → 位置 → 移动 / 还原默认」的后台动作，不含图形界面。

## 功能

- `query` 读取当前登记路径
- `move` 递归迁移旧目录全部内容到新目录，并更新登记位置（支持跨卷）
- `link` 只改登记位置，不搬文件
- `reset` 还原到用户目录下的默认标准文件夹

写入时同步 GUID 键与遗留老键名（`My Video` / `My Pictures` / `My Music` / `Personal` / `Desktop`），
并刷新 `User Shell Folders` 与 `Shell Folders` 两处登记，避免两套登记分裂。
目标目录补齐默认 `desktop.ini`（特殊文件夹图标 + 本地化显示名），已有 ini 不覆盖。

## 用法

```
KFR.exe query  <folder>
KFR.exe move   <folder> <新路径>
KFR.exe link   <folder> <新路径>
KFR.exe reset  <folder>
```

`folder`：`pictures | documents | desktop | downloads | music | videos`

## 编译

### MSVC (cl)

```
cl /W4 /UTF-8 /O2 KnownFolderRedirect.c /Fe:KFR.exe shell32.lib ole32.lib shlwapi.lib advapi32.lib uuid.lib
```

### MinGW (gcc)

```
gcc -Wall -Wextra -municode -O2 KnownFolderRedirect.c -o KFR.exe -lshell32 -lole32 -lshlwapi -ladvapi32 -luuid
```

## 说明

- 改 `HKCU`，无需管理员
- `move` 中途失败不回滚已搬文件；移动成功后旧目录保留为空壳（与系统面板一致）
- 重定向后已打开程序未必立即生效，必要时重启 Explorer

## CI

推送 `main` 后，GitHub Actions 在 `windows-2022` 用 MSVC 编译，产物见 Artifact `KFR-exe`。
