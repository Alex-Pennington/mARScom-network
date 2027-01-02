#include "store.h"

#include "sqlite_stmt.h"

#include <sqlite3.h>

#include <chrono>
#include <mutex>
#include <ctime>
#include <stdexcept>

namespace pna {

int64_t now_utc() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

namespace {



constexpr const char* kCols =
    "id, direction, src, dst, prec, body, state, attempts, created_at, updated_at, next_try_at, last_error, sends, world, want_channel, link, resend_of, payload_mode, transport, scanner_only";

Message row(Stmt& s) {
    Message m;
    m.id = s.text(0);
    m.direction = s.text(1);
    m.src = s.text(2);
    m.dst = s.text(3);
    std::string p = s.text(4);
    m.prec = p.empty() ? 'R' : p[0];
    m.body = s.blob(5);
    m.state = s.text(6);
    m.attempts = static_cast<int>(s.i64(7));
    m.created_at = s.i64(8);
    m.updated_at = s.i64(9);
    m.next_try_at = s.i64(10);
    m.last_error = s.text(11);
    m.sends = static_cast<int>(s.i64(12));
    // As stored: a service no table names is refused by the route function,
    // never read here as MARS (greybeard-ale #18 v2.2).
    m.world = s.text(13);
    m.channel = s.text(14);
    m.link = s.text(15);
    m.resend_of = s.text(16);
    m.payload_mode = s.text(17);
    m.transport = s.text(18);
    m.scanner_only = s.i64(19) != 0;
    return m;
}

}  // namespace

// Reuse compiled SQL only. Each poll reads the current database, and
// releases all cursors before returning so it cannot pin the WAL.
struct Store::CountQueries {
    std::mutex mu;
    Stmt states, receipts, unacked;
    explicit CountQueries(sqlite3* db)
        : states(db, "SELECT state, COUNT(*) FROM messages GROUP BY state"),
          // Stream distinct receipt IDs in index order. Probe the message PK
          // for each association, retaining the outbound and orphan filters.
          receipts(db, "SELECT COUNT(*) FROM (SELECT DISTINCT r.receipt_msg_id"
                       " FROM out_receipts r INDEXED BY out_receipts_rx CROSS JOIN messages m"
                       " WHERE m.id = r.out_id AND m.direction = 'out')"),
          unacked(db, "SELECT COUNT(*) FROM messages m WHERE m.direction = 'out' AND m.state = 'unacked'"
                      " AND NOT EXISTS (SELECT 1 FROM out_receipts r WHERE r.out_id = m.id)") {}
    struct Read {
        CountQueries& q;
        ~Read() {
            q.states.reset();
            q.receipts.reset();
            q.unacked.reset();
        }
    };
};

// Cache SQL, never results or transaction state. A connection may be
// called by more than one owner. Serialize binding through reset and free
// every transient parameter even when sqlite3_step reports an error.
struct Store::WriteQueries {
    std::mutex mu;
    std::unique_ptr<Stmt> insert, state, sending, sent, event;
    struct Use {
        std::lock_guard<std::mutex> lock;
        Stmt& stmt;
        Use(WriteQueries& q, std::unique_ptr<Stmt>& slot, sqlite3* db, const char* sql)
            : lock(q.mu), stmt(prepare(slot, db, sql)) {}
        ~Use() { stmt.reset(); stmt.clear_bindings(); }
    private:
        static Stmt& prepare(std::unique_ptr<Stmt>& slot, sqlite3* db, const char* sql) {
            if (!slot) slot = std::make_unique<Stmt>(db, sql);
            return *slot;
        }
    };
};

// RETURNING keeps allocation and retrieval in one statement, even across
// connections. Finish the statement before replying so commit errors propagate.
struct Store::SerialQuery {
    std::mutex mu;
    Stmt write, seed;
    explicit SerialQuery(sqlite3* db)
        : write(db, "UPDATE meta SET value=CASE WHEN ?2 IS NOT NULL AND value>=?2 "
                    "THEN 1 ELSE value+1 END WHERE key=?1 RETURNING value"),
          seed(db, "INSERT OR IGNORE INTO meta(key,value) VALUES(?,0)") {}
    int64_t next(const std::string& key, std::optional<int64_t> wrap) {
        std::lock_guard<std::mutex> lock(mu);
        struct Reset {
            Stmt& stmt;
            ~Reset() { stmt.reset(); stmt.clear_bindings(); }
        } reset{write};
        write.bind(1,key);
        if (wrap) write.bind(2,*wrap);
        if (!write.step()) {
            // A new key must run the same UPDATE triggers as an existing
            // counter. Reset retains bindings. Never reset a competing seed.
            write.reset();
            Reset release{seed};
            seed.bind(1,key).step();
            if (!write.step()) throw std::runtime_error("missing counter");
        }
        auto value = write.i64(0);
        if (write.step()) throw std::runtime_error("multiple counters");
        return value;
    }
};

Store::Store(const std::string& path, bool durable) {
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
        std::string err = db_ ? sqlite3_errmsg(db_) : "out of memory";
        sqlite3_close(db_);
        throw std::runtime_error("cannot open store " + path + ": " + err);
    }
    sqlite3_busy_timeout(db_, kBusyMs);
    exec("PRAGMA journal_mode=WAL");
    exec(durable ? "PRAGMA synchronous=FULL" : "PRAGMA synchronous=NORMAL");
    exec(
        "CREATE TABLE IF NOT EXISTS messages ("
        " id TEXT PRIMARY KEY, direction TEXT NOT NULL, src TEXT NOT NULL, dst TEXT NOT NULL,"
        " prec TEXT NOT NULL, body BLOB NOT NULL, state TEXT NOT NULL, attempts INTEGER DEFAULT 0,"
        " created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL, next_try_at INTEGER DEFAULT 0,"
        " last_error TEXT DEFAULT '')");
    exec(
        "CREATE TABLE IF NOT EXISTS events ("
        " ts INTEGER NOT NULL, msg_id TEXT, text TEXT NOT NULL)");
    exec("CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value INTEGER NOT NULL)");
    exec("CREATE TABLE IF NOT EXISTS clear (id TEXT PRIMARY KEY, text BLOB NOT NULL, key TEXT NOT NULL)");
    exec(
        "CREATE TABLE IF NOT EXISTS cards (station TEXT PRIMARY KEY, card TEXT NOT NULL, fingerprint TEXT NOT NULL,"
        " verified INTEGER NOT NULL DEFAULT 0, added INTEGER NOT NULL, source TEXT NOT NULL DEFAULT '',"
        " keymaster INTEGER NOT NULL DEFAULT 0)");
    // Existing inbox rows predate source tracking. Preserve their behavior.
    // Neither the first reception report nor DEC history establishes authority.
    {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(messages)");
        while (t.step())
            if (t.text(1) == "scanner_only") has = true;
        if (!has) exec("ALTER TABLE messages ADD COLUMN scanner_only INTEGER NOT NULL DEFAULT 0");
    }
    // Databases made before keymasters were marked: add the column.
    {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(cards)");
        while (t.step())
            if (t.text(1) == "keymaster") has = true;
        if (!has) exec("ALTER TABLE cards ADD COLUMN keymaster INTEGER NOT NULL DEFAULT 0");
    }
    {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(messages)");
        while (t.step())
            if (t.text(1) == "sends") has = true;
        if (!has) exec("ALTER TABLE messages ADD COLUMN sends INTEGER NOT NULL DEFAULT 0");
    }
    {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(messages)");
        while (t.step())
            if (t.text(1) == "world") has = true;
        // A message written before services has none: never a default service.
        if (!has) exec("ALTER TABLE messages ADD COLUMN world TEXT NOT NULL DEFAULT ''");
    }
    {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(messages)");
        while (t.step())
            if (t.text(1) == "burst") has = true;
        if (!has) exec("ALTER TABLE messages ADD COLUMN burst TEXT NOT NULL DEFAULT ''");
    }
    // The channel the operator picked for a send (docs/api.md, "A send's
    // channel"); "" for none.
    {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(messages)");
        while (t.step())
            if (t.text(1) == "want_channel") has = true;
        if (!has) exec("ALTER TABLE messages ADD COLUMN want_channel TEXT NOT NULL DEFAULT ''");
    }
    // "plain": the message goes as its text alone (PLAIN), whatever the
    // station's link format.
    {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(messages)");
        while (t.step())
            if (t.text(1) == "link") has = true;
        if (!has) exec("ALTER TABLE messages ADD COLUMN link TEXT NOT NULL DEFAULT ''");
    }
    {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(messages)");
        while (t.step())
            if (t.text(1) == "payload_mode") has = true;
        if (!has) exec("ALTER TABLE messages ADD COLUMN payload_mode TEXT NOT NULL DEFAULT ''");
    }
    {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(messages)");
        while (t.step())
            if (t.text(1) == "transport") has = true;
        if (!has) exec("ALTER TABLE messages ADD COLUMN transport TEXT NOT NULL DEFAULT ''");
    }
    {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(messages)");
        while (t.step())
            if (t.text(1) == "resend_of") has = true;
        if (!has) {
            exec("ALTER TABLE messages ADD COLUMN resend_of TEXT NOT NULL DEFAULT ''");
            // Existing retransmits have a source and copy ID in the operator log.
            const std::string prefix = "retransmitted by the operator as ";
            Stmt links(db_, "SELECT msg_id, text FROM events WHERE text GLOB "
                            "'retransmitted by the operator as * to *' ORDER BY rowid");
            while (links.step()) {
                const std::string note = links.text(1);
                const auto end = note.find(" to ", prefix.size());
                auto original = get(links.text(0));
                auto copy = get(note.substr(prefix.size(), end - prefix.size()));
                if (!original || !copy || original->direction != "out" || copy->direction != "out" ||
                    original->world != copy->world || original->body != copy->body)
                    continue;
                Stmt(db_, "UPDATE messages SET resend_of = ? WHERE id = ?")
                    .bind(1, original->resend_of.empty() ? original->id : original->resend_of)
                    .bind(2, copy->id).step();
            }
        }
    }
    // gale-key's caller (gale_key.h): the channel a burst was written for,
    // the standing mode of an automatic send, and whether gale-key was asked.
    for (const char* col : {"key_channel", "key_mode", "key_asked"}) {
        bool has = false;
        Stmt t(db_, "PRAGMA table_info(messages)");
        while (t.step())
            if (t.text(1) == col) has = true;
        if (!has)
            exec((std::string("ALTER TABLE messages ADD COLUMN ") + col +
                  (std::string(col) == "key_asked" ? " INTEGER NOT NULL DEFAULT 0" : " TEXT NOT NULL DEFAULT ''"))
                     .c_str());
    }
    exec("CREATE TABLE IF NOT EXISTS links (station TEXT PRIMARY KEY, format TEXT NOT NULL)");
    exec("CREATE TABLE IF NOT EXISTS keymaster_refused (station TEXT PRIMARY KEY, fingerprint TEXT NOT NULL,"
         " at INTEGER NOT NULL)");
    exec("CREATE TABLE IF NOT EXISTS pending_handouts (key TEXT PRIMARY KEY, issuer TEXT NOT NULL,"
         " text TEXT NOT NULL, packet TEXT NOT NULL DEFAULT '', added INTEGER NOT NULL)");
    exec("CREATE TABLE IF NOT EXISTS part_asks (request_id TEXT NOT NULL, part INTEGER NOT NULL,"
         " station TEXT NOT NULL, kind TEXT NOT NULL, tag TEXT NOT NULL, state TEXT NOT NULL,"
         " sent_id TEXT NOT NULL DEFAULT '', asked INTEGER NOT NULL, at INTEGER NOT NULL DEFAULT 0,"
         " PRIMARY KEY(request_id, part))");
    // Return previously flagged repeats to the operator's normal resend queue.
    // Avoid taking the WAL writer lock for an empty recovery update.
    bool pending_recovery = false;
    {
        Stmt flagged(db_, "SELECT 1 FROM part_asks WHERE state = 'flagged' LIMIT 1");
        pending_recovery = flagged.step();
    }
    if (pending_recovery) exec("UPDATE part_asks SET state = 'waiting' WHERE state = 'flagged'");
    exec("CREATE TABLE IF NOT EXISTS keyed (burst TEXT PRIMARY KEY, msg_id TEXT NOT NULL, service TEXT NOT NULL,"
         " at INTEGER NOT NULL)");
    // What became of each received frame's automatic ACK (Data link): one row
    // per frame, the latest ACK's fate. The in box reports it (docs/api.md, qsl).
    exec("CREATE TABLE IF NOT EXISTS frame_acks (msg_id TEXT PRIMARY KEY, state TEXT NOT NULL,"
         " reason TEXT NOT NULL DEFAULT '', at INTEGER NOT NULL)");
    exec("CREATE TABLE IF NOT EXISTS reception (msg_id TEXT PRIMARY KEY, sha256 TEXT NOT NULL,"
         " report TEXT NOT NULL DEFAULT '', block TEXT NOT NULL DEFAULT '', at INTEGER NOT NULL)");
    exec("CREATE INDEX IF NOT EXISTS reception_sha ON reception(sha256)");
    exec("CREATE TABLE IF NOT EXISTS burst_check (sha256 TEXT PRIMARY KEY, state TEXT NOT NULL,"
         " verified INTEGER NOT NULL, bytes INTEGER NOT NULL, why TEXT NOT NULL, at INTEGER NOT NULL,"
         " rev INTEGER NOT NULL)");
    exec("CREATE INDEX IF NOT EXISTS burst_check_rev ON burst_check(rev)");
    // Each message of ours a QSL receipt came back for (Transport): one row per
    // message, the received receipt's row id, who sent it and when (docs/api.md,
    // "A receipt back").
    exec("CREATE TABLE IF NOT EXISTS out_receipts (out_id TEXT PRIMARY KEY, receipt_msg_id TEXT NOT NULL,"
         " by TEXT NOT NULL, at INTEGER NOT NULL)");
    exec("CREATE INDEX IF NOT EXISTS out_receipts_rx ON out_receipts(receipt_msg_id)");
    exec("CREATE INDEX IF NOT EXISTS messages_queue ON messages(direction, state, prec, created_at)");
    try {
        // Schema belongs to the database lifetime, never to a polling connection.
        bool installed = false;
        {
            Stmt check(db_, "SELECT count(*) FROM sqlite_master WHERE "
                            "(type='table' AND name IN ('inbox_flags','inbox_purge','inbox_receipts'))"
                            " OR (type='index' AND name='inbox_receipts_msg' AND tbl_name='inbox_receipts')");
            installed = check.step() && check.i64(0) == 4;
        }
        if (!installed) atomic([&] {
            exec("CREATE TABLE IF NOT EXISTS inbox_flags (msg_id TEXT PRIMARY KEY, read_at INTEGER NOT NULL DEFAULT 0,"
                 " done TEXT NOT NULL DEFAULT '', done_at INTEGER NOT NULL DEFAULT 0, qsl_at INTEGER NOT NULL DEFAULT 0,"
                 " tag TEXT NOT NULL DEFAULT '', corrected BLOB, corrected_at INTEGER NOT NULL DEFAULT 0)");
            exec("CREATE TABLE IF NOT EXISTS inbox_purge (at INTEGER NOT NULL, count INTEGER NOT NULL)");
            // Each receipt qsl queued, with the received message it is for (Transport):
            // "already sent" is read from here and the receipt's own state, so it
            // holds across a restart (docs/api.md, qsl).
            exec("CREATE TABLE IF NOT EXISTS inbox_receipts (out_id TEXT PRIMARY KEY, msg_id TEXT NOT NULL,"
                 " at INTEGER NOT NULL)");
            exec("CREATE INDEX IF NOT EXISTS inbox_receipts_msg ON inbox_receipts(msg_id)");
        });
        writes_ = std::make_unique<WriteQueries>();
        counts_ = std::make_unique<CountQueries>(db_);
        if (sqlite3_libversion_number() >= 3035000)
            serials_ = std::make_unique<SerialQuery>(db_);
    } catch (...) {
        counts_.reset();
        sqlite3_close(db_);
        throw;
    }
}

