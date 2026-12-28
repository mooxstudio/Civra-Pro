// TrayIcon.h —— 系统托盘图标 + 右键菜单
//
// 设计要点（为了不影响现有服务/功能）：
//   * 不新建消息窗口、不开新线程：托盘回调直接挂到主窗口上（由 MainWindow 用
//     GWLP_WNDPROC 子类化后转发过来），所以回调天然运行在 UI 线程，可以直接操作 XAML。
//   * 鼠标停留只显示系统提示文字，不再弹出任何浮窗；所有操作都放在右键菜单里。
#pragma once

#include <functional>
#include <string>

namespace civra
{
    class TrayIcon
    {
    public:
        TrayIcon() = default;
        ~TrayIcon();

        TrayIcon(const TrayIcon&) = delete;
        TrayIcon& operator=(const TrayIcon&) = delete;

        // ---- 用户动作回调（均在 UI 线程执行）----
        std::function<void()> onShow;      // 显示主界面
        std::function<void()> onSettings;  // 打开设置
        std::function<void()> onExit;      // 退出程序
        std::function<void()> onImeSettings;            // 打开输入法页面
        std::function<bool()> isImeEnabled;             // 输入法当前是否启用（右键菜单勾选状态）
        std::function<void(bool)> onImeEnabledToggle;   // 切换输入法启用状态

        // 创建托盘图标（mainWnd 既是图标的消息目标，也是右键菜单的归属窗口）
        bool Create(HWND mainWnd, HICON icon);

        // 删除托盘图标（可重复调用）
        void Destroy();

        // 界面语言变化后刷新托盘提示文字（右键菜单每次弹出时按当前词典现取）
        void ReloadText();

        // 托盘气泡提示（例如首次隐藏到托盘时告知用户程序仍在运行）
        void ShowBalloon(const std::wstring& title, const std::wstring& text);

        // 由主窗口的消息钩子转发进来；返回 true 表示已消费该消息
        bool HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT* result);

    private:
        LRESULT OnTrayMessage(WPARAM wParam, LPARAM lParam);

        void ShowContextMenu(POINT screenPt);
        void Activate(int action);          // 0=主界面 1=设置 2=退出

        bool AddIcon();

        HWND mainWnd_ = nullptr;
        HICON icon_ = nullptr;
        bool  added_ = false;
        bool  menuOpen_ = false;
        POINT lastIconPt_{ 0, 0 };   // 右键菜单定位：最近一次托盘回调带过来的坐标
    };
}
