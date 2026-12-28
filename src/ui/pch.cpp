#include "pch.h"
#include "App.xaml.h"
#include "single_instance.h"

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    // 单实例检查放在最前面：重复启动时在初始化 WinRT/XAML、加载模型和启动识别服务之前就退出，
    // 并把已运行实例的主窗口（含收进托盘的）带到前台。
    if (!civra::AcquireSingleInstance())
        return 0;

    winrt::init_apartment(winrt::apartment_type::single_threaded);
    ::winrt::Microsoft::UI::Xaml::Application::Start([](auto&&) {
        ::winrt::make<::winrt::CivraWinUI::implementation::App>();
    });
    return 0;
}
