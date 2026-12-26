// Directory self-heal: file_identity and reopen_if_changed / shared DB.
#include <kv_prefix_store/block_store.hpp>

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace pvs = kv_prefix_store;
namespace fs = std::filesystem;

int main() {
    const fs::path root = fs::temp_directory_path() / "pvs_selfheal_root";
    std::error_code ec;
    fs::remove_all(root, ec);
    pvs::DefaultPolicy policy;
    pvs::Store<pvs::DefaultPolicy>::Options o;
    o.segment_tokens = 4;
    pvs::Store<pvs::DefaultPolicy> store(policy, o);
    pvs::Identity ex;
    ex.engine_id = "selfheal-test";

    std::vector<std::int32_t> tokens(8, 7);
    pvs::Ledger<std::int32_t> seed;
    std::string e;
    assert(seed.open(root, e));
    std::string rid;
    assert(store.save(root, ex, tokens, {}, seed, e, &rid));
    seed.close();
    assert(!rid.empty());

    const pvs::FileIdentity id0 = pvs::file_identity(root / "index.db");
    assert(id0.valid());
    std::vector<pvs::CatalogEntry<std::int32_t, std::pair<std::int64_t, std::uint64_t>>> cat;
    assert(store.load_catalog(root, cat, nullptr) && cat.size() == 1);
    cat.clear();
    assert(store.load_catalog(root, cat, nullptr) && cat.size() == 1);
    assert(pvs::file_identity(root / "index.db") == id0);

    // External cache clear: delete index.db (+ sidecars) and recreate empty DB.
    for (const char* f : {"index.db", "index.db-wal", "index.db-shm"})
        fs::remove(root / f, ec);
    pvs::Ledger<std::int32_t> fresh;
    assert(fresh.open(root, e));
    fresh.close();
    const pvs::FileIdentity id2 = pvs::file_identity(root / "index.db");
    assert(id2.valid());

    cat.clear();
    assert(!store.load_catalog(root, cat, nullptr) && cat.empty());

    // Long-lived connection detects the changed identity and reopens cleanly.
    pvs::Ledger<std::int32_t> writer;
    assert(writer.open(root, e));
    pvs::FileIdentity id3 = pvs::file_identity(root / "index.db");
    for (const char* f : {"index.db", "index.db-wal", "index.db-shm"})
        fs::remove(root / f, ec);
    pvs::Ledger<std::int32_t> dummy;
    assert(dummy.open(root, e));
    dummy.close();
    assert(pvs::reopen_if_changed(writer, root, id3, e));
    assert(pvs::file_identity(root / "index.db").valid());
    std::vector<std::string> after;
    assert(writer.list_rids(after, e) && after.empty());

    std::printf("test_selfheal: PASS\n");
    return 0;
}
