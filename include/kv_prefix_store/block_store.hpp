// Content-addressed segment persistence, catalog and materialization.
// Model-specific layout, geometry and payload semantics stay in Policy.
#pragma once

#include <kv_prefix_store/default_policy.hpp>
#include <kv_prefix_store/hash.hpp>
#include <kv_prefix_store/ledger.hpp>
#include <kv_prefix_store/platform.hpp>
#include <kv_prefix_store/types.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <list>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kv_prefix_store {

template <class P>
concept StorePolicy = Token<typename P::token_type> && Annex<typename P::annex_type> &&
    requires(const P& p, const typename P::identity_type& ex) {
        typename P::identity_type;
        typename P::codec_type;
        { p.kind_name(std::uint8_t{}) } -> std::convertible_to<std::string>;
        { p.alignment() } -> std::convertible_to<std::size_t>;
    };

inline std::mutex& write_mutex() {
    static std::mutex m;
    return m;
}

inline std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

inline bool read_file(const std::filesystem::path& p,
                      std::vector<std::uint8_t>& out, std::string& err) {
    out.clear();
    std::ifstream f(p, std::ios::binary);
    if (!f) { err = "cannot open " + u8_path(p); return false; }
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    if (f.bad()) { err = "cannot read " + u8_path(p); return false; }
    return true;
}

// tmp + atomic replace; the unique tmp suffix keeps concurrent writers of the
// same content id harmless (they converge on identical bytes).
inline bool atomic_write_file(const std::filesystem::path& path,
                              const std::vector<std::uint8_t>& bytes, std::string& err) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) { err = "cannot create dir for " + u8_path(path) + ": " + ec.message(); return false; }
    static std::atomic<std::uint64_t> seq{0};
    const std::string tmp = u8_path(path) + ".tmp." +
        std::to_string(current_pid()) + "." +
        std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    const std::filesystem::path tmp_path(std::u8string(
        reinterpret_cast<const char8_t*>(tmp.data()), tmp.size()));
    {
        std::ofstream f(tmp_path, std::ios::binary | std::ios::trunc);
        if (!f) { err = "cannot create tmp " + tmp; return false; }
        if (!bytes.empty())
            f.write(reinterpret_cast<const char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()));
        f.flush();
        if (!f) {
            err = "cannot write tmp " + tmp;
            f.close();
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }
    if (!atomic_replace(tmp_path, path, err)) {
        std::error_code rc;
        std::filesystem::remove(tmp_path, rc);
        return false;
    }
    return true;
}

inline bool write_shard(const std::filesystem::path& path,
                        const std::vector<std::uint8_t>& payload, std::string& err) {
    std::vector<std::uint8_t> body;
    body.reserve(8 + payload.size());
    body.insert(body.end(), kSegMagic, kSegMagic + 8);
    body.insert(body.end(), payload.begin(), payload.end());
    HashPolicy::seal(body);
    return atomic_write_file(path, body, err);
}

inline bool read_shard(const std::filesystem::path& path,
                       std::vector<std::uint8_t>& payload, std::string& err) {
    std::vector<std::uint8_t> file, body;
    if (!read_file(path, file, err)) return false;
    if (!HashPolicy::verify_file(file, kSegMagic, body, err)) {
        err = u8_path(path) + ": " + err;
        return false;
    }
    payload.assign(body.begin() + 8, body.end());
    return true;
}

inline bool write_aux(const std::filesystem::path& path,
                      const std::vector<std::uint8_t>& payload, std::string& err) {
    std::vector<std::uint8_t> body;
    body.reserve(8 + payload.size());
    body.insert(body.end(), kAuxMagic, kAuxMagic + 8);
    body.insert(body.end(), payload.begin(), payload.end());
    HashPolicy::seal(body);
    return atomic_write_file(path, body, err);
}

inline bool read_aux(const std::filesystem::path& path,
                     std::vector<std::uint8_t>& payload, std::string& err) {
    std::vector<std::uint8_t> file, body;
    if (!read_file(path, file, err)) return false;
    if (!HashPolicy::verify_file(file, kAuxMagic, body, err)) {
        err = u8_path(path) + ": " + err;
        return false;
    }
    payload.assign(body.begin() + 8, body.end());
    return true;
}

