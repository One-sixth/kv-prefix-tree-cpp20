// Content-addressed store: roundtrip, shared-block reuse, bad-shard chain
// expiry, missing index, cap reserve/protect, checkpoint-refs and append.
#include <kv_prefix_store/block_store.hpp>

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace pvs = kv_prefix_store;
namespace fs = std::filesystem;

static constexpr std::size_t kSegTok = 4;

// Adapter-like policy exercising the injection points (payload + parent reuse).
struct LegacyLikePolicy : pvs::DefaultPolicy {
    bool prepare_block(std::span<const std::int32_t> tokens,
                       std::span<const annex_type>, const identity_type& ex,
                       std::uint32_t block, pvs::Blobs& out, std::string& err) const {
        err.clear();
        out.clear();
        if (block == 0 && tokens.size() > kSegTok) {
            // Full-save mode: emit blobs for every aligned block of the prefix.
            const std::size_t nb = tokens.size() / kSegTok;
            for (std::size_t k = 0; k < nb; ++k) {
                pvs::Blobs one;
                assert(prepare_block(tokens.subspan(k * kSegTok, kSegTok), {},
                                     ex, static_cast<std::uint32_t>(k), one, err));
                out.insert(out.end(), one.begin(), one.end());
            }
            return true;
        }
        const std::size_t nt = tokens.size();
        const std::uint8_t seed = tokens.empty() ? 0 : static_cast<std::uint8_t>(tokens[0]);
        auto lat = std::vector<std::uint8_t>(nt * 16);
        for (std::size_t i = 0; i < lat.size(); ++i)
            lat[i] = static_cast<std::uint8_t>(block * 40 + i + seed);
        auto pool = std::vector<std::uint8_t>((nt / 2) * 4 * 2);
        for (std::size_t i = 0; i < pool.size(); ++i)
            pool[i] = static_cast<std::uint8_t>(block * 40 + 0x40 + i + seed);
        auto ivg = std::vector<std::uint8_t>(4 * 2 * 4 * 2);
        for (std::size_t i = 0; i < ivg.size(); ++i)
            ivg[i] = static_cast<std::uint8_t>(block * 40 + 0x80 + i + seed);
        auto hring = std::vector<std::uint8_t>(16);
        for (std::size_t i = 0; i < hring.size(); ++i)
            hring[i] = static_cast<std::uint8_t>(block * 40 + 0xc0 + i + seed);
        out.push_back({0, block, std::move(lat)});
        out.push_back({1, block, std::move(pool)});
        out.push_back({2, block, std::move(ivg)});
        out.push_back({3, block, std::move(hring)});
        if (block == 0) out.push_back({4, 0, {1, 2, 3, 4}});
        return true;
    }
    bool reuse_parent(const pvs::ParsedCheckpoint<std::int32_t, annex_type>& parent,
                      std::uint32_t new_block, std::vector<pvs::SegEntry>& reused,
                      std::string& err) const {
        err.clear();
        reused.clear();
        if (parent.segs.size() != static_cast<std::size_t>(new_block) * 4) {
            err = "parent checkpoint is missing block references";
            return false;
        }
        for (const auto& s : parent.segs)
            if (s.block < new_block && (s.kind == 0 || s.kind == 1)) reused.push_back(s);
        return true;
    }
};

using StoreT = pvs::Store<LegacyLikePolicy>;
using Catalog = pvs::CatalogEntry<std::int32_t, std::pair<std::int64_t, std::uint64_t>>;
using Mat = pvs::Materialized<std::int32_t, std::pair<std::int64_t, std::uint64_t>>;
using Ledger = pvs::Ledger<std::int32_t>;

static pvs::StorePaths paths() { return {}; }

