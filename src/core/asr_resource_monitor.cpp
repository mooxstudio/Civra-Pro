#include "asr_resource_monitor.h"

#include <windows.h>

#include <shellapi.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <vector>

#pragma comment(lib, "dxgi.lib")

namespace {

const uint64_t kPollIntervalMs = 1500;
const uint64_t kAdapterRefreshMs = 30000;
const uint64_t kMinDedicatedVramBytes = 512ull * 1024 * 1024;

struct AdapterEntry {
    IDXGIAdapter3* adapter = nullptr;
    uint64_t dedicatedBytes = 0;
};

}  // namespace

bool ResourceMonitorIsAppForeground() {
    const HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid != 0 && pid == GetCurrentProcessId();
}

struct ResourceMonitor::Impl {
    ModelParkPolicy policy;
    ResourceSample sample;
    uint64_t lastPollMs = 0;
    bool hasPolled = false;

    uint32_t parkStreak = 0;
    uint32_t resumeStreak = 0;
    std::wstring parkReason;
    uint64_t notBeforeMs = 0;
    uint64_t failBackoffUntilMs = 0;
    uint64_t parkedAtMs = 0;

    IDXGIFactory1* factory = nullptr;
    std::vector<AdapterEntry> adapters;
    uint64_t adaptersRefreshedMs = 0;
    bool factoryTried = false;

    void ReleaseAdapters() {
        for (auto& a : adapters) {
            if (a.adapter) a.adapter->Release();
        }
        adapters.clear();
    }

    void EnsureFactory() {
        if (factory || factoryTried) return;
        factoryTried = true;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                      reinterpret_cast<void**>(&factory)))) {
            factory = nullptr;
        }
    }

    void RefreshAdapters(uint64_t nowMs) {
        adaptersRefreshedMs = nowMs;
        EnsureFactory();
        if (!factory) return;
        ReleaseAdapters();
        for (UINT i = 0;; ++i) {
            IDXGIAdapter1* a1 = nullptr;
            if (FAILED(factory->EnumAdapters1(i, &a1))) break;
            DXGI_ADAPTER_DESC1 desc = {};
            if (FAILED(a1->GetDesc1(&desc))) {
                a1->Release();
                continue;
            }
            // 跳过软件适配器（WARP / Basic Render）
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
                a1->Release();
                continue;
            }
            IDXGIAdapter3* a3 = nullptr;
            if (SUCCEEDED(a1->QueryInterface(__uuidof(IDXGIAdapter3),
                                             reinterpret_cast<void**>(&a3))) && a3) {
                AdapterEntry e;
                e.adapter = a3;
                e.dedicatedBytes = (uint64_t)desc.DedicatedVideoMemory;
                adapters.push_back(e);
            }
            a1->Release();
        }
    }

    void QueryVram(uint64_t nowMs, ResourceSample& s) {
        s.vramValid = false;
        s.vramDedicatedBytes = 0;
        s.vramBudgetBytes = 0;
        s.vramUsageBytes = 0;
        s.vramBudgetRatio = 0.0;
        s.vramUsageRatio = 0.0;

        if (!factory) EnsureFactory();
        if (factory && (adapters.empty() || nowMs - adaptersRefreshedMs >= kAdapterRefreshMs)) {
            RefreshAdapters(nowMs);
        }

        uint64_t bestBudget = 0;
        const AdapterEntry* best = nullptr;
        DXGI_QUERY_VIDEO_MEMORY_INFO bestInfo = {};
        bool needRefresh = false;
        for (const auto& e : adapters) {
            if (!e.adapter) continue;
            DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
            if (FAILED(e.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
                                                       &info))) {
                needRefresh = true;
                continue;
            }
            if (info.Budget > bestBudget) {
                bestBudget = info.Budget;
                best = &e;
                bestInfo = info;
            }
        }
        if (needRefresh && nowMs - adaptersRefreshedMs > 2000) {
            RefreshAdapters(nowMs);
        }
        if (!best || best->dedicatedBytes < kMinDedicatedVramBytes || bestBudget == 0) return;

        s.vramValid = true;
        s.vramDedicatedBytes = best->dedicatedBytes;
        s.vramBudgetBytes = bestInfo.Budget;
        s.vramUsageBytes = bestInfo.CurrentUsage;
        s.vramBudgetRatio = (double)bestInfo.Budget / (double)best->dedicatedBytes;
        s.vramUsageRatio = (double)bestInfo.CurrentUsage / (double)bestInfo.Budget;
    }

    bool MemoryPressure() const {
        return sample.valid && sample.memLoadRatio >= policy.memParkRatio;
    }

    bool VramPressure() const {
        if (!sample.vramValid) return false;
        if (sample.vramBudgetRatio <= policy.vramBudgetParkRatio) return true;
        return sample.vramBudgetRatio < policy.vramBudgetCompressedRatio &&
               sample.vramUsageRatio >= policy.vramSelfUsageParkRatio;
    }

    bool Pressure() const {
        return sample.fullscreenActive || MemoryPressure() || VramPressure();
    }

    bool PressureRelieved() const {
        if (sample.fullscreenActive) return false;
        if (sample.valid) {
            if (sample.memLoadRatio > policy.memResumeRatio) return false;
            if (sample.memAvailBytes < policy.memResumeMinAvailBytes) return false;
        }
        if (sample.vramValid) {
            if (sample.vramBudgetRatio < policy.vramBudgetResumeRatio) return false;
            if (sample.vramUsageRatio > policy.vramSelfUsageResumeRatio &&
                sample.vramBudgetRatio < policy.vramBudgetCompressedRatio) {
                return false;
            }
        }
        return true;
    }

    std::wstring PressureReason() const {
        if (sample.fullscreenActive) return L"全屏高负载场景（游戏/全屏应用/演示）";
        if (MemoryPressure()) return L"系统内存紧张";
        if (VramPressure()) return L"显存资源紧张";
        return std::wstring();
    }
};

