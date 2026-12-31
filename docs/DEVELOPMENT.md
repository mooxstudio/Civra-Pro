# Civra离线多语言语音识别

基于 **llama.cpp + Qwen3-ASR + CUDA / Vulkan** 的本地离线多语言语音识别工具，通过显卡加速推理，支持麦克风实时识别和音频文件转写。GPU 后端可自由选择：**NVIDIA 显卡可用 CUDA（CUDA Core）或 Vulkan，AMD / Intel 显卡走 Vulkan**，没有可用显卡时自动回退 CPU。识别引擎、麦克风采集全部编进 `Civra Pro.exe`，运行时无需额外环境。**显存按当前设备实测空闲量自适应分配**：解码器逐层决定放显存还是内存，音频编码器、KV cache、计算图一起纳入预算，4GB 显卡也能加载 1.7B 级模型。

## 环境要求

### 运行时（用户机器）

1. Windows 10 / 11 x64
2. 较新的显卡驱动（Vulkan 1.1+；用 CUDA 时只需 NVIDIA 驱动，**不必安装 CUDA Toolkit**——安装包已自带 CUDA 13 的 `cublas64_13.dll` / `cublasLt64_13.dll`）；无可用显卡时自动回退 CPU
3. 可选：`ffmpeg.exe`（识别音频文件时需要），放在程序目录的 `ffmpeg\` 下或加入 PATH
4. 模型需为 llama.cpp 版 Qwen3-ASR GGUF：`qwen3vl` 解码器 + 同目录独立的 `mmproj-*.gguf` 音频编码器（详见「显存分配与模型格式」）

### 构建时（开发机器）

1. Visual Studio 2022（MSVC x64）
2. Vulkan SDK（默认路径 `C:\VulkanSDK\1.4.363.0`，可在 `scripts/build.bat` 中修改 `VLIB`）
3. 预编译的 llama.cpp 静态库：`third_party\llama\include\` + `third_party\llama\lib\`
  - `llama.lib`、`mtmd.lib`、`ggml.lib`、`ggml-base.lib`、`ggml-cpu.lib`、`ggml-vulkan.lib`、`vendor-hash.lib`
  - 官方 Windows 预编译包**不含 Vulkan 后端**，需用 `-DGGML_VULKAN=ON -DBUILD_SHARED_LIBS=OFF` 自编译（`mtmd` 同时提供音频编码器与音频 token 化）
4. **CUDA 加速**：`third_party\llama\lib\ggml-cuda.lib`（已随仓库提供）+ CUDA Toolkit
  - `ggml-cuda.lib` 由同一版本的 llama.cpp 用 `-DGGML_CUDA=ON -DBUILD_SHARED_LIBS=OFF -DCMAKE_CUDA_ARCHITECTURES=75;80;86;89;90;100;120;121` 编译（覆盖 NVIDIA 官方 CUDA GPU 列表里的主流算力：Turing / Ampere / Ada / Hopper / Blackwell，即 `sm_75/80/86/89/90/100/120a/121a` 的 SASS 与 PTX；`sm_87/103/107/110` 由内嵌的 `sm_86`/`sm_100` PTX 在运行时 JIT 兼容），只需 CUDA Toolkit 的 `cudart_static.lib` / `cublas.lib` / `cublasLt.lib` / `cuda.lib` 即可链接
  - CUDA 13 不再支持 Turing 之前的架构（Maxwell / Pascal / Volta，算力 < 7.5），这些老卡自动回退 Vulkan / CPU；`ggml-cuda.lib` 体积随架构数量增长（8 个架构约 416 MB，GPU 内核镜像直接烧进 exe）
  - `scripts/build.bat` 自动从 `CUDA_PATH` 或 `C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v*` 找 Toolkit，齐全就加 `/DCIVRA_WITH_CUDA` 并链接 CUDA 后端；缺任一项则**静默按 Vulkan-only 构建**，与加 CUDA 之前完全一致
  - 换了新架构的卡时用上面同样的 CMake 参数把对应算力加进 `CMAKE_CUDA_ARCHITECTURES` 重新编译 `ggml-cuda` 目标即可
  - 也可以不重新编译：把与当前 `llama.lib` 同版本构建的 `ggml-cuda.dll`（及其 `cublas64_*.dll` / `cublasLt64_*.dll`）放到 `Civra Pro.exe` 同目录，程序启动时会自动探测加载

### 换一台机器还能不能用 CUDA（适配性）

`ggml-cuda.lib` 内含 `sm_75/80/86/89/90/100/120a/121a` 的 SASS 与 PTX，配合 PTX JIT 覆盖 NVIDIA 官方页面列出的全部 CUDA GPU 架构（7.5–12.1，`8.7/10.3/10.7/11.0` 由内置 PTX 兼容）；未来新架构可由 PTX JIT 兼容。CUDA 13 已放弃 Maxwell / Pascal / Volta（算力 < 7.5），这类卡自动走 Vulkan / CPU。启动时 `EngineGpuDiagnostic()` 会按顺序排除：

| 检查 | 手段 | 不通过时的状态 |
| --- | --- | --- |
| 驱动存在 | `LoadLibrary("nvcuda.dll")` | `NoDriver` |
| 驱动版本够新 | `cuInit(0)`，`35`/`803` 视为驱动过旧 | `DriverTooOld` |
| 有 NVIDIA 卡 | `cuDeviceGetCount` | `NoDevice` |
| 算力在编译白名单内 | `cuDeviceGetAttribute(75/76)` | `ArchUnsupported` |
| cuBLAS 13 可用 | 在 exe 目录 / `CUDA_PATH\bin\x64` / `v13*\bin\x64` / PATH 里找 `cublas64_13.dll` + `cublasLt64_13.dll`，命中就把该目录**前置到进程 PATH**（不预加载，预加载会让 ggml 枚举不到 CUDA 设备） | `NoCublas` |
| 后端注册 | `ggml_backend_cuda_reg()` + `ggml_backend_register()` | `InitFailed` |

- 只有全部通过才会把 CUDA 设备列进下拉框；任何一步失败都只是"少一项可选设备"，程序照常跑 Vulkan/CPU，不会崩——这修掉了以前直接吃 `no kernel image is available` 或延迟加载找不到 `cublas64_13.dll` 的硬崩溃。
- 探测不到算力属性（老驱动不返回 `75/76`）时**保守放行**，交给 ggml 自己判断，避免误伤。
- 失败原因会以一行中文提示显示在「设置 → GPU 加速」下方（驱动过旧 / 架构不支持 / 找不到 CUDA 设备 / 缺少 CUDA 运行库 / 初始化失败），中英文随界面语言切换。
- 设 `CIVRA_ENGINE_LOG=1` 启动，诊断过程会写到 `%TEMP%\civra_engine.log`（默认不写，不产生任何文件）。

## 快速开始

### 图形界面

```powershell
scripts/build.bat  # 产物 build\bin\x64\Release\Civra Pro.exe（GUI + 引擎 + WASAPI 采集）
```

### 安装程序打包（scripts/package_installer.bat）

`scripts/package_installer.bat`（内部调用 `scripts/package_installer.ps1`）一次打包同时输出完整安装包与更新包（输出文件夹直接使用版本号 + 后缀）：

```powershell
scripts/package_installer.bat                 # 构建 + 同时生成完整包与更新包 + 签名
scripts/package_installer.bat -SkipBuild      # 用现成产物
scripts/package_installer.bat -NoSign         # 跳过签名
scripts/package_installer.bat -TestInstall    # 打完包后静默安装 → 检查 → 静默卸载自检
```

| 产物 | 说明 |
| --- | --- |
| `Release\<版本>-full\` | 完整安装包目录：`CivraSetup-<版本>-full.exe` + `payload.dat` + `README.txt`，包含 0.6B 模型与 VAD |
| `Release\<版本>-update\` | 更新包目录：`CivraSetup-<版本>-update.exe` + `payload.dat` + `README.txt`，不含 `.gguf` 模型，仅用于覆盖更新已安装的旧版本 |
| `CivraSetup-*.exe` | 图形安装程序，同时支持 `/S [/D=路径]` 静默安装；内嵌卸载程序，内嵌代码签名证书；需要管理员权限（会弹 UAC）；应用内更新启动时额外传入 `/CleanupDir="<程序目录>\update"`，安装成功后清理临时更新目录 |
| `payload.dat` | 安装数据（与 setup 同目录，缺一不可），`CivraSetup.exe` 解包到安装目录；文件头区分完整包（`CIVRAPAYLOAD0001`）与更新包（`CIVRAPAYLOADU001`） |
| `README.txt` | 给最终用户的安装/卸载说明（完整包与更新包内容不同） |

更新包安装行为：安装程序检测到更新包文件头后，会优先定位注册表记录的原安装目录，仅清理旧程序文件并保留 `resources\models` 中的模型（含 VAD），再解包新的程序/运行库；若目标目录没有旧版本或缺少模型文件，会提示改用完整安装包。完整包仍按原有逻辑全量覆盖。安装程序界面会按目标目录的已安装版本显示动作：未安装显示「安装」，已安装旧版本显示「更新」，已安装当前或更新版本显示「重新安装」；完整包与更新包一致。

软件内更新（`src/core/update_check.*` + 主程序「设置 → 检查更新」）：

- 版本来源为 GitHub 最新发行版 API：`https://api.github.com/repos/mooxstudio/Civra-Pro/releases/latest`，解析 `tag_name`、`body`（发行说明）与 `assets` 中的 `*-update.zip`；API 被限流或不可用时自动回退到 `releases.atom` + `releases/expanded_assets/<tag>` 页面，仍可获取版本号、发行说明和更新包地址。
- 检测到新版本时弹出更新窗口：展示 GitHub 最新发行说明，提供「立即更新」「跳过该版本」「暂不更新」；跳过的版本记录在 `HKCU\Software\civra\recognize_gui\SkippedUpdateVersion`，启动时的自动检查不再提示该版本。已是最新版时手动检查同样显示发行说明并提示已是最新版。
- 点击「立即更新」后在后台线程下载 `*-update.zip`（可选 SHA-256 校验）到程序目录的 `update\` 临时文件夹，解压到 `update\extracted\`，查找 `CivraSetup-*-update.exe` 并以管理员权限启动，同时传入 `/CleanupDir="<程序目录>\update"`。
- 更新安装时安装程序保留 `update\` 目录（安装程序自身与 `payload.dat` 正在其中运行），安装成功后由安装程序启动隐藏清理进程删除整个 `update\` 临时目录；新版本启动时也会兜底清理一次残留。

安装效果：

- 默认安装到 `%LOCALAPPDATA%\Programs\Civra`（用户级目录，可写，程序照旧在自身目录写 `Result\`）；安装程序本身要求管理员权限，用于把代码签名证书写进本机证书存储
- 安装时自动把内嵌的证书写入本机存储的 `Root` 与 `TrustedPublisher`，装完打开 `Civra Pro.exe` 不再显示「未知发布者」；证书装不上时只记日志，不阻断安装
  - 只写「本机」：对所有账户生效，卸载时管理员权限能可靠删掉；「当前用户」的 Root 会被 Windows 标记为受保护根，写进去反而删不干净
  - 核对方法：`certlm.msc` → 受信任的根证书颁发机构 → 证书 → 应有 `civra`；或 PowerShell `Get-ChildItem Cert:\LocalMachine\Root | ? Subject -like '*civra*'`
  - 注意首次运行安装程序那一刻证书还没装上，此时看 exe 的签名会显示「未知发布者」，装完之后才变 `Valid`
- 登记到 `HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\Civra` → 「设置 → 应用 → 已安装的应用」里能看到名称、版本、图标、占用大小，并可直接卸载
- 卸载程序是独立的 `CivraUninstall.exe`（安装时释放到安装目录），支持 `/S` 静默卸载，会清掉安装目录、开始菜单/桌面快捷方式、注册表项，以及安装时写入的代码签名证书（本机 `Root` / `TrustedPublisher`）；卸载细节记在 `%TEMP%\CivraUninstall.log`
- 开始菜单建 `Civra` 分组（`Civra Pro.lnk` + `卸载 Civra Pro.lnk`），桌面快捷方式可选
- 安装界面上「完成后打开 Civra Pro」默认勾选：安装过程中不启动，点了「完成」才拉起程序（用 explorer 拉起，避免继承管理员令牌）
- 安装完成后那一页：取消按钮变灰（只剩「完成」一个出口，点窗口的 × 与点「完成」等价）；所有选项此时已落盘，全部保持锁定
- 安装程序**不提供开机自启动选项**：那是主程序的事（首次关窗口时问用户，之后在设置页 / 系统「应用 → 启动」里改）。安装程序只在一种情况下碰它 —— 用户本来开着自启动、这次又换了安装目录时，把那条 `Run` 值的路径改成新目录（用户「开/关」的选择和系统里的禁用标记都不动）
- 安装程序单实例：同一登录会话只允许开一个（`Local\CivraProSetup_SingleInstance` 命名互斥体），重复双击会把已打开的窗口切到前台并退出（退出码 3），避免两个实例同时解包互相覆盖文件

安装包内文件按归属分类：

| 位置 | 内容 | 归属规则 |
| --- | --- | --- |
| 根目录 | `Civra Pro.exe`、全部 `*.dll`（**除 cuBLAS 外**）、`*.winmd`、`*.pri`、`*.xbf`、`Microsoft.UI.Xaml\`、`en-us\`/`zh-CN\`/`zh-TW\` 的 `*.mui`、`README.txt` | 只保留**操作系统加载器 / src/ui 框架必须与 exe 同级**的文件 |
| `locales\` | `en-US.txt` / `zh-CN.txt` / `help-en-US.txt` | 应用自身的界面语言包（`i18n::Load` 读取，随语言切换即时重载） |
| `resources\` | `resources\models\`（GGUF + VAD）、`cuda\`（cuBLAS）、`UI\`（图标）、`ffmpeg\`、`certs\` | 运行资源数据（模型 / CUDA 运行库 / 图标 / 转码 / 证书副本） |

**例外清单（不能移进 `locales\` / `resources\`，也不能打成 `.pak`）**：

- **`.dll` 不能整体收进子目录**：`Civra Pro.exe` 静态导入的 VC++ CRT、`vulkan-1.dll`、Windows App SDK 框架 DLL 在进程启动早期（`main` 之前）就被加载器解析，而加载器不搜索子目录。唯一例外是 `cublas64_13.dll` / `cublasLt64_13.dll`——它们是**延迟加载**的，运行时由程序把所在目录加入 `PATH` 再命中，所以已收进 `resources\cuda\`。
- **框架语言卫星 `.mui` 不能打成 `.pak`**：`en-us\Microsoft.ui.xaml.dll.mui` 这类是 PE 资源 DLL，Windows 加载器按 `<exe 目录>\<语言>\<dll>.mui` 的固定规则查找，只认识解包后的文件系统布局；且查找发生在框架 DLL 加载时（`main` 之前），应用来不及先解包。折中方案是**只保留中/英/繁三个语言目录，其余语言回退英文**。
- `*.winmd` / `*.pri` / `*.xbf`、`Microsoft.UI.Xaml\` 由 XAML 框架按“exe 同级”定位，同样不能移动。`Result\` 是运行时自建的输出目录，不属于随包文件。

程序启动时：exe 旁边有 `resources\` / `locales\`（安装包布局）就以 exe 目录为根，否则按开发态向上找源码树；`ResourceDir()` / `LocaleDir()` 优先取 `resources\` / `locales\`，不存在则回退旧布局（`resources\models\` / `locales\`），因此安装包与源码树两种目录都能正确解析。设置统一存 `HKCU\Software\civra\recognize_gui`，卸载时由卸载程序删除。

### 运行时依赖

安装包自带运行库与模型，目标机不需要安装 VC++ 运行库、Vulkan 运行时或 Python/Node。运行时依赖实测：

| 依赖 | 来源 | 缺失后果 |
| --- | --- | --- |
| `msvcp140.dll`、`vcruntime140.dll`、`vcruntime140_1.dll`、`vcomp140.dll` | VC 2022 Redist 目录（找不到时退回 `System32`） | 进程无法启动 |
| `vulkan-1.dll` | Vulkan SDK / `System32` | 进程无法启动（导入表硬依赖，故随包兜底） |
| `cublas64_*.dll`、`cublasLt64_*.dll` | 安装包自带（打包时从 CUDA Toolkit `bin\x64` 拷贝） | 启动时自查不到就隐藏 CUDA 选项并在设置页显示原因（缺 CUDA 运行库），Vulkan/CPU 照常（链接时 `/DELAYLOAD`，不会因缺 DLL 启动失败） |
| `api-ms-win-crt-*`（UCRT） | Windows 10/11 自带 | — |
| GPU 驱动 | 用户机器 | 仍可启动，自动退回 CPU 推理 |

**离开开发环境的实测**（2026-11-13）：把安装目录整体复制到 `%TEMP%\测试 (1)`（中文 + 空格 + 括号路径），子进程环境清掉 `CUDA_PATH`、`PATH` 只留 `System32`，工作目录设为 `C:\Windows`：CUDA0 照常加载、模型照常读取，`mtmd_backends: using CUDA0 backend`。逐个删掉运行库/模型目录再启动的结果：删 `cublas*.dll` → 启动正常，打印 `civra: cuBLAS runtime not found, CUDA backend disabled` 并回退 `Vulkan1`；删 `Documents\` → 下次打开「使用说明」自动重建；删 `Result\` → 启动即重建；缺失 `vulkan-1.dll` 才会真正启动失败（导入表硬依赖，故随包提供）。唯一的外部前提是 Win10/11 x64 + 正常显卡驱动；exe 已用 `certs\certificate.pfx` 签名（见「代码签名」一节），但自签名证书在未装该证书的机器上仍是「未知发布者」，SmartScreen 提示依旧可能出现。

**脱离开发目录的二次实测**（2026-11-14，新增 `locales\` 之后）：把安装目录整体复制到 `%TEMP%\测试 二`（含中文与空格），直接双击 `Civra Pro.exe`，用 UI 自动化读控件文本核对：

| 场景 | 结果 |
| --- | --- |
| 中文界面（`UiLanguage=zh-CN`） | `就绪（NVIDIA GeForce RTX 3050 Ti Laptop GPU）[CUDA]`、`模型：Qwen3-ASR-0.6B-Q8_0.gguf`，模型/mmproj 与 Silero VAD 均从包内目录读取 |
| 英文界面（`UiLanguage=en-US`） | 同一份包输出 `Hold to start` / `Select audio file` / `Ready (NVIDIA GeForce RTX 3050 Ti Laptop GPU) [CUDA]` / `Microphone: ...`，说明 `locales\en-US.txt` 已被正确加载（此前缺该目录时会静默回退中文） |
| 包内 `ffmpeg\ffmpeg.exe -version` | 正常输出版本号（shared 构建的 av*/sw* DLL 同目录即可） |
| 纯 CPU（`UseGpu=0`，等价「设置 → GPU 加速 → 禁用」） | `就绪（AMD Ryzen 9 5900HX with Radeon Graphics）[CPU]`，模型照常加载（模拟无显卡驱动的机器）；英文界面为 `Ready (AMD Ryzen 9 5900HX with Radeon Graphics) [CPU]` |
| 删掉 `locales\` 后仍设 `en-US` | 不崩溃，自动回退中文界面（词条库缺失的唯一后果） |
| 路径含中文、空格 | 正常启动、加载模型、写出 `Result\` |

`Result\`、`docs\` 都在包里预置，程序仍会按需自建/补写，删掉也不影响启动。

## 代码签名（打包时自动签名）

`Civra Pro.exe` 是自编译的 ML 二进制，未签名时其它机器上会显示「未知发布者」，Defender 的启发式/机器学习判定也更容易误报。签名统一由 `scripts/sign.bat` 完成，`scripts/package_installer.bat` 打包时会自动给安装程序、卸载程序和包内 `Civra Pro.exe` 各签一次。

### 证书体检（`certs\certificate.pfx`，密码见 `certs\说明.txt`）

| 项目 | 实测值 | 结论 |
| --- | --- | --- |
| 主体 / 颁发者 | `CN=civra, O=civra, C=CN`（自签名） | 能签名，但不是公共 CA 签发 |
| 有效期 | 2026-11-14 → 2036-11-11 | 有效，10 年 |
| 公钥 | RSA 2048，`sha256RSA` | 符合 Authenticode 要求 |
| 私钥 | 在 pfx 内，受密码保护 | 能签名 |
| 扩展 | 只有 SKI（`2.5.29.14`），**无 EKU** | 无 EKU = 允许所有用途，Authenticode 可用；正式证书应带 Code Signing EKU |
| 信任链 | 自签名，链止于自身 | 目标机未装该证书时 → `UnknownError`（链不受信任） |
| 时间戳 | DigiCert RFC3161，签名后已写入 | 证书过期后旧签名仍有效 |

签名实测：不装证书 → `Get-AuthenticodeSignature` = `UnknownError`（"A certificate chain processed, but terminated in a root certificate which is not trusted"）；把 `certificate.pem` 装进「受信任的根证书颁发机构」后 → `Valid`，发布者显示 `civra`。

### 用法

```powershell
scripts/build.bat                             # 编译 Civra Pro.exe（不签名）
scripts/package_installer.bat                       # 打包，并给安装程序/卸载程序/包内 exe 签名
set NOSIGN=1 && scripts/package_installer.bat       # 临时不签名（调试用）
scripts/sign.bat build\bin\x64\Release\Civra Pro.exe   # 单独签某个文件
set FORCE=1 && scripts/sign.bat build\bin\x64\Release\Civra Pro.exe  # 强制重签（默认已签名则跳过）

