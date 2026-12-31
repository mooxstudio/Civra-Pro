// installer_common.h —— 安装程序与卸载程序共用的常量 / 小工具（纯头文件）
#pragma once

#include <windows.h>
#include <shlobj.h>
#include <sddl.h>

#include <string>
#include <vector>

#include "../core/version.h"     // APP_NAME / APP_VERSION_* 与主程序保持同一来源

namespace civra {

// ---------------------------------------------------------------- 标识

inline const wchar_t* kAppExe        = L"Civra Pro.exe";
inline const wchar_t* kUninstallerExe = L"CivraUninstall.exe";

// 「设置 → 应用 → 已安装的应用」读的就是这个键（沿用 Civra，升级/卸载仍能对上）
inline const wchar_t* kUninstallKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Civra";
inline const wchar_t* kAppPathsKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\Civra Pro.exe";
// 旧版本名（用于升级时清理残留进程与 App Paths 键）
inline const wchar_t* kLegacyAppExe = L"Civra.exe";
inline const wchar_t* kLegacyAppPathsKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\Civra.exe";
inline const wchar_t* kAppRegKey     = L"Software\\civra";

// 开机自启动：Windows「设置 → 应用 → 启动」读的就是这个 Run 键。
// 值名必须和主程序 civra::startup::kRunValueName 完全一致（startup_reg.h），
// 否则安装程序写的那一条，程序设置页关不掉、卸载也删不干净。
inline const wchar_t* kRunKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
// 用户在系统设置 / 任务管理器里关掉启动项时，Windows 只在这个键下打禁用标记，不删 Run 值
inline const wchar_t* kStartupApprovedKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
inline const wchar_t* kAutoStartValueName = L"Civra Pro";
// 与主程序 civra::startup::kAutoStartArg 一致：开机启动时静默驻留托盘，不显示主界面
inline const wchar_t* kAutoStartArg = L"--autostart";

inline const wchar_t* kStartMenuGroup = L"Civra";      // 开始菜单里的分组文件夹名
inline const wchar_t* kPublisher      = L"Civra";

// ---------------------------------------------------------------- payload 格式
//
// CivraSetup.exe 旁边放一个 payload.dat，格式极简（无压缩，顺序流）：
//   char[16] magic
//   重复记录： uint16 路径字节数(UTF-8) + 路径 + uint64 文件大小 + 文件内容
// 直到文件结尾。顺序读取即可，不需要索引表。
inline const char kPayloadMagic[16] =
    { 'C','I','V','R','A','P','A','Y','L','O','A','D','0','0','0','1' };
// 更新包（不含识别模型）：安装时保留旧版本的 resources\models，仅替换程序与运行库
inline const char kPayloadMagicUpdate[16] =
    { 'C','I','V','R','A','P','A','Y','L','O','A','D','U','0','0','1' };

// ---------------------------------------------------------------- 小工具

inline std::wstring Join(const std::wstring& a, const std::wstring& b)
{
    if (a.empty()) return b;
    if (b.empty()) return a;
    const wchar_t last = a[a.size() - 1];
    if (last == L'\\' || last == L'/') return a + b;
    return a + L"\\" + b;
}

inline bool DirExists(const std::wstring& p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// 递归删除目录（只读属性也清掉）。返回是否删干净。
inline bool RemoveTree(const std::wstring& dir)
{
    if (!DirExists(dir)) return true;

    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring full = Join(dir, name);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                RemoveTree(full);
            }
            else
            {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
    RemoveDirectoryW(dir.c_str());
    return !DirExists(dir);
}

inline bool RegReadString(HKEY root, const wchar_t* sub, const wchar_t* name, std::wstring* out)
{
    HKEY h = nullptr;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ, &h) != ERROR_SUCCESS) return false;
    wchar_t buf[1024] = {};
    DWORD type = 0, size = sizeof(buf);
    const LONG rc = RegQueryValueExW(h, name, nullptr, &type, (BYTE*)buf, &size);
    RegCloseKey(h);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return false;
    *out = buf;
    return true;
}

inline bool RegWriteString(HKEY root, const wchar_t* sub, const wchar_t* name, const std::wstring& v)
{
    HKEY h = nullptr;
    if (RegCreateKeyExW(root, sub, 0, nullptr, 0, KEY_WRITE, nullptr, &h, nullptr) != ERROR_SUCCESS)
        return false;
    const DWORD bytes = (DWORD)((v.size() + 1) * sizeof(wchar_t));
    const LONG rc = RegSetValueExW(h, name, 0, REG_SZ, (const BYTE*)v.c_str(), bytes);
    RegCloseKey(h);
    return rc == ERROR_SUCCESS;
}

