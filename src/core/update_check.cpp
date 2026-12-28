// update_check.cpp —— 联网版本校验实现（详见 update_check.h）
//
// 用 WinHTTP 而不是 WinRT/网络栈：进程是未打包的桌面程序，
// WinHTTP 不需要额外能力声明，也不依赖 XAML 线程/COM 公寓。
#include "update_check.h"

#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")

namespace update_check {
namespace {

// 服务器前面有 WAF（retinbox）：UA 不像浏览器、或缺少 Accept / Accept-Language 头时，
// 会直接返回 403「Request Blocked」验证页。因此这里完整模拟浏览器请求头，
// 只在 UA 末尾保留 CivraPro 标识。实测：仅 Mozilla 前缀的简化 UA 会被拦，完整头才放行。
const wchar_t* kUserAgent =
    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
    L"Chrome/131.0.0.0 Safari/537.36 CivraPro/1.0";

const wchar_t* kRequestHeaders =
    L"Accept: text/plain,text/html;q=0.9,*/*;q=0.8\r\n"
    L"Accept-Language: zh-CN,zh;q=0.9,en;q=0.8\r\n"
    L"Cache-Control: no-cache\r\n";

// 版本文件很小，超过这个长度说明拿到的不是版本文件，直接放弃
const size_t kMaxBodyBytes = 64 * 1024;

// "ProVersion" 可能的写法，按优先级尝试
const char* const kKeys[] = { "proversion", "pro_version", "pro-version", "pro version" };

bool DigitRun(const std::wstring& s, size_t* i, int* out)
{
    if (*i >= s.size() || s[*i] < L'0' || s[*i] > L'9') return false;
    long v = 0;
    while (*i < s.size() && s[*i] >= L'0' && s[*i] <= L'9')
    {
        v = v * 10 + (s[*i] - L'0');
        if (v > 999999) v = 999999;
        ++*i;
    }
    *out = (int)v;
    return true;
}

}  // namespace

bool ParseVersion(const std::wstring& text, int* major, int* minor, int* patch)
{
    int m = 0, n = 0, p = 0;
    size_t i = 0;
    // 允许前缀："v1.2.0"、"版本 1.2.0" —— 直接跳到第一个数字
    while (i < text.size() && !(text[i] >= L'0' && text[i] <= L'9')) ++i;
    if (!DigitRun(text, &i, &m)) return false;
    if (i < text.size() && text[i] == L'.')
    {
        ++i;
        if (!DigitRun(text, &i, &n)) n = 0;
    }
    if (i < text.size() && text[i] == L'.')
    {
        ++i;
        if (!DigitRun(text, &i, &p)) p = 0;
    }
    if (major) *major = m;
    if (minor) *minor = n;
    if (patch) *patch = p;
    return true;
}

bool ParseProVersion(const std::string& body, std::wstring* outVersion)
{
    if (body.empty()) return false;

    std::string lower(body);
    for (auto& c : lower) c = (char)std::tolower((unsigned char)c);

    size_t pos = std::string::npos;
    size_t keyLen = 0;
    for (const char* key : kKeys)
    {
        const size_t p = lower.find(key);
        if (p != std::string::npos)
        {
            pos = p;
            keyLen = std::strlen(key);
            break;
        }
    }
    if (pos == std::string::npos) return false;

    // 键名之后的第一段「数字 + 点」就是版本号；只扫描附近一小段，
    // 免得键名后面没有版本号时误取到文件里别处的数字。
    size_t i = pos + keyLen;
    const size_t limit = (std::min)(body.size(), i + 64);
    while (i < limit && !(body[i] >= '0' && body[i] <= '9')) ++i;
    if (i >= limit) return false;

    const size_t start = i;
    while (i < limit && ((body[i] >= '0' && body[i] <= '9') || body[i] == '.')) ++i;
    std::string num = body.substr(start, i - start);
    while (!num.empty() && num.back() == '.') num.pop_back();
    if (num.empty()) return false;

    // 版本号是纯 ASCII，直接按字节展开成宽字符
    const std::wstring wide(num.begin(), num.end());
    int a = 0, b = 0, c = 0;
    if (!ParseVersion(wide, &a, &b, &c)) return false;
    if (outVersion) *outVersion = wide;
    return true;
}

bool FetchText(const std::wstring& url, int timeoutMs, std::string* body, int* httpStatus)
{
    if (body) body->clear();
    if (httpStatus) *httpStatus = 0;
    if (url.empty()) return false;

    std::wstring u = url;
    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = (DWORD)-1;
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(u.c_str(), 0, 0, &uc)) return false;
    if (uc.dwHostNameLength == 0) return false;

    const bool https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path = uc.dwUrlPathLength ? std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength)
                                           : std::wstring(L"/");
    if (uc.dwExtraInfoLength)
        path += std::wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);

    // 自动代理（跟随系统代理设置）不可用时退回默认代理策略
    HINTERNET session = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
        session = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;

    bool ok = false;
    HINTERNET conn = NULL;
    HINTERNET req = NULL;

    do
    {
        if (timeoutMs > 0)
            WinHttpSetTimeouts(session, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

        conn = WinHttpConnect(session, host.c_str(), uc.nPort, 0);
        if (!conn) break;

        req = WinHttpOpenRequest(conn, L"GET", path.c_str(), NULL,
                                 WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 https ? WINHTTP_FLAG_SECURE : 0);
        if (!req) break;

        // 补上浏览器风格头（失败不致命，继续请求）
        WinHttpAddRequestHeaders(req, kRequestHeaders, (DWORD)-1,
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
            break;
        if (!WinHttpReceiveResponse(req, NULL)) break;

        DWORD status = 0, size = sizeof(status);
        if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                                 WINHTTP_NO_HEADER_INDEX))
            break;
        if (httpStatus) *httpStatus = (int)status;
        if (status != 200) break;

        std::string data;
        bool tooLarge = false;
        for (;;)
        {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
            if (data.size() + avail > kMaxBodyBytes) { tooLarge = true; break; }

            std::vector<char> buf(avail);
            DWORD read = 0;
            if (!WinHttpReadData(req, buf.data(), avail, &read) || read == 0) break;
            data.append(buf.data(), read);
        }
        if (tooLarge || data.empty()) break;

        if (body) *body = std::move(data);
        ok = true;
    } while (false);

    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return ok;
}

RemoteVersion Check(const std::wstring& url, int timeoutMs)
{
    RemoteVersion r;
    std::string body;
    if (!FetchText(url, timeoutMs, &body)) return r;
    if (!ParseProVersion(body, &r.text)) return r;
    if (!ParseVersion(r.text, &r.major, &r.minor, &r.patch)) return r;
    r.ok = true;
    return r;
}

bool IsNewer(const RemoteVersion& remote, int localMajor, int localMinor, int localPatch)
{
    if (!remote.ok) return false;
    if (remote.major != localMajor) return remote.major > localMajor;
    if (remote.minor != localMinor) return remote.minor > localMinor;
    return remote.patch > localPatch;
}

bool OpenUrl(const std::wstring& url)
{
    if (url.empty()) return false;
    const HINSTANCE r = ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return (INT_PTR)r > 32;
}

}  // namespace update_check
