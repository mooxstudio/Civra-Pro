#include "pch.h"
#include "App.xaml.h"
#include "MainWindow.xaml.h"
#include "../core/startup_reg.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;

namespace winrt::CivraWinUI::implementation
{
    App::App()
    {
        InitializeComponent();
    }

    void App::OnLaunched(LaunchActivatedEventArgs const&)
    {
        auto window = make<MainWindow>();
        m_window = window;
        window.Activate();

        // 开机自启动（Run 值带 --autostart）：窗口先激活完成初始化，随即隐藏到系统托盘，
        // 不弹出主界面；手动启动（开始菜单 / 桌面快捷方式）不带该参数，照常显示窗口。
        if (civra::startup::LaunchedFromAutoStart())
        {
            window.StartSilentToTray();
        }
    }
}
