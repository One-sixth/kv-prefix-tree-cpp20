// SQLite ledger implementation (port of the legacy index algorithms).
#include <kv_prefix_store/detail/ledger_impl.hpp>
#include <kv_prefix_store/platform.hpp>

#include <sqlite3.h>

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace kv_prefix_store::detail {

namespace {

inline constexpr char kSchema[] = R"sql(
CREATE TABLE IF NOT EXISTS kv_ckpt (
  rid        TEXT PRIMARY KEY,
  n_tokens   INTEGER NOT NULL,
  parent     TEXT,
  last_used  INTEGER NOT NULL,
  ckpt_bytes INTEGER NOT NULL,
  created_ms INTEGER NOT NULL,
  tokens     BLOB NOT NULL
);
CREATE INDEX IF NOT EXISTS kv_ckpt_last_used ON kv_ckpt(last_used);
CREATE INDEX IF NOT EXISTS kv_ckpt_parent   ON kv_ckpt(parent);
CREATE INDEX IF NOT EXISTS kv_ckpt_n_tokens ON kv_ckpt(n_tokens);
CREATE TABLE IF NOT EXISTS kv_seg (
  hash  TEXT PRIMARY KEY,
  bytes INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS kv_blob (
  kind  TEXT NOT NULL,
  hash  TEXT NOT NULL,
  bytes INTEGER NOT NULL,
  PRIMARY KEY (kind, hash)
);
CREATE TABLE IF NOT EXISTS kv_ckpt_seg (
  rid      TEXT NOT NULL,
  seg_hash TEXT NOT NULL,
  PRIMARY KEY (rid, seg_hash)
);
CREATE INDEX IF NOT EXISTS kv_ckpt_seg_hash ON kv_ckpt_seg(seg_hash);
CREATE TABLE IF NOT EXISTS kv_ckpt_blob (
  rid      TEXT NOT NULL,
  kind     TEXT NOT NULL,
  hash     TEXT NOT NULL,
  PRIMARY KEY (rid, kind, hash)
);
CREATE INDEX IF NOT EXISTS kv_ckpt_blob_hash ON kv_ckpt_blob(kind, hash);
)sql";

std::string text_col(sqlite3_stmt* st, int i) {
    const auto* t = sqlite3_column_text(st, i);
    const int n = sqlite3_column_bytes(st, i);
    return t ? std::string(reinterpret_cast<const char*>(t), static_cast<std::size_t>(n))
             : std::string();
}

class Stmt {
public:
    Stmt() = default;
    ~Stmt() { if (st_) sqlite3_finalize(st_); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
    sqlite3_stmt* get() const { return st_; }
    sqlite3_stmt** out() { return &st_; }
private:
    sqlite3_stmt* st_ = nullptr;
};

}  // namespace

struct LedgerImpl::State {
    sqlite3* db = nullptr;
    std::filesystem::path root;
    StorePaths paths;
    std::size_t token_width = sizeof(std::int32_t);

    bool exec(const char* sql, std::string& err) {
        char* e = nullptr;
        if (sqlite3_exec(db, sql, nullptr, nullptr, &e) != SQLITE_OK) {
            err = e ? e : sqlite3_errmsg(db);
            if (e) sqlite3_free(e);
            return false;
        }
        return true;
    }
    bool prepare(const char* sql, sqlite3_stmt** st, std::string& err) {
        if (sqlite3_prepare_v2(db, sql, -1, st, nullptr) != SQLITE_OK) {
            err = sqlite3_errmsg(db);
            return false;
        }
        return true;
    }
    bool commit(std::string& err) { return exec("COMMIT", err); }
    void rollback() { (void) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr); }
    bool has_column(const char* table, const char* col) {
        Stmt st;
        std::string err;
        bool found = false;
        if (prepare((std::string("PRAGMA table_info(") + table + ")").c_str(), st.out(), err)) {
            while (sqlite3_step(st.get()) == SQLITE_ROW) {
                const unsigned char* name = sqlite3_column_text(st.get(), 1);
                if (name && std::string(reinterpret_cast<const char*>(name)) == col) {
                    found = true;
                    break;
                }
            }
        }
        return found;
    }
    bool load_refs(RawCkptRow& r, std::string& err) {
        Stmt ss;
        if (!prepare("SELECT ks.seg_hash, sg.bytes FROM kv_ckpt_seg ks "
                     "JOIN kv_seg sg ON sg.hash = ks.seg_hash WHERE ks.rid = ?",
                     ss.out(), err)) return false;
        sqlite3_bind_text(ss.get(), 1, r.rid.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(ss.get()) == SQLITE_ROW)
            r.segs.push_back({text_col(ss.get(), 0),
                              static_cast<std::uint64_t>(sqlite3_column_int64(ss.get(), 1))});
        Stmt bs;
        if (!prepare("SELECT cb.kind, cb.hash, bl.bytes FROM kv_ckpt_blob cb "
                     "JOIN kv_blob bl ON bl.kind = cb.kind AND bl.hash = cb.hash "
                     "WHERE cb.rid = ?", bs.out(), err)) return false;
        sqlite3_bind_text(bs.get(), 1, r.rid.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(bs.get()) == SQLITE_ROW) {
            r.blobs.push_back({text_col(bs.get(), 0), text_col(bs.get(), 1),
                               static_cast<std::uint64_t>(sqlite3_column_int64(bs.get(), 2))});
        }
        return true;
    }
    bool find_parent(RawCkptRow& row, std::string& err) {
        Stmt st;
        // Strict prefix, damaged-BLOB guard, SQLite-side substr comparison.
        if (!prepare("SELECT rid FROM kv_ckpt WHERE n_tokens < ? "
                     "AND length(tokens)=n_tokens*? "
                     "AND substr(tokens,1,n_tokens*?) = substr(?,1,n_tokens*?) "
                     "ORDER BY n_tokens DESC LIMIT 1", st.out(), err)) return false;
        sqlite3_bind_int(st.get(), 1, static_cast<int>(row.n_tokens));
        const int tw = static_cast<int>(token_width);
        sqlite3_bind_int(st.get(), 2, tw);
        sqlite3_bind_int(st.get(), 3, tw);
        sqlite3_bind_blob(st.get(), 4, row.tokens.data(),
                          static_cast<int>(row.tokens.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int(st.get(), 5, tw);
        if (sqlite3_step(st.get()) == SQLITE_ROW) row.parent = text_col(st.get(), 0);
        else row.parent.clear();
        return true;
    }
    std::filesystem::path seg_file(const std::string& hash) const {
        return root / paths.seg_dir / (hash + ".seg");
    }
    std::filesystem::path ckpt_file(const std::string& rid) const {
        return root / paths.ckpt_dir / (rid + ".ckpt");
    }
    std::filesystem::path blob_file(const std::string& kind, const std::string& hash) const {
        return aux_path(root, paths, kind, hash);
    }
};

LedgerImpl::LedgerImpl() : state_(std::make_unique<State>()) {}
LedgerImpl::~LedgerImpl() { close(); }

bool LedgerImpl::open(const std::filesystem::path& root, std::size_t token_width,
                      const StorePaths& paths, std::string& err) {
    close();
    if (root.empty()) { err = "index dir is empty"; return false; }
    if (!valid_store_paths(paths)) { err = "invalid store paths"; return false; }
    if (token_width == 0 || token_width > 8) { err = "invalid token width"; return false; }
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    if (ec) { err = "cannot create index dir: " + ec.message(); return false; }
    auto& s = *state_;
    const std::string path = u8_path(root / paths.db_name);
    if (sqlite3_open_v2(path.c_str(), &s.db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        err = s.db ? sqlite3_errmsg(s.db) : "sqlite3_open_v2 failed";
        close();
        return false;
    }
    sqlite3_busy_timeout(s.db, 5000);
    if (!s.exec("PRAGMA journal_mode=WAL;", err) ||
        !s.exec("PRAGMA synchronous=FULL;", err) ||
        !s.exec("PRAGMA foreign_keys=ON;", err) ||
        !s.exec(kSchema, err)) {
        close();
        return false;
    }
    if (!s.has_column("kv_blob", "kind") || s.has_column("kv_ckpt", "kda_hash")) {
        if (!s.exec("DELETE FROM kv_ckpt; DELETE FROM kv_seg; DELETE FROM kv_blob; "
                    "DELETE FROM kv_ckpt_seg; DELETE FROM kv_ckpt_blob;", err)) {
            close();
            return false;
        }
    }
    s.root = root;
    s.paths = paths;
    s.token_width = token_width;
    return true;
}

void LedgerImpl::close() noexcept {
    if (state_->db) { sqlite3_close(state_->db); state_->db = nullptr; }
    state_->root.clear();
}
bool LedgerImpl::is_open() const noexcept { return state_->db != nullptr; }
const std::filesystem::path& LedgerImpl::root() const noexcept { return state_->root; }
const StorePaths& LedgerImpl::paths() const noexcept { return state_->paths; }
std::size_t LedgerImpl::token_width() const noexcept { return state_->token_width; }

bool LedgerImpl::load_all(std::vector<RawCkptRow>& out, std::string& err) const {
    out.clear();
    auto& s = *state_;
    Stmt st;
    if (!s.prepare("SELECT rid,n_tokens,parent,last_used,ckpt_bytes,created_ms,tokens "
                   "FROM kv_ckpt", st.out(), err)) return false;
    while (sqlite3_step(st.get()) == SQLITE_ROW) {
        RawCkptRow r;
        r.rid = text_col(st.get(), 0);
        r.n_tokens = static_cast<std::uint32_t>(sqlite3_column_int(st.get(), 1));
        r.parent = sqlite3_column_type(st.get(), 2) == SQLITE_NULL ? std::string()
                                                                  : text_col(st.get(), 2);
        r.last_used_ms = static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 3));
        r.ckpt_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 4));
        r.created_ms = static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 5));
        const void* blob = sqlite3_column_blob(st.get(), 6);
        const int nb = sqlite3_column_bytes(st.get(), 6);
        if (blob && nb > 0)
            r.tokens.assign(static_cast<const std::uint8_t*>(blob),
                            static_cast<const std::uint8_t*>(blob) + nb);
        std::string rerr;
        if (!s.load_refs(r, rerr)) { err = rerr; return false; }
        out.push_back(std::move(r));
    }
    return true;
}

