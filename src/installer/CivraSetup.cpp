// CivraSetup.cpp —— Civra Pro 安装程序
//
//   * 以管理员身份运行（manifest: requireAdministrator）：安装时把代码签名证书写进
//     本机「受信任的根证书颁发机构」和「受信任的发布者」，之后打开 Civra Pro 不再
//     显示「未知发布者」。
//   * 程序本体仍装到登录用户的 %LOCALAPPDATA%\Programs\Civra：这个目录用户可写，
//     程序原有的「把识别结果保存到 Result\」等行为不受影响。
//   * 若 UAC 提权用的是另一个管理员账户，通过 ResolveUserScope() 把快捷方式和
//     卸载项写回真正登录的那个用户，避免「装完了却看不到快捷方式」。
//   * 登记到 HKCU\...\Uninstall\Civra，因此「设置 → 应用 → 已安装的应用」里能看到、
//     能显示版本号/图标/占用大小，并可直接卸载。
//   * 真正干活的卸载程序是独立编译的 CivraUninstall.exe（作为资源嵌在本 exe 里，
//     安装时释放到安装目录）。
//   * 单实例：同一个登录会话里只允许一个安装程序，重复启动会把已有窗口切到前台
//     （两个实例同时解包会互相覆盖写了一半的文件）。
//   * 不碰「开机自启动」的开关：那是主程序的事（首次关窗口时问用户，之后在设置页改），
//     安装程序只在用户本来开着自启动、又换了安装目录时，把那条 Run 值的路径改成新目录。
//
// 用法：
//   CivraSetup.exe                     图形界面
//   CivraSetup.exe /S [/D=安装目录]    静默安装（也接受 /SILENT）
//   CivraSetup.exe /CleanupDir="<目录>"  安装成功后删除应用内更新留下的临时目录（仅允许名为 update 的目录）
//
// 依赖：与 CivraSetup.exe 同目录的 payload.dat（由 package_installer.ps1 生成）。

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <commctrl.h>
#include <tlhelp32.h>
#include <wincrypt.h>

#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

#include "installer_common.h"
#include "resource_ids.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "crypt32.lib")

using namespace civra;

namespace {

// 交互用户（真正登录并使用桌面的人）的路径与注册表根键。
// 安装程序以管理员身份运行，UAC 可能用的是另一个管理员账户，
// 所以快捷方式、卸载项、默认安装目录全部通过它定位。
UserScope g_scope;

// 证书安装结果：成功写入的存储数 / 计划写入的存储数
int g_certStores  = 0;
int g_certTargets = 0;

// ---------------------------------------------------------------- 调试日志
//
// 静默安装（/S）出问题时没有界面可看，所以固定往 %TEMP%\CivraSetup.log 追加一行。
// 用户看不到它，但排查部署问题时非常有用。
void Log(const std::wstring& line)
{
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(ARRAYSIZE(tmp), tmp);
    const std::wstring path = Join(tmp, L"CivraSetup.log");

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t stamp[40] = {};
    swprintf_s(stamp, L"[%04d-%02d-%02d %02d:%02d:%02d] ", st.wYear, st.wMonth, st.wDay,
               st.wHour, st.wMinute, st.wSecond);

    const std::wstring text = std::wstring(stamp) + line + L"\r\n";
    std::string utf8;
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    if (n > 0)
    {
        utf8.resize((size_t)n);
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), &utf8[0], n, nullptr, nullptr);
    }

    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(f, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
    CloseHandle(f);
}

// ---------------------------------------------------------------- 路径小工具

std::wstring ExeDir()
{
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    std::wstring p(buf, n);
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(0, pos);
}

