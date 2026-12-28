#pragma once

#include <windows.h>
#include <functional>

namespace civra
{
    // 重复启动时由监听线程投递给首个实例主窗口的消息
    inline constexpr UINT kMsgActivateInstance = WM_APP + 42;

    // 在 wWinMain 最早期调用（初始化 WinRT/XAML/识别服务之前）：
    //   返回 true  = 当前进程是唯一实例，可以继续启动
    //   返回 false = 已有实例在运行，已请求它把主窗口带到前台，本次应直接退出
    bool AcquireSingleInstance();

    // 首个实例的界面就绪后调用：启动后台线程等待重复启动请求
    bool StartSingleInstanceListener(std::function<void()> onActivate);

    // 停止监听线程（不关闭单实例互斥体）
    void StopSingleInstanceListener();

    // 退出时释放监听线程与全部单实例句柄
    void ShutdownSingleInstance();
}