bool LedgerImpl::load_meta(std::vector<RawCkptRow>& out, std::string& err) const {
    out.clear();
    auto& s = *state_;
    Stmt st;
    if (!s.prepare("SELECT rid,n_tokens,parent,last_used,ckpt_bytes,created_ms "
                   "FROM kv_ckpt", st.out(), err)) return false;
    while (sqlite3_step(st.get()) == SQLITE_ROW) {
        RawCkptRow r;
        r.rid = text_col(st.get(), 0);
        r.n_tokens = static_cast<std::uint32_t>(sqlite3_column_int(st.get(), 1));
        r.parent = sqlite3_column_type(st.get(), 2) == SQLITE_NULL ? std::string()
                                                                  : text_col(st.get(), 2);
        r.last_used_ms = static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 3));
        r.ckpt_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 4));
        r.created_ms = static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 5));
        std::string rerr;
        if (!s.load_refs(r, rerr)) { err = rerr; return false; }
        out.push_back(std::move(r));
    }
    return true;
}

bool LedgerImpl::list_rids(std::vector<std::string>& out, std::string& err) const {
    out.clear();
    Stmt st;
    if (!state_->prepare("SELECT rid FROM kv_ckpt", st.out(), err)) return false;
    while (sqlite3_step(st.get()) == SQLITE_ROW) out.push_back(text_col(st.get(), 0));
    return true;
}