std::wstring BaseName(const std::wstring& p)
{
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

std::wstring ParentDir(const std::wstring& p)
{
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : p.substr(0, pos);
}

std::wstring DefaultInstallDir()
{
    std::wstring local = g_scope.localAppData;
    if (local.empty()) local = KnownFolderPath(FOLDERID_LocalAppData);
    if (local.empty()) local = L"C:\\";
    return Join(Join(local, L"Programs"), L"Civra");
}

// 去掉首尾的空白和引号：Start-Process 等工具会在命令行末尾补空格，
// 若不清掉，"/D=C:\x " 就会变成带尾随空格的目录名，后续全部写入失败。
std::wstring CleanPath(const std::wstring& s)
{
    const wchar_t* kTrim = L" \t\r\n\"";
    const size_t b = s.find_first_not_of(kTrim);
    if (b == std::wstring::npos) return std::wstring();
    const size_t e = s.find_last_not_of(kTrim);
    return s.substr(b, e - b + 1);
}

bool MakeDirs(const std::wstring& dir)
{
    if (dir.empty()) return false;
    if (DirExists(dir)) return true;
    const std::wstring parent = ParentDir(dir);
    if (!parent.empty()) MakeDirs(parent);
    CreateDirectoryW(dir.c_str(), nullptr);
    return DirExists(dir);
}

// 覆盖安装删旧目录时，进程刚被 Terminate，句柄释放有延迟，需要重试
bool RemoveTreeRetry(const std::wstring& dir, int attempts = 20)
{
    for (int i = 0; i < attempts; ++i)
    {
        if (RemoveTree(dir)) return true;
        Sleep(250);
    }
    return !DirExists(dir);
}

bool ReadExact(HANDLE f, void* buf, DWORD bytes);

bool IsPayloadMagic(const char* magic)
{
    return memcmp(magic, kPayloadMagic, 16) == 0 ||
           memcmp(magic, kPayloadMagicUpdate, 16) == 0;
}

// 读取 payload 头部判断包类型：1 = 更新包（不含模型），0 = 完整安装包。
bool ReadPayloadKind(const std::wstring& payloadPath, bool* isUpdate, std::wstring* error)
{
    HANDLE f = CreateFileW(payloadPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
    {
        *error = L"找不到安装数据 payload.dat，请把它和安装程序放在同一个文件夹。";
        return false;
    }
    char magic[16] = {};
    const bool got = ReadExact(f, magic, 16);
    CloseHandle(f);
    if (!got || !IsPayloadMagic(magic))
    {
        *error = L"安装数据 payload.dat 已损坏（文件头不正确）。";
        return false;
    }
    *isUpdate = (memcmp(magic, kPayloadMagicUpdate, 16) == 0);
    return true;
}

bool DirHasGguf(const std::wstring& dir)
{
    if (!DirExists(dir)) return false;
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring full = Join(dir, name);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (DirHasGguf(full)) { found = true; break; }
        }
        else
        {
            const size_t dot = name.find_last_of(L'.');
            if (dot != std::wstring::npos && _wcsicmp(name.c_str() + dot, L".gguf") == 0)
            {
                found = true;
                break;
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

// 更新安装清理旧目录：保留 resources\models（以及旧布局的顶层 models）里的模型文件，
// 其余旧程序文件/DLL/运行库全部清掉，再解包新版本。
bool RemoveTreeExceptModels(const std::wstring& dir)
{
    if (!DirExists(dir)) return true;
    bool ok = true;
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring full = Join(dir, name);
            const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (isDir && _wcsicmp(name.c_str(), L"models") == 0) continue;
            // 应用内更新：update\ 里的安装程序正在运行（且解压目录也在其中），先保留，
            // 安装成功后由 ScheduleCleanupDir 统一删除整个 update 临时目录。
            if (isDir && _wcsicmp(name.c_str(), L"update") == 0) continue;
            if (isDir && _wcsicmp(name.c_str(), L"resources") == 0)
            {
                WIN32_FIND_DATAW fd2 = {};
                HANDLE h2 = FindFirstFileW(Join(full, L"*").c_str(), &fd2);
                if (h2 != INVALID_HANDLE_VALUE)
                {
                    do {
                        const std::wstring n2 = fd2.cFileName;
                        if (n2 == L"." || n2 == L"..") continue;
                        if ((fd2.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                            _wcsicmp(n2.c_str(), L"models") == 0)
                            continue;
                        const std::wstring f2 = Join(full, n2);
                        if (fd2.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                        {
                            if (!RemoveTree(f2)) ok = false;
                        }
                        else
                        {
                            SetFileAttributesW(f2.c_str(), FILE_ATTRIBUTE_NORMAL);
                            if (!DeleteFileW(f2.c_str())) ok = false;
                        }
                    } while (FindNextFileW(h2, &fd2));
                    FindClose(h2);
                }
                continue;
            }
            if (isDir)
            {
                if (!RemoveTree(full)) ok = false;
            }
            else
            {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                if (!DeleteFileW(full.c_str())) ok = false;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return ok;
}

bool RemoveTreeExceptModelsRetry(const std::wstring& dir, int attempts = 20)
{
    for (int i = 0; i < attempts; ++i)
    {
        if (RemoveTreeExceptModels(dir)) return true;
        Sleep(250);
    }
    return false;
}

// 覆盖安装时先结束正在运行的旧版本，否则 exe/dll 被占用写不进去
void KillRunningApp()
{
    const DWORD self = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    std::vector<DWORD> pids;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe))
    {
        do {
            if (pe.th32ProcessID != self &&
                (_wcsicmp(pe.szExeFile, kAppExe) == 0 || _wcsicmp(pe.szExeFile, kLegacyAppExe) == 0))
                pids.push_back(pe.th32ProcessID);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);

    for (DWORD pid : pids)
    {
        HANDLE p = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (!p) continue;
        TerminateProcess(p, 0);
        WaitForSingleObject(p, 5000);
        CloseHandle(p);
    }
    if (!pids.empty()) Sleep(400);
}

// ---------------------------------------------------------------- payload 解包

bool ReadExact(HANDLE f, void* buf, DWORD bytes)
{
    BYTE* p = (BYTE*)buf;
    DWORD left = bytes;
    while (left > 0)
    {
        DWORD got = 0;
        if (!ReadFile(f, p, left, &got, nullptr) || got == 0) return false;
        p += got;
        left -= got;
    }
    return true;
}

std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n);
    return out;
}

bool SafeRelativePath(const std::wstring& rel)
{
    if (rel.empty()) return false;
    if (rel.find(L"..") != std::wstring::npos) return false;              // 不允许跳出安装目录
    if (rel.size() > 1 && rel[1] == L':') return false;                    // 不允许绝对路径
    if (rel.front() == L'\\' || rel.front() == L'/') return false;
    return true;
}

// 进度回调：percent 0~100，status 是界面提示文案
using ProgressFn = void (*)(int percent, const std::wstring& status);

bool ExtractPayload(const std::wstring& payloadPath,
                    const std::wstring& destDir,
                    ProgressFn progress,
                    std::wstring* error,
                    unsigned long long* totalBytes,
                    int* fileCount)
{
    HANDLE f = CreateFileW(payloadPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE)
    {
        *error = L"找不到安装数据 payload.dat，请把它和安装程序放在同一个文件夹。";
        return false;
    }

    LARGE_INTEGER fsz = {};
    GetFileSizeEx(f, &fsz);
    const unsigned long long total = (unsigned long long)fsz.QuadPart;
    *totalBytes = total;

    char magic[16] = {};
    if (!ReadExact(f, magic, 16) || !IsPayloadMagic(magic))
    {
        CloseHandle(f);
        *error = L"安装数据 payload.dat 已损坏（文件头不正确）。";
        return false;
    }

    if (!MakeDirs(destDir))
    {
        CloseHandle(f);
        *error = L"无法创建安装目录：\r\n" + destDir +
                 L"\r\n\r\n请换一个位置，或选择当前用户可写的位置。";
        return false;
    }

    std::vector<BYTE> buf(1 << 20);
    unsigned long long done = 16;
    int lastPercent = -1;

    for (;;)
    {
        unsigned char lenBytes[2] = {};
        DWORD got = 0;
        if (!ReadFile(f, lenBytes, 2, &got, nullptr) || got == 0) break;    // 正常结束
        if (got != 2) { *error = L"安装数据在文件列表处截断。"; CloseHandle(f); return false; }
        done += 2;

        const unsigned len = (unsigned)lenBytes[0] | ((unsigned)lenBytes[1] << 8);
        if (len == 0 || len > 4096) { *error = L"安装数据中的路径长度异常。"; CloseHandle(f); return false; }

        std::string relUtf8(len, '\0');
        if (!ReadExact(f, &relUtf8[0], len)) { *error = L"安装数据在路径处截断。"; CloseHandle(f); return false; }
        done += len;

        unsigned char sizeBytes[8] = {};
        if (!ReadExact(f, sizeBytes, 8)) { *error = L"安装数据在文件大小处截断。"; CloseHandle(f); return false; }
        done += 8;
        unsigned long long fileSize = 0;
        for (int i = 7; i >= 0; --i) { fileSize <<= 8; fileSize |= sizeBytes[i]; }

        const std::wstring rel = Utf8ToWide(relUtf8);
        if (!SafeRelativePath(rel)) { *error = L"安装数据中的路径不合法：" + rel; CloseHandle(f); return false; }

        const std::wstring full = Join(destDir, rel);
        const std::wstring dir = ParentDir(full);
        if (!dir.empty()) MakeDirs(dir);

        HANDLE out = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE)
        {
            *error = L"无法写入文件：\r\n" + full +
                     L"\r\n\r\n请确认安装目录可写（不要选 Program Files 等受保护位置）。";
            CloseHandle(f);
            return false;
        }

        unsigned long long left = fileSize;
        while (left > 0)
        {
            const DWORD chunk = (DWORD)(left > buf.size() ? buf.size() : left);
            DWORD rd = 0;
            if (!ReadFile(f, buf.data(), chunk, &rd, nullptr) || rd == 0)
            {
                CloseHandle(out);
                CloseHandle(f);
                *error = L"安装数据不完整（读取失败）：" + rel;
                return false;
            }
            DWORD written = 0;
            if (!WriteFile(out, buf.data(), rd, &written, nullptr) || written != rd)
            {
                CloseHandle(out);
                CloseHandle(f);
                *error = L"写入失败（磁盘空间不足？）：\r\n" + full;
                return false;
            }
            left -= rd;
            done += rd;

            if (progress)
            {
                const int percent = total ? (int)(done * 100 / total) : 100;
                if (percent != lastPercent)
                {
                    lastPercent = percent;
                    progress(percent, BaseName(rel));
                }
            }
        }
        CloseHandle(out);
        ++(*fileCount);
    }

    CloseHandle(f);
    return true;
}

// ---------------------------------------------------------------- 释放卸载程序

bool DropUninstaller(const std::wstring& destDir, std::wstring* error)
{
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_UNINSTALLER), RT_RCDATA);
    if (!res) { *error = L"安装程序内部缺少卸载程序资源。"; return false; }

    const DWORD size = SizeofResource(nullptr, res);
    HGLOBAL mem = LoadResource(nullptr, res);
    const void* data = mem ? LockResource(mem) : nullptr;
    if (!data || size == 0) { *error = L"卸载程序资源读取失败。"; return false; }

    const std::wstring dst = Join(destDir, kUninstallerExe);
    HANDLE f = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { *error = L"无法写入：" + dst; return false; }

    DWORD written = 0;
    const BOOL ok = WriteFile(f, data, size, &written, nullptr);
    CloseHandle(f);
    if (!ok || written != size) { *error = L"卸载程序写入不完整：" + dst; return false; }
    return true;
}

// ---------------------------------------------------------------- 快捷方式

bool CreateShortcut(const std::wstring& lnkPath,
                    const std::wstring& target,
                    const std::wstring& workDir,
                    const std::wstring& desc,
                    const std::wstring& iconExe)
{
    IShellLinkW* link = nullptr;
    HRESULT hrCreate =
        CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));

    // 兜底：调用方线程没初始化 COM 时就地补一次（正常路径在 InstallThread 里已初始化）
    bool coOwned = false;
    if (hrCreate == CO_E_NOTINITIALIZED &&
        SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)))
    {
        coOwned = true;
        hrCreate = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
    }

    if (FAILED(hrCreate))
    {
        Log(L"CreateShortcut: 创建 ShellLink 失败 hr=" + std::to_wstring(hrCreate));
        if (coOwned) CoUninitialize();
        return false;
    }

    link->SetPath(target.c_str());
    link->SetWorkingDirectory(workDir.c_str());
    link->SetDescription(desc.c_str());
    if (!iconExe.empty())
    {
        // 注意：SetIconLocation 的第一个参数只接受「文件路径」，序号单独由第二个参数给。
        // 以前这里传的是 exe + ",0"，.lnk 里就存成 "C:\...\Civra Pro.exe,0"，外壳按路径去找
        // 这个不存在的文件，结果就是白图标/默认图标。序号 0 表示该文件图标组的第一个。
        link->SetIconLocation(iconExe.c_str(), 0);
    }

    bool ok = false;
    IPersistFile* pf = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&pf))))
    {
        const std::wstring dir = ParentDir(lnkPath);
        if (!dir.empty()) MakeDirs(dir);
        const HRESULT hr = pf->Save(lnkPath.c_str(), TRUE);
        ok = SUCCEEDED(hr);
        if (!ok) Log(L"CreateShortcut: 保存失败 " + lnkPath + L" hr=" + std::to_wstring(hr));
        pf->Release();
    }
    else
    {
        Log(L"CreateShortcut: IPersistFile 不可用 " + lnkPath);
    }
    if (ok)
    {
        Log(L"CreateShortcut: 已创建 " + lnkPath);
        // 让资源管理器立刻刷新这一项，否则旧版本留下的坏图标可能被缓存继续显示
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSH, lnkPath.c_str(), nullptr);
    }
    link->Release();
    if (coOwned) CoUninitialize();
    return ok;
}