class RamBlockCache {
public:
    static RamBlockCache& instance() {
        static RamBlockCache c;
        return c;
    }
    explicit RamBlockCache(std::size_t cap_bytes = 0) : cap_(cap_bytes) {}
    bool enabled() const noexcept { return cap_ != 0; }
    bool get(const std::string& h, std::vector<std::uint8_t>& out) {
        std::lock_guard<std::mutex> g(mu_);
        auto it = map_.find(h);
        if (it == map_.end()) { ++miss_; return false; }
        out = it->second.payload;
        ++hit_;
        lru_.splice(lru_.begin(), lru_, it->second.pos);
        return true;
    }
    void put(const std::string& h, std::vector<std::uint8_t> payload) {
        std::lock_guard<std::mutex> g(mu_);
        if (cap_ == 0 || payload.size() > cap_) return;
        auto it = map_.find(h);
        if (it != map_.end()) { lru_.splice(lru_.begin(), lru_, it->second.pos); return; }
        Entry e;
        e.payload = std::move(payload);
        e.bytes = e.payload.size() + h.size();
        auto ins = map_.emplace(h, std::move(e));
        if (!ins.second) return;
        lru_.push_front(h);
        ins.first->second.pos = lru_.begin();
        used_ += ins.first->second.bytes;  // account only after insert lands
        trim_locked();
    }
    void stats(std::uint64_t& hit, std::uint64_t& miss,
               std::size_t& bytes, std::size_t& entries) {
        std::lock_guard<std::mutex> g(mu_);
        hit = hit_; miss = miss_; bytes = used_; entries = map_.size();
    }

private:
    struct Entry {
        std::vector<std::uint8_t> payload;
        std::list<std::string>::iterator pos;
        std::size_t bytes = 0;
    };
    void trim_locked() {
        while (used_ > cap_ && !lru_.empty()) {
            const std::string h = lru_.back();
            lru_.pop_back();
            auto it = map_.find(h);
            if (it != map_.end()) { used_ -= it->second.bytes; map_.erase(it); }
        }
    }
    mutable std::mutex mu_;
    std::size_t cap_ = 0, used_ = 0;
    std::uint64_t hit_ = 0, miss_ = 0;
    std::unordered_map<std::string, Entry> map_;
    std::list<std::string> lru_;
};

struct CatalogCache {
    std::mutex mu;
    std::string root;
    std::string stamp;
    std::vector<std::string> entries_blob;  // reserved for serialized header cache
    bool valid = false;
    std::size_t count = 0;
};
inline CatalogCache& catalog_cache() {
    static CatalogCache c;
    return c;
}

// Single admit-thread connection reused by load_catalog() and touch_catalog().
template <Token TokenT = std::int32_t>
struct SharedCatalogDb {
    std::mutex mu;
    Ledger<TokenT> db;
    std::filesystem::path root;
    std::uint64_t identity = 0;  // index.db file_identity; 0 = not open
    StorePaths paths;

    // CONTRACT: call only from the single admit thread.
    Ledger<TokenT>& connection(const std::filesystem::path& want_root, std::string& err,
                               const StorePaths& want_paths = {}) {
        std::lock_guard<std::mutex> lk(mu);
        const std::uint64_t id = file_identity(want_root / want_paths.db_name);
        if (!id) { err = "index.db missing"; return db; }
        if (db.is_open() && root == want_root && identity == id && paths.db_name == want_paths.db_name)
            return db;
        Ledger<TokenT> fresh;
        if (!fresh.open(want_root, err, want_paths)) return db;
        db = std::move(fresh);
        root = want_root;
        identity = id;
        paths = want_paths;
        return db;
    }
};

template <Token TokenT>
inline SharedCatalogDb<TokenT>& shared_catalog_db() {
    static SharedCatalogDb<TokenT> s;
    return s;
}

// Detect an external clear/recreate of index.db (old connection holds an orphan
// inode) and reopen the ledger. `remembered_id` must be initialized to 0.
template <Token TokenT>
inline bool reopen_if_changed(Ledger<TokenT>& index,
                              const std::filesystem::path& root,
                              std::uint64_t& remembered_id, std::string& err,
                              const StorePaths& paths = {}) {
    const std::uint64_t want = file_identity(root / paths.db_name);
    if (!want) { err = "index.db missing"; return false; }
    if (index.is_open() && remembered_id == want) return true;
    Ledger<TokenT> fresh;
    if (!fresh.open(root, err, paths)) return false;
    index = std::move(fresh);
    remembered_id = want;
    return true;
}

// Generic segment content id. Adapters place their geometry bytes into
// Identity::layout_tag so the mixed byte sequence is stable across platforms.
template <class Policy>
inline std::string segment_content_id(const typename Policy::identity_type& ex,
                                      const Policy& policy, std::uint8_t kind,
                                      std::uint32_t n_tokens,
                                      std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> fv, nt;
    put_u32(fv, ex.format_version);
    put_u32(nt, n_tokens);
    const std::string kn = policy.kind_name(kind);
    const std::string tag = policy_layout_tag_bytes<Policy>(ex);
    const std::string eng = policy_engine_id_bytes<Policy>(ex);
    // Mix order: format, n_tokens, layout geometry, kind name, engine identity, payload.
    std::vector<std::vector<std::uint8_t>> parts;
    parts.push_back(std::move(fv));
    parts.push_back(std::move(nt));
    parts.emplace_back(tag.begin(), tag.end());
    parts.emplace_back(kn.begin(), kn.end());
    parts.emplace_back(eng.begin(), eng.end());
    parts.emplace_back(payload.begin(), payload.end());
    return HashPolicy::hex(HashPolicy::content_id(parts));
}

