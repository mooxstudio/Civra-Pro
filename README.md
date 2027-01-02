# Civra Pro — 离线多语言语音识别

基于 **llama.cpp + Qwen3-ASR + CUDA / Vulkan** 的 Windows 本地离线语音识别工具。支持麦克风实时识别与音频文件转写，识别引擎与麦克风采集全部内置，无需 Python / Node / 额外运行时。

- **GPU 加速**：NVIDIA 可选 CUDA 或 Vulkan，AMD / Intel 使用 Vulkan，无可用显卡自动回退 CPU
- **显存自适应**：按当前设备空闲显存逐层决定权重放显存还是内存，4GB 显卡可加载 1.7B 级模型
- **后台模型留存**：检测到游戏/全屏高负载或内存/显存紧张时自动释放模型与显存，空闲时自动回载，识别请求到来时按需无感恢复
- **完全离线**：识别在本机完成；界面支持简体中文 / English 即时切换
- **软件内更新**：通过 GitHub Releases 检查最新版本并显示发行说明，可在软件内直接下载更新包、自动解压并启动安装程序
- **完整安装包**：自带 VC++ 运行库、Windows App SDK 运行时与 CUDA cuBLAS，图形化安装 / 卸载

## 目录结构

```text
.
├── .github/workflows/ci.yml      # CI：结构校验 + 安装程序工程编译检查
├── certs/                        # 证书目录（公钥与 trust-cert.bat 入库；私钥被忽略）
├── docs/
│   ├── DEVELOPMENT.md            # 详细开发/架构/显存分配/签名说明
│   └── 使用说明.txt              # 最终用户使用说明
├── locales/                      # 界面语言包（安装后为程序目录 locales\）
├── resources/
│   ├── UI/LOGO1.ico              # 应用与安装程序图标
│   └── models/                   # 模型目录（GGUF 不入库，见其 README.md）
├── scripts/
│   ├── build.bat                 # 构建主程序 Release|x64
│   ├── package_installer.bat     # 打包安装程序入口
│   ├── package_installer.ps1     # 打包脚本（构建/暂存/payload/签名/自检）
│   └── sign.bat                  # Authenticode 签名
├── src/
│   ├── core/                     # 识别引擎、麦克风、VAD、i18n、版本号等核心源码
│   ├── ui/                       # WinUI 3 界面工程（CivraWinUI.vcxproj）
│   └── installer/                # 安装程序 / 独立卸载程序
├── third_party/llama/            # llama.cpp 头文件与预编译静态库（lib 用 Git LFS）
├── Result/                       # 运行时识别结果输出目录（内容被忽略）
├── .editorconfig
├── .gitattributes                # 换行符与 Git LFS 规则
├── .gitignore
├── LICENSE
└── README.md
```

构建产物统一输出到被忽略的 `build/`（主程序 `build\bin\x64\Release\Civra Pro.exe`）与 `Release/`（安装包输出目录）。

## 环境要求

### 运行时（用户机器）

