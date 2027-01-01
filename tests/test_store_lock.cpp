// Another connection holds the database lock for longer than the core's old
// waits (mARScom-network #27). Nothing here depends on how fast the computer
// is: the lock is held until the test lets it go.
#include "../src/api_server.h"
#include "../src/core.h"
#include "../src/frame.h"
#include "../src/gale_key.h"
#include "../src/greybeard_modem.h"
#include "../src/sha256.h"
#include "../src/ops.h"
#include "../src/parts.h"
#include "../src/station.h"
#include "check.h"
#include "emcon_release.h"
#include "services_fixture.h"

#include <sqlite3.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

using namespace pna;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

void nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// A generous limit: it only ends a test that would otherwise hang.
template <class F>
bool wait_for(F cond, int ms = 60000) {
    const auto until = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < until) {
        if (cond()) return true;
        nap(10);
    }
    return cond();
}

long ms_since(Clock::time_point t) {
    return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count());
}

// The other connection: holds the write lock until release().
struct Lock {
    sqlite3* db = nullptr;
    explicit Lock(const std::string& path) {
        CHECK(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 60000);
        CHECK(sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    void release() {
        if (db) {
            sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
            sqlite3_close(db);
            db = nullptr;
        }
    }
    ~Lock() { release(); }
};

int count_of(const std::string& path, const std::string& sql) {
    sqlite3* db = nullptr;
    sqlite3_stmt* s = nullptr;
    int n = -1;
    sqlite3_open(path.c_str(), &db);
    sqlite3_busy_timeout(db, 60000);
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
        n = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
    sqlite3_close(db);
    return n;
}

// gale-key's control socket: answers ok, and keeps every line asked.
struct Controller {
    fs::path path;
    int fd = -1;
    std::atomic<bool> run{true};
    std::mutex mu;
    std::vector<std::string> asked;
    std::thread thread;
    explicit Controller(const fs::path& p) : path(p) {
        fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, p.c_str(), sizeof a.sun_path - 1);
        CHECK(p.string().size() < sizeof a.sun_path);
        CHECK(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        CHECK(::listen(fd, 8) == 0);
        thread = std::thread([this] { serve(); });
    }
    ~Controller() {
        run = false;
        thread.join();
        ::close(fd);
    }
    void serve() {
        while (run) {
            fd_set r;
            FD_ZERO(&r);
            FD_SET(fd, &r);
            timeval tv{0, 20000};
            if (::select(fd + 1, &r, nullptr, nullptr, &tv) <= 0) continue;
            const int c = ::accept(fd, nullptr, nullptr);
            if (c < 0) continue;
            std::string line;
            char buf[4096];
            while (line.find('\n') == std::string::npos) {
                const ssize_t k = ::recv(c, buf, sizeof buf, 0);
                if (k <= 0) break;
                line.append(buf, static_cast<size_t>(k));
            }
            {
                std::lock_guard<std::mutex> g(mu);
                asked.push_back(line);
            }
            const std::string reply = "{\"ok\":true}\n";
            (void)::send(c, reply.data(), reply.size(), MSG_NOSIGNAL);
            ::close(c);
        }
    }
    int revokes() {
        std::lock_guard<std::mutex> g(mu);
        int n = 0;
        for (auto& l : asked)
            if (l.find("\"revoke\"") != std::string::npos) ++n;
        return n;
    }
};

// A modem that keeps what it is given to send; on_send runs inside send().
struct Quiet : ModemDriver {
    Callbacks cb;
    std::function<void(const std::string&)> on_send;
    std::atomic<int> sends{0};
    void start(Callbacks c) override { cb = c; }
    void stop() override {}
    bool ready() const override { return true; }
    bool busy() const override { return false; }
    bool send(const std::string& bytes) override {
        if (on_send) on_send(bytes);
        ++sends;
        return true;
    }
    std::string describe() const override { return "quiet"; }
};

fs::path work_dir(const char* name) {
    const fs::path d = fs::current_path() / ("store_lock." + std::to_string(::getpid())) / name;
    fs::remove_all(d);
    fs::create_directories(d);
    return d;
}

// EMCON on while the lock is held: the revoke goes out and the order returns.
void emcon_under_a_lock() {
    const fs::path dir = work_dir("emcon");
    const std::string db = (dir / "A.db").string();
    // A short name: a socket's path has 108 bytes.
    const fs::path sock = fs::path("store_lock." + std::to_string(::getpid()) + ".sock");
    fs::remove(sock);
    Controller controller(sock);
    CoreConfig cc{"A", db, 3, 1, true};
    Core core(cc, std::make_unique<Quiet>());
    core.set_services(test_services());
    core.set_ops(std::make_shared<Ops>("A", db));
    core.set_gale_key(std::make_shared<GaleKey>(std::make_shared<GaleKeySocket>(sock.string(), 2000),
                                                (dir / "out").string()));
    core.start();
    release_emcon(core);
    nap(300);
    const int before = controller.revokes();
    const int logged = count_of(db, "SELECT COUNT(*) FROM events WHERE text LIKE 'EMCON on:%'");

    // The order as a screen gives it: the reply says ok.
    const auto order_emcon = [&] {
        const std::string reply = ApiServer::handle(core, "{\"cmd\":\"emcon\",\"on\":\"Y\"}");
        const bool fine = reply.find("\"ok\":true") != std::string::npos &&
                          reply.find("\"emcon\":true") != std::string::npos;
        if (!fine) std::cout << "reply: " << reply << "\n";
        return fine;
    };

    Lock lock(db);
    std::atomic<bool> done{false}, threw{false};
    const auto t0 = Clock::now();
    std::thread order([&] {
        try {
            CHECK(order_emcon());
        } catch (const std::exception& e) {
            threw = true;
            std::cout << "emcon_on threw: " << e.what() << "\n";
        }
        done = true;
    });
    // As gale-key asks while it keys (every second, 0.5 s to answer).
    CHECK(wait_for([&] { return core.emcon(); }));
    std::cout << "EMCON told " << ms_since(t0) << " ms after the order\n";
    CHECK(wait_for([&] { return done.load(); }));
    std::cout << "the order was answered after " << ms_since(t0) << " ms, lock still held\n";
    order.join();
    CHECK(!threw);
    CHECK(controller.revokes() == before + 1);

    // The order again while it is on already: the revoke goes out again.
    try {
        CHECK(order_emcon());
    } catch (const std::exception& e) {
        std::cout << "the second order threw: " << e.what() << "\n";
        CHECK(!threw.exchange(true));
    }
    CHECK(controller.revokes() == before + 2);
    CHECK(core.emcon());

    lock.release();
    // Then the flag and the log line are written, once.
    CHECK(wait_for([&] {
        return count_of(db, "SELECT COUNT(*) FROM events WHERE text LIKE 'EMCON on:%'") == logged + 1;
    }));
    std::cout << "revokes sent for two orders: " << controller.revokes() - before << "\n";
    core.stop();
    fs::remove(sock);
}

// A capture read while the lock is held counts as taken only once the message
// is stored, and is stored once, also after a restart.
void capture_under_a_lock() {
    const fs::path dir = work_dir("capture");
    fs::create_directories(dir / "cap");
    const std::string db = (dir / "A.db").string();
    GreybeardConfig g;
    g.mode = "600S";
    g.captures_dir = (dir / "cap").string();
    g.work_dir = (dir / "work").string();
    g.outbox_dir = (dir / "out").string();
    g.state_file = (dir / "seen.txt").string();
    g.poll_ms = 50;
    g.settle_ms = 100;
    const std::string listing = "20990101T000000Z.modems.json";
    const auto seen = [&] {
        std::ifstream f(g.state_file);
        for (std::string line; std::getline(f, line);)
            if (line.find(listing) != std::string::npos) return true;
        return false;
    };
    const auto rows = [&] { return count_of(db, "SELECT COUNT(*) FROM messages WHERE id = 'B-1'"); };
    const auto decodes = [&] { return count_of(db, "SELECT COUNT(*) FROM messages WHERE id LIKE 'DEC-%'"); };
    const std::string bytes = encode(Frame{FrameType::Msg, "B-1", "B", "A", 'R', "HELD BY A LOCK"});
    CoreConfig cc{"A", db, 3, 1, true};
    {
        Core core(cc, std::make_unique<GreybeardModem>(g));
        core.set_services(test_services());
        core.start();
        release_emcon(core);
        Lock lock(db);
        std::ofstream(dir / "cap" / "20990101T000000Z.m110a.0.bin", std::ios::binary) << bytes;
        std::ofstream(dir / "cap" / listing)
            << "{\"service\":\"mars\",\"files\":[{\"file\":\"20990101T000000Z.m110a.0.bin\",\"bytes\":" << bytes.size()
            << ",\"sha256\":\"" << sha256_hex(bytes) << "\"}]}";
        // Longer than the old limits: two statements of 2 s each.
        nap(7000);
        CHECK(!seen());
        lock.release();
        const bool ok = wait_for([&] { return rows() == 1 && decodes() == 1; }, 20000);
        std::cout << "capture listing: " << (ok ? "stored later" : "LOST") << "\n";
        CHECK(ok);
        CHECK(wait_for(seen));
        core.stop();
    }
    Core again(cc, std::make_unique<GreybeardModem>(g));
    again.set_services(test_services());
    again.start();
    nap(1000);
    CHECK(rows() == 1);
    CHECK(decodes() == 1);
    again.stop();
}

// Longer than the old limits of every path (two statements of 2 s each).
constexpr int kOldLimitsMs = 7000;

// One core with a quiet modem, out of EMCON.
struct Station {
    fs::path dir;
    std::string db;
    Quiet* modem = nullptr;
    std::unique_ptr<Core> core;
    explicit Station(const char* name) : dir(work_dir(name)), db((dir / "A.db").string()) {
        auto m = std::make_unique<Quiet>();
        modem = m.get();
        core = std::make_unique<Core>(CoreConfig{"A", db, 3, 1, true}, std::move(m));
        core->set_services(test_services());
        core->set_ops(std::make_shared<Ops>("A", db));
        core->start();
        release_emcon(*core);
    }
    ~Station() { core->stop(); }
    std::string state(const std::string& id) {
        const auto m = core->get(id);
        return m ? m->state : std::string("absent");
    }
    std::string submit(const std::string& channel = "") {
        std::string err;
        const std::string id = core->submit("B", 'R', "OUT UNDER A LOCK", &err, SendOpts::in("mars", channel));
        if (id.empty()) std::cout << "submit: " << err << "\n";
        CHECK(!id.empty());
        CHECK(wait_for([&] { return modem->sends.load() == 1; }));
        return id;
    }
};

const std::string kIn = encode(Frame{FrameType::Msg, "B-1", "B", "A", 'R', "IN UNDER A LOCK"});

// A live burst, as Core::sis_in hands it on: the decode, then its bytes.
void live(Quiet& modem) {
    ModemDecode d;
    d.bytes = kIn;
    d.source = "test";
    d.service = "mars";
    d.live = true;
    modem.cb.on_decode(d);
    modem.cb.on_rx(kIn);
}

// What f does while another connection holds the lock for longer than the old
// limits: it is stored once the lock is gone.
template <class F, class S>
void held(Station& st, const char* what, F f, S stored) {
    Lock lock(st.db);
    std::thread t(f);
    nap(kOldLimitsMs);
    lock.release();
    t.join();
    const bool ok = wait_for(stored, 20000);
    std::cout << what << ": " << (ok ? "stored later" : "LOST") << "\n";
    CHECK(ok);
}

void live_reception() {
    Station st("live");
    held(st, "live reception", [&] { live(*st.modem); }, [&] {
        return st.state("B-1") == "received" && st.modem->sends == 1 &&
               count_of(st.db, "SELECT COUNT(*) FROM messages WHERE id LIKE 'DEC-%'") == 1;
    });
}

void send_done_and_ack() {
    Station st("ack");
    const std::string id = st.submit();
    held(st, "send done of a message", [&] { st.modem->cb.on_tx_done(true, ""); },
         [&] { return st.state(id) == "sent"; });
    const std::string ack = encode(Frame{FrameType::Ack, id, "B", "A", 'R', ""});
    held(st, "acknowledgement received", [&] { st.modem->cb.on_rx(ack); }, [&] { return st.state(id) == "acked"; });
}

void send_done_of_our_ack() {
    Station st("ourack");
    live(*st.modem);
    CHECK(wait_for([&] { return st.modem->sends == 1; }));
    st.modem->cb.on_tx_written("ack.wav");
    held(st, "send done of our ack", [&] { st.modem->cb.on_tx_done(true, ""); },
         [&] { return st.core->answer_bursts() == 1; });
}

// A log line and an operator's command while the lock is held.
void line_and_command() {
    Station st("line");
    Lock lock(st.db);
    st.core->note("a line under a lock");
    std::string err, why;
    try {
        st.core->submit("B", 'R', "NOT DONE", &err, SendOpts::in("mars", ""));
    } catch (const std::exception& e) {
        why = e.what();
    }
    std::cout << "an operator's command: " << (why.empty() ? "no error" : why) << "\n";
    CHECK(why.find("nothing was done") != std::string::npos);
    lock.release();
    const bool ok = wait_for(
        [&] { return count_of(st.db, "SELECT COUNT(*) FROM events WHERE text = 'a line under a lock'") == 1; }, 20000);
    std::cout << "event log: " << (ok ? "stored later" : "LOST") << "\n";
    CHECK(ok);
    nap(500);
    CHECK(count_of(st.db, "SELECT COUNT(*) FROM messages WHERE body = 'NOT DONE'") == 0);
}

// Status and EMCON answer while received traffic waits for the lock, and a
// stop ends the wait.
void nothing_waits_behind_traffic() {
    auto st = std::make_unique<Station>("behind");
    Lock lock(st->db);
    std::atomic<bool> in{false}, done{false};
    std::thread t([&] {
        in = true;
        live(*st->modem);
    });
    CHECK(wait_for([&] { return in.load(); }));
    nap(500);
    std::thread order([&] {
        CHECK(st->core->status().station == "A");
        try {
            st->core->emcon_on();
        } catch (const std::exception& e) {
            CHECK(!"EMCON on threw");
        }
        CHECK(st->core->emcon());
        done = true;
    });
    CHECK(wait_for([&] { return done.load(); }, 30000));
    order.join();
    st->core->stop();  // ends the item's wait, the lock still held
    t.join();
    lock.release();
}

// Nothing leaves the core before what it belongs to is committed.
void committed_then_sent() {
    Station st("order");
    std::atomic<int> checked{0};
    st.modem->on_send = [&](const std::string&) {
        sqlite3* db = nullptr;
        sqlite3_open(st.db.c_str(), &db);
        // Free: the core holds no transaction while it hands bytes over.
        CHECK(sqlite3_exec(db, "BEGIN IMMEDIATE; COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(db);
        ++checked;
    };
    // A made-up channel of the plan: a written burst names one.
    CHECK(ApiServer::handle(*st.core, "{\"cmd\":\"channel_put\",\"name\":\"P1\",\"frequency\":\"5000\",\"service\":\"mars\"}")
              .find("\"ok\":true") != std::string::npos);
    const std::string id = st.submit("P1");
    CHECK(checked == 1);
    st.modem->cb.on_tx_written("msg.wav");
    st.modem->cb.on_tx_done(true, "");
    CHECK(wait_for([&] { return st.state(id) == "written"; }));
    KeyItem item;
    std::string err;
    if (!st.core->key_item(id, "", item, &err)) std::cout << "key_item: " << err << "\n";
    CHECK(err.empty());
    {
        // A key order is answered at once while the lock is held: nothing is keyed.
        Lock lock(st.db);
        err.clear();
        CHECK(!st.core->claim_key(item, &err));
        CHECK(err.find("busy") != std::string::npos);
    }
    CHECK(st.core->claim_key(item, &err));
    // The claim is committed by the time the caller may key.
    CHECK(count_of(st.db, "SELECT COUNT(*) FROM messages WHERE id = '" + id + "' AND burst = 'msg.wav' AND key_asked = 1") == 1);
    // The ack of a received message leaves only after the message is stored.
    const int before = checked;
    st.modem->on_send = [&](const std::string&) {
        CHECK(count_of(st.db, "SELECT COUNT(*) FROM messages WHERE id = 'B-1'") == 1);
        ++checked;
    };
    live(*st.modem);
    CHECK(wait_for([&] { return checked.load() > before; }));
}

// The operator is told: traffic that waits, and a write that failed.
void operator_is_told() {
    Station st("told");
    const auto health = [&] { return ApiServer::handle(*st.core, "{\"cmd\":\"station_health\"}"); };
    const auto says = [&](const std::string& what) { return health().find(what) != std::string::npos; };
    CHECK(!says("message store"));
    Lock lock(st.db);
    std::thread t([&] { live(*st.modem); });
    CHECK(wait_for([&] { return says("message store: traffic waits to be written"); }));
    CHECK(says("\"state\":\"fault\""));
    lock.release();
    t.join();
    CHECK(wait_for([&] { return !says("message store"); }));
    CHECK(count_of(st.db, "SELECT COUNT(*) FROM events WHERE text LIKE 'message store: free again%'") >= 1);
    // A write the store refuses for another reason than a lock.
    sqlite3* db = nullptr;
    sqlite3_open(st.db.c_str(), &db);
    sqlite3_busy_timeout(db, 60000);
    CHECK(sqlite3_exec(db, "CREATE TRIGGER refuse BEFORE INSERT ON messages BEGIN SELECT RAISE(ABORT, 'refused'); END",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
    ModemDecode d;
    d.bytes = "A DECODE THE STORE REFUSES";
    d.source = "test";
    d.live = true;
    st.modem->cb.on_decode(d);
    const bool told = says("write(s) failed");
    std::cout << "a failed write: " << (told ? "shown" : "NOT SHOWN") << "\n";
    CHECK(told);
}

void run_sql(const std::string& path, const std::string& sql) {
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    sqlite3_busy_timeout(db, 60000);
    CHECK(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
}

// A release of EMCON that the store does not take leaves the station in EMCON:
// the write that fails, and the commit that fails (a full disk).
void release_that_is_not_stored() {
    const fs::path dir = work_dir("release");
    const std::string db = (dir / "A.db").string();
    auto m = std::make_unique<Quiet>();
    Quiet& modem = *m;
    Core core(CoreConfig{"A", db, 3, 1, true}, std::move(m));
    core.set_services(test_services());
    core.start();
    std::string err;
    CHECK(!core.submit("B", 'R', "WAITS FOR THE RELEASE", &err, SendOpts::in("mars", "")).empty());
    const auto question = [&] { return core.emcon_ask().prepare_id; };
    const auto yes = [&](const std::string& id) {
        return ApiServer::handle(core, "{\"cmd\":\"emcon\",\"on\":\"N\",\"prepare_id\":\"" + id +
                                           "\",\"confirm\":\"Y\"}");
    };
    const auto refused = [&](const char* what, const std::string& id, const std::string& reply) {
        const bool told = reply.find("EMCON stays on") != std::string::npos;
        std::cout << what << ": " << (core.emcon() ? "EMCON stays on" : "OUT OF EMCON")
                  << (told ? ", told" : "") << ": " << reply << "\n";
        CHECK(told);
        CHECK(core.emcon());
        nap(500);
        CHECK(modem.sends == 0);
        // A new period: the y that failed releases nothing later.
        CHECK(yes(id).find("\"released\":false") != std::string::npos);
        CHECK(core.emcon());
    };

    run_sql(db, "CREATE TRIGGER norel BEFORE INSERT ON meta WHEN NEW.key = 'flag:emcon' AND NEW.value = 0 "
                "BEGIN SELECT RAISE(ABORT, 'refused'); END");
    std::string id = question();
    std::string reply = yes(id);
    run_sql(db, "DROP TRIGGER norel");
    refused("a release whose write fails", id, reply);

    // Each failure on its own, from EMCON.
    core.emcon_on();

    // No file of this process grows: the statement runs, the commit fails.
    std::signal(SIGXFSZ, SIG_IGN);
    rlimit was{};
    getrlimit(RLIMIT_FSIZE, &was);
    id = question();
    const auto full_disk = [&](const std::function<void()>& f) {
        std::cout.flush();
        rlimit none{1, was.rlim_max};
        setrlimit(RLIMIT_FSIZE, &none);
        f();
        setrlimit(RLIMIT_FSIZE, &was);
        std::cout.clear();
    };
    full_disk([&] { reply = yes(id); });
    refused("a release whose commit fails", id, reply);

    // The same for any command: a commit that fails is an error, never "done".
    const std::string queued = core.queue(10).empty() ? std::string() : core.queue(10).front().id;
    bool failed = false;
    full_disk([&] {
        std::string why;
        try {
            core.hold(queued, &why);
        } catch (const std::exception&) {
            failed = true;
        }
    });
    CHECK(failed);
    CHECK(count_of(db, "SELECT COUNT(*) FROM messages WHERE state = 'held'") == 0);

    release_emcon(core);
    CHECK(wait_for([&] { return modem.sends == 1; }));
    core.stop();
}

GreybeardConfig capture_config(const fs::path& dir) {
    fs::create_directories(dir / "cap");
    GreybeardConfig g;
    g.mode = "600S";
    g.captures_dir = (dir / "cap").string();
    g.work_dir = (dir / "work").string();
    g.outbox_dir = (dir / "out").string();
    g.state_file = (dir / "seen.txt").string();
    g.poll_ms = 20;
    g.settle_ms = 100;
    g.retry_first_ms = 100;
    g.retry_max_ms = 400;
    return g;
}

// A listing of 110A payloads, the files first.
void write_listing(const fs::path& cap, const std::string& stamp, const std::vector<std::string>& payloads) {
    std::string files;
    for (size_t i = 0; i < payloads.size(); ++i) {
        const std::string name = stamp + ".m110a." + std::to_string(i) + ".bin";
        std::ofstream(cap / name, std::ios::binary) << payloads[i];
        files += std::string(i ? "," : "") + "{\"file\":\"" + name + "\",\"bytes\":" + std::to_string(payloads[i].size()) +
                 ",\"sha256\":\"" + sha256_hex(payloads[i]) + "\"}";
    }
    std::ofstream(cap / (stamp + ".modems.json")) << "{\"service\":\"mars\",\"files\":[" << files << "]}";
}

bool has_line(const std::string& file, const std::string& part) {
    std::ifstream f(file);
    for (std::string line; std::getline(f, line);)
        if (line.find(part) != std::string::npos) return true;
    return false;
}

// The modem alone: what was not stored comes again at a growing interval, what
// was stored does not, and another listing is not held up.
void retry_interval() {
    const fs::path dir = work_dir("interval");
    const GreybeardConfig g = capture_config(dir);
    std::mutex mu;
    std::map<std::string, std::vector<Clock::time_point>> given;
    std::string last;
    GreybeardModem modem(g);
    ModemDriver::Callbacks cb;
    cb.on_decode = [&](const ModemDecode& d) {
        std::lock_guard<std::mutex> lock(mu);
        last = d.bytes;
        given[d.bytes].push_back(Clock::now());
    };
    cb.stored = [&] {
        std::lock_guard<std::mutex> lock(mu);
        return last != "BAD";
    };
    const auto times = [&](const char* what) {
        std::lock_guard<std::mutex> lock(mu);
        return given[what];
    };
    modem.start(cb);
    write_listing(dir / "cap", "20990101T000000Z", {"GOOD", "BAD"});
    CHECK(wait_for([&] { return times("BAD").size() >= 2; }));
    write_listing(dir / "cap", "20990101T000100Z", {"LATER"});
    CHECK(wait_for([&] { return times("BAD").size() >= 5; }));
    CHECK(has_line(g.state_file, "20990101T000100Z"));
    CHECK(!has_line(g.state_file, "20990101T000000Z"));
    CHECK(modem.problems().size() == 1);
    modem.stop();
    const auto bad = times("BAD");
    const int least[] = {100, 200, 400, 400};
    for (size_t i = 0; i < 4 && i + 1 < bad.size(); ++i) {
        const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(bad[i + 1] - bad[i]).count();
        std::cout << "try " << i + 2 << " after " << gap << " ms\n";
        CHECK(gap >= least[i] - 1);
    }
    CHECK(times("GOOD").size() == 1);
    CHECK(times("LATER").size() == 1);
}

// With the core: one health line for a listing the store never takes, no ack
// sent again, and a new try after a restart.
void capture_never_stored() {
    const fs::path dir = work_dir("never");
    const std::string db = (dir / "A.db").string();
    const GreybeardConfig g = capture_config(dir);
    const std::string good = encode(Frame{FrameType::Msg, "G-1", "B", "A", 'R', "IS STORED"});
    const std::string bad = encode(Frame{FrameType::Msg, "N-1", "B", "A", 'R', "NEVER STORED"});
    const std::string other = encode(Frame{FrameType::Msg, "G-2", "B", "A", 'R', "ANOTHER LISTING"});
    const std::string listing = "20990101T000000Z.modems.json";
    const auto row = [&](const char* id) {
        return count_of(db, std::string("SELECT COUNT(*) FROM messages WHERE id = '") + id + "'");
    };
    const CoreConfig cc{"A", db, 3, 1, true};
    {
        Core core(cc, std::make_unique<GreybeardModem>(g));
        core.set_services(test_services());
        core.start();
        release_emcon(core);
        run_sql(db, "CREATE TRIGGER never BEFORE INSERT ON messages WHEN CAST(NEW.body AS TEXT) LIKE '%NEVER STORED%' "
                    "BEGIN SELECT RAISE(ABORT, 'refused'); END");
        write_listing(dir / "cap", "20990101T000000Z", {good, bad});
        write_listing(dir / "cap", "20990101T000100Z", {other});
        const auto health = [&] { return ApiServer::handle(core, "{\"cmd\":\"station_health\"}"); };
        CHECK(wait_for([&] { return row("G-1") == 1 && row("G-2") == 1; }));
        CHECK(wait_for([&] { return health().find(listing) != std::string::npos; }));
        nap(1500);  // several tries
        const std::string h = health();
        CHECK(h.find(listing) != std::string::npos);
        CHECK(h.find(listing) == h.rfind(listing));
        CHECK(h.find("write(s) failed") == std::string::npos);
        CHECK(!has_line(g.state_file, listing));
        CHECK(has_line(g.state_file, "20990101T000100Z"));
        CHECK(count_of(db, "SELECT COUNT(*) FROM events WHERE text LIKE 'duplicate from %'") == 0);
        std::cout << "a listing never stored: " << (h.find(listing) != std::string::npos ? "shown" : "NOT SHOWN") << "\n";
        core.stop();
    }
    run_sql(db, "DROP TRIGGER never");
    Core again(cc, std::make_unique<GreybeardModem>(g));
    again.set_services(test_services());
    again.start();
    CHECK(wait_for([&] { return row("N-1") == 1 && has_line(g.state_file, listing); }, 20000));
    CHECK(row("G-1") == 1);
    again.stop();
}

// The station book writes on its own connection while the core's turns read it.
// Neither may wait for the other with its own lock held: not one of 500 writes
// is refused, and no traffic is lost.
void book_writes_while_traffic_runs() {
    const fs::path dir = work_dir("book");
    const std::string db = (dir / "A.db").string();
    auto m = std::make_unique<Quiet>();
    Quiet& modem = *m;
    Core core(CoreConfig{"A", db, 3, 1, true}, std::move(m));
    core.set_services(test_services());
    auto ops = std::make_shared<Ops>("A", db);
    core.set_ops(ops);
    core.start();
    release_emcon(core);

    std::atomic<bool> stop{false};
    std::atomic<int> sent{0}, not_taken{0};
    std::thread traffic([&] {
        for (int i = 0; !stop; ++i) {
            ModemDecode d;
            d.bytes = encode(Frame{FrameType::Msg, "R-" + std::to_string(i), "B", "A", 'R', "WHILE THE BOOK IS WRITTEN"});
            d.live = true;
            modem.cb.on_decode(d);
            modem.cb.on_rx(d.bytes);
            std::string err;
            try {
                if (core.submit("B", 'R', "BUSY " + std::to_string(i), &err, SendOpts::in("mars", "")).empty()) ++not_taken;
            } catch (const std::exception&) {
                ++not_taken;
            }
            ++sent;
        }
    });
    CHECK(wait_for([&] { return sent > 0; }));
    int refused = 0;
    // At least 500 writes, and on while the traffic has not had its share.
    for (int i = 0; (i < 500 || sent < 50) && !refused; ++i) {
        BookEntry e;
        e.name = "STN" + std::to_string(i % 500);  // a call that the message rules take
        e.kind = "station";
        e.world = "mars";
        std::string why;
        try {
            if (!ops->book_put(e, &why)) ++refused;
        } catch (const std::exception& x) {
            why = x.what();
            ++refused;
        }
        nap(1);  // a gap, as between two commands of the screen
        if (refused) std::cout << "write " << i << " refused: " << why << "\n";
    }
    stop = true;
    traffic.join();
    std::cout << "book writes while traffic runs: " << refused << " refused, " << not_taken << " of " << sent
              << " messages not taken\n";
    CHECK(refused == 0);
    CHECK(not_taken == 0);
    CHECK(count_of(db, "SELECT COUNT(*) FROM events WHERE text LIKE '%write(s) failed%'") == 0);
    core.stop();
}

// An import of a large book holds the book and the write lock in one piece.
// Traffic waits for it, is stored after it, and is not starved; EMCON on is
// answered at any time.
void traffic_around_a_large_import() {
    const fs::path dir = work_dir("import");
    const std::string db = (dir / "A.db").string();
    auto m = std::make_unique<Quiet>();
    Quiet& modem = *m;
    Core core(CoreConfig{"A", db, 3, 1, true}, std::move(m));
    core.set_services(test_services());
    auto ops = std::make_shared<Ops>("A", db);
    core.set_ops(ops);
    core.start();
    release_emcon(core);

    std::string csv = "name,kind,service\n";
    for (int i = 0; i < 20000; ++i) csv += "STN" + std::to_string(i) + ",station,mars\n";

    std::atomic<bool> stop{false}, imported{false};
    std::atomic<int> sent{0};
    std::atomic<long> worst{0};
    std::thread traffic([&] {
        for (int i = 0; !stop; ++i) {
            ModemDecode d;
            d.bytes = encode(Frame{FrameType::Msg, "I-" + std::to_string(i), "B", "A", 'R', "DURING AN IMPORT"});
            d.live = true;
            const auto t = Clock::now();
            modem.cb.on_decode(d);
            modem.cb.on_rx(d.bytes);
            worst = std::max(worst.load(), ms_since(t));
            ++sent;
            nap(5);
        }
    });
    CHECK(wait_for([&] { return sent > 0; }));
    int rows = 0;
    long took = 0, emcon = 0;
    bool during = false;
    std::thread import([&] {
        const auto t = Clock::now();
        rows = ops->book_import(csv, "test", nullptr, nullptr, "mars");
        took = ms_since(t);
        imported = true;
    });
    nap(100);
    const auto t = Clock::now();
    core.emcon_on();
    emcon = ms_since(t);
    during = !imported;
    import.join();
    const int at_end = sent;
    CHECK(wait_for([&] { return sent >= at_end + 20; }));
    stop = true;
    traffic.join();
    std::cout << "an import of " << rows << " entries took " << took << " ms; EMCON on answered in " << emcon << " ms"
              << (during ? " during it" : " after it") << "; " << sent << " frames, the longest wait " << worst << " ms\n";
    CHECK(rows == 20000);
    CHECK(count_of(db, "SELECT COUNT(*) FROM messages WHERE id LIKE 'I-%'") == sent);
    core.stop();
}

// A link that gives bytes in pieces: a piece that completes nothing has nothing
// to store and takes no turn, so it does not wait for the database (nor cost a
// transaction each). The piece that completes the frame is stored.
void a_piece_with_nothing_to_store() {
    Station st("piece");
    const std::string whole = encode(Frame{FrameType::Msg, "P-1", "B", "A", 'R', "IN TWO PIECES"});
    const size_t half = whole.size() / 2;
    std::atomic<bool> done{false};
    std::thread t;
    {
        Lock lock(st.db);
        t = std::thread([&] {
            st.modem->cb.on_rx(whole.substr(0, half));
            done = true;
        });
        CHECK(wait_for([&] { return done.load(); }, 20000));
        std::cout << "a piece with nothing to store: " << (done ? "taken at once" : "WAITS") << "\n";
    }
    t.join();
    st.modem->cb.on_rx(whole.substr(half));
    CHECK(count_of(st.db, "SELECT COUNT(*) FROM messages WHERE id = 'P-1'") == 1);
}

// The other connection takes the lock in the middle of a request: right after
// the commit that gave out its k-th message id. It counts commits of the core's
// own connection, so no computer's speed is in it.
std::vector<sqlite3*> g_opened;
int opened(sqlite3* db, char**, const sqlite3_api_routines*) {
    g_opened.push_back(db);
    return SQLITE_OK;
}
struct Middle {
    std::string db;
    int at = 0;  // the message ids given out when the lock is taken; 0: not armed
    std::unique_ptr<Lock> lock;
    std::function<void()> instead;  // when set: done there, in place of the lock
    bool reached = false;
    int ids() const { return std::max(0, count_of(db, "SELECT value FROM meta WHERE key = 'seq'")); }
    static int commit(void* self, sqlite3*, const char*, int) {
        auto* m = static_cast<Middle*>(self);
        if (m->at && !m->reached && m->ids() >= m->at) {
            m->reached = true;
            if (m->instead) m->instead();
            else m->lock = std::make_unique<Lock>(m->db);
        }
        return SQLITE_OK;
    }
};

// A request that queues many messages is refused because the database is held
// in the middle of it (mARScom-network #30): none of its messages is stored,
// nothing of it goes on the air, no tape of it stays, and a second try queues
// each copy once.
void refused_in_the_middle() {
    const fs::path dir = work_dir("middle");
    Middle mid;
    mid.db = (dir / "A.db").string();
    auto radio = std::make_unique<Quiet>();
    Quiet* modem = radio.get();
    g_opened.clear();
    sqlite3_auto_extension(reinterpret_cast<void (*)()>(opened));
    CoreConfig config{"NCS-A", mid.db, 3, 1, true};
    // The amateur address, for the sections case; written before it is read.
    config.own_address_files["amateur"] = (dir / "amateur_address.txt").string();
    Core core(config, std::move(radio));
    sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(opened));
    CHECK(!g_opened.empty());
    for (auto* db : g_opened) sqlite3_wal_hook(db, Middle::commit, &mid);
    core.set_services(test_services());
    core.set_ops(std::make_shared<Ops>("NCS-A", mid.db));
    auto ring = std::make_shared<keys::Keyring>((dir / "A.keys").string());
    std::string err;
    CHECK(ring->load(&err));
    core.set_keyring(ring);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    auto me = std::make_shared<station::Identity>();
    CHECK(station::make_identity("NCS-A", now, *me, &err));
    core.set_identity(me, (dir / "A.id").string());
    core.start();  // in EMCON, so what is queued stays where it can be counted
    for (const char* call : {"STA-B", "STA-C", "STA-D"}) {
        station::Identity other;
        station::Card card;
        std::string what;
        CHECK(station::make_identity(call, now, other, &err));
        CHECK(core.add_card(station::format_card(other), "test", false, card, what, &err));
    }

    const std::string group = ApiServer::handle(core, "{\"cmd\":\"book_put\",\"world\":\"mars\",\"name\":\"GRP\","
                                                      "\"kind\":\"collective\",\"members\":\"STA-B,STA-C,STA-D\"}");
    CHECK(group.find("\"ok\":true") != std::string::npos);

    const auto out = [&] { return count_of(mid.db, "SELECT COUNT(*) FROM messages WHERE direction = 'out'"); };
    const auto twice = [&] {
        return count_of(mid.db, "SELECT COUNT(*) FROM (SELECT 1 FROM messages WHERE direction = 'out' "
                                "GROUP BY dst, body HAVING COUNT(*) > 1)");
    };
    const auto tapes = [&] {
        std::set<std::string> t;
        for (auto& k : ring->list()) t.insert(k.tape);
        return static_cast<int>(t.size());
    };
    struct Answer {
        bool ok = false;
        std::string error;
    };
    // The reply of one request, the lock taken after its k-th id (0: never).
    const auto ask = [&](const std::string& line, int k) {
        mid.at = k ? mid.ids() + k : 0;
        mid.reached = false;
        const auto t0 = Clock::now();
        const std::string reply = ApiServer::handle(core, line);
        const bool reached = mid.reached;
        mid.at = 0;
        mid.lock.reset();
        CHECK(reached == (k != 0));
        JsonValue v;
        CHECK(parse_json(reply, v));
        Answer a;
        a.ok = v.get("ok") && v.get("ok")->b;
        if (const JsonValue* e = v.get("error")) a.error = e->s;
        std::cout << "  " << (a.ok ? "ok" : "refused: " + a.error) << " (" << ms_since(t0) << " ms)";
        return a;
    };
    const auto told = [&](const std::string& what, int before) {
        std::cout << "; " << what << ": " << out() - before << " message(s) stored, " << tapes() << " tape(s), "
                  << twice() << " sent twice\n";
    };
    const auto refused = [](const Answer& a) {
        return !a.ok && a.error.find("nothing was done") != std::string::npos;
    };

    const std::string net_tape =
        "{\"cmd\":\"net_tape\",\"service\":\"mars\",\"net\":\"T\",\"members\":\"STA-B STA-C STA-D\",\"days\":\"31\",\"send\":\"Y\"}";
    Answer a = ask(net_tape, 4);
    told("net_tape", 0);
    CHECK(refused(a));
    CHECK(out() == 0);
    CHECK(tapes() == 0);
    // Nothing of it goes on the air when EMCON is released.
    release_emcon(core);
    nap(300);
    CHECK(modem->sends.load() == 0);
    core.emcon_on();

    int before = out();
    a = ask(net_tape, 0);
    told("net_tape again", before);
    const int total = out() - before;
    CHECK(a.ok);
    CHECK(total >= 6 && total % 3 == 0);
    CHECK(tapes() == 1);
    CHECK(twice() == 0);

    // Held at the last id: the request is whole or not there at all.
    before = out();
    const int had = tapes();
    a = ask(net_tape, total);
    told("net_tape, held at its end", before);
    CHECK(a.ok ? out() - before == total && tapes() == had + 1 : refused(a) && out() == before && tapes() == had);

    for (const std::string line :
         {std::string("{\"cmd\":\"bundle_send\",\"service\":\"mars\",\"directory_only\":\"Y\",\"to\":\"STA-B STA-C STA-D\"}"),
          std::string("{\"cmd\":\"send\",\"service\":\"mars\",\"to\":\"GRP\",\"body\":\"HELD IN THE MIDDLE\"}"),
          std::string("{\"cmd\":\"compose_send\",\"service\":\"mars\",\"template\":\"FREE_FORM\",\"procedure\":"
                      "\"ACP127_PLAINDRESS\",\"prec\":\"R\",\"routing\":\"STA-B\",\"to\":\"STA-B\","
                      "\"to_station\":\"GRP\",\"text\":\"HELD IN THE MIDDLE\"}")}) {
        before = out();
        a = ask(line, 2);
        told(line.substr(8, line.find('"', 8) - 8), before);
        CHECK(refused(a));
        CHECK(out() == before);
        const int left = out();
        a = ask(line, 0);
        told("second try", left);
        CHECK(a.ok && out() - before == 3);
    }

    // Parts sent again. What the queue knows of a request changes with its
    // messages or not at all.
    std::string tag;
    for (auto& m : core.list(100)) {
        parts::Head h;
        if (m.direction == "out" && m.dst == "STA-B" && parts::head(m.body, h) && h.kind == "TAPE") tag = h.tag;
    }
    CHECK(!tag.empty());
    before = out();
    const std::string resend = "{\"cmd\":\"parts_resend\",\"service\":\"mars\",\"to\":\"STA-B\",\"tag\":\"" + tag +
                               "\",\"parts\":\"1 2\"}";
    a = ask(resend, 1);
    told("parts_resend", before);
    CHECK(refused(a));
    CHECK(out() == before);

    for (int n : {1, 2}) {
        Store::PartAsk ask_;
        ask_.request_id = "REQ-1";
        ask_.part = n;
        ask_.station = "STA-B";
        ask_.kind = "TAPE";
        ask_.tag = tag;
        ask_.state = "waiting";
        ask_.asked = now;
        core.put_part_ask(ask_);
    }
    const auto waiting = [&] { return count_of(mid.db, "SELECT COUNT(*) FROM part_asks WHERE state = 'waiting'"); };
    CHECK(waiting() == 2);
    release_emcon(core);
    before = out();
    const std::string queue_send = "{\"cmd\":\"parts_queue_send\",\"service\":\"mars\"}";
    // Held at the second send: the first one's mark must not be written alone.
    a = ask(queue_send, 2);
    told("parts_queue_send", before);
    CHECK(refused(a));
    CHECK(out() == before);
    CHECK(waiting() == 2);
    a = ask(queue_send, 0);
    CHECK(a.ok && out() - before == 2 && waiting() == 0);
    std::cout << "\n";

    // A later message refused for another reason than a lock.
    core.emcon_on();
    const auto to_only = [&](const std::string& dst, int since) {
        return count_of(mid.db, "SELECT COUNT(*) FROM messages WHERE direction = 'out' AND dst <> '" + dst +
                                    "' AND rowid > " + std::to_string(since));
    };
    const auto last_row = [&] { return count_of(mid.db, "SELECT COALESCE(MAX(rowid), 0) FROM messages"); };
    const auto book_group = [&](const std::string& members) {
        const std::string r = ApiServer::handle(core, "{\"cmd\":\"book_put\",\"world\":\"mars\",\"name\":\"SELF\","
                                                      "\"kind\":\"collective\",\"members\":\"" + members + "\"}");
        CHECK(r.find("\"ok\":true") != std::string::npos);
    };
    // For its content: the group's last member is this station.
    book_group("STA-B,STA-C,NCS-A");
    const std::string to_self =
        "{\"cmd\":\"send\",\"service\":\"mars\",\"to\":\"SELF\",\"body\":\"REFUSED AT THE LAST\"}";
    before = out();
    a = ask(to_self, 0);
    told("group send, last refused", before);
    CHECK(!a.ok && a.error.find("this station") != std::string::npos);
    CHECK(out() == before);
    book_group("STA-B,STA-C");
    a = ask(to_self, 0);
    told("second try", before);
    CHECK(a.ok && out() - before == 2);
    CHECK(count_of(mid.db, "SELECT COUNT(DISTINCT dst) FROM messages WHERE CAST(body AS TEXT) = 'REFUSED AT THE LAST'") == 2);

    // Refused after the k-th message: the tables of the services are gone for
    // the rest of the call, so the core refuses what it has not yet taken.
    mid.instead = [&] { core.set_services(nullptr); };
    const auto restore = [&] { core.set_services(test_services()); };

    // Sections of one long message (208.e). The amateur table here says ACP as
    // written (module null), which cuts a long message into sections.
    const fs::path tables = dir / "services";
    fs::create_directories(tables);
    for (auto& e : fs::directory_iterator(test_services_dir())) {
        std::ifstream in(e.path());
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (e.path().filename() == "amateur.json") {
            const size_t at = text.find("\"messages\": {");
            CHECK(at != std::string::npos);
            if (at != std::string::npos) text.insert(text.find('{', at) + 1, "\"module\": null, ");
        }
        const fs::path to = tables / e.path().filename();
        std::ofstream(to) << text;
        fs::permissions(to, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read);
    }
    Services::Options options;
    options.require_root = false;
    std::vector<std::string> not_taken;
    const std::shared_ptr<const Services> paged = Services::load(tables.string(), options, &not_taken);
    CHECK(paged && not_taken.empty());
    core.set_services(paged);
    std::ofstream(dir / "amateur_address.txt") << "NCSA\n";
    std::string lines;
    for (int i = 0; i < 250; ++i) lines += "ALFA BRAVO CHARLIE DELTA ECHO FOXTROT\\n";
    for (const std::string cmd : {"send_acp127", "send_acp126"}) {
        const std::string head = cmd == "send_acp127"
                                     ? "\"routing\":\"RXAAAA\",\"originator_ri\":\"RXCCCC\",\"from\":\"NCS-A\",\"to\":\"STA-B\""
                                     : std::string("\"calls\":\"STAB\",\"station\":\"NCSA\"");
        const std::string line = "{\"cmd\":\"" + cmd + "\",\"service\":\"amateur\",\"to_station\":\"STA-B\"," + head +
                                 ",\"channel\":\"QXA\",\"text\":\"" + lines + "\"}";
        before = out();
        a = ask(line, 1);
        core.set_services(paged);
        told(cmd + ", a later section refused", before);
        CHECK(!a.ok && !a.error.empty());
        CHECK(out() == before);
        a = ask(line, 0);
        told("second try", before);
        CHECK(a.ok && out() - before >= 2);
    }
    restore();

    // send_in_parts, one station: the answer is per station, and says none.
    keys::Tape tape;
    CHECK(keys::make_tape("U", now - now % 86400, 31, 24, now, tape, &err));
    std::string tape_text;
    for (char c : keys::format_tape(tape)) tape_text += c == '\n' ? std::string("\\n") : std::string(1, c);
    const std::string seal =
        "{\"cmd\":\"tape_seal\",\"service\":\"mars\",\"to\":\"STA-B\",\"send\":\"Y\",\"text\":\"" + tape_text + "\"}";
    before = out();
    a = ask(seal, 1);
    restore();
    told("tape_seal, a later part refused", before);
    CHECK(a.ok);
    CHECK(out() == before);
    a = ask(seal, 0);
    told("second try", before);
    CHECK(a.ok && out() - before == 3);

    // Several stations: the one that is whole stays, the others get nothing.
    int since = last_row();
    before = out();
    a = ask(net_tape, 4);
    restore();
    told("net_tape, a later part refused", before);
    CHECK(a.ok && out() - before == 3 && to_only("STA-B", since) == 0);

    // A bundle of more than one part to each station.
    for (int i = 0; i < 120; ++i) {
        const std::string n = "STA-" + std::to_string(100 + i);
        CHECK(ApiServer::handle(core, "{\"cmd\":\"book_put\",\"world\":\"mars\",\"name\":\"" + n +
                                          "\",\"call\":\"" + n + "\",\"note\":\"practice member, made up\"}")
                  .find("\"ok\":true") != std::string::npos);
    }
    const std::string bundle =
        "{\"cmd\":\"bundle_send\",\"service\":\"mars\",\"directory_only\":\"Y\",\"to\":\"STA-B STA-C\"}";
    before = out();
    a = ask(bundle, 0);
    const int each = (out() - before) / 2;
    CHECK(a.ok && each >= 2);
    since = last_row();
    before = out();
    a = ask(bundle, each + 1);
    restore();
    told("bundle_send, a later part refused", before);
    CHECK(a.ok && out() - before == each && to_only("STA-B", since) == 0);
    mid.instead = nullptr;
    std::cout << "\n";
    core.stop();
}

}  // namespace

int main() {
    for (auto* test : {emcon_under_a_lock, capture_under_a_lock, live_reception, send_done_and_ack, send_done_of_our_ack, line_and_command, nothing_waits_behind_traffic, committed_then_sent, operator_is_told, release_that_is_not_stored,
                       retry_interval, capture_never_stored,
                       book_writes_while_traffic_runs,
                       traffic_around_a_large_import,
                       a_piece_with_nothing_to_store,
                       refused_in_the_middle}) {
        try {
            test();
        } catch (const std::exception& e) {
            std::cout << "a case threw: " << e.what() << "\n";
            CHECK(!"a case threw");
        }
    }
    fs::remove_all(fs::current_path() / ("store_lock." + std::to_string(::getpid())));
    return check::report("test_store_lock");
}
