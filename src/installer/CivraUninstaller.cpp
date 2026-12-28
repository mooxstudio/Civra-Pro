// CivraUninstaller.cpp —— Civra 独立卸载程序
//
// 由安装程序复制到安装目录（CivraUninstall.exe），并登记到
// HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\Civra，
// 因此「设置 → 应用 → 已安装的应用」里的卸载按钮就是本程序。
//
// 命令行：
//   无参数       图形确认界面（默认）
//   /S           静默卸载（QuietUninstallString 用）
//   --run <目录> <父进程PID>   内部用：从 %TEMP% 的副本里执行真正的删除
//
// 为什么要绕一趟 %TEMP%：Windows 不允许删除正在运行的 exe，
// 而卸载程序自己就在待删除的安装目录里。所以先把自己复制到 %TEMP%、
// 由副本等父进程退出后再删整个目录，最后让 cmd 删掉副本自身。

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <wincrypt.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "installer_common.h"
#include "resource_ids.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "crypt32.lib")

using namespace civra;

namespace {

// 卸载程序同样以管理员身份运行，UAC 可能落在另一个管理员账户上；
// 所有用户级清理（注册表 / 快捷方式）都要落到真正登录的那个用户。
UserScope g_scope;

// ---------------------------------------------------------------- 调试日志
//
// 静默卸载（/S）没有界面可看，固定往 %TEMP%\CivraUninstall.log 追加一行。
void Log(const std::wstring& line)
{
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(ARRAYSIZE(tmp), tmp);
    const std::wstring path = Join(tmp, L"CivraUninstall.log");

    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t stamp[40] = {};
    swprintf_s(stamp, L"[%04d-%02d-%02d %02d:%02d:%02d] ",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    const std::wstring out = std::wstring(stamp) + line + L"\r\n";

    const int n = WideCharToMultiByte(CP_UTF8, 0, out.c_str(), (int)out.size(),
                                      nullptr, 0, nullptr, nullptr);
    std::string utf8((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, out.c_str(), (int)out.size(), &utf8[0], n, nullptr, nullptr);

    DWORD written = 0;
    WriteFile(f, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
    CloseHandle(f);
}

// ---------------------------------------------------------------- 基础工具

std::wstring ExePath()
{
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    return std::wstring(buf, n);
}

std::wstring DirName(const std::wstring& p)
{
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(0, pos);
}

std::wstring BaseName(const std::wstring& p)
{
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

std::wstring KnownFolder(REFKNOWNFOLDERID id)
{
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) r = p;
    if (p) CoTaskMemFree(p);
    return r;
}

// 递归删除目录（只读属性也清掉）。返回是否删干净。
bool RemoveTree(const std::wstring& dir)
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

bool FileExists(const std::wstring& p)
{
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// 删单个文件：资源管理器偶尔会短暂占用 .lnk（链接跟踪），重试几次更稳。
bool DeleteFileRetry(const std::wstring& path, int attempts = 10)
{
    for (int i = 0; i < attempts; ++i)
    {
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(path.c_str())) return true;
        if (!FileExists(path)) return true;
        Sleep(150);
    }
    return !FileExists(path);
}

// 删目录树：同上，带重试。
bool RemoveTreeRetry(const std::wstring& dir, int attempts = 10)
{
    for (int i = 0; i < attempts; ++i)
    {
        if (RemoveTree(dir)) return true;
        Sleep(150);
    }
    return !DirExists(dir);
}

// 结束所有同名进程（Civra Pro.exe，以及旧版本的 Civra.exe），避免卸载时文件被占用。
void KillProcessesByName(const wchar_t* exeName)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    std::vector<DWORD> pids;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe))
    {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0 && pe.th32ProcessID != GetCurrentProcessId())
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
}

// 等父进程退出（父进程就是刚按下"卸载"的那个 CivraUninstall.exe）
void WaitForProcessExit(DWORD pid, DWORD timeoutMs)
{
    if (pid == 0) return;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return;
    WaitForSingleObject(h, timeoutMs);
    CloseHandle(h);
}

// ---------------------------------------------------------------- 注册表清理

void DeleteRegTree(HKEY root, const wchar_t* sub)
{
    // RegDeleteTree 需要 Vista+；老系统上退化为 SHDeleteKey
    if (RegDeleteTreeW(root, sub) != ERROR_SUCCESS) SHDeleteKeyW(root, sub);
}

void CleanRegistry()
{
    ScopeDeleteTree(g_scope, kUninstallKey);
    ScopeDeleteTree(g_scope, kAppPathsKey);
    ScopeDeleteTree(g_scope, kLegacyAppPathsKey);   // 旧版本名（Civra.exe）
    ScopeDeleteTree(g_scope, L"Software\\civra");
    // 开机自启动：只删自己那一个值，Run 键本身是系统的，不能整键删。
    // StartupApproved 里的禁用标记也一起清掉，不然重装后还会显示成「已禁用」。
    ScopeDeleteValue(g_scope, kRunKey, kAutoStartValueName);
    ScopeDeleteValue(g_scope, kStartupApprovedKey, kAutoStartValueName);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

// ---------------------------------------------------------------- 证书清理

// 安装时把内嵌证书（资源 101 = IDR_CERT）写进了本机 Root / TrustedPublisher；
// 卸载时按内嵌的那一份比对删除，免得软件都卸了、系统里还留着「受信任的发布者 civra」。
// 需要管理员权限（manifest 已声明）；失败只记日志，不阻断卸载。
int DeleteCertificate()
{
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_CERT), RT_RCDATA);
    if (!res) { Log(L"证书清理: 卸载程序里没有证书资源"); return 0; }

