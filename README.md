# kv-prefix-tree-cpp20

通用 C++20 跨平台 KV 前缀树与内容寻址缓存库。从老分支 Hy4 的磁盘/内存前缀树实现中抽出通用层，以 Policy/Concepts 与回调注入隔离模型专有逻辑，可在 Linux（GCC/Clang）与 Windows（MSVC）构建。

> 权威设计文档：`/mnt/data_ssd/LLM/project-maya-our/research/KV_PREFIX_TREE_COMMON_CPP20_DESIGN.md`
> 抽象来源（只读参照）：`/mnt/data_ssd/LLM/project-maya` @ `4293ffdd` 的 `src/hy4/hy4_kv_{store,index,codec,lock}.hpp`
> 第三方依赖声明：`third_party/sqlite/README.md`、`third_party/xxhash/README.md`

## 1. 定位与边界

**做什么：**

- SQLite 前缀树账本（`Ledger`）：严格前缀父链、向上 touch、叶子优先 LRU evict、引用计数保护、坏块链式过期、GC、索引自愈。
- 内容寻址分片存储（`Store`）：幂等 `rid`/`content_id` 派生、分片与 aux blob 原子落盘、magic + XXH3-128 trailer 完整性校验、读时内容 id 复核、`save_append` 父块复用。
- 缓存与编排：`RamBlockCache`（内容 id 键 LRU 读缓存）、`CatalogCache`、`SharedCatalogDb`、`write_mutex` 串行化、`AdmitArbiter`（最长严格前缀 + annex 钳位 + ranked 候选）、`AsyncBoundaryWriter`。
- OS 适配层（`platform_u8.hpp` / `DirLock`）：目录排他锁、文件身份、进程 PID、原子替换覆盖、UTF-8 路径工具。

**不做什么：** 不认识 KV 行几何布局、不管理显存/VRAM、不涉及 GPU/CUDA/HIP、不做模型推理调度。这些全部由调用方通过 Policy 注入。

## 2. 与老分支 Hy4 实现的关系

| 老分支（`4293ffdd`） | 通用库对应 | 处理方式 |
|---|---|---|
| `hy4_kv_index.hpp` | `include/kv_prefix_store/ledger.hpp` + `src/ledger.cpp` | 通用算法保留；`tokens` 宽度模板化、目录名参数化、SQLite 头用 PIMPL 隐藏 |
| `hy4_kv_store.hpp` | `include/kv_prefix_store/block_store.hpp` | 通用流程保留；`Hy4Expect`/`Pic`/`Kind` 由 `PayloadPolicy` 接管，`save_append` 复用规则抽为 `reuse_parent` 回调 |
| `hy4_kv_codec.hpp` | `include/kv_prefix_store/hash.hpp` + `src/hash_xxh3.cpp` | 抽出 XXH3 增量、`seal`/`unseal`、小端头读写；几何指纹交 `Identity::fingerprint()` |
| `hy4_kv_lock.hpp` | `include/kv_prefix_store/platform.hpp` + `src/platform_{posix,win}.cpp` | POSIX `flock` 与 Win32 `LockFileEx` 双实现 |
| `hy4_model.hpp:30-114` 前缀仲裁 | `include/kv_prefix_store/admit.hpp` | `PicRef` 泛化为 `Annex` |
| `hy4_main.cpp` `BoundaryWriter` | `include/kv_prefix_store/async_writer.hpp` | 异步队列 + `index.db` 身份重开逻辑通用化 |

**兼容目标（阶段 0 冻结契约）**：磁盘格式与内容 id 逐字节兼容老分支，使老缓存目录可直接被通用库读写；默认 `CheckpointCodec` 保持老布局（magic、小端字段、XXH3-128 trailer）。

## 3. 支持矩阵

| 平台 | 编译器 | 标准 | SQLite | XXH3 | 状态 |
|---|---|---|---|---|---|
| Linux | GCC ≥ 10、Clang ≥ 10 | C++20 | 默认内嵌 amalgamation（3.50.4），可选系统 `SQLite::SQLite3` | 默认 vendored header-only（0.8.3） | 目标平台 |
| Windows | MSVC 19.30+（VS2022 推荐） | C++20（`/utf-8 /permissive- /Zc:__cplusplus`） | 默认内嵌 amalgamation，可选 vcpkg `sqlite3` | 默认 vendored header-only | CI `windows-latest` 验证 |

禁用 GNU 扩展（`__attribute__` / `__builtin_*`），统一使用 `[[maybe_unused]]`、`std::has_single_bit` 等标准设施；结构体一律显式小端 `put_u32/get_u64` 落盘，禁止 `reinterpret_cast` 写盘。

## 4. 快速上手

最小使用流程（骨架见设计文档 §5.4，正式示例由 `examples/minimal_store.cpp` 提供）：

