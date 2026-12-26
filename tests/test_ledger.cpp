// Prefix-tree ledger: strict parents, upward touch, leaf-first LRU evict,
// bad-block descendant expiry, GC with RAM holders, cap fast path.
#include <kv_prefix_store/ledger.hpp>
#include <kv_prefix_store/platform.hpp>

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace pvs = kv_prefix_store;
namespace fs = std::filesystem;

using Row = pvs::CkptRow<std::int32_t>;
using Ledger = pvs::Ledger<std::int32_t>;

static fs::path temp_dir(const char* name) {
    fs::path p = fs::temp_directory_path() / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p / "segments", ec);
    fs::create_directories(p / "ckpt", ec);
    fs::create_directories(p / "aux", ec);
    return p;
}
static std::vector<std::int32_t> range(int a, int b) {
    std::vector<std::int32_t> v;
    for (int i = a; i < b; ++i) v.push_back(i);
    return v;
}
static void touch_file(const fs::path& p) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f << "x";
}
static Row get(const Ledger& db, const std::string& rid, std::string& err) {
    std::vector<Row> rows;
    assert(db.load_all(rows, err));
    for (const auto& r : rows) if (r.rid == rid) return r;
    std::abort();
}

static void test_tree_touch_evict() {
    const fs::path dir = temp_dir("pvs_ledger_tree");
    std::string err;
    Ledger db;
    assert(db.open(dir, err));

    Row A; A.rid = "A"; A.n_tokens = 8;  A.last_used_ms = 100; A.ckpt_bytes = 10; A.tokens = range(0, 8);
    A.segs = {{"s1", 100}};
    Row B; B.rid = "B"; B.n_tokens = 16; B.last_used_ms = 200; B.ckpt_bytes = 10; B.tokens = range(0, 16);
    B.segs = {{"s1", 100}};
    Row C; C.rid = "C"; C.n_tokens = 10; C.last_used_ms = 150; C.ckpt_bytes = 10;
    C.tokens = range(0, 8); C.tokens.push_back(99); C.tokens.push_back(100); C.segs = {{"s2", 200}};
    Row D; D.rid = "D"; D.n_tokens = 17; D.last_used_ms = 300; D.ckpt_bytes = 10;
    D.tokens = range(0, 16); D.tokens.push_back(77); D.segs = {{"s1", 100}, {"s3", 300}};
    Row E; E.rid = "E"; E.n_tokens = 16; E.last_used_ms = 250; E.ckpt_bytes = 10;
    E.tokens = range(0, 16); E.segs = {{"s1", 100}};

    assert(db.upsert_ckpt(A, err));
    assert(db.upsert_ckpt(B, err));
    assert(db.upsert_ckpt(C, err));
    assert(db.upsert_ckpt(D, err));
    assert(db.upsert_ckpt(E, err));
    assert(get(db, "A", err).parent.empty());
    assert(get(db, "B", err).parent == "A");
    assert(get(db, "C", err).parent == "A");
    assert(get(db, "D", err).parent == "B");
    assert(get(db, "E", err).parent == "A");

    auto req = range(0, 8);
    for (int i = 50; i < 60; ++i) req.push_back(i);
    std::size_t touched = 0;
    assert(db.touch(req, 999, &touched, err) && touched == 1);
    assert(get(db, "A", err).last_used_ms == 999);
    assert(get(db, "B", err).last_used_ms == 200);
    assert(db.touch(range(0, 16), 1000, &touched, err) && touched == 3);
    assert(get(db, "A", err).last_used_ms == 1000);
    assert(get(db, "B", err).last_used_ms == 1000);
    assert(get(db, "E", err).last_used_ms == 1000);
    assert(get(db, "C", err).last_used_ms == 150);

    std::size_t evicted = 0;
    assert(db.evict(460, 0, "", &evicted, err) && evicted == 1);
    std::vector<Row> rows;
    assert(db.load_all(rows, err));
    std::set<std::string> rids;
    for (const auto& r : rows) rids.insert(r.rid);
    assert(rids == std::set<std::string>({"A", "B", "D", "E"}));
    assert(!db.seg_exists("s2", err) && db.seg_exists("s1", err));
    assert(db.evict(1, 0, "", &evicted, err));
    assert(db.load_all(rows, err) && rows.empty());
    assert(!db.seg_exists("s1", err) && !db.seg_exists("s3", err));
}

