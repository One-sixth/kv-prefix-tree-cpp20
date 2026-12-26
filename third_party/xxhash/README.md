# xxHash（vendored header-only）

| 项 | 值 |
|---|---|
| 版本 | 0.8.3（`XXH_VERSION_MAJOR/MINOR/RELEASE = 0/8/3`） |
| 来源 | `/mnt/data_ssd/LLM/project-maya/third_party/llama.cpp/vendor/hash/xxhash/`（只读参照老分支；上游 https://github.com/Cyan4973/xxHash ） |
| 文件 | `xxhash.h`、`LICENSE` |
| 许可证 | BSD-2-Clause（全文见 `LICENSE`） |
| 用途 | 提供 `XXH3_64bits_withSeed` / `XXH3_128bits_withSeed`，保证 Linux/Windows 内容寻址哈希逐字节一致 |

## 完整性（SHA-256）

- `xxhash.h`: `1d5a18c925f71a9c2d8424742df47492f846f9890e3e8c55d201e4729d9e3d6d`

## 说明

- 仅作单翻译单元 header-only 使用：`#define XXH_INLINE_ALL` 只允许出现在库内部私有编译单元（设计文档约定为 `src/hash_xxh3.cpp`），公共头不得定义该宏，避免宏与 `static` 函数泄漏到用户 TU。
- 默认 `PVS_USE_SYSTEM_XXHASH=OFF` 使用本目录；开启系统模式时需保证系统 xxhash ≥ 0.8.0 且支持 `XXH3_128bits_withSeed`。
