#pragma once

#include <cstddef>
#include <vector>

// 能量 VAD 分段器。
//
// 输入 16kHz / 单声道 / float 帧流，输出「整段语音」（含 300ms 预卷）。
// 与采集完全解耦：麦克风实时识别把采集样本按帧推进来即可，离线回放也能直接喂 PCM，
// 因此断句行为可以脱离硬件单独验证与调参。
//
// 判据：
//   1. 双阈值滞回（进入 / 维持），避免噪声抖动反复切句；
//   2. 噪声基底在非语音区自适应（进入 / 维持倍数可配，默认 3.0x / 2.0x）；
//   3. 段内语音占比、最短时长、峰值高于底噪三道门槛过滤纯噪声；
//   4. 停顿 440ms、段长上限 12s、长时间无强信号（防底噪自锁）三种收尾条件。
class VadSegmenter {
public:
    struct Config {
        int preRollSamples = 4800;          // 语音前保留 300ms
        int silenceCutSamples = 7040;       // 停顿 440ms 切句（22 帧 x 320）
        int maxChunkSamples = 12 * 16000;   // 单段上限，防止长噪声把显存吃满
        int minSpeechSamples = 4000;        // 至少 250ms 语音才送识别
        int stuckSamples = 3 * 16000;       // 持续无强信号超过该时长即收尾

        double thOnFloor = 0.014;           // 进入语音的阈值下限
        double thOffFloor = 0.007;          // 维持语音的阈值下限
        double noiseFloor = 0.002;          // 噪声基底下限
        double noiseCeil = 0.06;            // 噪声基底上限
        double voicedRatio = 0.20;          // 段内语音帧占比下限
        double peakOverNoise = 2.0;         // 段内峰值 / 底噪 的下限

        // 灵敏度：进入 / 维持阈值相对底噪的倍数，由界面「识别灵敏度」设置覆盖
        double enterScale = 3.0;
        double holdScale = 2.0;
    };

    VadSegmenter();

    void Reset();
    void Reset(const Config& cfg);

    // 追加一帧（长度可任意，内部按帧边界累积）。
    // 产生一段可送识别的语音时返回 true，并把样本写入 out（out 会被清空后填充）。
    bool Push(const float* frame, size_t n, std::vector<float>* out);

    // 采集结束时取残余语音（尾部未等到停顿的最后一句话）。
    bool Flush(std::vector<float>* out);

    // 当前段已累积的样本数（0 表示不在语音中），仅用于调试/显示。
    size_t PendingSamples() const { return chunk_.size(); }

    // 最近一次产出的段里「真正判为语音」的样本数。
    // 段本身还包含预卷和尾部静音，用它衡量语速/短句才不会被预卷稀释。
    size_t LastVoicedSamples() const { return lastVoiced_; }

private:
    bool Segment(std::vector<float>* out);

    Config cfg_;

    std::vector<float> pre_;     // 预卷环形缓冲
    std::vector<float> chunk_;   // 当前语音段

    double noise_ = 0.01;
    double thOn_ = 0.014;
    double thOff_ = 0.007;

    size_t speechSamples_ = 0;
    size_t lastVoiced_ = 0;
    size_t silenceSamples_ = 0;
    size_t sinceAbove_ = 0;
    double peakRms_ = 0.0;
    bool inSpeech_ = false;
};
