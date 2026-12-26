// Cross-platform OS primitives. No POSIX or Windows headers in the public API.
#pragma once

#include <compare>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#define PVS_OS_WINDOWS 1
#define PVS_OS_LINUX 0
#elif defined(__linux__)
#define PVS_OS_LINUX 1
#define PVS_OS_WINDOWS 0
#else
#define PVS_OS_LINUX 0
#define PVS_OS_WINDOWS 0
#endif

namespace kv_prefix_store {

// UTF-8 byte string view of a path (safe for sqlite3_open_v2 on both platforms).
inline std::string u8_path(const std::filesystem::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

// Process-exclusive advisory lock on <absolute(root)><lock_suffix>, placed
// outside the cache directory so cleaning the directory never removes it.
// The kernel releases the lock on handle close / process crash.
class DirLock {
public:
    DirLock() = default;
    ~DirLock();
    DirLock(const DirLock&) = delete;
    DirLock& operator=(const DirLock&) = delete;

    bool acquire(const std::filesystem::path& root, std::string& err,
                 const std::string& lock_suffix = ".engine.lock");
    void release() noexcept;
    bool held() const noexcept;

private:
#if defined(_WIN32) || defined(PVS_WINDOWS_SYNTAX_CHECK)
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
    std::string path_;
};

// Lossless portable file identity (no 64-bit truncation):
//   POSIX:    a = st_dev, b = st_ino, c = 0
//   Windows:  a = VolumeSerialNumber, (b,c) = 128-bit FILE_ID_INFO.FileId
// All three words are zero when the file is absent.
struct FileIdentity {
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    std::uint64_t c = 0;

    constexpr bool valid() const noexcept { return a != 0 || b != 0 || c != 0; }
    constexpr auto operator<=>(const FileIdentity&) const noexcept = default;

    std::string hex() const {
        char buf[49] = {};
        std::snprintf(buf, sizeof buf, "%016llx%016llx%016llx",
                      static_cast<unsigned long long>(a),
                      static_cast<unsigned long long>(b),
                      static_cast<unsigned long long>(c));
        return std::string(buf, 48);
    }
};

// Stable identity of a file's underlying inode / file id; invalid when absent.
FileIdentity file_identity(const std::filesystem::path& p) noexcept;
std::uint32_t current_pid() noexcept;

// Atomically replace dst with tmp. On POSIX this is rename(); on Windows it is
// MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH).
bool atomic_replace(const std::filesystem::path& tmp,
                    const std::filesystem::path& dst, std::string& err);

// Environment variable lookup; returns a single UTF-8 value when set.
std::vector<std::u8string> env_views(std::u8string_view name);

// Normalize a root into an absolute native path without trailing separators.
std::filesystem::path absolute_root(const std::filesystem::path& root);

}  // namespace kv_prefix_store
