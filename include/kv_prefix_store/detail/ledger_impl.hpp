// Internal non-template SQLite ledger core. Public headers never include sqlite3.h.
#pragma once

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

namespace kv_prefix_store::detail {

struct RawCkptRow {
    std::string rid;
    std::uint32_t n_tokens = 0;
    std::string parent;
    std::uint64_t last_used_ms = 0;
    std::uint64_t ckpt_bytes = 0;
    std::uint64_t created_ms = 0;
    std::vector<std::uint8_t> tokens;  // token_width bytes per element, little-endian
    std::vector<SegRef> segs;
    std::vector<BlobRef> blobs;
};

class LedgerImpl {
public:
    using SegVerifyFn = std::function<bool(const std::filesystem::path&,
                                           const std::string&, std::string&)>;

    LedgerImpl();
    ~LedgerImpl();
    LedgerImpl(const LedgerImpl&) = delete;
    LedgerImpl& operator=(const LedgerImpl&) = delete;

    bool open(const std::filesystem::path& root, std::size_t token_width,
              const StorePaths& paths, std::string& err);
    void close() noexcept;
    bool is_open() const noexcept;
    const std::filesystem::path& root() const noexcept;
    const StorePaths& paths() const noexcept;
    std::size_t token_width() const noexcept;

    bool load_all(std::vector<RawCkptRow>&, std::string&) const;
    bool load_meta(std::vector<RawCkptRow>&, std::string&) const;
    bool list_rids(std::vector<std::string>&, std::string&) const;
    bool total_bytes(std::uint64_t&, std::string&) const;

    bool upsert_seg(const std::string&, std::uint64_t, std::string&);
    bool delete_seg(const std::string&, std::string&);
    bool seg_exists(const std::string&, std::string&) const;
    bool upsert_blob(const std::string&, const std::string&, std::uint64_t, std::string&);
    bool delete_blob(const std::string&, const std::string&, std::string&);
    bool blob_exists(const std::string&, const std::string&, std::string&) const;

    bool upsert_ckpt(RawCkptRow, std::string&);
    bool touch(std::span<const std::uint8_t> req_bytes, std::uint64_t now_ms,
               std::size_t* touched_out, std::string&);

    bool gc(const std::filesystem::path& verify_root, SegVerifyFn&& verify,
            std::size_t* expired_out, std::size_t* files_out, std::string& err,
            const RamHolderLedger* holders = nullptr, std::size_t* rows_out = nullptr);
    bool evict(std::uint64_t max_bytes, std::uint64_t reserve_bytes,
               const std::string& protect_rid, std::size_t* evicted_out, std::string& err,
               const std::unordered_set<std::string>* inflight_segs = nullptr,
               const std::unordered_set<std::string>* inflight_blobs = nullptr,
               const RamHolderLedger* holders = nullptr);
    bool expire_block(const std::string&, std::string&, const RamHolderLedger* = nullptr);
    bool expire_blob(const std::string&, const std::string&, std::string&,
                     const RamHolderLedger* = nullptr);
    bool catalog_stamp(std::string& stamp, std::string& err) const;
    bool prepare_stmt(const char*, sqlite3_stmt**, std::string&) const;

private:
    bool expire_by_hash_impl(const std::string& hash, bool is_seg,
                             const std::string& kind, const RamHolderLedger* holders,
                             std::string& err);
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace kv_prefix_store::detail
