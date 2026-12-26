# Windows 移植笔记（Posix → Win32）

适用对象：本仓库 `kv-prefix-tree-cpp20` 的 `src/os/posix.cpp`（或设计文档中的 `src/platform_posix.cpp`）与 `src/platform_win.cpp` 双实现，公共头 `include/kv_prefix_store/` 不得包含任何 Windows 系统头。
权威依据：`/mnt/data_ssd/LLM/project-maya-our/research/KV_PREFIX_TREE_COMMON_CPP20_DESIGN.md` §4、§5；只读参照老分支 `4293ffdd` 的 `src/hy4/hy4_kv_{store,lock,index,codec}.hpp`。

## 1. 逐条映射

### 1.1 老代码 POSIX 表面

老分支四个核心头中没有 `dirent.h`、`pthread.h`、`mmap`、GNU 扩展、`fork`、`O_DIRECT`；目录遍历已用 `std::filesystem`，线程已用 `std::thread`。POSIX 表面集中在目录锁与少量文件元数据调用：

| POSIX 用法 | 老分支位置 | Win32 对应 | 语义注意 |
|---|---|---|---|
| `<fcntl.h>` / `<sys/file.h>` / `<unistd.h>` | `hy4_kv_lock.hpp:19-23` | `<windows.h>` + `<io.h>` | 仅私有 TU 包含；`#define NOMINMAX`、`WIN32_LEAN_AND_MEAN` 必须先于 `<windows.h>` |
| `::open(O_CREAT\|O_RDWR\|O_CLOEXEC, 0644)` | `hy4_kv_lock.hpp:45` | `CreateFileW(GENERIC_READ\|GENERIC_WRITE, FILE_SHARE_READ\|FILE_SHARE_WRITE, ..., OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)` | 路径由 `std::filesystem::path::wstring()` 传入；`FILE_FLAG_OPEN_REPARSE_POINT` 视安全需求决定 |
| `::flock(fd, LOCK_EX\|LOCK_NB)` | `hy4_kv_lock.hpp:50` | `LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK\|LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)` | `GetLastError()==ERROR_LOCK_VIOLATION` 即 busy；释放用 `UnlockFileEx` + `CloseHandle` |
| `::getpid()` | `hy4_kv_store.hpp:212` / `hy4_kv_lock.hpp:60` | `_getpid()` 或 `GetCurrentProcessId()` | 仅作临时文件名后缀与 owner 诊断，不作锁的权威 |
| `<sys/stat.h>` `::stat` / `st_dev` / `st_ino` | `hy4_kv_store.hpp:970` | 无损 `FileIdentity` 三字结构（`a,b,c` 各 `uint64_t`，全零为无效）：POSIX `a=st_dev, b=st_ino, c=0`；Win32 用 `GetFileInformationByHandleEx(h, FileIdInfo, ...)` 取 `a=VolumeSerialNumber`，`(b,c)=FileId` 128-bit 高低半块 | 不做 64-bit 截断或 FNV-1a 折叠；`hex()` 输出 48 字符，供 catalog 缓存键与身份比对 |
| `::ftruncate` + `::pwrite` + `::fsync` | `hy4_kv_lock.hpp:61-63` | `SetEndOfFile` + `SetFilePointerEx`/`WriteFile` + `FlushFileBuffers` | 覆盖 PID 文本并落盘 |
| `::rename(tmp, dst)` | `hy4_kv_store.hpp:221` | `MoveFileExW(tmp_w, dst_w, MOVEFILE_REPLACE_EXISTING \| MOVEFILE_WRITE_THROUGH)` | 见 §2.1，最重要语义差异 |
| `::close(fd)` | `hy4_kv_lock.hpp:54,75` | `UnlockFileEx` + `CloseHandle` | 句柄关闭/进程崩溃由内核释放锁 |

### 1.2 语义差异陷阱

