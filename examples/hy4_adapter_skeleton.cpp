// Skeleton showing how the legacy Hy4 branch injects its own geometry,
// payload layout and orchestration into the generic library.
// Pure CPU: no model weights, no CUDA, no dependency on project-maya.
#include <kv_prefix_store/admit.hpp>
#include <kv_prefix_store/async_writer.hpp>
#include <kv_prefix_store/block_store.hpp>
#include <kv_prefix_store/ledger.hpp>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace pvs = kv_prefix_store;

// 1) Strongly typed geometry replaces the legacy Hy4Expect. Only the byte
//    serialization of these fields is needed by the library's content ids.
struct LegacyGeometry {
    std::string engine_id;
    std::uint32_t format_version = 1;
    std::uint32_t n_layer = 42, kv_lora = 512, rope = 64, ix_dim = 128;
    std::uint32_t ix_kpool = 4, n_swa = 8, max_ctx = 1048576, kv_fmt = 1;
    std::uint64_t kv_rb = 2912, pool_b = 2, ring = 8, hring_bytes = 8192;
    std::string cvec_tag;
};

namespace adapter {
inline std::uint32_t format_version(const LegacyGeometry& g) { return g.format_version; }
inline std::string engine_id_bytes(const LegacyGeometry& g) {
    return g.engine_id + (g.cvec_tag.empty() ? std::string() : " " + g.cvec_tag);
}
inline std::string layout_tag_bytes(const LegacyGeometry& g) {
    std::vector<std::uint8_t> b;
    pvs::put_u32(b, g.n_layer); pvs::put_u32(b, g.kv_lora); pvs::put_u32(b, g.rope);
    pvs::put_u32(b, g.ix_dim); pvs::put_u32(b, g.ix_kpool); pvs::put_u32(b, g.n_swa);
    pvs::put_u32(b, g.max_ctx); pvs::put_u32(b, g.kv_fmt);
    pvs::put_u64(b, g.kv_rb); pvs::put_u64(b, g.pool_b);
    pvs::put_u64(b, g.ring); pvs::put_u64(b, g.hring_bytes);
    return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}
inline std::string identity_bytes(const LegacyGeometry& g) {
    return engine_id_bytes(g) + layout_tag_bytes(g);
}
}  // namespace adapter

// Free function in the type's associated namespace for ADL lookup.
inline std::string identity_bytes(const LegacyGeometry& g) {
    return adapter::identity_bytes(g);
}

// 2) Payload / parent-reuse policy: the library never interprets row bytes.
struct LegacyPayloadPolicy {
    using token_type = std::int32_t;
    using annex_type = std::pair<std::int64_t, std::uint64_t>;
    using identity_type = LegacyGeometry;
    using codec_type = pvs::CheckpointCodec<LegacyPayloadPolicy>;

    static std::string kind_name(std::uint8_t k) {
        return pvs::DefaultPolicy::kind_name(k);
    }
    static std::size_t alignment() noexcept { return 16; }

    bool prepare_block(std::span<const token_type> tokens, std::span<const annex_type>,
                       const identity_type& g, std::uint32_t block,
                       pvs::Blobs& out, std::string&) const {
        out.clear();
        // In the real branch: Model::kv_store_prepare_block gathers host row
        // views (lat / pool / ivg / hring) for this 16K block.
        pvs::Blob lat{0, block, std::vector<std::uint8_t>(tokens.size() * g.kv_rb, 0)};
        out.push_back(std::move(lat));
        return true;
    }
    bool reuse_parent(const pvs::ParsedCheckpoint<token_type, annex_type>& parent,
                      std::uint32_t new_block, std::vector<pvs::SegEntry>& reused,
                      std::string& err) const {
        err.clear();
        reused.clear();
        // Legacy rule: parent has 2 normalized shards (Lat + Pool) per block,
        // and Ivg/Hring hold only the discarded SWA tail.
        if (parent.segs.size() != static_cast<std::size_t>(new_block) * 2) {
            err = "parent checkpoint is missing block references";
            return false;
        }
        for (const auto& s : parent.segs)
            if (s.block < new_block && (s.kind == 0 || s.kind == 1)) reused.push_back(s);
        return true;
    }
    bool apply(const pvs::Materialized<token_type, annex_type>&, std::string& err) const {
        err.clear();
        // In the real branch: unpack + Model::kv_store_restore (put_rows / stream_rows).
        return true;
    }
    std::uint64_t estimate_bytes(std::uint8_t, std::uint32_t n_tokens,
                                 const identity_type& g) const {
        return static_cast<std::uint64_t>(n_tokens) * g.kv_rb;
    }
};

