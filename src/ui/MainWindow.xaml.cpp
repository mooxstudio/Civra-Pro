#include "pch.h"
#include "MainWindow.xaml.h"
#include "single_instance.h"
#include "../core/version.h"
// 注意：此处不再包含 "MainWindow.xaml.g.hpp"。
// 该文件由 MarkupCompilePass2 生成，而 Pass2 排在 ClCompile 之后、Link 之前，
// 干净构建时它必然还不存在（会 C1083）。它的包含与显式实例化已移到 XamlInit.cpp，
// 那个 TU 带 CompilerIteration=XamlGenerated，在 Pass2 之后随 XamlTypeInfo.g.cpp
// 一起编译。

#include <algorithm>
#include <commdlg.h>
#include <cstdlib>
#include <memory>
#include <shlobj.h>
#include <tlhelp32.h>
#include <cwctype>

// IWindowNative：从 XAML Window 拿到 HWND（托盘图标的消息目标、显隐控制都靠它）。
// 该接口原本由 Windows App SDK NuGet 包里的 <microsoft.ui.xaml.window.h> 提供；
// 该包头文件不在 Windows SDK 中，依赖 NuGet 生成的包含路径，编辑器/未恢复 NuGet 时会
// 报“无法打开源文件”。这里声明所需的最小原生 COM 接口，IID 与 vtable 布局与 SDK 头文件
// 完全一致，QueryInterface 行为与原来 try_as<::IWindowNative>() 相同，且不再依赖该头文件。
#ifndef __IWindowNative_INTERFACE_DEFINED__
struct __declspec(uuid("EECDBF0E-BAE9-4CB6-A68E-9598E1CB57BB")) IWindowNative : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE get_WindowHandle(HWND* hWnd) = 0;
};
#endif

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;

namespace
{
    std::wstring PathJoin(const std::wstring& a, const std::wstring& b)
    {
        if (a.empty()) return b;
        if (b.empty()) return a;
        if (a.back() == L'\\' || a.back() == L'/') return a + b;
        return a + L"\\" + b;
    }

    std::wstring GetExeDir()
    {
        wchar_t buf[MAX_PATH] = { 0 };
        GetModuleFileNameW(NULL, buf, MAX_PATH);
        std::wstring p(buf);
        size_t pos = p.find_last_of(L"\\/");
        return pos == std::wstring::npos ? L"." : p.substr(0, pos);
    }

    std::wstring ParentDir(const std::wstring& p)
    {
        size_t pos = p.find_last_of(L"\\/");
        if (pos == std::wstring::npos) return std::wstring();
        if (pos == 0) return L"\\";
        return p.substr(0, pos);
    }

    bool FileExists(const std::wstring& p)
    {
        if (p.empty()) return false;
        DWORD a = GetFileAttributesW(p.c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }

    bool DirExists(const std::wstring& p)
    {
        if (p.empty()) return false;
        DWORD a = GetFileAttributesW(p.c_str());
        return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
    }

    std::wstring BaseName(const std::wstring& p)
    {
        size_t pos = p.find_last_of(L"\\/");
        return pos == std::wstring::npos ? p : p.substr(pos + 1);
    }

    bool IsAbsolutePath(const std::wstring& p)
    {
        if (p.empty()) return false;
        if (p.size() >= 2 && p[1] == L':') return true;                       // C:\ / C:/
        if (p.size() >= 2 && (p[0] == L'\\' || p[0] == L'/') && p[1] == p[0]) return true; // UNC \\server
        return p[0] == L'\\' || p[0] == L'/';                                  // 根目录相对
    }

    // 相对路径解析：绝对路径原样返回；相对写法按 base 拼接后用 GetFullPathNameW 归一化。
    // 「models」「resources\models」这类相对写法因此在开发态（源码根）与安装态（exe 目录）
    // 都能落到正确目录，不依赖任何写死的绝对路径。
    std::wstring ResolvePath(const std::wstring& base, const std::wstring& path)
    {
        if (path.empty()) return base;
        if (IsAbsolutePath(path)) return path;
        std::wstring joined = PathJoin(base, path);
        wchar_t buf[MAX_PATH] = { 0 };
        DWORD n = GetFullPathNameW(joined.c_str(), MAX_PATH, buf, NULL);
        if (n == 0 || n >= MAX_PATH) return joined;
        return std::wstring(buf);
    }

    std::wstring LowerName(const std::wstring& s)
    {
        std::wstring r = s;
        for (auto& c : r) c = (wchar_t)towlower(c);
        return r;
    }

    // 字节数 -> 便于阅读的大小文本（更新下载进度用）
    std::wstring FormatSize(unsigned long long bytes)
    {
        wchar_t buf[64] = {};
        if (bytes >= 1024ULL * 1024ULL * 1024ULL)
            swprintf_s(buf, L"%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
        else if (bytes >= 1024ULL * 1024ULL)
            swprintf_s(buf, L"%.1f MB", (double)bytes / (1024.0 * 1024.0));
        else if (bytes >= 1024ULL)
            swprintf_s(buf, L"%.1f KB", (double)bytes / 1024.0);
        else
            swprintf_s(buf, L"%llu B", bytes);
        return buf;
    }

    // 是否有安装程序进程正在运行（应用内更新的 CivraSetup-<版本>-update.exe）。
    // 安装程序等待用户点击期间，update\ 里的 payload.dat 还没有被占用，
    // 旧版本若被重新打开，启动清理不能把正在使用的更新包删掉。
    bool IsInstallerProcessRunning()
    {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return false;
        bool running = false;
        PROCESSENTRY32W pe = {};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe))
        {
            do
            {
                if (_wcsnicmp(pe.szExeFile, L"CivraSetup", 10) == 0)
                {
                    running = true;
                    break;
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
        return running;
    }

    // 把 full 表示为相对 base 的路径（统一用反斜杠、不区分大小写）。
    // full 不在 base 之下（或无法表示）时返回空串，调用方据此回落到原值。
    std::wstring RelativePath(const std::wstring& base, const std::wstring& full)
    {
        if (base.empty() || full.empty()) return std::wstring();
        std::wstring bs = base;
        while (bs.size() > 1 && (bs.back() == L'\\' || bs.back() == L'/')) bs.pop_back();
        std::wstring b = LowerName(bs);
        std::wstring f = LowerName(full);
        while (b.size() > 1 && (b.back() == L'\\' || b.back() == L'/')) b.pop_back();
        while (f.size() > 1 && (f.back() == L'\\' || f.back() == L'/')) f.pop_back();
        if (b == f) return L".";
        if (f.size() <= b.size() || f.compare(0, b.size(), b) != 0) return std::wstring();
        if (f[b.size()] != L'\\' && f[b.size()] != L'/') return std::wstring();
        std::wstring rel = full.substr(bs.size());
        while (!rel.empty() && (rel.front() == L'\\' || rel.front() == L'/')) rel.erase(rel.begin());
        for (auto& c : rel)
            if (c == L'/') c = L'\\';
        return rel;
    }

    std::vector<std::wstring> SplitTabs(const std::wstring& s)
    {
        std::vector<std::wstring> out;
        std::wstring cur;
        for (wchar_t c : s)
        {
            if (c == L'\t') { out.push_back(cur); cur.clear(); }
            else cur.push_back(c);
        }
        out.push_back(cur);
        return out;
    }

    std::string WideToUtf8(const std::wstring& s)
    {
        if (s.empty()) return std::string();
        int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0, NULL, NULL);
        std::string out(n, 0);
        WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n, NULL, NULL);
        return out;
    }

    std::wstring Utf8ToWide(const std::string& s)
    {
        if (s.empty()) return std::wstring();
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
        std::wstring out(n, 0);
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n);
        return out;
    }

    void CollectModelFiles(const std::wstring& dir, std::vector<std::wstring>* out, int depth)
    {
        if (depth > 3) return;
        WIN32_FIND_DATAW fd;
        ZeroMemory(&fd, sizeof(fd));
        HANDLE hFind = FindFirstFileW(PathJoin(dir, L"*").c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE) return;
        do
        {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring full = PathJoin(dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                CollectModelFiles(full, out, depth + 1);
            }
            else
            {
                std::wstring name = fd.cFileName;
                size_t dot = name.find_last_of(L'.');
                if (dot != std::wstring::npos && _wcsicmp(name.c_str() + dot, L".gguf") == 0 &&
                    _wcsnicmp(name.c_str(), L"mmproj-", 7) != 0)
                {
                    out->push_back(full);
                }
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    const wchar_t* kRegKey = L"Software\\civra\\recognize_gui";

    // 官网地址：关于提示里作为可点击链接，点击后交给系统默认浏览器
    const wchar_t* kWebsiteUrl = L"https://mooxstudio.rth1.xyz";
    const wchar_t* kWebsiteDisplay = L"mooxstudio.rth1.xyz";

    constexpr int kImeHotkeyId = 0x4D49;
    constexpr int kImeQuickReplyIdBase = 0x4D4A;
    const wchar_t* const kDefaultQuickReplies[] = {
        L"好的", L"收到", L"谢谢", L"太棒了", L"在忙，稍后联系"
    };
    static_assert(sizeof(kDefaultQuickReplies) / sizeof(kDefaultQuickReplies[0]) == 5,
                  "quick reply defaults must match MainWindow::kImeQuickReplyBaseCount");

    // 快捷回复默认按键：内置 1~5，用户新增的为 6、7、8、9、0（均配 Alt）
    const UINT kExtraQuickReplyVks[5] = { '6', '7', '8', '9', '0' };

    UINT QuickReplyDefaultVk(int index)
    {
        if (index < 5) return (UINT)('1' + index);
        return kExtraQuickReplyVks[(index - 5) % 5];
    }
    constexpr UINT kMsgImeCommit = WM_APP + 60;
    constexpr UINT kMsgImeCancel = WM_APP + 61;
    constexpr UINT kMsgImeCaptureKey = WM_APP + 62;
    constexpr UINT kMsgImeCaptureCancel = WM_APP + 63;
    constexpr UINT kMsgImeHotkeyDown = WM_APP + 64;
    constexpr UINT kMsgImeHotkeyUp = WM_APP + 65;
    constexpr ULONG_PTR kImeSyntheticKeyTag = 0x494D4531; // 输入法自行注入的合成按键，钩子直接放行

    bool IsModifierVk(UINT vk)
    {
        switch (vk)
        {
        case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
        case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
        case VK_MENU: case VK_LMENU: case VK_RMENU:
        case VK_LWIN: case VK_RWIN:
            return true;
        default:
            return false;
        }
    }

    DWORD RegReadDword(const wchar_t* name, bool& ok)
    {
        ok = false;
        HKEY hk = NULL;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return 0;
        DWORD val = 0, size = sizeof(val), type = 0;
        LONG r = RegQueryValueExW(hk, name, NULL, &type, (LPBYTE)&val, &size);
        RegCloseKey(hk);
        if (r != ERROR_SUCCESS || type != REG_DWORD) return 0;
        ok = true;
        return val;
    }

    bool IsSystemDarkTheme()
    {
        HKEY hk = NULL;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0, KEY_READ, &hk) != ERROR_SUCCESS)
            return false;
        DWORD val = 1, size = sizeof(val), type = 0;
        LONG r = RegQueryValueExW(hk, L"AppsUseLightTheme", NULL, &type, (LPBYTE)&val, &size);
        RegCloseKey(hk);
        if (r != ERROR_SUCCESS || type != REG_DWORD) return false;
        return val == 0;
    }

    bool RegWriteDword(const wchar_t* name, DWORD val)
    {
        HKEY hk = NULL;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, NULL, REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hk, NULL) != ERROR_SUCCESS)
            return false;
        LONG r = RegSetValueExW(hk, name, 0, REG_DWORD, (const BYTE*)&val, sizeof(val));
        RegCloseKey(hk);
        return r == ERROR_SUCCESS;
    }

    bool RegReadStringEx(const wchar_t* name, std::wstring* out)
    {
        // 缓冲区要够大：模型路径（尤其含中文目录）很容易超过 128 个字符
        wchar_t buf[1024] = {};
        HKEY hk = NULL;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return false;
        DWORD size = sizeof(buf), type = 0;
        LONG r = RegQueryValueExW(hk, name, NULL, &type, (LPBYTE)buf, &size);
        RegCloseKey(hk);
        if (r != ERROR_SUCCESS || type != REG_SZ) return false;
        buf[(sizeof(buf) / sizeof(buf[0])) - 1] = L'\0';
        if (out) *out = buf;
        return true;
    }

    std::wstring RegReadString(const wchar_t* name)
    {
        std::wstring value;
        return RegReadStringEx(name, &value) ? value : std::wstring();
    }

    bool RegWriteString(const wchar_t* name, const std::wstring& val)
    {
        HKEY hk = NULL;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, NULL, REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hk, NULL) != ERROR_SUCCESS)
            return false;
        LONG r = RegSetValueExW(hk, name, 0, REG_SZ, (const BYTE*)val.c_str(), (DWORD)((val.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(hk);
        return r == ERROR_SUCCESS;
    }

    // initialDir：对话框的默认浏览路径。传相对部署根的相对路径（由调用方用 ResolvePath 解析），
    // 目录不存在时保持系统默认行为，避免在异机/异盘部署下打开一个不存在的目录。
    // description 是过滤器显示名，pattern 是匹配模式（如 L"*.gguf"）。
    // OPENFILENAME 的 lpstrFilter 必须是「显示名\0模式\0\0」的成对格式，
    // 之前只传了一段带括号的说明文字，缺少模式串，文件对话框的过滤条件其实是空的。
    std::wstring PickFile(const std::wstring& description, const std::wstring& pattern,
                          const std::wstring& title, const std::wstring& initialDir = std::wstring())
    {
        wchar_t file[MAX_PATH] = { 0 };
        OPENFILENAMEW ofn;
        ZeroMemory(&ofn, sizeof(ofn));
        ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH;
        std::wstring f = description;
        f.push_back(L'\0');
        f += pattern;
        f.push_back(L'\0');
        f.push_back(L'\0');
        ofn.lpstrFilter = f.c_str();
        ofn.nFilterIndex = 1;
        ofn.lpstrTitle = title.c_str();
        if (!initialDir.empty() && DirExists(initialDir))
            ofn.lpstrInitialDir = initialDir.c_str();
        ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (!GetOpenFileNameW(&ofn)) return std::wstring();
        return std::wstring(file);
    }

    // 从托盘（或后台）把窗口提到前台。
    // 只调 SetForegroundWindow 在「当前前台不是自己」时会被前台锁拦掉，
    // 这里临时 AttachThreadInput 到前台线程再设置，成功率高得多。
    void ForceForeground(HWND hwnd)
    {
        if (!hwnd) return;
        if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
        ShowWindow(hwnd, SW_SHOW);

        const HWND fg = GetForegroundWindow();
        if (fg == hwnd)
        {
            SetForegroundWindow(hwnd);
            return;
        }

        const DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        const DWORD myThread = GetCurrentThreadId();
        if (fgThread && fgThread != myThread)
        {
            AttachThreadInput(fgThread, myThread, TRUE);
            SetForegroundWindow(hwnd);
            BringWindowToTop(hwnd);
            AttachThreadInput(fgThread, myThread, FALSE);
        }
        else
        {
            SetForegroundWindow(hwnd);
            BringWindowToTop(hwnd);
        }
        SetActiveWindow(hwnd);
    }

    // 轻量诊断日志：%TEMP%\civra_ui.log
    // 交互类问题（按钮没反应）无法靠看代码断定，留一条可回溯的现场记录。
    void UiLog(const wchar_t* text)
    {
        wchar_t tmp[MAX_PATH] = { 0 };
        if (GetTempPathW(MAX_PATH, tmp) == 0) return;
        const std::wstring path = std::wstring(tmp) + L"civra_ui.log";

        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t stamp[64] = { 0 };
        swprintf_s(stamp, L"[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond,
                   st.wMilliseconds);
        // 动态拼接并按字符上限截断：避免过长内容触发 swprintf_s 的无效参数处理（进程直接崩溃）
        std::wstring line = stamp;
        if (text && *text)
        {
            std::wstring body(text);
            constexpr size_t kMaxBodyChars = 512;
            if (body.size() > kMaxBodyChars)
            {
                body.resize(kMaxBodyChars);
                body += L"...";
            }
            line += body;
        }
        line += L"\r\n";

        HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) return;

        // 以 UTF-8 写入（新文件补 BOM），否则记事本打开是乱码，日志等于白记
        LARGE_INTEGER size{};
        if (GetFileSizeEx(h, &size) && size.QuadPart == 0)
        {
            const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
            DWORD bw = 0;
            WriteFile(h, bom, 3, &bw, NULL);
        }
        const int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), NULL, 0, NULL, NULL);
        if (n > 0)
        {
            std::string utf8((size_t)n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), &utf8[0], n, NULL, NULL);
            DWORD written = 0;
            WriteFile(h, utf8.data(), (DWORD)utf8.size(), &written, NULL);
        }
        CloseHandle(h);
    }

    // ---- 界面多语言辅助 ----

    // 「内容即文案」的控件（Button / NavigationViewItem / ComboBoxItem）
    void SetUiContent(winrt::Microsoft::UI::Xaml::DependencyObject const& node, const wchar_t* zh)
    {
        if (auto cc = node.try_as<ContentControl>())
            cc.Content(box_value(hstring(i18n::Tr(zh))));
    }

    void SetUiText(TextBlock const& tb, const wchar_t* zh)
    {
        if (tb) tb.Text(hstring(i18n::Tr(zh)));
    }

    // 重建 ComboBox 中由 XAML 声明的那几项（顺序即中文原文）。
    // 注意：只改已有 ComboBoxItem 的 Content 时，下拉框收起后显示的选中项文本不会跟着变
    //（切换界面语言后“颜色 / 识别灵敏度”仍停在旧语言），因此这里按原下标重建整个列表。
    // 由代码重建的列表（识别语言 / GPU / 麦克风）走 RelocalizeLists。
    // 调用方需在重建期间临时屏蔽 SelectionChanged（各处理器经 initialized_ 判断）。
    void SetUiItems(ComboBox const& cb, std::initializer_list<const wchar_t*> zh)
    {
        if (!cb) return;
        const int sel = cb.SelectedIndex();
        auto items = cb.Items();
        items.Clear();
        for (const wchar_t* s : zh)
            items.Append(box_value(hstring(i18n::Tr(s))));
        if (sel >= 0 && sel < (int)items.Size())
            cb.SelectedIndex(sel);
    }
}

namespace winrt::CivraWinUI::implementation
{
    MainWindow* MainWindow::s_instance = nullptr;