inline bool RegWriteDword(HKEY root, const wchar_t* sub, const wchar_t* name, DWORD v)
{
    HKEY h = nullptr;
    if (RegCreateKeyExW(root, sub, 0, nullptr, 0, KEY_WRITE, nullptr, &h, nullptr) != ERROR_SUCCESS)
        return false;
    const LONG rc = RegSetValueExW(h, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    RegCloseKey(h);
    return rc == ERROR_SUCCESS;
}

// ---------------------------------------------------------------- 交互用户定位
//
// 安装程序要求管理员权限（要往本机证书存储里写代码签名证书）。UAC 提权有两种情况：
//   1. 同一账户提权 —— 令牌仍是这个用户，HKCU / 已知文件夹都指向本人，正常；
//   2. 标准用户输入了另一个管理员账户的凭据 —— 本进程的 HKCU 和 %LOCALAPPDATA%
//      属于那个管理员，装出来的快捷方式、注册表卸载项全都落在别人账户下，
//      用户「看不到快捷方式 / 已安装的应用里没有 Civra」。
// 这里统一解析「正在使用桌面的登录用户」，所有用户级写入都通过它定位。
struct UserScope
{
    bool         otherUser = false;                 // 提权到另一个账户时才为 true
    std::wstring sid;                               // 交互用户 SID
    HKEY         regRoot   = HKEY_CURRENT_USER;     // 写卸载项 / App Paths 用的根键
    std::wstring regPrefix;                         // otherUser 时是 "S-1-5-21-...\"
    std::wstring localAppData;                      // 交互用户的 %LOCALAPPDATA%
    std::wstring programsDir;                       // 交互用户开始菜单 Programs
    std::wstring desktopDir;                        // 交互用户桌面
};

inline std::wstring ProcessUserSid(HANDLE proc)
{
    if (!proc) return std::wstring();
    HANDLE tok = nullptr;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &tok)) return std::wstring();

    std::wstring sid;
    DWORD need = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
    if (need)
    {
        std::vector<BYTE> buf(need);
        if (GetTokenInformation(tok, TokenUser, buf.data(), need, &need))
        {
            LPWSTR s = nullptr;
            if (ConvertSidToStringSidW(((const TOKEN_USER*)buf.data())->User.Sid, &s) && s)
            {
                sid = s;
                LocalFree(s);
            }
        }
    }
    CloseHandle(tok);
    return sid;
}

// 桌面 shell（explorer.exe）所属的用户就是「正在使用这台电脑的人」
inline std::wstring ShellUserSid()
{
    const HWND shell = GetShellWindow();
    if (!shell) return std::wstring();

    DWORD pid = 0;
    GetWindowThreadProcessId(shell, &pid);
    if (!pid) return std::wstring();

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return std::wstring();
    const std::wstring sid = ProcessUserSid(proc);
    CloseHandle(proc);
    return sid;
}

inline std::wstring KnownFolderPath(REFKNOWNFOLDERID id)
{
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) r = p;
    if (p) CoTaskMemFree(p);
    return r;
}

// 展开 %USERPROFILE% / %APPDATA% / %LOCALAPPDATA%
inline std::wstring ExpandUserPath(std::wstring v,
                                   const std::wstring& profile,
                                   const std::wstring& roaming,
                                   const std::wstring& local)
{
    struct { const wchar_t* key; const std::wstring* val; } map[] = {
        { L"%USERPROFILE%",  &profile },
        { L"%APPDATA%",      &roaming },
        { L"%LOCALAPPDATA%", &local   },
    };
    for (const auto& m : map)
    {
        if (m.val->empty()) continue;
        const size_t keyLen = wcslen(m.key);
        size_t p = 0;
        while ((p = v.find(m.key, p)) != std::wstring::npos)
        {
            v.replace(p, keyLen, *m.val);
            p += m.val->size();
        }
    }
    return v;
}

