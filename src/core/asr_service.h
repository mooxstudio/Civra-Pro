#pragma once

#include <string>

#include "asr_engine.h"   // GpuBackend / GpuDeviceInfo

// 进程内识别服务。
//
// 原方案由 GUI 启动 recognize.exe（PyInstaller 打包的 Python）并通过 stdin/stdout
// 交换「STATUS/READY/RESULT/PARTIAL/ERROR/END」行协议。这里用线程 + 回调在进程内
// 复刻同一套协议，因此 GUI 的状态机（HandleServeLine）可以原样保留。
//
// 命令格式与原来一致：
//   FILE\t<音频文件路径>
//   MIC\t<设备索引>\t<停止文件路径>
//   QUIT

typedef void (*AsrLineCallback)(const std::wstring& line);

struct AsrServiceConfig {
    std::wstring modelPath;      // Qwen3-ASR 模型（*.gguf，音频编码器 mmproj 自动查找）
    std::wstring ffmpegPath;     // 音频解码用
    std::wstring vadModelPath;   // Silero VAD 模型（可选），用于实时链路的人声复核
    GpuBackend gpuBackend = GpuBackend::Auto;  // CUDA / Vulkan；Auto = CUDA 优先，其次 Vulkan
    int gpuDevice = -1;          // 该后端内的设备序号；< 0 表示由服务端自动挑独显
    bool useGpu = true;          // false 则完全不用 GPU（不枚举设备，直接 CPU 推理）
    int threads = 4;
    int vramBudgetMB = 0;        // >0 限制可用显存（MiB），0 = 自动按设备实测
    int gpuLayers = -1;          // >=0 限制 GPU 层数上限，-1 = 自动
};

// 启动服务线程（立即返回，模型在后台加载并通过 STATUS/READY 汇报进度）。
bool AsrServiceStart(const AsrServiceConfig& cfg, AsrLineCallback cb, std::wstring* err);

// 投递一行命令，等价于原来写入子进程 stdin。
bool AsrServiceSend(const std::wstring& line);

// 停止并回收线程（会中断正在进行的麦克风采集）。
void AsrServiceStop();

bool AsrServiceRunning();

// 识别灵敏度：0 = 严格，1 = 标准（默认），2 = 灵敏。
// 立即生效（下一次麦克风识别即使用新阈值），不需要重新加载模型。
void AsrServiceSetSensitivity(int level);

// 识别语言：0 = 自动判定（默认），i >= 1 = AsrLanguageTable()[i - 1]。
// 立即生效（下一次识别即使用新语种），不需要重新加载模型。
void AsrServiceSetLanguage(int langIndex);
