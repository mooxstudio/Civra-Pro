# 模型文件（不随 Git 仓库分发）

本目录存放程序运行所需的本地模型文件。由于体积较大（0.6B + 1.7B 合计约 3.3 GB），
`*.gguf` 与 `*.bin` 已加入 `.gitignore`，请按下面的目录结构自行放置。

```text
resources/models/
├── qwen3-asr/
│   ├── Qwen3-ASR-0.6B-Q8_0.gguf
│   ├── mmproj-Qwen3-ASR-0.6B-Q8_0.gguf
│   ├── Qwen3-ASR-1.7B-Q8_0.gguf            （可选）
│   └── mmproj-Qwen3-ASR-1.7B-Q8_0.gguf     （可选）
└── vad/
    └── ggml-silero-v5.1.2.bin
```

## 下载来源

- Qwen3-ASR GGUF（llama.cpp 格式，音频编码器为独立的 `mmproj-*.gguf`）
  - Hugging Face：`ggml-org/Qwen3-ASR-0.6B-GGUF`、`ggml-org/Qwen3-ASR-1.7B-GGUF`
  - 国内可用镜像：`https://hf-mirror.com/`
  - 下载后保持上表文件名不变，识别模型与 `mmproj` 的规模标签（0.6B / 1.7B）需配套。
- Silero VAD v5：`ggml-silero-v5.1.2.bin`，放入 `resources/models/vad/`。
- 可在官网`https://mooxstudio.rth1.xyz/`下载

## 说明

- 打包脚本只把 0.6B 模型与 `vad/` 收进安装包，1.7B 模型会跳过，不会进入 `payload.dat`。
- 程序在开发态（源码树）从 `resources/models/` 读取模型，安装后从程序目录的
  `resources/models/` 读取，两者路径一致。
