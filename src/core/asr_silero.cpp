#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "asr_silero.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "ggml.h"
#include "ggml-cpu.h"

namespace {

// Silero VAD v5 导出脚本使用的张量名
const char* kTensorStftBasis = "_model.stft.forward_basis_buffer";
const char* kTensorEncWeight = "_model.encoder.%d.reparam_conv.weight";
const char* kTensorEncBias = "_model.encoder.%d.reparam_conv.bias";
const char* kTensorLstmIhW = "_model.decoder.rnn.weight_ih";
const char* kTensorLstmIhB = "_model.decoder.rnn.bias_ih";
const char* kTensorLstmHhW = "_model.decoder.rnn.weight_hh";
const char* kTensorLstmHhB = "_model.decoder.rnn.bias_hh";
const char* kTensorFinalW = "_model.decoder.decoder.2.weight";
const char* kTensorFinalB = "_model.decoder.decoder.2.bias";

const size_t kGraphArenaSize = 16u * 1024u * 1024u;

struct FileReader {
    FILE* f = nullptr;

    bool Read(void* dst, size_t n) {
        if (!f) return false;
        return std::fread(dst, 1, n, f) == n;
    }

    template <typename T>
    bool Read(T* v) {
        return Read(v, sizeof(T));
    }

    bool Eof() const { return !f || std::feof(f) != 0; }
};

struct TensorInfo {
    int n_dims = 0;
    int type = 0;
    int64_t ne[4] = { 1, 1, 1, 1 };
    std::string name;
    long offset = 0;
    size_t nbytes = 0;
};

ggml_tensor* NewTensor(ggml_context* ctx, int n_dims, int type, const int64_t* ne) {
    switch (n_dims) {
        case 0: return ggml_new_tensor_1d(ctx, (ggml_type)type, 1);
        case 1: return ggml_new_tensor_1d(ctx, (ggml_type)type, ne[0]);
        case 2: return ggml_new_tensor_2d(ctx, (ggml_type)type, ne[0], ne[1]);
        case 3: return ggml_new_tensor_3d(ctx, (ggml_type)type, ne[0], ne[1], ne[2]);
        case 4: return ggml_new_tensor_4d(ctx, (ggml_type)type, ne[0], ne[1], ne[2], ne[3]);
        default: return nullptr;
    }
}

}  // namespace

SileroVad::~SileroVad() {
    Free();
}

void SileroVad::FreeWeights() {
    if (ctx_) {
        ggml_free(ctx_);
        ctx_ = nullptr;
    }
    stft_basis_ = nullptr;
    for (int i = 0; i < 4; ++i) {
        enc_w_[i] = nullptr;
        enc_b_[i] = nullptr;
    }
    lstm_ih_w_ = lstm_ih_b_ = lstm_hh_w_ = lstm_hh_b_ = nullptr;
    final_w_ = final_b_ = nullptr;
    h_state_ = c_state_ = nullptr;
    probs_.clear();
}

void SileroVad::Free() {
    if (graph_ctx_) {
        ggml_free(graph_ctx_);
        graph_ctx_ = nullptr;
    }
    graph_ = nullptr;
    graph_frame_ = nullptr;
    graph_prob_ = nullptr;
    FreeWeights();
    graph_arena_.clear();
    n_window_ = 0;
}

