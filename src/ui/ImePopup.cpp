#include "pch.h"
#include "ImePopup.h"
#include "../core/i18n.h"
#include <algorithm>
#include <cmath>
#include <cwchar>
#ifdef __has_include
#if __has_include(<winrt/Microsoft.UI.Interop.h>)
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Content.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Microsoft.UI.Interop.h>
#define CIVRA_IME_XAML_HOST 1
#endif
#endif

namespace
{
    constexpr const wchar_t* kClassName = L"CivraImePopup";
    constexpr UINT_PTR kHideTimerId = 1;
    constexpr UINT_PTR kSpinTimerId = 2;
    constexpr UINT kHideDelayMs = 3200;
    constexpr UINT kSpinTickMs = 90;

    struct Layout
    {
        int w = 0, h = 0, pad = 0, gapHint = 0, hintH = 0, lineH = 0;
        int boxPadX = 0, boxPadY = 0, icon = 0, iconGap = 0;
        RECT box{};
        RECT content{};
        RECT iconRc{};
        bool showHint = false;
        bool showIcon = false;
    };

    struct Colors
    {
        COLORREF bg, border, accent, text, hint, boxHover, error;
    };

    Colors Palette(bool dark)
    {
        if (dark)
            return { RGB(43,43,43), RGB(72,72,72), RGB(102,196,255),
                     RGB(245,245,245), RGB(170,170,170), RGB(52,72,94), RGB(255,128,118) };
        return { RGB(255,255,255), RGB(224,224,224), RGB(0,95,184),
                 RGB(26,26,26), RGB(117,117,117), RGB(240,246,252), RGB(196,43,28) };
    }

    HFONT MakeFont(int logicalPx, int weight, int dpi)
    {
        LOGFONTW lf{};
        lf.lfHeight = -MulDiv(logicalPx, dpi > 0 ? dpi : 96, 96);
        lf.lfWeight = weight;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfQuality = CLEARTYPE_QUALITY;
        lf.lfPitchAndFamily = DEFAULT_PITCH | FF_SWISS;
        wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
        return CreateFontIndirectW(&lf);
    }

    // WinUI3 FontIcon 使用的图标字体：Win11 为 Segoe Fluent Icons，Win10 回退 Segoe MDL2 Assets。
    const wchar_t* IconFontFace()
    {
        static const wchar_t* resolved = []() -> const wchar_t* {
            static const wchar_t* const kCandidates[] = { L"Segoe Fluent Icons", L"Segoe MDL2 Assets" };
            HDC dc = CreateCompatibleDC(nullptr);
            if (!dc) return nullptr;
            const wchar_t* found = nullptr;
            for (const wchar_t* cand : kCandidates)
            {
                LOGFONTW lf{};
                lf.lfHeight = -16;
                lf.lfCharSet = DEFAULT_CHARSET;
                wcscpy_s(lf.lfFaceName, cand);
                HFONT f = CreateFontIndirectW(&lf);
                if (!f) continue;
                HGDIOBJ old = SelectObject(dc, f);
                wchar_t actual[LF_FACESIZE]{};
                GetTextFaceW(dc, LF_FACESIZE, actual);
                SelectObject(dc, old);
                DeleteObject(f);
                if (_wcsicmp(actual, cand) == 0)
                {
                    found = cand;
                    break;
                }
            }
            DeleteDC(dc);
            return found;
        }();
        return resolved;
    }

    HFONT MakeIconFont(int logicalPx, int dpi)
    {
        const wchar_t* face = IconFontFace();
        if (!face) return nullptr;
        LOGFONTW lf{};
        lf.lfHeight = -MulDiv(logicalPx, dpi > 0 ? dpi : 96, 96);
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfQuality = CLEARTYPE_QUALITY;
        lf.lfPitchAndFamily = DEFAULT_PITCH;
        wcscpy_s(lf.lfFaceName, face);
        return CreateFontIndirectW(&lf);
    }

    int S(int v, int dpi) { return MulDiv(v, dpi > 0 ? dpi : 96, 96); }