// ---------------------------------------------------------------- 代码签名证书
//
// 证书以 DER 形式嵌在安装程序里（IDR_CERT）。写进本机两个存储：
//   Root             让自签名证书成为受信任的根，签名链才验证得过
//   TrustedPublisher 让发布者直接显示为 civra，而不是「未知发布者」
// 只写本机（LOCAL_MACHINE）：对所有账户生效，而且卸载时管理员权限能可靠删掉；
// 当前用户的 Root 存储会被 Windows 标记为「受保护根」，普通进程删不动，
// 写在那边会留下卸不干净的残留。需要管理员权限（manifest 已声明）；
// 失败不阻断安装，只是签名仍显示未知发布者。
bool InstallCertificate(std::wstring* detail)
{
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_CERT), RT_RCDATA);
    if (!res) { if (detail) *detail = L"安装包里没有证书资源"; return false; }

    const DWORD size = SizeofResource(nullptr, res);
    HGLOBAL mem = LoadResource(nullptr, res);
    const BYTE* data = mem ? (const BYTE*)LockResource(mem) : nullptr;
    if (!data || size == 0) { if (detail) *detail = L"证书资源读取失败"; return false; }

    struct Target { const wchar_t* store; const wchar_t* label; };
    const Target targets[] = {
        { L"Root",             L"本机\\Root" },
        { L"TrustedPublisher", L"本机\\TrustedPublisher" },
    };

    int okCount = 0;
    std::wstring failed;
    for (const Target& t : targets)
    {
        HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                                         CERT_SYSTEM_STORE_LOCAL_MACHINE, t.store);
        if (!store)
        {
            failed += std::wstring(L"打不开 ") + t.label + L"; ";
            continue;
        }
        const BOOL ok = CertAddEncodedCertificateToStore(
            store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, data, size,
            CERT_STORE_ADD_REPLACE_EXISTING, nullptr);
        CertCloseStore(store, 0);
        if (ok) ++okCount;
        else    failed += std::wstring(L"写入失败 ") + t.label + L"; ";
    }

    g_certStores  = okCount;
    g_certTargets = ARRAYSIZE(targets);

    if (detail)
    {
        *detail = (okCount == g_certTargets)
                ? L"已写入本机 Root / TrustedPublisher"
                : L"成功 " + std::to_wstring(okCount) + L"/" + std::to_wstring(g_certTargets) + L"：" + failed;
    }
    return okCount > 0;
}

// ---------------------------------------------------------------- 注册表登记

unsigned long long g_payloadBytes = 0;

void WriteUninstallEntry(const std::wstring& dir)
{
    const std::wstring exe       = Join(dir, kAppExe);
    const std::wstring uninst    = Join(dir, kUninstallerExe);
    const std::wstring display   = APP_NAME;                   // 「已安装的应用」里的名字
    const std::wstring version   = VersionDisplay();           // 例如 1.0.0 Beta
    const std::wstring iconPath  = exe + L",0";
    const std::wstring uninstCmd = L"\"" + uninst + L"\"";     // 带引号：路径含空格也能用
    const std::wstring quietCmd  = uninstCmd + L" /S";

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t date[16] = {};
    swprintf_s(date, L"%04d%02d%02d", st.wYear, st.wMonth, st.wDay);

    ScopeWriteString(g_scope, kUninstallKey, L"DisplayName",          display);
    ScopeWriteString(g_scope, kUninstallKey, L"DisplayVersion",       version);
    ScopeWriteString(g_scope, kUninstallKey, L"Publisher",            kPublisher);
    ScopeWriteString(g_scope, kUninstallKey, L"DisplayIcon",          iconPath);
    ScopeWriteString(g_scope, kUninstallKey, L"InstallLocation",      dir);
    ScopeWriteString(g_scope, kUninstallKey, L"UninstallString",      uninstCmd);
    ScopeWriteString(g_scope, kUninstallKey, L"QuietUninstallString", quietCmd);
    ScopeWriteString(g_scope, kUninstallKey, L"InstallDate",          date);
    ScopeWriteDword (g_scope, kUninstallKey, L"NoModify", 1);
    ScopeWriteDword (g_scope, kUninstallKey, L"NoRepair", 1);
    // EstimatedSize 的单位是 KB，「已安装的应用」里显示的占用大小
    ScopeWriteDword (g_scope, kUninstallKey, L"EstimatedSize",
                     (DWORD)(g_payloadBytes / 1024));

    // 让 Win+R / 命令行里直接敲 Civra Pro 也能启动（旧键在卸载程序里一并清理）
    ScopeWriteString(g_scope, kAppPathsKey, L"", exe);
    ScopeWriteString(g_scope, kAppPathsKey, L"Path", dir);
}