set CIVRA_CERT_PFX=D:\certs\x.pfx           # 换签名证书的 pfx 路径（默认自动找 certificate.pfx）
set CIVRA_CERT_SHA1=<thumbprint>            # 改用存储/令牌里的证书签名（私钥不出硬件）
set CIVRA_CERT_STORE=My                     # 配合上一行，默认 My；CIVRA_CERT_MACHINE=1 走 LocalMachine
set CIVRA_AC_CHAIN=certs\xxx.crt             # 附带中间 CA 链（signtool /ac），公共 CA 必填
set CIVRA_SIGN_PASSWORD=xxx                 # 覆盖密码（默认读 certs\*.txt 里的 password 行）
set CIVRA_TS_URL=https://xxx                # 换时间戳服务器（默认 http://timestamp.digicert.com）
```

`scripts/sign.bat` 的行为：确定签名身份（pfx 自动发现 / `CIVRA_CERT_PFX` / `CIVRA_CERT_SHA1`）→ 需要密码时从 pfx 旁的说明文件读 → 找 Windows SDK 里最新的 `signtool.exe` → 签名 + RFC3161 时间戳 → 回报签名状态。失败分类处理：只有「时间戳服务器不可达」才降级为不带时间戳重签，密码错误 / 找不到证书 / 链不可用会原样报错并返回 1。签名失败**不会**让构建失败（`scripts/build.bat` 只打 `[!]` 警告）。

### 让别的电脑认这张证书

自签名证书只有在目标机装了它之后才算「受信任」。安装包已经把证书内嵌进 `CivraSetup.exe`
（RCDATA `IDR_CERT`：打包时由 `certs\certificate.pem` 转成 DER 写进 `src\installer\certs\civra.cer`，
再由安装程序的 rc 编进资源），安装时自动写入本机 `Root` 与 `TrustedPublisher`。

其它机器需要手动补装时：

```text
certs\trust-cert.bat    # 右键 → 以管理员身份运行，写入 LocalMachine\Root 与 TrustedPublisher
```

装完后 `signtool verify /pa Civra Pro.exe` 通过，UAC 弹窗显示发布者 `civra` 而不是「未知发布者」。只应对自己控制的机器做这一步。

`certs` 目录里的 `*.pfx` 含私钥，打包脚本已显式排除，不会进入 `payload.dat`，也不会被嵌进任何可执行文件。

### 改用公共 CA 证书（BJCA）

`certs\BJCA_Code_Signing_CA5_G2.crt` **不能用来签名**，它是 BJCA 的中间 CA：

| 项目 | 值 | 含义 |
| --- | --- | --- |
| 主体 | `CN=BJCA Code Signing CA5 G2, O=BEIJING CERTIFICATE AUTHORITY, C=CN` | 中间 CA |
| 颁发者 | `CN=BJCA Global Root CA5 G2` | BJCA 根 |
| 基本约束 | `CA:TRUE, Path Length=0` | 只能签下级证书 |
| 密钥用法 | `Certificate Signing, CRL Signing` | 无数字签名用途 |
| EKU | 代码签名 `1.3.6.1.5.5.7.3.3` | 链的用途正确 |
| 证书策略 | `2.23.140.1.4.1`（CA/B Forum 代码签名基线 OV） | 属公共信任体系 |
| 私钥 | **无** | 无法签名 |
| AIA | `http://repo.bjca.cn/global/cert/BJCA_Global_Root_CA5_G2.crt` | 根证书可下载 |

