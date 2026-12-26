// Default identity, checkpoint codec and payload policy.
// Byte layout matches the legacy store so golden vectors are reproducible;
// no model geometry, layers or payload semantics live in the library.
#pragma once

#include <kv_prefix_store/hash.hpp>
#include <kv_prefix_store/types.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace kv_prefix_store {

struct Identity {
    std::string engine_id;         // model / version / pack fingerprint bytes
    std::uint32_t format_version = 1;
    std::string layout_tag;        // optional opaque geometry bytes fed into content ids
};

// ADL customization point: adapters may overload identity_bytes for their own
// identity type (e.g. a strongly typed geometry struct).
inline std::string identity_bytes(const Identity& ex) {
    return ex.engine_id + ex.layout_tag;
}
inline std::string engine_id_bytes(const Identity& ex) { return ex.engine_id; }
inline std::string layout_tag_bytes(const Identity& ex) { return ex.layout_tag; }

// Customization resolution: Policy static member first, then ADL on IdentityT.
template <class Policy, class IdentityT>
inline std::string policy_identity_bytes(const IdentityT& ex) {
    if constexpr (requires { Policy::identity_bytes(ex); })
        return Policy::identity_bytes(ex);
    else
        return identity_bytes(ex);
}
template <class Policy, class IdentityT>
inline std::string policy_engine_id_bytes(const IdentityT& ex) {
    if constexpr (requires { Policy::engine_id_bytes(ex); })
        return Policy::engine_id_bytes(ex);
    else if constexpr (requires { engine_id_bytes(ex); })
        return engine_id_bytes(ex);
    else
        return policy_identity_bytes<Policy>(ex);
}
template <class Policy, class IdentityT>
inline std::string policy_layout_tag_bytes(const IdentityT& ex) {
    if constexpr (requires { Policy::layout_tag_bytes(ex); })
        return Policy::layout_tag_bytes(ex);
    else if constexpr (requires { layout_tag_bytes(ex); })
        return layout_tag_bytes(ex);
    else
        return std::string();
}

template <class Policy>
struct CheckpointCodec {
    using TokenT = typename Policy::token_type;
    using AnnexT = typename Policy::annex_type;
    using IdentityT = typename Policy::identity_type;

    static std::vector<std::uint8_t> serialize(
        const IdentityT& ex, std::span<const TokenT> tokens,
        std::span<const AnnexT> annex, std::span<const SegEntry> segs,
        std::span<const AuxEntry> aux, std::string& err) {
        err.clear();
        const std::string id = policy_identity_bytes<Policy>(ex);
        if (id.size() > 0xffffffffULL) { err = "identity too long"; return {}; }
        std::vector<std::uint8_t> b;
        b.reserve(8 + 28 + id.size() + tokens.size() * sizeof(TokenT) +
                  annex.size() * 16 + segs.size() * 52 + aux.size() * 44);
        b.insert(b.end(), kCkptMagic, kCkptMagic + 8);
        put_u32(b, ex.format_version);
        put_u32(b, static_cast<std::uint32_t>(tokens.size()));
        put_u32(b, static_cast<std::uint32_t>(annex.size()));
        put_u32(b, static_cast<std::uint32_t>(segs.size()));
        put_u32(b, static_cast<std::uint32_t>(aux.size()));
        put_u32(b, static_cast<std::uint32_t>(id.size()));
        put_u32(b, 0);  // reserved
        b.insert(b.end(), id.begin(), id.end());
        const auto tb = token_bytes(tokens);
        b.insert(b.end(), tb.begin(), tb.end());
        for (const auto& a : annex) {
            const auto ab = annex_serialize(a);
            if (ab.size() != 16) { err = "annex must serialize to 16 bytes"; return {}; }
            b.insert(b.end(), ab.begin(), ab.end());
        }
        for (const auto& s : segs) {
            if (s.hash.size() != 32) { err = "segment content id is not 32 hex chars"; return {}; }
            b.push_back(s.kind); b.push_back(0); b.push_back(0); b.push_back(0);
            put_u32(b, s.block);
            put_u32(b, s.n_tokens);
            b.insert(b.end(), s.hash.begin(), s.hash.end());
            put_u64(b, s.bytes);
        }
        for (const auto& a : aux) {
            if (a.hash.size() != 32) { err = "aux content id is not 32 hex chars"; return {}; }
            b.push_back(a.kind); b.push_back(0); b.push_back(0); b.push_back(0);
            b.insert(b.end(), a.hash.begin(), a.hash.end());
            put_u64(b, a.bytes);
        }
        return b;
    }