// 开机自启动不归安装程序管：主程序第一次关窗口时会问用户，之后在设置页、
// Windows「设置 → 应用 → 启动」、任务管理器里改的都是同一个 HKCU Run 值
// （见主程序 civra::startup）。安装程序不再提供这个选项，也不替用户做选择。
//
// 唯一要处理的情况：用户本来开着自启动，这次又换了安装目录 —— 那条 Run 值
// 里的路径就指向了被清理掉的旧目录，开机会启动失败。此时只把路径改成新目录，
// 用户「开/关」的选择原样保留（包括「启动应用」里的禁用标记，不去动它）。
bool RefreshAutoStartPath(const std::wstring& dir)
{
    std::wstring current;
    if (!ScopeReadString(g_scope, kRunKey, kAutoStartValueName, &current) || current.empty())
    {
        Log(L"RefreshAutoStartPath: 用户没开过开机自启动，保持不写（首次关窗口时程序会问）");
        return true;
    }

    // 与主程序 civra::startup::CommandLine() 保持一致：带静默参数，开机只驻留托盘。
    // 旧版本写下的纯 exe 路径也会因命令行不同在这里被补上参数。
    const std::wstring cmd = L"\"" + Join(dir, kAppExe) + L"\" " + kAutoStartArg;
    if (_wcsicmp(current.c_str(), cmd.c_str()) == 0)
    {
        Log(L"RefreshAutoStartPath: 开机自启动路径未变 -> " + cmd);
        return true;
    }

    const bool ok = ScopeWriteString(g_scope, kRunKey, kAutoStartValueName, cmd);
    Log(std::wstring(L"RefreshAutoStartPath: 用户已开启自启动，路径跟随安装目录更新") +
        (ok ? L"成功" : L"失败") + L" -> " + cmd);

    std::wstring back;
    return ok && ScopeReadString(g_scope, kRunKey, kAutoStartValueName, &back) &&
           _wcsicmp(back.c_str(), cmd.c_str()) == 0;
}

// ---------------------------------------------------------------- 应用内更新临时目录清理
//
// 主程序在软件内下载/解压更新包后，以 /CleanupDir="<程序目录>\update" 启动安装程序。
// 更新安装时 update\ 会被保留（当前安装程序正在里面运行），安装成功后这里安排一个
// 隐藏的 cmd 进程：稍等安装程序退出后递归删除临时目录。主程序启动时也会再兜底清理一次。
std::wstring g_cleanupDir;
bool g_cleanupScheduled = false;

// 从命令行里读取 /Name=值 或 /Name="带 空格 的值"（参数名不区分大小写）
std::wstring ParseArgValue(const std::wstring& cmdline, const wchar_t* name)
{
    std::wstring lowerCmd = cmdline;
    for (auto& c : lowerCmd) c = (wchar_t)towlower(c);
    std::wstring lowerName = name;
    for (auto& c : lowerName) c = (wchar_t)towlower(c);

    const size_t p = lowerCmd.find(lowerName);
    if (p == std::wstring::npos) return std::wstring();
    size_t i = p + lowerName.size();
    if (i >= cmdline.size()) return std::wstring();
    if (cmdline[i] == L'"')
    {
        ++i;
        const size_t end = cmdline.find(L'"', i);
        if (end == std::wstring::npos) return std::wstring();
        return cmdline.substr(i, end - i);
    }
    size_t end = i;
    while (end < cmdline.size() && !std::iswspace(cmdline[end])) ++end;
    return cmdline.substr(i, end - i);
}

// 只允许清理名为 update 的临时目录，避免提权后的安装程序被传入任意路径误删其它目录
bool IsSafeCleanupDir(const std::wstring& dir)
{
    std::wstring d = dir;
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    if (d.size() < 8 || d.find(L'"') != std::wstring::npos) return false;
    return _wcsicmp(BaseName(d).c_str(), L"update") == 0;
}