    const DWORD size = SizeofResource(nullptr, res);
    HGLOBAL mem = LoadResource(nullptr, res);
    const BYTE* data = mem ? (const BYTE*)LockResource(mem) : nullptr;
    if (!data || size == 0) { Log(L"证书清理: 证书资源读取失败"); return 0; }

    PCCERT_CONTEXT target = CertCreateCertificateContext(
        X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, data, size);
    if (!target) { Log(L"证书清理: 证书解析失败"); return 0; }

    struct Target { const wchar_t* store; const wchar_t* label; };
    const Target targets[] = {
        { L"Root",             L"本机\\Root" },
        { L"TrustedPublisher", L"本机\\TrustedPublisher" },
    };

    int removed = 0;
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

        PCCERT_CONTEXT found = CertFindCertificateInStore(
            store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0,
            CERT_FIND_EXISTING, target, nullptr);
        if (found)
        {
            // 无论成功失败，CertDeleteCertificateFromStore 都会释放 found
            if (CertDeleteCertificateFromStore(found)) ++removed;
            else failed += std::wstring(L"删除失败 ") + t.label + L"; ";
        }
        CertCloseStore(store, 0);
    }

    CertFreeCertificateContext(target);

    Log(L"证书清理: 已删除 " + std::to_wstring(removed) + L"/" + std::to_wstring(ARRAYSIZE(targets)) +
        (failed.empty() ? L"" : L"，" + failed));
    return removed;
}

// ---------------------------------------------------------------- 快捷方式