1. 定义 `TokenT`（默认 `std::int32_t`）、`AnnexT`、`Identity`、`PayloadPolicy`、`HashPolicy`。
2. 以 `std::filesystem::path` 指定缓存根目录；先获取 `DirLock`（锁文件位于 `<abs_root>.engine.lock`，在缓存目录外，便于运维整目录清理）。
3. 打开 `Ledger<TokenT>`；调用 `Store<Policy>::save` 写对齐前缀，返回内容摘要 `rid`。
4. 请求到达时 `load_catalog` + `AdmitArbiter::pick_ranked` 选最长严格前缀候选，`materialize` 后由 `PayloadPolicy::apply` 铺回调用方 live 缓存，并 `touch_catalog` 向上刷新 LRU。
5. 由调用方按容量策略周期性触发 `gc` / `evict`。

`PVS_BUILD_EXAMPLES=ON` 可构建 `minimal_store` 与 `hy4_adapter_skeleton`。

## 5. Policy 注入说明

| 注入点 | 职责 | 老分支对应 |
|---|---|---|
| `Token` / `Annex` concepts | token 宽度与附带事实（如图片位置/签名） | `int32_t` / `std::pair<int64_t,uint64_t>` |
| `Identity::fingerprint()` | 引擎版本、几何、pack 文件清单、消融等标签 | `slot_identity()` + cvec 标签 + swatail |
| `PayloadPolicy` | `prepare_block` / `apply` / `reuse_parent` / `identity` | `kv_store_prepare_block` / `kv_store_restore` / `save_append` 规则 |
| `HashPolicy` | `XXH3_64bits_withSeed` / `XXH3_128bits_withSeed` 增量接口 | `hash::Xxh3` |
| `CheckpointCodec` | checkpoint 体序列化（默认兼容老布局） | `serialize_ckpt` / `parse_ckpt` |
| `Executor` / `SaveFn` | 异步边界写队列 | `BoundaryWriter` |

**并发契约（必须遵守）**：`load_catalog()` / `touch_catalog()` 仅由单个 admit 线程调用，使用 `SharedCatalogDb` 共享连接；每个 `BoundaryWriter` 槽使用独立 SQLite 连接；`write_mutex()` 串行化 `save`/`materialize` 与 cap 淘汰。通用库显式化这一契约，不引入无界并发。

## 6. 磁盘格式与不变式

目录布局：

| 路径 | 内容 |
|---|---|
| `<root>/index.db`（+ `-wal` / `-shm`） | SQLite 前缀树账本；**cap 的唯一权威**，缺失即视为整目录过期，**不重建** |
| `<root>/segments/<hash>.seg` | `kSegMagic[8]` + payload + XXH3-128 trailer（16B，种子 `kVerifySeed`） |
| `<root>/aux/<hash>.<kind>` | `kAuxMagic[8]` + payload + 16B trailer；`kind` 为小写 ASCII 名 |
| `<root>/ckpt/<rid>.ckpt` | `kCkptMagic[8]` + ckpt body + 16B trailer |
| `<abs_root>.engine.lock` | 缓存目录外的进程级排他锁文件 |

核心不变式：

- 内容寻址文件**永不原地截断/覆盖改写**；写入先落同目录临时文件再原子替换，失败时清理临时文件。
- `rid` 与 `content_id` 均为内容摘要（32 hex），非随机 UUID；相同内容天然幂等。
- 校验双保险：先验 trailer，再用 `Identity` + 布局描述 + payload 重算 32-hex 内容 id 与账本 `SegEntry.hash` 比对；命中 `RamBlockCache` 免去重验。
- `parent` 是磁盘账本链，**不是命中判据**；命中只认严格前缀（按 `sizeof(TokenT)` 字节比较）并受 annex 钳位。
- 坏段按引用它的 ckpt 沿 `parent` 向后代传递过期，祖先保留；先提交 SQLite 删行，再删文件。
- SQLite 固定 `busy_timeout(5000)`、`journal_mode=WAL`、`synchronous=FULL`、`foreign_keys=ON`；旧 schema 直接清空全表，不逐行迁移。
- 所有 magic 为 `inline constexpr char[8]` 字节数组，字段一律显式小端；文件名与 kind 全小写 ASCII，规避 Windows 大小写不敏感。

## 7. 构建

依赖：C++20 编译器、CMake ≥ 3.20、SQLite ≥ 3.24、Threads。

CMake 选项（默认全部使用 vendored 依赖，保证 Linux/Windows 字节与行为一致）：

| 选项 | 默认 | 说明 |
|---|---|---|
| `PVS_BUILD_TESTS` | `${BUILD_TESTING}` | 构建 CTest 单元测试 |
| `PVS_BUILD_EXAMPLES` | `OFF` | 构建示例 |
| `PVS_EMBED_SQLITE` | `ON` | 编译 `third_party/sqlite/sqlite3.c` 单文件 amalgamation（3.50.4） |
| `PVS_USE_SYSTEM_XXHASH` | `OFF` | 为 `ON` 时使用系统 xxhash 替代 `third_party/xxhash/xxhash.h`（0.8.3） |
| `PVS_WINDOWS_SYNTAX_CHECK` | `ON` | 在非 Windows 主机上对 Win32 TU 做语法级编译检查 |