bool SileroVad::Load(const std::wstring& path, int threads, std::wstring* err) {
    Free();
    threads_ = threads > 0 ? threads : 4;

    FileReader rd;
    rd.f = _wfopen(path.c_str(), L"rb");
    if (!rd.f) {
        if (err) *err = L"无法打开 Silero VAD 模型";
        return false;
    }

    struct Closer {
        FILE* f;
        ~Closer() { if (f) std::fclose(f); }
    } closer{ rd.f };

    uint32_t magic = 0;
    if (!rd.Read(&magic) || magic != GGML_FILE_MAGIC) {
        if (err) *err = L"Silero VAD 模型格式不正确";
        return false;
    }

    int32_t type_len = 0;
    if (!rd.Read(&type_len) || type_len < 0 || type_len > 4096) {
        if (err) *err = L"Silero VAD 模型头部损坏";
        return false;
    }
    std::vector<char> type_buf((size_t)type_len + 1, 0);
    if (!rd.Read(type_buf.data(), (size_t)type_len)) {
        if (err) *err = L"Silero VAD 模型头部损坏";
        return false;
    }

    int32_t ver[3] = {};
    if (!rd.Read(&ver[0]) || !rd.Read(&ver[1]) || !rd.Read(&ver[2])) {
        if (err) *err = L"Silero VAD 模型头部损坏";
        return false;
    }

    int32_t n_context = 0;   // 上下文帧数（64），本实现按固定窗口处理，读取后不参与计算
    if (!rd.Read(&n_window_) || !rd.Read(&n_context) || n_window_ <= 0) {
        if (err) *err = L"Silero VAD 模型头部损坏";
        return false;
    }

    int32_t n_enc = 0;
    int32_t enc_in[4] = {};
    int32_t enc_out[4] = {};
    int32_t enc_k[4] = {};
    int32_t lstm_in = 0, lstm_hidden = 0, final_in = 0, final_out = 0;

    if (!rd.Read(&n_enc) || n_enc != 4) {
        if (err) *err = L"不支持的 Silero VAD 结构（需要 4 层卷积）";
        return false;
    }
    for (int i = 0; i < n_enc; ++i) {
        if (!rd.Read(&enc_in[i]) || !rd.Read(&enc_out[i]) || !rd.Read(&enc_k[i])) {
            if (err) *err = L"Silero VAD 超参数损坏";
            return false;
        }
    }
    if (!rd.Read(&lstm_in) || !rd.Read(&lstm_hidden) || !rd.Read(&final_in) || !rd.Read(&final_out)) {
        if (err) *err = L"Silero VAD 超参数损坏";
        return false;
    }
    stft_stride_ = lstm_in > 0 ? lstm_in : 128;

    // 先扫一遍张量表，拿到总字节数后再一次性建上下文
    std::vector<TensorInfo> infos;
    size_t total_bytes = 0;
    while (true) {
        int32_t n_dims = 0, name_len = 0, ttype = 0;
        if (!rd.Read(&n_dims)) break;
        if (rd.Eof()) break;
        if (!rd.Read(&name_len) || !rd.Read(&ttype)) {
            if (err) *err = L"Silero VAD 权重表损坏";
            return false;
        }
        // 标量张量（如 final_conv.bias）在文件里以 n_dims = 0 存储
        if (n_dims < 0 || n_dims > 4 || name_len <= 0 || name_len > 1024) {
            if (err) *err = L"Silero VAD 权重表损坏";
            return false;
        }
        if (ttype < 0 || ttype >= GGML_TYPE_COUNT) {
            if (err) *err = L"Silero VAD 权重类型不支持";
            return false;
        }

        TensorInfo info;
        info.n_dims = n_dims;
        info.type = ttype;
        int64_t elems = 1;
        for (int i = 0; i < n_dims; ++i) {
            int32_t dim = 1;   // 文件里维度是 int32，这里按 4 字节读取
            if (!rd.Read(&dim)) {
                if (err) *err = L"Silero VAD 权重表损坏";
                return false;
            }
            info.ne[i] = dim;
            elems *= dim;
        }
        std::vector<char> nb((size_t)name_len + 1, 0);
        if (!rd.Read(nb.data(), (size_t)name_len)) {
            if (err) *err = L"Silero VAD 权重表损坏";
            return false;
        }
        info.name.assign(nb.data(), (size_t)name_len);
        info.nbytes = (info.ne[0] > 0)
                          ? ggml_row_size((ggml_type)ttype, info.ne[0]) * (size_t)(elems / info.ne[0])
                          : 0;
        info.offset = std::ftell(rd.f);
        infos.push_back(info);
        total_bytes += info.nbytes;

        if (std::fseek(rd.f, (long)info.nbytes, SEEK_CUR) != 0) break;
    }

    if (infos.empty()) {
        if (err) *err = L"Silero VAD 权重不完整";
        return false;
    }

    const size_t arena = total_bytes + infos.size() * ggml_tensor_overhead() +
                         (size_t)lstm_hidden * 2 * sizeof(float) + 4096;
    ggml_init_params ip = {};
    ip.mem_size = arena;
    ip.mem_buffer = nullptr;
    ip.no_alloc = false;
    ctx_ = ggml_init(ip);
    if (!ctx_) {
        if (err) *err = L"Silero VAD 内存不足";
        return false;
    }

    std::map<std::string, ggml_tensor*> tensors;
    for (const TensorInfo& info : infos) {
        ggml_tensor* t = NewTensor(ctx_, info.n_dims, info.type, info.ne);
        if (!t) continue;
        ggml_set_name(t, info.name.c_str());
        tensors[info.name] = t;

        if (std::fseek(rd.f, info.offset, SEEK_SET) != 0) {
            if (err) *err = L"Silero VAD 权重读取失败";
            return false;
        }
        const size_t want = ggml_nbytes(t);
        if (want != info.nbytes || !rd.Read(t->data, want)) {
            if (err) *err = L"Silero VAD 权重读取失败";
            return false;
        }
    }

    auto pick = [&](const std::string& name) -> ggml_tensor* {
        auto it = tensors.find(name);
        return it == tensors.end() ? nullptr : it->second;
    };

    stft_basis_ = pick(kTensorStftBasis);
    for (int i = 0; i < 4; ++i) {
        char w[128] = {};
        char b[128] = {};
        std::snprintf(w, sizeof(w), kTensorEncWeight, i);
        std::snprintf(b, sizeof(b), kTensorEncBias, i);
        enc_w_[i] = pick(w);
        enc_b_[i] = pick(b);
    }
    lstm_ih_w_ = pick(kTensorLstmIhW);
    lstm_ih_b_ = pick(kTensorLstmIhB);
    lstm_hh_w_ = pick(kTensorLstmHhW);
    lstm_hh_b_ = pick(kTensorLstmHhB);
    final_w_ = pick(kTensorFinalW);
    final_b_ = pick(kTensorFinalB);

    if (!stft_basis_ || !enc_w_[0] || !enc_w_[3] || !lstm_ih_w_ || !lstm_hh_w_ || !final_w_) {
        if (err) *err = L"Silero VAD 权重缺失";
        FreeWeights();
        return false;
    }

    h_state_ = ggml_new_tensor_1d(ctx_, GGML_TYPE_F32, lstm_hidden);
    c_state_ = ggml_new_tensor_1d(ctx_, GGML_TYPE_F32, lstm_hidden);
    ggml_set_name(h_state_, "h_state");
    ggml_set_name(c_state_, "c_state");
    ResetState();

    (void)final_in;
    (void)final_out;
    (void)enc_in;
    (void)enc_out;
    (void)enc_k;
    (void)ver;

    graph_arena_.assign(kGraphArenaSize, 0);
    return true;
}

