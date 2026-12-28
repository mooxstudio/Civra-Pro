#include "asr_engine.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <iomanip>
#include <mutex>
#include <sstream>

#include "asr_silero.h"
#include "ggml-backend.h"
#ifdef CIVRA_WITH_CUDA
// 只有 build.bat 找到 ggml-cuda.lib 时才编进来（无 CUDA 的机器照旧只走 Vulkan）
#include "ggml-cuda.h"
#endif
#include "gguf.h"
#include "llama.h"
#include "mtmd-helper.h"
#include "mtmd.h"

namespace {

std::wstring LowerW(const std::wstring& s) {
    std::wstring r(s);
    for (auto& ch : r) ch = (wchar_t)towlower(ch);
    return r;
}

// 诊断日志：%TEMP%\civra_engine.log。GUI 版没有控制台，stderr 抓不到，
// 排查「CUDA 为什么没启用」只能靠落盘。仅当环境变量 CIVRA_ENGINE_LOG=1 时写。
void EngineLog(const wchar_t* fmt, ...) {
    static const bool enabled = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"CIVRA_ENGINE_LOG", v, 8) > 0 && _wtoi(v) != 0;
    }();
    if (!enabled) return;

    wchar_t text[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(text, _TRUNCATE, fmt, ap);
    va_end(ap);

    wchar_t path[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, path) == 0) return;
    wcscat_s(path, L"civra_engine.log");
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"a, ccs=UTF-8") != 0 || !f) return;
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    fwprintf(f, L"[%02d:%02d:%02d.%03d] %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, text);
    fclose(f);
}

// 低置信度 / 非语音的判定门槛。先用宽松值上线，实测后再微调（可用环境变量覆盖）。
float ThresholdFromEnv(const wchar_t* name, float fallback) {
    wchar_t buf[32] = {};
    if (GetEnvironmentVariableW(name, buf, 32) == 0) return fallback;
    return (float)_wtof(buf);
}

int IntFromEnv(const wchar_t* name, int fallback) {
    wchar_t buf[32] = {};
    if (GetEnvironmentVariableW(name, buf, 32) == 0) return fallback;
    return _wtoi(buf);
}

float TokenProbRejectThreshold() {
    static const float v = ThresholdFromEnv(L"CIVRA_TOKEN_PROB_THOLD", 0.35f);
    return v;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0, NULL, NULL);
    if (n <= 0) return std::string();
    std::string u((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &u[0], n, NULL, NULL);
    return u;
}

// llama.cpp 默认把日志打到 stderr；GUI 程序没有控制台，这里统一转到调试器，
// 需要排查时用 DebugView 等工具查看（设置 CIVRA_LLAMA_LOG=1 可看到完整日志）。
void LlamaLogBridge(enum ggml_log_level level, const char* text, void* /*user*/) {
    (void)level;
    (void)text;
    OutputDebugStringA(text);
}

void InstallLogSink() {
    static bool installed = false;
    if (installed) return;
    installed = true;
    wchar_t buf[8] = {};
    DWORD n = GetEnvironmentVariableW(L"CIVRA_LLAMA_LOG", buf, 8);
    if (n == 0) {
        llama_log_set(LlamaLogBridge, nullptr);
        ggml_log_set(LlamaLogBridge, nullptr);   // ggml / mtmd 的日志单独走一套回调
    }
}

std::wstring QuoteArg(const std::wstring& s) {
    std::wstring out = L"\"";
    for (wchar_t c : s) {
        if (c == L'"') out += L'\\';
        out += c;
    }
    out += L"\"";
    return out;
}

bool ReadAllBytes(const std::wstring& path, std::string* out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0) {
        CloseHandle(h);
        return false;
    }
    out->resize((size_t)sz.QuadPart);
    size_t got = 0;
    while (got < out->size()) {
        DWORD rd = 0;
        DWORD want = (DWORD)((out->size() - got) > 0x100000 ? 0x100000 : (out->size() - got));
        if (!ReadFile(h, &(*out)[got], want, &rd, NULL) || rd == 0) break;
        got += rd;
    }
    CloseHandle(h);
    out->resize(got);
    return got > 0;
}

// ============================================================ CUDA 兼容性探测
// 目标机可能只装了显卡驱动、没有 CUDA Toolkit，所以这里不依赖 cudart 的
// cudaGetDeviceCount：它分不清「没驱动」和「驱动太旧」，也拿不到计算能力。
// 直接调 nvcuda.dll 的驱动 API，结论准确，且不引入新的加载期依赖。

constexpr int kCuSuccess = 0;
constexpr int kCuErrInsufficientDriver = 35;   // 驱动版本低于 CUDA 运行时要求
constexpr int kCuErrNoDevice = 100;
constexpr int kCuErrSystemDriverMismatch = 803;
constexpr int kCuAttrComputeCapMajor = 75;
constexpr int kCuAttrComputeCapMinor = 76;

// 与 llama\lib\ggml-cuda.lib 编译时的 CMAKE_CUDA_ARCHITECTURES 保持一致：
//   sm_75 / sm_80 / sm_86 / sm_87 / sm_89 / sm_90 / sm_100 / sm_103 / sm_107 / sm_110 / sm_120a / sm_121a
// 覆盖 NVIDIA CUDA GPU Compute Capability 页列出的全部架构（Turing / Ampere / Ada / Hopper /
// Blackwell，含 RTX 20/30/40/50 系、RTX PRO、A100/H100/H200/B200 等），且每个架构都带 PTX。
// CUDA 13 已不再支持 Turing 之前的架构（Maxwell / Pascal / Volta，算力 < 7.5），这类卡回到
// Vulkan / CPU。架构对不上时 ggml 会在第一次计算时报 "no kernel image is available"，
// 用户看到的就是「选了 CUDA 立刻失败」，所以注册后端之前必须先过滤。
bool IsSupportedComputeCapability(int major, int minor) {
    if (major == 7) return minor >= 5;   // Turing（7.5）：RTX 20 / GTX 16 / T4；Volta 7.0 已不在 CUDA 13 支持范围
    if (major == 8) return minor == 0 || minor == 6 || minor == 7 || minor == 9; // A100 / RTX 30 / Orin / RTX 40
    if (major == 9) return minor == 0;                                             // Hopper：H100 / H200 / GH200
    if (major == 10) return minor == 0 || minor == 3 || minor == 7;                // Blackwell：B200 / B300 / GB300 / NVL72
    if (major == 11) return minor == 0;                                            // Blackwell：Jetson Thor
    if (major == 12) return minor == 0 || minor == 1;                              // Blackwell：RTX 50 / RTX PRO / GB10
    // 更高版本（未来新架构）由内置 PTX 经驱动 JIT 兼容
    return major > 12;
}

struct CudaProbeResult {
    bool driverLoaded = false;   // nvcuda.dll 能加载（= 装了 NVIDIA 驱动）
    int initResult = -1;         // cuInit 返回码
    int driverApiVersion = 0;    // cuDriverGetVersion：驱动支持的最高 CUDA 版本，如 13000
    int deviceCount = 0;
    int compatibleCount = 0;
    int devMajor[16] = {};
    int devMinor[16] = {};
};

// 运行库是 CUDA 13（cublas64_13.dll），要求驱动支持 CUDA 13（R580+，cuDriverGetVersion
// 返回 13000 及以上）。老驱动上 cuInit 往往照样成功，直到延迟加载 cublas 才失败，
// 所以必须单独比一次版本，把「装了但驱动太旧」的机器提前挡掉。
constexpr int kCudaRequiredDriverVersion = 13000;

const CudaProbeResult& CudaProbe() {
    static const CudaProbeResult result = [] {
        CudaProbeResult p;
        HMODULE h = LoadLibraryW(L"nvcuda.dll");
        EngineLog(L"probe: LoadLibrary(nvcuda) -> %p (err=%lu)", (void*)h, GetLastError());
        if (!h) return p;
        p.driverLoaded = true;
        using PfnInit = int(WINAPI*)(unsigned);
        using PfnGetCount = int(WINAPI*)(int*);
        using PfnGetAttr = int(WINAPI*)(int*, int, int);
        using PfnGetVer = int(WINAPI*)(int*);
        auto init = (PfnInit)GetProcAddress(h, "cuInit");
        auto count = (PfnGetCount)GetProcAddress(h, "cuDeviceGetCount");
        auto attr = (PfnGetAttr)GetProcAddress(h, "cuDeviceGetAttribute");
        auto ver = (PfnGetVer)GetProcAddress(h, "cuDriverGetVersion");
        EngineLog(L"probe: syms init=%p count=%p attr=%p", (void*)init, (void*)count, (void*)attr);
        if (!init || !count || !attr) return p;
        p.initResult = init(0);
        if (p.initResult != kCuSuccess) return p;
        if (ver) {
            int v = 0;
            if (ver(&v) == kCuSuccess) p.driverApiVersion = v;
        }
        int n = 0;
        if (count(&n) != kCuSuccess || n <= 0) return p;
        p.deviceCount = (std::min)(n, 16);
        for (int i = 0; i < p.deviceCount; ++i) {
            int maj = 0, min = 0;
            if (attr(&maj, kCuAttrComputeCapMajor, i) != kCuSuccess) continue;
            if (attr(&min, kCuAttrComputeCapMinor, i) != kCuSuccess) continue;
            p.devMajor[i] = maj;
            p.devMinor[i] = min;
            if (IsSupportedComputeCapability(maj, min)) ++p.compatibleCount;
        }
        return p;
    }();
    return result;
}