inline UserScope ResolveUserScope()
{
    UserScope s;
    const std::wstring shellSid = ShellUserSid();
    const std::wstring selfSid  = ProcessUserSid(GetCurrentProcess());
    s.sid = shellSid.empty() ? selfSid : shellSid;
    s.otherUser = !shellSid.empty() && !selfSid.empty() &&
                  _wcsicmp(shellSid.c_str(), selfSid.c_str()) != 0;

    if (!s.otherUser)
    {
        s.localAppData = KnownFolderPath(FOLDERID_LocalAppData);
        s.programsDir  = KnownFolderPath(FOLDERID_Programs);
        s.desktopDir   = KnownFolderPath(FOLDERID_Desktop);
        return s;
    }

    // 跨账户提权：走 HKEY_USERS\<SID>，路径从该用户的注册表分支里取
    s.regRoot   = HKEY_USERS;
    s.regPrefix = s.sid + L"\\";

    const std::wstring volatileKey = s.regPrefix + L"Volatile Environment";
    std::wstring profile, roaming, local;
    RegReadString(HKEY_USERS, volatileKey.c_str(), L"USERPROFILE",  &profile);
    RegReadString(HKEY_USERS, volatileKey.c_str(), L"APPDATA",      &roaming);
    RegReadString(HKEY_USERS, volatileKey.c_str(), L"LOCALAPPDATA", &local);
    s.localAppData = local;

    const std::wstring shellFolders =
        s.regPrefix + L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders";
    std::wstring programs, desktop;
    RegReadString(HKEY_USERS, shellFolders.c_str(), L"Programs", &programs);
    RegReadString(HKEY_USERS, shellFolders.c_str(), L"Desktop",  &desktop);

    s.programsDir = ExpandUserPath(programs, profile, roaming, local);
    s.desktopDir  = ExpandUserPath(desktop,  profile, roaming, local);

    if (s.programsDir.empty() && !profile.empty())
        s.programsDir = profile + L"\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs";
    if (s.desktopDir.empty() && !profile.empty())
        s.desktopDir = profile + L"\\Desktop";
    return s;
}

// 用户级注册表读写：自动拼上跨账户时的 SID 前缀
inline std::wstring ScopeSub(const UserScope& s, const wchar_t* sub)
{
    return s.regPrefix.empty() ? std::wstring(sub) : s.regPrefix + sub;
}

inline bool ScopeReadString(const UserScope& s, const wchar_t* sub, const wchar_t* name, std::wstring* out)
{
    return RegReadString(s.regRoot, ScopeSub(s, sub).c_str(), name, out);
}

inline bool ScopeWriteString(const UserScope& s, const wchar_t* sub, const wchar_t* name, const std::wstring& v)
{
    return RegWriteString(s.regRoot, ScopeSub(s, sub).c_str(), name, v);
}

inline bool ScopeWriteDword(const UserScope& s, const wchar_t* sub, const wchar_t* name, DWORD v)
{
    return RegWriteDword(s.regRoot, ScopeSub(s, sub).c_str(), name, v);
}

// 删单个值（不动同键下的其它值）：开机自启动那种「值是别人的、键是系统的」场景用
inline bool ScopeDeleteValue(const UserScope& s, const wchar_t* sub, const wchar_t* name)
{
    HKEY h = nullptr;
    if (RegOpenKeyExW(s.regRoot, ScopeSub(s, sub).c_str(), 0, KEY_SET_VALUE, &h) != ERROR_SUCCESS)
        return true;    // 键不存在，本来就没有这个值
    const LONG rc = RegDeleteValueW(h, name);
    RegCloseKey(h);
    return rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND;
}

inline void ScopeDeleteTree(const UserScope& s, const wchar_t* sub)
{
    const std::wstring full = ScopeSub(s, sub);
    if (RegDeleteTreeW(s.regRoot, full.c_str()) != ERROR_SUCCESS)
        SHDeleteKeyW(s.regRoot, full.c_str());
}

// 已安装过的话，InstallLocation 指向老目录（卸载程序也用它定位）
inline std::wstring ReadInstallLocation(const UserScope& scope)
{
    std::wstring v;
    if (ScopeReadString(scope, kUninstallKey, L"InstallLocation", &v)) return v;
    return std::wstring();
}

inline std::wstring VersionDisplay() { return APP_VERSION_DISPLAY; }

// ---------------------------------------------------------------- 版本比较 / 安装状态
//
// 安装程序界面需要区分三种动作：
//   Install   —— 没有检测到已安装的程序
//   Update    —— 已安装旧版本（低于当前安装包）
//   Reinstall —— 已安装当前版本或更新版本

enum class InstallAction
{
    Install = 0,
    Update,
    Reinstall,
};

struct AppVersion
{
    bool parsed = false;
    int major = 0;
    int minor = 0;
    int patch = 0;
    // 同一三段数字下：正式版 > RC > Beta > Alpha
    int stageRank = 3;     // 0=Alpha 1=Beta 2=RC 3=正式版
    int stageNumber = 0;   // Beta2 中的 2 等
};