bool LedgerImpl::total_bytes(std::uint64_t& out, std::string& err) const {
    out = 0;
    auto& s = *state_;
    for (const char* table : {"kv_ckpt", "kv_seg", "kv_blob"}) {
        const char* col = std::strcmp(table, "kv_ckpt") == 0 ? "ckpt_bytes" : "bytes";
        Stmt st;
        if (!s.prepare((std::string("SELECT COALESCE(SUM(") + col + "),0) FROM " + table).c_str(),
                       st.out(), err)) return false;
        if (sqlite3_step(st.get()) == SQLITE_ROW)
            out += static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 0));
    }
    return true;
}

bool LedgerImpl::upsert_seg(const std::string& hash, std::uint64_t bytes, std::string& err) {
    auto& s = *state_;
    if (!s.db) { err = "index not open"; return false; }
    if (!s.exec("BEGIN IMMEDIATE", err)) return false;
    Stmt st;
    bool ok = s.prepare("INSERT INTO kv_seg(hash,bytes) VALUES(?,?) "
                        "ON CONFLICT(hash) DO UPDATE SET bytes=excluded.bytes", st.out(), err);
    if (ok) {
        sqlite3_bind_text(st.get(), 1, hash.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.get(), 2, static_cast<sqlite3_int64>(bytes));
        ok = sqlite3_step(st.get()) == SQLITE_DONE;
        if (!ok) err = sqlite3_errmsg(s.db);
    }
    if (!ok) { s.rollback(); return false; }
    return s.commit(err);
}
bool LedgerImpl::delete_seg(const std::string& hash, std::string& err) {
    auto& s = *state_;
    if (!s.db) { err = "index not open"; return false; }
    if (!s.exec("BEGIN IMMEDIATE", err)) return false;
    Stmt st;
    bool ok = s.prepare("DELETE FROM kv_seg WHERE hash=?", st.out(), err);
    if (ok) {
        sqlite3_bind_text(st.get(), 1, hash.c_str(), -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st.get()) == SQLITE_DONE;
        if (!ok) err = sqlite3_errmsg(s.db);
    }
    if (!ok) { s.rollback(); return false; }
    return s.commit(err);
}
bool LedgerImpl::seg_exists(const std::string& hash, std::string& err) const {
    Stmt st;
    if (!state_->prepare("SELECT 1 FROM kv_seg WHERE hash=?", st.out(), err)) return false;
    sqlite3_bind_text(st.get(), 1, hash.c_str(), -1, SQLITE_TRANSIENT);
    return sqlite3_step(st.get()) == SQLITE_ROW;
}
bool LedgerImpl::upsert_blob(const std::string& kind, const std::string& hash,
                             std::uint64_t bytes, std::string& err) {
    auto& s = *state_;
    if (!s.db) { err = "index not open"; return false; }
    if (!s.exec("BEGIN IMMEDIATE", err)) return false;
    Stmt st;
    bool ok = s.prepare("INSERT INTO kv_blob(kind,hash,bytes) VALUES(?,?,?) "
                        "ON CONFLICT(kind,hash) DO UPDATE SET bytes=excluded.bytes", st.out(), err);
    if (ok) {
        sqlite3_bind_text(st.get(), 1, kind.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.get(), 2, hash.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.get(), 3, static_cast<sqlite3_int64>(bytes));
        ok = sqlite3_step(st.get()) == SQLITE_DONE;
        if (!ok) err = sqlite3_errmsg(s.db);
    }
    if (!ok) { s.rollback(); return false; }
    return s.commit(err);
}
bool LedgerImpl::delete_blob(const std::string& kind, const std::string& hash,
                             std::string& err) {
    auto& s = *state_;
    if (!s.db) { err = "index not open"; return false; }
    if (!s.exec("BEGIN IMMEDIATE", err)) return false;
    Stmt st;
    bool ok = s.prepare("DELETE FROM kv_blob WHERE kind=? AND hash=?", st.out(), err);
    if (ok) {
        sqlite3_bind_text(st.get(), 1, kind.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st.get(), 2, hash.c_str(), -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st.get()) == SQLITE_DONE;
        if (!ok) err = sqlite3_errmsg(s.db);
    }
    if (!ok) { s.rollback(); return false; }
    return s.commit(err);
}
bool LedgerImpl::blob_exists(const std::string& kind, const std::string& hash,
                             std::string& err) const {
    Stmt st;
    if (!state_->prepare("SELECT 1 FROM kv_blob WHERE kind=? AND hash=?", st.out(), err))
        return false;
    sqlite3_bind_text(st.get(), 1, kind.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st.get(), 2, hash.c_str(), -1, SQLITE_TRANSIENT);
    return sqlite3_step(st.get()) == SQLITE_ROW;
}