void DeleteShortcuts()
{
    const std::wstring startMenu = g_scope.programsDir.empty()
                                 ? KnownFolder(FOLDERID_Programs) : g_scope.programsDir;
    if (!startMenu.empty())
    {
        const std::wstring groupDir = Join(startMenu, kStartMenuGroup);
        RemoveTreeRetry(groupDir);                                          // 整个开始菜单分组
        DeleteFileRetry(Join(startMenu, L"Civra Pro.lnk"));                 // 老版本可能直接放在 Programs 根下
        DeleteFileRetry(Join(startMenu, L"Civra.lnk"));                     // 更早的版本名
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, startMenu.c_str(), nullptr);
    }

    const std::wstring desktop = g_scope.desktopDir.empty()
                               ? KnownFolder(FOLDERID_Desktop) : g_scope.desktopDir;
    if (!desktop.empty())
    {
        DeleteFileRetry(Join(desktop, L"Civra Pro.lnk"));
        DeleteFileRetry(Join(desktop, L"卸载 Civra Pro.lnk"));
        DeleteFileRetry(Join(desktop, L"Civra.lnk"));                   // 旧版本名
        DeleteFileRetry(Join(desktop, L"卸载 Civra.lnk"));
    }

    const std::wstring pubDesktop = KnownFolder(FOLDERID_PublicDesktop);
    if (!pubDesktop.empty())
    {
        DeleteFileRetry(Join(pubDesktop, L"Civra Pro.lnk"));
        DeleteFileRetry(Join(pubDesktop, L"Civra.lnk"));
    }
}

// ---------------------------------------------------------------- 真正的删除

// 删除安装目录（带重试：刚被 Terminate 的进程句柄释放有延迟）
bool RemoveInstallDir(const std::wstring& dir)
{
    for (int i = 0; i < 20; ++i)
    {
        if (RemoveTree(dir)) return true;
        Sleep(250);
    }
    return !DirExists(dir);
}

int RunCleanup(const std::wstring& installDir, DWORD parentPid)
{
    WaitForProcessExit(parentPid, 30000);

    KillProcessesByName(kAppExe);
    KillProcessesByName(kLegacyAppExe);
    Sleep(300);
    KillProcessesByName(L"CivraUninstall.exe");

    // 本进程自己就在 installDir 里跑（副本情况除外），先把自己挪出去是不可能的，
    // 所以顺序是：删内容 → 删快捷方式/注册表 → 删目录（自己这个 exe 会失败）→
    // 最后交给 cmd 延时删除残留的 exe 与空目录。
    const std::wstring self = ExePath();
    const bool selfInsideTarget =
        _wcsnicmp(self.c_str(), installDir.c_str(), installDir.size()) == 0;

    std::wstring selfTemp;
    if (selfInsideTarget)
    {
        // 从安装目录直接执行（例如用户手工双击）：先复制到 %TEMP% 再重来
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(ARRAYSIZE(tmp), tmp);
        selfTemp = Join(tmp, L"CivraUninstall_copy.exe");
        CopyFileW(self.c_str(), selfTemp.c_str(), FALSE);

        std::wstring cmd = L"\"" + selfTemp + L"\" --run \"" + installDir + L"\" 0";
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return 0;   // 让出控制权，副本继续删
        }
    }

    DeleteShortcuts();
    CleanRegistry();
    DeleteCertificate();

    RemoveInstallDir(installDir);

    // 自己（%TEMP% 副本）自删
    if (!selfTemp.empty() || selfInsideTarget == false)
    {
        // 用 ping 代替 timeout：timeout 在某些没有控制台的场景下会立即返回
        std::wstring cmd = L"cmd.exe /c ping -n 3 127.0.0.1 >nul & del /f /q \"" + self + L"\"";
        STARTUPINFOW si = { sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = {};
        if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    return 0;
}

// ---------------------------------------------------------------- 命令行解析

bool HasArg(const std::wstring& cmdline, const wchar_t* a)
{
    return cmdline.find(a) != std::wstring::npos;
}

} // namespace

// ---------------------------------------------------------------- Win32 界面

