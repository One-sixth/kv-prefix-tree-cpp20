// OS abstraction layer: lock exclusivity (incl. child kill), atomic replace,
// file identity and UTF-8 path end-to-end.
#include <kv_prefix_store/block_store.hpp>
#include <kv_prefix_store/platform.hpp>

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace pvs = kv_prefix_store;
namespace fs = std::filesystem;

static void test_lock() {
    const fs::path root = fs::temp_directory_path() / "pvs_platform_lock";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::remove_all(pvs::u8_path(root) + ".engine.lock", ec);

    pvs::DirLock first;
    std::string err;
    assert(first.acquire(root, err));
    assert(first.held());
    pvs::DirLock second;
    assert(!second.acquire(root, err));
    assert(!second.held() && !err.empty());
    first.release();
    assert(!first.held());
    assert(second.acquire(root, err));
    second.release();

#if defined(__unix__) || defined(__APPLE__)
    // Cross-process lock: child holds the lock until killed, kernel releases it.
    assert(first.acquire(root, err));
    const pid_t child = ::fork();
    if (child == 0) {
        pvs::DirLock child_lock;
        std::string cerr;
        const bool got = child_lock.acquire(root, cerr);
        ::_exit(got ? 0 : 1);
    }
    assert(child > 0);
    int status = 0;
    assert(::waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 1);  // busy while parent holds
    first.release();
    const pid_t child2 = ::fork();
    if (child2 == 0) {
        pvs::DirLock child_lock;
        std::string cerr;
        const bool got = child_lock.acquire(root, cerr);
        ::_exit(got ? 0 : 1);
    }
    assert(child2 > 0);
    assert(::waitpid(child2, &status, 0) == child2);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
#endif
}

static void test_atomic_and_identity() {
    const fs::path dir = fs::temp_directory_path() / "pvs_platform_atomic";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path dst = dir / "target.bin";
    const fs::path tmp = dir / "target.bin.tmp";
    std::string err;
    { std::ofstream f(dst, std::ios::binary); f << "first"; }
    { std::ofstream f(tmp, std::ios::binary); f << "second"; }
    assert(pvs::atomic_replace(tmp, dst, err));
    assert(!fs::exists(tmp));
    std::ifstream in(dst, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(content == "second");

    const pvs::FileIdentity id = pvs::file_identity(dst);
    assert(id.valid() && id == pvs::file_identity(dst));
    assert(id.hex().size() == 48);
    assert(!pvs::file_identity(dir / "missing").valid());
    fs::remove(dst, ec);
    { std::ofstream f(dst, std::ios::binary); f << "recreated"; }
    assert(pvs::file_identity(dst).valid());
    assert(pvs::current_pid() != 0);
    assert(pvs::env_views(u8"PVS_TEST_UNSET_ENV_VAR_XYZ").empty());
}

static void test_utf8_path_chain() {
    const std::u8string name = u8"前缀树 缓存/中文目录";
    const fs::path root = fs::temp_directory_path() / fs::path(name);
    std::error_code ec;
    fs::remove_all(root, ec);

    pvs::DefaultPolicy policy;
    pvs::Store<pvs::DefaultPolicy>::Options o;
    o.segment_tokens = 4;
    pvs::Store<pvs::DefaultPolicy> store(policy, o);
    pvs::Identity ex;
    ex.engine_id = "utf8-path-test";
    pvs::Ledger<std::int32_t> idx;
    std::string err;
    assert(idx.open(root, err));
    const std::vector<std::int32_t> tokens{1, 2, 3, 4, 5, 6, 7, 8};
    std::string rid;
    assert(store.save(root, ex, tokens, {}, idx, err, &rid));
    std::vector<pvs::CatalogEntry<std::int32_t, std::pair<std::int64_t, std::uint64_t>>> cat;
    assert(store.load_catalog(root, cat, nullptr) && cat.size() == 1);
    pvs::Materialized<std::int32_t, std::pair<std::int64_t, std::uint64_t>> mat;
    assert(store.materialize(root, ex, rid, idx, mat, err));
    assert(mat.tokens == tokens);
    idx.close();

    pvs::DirLock lock;
    assert(lock.acquire(root, err));
    lock.release();
}

int main() {
    test_lock();
    test_atomic_and_identity();
    test_utf8_path_chain();
    std::printf("test_platform: PASS\n");
    return 0;
}