bool LedgerImpl::upsert_ckpt(RawCkptRow row, std::string& err) {
    auto& s = *state_;
    if (!s.db) { err = "index not open"; return false; }
    if (!s.exec("BEGIN IMMEDIATE", err)) return false;
    bool ok = true;
    if (!s.find_parent(row, err)) ok = false;
    if (ok) {
        Stmt st;
        if (!s.prepare("INSERT INTO kv_ckpt(rid,n_tokens,parent,last_used,ckpt_bytes,created_ms,tokens) "
                       "VALUES(?,?,?,?,?,?,?) "
                       "ON CONFLICT(rid) DO UPDATE SET "
                       " n_tokens=excluded.n_tokens, parent=excluded.parent, last_used=excluded.last_used,"
                       " ckpt_bytes=excluded.ckpt_bytes, created_ms=excluded.created_ms,"
                       " tokens=excluded.tokens", st.out(), err)) ok = false;
        else {
            sqlite3_bind_text(st.get(), 1, row.rid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st.get(), 2, static_cast<int>(row.n_tokens));
            if (row.parent.empty()) sqlite3_bind_null(st.get(), 3);
            else sqlite3_bind_text(st.get(), 3, row.parent.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st.get(), 4, static_cast<sqlite3_int64>(row.last_used_ms));
            sqlite3_bind_int64(st.get(), 5, static_cast<sqlite3_int64>(row.ckpt_bytes));
            sqlite3_bind_int64(st.get(), 6, static_cast<sqlite3_int64>(row.created_ms));
            sqlite3_bind_blob(st.get(), 7, row.tokens.data(),
                              static_cast<int>(row.tokens.size()), SQLITE_TRANSIENT);
            ok = sqlite3_step(st.get()) == SQLITE_DONE;
            if (!ok) err = sqlite3_errmsg(s.db);
        }
    }
    if (ok) {
        Stmt del;
        if (!s.prepare("DELETE FROM kv_ckpt_seg WHERE rid=?", del.out(), err)) ok = false;
        else {
            sqlite3_bind_text(del.get(), 1, row.rid.c_str(), -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(del.get()) == SQLITE_DONE;
            if (!ok) err = sqlite3_errmsg(s.db);
        }
    }
    if (ok) {
        Stmt useg, uref;
        if (!s.prepare("INSERT INTO kv_seg(hash,bytes) VALUES(?,?) ON CONFLICT(hash) DO NOTHING",
                       useg.out(), err) ||
            !s.prepare("INSERT OR IGNORE INTO kv_ckpt_seg(rid,seg_hash) VALUES(?,?)",
                       uref.out(), err)) ok = false;
        for (const auto& sg : row.segs) {
            if (!ok) break;
            sqlite3_reset(useg.get()); sqlite3_clear_bindings(useg.get());
            sqlite3_bind_text(useg.get(), 1, sg.hash.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(useg.get(), 2, static_cast<sqlite3_int64>(sg.bytes));
            if (sqlite3_step(useg.get()) != SQLITE_DONE) { ok = false; err = sqlite3_errmsg(s.db); break; }
            sqlite3_reset(uref.get()); sqlite3_clear_bindings(uref.get());
            sqlite3_bind_text(uref.get(), 1, row.rid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(uref.get(), 2, sg.hash.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(uref.get()) != SQLITE_DONE) { ok = false; err = sqlite3_errmsg(s.db); }
        }
    }
    if (ok) {
        Stmt del;
        if (!s.prepare("DELETE FROM kv_ckpt_blob WHERE rid=?", del.out(), err)) ok = false;
        else {
            sqlite3_bind_text(del.get(), 1, row.rid.c_str(), -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(del.get()) == SQLITE_DONE;
            if (!ok) err = sqlite3_errmsg(s.db);
        }
    }
    if (ok) {
        Stmt ublob, uref;
        if (!s.prepare("INSERT INTO kv_blob(kind,hash,bytes) VALUES(?,?,?) "
                       "ON CONFLICT(kind,hash) DO NOTHING", ublob.out(), err) ||
            !s.prepare("INSERT OR IGNORE INTO kv_ckpt_blob(rid,kind,hash) VALUES(?,?,?)",
                       uref.out(), err)) ok = false;
        for (const auto& bl : row.blobs) {
            if (!ok) break;
            sqlite3_reset(ublob.get()); sqlite3_clear_bindings(ublob.get());
            sqlite3_bind_text(ublob.get(), 1, bl.kind.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ublob.get(), 2, bl.hash.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(ublob.get(), 3, static_cast<sqlite3_int64>(bl.bytes));
            if (sqlite3_step(ublob.get()) != SQLITE_DONE) { ok = false; err = sqlite3_errmsg(s.db); break; }
            sqlite3_reset(uref.get()); sqlite3_clear_bindings(uref.get());
            sqlite3_bind_text(uref.get(), 1, row.rid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(uref.get(), 2, bl.kind.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(uref.get(), 3, bl.hash.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(uref.get()) != SQLITE_DONE) { ok = false; err = sqlite3_errmsg(s.db); }
        }
    }
    if (!ok) { s.rollback(); return false; }
    return s.commit(err);
}

bool LedgerImpl::touch(std::span<const std::uint8_t> req_bytes, std::uint64_t now_ms,
                       std::size_t* touched_out, std::string& err) {
    if (touched_out) *touched_out = 0;
    auto& s = *state_;
    if (!s.db) { err = "index not open"; return false; }
    std::vector<std::string> hit;
    Stmt sel;
    if (!s.prepare("SELECT rid FROM kv_ckpt WHERE n_tokens <= ? "
                   "AND substr(tokens,1,n_tokens*?) = substr(?,1,n_tokens*?)",
                   sel.out(), err)) return false;
    const int tw = static_cast<int>(s.token_width);
    sqlite3_bind_int(sel.get(), 1, static_cast<int>(req_bytes.size()) / tw);
    sqlite3_bind_int(sel.get(), 2, tw);
    sqlite3_bind_blob(sel.get(), 3, req_bytes.data(),
                      static_cast<int>(req_bytes.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(sel.get(), 4, tw);
    while (sqlite3_step(sel.get()) == SQLITE_ROW) hit.push_back(text_col(sel.get(), 0));
    if (hit.empty()) return true;
    if (!s.exec("BEGIN IMMEDIATE", err)) return false;
    Stmt st;
    if (!s.prepare("UPDATE kv_ckpt SET last_used=? WHERE rid=?", st.out(), err)) {
        s.rollback(); return false;
    }
    for (const auto& rid : hit) {
        sqlite3_reset(st.get()); sqlite3_clear_bindings(st.get());
        sqlite3_bind_int64(st.get(), 1, static_cast<sqlite3_int64>(now_ms));
        sqlite3_bind_text(st.get(), 2, rid.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st.get()) != SQLITE_DONE) {
            err = sqlite3_errmsg(s.db); sqlite3_finalize(st.get()); s.rollback(); return false;
        }
    }
    // Stmt destructor finalizes st_.
    if (!s.commit(err)) return false;
    if (touched_out) *touched_out = hit.size();
    return true;
}

bool LedgerImpl::gc(const std::filesystem::path& verify_root, SegVerifyFn&& verify,
                    std::size_t* expired_out, std::size_t* files_out, std::string& err,
                    const RamHolderLedger* holders, std::size_t* rows_out) {
    if (expired_out) *expired_out = 0;
    if (files_out) *files_out = 0;
    if (rows_out) *rows_out = 0;
    auto& s = *state_;
    if (!s.db) { err = "index not open"; return false; }
    std::vector<RawCkptRow> rows;
    if (!load_meta(rows, err)) return false;

    std::unordered_set<std::string> bad_segs;
    for (const auto& r : rows) {
        for (const auto& sg : r.segs) {
            if (bad_segs.count(sg.hash)) continue;
            if (!verify) break;
            std::string verr;
            if (!verify(verify_root, sg.hash, verr)) bad_segs.insert(sg.hash);
        }
    }
    std::unordered_set<std::string> bad;
    for (const auto& r : rows)
        for (const auto& sg : r.segs)
            if (bad_segs.count(sg.hash)) { bad.insert(r.rid); break; }
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& r : rows) {
            if (bad.count(r.rid)) continue;
            if (!r.parent.empty() && bad.count(r.parent)) { bad.insert(r.rid); changed = true; }
        }
    }
    if (!bad.empty() || !bad_segs.empty()) {
        if (!s.exec("BEGIN IMMEDIATE", err)) return false;
        Stmt dc, dcs, dcb, ds;
        bool ok = s.prepare("DELETE FROM kv_ckpt WHERE rid=?", dc.out(), err) &&
                  s.prepare("DELETE FROM kv_ckpt_seg WHERE rid=?", dcs.out(), err) &&
                  s.prepare("DELETE FROM kv_ckpt_blob WHERE rid=?", dcb.out(), err) &&
                  s.prepare("DELETE FROM kv_seg WHERE hash=?", ds.out(), err);
        if (ok) {
            for (const auto& rid : bad) {
                for (auto* st : {dcs.get(), dcb.get(), dc.get()}) {
                    sqlite3_reset(st); sqlite3_clear_bindings(st);
                    sqlite3_bind_text(st, 1, rid.c_str(), -1, SQLITE_TRANSIENT);
                    if (sqlite3_step(st) != SQLITE_DONE) { ok = false; break; }
                }
                if (!ok) break;
            }
        }
        if (ok) {
            for (const auto& h : bad_segs) {
                if (holders && holders->seg(h) > 0) continue;
                sqlite3_reset(ds.get()); sqlite3_clear_bindings(ds.get());
                sqlite3_bind_text(ds.get(), 1, h.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(ds.get()) != SQLITE_DONE) { ok = false; break; }
            }
        }
        if (!ok) { if (err.empty()) err = sqlite3_errmsg(s.db); s.rollback(); return false; }
        if (!s.commit(err)) return false;
    }

    std::unordered_set<std::string> live_ckpts, live_segs, live_blobs;
    for (const auto& r : rows) {
        if (bad.count(r.rid)) continue;
        live_ckpts.insert(r.rid);
        for (const auto& sg : r.segs)
            if (!bad_segs.count(sg.hash)) live_segs.insert(sg.hash);
        for (const auto& bl : r.blobs) live_blobs.insert(blob_key(bl.kind, bl.hash));
    }
    std::vector<std::string> orphan_segs;
    std::vector<std::pair<std::string, std::string>> orphan_blobs;
    if (!s.exec("BEGIN IMMEDIATE", err)) return false;
    {
        Stmt st;
        bool ok = s.prepare("SELECT hash FROM kv_seg WHERE hash NOT IN "
                            "(SELECT seg_hash FROM kv_ckpt_seg)", st.out(), err);
        if (ok) {
            while (sqlite3_step(st.get()) == SQLITE_ROW) {
                const std::string h = text_col(st.get(), 0);
                if (!holders || holders->seg(h) == 0) orphan_segs.push_back(h);
            }
        }
        if (ok) {
            Stmt sb;
            ok = s.prepare("SELECT kind,hash FROM kv_blob bl WHERE NOT EXISTS "
                           "(SELECT 1 FROM kv_ckpt_blob cb WHERE cb.kind=bl.kind AND cb.hash=bl.hash)",
                           sb.out(), err);
            if (ok) {
                while (sqlite3_step(sb.get()) == SQLITE_ROW) {
                    const std::string k = text_col(sb.get(), 0), h = text_col(sb.get(), 1);
                    if (!holders || holders->blob(k, h) == 0) orphan_blobs.emplace_back(k, h);
                }
            }
        }
        if (!ok) { s.rollback(); return false; }
    }
    if (!orphan_segs.empty() || !orphan_blobs.empty()) {
        Stmt ss, sb;
        bool ok = true;
        if (!orphan_segs.empty()) ok = s.prepare("DELETE FROM kv_seg WHERE hash=?", ss.out(), err);
        if (ok && !orphan_blobs.empty())
            ok = s.prepare("DELETE FROM kv_blob WHERE kind=? AND hash=?", sb.out(), err);
        if (ok) {
            for (const auto& h : orphan_segs) {
                sqlite3_reset(ss.get()); sqlite3_clear_bindings(ss.get());
                sqlite3_bind_text(ss.get(), 1, h.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(ss.get()) != SQLITE_DONE) { ok = false; break; }
            }
        }
        if (ok) {
            for (const auto& kv : orphan_blobs) {
                sqlite3_reset(sb.get()); sqlite3_clear_bindings(sb.get());
                sqlite3_bind_text(sb.get(), 1, kv.first.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(sb.get(), 2, kv.second.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(sb.get()) != SQLITE_DONE) { ok = false; break; }
            }
        }
        if (!ok) { s.rollback(); return false; }
    }
    if (!s.commit(err)) return false;
    if (rows_out) *rows_out = orphan_segs.size() + orphan_blobs.size();

    // Collect paths first, then delete after iteration (Windows-safe).
    std::vector<std::filesystem::path> to_remove;
    std::error_code ec;
    for (const char* sub : {s.paths.seg_dir.c_str(), s.paths.ckpt_dir.c_str(),
                            s.paths.aux_dir.c_str()}) {
        const auto d = s.root / sub;
        if (!std::filesystem::is_directory(d, ec)) { ec.clear(); continue; }
        for (const auto& de : std::filesystem::directory_iterator(d, ec)) {
            if (ec) break;
            if (!de.is_regular_file(ec) || ec) { ec.clear(); continue; }
            const std::string ext = de.path().extension().string();
            const std::string stem = de.path().stem().string();
            bool live = false;
            if (ext == ".seg") {
                live = live_segs.count(stem) > 0 || (holders && holders->seg(stem) > 0);
            } else if (ext == ".ckpt") {
                live = live_ckpts.count(stem) > 0;
            } else if (ext.size() > 1) {
                const std::string kind = ext.substr(1);
                live = live_blobs.count(blob_key(kind, stem)) > 0 ||
                       (holders && holders->blob(kind, stem) > 0);
            } else continue;
            if (!live) to_remove.push_back(de.path());
        }
        ec.clear();
    }
    std::size_t files = 0;
    for (const auto& p : to_remove) {
        std::error_code rc;
        if (std::filesystem::remove(p, rc) && !rc) ++files;
    }
    if (expired_out) *expired_out = bad.size();
    if (files_out) *files_out = files;
    return true;
}

bool LedgerImpl::evict(std::uint64_t max_bytes, std::uint64_t reserve_bytes,
                       const std::string& protect_rid, std::size_t* evicted_out,
                       std::string& err,
                       const std::unordered_set<std::string>* inflight_segs,
                       const std::unordered_set<std::string>* inflight_blobs,
                       const RamHolderLedger* holders) {
    if (evicted_out) *evicted_out = 0;
    if (max_bytes == 0) return true;
    if (reserve_bytes > max_bytes) { err = "reservation exceeds index cap"; return false; }
    auto& s = *state_;
    if (!s.exec("BEGIN IMMEDIATE", err)) return false;

    // Fast path: no cap pressure and no unprotected orphan row.
    {
        bool ok = true;
        std::uint64_t total = 0;
        Stmt st;
        if (ok) {
            ok = s.prepare("SELECT COALESCE((SELECT SUM(bytes) FROM kv_seg),0) + "
                           "COALESCE((SELECT SUM(bytes) FROM kv_blob),0) + "
                           "COALESCE((SELECT SUM(ckpt_bytes) FROM kv_ckpt),0)", st.out(), err);
            if (ok && sqlite3_step(st.get()) == SQLITE_ROW)
                total = static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 0));
            else if (ok) ok = false;
        }
        bool orphan = false;
        if (ok) {
            Stmt os;
            ok = s.prepare("SELECT s.hash FROM kv_seg s LEFT JOIN kv_ckpt_seg ks "
                           "ON ks.seg_hash = s.hash WHERE ks.rid IS NULL", os.out(), err);
            while (ok) {
                const int rc = sqlite3_step(os.get());
                if (rc == SQLITE_ROW) {
                    const std::string h = text_col(os.get(), 0);
                    if (!(inflight_segs && inflight_segs->count(h)) &&
                        !(holders && holders->seg(h) > 0)) { orphan = true; break; }
                    continue;
                }
                if (rc != SQLITE_DONE) ok = false;
                break;
            }
        }
        if (ok && !orphan) {
            Stmt ob;
            ok = s.prepare("SELECT b.kind, b.hash FROM kv_blob b LEFT JOIN kv_ckpt_blob cb "
                           "ON cb.kind = b.kind AND cb.hash = b.hash WHERE cb.rid IS NULL",
                           ob.out(), err);
            while (ok) {
                const int rc = sqlite3_step(ob.get());
                if (rc == SQLITE_ROW) {
                    const std::string k = text_col(ob.get(), 0), h = text_col(ob.get(), 1);
                    if (!(inflight_blobs && inflight_blobs->count(blob_key(k, h))) &&
                        !(holders && holders->blob(k, h) > 0)) { orphan = true; break; }
                    continue;
                }
                if (rc != SQLITE_DONE) ok = false;
                break;
            }
        }
        if (ok && !orphan && total + reserve_bytes <= max_bytes) {
            if (!s.commit(err)) return false;
            return true;
        }
        err.clear();
    }

    std::vector<RawCkptRow> rows;
    if (!load_meta(rows, err)) { s.rollback(); return false; }
    std::unordered_map<std::string, std::vector<std::string>> children;
    std::unordered_map<std::string, std::uint64_t> seg_bytes, blob_bytes;
    std::unordered_map<std::string, int> seg_refs, blob_refs;
    std::uint64_t total = 0;
    {
        Stmt ss;
        if (!s.prepare("SELECT hash,bytes FROM kv_seg", ss.out(), err)) { s.rollback(); return false; }
        while (sqlite3_step(ss.get()) == SQLITE_ROW) {
            const std::string h = text_col(ss.get(), 0);
            seg_bytes[h] = static_cast<std::uint64_t>(sqlite3_column_int64(ss.get(), 1));
            seg_refs[h] = 0;
            total += seg_bytes[h];
        }
        Stmt bs;
        if (!s.prepare("SELECT kind,hash,bytes FROM kv_blob", bs.out(), err)) { s.rollback(); return false; }
        while (sqlite3_step(bs.get()) == SQLITE_ROW) {
            const std::string k = blob_key(text_col(bs.get(), 0), text_col(bs.get(), 1));
            blob_bytes[k] = static_cast<std::uint64_t>(sqlite3_column_int64(bs.get(), 2));
            blob_refs[k] = 0;
            total += blob_bytes[k];
        }
    }
    for (const auto& r : rows) {
        total += r.ckpt_bytes;
        if (!r.parent.empty()) children[r.parent].push_back(r.rid);
        for (const auto& sg : r.segs) ++seg_refs[sg.hash];
        for (const auto& bl : r.blobs) ++blob_refs[blob_key(bl.kind, bl.hash)];
    }
    if (inflight_segs)
        for (const auto& h : *inflight_segs) seg_refs.try_emplace(h, 0).first->second++;
    if (inflight_blobs)
        for (const auto& k : *inflight_blobs) blob_refs.try_emplace(k, 0).first->second++;
    if (holders) {
        for (const auto& kv : holders->segs)
            seg_refs.try_emplace(kv.first, 0).first->second += static_cast<int>(kv.second);
        for (const auto& kv : holders->blobs)
            blob_refs.try_emplace(kv.first, 0).first->second += static_cast<int>(kv.second);
    }

    std::vector<std::string> del_ckpts, del_segs;
    std::vector<std::pair<std::string, std::string>> del_blobs;
    const auto split_key = [](const std::string& k)
        -> std::pair<std::string, std::string> {
        const std::size_t sep = k.find('\x1f');
        return sep == std::string::npos ? std::pair<std::string, std::string>{}
                                        : std::make_pair(k.substr(0, sep), k.substr(sep + 1));
    };
    for (const auto& kv : seg_bytes)
        if (seg_refs[kv.first] == 0) { del_segs.push_back(kv.first); total -= kv.second; }
    for (const auto& kv : blob_bytes)
        if (blob_refs[kv.first] == 0) {
            del_blobs.push_back(split_key(kv.first));
            total -= kv.second;
        }

    std::unordered_set<std::string> alive, leaf;
    for (const auto& r : rows) {
        alive.insert(r.rid);
        if (children.find(r.rid) == children.end() || children[r.rid].empty()) leaf.insert(r.rid);
    }
    while (total + reserve_bytes > max_bytes) {
        const RawCkptRow* best = nullptr;
        for (const auto& r : rows) {
            if (r.rid == protect_rid || !alive.count(r.rid) || !leaf.count(r.rid)) continue;
            if (!best || r.last_used_ms < best->last_used_ms ||
                (r.last_used_ms == best->last_used_ms && r.created_ms < best->created_ms)) best = &r;
        }
        if (!best) break;
        del_ckpts.push_back(best->rid);
        total -= best->ckpt_bytes;
        alive.erase(best->rid);
        leaf.erase(best->rid);
        for (const auto& sg : best->segs) {
            auto it = seg_refs.find(sg.hash);
            if (it == seg_refs.end() || --it->second > 0) continue;
            auto bit = seg_bytes.find(sg.hash);
            if (bit != seg_bytes.end()) { del_segs.push_back(sg.hash); total -= bit->second; }
        }
        for (const auto& bl : best->blobs) {
            const std::string k = blob_key(bl.kind, bl.hash);
            auto it = blob_refs.find(k);
            if (it == blob_refs.end() || --it->second > 0) continue;
            auto bit = blob_bytes.find(k);
            if (bit != blob_bytes.end()) {
                del_blobs.push_back(split_key(k));
                total -= bit->second;
            }
        }
        if (!best->parent.empty() && alive.count(best->parent)) {
            bool any_child = false;
            for (const auto& c : children[best->parent])
                if (alive.count(c)) { any_child = true; break; }
            if (!any_child) leaf.insert(best->parent);
        }
    }
    if (del_ckpts.empty() && del_segs.empty() && del_blobs.empty()) {
        if (!s.commit(err)) return false;
        return true;
    }
    Stmt dc, dcs, dcb, ds, db;
    bool ok = s.prepare("DELETE FROM kv_ckpt WHERE rid=?", dc.out(), err) &&
              s.prepare("DELETE FROM kv_ckpt_seg WHERE rid=?", dcs.out(), err) &&
              s.prepare("DELETE FROM kv_ckpt_blob WHERE rid=?", dcb.out(), err) &&
              s.prepare("DELETE FROM kv_seg WHERE hash=?", ds.out(), err) &&
              s.prepare("DELETE FROM kv_blob WHERE kind=? AND hash=?", db.out(), err);
    if (ok) {
        for (const auto& rid : del_ckpts) {
            for (auto* st : {dcs.get(), dcb.get(), dc.get()}) {
                sqlite3_reset(st); sqlite3_clear_bindings(st);
                sqlite3_bind_text(st, 1, rid.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(st) != SQLITE_DONE) { ok = false; break; }
            }
            if (!ok) break;
        }
    }
    if (ok) {
        for (const auto& h : del_segs) {
            sqlite3_reset(ds.get()); sqlite3_clear_bindings(ds.get());
            sqlite3_bind_text(ds.get(), 1, h.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(ds.get()) != SQLITE_DONE) { ok = false; break; }
        }
    }
    if (ok) {
        for (const auto& kv : del_blobs) {
            sqlite3_reset(db.get()); sqlite3_clear_bindings(db.get());
            sqlite3_bind_text(db.get(), 1, kv.first.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(db.get(), 2, kv.second.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(db.get()) != SQLITE_DONE) { ok = false; break; }
        }
    }
    if (!ok) { s.rollback(); return false; }
    if (!s.commit(err)) return false;

    // File deletes strictly after COMMIT.
    std::error_code ec;
    for (const auto& h : del_segs) std::filesystem::remove(s.seg_file(h), ec);
    for (const auto& rid : del_ckpts) std::filesystem::remove(s.ckpt_file(rid), ec);
    for (const auto& kv : del_blobs) std::filesystem::remove(s.blob_file(kv.first, kv.second), ec);
    if (evicted_out) *evicted_out = del_ckpts.size();
    return true;
}

bool LedgerImpl::expire_block(const std::string& hash, std::string& err,
                              const RamHolderLedger* holders) {
    return expire_by_hash_impl(hash, true, "", holders, err);
}
bool LedgerImpl::expire_blob(const std::string& kind, const std::string& hash,
                             std::string& err, const RamHolderLedger* holders) {
    return expire_by_hash_impl(hash, false, kind, holders, err);
}

bool LedgerImpl::catalog_stamp(std::string& stamp, std::string& err) const {
    Stmt st;
    if (!state_->prepare("SELECT COUNT(*), COALESCE(MAX(created_ms),0), COALESCE(MAX(rid),'') "
                         "FROM kv_ckpt", st.out(), err)) return false;
    if (sqlite3_step(st.get()) != SQLITE_ROW) { err = "catalog stamp query failed"; return false; }
    stamp = std::to_string(static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 0))) + ":" +
            std::to_string(static_cast<std::uint64_t>(sqlite3_column_int64(st.get(), 1))) + ":" +
            (sqlite3_column_type(st.get(), 2) == SQLITE_NULL
                 ? std::string() : text_col(st.get(), 2));
    return true;
}

bool LedgerImpl::prepare_stmt(const char* sql, sqlite3_stmt** st, std::string& err) const {
    return state_->prepare(sql, st, err);
}

}  // namespace kv_prefix_store::detail

namespace kv_prefix_store::detail {

bool LedgerImpl::expire_by_hash_impl(const std::string& hash, bool is_seg,
                                     const std::string& kind,
                                     const RamHolderLedger* holders, std::string& err) {
    err.clear();
    auto& s = *state_;
    if (!s.db) { err = "index not open"; return false; }
    std::vector<std::string> bad;
    std::unordered_set<std::string> seen;
    {
        Stmt st;
        if (is_seg) {
            if (!s.prepare("SELECT DISTINCT rid FROM kv_ckpt_seg WHERE seg_hash = ?",
                           st.out(), err)) return false;
            sqlite3_bind_text(st.get(), 1, hash.c_str(), -1, SQLITE_TRANSIENT);
        } else {
            if (!s.prepare("SELECT DISTINCT rid FROM kv_ckpt_blob WHERE kind = ? AND hash = ?",
                           st.out(), err)) return false;
            sqlite3_bind_text(st.get(), 1, kind.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st.get(), 2, hash.c_str(), -1, SQLITE_TRANSIENT);
        }
        while (sqlite3_step(st.get()) == SQLITE_ROW) {
            std::string rid = text_col(st.get(), 0);
            if (seen.insert(rid).second) bad.push_back(std::move(rid));
        }
    }
    for (std::size_t i = 0; i < bad.size(); ++i) {
        Stmt st;
        if (!s.prepare("SELECT rid FROM kv_ckpt WHERE parent = ?", st.out(), err)) return false;
        sqlite3_bind_text(st.get(), 1, bad[i].c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(st.get()) == SQLITE_ROW) {
            std::string rid = text_col(st.get(), 0);
            if (seen.insert(rid).second) bad.push_back(std::move(rid));
        }
    }
    if (bad.empty()) return true;
    if (!s.exec("BEGIN IMMEDIATE", err)) return false;
    Stmt dcs, dcb, dc;
    if (!s.prepare("DELETE FROM kv_ckpt_seg WHERE rid = ?", dcs.out(), err) ||
        !s.prepare("DELETE FROM kv_ckpt_blob WHERE rid = ?", dcb.out(), err) ||
        !s.prepare("DELETE FROM kv_ckpt WHERE rid = ?", dc.out(), err)) {
        s.rollback(); return false;
    }
    bool ok = true;
    for (const auto& rid : bad) {
        for (auto* st : {dcs.get(), dcb.get(), dc.get()}) {
            sqlite3_reset(st); sqlite3_clear_bindings(st);
            sqlite3_bind_text(st, 1, rid.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) != SQLITE_DONE) { ok = false; break; }
        }
        if (!ok) break;
    }
    if (!ok) { err = sqlite3_errmsg(s.db); s.rollback(); return false; }

    bool unreferenced = false;
    Stmt cnt;
    if (is_seg) {
        if (!s.prepare("SELECT COUNT(*) FROM kv_ckpt_seg WHERE seg_hash = ?", cnt.out(), err)) {
            s.rollback(); return false;
        }
        sqlite3_bind_text(cnt.get(), 1, hash.c_str(), -1, SQLITE_TRANSIENT);
    } else {
        if (!s.prepare("SELECT COUNT(*) FROM kv_ckpt_blob WHERE kind = ? AND hash = ?",
                       cnt.out(), err)) {
            s.rollback(); return false;
        }
        sqlite3_bind_text(cnt.get(), 1, kind.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(cnt.get(), 2, hash.c_str(), -1, SQLITE_TRANSIENT);
    }
    unreferenced = (sqlite3_step(cnt.get()) == SQLITE_ROW &&
                    sqlite3_column_int64(cnt.get(), 0) == 0);
    const bool held = is_seg ? (holders && holders->seg(hash) > 0)
                             : (holders && holders->blob(kind, hash) > 0);
    const bool orphan = unreferenced && !held;
    if (orphan) {
        Stmt ds;
        if (is_seg) {
            if (!s.prepare("DELETE FROM kv_seg WHERE hash = ?", ds.out(), err)) {
                s.rollback(); return false;
            }
            sqlite3_bind_text(ds.get(), 1, hash.c_str(), -1, SQLITE_TRANSIENT);
        } else {
            if (!s.prepare("DELETE FROM kv_blob WHERE kind = ? AND hash = ?", ds.out(), err)) {
                s.rollback(); return false;
            }
            sqlite3_bind_text(ds.get(), 1, kind.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ds.get(), 2, hash.c_str(), -1, SQLITE_TRANSIENT);
        }
        if (sqlite3_step(ds.get()) != SQLITE_DONE) err = sqlite3_errmsg(s.db);
        if (!err.empty()) { s.rollback(); return false; }
    }
    if (!s.commit(err)) return false;

    std::error_code ec;
    for (const auto& rid : bad) std::filesystem::remove(s.ckpt_file(rid), ec);
    if (orphan) {
        if (is_seg) std::filesystem::remove(s.seg_file(hash), ec);
        else std::filesystem::remove(s.blob_file(kind, hash), ec);
    }
    return true;
}

}  // namespace kv_prefix_store::detail