// ggml 的设备名形如 "Vulkan0" / "CUDA0"，所属后端名形如 "Vulkan" / "CUDA"。
// 除 CUDA 之外的 GPU 后端（Vulkan / 其它通用后端）统一归到 Vulkan 一类，
// 这样「CUDA 加速 / Vulkan 加速」两个选项在界面上始终成立。
GpuBackend BackendOfDevice(ggml_backend_dev_t dev) {
    if (!dev) return GpuBackend::None;
    const ggml_backend_reg_t reg = ggml_backend_dev_backend_reg(dev);
    const char* regName = reg ? ggml_backend_reg_name(reg) : nullptr;
    std::wstring key;
    if (regName && regName[0]) key = LowerW(Utf8ToWide(regName));
    if (key.empty()) {
        const char* nm = ggml_backend_dev_name(dev);
        if (nm) key = LowerW(Utf8ToWide(nm));
    }
    if (key.find(L"cuda") != std::wstring::npos) return GpuBackend::Cuda;
    return GpuBackend::Vulkan;
}

// 设备在后端内的序号（"CUDA1" → 1），用于把用户选择持久化到注册表：
// 后端内部序号只在同一后端内稳定，不受其它后端是否注册影响。
int BackendIndexOfDevice(ggml_backend_dev_t dev) {
    const ggml_backend_reg_t reg = ggml_backend_dev_backend_reg(dev);
    if (!reg) return 0;
    const size_t cnt = ggml_backend_reg_dev_count(reg);
    for (size_t i = 0; i < cnt; ++i) {
        if (ggml_backend_reg_dev_get(reg, i) == dev) return (int)i;
    }
    return 0;
}

// 设备能否真正投入使用。CUDA 设备额外要求计算能力落在 ggml-cuda.lib 里编进去的
// 架构集合内；不满足的设备既不出现在界面上，也不会被 DevByIndex 选中，否则会
// 一路跑到第一次 GEMM 才报 "no kernel image is available"。
bool IsUsableGpuDevice(ggml_backend_dev_t dev) {
    if (!dev) return false;
    const enum ggml_backend_dev_type type = ggml_backend_dev_type(dev);
    if (type != GGML_BACKEND_DEVICE_TYPE_GPU && type != GGML_BACKEND_DEVICE_TYPE_IGPU) return false;
    if (BackendOfDevice(dev) != GpuBackend::Cuda) return true;
    const CudaProbeResult& probe = CudaProbe();
    // 探测本身不可用（没驱动 / 驱动太旧 / 拿不到计算能力）时保守放行：
    // 让 ggml 自己决定设备能不能用，而不是凭一次探测失败把设备藏起来。
    if (!probe.driverLoaded || probe.initResult != kCuSuccess) return true;
    const int idx = BackendIndexOfDevice(dev);
    if (idx < 0 || idx >= probe.deviceCount) return true;
    const int major = probe.devMajor[idx];
    const int minor = probe.devMinor[idx];
    if (major == 0 && minor == 0) return true;
    return IsSupportedComputeCapability(major, minor);
}

ggml_backend_dev_t DevByIndex(int index) {
    int idx = 0;
    const size_t total = ggml_backend_dev_count();
    for (size_t i = 0; i < total; ++i) {
        ggml_backend_dev_t dev = ggml_backend_dev_get(i);
        if (!IsUsableGpuDevice(dev)) continue;
        if (idx++ == index) return dev;
    }
    return nullptr;
}

std::wstring DirNameOf(const std::wstring& path);

// exe 目录 / 工作目录下的 ggml-cuda.dll（llama.cpp 的动态后端）。
// 只有文件确实存在时才尝试加载，没装 CUDA 的机器上没有任何副作用。
bool ProbeCudaDllIn(const std::wstring& dir) {
    if (dir.empty()) return false;
    const std::wstring path = dir + L"\\ggml-cuda.dll";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    return ggml_backend_load(WideToUtf8(path).c_str()) != nullptr;
}

// cuBLAS 在 exe 里是「延迟加载」的，DLL 名由链接时的 cublas.lib 决定（CUDA 13 →
// cublas64_13.dll）。版本必须精确匹配：机器上同时装了 CUDA 12 时，按通配符判断会
// 误以为可用，随后延迟加载失败直接把进程带走。
const wchar_t* const kCublasDll = L"cublas64_13.dll";
const wchar_t* const kCublasLtDll = L"cublasLt64_13.dll";