static fs::path temp_dir(const char* name) {
    fs::path p = fs::temp_directory_path() / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    return p;
}
static StoreT make_store(LegacyLikePolicy& policy, std::uint64_t cap = 0,
                         std::size_t ram = 0) {
    StoreT::Options o;
    o.segment_tokens = kSegTok;
    o.cap_bytes = cap;
    o.ram_cache_bytes = ram;
    o.paths = paths();
    return StoreT(policy, o);
}
static std::vector<std::int32_t> range(int a, int b) {
    std::vector<std::int32_t> v;
    for (int i = a; i < b; ++i) v.push_back(i);
    return v;
}
static std::size_t count_files(const fs::path& dir, const std::string& ext) {
    std::size_t n = 0;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;
    for (const auto& de : fs::directory_iterator(dir, ec))
        if (de.is_regular_file(ec) && de.path().extension() == ext) ++n;
    return n;
}
static std::vector<std::string> rids(const fs::path& root) {
    Ledger db;
    std::string err;
    assert(db.open(root, err));
    std::vector<std::string> out;
    assert(db.list_rids(out, err));
    return out;
}
static void corrupt_last_byte(const fs::path& p) {
    std::fstream f(p, std::ios::in | std::ios::out | std::ios::binary);
    assert(f.good());
    f.seekg(-1, std::ios::end);
    char c = 0;
    f.read(&c, 1);
    c ^= 0x5a;
    f.clear();
    f.seekp(-1, std::ios::end);
    f.write(&c, 1);
    f.close();
}
static pvs::Identity make_ex() {
    pvs::Identity ex;
    ex.engine_id = "pvs-store-test";
    ex.format_version = 1;
    return ex;
}
static bool is_meta(std::uint8_t k) { return k == 4; }
static bool blob_eq(const pvs::Blobs& a, const pvs::Blobs& b) {
    std::vector<pvs::Blob> fa, fb;
    for (const auto& x : a) if (!is_meta(x.kind)) fa.push_back(x);
    for (const auto& x : b) if (!is_meta(x.kind)) fb.push_back(x);
    if (fa.size() != fb.size()) return false;
    for (const auto& x : fa) {
        bool found = false;
        for (const auto& y : fb)
            if (x.kind == y.kind && x.block == y.block && x.bytes == y.bytes) { found = true; break; }
        if (!found) return false;
    }
    return true;
}

static void test_roundtrip() {
    const fs::path root = temp_dir("pvs_store_roundtrip");
    LegacyLikePolicy policy;
    auto store = make_store(policy);
    const auto ex = make_ex();
    const auto t1 = range(0, 8);
    const std::pair<std::int64_t, std::uint64_t> pic{2, 0xabc};
    const std::vector<std::pair<std::int64_t, std::uint64_t>> pics{pic};
    Ledger idx;
    std::string err;
    assert(idx.open(root, err));

    pvs::Blobs blobs1;
    assert(policy.prepare_block(t1, pics, ex, 0, blobs1, err));
    std::string rid1;
    assert(store.save_packed(root, ex, t1, pics, blobs1, idx, err, &rid1));
    assert(!rid1.empty() && fs::exists(root / "index.db"));
    assert(count_files(root / "segments", ".seg") == 8);
    assert(count_files(root / "aux", ".pics") == 1);

    std::vector<Catalog> cat;
    std::vector<std::string> logs;
    assert(store.load_catalog(root, cat, &logs) && cat.size() == 1);
    assert(cat[0].rid == rid1 && cat[0].tokens == t1 && cat[0].annex == pics);
    Mat m1;
    assert(store.materialize(root, ex, rid1, idx, m1, err));
    assert(m1.tokens == t1 && m1.annex == pics);
    assert(blob_eq(m1.blobs, blobs1));
    assert(m1.aux.size() == 1 && m1.aux[0].bytes.size() == 4);

    std::map<std::string, fs::file_time_type> before;
    for (const auto& de : fs::directory_iterator(root / "segments"))
        before[de.path().filename().string()] = de.last_write_time();
    auto t2 = range(0, 4);
    t2.insert(t2.end(), {8, 9, 10, 11});
    pvs::Blobs blobs2;
    assert(policy.prepare_block(t2, pics, ex, 0, blobs2, err));
    std::string rid2;
    assert(store.save_packed(root, ex, t2, pics, blobs2, idx, err, &rid2));
    assert(!rid2.empty() && rid2 != rid1);
    assert(count_files(root / "segments", ".seg") == 12);
    for (const auto& kv : before) {
        const auto p = root / "segments" / kv.first;
        assert(fs::exists(p) && fs::last_write_time(p) == kv.second);
    }
    cat.clear();
    assert(store.load_catalog(root, cat, &logs) && cat.size() == 2);
    Mat m2;
    assert(store.materialize(root, ex, rid2, idx, m2, err) && blob_eq(m2.blobs, blobs2));
    const std::vector<std::int32_t> short_tokens{0, 1, 2};
    assert(!store.save_packed(root, ex, short_tokens, pics, blobs1, idx, err));
    assert(err.find("segment boundary") != std::string::npos);
    idx.close();
}