1. Windows 10 2004 (19041) 及以上 / Windows 11 x64
2. 较新的显卡驱动（Vulkan 1.1+；CUDA 仅需 NVIDIA 驱动，无需 CUDA Toolkit）
3. 可选：`ffmpeg.exe`（识别音频文件时使用），放在程序目录的 `resources\ffmpeg\` 下或加入 PATH
4. 模型：llama.cpp 版 Qwen3-ASR GGUF（`qwen3vl` 解码器 + 同目录 `mmproj-*.gguf` 音频编码器）

### 构建时（开发机器）

1. Visual Studio 2022（含 MSVC v143 x64、Windows SDK 10.0.26100）
2. Vulkan SDK（默认读取 `VULKAN_SDK`，回退 `C:\VulkanSDK\1.4.363.0`）
3. CUDA Toolkit 13（`CUDA_PATH`，用于链接 `ggml-cuda.lib` 与 CUDA 运行库）
4. 预编译 llama.cpp 静态库：`third_party/llama/lib/`（已通过 Git LFS 提供，见该目录 README）
5. 首次克隆后执行 `git lfs install && git lfs pull` 拉取 `.lib` 二进制依赖

## 快速开始

### 1. 获取模型

模型文件不进入 Git 仓库，请按 [`resources/models/README.md`](resources/models/README.md) 的目录结构放入 `resources/models/`：

```text
resources/models/qwen3-asr/Qwen3-ASR-0.6B-Q8_0.gguf
resources/models/qwen3-asr/mmproj-Qwen3-ASR-0.6B-Q8_0.gguf
resources/models/vad/ggml-silero-v5.1.2.bin
```

### 2. 构建主程序

```bat
scripts\build.bat
```

产物：`build\bin\x64\Release\Civra Pro.exe`（GUI + 引擎 + WASAPI 采集）。

### 3. 打包安装程序

```bat
scripts\package_installer.bat                 rem 构建 + 生成安装程序 + 签名
scripts\package_installer.bat -SkipBuild      rem 使用现成产物
scripts\package_installer.bat -NoSign         rem 跳过签名
scripts\package_installer.bat -TestInstall    rem 静默安装 → 检查 → 静默卸载自检
```

一次打包同时输出到 `Release\<版本>-full\`（完整包，含模型）与 `Release\<版本>-update\`（更新包，不含 `.gguf` 模型），每个文件夹内含对应的 `CivraSetup-<版本>-full.exe` / `CivraSetup-<版本>-update.exe`、`payload.dat` 和 `README.txt`。更新包覆盖安装时会自动保留旧版本 `resources\models` 中的模型文件。安装程序会根据目标目录已安装的版本自动显示操作状态：未安装显示「安装」，已安装旧版本显示「更新」，已安装当前或更新版本显示「重新安装」（完整包与更新包一致）。
`CivraSetup` 与 `CivraUninstall` 需要管理员权限（用于写入代码签名证书与卸载登记）。

## 代码签名与敏感文件

- 签名统一由 `scripts\sign.bat` 完成，支持三种身份来源：`certs\certificate.pfx`（自动发现）、
  `CIVRA_CERT_PFX` + `CIVRA_SIGN_PASSWORD` 环境变量、或证书存储 / 硬件令牌 `CIVRA_CERT_SHA1`。
- **`certs\*.pfx`、`certs\*.key`、`certs\*.txt`（含口令说明）已列入 `.gitignore`，绝不提交到 GitHub。**
  公开的 `certs\certificate.pem` 与 `certs\trust-cert.bat` 用于目标机信任自签名证书。
- 克隆仓库后若没有签名证书，`package_installer` 会给出警告并产出未签名安装包，不影响其他功能。
- 若你曾把真实私钥/口令提交到公开仓库，请立即更换证书与口令（旧密钥视为已泄露）。

## 模型与第三方依赖

| 组件 | 说明 | 许可证 |
| --- | --- | --- |
| llama.cpp / ggml / mtmd | 离线推理引擎与多模态音频编码 | MIT |
| Qwen3-ASR | 0.6B / 1.7B GGUF 模型（不入库） | Apache-2.0 |
| Silero VAD v5 | 可选人声判定 | MIT |
| WASAPI | 系统原生麦克风采集 | — |
| ffmpeg | 可选音频格式转换 | 按其各自许可证 |

## CI

`.github/workflows/ci.yml` 在 push / pull request 时执行：

1. 校验目录结构、关键文件与 `.gitignore` 规则（确保敏感文件、模型、构建产物未被跟踪）；
2. 使用 MSBuild 编译卸载程序与安装程序工程，验证 `src/installer` 的资源引用路径有效。

> 注：完整主程序构建依赖 CUDA 13 Toolkit 与 Vulkan SDK，请在本地开发机按上文环境要求构建。

## 更多文档

- [`docs/使用说明.txt`](docs/使用说明.txt)：功能与界面操作说明
- [`docs/DEVELOPMENT.md`](docs/DEVELOPMENT.md)：架构、显存分配、模型格式、签名与打包细节
- [`resources/models/README.md`](resources/models/README.md)：模型下载与放置说明
- [`third_party/llama/README.md`](third_party/llama/README.md)：预编译库来源与重建方式

## 赞助支持

如果 Civra Pro 对你有帮助，欢迎通过 [爱发电](https://afdian.com/a/mooxstudio) 赞助MooxStudio支持本项目的持续开发。赞助完全自愿，不影响软件功能与使用。

## 许可证

本项目采用 [MIT License](LICENSE)。第三方组件遵循其各自许可证。