Store::~Store() {
    writes_.reset();
    serials_.reset();
    counts_.reset();
    message_read_.reset();
    back_read_.reset();
    receipt_read_.reset();
    reception_read_.reset();
    all_asks_.reset();
    filtered_asks_.reset();
    sqlite3_close(db_);
}

void Store::exec(const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string e = err ? err : "unknown";
        sqlite3_free(err);
        throw std::runtime_error("sqlite: " + e);
    }
}

int64_t Store::next_seq() {
    if (serials_) return serials_->next("seq", std::nullopt);
    exec("INSERT OR IGNORE INTO meta(key, value) VALUES('seq', 0)");
    exec("UPDATE meta SET value = value + 1 WHERE key = 'seq'");
    Stmt s(db_, "SELECT value FROM meta WHERE key = 'seq'");
    s.step();
    return s.i64(0);
}

int64_t Store::next_counter(const std::string& key, int64_t wrap) {
    std::string k = "counter:" + key;
    if (serials_) return serials_->next(k, wrap);
    Stmt(db_, "INSERT OR IGNORE INTO meta(key, value) VALUES(?, 0)").bind(1, k).step();
    Stmt(db_, "UPDATE meta SET value = CASE WHEN value >= ? THEN 1 ELSE value + 1 END WHERE key = ?")
        .bind(1, wrap)
        .bind(2, k)
        .step();
    Stmt s(db_, "SELECT value FROM meta WHERE key = ?");
    s.bind(1, k);
    s.step();
    return s.i64(0);
}