Linux（默认内嵌 amalgamation，免系统 dev 包）：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPVS_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Linux（改用系统 SQLite，需 ≥ 3.24）：

```bash
cmake -S . -B build-sys -DCMAKE_BUILD_TYPE=Release \
  -DPVS_EMBED_SQLITE=OFF -DPVS_BUILD_TESTS=ON
cmake --build build-sys --parallel
ctest --test-dir build-sys --output-on-failure
```

Windows（MSVC，PowerShell；默认内嵌 amalgamation）：

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DPVS_BUILD_TESTS=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Windows SQLite 三种接入方式：

1. **内嵌 amalgamation（默认）**：直接用本仓库 `third_party/sqlite/sqlite3.c` + `sqlite3.h`（`PVS_EMBED_SQLITE=ON`）；Windows 下目标额外链接 `ws2_32`，CRT 需与主工程一致。
2. **vcpkg**：`vcpkg install sqlite3:x64-windows`，配置时加 `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake` 与 `-DPVS_EMBED_SQLITE=OFF`。
3. **FetchContent / 上层系统包**：由上层工程提供 `SQLite::SQLite3` 目标（conan 或自建），版本需 ≥ 3.24，并设 `PVS_EMBED_SQLITE=OFF`。

## 8. 测试运行方法

```bash
ctest --test-dir <build-dir> --output-on-failure
# 或按名筛选
ctest --test-dir <build-dir> -R 'test_(portability|platform|golden)' --output-on-failure
```

测试矩阵（详见设计文档 §5.3）：`test_ledger`、`test_store`、`test_selfheal`、`test_admit`、`test_codec`、`test_platform`、`test_portability`、`test_golden`。其中 `test_platform` 覆盖目录锁互斥、原子替换覆盖、文件身份与含非 ASCII/中文 UTF-8 路径全链路；`test_golden` 以源码常量校验双平台落盘字节一致；`test_portability` 用 `static_assert` 校验类型宽度、concept 约束与布局常量。

跨平台静态自检：

```bash
python3 tools/portability_check.py --root .
```

该脚本扫描 `include/` 与 `src/`，检查 POSIX 专属头、Linux 专属 API、公共头中的 `<windows.h>`、`min/max` 宏风险、非 UTF-8 路径处理与硬编码 `/` 路径；对 `src/os/posix.cpp`（以及兼容命名的 `src/platform_posix.cpp`）豁免。发现严重问题时以非零退出码结束。

## 9. 已知限制

- 单 admit 线程 + 写串行化是显式契约，不提供跨进程多写者并发；同一缓存根目录由 `DirLock` 保证单引擎持有。
- Windows 上 `index.db` 被 SQLite 打开期间外部删除可能失败；自愈/外部清库测试需先关闭连接或停引擎，再处理 `index.db` 及其 `-wal`/`-shm`。
- Windows `LockFileEx` 锁定区间内的文件不能被删除或改名；锁文件须保持在缓存目录外。锁本身是互斥的唯一权威，不依赖 owner PID 文本可读。
- `file_identity` 采用无损 `FileIdentity` 三字结构（`a/b/c` 各 `uint64_t`，`hex()` 为 48 字符，全零表示文件不存在）：POSIX 取 `a=st_dev`、`b=st_ino`、`c=0`；Windows 取 `a=VolumeSerialNumber`、`(b,c)=FILE_ID_INFO.FileId` 128-bit 高低半块，不做 64-bit 截断或 FNV-1a 折叠。`SharedCatalogDb::connection` / `reopen_if_changed` 按 `FileIdentity` 精确比对并在外部清库重建时重开连接；catalog 缓存键另组合 `(root, ckpt_dir, identity.hex(), catalog_stamp)`，重建的 `index.db` 为空库不会提供陈旧 checkpoint。
- 磁盘 schema 变更采取清空全表策略（不做逐行迁移），老缓存需按版本重建。
- 本仓库当前为路 A 配套准备（跨平台依赖、文档、CI、可移植性检查脚本）；核心库实现由独立代理负责，提交由主会话统一安排。

## 10. 许可证与第三方声明

本库源码许可证待主会话确定（建议 MIT 或 BSD-2-Clause）。第三方组件：

- SQLite 3.50.4：`third_party/sqlite/`，Public Domain。
- xxHash 0.8.3：`third_party/xxhash/`，BSD-2-Clause，见 `third_party/xxhash/LICENSE`。

详见 `docs/WINDOWS_PORTING_NOTES.md` 与 `.github/workflows/ci.yml`。