void ScheduleCleanupDir()
{
    if (g_cleanupScheduled || g_cleanupDir.empty()) return;
    if (!IsSafeCleanupDir(g_cleanupDir) || !DirExists(g_cleanupDir)) return;
    g_cleanupScheduled = true;
    Log(L"ScheduleCleanupDir: 安装成功，安排清理 " + g_cleanupDir);

    wchar_t comspec[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"ComSpec", comspec, ARRAYSIZE(comspec));
    const std::wstring cmdExe = (n > 0 && n < ARRAYSIZE(comspec)) ? std::wstring(comspec)
                                                                 : std::wstring(L"cmd.exe");
    // 路径通过环境变量传给子进程，命令文本本身不含用户路径，避免引号/特殊字符注入
    SetEnvironmentVariableW(L"CIVRA_UPDATE_CLEANUP_DIR", g_cleanupDir.c_str());
    const std::wstring cmd = L"\"" + cmdExe +
        L"\" /d /s /c \"ping -n 3 127.0.0.1 >nul & rd /s /q \"%CIVRA_UPDATE_CLEANUP_DIR%\" 2>nul\"";

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> mutableCmd(cmd.begin(), cmd.end());
    mutableCmd.push_back(L'\0');
    const BOOL started = CreateProcessW(cmdExe.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (started)
    {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    else
    {
        Log(L"ScheduleCleanupDir: 启动清理进程失败");
    }
    SetEnvironmentVariableW(L"CIVRA_UPDATE_CLEANUP_DIR", nullptr);
}

// ---------------------------------------------------------------- 完整安装流程

struct InstallOptions
{
    std::wstring installDir;
    bool desktopShortcut = true;
    bool launchAfter = true;
};

// 快捷方式创建失败的数量：失败不阻断安装，但要把原因带回界面
int  g_shortcutFailures = 0;
std::wstring g_certDetail;

bool DoInstall(InstallOptions& opt, ProgressFn progress, std::wstring* error)
{
    Log(L"DoInstall: 开始，目标目录 = " + opt.installDir);

    const std::wstring payload = Join(ExeDir(), L"payload.dat");
    Log(L"DoInstall: payload = " + payload);
    if (!PathFileExistsW(payload.c_str()))
    {
        Log(L"DoInstall: payload.dat 不存在");
        *error = L"找不到安装数据 payload.dat。\r\n\r\n请把 CivraSetup.exe 与 payload.dat "
                 L"放在同一个文件夹后再运行。";
        return false;
    }

    bool isUpdate = false;
    if (!ReadPayloadKind(payload, &isUpdate, error)) return false;
    Log(std::wstring(L"DoInstall: 包类型 = ") +
        (isUpdate ? L"更新包（不带模型，保留旧模型）" : L"完整安装包"));

    if (progress) progress(0, isUpdate ? L"准备更新…" : L"准备安装…");

    KillRunningApp();

    std::wstring oldDir;
    const bool hasOldReg = ScopeReadString(g_scope, kUninstallKey,
                                           L"InstallLocation", &oldDir) && !oldDir.empty();

    if (isUpdate)
    {
        // 更新包不带模型：优先覆盖注册表记录的原安装目录，安装时保留旧模型
        if (hasOldReg && DirExists(oldDir) && AppInstalledAt(oldDir) &&
            _wcsicmp(oldDir.c_str(), opt.installDir.c_str()) != 0)
        {
            Log(L"DoInstall: 更新包改用旧安装目录 " + oldDir);
            opt.installDir = oldDir;
        }
        const bool targetInstalled = AppInstalledAt(opt.installDir);
        const InstalledState targetState = DetectInstalledState(g_scope, opt.installDir);
        Log(std::wstring(L"DoInstall: 目标目录已安装 = ") + (targetInstalled ? L"是" : L"否") +
            L"，检测状态 = " + (targetState.action == InstallAction::Update ? L"更新" :
                               targetState.action == InstallAction::Reinstall ? L"重新安装" : L"安装") +
            L"，已安装版本 = " + targetState.versionText);
        if (!targetInstalled)
        {
            Log(L"DoInstall: 更新包目标目录没有旧版本");
            *error = L"这个安装包是更新包（不含识别模型），只能用于更新已安装的旧版本。\r\n\r\n"
                     L"目标目录里没有找到旧版本的 Civra Pro，全新安装请使用完整安装包。";
            return false;
        }
        if (!DirHasGguf(Join(opt.installDir, L"resources\\models")) &&
            !DirHasGguf(Join(opt.installDir, L"models")))
        {
            Log(L"DoInstall: 更新包目标目录没有模型文件");
            *error = L"这个更新包不含识别模型，但目标目录里也没有找到旧版本的模型文件。\r\n\r\n"
                     L"请改用完整安装包重新安装。";
            return false;
        }
        if (progress) progress(0, L"清理旧版本（保留模型）…");
        Log(L"DoInstall: 更新安装，清理旧程序文件并保留 resources\\models");
        if (!RemoveTreeExceptModelsRetry(opt.installDir))
        {
            Log(L"DoInstall: 更新清理失败");
            *error = L"无法覆盖旧的安装目录（文件仍被占用）：\r\n" + opt.installDir +
                     L"\r\n\r\n请关闭所有 Civra Pro 窗口后重试。";
            return false;
        }
    }
    else
    {
        // 完整安装包：换目录安装时清掉旧版本；同目录覆盖安装则先清空旧目录
        if (hasOldReg && _wcsicmp(oldDir.c_str(), opt.installDir.c_str()) != 0)
        {
            if (progress) progress(0, L"清理旧版本…");
            RemoveTreeRetry(oldDir);
        }
        // 目录里已有新版或旧版 exe 都算「已安装」（旧版本装的是 Civra.exe）
        if (AppInstalledAt(opt.installDir))
        {
            if (progress) progress(0, L"清理旧版本…");
            Log(L"DoInstall: 覆盖安装，清理旧目录");
            if (!RemoveTreeRetry(opt.installDir))
            {
                Log(L"DoInstall: 旧目录清理失败");
                *error = L"无法覆盖旧的安装目录（文件仍被占用）：\r\n" + opt.installDir +
                         L"\r\n\r\n请关闭所有 Civra Pro 窗口后重试。";
                return false;
            }
        }
    }

    if (!MakeDirs(opt.installDir))
    {
        Log(L"DoInstall: 无法创建安装目录");
        *error = L"无法创建安装目录：\r\n" + opt.installDir +
                 L"\r\n\r\n请选择当前用户可写的位置（默认在 %LOCALAPPDATA%\\Programs 下）。";
        return false;
    }

    int files = 0;
    unsigned long long bytes = 0;
    Log(L"DoInstall: 开始解包");
    if (!ExtractPayload(payload, opt.installDir, progress, error, &bytes, &files))
    {
        Log(L"DoInstall: 解包失败 -> " + (error ? *error : std::wstring()));
        return false;
    }
    g_payloadBytes = bytes;
    Log(L"DoInstall: 解包完成，文件数 = " + std::to_wstring(files) +
        L"，字节数 = " + std::to_wstring(bytes));

    // 从旧版本（Civra.exe）升级：删掉旧名字的 exe / pri，避免新旧两份程序并存
    DeleteFileW(Join(opt.installDir, kLegacyAppExe).c_str());
    DeleteFileW(Join(opt.installDir, L"Civra.pri").c_str());

    if (progress) progress(100, L"写入卸载程序…");
    if (!DropUninstaller(opt.installDir, error))
    {
        Log(L"DoInstall: 卸载程序释放失败");
        return false;
    }

    const std::wstring exe  = Join(opt.installDir, kAppExe);
    const std::wstring unex = Join(opt.installDir, kUninstallerExe);

    if (progress) progress(100, L"安装代码签名证书…");
    const bool certInstalled = InstallCertificate(&g_certDetail);
    Log(L"DoInstall: 证书安装 " + std::wstring(certInstalled ? L"成功" : L"失败") +
        L" " + g_certDetail);

    if (progress) progress(100, L"创建快捷方式…");
    g_shortcutFailures = 0;
    const std::wstring programs = g_scope.programsDir.empty()
                                ? KnownFolderPath(FOLDERID_Programs) : g_scope.programsDir;
    if (!programs.empty())
    {
        const std::wstring group = Join(programs, kStartMenuGroup);
        // 从旧版本升级：先删掉旧名字的快捷方式，避免留下指向已不存在文件的死链接
        DeleteFileW(Join(group, L"Civra.lnk").c_str());
        DeleteFileW(Join(group, L"卸载 Civra.lnk").c_str());
        if (!CreateShortcut(Join(group, L"Civra Pro.lnk"), exe, opt.installDir, APP_NAME, exe))
            ++g_shortcutFailures;
        if (!CreateShortcut(Join(group, L"卸载 Civra Pro.lnk"), unex, opt.installDir,
                            L"卸载 Civra Pro", unex))
            ++g_shortcutFailures;
    }
    else
    {
        Log(L"DoInstall: 拿不到开始菜单目录，跳过开始菜单快捷方式");
        ++g_shortcutFailures;
    }
    if (opt.desktopShortcut)
    {
        const std::wstring desktop = g_scope.desktopDir.empty()
                                   ? KnownFolderPath(FOLDERID_Desktop) : g_scope.desktopDir;
        if (!desktop.empty())
        {
            DeleteFileW(Join(desktop, L"Civra.lnk").c_str());
            if (!CreateShortcut(Join(desktop, L"Civra Pro.lnk"), exe, opt.installDir, APP_NAME, exe))
                ++g_shortcutFailures;
        }
        else
        {
            Log(L"DoInstall: 拿不到桌面目录，跳过桌面快捷方式");
            ++g_shortcutFailures;
        }
    }

    if (progress) progress(100, L"登记到「已安装的应用」…");
    WriteUninstallEntry(opt.installDir);
    if (!RefreshAutoStartPath(opt.installDir))
        Log(L"DoInstall: 开机自启动的路径没能跟着更新（详见上一行）");
    Log(L"DoInstall: 注册表已写入");

    if (progress) progress(100, L"安装完成");
    Log(L"DoInstall: 全部完成");
    return true;
}

} // namespace

// ---------------------------------------------------------------- 界面

namespace {

const wchar_t* kClassName = L"CivraSetupWindow";

enum : UINT
{
    WM_APP_PROGRESS = WM_APP + 1,
    WM_APP_DONE     = WM_APP + 2,

    IDC_BROWSE      = 1001,
    IDC_CHK_DESKTOP = 1002,
    IDC_CHK_LAUNCH  = 1003,
    IDC_EDIT_PATH   = 1004,
};

// ---------------------------------------------------------------- 单实例
//
// 同一个登录会话里只允许跑一个安装程序：两个实例会同时往同一个安装目录解包
// 同一批文件，互相覆盖写到一半的文件，最后装出来的程序是坏的，而且谁都不报错。
// 用「会话内命名互斥体」（Local\）：另一个用户会话装的是各自的
// %LOCALAPPDATA%，本来就不冲突，不需要拦。
// 互斥体句柄故意不关：进程退出时由系统释放，天然不会留下"上次崩溃卡死"的残留。
HANDLE g_singleInstance = nullptr;
bool   g_singleInstanceWindowFound = false;   // 已有实例是否有可见窗口（决定要不要弹提示）

bool AcquireSingleInstance()
{
    g_singleInstance = CreateMutexW(nullptr, FALSE, L"Local\\CivraProSetup_SingleInstance");
    if (!g_singleInstance) return true;                 // 极少见的创建失败：别因此挡住安装
    if (GetLastError() != ERROR_ALREADY_EXISTS) return true;

    // 已有实例：把它的窗口叫到前台，用户一眼就能看到「已经开了一个」
    HWND existing = FindWindowW(kClassName, nullptr);
    if (existing)
    {
        g_singleInstanceWindowFound = true;
        ShowWindow(existing, SW_RESTORE);
        SetForegroundWindow(existing);
        Log(L"AcquireSingleInstance: 已有安装程序在运行，已切到它的窗口");
    }
    else
    {
        Log(L"AcquireSingleInstance: 已有安装程序在运行（没有可见窗口）");
    }
    return false;
}

struct UiState
{
    std::wstring   installDir;
    InstallOptions opt;

    HFONT font      = nullptr;
    HFONT fontTitle = nullptr;

    HWND hwnd       = nullptr;
    HWND editPath   = nullptr;
    HWND btnBrowse  = nullptr;
    HWND chkDesktop = nullptr;
    HWND chkLaunch  = nullptr;
    HWND progress   = nullptr;
    HWND status     = nullptr;
    HWND btnOk      = nullptr;
    HWND btnCancel  = nullptr;

    bool installing = false;
    bool finished   = false;
    InstallAction action = InstallAction::Install;   // 当前检测到的安装动作（安装/更新/重新安装）
};

UiState g_ui;

const wchar_t* ActionLabel(InstallAction a)
{
    switch (a)
    {
    case InstallAction::Update:    return L"更新";
    case InstallAction::Reinstall: return L"重新安装";
    default:                       return L"安装";
    }
}

std::wstring StateStatusText(const InstalledState& st)
{
    switch (st.action)
    {
    case InstallAction::Update:
        if (!st.versionText.empty())
            return L"检测到旧版本 " + st.versionText + L"，将更新到 " + VersionDisplay() + L"。";
        return L"检测到已安装的旧版本，将更新到 " + VersionDisplay() + L"。";
    case InstallAction::Reinstall:
        if (!st.versionText.empty())
            return L"已安装 " + st.versionText + L"，将重新安装 " + VersionDisplay() + L"。";
        return L"已安装当前或更新版本，将重新安装 " + VersionDisplay() + L"。";
    default:
        return L"未检测到已安装的 Civra Pro，将安装 " + VersionDisplay() + L"。";
    }
}

int Scale(HWND hwnd, int v)
{
    UINT dpi = GetDpiForWindow(hwnd);
    if (dpi == 0) dpi = 96;
    return MulDiv(v, (int)dpi, 96);
}

void SetStatus(const std::wstring& text)
{
    if (g_ui.status) SetWindowTextW(g_ui.status, text.c_str());
}

// 根据当前安装路径重新检测状态：未安装 -> 安装；旧版本 -> 更新；当前/更新版本 -> 重新安装
void RefreshActionState(HWND hwnd)
{
    if (g_ui.installing || g_ui.finished) return;
    wchar_t buf[MAX_PATH * 2] = {};
    if (g_ui.editPath) GetWindowTextW(g_ui.editPath, buf, ARRAYSIZE(buf));
    std::wstring dir = CleanPath(buf);
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    if (dir.empty()) dir = DefaultInstallDir();

    const InstalledState st = DetectInstalledState(g_scope, dir);
    g_ui.action = st.action;
    if (g_ui.btnOk) SetWindowTextW(g_ui.btnOk, ActionLabel(st.action));
    if (g_ui.status && !g_ui.installing && !g_ui.finished)
        SetStatus(StateStatusText(st));
}

// 进度回调在工作线程里，只能 Post 给界面线程处理
void ProgressFromWorker(int percent, const std::wstring& status)
{
    if (g_ui.hwnd)
        PostMessageW(g_ui.hwnd, WM_APP_PROGRESS, (WPARAM)percent, (LPARAM)new std::wstring(status));
}

DWORD WINAPI InstallThread(LPVOID param)
{
    // 新线程必须自己初始化 COM：CreateShortcut 里的 CoCreateInstance(CLSID_ShellLink)
    // 不初始化就会返回 CO_E_NOTINITIALIZED(0x800401F0)，现象是「安装成功但没有快捷方式」。
    // /S 静默安装走的是主线程（wWinMain 里已 CoInitializeEx），所以只有界面安装会中招。
    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    InstallOptions* opt = (InstallOptions*)param;
    std::wstring error;
    const bool ok = DoInstall(*opt, ProgressFromWorker, &error);
    if (ok) PostMessageW(g_ui.hwnd, WM_APP_DONE, 1, 0);
    else    PostMessageW(g_ui.hwnd, WM_APP_DONE, 0, (LPARAM)new std::wstring(error));

    if (SUCCEEDED(hrCo)) CoUninitialize();
    return 0;
}

void PickFolder(HWND hwnd)
{
    BROWSEINFOW bi = {};
    bi.hwndOwner = hwnd;
    bi.lpszTitle = L"选择 Civra Pro 的安装位置";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;

    wchar_t path[MAX_PATH] = {};
    if (SHGetPathFromIDListW(pidl, path))
    {
        std::wstring dir = path;
        // 用户多半选的是父目录，自动补一层 Civra，避免把一堆文件倒进 Programs 根
        if (BaseName(dir) != L"Civra") dir = Join(dir, L"Civra");
        g_ui.installDir = dir;
        SetWindowTextW(g_ui.editPath, dir.c_str());
        RefreshActionState(hwnd);
    }
    CoTaskMemFree(pidl);
}

void StartInstall(HWND hwnd)
{
    if (g_ui.installing || g_ui.finished) return;

    wchar_t buf[MAX_PATH] = {};
    GetWindowTextW(g_ui.editPath, buf, ARRAYSIZE(buf));
    std::wstring dir = CleanPath(buf);
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    if (dir.empty())
    {
        MessageBoxW(hwnd, L"请先选择安装位置。", L"安装 Civra Pro", MB_ICONWARNING | MB_OK);
        return;
    }

    g_ui.installDir     = dir;
    g_ui.opt.installDir = dir;
    g_ui.opt.desktopShortcut = SendMessageW(g_ui.chkDesktop, BM_GETCHECK, 0, 0) == BST_CHECKED;
    g_ui.opt.launchAfter     = SendMessageW(g_ui.chkLaunch,  BM_GETCHECK, 0, 0) == BST_CHECKED;

    g_ui.installing = true;
    EnableWindow(g_ui.editPath, FALSE);
    EnableWindow(g_ui.btnBrowse, FALSE);
    EnableWindow(g_ui.chkDesktop, FALSE);
    EnableWindow(g_ui.chkLaunch, FALSE);
    EnableWindow(g_ui.btnOk, FALSE);
    // 解包过程中点「取消」本来也不响应（见 IDCANCEL 分支），干脆按真实状态显示成禁用
    EnableWindow(g_ui.btnCancel, FALSE);
    SetStatus(std::wstring(L"开始") + ActionLabel(g_ui.action) + L"…");

    HANDLE t = CreateThread(nullptr, 0, InstallThread, &g_ui.opt, 0, nullptr);
    if (t) CloseHandle(t);
    else
    {
        g_ui.installing = false;
        MessageBoxW(hwnd, L"无法创建安装线程。", L"安装 Civra Pro", MB_ICONERROR | MB_OK);
    }
}

// 安装程序以管理员身份运行；直接把 Civra Pro.exe 拉起来会继承提权令牌，
// 所以交给 explorer.exe 打开，让它以登录用户的普通权限启动。
void LaunchInstalledApp()
{
    if (!g_ui.opt.launchAfter) return;

    const std::wstring exe = Join(g_ui.opt.installDir, kAppExe);
    if (!PathFileExistsW(exe.c_str())) return;

    const std::wstring args = L"\"" + exe + L"\"";
    const HINSTANCE r = ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(),
                                      g_ui.opt.installDir.c_str(), SW_SHOWNORMAL);
    if ((INT_PTR)r <= 32)
    {
        // explorer 不可用时退回直接启动
        ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr,
                      g_ui.opt.installDir.c_str(), SW_SHOWNORMAL);
    }
}

