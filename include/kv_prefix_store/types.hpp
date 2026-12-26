// Core value types, byte helpers and concepts for the KV prefix-tree library.
// CPU-only, C++20, freestanding of OS headers.
#pragma once

#include <algorithm>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kv_prefix_store {

// A token is a small trivially-copyable scalar; its byte width is part of the
// SQLite prefix comparison and of the on-disk checkpoint layout.
template <class T>
concept Token = std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T> &&
                sizeof(T) <= 8 && sizeof(T) > 0;

// Explicit little-endian encoding of any Token. Never reinterpret_cast a
// struct onto disk; on big-endian hosts reverse each element's bytes.
template <Token T>
inline std::vector<std::uint8_t> token_bytes(std::span<const T> tokens) {
    std::vector<std::uint8_t> out(tokens.size() * sizeof(T));
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        std::uint8_t raw[sizeof(T)];
        std::memcpy(raw, &tokens[i], sizeof(T));
        std::uint8_t* dst = out.data() + i * sizeof(T);
        if constexpr (std::endian::native == std::endian::little)
            std::memcpy(dst, raw, sizeof(T));
        else
            for (std::size_t j = 0; j < sizeof(T); ++j) dst[j] = raw[sizeof(T) - 1 - j];
    }
    return out;
}

template <Token T>
inline std::vector<T> tokens_from_bytes(const std::uint8_t* p, std::size_t n) {
    if (n % sizeof(T) != 0) return {};
    std::vector<T> out(n / sizeof(T));
    for (std::size_t i = 0; i < out.size(); ++i) {
        std::uint8_t raw[sizeof(T)];
        if constexpr (std::endian::native == std::endian::little)
            std::memcpy(raw, p + i * sizeof(T), sizeof(T));
        else
            for (std::size_t j = 0; j < sizeof(T); ++j)
                raw[j] = p[i * sizeof(T) + sizeof(T) - 1 - j];
        std::memcpy(&out[i], raw, sizeof(T));
    }
    return out;
}

inline void put_u32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
inline void put_u64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
inline bool get_u32(const std::uint8_t*& p, const std::uint8_t* e, std::uint32_t& v) {
    if (e - p < 4) return false;
    v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(p[i]) << (8 * i);
    p += 4;
    return true;
}
inline bool get_u64(const std::uint8_t*& p, const std::uint8_t* e, std::uint64_t& v) {
    if (e - p < 8) return false;
    v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    p += 8;
    return true;
}
inline void store_be64(std::uint8_t* p, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>(v >> (56 - 8 * i));
}
inline std::uint64_t load_be64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

// Annex is checkpoint-level side metadata (e.g. picture fingerprints). The
// default overload below handles the legacy 16-byte (int64, uint64) pair;
// other models specialize/overload annex_serialize in their own namespace.
inline std::vector<std::uint8_t> annex_serialize(
    const std::pair<std::int64_t, std::uint64_t>& a) {
    std::vector<std::uint8_t> b;
    b.reserve(16);
    put_u64(b, static_cast<std::uint64_t>(a.first));
    put_u64(b, a.second);
    return b;
}
inline bool annex_deserialize(const std::uint8_t* p, const std::uint8_t* e,
                              std::pair<std::int64_t, std::uint64_t>& out) {
    if (e - p < 16) return false;
    std::uint64_t a = 0, h = 0;
    const std::uint8_t* q = p;
    if (!get_u64(q, e, a) || !get_u64(q, e, h)) return false;
    out = {static_cast<std::int64_t>(a), h};
    return true;
}

template <class A>
concept Annex = std::equality_comparable<A> && requires(const A& a) {
    { annex_serialize(a) } -> std::convertible_to<std::vector<std::uint8_t>>;
};

// Relative directory/file names. All paths are built with filesystem::path /,
// never by concatenating "/" strings.
struct StorePaths {
    std::string seg_dir = "segments";
    std::string aux_dir = "aux";
    std::string ckpt_dir = "ckpt";
    std::string lock_suffix = ".engine.lock";
    std::string db_name = "index.db";
};

