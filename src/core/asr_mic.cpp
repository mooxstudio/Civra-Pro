#include "asr_mic.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "propsys.lib")

namespace {

const int kTargetRate = 16000;

std::wstring DeviceFriendlyName(IMMDevice* dev) {
    std::wstring name;
    IPropertyStore* store = nullptr;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
            name = pv.pwszVal;
        }
        PropVariantClear(&pv);
        store->Release();
    }
    if (name.empty()) name = L"音频输入设备";
    return name;
}

}  // namespace

std::vector<MicDevice> MicListDevices() {
    std::vector<MicDevice> out;

    HRESULT hrInit = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    const bool owned = (hrInit == S_OK);   // 只有 S_OK 表示由本函数初始化，才配对 CoUninitialize；S_FALSE/RPC_E_CHANGED_MODE 都表示线程已初始化，不应再反初始化

    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), (void**)&en)) && en) {
        IMMDeviceCollection* col = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
            UINT count = 0;
            col->GetCount(&count);
            for (UINT i = 0; i < count; ++i) {
                IMMDevice* d = nullptr;
                if (FAILED(col->Item(i, &d)) || !d) continue;
                MicDevice md;
                md.index = (int)i;
                md.name = DeviceFriendlyName(d);
                out.push_back(md);
                d->Release();
            }
            col->Release();
        }
        en->Release();
    }

    if (owned) CoUninitialize();
    return out;
}

int MicDefaultDeviceIndex() {
    HRESULT hrInit = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    const bool owned = (hrInit == S_OK);   // 只有 S_OK 表示由本函数初始化，才配对 CoUninitialize；S_FALSE/RPC_E_CHANGED_MODE 都表示线程已初始化，不应再反初始化

    int result = -1;
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), (void**)&en)) && en) {
        IMMDevice* def = nullptr;
        LPWSTR defId = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eConsole, &def)) && def &&
            SUCCEEDED(def->GetId(&defId)) && defId) {
            IMMDeviceCollection* col = nullptr;
            if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
                UINT count = 0;
                col->GetCount(&count);
                for (UINT i = 0; i < count; ++i) {
                    IMMDevice* d = nullptr;
                    if (FAILED(col->Item(i, &d)) || !d) continue;
                    LPWSTR id = nullptr;
                    if (SUCCEEDED(d->GetId(&id)) && id) {
                        if (wcscmp(id, defId) == 0) result = (int)i;
                        CoTaskMemFree(id);
                    }
                    d->Release();
                    if (result >= 0) break;
                }
                col->Release();
            }
            CoTaskMemFree(defId);
        }
        if (def) def->Release();
        en->Release();
    }
    if (owned) CoUninitialize();
    return result;
}

MicCapture::~MicCapture() {
    Stop();
}

