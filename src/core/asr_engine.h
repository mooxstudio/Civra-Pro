#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

// 基于 llama.cpp（mtmd 多模态）的本地语音识别引擎，识别模型为 Qwen3-ASR（GGUF）。
// Qwen3-ASR 由「音频编码器（mmproj）+ Qwen3 文本解码器」两个文件组成，
// 计算走 ggml 的 GPU 后端：NVIDIA 显卡可以选 CUDA（CUDA Core）或 Vulkan，
// AMD / Intel 显卡只走 Vulkan，没有可用显卡时退回 CPU。
// 显存按当前设备的空闲显存逐层分配：解码器能放多少层就放多少层，
// 音频编码器、KV cache、计算图缓冲一起纳入预算，放不下的部分留在系统内存。

// GPU 加速后端。是否真的有 CUDA 设备取决于 ggml 后端注册情况：
// 本程序带 CUDA 后端（静态链接或 exe 目录下有 ggml-cuda.dll）且驱动正常时才可用。
enum class GpuBackend {
    Auto = 0,   // 自动：优先 CUDA，其次 Vulkan，最后 CPU
    Cuda,       // NVIDIA CUDA Core 加速
    Vulkan,     // Vulkan 通用加速（NVIDIA / AMD / Intel）
    None,       // 不使用显卡
};

// 后端显示名（L"CUDA" / L"Vulkan" / L"自动" / L"CPU"），也用于注册表持久化。
const wchar_t* GpuBackendLabel(GpuBackend backend);
// 由显示名反查后端（大小写不敏感，未知名字按 Auto 处理）。
GpuBackend GpuBackendFromLabel(const std::wstring& label);

struct GpuDeviceInfo {
    int index;             // ggml 的 GPU 设备编号（只统计 GPU/IGPU 类型）
    std::wstring name;     // 后端设备名，例如 "Vulkan0" / "CUDA0"
    std::wstring desc;     // 显卡型号，例如 "NVIDIA GeForce RTX 3050 Ti Laptop GPU"
    size_t freeBytes = 0;  // ggml 报告的空闲显存（字节，0 = 后端未提供）
    size_t totalBytes = 0; // 设备总显存（字节）
    GpuBackend backend = GpuBackend::None;  // 设备所属后端（CUDA / Vulkan）
    int backendIndex = 0;  // 该后端内的设备序号（CUDA0 → 0，Vulkan1 → 1）
};

// 枚举当前可用的 GPU 设备（顺序与 ggml 内部一致，index 可直接用于 gpuDevice）。
std::vector<GpuDeviceInfo> EngineListGpuDevices();

// 只枚举某个后端的设备：Auto = 全部，Cuda / Vulkan = 该后端，None = 空。
std::vector<GpuDeviceInfo> EngineListGpuDevicesByBackend(GpuBackend backend);

// 该后端在本机是否可用（CUDA 需要本程序带 CUDA 后端且驱动支持）。
bool EngineGpuBackendAvailable(GpuBackend backend);

// CUDA 不可用的原因，供界面显示一句可执行的提示。
// code 为空表示无需提示：CUDA 正常，或本机根本没有 NVIDIA 显卡。
struct GpuDiagnostic {
    std::wstring code;    // "cuda-driver-old" / "cuda-arch" / "cuda-no-device"
                          // / "cuda-no-cublas" / "cuda-init"
    int archMajor = 0;    // code == "cuda-arch" 时有效：显卡计算能力主版本
    int archMinor = 0;    // code == "cuda-arch" 时有效：显卡计算能力次版本
    int errorCode = 0;    // code == "cuda-init" 时有效：CUDA driver API 返回码
};

// 首次调用会触发 CUDA 后端的注册（与 EngineListGpuDevices 共用同一份一次性初始化）。
GpuDiagnostic EngineGpuDiagnostic();

// 在后端内按序号找设备，返回 GpuDeviceInfo::index；找不到返回 -1。
int EngineFindGpuDevice(GpuBackend backend, int backendIndex);