bool FileInDir(const std::wstring& dir, const wchar_t* name) {
    if (dir.empty() || !name) return false;
    const std::wstring path = dir + L"\\" + name;
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// 某个目录下是否成套存在 cublas64_13.dll + cublasLt64_13.dll
bool HasCublasDllIn(const std::wstring& dir) {
    return FileInDir(dir, kCublasDll) && FileInDir(dir, kCublasLtDll);
}

void AddUniqueDir(std::vector<std::wstring>* dirs, const std::wstring& raw) {
    if (raw.empty()) return;
    std::wstring d = raw;
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    if (d.empty()) return;
    for (const auto& e : *dirs) {
        if (_wcsicmp(e.c_str(), d.c_str()) == 0) return;
    }
    dirs->push_back(d);
}

// cuBLAS 可能存在的位置，按优先级：
//   1) <exe>\resources\cuda（安装包随附，覆盖「只装驱动没装 Toolkit」的绝大多数机器）
//   2) exe 目录（旧包布局兼容）
//   3) CUDA_PATH（安装 CUDA Toolkit 时写入）
//   4) 标准安装目录下的 v13.* （CUDA_PATH 可能指向 12.x，用户可能并存多个版本）
//   5) PATH
// CUDA 13 的运行库放在 bin\x64，CUDA 12 及更早放在 bin。
void CollectCudaDirs(std::vector<std::wstring>* dirs) {
    wchar_t exe[MAX_PATH * 4] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
    if (n > 0) {
        const std::wstring exeDir = DirNameOf(std::wstring(exe, n));
        // cuBLAS 是延迟加载：打包脚本把它收进 resources\cuda，运行时由
        // TryAddCublasSearchPath 把该目录加进 PATH 后再命中；旧包仍在 exe 目录。
        AddUniqueDir(dirs, exeDir + L"\\resources\\cuda");
        AddUniqueDir(dirs, exeDir);
    }

    wchar_t cudaPath[1024] = {};
    if (GetEnvironmentVariableW(L"CUDA_PATH", cudaPath, 1024) > 0) {
        const std::wstring base(cudaPath);
        AddUniqueDir(dirs, base + L"\\bin\\x64");
        AddUniqueDir(dirs, base + L"\\bin");
    }

    const std::wstring root = L"C:\\Program Files\\NVIDIA GPU Computing Toolkit\\CUDA";
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((root + L"\\v13*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
            const std::wstring base = root + L"\\" + fd.cFileName;
            AddUniqueDir(dirs, base + L"\\bin\\x64");
            AddUniqueDir(dirs, base + L"\\bin");
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    std::wstring path;
    path.resize(32768);
    const DWORD len = GetEnvironmentVariableW(L"PATH", &path[0], (DWORD)path.size());
    if (len > 0 && len < path.size()) {
        path.resize(len);
        size_t start = 0;
        while (start <= path.size()) {
            size_t end = path.find(L';', start);
            if (end == std::wstring::npos) end = path.size();
            AddUniqueDir(dirs, path.substr(start, end - start));
            start = end + 1;
        }
    }
}

// 探测到目录还不够：延迟加载只按默认搜索顺序找 DLL，Toolkit 目录一般不在 PATH 里。
// 这里把目录追加进进程 PATH，让延迟加载能命中。
// 注意不要提前 LoadLibrary(cublas)：cublas 13 自带一份 CUDA runtime（nvcudart_hybrid），
// 先于 ggml 初始化会让 exe 内静态链接的 cudart 拿不到正常的 primary context，
// 表现为「cublas 加载了但 ggml 枚举不到 CUDA 设备」。
bool TryAddCublasSearchPath(const std::wstring& dir) {
    if (!HasCublasDllIn(dir)) return false;
    std::wstring oldPath;
    oldPath.resize(32768);
    const DWORD len = GetEnvironmentVariableW(L"PATH", &oldPath[0], (DWORD)oldPath.size());
    oldPath.resize(len > 0 && len < oldPath.size() ? len : 0);
    const std::wstring merged = dir + L";" + oldPath;
    SetEnvironmentVariableW(L"PATH", merged.c_str());
    return true;
}

// cuBLAS 在 exe 里是「延迟加载」的：DLL 找不到时进程照样能启动，但第一次 GEMM 会因
// 延迟加载失败直接把进程带走。所以注册 CUDA 后端前先确认 cuBLAS 找得到——找不到
// 就当作没有 CUDA（AMD/Intel 机器、或包内的 cublas DLL 被删/被隔离时不会崩）。
bool CublasRuntimeAvailable() {
    std::vector<std::wstring> dirs;
    CollectCudaDirs(&dirs);
    for (const auto& d : dirs) {
        if (TryAddCublasSearchPath(d)) {
            EngineLog(L"probe: cublas found in %s", d.c_str());
            return true;
        }
    }
    EngineLog(L"probe: no cublas (64_13) anywhere");
    return false;
}

// CUDA 不可用的原因。界面据此显示一句可执行的提示（见 EngineGpuDiagnostic）。
enum class CudaState {
    Ok,              // 后端已注册，CUDA 可用
    NotCompiled,     // 这个构建没带 CUDA 后端
    NoDriver,        // 没有 NVIDIA 驱动（基本等于没有 NVIDIA 显卡）
    DriverTooOld,    // 驱动版本低于 CUDA 13 的要求
    NoDevice,        // 有驱动，但没有可见设备
    ArchUnsupported, // 计算能力不在 ggml-cuda.lib 编译时覆盖的架构内
    NoCublas,        // 缺 cublas64_13.dll / cublasLt64_13.dll
    InitFailed,      // 其它初始化错误
};

CudaState g_cudaState = CudaState::NotCompiled;
int g_cudaInitCode = 0;
int g_cudaArchMajor = 0;
int g_cudaArchMinor = 0;

// 确保 CUDA 后端已经注册（首次枚举设备前调用，只跑一次）：
//   1) ggml 库自己编译了 CUDA（-DGGML_CUDA=ON）时已经注册，直接用；
//   2) 本程序静态链接了 ggml-cuda.lib 时手动注册（ggml 库没带 CUDA 也能用）；
//   3) 最后尝试 exe 目录下的 ggml-cuda.dll（可后配的动态后端）。
// 三条路都走不通时 CUDA 选项不可用，行为与旧版本（只有 Vulkan）完全一致。
void EnsureGpuBackends() {
    static std::once_flag once;
    std::call_once(once, [] {
        EngineLog(L"gpu: EnsureGpuBackends, reg_count=%zu", ggml_backend_reg_count());
        if (ggml_backend_reg_by_name("CUDA") != nullptr) {
            EngineLog(L"gpu: CUDA already registered by ggml");
            g_cudaState = CudaState::Ok;
            return;
        }
#ifdef CIVRA_WITH_CUDA
        // 逐条排除原因：驱动 → 设备 → 架构 → cuBLAS → 注册。
        // 任何一步不满足都不注册 CUDA，避免在目标机上"选了 CUDA 就崩"。
        const CudaProbeResult& probe = CudaProbe();
        EngineLog(L"gpu: probe driverLoaded=%d init=%d devCount=%d compat=%d arch=%d.%d driverVer=%d",
                  (int)probe.driverLoaded, probe.initResult, probe.deviceCount,
                  probe.compatibleCount, probe.devMajor[0], probe.devMinor[0],
                  probe.driverApiVersion);
        if (!probe.driverLoaded) {
            g_cudaState = CudaState::NoDriver;
        } else if (probe.initResult != kCuSuccess) {
            if (probe.initResult == kCuErrInsufficientDriver ||
                probe.initResult == kCuErrSystemDriverMismatch) {
                g_cudaState = CudaState::DriverTooOld;
            } else {
                g_cudaState = CudaState::InitFailed;
                g_cudaInitCode = probe.initResult;
            }
        } else if (probe.driverApiVersion > 0 &&
                   probe.driverApiVersion < kCudaRequiredDriverVersion) {
            g_cudaState = CudaState::DriverTooOld;   // 驱动撑不起 CUDA 13 运行库
            g_cudaInitCode = probe.driverApiVersion;
        } else if (probe.deviceCount == 0) {
            g_cudaState = CudaState::NoDevice;
        } else if (probe.compatibleCount == 0) {
            g_cudaState = CudaState::ArchUnsupported;
            g_cudaArchMajor = probe.devMajor[0];
            g_cudaArchMinor = probe.devMinor[0];
        } else if (!CublasRuntimeAvailable()) {
            g_cudaState = CudaState::NoCublas;
        } else {
            g_cudaState = CudaState::InitFailed;
            ggml_backend_reg_t reg = ggml_backend_cuda_reg();
            EngineLog(L"gpu: ggml_backend_cuda_reg() -> %p", (void*)reg);
            if (reg) {
                ggml_backend_register(reg);
                EngineLog(L"gpu: after register, reg_count=%zu byName(CUDA)=%p",
                          ggml_backend_reg_count(), (void*)ggml_backend_reg_by_name("CUDA"));
                if (ggml_backend_reg_by_name("CUDA") != nullptr) g_cudaState = CudaState::Ok;
            }
        }
        EngineLog(L"gpu: cuda state=%d", (int)g_cudaState);
        if (g_cudaState != CudaState::Ok) {
            fprintf(stderr, "civra: CUDA backend disabled (state=%d)\n", (int)g_cudaState);
        }
#endif
        if (ggml_backend_reg_by_name("CUDA") != nullptr) {
            g_cudaState = CudaState::Ok;
            return;
        }
        wchar_t exe[MAX_PATH * 4] = {};
        const DWORD n = GetModuleFileNameW(nullptr, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
        if (n > 0 && ProbeCudaDllIn(DirNameOf(std::wstring(exe, n)))) {
            g_cudaState = CudaState::Ok;
            return;
        }
        wchar_t cwd[MAX_PATH * 4] = {};
        if (GetCurrentDirectoryW((DWORD)(sizeof(cwd) / sizeof(cwd[0])), cwd) > 0) {
            if (ProbeCudaDllIn(std::wstring(cwd))) g_cudaState = CudaState::Ok;
        }
    });
}

ggml_backend_dev_t DevByBackend(GpuBackend backend, int backendIndex) {
    int global = EngineFindGpuDevice(backend, backendIndex);
    if (global < 0) global = EnginePickDefaultGpu(backend);
    return global >= 0 ? DevByIndex(global) : nullptr;
}

constexpr size_t kMiB = 1024ull * 1024ull;
constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;

// 本次加载实际生效的显存分配方案（服务线程单线程写，READY 时读给状态栏）。
std::wstring g_lastVramPlan;

size_t FileSizeOf(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz = {};
    const bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart > 0;
    CloseHandle(h);
    return ok ? (size_t)sz.QuadPart : 0;
}

// 只读 GGUF 头部（no_alloc，不碰 2GB 权重数据）：拿到架构、每层权重字节数、
// KV cache 维度。显存预算按「实际每层字节」逐层累加，比按文件大小拍比例准得多。
struct ModelLayout {
    bool ok = false;
    std::string arch;
    int nLayers = 28;
    int nKvHeads = 8;
    int headDim = 128;
    int nVocab = 151936;            // 决定 logits 缓冲（计算图显存大头）
    std::vector<size_t> layerBytes;  // blk.N.* 权重之和
    size_t fixedBytes = 0;           // token_embd / output / norm 等非层权重
    size_t audioBytes = 0;           // 内嵌音频编码器权重
    size_t tensorBytes = 0;
    size_t fileBytes = 0;
    bool embeddedAudio = false;
};

uint32_t MetaU32(gguf_context* g, const char* key, uint32_t fallback) {
    const int64_t k = gguf_find_key(g, key);
    if (k < 0 || gguf_get_kv_type(g, k) != GGUF_TYPE_UINT32) return fallback;
    return gguf_get_val_u32(g, k);
}

ModelLayout ReadModelLayout(const std::wstring& path) {
    ModelLayout l;
    l.fileBytes = FileSizeOf(path);
    gguf_init_params gp = { true, nullptr };
    gguf_context* g = gguf_init_from_file(WideToUtf8(path).c_str(), gp);
    if (!g) return l;

    const int64_t ka = gguf_find_key(g, "general.architecture");
    if (ka >= 0 && gguf_get_kv_type(g, ka) == GGUF_TYPE_STRING) {
        l.arch = gguf_get_val_str(g, ka);
    }
    const std::string prefix = l.arch.empty() ? std::string() : l.arch + ".";
    l.nLayers = (int)MetaU32(g, (prefix + "block_count").c_str(), 0);
    if (l.nLayers == 0) l.nLayers = (int)MetaU32(g, "qwen3asr.llm.n_layers", 0);
    l.nKvHeads = (int)MetaU32(g, (prefix + "attention.head_count_kv").c_str(), 0);
    if (l.nKvHeads == 0) l.nKvHeads = (int)MetaU32(g, "qwen3asr.llm.n_kv_heads", 8);
    l.headDim = (int)MetaU32(g, (prefix + "attention.key_length").c_str(), 0);
    if (l.headDim == 0) l.headDim = (int)MetaU32(g, "qwen3asr.llm.head_dim", 128);
    l.nVocab = (int)MetaU32(g, (prefix + "vocab_size").c_str(), 0);
    if (l.nVocab == 0) l.nVocab = (int)MetaU32(g, "qwen3asr.llm.vocab_size", 0);
    if (l.nVocab == 0) {
        const int64_t kt = gguf_find_key(g, "tokenizer.ggml.tokens");
        if (kt >= 0 && gguf_get_kv_type(g, kt) == GGUF_TYPE_ARRAY) {
            l.nVocab = (int)gguf_get_arr_n(g, kt);
        }
    }

    const int64_t nt = gguf_get_n_tensors(g);
    for (int64_t i = 0; i < nt; ++i) {
        const char* name = gguf_get_tensor_name(g, i);
        const size_t bytes = gguf_get_tensor_size(g, i);
        l.tensorBytes += bytes;
        if (!name) continue;
        if (strncmp(name, "blk.", 4) == 0) {
            const int idx = atoi(name + 4);
            if (idx >= 0 && idx < 512) {
                if ((int)l.layerBytes.size() <= idx) l.layerBytes.resize((size_t)idx + 1, 0);
                l.layerBytes[(size_t)idx] += bytes;
            } else {
                l.fixedBytes += bytes;
            }
        } else if (strncmp(name, "audio.", 6) == 0 || strncmp(name, "a.", 2) == 0) {
            l.audioBytes += bytes;
            l.embeddedAudio = true;
        } else {
            l.fixedBytes += bytes;
        }
    }
    gguf_free(g);

    if (l.nLayers <= 0) l.nLayers = (int)l.layerBytes.size();
    if (l.nLayers <= 0) l.nLayers = 28;
    if (l.nKvHeads <= 0) l.nKvHeads = 8;
    if (l.headDim <= 0) l.headDim = 128;
    if (l.nVocab <= 0) l.nVocab = 151936;
    l.ok = !l.layerBytes.empty() && l.tensorBytes > 0;
    return l;
}

// 以本设备实测显存为准：Vulkan 后端会报告 heap 的空闲/总量（含其它进程占用）。
struct DeviceMemory {
    bool valid = false;
    bool integrated = false;
    size_t freeBytes = 0;
    size_t totalBytes = 0;
};

DeviceMemory QueryDeviceMemory(ggml_backend_dev_t dev) {
    DeviceMemory m;
    if (!dev) return m;
    ggml_backend_dev_memory(dev, &m.freeBytes, &m.totalBytes);
    m.integrated = ggml_backend_dev_type(dev) == GGML_BACKEND_DEVICE_TYPE_IGPU;
    m.valid = m.totalBytes > 256 * kMiB && m.freeBytes > 0;
    return m;
}

struct VramPlan {
    int nGpuLayers = -1;       // -1 = 全部层；0 = 解码器全在 CPU
    uint32_t nCtx = 2048;      // 30s 音频约 750 token + 256 解码，1536 仍够用
    uint32_t nBatch = 1024;    // n_batch 与 n_ubatch 同值，决定计算图缓冲大小
    bool encoderOnGpu = true;  // 音频编码器（mmproj）是否放显存
    bool gpuActive = true;     // 解码器或编码器至少有一处在 GPU
    size_t budgetBytes = 0;    // 本设备可用于模型的安全显存
    size_t requiredBytes = 0;  // 该方案的估算总占用
};

// 运行时开销：KV cache（F16 K/V）+ 解码器计算图（大头是 n_ubatch × 词表的 logits）
// + 音频编码器按 30s 输入一次性预留的计算图 + Vulkan 暂存/驱动杂项。
// 系数按本机实测校准（RTX 3050 Ti 4GB，0.6B Q8，2048/1024）：
//   KV 224 MiB、解码器 compute 622 MiB、编码器 compute 554 MiB。
// 略高估优于低估：一旦 WDDM 把权重挤进共享内存，推理会慢一个数量级。
size_t RuntimeBytes(const VramPlan& p, const ModelLayout& l, size_t mmprojBytes) {
    const size_t kv = 2ull * p.nCtx * (size_t)l.nLayers *
                      (size_t)l.nKvHeads * (size_t)l.headDim * 2ull;
    const size_t compute = (size_t)p.nBatch * (size_t)l.nVocab * 4ull + 32 * kMiB;
    const size_t encAct = p.encoderOnGpu ? mmprojBytes * 2 + 128 * kMiB : 0;
    const size_t misc = 64 * kMiB;
    return kv + compute + encAct + misc;
}

size_t FixedWeightBytes(const ModelLayout& l) {
    // GGUF 头读不到时按经验值：词表嵌入 + 输出投影约占文件 1/4
    return l.ok ? l.fixedBytes : l.fileBytes / 4;
}

size_t LayerWeightBytes(const ModelLayout& l, int n) {
    if (l.ok) {
        size_t sum = 0;
        for (int i = 0; i < n && i < (int)l.layerBytes.size(); ++i) sum += l.layerBytes[(size_t)i];
        return sum;
    }
    const size_t per = (l.fileBytes - FixedWeightBytes(l)) / (size_t)(l.nLayers > 0 ? l.nLayers : 1);
    return per * (size_t)(n > 0 ? n : 0);
}

// 同一块卡上，解码器层数对速度的影响远大于编码器位置：
// 先比 GPU 层数，再依次比「编码器是否在 GPU」、批大小、上下文。
bool BetterPlan(const VramPlan& a, const VramPlan& b, int nLayers) {
    const int la = a.nGpuLayers < 0 ? nLayers : a.nGpuLayers;
    const int lb = b.nGpuLayers < 0 ? nLayers : b.nGpuLayers;
    if (la != lb) return la > lb;
    if (a.encoderOnGpu != b.encoderOnGpu) return a.encoderOnGpu && !b.encoderOnGpu;
    if (a.nBatch != b.nBatch) return a.nBatch > b.nBatch;
    return a.nCtx > b.nCtx;
}

// 按「本设备空闲显存 - 安全余量」遍历所有档位，选 GPU 层数最多的可行方案。
// 4GB 卡上大模型常见的最优解是「解码器全在 GPU + 音频编码器留在 CPU」，
// 因为编码器的计算图会按 30s 输入整块预留，性价比反而低于多放几层解码器。
VramPlan ChooseVramPlan(const ModelLayout& l, size_t mmprojBytes,
                        const DeviceMemory& mem, const EngineConfig& cfg) {
    VramPlan p;
    p.gpuActive = false;
    p.encoderOnGpu = false;
    p.nGpuLayers = 0;
    if (!cfg.useGpu || !mem.valid) return p;

    // 独显留 8%（下限 256 MiB）给桌面合成、驱动与碎片；核显 UMA 与系统内存互相挤占，留 25%。
    size_t reserve = (std::max)(256 * kMiB, mem.totalBytes / 12);
    if (mem.integrated) reserve = (std::max)(reserve, mem.totalBytes / 4);
    size_t usable = mem.freeBytes > reserve ? mem.freeBytes - reserve : 0;
    if (cfg.vramBudgetMB > 0) usable = (std::min)(usable, (size_t)cfg.vramBudgetMB * kMiB);
    p.budgetBytes = usable;

    struct Tier { uint32_t ctx; uint32_t batch; bool encGpu; };
    static const Tier kTiers[] = {
        { 2048, 1024, true },
        { 1536,  512, true },
        { 1536,  512, false },
        { 1536,  256, false },
    };

    const int nLayers = l.nLayers > 0 ? l.nLayers : 28;
    const int maxLayers = cfg.gpuLayers >= 0 ? (std::min)(cfg.gpuLayers, nLayers) : nLayers;
    const size_t fixed = FixedWeightBytes(l);

    VramPlan best;
    bool haveBest = false;
    for (const Tier& t : kTiers) {
        VramPlan cand;
        cand.nCtx = t.ctx;
        cand.nBatch = t.batch;
        cand.encoderOnGpu = t.encGpu;
        cand.budgetBytes = usable;
        const size_t enc = t.encGpu ? mmprojBytes : 0;
        const size_t base = RuntimeBytes(cand, l, mmprojBytes) + enc;
        if (base + fixed >= usable) continue;
        const size_t left = usable - base - fixed;

        int layers = 0;
        size_t cum = 0;
        for (int i = 1; i <= maxLayers; ++i) {
            const size_t want = LayerWeightBytes(l, i);
            if (want == 0 || want > left) break;
            cum = want;
            layers = i;
        }
        cand.nGpuLayers = (layers >= nLayers && cfg.gpuLayers < 0) ? -1 : layers;
        cand.gpuActive = layers > 0 || cand.encoderOnGpu;
        cand.requiredBytes = base + (layers > 0 ? fixed : 0) + cum;
        if (!cand.gpuActive || cand.requiredBytes > usable) continue;
        if (!haveBest || BetterPlan(cand, best, nLayers)) {
            best = cand;
            haveBest = true;
        }
    }
    if (haveBest) return best;

    // 连最小配置都放不下：解码器与编码器全部留在系统内存（16GB 内存足够）
    p.nCtx = 1536;
    p.nBatch = 256;
    p.requiredBytes = RuntimeBytes(p, l, mmprojBytes);
    return p;
}

// 预算估算偏乐观时，Vulkan 仍可能在建图时 OOM；逐级降档重试，最后一次退回纯 CPU。
VramPlan DowngradeForRetry(const VramPlan& p, int step, const ModelLayout& l,
                           size_t mmprojBytes) {
    VramPlan q = p;
    const int nLayers = l.nLayers > 0 ? l.nLayers : 28;
    int layers = p.nGpuLayers < 0 ? nLayers : p.nGpuLayers;
    if (step == 1) {
        q.nBatch = (std::max)(128u, p.nBatch / 2);
        layers = layers * 3 / 4;
    } else if (step == 2) {
        q.nBatch = (std::min)(q.nBatch, 256u);
        q.encoderOnGpu = false;
        layers = layers / 2;
    } else {
        q.nGpuLayers = 0;
        q.encoderOnGpu = false;
        q.gpuActive = false;
        q.nCtx = 1536;
        q.nBatch = 256;
        q.requiredBytes = RuntimeBytes(q, l, mmprojBytes);
        return q;
    }
    q.nGpuLayers = (layers >= nLayers) ? -1 : layers;
    q.gpuActive = layers > 0 || q.encoderOnGpu;
    q.requiredBytes = RuntimeBytes(q, l, mmprojBytes) + FixedWeightBytes(l) +
                      LayerWeightBytes(l, layers) + (q.encoderOnGpu ? mmprojBytes : 0);
    return q;
}

std::wstring PlanText(const VramPlan& p, const ModelLayout& l, const wchar_t* backendLabel) {
    std::wostringstream os;
    os << std::fixed << std::setprecision(1);
    if (!p.gpuActive) {
        os << L"CPU 推理 · 上下文 " << p.nCtx << L" · 批 " << p.nBatch;
        return os.str();
    }
    const int layers = p.nGpuLayers < 0 ? l.nLayers : p.nGpuLayers;
    if (backendLabel && backendLabel[0]) os << backendLabel << L" · ";
    os << L"显存 " << (double)p.requiredBytes / kGiB << L"/"
       << (double)p.budgetBytes / kGiB << L" GiB · GPU " << layers << L"/"
       << l.nLayers << L" 层 · 批 " << p.nBatch << L" · 编码器 "
       << (p.encoderOnGpu ? L"GPU" : L"CPU");
    return os.str();
}

std::wstring DirNameOf(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : path.substr(0, pos);
}

std::wstring BaseNameOf(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

// 从文件名里提取规模标签（"0.6b" / "1.7b"），用于给解码器配对应尺寸的 mmproj。
std::wstring SizeTagOf(const std::wstring& fileName) {
    const std::wstring s = LowerW(fileName);
    for (size_t i = 0; i + 1 < s.size(); ++i) {
        if (!iswdigit(s[i])) continue;
        size_t j = i;
        while (j < s.size() && (iswdigit(s[j]) || s[j] == L'.')) ++j;
        if (j > i && j < s.size() && s[j] == L'b') return s.substr(i, j - i + 1);
        i = j;
    }
    return std::wstring();
}

// 识别模型只带文本解码器，音频编码器在 mmproj-*.gguf 里；按约定自动在模型目录里找。
// 多尺寸模型共存时（0.6B / 1.7B），优先挑同名、其次同规模标签的 mmproj，
// 否则会把 0.6B 的音频投影层接到 1.7B 解码器上，维度不匹配直接加载失败。
std::wstring FindMmproj(const std::wstring& modelPath) {
    const std::wstring dir = DirNameOf(modelPath);
    if (dir.empty()) return std::wstring();

    const std::wstring base = BaseNameOf(modelPath);
    const std::wstring prefer = dir + L"\\mmproj-" + base;
    if (GetFileAttributesW(prefer.c_str()) != INVALID_FILE_ATTRIBUTES) return prefer;

    const std::wstring tag = SizeTagOf(base);
    std::wstring sameTag, noTag, first;
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((dir + L"\\mmproj*.gguf").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return std::wstring();
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring cand = dir + L"\\" + fd.cFileName;
        if (first.empty()) first = cand;
        const std::wstring ctag = SizeTagOf(fd.cFileName);
        if (!tag.empty() && ctag == tag) {
            if (sameTag.empty()) sameTag = cand;
        } else if (ctag.empty() && noTag.empty()) {
            noTag = cand;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!sameTag.empty()) return sameTag;
    if (!noTag.empty()) return noTag;
    return first;
}

// 贪心解码下的 token 概率：对 logits 做一次 softmax 取出该 token 的概率。
float SoftmaxProb(const float* logits, int n_vocab, llama_token id) {
    if (!logits || id < 0 || id >= n_vocab) return 0.0f;
    float mx = logits[0];
    for (int i = 1; i < n_vocab; ++i) {
        if (logits[i] > mx) mx = logits[i];
    }
    double sum = 0.0;
    for (int i = 0; i < n_vocab; ++i) sum += std::exp((double)(logits[i] - mx));
    if (sum <= 0.0) return 0.0f;
    return (float)(std::exp((double)(logits[id] - mx)) / sum);
}

std::string TrimAscii(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

void EraseAll(std::string* s, const std::string& token) {
    if (token.empty()) return;
    for (size_t pos = s->find(token); pos != std::string::npos; pos = s->find(token, pos)) {
        s->erase(pos, token.size());
    }
}

// Qwen3-ASR 的输出形如："language Chinese<asr_text>今天天气不错。"
// 这里剥掉语种前缀与特殊符号，只留正文；语种为 None 表示模型判定没有人声。
struct ParsedAsr {
    std::string text;
    std::string language;
    bool noSpeech = false;
};

// 流式输出时 token 可能把一个多字节 UTF-8 字符截成两半，先去掉末尾不完整的字符，
// 避免界面短暂显示替换字符。
std::string DropIncompleteUtf8Tail(const std::string& s) {
    if (s.empty()) return s;
    size_t i = s.size();
    int cont = 0;
    while (i > 0 && cont < 3 && ((unsigned char)s[i - 1] & 0xC0) == 0x80) {
        --i;
        ++cont;
    }
    if (i == 0) return std::string();
    const unsigned char lead = (unsigned char)s[i - 1];
    int need = 1;
    if ((lead & 0x80) == 0) need = 1;
    else if ((lead & 0xE0) == 0xC0) need = 2;
    else if ((lead & 0xF0) == 0xE0) need = 3;
    else if ((lead & 0xF8) == 0xF0) need = 4;
    const size_t have = s.size() - (i - 1);
    if (have < (size_t)need) return s.substr(0, i - 1);
    return s;
}

ParsedAsr ParseAsrOutput(const std::string& raw) {
    ParsedAsr out;
    std::string s = raw;

    static const char* kTextTag = "<asr_text>";
    const size_t tag = s.find(kTextTag);
    if (tag != std::string::npos) {
        out.language = TrimAscii(s.substr(0, tag));
        static const char* kLangPrefix = "language ";
        if (out.language.rfind(kLangPrefix, 0) == 0) out.language = out.language.substr(9);
        s = s.substr(tag + 10);
    } else {
        // 极端情况下模型没给出标记：按首行是否为 "language xxx" 处理
        const size_t nl = s.find('\n');
        std::string head = TrimAscii(nl == std::string::npos ? s : s.substr(0, nl));
        if (head.rfind("language ", 0) == 0) {
            out.language = head.substr(9);
            s = (nl == std::string::npos) ? std::string() : s.substr(nl + 1);
        }
    }

    static const char* kSpecials[] = { "<|im_end|>", "<|im_start|>", "<|endoftext|>", "<|audio_end|>", "<|audio_start|>" };
    for (const char* sp : kSpecials) EraseAll(&s, sp);

    out.text = TrimAscii(s);
    const std::wstring lang = LowerW(Utf8ToWide(out.language));
    out.noSpeech = out.text.empty() || lang == L"none" || lang == L"无" || lang == L"unknown";
    return out;
}

}  // namespace

GpuDiagnostic EngineGpuDiagnostic() {
    EnsureGpuBackends();
    GpuDiagnostic d;
    switch (g_cudaState) {
    case CudaState::Ok:
    case CudaState::NotCompiled:
    case CudaState::NoDriver:   // 没有 NVIDIA 驱动就别提 CUDA，免得 AMD/Intel 机器上冒提示
        break;
    case CudaState::DriverTooOld:
        d.code = L"cuda-driver-old";
        break;
    case CudaState::NoDevice:
        d.code = L"cuda-no-device";
        break;
    case CudaState::ArchUnsupported:
        d.code = L"cuda-arch";
        d.archMajor = g_cudaArchMajor;
        d.archMinor = g_cudaArchMinor;
        break;
    case CudaState::NoCublas:
        d.code = L"cuda-no-cublas";
        break;
    case CudaState::InitFailed:
        d.code = L"cuda-init";
        d.errorCode = g_cudaInitCode;
        break;
    }
    return d;
}

struct AsrEngine::Impl {
    llama_model* model = nullptr;
    llama_context* ctx = nullptr;
    mtmd_context* mctx = nullptr;
    ggml_backend_dev_t devices[2] = { nullptr, nullptr };   // 供 llama_model_params::devices 使用
    uint32_t nBatch = 1024;   // mtmd_helper_eval_chunks 的批大小，与 n_ubatch 同步
    SileroVad vad;
    bool has_vad = false;
};

std::vector<GpuDeviceInfo> EngineListGpuDevices() {
    // 首次枚举时才注册 CUDA 后端（未内置 / 无驱动时 CPU + Vulkan 照旧可用）
    EnsureGpuBackends();
    std::vector<GpuDeviceInfo> out;
    int idx = 0;
    const size_t total = ggml_backend_dev_count();
    EngineLog(L"gpu: dev_count=%zu", total);
    for (size_t i = 0; i < total; ++i) {
        ggml_backend_dev_t dev = ggml_backend_dev_get(i);
        const char* dn = ggml_backend_dev_name(dev);
        EngineLog(L"gpu: dev[%zu]=%s usable=%d", i, dn ? Utf8ToWide(dn).c_str() : L"?",
                  (int)IsUsableGpuDevice(dev));
        // 计算能力不被内置 CUDA 支持的设备不返回：界面选不到，也就不会踩到
        // "no kernel image is available"
        if (!IsUsableGpuDevice(dev)) continue;

        GpuDeviceInfo info;
        info.index = idx++;
        const char* nm = ggml_backend_dev_name(dev);
        const char* ds = ggml_backend_dev_description(dev);
        info.name = Utf8ToWide(nm ? nm : "");
        info.desc = Utf8ToWide(ds ? ds : "");
        info.backend = BackendOfDevice(dev);
        info.backendIndex = BackendIndexOfDevice(dev);
        ggml_backend_dev_memory(dev, &info.freeBytes, &info.totalBytes);
        out.push_back(info);
    }
    return out;
}

std::vector<GpuDeviceInfo> EngineListGpuDevicesByBackend(GpuBackend backend) {
    std::vector<GpuDeviceInfo> all = EngineListGpuDevices();
    if (backend == GpuBackend::Auto) return all;
    std::vector<GpuDeviceInfo> out;
    for (const auto& d : all) {
        if (d.backend == backend) out.push_back(d);
    }
    return out;
}

bool EngineGpuBackendAvailable(GpuBackend backend) {
    if (backend == GpuBackend::None) return false;
    return !EngineListGpuDevicesByBackend(backend).empty();
}

int EngineFindGpuDevice(GpuBackend backend, int backendIndex) {
    if (backendIndex < 0) return -1;
    const std::vector<GpuDeviceInfo> devs = EngineListGpuDevicesByBackend(backend);
    for (const auto& d : devs) {
        if (d.backendIndex == backendIndex) return d.index;
    }
    return -1;
}

int EnginePickDefaultGpu(GpuBackend backend) {
    const std::vector<GpuDeviceInfo> devs = EngineListGpuDevicesByBackend(backend);
    if (devs.empty()) return -1;

    // 默认 0 号设备可能是核显，按型号关键词优先挑独显
    static const wchar_t* kDiscrete[] = { L"nvidia", L"geforce", L"rtx",       L"gtx",
                                          L"radeon rx", L"radeon pro", L"arc a", L"arc b" };
    const auto match = [](const GpuDeviceInfo& d, const wchar_t* key) {
        return LowerW(d.desc).find(key) != std::wstring::npos ||
               LowerW(d.name).find(key) != std::wstring::npos;
    };

    // Auto 模式优先 CUDA：同一块 NVIDIA 卡既有 CUDA 设备也有 Vulkan 设备，型号关键词完全
    // 相同，光看关键词会挑到先注册的那个后端（Vulkan），所以这里单独先扫一遍 CUDA。
    if (backend == GpuBackend::Auto) {
        for (const wchar_t* key : kDiscrete) {
            for (const auto& d : devs) {
                if (d.backend == GpuBackend::Cuda && match(d, key)) return d.index;
            }
        }
        for (const auto& d : devs) {
            if (d.backend == GpuBackend::Cuda) return d.index;
        }
    }

    for (const wchar_t* key : kDiscrete) {
        for (const auto& d : devs) {
            if (match(d, key)) return d.index;
        }
    }
    return devs[0].index;
}

const wchar_t* GpuBackendLabel(GpuBackend backend) {
    switch (backend) {
        case GpuBackend::Cuda:   return L"CUDA";
        case GpuBackend::Vulkan: return L"Vulkan";
        case GpuBackend::None:   return L"CPU";
        default:                 return L"自动";
    }
}

GpuBackend GpuBackendFromLabel(const std::wstring& label) {
    const std::wstring key = LowerW(label);
    if (key == L"cuda" || key == L"nvidia") return GpuBackend::Cuda;
    if (key == L"vulkan" || key == L"vk") return GpuBackend::Vulkan;
    if (key == L"cpu" || key == L"none") return GpuBackend::None;
    return GpuBackend::Auto;
}

std::wstring EngineVramPlanText() {
    return g_lastVramPlan;
}

AsrEngine::~AsrEngine() {
    Unload();
}

bool AsrEngine::Load(const EngineConfig& cfg, std::wstring* err) {
    InstallLogSink();
    if (err) err->clear();
    g_lastVramPlan.clear();

    // 面向普通用户：只说「发生了什么 + 下一步怎么做」，不出现 GGUF/架构/GiB 这类术语。
    if (cfg.modelPath.empty()) {
        if (err) *err = L"还没有选择模型，请在「设置 → 更换模型」里选一个 Qwen3-ASR 模型。";
        return false;
    }
    if (FileSizeOf(cfg.modelPath) == 0) {
        if (err) *err = L"找不到模型文件，它可能被移动或删除了，请在「设置 → 更换模型」里重新选择。";
        return false;
    }

    std::wstring mmproj = cfg.mmprojPath;
    if (mmproj.empty()) mmproj = FindMmproj(cfg.modelPath);
    if (mmproj.empty()) {
        if (err) *err = L"这个模型缺少配套的音频文件（mmproj-*.gguf），请把它和模型放在同一个文件夹，"
                        L"并且两个文件名里的 0.6B / 1.7B 要一致。";
        return false;
    }

    const ModelLayout layout = ReadModelLayout(cfg.modelPath);
    // 当前 llama.cpp 只认「qwen3vl 解码器 + 独立 clip mmproj」这一套 GGUF。
    // qwen3asr 把音频编码器内嵌进解码器文件，库会直接报 unknown model architecture，
    // 和显存无关；这里提前说清楚，免得用户被误导去调显存设置。
    if (layout.ok && layout.arch == "qwen3asr") {
        if (err) *err = L"这个模型文件是「单文件合并版」，本程序无法使用，请在「设置 → 更换模型」里"
                        L"改选随程序的 Qwen3-ASR 模型（模型与 mmproj 两个文件配套的那一项）。";
        return false;
    }

    llama_backend_init();

    // 换模型必须先释放旧模型：4GB 独显放不下「旧模型 + 新模型」，
    // 否则空闲显存查询会把旧模型算进去，新模型被误判为只能跑 CPU。
    if (cfg.useGpu && impl_) Unload();

    EngineConfig eff = cfg;
    eff.vramBudgetMB = IntFromEnv(L"CIVRA_VRAM_BUDGET_MB", cfg.vramBudgetMB);
    eff.gpuLayers = IntFromEnv(L"CIVRA_GPU_LAYERS", cfg.gpuLayers);

    // 在用户指定的后端内挑设备（CUDA / Vulkan）；Auto 时「CUDA 优先，其次独显」。
    // 指定后端在本机不可用（例如在没有 NVIDIA 卡 / 没带 CUDA 后端的机器上选了 CUDA）时
    // 退回自动挑选，也就是照旧走 Vulkan，行为与旧版本一致。
    ggml_backend_dev_t dev = cfg.useGpu ? DevByBackend(cfg.gpuBackend, cfg.gpuDevice) : nullptr;
    if (!dev && cfg.useGpu && cfg.gpuBackend != GpuBackend::Auto) {
        dev = DevByBackend(GpuBackend::Auto, -1);
    }
    const DeviceMemory mem = QueryDeviceMemory(dev);
    const size_t mmprojBytes = FileSizeOf(mmproj);
    const VramPlan plan = ChooseVramPlan(layout, mmprojBytes, mem, eff);

    const std::string modelPath = WideToUtf8(cfg.modelPath);
    const std::string mmprojPath = WideToUtf8(mmproj);

    auto DestroyImpl = [](Impl* m) {
        if (!m) return;
        if (m->mctx) mtmd_free(m->mctx);
        if (m->ctx) llama_free(m->ctx);
        if (m->model) llama_model_free(m->model);
        delete m;
    };

    std::wstring failStage;
    auto TryLoad = [&](const VramPlan& p) -> Impl* {
        Impl* m = new Impl();
        m->nBatch = p.nBatch;

        llama_model_params mp = llama_model_default_params();
        if (dev && p.gpuActive) {
            m->devices[0] = dev;
            m->devices[1] = nullptr;
            mp.devices = m->devices;
            mp.split_mode = LLAMA_SPLIT_MODE_NONE;   // 单卡，不做跨卡切分
        }
        mp.n_gpu_layers = p.nGpuLayers;   // 按每层实际字节算出的可卸载层数

        m->model = llama_model_load_from_file(modelPath.c_str(), mp);
        if (!m->model) {
            failStage = L"解码器";
            DestroyImpl(m);
            return nullptr;
        }

        llama_context_params cp = llama_context_default_params();
        cp.n_ctx = p.nCtx;      // 30s 音频 ≈ 750 token + 256 解码，1536 仍有余量
        cp.n_batch = p.nBatch;
        cp.n_ubatch = p.nBatch;
        cp.n_threads = cfg.threads > 0 ? cfg.threads : 4;
        cp.n_threads_batch = cp.n_threads;
        cp.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_AUTO;

        m->ctx = llama_init_from_model(m->model, cp);
        if (!m->ctx) {
            failStage = L"推理上下文";
            DestroyImpl(m);
            return nullptr;
        }

        mtmd_context_params mtp = mtmd_context_params_default();
        mtp.use_gpu = p.encoderOnGpu && dev != nullptr;
        mtp.print_timings = false;
        mtp.n_threads = cp.n_threads;
        if (mtp.use_gpu) mtp.device = dev;

        m->mctx = mtmd_init_from_file(mmprojPath.c_str(), m->model, mtp);
        if (!m->mctx) {
            failStage = L"音频编码器";
            DestroyImpl(m);
            return nullptr;
        }

        // Silero VAD：可选，用于实时链路复核「这一段到底是不是人声」。
        if (!cfg.vadModelPath.empty()) {
            std::wstring vadErr;
            m->has_vad = m->vad.Load(cfg.vadModelPath, cp.n_threads, &vadErr);
        }
        return m;
    };

    Impl* loaded = nullptr;
    VramPlan used = plan;
    const int attempts = plan.gpuActive ? 4 : 1;
    for (int step = 0; step < attempts; ++step) {
        if (step > 0) used = DowngradeForRetry(used, step, layout, mmprojBytes);
        loaded = TryLoad(used);
        if (loaded) break;
    }

    if (!loaded) {
        // 界面只给结论和下一步；显存、架构、重试次数等技术细节写进调试日志，便于远程排查。
        std::wstring msg;
        if (failStage == L"音频编码器") {
            msg = L"模型和音频文件（mmproj）不配套，请让两个文件名里的 0.6B / 1.7B 保持一致，"
                  L"或重新下载 mmproj 文件后再试。";
        } else if (failStage == L"解码器") {
            msg = L"模型文件读不出来，可能没下载完整或已损坏；显存不够时也会这样。请先重新下载模型，"
                  L"仍不行可改选 0.6B 模型，或在「设置 → GPU 加速」里选「仅用 CPU」。";
        } else if (failStage == L"推理上下文") {
            msg = L"显存不足，模型放不进显卡。可关掉其它占用显卡的程序，或在「设置 → GPU 加速」里"
                  L"选「仅用 CPU」。";
        } else {
            msg = L"模型没能加载，请重新选一次模型；仍然失败可在「设置 → GPU 加速」里选「仅用 CPU」。";
        }

        std::wostringstream dbg;
        dbg << L"Civra model load failed: stage=" << failStage;
        if (mem.valid) {
            dbg << std::fixed << std::setprecision(1)
                << L" free=" << (double)mem.freeBytes / kGiB << L"GiB"
                << L" budget=" << (double)plan.budgetBytes / kGiB << L"GiB"
                << L" required=" << (double)used.requiredBytes / kGiB << L"GiB";
        }
        dbg << L" arch=" << Utf8ToWide(layout.arch) << L" attempts=" << attempts;
        OutputDebugStringW((dbg.str() + L"\n").c_str());

        if (err) *err = msg;
        return false;
    }

    // CPU 模式下保留「新模型加载成功才替换旧模型」的语义，选到坏文件时旧模型还在。
    Unload();
    impl_ = loaded;
    cfg_ = cfg;
    g_lastVramPlan = PlanText(used, layout,
                              dev ? GpuBackendLabel(BackendOfDevice(dev)) : L"CPU");
    if (!g_lastVramPlan.empty()) {
        OutputDebugStringW((L"Civra VRAM plan: " + g_lastVramPlan + L"\n").c_str());
    }
    return true;
}

void AsrEngine::Unload() {
    Impl* im = impl_;
    impl_ = nullptr;
    if (!im) return;
    if (im->mctx) mtmd_free(im->mctx);
    if (im->ctx) llama_free(im->ctx);
    if (im->model) llama_model_free(im->model);
    delete im;
}

void AsrEngine::SetSensitivity(int level) {
    sensitivity_ = (level < 0) ? 0 : (level > 2 ? 2 : level);
}

void AsrEngine::SetLanguage(int langIndex) {
    int n = 0;
    AsrLanguageTable(&n);
    language_ = (langIndex < 0) ? 0 : (langIndex > n ? 0 : langIndex);
}

// 用 Silero VAD 判断整段音频里是否存在人声。
// 返回 true 表示有人声（或 VAD 不可用，交给其它判据处理）。
bool AsrEngine::HasSpeech(const float* pcm, size_t n) {
    if (!impl_ || !impl_->has_vad || !pcm || n == 0) return true;
    SileroVad& vad = impl_->vad;

    vad.ResetState();
    if (!vad.Detect(pcm, n)) return true;

    const int np = vad.Count();
    const float* probs = vad.Probs();
    if (np <= 0 || probs == nullptr) return true;

    int hit = 0;
    float mx = 0.0f;
    for (int i = 0; i < np; ++i) {
        if (probs[i] > 0.5f) ++hit;
        if (probs[i] > mx) mx = probs[i];
    }
    // 要求既出现高置信度的人声帧，且人声帧占比不太低（排除偶发咔嗒声、键盘声）
    const SensitivityParams sp = GetSensitivityParams(sensitivity_);
    const double ratio = (double)hit / (double)np;
    return mx >= sp.sileroMaxProb && ratio >= sp.sileroRatio;
}

std::wstring AsrEngine::Transcribe(const float* pcm, size_t n, std::wstring* err) {
    return Transcribe(pcm, n, err, false);
}

std::wstring AsrEngine::Transcribe(const float* pcm, size_t n, std::wstring* err, bool rejectJunk,
                                   const std::function<void(const std::wstring&)>& onPartial) {
    if (err) err->clear();
    Impl* im = impl_;
    if (!im || !im->ctx || !im->mctx) {
        if (err) *err = L"模型尚未加载";
        return std::wstring();
    }
    if (!pcm || n == 0) return std::wstring();

    // 一次前向要把整段音频编码进上下文，限制单段长度（30s）避免显存溢出
    const size_t kMaxSamples = 30 * 16000;
    const size_t len = n > kMaxSamples ? kMaxSamples : n;

    // 实时链路：先用 Silero VAD 复核，明显不是人声就不必浪费 GPU 推理
    if (rejectJunk && !HasSpeech(pcm, len)) return std::wstring();

    // Qwen3-ASR 的输入格式：ChatML 包裹，音频由 mtmd 的标记位替换。
    // 指定语种时在 assistant 之后直接续写「language English」但不闭合本轮，
    // 相当于官方 qwen_asr 的 assistant 前缀（continue_final_message）：模型只续写
    // 正文，不再自己判定语种。不指定则结尾停在本轮起始处，由模型自动识别语种。
    std::string prompt =
        std::string("<|im_start|>system\nYou are a helpful assistant<|im_end|>\n"
                    "<|im_start|>user\n") + mtmd_default_marker() +
        "<|im_end|>\n<|im_start|>assistant\n";
    if (language_ > 0) {
        int langCount = 0;
        const AsrLanguageInfo* langs = AsrLanguageTable(&langCount);
        if (language_ <= langCount) {
            prompt += std::string("language ") + langs[language_ - 1].promptName;
        }
    }

    mtmd_input_text itext = {};
    itext.text = prompt.c_str();
    itext.text_len = prompt.size();
    itext.add_special = true;
    itext.parse_special = true;

    mtmd_bitmap* bitmap = mtmd_bitmap_init_from_audio(len, pcm);
    if (!bitmap) {
        if (err) *err = L"音频编码失败";
        return std::wstring();
    }

    mtmd_input_chunks* chunks = mtmd_input_chunks_init();
    if (!chunks) {
        mtmd_bitmap_free(bitmap);
        if (err) *err = L"内存不足";
        return std::wstring();
    }

    const mtmd_bitmap* bitmaps[1] = { bitmap };
    std::wstring text;
    float avgProb = 1.0f;
    bool noSpeech = false;

    do {
        if (mtmd_tokenize(im->mctx, chunks, &itext, bitmaps, 1) != 0) {
            if (err) *err = L"音频 token 化失败";
            break;
        }

        // 每段独立解码：清空 KV，避免上一段文本干扰
        llama_memory_clear(llama_get_memory(im->ctx), true);

        llama_pos n_past = 0;
        if (mtmd_helper_eval_chunks(im->mctx, im->ctx, chunks, 0, 0,
                                   (int32_t)im->nBatch, true, &n_past) != 0) {
            if (err) *err = L"识别失败（音频编码或前向计算出错）";
            break;
        }

        const llama_vocab* vocab = llama_model_get_vocab(im->model);
        const int n_vocab = llama_vocab_n_tokens(vocab);
        llama_sampler* smpl = llama_sampler_chain_init(llama_sampler_chain_default_params());
        llama_sampler_chain_add(smpl, llama_sampler_init_greedy());

        std::string raw;
        double probSum = 0.0;
        int probCnt = 0;
        const int kMaxTokens = 256;
        std::wstring lastPartial;

        for (int i = 0; i < kMaxTokens; ++i) {
            const llama_token id = llama_sampler_sample(smpl, im->ctx, -1);
            if (llama_vocab_is_eog(vocab, id)) break;

            if (probCnt < kMaxTokens) {
                const float p = SoftmaxProb(llama_get_logits_ith(im->ctx, -1), n_vocab, id);
                probSum += (double)p;
                ++probCnt;
            }

            char piece[256] = {};
            const int plen = llama_token_to_piece(vocab, id, piece, (int)sizeof(piece), 0, true);
            if (plen > 0) raw.append(piece, (size_t)plen);

            if (onPartial && plen > 0) {
                const ParsedAsr partial = ParseAsrOutput(DropIncompleteUtf8Tail(raw));
                if (!partial.noSpeech) {
                    std::wstring w = Utf8ToWide(partial.text);
                    size_t b = 0, e = w.size();
                    while (b < e && (w[b] == L' ' || w[b] == L'\t' || w[b] == L'\r' || w[b] == L'\n')) ++b;
                    while (e > b && (w[e - 1] == L' ' || w[e - 1] == L'\t' || w[e - 1] == L'\r' || w[e - 1] == L'\n')) --e;
                    w = w.substr(b, e - b);
                    if (!w.empty() && w != lastPartial) {
                        lastPartial = w;
                        onPartial(w);
                    }
                }
            }

            llama_batch batch = llama_batch_get_one(const_cast<llama_token*>(&id), 1);
            if (llama_decode(im->ctx, batch) != 0) break;
        }

        llama_sampler_free(smpl);
        avgProb = probCnt > 0 ? (float)(probSum / probCnt) : 0.0f;

        const ParsedAsr parsed = ParseAsrOutput(raw);
        noSpeech = parsed.noSpeech;
        text = Utf8ToWide(parsed.text);
    } while (false);

    mtmd_input_chunks_free(chunks);
    mtmd_bitmap_free(bitmap);

    // 明显不像语音（或解码置信度过低）：整段丢弃，绝不把幻听交给界面
    if (rejectJunk && (noSpeech || text.empty() || avgProb < TokenProbRejectThreshold()))
        return std::wstring();

    // 去掉首尾空白
    size_t b = 0, e = text.size();
    while (b < e && (text[b] == L' ' || text[b] == L'\t' || text[b] == L'\r' || text[b] == L'\n')) ++b;
    while (e > b && (text[e - 1] == L' ' || text[e - 1] == L'\t' || text[e - 1] == L'\r' || text[e - 1] == L'\n')) --e;
    return text.substr(b, e - b);
}

bool AsrEngine::DecodeToPcm16k(const std::wstring& input, std::vector<float>* pcm, std::wstring* err) {
    if (err) err->clear();
    if (pcm) pcm->clear();
    if (!pcm) return false;
    if (cfg_.ffmpegPath.empty()) {
        if (err) *err = L"未配置 ffmpeg";
        return false;
    }

    wchar_t tmpDir[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, tmpDir)) {
        if (err) *err = L"无法获取临时目录";
        return false;
    }
    wchar_t tmpFile[MAX_PATH] = {};
    if (!GetTempFileNameW(tmpDir, L"cvr", 0, tmpFile)) {
        if (err) *err = L"无法创建临时文件";
        return false;
    }

    std::wstring cmd = QuoteArg(cfg_.ffmpegPath) +
                       L" -y -hide_banner -loglevel error -i " + QuoteArg(input) +
                       L" -ar 16000 -ac 1 -f s16le -acodec pcm_s16le " + QuoteArg(tmpFile);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = NULL;
    si.hStdOutput = NULL;
    si.hStdError = NULL;
    PROCESS_INFORMATION pi = {};

    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    BOOL ok = CreateProcessW(NULL, cmdBuf.data(), NULL, NULL, FALSE,
                            CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    if (!ok) {
        DeleteFileW(tmpFile);
        if (err) *err = L"无法启动 ffmpeg";
        return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    std::string raw;
    const bool readOk = (code == 0) && ReadAllBytes(tmpFile, &raw);
    DeleteFileW(tmpFile);

    if (!readOk) {
        if (err) *err = L"音频解码失败（文件可能已损坏或格式不受支持）";
        return false;
    }

    const size_t n = raw.size() / sizeof(int16_t);
    pcm->resize(n);
    const int16_t* src = reinterpret_cast<const int16_t*>(raw.data());
    for (size_t i = 0; i < n; ++i) {
        (*pcm)[i] = (float)src[i] / 32768.0f;
    }
    return !pcm->empty();
}