    static bool parse(std::span<const std::uint8_t> body,
                      ParsedCheckpoint<TokenT, AnnexT>& out, std::string& err) {
        err.clear();
        out = ParsedCheckpoint<TokenT, AnnexT>{};
        if (body.size() < 8 || std::memcmp(body.data(), kCkptMagic, 8) != 0) {
            err = "checkpoint magic mismatch"; return false;
        }
        const std::uint8_t* p = body.data() + 8;
        const std::uint8_t* e = body.data() + body.size();
        std::uint32_t n_tok = 0, n_anx = 0, n_seg = 0, n_aux = 0, id_len = 0, reserved = 0;
        if (!get_u32(p, e, out.format_version) || !get_u32(p, e, n_tok) ||
            !get_u32(p, e, n_anx) || !get_u32(p, e, n_seg) ||
            !get_u32(p, e, n_aux) || !get_u32(p, e, id_len) ||
            !get_u32(p, e, reserved)) { err = "checkpoint header truncated"; return false; }
        if (reserved != 0) { err = "checkpoint reserved field is nonzero"; return false; }
        if (static_cast<std::size_t>(e - p) < id_len) {
            err = "checkpoint identity truncated"; return false;
        }
        out.identity.assign(reinterpret_cast<const char*>(p), id_len);
        p += id_len;
        const std::size_t tb = static_cast<std::size_t>(n_tok) * sizeof(TokenT);
        if (static_cast<std::size_t>(e - p) < tb) { err = "checkpoint tokens truncated"; return false; }
        out.tokens = tokens_from_bytes<TokenT>(p, tb);
        p += tb;
        if (static_cast<std::size_t>(e - p) < static_cast<std::size_t>(n_anx) * 16) {
            err = "checkpoint annex truncated"; return false;
        }
        out.annex.reserve(n_anx);
        for (std::uint32_t i = 0; i < n_anx; ++i) {
            AnnexT a{};
            if (!annex_deserialize(p, p + 16, a)) {
                err = "checkpoint annex invalid"; return false;
            }
            out.annex.push_back(std::move(a));
            p += 16;
        }
        out.segs.reserve(n_seg);
        for (std::uint32_t i = 0; i < n_seg; ++i) {
            if (e - p < 4 + 4 + 4 + 32 + 8) { err = "checkpoint seg ref truncated"; return false; }
            const std::uint8_t k = *p++;
            if (p[0] || p[1] || p[2]) { err = "checkpoint seg padding is nonzero"; return false; }
            p += 3;
            std::uint32_t block = 0, nt = 0; std::uint64_t bytes = 0;
            get_u32(p, e, block); get_u32(p, e, nt);
            const std::string hash(reinterpret_cast<const char*>(p), 32); p += 32;
            get_u64(p, e, bytes);
            out.segs.push_back({k, block, nt, hash, bytes});
        }
        out.aux.reserve(n_aux);
        for (std::uint32_t i = 0; i < n_aux; ++i) {
            if (e - p < 4 + 32 + 8) { err = "checkpoint aux ref truncated"; return false; }
            const std::uint8_t k = *p++;
            if (p[0] || p[1] || p[2]) { err = "checkpoint aux padding is nonzero"; return false; }
            p += 3;
            const std::string hash(reinterpret_cast<const char*>(p), 32); p += 32;
            std::uint64_t bytes = 0;
            get_u64(p, e, bytes);
            out.aux.push_back({k, hash, bytes});
        }
        if (p != e) { err = "checkpoint trailing bytes"; return false; }
        return true;
    }

    static std::string checkpoint_id(const IdentityT& ex, std::span<const TokenT> tokens,
                                     std::span<const AnnexT> annex,
                                     std::span<const SegEntry> segs,
                                     std::span<const AuxEntry> aux) {
        std::vector<std::uint8_t> fv;
        put_u32(fv, ex.format_version);
        std::vector<std::uint8_t> nt;
        put_u32(nt, static_cast<std::uint32_t>(tokens.size()));
        std::vector<std::vector<std::uint8_t>> parts;
        parts.push_back(std::move(fv));
        const std::string id = policy_identity_bytes<Policy>(ex);
        parts.emplace_back(id.begin(), id.end());
        parts.push_back(nt);
        parts.push_back(token_bytes(tokens));
        for (const auto& a : annex) parts.push_back(annex_serialize(a));
        for (const auto& s : segs) {
            std::vector<std::uint8_t> b;
            b.push_back(s.kind);
            put_u32(b, s.block);
            put_u32(b, s.n_tokens);
            b.insert(b.end(), s.hash.begin(), s.hash.end());
            parts.push_back(std::move(b));
        }
        for (const auto& a : aux) {
            std::vector<std::uint8_t> b;
            b.push_back(a.kind);
            b.insert(b.end(), a.hash.begin(), a.hash.end());
            parts.push_back(std::move(b));
        }
        return HashPolicy::hex(HashPolicy::content_id(parts));
    }