    std::wstring HintForMode(civra::ImePopup::Mode mode)
    {
        switch (mode)
        {
        case civra::ImePopup::Mode::Recording: return i18n::Tr(L"松开结束 · Esc 取消");
        case civra::ImePopup::Mode::Finishing: return i18n::Tr(L"Esc 取消");
        case civra::ImePopup::Mode::Ready: return i18n::Tr(L"Enter 输入 · Esc 取消");
        default: return L"";
        }
    }

    int MeasureSingleLine(HDC hdc, HFONT font, const std::wstring& text)
    {
        if (!hdc || !font || text.empty()) return 0;
        HGDIOBJ old = SelectObject(hdc, font);
        RECT r{ 0, 0, 0, 0 };
        DrawTextW(hdc, text.c_str(), (int)text.size(), &r,
                  DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, old);
        return (int)(r.right - r.left);
    }

    Layout ComputeLayout(HDC hdc, int maxWidth, int dpi, civra::ImePopup::Mode mode,
                         const std::wstring& text)
    {
        using Mode = civra::ImePopup::Mode;
        Layout L;
        L.pad = S(7, dpi);
        L.boxPadX = S(9, dpi);
        L.boxPadY = S(6, dpi);
        L.icon = S(14, dpi);
        L.iconGap = S(5, dpi);
        L.gapHint = S(3, dpi);
        L.hintH = S(14, dpi);
        L.lineH = S(18, dpi);
        L.showHint = (mode != Mode::Message && mode != Mode::Loading);
        L.showIcon = (mode == Mode::Loading || mode == Mode::Recording ||
                      mode == Mode::Finishing);

        HFONT body = MakeFont(14, FW_NORMAL, dpi);
        HFONT smallFont = MakeFont(11, FW_NORMAL, dpi);
        const std::wstring hint = L.showHint ? HintForMode(mode) : L"";
        const int textW = MeasureSingleLine(hdc, body, text);
        const int hintW = MeasureSingleLine(hdc, smallFont, hint);

        const int maxW = std::max(S(80, dpi), maxWidth);
        int minW = S((L.showIcon && text.empty()) ? 54 : 112, dpi);
        if (minW > maxW) minW = maxW;

        const int iconBlock = L.showIcon ? (L.icon + (text.empty() ? 0 : L.iconGap)) : 0;
        const int contentW = 2 * L.pad + 2 * L.boxPadX + iconBlock + textW;
        const int hintTotalW = L.showHint ? (2 * L.pad + hintW) : 0;
        const int desiredW = std::max({ minW, contentW, hintTotalW });
        L.w = std::min(desiredW, maxW);

        const int innerW = std::max(S(24, dpi), L.w - 2 * L.pad - 2 * L.boxPadX - iconBlock);
        int textH = L.lineH;
        if (!text.empty())
        {
            HGDIOBJ old = SelectObject(hdc, body);
            RECT tr{ 0, 0, innerW, 0 };
            DrawTextW(hdc, text.c_str(), (int)text.size(), &tr,
                      DT_CALCRECT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX | DT_EXPANDTABS);
            SelectObject(hdc, old);
            textH = std::max(L.lineH, (int)(tr.bottom - tr.top));
        }
        int boxH = std::max(S(28, dpi), textH + 2 * L.boxPadY);
        const int maxBoxH = S(112, dpi);
        if (boxH > maxBoxH) boxH = maxBoxH;

        L.box = RECT{ L.pad, L.pad, L.w - L.pad, L.pad + boxH };
        const int textLeft = L.box.left + L.boxPadX +
                             (L.showIcon && !text.empty() ? (L.icon + L.iconGap) : 0);
        L.content = RECT{ textLeft, L.box.top + L.boxPadY, L.box.right - L.boxPadX, L.box.bottom - L.boxPadY };
        if (L.showIcon)
        {
            const int boxW = L.box.right - L.box.left;
            const int boxH2 = L.box.bottom - L.box.top;
            int ix = 0, iy = 0;
            if (text.empty())
            {
                ix = L.box.left + (boxW - L.icon) / 2;
                iy = L.box.top + (boxH2 - L.icon) / 2;
            }
            else
            {
                ix = L.box.left + L.boxPadX;
                iy = L.box.top + L.boxPadY + std::max(0, (L.lineH - L.icon) / 2);
            }
            L.iconRc = RECT{ ix, iy, ix + L.icon, iy + L.icon };
        }
        L.h = L.box.bottom + (L.showHint ? (L.gapHint + L.hintH) : 0) + L.pad;
        DeleteObject(body);
        DeleteObject(smallFont);
        return L;
    }
}

