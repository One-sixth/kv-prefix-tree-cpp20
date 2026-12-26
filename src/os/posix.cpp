// POSIX implementation of the OS abstraction layer.
#if !defined(_WIN32)

#include <kv_prefix_store/platform.hpp>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace kv_prefix_store {

std::filesystem::path absolute_root(const std::filesystem::path& root) {
    std::filesystem::path p = std::filesystem::absolute(root).lexically_normal();
    std::string s = p.string();
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    return std::filesystem::path(s);
}

static std::filesystem::path lock_path(const std::filesystem::path& root,
                                       const std::string& suffix) {
    const auto abs = absolute_root(root);
    std::string s = abs.string();
    s += suffix;
    return std::filesystem::path(s);
}

static std::string read_owner(const std::filesystem::path& p) {
    std::FILE* f = std::fopen(p.string().c_str(), "r");
    if (!f) return {};
    char buf[64] = {};
    const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    return std::string(buf, n);
}

DirLock::~DirLock() { release(); }

bool DirLock::acquire(const std::filesystem::path& root, std::string& err,
                      const std::string& lock_suffix) {
    release();
    if (root.empty()) { err = "KV directory is empty"; return false; }
    std::error_code ec;
    std::filesystem::create_directories(absolute_root(root), ec);
    if (ec) { err = "cannot create KV directory: " + ec.message(); return false; }
    const auto p = lock_path(root, lock_suffix);
    fd_ = ::open(p.string().c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd_ < 0) {
        err = "cannot open KV lock " + p.string() + ": " + std::generic_category().message(errno);
        return false;
    }
    if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        const std::string owner = read_owner(p);
        err = "KV directory is already used by another engine" +
              (owner.empty() ? std::string() : " (pid " + owner + ")");
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    const std::string pid = std::to_string(static_cast<long long>(::getpid()));
    (void) ::ftruncate(fd_, 0);
    (void) ::pwrite(fd_, pid.data(), pid.size(), 0);
    (void) ::fsync(fd_);
    path_ = p.string();
    return true;
}

void DirLock::release() noexcept {
    if (fd_ >= 0) {
        (void) ::flock(fd_, LOCK_UN);
        (void) ::close(fd_);
        fd_ = -1;
    }
    path_.clear();
}

bool DirLock::held() const noexcept { return fd_ >= 0; }

std::uint64_t file_identity(const std::filesystem::path& p) noexcept {
    struct stat st;
    if (::stat(u8_path(p).c_str(), &st) != 0) return 0;
    // Legacy 64-bit (dev,ino) mapping; see platform.hpp for the collision
    // mitigation rationale (catalog stamp + db file_identity composite key).
    return (static_cast<std::uint64_t>(static_cast<unsigned long long>(st.st_dev)) << 32) |
           static_cast<std::uint64_t>(static_cast<unsigned long long>(st.st_ino) & 0xffffffffULL);
}

std::uint32_t current_pid() noexcept { return static_cast<std::uint32_t>(::getpid()); }

bool atomic_replace(const std::filesystem::path& tmp,
                    const std::filesystem::path& dst, std::string& err) {
    if (::rename(u8_path(tmp).c_str(), u8_path(dst).c_str()) != 0) {
        err = "cannot replace " + u8_path(dst) + ": " + std::generic_category().message(errno);
        return false;
    }
    return true;
}

std::vector<std::u8string> env_views(std::u8string_view name) {
    const std::string key(reinterpret_cast<const char*>(name.data()), name.size());
    const char* v = std::getenv(key.c_str());
    if (!v) return {};
    return {std::u8string(reinterpret_cast<const char8_t*>(v))};
}

}  // namespace kv_prefix_store

#endif  // !_WIN32