1. **`rename` 覆盖语义（高风险）**：POSIX `rename` 原子覆盖已存在目标；Windows `std::filesystem::rename` 在目标已存在时抛 `filesystem_error`（底层 `MoveFileExW` 未带 `MOVEFILE_REPLACE_EXISTING`）。内容寻址分片幂等重写是常态（多 checkpoint 共享同一 hash、save 重试），因此必须由 `platform_u8.hpp::atomic_replace()` 统一封装；临时文件与目标必须同目录同卷，失败时清理临时文件。
2. **目录锁语义差异**：POSIX `flock` 是 advisory，允许别处 `unlink` 锁文件；Windows `LockFileEx` 锁字节区间期间该文件不能被删除或改名。锁路径统一 `<abs_root>.engine.lock`，位于缓存目录**外部**，不阻碍运维整目录清缓存。跨进程读取 owner PID 时，被排他锁锁定的字节区间连 `ReadFile` 都会被拒：可将 PID 写在偏移 0、锁区间放在 `[4096,4097)`，或直接依赖 `ERROR_LOCK_VIOLATION` 不提供 owner 文本；**锁本身是互斥的唯一权威**。
3. **`file_identity` 与外部清库自愈**：采用无损 `FileIdentity` 三字结构（`a,b,c` 各 `uint64_t`，全零表示文件不存在，`hex()` 为 48 字符）——POSIX `a=st_dev, b=st_ino, c=0`，Win32 `a=VolumeSerialNumber`、`(b,c)=FILE_ID_INFO.FileId` 128-bit 高低半块，不做 64-bit 截断或 FNV-1a 折叠。`SharedCatalogDb::connection` / `reopen_if_changed` 按 `FileIdentity` 精确比对并在外部清库重建时重开连接；catalog 缓存键组合 `(root, ckpt_dir, identity.hex(), catalog_stamp)`，重建的 `index.db` 为空库不会提供陈旧 checkpoint。`std::filesystem::remove` 删除正被 SQLite 打开的 `index.db` 在 Windows 上可能失败（句柄带删除共享限制），自愈/外部清库步骤需按 OS 调整：先正常关闭连接或停引擎，再删 `index.db` 及其 `-wal`/`-shm`。
4. **SQLite WAL 删除**：Windows 上 WAL 模式要求目录可写且共享语义正常；删除 `index.db` 前一并处理 `-wal` / `-shm`。`sqlite3_open_v2` 接收的 `const char*` 必须是 UTF-8。
5. **目录迭代期间删文件**：Windows 通常允许在 `directory_iterator` 迭代中 `remove` 当前条目，但保险做法是**先收集待删路径，迭代结束后统一删除**（跨平台语义不变）。
6. **持久化顺序**：`PRAGMA synchronous=FULL` 在 Windows 同样生效；`atomic_replace` 后可按需对目录句柄 `FlushFileBuffers`，但不要改变 SQLite 事务提交先于文件删除的顺序。
7. **文件名合法性**：hash / rid 全为小写 ASCII hex，kind 名为小写 ASCII；`StorePaths` 自定义目录名需校验不含 Windows 非法字符 `< > : " / \ | ? *` 及尾部点/空格。

### 1.3 UTF-8 路径策略

- 库内部路径一律 `std::filesystem::path`；对外文本用 `std::u8string` 或 UTF-8 `std::string`。
- `sqlite3_open_v2`：`path.u8string()` → `reinterpret_cast<const char*>(u8.data())`（C++20 起 `char8_t*` 到 `char*` 的字节串传递推荐写法），禁止把 `path.string()` 直传 SQLite（MSVC 下走 ANSI 码页）。
- `std::ifstream` / `std::ofstream` / `std::fstream`：Windows 窄路径不解析 UTF-8，统一传 `std::filesystem::path`（MSVC 会正确转宽路径；GCC/Clang 使用 UTF-8 字节路径）；禁止 `path.string().c_str()`。
- 诊断日志路径统一输出 UTF-8；Windows 控制台显示属运维问题，不影响落盘。
- 禁止 `char8_t` 与 `char` 字面量混用（如 `u8"..." + std::string` 非法）；magic 继续用 `inline constexpr char kXxxMagic[8]` 字节数组。

### 1.4 编译器、CRT 与 C++20 特性

