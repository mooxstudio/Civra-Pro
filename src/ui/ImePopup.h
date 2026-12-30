// ImePopup.h —— 侧载输入法的候选/选择浮窗（Win32 顶层窗口）
//
// 为什么不使用 XAML 窗口：
//   * 主窗口收进托盘后可能不可见，而输入法浮窗需要在任何前台程序上方出现；
//   * 浮窗不能抢走目标程序的键盘焦点（WS_EX_NOACTIVATE），点击文字也不能激活自己，
//     这样 Enter / 鼠标点击才能把结果直接输入到原来的焦点控件里。
#pragma once

#include <windows.h>

#include <functional>
#include <string>

namespace civra
{
    class ImePopup
    {
    public:
        enum class Mode
        {
            Hidden,
            Loading,     // 正在等待模型加载/麦克风就绪，显示加载图标
            Recording,   // 正在聆听，实时显示已识别片段
            Finishing,   // 已结束录音，等待识别结果
            Ready,       // 识别完成：按 Enter 或点击文字输入
            Message,     // 错误/提示，短暂显示后自动隐藏
        };

        ImePopup() = default;
        ~ImePopup();

        ImePopup(const ImePopup&) = delete;
        ImePopup& operator=(const ImePopup&) = delete;

        // 用户在浮窗里点击识别文字时触发（仅在 Ready 状态，UI 线程）
        std::function<void()> onCommit;

        void SetDark(bool dark);
        void SetHotkeyText(const std::wstring& hotkeyText);

        void ShowLoading();
        void ShowRecording(const std::wstring& hotkeyText);
        void UpdateRecordingText(const std::wstring& text);   // 录音/收尾阶段更新已识别文字（流式）
        void SetFinishing(const std::wstring& text);
        void ShowReady(const std::wstring& text);
        void ShowMessage(const std::wstring& message);
        void Hide();
        void Destroy();

        bool IsVisible() const;
        Mode CurrentMode() const { return mode_; }

    private:
        static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
        static void EnsureClass();

        void CreateWindowIfNeeded();
        void ApplyLayoutAndShow();
        void Paint(HDC hdc, const RECT& rc);
        void DrawTextLine(HDC hdc, const std::wstring& text, RECT rc, COLORREF color,
                          HFONT font, UINT format);
        void DrawMicIcon(HDC hdc, const RECT& rc, COLORREF color);
        void DrawLoadingIcon(HDC hdc, const RECT& rc, COLORREF color);
        void PositionWindow(int w, int h);
        void StopSpinTimer();
        // WinUI3 XAML Island 承载原生 ProgressRing（高 DPI 矢量抗锯齿）；不可用时回退 GDI 圆环
        struct XamlHost;
        void ShowXamlLoading(const RECT& box, int dpi);
        void HideXamlLoading();
        void DestroyXamlLoading();
        bool XamlLoadingReady() const;

        HWND hwnd_ = nullptr;
        Mode mode_ = Mode::Hidden;
        std::wstring text_;
        std::wstring message_;
        std::wstring hotkeyText_ = L"Alt + S";
        bool dark_ = false;
        bool hover_ = false;
        bool trackingMouse_ = false;
        RECT candidateRect_{};
        UINT_PTR hideTimer_ = 0;
        int loadingAngle_ = 0;
        int dpi_ = 96;
        XamlHost* xamlHost_ = nullptr;
    };
}
