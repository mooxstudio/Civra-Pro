#include "asr_service.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "asr_engine.h"
#include "asr_mic.h"
#include "asr_resource_monitor.h"
#include "asr_vad.h"

namespace {

const int kSampleRate = 16000;
const int kFrameSamples = 320;        // 20ms
const int kPreRollSamples = 8000;     // 语音前保留 500ms，避免吞字
const int kSilenceCutFrames = 22;     // 停顿 440ms 切句
const size_t kMaxChunkSamples = 12 * (size_t)kSampleRate;
// 最短语音：160ms。「好」「停」「对」这类单字指令只有 150~300ms，
// 原来卡 250ms 会把它们当噪声丢掉（用户感知就是漏识别）。
const size_t kMinSpeechSamples = 2560;
// 麦克风空闲多久后自动关闭（保活窗口）。连续按几次不必重复付 WASAPI 的打开开销，
// 又不会一直占着设备让 Windows 常亮「麦克风正在使用」。
const int kMicIdleCloseMs = 10000;

std::thread g_thread;
std::mutex g_mtx;
std::condition_variable g_cv;
std::deque<std::wstring> g_cmds;
std::atomic<bool> g_stop{false};
std::atomic<bool> g_running{false};
AsrLineCallback g_cb = nullptr;
AsrServiceConfig g_cfg;
AsrEngine g_engine;
// 引擎只能被一个线程用：文件识别在服务线程、麦克风切句在识别线程，串行化后
// 既能并行采集，又不会两个识别同时进同一个上下文。
std::mutex g_engineMtx;
std::atomic<int> g_sensitivity{1};   // 0=严格 1=标准 2=灵敏；由界面随时修改
std::atomic<int> g_language{0};      // 0=自动判定，i>=1 为 AsrLanguageTable()[i-1]

// 后台留存：服务启动时解析好的引擎配置（供自动回载/按需回载复用）与模型是否已加载。
// 所有对 g_engine 的加载/卸载/推理都必须持有 g_engineMtx。
EngineConfig g_engineCfg;
std::atomic<bool> g_modelLoaded{false};
uint64_t g_lastLoadFailMs = 0;       // 仅服务线程读写，用于挂起态自动回载失败后的退避

void Emit(const std::wstring& line) {
    AsrLineCallback cb = g_cb;
    if (cb) cb(line);
}

uint64_t SteadyNowMs() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 调用方必须持有 g_engineMtx。把模型从「已释放」状态重新加载并预热，
// 重新应用当前的灵敏度/语种设置，保证识别行为与卸载前完全一致。
bool LoadModelLocked(std::wstring* err) {
    if (g_modelLoaded.load()) return true;
    if (g_engineCfg.modelPath.empty()) {
        if (err) *err = L"还没有选择模型，请在「设置 → 更换模型」里选一个 Qwen3-ASR 模型。";
        return false;
    }
    Emit(L"MODELSTATE\tloading");
    std::wstring loadErr;
    if (!g_engine.Load(g_engineCfg, &loadErr)) {
        if (err) *err = loadErr;
        OutputDebugStringW((L"Civra model reload failed: " + loadErr + L"\n").c_str());
        return false;
    }
    g_engine.SetSensitivity(g_sensitivity.load());
    g_engine.SetLanguage(g_language.load());
    {
        // 与启动流程保持一致的预热：把管线/计算图首次构建成本提前付掉
        std::vector<float> warm((size_t)kSampleRate, 0.0f);
        std::wstring werr;
        g_engine.Transcribe(warm.data(), warm.size(), &werr);
        g_engine.Transcribe(warm.data(), warm.size(), &werr, true);
    }
    g_modelLoaded.store(true);
    Emit(L"MODELSTATE\tloaded");
    OutputDebugStringW(L"Civra model reloaded\n");
    return true;
}

// 调用方必须持有 g_engineMtx。释放模型并归还显存/内存。
void UnloadModelLocked() {
    if (!g_modelLoaded.load()) return;
    g_engine.Unload();
    g_modelLoaded.store(false);
    // 已释放的堆页可能仍留在进程工作集里，让系统立即回收，避免内存读数虚高
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    Emit(L"MODELSTATE\tparked");
    OutputDebugStringW(L"Civra model parked\n");
}

bool FileExistsW(const std::wstring& p) {
    if (p.empty()) return false;
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool EnvFlagOff(const wchar_t* name) {
    wchar_t v[16] = {};
    if (GetEnvironmentVariableW(name, v, 16) == 0) return false;
    return _wcsicmp(v, L"0") == 0 || _wcsicmp(v, L"off") == 0 ||
           _wcsicmp(v, L"false") == 0 || _wcsicmp(v, L"no") == 0;
}

std::vector<std::wstring> SplitTabs(const std::wstring& s) {
    std::vector<std::wstring> out;
    size_t pos = 0;
    while (true) {
        const size_t tab = s.find(L'\t', pos);
        if (tab == std::wstring::npos) {
            out.push_back(s.substr(pos));
            break;
        }
        out.push_back(s.substr(pos, tab - pos));
        pos = tab + 1;
    }
    return out;
}

// 语音识别在无声片段上容易产生固定幻听，这里做一次轻量过滤
bool LooksLikeHallucination(const std::wstring& text, double seconds) {
    static const wchar_t* kBad[] = {
        L"谢谢观看", L"谢谢大家", L"字幕", L"订阅", L"打赏", L"点赞",
        L"转发", L"感谢收看", L"下期再见", L"明镜与点点", L"未完待续",
        L"请不吝", L"amara", L"Amara",
    };
    if (text.empty()) return true;
    for (const wchar_t* b : kBad) {
        if (text.find(b) != std::wstring::npos) return true;
    }
    // 纯标点/纯空白、或只有单个字（"好""嗯""啊"这类多为噪声触发）视为无内容
    int contentChars = 0;
    int digitChars = 0;
    for (wchar_t c : text) {
        if (iswalnum(c) || (c >= 0x4E00 && c <= 0x9FFF)) {
            ++contentChars;
            if (c >= L'0' && c <= L'9') ++digitChars;
        }
    }
    // 单字：短促的「好」「停」「对」是有效指令，放行；长段只吐一个字基本是幻听。
    // 这里的安全网是 Silero 人声复核 + no_speech_prob / token 置信度，不靠字数兜底。
    if (contentChars < 2) return !(seconds > 0.0 && seconds <= 0.8);

    // 一长段音频只吐出一串数字（"7000""2024"），是模型对噪声的典型幻觉
    if (digitChars == contentChars && contentChars <= 6) return true;
    return false;
}

// ---------------------------------------------------------------------------
// 文件识别：按 30 秒分段，避免长音频一次性占满显存
// ---------------------------------------------------------------------------
void HandleFile(const std::wstring& path) {
    // 与麦克风切句串行：同一时刻只有一个识别在跑
    std::lock_guard<std::mutex> engineLock(g_engineMtx);
    // 模型可能因高负载/资源紧张被自动释放：识别请求到来时按需回载，行为对界面透明
    if (!g_modelLoaded.load()) {
        std::wstring lerr;
        if (!LoadModelLocked(&lerr)) {
            Emit(L"ERROR\t" + lerr);
            Emit(L"END");
            return;
        }
    }
    g_engine.SetLanguage(g_language.load());   // 界面上改过语种时以最新为准
    Emit(L"STATUS\t正在解码音频...");

    std::vector<float> pcm;
    std::wstring err;
    if (!g_engine.DecodeToPcm16k(path, &pcm, &err)) {
        Emit(L"ERROR\t" + err);
        Emit(L"END");
        return;
    }
    if (pcm.empty()) {
        Emit(L"ERROR\t音频为空或无法解码");
        Emit(L"END");
        return;
    }

    const size_t chunk = (size_t)30 * kSampleRate;
    std::wstring all;
    for (size_t off = 0; off < pcm.size(); off += chunk) {
        if (g_stop.load()) break;
        const size_t n = (std::min)(chunk, pcm.size() - off);
        const int pct = (int)((off + n) * 100 / pcm.size());
        Emit(L"PARTIAL\t" + std::to_wstring(pct) + L"%");

        std::wstring partialLast;
        auto onPartial = [&](const std::wstring& p) {
            if (p.empty() || p == partialLast) return;
            partialLast = p;
            Emit(L"IPARTIAL\t" + p);
        };
        std::wstring text = g_engine.Transcribe(pcm.data() + off, n, &err, false, onPartial);
        if (!text.empty()) all += text;
    }

    Emit(L"RESULT\t" + all);
    Emit(L"END");
}

// ---------------------------------------------------------------------------
// 麦克风识别：能量 VAD 切句，逐句输出（与原来 Vosk 的句级流式输出一致）
//
// 麦克风按需打开，不再常驻占用：
//   · MIC     = 按住说话，命令到达时才打开设备并开始识别；
//   · MICWARM = 界面预热（鼠标移到按钮上），只开设备不识别，把 WASAPI 的
//               150ms（进程内首次 400ms+）打开开销提前吃掉，避免吞掉按下的第一个字；
//   · 用完后保留 kMicIdleCloseMs 的保活窗口，连续使用不必重复打开；超时即关闭，
//     Windows 的「麦克风正在使用」随之消失，其它程序也能正常使用设备。
// ---------------------------------------------------------------------------
void MicSetupVad(VadSegmenter* vad, int level) {
    const SensitivityParams sp = GetSensitivityParams(level);
    VadSegmenter::Config vcfg;
    vcfg.preRollSamples = kPreRollSamples;
    vcfg.silenceCutSamples = kSilenceCutFrames * kFrameSamples;
    vcfg.maxChunkSamples = (int)kMaxChunkSamples;
    vcfg.minSpeechSamples = (int)kMinSpeechSamples;
    vcfg.enterScale = sp.vadEnterScale;
    vcfg.holdScale = sp.vadHoldScale;
    vcfg.thOnFloor = sp.vadOnFloor;
    vcfg.voicedRatio = sp.vadVoicedRatio;
    vcfg.peakOverNoise = sp.vadPeakOverNoise;
    vad->Reset(vcfg);
}

// 一段 VAD 产出的语音 -> 复核 -> 输出文本
// voicedSamples 是段内真正判为语音的样本数（不含预卷与尾部静音），
// 用它衡量「说得有多长」才不会把 0.4 秒的短词误判成 1 秒的长段。
void RecognizeSegment(std::vector<float>* seg, size_t voicedSamples) {
    if (seg->empty()) return;
    const double voicedSeconds = (double)voicedSamples / (double)kSampleRate;
    std::wstring err;
    std::wstring partialLast;
    auto onPartial = [&](const std::wstring& p) {
        if (p.empty() || p == partialLast) return;
        partialLast = p;
        Emit(L"IPARTIAL\t" + p);
    };
    // 实时链路的输入无法保证是真人说话（键盘、风扇、外放音乐都会触发 VAD），
    // 因此先用 Silero VAD + 置信度复核，只输出可信结果。
    if (!g_modelLoaded.load()) {
        std::wstring lerr;
        if (!LoadModelLocked(&lerr)) {
            Emit(L"ERROR\t" + lerr);
            seg->clear();
            return;
        }
    }
    std::wstring text = g_engine.Transcribe(seg->data(), seg->size(), &err, true, onPartial);
    seg->clear();
    auto clearPartial = [&]() {
        if (!partialLast.empty()) {
            partialLast.clear();
            Emit(L"IPARTIAL\t");
        }
    };
    if (text.empty()) { clearPartial(); return; }
    if (LooksLikeHallucination(text, voicedSeconds)) { clearPartial(); return; }

    // 正常中文语速不少于 1 字/秒；说得久却只吐出一两个字的，基本都是模型幻听
    int chars = 0;
    for (wchar_t c : text) {
        if (iswalnum(c) || (c >= 0x4E00 && c <= 0x9FFF)) ++chars;
    }
    if (voicedSeconds >= 1.5 && (double)chars / voicedSeconds < 1.0) { clearPartial(); return; }

    Emit(L"RESULT\t" + text);
}

// 打开（或复用）录音设备。返回 false 时 current 保持 -2。
bool OpenMic(MicCapture* mic, int device, int* current) {
    if (*current == device && mic->Running()) {
        // 复用已打开的保活设备时也补一条 open（耗时 0），让界面能确认麦克风已就绪
        Emit(L"MICSTATE\topen\t0");
        return true;
    }
    mic->Stop();
    *current = -2;
    const auto t0 = std::chrono::steady_clock::now();
    std::wstring err;
    if (!mic->Start(device, &err)) return false;
    *current = device;
    // 调试/验证用（界面忽略未知行）：带上打开耗时，便于判断预热是否来得及时
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
    Emit(L"MICSTATE\topen\t" + std::to_wstring(ms));
    return true;
}

void ServiceMain() {
    // ---- 1. 推理后端 ----
    // 设备枚举是首次调用才真正注册后端（Vulkan 实测约 200ms，CUDA 还要初始化驱动），
    // 提前做掉：既拿到状态栏要显示的显卡型号，也让后面的模型加载直接复用已注册的后端。
    int gpuDev = -1;                      // 全局设备编号（枚举结果里的 index）
    int gpuDevIndex = -1;                 // 后端内序号（写给 EngineConfig，由后端重新解析）
    GpuBackend gpuBackend = GpuBackend::Auto;
    bool gpuActive = false;
    std::wstring backend = L"CPU";
    std::wstring gpuModel;    // 实际用上的显卡型号，状态栏显示用（CPU 推理时为空）
    if (g_cfg.useGpu) {
        Emit(L"STATUS\t正在初始化推理后端...");
        // 用户指定了后端/显卡时先按「后端 + 后端内序号」解析；
        // 解析不到（换了机器、没装 CUDA、后端不可用）就退回自动挑选：
        // Auto 优先 CUDA，其次 Vulkan —— 也就是不支持 CUDA 的机器照旧走 Vulkan。
        gpuBackend = g_cfg.gpuBackend;
        gpuDev = EngineFindGpuDevice(gpuBackend, g_cfg.gpuDevice);
        if (gpuDev < 0) {
            gpuBackend = GpuBackend::Auto;
            gpuDev = EnginePickDefaultGpu(GpuBackend::Auto);
        }
        const std::vector<GpuDeviceInfo> devs = EngineListGpuDevices();
        // 没有可用 GPU 设备（例如机器上没装显卡驱动）时走 CPU 推理，状态栏如实显示
        gpuActive = !devs.empty() && gpuDev >= 0;
        if (gpuActive) {
            backend = L"GPU#" + std::to_wstring(gpuDev);
            for (const auto& d : devs) {
                if (d.index == gpuDev) {
                    // ggml 的 name 是 "CUDA0" / "Vulkan0" 这类后端设备名，description 才是显卡型号
                    backend = d.desc.empty() ? d.name : (d.desc + L" (" + d.name + L")");
                    gpuModel = d.desc.empty() ? d.name : d.desc;
                    gpuBackend = d.backend;
                    gpuDevIndex = d.backendIndex;
                    break;
                }
            }
        }
    }
    // 界面关掉 GPU 加速时不枚举设备（省下约 200ms），直接 CPU 推理
    // 状态栏要显示的加速方式：真正用上显卡时是「显卡 + 后端（Vulkan / CUDA）」，否则是 CPU
    const std::wstring backendName = gpuActive ? GpuBackendLabel(gpuBackend) : std::wstring();

    // ---- 2. 识别模型 ----
    Emit(L"STATUS\t正在加载识别模型...");
    EngineConfig cfg;
    cfg.modelPath = g_cfg.modelPath;
    cfg.ffmpegPath = g_cfg.ffmpegPath;
    cfg.vadModelPath = g_cfg.vadModelPath;
    cfg.gpuBackend = gpuBackend;
    cfg.gpuDevice = gpuActive ? gpuDevIndex : -1;
    cfg.useGpu = gpuActive;
    cfg.threads = g_cfg.threads;
    cfg.vramBudgetMB = g_cfg.vramBudgetMB;
    cfg.gpuLayers = g_cfg.gpuLayers;

    std::wstring err;
    if (!g_engine.Load(cfg, &err)) {
        Emit(L"ERROR\t" + err);
        g_running.store(false);
        return;
    }
    g_engineCfg = cfg;   // 记录解析后的完整配置，自动/按需回载时原样复用
    g_modelLoaded.store(true);
    g_engine.SetSensitivity(g_sensitivity.load());
    g_engine.SetLanguage(g_language.load());

    // ---- 3. 预热推理管线 ----
    // Vulkan 着色器/计算图首次构建开销极大：实测同一段 8s 语音，不预热首句 13.2s，
    // 预热后首句 0.44s（与后续完全一致）。所以预热必须放在 READY 之前。
    Emit(L"STATUS\t正在预热推理管线...");
    {
        std::vector<float> warm((size_t)kSampleRate, 0.0f);
        std::wstring werr;
        // 3a. 普通推理：编译 Vulkan 管线、分配计算图
        g_engine.Transcribe(warm.data(), warm.size(), &werr);
        // 3b. 带 VAD 复核的推理：Silero 首次调用同样要建图，顺带预热；
        //     这段是静音，VAD 判为无人声后不会真的进 GPU，开销可忽略。
        g_engine.Transcribe(warm.data(), warm.size(), &werr, true);
    }

    int vadLevel = g_sensitivity.load();
    VadSegmenter vad;
    MicSetupVad(&vad, vadLevel);

    bool micActive = false;
    std::wstring micStopFile;
    std::vector<float> frame((size_t)kFrameSamples, 0.0f);
    std::vector<float> seg;

    std::wstring ready = L"READY\t" + backend;
    const std::wstring plan = EngineVramPlanText();
    if (!plan.empty()) ready += L" · " + plan;
    // 末尾两个字段给状态栏：显卡型号 + 加速后端（CPU 推理时两者都为空）
    ready += L"\t" + gpuModel + L"\t" + backendName;
    Emit(ready);

    // ---- 5. 麦克风：就绪后不预开，等真正需要时再打开 ----
    // 常驻打开会让 Windows 一直显示「麦克风正在使用」，也让其它程序抢不到设备。
    // 现在只有两种时机碰设备：按住说话（MIC）和界面预热（MICWARM，鼠标移到按钮上）。
    MicCapture mic;
    int micDevice = -2;   // -2 = 未打开，-1 = 默认设备，>=0 = 指定索引
    auto lastMicTick = std::chrono::steady_clock::now();   // 最近一次「想用麦克风」的时刻

    auto closeMic = [&mic, &micDevice]() {
        if (mic.Running()) Emit(L"MICSTATE\tclosed");   // 调试/验证用，界面忽略未知行
        mic.Stop();
        micDevice = -2;
    };

    // ---- 识别线程：采集与识别解耦 ----
    // 一次转写要 0.4~4s。如果像以前那样在采集循环里同步做，这段时间设备里的音频
    // 只能塞进 200ms 的驱动缓冲，多出来的直接丢掉——连续说话就会漏字。
    // 现在切句仍在采集循环里（微秒级），识别交给单个工作线程按序做，
    // 采集一秒都不停，结果也按说话顺序输出。
    struct SegmentJob {
        std::vector<float> pcm;
        size_t voiced = 0;
    };
    std::deque<SegmentJob> jobs;
    std::mutex jobMtx;
    std::condition_variable jobCv;
    bool jobQuit = false;
    int jobPending = 0;   // 排队中 + 正在识别的段数

    std::thread worker([&]() {
        for (;;) {
            SegmentJob job;
            {
                std::unique_lock<std::mutex> lk(jobMtx);
                jobCv.wait(lk, [&] { return jobQuit || !jobs.empty(); });
                if (jobs.empty()) return;   // 收到退出且队列已空
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            {
                std::lock_guard<std::mutex> lk(g_engineMtx);
                RecognizeSegment(&job.pcm, job.voiced);
            }
            {
                std::lock_guard<std::mutex> lk(jobMtx);
                if (jobPending > 0) --jobPending;
            }
            jobCv.notify_all();
        }
    });

    // 入队一段语音。排队超过 16 段说明识别彻底跟不上（约 1 分钟语音），
    // 这时丢掉最新的，避免延迟越滚越大、用户以为卡死。
    auto enqueueSegment = [&](std::vector<float>* pcm, size_t voiced) {
        if (pcm->empty()) return;
        std::lock_guard<std::mutex> lk(jobMtx);
        if (jobPending >= 16) {
            pcm->clear();
            return;
        }
        SegmentJob job;
        job.pcm.swap(*pcm);
        job.voiced = voiced;
        jobs.push_back(std::move(job));
        ++jobPending;
        jobCv.notify_one();
    };

    // 等识别线程把队列处理完（松开按钮后要保证结果按序输出完再发 END）
    auto waitJobsDrained = [&](int timeoutMs) {
        std::unique_lock<std::mutex> lk(jobMtx);
        jobCv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                       [&] { return jobPending == 0; });
    };

    // ---- 后台模型留存：资源监控策略 ----
    // 默认开启；CIVRA_MODEL_PARK=0 可完全关闭自动释放/回载（退回旧版常驻行为）。
    // CIVRA_MODEL_IDLE_RELOAD_SEC 可调整空闲回载所需空闲秒数（默认 30，最小 5）。
    ModelParkPolicy parkPolicy;
    parkPolicy.enabled = !EnvFlagOff(L"CIVRA_MODEL_PARK");
    {
        wchar_t v[32] = {};
        if (GetEnvironmentVariableW(L"CIVRA_MODEL_IDLE_RELOAD_SEC", v, 32) > 0) {
            const int sec = _wtoi(v);
            if (sec >= 5) parkPolicy.resumeIdleSeconds = (uint64_t)sec;
        }
    }
    ResourceMonitor resourceMonitor(parkPolicy);
    uint64_t nextResourcePollMs = SteadyNowMs() + 500;

    while (!g_stop.load()) {
        // ---- 命令（非阻塞取一条）----
        std::wstring cmd;
        bool haveCmd = false;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            if (!g_cmds.empty()) {
                cmd = g_cmds.front();
                g_cmds.pop_front();
                haveCmd = true;
            }
        }

        if (haveCmd) {
            const std::vector<std::wstring> parts = SplitTabs(cmd);
            if (parts.empty()) continue;
            const std::wstring& head = parts[0];

            if (head == L"QUIT") break;

            if (head == L"FILE" && parts.size() >= 2) {
                HandleFile(parts[1]);
                // 文件识别期间没读设备，扔掉驱动侧积压的陈旧音频
                mic.Flush();
                continue;
            }
            if (head == L"MICDEV" && parts.size() >= 2) {
                // 只约定「下次用哪个设备」：换了设备就把旧设备关掉，不主动打开。
                // （界面切换麦克风时发来，真正打开要等按住按钮或悬停预热。）
                const int dev = _wtoi(parts[1].c_str());
                if (dev == -2 || (mic.Running() && dev != micDevice)) closeMic();
                continue;
            }
            if (head == L"MICWARM" && parts.size() >= 2) {
                // 预热：把 WASAPI 的打开开销（150ms，进程内首次 400ms+）提前到
                // 「鼠标移到按钮上」这几百毫秒里，按下那一刻设备已经在采集，
                // 开头第一个字不会被吞。不开识别，产出的段按待机逻辑丢弃。
                // 模型处于待机释放态时顺带在悬停阶段回载，抵消加载耗时。
                if (!g_modelLoaded.load()) {
                    const uint64_t nowMs = SteadyNowMs();
                    if (nowMs >= g_lastLoadFailMs + 5000) {
                        std::lock_guard<std::mutex> lk(g_engineMtx);
                        if (!g_modelLoaded.load()) {
                            std::wstring lerr;
                            if (LoadModelLocked(&lerr)) {
                                g_lastLoadFailMs = 0;
                            } else {
                                g_lastLoadFailMs = SteadyNowMs();
                            }
                        }
                    }
                }
                if (!micActive) {
                    int dev = -1;
                    if (!parts[1].empty() && parts[1] != L"-") dev = _wtoi(parts[1].c_str());
                    if (micDevice != dev || !mic.Running()) {
                        if (OpenMic(&mic, dev, &micDevice)) {
                            // 冷启动用干净状态：底噪回到下限、预卷清空，第一帧就能判语音
                            MicSetupVad(&vad, vadLevel);
                            lastMicTick = std::chrono::steady_clock::now();
                        }
                    } else {
                        lastMicTick = std::chrono::steady_clock::now();
                    }
                }
                continue;
            }
            if (head == L"MIC" && parts.size() >= 2) {
                // 待机释放态下按下按钮：先按需回载，失败则按原有 ERROR/END 协议收尾
                if (!g_modelLoaded.load()) {
                    std::wstring lerr;
                    bool ok = false;
                    {
                        std::lock_guard<std::mutex> lk(g_engineMtx);
                        ok = LoadModelLocked(&lerr);
                        if (ok) g_lastLoadFailMs = 0;
                    }
                    if (!ok) {
                        Emit(L"ERROR\t" + lerr);
                        Emit(L"END");
                        continue;
                    }
                }
                int dev = -1;
                // "-" 表示系统默认设备（界面在拿不到具体索引时会发它）
                if (!parts[1].empty() && parts[1] != L"-") dev = _wtoi(parts[1].c_str());
                if (micDevice != dev || !mic.Running()) {
                    if (!OpenMic(&mic, dev, &micDevice)) {
                        Emit(L"ERROR\t打不开麦克风，可能被其它程序占用了；关掉占用它的程序后再试。");
                        Emit(L"END");
                        continue;
                    }
                    MicSetupVad(&vad, vadLevel);
                }
                const int level = g_sensitivity.load();
                if (level != vadLevel) {
                    vadLevel = level;
                    MicSetupVad(&vad, level);
                }
                {
                    std::lock_guard<std::mutex> lk(g_engineMtx);
                    g_engine.SetSensitivity(level);
                    g_engine.SetLanguage(g_language.load());   // 语种随每次按下刷新
                }
                micStopFile = parts.size() >= 3 ? parts[2] : std::wstring();
                micActive = true;
                lastMicTick = std::chrono::steady_clock::now();
                continue;
            }
            continue;
        }

        // ---- 没有命令：读一帧音频（Read 内部最多等 30ms）----
        size_t got = 0;
        if (mic.Running()) got = mic.Read(frame.data(), (size_t)kFrameSamples);

        if (got == 0) {
            // 设备没开时不用 30ms 一醒：放慢到 120ms，命令到达靠条件变量立刻唤醒
            const int waitMs = mic.Running() ? 30 : 120;
            std::unique_lock<std::mutex> lk(g_mtx);
            g_cv.wait_for(lk, std::chrono::milliseconds(waitMs),
                          [] { return g_stop.load() || !g_cmds.empty(); });
        } else {
            if (got < (size_t)kFrameSamples) {
                std::fill(frame.begin() + (std::ptrdiff_t)got, frame.end(), 0.0f);
            }
            const bool cut = vad.Push(frame.data(), (size_t)kFrameSamples, &seg);
            if (micActive) {
                // 识别丢给工作线程，采集循环继续读设备：转写那 0.4~4s 里的
                // 后续语音照常进来，不会因为「正在识别上一句」而被驱动丢掉。
                if (cut) enqueueSegment(&seg, vad.LastVoicedSamples());
            } else {
                // 预热窗口内（鼠标悬停但还没按下）：只让 VAD 保持热态，不送 GPU。
                // 持续噪声会把段攒得很长，按下后第一段就会又长又脏，
                // 超过 3 秒直接清掉重来，保证「按下那一刻」总是轻装状态。
                seg.clear();
                if (vad.PendingSamples() > (size_t)(3 * kSampleRate)) MicSetupVad(&vad, vadLevel);
            }
        }

        // ---- 识别中：设备被拔掉/被独占，立刻报错收尾，别让界面一直等 ----
        if (micActive && !mic.Running()) {
            micActive = false;
            if (vad.Flush(&seg)) enqueueSegment(&seg, vad.LastVoicedSamples());
            Emit(L"ERROR\t麦克风已断开，请检查设备连接后重试。");
            waitJobsDrained(5000);
            Emit(L"END");
            continue;
        }

        // ---- 识别中：松开按钮即收尾 ----
        if (micActive && FileExistsW(micStopFile)) {
            // 设备侧（WASAPI 共享模式）还有最多一两百毫秒没读出来的音频，
            // 先读干净再切句，否则用户说的最后一个字会丢——这是「末尾吞字」的根因。
            for (int drain = 0; drain < 32; ++drain) {
                const size_t tail = mic.Read(frame.data(), (size_t)kFrameSamples);
                if (tail == 0) break;
                if (tail < (size_t)kFrameSamples) {
                    std::fill(frame.begin() + (std::ptrdiff_t)tail, frame.end(), 0.0f);
                }
                if (vad.Push(frame.data(), (size_t)kFrameSamples, &seg)) {
                    enqueueSegment(&seg, vad.LastVoicedSamples());
                }
            }
            if (vad.Flush(&seg)) enqueueSegment(&seg, vad.LastVoicedSamples());
            micActive = false;
            micStopFile.clear();   // 清掉本次停止标记，避免残留影响下一次按住
            // 说完先不关设备：保活窗口内再次按住就不用重新等 WASAPI
            lastMicTick = std::chrono::steady_clock::now();
            // 等识别线程把最后几段按序出完再报 END，界面才不会少最后一句
            waitJobsDrained(15000);
            Emit(L"END");
        }

        // ---- 空闲释放：保活窗口到了就关掉麦克风 ----
        if (!micActive && mic.Running() &&
            std::chrono::steady_clock::now() - lastMicTick >
                std::chrono::milliseconds(kMicIdleCloseMs)) {
            closeMic();
        }

        // ---- 后台模型留存：资源监控与按策略释放 / 回载 ----
        const uint64_t nowMs = SteadyNowMs();
        bool polled = false;
        if (nowMs >= nextResourcePollMs) {
            nextResourcePollMs = nowMs + 1500;
            polled = resourceMonitor.Poll(nowMs);
        }
        if (polled && parkPolicy.enabled) {
            bool cmdsPending = false;
            {
                std::lock_guard<std::mutex> lk(g_mtx);
                cmdsPending = !g_cmds.empty();
            }
            bool jobsBusy = false;
            {
                std::lock_guard<std::mutex> lk(jobMtx);
                jobsBusy = (jobPending > 0);
            }
            // 识别进行中/有排队命令时绝不释放，避免打断现有识别流程
            const bool busy = micActive || cmdsPending || jobsBusy;

            if (g_modelLoaded.load()) {
                std::wstring reason;
                // 前台期间禁止进入待机；实时再查一次前台归属，避免采样间隙切回前台被误释放
                if (!busy && !ResourceMonitorIsAppForeground() &&
                    resourceMonitor.ShouldPark(&reason)) {
                    std::lock_guard<std::mutex> lk(g_engineMtx);
                    if (g_modelLoaded.load()) {
                        UnloadModelLocked();
                        // 待机时顺手关掉保活中的麦克风，减少后台占用
                        if (!micActive) closeMic();
                        resourceMonitor.OnParked(nowMs);
                        OutputDebugStringW((L"Civra model park trigger: " + reason + L"\n").c_str());
                    }
                }
            } else {
                std::wstring reason;
                if (resourceMonitor.ShouldResume(nowMs, &reason)) {
                    std::lock_guard<std::mutex> lk(g_engineMtx);
                    if (!g_modelLoaded.load()) {
                        std::wstring lerr;
                        if (LoadModelLocked(&lerr)) {
                            resourceMonitor.OnResumed();
                            OutputDebugStringW(
                                (L"Civra model resume trigger: " + reason + L"\n").c_str());
                        } else {
                            resourceMonitor.OnResumeFailed(SteadyNowMs());
                        }
                    }
                }
            }
        }
    }

    closeMic();
    {
        std::lock_guard<std::mutex> lk(jobMtx);
        jobQuit = true;
    }
    jobCv.notify_all();
    if (worker.joinable()) worker.join();   // 让在跑的识别收尾，避免析构时引擎还在用
    g_modelLoaded.store(false);
    g_engine.Unload();
    g_running.store(false);
}

}  // namespace

