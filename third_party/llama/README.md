# llama.cpp 预编译依赖

本目录提供 Civra Pro 构建所需的 llama.cpp / ggml / mtmd 头文件与 Windows x64 静态库：

- `include/`：与所用 llama.cpp 版本匹配的头文件（随 Git 跟踪）。
- `lib/`：预编译静态库（`.lib`，通过 Git LFS 存储，克隆前请执行 `git lfs install`）。

| 库 | 说明 |
| --- | --- |
| `llama.lib`、`mtmd.lib`、`ggml.lib`、`ggml-base.lib` | 推理与多模态（音频编码 / token 化） |
| `ggml-cpu.lib` | CPU 后端 |
| `ggml-vulkan.lib` | Vulkan GPU 后端（`-DGGML_VULKAN=ON -DBUILD_SHARED_LIBS=OFF` 自编译） |
| `ggml-cuda.lib`、`vendor-hash.lib` | CUDA 后端（CUDA 13 编译，`-DGGML_CUDA=ON -DCMAKE_CUDA_ARCHITECTURES=75;80;86;89;90;100;120;121`） |

## 重新获取

若需重新编译（官方 Windows 预编译包不含 Vulkan 后端），请使用与原来一致的 llama.cpp 版本：

```bash
cmake -B build -G "Visual Studio 17 2022" -A x64 \
  -DGGML_VULKAN=ON -DGGML_CUDA=ON -DBUILD_SHARED_LIBS=OFF \
  -DCMAKE_CUDA_ARCHITECTURES="75;80;86;89;90;100;120;121"
cmake --build build --config Release
```

将生成的 `.lib` 复制到本目录的 `lib/`，头文件复制到 `include/`。

llama.cpp 采用 MIT 许可证，详见其上游仓库。