namespace {

const wchar_t* kClassName = L"CivraUninstallerWindow";

struct UiState
{
    std::wstring installDir;
    HFONT        font      = nullptr;
    HFONT        fontTitle = nullptr;
    HWND         btnOk     = nullptr;
    HWND         btnCancel = nullptr;
    HWND         status    = nullptr;
    bool         busy      = false;
};

UiState g_ui;

int Scale(HWND hwnd, int v)
{
    UINT dpi = GetDpiForWindow(hwnd);   // Win10 1607+ 必有
    if (dpi == 0) dpi = 96;
    return MulDiv(v, (int)dpi, 96);
}

// 把窗口自身复制到 %TEMP% 并以 --run 继续，然后立即退出（见文件头注释）
bool RelaunchFromTemp(const std::wstring& installDir)
{
    const std::wstring self = ExePath();
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(ARRAYSIZE(tmp), tmp);

    wchar_t name[64] = {};
    swprintf_s(name, L"CivraUninstall_%lu.exe", (unsigned long)GetCurrentProcessId());
    const std::wstring copy = Join(tmp, name);

    if (!CopyFileW(self.c_str(), copy.c_str(), FALSE)) return false;

    wchar_t cmd[2048] = {};
    swprintf_s(cmd, L"\"%s\" --run \"%s\" %lu",
               copy.c_str(), installDir.c_str(), (unsigned long)GetCurrentProcessId());

    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void DoUninstall(HWND hwnd)
{
    if (g_ui.busy) return;
    g_ui.busy = true;
    EnableWindow(g_ui.btnOk, FALSE);
    EnableWindow(g_ui.btnCancel, FALSE);
    SetWindowTextW(g_ui.status, L"正在卸载，请稍候……");
    UpdateWindow(g_ui.status);

    if (!RelaunchFromTemp(g_ui.installDir))
    {
        // 复制/启动失败（极少见）：干脆就地删，留下的 exe 由用户手动删
        KillProcessesByName(kAppExe);
        KillProcessesByName(kLegacyAppExe);
        Sleep(300);
        DeleteShortcuts();
        CleanRegistry();
        DeleteCertificate();
        RemoveTree(g_ui.installDir);
        MessageBoxW(hwnd, L"卸载已完成，但安装目录中的 CivraUninstall.exe 需要手动删除。",
                    L"卸载 Civra Pro", MB_ICONINFORMATION | MB_OK);
    }
    DestroyWindow(hwnd);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
    {
        const int pad = Scale(hwnd, 20);

        g_ui.font      = CreateFontW(-Scale(hwnd, 15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
        g_ui.fontTitle = CreateFontW(-Scale(hwnd, 22), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");

        HWND title = CreateWindowExW(0, L"STATIC", L"卸载 Civra Pro",
                                     WS_CHILD | WS_VISIBLE | SS_LEFT,
                                     pad, pad, Scale(hwnd, 400), Scale(hwnd, 30),
                                     hwnd, nullptr, nullptr, nullptr);
        SendMessageW(title, WM_SETFONT, (WPARAM)g_ui.fontTitle, TRUE);

        std::wstring text =
            L"将从这台电脑上移除 Civra Pro 及其随附的模型、运行库、快捷方式，"
            L"以及安装时写入的代码签名证书。\r\n\r\n"
            L"安装位置：" + g_ui.installDir + L"\r\n\r\n"
            L"识别结果（Result 目录）与程序设置会一并删除。";

        HWND body = CreateWindowExW(0, L"STATIC", text.c_str(),
                                    WS_CHILD | WS_VISIBLE | SS_LEFT,
                                    pad, pad + Scale(hwnd, 38), Scale(hwnd, 440), Scale(hwnd, 110),
                                    hwnd, nullptr, nullptr, nullptr);
        SendMessageW(body, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        g_ui.status = CreateWindowExW(0, L"STATIC", L"",
                                      WS_CHILD | WS_VISIBLE | SS_LEFT,
                                      pad, Scale(hwnd, 158), Scale(hwnd, 440), Scale(hwnd, 20),
                                      hwnd, nullptr, nullptr, nullptr);
        SendMessageW(g_ui.status, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        const int btnW = Scale(hwnd, 100), btnH = Scale(hwnd, 32);
        const int btnY = Scale(hwnd, 192);
        g_ui.btnOk = CreateWindowExW(0, L"BUTTON", L"卸载",
                                     WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                     Scale(hwnd, 480) - btnW - pad, btnY, btnW, btnH,
                                     hwnd, (HMENU)IDOK, nullptr, nullptr);
        g_ui.btnCancel = CreateWindowExW(0, L"BUTTON", L"取消",
                                         WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                         Scale(hwnd, 480) - btnW * 2 - pad * 2, btnY, btnW, btnH,
                                         hwnd, (HMENU)IDCANCEL, nullptr, nullptr);
        SendMessageW(g_ui.btnOk, WM_SETFONT, (WPARAM)g_ui.font, TRUE);
        SendMessageW(g_ui.btnCancel, WM_SETFONT, (WPARAM)g_ui.font, TRUE);

        std::wstring iconPath = Join(g_ui.installDir, kAppExe);
        if (!PathFileExistsW(iconPath.c_str())) iconPath = Join(g_ui.installDir, kLegacyAppExe);
        HICON icon = (HICON)LoadImageW(nullptr, iconPath.c_str(), IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE);
        if (icon) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)icon);

        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK)      { DoUninstall(hwnd); return 0; }
        if (LOWORD(wp) == IDCANCEL)  { DestroyWindow(hwnd); return 0; }
        return 0;
    case WM_CLOSE:
        if (!g_ui.busy) DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (g_ui.font) DeleteObject(g_ui.font);
        if (g_ui.fontTitle) DeleteObject(g_ui.fontTitle);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int ShowUi(const std::wstring& installDir)
{
    g_ui.installDir = installDir;

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    RECT rc = { 0, 0, 480, 232 };
    UINT dpi = GetDpiForSystem();
    if (dpi == 0) dpi = 96;
    rc.right  = MulDiv(rc.right,  (int)dpi, 96);
    rc.bottom = MulDiv(rc.bottom, (int)dpi, 96);
    AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0);

    HWND hwnd = CreateWindowExW(0, kClassName, L"卸载 Civra Pro",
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

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    // 先定位真正登录的用户：卸载项、快捷方式都写在那个账户下
    g_scope = ResolveUserScope();

    std::wstring cmdline = GetCommandLineW();
    const std::wstring selfDir = DirName(ExePath());

    // ---- 内部模式：--run <安装目录> <父进程PID>
    const size_t p = cmdline.find(L"--run");
    if (p != std::wstring::npos)
    {
        std::wstring rest = cmdline.substr(p + 5);
        std::wstring dir;
        DWORD pid = 0;

        // 解析 "路径" [pid]（路径带引号）
        size_t q1 = rest.find(L'"');
        if (q1 != std::wstring::npos)
        {
            size_t q2 = rest.find(L'"', q1 + 1);
            if (q2 != std::wstring::npos)
            {
                dir = rest.substr(q1 + 1, q2 - q1 - 1);
                pid = (DWORD)_wtoi(rest.c_str() + q2 + 1);
            }
        }
        if (dir.empty()) dir = selfDir;

        const int rc = RunCleanup(dir, pid);
        CoUninitialize();
        return rc;
    }

    const bool silent = HasArg(cmdline, L"/S") || HasArg(cmdline, L"/SILENT");

    // 自动识别安装目录：注册表里的 InstallLocation 优先，否则用自身所在目录
    std::wstring installDir = ReadInstallLocation(g_scope);
    if (installDir.empty() || !DirExists(installDir)) installDir = selfDir;

    int rc = 0;
    if (silent)
    {
        // 静默：直接把活儿交给 %TEMP% 副本，父进程（本进程）立刻退出
        if (!RelaunchFromTemp(installDir))
        {
            KillProcessesByName(kAppExe);
            Sleep(300);
            DeleteShortcuts();
            CleanRegistry();
            DeleteCertificate();
            RemoveTree(installDir);
        }
    }
    else
    {
        rc = ShowUi(installDir);
    }

    CoUninitialize();
    return rc;
}