void Store::atomic(const std::function<void()>& writes) {
    if (!sqlite3_get_autocommit(db_)) {
        exec("SAVEPOINT item");
        try {
            writes();
            exec("RELEASE item");
        } catch (...) {
            sqlite3_exec(db_, "ROLLBACK TO item; RELEASE item", nullptr, nullptr, nullptr);
            throw;
        }
        return;
    }
    exec("BEGIN IMMEDIATE");
    commit_after(writes);
}

bool Store::try_atomic(const std::function<void()>& writes) {
    if (!sqlite3_get_autocommit(db_)) {
        writes();
        return true;
    }
    if (!try_begin()) return false;
    commit_after(writes);
    return true;
}

bool Store::try_begin() {
    sqlite3_busy_timeout(db_, 0);
    const int rc = sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
    sqlite3_busy_timeout(db_, kBusyMs);
    if ((rc & 0xff) == SQLITE_BUSY) return false;
    if (rc != SQLITE_OK) throw std::runtime_error(std::string("sqlite: ") + sqlite3_errmsg(db_));
    return true;
}

void Store::commit_after(const std::function<void()>& writes) {
    try {
        writes();
    } catch (...) {
        if (!sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    commit();
}

void Store::commit() {
    try {
        exec("COMMIT");
    } catch (...) {
        if (!sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void Store::insert(const Message& m) {
    WriteQueries::Use use(*writes_, writes_->insert, db_,
           "INSERT INTO messages(id, direction, src, dst, prec, body, state, attempts, created_at,"
           " updated_at, next_try_at, last_error, world, want_channel, link, resend_of, payload_mode, transport,"
           " scanner_only) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    auto& s = use.stmt;
    s.bind(1, m.id).bind(2, m.direction).bind(3, m.src).bind(4, m.dst).bind(5, std::string(1, m.prec));
    s.bind_blob(6, m.body).bind(7, m.state).bind(8, static_cast<int64_t>(m.attempts));
    s.bind(9, m.created_at).bind(10, m.updated_at).bind(11, m.next_try_at).bind(12, m.last_error);
    s.bind(13, m.world).bind(14, m.channel).bind(15, m.link).bind(16, m.resend_of).bind(17, m.payload_mode).bind(18, m.transport);
    s.bind(19, static_cast<int64_t>(m.scanner_only));
    s.step();
}

bool Store::confirm_live(const std::string& id, const std::string& service) {
    // The BBS uses an independent reader and an event high-water mark.
    // Release the row and wake that reader in the same commit. Unlike an
    // informational log, a failed event must roll the release back.
    bool released = false;
    atomic([&] {
        Stmt s(db_, "UPDATE messages SET scanner_only = 0, world = ? WHERE id = ? AND direction = 'in'"
                    " AND scanner_only = 1 AND (world = '' OR world = ?)");
        s.bind(1, service).bind(2, id).bind(3, service).step();
        released = sqlite3_changes(db_) != 0;
        if (released) log_event(id, "live SIS confirmed scanner recovery on " + service);
    });
    return released;
}

bool Store::exists(const std::string& id) {
    Stmt s(db_, "SELECT 1 FROM messages WHERE id = ?");
    s.bind(1, id);
    return s.step();
}

std::optional<Message> Store::get(const std::string& id) {
    ReadCursor cursor(message_read_, db_, (std::string("SELECT ") + kCols + " FROM messages WHERE id = ?").c_str());
    auto& s = cursor.get();
    s.bind(1, id);
    if (!s.step()) return std::nullopt;
    return row(s);
}

void Store::remove(const std::string& id) {
    Stmt(db_, "DELETE FROM messages WHERE id = ?").bind(1, id).step();
    Stmt(db_, "DELETE FROM clear WHERE id = ?").bind(1, id).step();
    Stmt(db_, "DELETE FROM reception WHERE msg_id = ?").bind(1, id).step();
}

std::vector<Message> Store::list(int limit) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages ORDER BY updated_at DESC, rowid DESC LIMIT ?")
                    .c_str());
    s.bind(1, static_cast<int64_t>(limit));
    std::vector<Message> out;
    while (s.step()) out.push_back(row(s));
    return out;
}

std::vector<Message> Store::written_out(int limit) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages WHERE direction = 'out' AND state = 'written'"
                 " ORDER BY CASE prec WHEN 'Z' THEN 0 WHEN 'O' THEN 1 WHEN 'P' THEN 2 ELSE 3 END, created_at, rowid LIMIT ?")
                    .c_str());
    s.bind(1, static_cast<int64_t>(limit));
    std::vector<Message> out;
    while (s.step()) out.push_back(row(s));
    return out;
}

std::vector<Message> Store::queue(int limit) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages WHERE direction = 'out' AND state IN ('queued', 'sending')"
                 " ORDER BY state = 'sending' DESC,"
                 " CASE prec WHEN 'Z' THEN 0 WHEN 'O' THEN 1 WHEN 'P' THEN 2 ELSE 3 END, created_at, rowid LIMIT ?")
                    .c_str());
    s.bind(1, static_cast<int64_t>(limit));
    std::vector<Message> out;
    while (s.step()) out.push_back(row(s));
    return out;
}

