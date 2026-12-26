// Pure host-side prefix arbitration and weak-point pruning hook.
// SQLite kv_ckpt.parent is a disk ledger and is never an admit criterion.
#pragma once

#include <kv_prefix_store/default_policy.hpp>
#include <kv_prefix_store/types.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kv_prefix_store {

struct CatalogChoice {
    int index = -1;  // -1: no admissible checkpoint
    std::size_t len = 0;
};

template <Token TokenT, Annex AnnexT, class IdentityT = Identity>
struct AdmitArbiter {
    // Longest strict token prefix of cand in req, clamped back to the start of
    // the first annex entry present on only one side. n_req - 1 is the ceiling:
    // equal-length sequences are deliberately not a prefix.
    static std::size_t prefix_with_annex(std::span<const TokenT> req,
                                         std::span<const TokenT> cand,
                                         std::span<const AnnexT> want,
                                         std::span<const AnnexT> have) {
        if (req.empty() || cand.empty()) return 0;
        const std::size_t lim = std::min(cand.size(), req.size() - 1);
        std::size_t c = 0;
        while (c < lim && req[c] == cand[c]) ++c;
        for (const auto& q : have) {
            const auto pos = annex_start(q);
            if (pos >= 0 && static_cast<std::size_t>(pos) < c &&
                std::none_of(want.begin(), want.end(), [&](const AnnexT& x) {
                    return x == q;
                }))
                c = static_cast<std::size_t>(pos);
        }
        for (const auto& x : want) {
            const auto pos = annex_start(x);
            if (pos >= 0 && static_cast<std::size_t>(pos) < c &&
                std::none_of(have.begin(), have.end(), [&](const AnnexT& q) {
                    return x == q;
                }))
                c = static_cast<std::size_t>(pos);
        }
        return c;
    }

    // Rank admissible catalog entries by longest matching prefix, ties stable.
    // Filters identity/format_version first; a failed restore falls through to
    // the next candidate (ring_holds: resume only at a checkpoint's end).
    static std::vector<std::size_t> pick_ranked(
        std::span<const TokenT> req, std::span<const AnnexT> want,
        const std::vector<CatalogEntry<TokenT, AnnexT>>& cands,
        const IdentityT& ex) {
        const std::string want_id = identity_of(ex);
        std::vector<std::pair<std::size_t, std::size_t>> ok;
        ok.reserve(cands.size());
        for (std::size_t i = 0; i < cands.size(); ++i) {
            const auto& c = cands[i];
            if (c.tokens.empty() || c.tokens.size() >= req.size()) continue;
            if (c.format_version != ex.format_version || c.identity != want_id) continue;
            const std::size_t m = prefix_with_annex(req, c.tokens, want, c.annex);
            if (m != c.tokens.size()) continue;
            ok.emplace_back(m, i);
        }
        std::stable_sort(ok.begin(), ok.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        std::vector<std::size_t> out;
        out.reserve(ok.size());
        for (const auto& x : ok) out.push_back(x.second);
        return out;
    }

    static CatalogChoice pick(std::span<const TokenT> req, std::span<const AnnexT> want,
                              const std::vector<CatalogEntry<TokenT, AnnexT>>& cands,
                              const IdentityT& ex) {
        const auto ranked = pick_ranked(req, want, cands, ex);
        if (ranked.empty()) return {};
        return CatalogChoice{static_cast<int>(ranked.front()),
                             static_cast<std::size_t>(cands[ranked.front()].tokens.size())};
    }

private:
    static std::string identity_of(const IdentityT& ex) {
        if constexpr (requires { IdentityT::identity_bytes(ex); })
            return IdentityT::identity_bytes(ex);
        else
            return identity_bytes(ex);
    }
    // Adapters with a custom Annex type may provide annex_start(a) via ADL.
    static std::int64_t annex_start(const AnnexT& a) {
        if constexpr (requires { a.first; }) return static_cast<std::int64_t>(a.first);
        else return 0;
    }
};

// Generic weak-point prune policy: a weak point strictly after a new forward
// start `pos0` is invalidated. Adapters can specialize or supply their own
// predicate; nothing model-specific is assumed about the point type.
template <class Point>
struct WeakPrunePolicy {
    static constexpr bool should_drop(std::int64_t at, std::int64_t pos0) noexcept {
        return at > pos0;
    }
    template <class GetAt>
    static std::size_t prune_inplace(std::vector<Point>& points, std::int64_t pos0,
                                     GetAt&& get_at) {
        const auto old = points.size();
        points.erase(std::remove_if(points.begin(), points.end(),
                                    [&](const Point& p) {
                                        return should_drop(static_cast<std::int64_t>(get_at(p)),
                                                           pos0);
                                    }),
                     points.end());
        return old - points.size();
    }
    static std::size_t prune_inplace(std::vector<Point>& points, std::int64_t pos0) {
        return prune_inplace(points, pos0, [](const Point& p) { return p.at; });
    }
};

}  // namespace kv_prefix_store