要真正换成公共 CA 签名，还缺一张 **BJCA 签发的终端实体证书 + 私钥**（Subject 为 civra 或公司名），按 CA/B 规则私钥通常放在 USB Key / 硬件令牌里、证书出现在「证书管理器 → 个人」。`scripts/sign.bat` 已支持三种来源，届时不用改代码：

```bat
:: ① 令牌/存储（推荐，私钥不出硬件）
set CIVRA_CERT_SHA1=<终端证书指纹>
set CIVRA_AC_CHAIN=C:\Users\wuriu\Desktop\civra\certs\BJCA_Code_Signing_CA5_G2.crt
set FORCE=1 && scripts/sign.bat "安装目录\Civra Pro.exe"

:: ② pfx 文件
set CIVRA_CERT_PFX=D:\certs\civra.pfx
set CIVRA_SIGN_PASSWORD=<pfx 密码>
set CIVRA_AC_CHAIN=C:\Users\wuriu\Desktop\civra\certs\BJCA_Code_Signing_CA5_G2.crt
set FORCE=1 && scripts/sign.bat "安装目录\Civra Pro.exe"
```

- `CIVRA_CERT_SHA1`：从存储取证书，`CIVRA_CERT_STORE` 默认 `My`，`CIVRA_CERT_MACHINE=1` 走 `LocalMachine`
- `CIVRA_AC_CHAIN`：`signtool /ac` 把中间 CA 嵌进签名，缺了它部分机器会显示「链不完整」
- 目标机还需信任 BJCA 根（Windows 更新或手动安装上表 AIA 地址）；`trust-cert.bat` 只服务于自签名证书，切过去之后可以删掉
- 切过去之后，`certificate.pfx` / `certificate.pem` / `private_key.pem` / `certificate_request.csr` 才能安全删除；在那之前保留，否则打包出的 exe 会变成未签名

