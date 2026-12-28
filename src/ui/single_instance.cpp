#include "pch.h"
#include "single_instance.h"

#include <thread>
#include <utility>

namespace civra
{
    namespace
    {
        // 同一个登录会话内只允许运行一个主程序实例；
        // 不同用户会话各有自己的 Local\ 命名空间，互不影响。
        constexpr wchar_t kMutexName[] = L"Local\\CivraPro_App_SingleInstance";
        constexpr wchar_t kActivateEventName[] = L"Local\\CivraPro_App_Activate";

        HANDLE g_mutex = nullptr;
        HANDLE g_activateEvent = nullptr;   // 自动复位：每次重复启动唤醒一次监听线程
        HANDLE g_stopEvent = nullptr;       // 手动复位：通知监听线程退出
        std::thread g_listener;
        bool g_isPrimary = false;

        void CloseIfValid(HANDLE& h)
        {
            if (h)
            {
                CloseHandle(h);
                h = nullptr;
            }
        }
    }

    bool AcquireSingleInstance()
    {
        g_mutex = CreateMutexW(nullptr, FALSE, kMutexName);
        if (!g_mutex)
        {
            // 极少数资源不足导致创建失败：不因为单实例检查挡住程序启动
            g_isPrimary = true;
            return true;
        }

        if (GetLastError() != ERROR_ALREADY_EXISTS)
        {
            // 句柄故意保持到进程退出：退出时由系统自动释放，不会留下崩溃残留
            g_activateEvent = CreateEventW(nullptr, FALSE, FALSE, kActivateEventName);
            g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            g_isPrimary = true;
            return true;
        }

        // 已有实例：通知它显示主窗口（包括已收进托盘隐藏的情况）。
        // 首实例是「先建互斥体、紧接着建事件」，启动瞬间可能还没建好事件，短暂重试。
        for (int i = 0; i < 40; ++i)
        {
            HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, kActivateEventName);
            if (ev)
            {
                SetEvent(ev);
                CloseHandle(ev);
                break;
            }
            Sleep(25);
        }

        CloseIfValid(g_mutex);
        g_isPrimary = false;
        return false;
    }

    bool StartSingleInstanceListener(std::function<void()> onActivate)
    {
        if (!g_isPrimary || !g_activateEvent || g_listener.joinable())
            return false;
        if (!g_stopEvent)
            g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!g_stopEvent)
            return false;

        HANDLE activateEvent = g_activateEvent;
        HANDLE stopEvent = g_stopEvent;
        g_listener = std::thread([activateEvent, stopEvent, cb = std::move(onActivate)]()
        {
            HANDLE handles[2] = { stopEvent, activateEvent };
            for (;;)
            {
                const DWORD r = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                if (r == WAIT_OBJECT_0) break;                 // stopEvent
                if (r == WAIT_OBJECT_0 + 1)                    // activateEvent
                {
                    if (cb) cb();
                    continue;
                }
                break;
            }
        });
        return true;
    }

    void StopSingleInstanceListener()
    {
        if (g_stopEvent) SetEvent(g_stopEvent);
        if (g_listener.joinable())
        {
            if (g_listener.get_id() != std::this_thread::get_id())
                g_listener.join();
            else
                g_listener.detach();
        }
    }

    void ShutdownSingleInstance()
    {
        StopSingleInstanceListener();
        CloseIfValid(g_stopEvent);
        CloseIfValid(g_activateEvent);
        CloseIfValid(g_mutex);
        g_isPrimary = false;
    }
}