ResourceMonitor::ResourceMonitor(const ModelParkPolicy& policy) : impl_(new Impl()) {
    impl_->policy = policy;
    impl_->sample = ResourceSample{};
}

ResourceMonitor::~ResourceMonitor() {
    if (!impl_) return;
    impl_->ReleaseAdapters();
    if (impl_->factory) impl_->factory->Release();
    delete impl_;
    impl_ = nullptr;
}

const ResourceSample& ResourceMonitor::Latest() const {
    return impl_->sample;
}

const ModelParkPolicy& ResourceMonitor::Policy() const {
    return impl_->policy;
}

bool ResourceMonitor::Poll(uint64_t nowMs) {
    Impl& m = *impl_;
    if (m.hasPolled && nowMs >= m.lastPollMs &&
        nowMs - m.lastPollMs < kPollIntervalMs) {
        return false;
    }
    m.hasPolled = true;
    m.lastPollMs = nowMs;

    ResourceSample s = {};
    s.valid = false;

    // 1. 系统内存
    MEMORYSTATUSEX ms = {};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        s.valid = true;
        s.memTotalBytes = ms.ullTotalPhys;
        s.memAvailBytes = ms.ullAvailPhys;
        const uint64_t used = ms.ullTotalPhys > ms.ullAvailPhys
                                  ? ms.ullTotalPhys - ms.ullAvailPhys
                                  : 0;
        s.memLoadRatio = (double)used / (double)ms.ullTotalPhys;
    }

    // 2. 显存预算/占用（按当前最大 Local 预算的独显判断）
    m.QueryVram(nowMs, s);

    // 3. 全屏/高负载场景
    QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
        s.fullscreenActive = (quns == QUNS_BUSY || quns == QUNS_RUNNING_D3D_FULL_SCREEN ||
                              quns == QUNS_PRESENTATION_MODE);
    } else {
        s.fullscreenActive = false;
    }

    // 4. 用户空闲时长（LastInput 使用 32 位 tick，按无符号差值处理回绕）
    LASTINPUTINFO lii = {};
    lii.cbSize = sizeof(lii);
    if (GetLastInputInfo(&lii)) {
        const DWORD elapsed = GetTickCount() - lii.dwTime;
        s.idleSeconds = (uint64_t)elapsed / 1000;
    } else {
        s.idleSeconds = 0;
    }

    // 5. 前台/后台：本进程窗口在前台时禁止进入待机
    s.appForeground = ResourceMonitorIsAppForeground();

    m.sample = s;

    if (m.Pressure()) {
        if (m.parkStreak < 1000) ++m.parkStreak;
        m.resumeStreak = 0;
        if (m.parkStreak >= m.policy.parkConfirmSamples) {
            m.parkReason = m.PressureReason();
        }
    } else {
        m.parkStreak = 0;
        m.parkReason.clear();
        if (m.PressureRelieved()) {
            if (m.resumeStreak < 1000) ++m.resumeStreak;
        } else {
            m.resumeStreak = 0;
        }
    }
    return true;
}

bool ResourceMonitor::ShouldPark(std::wstring* reason) const {
    const Impl& m = *impl_;
    if (!m.policy.enabled) return false;
    // 前台工作期间不进入待机：保证前台识别响应速度
    if (m.sample.appForeground) return false;
    if (!m.sample.valid && !m.sample.fullscreenActive) return false;
    if (m.parkStreak < m.policy.parkConfirmSamples) return false;
    if (reason) *reason = m.parkReason;
    return true;
}

bool ResourceMonitor::ShouldResume(uint64_t nowMs, std::wstring* reason) const {
    const Impl& m = *impl_;
    if (!m.policy.enabled) return false;

    // 软件在前台：模型不应停留在待机态，回到前台立即恢复（不受空闲时长/卸载冷却限制，
    // 仅受加载失败退避与全屏场景限制），让前台首次识别无需等待重载。
    if (m.sample.appForeground) {
        // 前台归因优先：即使系统仍报告全屏/演示状态（游戏已切到后台等），
        // 只要本进程窗口在前台就应尽快恢复模型
        if (nowMs < m.failBackoffUntilMs) return false;
        if (reason) *reason = L"应用处于前台，立即恢复模型";
        return true;
    }

    // 软件在后台：仅在电脑空闲且资源压力解除、冷却结束后自动回载
    if (nowMs < m.notBeforeMs) return false;
    if (m.resumeStreak < m.policy.resumeConfirmSamples) return false;
    if (m.sample.idleSeconds < m.policy.resumeIdleSeconds) return false;
    if (reason) {
        *reason = L"电脑空闲且资源压力已解除";
    }
    return true;
}

void ResourceMonitor::OnParked(uint64_t nowMs) {
    Impl& m = *impl_;
    m.parkedAtMs = nowMs;
    m.notBeforeMs = nowMs + m.policy.parkCooldownMs;
    m.parkStreak = 0;
    m.resumeStreak = 0;
}

void ResourceMonitor::OnResumed() {
    Impl& m = *impl_;
    m.parkStreak = 0;
    m.resumeStreak = 0;
    m.notBeforeMs = 0;
    m.failBackoffUntilMs = 0;
    m.parkReason.clear();
}

void ResourceMonitor::OnResumeFailed(uint64_t nowMs) {
    Impl& m = *impl_;
    m.notBeforeMs = nowMs + m.policy.resumeFailBackoffMs;
    m.failBackoffUntilMs = m.notBeforeMs;
    m.resumeStreak = 0;
}
