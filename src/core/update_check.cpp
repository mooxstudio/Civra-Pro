// update_check.cpp —— GitHub Releases 版本检查、更新包下载与解压实现（详见 update_check.h）
//
// 用 WinHTTP 而不是 WinRT/网络栈：进程是未打包的桌面程序，
// WinHTTP 不需要额外能力声明，也不依赖 XAML 线程/COM 公寓。
#include "update_check.h"

#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "bcrypt.lib")

namespace update_check {
namespace {

// GitHub API 也接受浏览器风格的 User-Agent；末尾保留 CivraPro 标识便于识别来源
const wchar_t* kUserAgent =
    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
    L"Chrome/131.0.0.0 Safari/537.36 CivraPro/1.0";

const wchar_t* kBrowserHeaders =
    L"Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8\r\n"
    L"Accept-Language: zh-CN,zh;q=0.9,en;q=0.8\r\n"
    L"Cache-Control: no-cache\r\n";

const wchar_t* kGitHubApiHeaders =
    L"Accept: application/vnd.github+json\r\n"
    L"X-GitHub-Api-Version: 2022-11-28\r\n"
    L"Accept-Language: zh-CN,zh;q=0.9,en;q=0.8\r\n"
    L"Cache-Control: no-cache\r\n";

const wchar_t* kDownloadHeaders =
    L"Accept: application/octet-stream,*/*;q=0.8\r\n"
    L"Accept-Language: zh-CN,zh;q=0.9,en;q=0.8\r\n"
    L"Cache-Control: no-cache\r\n";

// 发行版 JSON / Atom / expanded_assets 页面都可能比较大，但仍要有上限
const size_t kMaxTextBytes = 2 * 1024 * 1024;

// ---------------------------------------------------------------- 小工具

std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring r((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &r[0], n);
    return r;
}

std::wstring Trim(const std::wstring& s)
{
    const wchar_t* ws = L" \t\r\n";
    const size_t b = s.find_first_not_of(ws);
    if (b == std::wstring::npos) return std::wstring();
    const size_t e = s.find_last_not_of(ws);
    return s.substr(b, e - b + 1);
}

std::wstring ToLower(std::wstring s)
{
    for (auto& c : s) c = (wchar_t)std::towlower(c);
    return s;
}

bool EqualsNoCase(const std::wstring& a, const std::wstring& b)
{
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::wstring JoinPath(const std::wstring& a, const std::wstring& b)
{
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

std::wstring ParentPath(const std::wstring& p)
{
    const size_t pos = p.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return std::wstring();
    if (pos == 0) return L"\\";
    return p.substr(0, pos);
}

bool FileExists(const std::wstring& p)
{
    if (p.empty()) return false;
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirExists(const std::wstring& p)
{
    if (p.empty()) return false;
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// ---------------------------------------------------------------- 版本号解析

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

bool MatchStageWord(const std::wstring& word, ReleaseStage* stage)
{
    if (word == L"alpha") { *stage = ReleaseStage::Alpha; return true; }
    if (word == L"beta")  { *stage = ReleaseStage::Beta;  return true; }
    if (word == L"rc")    { *stage = ReleaseStage::RC;    return true; }
    return false;
}

bool IsStageSeparator(wchar_t c)
{
    return c == L'-' || c == L'_' || c == L'.' || c == L' ' || c == L'\t';
}

// 从 start 起解析阶段后缀（-beta1 / Beta1 / rc2 等），无阶段时返回 false。
bool ParseStageSuffix(const std::wstring& s, size_t start, ReleaseStage* stage, int* number, size_t* end)
{
    size_t i = start;
    while (i < s.size() && IsStageSeparator(s[i])) ++i;
    if (i >= s.size()) return false;

    const size_t wordStart = i;
    while (i < s.size() && std::iswalpha(s[i])) ++i;
    if (i == wordStart) return false;

    std::wstring word;
    for (size_t k = wordStart; k < i; ++k)
        word.push_back((wchar_t)std::towlower(s[k]));
    ReleaseStage st;
    if (!MatchStageWord(word, &st)) return false;

    size_t j = i;
    while (j < s.size() && IsStageSeparator(s[j])) ++j;
    int num = 0;
    if (j < s.size() && s[j] >= L'0' && s[j] <= L'9')
    {
        long v = 0;
        while (j < s.size() && s[j] >= L'0' && s[j] <= L'9')
        {
            v = v * 10 + (s[j] - L'0');
            if (v > 999999) v = 999999;
            ++j;
        }
        num = (int)v;
    }
    else
    {
        j = i;  // 没有阶段编号时不要吞掉后面的分隔符
    }
    if (stage) *stage = st;
    if (number) *number = num;
    if (end) *end = j;
    return true;
}

// ---------------------------------------------------------------- HTTP 文本请求

struct HttpUrlParts
{
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = 0;
    bool https = false;
};

bool ParseHttpUrl(const std::wstring& url, HttpUrlParts* out)
{
    if (url.empty()) return false;
    std::wstring u = url;
    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = (DWORD)-1;
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(u.c_str(), 0, 0, &uc) || uc.dwHostNameLength == 0) return false;

    out->https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    out->host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out->path = uc.dwUrlPathLength ? std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength)
                                   : std::wstring(L"/");
    if (uc.dwExtraInfoLength)
        out->path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    out->port = uc.nPort;
    return true;
}

// 自动代理（跟随系统代理设置）不可用时退回默认代理策略
HINTERNET OpenHttpSession()
{
    HINTERNET session = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
        session = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    return session;
}

bool HttpGetText(const std::wstring& url, const wchar_t* headers, int timeoutMs,
                 std::string* body, int* httpStatus)
{
    if (body) body->clear();
    if (httpStatus) *httpStatus = 0;
    HttpUrlParts urlParts;
    if (!ParseHttpUrl(url, &urlParts)) return false;

    HINTERNET session = OpenHttpSession();
    if (!session) return false;

    bool ok = false;
    HINTERNET conn = nullptr;
    HINTERNET req = nullptr;

    do
    {
        if (timeoutMs > 0)
            WinHttpSetTimeouts(session, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

        conn = WinHttpConnect(session, urlParts.host.c_str(), urlParts.port, 0);
        if (!conn) break;

        req = WinHttpOpenRequest(conn, L"GET", urlParts.path.c_str(), nullptr,
                                 WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 urlParts.https ? WINHTTP_FLAG_SECURE : 0);
        if (!req) break;

        // 跟随 GitHub 的跨域重定向（下载资源会跳到 release-assets.githubusercontent.com）
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));

        WinHttpAddRequestHeaders(req, headers && *headers ? headers : kBrowserHeaders,
                                 (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
            break;
        if (!WinHttpReceiveResponse(req, nullptr)) break;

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
            if (!WinHttpQueryDataAvailable(req, &avail)) break;
            if (avail == 0) break;
            if (data.size() + avail > kMaxTextBytes) { tooLarge = true; break; }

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

// ---------------------------------------------------------------- 极简 JSON 解析（GitHub API 响应）

struct JsonValue
{
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    long long number = 0;
    std::wstring string;
    std::vector<JsonValue> array;
    std::vector<std::pair<std::wstring, JsonValue>> object;

    const JsonValue* Find(const wchar_t* key) const
    {
        if (type != Type::Object) return nullptr;
        for (const auto& kv : object)
            if (kv.first == key) return &kv.second;
        return nullptr;
    }
};

void AppendUtf8CodePoint(std::string& out, unsigned int cp)
{
    if (cp <= 0x7F)
    {
        out.push_back((char)cp);
    }
    else if (cp <= 0x7FF)
    {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
    else if (cp <= 0xFFFF)
    {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
    else
    {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

class JsonParser
{
public:
    explicit JsonParser(const std::string& s) : s_(s) {}

    bool Parse(JsonValue* out)
    {
        SkipWs();
        if (!ParseValue(out, 0)) return false;
        SkipWs();
        return pos_ == s_.size();
    }

private:
    static constexpr int kMaxDepth = 64;
    const std::string& s_;
    size_t pos_ = 0;

    void SkipWs()
    {
        while (pos_ < s_.size())
        {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    bool ParseValue(JsonValue* out, int depth)
    {
        if (depth > kMaxDepth) return false;
        SkipWs();
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '{') return ParseObject(out, depth);
        if (c == '[') return ParseArray(out, depth);
        if (c == '"')
        {
            out->type = JsonValue::Type::String;
            return ParseString(&out->string);
        }
        if (c == 't' && s_.compare(pos_, 4, "true") == 0)
        {
            pos_ += 4;
            out->type = JsonValue::Type::Bool;
            return true;
        }
        if (c == 'f' && s_.compare(pos_, 5, "false") == 0)
        {
            pos_ += 5;
            out->type = JsonValue::Type::Bool;
            return true;
        }
        if (c == 'n' && s_.compare(pos_, 4, "null") == 0)
        {
            pos_ += 4;
            out->type = JsonValue::Type::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(out);
        return false;
    }

    bool ReadHex4(unsigned int* out)
    {
        if (pos_ + 4 > s_.size()) return false;
        unsigned int v = 0;
        for (int i = 0; i < 4; ++i)
        {
            const char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (unsigned int)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (unsigned int)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (unsigned int)(c - 'A' + 10);
            else return false;
        }
        *out = v;
        return true;
    }

    bool ParseString(std::wstring* out)
    {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        std::string raw;
        while (pos_ < s_.size())
        {
            const unsigned char c = (unsigned char)s_[pos_++];
            if (c == '"')
            {
                *out = Utf8ToWide(raw);
                return true;
            }
            if (c < 0x20) return false;
            if (c != '\\')
            {
                raw.push_back((char)c);
                continue;
            }
            if (pos_ >= s_.size()) return false;
            const char e = s_[pos_++];
            switch (e)
            {
            case '"':  raw.push_back('"'); break;
            case '\\': raw.push_back('\\'); break;
            case '/':  raw.push_back('/'); break;
            case 'b':  raw.push_back('\b'); break;
            case 'f':  raw.push_back('\f'); break;
            case 'n':  raw.push_back('\n'); break;
            case 'r':  raw.push_back('\r'); break;
            case 't':  raw.push_back('\t'); break;
            case 'u':
            {
                unsigned int u = 0;
                if (!ReadHex4(&u)) return false;
                unsigned int cp = u;
                if (u >= 0xD800 && u <= 0xDBFF)
                {
                    if (pos_ + 6 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u')
                    {
                        const size_t save = pos_;
                        pos_ += 2;
                        unsigned int lo = 0;
                        if (ReadHex4(&lo) && lo >= 0xDC00 && lo <= 0xDFFF)
                        {
                            cp = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                        }
                        else
                        {
                            pos_ = save;
                            cp = 0xFFFD;
                        }
                    }
                    else
                    {
                        cp = 0xFFFD;
                    }
                }
                else if (u >= 0xDC00 && u <= 0xDFFF)
                {
                    cp = 0xFFFD;
                }
                AppendUtf8CodePoint(raw, cp);
                break;
            }
            default:
                return false;
            }
        }
        return false;
    }

    bool ParseNumber(JsonValue* out)
    {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        const size_t digitsStart = pos_;
        while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        if (pos_ == digitsStart) return false;
        bool isInt = true;
        if (pos_ < s_.size() && s_[pos_] == '.')
        {
            isInt = false;
            ++pos_;
            const size_t f = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            if (pos_ == f) return false;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E'))
        {
            isInt = false;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            const size_t e = pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            if (pos_ == e) return false;
        }
        const std::string num = s_.substr(start, pos_ - start);
        out->type = JsonValue::Type::Number;
        if (isInt) out->number = _strtoi64(num.c_str(), nullptr, 10);
        else out->number = (long long)std::strtod(num.c_str(), nullptr);
        return true;
    }

    bool ParseArray(JsonValue* out, int depth)
    {
        ++pos_;
        out->type = JsonValue::Type::Array;
        out->array.clear();
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ']')
        {
            ++pos_;
            return true;
        }
        for (;;)
        {
            JsonValue item;
            if (!ParseValue(&item, depth + 1)) return false;
            out->array.push_back(std::move(item));
            SkipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ',') { ++pos_; continue; }
            if (s_[pos_] == ']') { ++pos_; return true; }
            return false;
        }
    }

    bool ParseObject(JsonValue* out, int depth)
    {
        ++pos_;
        out->type = JsonValue::Type::Object;
        out->object.clear();
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == '}')
        {
            ++pos_;
            return true;
        }
        for (;;)
        {
            SkipWs();
            std::wstring key;
            if (!ParseString(&key)) return false;
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            JsonValue val;
            if (!ParseValue(&val, depth + 1)) return false;
            out->object.emplace_back(std::move(key), std::move(val));
            SkipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ',') { ++pos_; continue; }
            if (s_[pos_] == '}') { ++pos_; return true; }
            return false;
        }
    }
};

// ---------------------------------------------------------------- 更新包识别

bool IsUpdateZipName(const std::wstring& name)
{
    const std::wstring n = ToLower(name);
    if (n.size() <= 4 || n.compare(n.size() - 4, 4, L".zip") != 0) return false;
    return n.find(L"update") != std::wstring::npos;
}

// 优先精确匹配 *-update.zip，其次任意带 update 的 zip
int UpdateAssetScore(const std::wstring& name)
{
    const std::wstring n = ToLower(name);
    if (n.size() >= 11 && n.compare(n.size() - 11, 11, L"-update.zip") == 0) return 2;
    if (IsUpdateZipName(n)) return 1;
    return 0;
}

// ---------------------------------------------------------------- HTML/XML 文本处理（备用渠道用）

std::wstring DecodeXmlEntities(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s[i] != L'&')
        {
            out.push_back(s[i]);
            continue;
        }
        const size_t semi = s.find(L';', i + 1);
        if (semi == std::wstring::npos || semi - i > 12)
        {
            out.push_back(s[i]);
            continue;
        }
        const std::wstring ent = s.substr(i + 1, semi - i - 1);
        const std::wstring lower = ToLower(ent);
        bool matched = true;
        if (lower == L"lt") out.push_back(L'<');
        else if (lower == L"gt") out.push_back(L'>');
        else if (lower == L"amp") out.push_back(L'&');
        else if (lower == L"quot") out.push_back(L'"');
        else if (lower == L"apos") out.push_back(L'\'');
        else if (lower == L"nbsp") out.push_back(L' ');
        else if (!ent.empty() && ent[0] == L'#')
        {
            unsigned int cp = 0;
            bool ok = false;
            if (ent.size() > 2 && (ent[1] == L'x' || ent[1] == L'X'))
            {
                wchar_t* endPtr = nullptr;
                cp = (unsigned int)wcstoul(ent.c_str() + 2, &endPtr, 16);
                ok = endPtr && *endPtr == L'\0' && cp != 0;
            }
            else if (ent.size() > 1)
            {
                wchar_t* endPtr = nullptr;
                cp = (unsigned int)wcstoul(ent.c_str() + 1, &endPtr, 10);
                ok = endPtr && *endPtr == L'\0' && cp != 0;
            }
            if (ok && cp <= 0x10FFFF)
            {
                if (cp <= 0xFFFF)
                {
                    out.push_back((wchar_t)cp);
                }
                else
                {
                    cp -= 0x10000;
                    out.push_back((wchar_t)(0xD800 + (cp >> 10)));
                    out.push_back((wchar_t)(0xDC00 + (cp & 0x3FF)));
                }
            }
            else
            {
                matched = false;
            }
        }
        else
        {
            matched = false;
        }
        if (matched) i = semi;
        else out.push_back(s[i]);
    }
    return out;
}

std::wstring HtmlToPlainText(const std::wstring& html)
{
    std::wstring out;
    out.reserve(html.size());
    const std::wstring lower = ToLower(html);
    size_t i = 0;
    while (i < html.size())
    {
        if (html[i] == L'<')
        {
            const size_t end = html.find(L'>', i + 1);
            if (end == std::wstring::npos) break;
            size_t p = i + 1;
            bool closing = false;
            if (p < end && html[p] == L'/')
            {
                closing = true;
                ++p;
            }
            const size_t nameStart = p;
            while (p < end && std::iswalpha(html[p])) ++p;
            const std::wstring tag = lower.substr(nameStart, p - nameStart);
            if (tag == L"br")
            {
                out += L"\r\n";
            }
            else if (closing && (tag == L"p" || tag == L"div" || tag == L"li" ||
                                 tag == L"h1" || tag == L"h2" || tag == L"h3" ||
                                 tag == L"h4" || tag == L"h5" || tag == L"h6" ||
                                 tag == L"tr" || tag == L"blockquote" || tag == L"pre"))
            {
                out += L"\r\n";
            }
            else if (!closing && tag == L"li")
            {
                out += L"• ";
            }
            i = end + 1;
            continue;
        }
        out.push_back(html[i++]);
    }

    std::wstring text = DecodeXmlEntities(out);
    // 规范换行：去掉每行首尾空白，丢掉空行，避免对话框里出现大片空隙
    std::wstring norm;
    size_t pos = 0;
    while (pos <= text.size())
    {
        size_t nl = text.find(L'\n', pos);
        if (nl == std::wstring::npos) nl = text.size();
        std::wstring line = Trim(text.substr(pos, nl - pos));
        if (!line.empty())
        {
            if (!norm.empty()) norm += L"\r\n";
            norm += line;
        }
        if (nl == text.size()) break;
        pos = nl + 1;
    }
    return norm;
}

bool ExtractXmlTag(const std::wstring& xml, const wchar_t* tag, size_t from,
                   std::wstring* out, size_t* after)
{
    const std::wstring open = std::wstring(L"<") + tag;
    size_t p = from;
    while ((p = xml.find(open, p)) != std::wstring::npos)
    {
        const size_t afterOpen = p + open.size();
        if (afterOpen < xml.size() &&
            (xml[afterOpen] == L'>' || xml[afterOpen] == L'/' || std::iswspace(xml[afterOpen])))
            break;
        p = afterOpen;
    }
    if (p == std::wstring::npos) return false;
    const size_t gt = xml.find(L'>', p + open.size());
    if (gt == std::wstring::npos) return false;
    if (gt > p && xml[gt - 1] == L'/')
    {
        if (out) out->clear();
        if (after) *after = gt + 1;
        return true;
    }
    const std::wstring close = std::wstring(L"</") + tag + L">";
    const size_t e = xml.find(close, gt + 1);
    if (e == std::wstring::npos) return false;
    if (out) *out = xml.substr(gt + 1, e - (gt + 1));
    if (after) *after = e + close.size();
    return true;
}

std::wstring ExtractAttr(const std::wstring& tagText, const wchar_t* name)
{
    const std::wstring lower = ToLower(tagText);
    const std::wstring key = std::wstring(name) + L"=";
    size_t p = lower.find(key);
    if (p == std::wstring::npos) return L"";
    p += key.size();
    if (p < tagText.size() && (tagText[p] == L'"' || tagText[p] == L'\''))
    {
        const wchar_t q = tagText[p++];
        const size_t e = tagText.find(q, p);
        if (e == std::wstring::npos) return L"";
        return tagText.substr(p, e - p);
    }
    size_t e = p;
    while (e < tagText.size() && !std::iswspace(tagText[e]) && tagText[e] != L'>') ++e;
    return tagText.substr(p, e - p);
}

std::wstring UrlEncodePathSegment(const std::wstring& s)
{
    const std::string utf8 = [&]() {
        std::string out;
        if (s.empty()) return out;
        int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return out;
        out.resize((size_t)n);
        WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n, nullptr, nullptr);
        return out;
    }();
    static const wchar_t* hex = L"0123456789ABCDEF";
    std::wstring out;
    for (unsigned char c : utf8)
    {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~')
        {
            out.push_back((wchar_t)c);
        }
        else
        {
            out.push_back(L'%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

bool ParseAtomLatest(const std::string& xmlBytes, RemoteVersion* out)
{
    const std::wstring xml = Utf8ToWide(xmlBytes);
    const size_t es = xml.find(L"<entry");
    if (es == std::wstring::npos) return false;
    const size_t ee = xml.find(L"</entry>", es);
    if (ee == std::wstring::npos) return false;
    const std::wstring entry = xml.substr(es, ee - es);

    std::wstring titleRaw, contentRaw;
    ExtractXmlTag(entry, L"title", 0, &titleRaw, nullptr);
    ExtractXmlTag(entry, L"content", 0, &contentRaw, nullptr);

    std::wstring linkTag;
    const size_t lp = entry.find(L"<link");
    if (lp != std::wstring::npos)
    {
        const size_t gt = entry.find(L'>', lp);
        if (gt != std::wstring::npos) linkTag = entry.substr(lp, gt - lp + 1);
    }
    const std::wstring linkHref = DecodeXmlEntities(ExtractAttr(linkTag, L"href"));

    std::wstring tag = Trim(DecodeXmlEntities(titleRaw));
    if (tag.empty() && !linkHref.empty())
    {
        const size_t p = linkHref.find(L"/releases/tag/");
        if (p != std::wstring::npos) tag = linkHref.substr(p + 14);
    }
    if (tag.empty()) return false;

    int major = 0, minor = 0, patch = 0, stageNum = 0;
    ReleaseStage stage = ReleaseStage::Release;
    if (!ParseVersion(tag, &major, &minor, &patch, &stage, &stageNum)) return false;

    RemoteVersion r;
    r.tagName = tag;
    r.text = tag;
    r.major = major;
    r.minor = minor;
    r.patch = patch;
    r.stage = stage;
    r.stageNumber = stageNum;
    r.title = tag;
    r.notes = HtmlToPlainText(DecodeXmlEntities(contentRaw));
    r.htmlUrl = linkHref.empty() ? std::wstring(kReleasesPageUrl) : linkHref;
    r.ok = true;
    *out = std::move(r);
    return true;
}

bool FetchExpandedAssets(const std::wstring& tag, RemoteVersion* out)
{
    const std::wstring url = L"https://github.com/" + std::wstring(kGitHubRepo) +
                             L"/releases/expanded_assets/" + UrlEncodePathSegment(tag);
    std::string body;
    int status = 0;
    if (!HttpGetText(url, kBrowserHeaders, 8000, &body, &status)) return false;

    const std::wstring html = Utf8ToWide(body);
    const std::wstring lower = ToLower(html);
    int bestScore = 0;
    size_t pos = 0;
    while ((pos = lower.find(L"href=", pos)) != std::wstring::npos)
    {
        pos += 5;
        if (pos >= html.size()) break;
        const wchar_t quote = html[pos];
        if (quote != L'"' && quote != L'\'') continue;
        const size_t end = html.find(quote, pos + 1);
        if (end == std::wstring::npos) break;
        const std::wstring href = DecodeXmlEntities(html.substr(pos + 1, end - pos - 1));
        pos = end + 1;
        if (href.find(L"/releases/download/") == std::wstring::npos) continue;
        if (href.size() <= 4 || ToLower(href.substr(href.size() - 4)) != L".zip") continue;
        std::wstring full = href;
        if (full.compare(0, 4, L"http") != 0)
            full = std::wstring(L"https://github.com") + (full.empty() || full[0] == L'/' ? L"" : L"/") + full;
        const size_t slash = full.find_last_of(L'/');
        const std::wstring fileName = slash == std::wstring::npos ? full : full.substr(slash + 1);
        const int score = UpdateAssetScore(fileName);
        if (score <= 0) continue;
        ReleaseAsset a;
        a.name = fileName;
        a.downloadUrl = full;
        out->assets.push_back(a);
        if (score > bestScore)
        {
            bestScore = score;
            out->hasUpdateAsset = true;
            out->updateAsset = a;
        }
    }
    return true;
}

bool FetchFallbackRelease(RemoteVersion* out, bool* atomReachable)
{
    std::string body;
    int status = 0;
    const bool got = HttpGetText(kReleasesAtomUrl, kBrowserHeaders, 8000, &body, &status);
    if (got && atomReachable) *atomReachable = true;
    if (!got) return false;

    RemoteVersion r;
    if (!ParseAtomLatest(body, &r)) return false;
    FetchExpandedAssets(r.tagName, &r);
    if (r.htmlUrl.empty()) r.htmlUrl = kReleasesPageUrl;
    *out = std::move(r);
    return true;
}

// ---------------------------------------------------------------- 哈希 / 解压 / 目录

bool ComputeSha256Hex(const std::wstring& path, std::wstring* out)
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        return false;

    bool ok = false;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD objLen = 0, cb = 0, hashLen = 0;
    std::vector<UCHAR> obj;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &cb, 0) == 0 &&
        BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, (PUCHAR)&hashLen, sizeof(hashLen), &cb, 0) == 0 &&
        hashLen > 0)
    {
        obj.resize(objLen);
        if (BCryptCreateHash(alg, &hash, obj.empty() ? nullptr : obj.data(), objLen, nullptr, 0, 0) == 0)
        {
            HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (f != INVALID_HANDLE_VALUE)
            {
                std::vector<UCHAR> buf(256 * 1024);
                bool readOk = true;
                for (;;)
                {
                    DWORD got = 0;
                    if (!ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr))
                    {
                        readOk = false;
                        break;
                    }
                    if (got == 0) break;
                    if (BCryptHashData(hash, buf.data(), got, 0) != 0)
                    {
                        readOk = false;
                        break;
                    }
                }
                CloseHandle(f);
                if (readOk)
                {
                    std::vector<UCHAR> digest(hashLen);
                    if (BCryptFinishHash(hash, digest.data(), hashLen, 0) == 0)
                    {
                        static const wchar_t* hex = L"0123456789abcdef";
                        std::wstring s;
                        s.reserve(hashLen * 2);
                        for (UCHAR b : digest)
                        {
                            s.push_back(hex[b >> 4]);
                            s.push_back(hex[b & 0x0F]);
                        }
                        if (out) *out = s;
                        ok = true;
                    }
                }
            }
            BCryptDestroyHash(hash);
        }
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

void ScanForInstaller(const std::wstring& dir, int depth, std::wstring* best, int* bestScore)
{
    if (depth > 5) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(JoinPath(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring full = JoinPath(dir, name);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            ScanForInstaller(full, depth + 1, best, bestScore);
            continue;
        }
        const std::wstring lower = ToLower(name);
        if (lower.size() <= 4 || lower.compare(lower.size() - 4, 4, L".exe") != 0) continue;
        if (lower.find(L"civrasetup") == std::wstring::npos) continue;
        if (!FileExists(JoinPath(dir, L"payload.dat"))) continue;
        int score = 10;
        if (lower.find(L"-update.exe") != std::wstring::npos) score += 10;
        if (score > *bestScore)
        {
            *bestScore = score;
            *best = full;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

}  // namespace

// ---------------------------------------------------------------- 公开接口

bool ParseVersion(const std::wstring& text, int* major, int* minor, int* patch,
                  ReleaseStage* stage, int* stageNumber)
{
    int m = 0, n = 0, p = 0;
    size_t i = 0;
    // 允许前缀："v1.2.0"、"V1.2.0-beta2"、"版本 1.2.0" —— 直接跳到第一个数字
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

    ReleaseStage st = ReleaseStage::Release;
    int stNum = 0;
    ReleaseStage parsedStage;
    int parsedNum = 0;
    if (ParseStageSuffix(text, i, &parsedStage, &parsedNum, nullptr))
    {
        st = parsedStage;
        stNum = parsedNum;
    }

    if (major) *major = m;
    if (minor) *minor = n;
    if (patch) *patch = p;
    if (stage) *stage = st;
    if (stageNumber) *stageNumber = stNum;
    return true;
}

bool ParseProVersion(const std::string& body, std::wstring* outVersion)
{
    if (body.empty()) return false;

    std::string lower(body);
    for (auto& c : lower) c = (char)std::tolower((unsigned char)c);

    const char* const keys[] = { "proversion", "pro_version", "pro-version", "pro version" };
    size_t pos = std::string::npos;
    size_t keyLen = 0;
    for (const char* key : keys)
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

    size_t i = pos + keyLen;
    const size_t limit = (std::min)(body.size(), i + 64);
    while (i < limit && !(body[i] >= '0' && body[i] <= '9')) ++i;
    if (i >= limit) return false;

    const size_t start = i;
    while (i < limit && ((body[i] >= '0' && body[i] <= '9') || body[i] == '.')) ++i;
    while (i > start && body[i - 1] == '.') --i;
    if (i == start) return false;

    auto isAlpha = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    auto isSep = [](char c) { return c == '-' || c == '_' || c == '.' || c == ' ' || c == '\t'; };
    size_t j = i;
    while (j < limit && isSep(body[j])) ++j;
    if (j < limit && isAlpha(body[j]))
    {
        const size_t wordStart = j;
        while (j < limit && isAlpha(body[j])) ++j;
        std::string word;
        for (size_t k = wordStart; k < j; ++k)
            word.push_back((char)std::tolower((unsigned char)body[k]));
        if (word == "alpha" || word == "beta" || word == "rc")
        {
            size_t k = j;
            while (k < limit && isSep(body[k])) ++k;
            if (k < limit && body[k] >= '0' && body[k] <= '9')
            {
                while (k < limit && body[k] >= '0' && body[k] <= '9') ++k;
                i = k;
            }
            else
            {
                i = j;
            }
        }
    }
    if (i == start) return false;

    const std::string num = body.substr(start, i - start);
    const std::wstring wide(num.begin(), num.end());
    if (!ParseVersion(wide, nullptr, nullptr, nullptr)) return false;
    if (outVersion) *outVersion = wide;
    return true;
}

bool ParseReleaseJson(const std::string& json, RemoteVersion* out)
{
    if (!out) return false;

    JsonValue root;
    JsonParser parser(json);
    if (!parser.Parse(&root) || root.type != JsonValue::Type::Object) return false;

    std::wstring tagName, name, body, htmlUrl;
    if (const JsonValue* v = root.Find(L"tag_name"); v && v->type == JsonValue::Type::String)
        tagName = v->string;
    if (const JsonValue* v = root.Find(L"name"); v && v->type == JsonValue::Type::String)
        name = v->string;
    if (const JsonValue* v = root.Find(L"body"); v && v->type == JsonValue::Type::String)
        body = v->string;
    if (const JsonValue* v = root.Find(L"html_url"); v && v->type == JsonValue::Type::String)
        htmlUrl = v->string;

    std::wstring versionText = !tagName.empty() ? tagName : name;
    if (versionText.empty()) return false;

    int major = 0, minor = 0, patch = 0, stageNum = 0;
    ReleaseStage stage = ReleaseStage::Release;
    if (!ParseVersion(versionText, &major, &minor, &patch, &stage, &stageNum))
    {
        if (name.empty() || name == versionText) return false;
        if (!ParseVersion(name, &major, &minor, &patch, &stage, &stageNum)) return false;
        versionText = name;
    }

    RemoteVersion r;
    r.tagName = tagName.empty() ? versionText : tagName;
    r.text = versionText;
    r.major = major;
    r.minor = minor;
    r.patch = patch;
    r.stage = stage;
    r.stageNumber = stageNum;
    r.title = name.empty() ? versionText : name;
    r.notes = body;
    r.htmlUrl = htmlUrl;

    int bestScore = 0;
    if (const JsonValue* assets = root.Find(L"assets"); assets && assets->type == JsonValue::Type::Array)
    {
        for (const auto& item : assets->array)
        {
            if (item.type != JsonValue::Type::Object) continue;
            ReleaseAsset a;
            if (const JsonValue* v = item.Find(L"name"); v && v->type == JsonValue::Type::String)
                a.name = v->string;
            if (const JsonValue* v = item.Find(L"browser_download_url"); v && v->type == JsonValue::Type::String)
                a.downloadUrl = v->string;
            if (const JsonValue* v = item.Find(L"size"); v && v->type == JsonValue::Type::Number && v->number > 0)
                a.size = (unsigned long long)v->number;
            if (const JsonValue* v = item.Find(L"digest"); v && v->type == JsonValue::Type::String)
            {
                std::wstring d = ToLower(Trim(v->string));
                if (d.compare(0, 7, L"sha256:") == 0) d = d.substr(7);
                a.sha256 = d;
            }
            r.assets.push_back(a);
            const int score = UpdateAssetScore(a.name);
            if (score > bestScore && !a.downloadUrl.empty())
            {
                bestScore = score;
                r.hasUpdateAsset = true;
                r.updateAsset = a;
            }
        }
    }

    r.ok = true;
    *out = std::move(r);
    return true;
}

RemoteVersion Check(const std::wstring& url, int timeoutMs)
{
    RemoteVersion r;
    const std::wstring target = url.empty() ? std::wstring(kReleasesLatestApiUrl) : url;
    const bool isGitHubLatest = (target == kReleasesLatestApiUrl);

    std::string body;
    int status = 0;
    const bool got = HttpGetText(target, isGitHubLatest ? kGitHubApiHeaders : kBrowserHeaders,
                                 timeoutMs, &body, &status);
    r.httpStatus = status;
    if (got)
    {
        r.reachable = true;
        if (ParseReleaseJson(body, &r))
        {
            r.reachable = true;
            r.httpStatus = status;
            return r;
        }
    }

    // GitHub API 被限流/拦截时的备用渠道：Releases Atom + expanded_assets 页面
    if (isGitHubLatest)
    {
        RemoteVersion fb;
        bool atomReachable = false;
        if (FetchFallbackRelease(&fb, &atomReachable))
        {
            fb.httpStatus = r.httpStatus;
            fb.reachable = true;
            return fb;
        }
        if (atomReachable) r.reachable = true;
    }

    // 旧版文本协议兜底（兼容自定义地址返回 ProVersion 的场景）
    if (got)
    {
        std::wstring ver;
        if (ParseProVersion(body, &ver))
        {
            RemoteVersion lr;
            lr.text = ver;
            lr.tagName = ver;
            lr.title = ver;
            if (ParseVersion(ver, &lr.major, &lr.minor, &lr.patch, &lr.stage, &lr.stageNumber))
            {
                lr.ok = true;
                lr.reachable = true;
                lr.httpStatus = status;
                return lr;
            }
        }
    }
    return r;
}

bool IsNewer(const RemoteVersion& remote, int localMajor, int localMinor, int localPatch,
             const std::wstring& localStage)
{
    if (!remote.ok) return false;
    if (remote.major != localMajor) return remote.major > localMajor;
    if (remote.minor != localMinor) return remote.minor > localMinor;
    if (remote.patch != localPatch) return remote.patch > localPatch;

    // 三段数字相同：比较阶段。本地无阶段（正式版）优先级最高；
    // 远端无后缀（正式版）因此高于本地 1.0.0 Beta1。
    ReleaseStage localSt = ReleaseStage::Release;
    int localNum = 0;
    if (!localStage.empty())
        ParseStageSuffix(localStage, 0, &localSt, &localNum, nullptr);

    if (remote.stage != localSt) return (int)remote.stage > (int)localSt;
    return remote.stageNumber > localNum;
}

bool IsSameVersion(const RemoteVersion& remote, const std::wstring& versionText)
{
    if (!remote.ok || versionText.empty()) return false;
    int major = 0, minor = 0, patch = 0, stageNum = 0;
    ReleaseStage stage = ReleaseStage::Release;
    if (ParseVersion(versionText, &major, &minor, &patch, &stage, &stageNum))
    {
        return remote.major == major && remote.minor == minor && remote.patch == patch &&
               remote.stage == stage && remote.stageNumber == stageNum;
    }
    return EqualsNoCase(Trim(remote.text), Trim(versionText));
}

bool DownloadFile(const std::wstring& url, const std::wstring& destPath,
                  unsigned long long knownTotal, const DownloadProgress& progress,
                  std::wstring* error, int timeoutMs)
{
    auto fail = [error](const std::wstring& msg) {
        if (error) *error = msg;
        return false;
    };
    if (error) error->clear();
    if (url.empty() || destPath.empty()) return fail(L"下载地址无效");

    HttpUrlParts urlParts;
    if (!ParseHttpUrl(url, &urlParts)) return fail(L"下载地址无效");

    const std::wstring partPath = destPath + L".part";
    DeleteFileW(partPath.c_str());
    HANDLE file = CreateFileW(partPath.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return fail(L"无法创建更新包文件");

    HINTERNET session = OpenHttpSession();
    if (!session)
    {
        CloseHandle(file);
        DeleteFileW(partPath.c_str());
        return fail(L"无法初始化网络连接");
    }
    if (timeoutMs > 0)
    {
        const int recvTimeout = timeoutMs < 30000 ? 30000 : timeoutMs;
        WinHttpSetTimeouts(session, timeoutMs, timeoutMs, timeoutMs, recvTimeout);
    }

    HINTERNET conn = nullptr;
    HINTERNET req = nullptr;
    bool success = false;
    bool cancelled = false;
    std::wstring failMsg;

    do
    {
        conn = WinHttpConnect(session, urlParts.host.c_str(), urlParts.port, 0);
        if (!conn) { failMsg = L"无法连接到更新服务器"; break; }

        req = WinHttpOpenRequest(conn, L"GET", urlParts.path.c_str(), nullptr,
                                 WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 urlParts.https ? WINHTTP_FLAG_SECURE : 0);
        if (!req) { failMsg = L"无法连接到更新服务器"; break; }

        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
        WinHttpAddRequestHeaders(req, kDownloadHeaders, (DWORD)-1,
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
        {
            failMsg = L"无法连接到更新服务器";
            break;
        }
        if (!WinHttpReceiveResponse(req, nullptr))
        {
            failMsg = L"无法连接到更新服务器";
            break;
        }

        DWORD status = 0, statusSize = sizeof(status);
        if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                                 WINHTTP_NO_HEADER_INDEX))
        {
            failMsg = L"无法连接到更新服务器";
            break;
        }
        if (status != 200)
        {
            failMsg = L"下载更新包失败 (HTTP " + std::to_wstring(status) + L")";
            break;
        }

        unsigned long long total = 0;
        wchar_t lenBuf[64] = {};
        DWORD lenSize = sizeof(lenBuf);
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                lenBuf, &lenSize, WINHTTP_NO_HEADER_INDEX))
        {
            lenBuf[63] = L'\0';
            total = _wcstoui64(lenBuf, nullptr, 10);
        }
        else
        {
            unsigned long long contentLength64 = 0;
            DWORD size64 = sizeof(contentLength64);
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER64,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &contentLength64, &size64,
                                    WINHTTP_NO_HEADER_INDEX))
                total = contentLength64;
        }
        if (total == 0) total = knownTotal;

        if (progress && !progress(0, total))
        {
            cancelled = true;
            break;
        }

        unsigned long long downloaded = 0;
        unsigned long long lastTick = GetTickCount64();
        std::vector<char> buf(64 * 1024);
        bool readError = false;
        for (;;)
        {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(req, &avail))
            {
                readError = true;
                break;
            }
            if (avail == 0) break;

            const DWORD want = avail > buf.size() ? (DWORD)buf.size() : avail;
            DWORD got = 0;
            if (!WinHttpReadData(req, buf.data(), want, &got) || got == 0)
            {
                readError = true;
                break;
            }
            DWORD written = 0;
            if (!WriteFile(file, buf.data(), got, &written, nullptr) || written != got)
            {
                failMsg = L"无法写入更新包文件";
                readError = true;
                break;
            }
            downloaded += got;

            const unsigned long long now = GetTickCount64();
            if (progress && now - lastTick >= 100)
            {
                lastTick = now;
                if (!progress(downloaded, total))
                {
                    cancelled = true;
                    break;
                }
            }
        }
        if (cancelled || !failMsg.empty()) break;

        const bool incomplete = (total > 0 && downloaded < total) ||
                                (readError && !(total > 0 && downloaded == total));
        if (incomplete)
        {
            failMsg = L"下载不完整，请重试。";
            break;
        }
        if (downloaded == 0)
        {
            failMsg = L"下载更新包失败（文件为空）";
            break;
        }
        if (progress) progress(downloaded, total > 0 ? total : downloaded);
        success = true;
    } while (false);

    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    CloseHandle(file);

    if (!success)
    {
        DeleteFileW(partPath.c_str());
        if (cancelled) return fail(L"已取消更新。");
        return fail(failMsg.empty() ? L"下载更新包失败" : failMsg);
    }

    if (!MoveFileExW(partPath.c_str(), destPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DeleteFileW(partPath.c_str());
        return fail(L"无法保存更新包文件");
    }
    if (error) error->clear();
    return true;
}

bool VerifyFileSha256(const std::wstring& path, const std::wstring& expectedHex)
{
    std::wstring expected = Trim(expectedHex);
    if (expected.empty()) return true;
    const std::wstring lower = ToLower(expected);
    if (lower.compare(0, 7, L"sha256:") == 0) expected = lower.substr(7);
    std::wstring actual;
    if (!ComputeSha256Hex(path, &actual)) return false;
    return EqualsNoCase(actual, expected);
}

bool EnsureDir(const std::wstring& dir)
{
    if (dir.empty()) return false;
    const DWORD a = GetFileAttributesW(dir.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;

    const std::wstring parent = ParentPath(dir);
    if (!parent.empty() && parent != dir)
    {
        const DWORD pa = GetFileAttributesW(parent.c_str());
        if (pa == INVALID_FILE_ATTRIBUTES && !EnsureDir(parent)) return false;
    }
    if (CreateDirectoryW(dir.c_str(), nullptr)) return true;
    const DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS)
    {
        const DWORD na = GetFileAttributesW(dir.c_str());
        return na != INVALID_FILE_ATTRIBUTES && (na & FILE_ATTRIBUTE_DIRECTORY);
    }
    return false;
}

bool RemoveDirTree(const std::wstring& dir)
{
    if (dir.empty()) return true;
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return true;

    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY))
    {
        SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(dir.c_str())) return true;
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    }

    bool ok = true;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT)
    {
        SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!RemoveDirectoryW(dir.c_str()))
        {
            const DWORD e = GetLastError();
            if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) ok = false;
        }
        return ok;
    }

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(JoinPath(dir, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring full = JoinPath(dir, name);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                if (!RemoveDirTree(full)) ok = false;
            }
            else
            {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                if (!DeleteFileW(full.c_str()))
                {
                    const DWORD e = GetLastError();
                    if (e != ERROR_FILE_NOT_FOUND) ok = false;
                }
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!RemoveDirectoryW(dir.c_str()))
    {
        const DWORD e = GetLastError();
        if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) ok = false;
    }
    return ok;
}

bool ExtractZip(const std::wstring& zipPath, const std::wstring& destDir, std::wstring* error)
{
    if (error) error->clear();
    if (zipPath.empty() || !FileExists(zipPath))
    {
        if (error) *error = L"找不到更新包文件";
        return false;
    }
    if (!EnsureDir(destDir))
    {
        if (error) *error = L"无法创建解压目录";
        return false;
    }

    wchar_t sysDir[MAX_PATH] = {};
    std::wstring tarPath;
    if (GetSystemDirectoryW(sysDir, MAX_PATH) > 0)
    {
        tarPath = JoinPath(sysDir, L"tar.exe");
        if (!FileExists(tarPath)) tarPath.clear();
    }
    if (tarPath.empty())
    {
        wchar_t found[MAX_PATH] = {};
        if (SearchPathW(nullptr, L"tar.exe", nullptr, MAX_PATH, found, nullptr) > 0)
            tarPath = found;
    }
    if (tarPath.empty())
    {
        if (error) *error = L"找不到系统解压工具 tar.exe";
        return false;
    }

    const std::wstring cmd = L"\"" + tarPath + L"\" -xf \"" + zipPath + L"\" -C \"" + destDir + L"\"";
    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    std::vector<wchar_t> mutableCmd(cmd.begin(), cmd.end());
    mutableCmd.push_back(L'\0');
    if (!CreateProcessW(tarPath.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
    {
        if (error) *error = L"无法启动解压程序";
        return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exitCode != 0)
    {
        if (error) *error = L"解压更新包失败 (退出码 " + std::to_wstring(exitCode) + L")";
        return false;
    }
    return true;
}

bool FindUpdateInstaller(const std::wstring& extractDir, std::wstring* setupExe)
{
    if (setupExe) setupExe->clear();
    if (extractDir.empty() || !DirExists(extractDir)) return false;
    std::wstring best;
    int bestScore = 0;
    ScanForInstaller(extractDir, 0, &best, &bestScore);
    if (best.empty()) return false;
    if (setupExe) *setupExe = best;
    return true;
}

bool RunInstaller(const std::wstring& setupExe, const std::wstring& args, std::wstring* error)
{
    if (error) error->clear();
    if (setupExe.empty() || !FileExists(setupExe))
    {
        if (error) *error = L"找不到更新安装程序";
        return false;
    }
    const std::wstring dir = ParentPath(setupExe);
    SHELLEXECUTEINFOW sei;
    ZeroMemory(&sei, sizeof(sei));
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"runas";
    sei.lpFile = setupExe.c_str();
    sei.lpParameters = args.empty() ? nullptr : args.c_str();
    sei.lpDirectory = dir.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei))
    {
        const DWORD e = GetLastError();
        if (error)
        {
            if (e == ERROR_CANCELLED) *error = L"已取消管理员授权，未开始安装。";
            else *error = L"无法启动安装程序 (错误码 " + std::to_wstring(e) + L")";
        }
        return false;
    }
    if (sei.hProcess) CloseHandle(sei.hProcess);
    return true;
}

bool OpenUrl(const std::wstring& url)
{
    if (url.empty()) return false;
    const HINSTANCE r = ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return (INT_PTR)r > 32;
}

}  // namespace update_check