实测（pfx 模式 + BJCA 链）：`/ac` 参数确实传到了 signtool，用自签名证书拼 BJCA 链会被拒绝（`The provided cross certificate would not be present in the certificate chain.`），这正说明链参数生效、只等真实的 BJCA 终端证书。

### 边界（重要）

- **自签名证书不等于公信**：它证明文件没被篡改、给了发布者名字，但无法向陌生人证明你是谁。
- **SmartScreen 声誉是另一套系统**：基于下载量/URL 信誉的「Windows 已保护你的电脑」提示，自签名证书压不下去；EV 证书才有即时声誉。
- **Defender/杀软误报**：签名能降低「未知二进制」类启发式命中率，但不能保证不被查杀；大型 ML 权重+JIT 的二进制本身容易被误判，必要时向微软提交误报（WDSI）或加白名单。
- 若要做公网分发，建议购买 OV/EV 代码签名证书（2023 起 OV 也要求私钥存放在硬件令牌/云 HSM，不能再是 pfx 文件），届时只需换 `scripts/sign.bat` 用的证书与参数。

## 显存分配与模型格式

### 以本设备为基准的实测

开发机为 **NVIDIA GeForce RTX 3050 Ti Laptop GPU（4GB，Vulkan1：空闲 3368 MiB / 总量 3962 MiB）**，另有 AMD 核显（Vulkan0，UMA 共享内存）与 16GB 系统内存。程序通过 `ggml_backend_dev_memory` 读取所选设备的实时空闲/总量，不硬编码显存大小；自动选卡仍优先独显。

预算 = `空闲 - max(256 MiB, 8% 总量)`，本机约 **3.0 GiB**；核显 UMA 与系统内存互相挤占，改为留 25%。预算内必须同时容纳：

| 项目 | 估算依据 | 本机 0.6B Q8 实测（2048/1024） |
| --- | --- | --- |
| 解码器权重 | 只读 GGUF 头，按 `blk.N.*` 逐层累加字节数 | GPU 权重 604 MiB |
| 音频编码器权重 | `mmproj-*.gguf` 文件大小 | 204 MiB |
| KV cache | `2 × n_ctx × 层数 × kv_heads × head_dim × 2B`（F16） | 224 MiB |
| 解码器计算图 | 主要是 `n_ubatch × 词表 × 4B` 的 logits | 622 MiB |
| 编码器计算图 | 按 30s 音频整块预留，约 `2 × mmproj 大小 + 128 MiB` | 554 MiB |
| 杂项 | Vulkan 暂存、驱动、输出缓冲 | 约 64 MiB |

### 分配策略

候选档位按 `(n_ctx, n_batch/n_ubatch, 编码器位置)` 组合，逐层累加权重算出每档能放多少层，**选 GPU 层数最多的可行方案**；同等层数再依次优先「编码器在 GPU → 批更大 → 上下文更大」：

| 档 | 上下文 | 批大小 | 音频编码器 |
| --- | --- | --- | --- |
| 1 | 2048 | 1024 | GPU |
| 2 | 1536 | 512 | GPU |
| 3 | 1536 | 512 | CPU |
| 4 | 1536 | 256 | CPU |

4GB 卡上跑 1.7B 级模型的典型解是 **解码器 28/28 层留在 GPU、音频编码器放 CPU、批 512**：编码器一张 30s 计算图比多放几层解码器更贵，把显存让给解码器更划算。显存仍不足时放不下的层自动留在内存（混合推理），全部放不下则整模型回退 CPU。加载时若 Vulkan 仍然 OOM，会逐级降档重试（批减半 → 层数减少 → 编码器 CPU → 全 CPU），不会把「显存不足」误报成文件损坏。换模型时先卸载旧模型，避免新旧模型同时占着 4GB 显存导致预算误判。

状态栏 `READY` 会显示实际方案，例如 `显存 2.4/3.0 GiB · GPU 28/28 层 · 批 1024 · 编码器 GPU`；调试日志 `Civra VRAM plan: ...` 同步输出。可用环境变量手动微调：

| 变量 | 作用 |
| --- | --- |
| `CIVRA_VRAM_BUDGET_MB` | 限制本进程可用显存（MiB），例如 `1600`；0/未设置 = 自动 |
| `CIVRA_GPU_LAYERS` | 限制解码器 GPU 层数上限，例如 `20`；-1/未设置 = 自动 |

### 已安装的 1.7B 模型与实测