inline AppVersion ParseAppVersion(const std::wstring& text)
{
    AppVersion v;
    size_t i = 0;
    auto isDigit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
    while (i < text.size() && (text[i] == L' ' || text[i] == L'\t')) ++i;
    if (i < text.size() && (text[i] == L'v' || text[i] == L'V')) ++i;

    auto readNumber = [&](int* out) -> bool {
        if (i >= text.size() || !isDigit(text[i])) return false;
        int val = 0;
        while (i < text.size() && isDigit(text[i]))
        {
            val = val * 10 + (int)(text[i] - L'0');
            ++i;
        }
        *out = val;
        return true;
    };

    if (!readNumber(&v.major)) return v;
    v.minor = 0;
    v.patch = 0;
    if (i < text.size() && text[i] == L'.')
    {
        ++i;
        if (!readNumber(&v.minor)) return v;
        if (i < text.size() && text[i] == L'.')
        {
            ++i;
            if (readNumber(&v.patch)) {}   // 只有两段时按 0 处理
        }
    }

    std::wstring rest = text.substr(i);
    for (auto& c : rest)
    {
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    }
    size_t kwPos = std::wstring::npos;
    size_t kwLen = 0;
    if ((kwPos = rest.find(L"alpha")) != std::wstring::npos) { v.stageRank = 0; kwLen = 5; }
    else if ((kwPos = rest.find(L"beta")) != std::wstring::npos) { v.stageRank = 1; kwLen = 4; }
    else if ((kwPos = rest.find(L"rc")) != std::wstring::npos) { v.stageRank = 2; kwLen = 2; }
    else { v.stageRank = 3; }

    if (v.stageRank != 3)
    {
        for (size_t p = kwPos + kwLen; p < rest.size(); ++p)
        {
            if (isDigit(rest[p]))
            {
                int num = 0;
                while (p < rest.size() && isDigit(rest[p]))
                {
                    num = num * 10 + (int)(rest[p] - L'0');
                    ++p;
                }
                v.stageNumber = num;
                break;
            }
        }
    }
    v.parsed = true;
    return v;
}

inline int CompareAppVersion(const AppVersion& a, const AppVersion& b)
{
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
    if (a.stageRank != b.stageRank) return a.stageRank < b.stageRank ? -1 : 1;
    if (a.stageNumber != b.stageNumber) return a.stageNumber < b.stageNumber ? -1 : 1;
    return 0;
}

// 已安装版本相对当前安装包：旧 -> Update，相同或更新 -> Reinstall。
// 版本号缺失/无法解析时按旧版本覆盖更新处理（避免误报「重新安装」而跳过升级）。
inline InstallAction ClassifyInstalledVersion(const std::wstring& installedText,
                                              const std::wstring& packageText)
{
    const AppVersion installed = ParseAppVersion(installedText);
    const AppVersion package = ParseAppVersion(packageText);
    if (!installed.parsed || !package.parsed) return InstallAction::Update;
    return CompareAppVersion(installed, package) < 0 ? InstallAction::Update
                                                     : InstallAction::Reinstall;
}

// 只把「文件」算作存在（不能拿 DirExists 去判断 exe，DirExists 对文件恒为 false）
inline bool FileExistsPath(const std::wstring& p)
{
    if (p.empty()) return false;
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

inline bool AppInstalledAt(const std::wstring& dir)
{
    if (dir.empty()) return false;
    return FileExistsPath(Join(dir, kAppExe)) || FileExistsPath(Join(dir, kLegacyAppExe));
}

inline std::wstring NormalizeInstallDir(std::wstring p)
{
    for (auto& c : p)
    {
        if (c == L'/') c = L'\\';
        else if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    }
    while (p.size() > 3 && p.back() == L'\\') p.pop_back();
    return p;
}

inline bool SameInstallDir(const std::wstring& a, const std::wstring& b)
{
    return NormalizeInstallDir(a) == NormalizeInstallDir(b);
}

struct InstalledState
{
    InstallAction action = InstallAction::Install;
    std::wstring versionText;   // 卸载项里的 DisplayVersion 原文
};

inline InstalledState DetectInstalledState(const UserScope& scope, const std::wstring& dir)
{
    InstalledState st;
    if (!AppInstalledAt(dir)) return st;

    std::wstring regDir, verText;
    const bool hasRegDir = ScopeReadString(scope, kUninstallKey, L"InstallLocation", &regDir) &&
                           !regDir.empty();
    if (!hasRegDir || SameInstallDir(regDir, dir))
        ScopeReadString(scope, kUninstallKey, L"DisplayVersion", &verText);
    st.versionText = verText;

    const AppVersion installed = ParseAppVersion(verText);
    if (installed.parsed)
    {
        st.action = ClassifyInstalledVersion(verText, VersionDisplay());
    }
    else
    {
        st.action = InstallAction::Update;   // 有程序文件但拿不到版本号：按旧版本升级
    }
    return st;
}

} // namespace civra