    MainWindow::MainWindow()
    {
        InitializeComponent();
        Title(hstring(APP_NAME_VERSION));
        s_instance = this;
        dispatcher_ = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();

        // 跟随系统主题时，WinUI 会自动切换界面资源的深浅色（RequestedTheme=Default），
        // 但自定义标题栏颜色不会跟着变。这里监听根元素的 ActualThemeChanged，
        // 系统深浅色切换后同步重画标题栏（隐藏到托盘期间也能被 WM_SETTINGCHANGE 兜底触发）。
        if (RootGrid())
        {
            try
            {
                themeChangedToken_ = RootGrid().ActualThemeChanged(
                    [this](FrameworkElement const&, IInspectable const&) { OnSystemThemeChanged(); });
                themeChangedHooked_ = true;
            }
            catch (...)
            {
            }
        }

        root_ = FindProjectRoot();
        updateCancel_ = std::make_shared<std::atomic<bool>>(false);
        CleanupUpdateFolderAsync();   // 上次更新安装完成后可能残留的临时文件

        std::wstring iconPath = PathJoin(ResourceDir(), L"UI\\LOGO1.ico");
        if (FileExists(iconPath))
            AppWindow().SetIcon(hstring(iconPath));

        LoadUiLanguage();

        // ---- 后台留存：挂托盘图标并子类化主窗口 ----
        // 「关闭窗口时最小化到托盘」开启时（默认），WM_CLOSE 被拦下改为隐藏窗口，
        // 进程、识别服务、计时逻辑全部照旧运行；关掉该设置后 WM_CLOSE 直接放行，正常退出。
        // 托盘消息直接走主窗口，不额外建窗口/线程，回调仍在 UI 线程上执行。
        if (auto native = this->try_as<::IWindowNative>())
        {
            HWND hwnd = nullptr;
            if (SUCCEEDED(native->get_WindowHandle(&hwnd)) && hwnd)
            {
                hwnd_ = hwnd;
                origWndProc_ = (WNDPROC)SetWindowLongPtrW(
                    hwnd_, GWLP_WNDPROC, (LONG_PTR)&MainWindow::MainWndProcHook);

                const int cx = GetSystemMetrics(SM_CXSMICON);
                const int cy = GetSystemMetrics(SM_CYSMICON);
                HICON trayIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1),
                                                   IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR);
                if (!trayIcon && FileExists(iconPath))
                    trayIcon = (HICON)LoadImageW(nullptr, iconPath.c_str(), IMAGE_ICON, cx, cy,
                                                LR_LOADFROMFILE);

                tray_.onShow = [this]() { ShowFromTray(); };
                tray_.onSettings = [this]() { OpenSettingsPage(); };
                tray_.onExit = [this]() { RequestExit(); };
                tray_.onImeSettings = [this]() { OpenImePage(); };
                tray_.isImeEnabled = [this]() { return imeEnabled_; };
                tray_.onImeEnabledToggle = [this](bool enabled) { SetImeEnabled(enabled); };
                tray_.Create(hwnd_, trayIcon);

                // 等待「重复启动」通知：后台线程只投递消息，窗口激活仍在 UI 线程完成
                civra::StartSingleInstanceListener([hwnd]()
                {
                    PostMessageW(hwnd, civra::kMsgActivateInstance, 0, 0);
                });
            }
        }

        ScanModelFiles();
        modelFile_ = PickDefaultModel(modelFiles_);
        ffmpegPath_ = FindFfmpeg();
        vadFile_ = FindVadModel();

        LoadSettings();

        RefreshMicDevices();
        RefreshGpuDevices();
        RefreshLanguageCombo();
        RefreshSensitivityCombo();
        RefreshUiLangCombo();
        RefreshModelLabel();
        if (CloseToTrayToggle()) CloseToTrayToggle().IsOn(closeToTray_);
        RefreshAutoStartToggle();
        RefreshThemeCombo();
        ApplyTheme();
        ApplyUiLanguage();      // 按上次选择的界面语言（含默认中文）套用文案

        wchar_t tmp[MAX_PATH] = { 0 };
        GetTempPathW(MAX_PATH, tmp);
        stopFile_ = std::wstring(tmp) + L"civra_mic_stop_" + std::to_wstring(GetCurrentProcessId()) + L".txt";
        imeStopFile_ = std::wstring(tmp) + L"civra_ime_stop_" + std::to_wstring(GetCurrentProcessId()) + L".txt";

        // 侧载输入法：点击候选文字与全局热键/键盘钩子
        imePopup_.onCommit = [this]() { CommitImeText(); };
        imePopup_.SetDark(ResolveDarkTheme());
        if (ImeEnableToggle()) ImeEnableToggle().IsOn(imeEnabled_);
        if (RootGrid())
        {
            using winrt::Microsoft::UI::Xaml::Input::KeyEventHandler;
            RootGrid().AddHandler(UIElement::KeyDownEvent(),
                                  winrt::box_value(KeyEventHandler{ this, &MainWindow::RootGrid_KeyDown }),
                                  true);
        }
        UpdateImeHotkeyUi();
        RegisterImeHotkey();

        if (Nav() && Nav().MenuItems().Size() > 0)
            Nav().SelectedItem(Nav().MenuItems().GetAt(0));

        UiLog(L"app: window created");
        InitMicGesture();

        initialized_ = true;
        StartServe();

        // 启动后静默查一次版本（后台线程）：有更新才提示，离线/无更新/解析失败都不打扰用户
        StartUpdateCheck(false);
    }

    MainWindow::~MainWindow()
    {
        if (themeChangedHooked_)
        {
            try
            {
                if (RootGrid()) RootGrid().ActualThemeChanged(themeChangedToken_);
            }
            catch (...)
            {
            }
            themeChangedHooked_ = false;
        }
        // 先停单实例监听，避免销毁过程中再有激活消息投递到窗口
        civra::ShutdownSingleInstance();
        if (updateCancel_) updateCancel_->store(true);
        // 先摘托盘图标、还原窗口过程，再停服务：销毁过程中不该再有回调打到半析构的对象上
        tray_.Destroy();
        if (hwnd_ && origWndProc_ && IsWindow(hwnd_))
            SetWindowLongPtrW(hwnd_, GWLP_WNDPROC, (LONG_PTR)origWndProc_);
        origWndProc_ = nullptr;

        StopServe();
        UnregisterImeHotkey();
        UninstallImeKeyboardHook();
        imePopup_.Destroy();
        DeleteFileW(stopFile_.c_str());
        DeleteFileW(imeStopFile_.c_str());
        s_instance = nullptr;
        hwnd_ = nullptr;
    }

    // ---------------------------------------------------------------- 后台留存（托盘）

    LRESULT CALLBACK MainWindow::MainWndProcHook(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        MainWindow* self = s_instance;
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        // 侧载输入法：按住快捷键开始、松开结束；键盘钩子转发的按键/提交/取消
        if (msg == kMsgImeHotkeyDown)
        {
            self->OnImeHotkeyDown();
            return 0;
        }
        if (msg == kMsgImeHotkeyUp)
        {
            self->OnImeHotkeyUp();
            return 0;
        }
        if (msg == WM_HOTKEY)
        {
            const int id = (int)wParam;
            if (id == kImeHotkeyId)
            {
                // 通常按键已被低级键盘钩子拦截；这里只作为钩子不可用时的兜底
                if (!self->imeHotkeyHeld_)
                {
                    self->imeHotkeyHeld_ = true;
                    self->OnImeHotkeyDown();
                }
                return 0;
            }
            if (id >= kImeQuickReplyIdBase && id < kImeQuickReplyIdBase + MainWindow::kImeQuickReplyMaxCount)
            {
                self->OnImeQuickReplyHotkey(id - kImeQuickReplyIdBase);
                return 0;
            }
        }
        if (msg == kMsgImeCommit)
        {
            self->CommitImeText();
            return 0;
        }
        if (msg == kMsgImeCancel)
        {
            self->CancelImeRecognition();
            return 0;
        }
        if (msg == kMsgImeCaptureKey)
        {
            self->OnImeHotkeyCaptured((UINT)wParam, (UINT)lParam);
            return 0;
        }
        if (msg == kMsgImeCaptureCancel)
        {
            self->EndImeHotkeyCapture();
            return 0;
        }

        // 系统主题/颜色变化：Windows 会向顶层窗口广播 WM_SETTINGCHANGE("ImmersiveColorSet")
        // 与 WM_THEMECHANGED。即使 ActualThemeChanged 未触发（例如窗口隐藏在托盘），
        // 这里也主动重读系统深浅色并同步标题栏颜色；消息继续交给原窗口过程处理。
        if (msg == WM_SETTINGCHANGE || msg == WM_THEMECHANGED)
        {
            self->OnSystemThemeChanged();
        }

        // 重复启动请求：把已运行实例的主窗口带到前台（若收在托盘里则一并恢复显示）
        if (msg == civra::kMsgActivateInstance)
        {
            if (!self->exitRequested_)
            {
                UiLog(L"single-instance: activate existing window");
                self->ShowFromTray();
            }
            return 0;
        }

        // 提示框/对话框还开着时先不响应关闭：窗口一隐藏，模态层就挂在看不见的窗口上
        if (msg == WM_CLOSE && !self->exitRequested_ && self->dialogOpen_) return 0;

        // 关闭主界面 = 收进托盘（受设置项控制）；
        // 用户明确点「退出」或关掉了「关闭窗口时最小化到托盘」时放行，走正常关闭流程
        if (msg == WM_CLOSE && !self->exitRequested_)
        {
            // 首次运行关闭窗口时先问一次（要不要开机自启 / 要不要关到托盘），
            // 问完由 ShowFirstRunTip 的回调继续走「关还是收托盘」，这里先拦下关闭。
            if (!self->firstRunTipDone_ && !self->hiddenToTray_ && self->AutoStartToggle())
            {
                self->firstRunTipDone_ = true;   // 只问一次，弹不出来也不反复纠缠
                RegWriteDword(L"StartupTipDone", 1u);
                self->ShowFirstRunTip();
                return 0;
            }
            if (self->closeToTray_)
            {
                self->HideToTray();
                return 0;
            }
        }

        // 托盘回调（含资源管理器重启后的 TaskbarCreated 广播）
        LRESULT out = 0;
        if (self->tray_.HandleMessage(hwnd, msg, wParam, lParam, &out)) return out;

        return self->origWndProc_ ? CallWindowProcW(self->origWndProc_, hwnd, msg, wParam, lParam)
                                  : DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void MainWindow::HideToTray()
    {
        if (!hwnd_ || hiddenToTray_) return;

        UiLog(L"tray: hide to tray");
        hiddenToTray_ = true;
        ShowWindow(hwnd_, SW_HIDE);

        if (!trayHintShown_)
        {
            trayHintShown_ = true;
            tray_.ShowBalloon(std::wstring(APP_NAME) + L" —— " + i18n::Tr(L"正在后台运行"),
                              i18n::Tr(L"程序已最小化到系统托盘继续运行。点击托盘图标可重新打开主界面，右键托盘图标可以打开菜单。"));
        }
    }

    void MainWindow::ShowFromTray()
    {
        if (!hwnd_) return;
        UiLog(L"tray: show window");
        hiddenToTray_ = false;
        silentStart_ = false;
        // 托盘隐藏期间系统可能切过主题：恢复显示前再对齐一次（内部有值相等跳过）
        if (initialized_ && themeMode_ == 0) ApplyTheme();
        ForceForeground(hwnd_);
    }

    // 开机自启拉起：窗口已完成初始化（托盘图标已挂好、识别服务照常启动），
    // 直接隐藏到托盘。与 HideToTray 不同，这里不弹首次「正在后台运行」气泡，
    // 保证开机过程完全静默。
    void MainWindow::StartSilentToTray()
    {
        if (!hwnd_) return;
        UiLog(L"tray: silent startup to tray");
        hiddenToTray_ = true;
        silentStart_ = true;
        ShowWindow(hwnd_, SW_HIDE);
    }

    void MainWindow::OpenSettingsPage()
    {
        ShowFromTray();
        if (Nav() && NavSettingsItem())
            Nav().SelectedItem(NavSettingsItem());   // 触发 Nav_SelectionChanged，切到设置页
    }

    void MainWindow::OpenImePage()
    {
        ShowFromTray();
        if (Nav() && NavImeItem())
            Nav().SelectedItem(NavImeItem());        // 触发 Nav_SelectionChanged，切到输入法页
    }

    void MainWindow::RequestExit()
    {
        if (exitRequested_) return;
        exitRequested_ = true;
        UiLog(L"tray: exit requested");

        // 托盘图标先摘掉，避免进程退出后残留「幽灵图标」
        tray_.Destroy();

        // 走和用户点 × 完全一样的关闭路径：WM_CLOSE 放行 → 窗口销毁 → 框架退出 → 析构里停服务
        if (hwnd_ && IsWindow(hwnd_)) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        else std::exit(0);
    }

    // 按当前设置收进托盘或真正退出（首次运行选择框选完之后用）
    void MainWindow::CloseOrHideBySetting()
    {
        if (exitRequested_) return;
        if (closeToTray_) HideToTray();
        else RequestExit();
    }

    // 首次运行点关闭时的一次性选择框：要不要开机自启、要不要关到托盘。
    // 两个开关都是预先按当前状态摆好，用户改完点「确定」就按新状态执行关闭动作。
    void MainWindow::ShowFirstRunTip()
    {
        if (!initialized_ || dialogOpen_)
        {
            CloseOrHideBySetting();   // 弹不出来就按现有设置办，不再纠缠用户
            return;
        }

        try
        {
            StackPanel panel;
            panel.Spacing(14);

            TextBlock intro;
            intro.Text(hstring(i18n::Tr(
                L"这是第一次关闭窗口。先确认两个常用选项（之后可以在设置页里随时修改）：")));
            intro.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(intro);

            ToggleSwitch startSwitch;
            startSwitch.Header(box_value(hstring(i18n::Tr(L"开机自启动"))));
            startSwitch.OnContent(box_value(hstring(i18n::Tr(L"启用"))));
            startSwitch.OffContent(box_value(hstring(i18n::Tr(L"禁用"))));
            startSwitch.IsOn(civra::startup::IsEnabled());
            panel.Children().Append(startSwitch);

            ToggleSwitch traySwitch;
            traySwitch.Header(box_value(hstring(i18n::Tr(L"关闭窗口时最小化到托盘"))));
            traySwitch.OnContent(box_value(hstring(i18n::Tr(L"启用"))));
            traySwitch.OffContent(box_value(hstring(i18n::Tr(L"禁用"))));
            traySwitch.IsOn(closeToTray_);
            panel.Children().Append(traySwitch);

            TextBlock hint;
            hint.Text(hstring(i18n::Tr(
                L"收进托盘后程序继续在后台运行，点托盘图标可以重新打开主界面。")));
            hint.TextWrapping(TextWrapping::Wrap);
            hint.FontSize(12);
            hint.Opacity(0.75);
            panel.Children().Append(hint);

            auto dlg = ContentDialog();
            dlg.Title(box_value(hstring(APP_NAME)));
            dlg.Content(panel);
            dlg.PrimaryButtonText(hstring(i18n::Tr(L"确定")));
            dlg.CloseButtonText(hstring(i18n::Tr(L"以后再说")));
            dlg.DefaultButton(ContentDialogButton::Primary);
            if (RootGrid()) dlg.XamlRoot(RootGrid().XamlRoot());

            // 用「主按钮是否点过」区分两个按钮：选「以后再说」就本次不改设置
            auto confirmed = std::make_shared<bool>(false);
            dlg.PrimaryButtonClick([confirmed](ContentDialog const&, ContentDialogButtonClickEventArgs const&)
            {
                *confirmed = true;
            });

            dialogOpen_ = true;
            auto op = dlg.ShowAsync();
            // 两个开关和窗口本身都要活到回调里：按值捕获成局部副本，耗时也不长
            op.Completed([dlg, confirmed, startSwitch, traySwitch](auto const&, auto const&)
            {
                if (!s_instance) return;
                s_instance->dialogOpen_ = false;

                if (!*confirmed)
                {
                    // 「以后再说」：设置一个都不动，下次关闭窗口再问一遍
                    s_instance->firstRunTipDone_ = false;
                    RegWriteDword(L"StartupTipDone", 0u);
                    s_instance->CloseOrHideBySetting();
                    return;
                }

                const bool wantStartup = startSwitch.IsOn();
                if (wantStartup != civra::startup::IsEnabled())
                {
                    if (civra::startup::SetEnabled(wantStartup))
                        s_instance->SetStatus(wantStartup ? L"已开启随电脑开机启动"
                                                          : L"已关闭随电脑开机启动");
                    else
                        s_instance->SetStatus(L"设置开机自启动失败（注册表写入被拒绝）。");
                    s_instance->RefreshAutoStartToggle();
                }

                s_instance->closeToTray_ = traySwitch.IsOn();
                RegWriteDword(L"CloseToTray", s_instance->closeToTray_ ? 1u : 0u);
                if (s_instance->CloseToTrayToggle())
                    s_instance->CloseToTrayToggle().IsOn(s_instance->closeToTray_);

                s_instance->CloseOrHideBySetting();   // 选完了，继续完成这次「关闭」
            });
        }
        catch (...)
        {
            // 对话框创建失败（极端情况）：退化成按现有设置关闭，别把窗口卡在关不掉的状态
            dialogOpen_ = false;
            CloseOrHideBySetting();
        }
    }

    // ---------------------------------------------------------------- 开机自启动

    void MainWindow::RefreshAutoStartToggle()
    {
        if (!AutoStartToggle()) return;
        autoStartSuppress_ = true;
        AutoStartToggle().IsOn(civra::startup::IsEnabled());
        autoStartSuppress_ = false;
    }

    void MainWindow::AutoStartToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (!initialized_ || autoStartSuppress_ || !AutoStartToggle()) return;

        const bool on = AutoStartToggle().IsOn();
        if (on == civra::startup::IsEnabled()) return;

        if (!civra::startup::SetEnabled(on))
        {
            // 写注册表被拒（组策略 / 权限异常）：把开关拨回去，不要留一个假状态
            autoStartSuppress_ = true;
            AutoStartToggle().IsOn(!on);
            autoStartSuppress_ = false;
            SetStatus(L"设置开机自启动失败（注册表写入被拒绝）。");
            return;
        }
        SetStatus(on ? L"已开启随电脑开机启动" : L"已关闭随电脑开机启动");
    }

    void MainWindow::Nav_SelectionChanged(
        NavigationView const& sender,
        NavigationViewSelectionChangedEventArgs const&)
    {
        auto item = sender.SelectedItem().try_as<NavigationViewItem>();
        if (!item) return;
        hstring tag = unbox_value_or<hstring>(item.Tag(), hstring{});
        bool recognize = (tag == L"recognize");
        bool ime = (tag == L"ime");
        bool sponsor = (tag == L"sponsor");
        bool settings = (tag == L"settings");
        if (RecognizePanel()) RecognizePanel().Visibility(recognize ? Visibility::Visible : Visibility::Collapsed);
        if (ImePanel()) ImePanel().Visibility(ime ? Visibility::Visible : Visibility::Collapsed);
        if (SponsorPanel()) SponsorPanel().Visibility(sponsor ? Visibility::Visible : Visibility::Collapsed);
        if (SettingsPanel()) SettingsPanel().Visibility(settings ? Visibility::Visible : Visibility::Collapsed);
        if (!ime && imeHotkeyCapture_) EndImeHotkeyCapture();
        if (sponsor) LoadSponsorImage();
        // 每次进设置页都按注册表刷新一次：用户可能刚在 Windows「启动应用」里改过
        if (settings) RefreshAutoStartToggle();
        if (ime) UpdateImeHotkeyUi();
    }

    void MainWindow::SponsorLinkButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        update_check::OpenUrl(L"https://ifdian.net/a/mooxstudio");
    }

    void MainWindow::LoadSponsorImage()
    {
        if (sponsorImageLoaded_ || sponsorImageLoading_) return;
        const std::wstring path = PathJoin(ResourceDir(), L"UI\\1798525118321.jpg");
        if (!FileExists(path)) return;

        sponsorImageLoading_ = true;
        MainWindow* self = this;
        // 异步完成的回调可能晚于窗口销毁：只携带调度器副本入队，
        // 真正执行 UI 更新前再确认实例仍是当前窗口，避免访问悬空 this。
        auto dq = dispatcher_;
        auto post = [dq, self](std::function<void()> fn)
        {
            if (!dq) return;
            dq.TryEnqueue([self, fn = std::move(fn)]()
            {
                if (MainWindow::s_instance == self) fn();
            });
        };

        auto fileOp = Windows::Storage::StorageFile::GetFileFromPathAsync(hstring(path));
        fileOp.Completed([self, post](Windows::Foundation::IAsyncOperation<Windows::Storage::StorageFile> const& op,
                                Windows::Foundation::AsyncStatus status)
        {
            if (status != Windows::Foundation::AsyncStatus::Completed)
            {
                post([self]() { self->sponsorImageLoading_ = false; });
                return;
            }
            try
            {
                Windows::Storage::StorageFile file = op.GetResults();
                auto streamOp = file.OpenAsync(Windows::Storage::FileAccessMode::Read);
                streamOp.Completed([self, post](Windows::Foundation::IAsyncOperation<Windows::Storage::Streams::IRandomAccessStream> const& op2,
                                          Windows::Foundation::AsyncStatus st2)
                {
                    if (st2 != Windows::Foundation::AsyncStatus::Completed)
                    {
                        post([self]() { self->sponsorImageLoading_ = false; });
                        return;
                    }
                    try
                    {
                        auto stream = op2.GetResults();
                        post([self, post, stream]()
                        {
                            try
                            {
                                auto bitmap = Media::Imaging::BitmapImage();
                                auto setOp = bitmap.SetSourceAsync(stream);
                                setOp.Completed([self, post, bitmap](Windows::Foundation::IAsyncAction const&,
                                                               Windows::Foundation::AsyncStatus st3)
                                {
                                    post([self, bitmap, st3]()
                                    {
                                        self->sponsorImageLoading_ = false;
                                        if (st3 != Windows::Foundation::AsyncStatus::Completed) return;
                                        self->sponsorImageLoaded_ = true;
                                        if (self->SponsorImage()) self->SponsorImage().Source(bitmap);
                                    });
                                });
                            }
                            catch (...)
                            {
                                self->sponsorImageLoading_ = false;
                            }
                        });
                    }
                    catch (...)
                    {
                        post([self]() { self->sponsorImageLoading_ = false; });
                    }
                });
            }
            catch (...)
            {
                post([self]() { self->sponsorImageLoading_ = false; });
            }
        });
    }

    // ===================== 侧载输入法：设置 / 热键 / 识别流程 =====================

    void MainWindow::LoadImeSettings()
    {
        bool ok = false;
        DWORD v = RegReadDword(L"ImeEnabled", ok);
        imeEnabled_ = ok ? (v != 0) : true;

        v = RegReadDword(L"ImeHotkeyMods", ok);
        UINT mods = ok ? (UINT)(v & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN)) : MOD_ALT;
        if (mods == 0) mods = MOD_ALT;
        imeHotkeyMods_ = mods;

        v = RegReadDword(L"ImeHotkeyVk", ok);
        UINT vk = ok ? (UINT)v : (UINT)'S';
        if (vk == 0 || IsModifierVk(vk)) vk = (UINT)'S';
        imeHotkeyVk_ = vk;

        DWORD extra = RegReadDword(L"ImeQuickReplyExtraCount", ok);
        imeQuickReplyExtraCount_ = ok ? (int)(extra > (DWORD)kImeQuickReplyMaxExtra
                                                  ? kImeQuickReplyMaxExtra : extra) : 0;

        const int active = QuickReplyActiveCount();
        for (int i = 0; i < kImeQuickReplyMaxCount; ++i)
        {
            imeQuickReplyRegistered_[i] = false;
            if (i >= active)
            {
                // 未启用的新增槽位保持空白默认状态，避免残留上一次删除的内容
                imeQuickReplies_[i].clear();
                imeQuickReplyMods_[i] = MOD_ALT;
                imeQuickReplyVk_[i] = QuickReplyDefaultVk(i);
                continue;
            }
            const std::wstring suffix = std::to_wstring(i);
            const std::wstring textName = L"ImeQuickReplyText" + suffix;
            std::wstring text;
            const wchar_t* defText = i < kImeQuickReplyBaseCount ? kDefaultQuickReplies[i] : L"";
            imeQuickReplies_[i] = RegReadStringEx(textName.c_str(), &text)
                                      ? text : defText;

            const std::wstring modsName = L"ImeQuickReplyMods" + suffix;
            v = RegReadDword(modsName.c_str(), ok);
            UINT qmods = ok ? (UINT)(v & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN)) : MOD_ALT;
            if (qmods == 0) qmods = MOD_ALT;
            imeQuickReplyMods_[i] = qmods;

            const std::wstring vkName = L"ImeQuickReplyVk" + suffix;
            v = RegReadDword(vkName.c_str(), ok);
            const UINT defVk = QuickReplyDefaultVk(i);
            UINT qvk = ok ? (UINT)v : defVk;
            if (qvk == 0 || IsModifierVk(qvk)) qvk = defVk;
            imeQuickReplyVk_[i] = qvk;
        }
    }

    void MainWindow::SaveImeSettings()
    {
        RegWriteDword(L"ImeEnabled", imeEnabled_ ? 1u : 0u);
        RegWriteDword(L"ImeHotkeyMods", (DWORD)imeHotkeyMods_);
        RegWriteDword(L"ImeHotkeyVk", (DWORD)imeHotkeyVk_);
        RegWriteDword(L"ImeQuickReplyExtraCount", (DWORD)imeQuickReplyExtraCount_);
        for (int i = 0; i < kImeQuickReplyMaxCount; ++i)
        {
            const std::wstring suffix = std::to_wstring(i);
            RegWriteString((L"ImeQuickReplyText" + suffix).c_str(), imeQuickReplies_[i]);
            RegWriteDword((L"ImeQuickReplyMods" + suffix).c_str(), (DWORD)imeQuickReplyMods_[i]);
            RegWriteDword((L"ImeQuickReplyVk" + suffix).c_str(), (DWORD)imeQuickReplyVk_[i]);
        }
    }

    std::wstring MainWindow::HotkeyToText(UINT mods, UINT vk)
    {
        std::wstring s;
        auto add = [&s](const wchar_t* part) {
            if (!s.empty()) s += L" + ";
            s += part;
        };
        if (mods & MOD_CONTROL) add(L"Ctrl");
        if (mods & MOD_ALT) add(L"Alt");
        if (mods & MOD_SHIFT) add(L"Shift");
        if (mods & MOD_WIN) add(L"Win");

        wchar_t key[24] = { 0 };
        if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9'))
        {
            key[0] = (wchar_t)vk;
            key[1] = 0;
        }
        else if (vk >= VK_F1 && vk <= VK_F24)
        {
            swprintf_s(key, L"F%u", vk - VK_F1 + 1);
        }
        else
        {
            switch (vk)
            {
            case VK_SPACE: wcscpy_s(key, L"Space"); break;
            case VK_RETURN: wcscpy_s(key, L"Enter"); break;
            case VK_TAB: wcscpy_s(key, L"Tab"); break;
            case VK_BACK: wcscpy_s(key, L"Backspace"); break;
            case VK_INSERT: wcscpy_s(key, L"Insert"); break;
            case VK_DELETE: wcscpy_s(key, L"Delete"); break;
            case VK_HOME: wcscpy_s(key, L"Home"); break;
            case VK_END: wcscpy_s(key, L"End"); break;
            case VK_PRIOR: wcscpy_s(key, L"PageUp"); break;
            case VK_NEXT: wcscpy_s(key, L"PageDown"); break;
            case VK_UP: wcscpy_s(key, L"Up"); break;
            case VK_DOWN: wcscpy_s(key, L"Down"); break;
            case VK_LEFT: wcscpy_s(key, L"Left"); break;
            case VK_RIGHT: wcscpy_s(key, L"Right"); break;
            default: swprintf_s(key, L"VK_%02X", vk); break;
            }
        }
        if (!s.empty()) s += L" + ";
        s += key;
        return s;
    }

    std::wstring MainWindow::ImeHotkeyText() const
    {
        return HotkeyToText(imeHotkeyMods_, imeHotkeyVk_);
    }

    void MainWindow::UnregisterImeHotkey()
    {
        if (imeHotkeyRegistered_ && hwnd_)
            UnregisterHotKey(hwnd_, kImeHotkeyId);
        imeHotkeyRegistered_ = false;
        imeHotkeyHeld_ = false;
        if (hwnd_)
        {
            // 逐个注销全部快捷回复槽位（不论上次是否注册成功）：删除/重排快捷回复后槽位 ID
            // 会被复用，若只按“已注册”标记注销，遗漏的旧 ID 会让 RegisterHotKey 报 1409
            // 并残留无法触发的幽灵热键。
            for (int i = 0; i < kImeQuickReplyMaxCount; ++i)
                UnregisterHotKey(hwnd_, kImeQuickReplyIdBase + i);
        }
        for (int i = 0; i < kImeQuickReplyMaxCount; ++i)
            imeQuickReplyRegistered_[i] = false;
    }

    void MainWindow::RegisterImeHotkey()
    {
        UnregisterImeHotkey();
        if (imeEnabled_ && hwnd_)
        {
            // 仍用 RegisterHotKey 占住组合键并检测冲突；按住/松开的完整流程由低级键盘钩子跟踪
            if (RegisterHotKey(hwnd_, kImeHotkeyId, imeHotkeyMods_ | MOD_NOREPEAT, imeHotkeyVk_))
            {
                imeHotkeyRegistered_ = true;
                UiLog((L"ime: hotkey registered " + ImeHotkeyText()).c_str());
            }
            else
            {
                UiLog((L"ime: hotkey register failed err=" + std::to_wstring(GetLastError())).c_str());
            }

            for (int i = 0; i < QuickReplyActiveCount(); ++i)
            {
                if (RegisterHotKey(hwnd_, kImeQuickReplyIdBase + i,
                                   imeQuickReplyMods_[i] | MOD_NOREPEAT, imeQuickReplyVk_[i]))
                {
                    imeQuickReplyRegistered_[i] = true;
                    UiLog((L"ime: quick reply hotkey registered "
                           + HotkeyToText(imeQuickReplyMods_[i], imeQuickReplyVk_[i])).c_str());
                }
                else
                {
                    UiLog((L"ime: quick reply hotkey register failed slot="
                           + std::to_wstring(i + 1) + L" err=" + std::to_wstring(GetLastError())).c_str());
                }
            }
        }
        UpdateImeKeyboardHook();
        UpdateImeHotkeyUi();
    }

    void MainWindow::UpdateImeHotkeyUi()
    {
        if (ImeHotkeyButton())
        {
            if (imeHotkeyCapture_ && imeHotkeyCaptureSlot_ == 0)
                ImeHotkeyButton().Content(box_value(hstring(i18n::Tr(L"请按下快捷键..."))));
            else
                ImeHotkeyButton().Content(box_value(hstring(ImeHotkeyText())));
        }
        if (ImeHotkeyStatus())
        {
            if (imeEnabled_ && !imeHotkeyRegistered_)
            {
                ImeHotkeyStatus().Text(hstring(i18n::Tr(L"快捷键注册失败，可能已被其他程序占用，请更换快捷键。")));
                ImeHotkeyStatus().Visibility(Visibility::Visible);
            }
            else
            {
                ImeHotkeyStatus().Visibility(Visibility::Collapsed);
            }
        }
        UpdateImeQuickReplyUi();
    }

    winrt::Microsoft::UI::Xaml::Controls::Button MainWindow::QuickReplyHotkeyButtonAt(int index)
    {
        switch (index)
        {
        case 0: return QuickReplyHotkeyButton1();
        case 1: return QuickReplyHotkeyButton2();
        case 2: return QuickReplyHotkeyButton3();
        case 3: return QuickReplyHotkeyButton4();
        case 4: return QuickReplyHotkeyButton5();
        case 5: return QuickReplyHotkeyButton6();
        case 6: return QuickReplyHotkeyButton7();
        case 7: return QuickReplyHotkeyButton8();
        case 8: return QuickReplyHotkeyButton9();
        case 9: return QuickReplyHotkeyButton10();
        default: return nullptr;
        }
    }

    winrt::Microsoft::UI::Xaml::Controls::TextBox MainWindow::QuickReplyTextBoxAt(int index)
    {
        switch (index)
        {
        case 0: return QuickReplyTextBox1();
        case 1: return QuickReplyTextBox2();
        case 2: return QuickReplyTextBox3();
        case 3: return QuickReplyTextBox4();
        case 4: return QuickReplyTextBox5();
        case 5: return QuickReplyTextBox6();
        case 6: return QuickReplyTextBox7();
        case 7: return QuickReplyTextBox8();
        case 8: return QuickReplyTextBox9();
        case 9: return QuickReplyTextBox10();
        default: return nullptr;
        }
    }

    winrt::Microsoft::UI::Xaml::Controls::Button MainWindow::QuickReplyDeleteButtonAt(int index)
    {
        switch (index)
        {
        case 5: return QuickReplyDeleteButton6();
        case 6: return QuickReplyDeleteButton7();
        case 7: return QuickReplyDeleteButton8();
        case 8: return QuickReplyDeleteButton9();
        case 9: return QuickReplyDeleteButton10();
        default: return nullptr;
        }
    }

    void MainWindow::UpdateImeQuickReplyUi()
    {
        const int active = QuickReplyActiveCount();
        for (int i = 0; i < kImeQuickReplyMaxCount; ++i)
        {
            const Visibility vis = (i < active) ? Visibility::Visible : Visibility::Collapsed;
            const bool isExtra = i >= kImeQuickReplyBaseCount;
            if (auto button = QuickReplyHotkeyButtonAt(i))
            {
                if (isExtra) button.Visibility(vis);
                if (imeHotkeyCapture_ && imeHotkeyCaptureSlot_ == i + 1)
                    button.Content(box_value(hstring(i18n::Tr(L"请按下快捷键..."))));
                else
                    button.Content(box_value(hstring(HotkeyToText(imeQuickReplyMods_[i], imeQuickReplyVk_[i]))));
            }
            if (auto box = QuickReplyTextBoxAt(i))
            {
                if (isExtra) box.Visibility(vis);
                const std::wstring current = box.Text().c_str();
                if (current != imeQuickReplies_[i])
                    box.Text(hstring(imeQuickReplies_[i]));
            }
            if (auto del = QuickReplyDeleteButtonAt(i))
                del.Visibility(vis);
        }
        if (QuickReplyAddButton())
            QuickReplyAddButton().IsEnabled(imeQuickReplyExtraCount_ < kImeQuickReplyMaxExtra);
        if (QuickReplyStatus())
        {
            bool failed = false;
            if (imeEnabled_)
            {
                for (int i = 0; i < active; ++i)
                    if (!imeQuickReplyRegistered_[i]) { failed = true; break; }
            }
            if (failed)
            {
                QuickReplyStatus().Text(hstring(i18n::Tr(
                    L"快捷回复快捷键注册失败，可能已被其他程序占用或与其他快捷键冲突，请更换快捷键。")));
                QuickReplyStatus().Visibility(Visibility::Visible);
            }
            else
            {
                QuickReplyStatus().Visibility(Visibility::Collapsed);
            }
        }
    }

    void MainWindow::SetImeEnabled(bool enabled)
    {
        if (!initialized_) return;
        if (imeEnabled_ == enabled && (!ImeEnableToggle() || ImeEnableToggle().IsOn() == enabled))
            return;
        imeEnabled_ = enabled;
        if (ImeEnableToggle() && ImeEnableToggle().IsOn() != enabled)
            ImeEnableToggle().IsOn(enabled);
        if (!imeEnabled_ && imeState_ != ImeState::Idle)
            CancelImeRecognition();
        SaveImeSettings();
        RegisterImeHotkey();
    }

    void MainWindow::ImeEnableToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (!initialized_ || !ImeEnableToggle()) return;
        SetImeEnabled(ImeEnableToggle().IsOn());
    }

    void MainWindow::ImeHotkeyButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!initialized_) return;
        BeginImeHotkeyCapture(0);
    }

    void MainWindow::ImeHotkeyResetButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!initialized_) return;
        EndImeHotkeyCapture();
        imeHotkeyMods_ = MOD_ALT;
        imeHotkeyVk_ = 'S';
        SaveImeSettings();
        RegisterImeHotkey();
    }

    int MainWindow::QuickReplyIndexFromSender(IInspectable const& sender)
    {
        auto element = sender.try_as<FrameworkElement>();
        if (!element) return -1;
        const hstring tag = unbox_value_or<hstring>(element.Tag(), hstring{});
        if (tag.empty()) return -1;
        const int index = _wtoi(tag.c_str());
        return (index >= 0 && index < kImeQuickReplyMaxCount) ? index : -1;
    }

    void MainWindow::QuickReplyHotkeyButton_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (!initialized_) return;
        const int index = QuickReplyIndexFromSender(sender);
        if (index < 0) return;
        BeginImeHotkeyCapture(index + 1);
    }

    void MainWindow::QuickReplyTextBox_TextChanged(IInspectable const& sender, TextChangedEventArgs const&)
    {
        if (!initialized_) return;
        auto box = sender.try_as<TextBox>();
        if (!box) return;
        const int index = QuickReplyIndexFromSender(sender);
        if (index < 0) return;
        const std::wstring text = box.Text().c_str();
        if (imeQuickReplies_[index] == text) return;
        imeQuickReplies_[index] = text;
        SaveImeSettings();
    }

    void MainWindow::QuickReplyAddButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!initialized_) return;
        if (imeQuickReplyExtraCount_ >= kImeQuickReplyMaxExtra) return;
        EndImeHotkeyCapture();

        const int index = kImeQuickReplyBaseCount + imeQuickReplyExtraCount_;
        // 默认绑定 Alt+6 ~ Alt+9、Alt+0 中第一个未被占用的按键
        UINT vk = 0;
        for (UINT cand : kExtraQuickReplyVks)
        {
            bool used = (imeHotkeyMods_ == MOD_ALT && imeHotkeyVk_ == cand);
            for (int j = 0; j < QuickReplyActiveCount() && !used; ++j)
                if (imeQuickReplyMods_[j] == MOD_ALT && imeQuickReplyVk_[j] == cand) used = true;
            if (!used) { vk = cand; break; }
        }
        if (vk == 0) vk = QuickReplyDefaultVk(index);

        imeQuickReplies_[index].clear();
        imeQuickReplyMods_[index] = MOD_ALT;
        imeQuickReplyVk_[index] = vk;
        imeQuickReplyRegistered_[index] = false;
        ++imeQuickReplyExtraCount_;
        SaveImeSettings();
        RegisterImeHotkey();
        if (auto box = QuickReplyTextBoxAt(index))
            box.Focus(FocusState::Programmatic);
    }

    void MainWindow::QuickReplyDeleteButton_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (!initialized_) return;
        const int index = QuickReplyIndexFromSender(sender);
        if (index < kImeQuickReplyBaseCount || index >= QuickReplyActiveCount()) return;
        EndImeHotkeyCapture();

        const int active = QuickReplyActiveCount();
        for (int j = index; j < active - 1; ++j)
        {
            imeQuickReplies_[j] = imeQuickReplies_[j + 1];
            imeQuickReplyMods_[j] = imeQuickReplyMods_[j + 1];
            imeQuickReplyVk_[j] = imeQuickReplyVk_[j + 1];
        }
        const int last = active - 1;
        imeQuickReplies_[last].clear();
        imeQuickReplyMods_[last] = MOD_ALT;
        imeQuickReplyVk_[last] = QuickReplyDefaultVk(last);
        --imeQuickReplyExtraCount_;

        SaveImeSettings();
        RegisterImeHotkey();
    }

    void MainWindow::QuickReplyResetButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!initialized_) return;
        EndImeHotkeyCapture();
        ResetQuickReplyDefaults();
        SaveImeSettings();
        RegisterImeHotkey();
    }

    void MainWindow::ResetQuickReplyDefaults()
    {
        for (int i = 0; i < kImeQuickReplyBaseCount; ++i)
        {
            imeQuickReplies_[i] = kDefaultQuickReplies[i];
            imeQuickReplyMods_[i] = MOD_ALT;
            imeQuickReplyVk_[i] = QuickReplyDefaultVk(i);
        }
    }

    void MainWindow::BeginImeHotkeyCapture(int slot)
    {
        imeHotkeyCapture_ = true;
        imeHotkeyCaptureSlot_ = slot;
        if (ImeHotkeyStatus()) ImeHotkeyStatus().Visibility(Visibility::Collapsed);
        if (QuickReplyStatus()) QuickReplyStatus().Visibility(Visibility::Collapsed);
        UpdateImeHotkeyUi();
        UpdateImeKeyboardHook();
    }

    void MainWindow::EndImeHotkeyCapture()
    {
        if (!imeHotkeyCapture_) return;
        imeHotkeyCapture_ = false;
        imeHotkeyCaptureSlot_ = -1;
        UpdateImeHotkeyUi();
        UpdateImeKeyboardHook();
    }

    void MainWindow::ShowImeHotkeyCaptureError(const wchar_t* msg)
    {
        TextBlock target = (imeHotkeyCaptureSlot_ == 0) ? ImeHotkeyStatus() : QuickReplyStatus();
        if (target)
        {
            target.Text(hstring(i18n::Tr(msg)));
            target.Visibility(Visibility::Visible);
        }
    }

    void MainWindow::OnImeHotkeyCaptured(UINT vk, UINT mods)
    {
        if (!imeHotkeyCapture_) return;
        if (IsModifierVk(vk)) return;
        if (mods == 0)
        {
            ShowImeHotkeyCaptureError(L"快捷键需包含 Ctrl / Alt / Shift / Win 中的至少一个。");
            return;
        }
        const UINT masked = mods & (MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN);
        const int slot = imeHotkeyCaptureSlot_;
        if (slot == 0)
        {
            for (int i = 0; i < QuickReplyActiveCount(); ++i)
            {
                if (imeQuickReplyMods_[i] == masked && imeQuickReplyVk_[i] == vk)
                {
                    ShowImeHotkeyCaptureError(L"该快捷键已被快捷回复占用，请更换快捷键。");
                    return;
                }
            }
            imeHotkeyMods_ = masked;
            imeHotkeyVk_ = vk;
        }
        else if (slot >= 1 && slot <= QuickReplyActiveCount())
        {
            const int index = slot - 1;
            if (imeHotkeyMods_ == masked && imeHotkeyVk_ == vk)
            {
                ShowImeHotkeyCaptureError(L"该快捷键已被语音输入快捷键占用，请更换快捷键。");
                return;
            }
            for (int i = 0; i < QuickReplyActiveCount(); ++i)
            {
                if (i != index && imeQuickReplyMods_[i] == masked && imeQuickReplyVk_[i] == vk)
                {
                    ShowImeHotkeyCaptureError(L"该快捷键已被其他快捷回复占用，请更换快捷键。");
                    return;
                }
            }
            imeQuickReplyMods_[index] = masked;
            imeQuickReplyVk_[index] = vk;
        }
        else
        {
            return;
        }
        imeHotkeyCapture_ = false;
        imeHotkeyCaptureSlot_ = -1;
        SaveImeSettings();
        RegisterImeHotkey();
    }

    void MainWindow::OnImeQuickReplyHotkey(int index)
    {
        if (!imeEnabled_ || imeHotkeyCapture_) return;
        if (index < 0 || index >= QuickReplyActiveCount()) return;
        if (!imeQuickReplyRegistered_[index]) return;
        // 录音/收尾阶段不插入快捷回复，避免打断当前语音输入
        if (imeState_ == ImeState::Recording || imeState_ == ImeState::Finishing) return;
        if (imeState_ == ImeState::Ready) CancelImeRecognition();

        const std::wstring text = imeQuickReplies_[index];
        if (text.empty()) return;
        UiLog((L"ime: quick reply " + std::to_wstring(index + 1)).c_str());
        // 快捷键含 Alt/Win 时先补一个 IME 已处理按键，避免松开修饰键时触发菜单/开始菜单
        if ((imeQuickReplyMods_[index] & (MOD_ALT | MOD_WIN)) != 0)
            SendImeConsumedKey();

        // WM_HOTKEY 触发时修饰键（尤其 Alt）仍被物理按住，此时直接注入 Unicode 文本
        // 会被前台程序吞掉。先合成释放当前按下的修饰键，再立即注入文本，
        // 这样按下快捷键即可输入，无需等待用户松开 Alt。
        ReleaseImeModifiersForInjection();
        SendUnicodeText(text);
    }

    void MainWindow::ReleaseImeModifiersForInjection()
    {
        const WORD keys[] = {
            VK_LMENU, VK_RMENU, VK_LCONTROL, VK_RCONTROL,
            VK_LSHIFT, VK_RSHIFT, VK_LWIN, VK_RWIN
        };
        std::vector<INPUT> ups;
        for (WORD vk : keys)
        {
            if (GetAsyncKeyState(vk) & 0x8000)
            {
                INPUT up{};
                up.type = INPUT_KEYBOARD;
                up.ki.wVk = vk;
                up.ki.dwFlags = KEYEVENTF_KEYUP;
                up.ki.dwExtraInfo = kImeSyntheticKeyTag;
                ups.push_back(up);
            }
        }
        if (!ups.empty())
            SendInput((UINT)ups.size(), ups.data(), sizeof(INPUT));
    }

    void MainWindow::RootGrid_KeyDown(IInspectable const&, winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        if (!imeHotkeyCapture_) return;
        const UINT vk = (UINT)e.Key();
        if (vk == VK_ESCAPE)
        {
            EndImeHotkeyCapture();
            e.Handled(true);
            return;
        }
        if (IsModifierVk(vk)) { e.Handled(true); return; }

        UINT mods = 0;
        if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
        if (GetKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
        if (GetKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
        if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) mods |= MOD_WIN;
        OnImeHotkeyCaptured(vk, mods);
        e.Handled(true);
    }

    void MainWindow::InstallImeKeyboardHook()
    {
        if (imeKeyboardHook_ || !hwnd_) return;
        imeKeyboardHook_ = SetWindowsHookExW(
            WH_KEYBOARD_LL, &MainWindow::ImeKeyboardHookProc, GetModuleHandleW(nullptr), 0);
    }

    void MainWindow::UninstallImeKeyboardHook()
    {
        if (!imeKeyboardHook_) return;
        UnhookWindowsHookEx(imeKeyboardHook_);
        imeKeyboardHook_ = nullptr;
    }

    void MainWindow::UpdateImeKeyboardHook()
    {
        // 输入法启用且快捷键注册成功时钩子需要常驻：这样按住/松开的整个过程都能跟踪到，
        // 同时负责候选框的 Enter/Esc；录制新快捷键期间也必须安装。
        if (imeHotkeyCapture_ || (imeEnabled_ && imeHotkeyRegistered_))
            InstallImeKeyboardHook();
        else
            UninstallImeKeyboardHook();
    }

    LRESULT CALLBACK MainWindow::ImeKeyboardHookProc(int nCode, WPARAM wParam, LPARAM lParam)
    {
        MainWindow* self = s_instance;
        if (nCode == HC_ACTION && self && self->hwnd_)
        {
            auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
            const bool down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            const bool up = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
            if (kb)
            {
                const UINT vk = kb->vkCode;
                if (kb->dwExtraInfo == kImeSyntheticKeyTag)
                    return CallNextHookEx(self->imeKeyboardHook_, nCode, wParam, lParam);
                if (self->imeHotkeyCapture_)
                {
                    if (!down) return CallNextHookEx(self->imeKeyboardHook_, nCode, wParam, lParam);
                    if (vk == VK_ESCAPE)
                    {
                        PostMessageW(self->hwnd_, kMsgImeCaptureCancel, 0, 0);
                        return 1;
                    }
                    if (!IsModifierVk(vk))
                    {
                        UINT mods = 0;
                        if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
                        if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
                        if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
                        if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) mods |= MOD_WIN;
                        PostMessageW(self->hwnd_, kMsgImeCaptureKey, (WPARAM)vk, (LPARAM)mods);
                        return 1;
                    }
                    return CallNextHookEx(self->imeKeyboardHook_, nCode, wParam, lParam);
                }

                if (down)
                {
                    // 按住说话：按下匹配到快捷键时开始识别并拦截按键；
                    // 按住不放产生的自动重复也要一并吞掉。
                    if (vk == self->imeHotkeyVk_)
                    {
                        if (self->imeHotkeyHeld_) return 1;
                        if (self->imeEnabled_ && self->imeHotkeyRegistered_)
                        {
                            UINT mods = 0;
                            if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
                            if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
                            if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
                            if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) mods |= MOD_WIN;
                            if (mods == self->imeHotkeyMods_)
                            {
                                self->imeHotkeyHeld_ = true;
                                PostMessageW(self->hwnd_, kMsgImeHotkeyDown, 0, 0);
                                return 1;
                            }
                        }
                    }

                    // 候选框就绪时吞掉 Enter 并提交；Esc 取消当前识别/候选
                    if (self->imeState_ == ImeState::Ready && vk == VK_RETURN)
                    {
                        PostMessageW(self->hwnd_, kMsgImeCommit, 0, 0);
                        return 1;
                    }
                    if (vk == VK_ESCAPE && self->imeState_ != ImeState::Idle)
                    {
                        PostMessageW(self->hwnd_, kMsgImeCancel, 0, 0);
                        return 1;
                    }
                }
                else if (up && vk == self->imeHotkeyVk_ && self->imeHotkeyHeld_)
                {
                    self->imeHotkeyHeld_ = false;
                    PostMessageW(self->hwnd_, kMsgImeHotkeyUp, 0, 0);
                    return 1;
                }
            }
        }
        return CallNextHookEx(self ? self->imeKeyboardHook_ : nullptr, nCode, wParam, lParam);
    }

    void MainWindow::OnImeHotkeyDown()
    {
        if (!imeEnabled_ || !imeHotkeyRegistered_ || imeHotkeyCapture_) return;
        UiLog(L"ime: hotkey down");
        // 快捷键含 Alt/Win 时，目标窗口只收到修饰键按下、收不到被拦截的主键，
        // 松开修饰键会被当作单独的 Alt/Win 敲击（触发菜单/开始菜单并把焦点带出输入框）。
        // 先向目标窗口补一个 IME 已处理按键（VK_PROCESSKEY），让修饰键正常释放而不触发菜单。
        if ((imeHotkeyMods_ & (MOD_ALT | MOD_WIN)) != 0)
            SendImeConsumedKey();
        switch (imeState_)
        {
        case ImeState::Preparing:
            // 正在等待模型/麦克风就绪（按住期间的重复按下），忽略
            break;
        case ImeState::Recording:
            // 已在录音中（按住期间的自动重复），忽略
            break;
        case ImeState::Finishing:
            // 上一轮还在收尾：等它结束后如果仍按住，再开始新一轮
            imeStartPending_ = true;
            break;
        case ImeState::Ready:
            // 重新按住快捷键：旧候选被新一轮识别替换
            StartImeRecognition();
            break;
        case ImeState::Idle:
        default:
            StartImeRecognition();
            break;
        }
    }

    void MainWindow::OnImeHotkeyUp()
    {
        if (!imeEnabled_ || !imeHotkeyRegistered_ || imeHotkeyCapture_) return;
        UiLog(L"ime: hotkey up");
        if (imeState_ == ImeState::Recording)
        {
            StopImeRecording();
        }
        else if (imeState_ == ImeState::Preparing)
        {
            // 还没等到模型/麦克风就绪就松开了：取消这次尚未开始的识别
            CancelImeRecognition();
        }
        else if (imeState_ == ImeState::Finishing)
        {
            // 新一轮还没真正开始就松开了：取消排队
            imeStartPending_ = false;
        }
    }

    // 输入法准备阶段就绪检查：只有模型加载完成且麦克风已打开才切换到麦克风图标
    void MainWindow::CheckImeReady()
    {
        if (imeState_ != ImeState::Preparing) return;
        if (!serveModelLoaded_ || !serveMicOpen_) return;
        imeState_ = ImeState::Recording;
        UiLog(L"ime: model+mic ready, start recording");
        imePopup_.ShowRecording();
        UpdateImeKeyboardHook();
    }

    void MainWindow::StartImeRecognition()
    {
        if (!imeEnabled_ || !imeHotkeyRegistered_) return;
        if (imeState_ == ImeState::Preparing || imeState_ == ImeState::Recording ||
            imeState_ == ImeState::Finishing) return;
        // 服务完全不可用时才直接提示；服务仍在初始化或模型待机/回载时进入加载态等待
        if (serveDead_ || !AsrServiceRunning())
        {
            imePopup_.ShowMessage(i18n::Tr(L"语音模型尚未就绪，请稍候再试"));
            return;
        }
        if (recognizing_ || serveMode_.load() != 0)
        {
            imePopup_.ShowMessage(i18n::Tr(L"当前正在识别，请先结束"));
            return;
        }
        if (imeHotkeyCapture_) return;

        if (worker_.joinable()) worker_.join();
        if (imeWorker_.joinable()) imeWorker_.join();

        DeleteFileW(imeStopFile_.c_str());
        ResetServeCommand();
        imeText_.clear();
        imePartial_.clear();
        imeDiscard_ = false;
        imeStartPending_ = false;
        imeState_ = ImeState::Preparing;
        const uint64_t gen = ++imeGen_;
        serveMode_ = 3;

        // 先显示加载图标；等服务端 MODELSTATE loaded 与 MICSTATE open 两个信号都到达
        // 才调用 CheckImeReady 切换到麦克风图标（后台模型待机回载时尤其明显）
        imePopup_.ShowLoading();
        UiLog(L"ime: preparing (loading icon)");
        UpdateImeKeyboardHook();

        const std::wstring dev = micDevice_ >= 0 ? std::to_wstring(micDevice_) : L"-";
        if (!AsrServiceSend(L"MIC\t" + dev + L"\t" + imeStopFile_))
        {
            serveMode_ = 0;
            imeState_ = ImeState::Idle;
            imePopup_.ShowMessage(i18n::Tr(L"无法启动语音识别"));
            return;
        }

        // 若模型与麦克风本来就在就绪状态，无需等额外回调即可立即进入录音
        CheckImeReady();

        imeWorker_ = std::thread([this, gen]()
        {
            WaitServeEnd(30 * 60 * 1000);
            std::wstring err;
            {
                std::lock_guard<std::mutex> lk(serveMutex_);
                err = errorText_;
            }
            if (serveMode_.load() == 3) serveMode_ = 0;
            MainWindow* self = s_instance;
            if (!self) return;
            self->RunOnUi([self, gen, err]()
            {
                if (MainWindow::s_instance != self) return;
                self->FinalizeImeRecognition(gen, err);
            });
        });
    }

    void MainWindow::StopImeRecording()
    {
        if (imeState_ != ImeState::Recording) return;
        HANDLE h = CreateFileW(imeStopFile_.c_str(), GENERIC_WRITE, 0, NULL,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        imeState_ = ImeState::Finishing;
        imePopup_.SetFinishing(imeText_ + imePartial_);
    }

    void MainWindow::CancelImeRecognition()
    {
        if (imeState_ == ImeState::Idle) return;
        imeStartPending_ = false;
        if (imeState_ == ImeState::Preparing || imeState_ == ImeState::Recording)
        {
            HANDLE h = CreateFileW(imeStopFile_.c_str(), GENERIC_WRITE, 0, NULL,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            imeDiscard_ = true;
            imeState_ = ImeState::Finishing;
        }
        else if (imeState_ == ImeState::Finishing)
        {
            imeDiscard_ = true;
        }
        else if (imeState_ == ImeState::Ready)
        {
            imeState_ = ImeState::Idle;
            imeText_.clear();
        }
        imePartial_.clear();
        UpdateImeKeyboardHook();
        imePopup_.Hide();
    }

    void MainWindow::FinalizeImeRecognition(uint64_t gen, const std::wstring& error)
    {
        if (gen != imeGen_) return;
        if (serveMode_.load() == 3) serveMode_ = 0;

        const bool discard = imeDiscard_;
        imeDiscard_ = false;
        // 收尾期间用户又按住了快捷键：等这轮收尾完成后如果手还没松开，直接开始新一轮
        const bool restart = imeStartPending_ && imeHotkeyHeld_;
        imeStartPending_ = false;
        if (discard)
        {
            imeState_ = ImeState::Idle;
            imeText_.clear();
            imePartial_.clear();
            UpdateImeKeyboardHook();
            imePopup_.Hide();
            if (restart) StartImeRecognition();
            return;
        }
        if (imeState_ != ImeState::Finishing && imeState_ != ImeState::Recording &&
            imeState_ != ImeState::Preparing)
            return;

        if (restart)
        {
            imeState_ = ImeState::Idle;
            imeText_.clear();
            imePartial_.clear();
            StartImeRecognition();
            return;
        }

        if (!error.empty())
        {
            imeState_ = ImeState::Idle;
            imeText_.clear();
            imePartial_.clear();
            UpdateImeKeyboardHook();
            imePopup_.ShowMessage(error);
            return;
        }
        // 准备阶段（未开始录音）收到 END：可能被取消/未采集到音频，直接回收浮窗
        if (imeState_ == ImeState::Preparing)
        {
            imeState_ = ImeState::Idle;
            imeText_.clear();
            imePartial_.clear();
            UpdateImeKeyboardHook();
            imePopup_.Hide();
            return;
        }
        if (imeText_.empty())
        {
            // 没有识别到有效文字时直接退出浮窗，不显示多余的提示
            imeState_ = ImeState::Idle;
            imePartial_.clear();
            UpdateImeKeyboardHook();
            imePopup_.Hide();
            return;
        }

        imeState_ = ImeState::Ready;
        imePartial_.clear();
        imePopup_.ShowReady(imeText_);
    }

    void MainWindow::CommitImeText()
    {
        if (imeState_ != ImeState::Ready) return;
        const std::wstring text = imeText_;
        imeState_ = ImeState::Idle;
        imeText_.clear();
        imePartial_.clear();
        imeDiscard_ = false;
        UpdateImeKeyboardHook();
        imePopup_.Hide();
        if (!text.empty()) SendUnicodeText(text);
    }

    void MainWindow::SendImeConsumedKey()
    {
        INPUT inputs[2]{};
        inputs[0].type = INPUT_KEYBOARD;
        inputs[0].ki.wVk = VK_PROCESSKEY;
        inputs[0].ki.dwExtraInfo = kImeSyntheticKeyTag;
        inputs[1] = inputs[0];
        inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, inputs, sizeof(INPUT));
    }

    void MainWindow::SendUnicodeText(const std::wstring& text)
    {
        if (text.empty()) return;
        std::vector<INPUT> inputs;
        inputs.reserve(text.size() * 2);
        for (wchar_t ch : text)
        {
            if (ch == L'\n') ch = L'\r';
            INPUT down{};
            down.type = INPUT_KEYBOARD;
            down.ki.wVk = 0;
            down.ki.wScan = ch;
            down.ki.dwFlags = KEYEVENTF_UNICODE;
            INPUT up = down;
            up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            inputs.push_back(down);
            inputs.push_back(up);
        }
        if (!inputs.empty())
        {
            SendInput((UINT)inputs.size(), inputs.data(), sizeof(INPUT));
        }
    }

    // 麦克风按钮的指针事件不在 XAML 里挂，改由这里用 AddHandler(handledEventsToo=true) 订阅。
    // 原因：Button 的类处理器会先处理 PointerPressed 并把它标记为「已处理」，
    // 只用 XAML 属性挂的处理器在部分输入设备/主题下根本收不到回调——表现就是
    // 反复按都没反应、连状态栏都不变。handledEventsToo 保证回调一定能进来。
    void MainWindow::InitMicGesture()
    {
        auto btn = MicButton();
        if (!btn) return;

        using winrt::Microsoft::UI::Xaml::Input::PointerEventHandler;

        auto press = winrt::box_value(PointerEventHandler{ this, &MainWindow::MicButton_PointerPressed });
        auto release = winrt::box_value(PointerEventHandler{ this, &MainWindow::MicButton_PointerReleased });

        btn.AddHandler(UIElement::PointerPressedEvent(), press, true);
        btn.AddHandler(UIElement::PointerReleasedEvent(), release, true);
        btn.AddHandler(UIElement::PointerCanceledEvent(), release, true);
        btn.AddHandler(UIElement::PointerCaptureLostEvent(), release, true);
    }

    void MainWindow::MicButton_PointerPressed(IInspectable const& sender, Input::PointerRoutedEventArgs const& e)
    {
        auto el = sender.try_as<UIElement>();
        const auto pt = e.GetCurrentPoint(el);
        // 触摸/笔：接触中即为按下；鼠标：左键按下。不能用 IsLeftButtonPressed 单独判断，
        // 触摸输入下它是 false，会把所有触摸操作直接吞掉。
        if (!pt.IsInContact() && !pt.Properties().IsLeftButtonPressed()) return;

        UiLog(L"mic: pointer pressed");

        // 上一轮若仍标记为「识别中」，说明松开没被我们收到（丢了捕获/END 丢失）。
        // 用户既然能再次按下，就说明早已松手 —— 直接自愈，绝不让按钮卡死。
        if (recognizing_)
        {
            if (GetTickCount64() - micPressTick_ < 300) return;   // 同一手势的重复按下，忽略
            UiLog(L"mic: stale session, force reset");
            ResetRecognitionState();
            SetButtonsEnabled(true);
            SetBusy(false);
            SetStatus(L"就绪");
            if (MicButton()) MicButton().Content(box_value(hstring(i18n::Tr(L"按住开始识别"))));
        }

        if (el) el.CapturePointer(e.Pointer());
        StartMic();
    }

    void MainWindow::MicButton_PointerReleased(IInspectable const& sender, Input::PointerRoutedEventArgs const& e)
    {
        // PointerReleased / PointerCanceled / PointerCaptureLost 共用此处理，因此必须幂等。
        auto el = sender.try_as<UIElement>();
        const auto pt = e.GetCurrentPoint(el);

        // 指针还按着 => 只是丢了捕获或移出按钮（StartMic 改按钮文字、切 BusyRing、
        // 弹提示框都会触发），绝不能当成「松开」，否则识别刚开就被结束，看着像没反应。
        if (pt.IsInContact() || pt.Properties().IsLeftButtonPressed())
        {
            if (el) el.CapturePointer(e.Pointer());   // 重新捕获，保证真正松开时还能收到
            return;
        }

        if (!recognizing_) return;
        UiLog(L"mic: pointer released -> stop");
        StopMic();
    }

    void MainWindow::FileButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (recognizing_) return;
        std::wstring path = PickFile(L"音频文件 (*.wav;*.mp3;*.flac;*.ogg;*.m4a)",
                                     L"*.wav;*.mp3;*.flac;*.ogg;*.m4a", L"选择音频文件");
        if (path.empty()) return;
        StartFile(path);
    }

    void MainWindow::CopyButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::wstring s = ResultBox() ? std::wstring(ResultBox().Text().c_str()) : std::wstring();
        if (s.find_first_not_of(L" \t\r\n") == std::wstring::npos) { ShowInfo(L"当前没有识别结果可复制"); return; }
        Windows::ApplicationModel::DataTransfer::DataPackage pkg;
        pkg.SetText(hstring(s));
        Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(pkg);
        SetStatus(L"识别结果已复制到剪贴板");
    }

    void MainWindow::SaveButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::wstring s = ResultBox() ? std::wstring(ResultBox().Text().c_str()) : std::wstring();
        if (s.find_first_not_of(L" \t\r\n") == std::wstring::npos) { ShowInfo(L"当前没有识别结果可保存"); return; }

        std::wstring dir = PathJoin(root_, L"Result");
        SHCreateDirectoryExW(NULL, dir.c_str(), NULL);

        SYSTEMTIME st = { 0 };
        GetLocalTime(&st);
        auto pad2 = [](int v) { std::wstring r = std::to_wstring(v); return r.size() < 2 ? L"0" + r : r; };
        std::wstring base = L"result_" + std::to_wstring(st.wYear) + pad2(st.wMonth) + pad2(st.wDay)
            + L"_" + pad2(st.wHour) + pad2(st.wMinute) + pad2(st.wSecond);

        std::wstring path;
        for (int i = 0; i < 1000; ++i)
        {
            std::wstring name = base + (i > 0 ? L"_" + std::to_wstring(i) : L"") + L".txt";
            std::wstring cand = PathJoin(dir, name);
            if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) { path = cand; break; }
        }
        if (path.empty()) { ShowInfo(L"无法生成保存文件名"); return; }

        std::string utf8 = WideToUtf8(s);
        HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hf == INVALID_HANDLE_VALUE) { ShowInfo(L"保存失败：无法创建文件"); return; }
        DWORD wb = 0;
        const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
        WriteFile(hf, bom, 3, &wb, NULL);
        WriteFile(hf, utf8.data(), (DWORD)utf8.size(), &wb, NULL);
        CloseHandle(hf);
        SetStatus(L"结果已保存到 Result\\" + BaseName(path));
    }

    void MainWindow::ClearButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (ResultBox()) ResultBox().Text(L"");
        SetStatus(L"文本框已清空");
    }

    void MainWindow::MicRefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshMicDevices();
    }

    void MainWindow::MicCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (!initialized_) return;
        if (!MicCombo()) return;
        const int sel = MicCombo().SelectedIndex();
        if (sel < 0 || sel >= (int)micDevices_.size()) return;
        if (sel == micDevice_) return;
        micDevice_ = sel;
        // 通知服务端换设备：下次按住用新设备，旧设备先关掉
        AsrServiceSend(L"MICDEV\t" + std::to_wstring(sel));
    }

    void MainWindow::ModelButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (recognizing_ || imeState_ != ImeState::Idle) { ShowInfo(L"请先停止识别再更换模型"); return; }
        std::wstring path = PickFile(L"识别模型 (*.gguf)", L"*.gguf", L"更换识别模型", ModelPickerDir());
        if (path.empty()) return;
        modelFile_ = path;
        RefreshModelLabel();
        StartServe();
    }

    void MainWindow::HelpButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowInfo(i18n::Tr(L"按住「按住开始识别」说话，松开即出结果；「选择音频文件」可转写 wav/mp3 等音频。") + L"\n" +
                 i18n::Tr(L"模型、麦克风、灵敏度、语言、GPU 加速均可在「设置」页调整。"));
    }

    void MainWindow::AboutButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // 官网以可点击链接的形式出现，免费声明固定跟在简介后面
        ShowInfoWithLink(std::wstring(APP_NAME_VERSION) + L"\n" +
                         i18n::Tr(L"基于 llama.cpp + Qwen3-ASR 的本地离线语音识别工具。") + L"\n" +
                         i18n::Tr(L"该软件完全免费，谨防上当受骗"));
    }

    void MainWindow::UpdateButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        StartUpdateCheck(true);
    }

    // 检查更新：所有网络操作都在独立线程里完成，界面线程只负责最后弹窗口或提示，
    // 因此离线、超时、DNS 失败都不会卡住识别服务或界面。
    void MainWindow::StartUpdateCheck(bool manual)
    {
        if (manual) updateManualWanted_ = true;
        if (updateChecking_.exchange(true))
        {
            // 已有请求在跑（例如启动时的静默检查还没返回）：不重复发请求，
            // 但记下这次是用户主动点的，等结果回来照样回显。
            if (manual) SetStatus(L"正在检查更新...");
            return;
        }

        if (manual)
        {
            SetStatus(L"正在检查更新...");
            if (UpdateButton()) UpdateButton().IsEnabled(false);
        }

        // 先把调度器拿到手：线程里不再访问 this 的成员，窗口先关掉也安全
        auto dq = dispatcher_;

        std::thread([dq, manual]()
        {
            // 自动检查（启动时）稍等一下再发请求：窗口完全显示后再弹窗口，
            // 否则 ContentDialog 可能拿不到 XamlRoot 而退化成状态栏文字。
            if (!manual) Sleep(2000);

            // GitHub 最新发行版（API 不可用时自动走 Atom + expanded_assets 备用渠道）
            const update_check::RemoteVersion remote =
                update_check::Check(update_check::kReleasesLatestApiUrl, 8000);

            if (!dq) return;
            // TryEnqueue 在窗口已销毁、队列已关闭时返回 false，直接丢弃结果即可
            dq.TryEnqueue([manual, remote]()
            {
                if (auto* self = MainWindow::s_instance)
                    self->OnUpdateChecked(manual, remote);
            });
        }).detach();
    }

    void MainWindow::OnUpdateChecked(bool manual, const update_check::RemoteVersion& remote)
    {
        updateChecking_ = false;
        // 用户在这轮检查进行中又点过按钮时，也要把结果告诉他
        const bool showResult = manual || updateManualWanted_.exchange(false);
        if (showResult && UpdateButton()) UpdateButton().IsEnabled(true);

        if (remote.ok)
        {
            const bool newer = update_check::IsNewer(remote, APP_VERSION_MAJOR, APP_VERSION_MINOR,
                                                     APP_VERSION_PATCH, APP_VERSION_STAGE);
            if (newer)
            {
                if (!showResult)
                {
                    // 启动后的自动检查：用户已跳过该版本，或窗口已收进托盘/静默启动时不打扰
                    const std::wstring skipped = RegReadString(L"SkippedUpdateVersion");
                    if (!skipped.empty() && update_check::IsSameVersion(remote, skipped)) return;
                    if (hiddenToTray_ || silentStart_ || dialogOpen_) return;
                }
                else if (hiddenToTray_ || dialogOpen_)
                {
                    SetStatus(L"发现新版本：" + remote.text);
                    return;
                }
                SetStatus(L"发现新版本：" + remote.text);
                ShowUpdateDialog(remote, true);
                return;
            }

            // 已是最新版本：自动检查保持静默；手动检查仍弹出更新界面显示 GitHub 发行说明
            if (!showResult) return;
            SetStatus(L"当前已是最新版本");
            if (hiddenToTray_ || dialogOpen_) return;
            ShowUpdateDialog(remote, false);
            return;
        }

        // 自动检查：无网络、解析失败都保持静默，用户无感知
        if (!showResult) return;

        if (!remote.reachable)
        {
            if (remote.httpStatus == 403 || remote.httpStatus == 429)
            {
                ShowInfo(i18n::Tr(L"GitHub 更新服务拒绝了本次请求（可能触发了访问频率限制），请稍后再试。"));
                SetStatus(L"GitHub 更新服务拒绝了本次请求，请稍后再试");
            }
            else if (remote.httpStatus == 404)
            {
                ShowInfo(i18n::Tr(L"没有找到已发布的 GitHub 发行版，请稍后再试。"));
                SetStatus(L"没有找到已发布的 GitHub 发行版，请稍后再试。");
            }
            else
            {
                ShowInfo(i18n::Tr(L"无法连接到 GitHub 更新服务，请稍后再试。"));
                SetStatus(L"无法连接到 GitHub 更新服务，请稍后再试。");
            }
        }
        else
        {
            ShowInfo(i18n::Tr(L"更新信息解析失败，请稍后再试。"));
            SetStatus(L"更新信息解析失败，请稍后再试。");
        }
    }

    // 更新临时目录：程序根目录下的 update\（安装版与程序目录一致）
    std::wstring MainWindow::UpdateFolder() const
    {
        return PathJoin(root_.empty() ? GetExeDir() : root_, L"update");
    }

    // 启动时清理上次更新安装完成后可能残留的 update 临时目录。
    // 安装程序退出前也会尝试删除；这里重试几次，正在退出/被杀掉的安装程序释放文件后即可删干净。
    // 若检测到安装程序仍在运行（例如旧版本被手动重新打开），跳过删除，避免误删正在使用的更新包。
    void MainWindow::CleanupUpdateFolderAsync()
    {
        const std::wstring dir = UpdateFolder();
        if (dir.empty()) return;
        std::thread([dir]()
        {
            for (int i = 0; i < 12; ++i)
            {
                if (!DirExists(dir)) return;
                if (IsInstallerProcessRunning())
                {
                    Sleep(500);
                    continue;
                }
                if (update_check::RemoveDirTree(dir)) return;
                Sleep(500);
            }
        }).detach();
    }

    // 更新界面：同步展示 GitHub 最新版本的发行说明；
    // 有新版本时提供「立即更新 / 跳过该版本 / 暂不更新」，已是最新版时只显示提示与发行说明。
    void MainWindow::ShowUpdateDialog(const update_check::RemoteVersion& remote, bool newer)
    {
        try
        {
            StackPanel panel;
            panel.Spacing(8);

            TextBlock notice;
            notice.Text(hstring(i18n::Tr(newer ? L"发现新版本" : L"当前已是最新版本。")));
            notice.FontSize(18);
            panel.Children().Append(notice);

            TextBlock versionInfo;
            versionInfo.Text(hstring(std::wstring(i18n::Tr(L"最新版本：")) + remote.text + L"\n" +
                                     std::wstring(i18n::Tr(L"当前版本：")) + APP_VERSION_DISPLAY));
            versionInfo.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(versionInfo);

            TextBlock notesHeader;
            notesHeader.Text(hstring(i18n::Tr(L"更新内容")));
            notesHeader.FontSize(14);
            panel.Children().Append(notesHeader);

            TextBlock notesBlock;
            notesBlock.Text(hstring(remote.notes.empty() ? i18n::Tr(L"暂无发行说明。") : remote.notes));
            notesBlock.TextWrapping(TextWrapping::Wrap);
            notesBlock.IsTextSelectionEnabled(true);

            ScrollViewer scroll;
            scroll.MaxHeight(240);
            scroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
            scroll.Content(notesBlock);
            panel.Children().Append(scroll);

            if (!remote.htmlUrl.empty())
            {
                HyperlinkButton link;
                link.Content(box_value(hstring(i18n::Tr(L"在 GitHub 查看发行版"))));
                link.Padding(Thickness{ 0, 0, 0, 0 });
                link.MinHeight(0);
                link.MinWidth(0);
                const std::wstring url = remote.htmlUrl;
                link.Click([url](IInspectable const&, RoutedEventArgs const&)
                {
                    update_check::OpenUrl(url);
                });
                panel.Children().Append(link);
            }

            TextBlock progressText;
            progressText.TextWrapping(TextWrapping::Wrap);
            progressText.FontSize(12);
            progressText.Visibility(Visibility::Collapsed);
            panel.Children().Append(progressText);

            ProgressBar progressBar;
            progressBar.Minimum(0);
            progressBar.Maximum(100);
            progressBar.Value(0);
            progressBar.Visibility(Visibility::Collapsed);
            panel.Children().Append(progressBar);

            auto dlg = ContentDialog();
            dlg.Title(box_value(hstring(i18n::Tr(L"软件更新"))));
            dlg.Content(panel);
            if (RootGrid()) dlg.XamlRoot(RootGrid().XamlRoot());

            winrt::event_token primaryTok{};
            winrt::event_token secondaryTok{};
            winrt::event_token closingTok{};

            if (newer)
            {
                dlg.PrimaryButtonText(hstring(i18n::Tr(L"立即更新")));
                dlg.SecondaryButtonText(hstring(i18n::Tr(L"跳过该版本")));
                dlg.CloseButtonText(hstring(i18n::Tr(L"暂不更新")));
                dlg.DefaultButton(ContentDialogButton::Primary);

                if (!remote.hasUpdateAsset || remote.updateAsset.downloadUrl.empty())
                {
                    dlg.IsPrimaryButtonEnabled(false);
                    progressText.Visibility(Visibility::Visible);
                    progressText.Text(hstring(i18n::Tr(
                        L"该版本未提供可用的更新包，请前往 GitHub Releases 页面下载。")));
                }

                const update_check::RemoteVersion remoteCopy = remote;
                primaryTok = dlg.PrimaryButtonClick(
                    [this, remoteCopy, dlg, progressText, progressBar](
                        ContentDialog const&, ContentDialogButtonClickEventArgs const& args)
                {
                    args.Cancel(true);
                    try
                    {
                        this->BeginInAppUpdate(remoteCopy, dlg, progressText, progressBar);
                    }
                    catch (...)
                    {
                        this->updateDownloading_ = false;
                        this->SetStatus(L"更新启动失败");
                    }
                });
                secondaryTok = dlg.SecondaryButtonClick(
                    [this, remoteCopy](ContentDialog const&, ContentDialogButtonClickEventArgs const& args)
                {
                    if (this->updateDownloading_)
                    {
                        // 下载过程中次按钮变成「取消下载」：只置取消标记，等下载线程收尾
                        if (this->updateCancel_) this->updateCancel_->store(true);
                        args.Cancel(true);
                        return;
                    }
                    RegWriteString(L"SkippedUpdateVersion", remoteCopy.text);
                    this->SetStatus(L"已跳过该版本：" + remoteCopy.text);
                });
                closingTok = dlg.Closing(
                    [this](ContentDialog const&, ContentDialogClosingEventArgs const& args)
                {
                    if (this->updateDownloading_) args.Cancel(true);
                });
            }
            else
            {
                dlg.CloseButtonText(hstring(i18n::Tr(L"确定")));
            }

            dialogOpen_ = true;
            auto op = dlg.ShowAsync();
            op.Completed([dlg, newer, primaryTok, secondaryTok, closingTok](auto const&, auto const&)
            {
                // 释放对话框事件上的强引用，避免对话框与事件处理器互相持有
                if (newer)
                {
                    dlg.PrimaryButtonClick(primaryTok);
                    dlg.SecondaryButtonClick(secondaryTok);
                    dlg.Closing(closingTok);
                }
                if (s_instance) s_instance->dialogOpen_ = false;
            });
        }
        catch (...)
        {
            dialogOpen_ = false;
            SetStatus(L"软件更新窗口打开失败");
        }
    }

    // 软件内更新：下载 GitHub 更新包 zip -> 校验 -> 自动解压 -> 启动安装程序。
    // 下载的 zip 与解压文件都放在 update\ 临时目录，安装完成后由安装程序/新版本启动时清理。
    void MainWindow::BeginInAppUpdate(const update_check::RemoteVersion& remote,
                                      ContentDialog const& dlg,
                                      TextBlock const& progressText,
                                      ProgressBar const& progressBar)
    {
        if (updateDownloading_ || !remote.hasUpdateAsset || remote.updateAsset.downloadUrl.empty()) return;
        updateDownloading_ = true;
        if (!updateCancel_) updateCancel_ = std::make_shared<std::atomic<bool>>(false);
        updateCancel_->store(false);
        RegWriteString(L"SkippedUpdateVersion", L"");   // 开始更新后清除「跳过该版本」标记

        dlg.IsPrimaryButtonEnabled(false);
        dlg.IsSecondaryButtonEnabled(true);
        dlg.SecondaryButtonText(hstring(i18n::Tr(L"取消下载")));
        dlg.CloseButtonText(hstring(L""));
        progressText.Visibility(Visibility::Visible);
        progressText.Text(hstring(i18n::Tr(L"正在准备下载更新包…")));
        progressBar.Visibility(Visibility::Visible);
        progressBar.IsIndeterminate(true);
        progressBar.Value(0);
        SetStatus(L"正在下载更新包…");

        auto dq = dispatcher_;
        auto cancel = updateCancel_;
        const std::wstring updateDir = UpdateFolder();
        const update_check::RemoteVersion remoteCopy = remote;

        std::thread([dq, cancel, remoteCopy, updateDir, dlg, progressText, progressBar]()
        {
            auto postError = [dq, dlg, progressText, progressBar](const std::wstring& message, bool cancelled)
            {
                if (!dq) return;
                dq.TryEnqueue([dlg, progressText, progressBar, message, cancelled]()
                {
                    auto* self = MainWindow::s_instance;
                    if (!self) return;
                    self->updateDownloading_ = false;
                    dlg.IsPrimaryButtonEnabled(true);
                    dlg.IsSecondaryButtonEnabled(true);
                    dlg.SecondaryButtonText(hstring(i18n::Tr(L"跳过该版本")));
                    dlg.CloseButtonText(hstring(i18n::Tr(L"暂不更新")));
                    progressBar.IsIndeterminate(false);
                    progressBar.Value(0);
                    progressBar.Visibility(Visibility::Collapsed);
                    progressText.Visibility(Visibility::Visible);
                    progressText.Text(hstring(cancelled ? i18n::Tr(L"已取消更新。") : i18n::TrText(message)));
                    self->SetStatus(cancelled ? std::wstring(L"已取消更新") : (L"更新失败：" + message));
                });
            };
            auto postStage = [dq, dlg, progressText, progressBar](
                const std::wstring& statusZh, bool indeterminate, bool allowCancel)
            {
                if (!dq) return;
                dq.TryEnqueue([dlg, progressText, progressBar, statusZh, indeterminate, allowCancel]()
                {
                    if (auto* self = MainWindow::s_instance)
                    {
                        if (self->updateDownloading_ && !allowCancel)
                        {
                            dlg.SecondaryButtonText(hstring(i18n::Tr(L"正在更新…")));
                            dlg.IsSecondaryButtonEnabled(false);
                        }
                    }
                    progressBar.Visibility(Visibility::Visible);
                    progressBar.IsIndeterminate(indeterminate);
                    if (!indeterminate) progressBar.Value(0);
                    progressText.Visibility(Visibility::Visible);
                    progressText.Text(hstring(i18n::Tr(statusZh)));
                });
            };

            if (cancel->load())
            {
                postError(L"已取消更新。", true);
                return;
            }

            update_check::RemoveDirTree(updateDir);
            if (!update_check::EnsureDir(updateDir))
            {
                postError(L"无法创建 update 文件夹：" + updateDir, false);
                return;
            }

            std::wstring assetName = BaseName(remoteCopy.updateAsset.name);
            if (assetName.empty()) assetName = L"CivraUpdate.zip";
            const std::wstring zipPath = PathJoin(updateDir, assetName);

            std::wstring error;
            auto onProgress = [dq, cancel, progressText, progressBar](
                unsigned long long done, unsigned long long total) -> bool
            {
                if (cancel && cancel->load()) return false;
                if (dq)
                {
                    dq.TryEnqueue([progressText, progressBar, done, total]()
                    {
                        int pct = total ? (int)((done * 100ULL) / total) : 0;
                        if (pct < 0) pct = 0;
                        if (pct > 100) pct = 100;
                        progressBar.IsIndeterminate(false);
                        progressBar.Value((double)pct);
                        std::wstring line = i18n::Tr(L"正在下载更新包…") + L" " +
                                            std::to_wstring(pct) + L"% (" + FormatSize(done);
                        if (total) line += L" / " + FormatSize(total);
                        line += L")";
                        progressText.Text(hstring(line));
                    });
                }
                return true;
            };

            if (!update_check::DownloadFile(remoteCopy.updateAsset.downloadUrl, zipPath,
                                            remoteCopy.updateAsset.size, onProgress, &error, 15000))
            {
                const bool cancelled = cancel && cancel->load();
                if (error.empty()) error = cancelled ? std::wstring(L"已取消更新。") : std::wstring(L"下载更新包失败");
                postError(error, cancelled);
                return;
            }
            if (cancel && cancel->load())
            {
                postError(L"已取消更新。", true);
                return;
            }

            if (!remoteCopy.updateAsset.sha256.empty())
            {
                postStage(L"正在校验更新包…", true, false);
                if (!update_check::VerifyFileSha256(zipPath, remoteCopy.updateAsset.sha256))
                {
                    postError(L"更新包校验失败（文件已损坏），请重新下载。", false);
                    return;
                }
            }

            const std::wstring extractDir = PathJoin(updateDir, L"extracted");
            postStage(L"正在解压更新包…", true, false);
            if (!update_check::ExtractZip(zipPath, extractDir, &error))
            {
                postError(error.empty() ? std::wstring(L"解压更新包失败") : error, false);
                return;
            }

            std::wstring setupExe;
            if (!update_check::FindUpdateInstaller(extractDir, &setupExe))
            {
                postError(L"更新包中未找到安装程序（缺少 CivraSetup-*-update.exe 或 payload.dat）。", false);
                return;
            }

            postStage(L"正在启动安装程序…", true, false);
            const std::wstring args = L"/CleanupDir=\"" + updateDir + L"\"";
            if (!update_check::RunInstaller(setupExe, args, &error))
            {
                postError(error.empty() ? std::wstring(L"无法启动安装程序") : error, false);
                return;
            }

            if (dq)
            {
                dq.TryEnqueue([dlg, progressBar, progressText]()
                {
                    progressBar.IsIndeterminate(false);
                    progressBar.Value(100);
                    progressText.Text(hstring(i18n::Tr(L"安装程序已启动，请按提示完成更新。")));
                    if (auto* self = MainWindow::s_instance)
                    {
                        self->updateDownloading_ = false;
                        self->SetStatus(L"安装程序已启动，请按提示完成更新");
                        try { dlg.Hide(); } catch (...) {}
                        self->RequestExit();   // 让出程序文件，安装程序才能覆盖安装
                    }
                });
            }
        }).detach();
    }

    void MainWindow::ThemeCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (!initialized_) return;
        themeMode_ = ThemeCombo().SelectedIndex();
        RegWriteDword(L"ThemeMode", (DWORD)themeMode_);
        ApplyTheme();
    }

    void MainWindow::SensitivityCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (!initialized_) return;
        sensitivity_ = SensitivityCombo().SelectedIndex();
        if (sensitivity_ < 0) sensitivity_ = 1;
        AsrServiceSetSensitivity(sensitivity_);
        RegWriteDword(L"Sensitivity", (DWORD)sensitivity_);
    }

    void MainWindow::LanguageCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (!initialized_) return;
        int n = 0;
        const AsrLanguageInfo* t = AsrLanguageTable(&n);
        language_ = LanguageCombo().SelectedIndex();
        if (language_ < 0 || language_ > n) language_ = 0;   // 越界（含 -1）回退自动判定
        AsrServiceSetLanguage(language_);
        RegWriteString(L"Language", language_ <= 0 ? std::wstring() : Utf8ToWide(t[language_ - 1].code));
    }

    void MainWindow::UiLangCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (!initialized_) return;
        uiLang_ = UiLangCombo().SelectedIndex();
        if (uiLang_ < 0) uiLang_ = 0;
        i18n::Lang lang = (uiLang_ == 1) ? i18n::EN_US : i18n::ZH_CN;
        i18n::Load(LocaleDir(), lang);
        RegWriteString(L"UiLanguage", i18n::Code(lang));

        // 这里必须把新词典真正套到界面上，否则只是换了内存里的词典，界面毫无变化
        ApplyUiLanguage();
        SetStatus(L"界面语言已切换");
    }

    void MainWindow::GpuCombo_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (!initialized_) return;
        // 下拉框里每一项就是一个具体设备，"NVIDIA ... (CUDA)" 与 "(Vulkan)" 是两块不同的
        // 加速后端。这里必须把后端一并存下来，否则选了 CUDA 项仍会按旧后端去加载。
        const int idx = GpuCombo().SelectedIndex();
        if (idx <= 0 || idx - 1 >= (int)gpuList_.size())
        {
            gpuBackend_ = L"AUTO";
            gpuDeviceIndex_ = -1;
        }
        else
        {
            const GpuDeviceInfo& dev = gpuList_[idx - 1];
            gpuBackend_ = GpuBackendLabel(dev.backend);
            gpuDeviceIndex_ = dev.backendIndex;
        }
        SaveGpuSettings();
        StartServe();
    }

    void MainWindow::GpuToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (!initialized_) return;
        useGpu_ = GpuToggle().IsOn();
        SaveGpuSettings();
        StartServe();
    }

    void MainWindow::CloseToTrayToggle_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (!initialized_) return;
        closeToTray_ = CloseToTrayToggle().IsOn();
        RegWriteDword(L"CloseToTray", closeToTray_ ? 1u : 0u);
    }

    void MainWindow::ServeLineBridge(const std::wstring& line)
    {
        MainWindow* self = s_instance;
        if (!self) return;
        self->RunOnUi([self, line]()
        {
            if (MainWindow::s_instance != self) return;
            self->HandleServeLine(line);
        });
    }

    void MainWindow::HandleServeLine(const std::wstring& line)
    {
        if (line.empty()) return;
        std::vector<std::wstring> p = SplitTabs(line);
        const std::wstring& tag = p[0];
        std::wstring val = p.size() > 1 ? p[1] : L"";

        if (tag == L"STATUS")
        {
            SetStatus(val.empty() ? L"正在启动识别服务..." : val);
        }
        else if (tag == L"READY")
        {
            UiLog(L"serve: ready");
            serveReady_ = true;
            serveModelLoaded_ = true;
            serveMicOpen_ = false;
            CheckImeReady();
            SetButtonsEnabled(true);
            SetBusy(false);

            // 状态栏显示实际用上的显卡型号 + 加速后端（CPU 推理时两者为空，仅显示"就绪"）
            std::wstring gpuModel = p.size() > 2 ? p[2] : L"";
            std::wstring backend = p.size() > 3 ? p[3] : L"";
            std::wstring status = L"就绪";
            if (!gpuModel.empty())
            {
                status = L"就绪（" + gpuModel + L"）";
                if (!backend.empty()) status += L"[" + backend + L"]";
            }
            readyStatus_ = status;
            SetStatus(status);
            UiLog((L"serve: ready " + status).c_str());   // 记录实际用上的后端，便于远程排查
        }
        else if (tag == L"MODELSTATE")
        {
            UiLog((L"serve: modelstate " + val).c_str());
            // 跟踪服务端模型就绪态（供输入法判断是否可显示麦克风图标）
            if (val == L"loaded") serveModelLoaded_ = true;
            else if (val == L"loading" || val == L"parked") serveModelLoaded_ = false;
            CheckImeReady();

            // 后台模型留存状态：仅在界面空闲时更新状态栏，识别过程中的回载不打扰现有流程
            const bool idleUi = serveReady_ && !recognizing_ && serveMode_.load() == 0;
            if (idleUi)
            {
                if (val == L"parked") SetStatus(L"模型已待机（需要识别时自动恢复）");
                else if (val == L"loaded") SetStatus(readyStatus_.empty() ? std::wstring(L"就绪") : readyStatus_);
            }
        }
        else if (tag == L"MICSTATE")
        {
            // 跟踪服务端麦克风开关（MIC / MICWARM 打开成功都会上报）
            if (val == L"open")
            {
                serveMicOpen_ = true;
                CheckImeReady();
            }
            else if (val == L"closed")
            {
                serveMicOpen_ = false;
            }
        }
        else if (tag == L"ERROR")
        {
            std::wstring msg = val.empty() ? L"未知错误" : val;
            UiLog((L"serve: error " + msg).c_str());
            {
                std::lock_guard<std::mutex> lk(serveMutex_);
                errorText_ = msg;
                cmdDone_ = true;
            }
            serveCv_.notify_all();
            // 输入法识别出错：由 IME 会话收尾线程在候选浮窗中提示，这里不改主界面状态
            if (serveMode_.load() != 3)
            {
                if (!serveReady_)
                {
                    ShowInfo(L"模型加载失败：" + msg);
                    SetButtonsEnabled(true);
                    SetBusy(false);
                }
                else
                {
                    SetStatus((serveMode_.load() == 1 ? L"麦克风识别失败：" : L"文件识别失败：") + msg);
                }
            }
        }
        else if (tag == L"IPARTIAL")
        {
            // 当前语音段的实时中间结果（边识别边输出）
            if (serveMode_.load() == 3 &&
                (imeState_ == ImeState::Preparing || imeState_ == ImeState::Recording ||
                 imeState_ == ImeState::Finishing))
            {
                imePartial_ = val;
                imePopup_.UpdateRecordingText(imeText_ + imePartial_);
            }
        }
        else if (tag == L"PARTIAL")
        {
            if (!val.empty() && serveMode_.load() != 3) SetStatus(L"识别中：" + val);
        }
        else if (tag == L"RESULT")
        {
            if (!val.empty() && val != L"None")
            {
                const int mode = serveMode_.load();
                if (mode == 3)
                {
                    if (imeState_ == ImeState::Preparing || imeState_ == ImeState::Recording ||
                        imeState_ == ImeState::Finishing)
                    {
                        imeText_ += val;
                        imePartial_.clear();
                        imePopup_.UpdateRecordingText(imeText_);
                    }
                }
                else
                {
                    {
                        std::lock_guard<std::mutex> lk(serveMutex_);
                        resultText_ = val;
                    }
                    if (mode == 1) AppendResult(val + L"\r\n");
                }
            }
        }
        else if (tag == L"END")
        {
            {
                std::lock_guard<std::mutex> lk(serveMutex_);
                cmdDone_ = true;
            }
            serveCv_.notify_all();
        }
    }

    void MainWindow::StartServe()
    {
        UiLog(L"serve: start");
        StopServe();
        SetButtonsEnabled(false);
        SetStatus(L"正在启动识别服务...");
        SetBusy(true);
        serveReady_ = false;
        serveDead_ = false;
        serveMode_ = 0;
        serveModelLoaded_ = false;
        serveMicOpen_ = false;
        ResetServeCommand();

        if (modelFile_.empty())
        {
            ShowInfo(L"没有找到可用的模型：请把 Qwen3-ASR 的模型和 mmproj-*.gguf 放进 models 文件夹，或在设置里手动选择。");
            SetButtonsEnabled(true);
            SetBusy(false);
            return;
        }

        AsrServiceConfig cfg;
        cfg.modelPath = modelFile_;
        cfg.ffmpegPath = ffmpegPath_;
        cfg.vadModelPath = vadFile_;
        cfg.gpuBackend = GpuBackendFromLabel(gpuBackend_);
        cfg.gpuDevice = gpuDeviceIndex_;
        cfg.useGpu = useGpu_;
        cfg.threads = 4;

        std::wstring err;
        if (!AsrServiceStart(cfg, &ServeLineBridge, &err))
        {
            ShowInfo(L"模型加载失败：" + (err.empty() ? std::wstring(L"无法启动识别服务") : err));
            SetButtonsEnabled(true);
            SetBusy(false);
            return;
        }
    }

    void MainWindow::StopServe()
    {
        AsrServiceStop();
        ++workerGen_;   // 让上一轮排队等待执行的识别完成回调失效
        serveDead_ = true;
        serveReady_ = false;
        serveMode_ = 0;
        serveModelLoaded_ = false;
        serveMicOpen_ = false;
        // 侧载输入法会话随识别服务一起取消
        ++imeGen_;
        imeHotkeyHeld_ = false;
        imeStartPending_ = false;
        if (imeState_ != ImeState::Idle)
        {
            imeState_ = ImeState::Idle;
            imeDiscard_ = true;
            UpdateImeKeyboardHook();
            imePopup_.Hide();
        }
        {
            std::lock_guard<std::mutex> lk(serveMutex_);
            cmdDone_ = true;
        }
        serveCv_.notify_all();
        if (worker_.joinable()) worker_.join();
        worker_ = std::thread();
        if (imeWorker_.joinable()) imeWorker_.join();
        imeWorker_ = std::thread();

        // 服务被停止/重启会让任何在途识别失效，必须清掉「识别中」残留，
        // 否则 recognizing_ 永久为真，麦克风按钮之后再也不响应。
        recognizing_ = false;
        if (MicButton()) MicButton().Content(box_value(hstring(i18n::Tr(L"按住开始识别"))));
    }

    // 强制回到「未识别」状态：置结束信号唤醒并收尾工作线程（不会长时间阻塞 UI），
    // 用于服务异常/END 丢失后的自动恢复。
    void MainWindow::ResetRecognitionState()
    {
        ++workerGen_;   // 作废旧会话可能仍在队列里的完成回调
        {
            std::lock_guard<std::mutex> lk(serveMutex_);
            cmdDone_ = true;
        }
        serveCv_.notify_all();
        if (worker_.joinable()) worker_.join();
        recognizing_ = false;
        if (serveMode_.load() == 1) serveMode_ = 0;
    }

    void MainWindow::StartMic()
    {
        if (imeState_ != ImeState::Idle)
        {
            SetStatus(L"输入法正在使用中，请先完成或取消输入");
            return;
        }
        if (recognizing_)
        {
            // 能走到这里说明这是一次新的按下（上一次必然已松手），残留的「识别中」一定是脏状态：
            // END 丢失、服务重启、或松开事件没收到。以前这里直接 return，按钮就永久失灵了。
            UiLog(L"mic: clear stale recognition state");
            ResetRecognitionState();
            SetButtonsEnabled(true);
            SetBusy(false);
        }
        if (!serveReady_)
        {
            UiLog(L"mic: rejected, model not ready");
            ShowInfo(L"识别模型尚未加载完成，请稍候再试");
            return;
        }
        if (serveDead_ || !AsrServiceRunning())
        {
            UiLog(L"mic: rejected, service dead");
            ShowInfo(L"识别服务已退出，请重新加载模型");
            return;
        }
        if (serveMode_.load() == 2)
        {
            UiLog(L"mic: rejected, file mode busy");
            ShowInfo(L"请等待文件识别完成后再开始麦克风识别");
            return;
        }

        // 先收尾上一个操作线程，避免 ResetServeCommand 清掉它的结束信号后 join 死锁
        if (worker_.joinable()) worker_.join();
        const uint64_t gen = ++workerGen_;

        UiLog(L"mic: start");
        micPressTick_ = GetTickCount64();
        recognizing_ = true;
        if (MicButton()) MicButton().Content(box_value(hstring(i18n::Tr(L"松开结束识别"))));
        SetButtonsEnabled(false);
        SetBusy(true);
        SetStatus(L"正在麦克风识别...");

        DeleteFile(stopFile_.c_str());
        ResetServeCommand();
        serveMode_ = 1;
        std::wstring dev = micDevice_ >= 0 ? std::to_wstring(micDevice_) : L"-";
        if (!AsrServiceSend(L"MIC\t" + dev + L"\t" + stopFile_))
        {
            serveMode_ = 0;
            recognizing_ = false;
            if (MicButton()) MicButton().Content(box_value(hstring(i18n::Tr(L"按住开始识别"))));
            ShowInfo(L"麦克风识别失败：识别服务未就绪");
            SetBusy(false);
            SetButtonsEnabled(true);
            return;
        }

        worker_ = std::thread([this, gen]()
        {
            WaitServeEnd(30 * 60 * 1000);
            std::wstring err;
            {
                std::lock_guard<std::mutex> lk(serveMutex_);
                err = errorText_;
            }
            serveMode_ = 0;
            MainWindow* self = s_instance;
            if (!self) return;
            self->RunOnUi([self, gen, err]()
            {
                if (MainWindow::s_instance != self || self->workerGen_ != gen) return;
                self->recognizing_ = false;
                if (self->MicButton()) self->MicButton().Content(box_value(hstring(i18n::Tr(L"按住开始识别"))));
                self->SetButtonsEnabled(true);
                self->SetBusy(false);
                if (err.empty()) self->SetStatus(L"就绪");
                else self->ShowInfo(L"麦克风识别失败：" + err);
            });
        });
    }

    void MainWindow::StopMic()
    {
        if (!recognizing_) return;
        CreateStopFile();
        SetStatus(L"正在结束识别...");
    }

    void MainWindow::StartFile(const std::wstring& path)
    {
        if (recognizing_) return;
        if (imeState_ != ImeState::Idle)
        {
            ShowInfo(L"输入法正在使用中，请先完成或取消输入");
            return;
        }
        if (ffmpegPath_.empty())
        {
            ShowInfo(L"文件识别失败：未找到 ffmpeg。请将 ffmpeg.exe 放入程序目录的 ffmpeg\\ 文件夹，或加入 PATH");
            return;
        }
        if (!serveReady_)
        {
            ShowInfo(L"识别模型尚未加载完成，请稍候再试");
            return;
        }
        if (serveDead_ || !AsrServiceRunning())
        {
            ShowInfo(L"识别服务已退出，请重新加载模型");
            return;
        }

        // 先收尾上一个操作线程，避免 ResetServeCommand 清掉它的结束信号后 join 死锁
        if (worker_.joinable()) worker_.join();
        const uint64_t gen = ++workerGen_;

        SetStatus(L"正在识别音频文件...");
        SetButtonsEnabled(false);
        SetBusy(true);
        ResetServeCommand();
        serveMode_ = 2;

        if (!AsrServiceSend(L"FILE\t" + path))
        {
            serveMode_ = 0;
            ShowInfo(L"文件识别失败：识别服务未就绪");
            SetBusy(false);
            SetButtonsEnabled(true);
            return;
        }

        worker_ = std::thread([this, gen]()
        {
            WaitServeEnd(30 * 60 * 1000);
            std::wstring text, err;
            {
                std::lock_guard<std::mutex> lk(serveMutex_);
                text = resultText_;
                err = errorText_;
            }
            serveMode_ = 0;
            MainWindow* self = s_instance;
            if (!self) return;
            self->RunOnUi([self, gen, text, err]()
            {
                if (MainWindow::s_instance != self || self->workerGen_ != gen) return;
                if (err.empty() && self->ResultBox())
                {
                    self->ResultBox().Text(hstring(text));
                    self->SetStatus(L"文件识别完成");
                }
                self->SetBusy(false);
                self->SetButtonsEnabled(true);
            });
        });
    }

    bool MainWindow::WaitServeEnd(int timeoutMs)
    {
        std::unique_lock<std::mutex> lk(serveMutex_);
        serveCv_.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this]() { return cmdDone_; });
        return cmdDone_;
    }

    void MainWindow::ResetServeCommand()
    {
        std::lock_guard<std::mutex> lk(serveMutex_);
        cmdDone_ = false;
        resultText_.clear();
        errorText_.clear();
    }

    void MainWindow::CreateStopFile()
    {
        HANDLE h = CreateFileW(stopFile_.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }

    void MainWindow::RunOnUi(std::function<void()> fn)
    {
        if (!dispatcher_) { fn(); return; }
        if (dispatcher_.HasThreadAccess()) { fn(); return; }
        dispatcher_.TryEnqueue([fn = std::move(fn)]() { fn(); });
    }

    void MainWindow::SetStatus(const std::wstring& text)
    {
        // 记住中文原文，切换界面语言时用它重新翻译（翻译结果不回写，避免二次翻译）
        statusZh_ = text;
        if (StatusText()) StatusText().Text(hstring(i18n::TrText(text)));
    }

    void MainWindow::SetBusy(bool busy)
    {
        if (BusyRing()) BusyRing().IsActive(busy);
    }

    void MainWindow::AppendResult(const std::wstring& text)
    {
        if (!ResultBox()) return;
        std::wstring cur(ResultBox().Text().c_str());
        ResultBox().Text(hstring(cur + text));
    }

    void MainWindow::SetButtonsEnabled(bool enabled)
    {
        if (FileButton()) FileButton().IsEnabled(enabled);
        if (CopyButton()) CopyButton().IsEnabled(enabled);
        if (SaveButton()) SaveButton().IsEnabled(enabled);
        if (ClearButton()) ClearButton().IsEnabled(enabled);
        if (ModelButton()) ModelButton().IsEnabled(enabled);
    }

    void MainWindow::ShowInfo(const std::wstring& text)
    {
        ShowInfoEx(text, std::wstring());
    }

    void MainWindow::ShowInfoWithLink(const std::wstring& text,
                                      const std::wstring& linkUrl,
                                      const std::wstring& linkDisplay)
    {
        const bool custom = !linkUrl.empty();
        ShowInfoEx(text,
                   custom ? linkUrl : std::wstring(kWebsiteUrl),
                   linkDisplay.empty() ? std::wstring(custom ? linkUrl : kWebsiteDisplay) : linkDisplay);
    }

    // linkUrl 为空时与原来完全一致；非空时在正文下方追加一行「官网：<可点击地址>」
    void MainWindow::ShowInfoEx(const std::wstring& text, const std::wstring& linkUrl,
                                const std::wstring& linkDisplay)
    {
        try
        {
            // 已收进托盘：窗口是隐藏的，弹 ContentDialog 用户根本看不见，
            // 改用托盘气泡提示，同时把文案留在状态栏里，呼出主界面后仍能看到。
            if (hiddenToTray_)
            {
                SetStatus(text);
                // 开机静默启动期间不主动弹气泡打扰用户；呼出界面后再按原逻辑提示
                if (!silentStart_)
                {
                    tray_.ShowBalloon(std::wstring(APP_NAME) + L" —— " + i18n::Tr(L"提示"),
                                      i18n::TrText(text));
                }
                return;
            }

            // 已经有一个提示框在显示：ContentDialog 重入会抛异常，
            // 异常从事件处理器里逃出去会直接带走整个进程，这里降级到状态栏。
            if (dialogOpen_)
            {
                SetStatus(text);
                return;
            }

            auto dlg = ContentDialog();
            dlg.Title(box_value(hstring(APP_NAME)));

            const hstring body(i18n::TrText(text));
            if (linkUrl.empty())
            {
                dlg.Content(box_value(body));
            }
            else
            {
                StackPanel panel;
                panel.Spacing(6);

                TextBlock block;
                block.Text(body);
                block.TextWrapping(TextWrapping::Wrap);
                panel.Children().Append(block);

                StackPanel linkRow;
                linkRow.Orientation(Orientation::Horizontal);
                linkRow.Spacing(2);

                TextBlock label;
                label.Text(hstring(i18n::Tr(L"官网：")));
                linkRow.Children().Append(label);

                HyperlinkButton hyperlink;
                hyperlink.Content(box_value(hstring(linkDisplay.empty() ? std::wstring(kWebsiteDisplay) : linkDisplay)));
                // 去掉控件自带的内边距/最小高度，让链接和上面的正文左对齐、行高一致
                hyperlink.Padding(Thickness{ 0, 0, 0, 0 });
                hyperlink.MinHeight(0);
                hyperlink.MinWidth(0);
                const std::wstring url = linkUrl;
                hyperlink.Click([url](IInspectable const&, RoutedEventArgs const&)
                {
                    // 走工程里已有的 ShellExecute 封装：同步调用，失败也只是没打开，不影响对话框
                    update_check::OpenUrl(url);
                });
                linkRow.Children().Append(hyperlink);

                panel.Children().Append(linkRow);
                dlg.Content(panel);
            }

            dlg.CloseButtonText(hstring(i18n::Tr(L"确定")));
            if (RootGrid()) dlg.XamlRoot(RootGrid().XamlRoot());

            dialogOpen_ = true;
            // 必须持有对话框引用直到关闭。原实现用局部变量、返回后对话框即被销毁，
            // 弹出的遮罩层可能整块残留在窗口上把输入事件全吃掉——
            // 外部表现就是「界面还在，但点哪儿都没反应」。
            auto op = dlg.ShowAsync();
            op.Completed([dlg](auto const&, auto const&)
            {
                if (s_instance) s_instance->dialogOpen_ = false;
            });
        }
        catch (...)
        {
            dialogOpen_ = false;
            SetStatus(text);
        }
    }

    void MainWindow::LoadSettings()
    {
        bool ok = false;
        DWORD v = RegReadDword(L"ThemeMode", ok);
        themeMode_ = (ok && (v == 1 || v == 2)) ? (int)v : 0;

        v = RegReadDword(L"Sensitivity", ok);
        sensitivity_ = (ok && v <= 2) ? (int)v : 1;

        std::wstring code = RegReadString(L"Language");
        language_ = 0;
        if (!code.empty())
        {
            int n = 0;
            const AsrLanguageInfo* t = AsrLanguageTable(&n);
            for (int i = 0; i < n; ++i)
                if (code == Utf8ToWide(t[i].code)) { language_ = i + 1; break; }
        }

        v = RegReadDword(L"UseGpu", ok);
        useGpu_ = !(ok && v == 0);
        v = RegReadDword(L"CloseToTray", ok);
        closeToTray_ = !(ok && v == 0);   // 默认开启：关闭窗口收进托盘
        v = RegReadDword(L"StartupTipDone", ok);
        firstRunTipDone_ = ok && v != 0;  // 首次关闭窗口时的选择框只弹一次
        std::wstring backendName = RegReadString(L"GpuBackend");
        v = RegReadDword(L"GpuDeviceIndex", ok);
        if (!backendName.empty())
        {
            gpuBackend_ = backendName;
            gpuDeviceIndex_ = ok ? (int)v : -1;
            // 「自动选择」保存时设备索引写成占位 0；加载时按自动处理，
            // 否则会被刷新逻辑当成第一个具体设备选中。
            if (GpuBackendFromLabel(gpuBackend_) == GpuBackend::Auto) gpuDeviceIndex_ = -1;
        }
        else
        {
            v = RegReadDword(L"GpuDevice", ok);
            if (ok && (int)v >= 0) { gpuBackend_ = L"Vulkan"; gpuDeviceIndex_ = (int)v; }
            else { gpuBackend_ = L"AUTO"; gpuDeviceIndex_ = -1; }
        }

        AsrServiceSetSensitivity(sensitivity_);
        AsrServiceSetLanguage(language_);
        LoadImeSettings();
    }

    void MainWindow::SaveGpuSettings()
    {
        RegWriteDword(L"UseGpu", useGpu_ ? 1u : 0u);
        RegWriteString(L"GpuBackend", gpuBackend_);
        RegWriteDword(L"GpuDeviceIndex", gpuDeviceIndex_ < 0 ? 0u : (DWORD)gpuDeviceIndex_);
    }

    void MainWindow::LoadUiLanguage()
    {
        std::wstring code = RegReadString(L"UiLanguage");
        i18n::Lang lang;
        if (!i18n::FromCode(code, &lang)) lang = i18n::ZH_CN;
        uiLang_ = (lang == i18n::EN_US) ? 1 : 0;
        i18n::Load(LocaleDir(), lang);
    }

    // 把整个界面文案切到当前语言。
    // 之前切换无效的原因：UiLangCombo 只调了 i18n::Load（换了词典），
    // 但界面上没有任何一处去取翻译结果，所以看起来完全没变化。
    void MainWindow::ApplyUiLanguage()
    {
        // 重建下拉框项会触发 SelectionChanged：与 RelocalizeLists 相同，重建期间临时屏蔽
        // 各设置处理器，避免过程中的 SelectedIndex 变化写回注册表或触发识别服务重启。
        const bool wasInit = initialized_;
        initialized_ = false;

        // 1) 静态文案（key 即 XAML 里的中文原文，切回中文时原样输出）
        SetUiContent(NavRecognizeItem(), L"语音识别");
        SetUiContent(NavImeItem(), L"输入法");
        SetUiContent(NavSponsorItem(), L"赞助");
        SetUiContent(NavSettingsItem(), L"设置");
        SetUiText(ImeTitle(), L"输入法");
        SetUiText(ImeEnableHeader(), L"启用输入法");
        SetUiText(ImeEnableHint(), L"开启后，Civra Pro 在运行时（包括最小化到托盘后台运行时）会监听全局快捷键，用于语音识别并直接输入到当前程序。");
        SetUiText(ImeHotkeyHeader(), L"语音输入快捷键");
        SetUiContent(ImeHotkeyResetButton(), L"恢复默认");
        SetUiText(ImeHotkeyHint(), L"点击快捷键按钮后按下新的组合键（需包含 Ctrl / Alt / Shift / Win 中的至少一个），按 Esc 取消。");
        SetUiText(QuickReplyHeader(), L"快捷回复");
        SetUiText(QuickReplyHint(), L"按下快捷键（默认 Alt + 1 ~ Alt + 5）可直接输入对应的快捷回复内容。点击快捷键按钮可修改组合键，在文本框中修改回复内容。点击“+”可添加快捷回复（默认 Alt + 6 ~ Alt + 9、Alt + 0，最多 5 条）。");
        SetUiContent(QuickReplyResetButton(), L"恢复默认");
        for (int i = 0; i < kImeQuickReplyMaxCount; ++i)
        {
            if (auto box = QuickReplyTextBoxAt(i))
                box.PlaceholderText(hstring(i18n::Tr(L"快捷回复内容")));
        }
        SetUiText(ImeUsageHeader(), L"使用方法");
        if (ImeUsageHint())
        {
            // 词条里用字面量 \n 分隔行（中文模式没有词典，Tr 会原样返回键名），显示前还原成真实换行
            const std::wstring raw = i18n::Tr(
                L"1. 按住快捷键并说话进行语音识别，识别内容会实时显示在输入法选择框中。\\n2. 松开快捷键结束录音并等待识别完成。\\n3. 识别完成后按 Enter 或点击选择框中的文字，即可输入到当前光标位置；按 Esc 取消。\\n本功能仅作为当前输入的侧载扩展，不会注册到 Windows 输入法列表。");
            std::wstring display;
            display.reserve(raw.size());
            for (size_t i = 0; i < raw.size(); ++i)
            {
                if (raw[i] == L'\\' && i + 1 < raw.size() && raw[i + 1] == L'n')
                {
                    display.push_back(L'\n');
                    ++i;
                }
                else
                {
                    display.push_back(raw[i]);
                }
            }
            ImeUsageHint().Text(hstring(display));
        }
        if (ImeEnableToggle())
        {
            ImeEnableToggle().OnContent(box_value(hstring(i18n::Tr(L"启用"))));
            ImeEnableToggle().OffContent(box_value(hstring(i18n::Tr(L"禁用"))));
        }
        UpdateImeHotkeyUi();

        SetUiText(SponsorTitle(), L"赞助");
        SetUiText(SponsorIntro(), L"如果 Civra Pro 为你带来了便利，欢迎通过爱发电支持作者。你的每一份赞助都会用于项目的持续开发与维护。赞助完全自愿，不影响任何功能的使用，感谢你的支持！");
        SetUiText(SponsorPlatformHeader(), L"赞助平台");
        SetUiText(SponsorPlatformLabel(), L"爱发电：");

        SetUiText(SettingsTitle(), L"设置");
        SetUiText(MicHeader(), L"麦克风");
        SetUiText(ModelHeader(), L"识别模型");
        SetUiText(ColorHeader(), L"颜色");
        SetUiText(SensHeader(), L"识别灵敏度");
        SetUiText(LangHeader(), L"识别的语言");
        SetUiText(UiLangHeader(), L"界面语言");
        SetUiText(GpuHeader(), L"GPU 加速");
        SetUiText(AutoStartHeader(), L"开机自启动");
        SetUiText(AutoStartHint(), L"开启后 Civra Pro 随电脑开机一起启动，开机时静默启动到系统托盘，不打开主界面；也可以在 Windows「设置 → 应用 → 启动」里开关这一项。");
        SetUiText(CloseToTrayHeader(), L"关闭窗口时最小化到托盘");
        SetUiText(CloseToTrayHint(), L"开启后点关闭按钮会把窗口收进系统托盘，程序继续在后台运行；关闭该选项后，点关闭按钮将直接退出程序。");

        SetUiContent(MicButton(), recognizing_ ? L"松开结束识别" : L"按住开始识别");
        SetUiContent(FileButton(), L"选择音频文件");
        SetUiContent(CopyButton(), L"复制结果");
        SetUiContent(SaveButton(), L"保存结果");
        SetUiContent(ClearButton(), L"清空");
        SetUiContent(ModelButton(), L"更换模型");
        SetUiContent(MicRefreshButton(), L"刷新");
        SetUiContent(UpdateButton(), L"检查更新");
        SetUiContent(HelpButton(), L"使用说明");
        SetUiContent(AboutButton(), L"关于");

        if (ResultBox()) ResultBox().PlaceholderText(hstring(i18n::Tr(L"识别结果将显示在这里")));
        if (GpuToggle())
        {
            GpuToggle().OnContent(box_value(hstring(i18n::Tr(L"启用"))));
            GpuToggle().OffContent(box_value(hstring(i18n::Tr(L"禁用"))));
        }
        if (CloseToTrayToggle())
        {
            CloseToTrayToggle().OnContent(box_value(hstring(i18n::Tr(L"启用"))));
            CloseToTrayToggle().OffContent(box_value(hstring(i18n::Tr(L"禁用"))));
        }
        if (AutoStartToggle())
        {
            AutoStartToggle().OnContent(box_value(hstring(i18n::Tr(L"启用"))));
            AutoStartToggle().OffContent(box_value(hstring(i18n::Tr(L"禁用"))));
        }

        SetUiItems(ThemeCombo(), { L"跟随系统", L"亮", L"暗" });
        SetUiItems(SensitivityCombo(),
                   { L"低（更适合嘈杂环境）", L"标准（默认）", L"高（更易捕捉小声说话）" });
        SetUiItems(UiLangCombo(), { L"中文", L"English" });

        initialized_ = wasInit;

        // 2) 代码重建的列表项
        RelocalizeLists();

        // 3) 动态文案（状态栏、模型名、按钮态）
        RefreshModelLabel();
        SetStatus(statusZh_.empty() ? std::wstring(L"就绪") : statusZh_);
        RefreshGpuHint();

        // 4) 托盘提示文字（右键菜单每次弹出时按当前词典现取，无需额外处理）
        tray_.ReloadText();
    }

    // 识别语言 / GPU / 麦克风三个列表是运行时按数据生成的，切换语言时重建一次。
    // initialized_ 临时置 false，避免重建引起的 SelectedIndex 变化触发服务重启。
    void MainWindow::RelocalizeLists()
    {
        if (!initialized_) return;   // 启动阶段刚建过，无需重复

        const bool wasInit = initialized_;
        initialized_ = false;
        const int micSaved = micDevice_;
        RefreshLanguageCombo();
        RefreshGpuDevices();
        RefreshMicDevices();
        // RefreshMicDevices 会按系统默认设备重选，这里恢复用户选择；
        // 设备列表可能已变化，索引越界时保留刷新后的有效选择。
        if (MicCombo() && micSaved >= 0 &&
            micSaved < (int)micDevices_.size() &&
            micSaved < (int)MicCombo().Items().Size())
        {
            micDevice_ = micSaved;
            MicCombo().SelectedIndex(micSaved);
        }
        initialized_ = wasInit;
    }

    bool MainWindow::ResolveDarkTheme() const
    {
        if (themeMode_ == 1) return false;
        if (themeMode_ == 2) return true;
        // 跟随系统：与启动/手动切换共用同一判定来源（AppsUseLightTheme），
        // 系统切换时由 WM_SETTINGCHANGE / ActualThemeChanged 触发重新解析。
        return IsSystemDarkTheme();
    }

    void MainWindow::OnSystemThemeChanged()
    {
        if (!initialized_ || themeMode_ != 0) return;
        // 跟随系统模式：重读实际深浅色并同步标题栏与输入法浮窗；手动亮/暗模式不受系统影响
        ApplyTheme();
    }

    void MainWindow::ApplyTheme()
    {
        ElementTheme t = ElementTheme::Default;
        if (themeMode_ == 1) t = ElementTheme::Light;
        else if (themeMode_ == 2) t = ElementTheme::Dark;
        if (RootGrid()) RootGrid().RequestedTheme(t);

        const bool dark = ResolveDarkTheme();
        ApplyTitleBarColors(dark);
        imePopup_.SetDark(dark);
    }

    void MainWindow::ApplyTitleBarColors(bool dark)
    {
        // 颜色未变化时跳过重复写入，减少系统广播触发的无谓重绘
        const int want = dark ? 1 : 0;
        if (titleBarDark_ == want) return;
        titleBarDark_ = want;
        UiLog(dark ? L"theme: title bar -> dark" : L"theme: title bar -> light");

        auto tb = AppWindow().TitleBar();

        Windows::UI::Color bg, fg, hoverBg, pressedBg, inactiveBg, inactiveFg;
        if (dark)
        {
            bg         = Windows::UI::ColorHelper::FromArgb(255, 32, 32, 32);
            fg         = Windows::UI::ColorHelper::FromArgb(255, 255, 255, 255);
            hoverBg    = Windows::UI::ColorHelper::FromArgb(255, 48, 48, 48);
            pressedBg  = Windows::UI::ColorHelper::FromArgb(255, 64, 64, 64);
            inactiveBg = Windows::UI::ColorHelper::FromArgb(255, 32, 32, 32);
            inactiveFg = Windows::UI::ColorHelper::FromArgb(255, 160, 160, 160);
        }
        else
        {
            bg         = Windows::UI::ColorHelper::FromArgb(255, 243, 243, 243);
            fg         = Windows::UI::ColorHelper::FromArgb(255, 0, 0, 0);
            hoverBg    = Windows::UI::ColorHelper::FromArgb(255, 230, 230, 230);
            pressedBg  = Windows::UI::ColorHelper::FromArgb(255, 210, 210, 210);
            inactiveBg = Windows::UI::ColorHelper::FromArgb(255, 243, 243, 243);
            inactiveFg = Windows::UI::ColorHelper::FromArgb(255, 128, 128, 128);
        }

        tb.BackgroundColor(bg);
        tb.ForegroundColor(fg);
        tb.InactiveBackgroundColor(inactiveBg);
        tb.InactiveForegroundColor(inactiveFg);
        tb.ButtonBackgroundColor(bg);
        tb.ButtonForegroundColor(fg);
        tb.ButtonHoverBackgroundColor(hoverBg);
        tb.ButtonHoverForegroundColor(fg);
        tb.ButtonPressedBackgroundColor(pressedBg);
        tb.ButtonPressedForegroundColor(fg);
        tb.ButtonInactiveBackgroundColor(inactiveBg);
        tb.ButtonInactiveForegroundColor(inactiveFg);
    }

    void MainWindow::RefreshThemeCombo()
    {
        if (!ThemeCombo()) return;
        ThemeCombo().SelectedIndex(themeMode_);
    }

    void MainWindow::RefreshMicDevices()
    {
        if (!MicCombo()) return;
        micDevices_ = MicListDevices();
        int defIdx = MicDefaultDeviceIndex();

        MicCombo().Items().Clear();
        if (micDevices_.empty())
        {
            MicCombo().Items().Append(box_value(hstring(i18n::Tr(L"未检测到麦克风"))));
            MicCombo().SelectedIndex(0);
            MicCombo().IsEnabled(false);
            micDevice_ = -1;
            return;
        }
        for (const auto& d : micDevices_)
            MicCombo().Items().Append(box_value(hstring(d.name)));
        MicCombo().IsEnabled(true);
        int sel = (defIdx >= 0 && defIdx < (int)micDevices_.size()) ? defIdx : 0;
        MicCombo().SelectedIndex(sel);
        micDevice_ = sel;
    }

    void MainWindow::RefreshGpuDevices()
    {
        if (!GpuCombo() || !GpuToggle()) return;
        gpuList_.clear();
        if (useGpu_) gpuList_ = EngineListGpuDevices();

        GpuCombo().Items().Clear();
        GpuCombo().Items().Append(box_value(hstring(i18n::Tr(L"自动选择"))));
        // 同一块 NVIDIA 卡会同时出现在 Vulkan 和 CUDA 两项里，序号也都从 0 开始，
        // 所以回填选中项时必须连后端一起比对，否则永远选回 Vulkan 那个。
        const GpuBackend wantBackend = GpuBackendFromLabel(gpuBackend_);
        int sel = 0;
        for (size_t i = 0; i < gpuList_.size(); ++i)
        {
            std::wstring name = gpuList_[i].desc.empty() ? gpuList_[i].name : gpuList_[i].desc;
            name += L" (";
            name += GpuBackendLabel(gpuList_[i].backend);
            name += L")";
            GpuCombo().Items().Append(box_value(hstring(name)));
            const bool backendOk = wantBackend == GpuBackend::Auto || gpuList_[i].backend == wantBackend;
            if (gpuDeviceIndex_ >= 0 && backendOk && gpuList_[i].backendIndex == gpuDeviceIndex_)
                sel = (int)i + 1;
        }
        GpuCombo().SelectedIndex(sel);
        GpuToggle().IsOn(useGpu_);
        RefreshGpuHint();
    }

    // CUDA 在这台机器上为什么没启用：给一句能照着做的说明。
    // 只在「有 NVIDIA 显卡但 CUDA 用不上」时出现，AMD / Intel 机器上不打扰。
    void MainWindow::RefreshGpuHint()
    {
        if (!GpuHint()) return;
        if (!useGpu_)
        {
            GpuHint().Visibility(Visibility::Collapsed);
            return;
        }

        const GpuDiagnostic d = EngineGpuDiagnostic();
        const wchar_t* zh = nullptr;
        if (d.code == L"cuda-driver-old")
            zh = L"NVIDIA 显卡驱动版本过旧（CUDA 13 需要 R580 或更新版本），CUDA 暂时不可用，已改用 Vulkan 加速。更新显卡驱动后会自动启用 CUDA。";
        else if (d.code == L"cuda-arch")
            zh = L"这台 NVIDIA 显卡的架构不在内置 CUDA 支持范围内（支持 RTX 20/30/40/50 系、RTX PRO 与 A100/H100/H200/B200 等 Turing 及更新架构），已改用 Vulkan 加速。";
        else if (d.code == L"cuda-no-device")
            zh = L"没有检测到可用的 NVIDIA 显卡，已改用 Vulkan 加速。";
        else if (d.code == L"cuda-no-cublas")
            zh = L"缺少 CUDA 运行库文件，CUDA 暂时不可用，已改用 Vulkan 加速。重新解压完整的安装包即可恢复。";
        else if (d.code == L"cuda-init")
            zh = L"CUDA 初始化失败，已改用 Vulkan 加速。";

        if (!zh)
        {
            GpuHint().Visibility(Visibility::Collapsed);
            return;
        }

        // 诊断细节写进 %TEMP%\civra_ui.log，便于用户回报问题时定位
        if (d.code == L"cuda-arch")
        {
            wchar_t line[160] = { 0 };
            swprintf_s(line, L"CUDA 不可用：显卡计算能力 SM %d.%d 不在内置架构列表内", d.archMajor, d.archMinor);
            UiLog(line);
        }
        else if (d.code == L"cuda-init")
        {
            wchar_t line[160] = { 0 };
            swprintf_s(line, L"CUDA 不可用：驱动 API 返回码 %d", d.errorCode);
            UiLog(line);
        }

        GpuHint().Text(hstring(i18n::Tr(zh)));
        GpuHint().Visibility(Visibility::Visible);
    }

    void MainWindow::RefreshLanguageCombo()
    {
        if (!LanguageCombo()) return;
        LanguageCombo().Items().Clear();
        LanguageCombo().Items().Append(box_value(hstring(i18n::Tr(L"自动识别（由模型判断）"))));
        int n = 0;
        const AsrLanguageInfo* t = AsrLanguageTable(&n);
        for (int i = 0; i < n; ++i)
            LanguageCombo().Items().Append(box_value(hstring(i18n::TrText(t[i].label))));
        int sel = (language_ >= 0 && language_ <= n) ? language_ : 0;
        LanguageCombo().SelectedIndex(sel);
    }

    void MainWindow::RefreshSensitivityCombo()
    {
        if (!SensitivityCombo()) return;
        SensitivityCombo().SelectedIndex(sensitivity_);
    }

    void MainWindow::RefreshUiLangCombo()
    {
        if (!UiLangCombo()) return;
        UiLangCombo().SelectedIndex(uiLang_);
    }

    void MainWindow::RefreshModelLabel()
    {
        if (!ModelText()) return;
        ModelText().Text(hstring(BaseName(modelFile_)));
    }

    std::wstring MainWindow::FindProjectRoot()
    {
        // 安装版：资源就在 exe 旁边的 resources\ / locales\ 下，直接以 exe 目录为根，
        // 不再向上找源码树——否则装在含 models 的目录下时会误用父目录的资源。
        if (DirExists(PathJoin(GetExeDir(), L"resources")) ||
            DirExists(PathJoin(GetExeDir(), L"locales")))
            return GetExeDir();

        // 开发态：从 exe 目录向上找带模型目录的那一层（即源码根）。
        // 源码树与安装包统一使用 resources\models 布局，同时兼容旧的根级 models\。
        std::wstring dir = GetExeDir();
        for (int i = 0; i < 8; ++i)
        {
            if (DirExists(PathJoin(dir, L"models")) ||
                DirExists(PathJoin(dir, L"resources\\models"))) return dir;
            std::wstring up = ParentDir(dir);
            if (up.empty() || up == dir) break;
            dir = up;
        }
        return GetExeDir();
    }

    // 资源数据根：安装包与源码树都放在 resources\ 下（缺目录时回退到根）。
    std::wstring MainWindow::ResourceDir()
    {
        std::wstring r = PathJoin(root_, L"resources");
        return DirExists(r) ? r : root_;
    }

    // 语言包根：安装包与源码树统一放在 locales\ 下（兼容旧的 Language\）。
    std::wstring MainWindow::LocaleDir()
    {
        std::wstring l = PathJoin(root_, L"locales");
        return DirExists(l) ? l : PathJoin(root_, L"Language");
    }

    // 「更换模型」对话框的默认浏览目录 = 模型文件所在目录。
    // 目录以「相对部署根」的形式书写（models / resources\models），运行时再解析成绝对路径：
    // 这样开发态（源码根）和安装态（exe 目录）都能落到同一处，不依赖任何写死的绝对路径，
    // 解析方式与 ScanModelFiles / FindVadModel / LocaleDir 保持一致。
    std::wstring MainWindow::ModelPickerDir()
    {
        // 1) 当前模型所在目录：位于部署根内时用相对路径表达，避免把绝对路径带进界面逻辑
        std::wstring cur = ParentDir(modelFile_);
        if (!cur.empty())
        {
            std::wstring rel = RelativePath(root_, cur);
            std::wstring dir = rel.empty() ? cur : ResolvePath(root_, rel);
            if (DirExists(dir)) return dir;
        }

        // 2) 默认模型目录（相对部署根）
        std::wstring modelsRel = RelativePath(root_, PathJoin(ResourceDir(), L"models"));
        if (modelsRel == L".") modelsRel = L"models";
        if (!modelsRel.empty())
        {
            std::wstring dir = ResolvePath(root_, modelsRel);
            if (DirExists(dir)) return dir;
        }

        // 3) 回落：资源根 / exe 目录，保证对话框一定从一个存在的目录打开
        if (DirExists(ResourceDir())) return ResourceDir();
        return GetExeDir();
    }

    std::wstring MainWindow::FindFfmpeg()
    {
        std::wstring p = PathJoin(ResourceDir(), L"ffmpeg\\ffmpeg.exe");
        if (FileExists(p)) return p;
        p = PathJoin(GetExeDir(), L"ffmpeg\\ffmpeg.exe");
        if (FileExists(p)) return p;
        p = PathJoin(root_, L"ffmpeg\\ffmpeg.exe");
        if (FileExists(p)) return p;
        wchar_t buf[MAX_PATH] = { 0 };
        DWORD r = SearchPathW(NULL, L"ffmpeg.exe", NULL, MAX_PATH, buf, NULL);
        if (r > 0 && r < MAX_PATH) return std::wstring(buf);
        return std::wstring();
    }

    std::wstring MainWindow::FindVadModel()
    {
        std::wstring dir = PathJoin(ResourceDir(), L"models\\vad");
        if (!DirExists(dir)) return std::wstring();
        WIN32_FIND_DATAW fd;
        ZeroMemory(&fd, sizeof(fd));
        HANDLE h = FindFirstFileW(PathJoin(dir, L"*.onnx").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return std::wstring();
        std::wstring p = PathJoin(dir, fd.cFileName);
        FindClose(h);
        return p;
    }

    std::wstring MainWindow::PickDefaultModel(const std::vector<std::wstring>& models)
    {
        for (const auto& m : models)
        {
            std::wstring n = LowerName(BaseName(m));
            if (n.find(L"asr") != std::wstring::npos) return m;
        }
        return models.empty() ? std::wstring() : models[0];
    }

    void MainWindow::ScanModelFiles()
    {
        modelFiles_.clear();
        std::wstring dir = PathJoin(ResourceDir(), L"models");
        if (DirExists(dir)) CollectModelFiles(dir, &modelFiles_, 0);
        std::sort(modelFiles_.begin(), modelFiles_.end());
    }
}