bool AsrServiceStart(const AsrServiceConfig& cfg, AsrLineCallback cb, std::wstring* err) {
    if (g_running.load()) {
        if (err) *err = L"服务已在运行";
        return false;
    }
    if (cfg.modelPath.empty()) {
        if (err) *err = L"还没有选择模型，请在「设置 → 更换模型」里选一个 Qwen3-ASR 模型。";
        return false;
    }
    if (!FileExistsW(cfg.modelPath)) {
        if (err) *err = L"找不到模型文件，它可能被移动或删除了，请在「设置 → 更换模型」里重新选择。";
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_cmds.clear();
    }
    g_cfg = cfg;
    g_cb = cb;
    g_stop.store(false);
    g_running.store(true);

    g_thread = std::thread(ServiceMain);
    return true;
}

bool AsrServiceSend(const std::wstring& line) {
    if (!g_running.load()) return false;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_cmds.push_back(line);
    }
    g_cv.notify_all();
    return true;
}

void AsrServiceStop() {
    if (!g_running.load() && !g_thread.joinable()) return;

    g_stop.store(true);
    g_cv.notify_all();
    if (g_thread.joinable()) {
        g_thread.join();
    }
    g_running.store(false);
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_cmds.clear();
    }
}

bool AsrServiceRunning() {
    return g_running.load();
}

void AsrServiceSetSensitivity(int level) {
    if (level < 0) level = 0;
    if (level > 2) level = 2;
    g_sensitivity.store(level);
}

void AsrServiceSetLanguage(int langIndex) {
    int n = 0;
    AsrLanguageTable(&n);
    if (langIndex < 0) langIndex = 0;
    if (langIndex > n) langIndex = 0;
    g_language.store(langIndex);
}