void MicCapture::Reset() {
    if (capture_) { capture_->Release(); capture_ = nullptr; }
    if (client_) { client_->Release(); client_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
    if (enumerator_) { enumerator_->Release(); enumerator_ = nullptr; }
    if (event_) { CloseHandle((HANDLE)event_); event_ = nullptr; }
    pending_.clear();
    resamplePos_ = 0.0;
    inRate_ = channels_ = bitsPerSample_ = 0;
    isFloat_ = false;
}

void MicCapture::Stop() {
    if (client_) client_->Stop();
    Reset();
    if (mixFormat_) {
        CoTaskMemFree(mixFormat_);
        mixFormat_ = nullptr;
    }
    if (comInited_) {
        CoUninitialize();
        comInited_ = false;
    }
}

bool MicCapture::Start(int deviceIndex, std::wstring* err) {
    Stop();

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (hr == S_OK) comInited_ = true;                       // 由本函数初始化，Stop 时配对 CoUninitialize
    else if (hr == S_FALSE || hr == RPC_E_CHANGED_MODE) comInited_ = false;  // 线程已初始化（同/异模式），沿用，不反初始化
    else {
        if (err) *err = L"COM 初始化失败";
        return false;
    }

    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), (void**)&enumerator_)) || !enumerator_) {
        if (err) *err = L"无法创建音频设备枚举器";
        Stop();
        return false;
    }

    if (deviceIndex < 0) {
        hr = enumerator_->GetDefaultAudioEndpoint(eCapture, eConsole, &device_);
    } else {
        IMMDeviceCollection* col = nullptr;
        hr = enumerator_->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col);
        if (SUCCEEDED(hr) && col) {
            hr = col->Item((UINT)deviceIndex, &device_);
            col->Release();
        }
    }
    if (FAILED(hr) || !device_) {
        if (err) *err = L"找不到指定录音设备";
        Stop();
        return false;
    }

    if (FAILED(device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void**)&client_)) || !client_) {
        if (err) *err = L"无法激活音频客户端";
        Stop();
        return false;
    }

    WAVEFORMATEX* fmt = nullptr;
    if (FAILED(client_->GetMixFormat(&fmt)) || !fmt) {
        if (err) *err = L"无法获取设备音频格式";
        Stop();
        return false;
    }
    mixFormat_ = reinterpret_cast<unsigned char*>(fmt);
    inRate_ = (int)fmt->nSamplesPerSec;
    channels_ = (int)fmt->nChannels;
    bitsPerSample_ = (int)fmt->wBitsPerSample;

    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        isFloat_ = true;
    } else if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        isFloat_ = (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    }

    event_ = (void*)CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!event_) {
        if (err) *err = L"无法创建音频事件";
        Stop();
        return false;
    }

    // 100ns 单位，200ms 缓冲，降低丢帧概率
    const REFERENCE_TIME bufDur = 2000000;
    hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                             bufDur, 0, fmt, NULL);
    if (FAILED(hr)) {
        if (err) *err = L"音频初始化失败（设备可能被独占）";
        Stop();
        return false;
    }
    client_->SetEventHandle((HANDLE)event_);

    if (FAILED(client_->GetService(__uuidof(IAudioCaptureClient), (void**)&capture_)) || !capture_) {
        if (err) *err = L"无法获取采集接口";
        Stop();
        return false;
    }
    if (FAILED(client_->Start())) {
        if (err) *err = L"无法开始录音";
        Stop();
        return false;
    }
    return true;
}

void MicCapture::Pump(int waitMs) {
    if (!capture_ || !client_) return;

    if (waitMs > 0) WaitForSingleObject((HANDLE)event_, (DWORD)waitMs);

    std::vector<float> mono;
    UINT32 packet = 0;
    while (SUCCEEDED(capture_->GetNextPacketSize(&packet)) && packet > 0) {
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        if (FAILED(capture_->GetBuffer(&data, &frames, &flags, NULL, NULL)) || frames == 0) break;

        mono.assign(frames, 0.0f);
        if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data) {
            const bool isFloatData = isFloat_ || bitsPerSample_ == 32;
            if (isFloatData) {
                const float* src = reinterpret_cast<const float*>(data);
                for (UINT32 i = 0; i < frames; ++i) {
                    float sum = 0.0f;
                    for (int c = 0; c < channels_; ++c) sum += src[i * channels_ + c];
                    mono[i] = sum / (float)channels_;
                }
            } else {
                const int16_t* src = reinterpret_cast<const int16_t*>(data);
                for (UINT32 i = 0; i < frames; ++i) {
                    float sum = 0.0f;
                    for (int c = 0; c < channels_; ++c) sum += (float)src[i * channels_ + c] / 32768.0f;
                    mono[i] = sum / (float)channels_;
                }
            }
        }

        capture_->ReleaseBuffer(frames);

        if (inRate_ == kTargetRate) {
            pending_.insert(pending_.end(), mono.begin(), mono.end());
        } else if (inRate_ > 0) {
            const double step = (double)inRate_ / (double)kTargetRate;
            const size_t n = mono.size();
            while (resamplePos_ < (double)n) {
                const size_t i0 = (size_t)resamplePos_;
                const size_t i1 = (i0 + 1 < n) ? (i0 + 1) : (n - 1);
                const float frac = (float)(resamplePos_ - (double)i0);
                pending_.push_back(mono[i0] * (1.0f - frac) + mono[i1] * frac);
                resamplePos_ += step;
            }
            resamplePos_ -= (double)n;
        }
    }
}

void MicCapture::Flush() {
    if (!capture_ || !client_) return;
    pending_.clear();
    Pump(0);          // 把驱动侧积压全部取出来
    pending_.clear();
}

size_t MicCapture::Read(float* out, size_t maxSamples) {
    if (!capture_ || !out || maxSamples == 0) return 0;
    if (pending_.empty()) Pump(30);
    const size_t n = (pending_.size() < maxSamples) ? pending_.size() : maxSamples;
    if (n == 0) return 0;
    memcpy(out, pending_.data(), n * sizeof(float));
    pending_.erase(pending_.begin(), pending_.begin() + (std::ptrdiff_t)n);
    return n;
}
