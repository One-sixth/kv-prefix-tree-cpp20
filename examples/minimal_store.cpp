// Minimal end-to-end example: lock -> save -> catalog -> admit -> restore -> gc.
#include <kv_prefix_store/admit.hpp>
#include <kv_prefix_store/block_store.hpp>
#include <kv_prefix_store/default_policy.hpp>
#include <kv_prefix_store/ledger.hpp>

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace pvs = kv_prefix_store;

int main() {
    using Annex = std::pair<std::int64_t, std::uint64_t>;
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "pvs_minimal_store";

    pvs::DirLock lock;
    std::string err;
    if (!lock.acquire(root, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }

    pvs::DefaultPolicy policy;
    pvs::Store<pvs::DefaultPolicy>::Options opts;
    opts.segment_tokens = 4;          // demo block size; production default is 16384
    opts.ram_cache_bytes = 1u << 20;  // content-id keyed LRU read cache
    pvs::Store<pvs::DefaultPolicy> store(policy, opts);

    pvs::Ledger<std::int32_t> index;
    if (!index.open(root, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }

    pvs::Identity ex;
    ex.engine_id = "minimal-demo";
    const std::vector<std::int32_t> tokens{1, 2, 3, 4, 5, 6, 7, 8};
    const std::vector<Annex> annex{{2, 0xaabb}};
    std::string rid;
    if (!store.save(root, ex, tokens, annex, index, err, &rid)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }

    std::vector<pvs::CatalogEntry<std::int32_t, Annex>> catalog;
    if (!store.load_catalog(root, catalog, nullptr) || catalog.empty()) return 1;
    // Strict prefix: the arriving request has one more token than the ckpt.
    std::vector<std::int32_t> req = tokens;
    req.push_back(99);
    const auto ranked = pvs::AdmitArbiter<std::int32_t, Annex>::pick_ranked(req, annex, catalog, ex);
    if (ranked.empty() || catalog[ranked.front()].rid != rid) return 1;

    pvs::Materialized<std::int32_t, Annex> mat;
    if (!store.restore(root, rid, ex, index, err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    (void) mat;
    store.touch_catalog(root, tokens, nullptr);

    std::size_t expired = 0, files = 0;
    auto verify = [&](const std::filesystem::path& r, const std::string& h, std::string& e) {
        return store.verify_segment(r, h, e);
    };
    if (!index.gc(root, verify, &expired, &files, err)) return 1;

    std::printf("minimal_store: OK (rid=%s)\n", rid.c_str());
    return 0;
}
