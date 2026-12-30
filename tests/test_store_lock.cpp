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
#include "check.h"
#include "emcon_release.h"
#include "services_fixture.h"

#include <sqlite3.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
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

struct Quiet : ModemDriver {
    Callbacks cb;
    void start(Callbacks c) override { cb = c; }
    void stop() override {}
    bool ready() const override { return true; }
    bool busy() const override { return false; }
    bool send(const std::string&) override { return true; }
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
        CHECK(wait_for([&] { return rows() == 1 && decodes() == 1; }));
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

}  // namespace

int main() {
    emcon_under_a_lock();
    capture_under_a_lock();
    fs::remove_all(fs::current_path() / ("store_lock." + std::to_string(::getpid())));
    return check::report("test_store_lock");
}
