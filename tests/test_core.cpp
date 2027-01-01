// Store, queue order and two cores passing traffic over the loopback modem.
#include "../src/api_server.h"
#include "../src/core.h"
#include "../src/loopback_modem.h"
#include "../src/store.h"
#include "check.h"
#include "services_fixture.h"

#include <sqlite3.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <thread>
#include <unistd.h>

using namespace pna;
namespace fs = std::filesystem;

static fs::path tmpdir() {
    fs::path d = fs::temp_directory_path() / ("pna_test_" + std::to_string(::getpid()));
    fs::remove_all(d);
    fs::create_directories(d);
    return d;
}

// Returns when the event has happened. The limit only ends a run that has
// failed, so it is far above a wait for the disk (an fsync took 4.6 s).
static bool wait_for(const std::function<bool()>& cond) {
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return cond();
}

static std::string state_of(Core& c, const std::string& id) {
    auto m = c.get(id);
    return m ? m->state : "";
}

int main() {
    fs::path dir = tmpdir();
    // A failed second reservation must not consume the first serial.
    {
        const auto db = (dir / "serials.db").string();
        Core a(on_mars_link(CoreConfig{"A", db, 3, 1, true}), std::make_unique<LoopbackModem>(0));
        sqlite3* fault = nullptr;
        CHECK(sqlite3_open(db.c_str(), &fault) == SQLITE_OK);
        CHECK(sqlite3_exec(fault, "CREATE TRIGGER fail_second BEFORE UPDATE ON meta "
                                  "WHEN NEW.key='counter:acp127.station.RXCCCC' "
                                  "BEGIN SELECT RAISE(ABORT, 'station unavailable'); END",
                           nullptr, nullptr, nullptr) == SQLITE_OK);
        bool failed = false;
        try { a.next_acp127_serials("QXA", "RXCCCC"); } catch (const std::exception&) { failed = true; }
        CHECK(failed);
        CHECK(sqlite3_exec(fault, "DROP TRIGGER fail_second", nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(a.next_acp127_serials("QXA", "RXCCCC") == std::make_pair(1, 1));
        CHECK(a.next_acp127_serials("QXB", "RXCCCC") == std::make_pair(1, 2));
        CHECK(sqlite3_exec(fault, "UPDATE meta SET value=999 WHERE key='counter:acp127.channel.QXA';"
                                  "UPDATE meta SET value=9999 WHERE key='counter:acp127.station.RXCCCC'",
                           nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(fault);
        CHECK(a.next_acp127_serials("QXA", "RXCCCC") == std::make_pair(1, 1));
    }
    // A failing frame-ACK write must not expose an unacknowledgeable inbox
    // row. Retry can then insert the same id cleanly.
    {
        Store q((dir / "atomic.db").string());
        Message m;
        m.id = "A-1";
        m.direction = "in";
        m.state = "received";
        sqlite3* fault = nullptr;
        CHECK(sqlite3_open((dir / "atomic.db").c_str(), &fault) == SQLITE_OK);
        CHECK(sqlite3_exec(fault, "CREATE TRIGGER reject_ack BEFORE INSERT ON frame_acks "
                                  "BEGIN SELECT RAISE(ABORT, 'failed ack'); END", nullptr, nullptr, nullptr) == SQLITE_OK);
        auto write = [&] {
            CHECK(q.next_seq() == 1);
            q.insert(m);
            q.log_event(m.id, "received");
            q.frame_ack(m.id, "pending", "", true);
        };
        bool failed = false;
        try { q.atomic(write); } catch (const std::exception&) { failed = true; }
        CHECK(failed && !q.exists(m.id) && q.events(0, 10).empty());
        CHECK(sqlite3_exec(fault, "DROP TRIGGER reject_ack", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(fault);
        q.atomic(write);
        Store reader((dir / "atomic.db").string());
        CHECK(reader.exists(m.id) && reader.events(0, 10).size() == 1);
    }
    // A refusing instant modem must see the durable attempt on a separate
    // connection. It never completes TX, so no send or ACK may be counted.
    {
        struct Refusing : LoopbackModem {
            sqlite3* reader = nullptr;
            std::atomic<bool> observed{false};
            bool send(const std::string&) override {
                sqlite3_stmt* q = nullptr;
                CHECK(sqlite3_prepare_v2(reader,
                    "SELECT count(*) FROM messages m JOIN events e ON e.msg_id=m.id "
                    "WHERE m.state='sending' AND m.attempts=1 AND e.text='sending, attempt 1'",
                    -1, &q, nullptr) == SQLITE_OK);
                CHECK(sqlite3_step(q) == SQLITE_ROW);
                observed = sqlite3_column_int(q, 0) == 1;
                sqlite3_finalize(q);
                hold(true);
                return false;
            }
        };
        const auto path = (dir / "dispatch.db").string();
        LoopbackModem peer;
        auto modem = std::make_unique<Refusing>();
        auto* gate = modem.get();
        LoopbackModem::connect(*gate, peer);
        auto cfg = on_mars_link(CoreConfig{"A", path, 3, 1, true});
        cfg.instant_loopback = true;
        Core sender(cfg, std::move(modem));
        sender.set_services(test_services());
        CHECK(sqlite3_open_v2(path.c_str(), &gate->reader, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        start_released(sender);
        std::string error;
        auto id = sender.submit("B", 'R', "REFUSAL", &error, SendOpts::in("mars"));
        CHECK(!id.empty());
        CHECK(wait_for([&] { return gate->observed && state_of(sender, id) == "queued"; }));
        auto msg = sender.get(id);
        CHECK(msg && msg->attempts == 1 && msg->sends == 0 && msg->next_try_at > 0);
        CHECK(msg->last_error == "modem would not start the send");
        sender.stop();
        sqlite3_close(gate->reader);
    }

    // Reproduce an operator receipt racing with the instant modem's TX callback.
    // Let the peer's ACK through first and release the completion explicitly.
    {
        struct Deferred : LoopbackModem {
            std::function<void(bool, const std::string&)> finish;
            std::atomic<bool> pending{false};
            void start(Callbacks cb) override {
                finish = cb.on_tx_done;
                cb.on_tx_done = [this](bool ok, const std::string&) { pending = ok; };
                LoopbackModem::start(std::move(cb));
            }
        };
        auto ma = std::make_unique<Deferred>();
        auto mb = std::make_unique<LoopbackModem>(0);
        auto* gate = ma.get();
        LoopbackModem::connect(*ma, *mb);
        auto ca = on_mars_link(CoreConfig{"A", (dir / "early-a.db").string(), 3, 1, true});
        auto cb = on_mars_link(CoreConfig{"B", (dir / "early-b.db").string(), 3, 1, true});
        ca.instant_loopback = cb.instant_loopback = true;
        Core a(ca, std::move(ma)), b(cb, std::move(mb));
        a.set_services(test_services());
        b.set_services(test_services());
        start_released(a);
        start_released(b);
        std::string error;
        // Partial frames stay private until complete. A bad header still
        // increments the published counter and the next valid frame recovers.
        gate->play(std::string(1, char(1)) + "BAD");
        CHECK(b.status().frames_dropped == 0);
        gate->play("\n");
        CHECK(b.status().frames_dropped == 1);
        auto id = a.submit("B", 'R', "EARLY ACK", &error, SendOpts::in("mars"));
        CHECK(!id.empty());
        CHECK(wait_for([&] { return gate->pending && state_of(a, id) == "acked"; }));
        CHECK(a.get(id)->sends == 1);
        gate->finish(true, "");
        CHECK(state_of(a, id) == "acked" && a.get(id)->sends == 1);
        a.stop();
        b.stop();
    }


    // Queue order: precedence first, then age; restart puts "sending" back.
    {
        std::string db = (dir / "order.db").string();
        {
            Store s(db);
            auto add = [&](const std::string& id, char p, int64_t t) {
                Message m;
                m.id = id;
                m.direction = "out";
                m.src = "A";
                m.dst = "B";
                m.prec = p;
                m.body = id;
                m.state = "queued";
                m.created_at = m.updated_at = t;
                s.insert(m);
            };
            add("A-1", 'R', 100);
            add("A-2", 'P', 200);
            add("A-3", 'Z', 300);
            add("A-4", 'R', 50);
            auto n = s.next_to_send(1000);
            CHECK(n && n->id == "A-3");
            s.mark_sending("A-3");
            n = s.next_to_send(1000);
            CHECK(n && n->id == "A-2");
            s.set_state("A-2", "sent");
            n = s.next_to_send(1000);
            CHECK(n && n->id == "A-4");
            s.schedule_retry("A-4", 2000, "test");
            n = s.next_to_send(1000);
            CHECK(n && n->id == "A-1");
            CHECK(s.next_seq() == 1);
            CHECK(s.next_seq() == 2);
        }
        Store s(db);  // reopen, as after a power cut
        CHECK(s.requeue_interrupted() == 1);
        auto n = s.next_to_send(1000);
        CHECK(n && n->id == "A-3");
        CHECK(s.next_seq() == 3);
    }

    // Two cores, back to back.
    {
        auto ma = std::make_unique<LoopbackModem>(0);
        auto mb = std::make_unique<LoopbackModem>(0);
        LoopbackModem* pa = ma.get();
        LoopbackModem::connect(*ma, *mb);
        Core a(on_mars_link(CoreConfig{"A", (dir / "a.db").string(), 3, 1, true}), std::move(ma));
        a.set_services(test_services());
        Core b(on_mars_link(CoreConfig{"B", (dir / "b.db").string(), 3, 1, true}), std::move(mb));
        b.set_services(test_services());
        start_released(a);
        start_released(b);

        std::string err;
        CHECK(a.submit("A", 'R', "to self", &err, SendOpts::in("mars")).empty());
        CHECK(a.submit("B", 'X', "bad prec", &err, SendOpts::in("mars")).empty());
        CHECK(a.submit("B", 'R', "", &err, SendOpts::in("mars")).empty());
        CHECK(a.submit("b", 'R', "lower case", &err, SendOpts::in("mars")).empty());

        // Out and back: A sends, B receives and acks, A sees the ack.
        std::string id = a.submit("B", 'R', "HELLO B THIS IS A", &err, SendOpts::in("mars"));
        CHECK(!id.empty());
        CHECK(wait_for([&] { return state_of(a, id) == "acked"; }));
        auto rx = b.get(id);
        CHECK(rx && rx->direction == "in" && rx->body == "HELLO B THIS IS A" && rx->src == "A");

        // And the other way.
        std::string back = b.submit("A", 'P', "ROGER A", &err, SendOpts::in("mars"));
        CHECK(wait_for([&] { return state_of(b, back) == "acked"; }));
        CHECK(a.get(back) && a.get(back)->body == "ROGER A");

        // A modem failure is retried, then the message still goes.
        pa->fail_next_sends(1);
        std::string retry = a.submit("B", 'R', "AFTER ONE FAILURE", &err, SendOpts::in("mars"));
        CHECK(wait_for([&] { return state_of(a, retry) == "acked"; }));
        CHECK(a.get(retry) && a.get(retry)->attempts == 2);
        // The delay the core chose, as it said it: a slow disk does not change it.
        bool said = false;
        for (auto& e : a.events(0, 1000))
            said = said || (e.msg_id == retry && e.text.find("retry in 1 s") != std::string::npos);
        CHECK(said);

        // Too many failures marks it failed.
        pa->fail_next_sends(10);
        std::string dead = a.submit("B", 'R', "NEVER ARRIVES", &err, SendOpts::in("mars"));
        CHECK(wait_for([&] { return state_of(a, dead) == "failed"; }));
        pa->fail_next_sends(0);

        // A damaged frame is dropped; nothing is stored at B, A stays "sent".
        pa->corrupt_next_deliveries(1);
        std::string hit = a.submit("B", 'R', "DAMAGED ON THE WAY", &err, SendOpts::in("mars"));
        CHECK(wait_for([&] { return state_of(a, hit) == "sent"; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(!b.get(hit));
        CHECK(b.status().frames_dropped >= 1);

        // FLASH jumps the queue: queue two ROUTINE and one FLASH while the
        // modem is held, then check the FLASH reached B first.
        pa->hold(true);
        std::string r1 = a.submit("B", 'R', "ROUTINE 1", &err, SendOpts::in("mars"));
        std::string r2 = a.submit("B", 'R', "ROUTINE 2", &err, SendOpts::in("mars"));
        std::string z = a.submit("B", 'Z', "FLASH", &err, SendOpts::in("mars"));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(state_of(a, z) == "queued");
        pa->hold(false);
        CHECK(wait_for([&] {
            return state_of(a, r1) == "acked" && state_of(a, r2) == "acked" && state_of(a, z) == "acked";
        }));
        std::vector<std::string> order;  // B's store lists newest first
        for (auto& m : b.list(3)) order.push_back(m.id);
        CHECK(order.size() == 3 && order[0] == r2 && order[1] == r1 && order[2] == z);

        // Local API.
        std::string s = ApiServer::handle(a, R"({"cmd":"status"})");
        CHECK(s.find("\"station\":\"A\"") != std::string::npos);
        std::string sent = ApiServer::handle(a, R"({"cmd":"send","service":"mars","to":"B","prec":"O","body":"VIA API"})");
        CHECK(sent.find("\"ok\":true") != std::string::npos);
        CHECK(ApiServer::handle(a, R"({"cmd":"nope"})").find("\"ok\":false") != std::string::npos);
        CHECK(ApiServer::handle(a, R"({"cmd":"send","service":"mars","to":"B","prec":"Q","body":"x"})").find("\"ok\":false") !=
              std::string::npos);
        CHECK(ApiServer::handle(a, R"({"cmd":"list","limit":3})").find("\"messages\":[") != std::string::npos);

        a.stop();
        b.stop();
    }

    // A store locked past its wait: what throws is said, the call fails, and
    // the core goes on. Before, the throw ended the process.
    {
        auto mc = std::make_unique<LoopbackModem>(0);
        auto md = std::make_unique<LoopbackModem>(0);
        LoopbackModem::connect(*mc, *md);
        const std::string cdb = (dir / "c.db").string();
        Core c(on_mars_link(CoreConfig{"C", cdb, 3, 1, true}), std::move(mc));
        c.set_services(test_services());
        CoreConfig dc = on_mars_link(CoreConfig{"D", (dir / "d.db").string(), 3, 1, true});
        dc.ack_timeout_s = 2;  // goes again once C's store is free
        Core d(dc, std::move(md));
        d.set_services(test_services());
        start_released(c);
        start_released(d);
        sqlite3* other = nullptr;
        CHECK(sqlite3_open(cdb.c_str(), &other) == SQLITE_OK);
        CHECK(sqlite3_exec(other, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
        // Heard while locked: the receive thread's write throws.
        std::string e;
        const std::string id = d.submit("C", 'R', "HEARD WHILE LOCKED", &e, SendOpts::in("mars"));
        CHECK(!id.empty());
        // An API call while locked: refused, not thrown.
        std::string r = ApiServer::handle(c, R"({"cmd":"send","service":"mars","to":"D","prec":"R","body":"LOCKED"})");
        CHECK(r.find("\"ok\":false") != std::string::npos && r.find("not done") != std::string::npos);
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));  // the loop's tick meets the lock too
        CHECK(sqlite3_exec(other, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(other);
        // Still running: the traffic lands once the store is free, both ways.
        CHECK(wait_for([&] { return state_of(d, id) == "acked"; }));
        r = ApiServer::handle(c, R"({"cmd":"send","service":"mars","to":"D","prec":"R","body":"AFTER THE LOCK"})");
        CHECK(r.find("\"ok\":true") != std::string::npos);
        c.stop();
        d.stop();
    }

    fs::remove_all(dir);
    return check::report("test_core");
}
