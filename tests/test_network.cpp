#include "check.h"
#include "route.h"
#include "services.h"
#include "store.h"
#include "s5066.h"
#include <filesystem>
#include <sqlite3.h>
#include <unistd.h>

using namespace pna;

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::vector<std::string> refused;
    auto tables = Services::load(argv[1], {false}, &refused);
    CHECK(refused.empty());
    Lookup book = [](const std::string& call) -> std::optional<RouteEntry> {
        if (call == "B") return RouteEntry{"mars", "Bravo"};
        return std::nullopt;
    };
    Lookup plan = [](const std::string&) { return RouteEntry{"amateur", "A1"}; };
    auto resolve = [&](RouteAsk ask) { return resolve_route(tables.get(), ask, book, plan); };
    auto good = resolve({"", " @b "});
    CHECK(good.ok && good.service == "mars");
    CHECK(!resolve({"amateur", "B"}).ok);
    CHECK(!resolve({"mars", "B", "A1"}).ok);
    CHECK(!resolve({"mars", "B", "", "amateur"}).ok);
    CHECK(!resolve({"", "ALL"}).ok);
    CHECK(resolve({"mars", "ALL"}).ok);
    std::set<std::string> off;
    CHECK(resolve({"mars", "B", "", "", &off}).no_table);

    CHECK(s5066::priority_for('Z') == 15);
    CHECK(s5066::priority_for('O') == 10);
    CHECK(s5066::priority_for('P') == 5);
    CHECK(s5066::priority_for('R') == 0);
    std::string payload(500, 'Q');
    payload[17] = '\0';
    auto pieces = s5066::split(payload, 7, 80);
    if (pieces.size() < 3) return 1;
    s5066::Joiner rx;
    CHECK(rx.add(1, pieces.front()).empty());
    CHECK(rx.add(1, pieces[2]).empty());
    CHECK(rx.dropped() == 1);
    for (size_t i = 0; i + 1 < pieces.size(); ++i)
        CHECK(rx.add(2, pieces[i]).empty());
    CHECK(rx.add(2, pieces.back()) == std::vector<std::string>{payload});

    char dir[] = "queue-XXXXXX";
    if (!mkdtemp(dir)) return 2;
    // A passive row and the event that wakes the BBS must commit together.
    {
        const auto path = std::string(dir) + "/capture.db";
        Store db(path);
        Message m;
        m.id = "SCANNER";
        m.direction = "in";
        m.state = "received";
        m.scanner_only = true;
        db.insert(m);
        Store reader(path);
        sqlite3* control = nullptr;
        CHECK(sqlite3_open(path.c_str(), &control) == SQLITE_OK);
        CHECK(sqlite3_exec(control, "CREATE TRIGGER refuse_release BEFORE INSERT ON events"
                                    " BEGIN SELECT RAISE(ABORT, 'test failure'); END", nullptr, nullptr, nullptr) == SQLITE_OK);
        bool failed = false;
        try {
            db.confirm_live(m.id, "mars");
        } catch (const std::exception&) { failed = true; }
        auto before = reader.get(m.id);
        CHECK(failed && before && before->scanner_only && before->world.empty());
        CHECK(reader.events(0, 10).empty());
        CHECK(sqlite3_exec(control, "DROP TRIGGER refuse_release", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(control);
        CHECK(db.confirm_live(m.id, "mars"));
        CHECK(!db.confirm_live(m.id, "mars"));
        auto after = reader.get(m.id);
        CHECK(after && !after->scanner_only && after->world == "mars");
        CHECK(reader.events(0, 10).size() == 1);
        m.id = "NAMED";
        m.world = "amateur";
        db.insert(m);
        CHECK(!db.confirm_live(m.id, "mars"));
        auto other = reader.get(m.id);
        CHECK(other && other->scanner_only && other->world == "amateur");
        CHECK(reader.events(0, 10).size() == 1);
    }
    auto db = std::string(dir) + "/queue.db";
    {
        Store q(db);
        // Inbox storage must exist before any get request, and a second
        // connection must open an initialized database under a writer.
        sqlite3* writer = nullptr;
        CHECK(sqlite3_open(db.c_str(), &writer) == SQLITE_OK);
        CHECK(sqlite3_exec(writer, "BEGIN IMMEDIATE;"
                    "INSERT INTO inbox_flags(msg_id,tag) VALUES('legacy','keep');"
                    "SELECT * FROM inbox_purge;"
                    "SELECT msg_id FROM inbox_receipts INDEXED BY inbox_receipts_msg;",
                    nullptr, nullptr, nullptr) == SQLITE_OK);
        Store observer(db);
        CHECK(sqlite3_exec(writer, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(writer);
        CHECK(observer.counts().queued == q.counts().queued);
        CHECK(q.next_seq() == 1);
        CHECK(q.next_counter("channel", 2) == 1);
        CHECK(observer.next_counter("channel", 2) == 2);
        CHECK(q.next_counter("channel", 2) == 1);
        CHECK(q.next_seq() == 2);  // the previous wrap must not leak
        bool aborted = false;
        try {
            q.atomic([&] {
                CHECK(q.next_counter("channel", 2) == 2);
                CHECK(q.next_seq() == 3);
                throw 42;
            });
        } catch (int code) { aborted = code == 42; }
        CHECK(aborted);
        CHECK(observer.next_counter("channel", 2) == 2);
        CHECK(observer.next_seq() == 3);
        q.put_part_ask({"req",1,"B","kind","tag","flagged","",1,0});
        CHECK(q.part_asks("flagged").size() == 1);
        Message row;
        row.direction = "out";
        row.state = "queued";
        row.dst = "B";
        row.id = "routine";
        q.insert(row);
        // A failed step must roll back the earlier update and release
        // the cached insert, including transient binary bindings.
        bool failed = false;
        try {
            q.atomic([&] {
                q.set_state("routine", "held", "rollback");
                q.insert(row);
            });
        } catch (const std::runtime_error&) { failed = true; }
        CHECK(failed);
        CHECK(observer.get("routine")->state == "queued");
        row.body = std::string("a\0b", 3);
        row.prec = 'Z';
        row.id = "flash";
        q.insert(row);
        CHECK(observer.get("flash")->body == row.body);
        CHECK(observer.get("routine")->body.empty());
        CHECK(q.next_to_send(100).value().id == "flash");
        q.mark_sending("flash");
        CHECK(observer.counts().sending == 1);
        CHECK(q.counts().sending == 1);
        q.schedule_retry("flash", 130, "busy");
        CHECK(q.next_to_send(129).value().id == "routine");
        CHECK(q.next_to_send(130).value().id == "flash");
        q.set_state("routine", "held");
        CHECK(!q.next_to_send(129));
        q.mark_sending("flash");
        CHECK(observer.counts().sending == 1);
        CHECK(q.counts().sending == 1);
    }
    {
        Store q(db);
        Store observer(db);
        CHECK(observer.counts().queued == q.counts().queued);
        CHECK(q.next_seq() == 4);
        CHECK(q.part_asks("flagged").empty());
        CHECK(q.part_asks("waiting").size() == 1);
        CHECK(q.next_counter("channel", 2) == 1);
        CHECK(q.requeue_interrupted() == 1);
        CHECK(q.requeue_interrupted() == 0);
        CHECK(q.get("flash").value().attempts == 2);
        CHECK(q.get("routine").value().state == "held");
        q.mark_sent("flash", 150);
        CHECK(observer.counts().sent == 1);
        CHECK(observer.counts().held == 1);
        CHECK(q.counts().sent == 1);
        CHECK(!q.next_to_send(151));
        CHECK(q.get("flash").value().state == "sent");
        CHECK(observer.counts().receipted == 0);
        sqlite3* receipts = nullptr;
        CHECK(sqlite3_open(db.c_str(), &receipts) == SQLITE_OK);
        CHECK(sqlite3_exec(receipts, "BEGIN; INSERT INTO out_receipts VALUES"
            "('flash','one','B',1),('routine','one','B',1),('missing','orphan','B',2)",
            nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(observer.counts().receipted == 0);
        CHECK(sqlite3_exec(receipts, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(observer.counts().receipted == 1);
        CHECK(sqlite3_exec(receipts, "UPDATE out_receipts SET receipt_msg_id='two' WHERE out_id='flash'",
                           nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(q.counts().receipted == 2);
        CHECK(sqlite3_exec(receipts, "UPDATE messages SET direction='in' WHERE id='flash'",
                           nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(observer.counts().receipted == 1);
        CHECK(sqlite3_close(receipts) == SQLITE_OK);
    }
    std::filesystem::remove_all(dir);
    return check::report("network");
}