std::vector<Message> Store::unfinished(int limit) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages WHERE direction = 'out' AND state IN ('queued', 'held', 'unacked')"
                 " ORDER BY created_at, rowid LIMIT ?")
                    .c_str());
    s.bind(1, static_cast<int64_t>(limit));
    std::vector<Message> out;
    while (s.step()) out.push_back(row(s));
    return out;
}

std::vector<Event> Store::events(int64_t after, int limit) {
    Stmt s(db_, "SELECT rowid, ts, COALESCE(msg_id, ''), text FROM events WHERE rowid > ? ORDER BY rowid LIMIT ?");
    s.bind(1, after).bind(2, static_cast<int64_t>(limit));
    std::vector<Event> out;
    while (s.step()) out.push_back(Event{s.i64(0), s.i64(1), s.text(2), s.text(3)});
    return out;
}

std::optional<Message> Store::next_to_send(int64_t now) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages WHERE direction = 'out' AND state = 'queued' AND next_try_at <= ?"
                 " ORDER BY CASE prec WHEN 'Z' THEN 0 WHEN 'O' THEN 1 WHEN 'P' THEN 2 ELSE 3 END,"
                 " created_at, rowid LIMIT 1")
                    .c_str());
    s.bind(1, now);
    if (!s.step()) return std::nullopt;
    return row(s);
}

std::optional<Message> Store::next_to_send(int64_t now, const std::function<bool(const std::string&)>& may) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages WHERE direction = 'out' AND state = 'queued' AND next_try_at <= ?"
                 " ORDER BY CASE prec WHEN 'Z' THEN 0 WHEN 'O' THEN 1 WHEN 'P' THEN 2 ELSE 3 END,"
                 " created_at, rowid")
                    .c_str());
    s.bind(1, now);
    while (s.step()) {
        Message m = row(s);
        if (may(m.dst)) return m;
    }
    return std::nullopt;
}

void Store::set_state(const std::string& id, const std::string& state, const std::string& error) {
    WriteQueries::Use use(*writes_, writes_->state, db_,
           "UPDATE messages SET state = ?, last_error = ?, updated_at = ? WHERE id = ?");
    auto& s = use.stmt;
    s.bind(1, state).bind(2, error).bind(3, now_utc()).bind(4, id);
    s.step();
}

