#pragma once

#include <cstdint>
#include <string>

// 后台模型留存用的轻量资源监控。
//
// 监控三类信号（全部是只读查询，不注入、不依赖第三方组件）：
//   1. 系统内存：GlobalMemoryStatusEx 读取物理内存总量/可用量；
//   2. 显存压力：DXGI IDXGIAdapter3::QueryVideoMemoryInfo 读取本进程在当前独显上的
//      Local 段预算与占用，用「预算 / 独显总显存」判断是否被其它程序（游戏等）挤压；
//   3. 高负载/游戏场景：SHQueryUserNotificationState 识别独占全屏 3D、全屏应用、
//      演示模式等状态；同时用 GetLastInputInfo 计算用户空闲时长。
//
// 判定采用「连续多次采样确认 + 迟滞阈值」：避免瞬时波动导致模型反复卸载/重载。
struct ResourceSample {
    bool valid = false;
    uint64_t memTotalBytes = 0;
    uint64_t memAvailBytes = 0;
    double memLoadRatio = 0.0;          // (total - avail) / total

    bool vramValid = false;
    uint64_t vramDedicatedBytes = 0;    // 选定独显的专用显存总量
    uint64_t vramBudgetBytes = 0;       // 系统给本进程的 Local 预算
    uint64_t vramUsageBytes = 0;        // 本进程当前 Local 占用
    double vramBudgetRatio = 0.0;       // budget / dedicated
    double vramUsageRatio = 0.0;        // usage / budget

    bool fullscreenActive = false;      // 独占全屏 3D / 全屏应用 / 演示模式
    bool appForeground = false;         // 本进程窗口当前处于系统前台
    uint64_t idleSeconds = 0;           // 距最后一次键鼠输入的空闲秒数
};

// 当前前台顶层窗口是否属于本进程（主窗口/对话框处于前台）。
// 软件在前台时不进入待机，仅后台允许性能释放。
bool ResourceMonitorIsAppForeground();

struct ModelParkPolicy {
    bool enabled = true;

    // 内存紧张：占用率 >= 90% 触发；回载要求 <= 80% 且可用内存 >= 1 GiB
    double memParkRatio = 0.90;
    double memResumeRatio = 0.80;
    uint64_t memResumeMinAvailBytes = 1024ull * 1024 * 1024;

    // 显存紧张：本进程 Local 预算被压缩到独显总量的 55% 以下，
    // 或预算被压缩（< 80%）且本进程占用已顶到预算的 95%
    double vramBudgetParkRatio = 0.55;
    double vramBudgetCompressedRatio = 0.80;
    double vramSelfUsageParkRatio = 0.95;
    double vramBudgetResumeRatio = 0.70;
    double vramSelfUsageResumeRatio = 0.90;

    // 连续采样确认次数（采样周期 1.5s：触发约 3s，恢复约 4.5s）
    uint32_t parkConfirmSamples = 2;
    uint32_t resumeConfirmSamples = 3;

    // 卸载后冷却时间与失败回退重试间隔
    uint64_t parkCooldownMs = 10000;
    uint64_t resumeFailBackoffMs = 30000;

    // 电脑空闲多久才自动回载模型
    uint64_t resumeIdleSeconds = 30;
};

class ResourceMonitor {
public:
    explicit ResourceMonitor(const ModelParkPolicy& policy = ModelParkPolicy{});
    ~ResourceMonitor();

    ResourceMonitor(const ResourceMonitor&) = delete;
    ResourceMonitor& operator=(const ResourceMonitor&) = delete;

    // 采样一次并更新连续计数。内部限制最小采样间隔 1500ms。
    // 返回 true 表示本次确实刷新了样本。
    bool Poll(uint64_t nowMs);

    const ResourceSample& Latest() const;
    const ModelParkPolicy& Policy() const;

    // 当前压力状态（已做连续采样确认）。reason 返回中文原因，用于调试日志。
    bool ShouldPark(std::wstring* reason) const;
    // 压力已解除、已过冷却时间且用户空闲达到阈值，可以回载。reason 返回中文原因。
    bool ShouldResume(uint64_t nowMs, std::wstring* reason) const;

    void OnParked(uint64_t nowMs);
    void OnResumed();
    void OnResumeFailed(uint64_t nowMs);

private:
    struct Impl;
    Impl* impl_ = nullptr;
};