namespace civra
{
#ifdef CIVRA_IME_XAML_HOST
    // WinUI3 XAML Island 承载层：用原生 ProgressRing 绘制高 DPI 矢量加载动画。
    // 仅用于 Loading 状态的小块区域；初始化/显示失败时 ok=false，自动回退 GDI 圆环。
    struct ImePopup::XamlHost
    {
        winrt::Microsoft::UI::Xaml::Hosting::DesktopWindowXamlSource source{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Grid root{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ProgressRing ring{ nullptr };
        winrt::Microsoft::UI::Content::DesktopChildSiteBridge bridge{ nullptr };
        bool ok = false;
    };

    namespace
    {
        winrt::Windows::UI::Color ToWinColor(COLORREF c)
        {
            return winrt::Windows::UI::ColorHelper::FromArgb(
                255, GetRValue(c), GetGValue(c), GetBValue(c));
        }
    }
#endif

    ImePopup::~ImePopup() { Destroy(); }

    void ImePopup::EnsureClass()
    {
        static bool registered = false;
        if (registered) return;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DROPSHADOW;
        wc.lpfnWndProc = &ImePopup::WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClassName;
        if (RegisterClassExW(&wc)) registered = true;
        else if (GetLastError() == ERROR_CLASS_ALREADY_EXISTS) registered = true;
    }

    void ImePopup::CreateWindowIfNeeded()
    {
        if (hwnd_ && IsWindow(hwnd_)) return;
        EnsureClass();
        hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kClassName, L"Civra IME", WS_POPUP,
            0, 0, 10, 10, nullptr, nullptr, GetModuleHandleW(nullptr), this);
        if (hwnd_)
        {
            dpi_ = (int)GetDpiForWindow(hwnd_);
            if (dpi_ <= 0) dpi_ = 96;
        }
    }