static bool bad_seg(const fs::path&, const std::string& hash, std::string& err) {
    if (hash == "s1") { err = "mock bad segment"; return false; }
    return true;
}

static void test_expire_and_gc() {
    const fs::path dir = temp_dir("pvs_ledger_gc");
    std::string err;
    Ledger db;
    assert(db.open(dir, err));

    Row A; A.rid = "A"; A.n_tokens = 8;  A.last_used_ms = 100; A.ckpt_bytes = 10; A.tokens = range(0, 8);
    A.segs = {{"s1", 100}};
    Row B; B.rid = "B"; B.n_tokens = 16; B.last_used_ms = 200; B.ckpt_bytes = 10; B.tokens = range(0, 16);
    B.segs = {{"s1", 100}}; B.blobs = {{"lat", "b1", 64}};
    Row D; D.rid = "D"; D.n_tokens = 19; D.last_used_ms = 300; D.ckpt_bytes = 10; D.tokens = range(0, 19);
    D.segs = {{"s1", 100}, {"s3", 300}}; D.blobs = {{"lat", "b1", 64}, {"pool", "b2", 32}};
    Row C; C.rid = "C"; C.n_tokens = 10; C.last_used_ms = 150; C.ckpt_bytes = 10; C.tokens = range(200, 210);
    C.segs = {{"s2", 200}}; C.blobs = {{"lat", "b2", 32}};
    assert(db.upsert_ckpt(A, err) && db.upsert_ckpt(B, err) &&
           db.upsert_ckpt(D, err) && db.upsert_ckpt(C, err));

    for (const char* h : {"s1", "s2", "s3"}) touch_file(dir / "segments" / (std::string(h) + ".seg"));
    for (const char* r : {"A", "B", "C", "D"}) touch_file(dir / "ckpt" / (std::string(r) + ".ckpt"));
    touch_file(dir / "aux" / "b1.lat");
    touch_file(dir / "aux" / "b2.pool");
    touch_file(dir / "segments" / "zzz.seg");
    touch_file(dir / "ckpt" / "zzz.ckpt");
    touch_file(dir / "aux" / "zzz.lat");

    pvs::RamHolderLedger holders;
    holders.add_seg("s1");
    holders.add_blob("lat", "b1");
    std::size_t expired = 0, files = 0, rows = 0;
    assert(db.gc(dir, bad_seg, &expired, &files, err, &holders, &rows));
    assert(expired == 3);
    std::vector<Row> left;
    assert(db.load_all(left, err) && left.size() == 1 && left[0].rid == "C");
    assert(!fs::exists(dir / "ckpt" / "A.ckpt"));
    assert(!fs::exists(dir / "ckpt" / "B.ckpt"));
    assert(!fs::exists(dir / "ckpt" / "D.ckpt"));
    assert(fs::exists(dir / "segments" / "s1.seg") && db.seg_exists("s1", err));
    assert(!fs::exists(dir / "segments" / "s3.seg"));
    assert(fs::exists(dir / "aux" / "b1.lat") && db.blob_exists("lat", "b1", err));
    assert(!fs::exists(dir / "aux" / "b2.pool") && !db.blob_exists("pool", "b2", err));
    assert(!fs::exists(dir / "segments" / "zzz.seg"));
    assert(!fs::exists(dir / "ckpt" / "zzz.ckpt"));
    assert(!fs::exists(dir / "aux" / "zzz.lat"));
    assert(fs::exists(dir / "ckpt" / "C.ckpt") && fs::exists(dir / "segments" / "s2.seg"));

    holders.clear();
    assert(db.gc(dir, bad_seg, &expired, &files, err, &holders, &rows));
    assert(!db.seg_exists("s1", err) && !db.blob_exists("lat", "b1", err));
    assert(!fs::exists(dir / "segments" / "s1.seg") && !fs::exists(dir / "aux" / "b1.lat"));

    const fs::path dir2 = temp_dir("pvs_ledger_expire");
    Ledger db2;
    assert(db2.open(dir2, err));
    Row X; X.rid = "X"; X.n_tokens = 8;  X.ckpt_bytes = 1; X.tokens = range(0, 8);  X.segs = {{"s1", 10}};
    Row Y; Y.rid = "Y"; Y.n_tokens = 16; Y.ckpt_bytes = 1; Y.tokens = range(0, 16); Y.segs = {{"s1", 10}};
    Row Z; Z.rid = "Z"; Z.n_tokens = 19; Z.ckpt_bytes = 1; Z.tokens = range(0, 19); Z.segs = {{"s1", 10}};
    Row W; W.rid = "W"; W.n_tokens = 8;  W.ckpt_bytes = 1; W.tokens = range(500, 508); W.segs = {{"s9", 10}};
    assert(db2.upsert_ckpt(X, err) && db2.upsert_ckpt(Y, err) &&
           db2.upsert_ckpt(Z, err) && db2.upsert_ckpt(W, err));
    assert(db2.expire_block("s1", err));
    assert(db2.load_all(left, err) && left.size() == 1 && left[0].rid == "W");
    assert(!db2.seg_exists("s1", err));

    const fs::path dir3 = temp_dir("pvs_ledger_expire_blob");
    Ledger db3;
    assert(db3.open(dir3, err));
    Row P; P.rid = "P"; P.n_tokens = 8;  P.ckpt_bytes = 1; P.tokens = range(0, 8); P.blobs = {{"lat", "b1", 64}};
    Row Q; Q.rid = "Q"; Q.n_tokens = 16; Q.ckpt_bytes = 1; Q.tokens = range(0, 16); Q.blobs = {{"lat", "b1", 64}};
    Row R; R.rid = "R"; R.n_tokens = 8;  R.ckpt_bytes = 1; R.tokens = range(900, 908); R.blobs = {{"pool", "b2", 32}};
    assert(db3.upsert_ckpt(P, err) && db3.upsert_ckpt(Q, err) && db3.upsert_ckpt(R, err));
    touch_file(dir3 / "aux" / "b1.lat");
    assert(db3.expire_blob("lat", "b1", err));
    assert(db3.load_all(left, err) && left.size() == 1 && left[0].rid == "R");
    assert(!db3.blob_exists("lat", "b1", err) && db3.blob_exists("pool", "b2", err));
    assert(!fs::exists(dir3 / "aux" / "b1.lat"));
}