`resources\models\qwen3-asr\` 中安装的是 llama.cpp 官方转换版（`huggingface.co/ggml-org/Qwen3-ASR-1.7B-GGUF`，经 `hf-mirror.com` 镜像下载）：

| 文件 | 角色 | 大小 | 结构 |
| --- | --- | --- | --- |
| `Qwen3-ASR-1.7B-Q8_0.gguf` | 文本解码器 | 2,165,034,944 B（2.02 GiB） | `qwen3vl`，28 层，kv_heads 8，head_dim 128 |
| `mmproj-Qwen3-ASR-1.7B-Q8_0.gguf` | 音频编码器 | 355,709,344 B（339 MiB） | `mmproj`（clip） |

本机（4GB RTX 3050 Ti）实测：

| 模型 | 实际方案（状态栏） | 加载 | 4.46 s 音频 | 31.2 s 音频 | 推理峰值显存 |
| --- | --- | --- | --- | --- | --- |
| Qwen3-ASR-0.6B-Q8_0 | `2.4/3.0 GiB · 28/28 层 · 批 1024 · 编码器 GPU` | 1.5 s | 359~375 ms | — | — |
| Qwen3-ASR-1.7B-Q8_0 | `2.6/3.0 GiB · 28/28 层 · 批 512 · 编码器 CPU` | 2.2~2.5 s | 766~782 ms | 4.09 s（RTF 0.13） | 2264 MiB |

同一台机器、同一块 RTX 3050 Ti、0.6B-Q8、3.00 s 音频，三种后端的实测对比（`mtmd_backends: using CUDA0/Vulkan0 backend`）：

| 后端 | 加载 | 推理 | RTF | 备注 |
| --- | --- | --- | --- | --- |
| CUDA0 | 1.27 s | 281 ms | 0.09 | 首次运行无需着色器编译 |
| Vulkan0 | 1.50 s | 334 ms | 0.11 | 首次运行要先编译着色器（该次 8.0 s，之后走缓存） |
| CPU | 0.73 s | 1557 ms | 0.52 | 同上，2048 上下文 / 批 1024 |

短音频上两者已经接近（瓶颈在编码器与采样），音频越长 CUDA 的解码优势越明显；日常使用按「自动」即可，NVIDIA 卡默认走 CUDA。

两者转写结果与测试语音完全一致（「今天天气不错，我们下午三点开会。」），长音频也能完整复述。1.7B 把音频编码器留在 CPU（约 0.5 s / 30 s 音频），换来解码器 28 层全部进显存；显存更充裕的机器会自动把编码器也放回 GPU。首次推理有 Vulkan 管线编译，约慢一个数量级，第二次即回到上表速度。

旧的合并式文件 `qwen3-asr-1.7b-q8_0.gguf`（`general.architecture = qwen3asr`，音频编码器内嵌、无 `qwen3vl.*` 元数据）已从 `resources\models` 目录移除，不会再出现在「更换模型」列表里。

程序按「同名 → 同尺寸标签 → 无标签 → 第一个」的优先级配对 mmproj，避免把 0.6B 的音频投影层接到 1.7B 解码器上。

### 加载失败时用户看到的提示

界面文案只讲「出了什么问题 + 下一步怎么做」，不出现 `qwen3vl` / `mmproj` 架构名、GiB 预算、降档重试等术语；完整技术细节（失败环节、空闲/预算/需求显存、架构、重试次数）写到调试日志 `Civra model load failed: ...`，只供排查时用 DebugView 查看。

| 场景 | 界面提示 |
| --- | --- |
| 没选模型 | 还没有选择模型，请在「设置 → 更换模型」里选一个 Qwen3-ASR 模型。 |
| 文件被移动/删除 | 找不到模型文件，它可能被移动或删除了，请在「设置 → 更换模型」里重新选择。 |
| 同目录缺 `mmproj-*.gguf` | 这个模型缺少配套的音频文件（mmproj-*.gguf），请把它和模型放在同一个文件夹，并且两个文件名里的 0.6B / 1.7B 要一致。 |
| 单文件合并版（`qwen3asr`） | 这个模型文件是「单文件合并版」，本程序无法使用，请在「设置 → 更换模型」里改选随程序的 Qwen3-ASR 模型（模型与 mmproj 两个文件配套的那一项）。 |
| 解码器读取失败 | 模型文件读不出来，可能没下载完整或已损坏；显存不够时也会这样。请先重新下载模型，仍不行可改选 0.6B 模型，或在「设置 → GPU 加速」里选「仅用 CPU」。 |
| 显存不足 | 显存不足，模型放不进显卡。可关掉其它占用显卡的程序，或在「设置 → GPU 加速」里选「仅用 CPU」。 |
| mmproj 与模型不配套 | 模型和音频文件（mmproj）不配套，请让两个文件名里的 0.6B / 1.7B 保持一致，或重新下载 mmproj 文件后再试。 |

### 启动流程

启动即预加载，窗口先出现、模型随后在后台就绪，用户按下按钮时无需等待加载：

1. 窗口立即显示（显卡枚举约 200ms 的 GPU 后端注册放在窗口显示之后，不再拖住启动画面）
2. 服务线程按阶段推进，状态栏同步显示：`正在初始化推理后端...` → `正在加载识别模型...` → `正在预热推理管线...`；加载超过 1s 会在阶段文案后追加「已用时 N 秒」
   - 后端：枚举 GPU 设备（CUDA 与 Vulkan 一起注册）并自动挑独显（`EnginePickDefaultGpu`：自动模式优先 CUDA，其次独显，避免默认落到核显）；用户指定了 CUDA / Vulkan 时先在指定后端内解析，解析不到（没装 CUDA / 换了机器）退回自动挑选，因此不支持 CUDA 的机器仍旧走 Vulkan；「设置 → GPU 加速」关闭时跳过枚举，直接 CPU 推理（省约 200ms）
   - 模型：加载 Qwen3-ASR 文本解码器 + 音频编码器（mmproj）+ 可选 Silero VAD，约 1.7s
   - 预热：先用 1s 静音跑一次完整推理，把 Vulkan 管线/计算图的首次构建成本提前付掉；再跑一次带 VAD 复核的推理预热 Silero
   - 录音设备枚举同样与模型加载并行（省约 140ms）
3. 预热完成输出 `READY\t<显卡型号> · <显存方案>\t<显卡型号>\t<加速后端>`，状态栏变为“就绪（显卡型号）[Vulkan]”或“就绪（显卡型号）[CUDA]”；禁用 GPU 加速或没有可用显卡时显示“就绪（CPU 型号）[CPU]”，例如“就绪（Intel(R) Core(TM) i7-10750H）[CPU]”（型号取自 `HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\0` 的 `ProcessorNameString`，去掉频率后缀与结尾的 ` CPU`；读不到时退回“就绪（CPU）”）
4. 识别时模型常驻显存/内存，`FILE` / `MIC` 命令直接复用该上下文
5. 更换模型会重建服务线程：新模型加载成功后才释放旧模型，选到损坏文件时仍可用原模型；关闭窗口时停止服务并回收线程

预热收益（Qwen3-ASR-0.6B Q8_0，RTX 3050 Ti）：

| 场景 | 耗时 |
| --- | --- |
| 不预热（Vulkan 管线缓存为空，如首次安装/更新驱动后） | ~11 s |
| 预热后（7.1 s 语音，含音频编码 + 39 token 解码） | ~0.24 s |
| 预热后（3 s 短句，实时链路单段） | ~0.16 s |

启动实测（RTX 3050 Ti，模型 0.96 GB）：

| 阶段 | 耗时 |
| --- | --- |
| 进程启动 → 窗口出现 | ~165 ms（显卡枚举已移出启动路径） |
| 后端枚举（Vulkan 注册） | ~190 ms |
| 加载识别模型（解码器 + mmproj）+ VAD | ~1.6 s |
| 预热推理管线 | ~0.5 s（首次装机或更新驱动后约 11 s，之后走 Vulkan 管线缓存） |
| 窗口出现 → 按钮可用（就绪） | ~2.4 s |

### 界面

- **按住开始识别** — 按住按钮进行麦克风实时识别，松开结束（能量 VAD 自动断句）
- **选择音频文件** — 选择音频文件（wav/mp3/flac/ogg/m4a）自动识别
- **保存结果 / 复制结果 / 清空**
- **设置 → 更换模型** — 在 `resources\models` 目录下的识别模型（`*.gguf`）之间切换，支持浏览文件（音频编码器 `mmproj-*.gguf` 自动按同目录查找，不会出现在列表中）
- **设置 → 更换麦克风** — 在已检测到的输入设备间切换
- **设置 → 更换颜色** — 暗 / 亮 / 跟随系统
- **设置 → 识别灵敏度** — 低 / 标准 / 高
- **设置 → 识别的语言** — 自动（默认）/ 常用 10 种 / 更多语言（共 30 种）。选择即保存到注册表，立刻生效，不需要重新加载模型
- **设置 → 界面语言** — 中文 / English，切换后立即生效（无需重启），选择保存在注册表 `UiLanguage`
- **设置 → GPU 加速** — 启用 GPU 加速 / 仅使用 CPU；**NVIDIA 显卡可在 CUDA 与 Vulkan 之间自由选择**（同一块卡会分别列出「CUDA 加速：型号」「Vulkan 加速：型号」两条，可各选一次对比速度），多显卡机器还可指定具体显卡；没有 CUDA 设备的机器只列出 Vulkan（自动优先独显）。选择即保存到注册表（`HKCU\Software\civra\recognize_gui`，键为 `GpuBackend` + `GpuDeviceIndex`，旧版本的 `GpuDevice` 会自动迁移），切换后自动重建识别服务、重新加载模型，状态栏会显示实际生效的后端与显存方案（如 `Vulkan · 显存 2.1/3.0 GiB · GPU 28/28 层 …`）

- **设置 → 开机自启动** — 读写的是一条 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` 下的 `Civra Pro` 值，因此 **Windows「设置 → 应用 → 启动」和任务管理器「启动应用」里也能看到并开关同一项**；程序里改、系统里改都算数（开关状态每次都从注册表读，进设置页时刷新一次，用户在系统里关掉后开关不会假装还开着）。Windows 关掉启动项时只在 `...\Explorer\StartupApproved\Run` 里打禁用标记、不删值，所以本程序把「值存在且未被禁用」才算开启，重新打开时会把禁用标记一并清掉。启动项命令行带 `--autostart` 参数：开机启动时主程序识别到该参数后静默驻留系统托盘，不弹出主界面（也不弹后台运行气泡）；手动从开始菜单 / 桌面快捷方式启动不带该参数，仍正常打开主界面
- **设置 → 关闭窗口时最小化到托盘** — 开启时点 × 只收进托盘（`WM_CLOSE` 被拦下改为隐藏窗口），服务与识别流程照常运行；关闭时点 × 直接退出
- **单实例运行** — 同一登录会话只允许运行一个 `Civra Pro.exe`（`Local\CivraPro_App_SingleInstance` 命名互斥体）；重复启动不会重复初始化界面、加载模型或启动识别服务，而是把已运行实例的主窗口（含已收进托盘的）带到前台后立即退出
- **首次运行关闭窗口时的选择框** — 第一次点 × 会弹一次「开机自启动 / 关闭窗口时最小化到托盘」两个开关（预先按当前状态摆好），确定后按新选择决定收托盘还是退出；选过就不再打扰（`StartupTipDone` 记录）。安装程序不设开机自启动，装完第一次关窗口时就由这里问用户

