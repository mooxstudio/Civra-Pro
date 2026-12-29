#pragma once
//
// 版本号统一管理：开发时仅需修改本文件中的版本号，即可同步所有界面显示位置。
//

// 应用显示名称
#define APP_NAME L"WRW+ Civra Pro"

// 版本号（主 . 次 . 修订）
#define APP_VERSION_MAJOR 1
#define APP_VERSION_MINOR 0
#define APP_VERSION_PATCH 0


// 版本阶段（Beta / RC / Alpha /正式版留空）
#define APP_VERSION_STAGE L"Beta1"  // Beta / RC / Alpha

// ---- 以下为自动拼接，通常无需手动修改 ----
#define CIVRA_STR_IMPL(x) L#x
#define CIVRA_STR(x) CIVRA_STR_IMPL(x)

// 数字版本号，如 L"0.3.0"
#define APP_VERSION_NUM CIVRA_STR(APP_VERSION_MAJOR) L"." CIVRA_STR(APP_VERSION_MINOR) L"." CIVRA_STR(APP_VERSION_PATCH)

// 完整显示版本号，如 L"0.3.0 Beta"
#define APP_VERSION_DISPLAY APP_VERSION_NUM L" " APP_VERSION_STAGE

// 名称 + 版本号，如 L"WRW+ Civra Pro 0.3.0 Beta"
#define APP_NAME_VERSION APP_NAME L" " APP_VERSION_DISPLAY
