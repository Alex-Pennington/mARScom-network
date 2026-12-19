#include "check.h"
#include "sqlite_stmt.h"

using namespace pna;

int main() {
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) return 2;
    auto exec = [&](const char* sql) { CHECK(sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK); };
    std::unique_ptr<Stmt> slot;
    const char* sql = "SELECT abs(n) FROM readings WHERE n > ? ORDER BY n";
    try {
        ReadCursor cursor(slot, db, sql);
        CHECK(false);
    } catch (const std::runtime_error&) {
        CHECK(!slot);
    }
    exec("CREATE TABLE readings(n INTEGER); INSERT INTO readings VALUES(1),(2)");
    {
        ReadCursor cursor(slot, db, sql);
        auto& s = cursor.get().bind(1, 0);
        CHECK(s.step() && s.i64(0) == 1);
    }
    auto* original = sqlite3_next_stmt(db, nullptr);
    if (!original) return 2;
    CHECK(!sqlite3_stmt_busy(original));
    exec("UPDATE readings SET n=3 WHERE n=1; ALTER TABLE readings ADD COLUMN extra");
    {
        ReadCursor cursor(slot, db, sql);
        CHECK(!cursor.get().step());  // cutoff was cleared to NULL
    }
    {
        ReadCursor cursor(slot, db, sql);
        auto& s = cursor.get().bind(1, 2);
        CHECK(s.step() && s.i64(0) == 3 && !s.step());
        CHECK(sqlite3_next_stmt(db, nullptr) == original);
        CHECK(sqlite3_next_stmt(db, original) == nullptr);
    }
    exec("BEGIN; UPDATE readings SET n=-9223372036854775808");
    const char* overflow = "SELECT abs(n) FROM readings";
    std::unique_ptr<Stmt> second;
    try {
        ReadCursor cursor(second, db, overflow);
        cursor.get().step();
        CHECK(false);
    } catch (const std::runtime_error&) {
        CHECK(second != nullptr);
    }
    exec("ROLLBACK");
    {
        ReadCursor cursor(second, db, overflow);
        CHECK(cursor.get().step());
    }
    slot.reset();
    second.reset();
    CHECK(sqlite3_next_stmt(db, nullptr) == nullptr);
    CHECK(sqlite3_close(db) == SQLITE_OK);
    return check::report("read_cursor");
}