void Store::mark_sending(const std::string& id) {
    WriteQueries::Use use(*writes_, writes_->sending, db_,
           "UPDATE messages SET state = 'sending', attempts = attempts + 1, updated_at = ? WHERE id = ?");
    auto& s = use.stmt;
    s.bind(1, now_utc()).bind(2, id);
    s.step();
}

void Store::schedule_retry(const std::string& id, int64_t at, const std::string& error) {
    Stmt s(db_,
           "UPDATE messages SET state = 'queued', next_try_at = ?, last_error = ?, updated_at = ?"
           " WHERE id = ?");
    s.bind(1, at).bind(2, error).bind(3, now_utc()).bind(4, id);
    s.step();
}

int Store::requeue_interrupted() {
    exec("UPDATE messages SET state = 'queued' WHERE direction = 'out' AND state = 'sending'");
    return sqlite3_changes(db_);
}

QueueCounts Store::counts() {
    QueueCounts c;
    std::lock_guard<std::mutex> lock(counts_->mu);
    CountQueries::Read read{*counts_};
    auto& s = counts_->states;
    while (s.step()) {
        std::string st = s.text(0);
        int n = static_cast<int>(s.i64(1));
        if (st == "queued") c.queued = n;
        else if (st == "sending") c.sending = n;
        else if (st == "sent") c.sent = n;
        else if (st == "delivered") c.delivered = n;
        else if (st == "acked") c.acked = n;
        else if (st == "failed") c.failed = n;
        else if (st == "received") c.received = n;
        else if (st == "unacked") c.unacked = n;
        else if (st == "held") c.held = n;
        else if (st == "cancelled") c.cancelled = n;
        else if (st == "overheard") c.overheard = n;
        else if (st == "garbled") c.garbled = n;
        else if (st == "unverified") c.unverified = n;
        else if (st == "written") c.written = n;
    }
    auto& r = counts_->receipts;
    if (r.step()) c.receipted = static_cast<int>(r.i64(0));
    auto& u = counts_->unacked;
    if (u.step()) c.unacked_not_receipted = static_cast<int>(u.i64(0));
    return c;
}

void Store::mark_sent(const std::string& id, int64_t ack_due, bool delivered) {
    WriteQueries::Use use(*writes_, writes_->sent, db_,
           "UPDATE messages SET state = ?, sends = sends + 1, next_try_at = ?, updated_at = ? WHERE id = ?");
    auto& s = use.stmt;
    s.bind(1, delivered ? "delivered" : "sent").bind(2, ack_due).bind(3, now_utc()).bind(4, id);
    s.step();
}

void Store::mark_written(const std::string& id, const std::string& burst, const std::string& channel) {
    Stmt s(db_,
           "UPDATE messages SET state = 'written', burst = ?, key_channel = ?, key_asked = 0, next_try_at = 0,"
           " updated_at = ? WHERE id = ?");
    s.bind(1, burst).bind(2, channel).bind(3, now_utc()).bind(4, id);
    s.step();
}

namespace {
constexpr const char* kKeyCols = "id, dst, world, state, burst, key_channel, key_mode, key_asked, payload_mode, transport";
Store::KeyRow key_row_of(Stmt& s) {
    Store::KeyRow r;
    r.id = s.text(0);
    r.dst = s.text(1);
    r.world = s.text(2);
    r.state = s.text(3);
    r.burst = s.text(4);
    r.channel = s.text(5);
    r.mode = s.text(6);
    r.asked = s.i64(7) != 0;
    r.payload_mode = s.text(8);
    r.transport = s.text(9);
    return r;
}
}  // namespace

std::optional<Store::KeyRow> Store::key_row(const std::string& id) {
    Stmt s(db_, (std::string("SELECT ") + kKeyCols + " FROM messages WHERE direction = 'out' AND id = ?").c_str());
    s.bind(1, id);
    if (!s.step()) return std::nullopt;
    return key_row_of(s);
}

std::vector<Store::KeyRow> Store::written_automatic(int limit) {
    Stmt s(db_, (std::string("SELECT ") + kKeyCols +
                 " FROM messages WHERE direction = 'out' AND state = 'written' AND key_mode <> '' AND key_asked = 0"
                 " AND burst <> '' ORDER BY updated_at, rowid LIMIT ?")
                    .c_str());
    s.bind(1, static_cast<int64_t>(limit));
    std::vector<KeyRow> out;
    while (s.step()) out.push_back(key_row_of(s));
    return out;
}

std::vector<Store::KeyRow> Store::written_asked() {
    Stmt s(db_, (std::string("SELECT ") + kKeyCols +
                 " FROM messages WHERE direction = 'out' AND state = 'written' AND key_asked = 1"
                 " AND burst <> '' ORDER BY updated_at, rowid")
                    .c_str());
    std::vector<KeyRow> out;
    while (s.step()) out.push_back(key_row_of(s));
    return out;
}

void Store::set_key_mode(const std::string& id, const std::string& mode) {
    Stmt s(db_, "UPDATE messages SET key_mode = ? WHERE id = ? AND direction = 'out'");
    s.bind(1, mode).bind(2, id);
    s.step();
}

bool Store::claim_key(const std::string& id, const std::string& burst) {
    Stmt s(db_,
           "UPDATE messages SET key_asked = 1 WHERE id = ? AND burst = ? AND burst <> '' AND state = 'written'"
           " AND key_asked = 0");
    s.bind(1, id).bind(2, burst);
    s.step();
    return sqlite3_changes(db_) == 1;
}

void Store::unclaim_key(const std::string& id, const std::string& burst) {
    Stmt s(db_, "UPDATE messages SET key_asked = 0 WHERE id = ? AND burst = ? AND state = 'written'");
    s.bind(1, id).bind(2, burst);
    s.step();
}

bool Store::clear_qsl(const std::string& msg_id, int64_t at) {
    Stmt s(db_, "UPDATE inbox_flags SET qsl_at = 0 WHERE msg_id = ? AND qsl_at = ? AND qsl_at <> 0");
    s.bind(1, msg_id).bind(2, at);
    s.step();
    return sqlite3_changes(db_) == 1;
}

