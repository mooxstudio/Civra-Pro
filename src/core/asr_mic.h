#pragma once

#include <string>
#include <utility>
#include <vector>

// 麦克风采集（WASAPI 共享模式），替代原方案中的 pyaudio。
// 输出统一转换为 16kHz 单声道 float PCM，与识别模型的输入要求一致。

struct MicDevice {
    int index;           // 设备序号，与 MIC 命令中的编号一致
    std::wstring name;   // 友好名称
};

// 枚举全部音频输入设备（顺序稳定，与 MicCapture::Start 的索引一致）。
// 调用线程需已初始化 COM；若未初始化会在内部临时初始化。
std::vector<MicDevice> MicListDevices();

// 系统默认录音设备在枚举中的序号；获取失败返回 -1。
int MicDefaultDeviceIndex();

class MicCapture {
public:
    MicCapture() = default;
    ~MicCapture();

    MicCapture(const MicCapture&) = delete;
    MicCapture& operator=(const MicCapture&) = delete;

    // deviceIndex < 0 表示使用系统默认录音设备。
    bool Start(int deviceIndex, std::wstring* err);
    void Stop();
    bool Running() const { return client_ != nullptr; }

    // 取走已转换好的 16k 单声道样本，返回实际数量（可能为 0）。
    // 内部会先尝试从驱动拉取新数据，最多阻塞约 30ms。
    size_t Read(float* out, size_t maxSamples);

    // 丢弃已缓存的样本。长时间没读（例如文件识别期间）之后调用，
    // 免得下次识别先喂进一段几百毫秒前的陈旧音频。
    void Flush();

private:
    void Pump(int waitMs);
    void Reset();

    struct IMMDeviceEnumerator* enumerator_ = nullptr;
    struct IMMDevice* device_ = nullptr;
    struct IAudioClient* client_ = nullptr;
    struct IAudioCaptureClient* capture_ = nullptr;
    void* event_ = nullptr;
    unsigned char* mixFormat_ = nullptr;

    std::vector<float> pending_;
    double resamplePos_ = 0.0;
    int inRate_ = 0;
    int channels_ = 0;
    int bitsPerSample_ = 0;
    bool isFloat_ = false;
    bool comInited_ = false;
};
