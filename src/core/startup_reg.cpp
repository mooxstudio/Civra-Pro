// startup_reg.cpp —— 开机自启动的注册表读写（实现见 startup_reg.h 的说明）
#include "startup_reg.h"

#include <windows.h>
#include <shellapi.h>

namespace civra {
namespace startup {

namespace
{
const wchar_t* kRunKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

// Windows 自己记「这个启动项被用户在任务管理器 / 设置里关掉了」的地方。
// 值名与 Run 值同名，内容是 12 字节的二进制，首字节偶数=启用、奇数=禁用。
const wchar_t* kApprovedKey =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

bool ReadRunValue(std::wstring* out)
{
    out->clear();
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return false;

    wchar_t buf[2048] = {};
    DWORD size = sizeof(buf), type = 0;
    const LONG rc = RegQueryValueExW(hk, kRunValueName, nullptr, &type, (BYTE*)buf, &size);
    RegCloseKey(hk);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return false;

    buf[(sizeof(buf) / sizeof(buf[0])) - 1] = L'\0';
    *out = buf;
    return true;
}

// known=false 表示系统里没有这条记录（等于默认启用）
bool ReadApprovedDisabled(bool* known)
{
    *known = false;
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kApprovedKey, 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return false;

    BYTE buf[64] = {};
    DWORD size = sizeof(buf), type = 0;
    const LONG rc = RegQueryValueExW(hk, kRunValueName, nullptr, &type, buf, &size);
    RegCloseKey(hk);
    if (rc != ERROR_SUCCESS || size == 0) return false;

    *known = true;
    return (buf[0] & 1) != 0;
}

bool DeleteApproved()
{
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kApprovedKey, 0, KEY_SET_VALUE, &hk) != ERROR_SUCCESS)
        return true;                      // 键都不存在，本来就没有标记
    const LONG rc = RegDeleteValueW(hk, kRunValueName);
    RegCloseKey(hk);
    return rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND;
}
}  // namespace

std::wstring CommandLine()
{
    // exe 路径按 MAX_PATH 取会截断（长路径 / 深目录装法），给足缓冲区
    wchar_t buf[4096] = {};
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= (sizeof(buf) / sizeof(buf[0]))) return std::wstring();
    // 开机自启动统一带静默参数：开机时只驻留托盘，不弹出主界面
    return L"\"" + std::wstring(buf, n) + L"\" " + kAutoStartArg;
}

bool LaunchedFromAutoStart()
{
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (!argv) return false;
    bool found = false;
    for (int i = 1; i < argc; ++i)
    {
        if (_wcsicmp(argv[i], kAutoStartArg) == 0)
        {
            found = true;
            break;
        }
    }
    ::LocalFree(argv);
    return found;
}

bool IsEnabled()
{
    std::wstring cmd;
    if (!ReadRunValue(&cmd) || cmd.empty()) return false;

    bool known = false;
    const bool disabled = ReadApprovedDisabled(&known);
    return !(known && disabled);
}

bool SetEnabled(bool on)
{
    if (!on)
    {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &hk) == ERROR_SUCCESS)
        {
            RegDeleteValueW(hk, kRunValueName);
            RegCloseKey(hk);
        }
        DeleteApproved();                 // 禁用标记一起清掉，别留给下一次安装
        std::wstring left;
        return !ReadRunValue(&left);
    }

    const std::wstring cmd = CommandLine();
    if (cmd.empty()) return false;

    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, REG_OPTION_NON_VOLATILE,
                        KEY_SET_VALUE, nullptr, &hk, nullptr) != ERROR_SUCCESS)
        return false;

    const DWORD bytes = (DWORD)((cmd.size() + 1) * sizeof(wchar_t));
    const LONG rc = RegSetValueExW(hk, kRunValueName, 0, REG_SZ, (const BYTE*)cmd.c_str(), bytes);
    RegCloseKey(hk);
    if (rc != ERROR_SUCCESS) return false;

    // 之前被「启动应用」开关关掉过的话，光写 Run 值仍然不会启动 —— 清掉禁用标记
    DeleteApproved();
    return true;
}

}  // namespace startup
}  // namespace civra
