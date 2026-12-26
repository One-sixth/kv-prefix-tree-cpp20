# SQLite amalgamation（vendored）

| 项 | 值 |
|---|---|
| 版本 | SQLite 3.50.4（`SQLITE_VERSION_NUMBER = 3050004`） |
| 来源 | https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip |
| 文件 | `sqlite3.c`、`sqlite3.h`（取自官方 zip 的 `sqlite-amalgamation-3500400/`） |
| 许可证 | Public Domain（SQLite 官方声明，见 `sqlite3.c` 头部及 https://www.sqlite.org/copyright.html ） |
| 用途 | 当 `PVS_EMBED_SQLITE=ON`（内嵌 amalgamation 模式，主要面向无系统包管理器的 Windows）时由 CMake 编译为静态目标 `pvs_sqlite3` |

## 完整性（SHA-256）

- `sqlite3.c`: `e3f5d6901e7492af4a1fc8c4d745cae84c264942524c3fbfc02b82a5ca8818c8`
- `sqlite3.h`: `abd1514e0351f79393d1be882830afdb40a8099e8257f311f0bfdf8486f11bea`

## 说明

- 官方 amalgamation 为单翻译单元 C 源码，未做任何修改。
- 最低版本要求为 3.24（`ON CONFLICT ... DO NOTHING` UPSERT 支持）；本目录版本高于下限。
- Windows 静态链接本目标需额外链接 `ws2_32`；静态/动态 CRT 必须与主工程一致（CMake 默认沿用宿主 MSVC CRT，可用 `/MD` 或 `/MT` 统一）。
- 默认构建仍使用系统 SQLite（`PVS_EMBED_SQLITE=OFF`，CMake `find_package(SQLite3)`），与老分支 Hy4 实现一致。
