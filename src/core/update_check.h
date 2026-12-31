#pragma once
//
// update_check.h —— 基于 GitHub Releases 的软件内更新
//
// 版本信息来源：GitHub 最新发行版 API
//   https://api.github.com/repos/mooxstudio/Civra-Pro/releases/latest
// API 不可用（例如未登录访问触发频率限制）时，自动回退到 GitHub 的公开
// Releases Atom 订阅与 expanded_assets 页面，仍可拿到版本号、发行说明和更新包地址。
//
// 设计约束：
//   * 所有函数都是同步的，网络/下载/解压由调用方（MainWindow）放到后台线程执行；
//   * 不加载任何第三方库：WinHTTP 负责请求与下载，系统自带 tar.exe 负责解压 zip；
//   * 无网络、超时、解析失败一律返回 ok=false，由调用方决定是否提示。

#include <functional>
#include <string>
#include <vector>

namespace update_check {

// 版本阶段；同一三段数字下 正式版 > RC > Beta > Alpha
enum class ReleaseStage {
    Alpha = 0,
    Beta = 1,
    RC = 2,
    Release = 3,
};

// GitHub 仓库与固定地址
inline const wchar_t* kGitHubRepo = L"mooxstudio/Civra-Pro";
inline const wchar_t* kReleasesLatestApiUrl =
    L"https://api.github.com/repos/mooxstudio/Civra-Pro/releases/latest";
inline const wchar_t* kReleasesAtomUrl =
    L"https://github.com/mooxstudio/Civra-Pro/releases.atom";
inline const wchar_t* kReleasesPageUrl =
    L"https://github.com/mooxstudio/Civra-Pro/releases";

// GitHub Release 中的一个资源文件
struct ReleaseAsset {
    std::wstring name;
    std::wstring downloadUrl;
    unsigned long long size = 0;
    std::wstring sha256;   // 小写十六进制；GitHub 未提供时为空
};

// 远端最新发行版信息
struct RemoteVersion {
    bool ok = false;         // 是否成功拿到并解析出可比较的版本号
    bool reachable = false;  // 是否至少收到过一次 HTTP 200 的 GitHub 响应
    int httpStatus = 0;      // GitHub API 请求的 HTTP 状态码（0 表示请求未发出）

    std::wstring text;       // 版本号原文（优先 tag_name，如 L"V1.0.0-beta2"）
    int major = 0;
    int minor = 0;
    int patch = 0;
    ReleaseStage stage = ReleaseStage::Release;  // 无后缀视为正式发行版
    int stageNumber = 0;

    std::wstring tagName;
    std::wstring title;      // 发行版名称
    std::wstring notes;      // GitHub 发行说明正文（纯文本）
    std::wstring htmlUrl;    // 发行版页面地址
    std::vector<ReleaseAsset> assets;

    // 软件内更新使用的更新包（*-update.zip）
    bool hasUpdateAsset = false;
    ReleaseAsset updateAsset;
};

// 版本号文本 -> 三段数字 + 可选阶段：L"1.2.0" / L"v1.2" / L"1.2.0-beta1" / L"1.2.0 Beta1" 均可
bool ParseVersion(const std::wstring& text, int* major, int* minor, int* patch,
                  ReleaseStage* stage = nullptr, int* stageNumber = nullptr);

// 旧版文本协议解析（保留兼容）：从正文里提取 "ProVersion" 后的版本号
bool ParseProVersion(const std::string& body, std::wstring* outVersion);

// 查询 GitHub 最新发行版（同步）。默认使用 kReleasesLatestApiUrl。
// API 失败时自动尝试 GitHub Releases Atom + expanded_assets 备用渠道。
RemoteVersion Check(const std::wstring& url = kReleasesLatestApiUrl, int timeoutMs = 8000);

// 解析 GitHub API /releases/latest 返回的 JSON
bool ParseReleaseJson(const std::string& json, RemoteVersion* out);

// 远端是否比本地新（local 传 APP_VERSION_MAJOR/MINOR/PATCH 与 APP_VERSION_STAGE）
// 同三段数字时比较阶段：远端 1.0.0 正式版 高于 本地 1.0.0 Beta1。
bool IsNewer(const RemoteVersion& remote, int localMajor, int localMinor, int localPatch,
             const std::wstring& localStage = std::wstring());

// 远端版本是否与给定文本表示同一个版本（忽略前导 v、大小写与分隔符差异）
bool IsSameVersion(const RemoteVersion& remote, const std::wstring& versionText);

// 下载文件到本地（先写 .part 临时文件，完成后改名；knownTotal 仅用于进度显示兜底）
// progress 返回 false 表示取消下载；失败时 error 带回中文原因。
using DownloadProgress = std::function<bool(unsigned long long downloaded, unsigned long long total)>;
bool DownloadFile(const std::wstring& url, const std::wstring& destPath,
                  unsigned long long knownTotal, const DownloadProgress& progress,
                  std::wstring* error, int timeoutMs = 15000);

// 校验文件 SHA-256（expectedHex 可为空；为空视为通过）
bool VerifyFileSha256(const std::wstring& path, const std::wstring& expectedHex);

// 解压 zip 到 destDir（调用系统自带 tar.exe，Win10 1803+ 可用）
bool ExtractZip(const std::wstring& zipPath, const std::wstring& destDir, std::wstring* error);

// 在解压目录里查找更新包安装程序（优先 CivraSetup-*-update.exe，并要求同目录有 payload.dat）
bool FindUpdateInstaller(const std::wstring& extractDir, std::wstring* setupExe);

// 以管理员权限（UAC 提权）运行安装程序；参数由调用方拼好（如 /CleanupDir="..."）
bool RunInstaller(const std::wstring& setupExe, const std::wstring& args, std::wstring* error);

// 目录工具
bool EnsureDir(const std::wstring& dir);
bool RemoveDirTree(const std::wstring& dir);

// 用系统默认浏览器打开网址；失败返回 false
bool OpenUrl(const std::wstring& url);

}  // namespace update_check