template <StorePolicy Policy>
class Store {
public:
    using TokenT = typename Policy::token_type;
    using AnnexT = typename Policy::annex_type;
    using IdentityT = typename Policy::identity_type;
    using Codec = typename Policy::codec_type;
    using Catalog = CatalogEntry<TokenT, AnnexT>;
    using Mat = Materialized<TokenT, AnnexT>;
    using Parsed = ParsedCheckpoint<TokenT, AnnexT>;

    struct Options {
        std::size_t segment_tokens = 16384;
        std::uint64_t cap_bytes = 0;  // 0 = no cap
        std::size_t shard_threads = 4;
        StorePaths paths{};
        std::size_t ram_cache_bytes = 0;
        bool touch_on_hit = true;
    };

    explicit Store(Policy& policy, Options opts = {})
        : policy_(policy), opts_(opts), ram_cache_(opts.ram_cache_bytes) {}

    const Options& options() const noexcept { return opts_; }
    const StorePaths& paths() const noexcept { return opts_.paths; }
    RamBlockCache& ram_cache() noexcept { return ram_cache_; }

    std::filesystem::path seg_path(const std::filesystem::path& root,
                                   const std::string& hash) const {
        return root / opts_.paths.seg_dir / (hash + ".seg");
    }
    std::filesystem::path aux_path_for(const std::filesystem::path& root,
                                       const AuxEntry& a) const {
        return aux_path(root, opts_.paths, policy_.kind_name(a.kind), a.hash);
    }
    std::filesystem::path ckpt_path(const std::filesystem::path& root,
                                    const std::string& rid) const {
        return root / opts_.paths.ckpt_dir / (rid + ".ckpt");
    }

    // Save an aligned prefix; payload blobs are produced by Policy::prepare_block.
    bool save(const std::filesystem::path& root, const IdentityT& ex,
              std::span<const TokenT> tokens, std::span<const AnnexT> annex,
              Ledger<TokenT>& index, std::string& err,
              std::string* rid_out = nullptr,
              const RamHolderLedger* holders = nullptr) {
        if constexpr (requires(const Policy& p) {
            p.prepare_block(tokens, annex, ex, std::uint32_t{}, std::declval<Blobs&>(),
                            std::declval<std::string&>());
        }) {
            Blobs blobs;
            if (!policy_.prepare_block(tokens, annex, ex, 0, blobs, err)) return false;
            return save_packed(root, ex, tokens, annex, blobs, index, err, rid_out, holders);
        } else {
            err = "policy does not implement prepare_block; use save_packed";
            return false;
        }
    }

    // Save an aligned prefix from already-packed blobs.
    bool save_packed(const std::filesystem::path& root, const IdentityT& ex,
                     std::span<const TokenT> tokens, std::span<const AnnexT> annex,
                     const Blobs& blobs, Ledger<TokenT>& index, std::string& err,
                     std::string* rid_out = nullptr,
                     const RamHolderLedger* holders = nullptr) {
        std::lock_guard<std::mutex> write_lock(write_mutex());
        err.clear();
        if (rid_out) rid_out->clear();
        if (root.empty()) { err = "kv-store root is empty"; return false; }
        if (!index.is_open()) { err = "kv-store index is not open"; return false; }
        if (tokens.empty()) { err = "kv-store snapshot has no tokens"; return false; }
        const std::size_t seg_tok = opts_.segment_tokens;
        if (seg_tok == 0 || tokens.size() % seg_tok != 0) {
            err = "kv-store snapshot is not at a segment boundary";
            return false;
        }
        const auto is_aux_kind = [&](std::uint8_t k) {
            if constexpr (requires { policy_.is_aux_kind(k); })
                return policy_.is_aux_kind(k);
            else {
                const std::string name = policy_.kind_name(k);
                return name == "pics" || name == "tokens" ||
                       name == "annex" || name == "meta";
            }
        };
        const std::uint32_t n_tok = static_cast<std::uint32_t>(tokens.size());
        const std::size_t n_blocks = tokens.size() / seg_tok;
        std::vector<SegEntry> segs;
        std::vector<AuxEntry> aux;
        std::vector<Pending> pending;
        std::unordered_set<std::string> inflight_segs, inflight_blobs;
        segs.reserve(blobs.size());

        for (const auto& b : blobs) {
            if (b.block >= n_blocks) { err = "kv-store blob block index out of range"; return false; }
            const bool meta = is_aux_kind(b.kind);
            const std::uint32_t cnt = meta ? n_tok : static_cast<std::uint32_t>(seg_tok);
            const std::string h = segment_content_id(ex, policy_, b.kind, cnt, b.bytes);
            const std::uint64_t bytes = 8 + b.bytes.size() + HashPolicy::trailer_bytes;
            if (meta) {
                aux.push_back({b.kind, h, bytes});
                inflight_blobs.insert(blob_key(policy_.kind_name(b.kind), h));
                pending.push_back({aux_path_for(root, {b.kind, h, bytes}), b.bytes, true});
            } else {
                segs.push_back({b.kind, b.block, cnt, h, bytes});
                inflight_segs.insert(h);
                auto pp = seg_path(root, h);
                std::error_code ex_ec;
                if (!std::filesystem::exists(pp, ex_ec) || ex_ec)
                    pending.push_back({pp, b.bytes, false});
            }
        }
        const std::string rid = Codec::checkpoint_id(ex, tokens, annex, segs, aux);
        std::uint64_t reserve = Codec::reserve_bytes(ex, tokens, annex, segs, aux);
        for (const auto& s : segs) reserve += s.bytes;
        for (const auto& a : aux) reserve += a.bytes;
        if (!reserve_index_cap(index, reserve, inflight_segs, inflight_blobs, holders, err))
            return false;

        // Parallel shard fan-out; errors are captured, never thrown across API.
        if (!write_pending(pending, false, err)) return false;

        std::vector<std::uint8_t> body = Codec::serialize(ex, tokens, annex, segs, aux, err);
        if (body.empty()) {
            err = "kv-store checkpoint serialize failed: " + err;
            return false;
        }
        HashPolicy::seal(body);
        const auto cp = ckpt_path(root, rid);
        if (!atomic_write_file(cp, body, err)) return false;
        if (!upsert_index(index, root, rid, ex, tokens, segs, aux, err)) return false;
        if (!post_save_verify(root, cp, segs, aux, err)) return false;
        if (rid_out) *rid_out = rid;
        return true;
    }