inline bool valid_store_paths(const StorePaths& p) noexcept {
    const auto bad = [](const std::string& s) {
        if (s.empty()) return true;
        for (const char c : s) {
            if (c == '<' || c == '>' || c == ':' || c == '"' || c == '/' ||
                c == '\\' || c == '|' || c == '?' || c == '*') return true;
        }
        return s.back() == '.' || s.back() == ' ';
    };
    return !bad(p.seg_dir) && !bad(p.aux_dir) && !bad(p.ckpt_dir) &&
           !bad(p.db_name) && !bad(p.lock_suffix);
}

inline std::string blob_key(const std::string& kind, const std::string& hash) {
    return kind + '\x1f' + hash;
}
inline std::filesystem::path aux_path(const std::filesystem::path& root,
                                      const StorePaths& paths,
                                      const std::string& kind,
                                      const std::string& hash) {
    return root / paths.aux_dir / (hash + "." + kind);
}

struct SegRef {
    std::string hash;
    std::uint64_t bytes = 0;
};
struct BlobRef {
    std::string kind;
    std::string hash;
    std::uint64_t bytes = 0;
};

template <Token TokenT = std::int32_t>
struct CkptRow {
    std::string rid;
    std::uint32_t n_tokens = 0;
    std::string parent;
    std::uint64_t last_used_ms = 0;
    std::uint64_t ckpt_bytes = 0;
    std::uint64_t created_ms = 0;
    std::vector<TokenT> tokens;
    std::vector<SegRef> segs;
    std::vector<BlobRef> blobs;
};

// Volatile process-local references to content-addressed disk blobs (e.g. a
// RAM cache holding decoded payloads). Rebuilt at startup; never persisted.
struct RamHolderLedger {
    std::unordered_map<std::string, std::uint32_t> segs;
    std::unordered_map<std::string, std::uint32_t> blobs;

    void clear() { segs.clear(); blobs.clear(); }
    void add_seg(const std::string& h) { if (!h.empty()) ++segs[h]; }
    void add_blob(const std::string& kind, const std::string& h) {
        if (!kind.empty() && !h.empty()) ++blobs[blob_key(kind, h)];
    }
    std::uint32_t seg(const std::string& h) const {
        const auto it = segs.find(h);
        return it == segs.end() ? 0 : it->second;
    }
    std::uint32_t blob(const std::string& kind, const std::string& h) const {
        const auto it = blobs.find(blob_key(kind, h));
        return it == blobs.end() ? 0 : it->second;
    }
};

// Opaque payload tag on the wire (0..255). Adapters map tags to names and
// interpret payload bytes; the library only hashes/stores/verifies them.
struct SegEntry {
    std::uint8_t kind = 0;
    std::uint32_t block = 0;
    std::uint32_t n_tokens = 0;
    std::string hash;
    std::uint64_t bytes = 0;
};
struct AuxEntry {
    std::uint8_t kind = 0;
    std::string hash;
    std::uint64_t bytes = 0;
};
struct Blob {
    std::uint8_t kind = 0;
    std::uint32_t block = 0;
    std::vector<std::uint8_t> bytes;
};
using Blobs = std::vector<Blob>;

template <Token TokenT = std::int32_t, Annex AnnexT = std::pair<std::int64_t, std::uint64_t>>
struct CatalogEntry {
    std::string rid;
    std::uint32_t n_tokens = 0;
    std::vector<TokenT> tokens;
    std::vector<AnnexT> annex;
    std::uint32_t format_version = 0;
    std::string identity;
};

struct AuxBlob {
    AuxEntry ref;
    std::vector<std::uint8_t> bytes;
};

template <Token TokenT = std::int32_t, Annex AnnexT = std::pair<std::int64_t, std::uint64_t>>
struct Materialized {
    std::string rid;
    std::vector<TokenT> tokens;
    std::vector<AnnexT> annex;
    Blobs blobs;
    std::vector<AuxBlob> aux;
};

struct ParsedCheckpointBase {
    std::uint32_t format_version = 0;
    std::string identity;
    std::vector<SegEntry> segs;
    std::vector<AuxEntry> aux;
};

template <Token TokenT = std::int32_t, Annex AnnexT = std::pair<std::int64_t, std::uint64_t>>
struct ParsedCheckpoint : ParsedCheckpointBase {
    std::vector<TokenT> tokens;
    std::vector<AnnexT> annex;
};

enum class ErrorKind {
    BadArgument,
    IoError,
    CorruptData,
    CapExceeded,
    LockBusy,
    SchemaMismatch
};

}  // namespace kv_prefix_store