void Store::frame_ack(const std::string& msg_id, const std::string& state, const std::string& reason, bool create) {
    if (msg_id.empty()) return;
    const int64_t at = static_cast<int64_t>(std::time(nullptr));
    if (create) {
        Stmt(db_, "INSERT OR REPLACE INTO frame_acks (msg_id, state, reason, at) VALUES (?, ?, ?, ?)")
            .bind(1, msg_id)
            .bind(2, state)
            .bind(3, reason)
            .bind(4, at)
            .step();
        return;
    }
    Stmt(db_, "UPDATE frame_acks SET state = ?, reason = ?, at = ? WHERE msg_id = ?")
        .bind(1, state)
        .bind(2, reason)
        .bind(3, at)
        .bind(4, msg_id)
        .step();
}

std::optional<std::pair<std::string, std::string>> Store::frame_ack_of(const std::string& msg_id) {
    Stmt s(db_, "SELECT state, reason FROM frame_acks WHERE msg_id = ?");
    s.bind(1, msg_id);
    if (!s.step()) return std::nullopt;
    return std::make_pair(s.text(0), s.text(1));
}

std::optional<std::string> Store::id_by_burst(const std::string& burst) {
    if (burst.empty()) return std::nullopt;
    Stmt s(db_, "SELECT id FROM messages WHERE direction = 'out' AND burst = ? ORDER BY rowid DESC LIMIT 1");
    s.bind(1, burst);
    if (!s.step()) return std::nullopt;
    return s.text(0);
}

std::vector<Message> Store::overdue_acks(int64_t now) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages WHERE direction = 'out' AND state = 'sent' AND next_try_at > 0 AND next_try_at <= ?"
                 " AND NOT EXISTS (SELECT 1 FROM out_receipts r WHERE r.out_id = messages.id)"
                 " ORDER BY next_try_at")
                    .c_str());
    s.bind(1, now);
    std::vector<Message> out;
    while (s.step()) out.push_back(row(s));
    return out;
}

void Store::requeue(const std::string& id, bool keep_sends) {
    requeue_impl(id, keep_sends, false);
}

void Store::requeue_automatic(const std::string& id, bool keep_sends) {
    requeue_impl(id, keep_sends, true);
}

void Store::requeue_impl(const std::string& id, bool keep_sends, bool automatic) {
    // Preserve an existing standing mode. A retry chosen by the core without
    // one is machine traffic even when its send counter starts a new cycle.
    const std::string sql = std::string("UPDATE messages SET state = 'queued', attempts = 0, next_try_at = 0, last_error = '', ") +
                            (keep_sends ? "" : "sends = 0, ") +
                            "key_mode = CASE WHEN ? AND key_mode = '' THEN 'machine' ELSE key_mode END,"
                            " updated_at = ? WHERE id = ?";
    Stmt s(db_, sql.c_str());
    s.bind(1, automatic ? 1 : 0).bind(2, now_utc()).bind(3, id);
    s.step();
}

std::vector<Message> Store::out_to(const std::string& dst, const std::string& state) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages WHERE direction = 'out' AND dst = ? AND state = ?"
                 " ORDER BY CASE prec WHEN 'Z' THEN 0 WHEN 'O' THEN 1 WHEN 'P' THEN 2 ELSE 3 END, created_at, rowid")
                    .c_str());
    s.bind(1, dst).bind(2, state);
    std::vector<Message> out;
    while (s.step()) out.push_back(row(s));
    return out;
}

std::vector<Message> Store::out_for(const std::string& dst) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages WHERE direction = 'out' AND (upper(dst) = upper(?) OR upper(dst) LIKE upper(?) || ' %')"
                 " ORDER BY rowid DESC")
                    .c_str());
    s.bind(1, dst).bind(2, dst);
    std::vector<Message> out;
    while (s.step()) out.push_back(row(s));
    return out;
}

std::vector<Message> Store::out_copies(const std::string& original_id, const std::string& service) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages WHERE direction = 'out' AND world = ? AND (id = ? OR resend_of = ?)").c_str());
    s.bind(1, service).bind(2, original_id).bind(3, original_id);
    std::vector<Message> copies;
    while (s.step()) copies.push_back(row(s));
    return copies;
}

bool Store::close_receipted_copies(const OutReceipt& r, const std::vector<Message>& copies) {
    bool dropped = false;
    atomic([&] {
        auto record = [&](const std::string& id) {
            Stmt(db_, "INSERT OR IGNORE INTO out_receipts (out_id, receipt_msg_id, by, at) VALUES (?, ?, ?, ?)")
                .bind(1, id).bind(2, r.receipt_id).bind(3, r.by).bind(4, r.at).step();
        };
        // The receipt's reverse link points to this row, even when copies share it.
        record(r.out_id);
        for (const Message& m : copies) {
            record(m.id);
            if (m.state == "queued") {
                // An unsent copy must leave the queue without claiming it went out.
                set_state(m.id, m.sends > 0 ? "sent" : "cancelled");
                dropped |= m.sends > 0;
            }
            Stmt(db_, "UPDATE messages SET next_try_at = 0 WHERE id = ?").bind(1, m.id).step();
        }
    });
    return dropped;
}

std::optional<Store::OutReceipt> Store::out_receipt(const std::string& out_id) {
    ReadCursor cursor(back_read_, db_, "SELECT out_id, receipt_msg_id, by, at FROM out_receipts WHERE out_id = ?");
    auto& s = cursor.get();
    s.bind(1, out_id);
    if (!s.step()) return std::nullopt;
    return OutReceipt{s.text(0), s.text(1), s.text(2), s.i64(3)};
}

std::optional<Store::OutReceipt> Store::receipt_for(const std::string& receipt_id) {
    ReadCursor cursor(receipt_read_, db_, "SELECT out_id, receipt_msg_id, by, at FROM out_receipts WHERE receipt_msg_id = ? ORDER BY rowid LIMIT 1");
    auto& s = cursor.get();
    s.bind(1, receipt_id);
    if (!s.step()) return std::nullopt;
    return OutReceipt{s.text(0), s.text(1), s.text(2), s.i64(3)};
}

std::optional<Message> Store::out_with_prefix(const std::string& prefix, const std::string& service) {
    Stmt s(db_, (std::string("SELECT ") + kCols +
                 " FROM messages WHERE direction = 'out' AND (?1 = '' OR world = ?1) AND substr(body, 1, ?2) = ?3 ORDER BY rowid DESC LIMIT 1")
                    .c_str());
    s.bind(1, service).bind(2, static_cast<int64_t>(prefix.size())).bind_blob(3, prefix);
    if (!s.step()) return std::nullopt;
    return row(s);
}

