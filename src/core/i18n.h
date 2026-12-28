// i18n.h —— 界面多语言（简体中文 / English）
//
// 语言库统一放在程序目录的 locales\ 下，一个语言一个 UTF-8 纯文本文件：
//   locales\zh-CN.txt   中文（词条即原文，可留空不写）
//   locales\en-US.txt   英文
//
// 文件格式（每行一条，UTF-8 无 BOM 或有 BOM 均可）：
//   # 注释行
//   中文原文=目标语言文本
// 以「中文原文」作为键，好处是代码里不用维护 key 常量，缺词条时直接回退显示中文，
// 词条库不全也不会出现空白、问号或英文界面里夹中文标题的情况。
//
// 用法：
//   i18n::Load(g.root + L"\\locales", i18n::EN_US);
//   SetWindowTextW(h, i18n::Tr(L"设置").c_str());     // 精确查表
//   status = i18n::TrText(composed);                  // 复合文本：先精确匹配，再按词条替换片段
#pragma once

#include <string>

namespace i18n {

enum Lang { ZH_CN = 0, EN_US = 1 };

// 载入语言库：dir = locales 目录，lang = 目标语言。文件缺失时退回原文（等同中文）。
bool Load(const std::wstring& dir, Lang lang);

// 当前语言（Load 成功后生效）
Lang Current();
void SetCurrent(Lang lang);

// 语言代码 / 名称："zh-CN" / "en-US"
const wchar_t* Code(Lang lang);
bool FromCode(const std::wstring& code, Lang* out);

// 精确查表：找不到时返回原中文
std::wstring Tr(const wchar_t* key);
std::wstring Tr(const std::wstring& key);

// 复合文本翻译：先整体精确匹配，再把命中的词条（长词条优先）替换成译文。
// 用于「就绪（显卡）[Vulkan]」「识别灵敏度：标准」这类拼接出来的界面文本。
std::wstring TrText(const std::wstring& text);

}  // namespace i18n
