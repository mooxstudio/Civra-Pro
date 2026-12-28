#include "asr_vad.h"

#include <algorithm>
#include <cmath>

namespace {
double FrameRms(const float* s, size_t n) {
    if (n == 0) return 0.0;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) sum += (double)s[i] * (double)s[i];
    return std::sqrt(sum / (double)n);
}
}

VadSegmenter::VadSegmenter() { Reset(); }

void VadSegmenter::Reset() { Reset(cfg_); }

void VadSegmenter::Reset(const Config& cfg) {
    cfg_ = cfg;
    pre_.clear();
    chunk_.clear();
    pre_.reserve((size_t)cfg_.preRollSamples + 1);
    chunk_.reserve((size_t)cfg_.maxChunkSamples + (size_t)cfg_.preRollSamples);

    // 底噪从「进入阈值下限对应的底噪」起步，而不是固定 0.01。
    // 固定 0.01 时初始进入阈值 = 0.01 × enterScale（约 0.03），安静房间里要一秒多
    // 才能自适应到真实底噪（0.002 量级），这段时间小声说话会被判成静音而丢掉，
    // 表现就是「按下按钮立刻说话，第一个词没识别出来」。
    const double enter = (cfg_.enterScale > 0.01) ? cfg_.enterScale : 3.0;
    noise_ = cfg_.thOnFloor / enter;
    if (noise_ < cfg_.noiseFloor) noise_ = cfg_.noiseFloor;
    if (noise_ > cfg_.noiseCeil) noise_ = cfg_.noiseCeil;
    thOn_ = (std::max)(cfg_.thOnFloor, noise_ * cfg_.enterScale);
    thOff_ = (std::max)(cfg_.thOffFloor, noise_ * cfg_.holdScale);
    speechSamples_ = 0;
    lastVoiced_ = 0;
    silenceSamples_ = 0;
    sinceAbove_ = 0;
    peakRms_ = 0.0;
    inSpeech_ = false;
}

bool VadSegmenter::Push(const float* frame, size_t n, std::vector<float>* out) {
    if (frame == nullptr || n == 0) return false;

    const double rms = FrameRms(frame, n);
    const bool speech = rms > (inSpeech_ ? thOff_ : thOn_);

    if (!inSpeech_) {
        // 噪声基底只在非语音区更新，并夹住范围防止被突发噪声带偏。
        // 快降慢升：环境变安静时阈值要立刻跟着降（约 60ms 收敛），
        // 变吵时慢慢跟随，避免把持续人声当成新底噪而抬不住门槛。
        if (!speech) {
            if (rms < noise_) noise_ = noise_ * 0.55 + rms * 0.45;
            else noise_ = noise_ * 0.98 + rms * 0.02;
            if (noise_ < cfg_.noiseFloor) noise_ = cfg_.noiseFloor;
            if (noise_ > cfg_.noiseCeil) noise_ = cfg_.noiseCeil;
        }
        thOn_ = (std::max)(cfg_.thOnFloor, noise_ * cfg_.enterScale);
        thOff_ = (std::max)(cfg_.thOffFloor, noise_ * cfg_.holdScale);

        // 预卷：把进入语音前 300ms 也带上，避免吞掉首字
        pre_.insert(pre_.end(), frame, frame + n);
        if (pre_.size() > (size_t)cfg_.preRollSamples) {
            pre_.erase(pre_.begin(), pre_.begin() + (std::ptrdiff_t)(pre_.size() - (size_t)cfg_.preRollSamples));
        }
        if (speech) {
            inSpeech_ = true;
            chunk_.assign(pre_.begin(), pre_.end());
            pre_.clear();
            speechSamples_ = n;
            silenceSamples_ = 0;
            sinceAbove_ = 0;
            peakRms_ = rms;
        }
        return false;
    }

    chunk_.insert(chunk_.end(), frame, frame + n);
    if (rms > peakRms_) peakRms_ = rms;
    if (rms > thOn_) sinceAbove_ = 0; else sinceAbove_ += n;
    if (speech) {
        speechSamples_ += n;
        silenceSamples_ = 0;
    } else {
        silenceSamples_ += n;
    }

    // 停顿切句 / 超长强制切句 / 长时间再无强信号（底噪自锁）
    if (silenceSamples_ >= (size_t)cfg_.silenceCutSamples ||
        chunk_.size() >= (size_t)cfg_.maxChunkSamples ||
        sinceAbove_ >= (size_t)cfg_.stuckSamples) {
        return Segment(out);
    }
    return false;
}

bool VadSegmenter::Flush(std::vector<float>* out) {
    if (!inSpeech_ || chunk_.empty()) {
        chunk_.clear();
        inSpeech_ = false;
        return false;
    }
    return Segment(out);
}

bool VadSegmenter::Segment(std::vector<float>* out) {
    const size_t chunkSamples = chunk_.size();
    const size_t voiced = speechSamples_;
    const double peak = peakRms_;

    std::vector<float> seg;
    seg.swap(chunk_);

    speechSamples_ = 0;
    silenceSamples_ = 0;
    sinceAbove_ = 0;
    peakRms_ = 0.0;
    inSpeech_ = false;

    // 太短、语音占比过低、或全程没有明显高于底噪的峰值：都当作噪声丢弃
    if (voiced < (size_t)cfg_.minSpeechSamples) return false;
    if (chunkSamples == 0) return false;
    if ((double)voiced / (double)chunkSamples < cfg_.voicedRatio) return false;
    if (peak < noise_ * cfg_.peakOverNoise) return false;

    if (out != nullptr) {
        out->assign(seg.begin(), seg.end());
        lastVoiced_ = voiced;
        return true;
    }
    return false;
}
