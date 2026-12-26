// SQLite prefix-tree ledger: content-addressed refcounts, upward touch,
// leaf-first LRU eviction, bad-block descendant expiry and GC.
#pragma once

#include <kv_prefix_store/detail/ledger_impl.hpp>
#include <kv_prefix_store/types.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

struct sqlite3_stmt;

namespace kv_prefix_store {

template <Token TokenT = std::int32_t>
class Ledger {
public:
    Ledger() : impl_(std::make_unique<detail::LedgerImpl>()) {}
    ~Ledger() = default;
    Ledger(const Ledger&) = delete;
    Ledger& operator=(const Ledger&) = delete;
    Ledger(Ledger&&) noexcept = default;
    Ledger& operator=(Ledger&&) noexcept = default;

    bool open(const std::filesystem::path& root, std::string& err,
              const StorePaths& paths = {}) {
        return impl_->open(root, sizeof(TokenT), paths, err);
    }
    void close() noexcept { impl_->close(); }
    bool is_open() const noexcept { return impl_->is_open(); }
    const std::filesystem::path& root() const noexcept { return impl_->root(); }
    const StorePaths& paths() const noexcept { return impl_->paths(); }

    bool load_all(std::vector<CkptRow<TokenT>>& out, std::string& err) const {
        std::vector<detail::RawCkptRow> raw;
        if (!impl_->load_all(raw, err)) return false;
        out.clear();
        out.reserve(raw.size());
        for (auto& r : raw) out.push_back(from_raw(std::move(r)));
        return true;
    }
    bool load_meta(std::vector<CkptRow<TokenT>>& out, std::string& err) const {
        std::vector<detail::RawCkptRow> raw;
        if (!impl_->load_meta(raw, err)) return false;
        out.clear();
        out.reserve(raw.size());
        for (auto& r : raw) out.push_back(from_raw(std::move(r)));
        return true;
    }
    bool list_rids(std::vector<std::string>& out, std::string& err) const {
        return impl_->list_rids(out, err);
    }
    bool total_bytes(std::uint64_t& out, std::string& err) const {
        return impl_->total_bytes(out, err);
    }

    bool upsert_seg(const std::string& hash, std::uint64_t bytes, std::string& err) {
        return impl_->upsert_seg(hash, bytes, err);
    }
    bool delete_seg(const std::string& hash, std::string& err) {
        return impl_->delete_seg(hash, err);
    }
    bool seg_exists(const std::string& hash, std::string& err) const {
        return impl_->seg_exists(hash, err);
    }
    bool upsert_blob(const std::string& kind, const std::string& hash,
                     std::uint64_t bytes, std::string& err) {
        return impl_->upsert_blob(kind, hash, bytes, err);
    }
    bool delete_blob(const std::string& kind, const std::string& hash, std::string& err) {
        return impl_->delete_blob(kind, hash, err);
    }
    bool blob_exists(const std::string& kind, const std::string& hash,
                     std::string& err) const {
        return impl_->blob_exists(kind, hash, err);
    }

    bool upsert_ckpt(CkptRow<TokenT> row, std::string& err) {
        detail::RawCkptRow raw;
        raw.rid = std::move(row.rid);
        raw.n_tokens = row.n_tokens;
        raw.parent = std::move(row.parent);
        raw.last_used_ms = row.last_used_ms;
        raw.ckpt_bytes = row.ckpt_bytes;
        raw.created_ms = row.created_ms;
        raw.tokens = token_bytes(std::span<const TokenT>(row.tokens));
        raw.segs = std::move(row.segs);
        raw.blobs = std::move(row.blobs);
        return impl_->upsert_ckpt(std::move(raw), err);
    }

    bool touch(std::span<const TokenT> req, std::uint64_t now_ms,
               std::size_t* touched_out, std::string& err) {
        return impl_->touch(token_bytes(req), now_ms, touched_out, err);
    }

    template <class SegVerifyFn>
    bool gc(const std::filesystem::path& root, SegVerifyFn&& verify,
            std::size_t* expired_out, std::size_t* files_out, std::string& err,
            const RamHolderLedger* holders = nullptr, std::size_t* rows_out = nullptr) {
        detail::LedgerImpl::SegVerifyFn fn = std::forward<SegVerifyFn>(verify);
        return impl_->gc(root, std::move(fn), expired_out, files_out, err, holders, rows_out);
    }

    bool evict(std::uint64_t max_bytes, std::uint64_t reserve_bytes,
               const std::string& protect_rid, std::size_t* evicted_out, std::string& err,
               const std::unordered_set<std::string>* inflight_segs = nullptr,
               const std::unordered_set<std::string>* inflight_blobs = nullptr,
               const RamHolderLedger* holders = nullptr) {
        return impl_->evict(max_bytes, reserve_bytes, protect_rid, evicted_out, err,
                            inflight_segs, inflight_blobs, holders);
    }
    bool expire_block(const std::string& hash, std::string& err,
                      const RamHolderLedger* holders = nullptr) {
        return impl_->expire_block(hash, err, holders);
    }
    bool expire_blob(const std::string& kind, const std::string& hash, std::string& err,
                     const RamHolderLedger* holders = nullptr) {
        return impl_->expire_blob(kind, hash, err, holders);
    }
    bool catalog_stamp(std::string& stamp, std::string& err) const {
        return impl_->catalog_stamp(stamp, err);
    }
    bool prepare_stmt(const char* sql, sqlite3_stmt** st, std::string& err) const {
        return impl_->prepare_stmt(sql, st, err);
    }

private:
    static CkptRow<TokenT> from_raw(detail::RawCkptRow&& r) {
        CkptRow<TokenT> out;
        out.rid = std::move(r.rid);
        out.n_tokens = r.n_tokens;
        out.parent = std::move(r.parent);
        out.last_used_ms = r.last_used_ms;
        out.ckpt_bytes = r.ckpt_bytes;
        out.created_ms = r.created_ms;
        out.tokens = tokens_from_bytes<TokenT>(r.tokens.data(), r.tokens.size());
        out.segs = std::move(r.segs);
        out.blobs = std::move(r.blobs);
        return out;
    }
    std::unique_ptr<detail::LedgerImpl> impl_;
};

}  // namespace kv_prefix_store