// 完成页离开的唯一动作：按「完成后打开」的勾选决定要不要拉起主程序，然后关窗口。
// 点「完成」、按回车、点窗口的 × 都走这里，行为保持一致。
void FinishAndClose(HWND hwnd)
{
    ScheduleCleanupDir();
    LaunchInstalledApp();
    DestroyWindow(hwnd);
}

void OnDone(HWND hwnd, bool ok, std::wstring* error)
{
    g_ui.installing = false;

    if (ok)
    {
        g_ui.finished = true;
        SendMessageW(g_ui.progress, PBM_SETPOS, 100, 0);

        std::wstring status = std::wstring(ActionLabel(g_ui.action)) +
                            (g_ui.opt.launchAfter
                            ? L"完成。点「完成」后打开 Civra Pro。"
                            : L"完成。");
        if (g_certStores == 0)
            status += L"（证书没装上：请右键安装程序「以管理员身份运行」后重试）";
        else if (g_certStores < g_certTargets)
            status += L"（证书只写入了部分存储，详见 %TEMP%\\CivraSetup.log）";
        if (g_shortcutFailures > 0)
            status += L"（有 " + std::to_wstring(g_shortcutFailures) + L" 个快捷方式未能创建，详见日志）";
        SetStatus(status);

        SetWindowTextW(g_ui.btnOk, L"完成");
        EnableWindow(g_ui.btnOk, TRUE);
        SetFocus(g_ui.btnOk);

        // 装完了：所有选项都已落盘，全部保持锁定
        // 只剩「完成」一个出口：取消按钮变灰（ESC 也按同样规则忽略）
        EnableWindow(g_ui.btnCancel, FALSE);
    }
    else
    {
        const std::wstring msg = error ? *error : L"安装失败。";
        SetStatus(std::wstring(ActionLabel(g_ui.action)) + L"失败，详见提示对话框。");
        MessageBoxW(hwnd, msg.c_str(), L"安装 Civra Pro", MB_ICONERROR | MB_OK);

        EnableWindow(g_ui.editPath, TRUE);
        EnableWindow(g_ui.btnBrowse, TRUE);
        EnableWindow(g_ui.chkDesktop, TRUE);
        EnableWindow(g_ui.chkLaunch, TRUE);
        EnableWindow(g_ui.btnOk, TRUE);
        EnableWindow(g_ui.btnCancel, TRUE);     // 失败了还能取消退出
        SendMessageW(g_ui.progress, PBM_SETPOS, 0, 0);
    }
    delete error;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
    {
        g_ui.hwnd = hwnd;
        const int pad = Scale(hwnd, 20);
        const int W   = Scale(hwnd, 560);

        g_ui.font      = CreateFontW(-Scale(hwnd, 15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
        g_ui.fontTitle = CreateFontW(-Scale(hwnd, 22), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");

        HWND title = CreateWindowExW(0, L"STATIC", L"Civra Pro 安装程序",
                                     WS_CHILD | WS_VISIBLE | SS_LEFT,
                                     pad, pad, W - pad * 2, Scale(hwnd, 30), hwnd, nullptr, nullptr, nullptr);
        SendMessageW(title, WM_SETFONT, (WPARAM)g_ui.fontTitle, TRUE);

        HWND hint = CreateWindowExW(0, L"STATIC",
                                    L"安装完成后可在「设置 → 应用 → 已安装的应用」中找到并卸载。",
                                    WS_CHILD | WS_VISIBLE | SS_LEFT,
                                    pad, pad + Scale(hwnd, 34), W - pad * 2, Scale(hwnd, 20),
                                    hwnd, nullptr, nullptr, nullptr);
        SendMessageW(hint, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        HWND lbl = CreateWindowExW(0, L"STATIC", L"安装位置：",
                                   WS_CHILD | WS_VISIBLE | SS_LEFT,
                                   pad, pad + Scale(hwnd, 66), W - pad * 2, Scale(hwnd, 20),
                                   hwnd, nullptr, nullptr, nullptr);
        SendMessageW(lbl, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        g_ui.editPath = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", g_ui.installDir.c_str(),
                                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                        pad, pad + Scale(hwnd, 88), W - pad * 2 - Scale(hwnd, 92),
                                        Scale(hwnd, 26), hwnd, (HMENU)IDC_EDIT_PATH, nullptr, nullptr);
        SendMessageW(g_ui.editPath, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        g_ui.btnBrowse = CreateWindowExW(0, L"BUTTON", L"浏览…",
                                         WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                         pad + W - pad * 2 - Scale(hwnd, 84), pad + Scale(hwnd, 88),
                                         Scale(hwnd, 84), Scale(hwnd, 26),
                                         hwnd, (HMENU)IDC_BROWSE, nullptr, nullptr);
        SendMessageW(g_ui.btnBrowse, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        g_ui.chkDesktop = CreateWindowExW(0, L"BUTTON", L"创建桌面快捷方式",
                                          WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                          pad, pad + Scale(hwnd, 124), W - pad * 2, Scale(hwnd, 22),
                                          hwnd, (HMENU)IDC_CHK_DESKTOP, nullptr, nullptr);
        SendMessageW(g_ui.chkDesktop, BM_SETCHECK, BST_CHECKED, 0);
        SendMessageW(g_ui.chkDesktop, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        // 开机自启动不放在这里：主程序第一次关窗口时会问用户，之后在设置页里改，
        // 与 Windows「设置 → 应用 → 启动」是同一项，安装程序里再摆一个开关只会互相打脸。
        g_ui.chkLaunch = CreateWindowExW(0, L"BUTTON", L"完成后打开 Civra Pro",
                                         WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                         pad, pad + Scale(hwnd, 150), W - pad * 2, Scale(hwnd, 22),
                                         hwnd, (HMENU)IDC_CHK_LAUNCH, nullptr, nullptr);
        SendMessageW(g_ui.chkLaunch, BM_SETCHECK, BST_CHECKED, 0);
        SendMessageW(g_ui.chkLaunch, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        g_ui.progress = CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
                                        WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
                                        pad, pad + Scale(hwnd, 184), W - pad * 2, Scale(hwnd, 14),
                                        hwnd, nullptr, nullptr, nullptr);
        SendMessageW(g_ui.progress, PBM_SETRANGE32, 0, 100);

        g_ui.status = CreateWindowExW(0, L"STATIC", L"",
                                      WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS,
                                      pad, pad + Scale(hwnd, 204), W - pad * 2, Scale(hwnd, 20),
                                      hwnd, nullptr, nullptr, nullptr);
        SendMessageW(g_ui.status, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        const int btnW = Scale(hwnd, 100), btnH = Scale(hwnd, 32);
        const int btnY = pad + Scale(hwnd, 236);
        g_ui.btnOk = CreateWindowExW(0, L"BUTTON", L"安装",
                                     WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                     W - pad - btnW, btnY, btnW, btnH,
                                     hwnd, (HMENU)IDOK, nullptr, nullptr);
        g_ui.btnCancel = CreateWindowExW(0, L"BUTTON", L"取消",
                                         WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                         W - pad - btnW * 2 - Scale(hwnd, 10), btnY, btnW, btnH,
                                         hwnd, (HMENU)IDCANCEL, nullptr, nullptr);
        SendMessageW(g_ui.btnOk, WM_SETFONT, (WPARAM)g_ui.font, TRUE);
        SendMessageW(g_ui.btnCancel, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        HICON icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP_ICON));
        if (icon)
        {
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)icon);
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)icon);
        }
        RefreshActionState(hwnd);
        return 0;
    }
    case WM_APP_PROGRESS:
    {
        SendMessageW(g_ui.progress, PBM_SETPOS, (WPARAM)wp, 0);
        std::wstring* s = (std::wstring*)lp;
        if (s) { SetStatus(*s); delete s; }
        return 0;
    }
    case WM_APP_DONE:
        OnDone(hwnd, wp != 0, (std::wstring*)lp);
        return 0;
    case WM_COMMAND:
    {
        const int id = LOWORD(wp);
        if (id == IDC_EDIT_PATH && HIWORD(wp) == EN_CHANGE)
        {
            RefreshActionState(hwnd);
            return 0;
        }
        if (id == IDOK)
        {
            if (g_ui.finished) FinishAndClose(hwnd);     // 「完成」= 落盘 + 按勾选打开主程序
            else               StartInstall(hwnd);
            return 0;
        }
        if (id == IDCANCEL)
        {
            // 装完只有「完成」能走；取消按钮已是禁用态，ESC 也按同一规则忽略
            if (!g_ui.installing && !g_ui.finished) DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDC_BROWSE) { PickFolder(hwnd); return 0; }
        return 0;
    }
    case WM_CLOSE:
        if (g_ui.installing) return 0;
        if (g_ui.finished) FinishAndClose(hwnd);         // 装完后点 × 与点「完成」等价
        else DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (g_ui.font) DeleteObject(g_ui.font);
        if (g_ui.fontTitle) DeleteObject(g_ui.fontTitle);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int ShowUi()
{
    HINSTANCE inst = GetModuleHandleW(nullptr);

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = kClassName;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP_ICON));
    RegisterClassExW(&wc);

    RECT rc = { 0, 0, 560, 290 };
    UINT dpi = GetDpiForSystem();
    if (dpi == 0) dpi = 96;
    rc.right  = MulDiv(rc.right,  (int)dpi, 96);
    rc.bottom = MulDiv(rc.bottom, (int)dpi, 96);
    AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0);

    HWND hwnd = CreateWindowExW(0, kClassName, L"Civra Pro 安装程序",
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                                CW_USEDEFAULT, CW_USEDEFAULT,
                                rc.right - rc.left, rc.bottom - rc.top,
                                nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (!IsDialogMessageW(hwnd, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return 0;
}

// 静默安装：不建窗口，失败时返回非 0
// 静默模式不能弹模态框（会卡住脚本/部署工具），错误写进 %TEMP%\CivraSetup.log
int RunSilent(const std::wstring& dir, bool desktop)
{
    InstallOptions opt;
    opt.installDir = CleanPath(dir);          // 再兜一次底，防止尾随空格/引号
    while (!opt.installDir.empty() &&
           (opt.installDir.back() == L'\\' || opt.installDir.back() == L'/'))
        opt.installDir.pop_back();
    opt.desktopShortcut = desktop;
    opt.launchAfter = false;
    // 开机自启动不在这里设：脚本装完后第一次跑程序时，程序自己会问用户

    Log(L"RunSilent: installDir = [" + opt.installDir + L"]");

    std::wstring error;
    if (!DoInstall(opt, nullptr, &error))
    {
        Log(L"RunSilent: 安装失败 -> " + error);
        return 2;
    }
    ScheduleCleanupDir();
    Log(L"RunSilent: 安装成功");
    return 0;
}

} // namespace

// ---------------------------------------------------------------- 入口

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    std::wstring cmdline = GetCommandLineW();
    Log(L"wWinMain: cmdline = " + cmdline);
    Log(L"wWinMain: exeDir = " + ExeDir());

    // 应用内更新传入的临时 update 目录（仅在安装成功后清理）
    const std::wstring cleanupArg = ParseArgValue(cmdline, L"/CleanupDir=");
    if (!cleanupArg.empty())
    {
        if (IsSafeCleanupDir(cleanupArg))
        {
            g_cleanupDir = cleanupArg;
            while (!g_cleanupDir.empty() && (g_cleanupDir.back() == L'\\' || g_cleanupDir.back() == L'/'))
                g_cleanupDir.pop_back();
            Log(L"wWinMain: cleanupDir = " + g_cleanupDir);
        }
        else
        {
            Log(L"wWinMain: 忽略不安全的 cleanupDir = " + cleanupArg);
        }
    }

    const bool silent = cmdline.find(L"/S") != std::wstring::npos ||
                        cmdline.find(L"/s") != std::wstring::npos;

    // 单实例：已经开着一个安装程序就直接退出，不再干一遍活。
    // 静默安装（/S）也不允许并发 —— 脚本重复触发时用非 0 退出码告诉它「这次没装」。
    if (!AcquireSingleInstance())
    {
        // 已有实例但找不到它的窗口（例如它正在静默安装）：不弹窗，用户会以为自己双击没反应
        if (!silent && !g_singleInstanceWindowFound)
            MessageBoxW(nullptr,
                        L"安装程序已经在运行，请先完成或关闭当前的安装窗口。",
                        L"安装 Civra Pro", MB_ICONINFORMATION | MB_OK);
        Log(L"wWinMain: 已有安装程序在运行，本次退出");
        CoUninitialize();
        return 3;
    }

    // 提权后可能属于另一个管理员账户，先定位真正登录的用户
    g_scope = ResolveUserScope();
    Log(L"wWinMain: 交互用户 SID = " + g_scope.sid +
        L"，跨账户提权 = " + std::wstring(g_scope.otherUser ? L"是" : L"否"));

    std::wstring installDir = ReadInstallLocation(g_scope);
    if (installDir.empty() || !DirExists(installDir)) installDir = DefaultInstallDir();

    if (silent)
    {
        // 支持 /D=路径（Inno 风格），也支持 nsis 风格 /D=C:\xx
        const size_t p = cmdline.find(L"/D=");
        if (p != std::wstring::npos)
        {
            installDir = CleanPath(cmdline.substr(p + 3));
        }
        else
        {
            const size_t p2 = cmdline.find(L"/d=");
            if (p2 != std::wstring::npos) installDir = CleanPath(cmdline.substr(p2 + 3));
        }
        while (!installDir.empty() && (installDir.back() == L'\\' || installDir.back() == L'/'))
            installDir.pop_back();
        if (installDir.empty()) installDir = DefaultInstallDir();

        const int rc = RunSilent(installDir, true);
        CoUninitialize();
        return rc;
    }

    g_ui.installDir = installDir;
    const int rc = ShowUi();
    CoUninitialize();
    return rc;
}