// 自动挑一块显卡：Auto 时优先 CUDA（NVIDIA CUDA Core），其次优先独显
// （NVIDIA / Radeon RX / Arc），避免默认落到核显。没有可用 GPU 时返回 -1。
int EnginePickDefaultGpu(GpuBackend backend = GpuBackend::Auto);

// 本次加载实际生效的显存分配摘要，例如「显存 2.9/3.0 GiB · GPU 24/28 层 · 批 512」。
// 加载失败时为空；可用于状态栏确认 GPU 加速是否真的生效。
std::wstring EngineVramPlanText();

struct EngineConfig {
    std::wstring modelPath;    // 识别模型（解码器）GGUF，例如 models\Qwen3-ASR-0.6B-Q8_0.gguf
    std::wstring mmprojPath;   // 音频编码器 GGUF；留空时自动在模型同目录查找 mmproj-*.gguf
    std::wstring ffmpegPath;   // ffmpeg 可执行文件路径（音频文件转码用）
    std::wstring vadModelPath; // Silero VAD 模型（可选）；缺失时退回启发式判定
    GpuBackend gpuBackend = GpuBackend::Auto;  // 指定后端；CUDA 不可用时自动退回 Vulkan
    int gpuDevice = -1;        // 后端内设备序号（GpuDeviceInfo::backendIndex），-1 = 自动挑
    bool useGpu = true;        // false 则退回 CPU
    int threads = 4;           // CPU 线程数（GPU 推理时主要影响采样与词表处理）
    int vramBudgetMB = 0;      // >0 限制本进程可用显存（MiB），0 = 按设备实测自动决定
    int gpuLayers = -1;        // >=0 限制解码器 GPU 层数上限，-1 = 自动
    // 语种默认由 Qwen3-ASR 自动判定（输出形如 "language Chinese<asr_text>..."），
    // 也可用 SetLanguage 强制指定，见下方 AsrLanguageTable。
};

// 识别灵敏度档位：0 = 严格（宁可漏一句，不要错一句），1 = 标准（默认），2 = 灵敏（小声也说）。
// 能量 VAD 与 Silero 复核共用同一组阈值，集中在这里定义避免两处调参不一致。
struct SensitivityParams {
    float vadEnterScale;    // 能量 VAD 进入阈值 = 底噪 × 该系数
    float vadHoldScale;     // 能量 VAD 维持阈值 = 底噪 × 该系数
    float sileroMaxProb;    // Silero 单帧人声概率峰值门槛
    float sileroRatio;      // Silero 人声帧占比门槛
    double vadOnFloor;      // 能量 VAD 进入阈值的绝对下限（安静房间里的灵敏度下限）
    double vadVoicedRatio;  // 段内语音帧占比下限
    double vadPeakOverNoise;// 段内峰值 / 底噪 的下限
};

// 三档均比上一版更严格一档（门槛整体抬高，更不易被环境噪声 / 键盘声 / 远处人声触发）：
// 现在的「标准」= 上一版的「低」，「高」= 上一版的「标准」，「低」在本版再往外扩一档
// （= 上一版「低」之上再严一级）。优先保证「不误触发」，正常音量近距离说话仍在三档内可用；
// 觉得要说得很大声才触发时切到「高」即可。
inline SensitivityParams GetSensitivityParams(int level) {
    switch (level) {
        case 0:  return { 3.8f, 2.4f, 0.62f, 0.30f, 0.017, 0.24, 2.2 };   // 低：比原「低」再严一档
        case 2:  return { 2.2f, 1.6f, 0.45f, 0.15f, 0.010, 0.14, 1.6 };   // 高（原标准）
        default: return { 3.0f, 2.0f, 0.55f, 0.25f, 0.014, 0.20, 2.0 };   // 标准（原低）
    }
}

// Qwen3-ASR 支持的语言（0.6B 与 1.7B 完全一致）：30 种语言 + 22 种汉语方言。
// 方言不单列，靠「中文」覆盖（模型会按普通话转写，口音方言由模型自身适配）。
// promptName 必须是官方英文全名（首字母大写），它会被写进 assistant 前缀
// 「language <promptName>」，模型据此跳过语种判定，直接按该语言转写。
struct AsrLanguageInfo {
    const char* code;         // ISO 代码，用于注册表持久化（"zh"、"en"…）
    const char* promptName;   // 写进 prompt 的官方英文名（"Chinese"、"English"…）
    const wchar_t* label;     // 界面显示名
};