    // Append one aligned block to a parent checkpoint. Parent reuse rules are
    // injected through Policy::reuse_parent; this layer validates strict prefix,
    // identity/format match, parent shard existence and cap reserve.
    bool save_append(const std::filesystem::path& root, const IdentityT& ex,
                     std::span<const TokenT> tokens, std::span<const AnnexT> annex,
                     const std::string& parent_rid, Ledger<TokenT>& index,
                     std::string& err, std::string* rid_out = nullptr,
                     const RamHolderLedger* holders = nullptr) {
        if constexpr (requires(const Policy& p, const Parsed& par) {
            p.reuse_parent(par, std::uint32_t{}, std::declval<std::vector<SegEntry>&>(),
                           std::declval<std::string&>());
        }) {
            // validated below via the parsed parent
        } else {
            err = "policy does not implement reuse_parent";
            return false;
        }
        std::lock_guard<std::mutex> write_lock(write_mutex());
        err.clear();
        if (rid_out) rid_out->clear();
        if (parent_rid.empty()) { err = "kv-store append needs a parent checkpoint"; return false; }
        if (root.empty() || !index.is_open()) { err = "kv-store root/index is not open"; return false; }
        const std::size_t seg_tok = opts_.segment_tokens;
        if (seg_tok == 0 || tokens.empty() || tokens.size() % seg_tok != 0) {
            err = "kv-store snapshot is not at a segment boundary";
            return false;
        }
        std::vector<std::uint8_t> file, body;
        if (!read_file(ckpt_path(root, parent_rid), file, err)) return false;
        if (!HashPolicy::unseal(file, body, err)) {
            err = "parent " + parent_rid + ": " + err;
            return false;
        }
        Parsed parent;
        if (!Codec::parse(body, parent, err)) return false;
        if (parent.format_version != ex.format_version ||
            parent.identity != policy_identity_bytes<Policy>(ex)) {
            err = "parent checkpoint belongs to a different engine";
            return false;
        }
        if (parent.tokens.size() >= tokens.size() ||
            !std::equal(parent.tokens.begin(), parent.tokens.end(), tokens.begin())) {
            err = "parent tokens are not a strict prefix of the new checkpoint";
            return false;
        }
        if (parent.tokens.size() % seg_tok != 0) { err = "parent is not block aligned"; return false; }
        std::vector<SegEntry> segs;
        if (!policy_.reuse_parent(parent, static_cast<std::uint32_t>(parent.tokens.size() / seg_tok),
                                  segs, err)) return false;
        const std::uint32_t nb = static_cast<std::uint32_t>(parent.tokens.size() / seg_tok);
        std::error_code ec;
        std::unordered_set<std::string> inflight_segs, old_hashes;
        for (const auto& s : segs) {
            inflight_segs.insert(s.hash);
            old_hashes.insert(s.hash);
            if (!std::filesystem::exists(seg_path(root, s.hash), ec) || ec) {
                err = "parent shard " + s.hash + " is missing";
                return false;
            }
        }
        Blobs blobs;
        if (!policy_.prepare_block(tokens, annex, ex, nb, blobs, err)) return false;
        if (blobs.empty()) { err = "kv-store append has no new blobs"; return false; }
        for (const auto& b : blobs) {
            if (b.block != nb) { err = "kv-store append mixes block numbers"; return false; }
            const std::string h = segment_content_id(ex, policy_, b.kind,
                                                     static_cast<std::uint32_t>(seg_tok), b.bytes);
            segs.push_back({b.kind, nb, static_cast<std::uint32_t>(seg_tok), h,
                            8 + b.bytes.size() + HashPolicy::trailer_bytes});
            inflight_segs.insert(h);
        }
        const std::vector<AuxEntry> aux;
        const std::unordered_set<std::string> inflight_blobs;
        const std::string rid = Codec::checkpoint_id(ex, tokens, annex, segs, aux);
        std::uint64_t reserve = Codec::reserve_bytes(ex, tokens, annex, segs, aux);
        for (const auto& s : segs)
            if (!old_hashes.count(s.hash)) reserve += s.bytes;
        if (!reserve_index_cap(index, reserve, inflight_segs, inflight_blobs, holders, err,
                               parent_rid)) return false;
        std::vector<Pending> pending;
        for (const auto& b : blobs) {
            const std::string h = segment_content_id(ex, policy_, b.kind,
                                                     static_cast<std::uint32_t>(seg_tok), b.bytes);
            const auto p = seg_path(root, h);
            if (!std::filesystem::exists(p, ec) || ec) pending.push_back({p, b.bytes, false});
        }
        if (!write_pending(pending, false, err)) return false;
        std::vector<std::uint8_t> out = Codec::serialize(ex, tokens, annex, segs, aux, err);
        if (out.empty()) return false;
        HashPolicy::seal(out);
        const auto cp = ckpt_path(root, rid);
        if (!atomic_write_file(cp, out, err)) return false;
        if (!upsert_index(index, root, rid, ex, tokens, segs, aux, err)) return false;
        if (!post_save_verify(root, cp, segs, aux, err)) return false;
        if (rid_out) *rid_out = rid;
        return true;
    }