void Store::set_link_format(const std::string& station, const std::string& format) {
    if (format == "pna1") {
        Stmt(db_, "DELETE FROM links WHERE station = ?").bind(1, station).step();
        return;
    }
    Stmt(db_, "INSERT OR REPLACE INTO links(station, format) VALUES(?,?)").bind(1, station).bind(2, format).step();
}

std::string Store::link_format(const std::string& station) {
    Stmt s(db_, "SELECT format FROM links WHERE station = ?");
    s.bind(1, station);
    return s.step() ? s.text(0) : "pna1";
}

std::vector<std::pair<std::string, std::string>> Store::link_formats() {
    Stmt s(db_, "SELECT station, format FROM links ORDER BY station");
    std::vector<std::pair<std::string, std::string>> out;
    while (s.step()) out.emplace_back(s.text(0), s.text(1));
    return out;
}

void Store::set_flag(const std::string& key, bool v) {
    Stmt(db_, "INSERT OR REPLACE INTO meta(key, value) VALUES(?, ?)")
        .bind(1, "flag:" + key)
        .bind(2, static_cast<int64_t>(v ? 1 : 0))
        .step();
}

bool Store::flag(const std::string& key) {
    Stmt s(db_, "SELECT value FROM meta WHERE key = ?");
    s.bind(1, "flag:" + key);
    return s.step() && s.i64(0) != 0;
}

void Store::log_event(const std::string& msg_id, const std::string& text) {
    WriteQueries::Use use(*writes_, writes_->event, db_,
           "INSERT INTO events(ts, msg_id, text) VALUES(?,?,?)");
    auto& s = use.stmt;
    s.bind(1, now_utc()).bind(2, msg_id).bind(3, text);
    s.step();
}

void Store::set_clear(const std::string& id, const std::string& text, const std::string& key) {
    Stmt s(db_, "INSERT OR REPLACE INTO clear(id, text, key) VALUES(?,?,?)");
    s.bind(1, id).bind_blob(2, text).bind(3, key);
    s.step();
}

std::optional<std::pair<std::string, std::string>> Store::clear(const std::string& id) {
    Stmt s(db_, "SELECT text, key FROM clear WHERE id = ?");
    s.bind(1, id);
    if (!s.step()) return std::nullopt;
    return std::make_pair(s.blob(0), s.text(1));
}

void Store::put_card(const CardRow& c) {
    Stmt s(db_,
           "INSERT OR REPLACE INTO cards(station, card, fingerprint, verified, added, source, keymaster)"
           " VALUES(?,?,?,?,?,?,?)");
    s.bind(1, c.station).bind(2, c.card).bind(3, c.fingerprint).bind(4, static_cast<int64_t>(c.verified ? 1 : 0));
    s.bind(5, c.added).bind(6, c.source).bind(7, static_cast<int64_t>(c.keymaster ? 1 : 0));
    s.step();
}

namespace {
Store::CardRow card_row(Stmt& s) {
    Store::CardRow c;
    c.station = s.text(0);
    c.card = s.text(1);
    c.fingerprint = s.text(2);
    c.verified = s.i64(3) != 0;
    c.added = s.i64(4);
    c.source = s.text(5);
    c.keymaster = s.i64(6) != 0;
    return c;
}
}  // namespace

std::optional<Store::CardRow> Store::card(const std::string& station) {
    Stmt s(db_, "SELECT station, card, fingerprint, verified, added, source, keymaster FROM cards WHERE station = ?");
    s.bind(1, station);
    if (!s.step()) return std::nullopt;
    return card_row(s);
}

std::vector<Store::CardRow> Store::cards() {
    Stmt s(db_, "SELECT station, card, fingerprint, verified, added, source, keymaster FROM cards ORDER BY station");
    std::vector<CardRow> out;
    while (s.step()) out.push_back(card_row(s));
    return out;
}

void Store::set_card_keymaster(const std::string& station, bool v) {
    Stmt s(db_, "UPDATE cards SET keymaster = ? WHERE station = ?");
    s.bind(1, static_cast<int64_t>(v ? 1 : 0)).bind(2, station);
    s.step();
}

void Store::set_card_verified(const std::string& station, bool v) {
    Stmt s(db_, "UPDATE cards SET verified = ? WHERE station = ?");
    s.bind(1, static_cast<int64_t>(v ? 1 : 0)).bind(2, station);
    s.step();
}

void Store::set_keymaster_refused(const std::string& station, const std::string& fingerprint, int64_t at) {
    Stmt s(db_, "INSERT OR REPLACE INTO keymaster_refused(station, fingerprint, at) VALUES(?,?,?)");
    s.bind(1, station).bind(2, fingerprint).bind(3, at);
    s.step();
}

void Store::clear_keymaster_refused(const std::string& station) {
    Stmt s(db_, "DELETE FROM keymaster_refused WHERE station = ?");
    s.bind(1, station);
    s.step();
}

std::optional<std::string> Store::keymaster_refused(const std::string& station) {
    Stmt s(db_, "SELECT fingerprint FROM keymaster_refused WHERE station = ?");
    s.bind(1, station);
    if (!s.step()) return std::nullopt;
    return s.text(0);
}

void Store::put_pending_handout(const PendingHandout& p) {
    Stmt s(db_, "INSERT OR REPLACE INTO pending_handouts(key, issuer, text, packet, added) VALUES(?,?,?,?,?)");
    s.bind(1, p.key).bind(2, p.issuer).bind(3, p.text).bind(4, p.packet).bind(5, p.added);
    s.step();
}

void Store::remove_pending_handout(const std::string& key) {
    Stmt s(db_, "DELETE FROM pending_handouts WHERE key = ?");
    s.bind(1, key);
    s.step();
}

std::vector<Store::PendingHandout> Store::pending_handouts() {
    Stmt s(db_, "SELECT key, issuer, text, packet, added FROM pending_handouts ORDER BY added, key");
    std::vector<PendingHandout> out;
    while (s.step()) {
        PendingHandout p;
        p.key = s.text(0);
        p.issuer = s.text(1);
        p.text = s.text(2);
        p.packet = s.text(3);
        p.added = s.i64(4);
        out.push_back(p);
    }
    return out;
}