void SileroVad::ResetState() {
    if (h_state_ && h_state_->data) std::memset(h_state_->data, 0, ggml_nbytes(h_state_));
    if (c_state_ && c_state_->data) std::memset(c_state_->data, 0, ggml_nbytes(c_state_));
}

// 与 whisper.cpp 的 whisper_vad_build_graph 等价的图（单帧输入，LSTM 状态常驻）
bool SileroVad::BuildGraph() {
    if (!ctx_ || graph_arena_.empty()) return false;

    ggml_init_params gp = {};
    gp.mem_size = graph_arena_.size();
    gp.mem_buffer = graph_arena_.data();
    gp.no_alloc = false;
    graph_ctx_ = ggml_init(gp);
    if (!graph_ctx_) return false;

    ggml_context* c = graph_ctx_;
    graph_ = ggml_new_graph(c);

    ggml_tensor* frame = ggml_new_tensor_2d(c, GGML_TYPE_F32, n_window_, 1);
    ggml_set_name(frame, "frame");
    ggml_set_input(frame);
    graph_frame_ = frame;

    // STFT：反射填充 → 分帧卷积 → 幅度谱
    ggml_tensor*     cur = ggml_pad_reflect_1d(c, frame, 64, 64);
    cur = ggml_conv_1d(c, stft_basis_, cur, stft_stride_, 0, 1);
    const int cutoff = (int)(stft_basis_->ne[2] / 2);
    ggml_tensor* re = ggml_view_2d(c, cur, 4, cutoff, cur->nb[1], 0);
    ggml_tensor* im = ggml_view_2d(c, cur, 4, cutoff, cur->nb[1], cutoff * cur->nb[1]);
    cur = ggml_sqrt(c, ggml_add(c, ggml_mul(c, re, re), ggml_mul(c, im, im)));

    // 4 层 Conv1D
    cur = ggml_conv_1d(c, enc_w_[0], cur, 1, 1, 1);
    cur = ggml_relu(c, ggml_add(c, cur, ggml_reshape_3d(c, enc_b_[0], 1, enc_b_[0]->ne[0], 1)));
    cur = ggml_conv_1d(c, enc_w_[1], cur, 2, 1, 1);
    cur = ggml_relu(c, ggml_add(c, cur, ggml_reshape_3d(c, enc_b_[1], 1, enc_b_[1]->ne[0], 1)));
    cur = ggml_conv_1d(c, enc_w_[2], cur, 2, 1, 1);
    cur = ggml_relu(c, ggml_add(c, cur, ggml_reshape_3d(c, enc_b_[2], 1, enc_b_[2]->ne[0], 1)));
    cur = ggml_conv_1d(c, enc_w_[3], cur, 1, 1, 1);
    cur = ggml_relu(c, ggml_add(c, cur, ggml_reshape_3d(c, enc_b_[3], 1, enc_b_[3]->ne[0], 1)));

    // 取最后一帧：[:, :, 0]
    cur = ggml_view_2d(c, cur, 1, 128, cur->nb[1], 0);

    // LSTM 单步
    const int hdim = (int)h_state_->ne[0];
    ggml_tensor* x_t = ggml_transpose(c, cur);
    ggml_tensor* gate = ggml_add(c, ggml_mul_mat(c, lstm_ih_w_, x_t), lstm_ih_b_);
    gate = ggml_add(c, gate, ggml_add(c, ggml_mul_mat(c, lstm_hh_w_, h_state_), lstm_hh_b_));

    const size_t hbytes = ggml_row_size(gate->type, hdim);
    ggml_tensor* i_t = ggml_sigmoid(c, ggml_view_1d(c, gate, hdim, 0 * hbytes));
    ggml_tensor* f_t = ggml_sigmoid(c, ggml_view_1d(c, gate, hdim, 1 * hbytes));
    ggml_tensor* g_t = ggml_tanh(c, ggml_view_1d(c, gate, hdim, 2 * hbytes));
    ggml_tensor* o_t = ggml_sigmoid(c, ggml_view_1d(c, gate, hdim, 3 * hbytes));

    ggml_tensor* c_out = ggml_add(c, ggml_mul(c, f_t, c_state_), ggml_mul(c, i_t, g_t));
    ggml_build_forward_expand(graph_, ggml_cpy(c, c_out, c_state_));

    ggml_tensor* h_out = ggml_mul(c, o_t, ggml_tanh(c, c_out));
    ggml_build_forward_expand(graph_, ggml_cpy(c, h_out, h_state_));

    cur = ggml_relu(c, h_out);
    cur = ggml_conv_1d(c, final_w_, cur, 1, 0, 1);
    cur = ggml_sigmoid(c, ggml_add(c, cur, final_b_));
    ggml_set_name(cur, "prob");
    ggml_set_output(cur);
    graph_prob_ = cur;

    ggml_build_forward_expand(graph_, cur);
    return true;
}