    // Register a checkpoint whose shards already exist (RAM cold flush).
    bool save_checkpoint_refs(const std::filesystem::path& root, const IdentityT& ex,
                              std::span<const TokenT> tokens, std::span<const AnnexT> annex,
                              std::span<const SegEntry> segs, std::span<const AuxEntry> aux,
                              Ledger<TokenT>& index, std::string& err,
                              std::string* rid_out = nullptr,
                              const RamHolderLedger* holders = nullptr) {
        std::lock_guard<std::mutex> write_lock(write_mutex());
        err.clear();
        if (rid_out) rid_out->clear();
        if (root.empty() || !index.is_open()) { err = "kv-store root/index not ready"; return false; }
        if (tokens.empty()) { err = "kv-store snapshot has no tokens"; return false; }
        if (opts_.segment_tokens == 0 || tokens.size() % opts_.segment_tokens != 0) {
            err = "kv-store checkpoint is not at a segment boundary";
            return false;
        }
        std::unordered_set<std::string> inflight_segs, inflight_blobs;
        std::uint64_t reserve = Codec::reserve_bytes(ex, tokens, annex, segs, aux);
        std::error_code ec;
        for (const auto& s : segs) {
            if (s.hash.size() != 32 || !std::filesystem::exists(seg_path(root, s.hash), ec) || ec) {
                err = "kv-store checkpoint refs a missing block " + s.hash;
                return false;
            }
            inflight_segs.insert(s.hash);
            reserve += s.bytes;
        }
        for (const auto& a : aux) {
            if (a.hash.size() != 32 || !std::filesystem::exists(aux_path_for(root, a), ec) || ec) {
                err = "kv-store checkpoint refs a missing aux blob " + a.hash;
                return false;
            }
            inflight_blobs.insert(blob_key(policy_.kind_name(a.kind), a.hash));
            reserve += a.bytes;
        }
        if (!reserve_index_cap(index, reserve, inflight_segs, inflight_blobs, holders, err))
            return false;
        const std::string rid = Codec::checkpoint_id(ex, tokens, annex, segs, aux);
        const auto cp = ckpt_path(root, rid);
        const bool existed = std::filesystem::exists(cp, ec);
        std::vector<std::uint8_t> body = Codec::serialize(ex, tokens, annex, segs, aux, err);
        if (body.empty()) return false;
        HashPolicy::seal(body);
        if (!atomic_write_file(cp, body, err)) return false;
        if (!upsert_index(index, root, rid, ex, tokens, segs, aux, err)) {
            if (!existed) std::filesystem::remove(cp, ec);
            return false;
        }
        if (!post_save_verify(root, cp, segs, aux, err)) {
            if (!existed) std::filesystem::remove(cp, ec);
            return false;
        }
        if (rid_out) *rid_out = rid;
        return true;
    }

