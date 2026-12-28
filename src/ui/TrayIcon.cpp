#include "pch.h"
#include "TrayIcon.h"

#include <shellapi.h>

#include "../core/i18n.h"
#include "../core/version.h"

namespace
{
    // 托盘回调消息（≥ WM_USER，避免与系统消息冲突）
    constexpr UINT kTrayCallback = WM_APP + 41;
    constexpr UINT kTrayIconId   = 1;

    // 右键菜单条目命令号（0 表示用户取消）
    constexpr int kCmdShow        = 1;
    constexpr int kCmdSettings    = 2;
    constexpr int kCmdExit        = 3;
    constexpr int kCmdImeEnable   = 4;
    constexpr int kCmdImeSettings = 5;

    void CopyText(wchar_t* dst, size_t cap, const std::wstring& src)
    {
        if (cap == 0) return;
        wcsncpy_s(dst, cap, src.c_str(), _TRUNCATE);
    }

    std::wstring TipText()
    {
        return std::wstring(APP_NAME) + L" —— " + i18n::Tr(L"正在后台运行");
    }
}

namespace civra
{
    TrayIcon::~TrayIcon()
    {
        Destroy();
    }

    bool TrayIcon::Create(HWND mainWnd, HICON icon)
    {
        if (!mainWnd) return false;
        mainWnd_ = mainWnd;
        icon_ = icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
        return AddIcon();
    }

    bool TrayIcon::AddIcon()
    {
        if (!mainWnd_) return false;

        NOTIFYICONDATAW nid;
        ZeroMemory(&nid, sizeof(nid));
        nid.cbSize = sizeof(nid);
        nid.hWnd = mainWnd_;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
        nid.uCallbackMessage = kTrayCallback;
        nid.hIcon = icon_;
        CopyText(nid.szTip, _countof(nid.szTip), TipText());

        if (!Shell_NotifyIconW(NIM_ADD, &nid)) return false;

        // v4：回调里 lParam 低字是事件、wParam 里带图标坐标
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
        added_ = true;
        return true;
    }

    void TrayIcon::Destroy()
    {
        if (added_ && mainWnd_)
        {
            NOTIFYICONDATAW nid;
            ZeroMemory(&nid, sizeof(nid));
            nid.cbSize = sizeof(nid);
            nid.hWnd = mainWnd_;
            nid.uID = kTrayIconId;
            Shell_NotifyIconW(NIM_DELETE, &nid);
        }
        added_ = false;
        menuOpen_ = false;
    }

    void TrayIcon::ReloadText()
    {
        if (!added_ || !mainWnd_) return;
        NOTIFYICONDATAW nid;
        ZeroMemory(&nid, sizeof(nid));
        nid.cbSize = sizeof(nid);
        nid.hWnd = mainWnd_;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_TIP | NIF_SHOWTIP;
        CopyText(nid.szTip, _countof(nid.szTip), TipText());
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void TrayIcon::ShowBalloon(const std::wstring& title, const std::wstring& text)
    {
        if (!added_ || !mainWnd_) return;
        NOTIFYICONDATAW nid;
        ZeroMemory(&nid, sizeof(nid));
        nid.cbSize = sizeof(nid);
        nid.hWnd = mainWnd_;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_INFO;
        nid.dwInfoFlags = NIIF_INFO;
        CopyText(nid.szInfoTitle, _countof(nid.szInfoTitle), title);
        CopyText(nid.szInfo, _countof(nid.szInfo), text);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    // ---------------------------------------------------------------- 消息入口

    bool TrayIcon::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT* result)
    {
        (void)hwnd;

        if (msg == kTrayCallback)
        {
            if (result) *result = OnTrayMessage(wParam, lParam);
            return true;
        }

        // 资源管理器重启后系统会清空托盘图标，收到广播就补回来
        static const UINT kTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        if (kTaskbarCreated && msg == kTaskbarCreated)
        {
            added_ = false;
            AddIcon();
            if (result) *result = 0;
            return true;
        }
        return false;
    }

    LRESULT TrayIcon::OnTrayMessage(WPARAM wParam, LPARAM lParam)
    {
        const UINT evt = LOWORD(lParam);
        lastIconPt_.x = (int)(short)LOWORD(wParam);
        lastIconPt_.y = (int)(short)HIWORD(wParam);

        switch (evt)
        {
        case NIN_SELECT:
        case NIN_KEYSELECT:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
            Activate(0);
            return 0;

        case WM_CONTEXTMENU:
        case WM_RBUTTONUP:
        {
            POINT pt{ lastIconPt_.x, lastIconPt_.y };
            if (pt.x == 0 && pt.y == 0) GetCursorPos(&pt);
            ShowContextMenu(pt);
            return 0;
        }

        default:
            // 鼠标停留（WM_MOUSEMOVE / NIN_POPUPOPEN / NIN_POPUPCLOSE）不再弹任何浮窗，
            // 只保留系统自带的多行提示文字（szTip），所有操作都在右键菜单里。
            break;
        }
        return 0;
    }

    void TrayIcon::Activate(int action)
    {
        std::function<void()> fn;
        if (action == 0) fn = onShow;
        else if (action == 1) fn = onSettings;
        else fn = onExit;

        if (fn) fn();
    }

    void TrayIcon::ShowContextMenu(POINT screenPt)
    {
        if (!mainWnd_) return;
        HMENU menu = CreatePopupMenu();
        if (!menu) return;

        const std::wstring show = i18n::Tr(L"显示主界面");
        const std::wstring set  = i18n::Tr(L"设置");
        const std::wstring quit = i18n::Tr(L"退出");
        const std::wstring ime  = i18n::Tr(L"输入法");
        const std::wstring imeEnable = i18n::Tr(L"启用输入法");
        const std::wstring imeSettings = i18n::Tr(L"输入法设置");
        bool imeOn = false;
        AppendMenuW(menu, MF_STRING, kCmdShow, show.c_str());

        // 输入法子菜单：可直接勾选启用/禁用，也可打开输入法页面调整快捷键
        HMENU imeMenu = CreatePopupMenu();
        if (imeMenu)
        {
            imeOn = isImeEnabled ? isImeEnabled() : false;
            AppendMenuW(imeMenu, MF_STRING | (imeOn ? MF_CHECKED : 0), kCmdImeEnable, imeEnable.c_str());
            AppendMenuW(imeMenu, MF_STRING, kCmdImeSettings, imeSettings.c_str());
            AppendMenuW(menu, MF_POPUP, (UINT_PTR)imeMenu, ime.c_str());
        }
        AppendMenuW(menu, MF_STRING, kCmdSettings, set.c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdExit, quit.c_str());
        SetMenuDefaultItem(menu, kCmdShow, FALSE);

        // 托盘菜单必须先把归属窗口设为前台，否则点菜单外面不会自动收起
        menuOpen_ = true;
        SetForegroundWindow(mainWnd_);
        const UINT cmd = (UINT)TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                              screenPt.x, screenPt.y, 0, mainWnd_, nullptr);
        menuOpen_ = false;
        PostMessageW(mainWnd_, WM_NULL, 0, 0);
        DestroyMenu(menu);

        if (cmd == (UINT)kCmdImeEnable)
        {
            if (onImeEnabledToggle) onImeEnabledToggle(!imeOn);
        }
        else if (cmd == (UINT)kCmdImeSettings)
        {
            if (onImeSettings) onImeSettings();
        }
        else if (cmd >= (UINT)kCmdShow && cmd <= (UINT)kCmdExit)
            Activate((int)cmd - 1);
    }
}