struct BoundarySave {
    pvs::Store<LegacyPayloadPolicy>* store = nullptr;
    pvs::FileIdentity* db_identity = nullptr;
    template <class Job>
    bool operator()(const Job& job, std::string& out_rid, std::string& e) const {
        pvs::Ledger<std::int32_t> writer;
        if (!pvs::reopen_if_changed(writer, job.root, *db_identity, e, store->paths()))
            return false;
        return store->save_packed(job.root, job.ex, job.tokens, job.annex,
                                  job.payload, writer, e, &out_rid);
    }
};

int main() {
    using Annex = std::pair<std::int64_t, std::uint64_t>;
    LegacyPayloadPolicy policy;
    pvs::Store<LegacyPayloadPolicy>::Options opts;
    opts.segment_tokens = 4;  // 16384 in production
    opts.cap_bytes = 1ull << 30;
    opts.ram_cache_bytes = 64ull << 20;
    pvs::Store<LegacyPayloadPolicy> store(policy, opts);

    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "pvs_hy4_adapter_demo";
    pvs::DirLock dir_lock;
    std::string err;
    if (!dir_lock.acquire(root, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }

    pvs::Ledger<std::int32_t> index;
    if (!index.open(root, err)) return 1;

    LegacyGeometry g;
    g.engine_id = "hy4-pack-fingerprint";
    const std::vector<std::int32_t> tokens{10, 11, 12, 13, 14, 15, 16, 17};
    const std::vector<Annex> annex{{2, 0xabc}};
    std::string rid;
    if (!store.save(root, g, tokens, annex, index, err, &rid)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }

    // Admit uses the same strict-prefix / annex-clamp / identity filter.
    std::vector<pvs::CatalogEntry<std::int32_t, Annex>> cat;
    assert(store.load_catalog(root, cat, nullptr));
    std::vector<std::int32_t> req = tokens;
    req.push_back(99);
    const auto ranked = pvs::AdmitArbiter<std::int32_t, Annex, LegacyGeometry>::pick_ranked(
        req, annex, cat, g);
    assert(!ranked.empty() && cat[ranked.front()].rid == rid);
    assert(store.restore(root, rid, g, index, err));

    // Weak-point prune hook (legacy MAYA_HY4_WEAK_PRUNE): points after the new
    // forward start pos0 are invalidated before replay.
    struct WeakPoint { std::int64_t at; };
    std::vector<WeakPoint> weak{{4096}, {8192}, {12288}};
    const std::size_t dropped = pvs::WeakPrunePolicy<WeakPoint>::prune_inplace(weak, 8192);
    assert(dropped == 1 && weak.size() == 2);

    // AsyncBoundaryWriter: SaveFn owns its own Ledger connection and calls
    // reopen_if_changed to self-heal after an external cache clear.
    pvs::FileIdentity db_identity = pvs::file_identity(root / "index.db");
    pvs::AsyncBoundaryWriter<BoundarySave, std::int32_t, Annex, LegacyGeometry>
        saver(BoundarySave{&store, &db_identity});
    pvs::Blobs blobs;
    assert(policy.prepare_block(tokens, annex, g, 0, blobs, err));
    decltype(saver)::Job job;
    job.root = root;
    job.ex = g;
    job.tokens = tokens;
    job.annex = annex;
    job.payload = blobs;
    assert(saver.submit(std::move(job)));
    std::string out_rid, werr;
    bool had = false;
    assert(saver.wait(out_rid, werr, had) && had && !out_rid.empty());

    std::printf("hy4_adapter_skeleton: OK\n");
    return 0;
}