    bool load_catalog(const std::filesystem::path& root,
                      std::vector<Catalog>& out,
                      std::vector<std::string>* logs = nullptr) {
        out.clear();
        if (root.empty()) return false;
        std::string ierr;
        auto& idx = shared_catalog_db<TokenT>().connection(root, ierr, opts_.paths);
        if (!idx.is_open()) {
            if (logs) logs->push_back("kv-store: index.db unavailable (" + ierr + ")");
            return false;
        }
        std::string stamp, serr;
        if (!idx.catalog_stamp(stamp, serr)) {
            if (logs) logs->push_back("kv-store: index.db unavailable (" + serr + ")");
            return false;
        }
        // Composite key (root, index.db file_identity, catalog stamp) mitigates
        // 64-bit identity collisions and equal-length external DB rewrites.
        const std::string key = u8_path(root) + "|" + opts_.paths.ckpt_dir + "|" +
                                std::to_string(shared_catalog_db<TokenT>().identity) + "|" + stamp;
        auto& cache = catalog_cache();
        {
            std::lock_guard<std::mutex> lk(cache.mu);
            if (cache.valid && cache.root == key && cache.stamp == stamp) {
                out.clear();
                out.reserve(cache.entries_blob.size());
                for (const auto& blob : cache.entries_blob)
                    out.push_back(decode_catalog_entry(blob));
                return !out.empty();
            }
        }
        std::vector<std::string> rids;
        if (!idx.list_rids(rids, ierr) || rids.empty()) {
            std::lock_guard<std::mutex> lk(cache.mu);
            cache.valid = true; cache.root = key; cache.stamp = stamp; cache.count = 0;
            cache.entries_blob.clear();
            return false;
        }
        std::vector<Catalog> built;
        built.reserve(rids.size());
        for (const auto& rid : rids) {
            std::vector<std::uint8_t> file, b;
            std::string err;
            Parsed p;
            if (!read_file(ckpt_path(root, rid), file, err) ||
                !HashPolicy::unseal(file, b, err) ||
                !Codec::parse(b, p, err) || p.tokens.empty()) {
                if (logs) logs->push_back("kv-store: skip ckpt " + rid + " (" + err + ")");
                continue;
            }
            Catalog e;
            e.rid = rid;
            e.n_tokens = static_cast<std::uint32_t>(p.tokens.size());
            e.tokens = std::move(p.tokens);
            e.annex = std::move(p.annex);
            e.format_version = p.format_version;
            e.identity = std::move(p.identity);
            built.push_back(std::move(e));
        }
        std::vector<std::string> blobs;
        blobs.reserve(built.size());
        for (const auto& e : built) blobs.push_back(encode_catalog_entry(e));
        {
            std::lock_guard<std::mutex> lk(cache.mu);
            cache.valid = true; cache.root = key; cache.stamp = stamp;
            cache.count = built.size();
            cache.entries_blob = std::move(blobs);
        }
        out = std::move(built);
        return !out.empty();
    }

    bool touch_catalog(const std::filesystem::path& root,
                       std::span<const TokenT> req,
                       std::vector<std::string>* logs = nullptr) {
        if (root.empty() || req.empty() || !opts_.touch_on_hit) return true;
        try {
            std::string ierr;
            auto& idx = shared_catalog_db<TokenT>().connection(root, ierr, opts_.paths);
            if (!idx.is_open()) {
                if (logs) logs->push_back("kv-store: touch: index unavailable (" + ierr + ")");
                return false;
            }
            std::string terr;
            std::size_t touched = 0;
            if (!idx.touch(req, now_ms(), &touched, terr)) {
                if (logs) logs->push_back("kv-store: touch: " + terr);
                return false;
            }
            if (logs) logs->push_back("kv-store: touched " + std::to_string(touched) + " checkpoints");
            return true;
        } catch (const std::exception& e) {
            if (logs) logs->push_back(std::string("kv-store: touch exception: ") + e.what());
            return false;
        } catch (...) {
            if (logs) logs->push_back("kv-store: touch unknown exception");
            return false;
        }
    }

