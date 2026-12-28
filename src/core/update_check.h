#pragma once
//
// update_check.h —— 联网版本校验（只读，可失败即忽略）
//
// 设计约束（保证不影响现有识别服务）：
//   * 只发起一次 HTTPS GET，不加载任何库、不碰 asr_service / 模型 / 音频链路；
//   * 无网络、超时、服务器不可达、正文里没有 ProVersion 时一律视为「无更新」；
//   * 所有函数都是同步的，线程与界面更新由调用方（MainWindow）自己安排。
//

#include <string>

namespace update_check {

// 远端版本
struct RemoteVersion {
    bool ok = false;        // 是否成功取到并解析出 ProVersion
    std::wstring text;      // 版本号原文，如 L"1.2.0"
    int major = 0;
    int minor = 0;
    int patch = 0;
};

// 版本号文本 -> 三段数字：L"1.2.0" / L"v1.2" / L"1.2.0 Beta" 均可
bool ParseVersion(const std::wstring& text, int* major, int* minor, int* patch);

// 从服务器正文里提取 "ProVersion" 后面的版本号。
// 兼容 ProVersion=1.2.0 / ProVersion: 1.2.0 / "ProVersion": "1.2.0" 等写法。
bool ParseProVersion(const std::string& body, std::wstring* outVersion);

// 同步 GET 一个 http/https 地址，成功（HTTP 200）时带回正文。
// httpStatus 非空时带回服务器返回的状态码（0 表示连请求都没发出去），便于区分
// 「没网」和「被服务器/WAF 拒绝」。
bool FetchText(const std::wstring& url, int timeoutMs, std::string* body, int* httpStatus = nullptr);

// 检查一次：取正文 + 解析 ProVersion
RemoteVersion Check(const std::wstring& url, int timeoutMs);

// 远端是否比本地新（local 传 APP_VERSION_MAJOR/MINOR/PATCH）
bool IsNewer(const RemoteVersion& remote, int localMajor, int localMinor, int localPatch);

// 用系统默认浏览器打开网址；失败返回 false
bool OpenUrl(const std::wstring& url);

}  // namespace update_check
