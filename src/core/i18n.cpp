// i18n.cpp —— 语言库加载与查表实现（详见 i18n.h）
#include "i18n.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <map>
#include <vector>

namespace i18n {
namespace {

struct Entry {
    std::wstring key;
    std::wstring val;
};

std::map<std::wstring, std::wstring> g_map;   // 精确查表
std::vector<Entry> g_frag;                    // 片段替换用（按 key 长度降序）
Lang g_lang = ZH_CN;

std::wstring Trim(const std::wstring& s) {
    const wchar_t* ws = L" \t\r\n";
    const size_t b = s.find_first_not_of(ws);
    if (b == std::wstring::npos) return std::wstring();
    const size_t e = s.find_last_not_of(ws);
    return s.substr(b, e - b + 1);
}

// 读取整个文件（UTF-8），失败返回 false
bool ReadAll(const std::wstring& path, std::string* out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(h, &size)) { CloseHandle(h); return false; }
    out->clear();
    if (size.QuadPart > 0) {
        out->resize((size_t)size.QuadPart);
        DWORD got = 0;
        const BOOL ok = ReadFile(h, &(*out)[0], (DWORD)out->size(), &got, NULL);
        CloseHandle(h);
        if (!ok) return false;
        out->resize(got);
    } else {
        CloseHandle(h);
    }
    return true;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0);
    if (n <= 0) return std::wstring();
    std::wstring r((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &r[0], n);
    return r;
}

// 把 \n / \r\n 这类转义还原成真实换行，其余字符原样保留
std::wstring Unescape(const std::wstring& s) {
    std::wstring r;
    r.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'\\' && i + 1 < s.size()) {
            const wchar_t c = s[i + 1];
            if (c == L'n') { r.push_back(L'\r'); r.push_back(L'\n'); ++i; continue; }
            if (c == L'\\') { r.push_back(L'\\'); ++i; continue; }
        }
        r.push_back(s[i]);
    }
    return r;
}

void RebuildFragIndex() {
    g_frag.clear();
    g_frag.reserve(g_map.size());
    for (std::map<std::wstring, std::wstring>::const_iterator it = g_map.begin();
         it != g_map.end(); ++it) {
        // 单字词条（如「无」）只参与整体匹配，避免在长句里被逐个字替换
        if (it->first.size() < 2) continue;
        Entry e;
        e.key = it->first;
        e.val = it->second;
        g_frag.push_back(e);
    }
    // 长词条优先：避免「识别灵敏度」先把「识别灵敏度：标准」这类更长词条拆散
    std::sort(g_frag.begin(), g_frag.end(), [](const Entry& a, const Entry& b) {
        return a.key.size() > b.key.size();
    });
}

}  // namespace

Lang Current() { return g_lang; }

void SetCurrent(Lang lang) { g_lang = lang; }

const wchar_t* Code(Lang lang) { return lang == EN_US ? L"en-US" : L"zh-CN"; }

bool FromCode(const std::wstring& code, Lang* out) {
    std::wstring c = code;
    std::transform(c.begin(), c.end(), c.begin(), [](wchar_t ch) { return (wchar_t)towlower(ch); });
    if (c.empty() || c == L"zh" || c == L"zh-cn" || c == L"chs" || c == L"chinese") {
        if (out) *out = ZH_CN;
        return true;
    }
    if (c == L"en" || c == L"en-us" || c == L"eng" || c == L"english") {
        if (out) *out = EN_US;
        return true;
    }
    return false;
}

bool Load(const std::wstring& dir, Lang lang) {
    g_lang = lang;
    g_map.clear();
    g_frag.clear();

    if (lang == ZH_CN) return true;   // 中文即原文，不需要词条库

    const std::wstring path = dir + L"\\" + Code(lang) + L".txt";
    std::string raw;
    if (!ReadAll(path, &raw)) return false;

    std::string body = raw;
    if (body.size() >= 3 && (unsigned char)body[0] == 0xEF && (unsigned char)body[1] == 0xBB &&
        (unsigned char)body[2] == 0xBF) {
        body.erase(0, 3);   // UTF-8 BOM
    }
    const std::wstring text = Utf8ToWide(body);

    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find(L'\n', pos);
        if (nl == std::wstring::npos) nl = text.size();
        std::wstring line = text.substr(pos, nl - pos);
        pos = nl + 1;

        if (!line.empty() && line[line.size() - 1] == L'\r') line.erase(line.size() - 1);
        if (line.empty() || line[0] == L'#') continue;
        const size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        const std::wstring key = Trim(line.substr(0, eq));
        if (key.empty()) continue;
        // 值不做 trim：译文可能需要保留首尾空格（如 "（已用时" → " (elapsed"）
        g_map[key] = Unescape(line.substr(eq + 1));
        if (pos > text.size()) break;
    }

    RebuildFragIndex();
    return true;
}

std::wstring Tr(const wchar_t* key) {
    if (!key || !*key) return key ? std::wstring(key) : std::wstring();
    if (g_map.empty()) return std::wstring(key);
    std::map<std::wstring, std::wstring>::const_iterator it = g_map.find(key);
    return it == g_map.end() ? std::wstring(key) : it->second;
}

std::wstring Tr(const std::wstring& key) { return Tr(key.c_str()); }

std::wstring TrText(const std::wstring& text) {
    if (text.empty() || g_map.empty() || g_lang == ZH_CN) return text;

    // 1) 整体命中：绝大多数菜单项 / 标题 / 提示都是完整一句话
    std::map<std::wstring, std::wstring>::const_iterator it = g_map.find(text);
    if (it != g_map.end()) return it->second;

    // 2) 逐片段替换：处理「就绪（显卡）[Vulkan]」「识别灵敏度：标准（默认）」这类拼接文本
    std::wstring out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        bool hit = false;
        for (size_t k = 0; k < g_frag.size(); ++k) {
            const std::wstring& key = g_frag[k].key;
            if (key.size() > text.size() - i) continue;
            if (text.compare(i, key.size(), key) != 0) continue;
            out += g_frag[k].val;
            i += key.size();
            hit = true;
            break;
        }
        if (!hit) out.push_back(text[i++]);
    }
    return out;
}

}  // namespace i18n