| 项 | GCC / Clang | MSVC | 对策 |
|---|---|---|---|
| C++20 `std::span` / concepts / `std::filesystem` | GCC ≥ 10、Clang ≥ 10 | VS2019 16.10+ / VS2022（建议 MSVC 19.30+） | CMake `cxx_std_20`、`CXX_EXTENSIONS OFF`；`/Zc:__cplusplus` |
| `std::u8string` / `char8_t` | 原生 | 需 `/utf-8` | 全目标统一 `/utf-8 /permissive- /W4` |
| `XXH_INLINE_ALL` | `XXH_PUBLIC_API` → `static inline` | 0.8.3 已处理内部函数 | 仅在 `src/hash_xxh3.cpp` 一个私有 TU 定义，公共头只声明 `HashPolicy` |
| `std::snprintf("%016llx%016llx%016llx", ...)`（`FileIdentity::hex()`） | 正常 | VS2015+ 正常 | 保持 `(unsigned long long)` 显式强转，不依赖平台 `PRIx64`；输出 48 字符 |
| `__attribute__` / `__builtin_*` | 常见 | 不支持 | 禁用，改用 `[[maybe_unused]]`、`std::has_single_bit` 等标准设施 |
| 结构体直接落盘 | 有打包差异风险 | 同 | 保持显式小端 `put_u32/get_u64`，禁止 `reinterpret_cast` 写盘 |
| 导出宏 | `__attribute__((visibility("default")))` | `__declspec(dllexport/dllimport)` | 默认静态库规避；若做动态库定义 `PVS_API` |
| `min` / `max` 宏 | 无 | `<windows.h>` 引入宏破坏 `std::min` | 仅私有 TU 内 `#define NOMINMAX` + `WIN32_LEAN_AND_MEAN`；公共头绝不含 `<windows.h>` |
| `std::thread` / `std::filesystem` 链接 | `-pthread` | 无需额外 | CMake `find_package(Threads REQUIRED)` + `Threads::Threads` |
| 路径分隔符 | `/` | `\` | 一律 `std::filesystem::path /` 拼接，禁止 `"root/ckpt/"` 字面量 |
| CRT 一致性 | 单一 libc | `/MD` 与 `/MT` 不能混用 | 内嵌 `pvs_sqlite3` 与宿主工程保持同一 CRT 选项 |

### 1.5 SQLite 依赖接入（三种方式）

CMake 默认 `PVS_EMBED_SQLITE=ON`、`PVS_USE_SYSTEM_XXHASH=OFF`，即双平台默认全用 vendored 依赖，避免包管理器版本漂移。

1. **内嵌 amalgamation（默认）**：本仓库 `third_party/sqlite/sqlite3.c` + `sqlite3.h`（官方 3.50.4，Public Domain），`PVS_EMBED_SQLITE=ON`；Windows 下 `pvs_sqlite3` 需额外链接 `ws2_32`，CRT 与主工程一致。
2. **vcpkg**：`vcpkg install sqlite3:x64-windows`，CMake 指定 `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake` 与 `-DPVS_EMBED_SQLITE=OFF`。
3. **FetchContent / 上层包提供**：由上层工程或 conan 提供 `SQLite::SQLite3` 目标，版本需 ≥ 3.24（UPSERT `ON CONFLICT ... DO NOTHING`），并设 `PVS_EMBED_SQLITE=OFF`。

XXH3 默认使用 `third_party/xxhash/xxhash.h`（0.8.3，BSD-2-Clause，vendored header-only，仅 `src/hash_xxh3.cpp` 定义 `XXH_INLINE_ALL`），保证 Linux/Windows 内容寻址哈希逐字节一致；`PVS_USE_SYSTEM_XXHASH=ON` 走系统 xxhash 时需保证版本与哈希输出一致。

## 2. 构建踩坑清单

- **不要**在公共头包含 `<windows.h>` 或声明 Win32 类型（`HANDLE`/`DWORD`/`OVERLAPPED`）；平台细节用 PIMPL 藏在 `src/` 私有 TU。
- **不要**把 `std::filesystem::path::string()` 交给 `sqlite3_open_v2`、SQLite 语句参数或窄流；中文/空格路径会打不开库或产生错误路径。
- **不要**用 `std::filesystem::rename` 覆盖已存在 `.seg`；必须走 `atomic_replace()`。
- **不要**把目录锁文件放在缓存 `<root>` 内：`LockFileEx` 期间锁文件不可删，会阻碍运维清理缓存。
- **不要**依赖外部删除正被 SQLite 打开的 `index.db` 来测试自愈；Windows 上需先正常关闭连接，再删 `index.db` + `-wal` + `-shm`。
- **不要**在 `src/` 里混用 `/MD` 与 `/MT` 编译的 SQLite；静态 CRT 必须与主工程一致。
- **不要**在多个 TU 定义 `XXH_INLINE_ALL`；MSVC 下会造成重复编译开销与宏冲突风险。
- **不要**用 `u8"..."` 与 `std::string` 拼接；magic 常量一律 `char[]`。
- CI `windows-latest` 使用 `PVS_EMBED_SQLITE=ON`，避免 runner 上包管理器版本漂移；Linux 侧 GCC 走系统 SQLite、Clang 走内嵌 amalgamation，兼顾双模式。

## 3. 验证清单

在 Windows runner（或本机 MSVC）上逐项确认：

- [ ] CMake 配置与构建通过（Debug / Release），`/utf-8 /permissive- /W4` 无编译错误。
- [ ] `python tools/portability_check.py --root .` 通过（公共头无 Windows/POSIX 泄漏，`src/os/posix.cpp` 与 `src/platform_posix.cpp` 豁免）。
- [ ] `ctest` 全量通过，尤其 `test_platform`、`test_portability`、`test_golden`。
- [ ] `test_platform`：同进程与跨进程 `DirLock` 互斥、锁崩溃释放、`atomic_replace` 覆盖已存在目标、`file_identity` 同文件稳定/重建后变化。
- [ ] `test_platform`：含非 ASCII/中文目录名、文件名与空格的 UTF-8 路径全链路（save → load_catalog → materialize → SQLite 账本）。
- [ ] `test_golden`：Linux 与 Windows 对同一常量输入产出逐字节一致的 `checkpoint_id`、`content_id`、`.seg`/`.ckpt` 字节。
- [ ] 外部清库自愈：按 Windows 语义关闭连接后删 `index.db` + `-wal` + `-shm`，重建连接不读孤儿身份。
- [ ] SQLite 双模式（vcpkg 与内嵌 amalgamation）均能通过账本与 GC/evict 用例。
- [ ] 目录锁文件位于缓存目录外，清缓存目录后锁仍有效。

## 4. 指针

- 设计文档：`/mnt/data_ssd/LLM/project-maya-our/research/KV_PREFIX_TREE_COMMON_CPP20_DESIGN.md`（§4 跨平台障碍、§5.2 CMake 草案、§5.3 测试矩阵）
- CI 定义：`.github/workflows/ci.yml`
- 静态检查：`tools/portability_check.py`
- 第三方依赖：`third_party/sqlite/README.md`、`third_party/xxhash/README.md`
