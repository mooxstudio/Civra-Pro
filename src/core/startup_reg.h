// startup_reg.h —— 开机自启动（写 HKCU\...\Run，与「设置 → 应用 → 启动」同源）
//
// 选 Run 键而不是启动文件夹 / 计划任务的原因：
//   1. 不需要管理员权限，和程序装在 %LOCALAPPDATA% 下的现状一致；
//   2. Windows「设置 → 应用 → 启动」页读的就是这个键，装完之后用户在系统设置里
//      也能自己开关，不依赖本程序界面；
//   3. 卸载时删掉一个值就干净了，不会留下快捷方式或计划任务。
#pragma once

#include <string>

namespace civra {
namespace startup {

// Run 键的值名，同时也是「设置 → 应用 → 启动」里显示的名字。
// 安装程序 installer_common.h 里的 kAutoStartValueName 必须是同一个字符串，
// 否则卸载删不掉、脚本也对不上。
inline const wchar_t* kRunValueName = L"Civra Pro";

// 开机自启动命令行携带的参数：主程序识别到它时静默启动到系统托盘，
// 不显示主界面。安装程序更新 Run 路径时必须保留同一个参数。
inline const wchar_t* kAutoStartArg = L"--autostart";

// 当前是否真的会开机启动：Run 值存在，且没有被系统「启动应用」开关禁用
// （Windows 关掉启动项时不会删值，只在 StartupApproved 里打一个禁用标记）。
bool IsEnabled();

// 写/删 Run 值并同步 StartupApproved 里的禁用标记；失败返回 false
bool SetEnabled(bool on);

// 写进 Run 键的完整命令行（带引号的 exe 全路径 + kAutoStartArg，路径含空格也能启动）
std::wstring CommandLine();

// 当前进程是否由开机自启动拉起（命令行带 kAutoStartArg）
bool LaunchedFromAutoStart();

}  // namespace startup
}  // namespace civra