static void test_missing_index() {
    const fs::path dir = temp_dir("pvs_ledger_missing");
    std::string err;
    {
        Ledger db;
        assert(db.open(dir, err));
        Row A; A.rid = "A"; A.n_tokens = 8; A.ckpt_bytes = 10; A.tokens = range(0, 8); A.segs = {{"s1", 100}};
        assert(db.upsert_ckpt(A, err));
        touch_file(dir / "ckpt" / "A.ckpt");
        touch_file(dir / "segments" / "s1.seg");
    }
    for (const char* f : {"index.db", "index.db-wal", "index.db-shm"})
        fs::remove(dir / f);
    Ledger db;
    assert(db.open(dir, err));
    std::vector<Row> rows;
    assert(db.load_all(rows, err) && rows.empty());
    assert(fs::exists(dir / "ckpt" / "A.ckpt"));
}

static void test_load_meta_and_fastpath() {
    const fs::path dir = temp_dir("pvs_ledger_fastpath");
    std::string err;
    Ledger db;
    assert(db.open(dir, err));
    Row A; A.rid = "A"; A.n_tokens = 8; A.ckpt_bytes = 10; A.tokens = range(0, 8); A.segs = {{"s1", 100}};
    assert(db.upsert_ckpt(A, err));
    assert(db.upsert_seg("s1", 100, err) && db.upsert_seg("orphan", 100, err));

    std::vector<Row> meta;
    assert(db.load_meta(meta, err));
    assert(meta.size() == 1 && meta[0].rid == "A" && meta[0].tokens.empty());
    assert(meta[0].segs.size() == 1 && meta[0].segs[0].hash == "s1");

    std::unordered_set<std::string> protect{"orphan"};
    std::size_t evicted = 99;
    assert(db.evict(1 << 30, 0, "", &evicted, err, &protect));
    assert(evicted == 0 && db.seg_exists("orphan", err) && db.seg_exists("s1", err));
    assert(db.evict(1 << 30, 0, "", &evicted, err));
    assert(evicted == 0 && !db.seg_exists("orphan", err) && db.seg_exists("s1", err));
    assert(db.delete_seg("s1", err) && !db.seg_exists("s1", err));
}

int main() {
    test_tree_touch_evict();
    test_expire_and_gc();
    test_missing_index();
    test_load_meta_and_fastpath();
    std::printf("test_ledger: PASS\n");
    return 0;
}