void Store::put_part_ask(const PartAsk& a) {
    // An existing row is kept. An "unchecked" row takes the state and the station
    // of a later check of its signature; a "dropped" row takes only the station.
    Stmt s(db_,
           "INSERT INTO part_asks(request_id, part, station, kind, tag, state, sent_id, asked, at)"
           " VALUES(?,?,?,?,?,?,?,?,?)"
           " ON CONFLICT(request_id, part) DO UPDATE SET station = excluded.station,"
           " state = CASE part_asks.state WHEN 'unchecked' THEN excluded.state ELSE part_asks.state END"
           " WHERE part_asks.state IN ('unchecked', 'dropped')");
    s.bind(1, a.request_id)
        .bind(2, static_cast<int64_t>(a.part))
        .bind(3, a.station)
        .bind(4, a.kind)
        .bind(5, a.tag)
        .bind(6, a.state)
        .bind(7, a.sent_id)
        .bind(8, a.asked)
        .bind(9, a.at);
    s.step();
}

void Store::set_part_ask(const std::string& request_id, int part, const std::string& state, const std::string& sent_id,
                         int64_t at) {
    Stmt s(db_, "UPDATE part_asks SET state = ?, sent_id = ?, at = ? WHERE request_id = ? AND part = ?");
    s.bind(1, state).bind(2, sent_id).bind(3, at).bind(4, request_id).bind(5, static_cast<int64_t>(part));
    s.step();
}

void Store::add_keyed(const Keyed& k) {
    Stmt s(db_, "INSERT OR IGNORE INTO keyed(burst, msg_id, service, at) VALUES(?,?,?,?)");
    s.bind(1, k.burst).bind(2, k.msg_id).bind(3, k.service).bind(4, k.at);
    s.step();
    Stmt d(db_, "DELETE FROM keyed WHERE at < ?");
    d.bind(1, k.at - 86400);
    d.step();
}

std::vector<Store::Keyed> Store::keyed_since(int64_t t) {
    Stmt s(db_, "SELECT burst, msg_id, service, at FROM keyed WHERE at > ? ORDER BY at, burst");
    s.bind(1, t);
    std::vector<Keyed> out;
    while (s.step()) out.push_back(Keyed{s.text(0), s.text(1), s.text(2), s.i64(3)});
    return out;
}

std::vector<Store::PartAsk> Store::part_asks(const std::string& state) {
    ReadCursor cursor(state.empty() ? all_asks_ : filtered_asks_, db_, state.empty()
                    ? "SELECT request_id, part, station, kind, tag, state, sent_id, asked, at FROM part_asks"
                      " ORDER BY asked, request_id, part"
                    : "SELECT request_id, part, station, kind, tag, state, sent_id, asked, at FROM part_asks"
                      " WHERE state = ? ORDER BY asked, request_id, part");
    Stmt& s = cursor.get();
    if (!state.empty()) s.bind(1, state);
    std::vector<PartAsk> out;
    while (s.step()) {
        PartAsk a;
        a.request_id = s.text(0);
        a.part = static_cast<int>(s.i64(1));
        a.station = s.text(2);
        a.kind = s.text(3);
        a.tag = s.text(4);
        a.state = s.text(5);
        a.sent_id = s.text(6);
        a.asked = s.i64(7);
        a.at = s.i64(8);
        out.push_back(a);
    }
    return out;
}

void Store::put_reception(const ReceptionRow& r) {
    Stmt s(db_, "INSERT OR REPLACE INTO reception(msg_id, sha256, report, block, at) VALUES(?,?,?,?,?)");
    s.bind(1, r.msg_id).bind(2, r.sha256).bind(3, r.report).bind(4, r.block).bind(5, r.at);
    s.step();
}

std::optional<Store::ReceptionRow> Store::reception(const std::string& msg_id) {
    ReadCursor cursor(reception_read_, db_, "SELECT msg_id, sha256, report, block, at FROM reception WHERE msg_id = ?");
    auto& s = cursor.get();
    s.bind(1, msg_id);
    if (!s.step()) return std::nullopt;
    return ReceptionRow{s.text(0), s.text(1), s.text(2), s.text(3), s.i64(4)};
}

std::vector<Store::ReceptionRow> Store::receptions_of(const std::string& sha256) {
    Stmt s(db_, "SELECT msg_id, sha256, report, block, at FROM reception WHERE sha256 = ? ORDER BY rowid");
    s.bind(1, sha256);
    std::vector<ReceptionRow> out;
    while (s.step()) out.push_back(ReceptionRow{s.text(0), s.text(1), s.text(2), s.text(3), s.i64(4)});
    return out;
}

void Store::put_check(const CheckRow& r) {
    Stmt s(db_, "INSERT OR REPLACE INTO burst_check(sha256, state, verified, bytes, why, at, rev)"
                " VALUES(?,?,?,?,?,?,(SELECT coalesce(max(rev), 0) + 1 FROM burst_check))");
    s.bind(1, r.sha256).bind(2, r.state).bind(3, static_cast<int64_t>(r.verified))
        .bind(4, static_cast<int64_t>(r.bytes)).bind(5, r.why).bind(6, r.at);
    s.step();
}

std::optional<Store::CheckRow> Store::check(const std::string& sha256) {
    Stmt s(db_, "SELECT sha256, state, why, verified, bytes, at FROM burst_check WHERE sha256 = ?");
    s.bind(1, sha256);
    if (!s.step()) return std::nullopt;
    return CheckRow{s.text(0), s.text(1), s.text(2), s.i64(3), s.i64(4), s.i64(5)};
}

std::vector<Store::CheckRow> Store::checks_in(const std::string& state) {
    Stmt s(db_, "SELECT sha256, state, why, verified, bytes, at FROM burst_check WHERE state = ?");
    s.bind(1, state);
    std::vector<CheckRow> out;
    while (s.step()) out.push_back(CheckRow{s.text(0), s.text(1), s.text(2), s.i64(3), s.i64(4), s.i64(5)});
    return out;
}

long long Store::check_revision() {
    Stmt s(db_, "SELECT coalesce(max(rev), 0) FROM burst_check");
    return s.step() ? s.i64(0) : 0;
}

}  // namespace pna