    bool materialize(const std::filesystem::path& root, const IdentityT& ex,
                     const std::string& rid, Ledger<TokenT>& index,
                     Mat& out, std::string& err,
                     const RamHolderLedger* holders = nullptr) {
        std::lock_guard<std::mutex> write_lock(write_mutex());
        err.clear();
        out = Mat{};
        if (root.empty() || rid.empty()) { err = "kv-store catalog entry has no rid"; return false; }
        std::vector<std::uint8_t> file, body;
        if (!read_file(ckpt_path(root, rid), file, err) ||
            !HashPolicy::unseal(file, body, err)) {
            err = "kv-store checkpoint " + rid + ": " + err;
            return false;
        }
        Parsed p;
        if (!Codec::parse(body, p, err) || p.tokens.empty()) {
            err = "kv-store checkpoint " + rid + ": " + err;
            return false;
        }
        out.rid = rid;
        out.tokens = std::move(p.tokens);
        out.annex = std::move(p.annex);
        const std::uint32_t n_tok = static_cast<std::uint32_t>(out.tokens.size());
        auto expire_seg = [&](const std::string& h) {
            std::string ierr;
            if (!index.expire_block(h, ierr, holders) && !ierr.empty())
                err += "; expire_block: " + ierr;
        };
        auto expire_aux = [&](const AuxEntry& a) {
            std::string ierr;
            const std::string kind = policy_.kind_name(a.kind);
            if (!index.expire_blob(kind, a.hash, ierr, holders) && !ierr.empty())
                err += "; expire_blob: " + ierr;
        };
        for (const auto& s : p.segs) {
            std::vector<std::uint8_t> payload;
            if (!ram_cache_.get(s.hash, payload)) {
                std::string perr;
                if (!read_shard(seg_path(root, s.hash), payload, perr) ||
                    segment_content_id(ex, policy_, s.kind, s.n_tokens, payload) != s.hash) {
                    err = "kv-store block " + s.hash + ": " +
                          (perr.empty() ? "content id mismatch" : perr);
                    expire_seg(s.hash);
                    return false;
                }
                ram_cache_.put(s.hash, payload);
            }
            out.blobs.push_back({s.kind, s.block, std::move(payload)});
        }
        for (const auto& a : p.aux) {
            std::vector<std::uint8_t> payload;
            std::string perr;
            if (!read_aux(aux_path_for(root, a), payload, perr) ||
                segment_content_id(ex, policy_, a.kind, n_tok, payload) != a.hash) {
                err = "kv-store aux " + a.hash + ": " +
                      (perr.empty() ? "content id mismatch" : perr);
                expire_aux(a);
                return false;
            }
            out.aux.push_back({a, std::move(payload)});
        }
        return true;
    }

    bool restore(const std::filesystem::path& root, const std::string& rid,
                 const IdentityT& ex, Ledger<TokenT>& index, std::string& err,
                 const RamHolderLedger* holders = nullptr) {
        if constexpr (requires(const Policy& p, const Mat& m) {
            p.apply(m, std::declval<std::string&>());
        }) {
            Mat m;
            if (!materialize(root, ex, rid, index, m, err, holders)) return false;
            return policy_.apply(m, err);
        } else {
            (void) root; (void) rid; (void) ex; (void) index; (void) holders;
            err = "policy does not implement apply";
            return false;
        }
    }

