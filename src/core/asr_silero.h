#pragma once

#include <cstddef>
#include <string>
#include <vector>

// Silero VAD v5（ggml 格式权重）的最小实现。
//
// 原方案直接复用 whisper.cpp 的 whisper_vad_* 接口，但 whisper.cpp 与 llama.cpp
// 各自静态链接了一份 ggml，符号重复且 ABI 不一致，无法同时存在。
// 这里只保留 VAD 需要的计算图（STFT → 4 层 Conv1D → LSTM → Conv1D + sigmoid），
// 用 llama.cpp 自带的 ggml（纯 CPU）重算一遍，行为与上游实现一致。
class SileroVad {
public:
    SileroVad() = default;
    ~SileroVad();

    SileroVad(const SileroVad&) = delete;
    SileroVad& operator=(const SileroVad&) = delete;

    // 加载 *.bin（旧版 ggml 格式）Silero VAD 权重。失败时 err 写入原因。
    bool Load(const std::wstring& path, int threads, std::wstring* err);
    void Free();

    // 清空 LSTM 隐状态：每段独立音频在检测前调用一次。
    void ResetState();

    // 逐 512 采样（32ms）窗口计算人声概率，结果可用 Probs()/Count() 取回。
    bool Detect(const float* pcm, size_t n);

    int Count() const { return (int)probs_.size(); }
    const float* Probs() const { return probs_.empty() ? nullptr : probs_.data(); }

private:
    bool BuildGraph();
    void FreeWeights();

    // 权重（ggml 上下文 + 张量常驻）
    struct ggml_context* ctx_ = nullptr;
    struct ggml_context* graph_ctx_ = nullptr;   // 计算图上下文（每次 Detect 重建）
    struct ggml_cgraph* graph_ = nullptr;
    struct ggml_tensor* graph_frame_ = nullptr;
    struct ggml_tensor* graph_prob_ = nullptr;
    struct ggml_tensor* stft_basis_ = nullptr;
    struct ggml_tensor* enc_w_[4] = { nullptr, nullptr, nullptr, nullptr };
    struct ggml_tensor* enc_b_[4] = { nullptr, nullptr, nullptr, nullptr };
    struct ggml_tensor* lstm_ih_w_ = nullptr;
    struct ggml_tensor* lstm_ih_b_ = nullptr;
    struct ggml_tensor* lstm_hh_w_ = nullptr;
    struct ggml_tensor* lstm_hh_b_ = nullptr;
    struct ggml_tensor* final_w_ = nullptr;
    struct ggml_tensor* final_b_ = nullptr;
    struct ggml_tensor* h_state_ = nullptr;
    struct ggml_tensor* c_state_ = nullptr;

    int n_window_ = 0;    // 每帧采样数（512）
    int stft_stride_ = 128;   // STFT 分帧步长，与模型文件的 lstm_input_size 一致
    int threads_ = 4;

    std::vector<unsigned char> graph_arena_;   // 每次 Detect 复用的计算图内存
    std::vector<float> probs_;
};