界面风格（Fluent / WinUI 风格）：

- 圆角按钮，统一 32px 高度、统一 8px 间距，宽度按文案自适应
- **所有按钮统一使用 Windows 系统主题色（Accent Color）**，带悬停 / 按下 / 禁用状态
- **跟随系统主题**：自动适配浅色 / 深色（含深色标题栏），主题色或深浅色变化时界面自动刷新
- **自适应布局**：缩放窗口时整窗重绘，页脚信息与状态栏按可用宽度重新排布

## 架构

| 文件 | 说明 |
| --- | --- |
| `recognize_gui.cpp` | Win32 界面、消息循环、服务生命周期 |
| `asr_engine.*` | llama.cpp + mtmd 封装：设备枚举与显存预算、GGUF 逐层布局解析、模型加载（解码器 + 音频编码器）、推理、ffmpeg 解码 |
| `asr_silero.*` | Silero VAD v5 的 ggml 实现（STFT → 4×Conv1D → LSTM → Conv1D），纯 CPU 单帧推理 |
| `asr_service.*` | 进程内服务线程 + 行协议（等价的“子进程”协议）；后台模型留存策略的释放/回载执行 |
| `asr_resource_monitor.*` | 后台资源监控：系统内存、DXGI 显存预算、全屏高负载与用户空闲采样及阈值判定 |
| `asr_mic.*` | WASAPI 共享模式采集 + 16kHz 单声道重采样 |
| `asr_vad.*` | 能量 VAD 分段器（双阈值滞回 + 预卷 + 停顿/超长/自锁三种收尾），与采集解耦，可离线回放 |
| `i18n.*` | 界面多语言：加载 `locales\*.txt` 词条库、按中文原文查表（含拼接文本的片段替换） |
| `startup_reg.*` | 开机自启动：读写 `HKCU\...\Run` 的 `Civra Pro` 值，并同步 `StartupApproved\Run` 的禁用标记（与系统「启动应用」双向一致） |
| `scripts/build.bat` / `scripts/build.bat` | 构建（MSVC）；链接成功后调用 `scripts/sign.bat` 签名 |
| `scripts/package_installer.bat` | 安装程序打包：暂存 → 同时生成完整包/更新包 `payload.dat` → 编译卸载程序/安装程序 → 签名 → 输出 `Release\<版本>-full\` 与 `Release\<版本>-update\` |
| `src\installer\` | `CivraSetup.cpp`（安装程序，内嵌卸载程序资源）、`CivraUninstaller.cpp`（独立卸载程序）、共享的 `installer_common.h` |
| `scripts/sign.bat` | Authenticode 签名：发现 `certificate.pfx`、取密码、找 `signtool.exe`、加时间戳、回报状态 |
| `certs\` | 自签名签名证书（`certificate.pfx` 等）、BJCA 中间 CA 链（`BJCA_Code_Signing_CA5_G2.crt`）、`trust-cert.bat`（在目标机安装自签名信任） |

### 界面多语言（Language 目录）

界面文案统一由 `locales` 目录下的词条库翻译，词条以**中文原文**为键，缺词条时回退显示中文（语言库不完整也不会出现空白标题）：

| 文件 | 说明 |
| --- | --- |
| `locales/zh-CN.txt` | 中文词条清单（原文即词条，主要用于对照与维护模板） |
| `locales/en-US.txt` | 英文词条库，格式 `中文原文=English text` |
| `locales/help-en-US.txt` | 英文使用说明；英文界面下「设置 → 使用说明」写入 `docs\Instructions.txt`，该文件缺失时回退中文说明 |

- 加载：程序启动时调用 `i18n::Load(locales\目录, 语言)`，切换语言时重新加载并即时刷新标题、按钮、菜单与状态栏
- 查表：`i18n::Tr()` 精确匹配；`i18n::TrText()` 先整体匹配，再按词条替换拼接文本中的片段（如 `就绪（显卡）[Vulkan]` → `Ready (GPU) [Vulkan]`）
- 覆盖范围：菜单项、窗口/控件标题、消息框、状态栏、文本框（加载中/加载失败这类系统提示）、文件对话框过滤器、关于窗口、使用说明（英文说明单独存放在 `locales` 下）
- 先翻译再截断：状态栏文本与文本框提示都要「先按词条翻译、再按可用宽度省略」；顺序反了会拿截断后的半句去查表，整句词条匹配不到，只剩零散片段，长句就会变成「中文 + 几个英文词」
- 不翻译的内容：识别结果（用户内容）永远原样显示；文本框里的系统提示（加载中、加载失败原因）在切换语言时按新语言重画
- 新增语言：在 `locales` 下新建 `<语言代码>.txt`（如 `ja-JP.txt`），再在 `i18n.h` 的 `Lang` 枚举与 `FromCode()` 中加一项、在设置菜单里加一个菜单项即可

### 行协议（服务线程 → 界面回调）

| 方向 | 内容 | 说明 |
| --- | --- | --- |
| 输出 | `STATUS\t<文本>` | 加载进度 |
| 输出 | `READY\t<后端> · <显存方案>\t<显卡型号>\t<加速后端>` | 模型就绪：显卡型号 + 实际显存分配 + 状态栏用的显卡型号与加速后端（`Vulkan` / `CUDA`，CPU 推理时为空） |
| 输出 | `PARTIAL\t<文本\|百分比>` | 麦克风中间结果 / 文件识别进度 |
| 输出 | `RESULT\t<文本>` | 一句或整段识别结果 |
| 输出 | `ERROR\t<原因>` | 出错信息 |
| 输出 | `END` | 当前命令结束（必定输出） |
| 输出 | `MICSTATE\topen\t<毫秒>` / `MICSTATE\tclosed` | 调试用设备开关事件，界面忽略未知内容 |
| 输入 | `FILE\t<音频路径>` | 识别音频文件（30 秒分段） |
| 输入 | `MIC\t<设备索引>\t<停止文件>` | 开始麦克风识别，停止文件出现即结束（设备未开则先打开，松开后保活 10 秒） |
| 输入 | `MICDEV\t<设备索引>` | 只约定下次使用的设备，不打开设备（`-2` 关闭、`-1` 默认设备） |
| 输入 | `MICWARM\t<设备索引>` | 悬停预热：打开设备但不识别，抵消 WASAPI 打开耗时 |
| 输入 | `QUIT` | 退出服务线程 |

## 后台模型留存（高负载自动释放 / 空闲自动回载）

启动预加载后模型默认常驻显存/内存；为避免后台常驻影响游戏等重负载程序，服务线程按资源监控策略在需要时释放模型、空闲时再自动回载，识别行为与界面协议保持兼容。

### 资源监控方式（`src/core/asr_resource_monitor.*`）

每 1500 ms 采样一次，只做只读的系统查询，不安装驱动、不注入进程、不依赖第三方组件：

| 信号 | 接口 | 用途 |
| --- | --- | --- |
| 系统内存 | `GlobalMemoryStatusEx`（物理内存总量 / 可用量） | 计算内存占用率 `(total-avail)/total` |
| 显存压力 | DXGI `IDXGIAdapter3::QueryVideoMemoryInfo`（`DXGI_MEMORY_SEGMENT_GROUP_LOCAL`） | 取当前预算最大的一块独显（专用显存 ≥ 512 MiB），得到本进程显存预算与占用，计算 `预算/独显总量` 与 `占用/预算`；其它程序（游戏）大量占显存时系统会压缩本进程预算 |
| 高负载/游戏场景 | `SHQueryUserNotificationState` | 独占全屏 3D（`QUNS_RUNNING_D3D_FULL_SCREEN`）、全屏应用（`QUNS_BUSY`）、演示模式（`QUNS_PRESENTATION_MODE`）视为高负载场景 |
| 前台/后台 | `GetForegroundWindow` + `GetWindowThreadProcessId` | 前台顶层窗口属于本进程时视为「软件处于前台」：前台期间禁止模型进入待机，回到前台立即回载模型以保证响应速度 |
| 用户空闲 | `GetLastInputInfo`（无符号 tick 差值处理回绕） | 距最后一次键盘/鼠标输入的秒数，用于判断「电脑空闲」 |

采样失败或没有独显（纯核显/CPU 推理）时对应信号视为无压力，只依靠其余可用信号判断，不会误释放。

### 触发条件与阈值

| 场景 | 触发条件（需连续采样确认） | 恢复条件 |
| --- | --- | --- |
| 游戏/全屏高负载 | 连续 2 次采样（约 3 s）处于独占全屏 3D / 全屏应用 / 演示模式 | 退出全屏后重新进入空闲判定 |
| 系统内存紧张 | 连续 2 次采样内存占用率 ≥ 90% | 占用率 ≤ 80% 且可用物理内存 ≥ 1 GiB |
| 显存紧张 | 连续 2 次采样本进程 Local 预算 ≤ 独显专用显存的 55%；或预算被压缩（< 80%）且本进程占用 ≥ 预算 95% | 预算 ≥ 独显专用显存的 70%，且占用回落到预算 90% 以下（预算未压缩时） |
| 空闲回载 | 模型处于已释放状态，无压力状态连续 3 次采样（约 4.5 s），且距最后一次键鼠输入 ≥ 30 s | 自动回载模型并预热 |

- **前台优先**：本进程主窗口处于系统前台时，无论资源压力是否满足，`ShouldPark` 一律返回 false（服务端释放前还会实时复查一次前台归属），保证前台识别响应速度；若模型此前在后台已被释放，切回前台后下一次采样（≤1.5 s）即立即回载，不受空闲时长与卸载冷却限制（仅受加载失败后的 30 s 退避限制）。
- **后台释放**：只有软件处于后台时才允许按上面的阈值释放模型；后台空闲回载仍沿用「无压力连续 3 次 + 空闲 ≥ 30 s + 10 s 冷却」的保守策略。
- 触发采用「连续 2 次确认」防抖，恢复采用「连续 3 次 + 迟滞阈值」，避免临界波动导致反复加载/卸载。
- 卸载后至少冷却 10 s 才允许自动回载；自动回载失败则退避 30 s 再试，期间识别请求仍可按需回载。
- 默认阈值可通过环境变量调整：`CIVRA_MODEL_PARK=0` 完全关闭自动释放/回载（退回旧版常驻行为）；`CIVRA_MODEL_IDLE_RELOAD_SEC=<秒>` 调整空闲回载所需空闲时长（默认 30，最小 5）。

### 释放与回载的执行时机

- **自动释放**：仅在服务线程空闲循环里执行，且要求同时满足「当前没有麦克风会话（`micActive` 为假）、识别队列为空（`jobPending == 0`）、没有待处理命令」。识别进行中/有排队语音段时绝不释放，避免打断现有识别流程。释放前加 `g_engineMtx` 串行化，调用 `g_engine.Unload()` 释放解码器、音频编码器、KV/计算图与 Silero VAD，随后用 `SetProcessWorkingSetSize(-1,-1)` 让系统立即回收工作集，并顺手关闭保活中的麦克风设备。
- **空闲自动回载**：模型处于释放态且满足恢复条件时，在服务线程空闲循环里按启动时保存的 `EngineConfig` 重新 `Load`，重新应用当前灵敏度/语种设置，并执行与启动流程一致的 1 s 静音预热（普通推理 + VAD 复核）。
- **按需回载（无感兼容）**：模型处于释放态时收到 `FILE` / `MIC` 命令，或悬停预热 `MICWARM`，会先用同一份配置回载模型再执行原流程；若当前资源仍不足以加载，由引擎既有的逐级降档/回退 CPU 逻辑兜底，失败则沿用原有 `ERROR` + `END` 协议返回，界面不会卡死。`MICWARM` 回载失败后 5 s 内不重复尝试，避免悬停反复触发重试。

### 与现有功能/服务的兼容性保障

- **协议兼容**：原 `FILE` / `MIC` / `MICDEV` / `MICWARM` / `QUIT` 命令与 `STATUS` / `READY` / `PARTIAL` / `RESULT` / `ERROR` / `END` 行协议完全不变；仅新增 `MODELSTATE\tparked|loading|loaded` 通知行。界面只在该行到达且处于空闲态时更新状态栏（待机提示 / 恢复原就绪文案），旧界面/未知行自动忽略。`MICSTATE\topen|closed` 由调试行升级为界面判断麦克风就绪的依据（复用已打开设备时也会补发一条 `open`，耗时 0）。
- **输入法加载态**：后台按 Alt+S 时输入法不再直接显示麦克风图标，而是先进入 `ImeState::Preparing` 并显示加载中图标（`ImePopup::Mode::Loading`）。加载图标由 WinUI3 原生 `ProgressRing` 绘制：`ImePopup` 在 Loading 模式下通过 `DesktopWindowXamlSource`（XAML Island）在弹窗图标区域托管 `ProgressRing`，按显示器 DPI 矢量抗锯齿渲染并带原生旋转动画，不抢焦点；若 XAML Island 初始化或显示失败则自动回退到原有 GDI 抗锯齿圆环，保证输入法流程不受影响。界面同时追踪服务端 `READY`/`MODELSTATE loaded`（模型已加载）与 `MICSTATE open`（麦克风已打开）；只有两者都满足才调用 `CheckImeReady` 切换到录音态和麦克风图标。准备期间松开快捷键会取消本次会话并复用原有 `ERROR` + `END` 回收路径，不改变选中文字提交/取消逻辑。
- **引擎复用**：不改 `AsrEngine` 的加载、显存规划与降级重试逻辑；回载复用启动时解析后的配置（后端、设备、线程、显存预算、层数上限），灵敏度/语种在每次 `Load` 后重新下发，`SetSensitivity` / `SetLanguage` 在模型待机时仍只写原子值、下一次回载自动生效。
- **并发安全**：所有 `g_engine` 操作（加载、卸载、转写、设置）都由 `g_engineMtx` 串行化；自动释放只发生在服务主循环且确认无在途识别，工作线程已持有同一把锁，不存在边推理边卸载的竞争。
- **服务生命周期**：`AsrServiceStart` / `AsrServiceStop` / 更换模型 / 切换 GPU 等仍走原有「停线程 → 重建服务」流程；退出时确保释放模型。`g_modelLoaded` 在每次服务结束时复位，不会把旧状态带到新服务。
- **故障兜底**：回载失败保留待机状态并按 30 s 退避重试；可随时用 `CIVRA_MODEL_PARK=0` 关闭整个优化恢复旧行为。调试可设 `CIVRA_ENGINE_LOG=1` 或查看 DebugView 中的 `Civra model park/resume trigger` 日志。

## 多语言识别

Qwen3-ASR 自带语种识别（LID），输出形如 `language Chinese<asr_text>正文`，默认「自动」档就是靠它逐句判断。0.6B 与 1.7B 的语言支持完全一致：

- **30 种语言**：中文、英语、粤语、日语、韩语、法语、德语、西班牙语、俄语、葡萄牙语、意大利语、阿拉伯语、印地语、泰语、越南语、印尼语、马来语、菲律宾语、土耳其语、波斯语、荷兰语、瑞典语、丹麦语、芬兰语、波兰语、捷克语、希腊语、匈牙利语、马其顿语、罗马尼亚语
- **22 种汉语方言**：安徽、东北、福建、甘肃、贵州、河北、河南、湖北、湖南、江西、宁夏、山东、陕西、山西、四川、天津、云南、浙江、粤语（香港）、粤语（广东）、吴语、闽南语——不单列菜单项，靠「中文」覆盖

差别在精度而非语言覆盖：同一个语种识别准确率 1.7B 97.9%、0.6B 96.8%；中文方言与带口音英语差距更明显（KeSpeech 方言 5.10 vs 7.08，CV-en 7.39 vs 9.92）。所以「设置 → 识别的语言」只影响用哪种语言解码，不改变能识别哪些语言。

实现方式与官方 `qwen_asr` 的 `language=` 参数一致：指定语种时不改 system prompt，而是在最后一条 assistant 消息上做前缀（prefill），也不闭合该轮，等价于官方的 `continue_final_message=True`：

```
<|im_start|>system
You are a helpful assistant<|im_end|>
<|im_start|>user
<|audio_start|>…<|audio_end|><|im_end|>
<|im_start|>assistant
language Japanese
```

模型因此直接续写正文，跳过语种判定；不指定时结尾停在本轮起始处，由模型自己吐 `language xxx`。语言名必须是官方英文全名（`Chinese`、`Cantonese`…），表定义在 `asr_engine.h` 的 `AsrLanguageTable`（0 = 自动，i ≥ 1 = 表内第 i 项），界面按语言代码持久化到注册表 `locales` 值，避免表顺序变动选错。

实测（1.7B，英语语音 + 指定日语）：输出 `天気はいい今日。私たちは午後三時に会議をします。`；中文 / 日语音频指定本语种时与自动档结果一致，说明前缀既生效又不干扰正常识别。

## 麦克风防幻听

识别模型对「有能量但不是人声」的输入（风扇、键盘、外放音乐）会高置信度地输出幻听文本（字幕组用语、孤立数字等），纯能量 VAD 挡不住。实时链路因此做了三层过滤：

1. **能量 VAD 分段**（`asr_vad.*`）：双阈值滞回 + 300ms 预卷，停顿 440ms 切句，段长上限 12s，底噪自锁保护；
2. **Silero VAD 人声复核**（`asr_silero.*`）：`models/vad/ggml-silero-v5.1.2.bin`（约 885 KB，可选）判定整段是否含人声，不通过则不进 GPU 推理；
3. **模型语种判定 + 置信度 + 文本形态**：Qwen3-ASR 输出 `language None` 表示判定无人声，再用 token 概率均值、单字/纯数字短串、字数与时长比例（正常中文 ≥1 字/秒）联合判定。

缺失 VAD 模型时会自动降级为「能量 VAD + 置信度」两层，功能不受影响。

识别灵敏度可在「设置 → 识别灵敏度」中切换，三档共用同一组阈值（`asr_engine.h` 的 `GetSensitivityParams`）：

| 档位 | 能量 VAD 进入 / 维持 | 绝对下限 | Silero 峰值 / 占比 | 适用场景 |
| --- | --- | --- | --- | --- |
| 低 | 3.8× / 2.4× | 0.017 | 0.62 / 0.30 | 环境嘈杂，宁漏不错 |
| 标准（默认） | 3.0× / 2.0× | 0.014 | 0.55 / 0.25 | 常规使用 |
| 高 | 2.2× / 1.6× | 0.010 | 0.45 / 0.15 | 小声说话、离麦克风较远 |

三档相对上一版各严格一级（门槛整体抬高）：现在的「标准」等于上一版的「低」，现在的「高」等于上一版的「标准」，「低」在上一版「低」的基础上再严一档。目的是让键盘声、风扇声、隔壁说话这类外界干扰更难触发识别；正常音量近距离说话仍可正常使用，若觉得要说得很大声才触发，切到「高」即可。

选择会写入 `HKCU\Software\civra\recognize_gui\Sensitivity`，下次启动沿用；切换后立即生效，不需要重新加载模型。

## 按下即识别

录音设备改为**按需打开**：常驻打开会让 Windows 一直显示「麦克风正在使用」，其它程序也可能抢不到设备。现在的时机：

| 时机 | 动作 |
| --- | --- |
| 模型就绪 | 只约定设备号（`MICDEV`），完全不碰录音设备 |
| 鼠标移到「按住开始识别」上 | `MICWARM` 预热：先把设备开好但不识别（实测打开 344 ms），把开销放在按下之前 |
| 按下（`MIC`） | 设备已开则立刻采集；没开就当场打开（`Start` 返回后 8 ms 内拿到首帧） |
| 松开 | 读完设备缓冲 → 切句 → 等识别队列出完 → `END`；设备继续保活 10 s（`kMicIdleCloseMs`），连续按不必重新等 |
| 空闲 10 s / 换设备 / 退出 | 关闭设备，系统的麦克风使用提示随之熄灭 |

在不常驻占用设备的前提下，靠两件事保证「不漏字」：

- **悬停预热**：鼠标移入到真正按下通常有几百毫秒，正好抵消 WASAPI 的打开耗时。实测「预热 → 按下」不再重开设备，松开后 470 ms 出结果；
- **采集与识别解耦**：切句仍在采集循环里（微秒级），识别交给单个工作线程按序执行。以前转写那 0.4~4 s 里，设备音频只能塞进 200 ms 的驱动缓冲、多出来的直接丢，连续说话就会漏字；现在采集一秒不停，结果按说话顺序输出，`END` 等队列排空后才发。

其余防漏字细节不变：

| 环节 | 处理 |
| --- | --- |
| 松手瞬间的尾音（设备侧还有 ~200 ms 没读出来） | 停止时先把设备缓冲读干净，再切句输出，末尾不吞字 |
| 短促指令（「好」「停」约 150~300 ms） | 最短语音门槛 250 ms → 160 ms；单字短句（≤0.8 s）不再当幻听丢弃 |
| 安静房间里的底噪冷启动 | 底噪按档位下限起算 + 快降慢升，按下即用正确阈值（不占用待机时间预热） |
| 识别中设备被拔掉/被独占 | 立刻 `ERROR` + `END`，界面不会一直等 |

实测（探针直接驱动服务）：就绪后零占用 → `MICWARM` 344 ms 打开设备 → 空闲 12 s 自动关闭 → 预热后再按不重开设备、松开 470 ms 出结果 → 会话后保持打开、再空闲 12 s 关闭。

子线程只做识别，引擎用 `g_engineMtx` 串行化（文件识别与麦克风识别不会同时进同一个上下文）。

## 依赖

- **llama.cpp / ggml + mtmd** — 离线推理引擎（Vulkan GPU 后端，可选 CUDA 后端；`mtmd` 负责音频编码与 token 化）
- **Qwen3-ASR**（Apache-2.0）— 识别模型（0.6B / 1.7B 均可，需 llama.cpp 版 GGUF），自带 52 种语言自动判定
- **Silero VAD v5**（可选，MIT）— 实时人声判定，缺失自动降级
- **WASAPI** — 麦克风音频采集（系统原生，无需第三方库）
- **ffmpeg** — 音频格式转换（文件识别时使用，可外置）