    // Db::gc segment verifier: magic + XXH3 trailer check.
    bool verify_segment(const std::filesystem::path& root,
                        const std::string& hash, std::string& err) const {
        std::vector<std::uint8_t> file, body;
        if (!read_file(seg_path(root, hash), file, err)) return false;
        return HashPolicy::verify_file(file, kSegMagic, body, err);
    }

private:
    static std::string encode_catalog_entry(const Catalog& e) {
        std::vector<std::uint8_t> b;
        put_u32(b, e.format_version);
        put_u32(b, e.n_tokens);
        put_u32(b, static_cast<std::uint32_t>(e.rid.size()));
        put_u32(b, static_cast<std::uint32_t>(e.identity.size()));
        b.insert(b.end(), e.rid.begin(), e.rid.end());
        b.insert(b.end(), e.identity.begin(), e.identity.end());
        const auto tb = token_bytes(std::span<const TokenT>(e.tokens));
        b.insert(b.end(), tb.begin(), tb.end());
        for (const auto& a : e.annex) {
            const auto ab = annex_serialize(a);
            b.insert(b.end(), ab.begin(), ab.end());
        }
        return std::string(reinterpret_cast<const char*>(b.data()), b.size());
    }
    static Catalog decode_catalog_entry(const std::string& s) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
        const auto* e = p + s.size();
        Catalog c;
        std::uint32_t rid_len = 0, id_len = 0;
        get_u32(p, e, c.format_version);
        get_u32(p, e, c.n_tokens);
        get_u32(p, e, rid_len);
        get_u32(p, e, id_len);
        c.rid.assign(reinterpret_cast<const char*>(p), rid_len); p += rid_len;
        c.identity.assign(reinterpret_cast<const char*>(p), id_len); p += id_len;
        const std::size_t tb = static_cast<std::size_t>(c.n_tokens) * sizeof(TokenT);
        c.tokens = tokens_from_bytes<TokenT>(p, std::min(tb, static_cast<std::size_t>(e - p)));
        p += std::min(tb, static_cast<std::size_t>(e - p));
        while (e - p >= 16) {
            AnnexT a{};
            if (!annex_deserialize(p, p + 16, a)) break;
            c.annex.push_back(std::move(a));
            p += 16;
        }
        return c;
    }

    struct Pending {
        std::filesystem::path path;
        std::vector<std::uint8_t> payload;
        bool aux;
    };

    bool reserve_index_cap(Ledger<TokenT>& index, std::uint64_t reserve,
                           const std::unordered_set<std::string>& inflight_segs,
                           const std::unordered_set<std::string>& inflight_blobs,
                           const RamHolderLedger* holders, std::string& err,
                           const std::string& protect_rid = std::string()) {
        if (opts_.cap_bytes == 0 || reserve == 0) return true;
        return index.evict(opts_.cap_bytes, reserve, protect_rid, nullptr, err,
                           &inflight_segs, &inflight_blobs, holders);
    }

    bool upsert_index(Ledger<TokenT>& index, const std::filesystem::path& root,
                      const std::string& rid, const IdentityT& ex,
                      std::span<const TokenT> tokens, std::span<const SegEntry> segs,
                      std::span<const AuxEntry> aux, std::string& err) {
        (void) ex;
        CkptRow<TokenT> row;
        row.rid = rid;
        row.n_tokens = static_cast<std::uint32_t>(tokens.size());
        row.tokens.assign(tokens.begin(), tokens.end());
        row.last_used_ms = row.created_ms = now_ms();
        std::error_code ec;
        row.ckpt_bytes = static_cast<std::uint64_t>(
            std::filesystem::file_size(ckpt_path(root, rid), ec));
        for (const auto& s : segs) row.segs.push_back({s.hash, s.bytes});
        for (const auto& a : aux)
            row.blobs.push_back({policy_.kind_name(a.kind), a.hash, a.bytes});
        if (!index.upsert_ckpt(std::move(row), err)) return false;
        if (opts_.cap_bytes)
            return index.evict(opts_.cap_bytes, 0, rid, nullptr, err);
        return true;
    }

    bool write_pending(const std::vector<Pending>& pending, bool shards_only,
                       std::string& err) {
        std::atomic<std::size_t> next{0};
        std::atomic<bool> failed{false};
        std::mutex err_mu;
        std::string first_err;
        auto worker = [&]() {
            try {
                for (;;) {
                    const std::size_t k = next.fetch_add(1, std::memory_order_relaxed);
                    if (k >= pending.size() || failed.load(std::memory_order_relaxed)) return;
                    const auto& job = pending[k];
                    std::string perr;
                    const bool ok = job.aux && !shards_only
                        ? write_aux(job.path, job.payload, perr)
                        : write_shard(job.path, job.payload, perr);
                    if (!ok) {
                        std::lock_guard<std::mutex> lock(err_mu);
                        if (first_err.empty()) first_err = perr;
                        failed.store(true, std::memory_order_relaxed);
                        return;
                    }
                }
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> lock(err_mu);
                if (first_err.empty()) first_err = e.what();
                failed.store(true, std::memory_order_relaxed);
            } catch (...) {
                std::lock_guard<std::mutex> lock(err_mu);
                if (first_err.empty()) first_err = "kv-store shard worker failed";
                failed.store(true, std::memory_order_relaxed);
            }
        };
        const std::size_t nthreads = std::max<std::size_t>(
            1, std::min(opts_.shard_threads, pending.size()));
        if (pending.empty() || nthreads == 1) worker();
        else {
            std::vector<std::thread> pool;
            pool.reserve(nthreads);
            try {
                for (std::size_t i = 0; i < nthreads; ++i) pool.emplace_back(worker);
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> lock(err_mu);
                if (first_err.empty()) first_err = e.what();
                failed.store(true, std::memory_order_relaxed);
            }
            for (auto& t : pool) t.join();
        }
        if (failed.load()) {
            err = first_err.empty() ? "kv-store shard write failed" : first_err;
            return false;
        }
        return true;
    }

    bool post_save_verify(const std::filesystem::path& root,
                          const std::filesystem::path& cp,
                          std::span<const SegEntry> segs,
                          std::span<const AuxEntry> aux,
                          std::string& err) {
        std::error_code ec;
        for (const auto& s : segs) {
            if (!std::filesystem::exists(seg_path(root, s.hash), ec) || ec) {
                err = "kv-store cap is smaller than the snapshot being written";
                std::error_code rc;
                std::filesystem::remove(cp, rc);
                return false;
            }
        }
        for (const auto& a : aux) {
            if (!std::filesystem::exists(aux_path_for(root, a), ec) || ec) {
                err = "kv-store cap is smaller than the snapshot being written";
                std::error_code rc;
                std::filesystem::remove(cp, rc);
                return false;
            }
        }
        return true;
    }

    Policy& policy_;
    Options opts_;
    RamBlockCache ram_cache_;
};

}  // namespace kv_prefix_store
