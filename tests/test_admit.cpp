// Prefix arbitration, annex clamp, ranked fallback and weak prune hook.
#include <kv_prefix_store/admit.hpp>

#include <cassert>
#include <cstdio>
#include <vector>

namespace pvs = kv_prefix_store;
using Annex = std::pair<std::int64_t, std::uint64_t>;
using Arb = pvs::AdmitArbiter<std::int32_t, Annex>;
using Cat = pvs::CatalogEntry<std::int32_t, Annex>;

static std::vector<std::int32_t> seq(std::initializer_list<std::int32_t> x) {
    return std::vector<std::int32_t>(x);
}
static Cat make(const char* rid, std::vector<std::int32_t> t, std::vector<Annex> a = {}) {
    Cat c;
    c.rid = rid;
    c.tokens = std::move(t);
    c.annex = std::move(a);
    c.format_version = 1;
    c.identity = "pvs-admit-test";
    return c;
}

int main() {
    const pvs::Identity ex{"pvs-admit-test", 1, ""};
    {
        const auto ids = seq({1, 2, 3, 4, 5});
        const auto cand = seq({1, 2, 3, 4});
        assert(Arb::prefix_with_annex(ids, cand, {}, {}) == 4);
        assert(Arb::prefix_with_annex(cand, cand, {}, {}) == 3);
        assert(Arb::prefix_with_annex(cand, ids, {}, {}) == 3);
        assert(Arb::prefix_with_annex(ids, seq({1, 2, 9, 4}), {}, {}) == 2);
    }
    {
        const auto ids = seq({1, 2, 3, 4, 5});
        const auto cand = seq({1, 2, 3, 4});
        const std::vector<Annex> both{{2, 0xAA}};
        const std::vector<Annex> want_only{{2, 0xAA}, {3, 0xBB}};
        const std::vector<Annex> have_only{{3, 0xCC}};
        assert(Arb::prefix_with_annex(ids, cand, want_only, {}) == 2);
        assert(Arb::prefix_with_annex(ids, cand, {}, have_only) == 3);
        assert(Arb::prefix_with_annex(ids, cand, both, both) == 4);
        const std::vector<Annex> diff_hash{{2, 0xDD}};
        assert(Arb::prefix_with_annex(ids, cand, both, diff_hash) == 2);
    }
    {
        const auto ids = seq({1, 2, 3, 4, 5, 6, 7, 8});
        const std::vector<Annex> want{{2, 0xAA}};
        std::vector<Cat> c;
        c.push_back(make("short", seq({1, 2, 3})));
        c.push_back(make("long", seq({1, 2, 3, 4, 5}), {{2, 0xAA}}));
        c.push_back(make("equal", ids));
        c.push_back(make("diverged", seq({1, 2, 3, 9, 5})));
        c.push_back(make("pic-mismatch", seq({1, 2, 3, 4, 5}), {{2, 0xFF}}));
        const auto pick = Arb::pick(ids, want, c, ex);
        assert(pick.index == 1 && pick.len == 5);
        // Identity / format filter.
        auto wrong = c;
        wrong[1].format_version = 2;
        assert(Arb::pick(ids, want, wrong, ex).index == -1);
        wrong[1] = c[1];
        wrong[1].identity = "other";
        assert(Arb::pick(ids, want, wrong, ex).index == -1);
        const std::vector<Annex> no_annex;
        assert(Arb::pick(ids, no_annex, wrong, ex).index == 0);
    }
    {
        const auto ids = seq({1, 2, 3, 4});
        std::vector<Cat> c;
        c.push_back(make("first", seq({1, 2, 3})));
        c.push_back(make("second", seq({1, 2, 3})));
        const auto pick = Arb::pick(ids, {}, c, ex);
        assert(pick.index == 0 && pick.len == 3);
        assert(Arb::pick(ids, {}, {}, ex).index == -1);
        assert(Arb::pick(seq({1}), {}, c, ex).index == -1);
    }
    {
        const auto ids = seq({1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
        std::vector<Cat> c;
        c.push_back(make("short", seq({1, 2, 3})));
        c.push_back(make("mid", seq({1, 2, 3, 4, 5})));
        c.push_back(make("bad", seq({1, 2, 3, 4, 5, 6, 7}), {{6, 0xFF}}));
        c.push_back(make("long", seq({1, 2, 3, 4, 5, 6, 7, 8})));
        const std::vector<Annex> want{{9, 0xAA}};
        const auto ranked = Arb::pick_ranked(ids, want, c, ex);
        assert(ranked.size() == 3);
        assert(c[ranked[0]].rid == "long" && c[ranked[1]].rid == "mid" &&
               c[ranked[2]].rid == "short");
    }
    // Weak prune hook: points strictly after pos0 are invalidated.
    {
        struct Point { std::int64_t at; };
        std::vector<Point> pts{{1}, {5}, {9}, {12}};
        const std::size_t dropped = pvs::WeakPrunePolicy<Point>::prune_inplace(pts, 9);
        assert(dropped == 1 && pts.size() == 3 && pts[0].at == 1 && pts[2].at == 9);
        assert(pvs::WeakPrunePolicy<Point>::should_drop(10, 9));
        assert(!pvs::WeakPrunePolicy<Point>::should_drop(9, 9));
    }
    std::printf("test_admit: PASS\n");
    return 0;
}
