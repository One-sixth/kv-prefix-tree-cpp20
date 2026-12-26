// Win32 implementation of the OS abstraction layer.
// Under -DPVS_WINDOWS_SYNTAX_CHECK this file is syntax-checked on Linux against
// tests/stubs/windows.h; real builds compile it with MSVC and real <windows.h>.
#if defined(_WIN32) || defined(PVS_WINDOWS_SYNTAX_CHECK)

#include <kv_prefix_store/platform.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace kv_prefix_store {

namespace {

std::wstring to_wide(const std::filesystem::path& p) {
    const std::string u8 = u8_path(p);
    if (u8.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, u8.data(), static_cast<int>(u8.size()),
                                        nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    if (n > 0)
        ::MultiByteToWideChar(CP_UTF8, 0, u8.data(), static_cast<int>(u8.size()),
                              w.data(), n);
    return w;
}

std::wstring u8_to_wide(std::u8string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0,
                                        reinterpret_cast<const char*>(s.data()),
                                        static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    if (n > 0)
        ::MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(s.data()),
                              static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::u8string wide_to_u8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                        nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    if (n > 0)
        ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                              s.data(), n, nullptr, nullptr);
    return std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size());
}

std::uint64_t mix160(const unsigned char* p, std::size_t n) {
    // FNV-1a folds VolumeSerialNumber + 128-bit FILE_ID_INFO.FileId into the
    // legacy 64-bit identity; see platform.hpp for collision mitigation.
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

std::filesystem::path lock_path(const std::filesystem::path& root,
                                const std::string& suffix) {
    const auto abs = absolute_root(root);
    const std::u8string suf(reinterpret_cast<const char8_t*>(suffix.data()), suffix.size());
    std::filesystem::path out = abs;
    out += std::filesystem::path(suf);
    return out;
}

std::string read_owner(const std::filesystem::path& p) {
    HANDLE h = ::CreateFileW(to_wide(p).c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    char buf[64] = {};
    DWORD n = 0;
    const BOOL ok = ::ReadFile(h, buf, sizeof(buf) - 1, &n, nullptr);
    ::CloseHandle(h);
    return ok ? std::string(buf, n) : std::string();
}

}  // namespace

std::filesystem::path absolute_root(const std::filesystem::path& root) {
    std::filesystem::path p = std::filesystem::absolute(root).lexically_normal();
    std::u8string s = p.u8string();
    while (s.size() > 3 && (s.back() == u8'/' || s.back() == u8'\\')) s.pop_back();
    return std::filesystem::path(s);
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
    HANDLE h = ::CreateFileW(to_wide(p).c_str(), GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = "cannot open KV lock " + u8_path(p);
        return false;
    }
    // PID at offset 0 for diagnostics; exclusive byte-range lock at [4096,4097)
    // so another process can still read the owner PID.
    OVERLAPPED ov = {};
    ov.Offset = 4096;
    if (!::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                      0, 1, 0, &ov)) {
        const DWORD le = ::GetLastError();
        const std::string owner = (le == ERROR_LOCK_VIOLATION) ? read_owner(p) : std::string();
        err = "KV directory is already used by another engine" +
              (owner.empty() ? std::string() : " (pid " + owner + ")");
        ::CloseHandle(h);
        return false;
    }
    const std::string pid = std::to_string(static_cast<unsigned long>(::GetCurrentProcessId()));
    LARGE_INTEGER zero = {};
    zero.QuadPart = 0;
    (void) ::SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
    (void) ::SetEndOfFile(h);
    DWORD written = 0;
    (void) ::WriteFile(h, pid.data(), static_cast<DWORD>(pid.size()), &written, nullptr);
    (void) ::FlushFileBuffers(h);
    handle_ = static_cast<void*>(h);
    path_ = u8_path(p);
    return true;
}

void DirLock::release() noexcept {
    if (handle_) {
        OVERLAPPED ov = {};
        ov.Offset = 4096;
        HANDLE h = static_cast<HANDLE>(handle_);
        (void) ::UnlockFileEx(h, 0, 1, 0, &ov);
        (void) ::CloseHandle(h);
        handle_ = nullptr;
    }
    path_.clear();
}

bool DirLock::held() const noexcept { return handle_ != nullptr; }

std::uint64_t file_identity(const std::filesystem::path& p) noexcept {
    HANDLE h = ::CreateFileW(to_wide(p).c_str(), 0,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    FILE_ID_INFO info = {};
    const BOOL ok = ::GetFileInformationByHandleEx(h, FileIdInfo, &info, sizeof(info));
    ::CloseHandle(h);
    if (!ok) return 0;
    unsigned char buf[24];
    for (int i = 0; i < 8; ++i)
        buf[i] = static_cast<unsigned char>(info.VolumeSerialNumber >> (8 * i));
    std::memcpy(buf + 8, info.FileId.Identifier, 16);
    const std::uint64_t id = mix160(buf, sizeof(buf));
    return id ? id : 1;
}

std::uint32_t current_pid() noexcept {
    return static_cast<std::uint32_t>(::GetCurrentProcessId());
}

bool atomic_replace(const std::filesystem::path& tmp,
                    const std::filesystem::path& dst, std::string& err) {
    if (!::MoveFileExW(to_wide(tmp).c_str(), to_wide(dst).c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err = "cannot replace " + u8_path(dst) + " (Win32 error " +
              std::to_string(static_cast<unsigned long>(::GetLastError())) + ")";
        return false;
    }
    return true;
}

std::vector<std::u8string> env_views(std::u8string_view name) {
    const std::wstring key = u8_to_wide(name);
    const DWORD n = ::GetEnvironmentVariableW(key.c_str(), nullptr, 0);
    if (n == 0) return {};
    std::wstring val(n, L'\0');
    const DWORD got = ::GetEnvironmentVariableW(key.c_str(), val.data(), n);
    if (got == 0 || got >= n) return {};
    val.resize(got);
    return {wide_to_u8(val)};
}

}  // namespace kv_prefix_store

#endif  // _WIN32 || PVS_WINDOWS_SYNTAX_CHECK