    LRESULT CALLBACK ImePopup::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        ImePopup* self = nullptr;
        if (msg == WM_NCCREATE)
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<ImePopup*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)self);
            if (self) self->hwnd_ = hwnd;
        }
        else
        {
            self = reinterpret_cast<ImePopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg)
        {
        case WM_ERASEBKGND: return 1;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT && self->mode_ == Mode::Ready && self->hover_)
            {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE:
            if (self->mode_ == Mode::Ready)
            {
                POINT pt{ (short)LOWORD(lParam), (short)HIWORD(lParam) };
                const bool inside = PtInRect(&self->candidateRect_, pt) != FALSE;
                if (inside != self->hover_)
                {
                    self->hover_ = inside;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                if (!self->trackingMouse_)
                {
                    TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                    if (TrackMouseEvent(&tme)) self->trackingMouse_ = true;
                }
            }
            return 0;
        case WM_MOUSELEAVE:
            self->trackingMouse_ = false;
            if (self->hover_) { self->hover_ = false; InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        case WM_LBUTTONDOWN:
            return 0;
        case WM_LBUTTONUP:
            if (self->mode_ == Mode::Ready)
            {
                POINT pt{ (short)LOWORD(lParam), (short)HIWORD(lParam) };
                if (PtInRect(&self->candidateRect_, pt))
                {
                    auto cb = self->onCommit;
                    if (cb) cb();
                }
            }
            return 0;
        case WM_TIMER:
            if (wParam == kHideTimerId) { self->Hide(); return 0; }
            if (wParam == kSpinTimerId)
            {
                if (self->mode_ == Mode::Loading && !self->XamlLoadingReady())
                {
                    self->loadingAngle_ = (self->loadingAngle_ + 30) % 360;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                else
                {
                    KillTimer(hwnd, kSpinTimerId);
                }
                return 0;
            }
            break;
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            if (rc.right > 0 && rc.bottom > 0)
            {
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
                if (mem && bmp)
                {
                    HGDIOBJ oldBmp = SelectObject(mem, bmp);
                    self->Paint(mem, rc);
                    BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
                    SelectObject(mem, oldBmp);
                }
                if (bmp) DeleteObject(bmp);
                if (mem) DeleteDC(mem);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DPICHANGED:
            self->dpi_ = (int)HIWORD(wParam);
            if (self->dpi_ <= 0) self->dpi_ = 96;
            if (self->mode_ != Mode::Hidden) self->ApplyLayoutAndShow();
            else InvalidateRect(hwnd, nullptr, TRUE);
            return 0;
        case WM_DESTROY:
            self->DestroyXamlLoading();
            KillTimer(hwnd, kHideTimerId);
            KillTimer(hwnd, kSpinTimerId);
            self->hideTimer_ = 0;
            self->hwnd_ = nullptr;
            self->mode_ = Mode::Hidden;
            return 0;
        default: break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void ImePopup::SetDark(bool dark)
    {
        if (dark_ == dark) return;
        dark_ = dark;
#ifdef CIVRA_IME_XAML_HOST
        if (xamlHost_ && xamlHost_->ok)
        {
            try
            {
                const Colors C = Palette(dark_);
                if (xamlHost_->root)
                {
                    xamlHost_->root.RequestedTheme(dark_ ? winrt::Microsoft::UI::Xaml::ElementTheme::Dark
                                                          : winrt::Microsoft::UI::Xaml::ElementTheme::Light);
                    xamlHost_->root.Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(ToWinColor(C.bg)));
                }
                if (xamlHost_->ring)
                    xamlHost_->ring.Foreground(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(ToWinColor(C.accent)));
            }
            catch (...) {}
        }
#endif
        if (hwnd_ && IsWindowVisible(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void ImePopup::SetHotkeyText(const std::wstring& hotkeyText) { hotkeyText_ = hotkeyText; }

    bool ImePopup::IsVisible() const
    {
        return hwnd_ && IsWindow(hwnd_) && IsWindowVisible(hwnd_);
    }

    void ImePopup::StopSpinTimer()
    {
        if (hwnd_ && IsWindow(hwnd_)) KillTimer(hwnd_, kSpinTimerId);
    }

    bool ImePopup::XamlLoadingReady() const
    {
#ifdef CIVRA_IME_XAML_HOST
        return xamlHost_ && xamlHost_->ok && xamlHost_->bridge;
#else
        return false;
#endif
    }

    void ImePopup::ShowXamlLoading(const RECT& box, int dpi)
    {
#ifdef CIVRA_IME_XAML_HOST
        if (!hwnd_ || !IsWindow(hwnd_)) return;
        if (!xamlHost_)
        {
            xamlHost_ = new XamlHost();
            try
            {
                auto source = winrt::Microsoft::UI::Xaml::Hosting::DesktopWindowXamlSource();
                source.Initialize(winrt::Microsoft::UI::GetWindowIdFromWindow(hwnd_));

                const Colors C = Palette(dark_);
                winrt::Microsoft::UI::Xaml::Controls::Grid root;
                root.RequestedTheme(dark_ ? winrt::Microsoft::UI::Xaml::ElementTheme::Dark
                                          : winrt::Microsoft::UI::Xaml::ElementTheme::Light);
                root.Background(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(ToWinColor(C.bg)));

                winrt::Microsoft::UI::Xaml::Controls::ProgressRing ring;
                ring.IsIndeterminate(true);
                ring.IsActive(true);
                ring.Width(S(18, dpi));
                ring.Height(S(18, dpi));
                ring.Foreground(winrt::Microsoft::UI::Xaml::Media::SolidColorBrush(ToWinColor(C.accent)));
                ring.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Center);
                ring.VerticalAlignment(winrt::Microsoft::UI::Xaml::VerticalAlignment::Center);
                root.Children().Append(ring);
                source.Content(root);

                xamlHost_->source = source;
                xamlHost_->root = root;
                xamlHost_->ring = ring;
                xamlHost_->bridge = source.SiteBridge();
                xamlHost_->ok = true;
            }
            catch (...)
            {
                try
                {
                    if (xamlHost_->source) xamlHost_->source.Close();
                }
                catch (...) {}
                xamlHost_->ok = false;
            }
        }
        if (!xamlHost_->ok || !xamlHost_->bridge) return;
        try
        {
            if (xamlHost_->ring) xamlHost_->ring.IsActive(true);
            const int tile = S(26, dpi);
            const int cx = (box.left + box.right) / 2;
            const int cy = (box.top + box.bottom) / 2;
            winrt::Windows::Graphics::RectInt32 rect{ cx - tile / 2, cy - tile / 2, tile, tile };
            xamlHost_->bridge.MoveAndResize(rect);
            xamlHost_->bridge.Show();
        }
        catch (...)
        {
            xamlHost_->ok = false;
        }
#else
        (void)box;
        (void)dpi;
#endif
    }

    void ImePopup::HideXamlLoading()
    {
#ifdef CIVRA_IME_XAML_HOST
        if (!xamlHost_ || !xamlHost_->ok) return;
        try
        {
            if (xamlHost_->ring) xamlHost_->ring.IsActive(false);
            if (xamlHost_->bridge) xamlHost_->bridge.Hide();
        }
        catch (...) {}
#endif
    }

    void ImePopup::DestroyXamlLoading()
    {
#ifdef CIVRA_IME_XAML_HOST
        if (!xamlHost_) return;
        try
        {
            if (xamlHost_->bridge) xamlHost_->bridge.Hide();
            if (xamlHost_->ring) xamlHost_->ring.IsActive(false);
            if (xamlHost_->source)
            {
                xamlHost_->source.Content(nullptr);
                xamlHost_->source.Close();
            }
        }
        catch (...) {}
        delete xamlHost_;
        xamlHost_ = nullptr;
#endif
    }

    void ImePopup::ShowLoading()
    {
        CreateWindowIfNeeded();
        if (!hwnd_) return;
        KillTimer(hwnd_, kHideTimerId);
        hideTimer_ = 0;
        mode_ = Mode::Loading;
        text_.clear();
        message_.clear();
        hover_ = false;
        loadingAngle_ = 0;
        ApplyLayoutAndShow();
        if (!XamlLoadingReady()) SetTimer(hwnd_, kSpinTimerId, kSpinTickMs, nullptr);
    }

    void ImePopup::ShowRecording(const std::wstring& hotkeyText)
    {
        CreateWindowIfNeeded();
        if (!hwnd_) return;
        StopSpinTimer();
        KillTimer(hwnd_, kHideTimerId);
        hideTimer_ = 0;
        mode_ = Mode::Recording;
        hotkeyText_ = hotkeyText;
        text_.clear();
        message_.clear();
        hover_ = false;
        ApplyLayoutAndShow();
    }

    void ImePopup::UpdateRecordingText(const std::wstring& text)
    {
        if (mode_ != Mode::Recording && mode_ != Mode::Finishing) return;
        if (text_ == text) return;
        text_ = text;
        ApplyLayoutAndShow();
    }

    void ImePopup::SetFinishing(const std::wstring& text)
    {
        if (!hwnd_) return;
        StopSpinTimer();
        mode_ = Mode::Finishing;
        text_ = text;
        hover_ = false;
        ApplyLayoutAndShow();
    }

    void ImePopup::ShowReady(const std::wstring& text)
    {
        CreateWindowIfNeeded();
        if (!hwnd_) return;
        StopSpinTimer();
        KillTimer(hwnd_, kHideTimerId);
        hideTimer_ = 0;
        mode_ = Mode::Ready;
        text_ = text;
        hover_ = false;
        ApplyLayoutAndShow();
    }

    void ImePopup::ShowMessage(const std::wstring& message)
    {
        CreateWindowIfNeeded();
        if (!hwnd_) return;
        StopSpinTimer();
        KillTimer(hwnd_, kHideTimerId);
        mode_ = Mode::Message;
        text_ = message;
        message_ = message;
        hover_ = false;
        ApplyLayoutAndShow();
        SetTimer(hwnd_, kHideTimerId, kHideDelayMs, nullptr);
    }

    void ImePopup::Hide()
    {
        HideXamlLoading();
        if (hwnd_)
        {
            KillTimer(hwnd_, kHideTimerId);
            KillTimer(hwnd_, kSpinTimerId);
            hideTimer_ = 0;
            ShowWindow(hwnd_, SW_HIDE);
        }
        mode_ = Mode::Hidden;
        hover_ = false;
        trackingMouse_ = false;
    }

    void ImePopup::Destroy()
    {
        DestroyXamlLoading();
        if (hwnd_ && IsWindow(hwnd_))
        {
            KillTimer(hwnd_, kHideTimerId);
            KillTimer(hwnd_, kSpinTimerId);
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        mode_ = Mode::Hidden;
    }

    void ImePopup::ApplyLayoutAndShow()
    {
        if (!hwnd_ || !IsWindow(hwnd_)) return;
        dpi_ = (int)GetDpiForWindow(hwnd_);
        if (dpi_ <= 0) dpi_ = 96;

        POINT cursor{ 0, 0 };
        GetCursorPos(&cursor);
        HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        int maxWidth = S(360, dpi_);
        if (GetMonitorInfoW(mon, &mi))
        {
            const int workW = (mi.rcWork.right - mi.rcWork.left) - S(16, dpi_);
            if (workW > 0) maxWidth = std::min(maxWidth, workW);
        }

        HDC hdc = GetDC(hwnd_);
        const Layout L = ComputeLayout(hdc, maxWidth, dpi_, mode_, text_);
        if (hdc) ReleaseDC(hwnd_, hdc);
        candidateRect_ = L.box;

        RECT cur{};
        const bool wasVisible = IsWindowVisible(hwnd_) != FALSE;
        if (wasVisible && GetWindowRect(hwnd_, &cur))
        {
            SetWindowPos(hwnd_, HWND_TOPMOST, cur.left, cur.top, L.w, L.h,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        else
        {
            PositionWindow(L.w, L.h);
        }

        HRGN rgn = CreateRoundRectRgn(0, 0, L.w + 1, L.h + 1, S(8, dpi_), S(8, dpi_));
        if (rgn) SetWindowRgn(hwnd_, rgn, TRUE);
        if (mode_ == Mode::Loading) ShowXamlLoading(L.box, dpi_);
        else HideXamlLoading();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void ImePopup::PositionWindow(int w, int h)
    {
        if (!hwnd_) return;
        POINT anchor{ 0, 0 };
        bool fromCaret = false;
        GUITHREADINFO gti{ sizeof(gti) };
        if (GetGUIThreadInfo(0, &gti) && gti.hwndCaret && IsWindow(gti.hwndCaret))
        {
            POINT pt{ gti.rcCaret.left, gti.rcCaret.bottom };
            if (ClientToScreen(gti.hwndCaret, &pt))
            {
                anchor = pt;
                fromCaret = true;
            }
        }
        if (!fromCaret) GetCursorPos(&anchor);

        int x = fromCaret ? (anchor.x - S(2, dpi_)) : (anchor.x + S(8, dpi_));
        int y = fromCaret ? (anchor.y + S(4, dpi_)) : (anchor.y + S(12, dpi_));
        HMONITOR mon = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(mon, &mi))
        {
            const int margin = S(8, dpi_);
            if (x + w > mi.rcWork.right - margin) x = mi.rcWork.right - w - margin;
            if (x < mi.rcWork.left + margin) x = mi.rcWork.left + margin;
            if (y + h > mi.rcWork.bottom - margin)
            {
                y = anchor.y - h - S(4, dpi_);
                if (y < mi.rcWork.top + margin) y = mi.rcWork.bottom - h - margin;
            }
            if (y < mi.rcWork.top + margin) y = mi.rcWork.top + margin;
        }
        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    void ImePopup::DrawTextLine(HDC hdc, const std::wstring& text, RECT rc, COLORREF color,
                                HFONT font, UINT format)
    {
        if (text.empty() || !font) return;
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, color);
        HGDIOBJ old = SelectObject(hdc, font);
        DrawTextW(hdc, text.c_str(), (int)text.size(), &rc, format | DT_NOPREFIX);
        SelectObject(hdc, old);
    }

    void ImePopup::DrawMicIcon(HDC hdc, const RECT& rc, COLORREF color)
    {
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0) return;

        // 优先使用 WinUI3 同款图标字形（Microphone），与 XAML FontIcon 风格一致
        if (HFONT iconFont = MakeIconFont(16, dpi_))
        {
            const wchar_t glyph = L'\xE720';
            HGDIOBJ oldFont = SelectObject(hdc, iconFont);
            const int oldMode = SetBkMode(hdc, TRANSPARENT);
            const COLORREF oldColor = SetTextColor(hdc, color);

            GLYPHMETRICS gm{};
            MAT2 mat{ { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };
            TEXTMETRICW tm{};
            GetTextMetricsW(hdc, &tm);
            bool drawn = false;
            if (GetGlyphOutlineW(hdc, glyph, GGO_METRICS, &gm, 0, nullptr, &mat) != GDI_ERROR &&
                gm.gmBlackBoxX > 0 && gm.gmBlackBoxY > 0)
            {
                // 按字形实际墨迹范围做视觉居中，而不是按字符格居中
                const int inkW = (int)gm.gmBlackBoxX;
                const int inkH = (int)gm.gmBlackBoxY;
                const int inkTop = (int)tm.tmAscent - (int)gm.gmptGlyphOrigin.y;
                const int x = rc.left + (w - inkW) / 2 - (int)gm.gmptGlyphOrigin.x;
                const int y = rc.top + (h - inkH) / 2 - inkTop;
                drawn = TextOutW(hdc, x, y, &glyph, 1) != FALSE;
            }

            SetTextColor(hdc, oldColor);
            SetBkMode(hdc, oldMode);
            SelectObject(hdc, oldFont);
            DeleteObject(iconFont);
            if (drawn) return;
        }

        // 图标字体不可用时回退到 GDI 矢量绘制
        const double cx = (rc.left + rc.right) * 0.5;
        const int stroke = std::max(1, S(1, dpi_));

        // 麦克风胶囊
        const int cw = std::max(2, (int)std::lround(w * 0.34));
        const int ch = std::max(3, (int)std::lround(h * 0.54));
        const int top = rc.top + (int)std::lround(h * 0.05);
        {
            HBRUSH brush = CreateSolidBrush(color);
            HGDIOBJ oldBrush = SelectObject(hdc, brush);
            HGDIOBJ oldPen = SelectObject(hdc, GetStockObject(NULL_PEN));
            RoundRect(hdc, (int)std::lround(cx - cw / 2.0), top,
                      (int)std::lround(cx + cw / 2.0), top + ch, cw, cw);
            SelectObject(hdc, oldPen);
            SelectObject(hdc, oldBrush);
            DeleteObject(brush);
        }

        // U 形支架
        const double r = w * 0.30;
        const double cy = rc.top + h * 0.40;
        constexpr int N = 12;
        POINT pts[N + 1];
        const double pi = 3.14159265358979323846;
        for (int i = 0; i <= N; ++i)
        {
            const double a = pi * (double)i / (double)N;
            pts[i].x = (int)std::lround(cx + r * std::cos(a));
            pts[i].y = (int)std::lround(cy + r * std::sin(a));
        }
        HPEN pen = CreatePen(PS_SOLID, stroke, color);
        HGDIOBJ oldPen = SelectObject(hdc, pen);
        Polyline(hdc, pts, N + 1);
        MoveToEx(hdc, (int)std::lround(cx), (int)std::lround(cy + r), nullptr);
        LineTo(hdc, (int)std::lround(cx), rc.bottom - 1);
        SelectObject(hdc, oldPen);
        DeleteObject(pen);
    }

    void ImePopup::DrawLoadingIcon(HDC hdc, const RECT& rc, COLORREF color)
    {
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0) return;
        const double cx = (rc.left + rc.right) * 0.5;
        const double cy = (rc.top + rc.bottom) * 0.5;
        const int stroke = std::max(1, S(2, dpi_));
        const double r = std::max(2.0, std::min(w, h) * 0.5 - stroke);
        const double pi = 3.14159265358979323846;

        // 底环（浅色轨道）
        {
            HPEN track = CreatePen(PS_SOLID, std::max(1, stroke - 1),
                                   dark_ ? RGB(86, 86, 86) : RGB(200, 200, 200));
            HGDIOBJ oldPen = SelectObject(hdc, track);
            HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
            Ellipse(hdc, (int)std::lround(cx - r), (int)std::lround(cy - r),
                    (int)std::lround(cx + r), (int)std::lround(cy + r));
            SelectObject(hdc, oldBrush);
            SelectObject(hdc, oldPen);
            DeleteObject(track);
        }

        // 旋转中的 270° 弧段
        constexpr int N = 24;
        POINT pts[N + 1];
        const double start = (double)loadingAngle_ * pi / 180.0;
        const double sweep = 1.5 * pi;
        for (int i = 0; i <= N; ++i)
        {
            const double a = start + sweep * (double)i / (double)N;
            pts[i].x = (int)std::lround(cx + r * std::cos(a));
            pts[i].y = (int)std::lround(cy + r * std::sin(a));
        }
        HPEN pen = CreatePen(PS_SOLID, stroke, color);
        HGDIOBJ oldPen = SelectObject(hdc, pen);
        Polyline(hdc, pts, N + 1);
        SelectObject(hdc, oldPen);
        DeleteObject(pen);
    }

    void ImePopup::Paint(HDC hdc, const RECT& rc)
    {
        const Colors C = Palette(dark_);
        const int dpi = dpi_;
        const Layout L = ComputeLayout(hdc, rc.right, dpi, mode_, text_);

        // 整体圆角背景（模拟 Windows 输入法候选框）
        {
            HBRUSH bg = CreateSolidBrush(C.bg);
            HPEN border = CreatePen(PS_SOLID, 1, C.border);
            HGDIOBJ oldBrush = SelectObject(hdc, bg);
            HGDIOBJ oldPen = SelectObject(hdc, border);
            RoundRect(hdc, 0, 0, rc.right, rc.bottom, S(8, dpi), S(8, dpi));
            SelectObject(hdc, oldPen);
            SelectObject(hdc, oldBrush);
            DeleteObject(border);
            DeleteObject(bg);
        }

        // 可点击候选项悬停高亮
        if (mode_ == Mode::Ready && hover_)
        {
            HBRUSH hover = CreateSolidBrush(C.boxHover);
            HPEN hp = CreatePen(PS_SOLID, 1, C.accent);
            HGDIOBJ oldBrush = SelectObject(hdc, hover);
            HGDIOBJ oldPen = SelectObject(hdc, hp);
            RoundRect(hdc, L.box.left, L.box.top, L.box.right, L.box.bottom, S(5, dpi), S(5, dpi));
            SelectObject(hdc, oldPen);
            SelectObject(hdc, oldBrush);
            DeleteObject(hp);
            DeleteObject(hover);
        }

        HFONT smallFont = MakeFont(11, FW_NORMAL, dpi);
        HFONT bodyFont = MakeFont(14, FW_NORMAL, dpi);

        if (L.showIcon)
        {
            if (mode_ == Mode::Loading)
            {
                // WinUI3 ProgressRing 承载成功时由 XAML Island 绘制，GDI 只画回退圆环
                if (!XamlLoadingReady()) DrawLoadingIcon(hdc, L.iconRc, C.accent);
            }
            else
                DrawMicIcon(hdc, L.iconRc, C.accent);
        }

        if (!text_.empty())
        {
            const COLORREF textColor = (mode_ == Mode::Message) ? C.error : C.text;
            DrawTextLine(hdc, text_, L.content, textColor, bodyFont,
                         DT_LEFT | DT_TOP | DT_WORDBREAK | DT_EDITCONTROL | DT_END_ELLIPSIS);
        }

        if (L.showHint)
        {
            RECT hintRc{ L.pad, L.box.bottom + L.gapHint, rc.right - L.pad,
                         L.box.bottom + L.gapHint + L.hintH };
            DrawTextLine(hdc, HintForMode(mode_), hintRc, C.hint, smallFont,
                         DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }

        DeleteObject(smallFont);
        DeleteObject(bodyFont);
    }
}