bool SileroVad::Detect(const float* pcm, size_t n) {
    probs_.clear();
    if (!ctx_ || !pcm || n == 0 || n_window_ <= 0) return false;

    if (!BuildGraph()) {
        ggml_free(graph_ctx_);
        graph_ctx_ = nullptr;
        return false;
    }

    const int n_chunks = (int)((n + (size_t)n_window_ - 1) / (size_t)n_window_);
    probs_.assign((size_t)n_chunks, 0.0f);

    ggml_cplan plan = ggml_graph_plan(graph_, threads_, nullptr);
    std::vector<unsigned char> work(plan.work_size > 0 ? plan.work_size : 1, 0);
    plan.work_data = work.data();

    std::vector<float> window((size_t)n_window_, 0.0f);
    bool ok = true;
    for (int i = 0; i < n_chunks; ++i) {
        const size_t start = (size_t)i * (size_t)n_window_;
        const size_t len = (start + (size_t)n_window_ <= n) ? (size_t)n_window_ : (n - start);
        std::memcpy(window.data(), pcm + start, len * sizeof(float));
        if (len < (size_t)n_window_) {
            std::memset(window.data() + len, 0, ((size_t)n_window_ - len) * sizeof(float));
        }

        std::memcpy(graph_frame_->data, window.data(), (size_t)n_window_ * sizeof(float));
        if (ggml_graph_compute(graph_, &plan) != GGML_STATUS_SUCCESS) {
            ok = false;
            break;
        }
        std::memcpy(&probs_[(size_t)i], graph_prob_->data, sizeof(float));
    }

    ggml_free(graph_ctx_);
    graph_ctx_ = nullptr;
    graph_ = nullptr;
    graph_frame_ = nullptr;
    graph_prob_ = nullptr;

    if (!ok) probs_.clear();
    return ok;
}