// 语言表：前 10 项是常用语言（菜单里单独列出），其余收进「更多语言」。
inline const AsrLanguageInfo* AsrLanguageTable(int* count) {
    static const AsrLanguageInfo kTable[] = {
        { "zh",  "Chinese",     L"中文" },
        { "en",  "English",     L"英语" },
        { "yue", "Cantonese",   L"粤语" },
        { "ja",  "Japanese",    L"日语" },
        { "ko",  "Korean",      L"韩语" },
        { "fr",  "French",      L"法语" },
        { "de",  "German",      L"德语" },
        { "es",  "Spanish",     L"西班牙语" },
        { "ru",  "Russian",     L"俄语" },
        { "pt",  "Portuguese",  L"葡萄牙语" },
        { "it",  "Italian",     L"意大利语" },
        { "ar",  "Arabic",      L"阿拉伯语" },
        { "hi",  "Hindi",       L"印地语" },
        { "th",  "Thai",        L"泰语" },
        { "vi",  "Vietnamese",  L"越南语" },
        { "id",  "Indonesian",  L"印尼语" },
        { "ms",  "Malay",       L"马来语" },
        { "fil", "Filipino",    L"菲律宾语" },
        { "tr",  "Turkish",     L"土耳其语" },
        { "fa",  "Persian",     L"波斯语" },
        { "nl",  "Dutch",       L"荷兰语" },
        { "sv",  "Swedish",     L"瑞典语" },
        { "da",  "Danish",      L"丹麦语" },
        { "fi",  "Finnish",     L"芬兰语" },
        { "pl",  "Polish",      L"波兰语" },
        { "cs",  "Czech",       L"捷克语" },
        { "el",  "Greek",       L"希腊语" },
        { "hu",  "Hungarian",   L"匈牙利语" },
        { "mk",  "Macedonian",  L"马其顿语" },
        { "ro",  "Romanian",    L"罗马尼亚语" },
    };
    if (count) *count = (int)(sizeof(kTable) / sizeof(kTable[0]));
    return kTable;
}

// 常用语言条数（菜单分级用）
inline int AsrCommonLanguageCount() { return 10; }

class AsrEngine {
public:
    AsrEngine() = default;
    ~AsrEngine();

    AsrEngine(const AsrEngine&) = delete;
    AsrEngine& operator=(const AsrEngine&) = delete;

    // 加载模型。err 非空时写入失败原因。
    bool Load(const EngineConfig& cfg, std::wstring* err);
    void Unload();

    // 16kHz 单声道 float PCM → 文本。
    std::wstring Transcribe(const float* pcm, size_t n, std::wstring* err);

    // rejectJunk = true 时丢弃不可信结果（实时麦克风必须开启，否则噪声会变成幻听文本）。
    // onPartial 非空时，在解码每个 token 后回传当前已生成的正文片段（边识别边输出）。
    std::wstring Transcribe(const float* pcm, size_t n, std::wstring* err, bool rejectJunk,
                            const std::function<void(const std::wstring&)>& onPartial = {});

    // 任意音频文件 → 16kHz 单声道 float PCM（内部调用 ffmpeg 解码）。
    bool DecodeToPcm16k(const std::wstring& input, std::vector<float>* pcm, std::wstring* err);

    // 调整识别灵敏度（0/1/2），立即生效，无需重载模型。取值范围外的值按标准处理。
    void SetSensitivity(int level);

    // 指定识别语言：0 = 自动判定（默认），i >= 1 = AsrLanguageTable()[i - 1]。
    // 立即生效（下一次 Transcribe 使用新前缀），无需重载模型。
    void SetLanguage(int langIndex);

private:
    bool HasSpeech(const float* pcm, size_t n);

    struct Impl;
    Impl* impl_ = nullptr;
    EngineConfig cfg_;
    int sensitivity_ = 1;
    int language_ = 0;
};