    static std::uint64_t reserve_bytes(const IdentityT& ex, std::span<const TokenT> tokens,
                                       std::span<const AnnexT> annex,
                                       std::span<const SegEntry> segs,
                                       std::span<const AuxEntry> aux) {
        const std::uint64_t fixed = 8 + 7 * 4 + policy_identity_bytes<Policy>(ex).size() +
                                   HashPolicy::trailer_bytes;
        return fixed + static_cast<std::uint64_t>(tokens.size()) * sizeof(TokenT) +
               static_cast<std::uint64_t>(annex.size()) * 16 +
               static_cast<std::uint64_t>(segs.size()) * (4 + 4 + 4 + 4 + 32 + 8) +
               static_cast<std::uint64_t>(aux.size()) * (4 + 4 + 32 + 8);
    }
};

template <class Policy>
struct StorePolicyConceptCheck;

struct DefaultPolicy {
    using token_type = std::int32_t;
    using annex_type = std::pair<std::int64_t, std::uint64_t>;
    using identity_type = Identity;
    using codec_type = CheckpointCodec<DefaultPolicy>;

    // Legacy wire names; an adapter supplies its own kind_name/kind_from_name.
    static constexpr std::array<const char*, 6> kKindNames = {
        "lat", "pool", "ivg", "hring", "pics", "tokens"};

    static std::string kind_name(std::uint8_t k) {
        return k < kKindNames.size() ? std::string(kKindNames[k]) : std::string();
    }
    static bool kind_from_name(const std::string& s, std::uint8_t& out) {
        for (std::uint8_t i = 0; i < kKindNames.size(); ++i)
            if (s == kKindNames[i]) { out = i; return true; }
        return false;
    }
    static std::size_t alignment() noexcept { return 16; }

    // Deterministic toy payload used by the minimal example and tests.
    bool prepare_block(std::span<const token_type> tokens, std::span<const annex_type>,
                       const identity_type&, std::uint32_t block, Blobs& out,
                       std::string& err) const {
        err.clear();
        const std::size_t bytes = std::max<std::size_t>(16, tokens.size() * 16);
        Blob b;
        b.kind = 0;
        b.block = block;
        b.bytes.resize(bytes, 0);
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            const std::uint32_t t = static_cast<std::uint32_t>(tokens[i]);
            for (std::size_t j = 0; j < 4; ++j)
                b.bytes[i * 16 + j] = static_cast<std::uint8_t>((t >> (8 * j)) ^ block);
        }
        out.push_back(std::move(b));
        return true;
    }

    // Generic parent reuse: keep all parent shards from earlier blocks.
    // Adapters can tighten this (e.g. exact kinds per block / SWA tail rules).
    bool reuse_parent(const ParsedCheckpoint<token_type, annex_type>& parent,
                      std::uint32_t new_block, std::vector<SegEntry>& reused,
                      std::string& err) const {
        err.clear();
        reused.clear();
        for (const auto& s : parent.segs)
            if (s.block < new_block) reused.push_back(s);
        return true;
    }

    bool apply(const Materialized<token_type, annex_type>&, std::string& err) const {
        err.clear();
        return true;
    }
    std::uint64_t estimate_bytes(std::uint8_t, std::uint32_t, const identity_type&) const {
        return 0;
    }
};

struct EnvPolicy {
    virtual ~EnvPolicy() = default;
    virtual std::optional<std::size_t> segment_tokens() const { return std::nullopt; }
    virtual std::optional<std::uint64_t> cap_bytes() const { return std::nullopt; }
    virtual std::optional<std::size_t> ram_cache_bytes() const { return std::nullopt; }
    virtual bool touch_on_hit() const { return true; }
};

}  // namespace kv_prefix_store