static void test_bad_segment_chain() {
    const fs::path src = temp_dir("pvs_store_chain_src");
    LegacyLikePolicy policy;
    auto store = make_store(policy);
    const auto ex = make_ex();
    const std::vector<std::pair<std::int64_t, std::uint64_t>> pics{{1, 0x11}};
    std::string ra, rb, rc, err;
    {
        Ledger idx;
        assert(idx.open(src, err));
        pvs::Blobs b1, b2, b3;
        assert(policy.prepare_block(range(0, 4), pics, ex, 0, b1, err));
        assert(policy.prepare_block(range(0, 8), pics, ex, 0, b2, err));
        const std::vector<std::int32_t> other{100, 101, 102, 103};
        assert(policy.prepare_block(other, pics, ex, 0, b3, err));
        assert(store.save_packed(src, ex, range(0, 4), pics, b1, idx, err, &ra));
        assert(store.save_packed(src, ex, range(0, 8), pics, b2, idx, err, &rb));
        assert(store.save_packed(src, ex, other, pics, b3, idx, err, &rc));
    }
    Ledger probe;
    assert(probe.open(src, err));
    std::vector<pvs::CkptRow<std::int32_t>> rows;
    assert(probe.load_all(rows, err) && rows.size() == 3);
    std::set<std::string> sa, sb;
    for (const auto& r : rows) {
        if (r.rid == ra) for (const auto& s : r.segs) sa.insert(s.hash);
        if (r.rid == rb) for (const auto& s : r.segs) sb.insert(s.hash);
    }
    std::string shared, unique;
    for (const auto& h : sa) if (sb.count(h)) shared = h;
    for (const auto& h : sb) if (!sa.count(h)) unique = h;
    assert(!shared.empty() && !unique.empty());
    probe.close();

    auto check_corrupt = [&](const char* name, const std::string& hash,
                             const std::set<std::string>& expect_left) {
        const fs::path bad = temp_dir(name);
        std::error_code ec;
        fs::copy(src, bad, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        assert(!ec);
        corrupt_last_byte(bad / "segments" / (hash + ".seg"));
        Ledger idx;
        assert(idx.open(bad, err));
        std::vector<Catalog> cat;
        assert(store.load_catalog(bad, cat, nullptr) && cat.size() == 3);
        Mat mat;
        assert(!store.materialize(bad, ex, rb, idx, mat, err));
        assert(err.find("trailer") != std::string::npos ||
               err.find("content id") != std::string::npos);
        const auto left = rids(bad);
        assert(std::set<std::string>(left.begin(), left.end()) == expect_left);
        idx.close();
    };
    check_corrupt("pvs_store_chain_shared", shared, {rc});
    check_corrupt("pvs_store_chain_unique", unique, {ra, rc});
}

static void test_missing_index() {
    const fs::path src = temp_dir("pvs_store_idx_src");
    LegacyLikePolicy policy;
    auto store = make_store(policy);
    const auto ex = make_ex();
    std::string err;
    {
        Ledger idx;
        assert(idx.open(src, err));
        pvs::Blobs b;
        assert(policy.prepare_block(range(0, 4), {}, ex, 0, b, err));
        assert(store.save_packed(src, ex, range(0, 4), {}, b, idx, err));
    }
    const fs::path dst = temp_dir("pvs_store_idx_gone");
    std::error_code ec;
    fs::copy(src, dst, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    fs::remove(dst / "index.db", ec);
    assert(!ec);
    std::vector<Catalog> cat;
    assert(!store.load_catalog(dst, cat, nullptr) && cat.empty());
    assert(!fs::exists(dst / "index.db"));
}

static void test_reserve_protect_and_cap() {
    LegacyLikePolicy policy;
    const fs::path root = temp_dir("pvs_store_cap");
    auto store = make_store(policy, 1300);
    const auto ex = make_ex();
    Ledger idx;
    std::string err;
    assert(idx.open(root, err));
    pvs::Blobs b1, b2;
    assert(policy.prepare_block(range(0, 4), {}, ex, 0, b1, err));
    assert(policy.prepare_block(range(0, 8), {}, ex, 0, b2, err));
    std::string ra, rb;
    assert(store.save_packed(root, ex, range(0, 4), {}, b1, idx, err, &ra));
    assert(store.save_packed(root, ex, range(0, 8), {}, b2, idx, err, &rb));
    const auto left = rids(root);
    assert(left.size() == 1 && left[0] == rb);
    Mat m;
    assert(store.materialize(root, ex, rb, idx, m, err));
    assert(m.blobs.size() == 8);
    idx.close();

    const fs::path tiny = temp_dir("pvs_store_tiny");
    auto tstore = make_store(policy, 8);
    Ledger tidx;
    assert(tidx.open(tiny, err));
    std::string terr;
    assert(!tstore.save_packed(tiny, ex, range(0, 4), {}, b1, tidx, terr));
    assert(terr.find("reservation") != std::string::npos ||
           terr.find("reserve") != std::string::npos);
    assert(count_files(tiny / "ckpt", ".ckpt") == 0);
    tidx.close();
}

static void test_checkpoint_refs_only() {
    const fs::path root = temp_dir("pvs_store_refs");
    LegacyLikePolicy policy;
    auto store = make_store(policy);
    const auto ex = make_ex();
    const auto tokens = range(0, 4);
    pvs::Blobs blobs;
    std::string err;
    assert(policy.prepare_block(tokens, {}, ex, 0, blobs, err));
    std::vector<pvs::SegEntry> segs;
    for (const auto& b : blobs) {
        if (b.kind == 4) continue;
        const std::string h = pvs::segment_content_id(ex, policy, b.kind, kSegTok, b.bytes);
        assert(pvs::write_shard(store.seg_path(root, h), b.bytes, err));
        segs.push_back({b.kind, b.block, kSegTok, h, 8 + b.bytes.size() + pvs::HashPolicy::trailer_bytes});
    }
    Ledger idx;
    assert(idx.open(root, err));
    std::string rid;
    const std::vector<std::pair<std::int64_t, std::uint64_t>> pics{{2, 0xabc}};
    assert(store.save_checkpoint_refs(root, ex, tokens, pics, segs, {}, idx, err, &rid));
    assert(!rid.empty() && fs::exists(store.ckpt_path(root, rid)));
    std::vector<Catalog> cat;
    assert(store.load_catalog(root, cat, nullptr) && cat.size() == 1);
    Mat mat;
    assert(store.materialize(root, ex, rid, idx, mat, err));
    assert(mat.blobs.size() == segs.size());
    idx.close();
}

static void test_save_append() {
    const fs::path root = temp_dir("pvs_store_append");
    LegacyLikePolicy policy;
    auto store = make_store(policy);
    const auto ex = make_ex();
    const auto t1 = range(0, 8);
    const std::vector<std::pair<std::int64_t, std::uint64_t>> pics{{2, 0xabc}};
    pvs::Blobs b1;
    std::string err;
    assert(policy.prepare_block(t1, pics, ex, 0, b1, err));
    Ledger idx;
    assert(idx.open(root, err));
    std::string rid1;
    assert(store.save_packed(root, ex, t1, pics, b1, idx, err, &rid1));
    const std::size_t segs1 = count_files(root / "segments", ".seg");
    assert(segs1 == 8);

    const auto t2 = range(0, 12);
    pvs::Blobs b2;
    assert(policy.prepare_block(t2, pics, ex, 2, b2, err));
    std::string rid2;
    assert(store.save_append(root, ex, t2, pics, rid1, idx, err, &rid2));
    assert(!rid2.empty() && rid2 != rid1);
    assert(count_files(root / "segments", ".seg") == segs1 + 4);
    std::vector<Catalog> cat;
    assert(store.load_catalog(root, cat, nullptr) && cat.size() == 2);
    Mat mat;
    assert(store.materialize(root, ex, rid2, idx, mat, err));
    pvs::Blobs expected;
    for (const auto& x : b1)
        if (x.kind == 0 || x.kind == 1) expected.push_back(x);
    for (const auto& x : b2) expected.push_back(x);
    assert(blob_eq(mat.blobs, expected));

    std::string bad;
    assert(!store.save_append(root, ex, range(1, 12), pics, rid1, idx, err, &bad));
    assert(bad.empty() && !err.empty());
    err.clear();
    assert(!store.save_append(root, ex, t2, pics, "", idx, err, &bad));
    assert(bad.empty() && !err.empty());
    err.clear();
    auto ex_other = ex;
    ex_other.engine_id = "another-pack";
    assert(!store.save_append(root, ex_other, t2, pics, rid1, idx, err, &bad));
    assert(bad.empty() && !err.empty());
    idx.close();
}

int main() {
    test_roundtrip();
    test_bad_segment_chain();
    test_missing_index();
    test_reserve_protect_and_cap();
    test_checkpoint_refs_only();
    test_save_append();
    std::printf("test_store: PASS\n");
    return 0;
}
