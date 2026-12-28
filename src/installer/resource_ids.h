// resource_ids.h —— 安装/卸载程序的资源 ID（.rc 与 .cpp 共用）
#pragma once

#define IDI_APP_ICON    1

// 安装程序里内嵌的“独立卸载程序”二进制
#define IDR_UNINSTALLER 100

// 安装程序里内嵌的代码签名证书（DER 编码，打包时由 certs\certificate.pem 生成）。
// 注意：.rc 里请写数值 101，不要写 IDR_CERT —— rc 的预处理器不会展开它，
// 会把资源名存成字符串 "IDR_CERT"，运行时 FindResource(101) 就找不到。
#define IDR_CERT 101
