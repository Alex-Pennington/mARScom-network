// The core as the station controller's caller (gale_key.h; docs/api.md
// "Keying: the core asks the station controller"), against a fake controller
// on a Unix socket. The fake answers in the shape of greybeard-ale
// docs/station-controller.md (MIL-STD-188-141B D.4.2.8): prepare and key carry
// `message` and `control`; a key is accepted at once, and the result file
// BURST.key.json comes when the key is over, keyed or refused. The core never
// keys anything here. Every call and frequency is made up.
#include "../src/api_server.h"
#include "../src/bbs.h"
#include "../src/core.h"
#include "../src/frame.h"
#include "../src/gale_key.h"
#include "../src/greybeard_modem.h"
#include "../src/json.h"
#include "../src/keys.h"
#include "../src/ops.h"
#include "../src/sha256.h"
#include "../src/station.h"
#include "../src/tuner.h"
#include "check.h"
#include "services_fixture.h"

#include <sqlite3.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>

using namespace pna;
namespace fs = std::filesystem;

static const std::string kSrc = PNA_SOURCE_DIR;

// Every wait is for something that must happen, so its limit only ends a run
// that has failed. A slow computer gets far longer than `ms`; a fast one goes
// on as soon as the thing has happened.
static constexpr int kSlowMs = 3600000;
static bool wait_for(const std::function<bool()>& cond, int ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(ms, kSlowMs));
    while (std::chrono::steady_clock::now() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return cond();
}

static std::string str(const JsonValue& v, const char* k) {
    const JsonValue* x = v.is_object() ? v.get(k) : nullptr;
    return x && x->type == JsonValue::Type::String ? x->s : std::string();
}
static bool flag(const JsonValue& v, const char* k) {
    const JsonValue* x = v.is_object() ? v.get(k) : nullptr;
    return x && x->type == JsonValue::Type::Bool && x->b;
}
static JsonValue sub(const JsonValue& v, const char* k) {
    const JsonValue* x = v.is_object() ? v.get(k) : nullptr;
    return x && x->is_object() ? *x : JsonValue();
}
// A network message's two parts (D.4.2.8.3).
static std::string ctl(const JsonValue& req, const char* k) { return str(sub(req, "control"), k); }
static std::string wav_of(const JsonValue& req) { return str(sub(req, "message"), "wav"); }

// ---------------------------------------------------------------- the fake

struct FakeController {
    fs::path sock, outbox;
    std::string standing_service;  // when set, a standing prepare's summary names this service
    std::string refuse_prepare;    // when set, an air prepare is refused with this reason
    std::string refuse_key;        // when set, a key is not accepted, with this reason
    bool no_accepted_field = false;  // a key's ok reply without "accepted"
    std::atomic<int> key_ms{0};    // how long a key lasts before its result file comes
    std::atomic<bool> hold_result{false};  // ... and it does not come while this is set
    std::string radio, radio_service = "mars";  // where status says the radio is ("" none)
    int revoke_not_up = 0;                  // this many revokes are answered "gale-key did not answer"
    std::mutex mu;
    std::vector<JsonValue> got;              // every request, in order
    std::string reported_grants;            // explicit status fixture when set
    bool no_radio = false;                  // status says radio = none
    std::set<std::string> live, grants;      // tokens not yet spent; standing grants
    std::vector<std::string> issued;         // every token given out
    std::vector<std::thread> keys;           // keys still running
    int n = 0, fd = -1;
    std::thread th;
    std::atomic<bool> run{false};

    void start() {
        fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, sock.c_str(), sizeof a.sun_path - 1);
        ::unlink(sock.c_str());
        CHECK(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        CHECK(::listen(fd, 8) == 0);
        run = true;
        th = std::thread([this] { loop(); });
    }
    void stop() {
        if (!run.exchange(false)) return;
        th.join();
        ::close(fd);
        ::unlink(sock.c_str());
        std::vector<std::thread> k;
        {
            std::lock_guard<std::mutex> g(mu);
            k.swap(keys);
        }
        for (auto& t : k) t.join();
    }
    ~FakeController() { stop(); }

    void loop() {
        while (run) {
            fd_set r;
            FD_ZERO(&r);
            FD_SET(fd, &r);
            timeval tv{0, 50000};
            if (::select(fd + 1, &r, nullptr, nullptr, &tv) <= 0) continue;
            int c = ::accept(fd, nullptr, nullptr);
            if (c < 0) continue;
            std::string buf;
            char ch[4096];
            while (buf.find('\n') == std::string::npos) {
                ssize_t k = ::recv(c, ch, sizeof ch, 0);
                if (k <= 0) break;
                buf.append(ch, static_cast<size_t>(k));
            }
            JsonValue req;
            std::string rep = R"({"ok":false,"reason":"one JSON object on one line"})";
            if (buf.find('\n') != std::string::npos && parse_json(buf.substr(0, buf.find('\n')), req) && req.is_object())
                rep = answer(req);
            rep += "\n";
            ::send(c, rep.data(), rep.size(), MSG_NOSIGNAL);
            ::close(c);
        }
    }

    // The result file beside the burst: gale-key's, or the controller's refusal.
    void result(const std::string& wav, bool keyed, const std::string& why) {
        fs::path w(wav);
        if (w.parent_path() != fs::absolute(outbox).lexically_normal()) return;  // only bursts in the outbox
        const std::string burst = w.filename().string(), stem = w.stem().string();
        fs::path tmp = outbox / ("." + stem + ".key.json.tmp");
        {
            std::ofstream f(tmp);
            f << R"({"version":1,"burst":")" << burst << R"(","result":")" << (keyed ? "keyed" : "refused")
              << R"(","why":")" << why << R"(","at":"2099-01-01T00:00:00Z"})";
        }
        fs::rename(tmp, outbox / (stem + ".key.json"));
    }

    // Run as a request arrives, before it is answered; set while nothing is asked.
    std::function<void(const std::string& cmd)> on_cmd;

    std::string answer(const JsonValue& req) {
        if (on_cmd) on_cmd(str(req, "cmd"));
        std::lock_guard<std::mutex> g(mu);
        got.push_back(req);
        const std::string cmd = str(req, "cmd");
        if (cmd == "reply_size") {
            const JsonValue* size = req.get("size");
            CHECK(size && size->type == JsonValue::Type::Number && size->n >= 32 && size->n <= 70000);
            if (!size || size->type != JsonValue::Type::Number || !(size->n >= 32 && size->n <= 70000))
                return R"({"ok":false})";
            std::string reply = R"({"ok":true,"padding":")";
            reply.resize(static_cast<size_t>(size->n) - 2, 'x');
            return reply + R"("})";
        }
        if (cmd == "prepare") {
            const std::string kind = str(req, "kind");
            if (kind.rfind("standing:", 0) == 0) {
                const std::string mode = kind.substr(9);
                const std::string svc = standing_service.empty() ? str(req, "service") : standing_service;
                std::string tok = "TOK-SECRET-" + std::to_string(++n);
                live.insert(tok);
                issued.push_back(tok);
                return R"({"ok":true,"token":")" + tok + R"(","expires_s":120,"confirm":{"kind":"standing","mode":")" +
                       mode + R"(","service":")" + svc + R"("}})";
            }
            if (!refuse_prepare.empty()) return R"({"ok":false,"reason":")" + refuse_prepare + R"("})";
            std::string tok = "TOK-SECRET-" + std::to_string(++n);
            live.insert(tok);
            issued.push_back(tok);
            // A summary with more in it than the kiosk may see: a dial frequency
            // and a note naming one. The core passes neither on.
            return R"({"ok":true,"token":")" + tok + R"(","expires_s":120,"confirm":{"kind":"air","service":")" +
                   ctl(req, "service") + R"(","channel":")" + ctl(req, "channel") + R"(","control":")" +
                   ctl(req, "control") + R"(","id":false,"ptt":"rts","dial_hz":13579246,"note":"tuned to 13.579 MHz"}})";
        }
        if (cmd == "key") {
            if (!refuse_key.empty()) return R"({"ok":false,"accepted":false,"reason":")" + refuse_key + R"("})";
            const std::string wav = wav_of(req);
            bool good = false;
            std::string why;
            const JsonValue c = sub(req, "control");
            if (c.get("token")) {
                good = live.erase(str(c, "token")) == 1;
                if (!good) why = "the token is not one I gave, or it was used";
            } else if (c.get("standing")) {
                good = grants.count(str(c, "standing")) == 1;
                if (!good) why = "no standing grant for " + str(c, "standing");
            } else {
                why = "no operator confirmation";
            }
            // Accepted at once; the result follows when the key is over.
            const int ms = key_ms.load();
            keys.emplace_back([this, wav, good, why, ms] {
                if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                while (hold_result && run) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                result(wav, good, why);
            });
            if (no_accepted_field) return R"({"ok":true,"send":"K-)" + std::to_string(++n) + R"("})";
            return R"({"ok":true,"accepted":true,"send":"K-)" + std::to_string(++n) + R"(","waiting":""})";
        }
        if (cmd == "grant") {
            if (live.erase(str(req, "token")) != 1) return R"({"ok":false,"reason":"no operator confirmation"})";
            grants.insert(str(req, "mode"));
            return R"({"ok":true})";
        }
        if (cmd == "revoke") {
            if (revoke_not_up > 0) {
                --revoke_not_up;
                return R"x({"ok":false,"reason":"gale-key did not answer (FileNotFoundError)"})x";
            }
            if (str(req, "mode") == "all") grants.clear();
            else grants.erase(str(req, "mode"));
            return R"({"ok":true})";
        }
        if (cmd == "status") {
            std::string gs;
            for (auto& m : grants) gs += (gs.empty() ? "" : ",") + std::string("\"") + m + "\":\"mars\"";
            const std::string r = radio.empty() ? std::string(R"("radio":null)")
                                                : R"("radio":{"channel":")" + radio + R"(","service":")" +
                                                      radio_service +
                                                      R"(","since":"2099-01-01T00:00:00Z","source":"schedule"})";
            if (reported_grants.empty()) gs = "{" + gs + "}";
            else gs = reported_grants;
            return R"({"ok":true,)" + r + R"(,"key_cap":{"per_hour":6,"used":7,"resets_at":1797003660},"ready":true,"keyed":false,"ptt":"rts","grants":)" + gs +
                   (no_radio ? R"(,"no_radio":true)" : "") + R"(,"why_not":["channel P1 is 13.579 MHz"],"keyer":{"state":"answering","ready":true,"why_not":[]},"waiting":[{"send":"K-9","service":"mars","channel":"P1","priority":60,"why":"waiting for the slot on 13.579 MHz"}],"dial_hz":13579246})";
        }
        return R"({"ok":false,"reason":"unknown cmd"})";
    }

    int count(const std::string& cmd) {
        std::lock_guard<std::mutex> g(mu);
        int k = 0;
        for (auto& r : got)
            if (str(r, "cmd") == cmd) ++k;
        return k;
    }
    std::optional<JsonValue> last(const std::string& cmd) {
        std::lock_guard<std::mutex> g(mu);
        for (auto it = got.rbegin(); it != got.rend(); ++it)
            if (str(*it, "cmd") == cmd) return *it;
        return std::nullopt;
    }
    std::vector<std::string> tokens() {
        std::lock_guard<std::mutex> g(mu);
        return issued;
    }
    void set_radio(const std::string& label, const std::string& service) {
        std::lock_guard<std::mutex> g(mu);
        radio = label;
        radio_service = service;
    }
};

// A fake LDG tuner daemon (ldg-tuner/1): every call ok, each one counted.
struct FakeTuner : TunerLink {
    std::mutex mu;
    std::vector<std::string> sent;
    TunerReply call(const std::string& cmd, const std::string&, int) override {
        {
            std::lock_guard<std::mutex> g(mu);
            sent.push_back(cmd);
        }
        const std::string block = R"({"protocol":"ldg-tuner/1","contract_rev":2,"channel":{"ant_rx":1,"ant_tx":2}})";
        return parse_tuner_reply(R"({"protocol":"ldg-tuner/1","id":1,"ok":true,"cmd":")" + cmd +
                                 R"(","result":{},"tuner":)" + block + "}");
    }
    int count(const std::string& cmd) {
        std::lock_guard<std::mutex> g(mu);
        return static_cast<int>(std::count(sent.begin(), sent.end(), cmd));
    }
};

// ---------------------------------------------------------------- a station

static std::string call(Core& c, const std::vector<std::pair<std::string, std::string>>& kv) {
    JsonWriter w;
    w.begin_object();
    for (auto& [k, v] : kv) w.field(k, v);
    w.end_object();
    return ApiServer::handle(c, w.str());
}
static JsonValue parsed(const std::string& s) {
    JsonValue v;
    parse_json(s, v);
    return v;
}
static bool ok(const std::string& reply) { return flag(parsed(reply), "ok"); }

struct Station {
    fs::path dir;
    GreybeardConfig gc;
    std::unique_ptr<Core> core;
    std::shared_ptr<GaleKey> gk;
    std::shared_ptr<TunerKeying> tuner;
    std::atomic<double> now{1000.0};

    Station(const fs::path& d, const std::string& name, const fs::path& sock,
            std::shared_ptr<TunerLink> tuner_link = nullptr, int timeout_ms = 2000)
        : dir(d) {
        fs::create_directories(dir);
        gc.mode = "600S";
        gc.tx_cmd = {"python3", "-I", kSrc + "/tools/stub_gale_tx.py"};
        gc.captures_dir = (dir / "cap").string();
        gc.work_dir = (dir / "work").string();
        gc.outbox_dir = (dir / "outbox").string();
        gc.state_file = (dir / "seen.txt").string();
        gc.poll_ms = 50;
        for (auto* p : {&gc.captures_dir, &gc.work_dir, &gc.outbox_dir}) fs::create_directories(*p);
        CoreConfig cc{name, (dir / (name + ".db")).string(), 3, 1, true};
        cc.ack_timeout_s = 600;
        // This station's amateur address, from its own identity file (made up).
        std::ofstream(dir / "amateur-own.txt") << "QQ0QQ\n";
        cc.own_address_files["amateur"] = (dir / "amateur-own.txt").string();
        // A plan written before labels: P1's old frequency column stays, read only
        // for the tuner (the departure in docs/api.md). Made-up dial.
        {
            std::ofstream plan(dir / (name + ".channels"));
            plan << "PNA CHANNEL PLAN 1\nP1|5000000|USB|PRIMARY|card|1|1|mars|\n";
        }
        core = std::make_unique<Core>(cc, std::make_unique<GreybeardModem>(gc));
        core->set_services(test_services_with_amateur_key_policy(false, true));
        core->set_ops(std::make_shared<Ops>(name, cc.db_path));
        // The channel plan's labels, in their services (made-up dials).
        for (auto& [label, khz, svc] : std::vector<std::tuple<std::string, std::string, std::string>>{
                 {"P1", "5000", "mars"}, {"P2", "5300", "mars"}, {"P3", "5600", "mars"}, {"AMX", "15000", "amateur"}})
            CHECK(ok(call(*core, {{"cmd", "channel_put"}, {"name", label}, {"frequency", khz}, {"world", svc}})));
        TunerTiming t;
        t.idle_poll_ms = 20;
        t.post_first_ms = 10;
        t.post_max_ms = 40;
        t.key_end_wait_ms = 10000;
        tuner = std::make_shared<TunerKeying>(tuner_link, t);
        core->set_tuner(tuner);
        gk = std::make_shared<GaleKey>(std::make_shared<GaleKeySocket>(sock.string(), timeout_ms), gc.outbox_dir);
        gk->set_clock([this] { return now.load(); });
        core->set_gale_key(gk);
        start_released(*core);
    }
    ~Station() {
        bbs::stop(*core);
        core->stop();
    }

    // The controller reports the radio on this channel; the core reads it now.
    void set_channel(FakeController& f, const std::string& label, const std::string& service = "mars") {
        f.set_radio(label, service);
        gk->refresh_radio();
    }
    std::string state(const std::string& id) {
        auto m = core->get(id);
        return m ? m->state : std::string();
    }
    // Queues a message and waits for its burst to be written.
    std::string written(const std::string& to, const std::string& body, const std::string& service = "mars",
                        const std::string& channel = "") {
        std::string err;
        std::string id = core->submit(to, 'R', body, &err, SendOpts::in(service, channel));
        CHECK(!id.empty());
        if (id.empty()) std::cerr << "  not queued: " << err << "\n";
        CHECK(wait_for([&] { return state(id) == "written"; }, 10000));
        return id;
    }
    std::string events_text() {
        std::string all;
        for (auto& e : core->events(0, 5000)) all += e.text + "\n";
        return all;
    }
};

static bool no_secret(const std::string& text, FakeController& f) {
    for (auto& t : f.tokens())
        if (text.find(t) != std::string::npos) return false;
    return text.find("TOK-SECRET") == std::string::npos && text.find("token") == std::string::npos;
}
static bool no_frequency_in(const std::string& text) {
    return text.find("13579246") == std::string::npos && text.find("13.579") == std::string::npos &&
           text.find("dial_hz") == std::string::npos && text.find("MHz") == std::string::npos;
}
static bool has(const std::string& s, const std::string& p) { return s.find(p) != std::string::npos; }

// A message's log lines that contain `part`.
static std::vector<std::string> lines_of(Core& core, const std::string& msg_id, const std::string& part) {
    std::vector<std::string> out;
    for (auto& e : core.events(0, 100000))
        if (e.msg_id == msg_id && has(e.text, part)) out.push_back(e.text);
    return out;
}

// Another connection holds the store's write lock until release().
struct StoreLock {
    sqlite3* db = nullptr;
    explicit StoreLock(const fs::path& path) {
        CHECK(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 60000);
        CHECK(sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    void release() {
        if (!db) return;
        sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
        sqlite3_close(db);
        db = nullptr;
    }
    ~StoreLock() { release(); }
};

int main() {
    const fs::path base = fs::temp_directory_path() / ("pna-galekey-" + std::to_string(::getpid()));
    fs::remove_all(base);
    fs::create_directories(base);
    const fs::path sock = base / "control.sock";

    // ---- a core that starts again while its controller kept running ----
    {
        FakeController f;
        f.sock = sock;
        f.outbox = base / "again" / "outbox";
        f.start();
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.grants = {"machine", "ale"};
        }
        Station s(base / "again", "NCS-A", sock);
        // The grants of the core before are revoked at the start.
        CHECK(f.last("revoke") && str(*f.last("revoke"), "mode") == "all");
        s.core->emcon_on();
        CHECK(s.core->emcon_ask().automatic.empty());
        // A grant the controller still reports is named in the question, and
        // the y to the question before it does not release.
        const std::string before = s.core->emcon_ask().prepare_id;
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.reported_grants = R"([{"service":"mars","mode":"ale"}])";
        }
        s.gk->refresh_radio();
        EmconAsk now;
        CHECK(!s.core->release_emcon(before, &now) && s.core->emcon());
        CHECK(now.automatic.size() == 1 && now.automatic[0].mode == "ale" && now.automatic[0].source == "grant" &&
              now.automatic[0].service == "mars");
        f.stop();
    }

    // ---- a start of the computer: gale-key is not up when the core starts ----
    {
        FakeController f;
        f.sock = sock;
        f.outbox = base / "notup" / "outbox";
        f.start();
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.grants = {"ale"};
            f.revoke_not_up = 3;
        }
        Station s(base / "notup", "NCS-A", sock);
        // Asked again until gale-key answers; the last line says what is true.
        CHECK(wait_for([&] { return has(s.events_text(), "standing all OFF (the station started again); the controller revoked it"); }, 10000));
        CHECK(!has(s.events_text(), "did not answer"));
        {
            std::lock_guard<std::mutex> g(f.mu);
            CHECK(f.grants.empty() && f.revoke_not_up == 0);
        }
        f.stop();
    }

    // ---- a y waits a short time for the message store (mARScom-network #34) ----
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "busy-y", "NCS-B", sock, nullptr, 10000);
        f.outbox = s.gc.outbox_dir;
        f.start();
        s.set_channel(f, "P1");
        const fs::path db = s.dir / "NCS-B.db";
        auto nap = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
        auto prepare = [&](const std::string& msg) {
            const std::string id = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", msg}})), "prepare_id");
            CHECK(!id.empty());
            s.now = s.now + 2;
            return id;
        };
        auto yes = [&](const std::string& id) {
            return call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", id}, {"confirm", "Y"}});
        };
        auto error_of = [&](const std::string& rep) { return str(parsed(rep), "error"); };
        int keys = 0;
        // The log lines of a message that say its y waited.
        auto count_lines = [&](const std::string& msg) { return lines_of(*s.core, msg, "for the message store").size(); };
        // The line is stored once the store takes it, which the y did not wait for.
        auto waited_line = [&](const std::string& msg, const std::string& end) {
            wait_for([&] { return count_lines(msg) != 0; }, 5000);
            const auto v = lines_of(*s.core, msg, "for the message store");
            if (v.size() != 1 || v[0].rfind("the y waited ", 0) != 0 || !has(v[0], " ms for the message store: " + end))
                return false;
            const long ms = std::stol(v[0].substr(13));
            return ms >= 100 && ms < 2500;
        };

        // Another connection holds the store for a moment: keyed, one time.
        {
            const std::string m = s.written("FARSTN", "STORE BUSY FOR A MOMENT");
            const std::string id = prepare(m);
            StoreLock lock(db);
            std::thread t([&] {
                nap(300);
                lock.release();
            });
            const size_t at = count_lines(m);
            const std::string rep = yes(id);
            t.join();
            if (!ok(rep)) std::cout << "y, store held: " << rep << "\n";
            CHECK(ok(rep) && f.count("key") == ++keys);
            CHECK(at == 0 && waited_line(m, "then handed to the controller to key"));
        }
        // A y that does not wait writes no such line.
        {
            const std::string m = s.written("FARSTN", "STORE FREE");
            CHECK(ok(yes(prepare(m))) && f.count("key") == ++keys);
            CHECK(count_lines(m) == 0);
        }
        // Another thread holds the station book for a moment: the same.
        {
            const std::string m = s.written("FARSTN", "BOOK BUSY FOR A MOMENT");
            const std::string id = prepare(m);
            std::atomic<bool> held{false};
            std::thread t([&] {
                auto book = s.core->ops()->try_hold();
                while (!book.owns_lock()) {
                    nap(5);
                    book = s.core->ops()->try_hold();
                }
                held = true;
                nap(300);
            });
            CHECK(wait_for([&] { return held.load(); }, 5000));
            const std::string rep = yes(id);
            t.join();
            if (!ok(rep)) std::cout << "y, book held: " << rep << "\n";
            CHECK(ok(rep) && f.count("key") == ++keys);
        }

        // While a y waits: `during` runs with the store still held, then the
        // store is let go. The y's reply.
        auto waiting_y = [&](const std::string& msg, const std::function<void(const std::string&)>& during) {
            const std::string id = prepare(msg);
            StoreLock lock(db);
            std::string rep;
            std::thread t([&] { rep = yes(id); });
            nap(200);
            during(id);
            lock.release();
            t.join();
            return rep;
        };
        auto nothing_keyed = [&](const std::string& rep, const std::string& msg) {
            return !ok(rep) && f.count("key") == keys && s.state(msg) == "written";
        };
        const std::string m = s.written("FARSTN", "WAITS AND IS VOIDED");

        // EMCON: ordered and read at once while the y waits; the y keys nothing,
        // also after a release.
        std::string rep = waiting_y(m, [&](const std::string&) {
            const auto t0 = std::chrono::steady_clock::now();
            s.core->emcon_on();
            CHECK(s.core->emcon() && s.core->status().station == "NCS-B");
            CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        });
        CHECK(nothing_keyed(rep, m) && has(error_of(rep), "EMCON was switched on after this question"));
        release_emcon(*s.core);

        // The operator's n, from another screen.
        rep = waiting_y(m, [&](const std::string& id) {
            CHECK(flag(parsed(call(*s.core, {{"cmd", "key_cancel"}, {"prepare_id", id}})), "dropped"));
        });
        CHECK(nothing_keyed(rep, m) && has(error_of(rep), "cancelled"));

        // A newer question for the same burst.
        std::string newer;
        rep = waiting_y(m, [&](const std::string&) { newer = prepare(m); });
        CHECK(nothing_keyed(rep, m) && has(error_of(rep), "no such y dialog held"));
        CHECK(ok(call(*s.core, {{"cmd", "key_cancel"}, {"prepare_id", newer}})));

        // The question's time ends.
        rep = waiting_y(m, [&](const std::string&) { s.now = s.now + 121; });
        CHECK(nothing_keyed(rep, m) && has(error_of(rep), "expired"));

        // Two y for one question: one key.
        {
            std::string other;
            rep = waiting_y(m, [&](const std::string& id) {
                std::thread t([&] { other = yes(id); });
                t.join();
            });
            CHECK(!ok(other) && ok(rep));
            CHECK(f.count("key") == ++keys);
        }

        // The store stays busy: refused after the wait, "not keyed" is left to
        // the screen, which says it, and the message stays ready.
        {
            const std::string r = s.written("FARSTN", "BUSY TOO LONG");
            const std::string id = prepare(r);
            StoreLock lock(db);
            const auto t0 = std::chrono::steady_clock::now();
            rep = yes(id);
            const auto took = std::chrono::steady_clock::now() - t0;
            CHECK(nothing_keyed(rep, r) && error_of(rep) == "the message store is busy");
            CHECK(took >= std::chrono::milliseconds(900) && took < std::chrono::milliseconds(2500));
            lock.release();
            CHECK(waited_line(r, "then not keyed"));
            CHECK(ok(yes(prepare(r))) && f.count("key") == ++keys);
        }
        // A cancel or a hold of the message wins over its waiting y: the y is
        // refused while the store is still busy, not when it gets free.
        for (const bool hold : {false, true}) {
            const std::string c = s.written("FARSTN", hold ? "HELD IN THE WAIT" : "CANCELLED IN THE WAIT");
            const std::string id = prepare(c);
            StoreLock lock(db);
            std::string rep, why;
            bool done = false;
            std::thread y([&] { rep = yes(id); });
            nap(200);
            std::thread other([&] { done = hold ? s.core->hold(c, &why) : s.core->cancel(c, &why); });
            y.join();  // the store is still locked
            CHECK(!ok(rep) && has(error_of(rep), "no such y dialog held"));
            lock.release();
            other.join();
            CHECK(f.count("key") == keys);
            // A written message is not held (only queued traffic is): it stays ready for a new y.
            CHECK(hold ? !done && s.state(c) == "written" : done && s.state(c) == "cancelled");
            if (hold) CHECK(ok(yes(prepare(c))) && f.count("key") == ++keys);
        }
        // A question put and answered while the cancel still waits for the store.
        {
            const std::string c = s.written("FARSTN", "ASKED DURING THE CANCEL");
            StoreLock lock(db);
            std::string why;
            bool done = false;
            std::thread other([&] { done = s.core->cancel(c, &why); });
            nap(200);
            const std::string rep = yes(prepare(c));
            CHECK(!ok(rep) && has(error_of(rep), "no such y dialog held"));
            lock.release();
            other.join();
            CHECK(done && s.state(c) == "cancelled" && f.count("key") == keys);
        }
        // Many times, the store let go at a changing moment after both began:
        // never both "ok" to the cancel and a key.
        {
            int both = 0;
            for (int i = 0; i < 40; ++i) {
                const std::string c = s.written("FARSTN", "CANCEL RACE " + std::to_string(i));
                const std::string id = prepare(c);
                const int before = f.count("key");
                StoreLock lock(db);
                std::string rep, why;
                bool done = false;
                std::thread y([&] { rep = yes(id); });
                nap(i % 7 * 8);
                std::thread other([&] { done = s.core->cancel(c, &why); });
                nap(5 + i % 11 * 5);
                lock.release();
                y.join();
                other.join();
                both += done && f.count("key") != before;
                CHECK(done && f.count("key") == before);
            }
            CHECK(both == 0);
        }

        // An order that comes inside the claim's turn, just before the y is
        // taken, claims nothing. (EMCON's own entry takes the core's lock, so it
        // cannot land here: this is its drop of the y dialogs.)
        {
            const std::string c = s.written("FARSTN", "ORDERED IN THE TURN");
            std::string id = prepare(c);
            s.core->set_before_take([&] { s.gk->drop_for_emcon(); });
            std::string rep = yes(id);
            CHECK(!ok(rep) && error_of(rep) == "EMCON was switched on after this question; ask again");
            CHECK(f.count("key") == keys && s.state(c) == "written");
            id = prepare(c);
            s.core->set_before_take([&] { s.gk->cancel(id); });  // the operator's n
            rep = yes(id);
            CHECK(!ok(rep) && has(error_of(rep), "no such y dialog held"));
            CHECK(f.count("key") == keys && s.state(c) == "written");
            s.core->set_before_take({});
        }

        // An answered y that EMCON or its time ends in the wait: the undo of an
        // n (a released message is held again), and the log says what was true.
        for (const bool by_emcon : {true, false}) {
            SendOpts o = SendOpts::in("mars");
            o.held = true;
            std::string err;
            const std::string h = s.core->submit("FARSTN", 'R', by_emcon ? "RELEASED, EMCON" : "RELEASED, TOO LATE", &err, o);
            CHECK(!h.empty() && s.core->release(h, &err));
            CHECK(wait_for([&] { return s.state(h) == "written"; }, 10000));
            const std::string rep = waiting_y(h, [&](const std::string&) {
                if (by_emcon) s.core->emcon_on();
                else s.now = s.now + 121;
            });
            CHECK(!ok(rep) && f.count("key") == keys);
            CHECK(wait_for([&] { return s.state(h) == "held"; }, 10000));
            const std::string why = by_emcon ? "EMCON ended the y before it keyed" : "the y's time ended before it keyed";
            CHECK(lines_of(*s.core, h, "held again: " + why).size() == 1);
            CHECK(lines_of(*s.core, h, "unanswered").empty());
            if (by_emcon) release_emcon(*s.core);
        }
        f.stop();
    }

    // ---- a y to a question from before an EMCON never keys (issue #26) ----
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "emcon-y", "NCS-E", sock, nullptr, 10000);
        f.outbox = s.gc.outbox_dir;
        f.start();
        s.set_channel(f, "P1");
        const std::string since = "EMCON was switched on after this question; ask again";
        CHECK(s.gk->emcon_period() > 0);  // new API: the start orders it too
        auto prepare_id = [&](const std::vector<std::pair<std::string, std::string>>& req) {
            const std::string id = str(parsed(call(*s.core, req)), "prepare_id");
            CHECK(!id.empty());
            s.now = s.now + 2;
            return id;
        };
        auto yes = [&](const std::string& id) {
            return call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", id}, {"confirm", "Y"}});
        };
        auto refused = [&](const std::string& rep) { return !ok(rep) && has(str(parsed(rep), "error"), since); };

        // A message: the y after the release, and the y during EMCON.
        const std::string m = s.written("FARSTN", "ASKED BEFORE EMCON");
        std::string id = prepare_id({{"cmd", "key_prepare"}, {"msg_id", m}});
        s.core->emcon_on();
        release_emcon(*s.core);
        CHECK(refused(yes(id)) && f.count("key") == 0 && s.state(m) == "written");
        id = prepare_id({{"cmd", "key_prepare"}, {"msg_id", m}});
        s.core->emcon_on();
        CHECK(refused(yes(id)) && f.count("key") == 0);
        release_emcon(*s.core);

        // A standing permission.
        id = prepare_id({{"cmd", "standing_prepare"}, {"mode", "machine"}, {"service", "mars"}});
        s.core->emcon_on();
        release_emcon(*s.core);
        CHECK(refused(yes(id)) && f.count("grant") == 0 && !s.gk->standing_on("machine"));

        // The steps that key or grant, and an ALE call; a step that keys nothing stays.
        auto step = [&](const std::string& name) {
            GaleKey::Held h;
            h.step = name;
            h.token = "T";
            h.emcon = s.gk->emcon_period();  // new API
            int exp = 0;
            return s.gk->hold_step(h, s.now.load(), 100, &exp);
        };
        for (const char* name : {"bench", "first_on_air", "ale_answer", "dummy_load"}) {
            const std::string sid = step(name);
            s.core->emcon_on();
            release_emcon(*s.core);
            s.now = s.now + 2;
            GaleKey::Held h;
            std::string why;
            const bool taken = s.gk->take(sid, h, &why, true);
            if (std::string(name) == "dummy_load") CHECK(taken);
            else CHECK(!taken && why == since);
        }
        {
            GaleKey::Held a;
            a.service = "mars";
            a.emcon = s.gk->emcon_period();  // new API
            int exp = 0;
            const std::string aid = s.gk->hold_ale_call(a, &exp);
            s.core->emcon_on();
            release_emcon(*s.core);
            s.now = s.now + 2;
            GaleKey::Held h;
            std::string why;
            CHECK(!s.gk->take_ale_call(aid, h, &why) && why == since);
            // A question begun before the EMCON is not held after it.
            CHECK(s.gk->hold_ale_call(a, &exp).empty());  // new API
        }

        // An order while EMCON is on already also drops what is held.
        s.core->emcon_on();
        const std::string during = step("bench");
        s.core->emcon_on();
        CHECK(s.gk->held() == 0 && s.gk->dropped_for_emcon(during));  // new API
        release_emcon(*s.core);

        // Race: taken for its y, then EMCON and a release before the send.
        {
            id = prepare_id({{"cmd", "key_prepare"}, {"msg_id", m}});
            GaleKey::Held h;
            std::string why;
            CHECK(s.gk->take(id, h, &why));
            s.core->emcon_on();
            release_emcon(*s.core);
            const GaleKeyReply r = s.gk->key(h);
            CHECK(!r.reached && r.reason == since && f.count("key") == 0);
            id = prepare_id({{"cmd", "standing_prepare"}, {"mode", "machine"}, {"service", "mars"}});
            CHECK(s.gk->take(id, h, &why));
            s.core->emcon_on();
            release_emcon(*s.core);
            const GaleKeyReply g = s.gk->grant(h);
            CHECK(!g.ok && f.count("grant") == 0 && !s.gk->standing_on("machine"));
        }

        // Race: EMCON while the controller prepares: no question comes of it.
        for (const std::string cmd : {"key_prepare", "standing_prepare"}) {
            f.on_cmd = [&](const std::string& c) {
                if (c == "prepare") s.gk->drop_for_emcon();  // new API
            };
            const std::string rep = call(*s.core, {{"cmd", cmd}, {"msg_id", m}, {"mode", "machine"}, {"service", "mars"}});
            CHECK(refused(rep) && s.gk->held() == 0);
            f.on_cmd = nullptr;
        }

        // Race: EMCON while the grant is at the controller: not on, and revoked.
        {
            id = prepare_id({{"cmd", "standing_prepare"}, {"mode", "machine"}, {"service", "mars"}});
            f.on_cmd = [&](const std::string& c) {
                if (c == "grant") s.gk->drop_for_emcon();  // new API
            };
            const int revokes = f.count("revoke");
            CHECK(refused(yes(id)) && !s.gk->standing_on("machine"));
            f.on_cmd = nullptr;
            CHECK(f.count("revoke") == revokes + 1 && str(*f.last("revoke"), "mode") == "machine");
        }

        // Race: EMCON while the key is at the controller. EMCON is on at once,
        // and is not released until that request has its answer.
        {
            id = prepare_id({{"cmd", "key_prepare"}, {"msg_id", m}});
            std::atomic<bool> at_key{false}, go{false};
            f.on_cmd = [&](const std::string& c) {
                if (c != "key") return;
                at_key = true;
                wait_for([&] { return go.load(); }, 8000);
            };
            std::thread y([&] { yes(id); });
            CHECK(wait_for([&] { return at_key.load(); }, 5000));
            std::thread order([&] { s.core->emcon_on(); });
            CHECK(wait_for([&] { return s.core->emcon(); }, 5000));
            EmconAsk now;
            const EmconAsk ask = s.core->emcon_ask();
            CHECK(!s.core->release_emcon(ask.prepare_id, &now) && s.core->emcon() && now.on);
            go = true;
            y.join();
            order.join();
            f.on_cmd = nullptr;
            release_emcon(*s.core);
            CHECK(!s.core->emcon());
        }
        f.stop();
    }

    // Reply size is the JSON bytes before the line terminator.
    {
        FakeController f;
        f.sock = sock;
        f.start();
        GaleKeySocket link(sock.string(), 2000);
        auto sized_reply = [&](int bytes) {
            return link.call("{\"cmd\":\"reply_size\",\"size\":" + std::to_string(bytes) + "}");
        };
        CHECK(sized_reply(65535).ok);
        CHECK(sized_reply(65536).ok);
        const auto too_big = sized_reply(65537);
        CHECK(too_big.reached && !too_big.answered && !too_big.ok);
        CHECK(has(too_big.reason, "64 KiB") && has(too_big.reason, "65537 bytes"));
        CHECK(sized_reply(65535).ok);
    }

    // ---- reception: status.heard read, and the match (docs/api.md, In box, "reception"). Every
    //      label and name is made up; a dial in any field is dropped.
    {
        auto entry = [](long long seq, const std::string& boot, const std::string& data, const std::string& service,
                        long long delivered, const std::string& extra = "") {
            return "{\"seq\":" + std::to_string(seq) + ",\"boot\":\"" + boot + "\",\"sha256\":\"" + sha256_hex(data) +
                   "\",\"bytes\":" + std::to_string(data.size()) + ",\"service\":\"" + service +
                   "\",\"delivered\":" + std::to_string(delivered) + extra + "}";
        };
        auto heard = [](const std::vector<std::string>& es) {  // newest first
            std::string t = "{\"ok\":true,\"heard\":[";
            for (size_t i = 0; i < es.size(); ++i) t += (i ? "," : "") + es[i];
            JsonValue v;
            parse_json(t + "]}", v);
            return heard_entries(v);
        };
        auto wait = [](unsigned long long id, const std::string& svc, const std::string& data, bool final = false) {
            return HeardWait{id, svc, sha256_hex(data), final};
        };
        // Parsing: the fields, a dial dropped, malformed entries left out.
        {
            JsonValue v;
            const std::string good = entry(1, "B", "X", "mars", 1,
                                           ",\"channel\":\"CH-A\",\"radio\":\"7102 kHz\",\"waveform\":\"110A\",\"mode\":\"600S\","
                                           "\"rate_bps\":600,\"interleave\":\"S\",\"quality_db\":null,"
                                           "\"carrier_utc\":\"2099-01-01T00:00:00.000Z\",\"no_carrier_utc\":\"2099-01-01T00:00:02.000Z\"");
            parse_json("{\"heard\":[" + good + ",{\"seq\":2,\"boot\":\"B\",\"sha256\":\"short\"},{\"boot\":\"B\"}]}", v);
            // The content check's order: what is better known is kept, wrong above all.
            CHECK(check_rank("waiting") < check_rank("no_result") && check_rank("no_result") < check_rank("none"));
            CHECK(check_rank("none") < check_rank("other") && check_rank("other") < check_rank("part"));
            CHECK(check_rank("part") < check_rank("good") && check_rank("good") < check_rank("wrong"));
            CHECK(check_rank("real") < 0);
            bool has_list = false;
            auto es = heard_entries(v, &has_list);
            CHECK(has_list && es.size() == 1);
            if (!es.empty()) {
                CHECK(es[0].channel == "CH-A" && es[0].radio.empty() && es[0].mode == "600S" && es[0].has_rate &&
                      es[0].rate_bps == 600 && es[0].interleave == "S" && !es[0].has_quality);
                Reception r = reception_of(es[0]);
                CHECK(r.report == "controller" && r.start_utc == "2099-01-01T00:00:00.000Z" &&
                      r.end_utc == "2099-01-01T00:00:02.000Z");
                JsonValue b;
                CHECK(parse_json(reception_json(r), b) && str(b, "channel") == "CH-A" && b.get("radio") &&
                      b.get("radio")->type == JsonValue::Type::Null && str(b, "quality_note") == kNoQuality);
            }
            parse_json("{\"ok\":true}", v);
            heard_entries(v, &has_list);
            CHECK(!has_list);
            double rate = 0;
            std::string il;
            CHECK(mode_rate("1200L", &rate, &il) && rate == 1200 && il == "L");
            CHECK(!mode_rate("110A", &rate, &il) && !mode_rate("S", &rate, &il));
            CHECK(heard_none_why("mars") == "the controller's status named no burst with this sha256 on mars");
            CHECK(iso_utc_ms(4102444801.25) == "2100-01-01T00:00:01.250Z" && iso_utc_ms(0).empty());
            JsonValue n;
            CHECK(parse_json(reception_json(reception_none("mars", kHeardNoAnswer)), n) && str(n, "report") == "none" &&
                  str(n, "waveform") == "110A (assumed)" && str(n, "why") == kHeardNoAnswer);
        }
        for (const auto& [profile, mode, accepted] : {
                 std::tuple<const char*, const char*, bool>{"codec2-700c", "1200S", true},
                 {"codec2-700c", "1200H", false},
                 {"melpe-600", "600S", true},
                 {"melpe-600", "600H", true},
                 {"melpe-600", "1200H", false},
                 {"melpe-1200", "1200S", true},
                 {"melpe-1200", "1200H", true},
                 {"melpe-2400", "2400S", true},
                 {"melpe-2400", "2400V", true},
             }) {
            const std::string metadata = std::string(R"(,"waveform":"110A","mode":")") + mode +
                                         R"(","voice":{"profile":")" + profile + R"(","seconds":0.04})";
            const auto voice = heard({entry(7, "BENCHBOOT", "test", "voice-bench", 1, metadata)});
            JsonValue report;
            CHECK(voice.size() == 1 && parse_json(reception_json(reception_of(voice[0])), report));
            const auto* audio = report.get("voice");
            if (accepted) {
                CHECK(audio && str(*audio, "profile") == profile && str(*audio, "boot") == "BENCHBOOT" &&
                      audio->get("seq") && audio->get("seq")->n == 7 && audio->get("seconds") &&
                      audio->get("seconds")->n == 0.04);
            } else {
                CHECK(!audio);
            }
        }
        // At start the newest delivered seq is the floor: an older entry is never taken.
        {
            HeardMatcher m;
            std::vector<std::string> log;
            auto es = heard({entry(3, "B1", "OLD", "mars", 1), entry(2, "B1", "OLDER", "mars", 1)});
            CHECK(m.take(es, {}, &log).empty() && m.known() && m.floor("mars") == 3 && m.boot() == "B1");
            CHECK(m.take(es, {wait(1, "mars", "OLD", true)}, &log).empty());
            // Seq order, oldest first: the same bytes twice are taken in order.
            es = heard({entry(5, "B1", "SAME", "mars", 1), entry(4, "B1", "SAME", "mars", 1), entry(3, "B1", "OLD", "mars", 1)});
            auto t = m.take(es, {wait(2, "mars", "SAME"), wait(3, "mars", "SAME")}, &log);
            CHECK(t.size() == 2 && t[0].id == 2 && t[0].entry.seq == 4 && t[1].id == 3 && t[1].entry.seq == 5);
            CHECK(m.floor("mars") == 5);
            // The sha256 tells two close bursts apart, past an entry the core never took.
            es = heard({entry(8, "B1", "TWO", "mars", 1), entry(7, "B1", "ONE", "mars", 1), entry(6, "B1", "LOST", "mars", 1)});
            t = m.take(es, {wait(4, "mars", "ONE"), wait(5, "mars", "TWO")}, &log);
            CHECK(t.size() == 2 && t[0].entry.seq == 7 && t[1].entry.seq == 8);
            CHECK(std::any_of(log.begin(), log.end(), [](const std::string& l) { return l.find("seq 6") != std::string::npos; }));
            // delivered 0 is not taken yet, and holds the later waits of its service back.
            es = heard({entry(10, "B1", "LATER", "mars", 1), entry(9, "B1", "FIRST", "mars", 0)});
            CHECK(m.take(es, {wait(6, "mars", "FIRST"), wait(7, "mars", "LATER")}, &log).empty());
            t = m.take(es, {wait(6, "mars", "FIRST", true), wait(7, "mars", "LATER")}, &log);
            CHECK(t.size() == 1 && t[0].id == 7 && t[0].entry.seq == 10);
            // Another service's entry under the burst's sha256: refused and logged.
            log.clear();
            es = heard({entry(11, "B1", "ELSEWHERE", "amateur", 1)});
            CHECK(m.take(es, {wait(8, "mars", "ELSEWHERE", true)}, &log).empty());
            CHECK(log.size() == 1 && log[0].find("names service amateur, not mars") != std::string::npos);
            CHECK(m.floor("amateur") == 0);
            // A new boot resets every floor.
            log.clear();
            es = heard({entry(1, "B2", "NEW RUN", "mars", 1), entry(10, "B1", "LATER", "mars", 1)});
            t = m.take(es, {wait(9, "mars", "NEW RUN")}, &log);
            CHECK(t.size() == 1 && t[0].entry.seq == 1 && m.boot() == "B2" && m.floor("mars") == 1);
            CHECK(!log.empty() && log[0].find("started again (boot B2, was B1)") != std::string::npos);
        }
        // An indication already waiting at the first read: the floor sits below that many newest entries.
        {
            HeardMatcher m;
            auto es = heard({entry(4, "B1", "MINE", "mars", 1), entry(3, "B1", "OLD", "mars", 1)});
            auto t = m.take(es, {wait(1, "mars", "MINE")}, nullptr);
            CHECK(t.size() == 1 && t[0].entry.seq == 4);
        }
    }

    // ---- the kiosk never gets a frequency: a bare Hz figure or one with a
    // unit is withheld; a burst's name or a path's number is not one.
    {
        const std::string gone = "(gale-key's text named a frequency; not shown)";
        CHECK(no_frequency("dial 13579246") == gone);
        CHECK(no_frequency("tuned to 13.579 MHz") == gone);
        CHECK(no_frequency("13579 kHz") == gone);
        CHECK(no_frequency("20991231T235959Z-3.wav is keyed") == "20991231T235959Z-3.wav is keyed");
        CHECK(no_frequency("nothing answers on /run/x-1234567/key.sock") == "nothing answers on /run/x-1234567/key.sock");
        CHECK(no_frequency("channel P1") == "channel P1");
        // An ISO 8601 date-time from another program is not a frequency:
        // shown as given, with or without a fraction, Z or an offset. A
        // frequency beside it still hides the text.
        const std::string at = "2026-11-29T16:52:07.123Z";
        CHECK(no_frequency("keyed at " + at) == "keyed at " + at);
        CHECK(no_frequency("keyed at 2026-11-29T16:52:07,5+01:00") == "keyed at 2026-11-29T16:52:07,5+01:00");
        CHECK(no_frequency("keyed at 2026-11-29T16:52Z") == "keyed at 2026-11-29T16:52Z");
        CHECK(no_frequency("keyed at " + at + " on 7.0715 MHz") == gone);
        CHECK(no_frequency(at + " 7071.5 kHz") == gone);
        CHECK(no_frequency(at + " dial 7071500") == gone);
        CHECK(no_frequency("at 16:52:07.123") == gone);  // a bare clock time is no ISO date-time
        CHECK(without_iso_times("keyed at " + at + ".") == "keyed at a time.");
        CHECK(without_iso_times("x" + at) == "x" + at);  // joined to a name: not set aside
        CHECK(no_frequency("no status since " + at + ".") == "no status since " + at + ".");
        CHECK(no_frequency("2026-11-29T16:52:07.123.5") == gone);  // a figure run on past it is still checked
        CHECK(std::string(kControllerSocket) == "/run/gale-rx/control.sock" && kControllerTimeoutMs == 5000);
    }

    // ---- the operator's y: prepare, then confirm, keys; the token stays in the core
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "A", "AAA", sock);
        f.outbox = s.gc.outbox_dir;
        f.start();
        s.set_channel(f, "P1");
        const std::string id = s.written("FARSTN", "KEY ME ON Y");

        std::string rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}});
        JsonValue v = parsed(rep);
        CHECK(flag(v, "ok"));
        const std::string pid = str(v, "prepare_id");
        CHECK(pid.rfind("KP-", 0) == 0);
        const JsonValue cf = sub(v, "confirm");
        CHECK(str(cf, "kind") == "air" && str(cf, "service") == "mars" && str(cf, "world") == "mars" &&
              str(cf, "channel") == "P1");
        CHECK(str(cf, "control") == "local" && str(cf, "ptt") == "rts" && str(cf, "msg_id") == id);
        CHECK(!str(cf, "burst").empty());
        CHECK(f.count("prepare") == 1);
        // The token never reaches the kiosk, and no frequency does either.
        CHECK(no_secret(rep, f));
        CHECK(no_frequency_in(rep));
        // D.4.2.8.3: the message, and its control information.
        auto prep = f.last("prepare");
        CHECK(prep && ctl(*prep, "kind") == "air" && ctl(*prep, "control") == "local" && ctl(*prep, "service") == "mars" &&
              ctl(*prep, "channel") == "P1" && ctl(*prep, "to") == "FARSTN" && sub(*prep, "control").get("final") &&
              !flag(sub(*prep, "control"), "final") && !prep->get("world") && !prep->get("wav"));
        const std::string wav = prep ? wav_of(*prep) : std::string();
        CHECK(fs::path(wav).is_absolute() && fs::exists(wav));

        // Sooner than 0.5 s: refused here, nothing sent, the dialog still held.
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "too soon"));
        CHECK(f.count("key") == 0);
        // Not Y: nothing sent.
        s.now = s.now + 2;
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "N"}});
        CHECK(!ok(rep) && f.count("key") == 0);
        // Y: the key goes with the token in its control part, and the message
        // is still written until the result file says it was keyed.
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}});
        v = parsed(rep);
        CHECK(flag(v, "ok") && flag(v, "asked") && str(v, "msg_id") == id);
        CHECK(flag(sub(v, "controller"), "accepted") && flag(sub(v, "gale_key"), "accepted"));  // the alias, one release
        CHECK(no_secret(rep, f) && no_frequency_in(rep));
        auto key = f.last("key");
        CHECK(key && !f.tokens().empty() && ctl(*key, "token") == f.tokens().front());
        CHECK(key && wav_of(*key) == wav && ctl(*key, "control") == "local" && ctl(*key, "channel") == "P1" &&
              ctl(*key, "service") == "mars" && ctl(*key, "kind") == "air" && ctl(*key, "to") == "FARSTN" &&
              !sub(*key, "control").get("standing"));
        CHECK(wait_for([&] { return s.state(id) == "sent"; }, 5000));
        CHECK(has(s.events_text(), "keyed by gale-key"));
        // Keyed is final: the core's WAV is gone from the outbox (gale-key removes only its own copy).
        CHECK(!wav.empty() && !fs::exists(wav));
        // The token is in no log line.
        CHECK(no_secret(s.events_text(), f));
        // The same dialog can't key twice, and the burst can't be prepared again.
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}});
        CHECK(!ok(rep));
        CHECK(!ok(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}})));
        CHECK(f.count("key") == 1);

        // ---- a cancelled token never keys
        const std::string c1 = s.written("FARSTN", "CANCEL ME");
        v = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", c1}}));
        const std::string cid = str(v, "prepare_id");
        CHECK(!cid.empty());
        rep = call(*s.core, {{"cmd", "key_cancel"}, {"prepare_id", cid}});
        CHECK(ok(rep) && flag(parsed(rep), "dropped"));
        s.now = s.now + 2;
        CHECK(!ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", cid}, {"confirm", "Y"}})));
        CHECK(f.count("key") == 1);

        // ---- an expired token never keys (the token's 120 s)
        v = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", c1}}));
        const std::string eid = str(v, "prepare_id");
        CHECK(!eid.empty() && v.get("expires_s") && v.get("expires_s")->n == 120);
        s.now = s.now + 121;
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", eid}, {"confirm", "Y"}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "expired"));
        CHECK(f.count("key") == 1);
        // A newer prepare for the same burst drops the older token.
        const std::string o1 = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"burst", ""}, {"msg_id", c1}})), "prepare_id");
        const std::string o2 = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", c1}})), "prepare_id");
        CHECK(!o1.empty() && !o2.empty() && o1 != o2);
        s.now = s.now + 2;
        CHECK(!ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", o1}, {"confirm", "Y"}})));
        CHECK(f.count("key") == 1);
        CHECK(ok(call(*s.core, {{"cmd", "key_cancel"}, {"prepare_id", o2}})));
        CHECK(s.state(c1) == "written");

        // ---- the controller's refusal carries no frequency to the kiosk
        f.refuse_prepare = "channel P1 is 13.579 MHz, outside the plan";
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", c1}});
        CHECK(!ok(rep) && no_frequency_in(rep));
        // A refusal carrying an ISO time with milliseconds is passed on as given.
        f.refuse_prepare = "channel P1 is busy until 2026-11-29T16:52:07.123Z";
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", c1}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "busy until 2026-11-29T16:52:07.123Z"));
        f.refuse_prepare = "channel P1 is 13.579 MHz until 2026-11-29T16:52:07.123Z";
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", c1}});
        CHECK(!ok(rep) && no_frequency_in(rep) && has(str(parsed(rep), "error"), "named a frequency"));
        f.refuse_prepare.clear();

        // ---- key_status and status: what the controller says, nothing secret, no frequency
        rep = call(*s.core, {{"cmd", "key_status"}});
        v = parsed(rep);
        CHECK(flag(v, "ok") && no_frequency_in(rep) && no_secret(rep, f));
        CHECK(str(sub(v, "keying"), "controller") == "answering" && str(sub(v, "keying"), "gale_key") == "answering");
        {
            const JsonValue st = sub(v, "station");
            const JsonValue* wt = st.get("waiting");
            CHECK(wt && wt->is_array() && wt->arr.size() == 1 && str(wt->arr[0], "service") == "mars" &&
                  str(wt->arr[0], "channel") == "P1");
            CHECK(str(sub(st, "channel"), "label") == "P1" && str(sub(st, "channel"), "source") == "controller");
        }
        rep = call(*s.core, {{"cmd", "status"}});
        v = parsed(rep);
        CHECK(str(sub(v, "keying"), "controller") == "answering");
        CHECK(!sub(v, "keying").get("key_cap"));

        {
            std::lock_guard<std::mutex> guard(f.mu);
            f.reported_grants = R"([{"service":"one","mode":"routing"},{"service":"two","mode":"routing"},{"mode":"routing"},{"service":"two","mode":"unknown"}])";
        }
        v = parsed(call(*s.core, {{"cmd", "key_status"}}));
        {
            const JsonValue station = sub(v, "station");
            const JsonValue* grants = station.get("grants");
            CHECK(grants && grants->is_array() && grants->arr.size() == 2);
            if (grants && grants->arr.size() == 2) {
                CHECK(str(grants->arr[0], "service") == "one" && str(grants->arr[0], "mode") == "routing");
                CHECK(str(grants->arr[1], "service") == "two" && str(grants->arr[1], "mode") == "routing");
            }
        }
        {
            std::lock_guard<std::mutex> guard(f.mu);
            f.reported_grants.clear();
        }

        // ---- crossings: the route function before anything is handed down ----
        const int prepares = f.count("prepare");
        // (1) A burst to a station the book now holds in another service.
        const std::string am = s.written("TEST-HAM2", "NOT ACROSS");
        CHECK(ok(call(*s.core, {{"cmd", "book_put"}, {"name", "TEST HAM"}, {"call", "TEST-HAM2"}, {"world", "amateur"}})));
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", am}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "crossing: a mars message to an amateur station"));
        // (2) A message whose service changed under it: an amateur message on a mars channel.
        const std::string w2 = s.written("FARSTN", "SERVICE CHANGES UNDER IT");
        {
            sqlite3* db = nullptr;
            CHECK(sqlite3_open((s.dir / "AAA.db").c_str(), &db) == SQLITE_OK);
            // The core writes this file too. Wait for its lock, and name a write
            // that did not happen: the checks below would read the old service.
            sqlite3_busy_timeout(db, kSlowMs);
            CHECK(sqlite3_exec(db, ("UPDATE messages SET world = 'amateur' WHERE id = '" + w2 + "'").c_str(), nullptr,
                               nullptr, nullptr) == SQLITE_OK);
            CHECK(sqlite3_changes(db) == 1);
            sqlite3_close(db);
        }
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", w2}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "crossing: an amateur message on a mars channel (P1)"));
        // (3) A mars burst written while the controller reported an amateur channel.
        s.set_channel(f, "AMX", "amateur");
        const std::string w3 = s.written("FARSTN", "WRITTEN ON AN AMATEUR CHANNEL");
        s.set_channel(f, "P1");
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", w3}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "crossing: a mars message on an amateur channel (AMX)"));
        // (4) The request naming another service than the message's.
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", c1}, {"service", "amateur"}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "crossing"));
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", c1}, {"world", "amateur"}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "crossing"));
        CHECK(f.count("prepare") == prepares);

        // ---- one service end to end: an amateur message, an amateur station,
        // an amateur channel the operator picked: prepared and keyed ----------
        {
            const std::string ham = s.written("TEST-HAM2", "PLAIN TEXT FOR THE HAM", "", "AMX");
            auto m = s.core->get(ham);
            CHECK(m && m->world == "amateur" && m->channel == "AMX" && m->src == "QQ0QQ");
            v = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", ham}}));
            CHECK(flag(v, "ok") && str(sub(v, "confirm"), "service") == "amateur" &&
                  str(sub(v, "confirm"), "channel") == "AMX");
            auto hp = f.last("prepare");
            CHECK(hp && ctl(*hp, "service") == "amateur" && ctl(*hp, "channel") == "AMX" && ctl(*hp, "to") == "TEST-HAM2");
            s.now = s.now + 2;
            CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(v, "prepare_id")}, {"confirm", "Y"}})));
            auto hk = f.last("key");
            CHECK(hk && ctl(*hk, "service") == "amateur" && ctl(*hk, "channel") == "AMX");
            CHECK(wait_for([&] { return s.state(ham) == "sent"; }, 5000));
            // A mars message picked onto that channel is refused at compose.
            std::string e;
            CHECK(s.core->submit("FARSTN", 'R', "NO", &e, SendOpts::in("mars", "AMX")).empty() &&
                  has(e, "crossing: a mars message on an amateur channel (AMX)"));
        }
        const int keys_before_auto = f.count("key");

        // An automatic send of another service is never handed down (stage 5).
        s.core->set_key_mode(am, "routing");
        s.core->set_key_mode(w2, "routing");
        s.core->set_key_mode(w3, "routing");

        // ---- standing modes: off means no key; grant on the y; revoke on off
        const std::string r1 = s.written("FARSTN", "ROUTED ONE");
        s.core->set_key_mode(r1, "routing");
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        CHECK(f.count("key") == keys_before_auto && s.state(r1) == "written");  // routing is off: not asked

        // A mode needs its service named: none is never read as MARS.
        rep = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "routing"}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "service"));
        // amateur_auto is never asked for; nor a mode in another service until stage 5.
        CHECK(!ok(call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "amateur_auto"}})));
        rep = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "routing"}, {"service", "amateur"}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "its table allows no automatic mode"));

        // ale, the ALE answer: granted on the y for a service whose table lists
        // it (amateur), refused for one whose table does not (mars), reported
        // while on, and revoked by standing_off. The core never keys it.
        {
            rep = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "ale"}, {"service", "mars"}});
            CHECK(!ok(rep) && has(str(parsed(rep), "error"), "its table allows no automatic mode ale"));
            const int pa = f.count("prepare");
            rep = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "ale"}, {"service", "amateur"}});
            v = parsed(rep);
            CHECK(flag(v, "ok") && str(sub(v, "confirm"), "mode") == "ale" &&
                  str(sub(v, "confirm"), "service") == "amateur" && no_secret(rep, f));
            auto ap = f.last("prepare");
            CHECK(f.count("prepare") == pa + 1 && ap && str(*ap, "kind") == "standing:ale" &&
                  str(*ap, "service") == "amateur");
            s.now = s.now + 2;
            rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(v, "prepare_id")}, {"confirm", "Y"}});
            v = parsed(rep);
            CHECK(flag(v, "ok") && flag(v, "on") && str(v, "mode") == "ale" && str(v, "service") == "amateur");
            auto ag = f.last("grant");
            CHECK(ag && str(*ag, "mode") == "ale" && str(*ag, "service") == "amateur");
            CHECK(s.gk->standing_on("ale"));
            const auto on = s.gk->standing();
            CHECK(std::find(on.begin(), on.end(), "ale") != on.end());
            // No burst the core writes is marked ale: the core never keys it.
            const int ak = f.count("key");
            const std::string a1 = s.written("FARSTN", "NOT AN ALE ANSWER");
            s.core->set_key_mode(a1, "ale");
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            CHECK(f.count("key") == ak && s.state(a1) == "written");
            rep = call(*s.core, {{"cmd", "standing_off"}, {"mode", "ale"}});
            CHECK(ok(rep) && str(parsed(rep), "mode") == "ale" && !flag(parsed(rep), "on"));
            auto ar = f.last("revoke");
            CHECK(ar && str(*ar, "mode") == "ale");
            CHECK(!s.gk->standing_on("ale"));
            // An unknown mode is still refused, on and off.
            rep = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "ale_answer"}, {"service", "amateur"}});
            CHECK(!ok(rep) && has(str(parsed(rep), "error"), "mode is machine, routing, auto_qsl, ale or ale_follow_on"));
            const int revokes0 = f.count("revoke");
            rep = call(*s.core, {{"cmd", "standing_off"}, {"mode", "ale_answer"}});
            CHECK(!ok(rep) && has(str(parsed(rep), "error"), "mode is machine, routing, auto_qsl, ale, ale_follow_on or all"));
            CHECK(f.count("revoke") == revokes0);
        }
        {
            const int keyed = f.count("key");
            const auto prepared = parsed(call(*s.core, {{"cmd", "standing_prepare"},
                {"mode", "ale_follow_on"}, {"service", "amateur"}}));
            CHECK(flag(prepared, "ok") && str(sub(prepared, "confirm"), "mode") == "ale_follow_on");
            if (flag(prepared, "ok")) {
                s.now = s.now + 2;
                CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(prepared, "prepare_id")},
                                       {"confirm", "Y"}})));
                CHECK(s.gk->standing_on("ale_follow_on"));
                KeyItem item{};
                item.service = "amateur";
                CHECK(!s.gk->key_standing_now(item, "ale_follow_on").reached);
                CHECK(f.count("key") == keyed);
                CHECK(ok(call(*s.core, {{"cmd", "standing_off"}, {"mode", "ale_follow_on"}})));
                CHECK(!s.gk->standing_on("ale_follow_on"));
            }
        }
        const int prepares2 = f.count("prepare");

        rep = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "routing"}, {"service", "mars"}});
        v = parsed(rep);
        CHECK(flag(v, "ok") && no_secret(rep, f));
        const std::string sid = str(v, "prepare_id");
        CHECK(str(sub(v, "confirm"), "mode") == "routing" && str(sub(v, "confirm"), "service") == "mars");
        auto sp = f.last("prepare");
        CHECK(f.count("prepare") == prepares2 + 1 && sp && str(*sp, "kind") == "standing:routing" &&
              str(*sp, "service") == "mars");
        s.now = s.now + 2;
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", sid}, {"confirm", "Y"}});
        v = parsed(rep);
        CHECK(flag(v, "ok") && flag(v, "on") && str(v, "mode") == "routing" && str(v, "service") == "mars" &&
              no_secret(rep, f));
        auto gr = f.last("grant");
        CHECK(gr && str(*gr, "mode") == "routing" && str(*gr, "service") == "mars" && str(*gr, "token") == f.tokens().back());
        CHECK(s.gk->standing_on("routing"));
        // Now the written routing burst is keyed under the grant, by itself.
        CHECK(wait_for([&] { return s.state(r1) == "sent"; }, 5000));
        auto sk = f.last("key");
        CHECK(sk && ctl(*sk, "standing") == "routing" && ctl(*sk, "control") == "automatic" &&
              !sub(*sk, "control").get("token") && ctl(*sk, "channel") == "P1" && ctl(*sk, "service") == "mars");
        const int keys_now = f.count("key");
        // The other services' ones were never asked, with routing on.
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        CHECK(f.count("key") == keys_now && s.state(am) == "written" && s.state(w2) == "written" &&
              s.state(w3) == "written");
        // A machine-mode answer waits: machine is not on.
        const std::string m1 = s.written("FARSTN", "MACHINE ANSWER");
        s.core->set_key_mode(m1, "machine");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        CHECK(f.count("key") == keys_now && s.state(m1) == "written");

        // Off: revoked at the controller, and the next routing burst is not asked.
        rep = call(*s.core, {{"cmd", "standing_off"}, {"mode", "routing"}});
        CHECK(ok(rep) && !flag(parsed(rep), "on"));
        auto rv = f.last("revoke");
        CHECK(rv && str(*rv, "mode") == "routing");
        CHECK(!s.gk->standing_on("routing"));
        const std::string r2 = s.written("FARSTN", "ROUTED TWO");
        s.core->set_key_mode(r2, "routing");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        CHECK(f.count("key") == keys_now && s.state(r2) == "written");

        // Turning BBS routing off revokes the routing grant too.
        auto& e = bbs::engine(*s.core);
        std::string err;
        CHECK(e.set({{"routing", "true"}}, &err));
        const int revokes = f.count("revoke");
        CHECK(e.set({{"routing", "false"}}, &err));
        CHECK(f.count("revoke") == revokes + 1 && f.last("revoke") && str(*f.last("revoke"), "mode") == "routing");

        // The controller's summary naming another service: no standing grant is held.
        f.standing_service = "amateur";
        rep = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "machine"}, {"service", "mars"}});
        CHECK(!ok(rep) && s.gk->held() == 0);
        f.standing_service.clear();

        // A mode on through the y, as the operator does it.
        auto grant = [&](const std::string& mode) {
            std::string pr = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", mode}, {"service", "mars"}});
            const std::string id = str(parsed(pr), "prepare_id");
            s.now = s.now + 2;
            return ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", id}, {"confirm", "Y"}}));
        };

        // EMCON on: every mode off in the core, and the controller told to revoke all.
        CHECK(grant("machine") && s.gk->standing_on("machine"));
        s.core->emcon_on();
        CHECK(s.gk->standing().empty());
        CHECK(f.last("revoke") && str(*f.last("revoke"), "mode") == "all");
        CHECK(!ok(call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "machine"}, {"service", "mars"}})));  // not under EMCON
        release_emcon(*s.core);

        // gale-key drops a grant by itself: the controller accepts
        // the next automatic burst, its result file comes back refused with
        // gale-key's wording (failed), and the core turns the mode off, so the
        // one after waits for the y.
        CHECK(grant("auto_qsl") && s.gk->standing_on("auto_qsl"));
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.grants.clear();
        }
        const int keys_before = f.count("key");
        const std::string q1 = s.written("FARSTN", "QSL ONE");
        s.core->set_key_mode(q1, "auto_qsl");
        CHECK(wait_for([&] { return s.state(q1) == "failed"; }, 5000));
        CHECK(s.core->get(q1) && has(s.core->get(q1)->last_error, "no standing grant"));
        CHECK(wait_for([&] { return !s.gk->standing_on("auto_qsl"); }, 2000));
        const std::string q2 = s.written("FARSTN", "QSL TWO");
        s.core->set_key_mode(q2, "auto_qsl");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        CHECK(f.count("key") == keys_before + 1 && s.state(q2) == "written");

        // ---- the controller goes away: nothing keys, the burst stays written, status says why
        f.stop();
        const std::string g1 = s.written("FARSTN", "NO CONTROLLER");
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", g1}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "the station controller isn't running"));
        v = parsed(call(*s.core, {{"cmd", "status"}}));
        CHECK(str(sub(v, "keying"), "controller") == "not answering" &&
              has(str(sub(v, "keying"), "why"), "the station controller isn't running"));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(s.state(g1) == "written");
    }

    // ---- the controller gone between the prepare and the y: not keyed, still
    // written, may be asked again
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "B", "BBB", sock);
        f.outbox = s.gc.outbox_dir;
        f.start();
        s.set_channel(f, "P2");
        const std::string id = s.written("FARSTN", "GONE BEFORE Y");
        const std::string pid = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}})), "prepare_id");
        CHECK(!pid.empty());
        f.stop();
        s.now = s.now + 2;
        std::string rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "stays written"));
        CHECK(s.state(id) == "written");
        FakeController f2;
        f2.sock = sock;
        f2.outbox = s.gc.outbox_dir;
        f2.radio = "P2";
        f2.start();
        const std::string p2 = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}})), "prepare_id");
        CHECK(!p2.empty());
        s.now = s.now + 2;
        CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", p2}, {"confirm", "Y"}})));
        CHECK(wait_for([&] { return s.state(id) == "sent"; }, 5000));
    }

    // ---- no channel when the burst was written (none picked, and the
    // controller reported none): never handed down
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "C", "CCC", sock);
        f.outbox = s.gc.outbox_dir;
        f.start();
        const std::string id = s.written("FARSTN", "NO CHANNEL SET");
        std::string rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "no channel"));
        CHECK(f.count("prepare") == 0);
    }

    // ---- the accept reply comes at once, and the result file decides the state
    {
        FakeController f;
        f.sock = sock;
        f.key_ms = 1500;  // a key longer than the core's timeout below
        f.hold_result = true;
        Station s(base / "K", "KKK", sock, nullptr, 500);
        f.outbox = s.gc.outbox_dir;
        f.start();
        s.set_channel(f, "P1");
        const std::string id = s.written("FARSTN", "A LONG KEY");
        const std::string pid = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}})), "prepare_id");
        CHECK(!pid.empty());
        s.now = s.now + 2;
        auto t0 = std::chrono::steady_clock::now();
        std::string rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}});
        const auto took =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        JsonValue v = parsed(rep);
        // Answered and accepted well within the 500 ms timeout, long before the key ends.
        CHECK(flag(v, "ok") && flag(sub(v, "controller"), "answered") && flag(sub(v, "controller"), "accepted"));
        CHECK(took < 500);
        // The reply never changes the state: still written until the result file.
        CHECK(s.state(id) == "written");
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        CHECK(s.state(id) == "written");
        f.hold_result = false;
        CHECK(wait_for([&] { return s.state(id) == "sent"; }, 5000));

        // Not accepted: no result file will come, so the burst may be prepared again.
        f.refuse_key = "the radio was not free";
        const std::string id2 = s.written("FARSTN", "NOT ACCEPTED");
        const std::string p2 = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id2}})), "prepare_id");
        s.now = s.now + 2;
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", p2}, {"confirm", "Y"}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "the radio was not free") &&
              has(str(parsed(rep), "error"), "stays written"));
        CHECK(s.state(id2) == "written");
        f.refuse_key.clear();
        const std::string p3 = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id2}})), "prepare_id");
        CHECK(!p3.empty());
        s.now = s.now + 2;
        CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", p3}, {"confirm", "Y"}})));
        CHECK(wait_for([&] { return s.state(id2) == "sent"; }, 5000));
        // An ok reply that leaves out "accepted" is taken as accepted: the result file decides.
        f.no_accepted_field = true;
        const std::string idn = s.written("FARSTN", "OK WITHOUT ACCEPTED");
        const std::string pn = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", idn}})), "prepare_id");
        s.now = s.now + 2;
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pn}, {"confirm", "Y"}});
        CHECK(ok(rep) && flag(sub(parsed(rep), "controller"), "accepted"));
        CHECK(wait_for([&] { return s.state(idn) == "sent"; }, 5000));
        f.no_accepted_field = false;
        // A refused result file fails the message, with the reason.
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.live.clear();  // the next token is spent before it comes: gale-key refuses the key
        }
        const std::string id3 = s.written("FARSTN", "REFUSED BY GALE-KEY");
        const std::string p4 = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id3}})), "prepare_id");
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.live.clear();
        }
        s.now = s.now + 2;
        CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", p4}, {"confirm", "Y"}})));
        CHECK(wait_for([&] { return s.state(id3) == "failed"; }, 5000));
        CHECK(s.core->get(id3) && has(s.core->get(id3)->last_error, "the token is not one I gave"));
    }

    // ---- key_prepare is bound to one written burst: its WAV, its sha256, its
    // service and channel, and the connection that opened the dialog
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "E", "EEE", sock);
        f.outbox = s.gc.outbox_dir;
        f.start();
        s.set_channel(f, "P3");
        auto err_of = [](const std::string& r) { return str(parsed(r), "error"); };

        // 1. Empty, unbound, or not a written burst: refused, the controller not asked.
        std::string rep = call(*s.core, {{"cmd", "key_prepare"}});
        CHECK(!ok(rep) && has(err_of(rep), "msg_id or a burst"));
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"burst", "NOSUCH.wav"}});
        CHECK(!ok(rep) && has(err_of(rep), "no burst of a message of ours"));
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", "NOSUCH-1"}});
        CHECK(!ok(rep) && has(err_of(rep), "no outgoing message"));
        std::string e;
        SendOpts hold = SendOpts::in("mars");
        hold.held = true;
        const std::string held = s.core->submit("FARSTN", 'R', "HELD, NOT WRITTEN", &e, hold);
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", held}});
        CHECK(!ok(rep) && has(err_of(rep), "is held, not a burst written"));
        const std::string gone = s.written("FARSTN", "WAV REMOVED");
        std::string gb;
        for (auto& ev : s.core->events(0, 5000))
            if (ev.msg_id == gone && ev.text.rfind("written to the outbox as ", 0) == 0)
                gb = ev.text.substr(25, ev.text.find(';') - 25);
        CHECK(!gb.empty() && fs::remove(fs::path(s.gc.outbox_dir) / gb));
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", gone}});
        CHECK(!ok(rep) && has(err_of(rep), "is not in the outbox"));
        rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", gone}, {"burst", "OTHER.wav"}});
        CHECK(!ok(rep) && has(err_of(rep), "is not " + gone + "'s burst"));
        CHECK(f.count("prepare") == 0);

        // 3. The burst changed after the prepare: rewritten, removed, or no longer written.
        auto prep = [&](const std::string& id, std::string* burst) {
            JsonValue v = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}}));
            if (burst) *burst = str(sub(v, "confirm"), "burst");
            return str(v, "prepare_id");
        };
        std::string b1;
        const std::string m1 = s.written("FARSTN", "REWRITTEN UNDER THE DIALOG");
        std::string p1 = prep(m1, &b1);
        CHECK(!p1.empty() && !b1.empty());
        {
            std::ofstream w(fs::path(s.gc.outbox_dir) / b1, std::ios::binary | std::ios::app);
            w << "XX";
        }
        s.now = s.now + 2;
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", p1}, {"confirm", "Y"}});
        CHECK(!ok(rep) && has(err_of(rep), "changed since the y dialog opened"));
        std::string b2;
        const std::string m2 = s.written("FARSTN", "REMOVED UNDER THE DIALOG");
        std::string p2 = prep(m2, &b2);
        fs::remove(fs::path(s.gc.outbox_dir) / b2);
        s.now = s.now + 2;
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", p2}, {"confirm", "Y"}});
        CHECK(!ok(rep) && has(err_of(rep), "no longer in the outbox"));
        const std::string m3 = s.written("FARSTN", "CANCELLED UNDER THE DIALOG");
        std::string p3 = prep(m3, nullptr);
        CHECK(s.core->cancel(m3, &e));
        s.now = s.now + 2;
        rep = call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", p3}, {"confirm", "Y"}});
        CHECK(!ok(rep) && has(err_of(rep), "is cancelled, not a burst written"));
        CHECK(f.count("key") == 0);
        CHECK(s.state(m1) == "written" && s.state(m2) == "written");

        // 4. Never confirmed nor cancelled: dropped by the core at the token's 120 s.
        const std::string m4 = s.written("FARSTN", "LEFT OPEN");
        std::string p4 = prep(m4, nullptr);
        CHECK(!p4.empty() && s.gk->held() == 1);
        s.now = s.now + 121;
        JsonValue st = parsed(call(*s.core, {{"cmd", "status"}}));
        CHECK(sub(st, "keying").get("held") && sub(st, "keying").get("held")->n == 0);
        CHECK(!ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", p4}, {"confirm", "Y"}})));

        // 5. A connection that closes takes its dialogs with it; another
        // connection can't confirm them.
        uint16_t port = 0;
        std::unique_ptr<ApiServer> srv;
        for (int i = 0; i < 50 && !srv; ++i) {
            uint16_t p = static_cast<uint16_t>(20000 + (::getpid() * 7 + i * 131) % 30000);
            auto x = std::make_unique<ApiServer>(*s.core, p);
            if (x->start()) {
                srv = std::move(x);
                port = p;
            }
        }
        CHECK(srv != nullptr);
        auto dial = [&]() {
            int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(port);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            CHECK(::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
            return fd;
        };
        auto line = [&](int fd, const std::string& req) {
            std::string l = req + "\n";
            ::send(fd, l.data(), l.size(), MSG_NOSIGNAL);
            std::string buf;
            char ch[4096];
            while (buf.find('\n') == std::string::npos) {
                ssize_t k = ::recv(fd, ch, sizeof ch, 0);
                if (k <= 0) break;
                buf.append(ch, static_cast<size_t>(k));
            }
            return buf.substr(0, buf.find('\n'));
        };
        if (srv) {
            int a1 = dial(), a2 = dial();
            rep = line(a1, R"({"cmd":"key_prepare","msg_id":")" + m4 + R"("})");
            const std::string pa = str(parsed(rep), "prepare_id");
            CHECK(!pa.empty() && s.gk->held() == 1);
            s.now = s.now + 2;
            rep = line(a2, R"({"cmd":"key_confirm","prepare_id":")" + pa + R"(","confirm":"Y"})");
            CHECK(!ok(rep) && has(err_of(rep), "another connection"));
            CHECK(s.gk->held() == 1);
            ::close(a1);  // the page reloads with the dialog open
            CHECK(wait_for([&] { return s.gk->held() == 0; }, 3000));
            rep = line(a2, R"({"cmd":"key_confirm","prepare_id":")" + pa + R"(","confirm":"Y"})");
            CHECK(!ok(rep) && has(err_of(rep), "no such y dialog"));
            ::close(a2);
            srv->stop();
        }
        CHECK(f.count("key") == 0 && s.state(m4) == "written");
    }

    // ---- the mode-off coupling: gale-key's refusal for a grant it doesn't hold
    // is exit 2 like every refusal, so it is told by its wording, bound to the mode
    {
        GaleKeyReply r;
        r.reached = r.answered = true;
        r.exit = 2;
        r.reason = "no standing grant for machine: the operator's y when turning it on grants it";
        CHECK(gale_key_holds_no_grant(r, "machine"));
        CHECK(!gale_key_holds_no_grant(r, "routing"));
        r.exit = 3;
        CHECK(!gale_key_holds_no_grant(r, "machine"));
        r.exit = 2;
        r.reason = "no standing grant for amateur_auto: automatic control in the amateur world needs its own y";
        CHECK(!gale_key_holds_no_grant(r, "machine") && !gale_key_holds_no_grant(r, "auto_qsl"));
        r.reason = "no standing grant";
        CHECK(!gale_key_holds_no_grant(r, "machine"));
        r.reason = "no standing grant for machine: x";
        r.answered = false;
        CHECK(!gale_key_holds_no_grant(r, "machine"));
    }

    // ---- received traffic takes the service of the channel it was heard on;
    // ACK and orderwire bursts key under standing machine only, in the service
    // of what they answer (MARS only until stage 5), on the controller's
    // channel; their result is logged only
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "F", "FFF", sock);
        f.outbox = s.gc.outbox_dir;
        f.start();
        s.set_channel(f, "P1");
        auto answers = [&] {
            JsonValue v = parsed(call(*s.core, {{"cmd", "status"}}));
            const JsonValue keying = sub(v, "keying");  // sub() returns a copy
            const JsonValue* n = keying.get("answers_written");
            return n && n->type == JsonValue::Type::Number ? static_cast<int>(n->n) : -1;
        };
        auto grant = [&](const std::string& mode) {
            std::string pr = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", mode}, {"service", "mars"}});
            const std::string id = str(parsed(pr), "prepare_id");
            s.now = s.now + 2;
            return ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", id}, {"confirm", "Y"}}));
        };
        // The capture's sidecar names its channel by label (the core keeps no dial).
        auto hear = [&](const std::string& name, const Frame& in, const std::string& label) {
            const std::string bytes = encode(in);
            {
                std::ofstream j(fs::path(s.gc.captures_dir) / (name + ".json"));
                j << R"({"label":")" << label << R"("})";
            }
            {
                std::ofstream b(fs::path(s.gc.captures_dir) / (name + ".m110a.0.bin"), std::ios::binary);
                b << bytes;
            }
            std::ofstream l(fs::path(s.gc.captures_dir) / (name + ".modems.json"));
            l << R"({"files":[{"file":")" << name << R"(.m110a.0.bin","bytes":)" << bytes.size() << R"(,"sha256":")"
              << sha256_hex(bytes) << R"("}]})";
        };
        // FARSTN is a MARS station in the book: an orderwire to it takes its service.
        CHECK(ok(call(*s.core, {{"cmd", "book_put"}, {"name", "FARSTN"}, {"kind", "station"}, {"world", "mars"}})));
        // A message to us, heard on P1 (the capture's sidecar names it).
        Frame in;
        in.type = FrameType::Msg;
        in.id = "OW-7";
        in.src = "FARSTN";
        in.dst = "FFF";
        in.prec = 'R';
        in.body = "HELLO FFF";
        hear("in_5000kHz", in, "P1");
        CHECK(wait_for([&] { return has(s.events_text(), "receipt discarded: no matching machine grant"); }, 10000));
        {
            auto m = s.core->get("OW-7");
            CHECK(m && m->world == "mars");
        }
        // One heard on an amateur channel is of the amateur service, and no
        // automatic ACK answers it.
        Frame ham = in;
        ham.id = "TEST-HAM3-1";
        ham.src = "TEST-HAM3";
        ham.body = "HELLO FROM THE HAM SIDE";
        hear("ham_15000kHz", ham, "AMX");
        CHECK(wait_for([&] { return s.core->get("TEST-HAM3-1").has_value(); }, 10000));
        CHECK(s.core->get("TEST-HAM3-1")->world == "amateur");
        std::string err;
        CHECK(s.core->orderwire("FARSTN", "QSL QRU", &err));
        CHECK(s.core->orderwire("ALL", "QRV", &err, "mars"));
        CHECK(s.core->orderwire("NOBOOK", "QRV", &err, "mars"));
        CHECK(wait_for([&] { return s.core->answer_bursts() == 3; }, 10000));
        const int written_answers = static_cast<int>(s.core->answer_bursts());
        CHECK(answers() == written_answers);
        // Machine off: never asked, routing on or not.
        CHECK(grant("routing"));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        CHECK(f.count("key") == 0);
        // Machine on: the MARS ones keyed under it; the amateur one never.
        CHECK(grant("machine"));
        // No pre-grant transport ACK. A fresh frame under the grant is authorized.
        CHECK(wait_for([&] { return f.count("key") == 3; }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(350));
        CHECK(f.count("key") == 3);
        in.id = "FARSTN-9";
        hear("fresh_5000kHz", in, "P1");
        CHECK(wait_for([&] { return f.count("key") == 4; }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        CHECK(f.count("key") == 4);
        {
            std::lock_guard<std::mutex> g(f.mu);
            for (auto& r : f.got) {
                if (str(r, "cmd") != "key") continue;
                CHECK(ctl(r, "standing") == "machine" && ctl(r, "control") == "automatic" && ctl(r, "service") == "mars" &&
                      ctl(r, "channel") == "P1" && !sub(r, "control").get("token"));
            }
        }
        const std::string ev = s.events_text();
        CHECK(has(ev, "ack to FARSTN written to the outbox"));
        CHECK(has(ev, "orderwire to FARSTN written to the outbox"));
        CHECK(wait_for([&] { return has(s.events_text(), ") keyed by gale-key"); }, 5000));
        // Its result changes no message: the one acked stays as it was.
        auto heard = s.core->get("OW-7");
        CHECK(heard && heard->state == "received");

        // An ACK of a message with no service (a station not in the book, heard
        // on a dial no channel of the plan is on) is never keyed, machine on.
        {
            const size_t before_n = s.core->answer_bursts();
            Frame un = in;
            un.id = "TEST-HAM5-1";
            un.src = "TEST-HAM5";
            un.body = "HEARD ON NO CHANNEL OF THE PLAN";
            hear("un_9999kHz", un, "");
            CHECK(wait_for([&] { return s.core->get("TEST-HAM5-1").has_value(); }, 10000));
            CHECK(s.core->get("TEST-HAM5-1")->world.empty());
            // Refused before it is even written: an ACK is MARS only until stage 5.
            CHECK(wait_for([&] { return has(s.events_text(), "not sent to TEST-HAM5: it has no service"); },
                           10000));
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            CHECK(f.count("key") == 4 && !has(s.events_text(), "ack to TEST-HAM5 written"));
            (void)before_n;
        }
        // An ACK of a MARS message written while the controller reported an
        // amateur channel: the route function refuses the crossing, never keyed.
        {
            s.set_channel(f, "AMX", "amateur");
            Frame m8 = in;
            m8.id = "FARSTN-8";
            m8.body = "HELLO AGAIN FFF";
            hear("in8_5000kHz", m8, "P1");
            CHECK(wait_for([&] { return has(s.events_text(), "ack to FARSTN written to the outbox as") &&
                                        s.core->get("FARSTN-8").has_value(); },
                           10000));
            // Earlier ACKs wrote the same words: wait for this one's own refusal.
            CHECK(wait_for([&] {
                for (auto& e : s.core->events(0, 5000))
                    if (e.msg_id == "FARSTN-8" && has(e.text, "crossing: a mars message on an amateur channel (AMX)"))
                        return true;
                return false;
            }, 10000));
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            CHECK(f.count("key") == 4);
            CHECK(has(s.events_text(), "crossing: a mars message on an amateur channel (AMX)"));
            s.set_channel(f, "P1");
        }

        // A burst to a station the book marks amateur after it was written: never asked.
        CHECK(ok(call(*s.core, {{"cmd", "standing_off"}, {"mode", "machine"}})));
        const size_t before = s.core->answer_bursts();
        CHECK(ok(call(*s.core, {{"cmd", "book_put"}, {"name", "TEST HAM Y"}, {"call", "TEST-HAM4"}, {"world", "mars"}})));
        CHECK(s.core->orderwire("TEST-HAM4", "QRV", &err));
        CHECK(wait_for([&] { return s.core->answer_bursts() == before + 1; }, 10000));
        CHECK(ok(call(*s.core, {{"cmd", "book_put"}, {"name", "TEST HAM Y"}, {"call", "TEST-HAM4"}, {"world", "amateur"}})));
        CHECK(grant("machine"));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        CHECK(f.count("key") == 4);
        CHECK(wait_for([&] { return has(s.events_text(), "TEST-HAM4 is a station of the amateur service"); }, 10000));
        // A burst that will never be keyed is not held: answers_written goes back.
        CHECK(wait_for([&] { return s.core->answer_bursts() == before; }, 3000));

        // ---- an ACK older than ack_timeout_s (600 s here) is not keyed ----
        // The controller does not answer, then answers again after the sender
        // has stopped waiting. Only the core's clock moves on; no real wait.
        // wait_for waits at least kSlowMs; these checks fail after 60 s.
        const auto soon = [](const std::function<bool()>& cond) {
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            while (!cond() && std::chrono::steady_clock::now() < end)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            return cond();
        };
        const int keys = f.count("key");
        f.stop();
        Frame late = in;
        late.id = "FARSTN-7";
        late.body = "AN ACK THAT WAITS";
        hear("late_5000kHz", late, "P1");
        CHECK(soon([&] { return s.core->answer_bursts() == before + 1; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));  // the key request finds nobody
        s.now = s.now + 601;
        f.start();
        const auto late_said = [&] {
            return !lines_of(*s.core, "FARSTN-7", "the ACK waited longer than 600 s (ack-timeout): not sent").empty();
        };
        CHECK(soon([&] { return late_said() || f.count("key") > keys; }));
        CHECK(f.count("key") == keys);
        CHECK(late_said());
        CHECK(s.core->answer_bursts() == before);
        // A fresh ACK still goes out.
        late.id = "FARSTN-6";
        late.body = "A FRESH ACK";
        hear("fresh6_5000kHz", late, "P1");
        CHECK(soon([&] { return f.count("key") == keys + 1; }));
    }

    // ---- radio_channel is the controller's report, not a label the core was told
    {
        FakeController f;
        f.sock = sock;
        auto ft = std::make_shared<FakeTuner>();
        Station s(base / "G", "GGG", sock, ft);
        f.outbox = s.gc.outbox_dir;
        auto is_null = [](const JsonValue& v, const char* k) {
            const JsonValue* x = v.get(k);
            return x && x->type == JsonValue::Type::Null;
        };
        // The controller has not answered: label, service and since are null.
        JsonValue rc = sub(parsed(call(*s.core, {{"cmd", "status"}})), "radio_channel");
        CHECK(rc.is_object() && is_null(rc, "label") && is_null(rc, "service") && is_null(rc, "since") &&
              str(rc, "source") == "controller");
        f.start();
        // tuner_channel still reaches the tuner daemon, and does not set radio_channel.
        CHECK(ok(call(*s.core, {{"cmd", "tuner_channel"}, {"channel", "P1"}})));
        s.gk->refresh_radio();
        rc = sub(parsed(call(*s.core, {{"cmd", "status"}})), "radio_channel");
        CHECK(is_null(rc, "label"));
        // The controller's report: label, service, when, and where it came from.
        s.set_channel(f, "P1");
        std::string st = call(*s.core, {{"cmd", "status"}});
        rc = sub(parsed(st), "radio_channel");
        CHECK(str(rc, "label") == "P1" && str(rc, "service") == "mars" && str(rc, "world") == "mars" &&
              str(rc, "since") == "2099-01-01T00:00:00Z" && str(rc, "source") == "controller");
        CHECK(!has(st, "5000"));
        // A station with no transmitter: the status says no_radio, else it does not.
        CHECK(!s.gk->controller_status().no_radio);
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.no_radio = true;
        }
        s.gk->refresh_radio();
        CHECK(s.gk->controller_status().no_radio);
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.no_radio = false;
        }
        s.gk->refresh_radio();
        CHECK(!s.gk->controller_status().no_radio);
        std::string ks = call(*s.core, {{"cmd", "key_status"}});
        JsonValue kc = sub(sub(parsed(ks), "station"), "channel");
        CHECK(str(kc, "label") == "P1" && str(kc, "service") == "mars" && str(kc, "source") == "controller");
        CHECK(!has(ks, "5000") && no_frequency_in(ks));
        s.set_channel(f, "AMX", "amateur");
        rc = sub(parsed(call(*s.core, {{"cmd", "status"}})), "radio_channel");
        CHECK(str(rc, "label") == "AMX" && str(rc, "service") == "amateur");
        // The poll keeps it current by itself.
        s.gk->set_poll_ms(50);
        f.set_radio("P2", "mars");
        CHECK(wait_for([&] { return str(sub(parsed(call(*s.core, {{"cmd", "status"}})), "radio_channel"), "label") == "P2"; },
                       3000));
        s.gk->set_poll_ms(0);
        // A burst written now goes on the controller's channel; the core runs
        // no tuner sequence around the key (the controller does).
        s.set_channel(f, "P1");
        const int pre = ft->count("tuner_pre_tx"), post = ft->count("tuner_post_tx");
        const std::string id = s.written("FARSTN", "CHANNEL FROM THE CONTROLLER");
        const std::string pid = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}})), "prepare_id");
        CHECK(!pid.empty());
        s.now = s.now + 2;
        CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}})));
        CHECK(f.last("key") && ctl(*f.last("key"), "channel") == "P1");
        CHECK(wait_for([&] { return s.state(id) == "sent"; }, 5000));
        CHECK(ft->count("tuner_pre_tx") == pre && ft->count("tuner_post_tx") == post);
    }

    // ---- the operator's requeue or release makes an automatic send the
    // operator's own: a standing grant never keys it, only key_prepare and a y
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "J", "JJJ", sock);
        f.outbox = s.gc.outbox_dir;
        f.start();
        s.set_channel(f, "P1");
        // Requeued: written by routing, put back by the operator, written again.
        const std::string rq = s.written("FARSTN", "ROUTED THEN REQUEUED");
        s.core->set_key_mode(rq, "routing");
        std::string err;
        CHECK(s.core->requeue(rq, &err));
        CHECK(wait_for([&] { return s.state(rq) == "written"; }, 10000));
        // Released: held while marked routing, then released by the operator.
        err.clear();
        SendOpts hold = SendOpts::in("mars");
        hold.held = true;
        const std::string hd = s.core->submit("FARSTN", 'R', "ROUTED THEN RELEASED", &err, hold);
        CHECK(!hd.empty());
        s.core->set_key_mode(hd, "routing");
        CHECK(s.core->release(hd, &err));
        CHECK(wait_for([&] { return s.state(hd) == "written"; }, 10000));

        // gale-web polls for written: queue keeps a written message, after
        // those still to be written, with its state; get gives the same state.
        {
            const std::string q1 = s.core->submit("FARSTN", 'R', "STILL QUEUED", &err, hold);
            s.core->emcon_on();
            CHECK(s.core->release(q1, &err));
            JsonValue q = parsed(call(*s.core, {{"cmd", "queue"}}));
            const JsonValue* ms = q.get("messages");
            std::vector<std::pair<std::string, std::string>> got;
            if (ms && ms->type == JsonValue::Type::Array)
                for (auto& m : ms->arr) got.emplace_back(str(m, "id"), str(m, "state"));
            CHECK(got.size() == 3);
            CHECK(got.size() == 3 && got[0] == std::make_pair(q1, std::string("queued")) &&
                  got[1] == std::make_pair(rq, std::string("written")) &&
                  got[2] == std::make_pair(hd, std::string("written")));
            JsonValue g = parsed(call(*s.core, {{"cmd", "get"}, {"id", rq}}));
            const JsonValue* gm = g.get("messages");
            CHECK(gm && gm->type == JsonValue::Type::Array && gm->arr.size() == 1 &&
                  str(gm->arr[0], "state") == "written");
            CHECK(s.core->cancel(q1, &err));
            release_emcon(*s.core);
        }

        std::string pr = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "routing"}, {"service", "mars"}});
        const std::string sid = str(parsed(pr), "prepare_id");
        s.now = s.now + 2;
        CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", sid}, {"confirm", "Y"}})));
        CHECK(s.gk->standing_on("routing"));
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        CHECK(f.count("key") == 0 && s.state(rq) == "written" && s.state(hd) == "written");

        // The operator's y keys each, as a local key with a token.
        for (const std::string& id : {rq, hd}) {
            JsonValue v = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}}));
            const std::string pid = str(v, "prepare_id");
            CHECK(!pid.empty());
            s.now = s.now + 2;
            CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}})));
            auto k = f.last("key");
            CHECK(k && !sub(*k, "control").get("standing") && ctl(*k, "control") == "local");
            CHECK(wait_for([&] { return s.state(id) == "sent"; }, 5000));
        }
    }

    // ---- a message handed down is not requeued, and is not handed down twice:
    // the controller has it until its result comes (docs/api.md, "hold, release, cancel, requeue")
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "H", "HHH", sock);
        f.outbox = s.gc.outbox_dir;
        f.key_ms = 1500;  // accepted at once; the result file comes 1.5 s later
        f.hold_result = true;  // and not before the refusals below are seen
        f.start();
        s.set_channel(f, "P1");
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.live.clear();
        }
        const std::string id = s.written("FARSTN", "HANDED DOWN ONCE");
        const std::string pid = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}})), "prepare_id");
        s.now = s.now + 2;
        CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}})));
        CHECK(f.count("key") == 1 && s.state(id) == "written");
        // Handed down, no result yet: requeue is refused, with the reason.
        std::string rep = call(*s.core, {{"cmd", "requeue"}, {"id", id}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "handed to the station controller") &&
              has(str(parsed(rep), "error"), "wait for its result"));
        CHECK(!ok(call(*s.core, {{"cmd", "hold"}, {"id", id}})) && !ok(call(*s.core, {{"cmd", "release"}, {"id", id}})));
        // Nothing moved: still written, the same burst, and not submitted again.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(s.state(id) == "written" && f.count("key") == 1);
        // The result comes back sent: nothing to requeue.
        f.hold_result = false;
        CHECK(wait_for([&] { return s.state(id) == "sent"; }, 5000));
        CHECK(f.count("key") == 1);

        // A cancel cannot stop a key that is under way, so it does not answer "ok"
        // while the result can still come: it says where the message is, and the
        // state then follows what was transmitted (mARScom-network #34).
        f.key_ms = 800;
        f.hold_result = true;  // still handed down when it is cancelled
        const std::string idc = s.written("FARSTN", "CANCELLED WHILE HANDED DOWN");
        const std::string pc = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", idc}})), "prepare_id");
        s.now = s.now + 2;
        CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pc}, {"confirm", "Y"}})));
        CHECK(f.count("key") == 2);
        rep = call(*s.core, {{"cmd", "cancel"}, {"id", idc}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "is already with the transmitter and can be on the air") &&
              has(str(parsed(rep), "error"), "cancel it again"));
        CHECK(s.state(idc) == "written");
        CHECK(has(s.events_text(), "not done: it was already handed to the station controller"));
        f.hold_result = false;
        CHECK(wait_for([&] { return s.state(idc) == "sent"; }, 5000));  // it was keyed

        // No result in the wait time: cancel is the way out, and the log says the
        // message may have been transmitted. A result that says keyed, late as it
        // is, shows it as sent.
        s.core->set_cancel_wait(0);
        f.hold_result = true;
        const std::string idw = s.written("FARSTN", "NO RESULT IN TIME");
        const std::string pw = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", idw}})), "prepare_id");
        s.now = s.now + 2;
        CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pw}, {"confirm", "Y"}})));
        CHECK(ok(call(*s.core, {{"cmd", "cancel"}, {"id", idw}})) && s.state(idw) == "cancelled");
        CHECK(has(s.events_text(), "no result came, so it may have been transmitted"));
        f.hold_result = false;
        CHECK(wait_for([&] { return s.state(idw) == "sent"; }, 5000));
        s.core->set_cancel_wait(300);
        f.key_ms = 1500;

        // The controller refuses it (the token was spent): failed, and now requeue works.
        const std::string id2 = s.written("FARSTN", "REFUSED THEN REQUEUED");
        const std::string p2 = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id2}})), "prepare_id");
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.live.clear();
        }
        s.now = s.now + 2;
        const int keys_before = f.count("key");
        f.hold_result = true;
        CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", p2}, {"confirm", "Y"}})));
        CHECK(!ok(call(*s.core, {{"cmd", "requeue"}, {"id", id2}})));
        CHECK(f.count("key") == keys_before + 1);
        f.hold_result = false;
        CHECK(wait_for([&] { return s.state(id2) == "failed"; }, 5000));
        CHECK(f.count("key") == keys_before + 1);
        CHECK(ok(call(*s.core, {{"cmd", "requeue"}, {"id", id2}})));
        CHECK(wait_for([&] { return s.state(id2) == "written"; }, 10000));
        // Rewritten, it waits for a new y: nothing is handed down on its own.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(f.count("key") == keys_before + 1);
    }

    // ---- a net tape sent from the form (net_tape, send=Y) is the operator's own send:
    // every copy, and every part of a long one, waits written for the y; a standing
    // grant keys none of them, and the y hands down that one copy only
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "T", "TTT", sock);
        f.outbox = s.gc.outbox_dir;
        f.start();
        s.set_channel(f, "P1");
        // The keymaster's own keyring and identity, and a made-up member's card.
        auto kr = std::make_shared<keys::Keyring>((base / "T" / "TTT.keys").string());
        std::string err;
        kr->load(&err);
        s.core->set_keyring(kr);
        auto me = std::make_shared<station::Identity>();
        CHECK(station::make_identity("TTT", static_cast<int64_t>(std::time(nullptr)), *me, &err));
        s.core->set_identity(me, (base / "T" / "TTT.id").string());
        station::Identity member;
        CHECK(station::make_identity("FARSTN", static_cast<int64_t>(std::time(nullptr)), member, &err));
        CHECK(ok(call(*s.core, {{"cmd", "card_import"}, {"text", station::format_card(member)}})));
        CHECK(ok(call(*s.core, {{"cmd", "card_check"}, {"station", "FARSTN"},
                                {"fingerprint", station::fingerprint(station::card_of(member))}})));
        // Standing machine on: it keys automatic sends, and must not key these.
        auto grant = [&](const std::string& mode) {
            const std::string pid = str(parsed(call(*s.core, {{"cmd", "standing_prepare"}, {"mode", mode}, {"service", "mars"}})), "prepare_id");
            s.now = s.now + 2;
            return !pid.empty() && ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}}));
        };
        CHECK(grant("machine") && s.gk->standing_on("machine"));

        JsonValue r = parsed(call(*s.core, {{"cmd", "net_tape"}, {"service", "mars"}, {"net", "Practice Net"},
                                            {"days", "31"}, {"members", "FARSTN"}, {"send", "Y"}}));
        CHECK(flag(r, "ok"));
        const JsonValue* sealed = r.get("sealed");
        const JsonValue* first = sealed && sealed->is_array() && !sealed->arr.empty() ? &sealed->arr[0] : nullptr;
        std::vector<std::string> ids;
        if (first && first->get("ids"))
            for (auto& x : first->get("ids")->arr) ids.push_back(x.s);
        CHECK(ids.size() >= 2);  // a month of keys goes in parts
        for (auto& id : ids) CHECK(wait_for([&] { return s.state(id) == "written"; }, 15000));
        // Standing machine is on and the burst is written: still nothing handed down.
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        CHECK(f.count("key") == 0 && f.count("prepare") == 1);  // the one prepare is the grant's
        for (auto& id : ids) CHECK(s.state(id) == "written");
        // The kiosk's y on the first copy hands down that copy only.
        if (ids.size() >= 2) {
            const std::string pid = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", ids[0]}})), "prepare_id");
            CHECK(!pid.empty());
            s.now = s.now + 2;
            CHECK(f.count("key") == 0);
            CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}})));
            CHECK(f.count("key") == 1);
            auto k = f.last("key");
            CHECK(k && ctl(*k, "token") != "" && !sub(*k, "control").get("standing"));
            CHECK(wait_for([&] { return s.state(ids[0]) == "sent"; }, 5000));
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            CHECK(f.count("key") == 1);
            for (size_t i = 1; i < ids.size(); ++i) CHECK(s.state(ids[i]) == "written");
        }
    }

    // ---- the operator's n undoes what came before the y (phoenix_nest_mars#4):
    // a qsl receipt is cancelled and its QSL mark cleared; a message a release
    // or a requeue took from held is held again. Expiry and a closed
    // connection undo the same way; the y changes nothing from before.
    {
        FakeController f;
        f.sock = sock;
        Station s(base / "Y", "YYY", sock);
        f.outbox = s.gc.outbox_dir;
        f.start();
        s.set_channel(f, "P1");
        const fs::path db = s.dir / "YYY.db";
        // A plain ACP 127 message received from a made-up station.
        // text: the body, when not that ACP 127 message; state: the store's.
        auto received = [&](const std::string& id, const std::string& serial, const std::string& text = "",
                            const std::string& state = "received") {
            sqlite3* h = nullptr;
            sqlite3_open(db.c_str(), &h);
            sqlite3_busy_timeout(h, 5000);
            const std::string body = !text.empty() ? text : "VZCZC\r\nRR YYY DE FARSTN #" + serial + " 3331200\r\nR 291200Z NOV 2099\r\n"
                                     "FM FARSTN\r\nTO YYY\r\nBT\r\nUNCLAS\r\nA LINE FOR A RECEIPT\r\nBT\r\nNNNN\r\n";
            sqlite3_stmt* st = nullptr;
            sqlite3_prepare_v2(h,
                               "INSERT INTO messages (id, direction, src, dst, prec, body, state, created_at, updated_at,"
                               " world) VALUES (?, 'in', 'FARSTN', 'YYY', 'R', ?, ?, 1, 1, 'mars')",
                               -1, &st, nullptr);
            sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_blob(st, 2, body.data(), static_cast<int>(body.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, state.c_str(), -1, SQLITE_TRANSIENT);
            CHECK(sqlite3_step(st) == SQLITE_DONE);
            sqlite3_finalize(st);
            sqlite3_close(h);
        };
        auto qsl_at = [&](const std::string& id) {
            sqlite3* h = nullptr;
            sqlite3_open(db.c_str(), &h);
            sqlite3_busy_timeout(h, 5000);
            sqlite3_stmt* st = nullptr;
            long long at = -1;
            if (sqlite3_prepare_v2(h, "SELECT qsl_at FROM inbox_flags WHERE msg_id = ?", -1, &st, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(st) == SQLITE_ROW) at = sqlite3_column_int64(st, 0);
            }
            sqlite3_finalize(st);
            sqlite3_close(h);
            return at;
        };
        auto inbox_state = [&](const std::string& id) {
            JsonValue g = parsed(call(*s.core, {{"cmd", "get"}, {"id", id}}));
            const JsonValue* in = g.get("inbox");
            return in && in->is_array() && !in->arr.empty() ? str(in->arr[0], "state") : std::string();
        };
        // qsl with send=Y: the receipt's id, once its burst is written.
        auto receipt = [&](const std::string& id) {
            JsonValue q = parsed(call(*s.core, {{"cmd", "qsl"}, {"id", id}, {"send", "Y"}}));
            const std::string out = str(q, "out_id");
            CHECK(flag(q, "ok") && flag(q, "marked") && flag(q, "sent") && !out.empty());
            if (out.empty()) std::cerr << "  qsl: " << str(q, "error") << str(q, "not_sent") << "\n";
            CHECK(wait_for([&] { return s.state(out) == "written"; }, 10000));
            return out;
        };
        auto prepare = [&](const std::string& id) {
            const std::string pid = str(parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}})), "prepare_id");
            CHECK(!pid.empty());
            return pid;
        };
        auto answer_n = [&](const std::string& pid) {
            std::string rep = call(*s.core, {{"cmd", "key_cancel"}, {"prepare_id", pid}});
            CHECK(ok(rep) && flag(parsed(rep), "dropped"));
        };
        auto answer_y = [&](const std::string& pid) {
            s.now = s.now + 2;
            CHECK(ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", pid}, {"confirm", "Y"}})));
        };
        // A held message of ours, released or requeued, written for its y.
        auto from_held = [&](const std::string& body, bool requeue) {
            std::string err;
            SendOpts hold = SendOpts::in("mars");
            hold.held = true;
            const std::string id = s.core->submit("FARSTN", 'R', body, &err, hold);
            CHECK(!id.empty() && s.state(id) == "held");
            CHECK(requeue ? s.core->requeue(id, &err) : s.core->release(id, &err));
            CHECK(wait_for([&] { return s.state(id) == "written"; }, 10000));
            return id;
        };

        // n on a qsl receipt: the receipt is cancelled, the mark cleared, nothing keyed.
        received("PLAIN-YQ1", "0001");
        const std::string r1 = receipt("PLAIN-YQ1");
        CHECK(qsl_at("PLAIN-YQ1") > 0 && inbox_state("PLAIN-YQ1") == "QSL");
        answer_n(prepare(r1));
        CHECK(s.state(r1) == "cancelled");
        CHECK(qsl_at("PLAIN-YQ1") == 0 && inbox_state("PLAIN-YQ1") != "QSL");
        CHECK(has(s.events_text(), "QSL receipt cancelled: the operator answered n"));
        CHECK(has(s.events_text(), "QSL mark cleared: the operator answered n to the receipt " + r1));
        // A qsl again: marked again, and a new receipt.
        const std::string r1b = receipt("PLAIN-YQ1");
        CHECK(r1b != r1 && qsl_at("PLAIN-YQ1") > 0);
        CHECK(ok(call(*s.core, {{"cmd", "cancel"}, {"id", r1b}})));

        // A message marked QSL before: n cancels the receipt, the earlier mark stays.
        received("PLAIN-YQ2", "0002");
        CHECK(flag(parsed(call(*s.core, {{"cmd", "qsl"}, {"id", "PLAIN-YQ2"}})), "marked"));  // send=N marks
        const long long marked = qsl_at("PLAIN-YQ2");
        CHECK(marked > 0);
        const std::string r2 = receipt("PLAIN-YQ2");
        answer_n(prepare(r2));
        CHECK(s.state(r2) == "cancelled" && qsl_at("PLAIN-YQ2") == marked);

        // A y left unanswered past its life: the same as n, without any call.
        received("PLAIN-YQ3", "0003");
        const std::string r3 = receipt("PLAIN-YQ3");
        prepare(r3);
        s.now = s.now + 121;
        CHECK(wait_for([&] { return s.state(r3) == "cancelled"; }, 5000));
        CHECK(qsl_at("PLAIN-YQ3") == 0);
        CHECK(has(s.events_text(), "QSL receipt cancelled: the y expired unanswered"));

        // send=Y on a message that takes no receipt changes nothing: no mark, no
        // in-box row, no receipt; the answer says why.
        auto no_receipt = [&](const std::string& id, const std::string& why) {
            const int queued = static_cast<int>(s.core->list(1000).size());
            JsonValue q = parsed(call(*s.core, {{"cmd", "qsl"}, {"id", id}, {"send", "Y"}}));
            CHECK(flag(q, "ok") && q.get("marked") && !flag(q, "marked") && !flag(q, "sent") &&
                  str(q, "out_id").empty() && has(str(q, "not_sent"), why));
            CHECK(qsl_at(id) == -1 && inbox_state(id) != "QSL");
            CHECK(static_cast<int>(s.core->list(1000).size()) == queued);
        };
        received("PLAIN-YQ6", "0006", "FARSTN DE YYY // NOT ACP 127 AT ALL // 1200Z K");
        no_receipt("PLAIN-YQ6", "only ACP 127 traffic takes a QSL receipt");
        // An unverified modem decode in ACP 127 form takes none: the row read from it does.
        received("DEC-0123456789AB", "0008", "", "unverified");
        no_receipt("DEC-0123456789AB", "an unverified modem decode takes no receipt");
        // A framed (PNA1) message takes the receipt too: the frame ACK is Data
        // link, the receipt Transport. Stored with no ACK record: frame_ack none.
        received("FARSTN-0007", "0007");
        {
            JsonValue q = parsed(call(*s.core, {{"cmd", "qsl"}, {"id", "FARSTN-0007"}, {"send", "Y"}}));
            const std::string r7 = str(q, "out_id");
            CHECK(flag(q, "ok") && flag(q, "marked") && flag(q, "sent") && !r7.empty());
            CHECK(str(q, "frame_ack") == "none");
            CHECK(wait_for([&] { return s.state(r7) == "written"; }, 10000));
            // K again while it waits for its y: already sent, nothing new.
            const int queued = static_cast<int>(s.core->list(1000).size());
            JsonValue a = parsed(call(*s.core, {{"cmd", "qsl"}, {"id", "FARSTN-0007"}, {"send", "Y"}}));
            CHECK(flag(a, "ok") && !flag(a, "marked") && !flag(a, "sent") &&
                  str(a, "not_sent") == "a receipt for it was already sent: " + r7 + " is written" &&
                  str(a, "receipt_id") == r7);
            CHECK(static_cast<int>(s.core->list(1000).size()) == queued);
            // n cancels it and clears the mark; K again queues a new one.
            answer_n(prepare(r7));
            CHECK(s.state(r7) == "cancelled" && qsl_at("FARSTN-0007") == 0);
            const std::string r7b = receipt("FARSTN-0007");
            CHECK(r7b != r7 && qsl_at("FARSTN-0007") > 0);
            CHECK(ok(call(*s.core, {{"cmd", "cancel"}, {"id", r7b}})));
        }
        // send=N on it still marks it.
        CHECK(flag(parsed(call(*s.core, {{"cmd", "qsl"}, {"id", "FARSTN-0007"}})), "marked"));
        CHECK(qsl_at("FARSTN-0007") > 0 && inbox_state("FARSTN-0007") == "QSL");

        // y on a qsl receipt: keyed and sent, the mark stays, as before.
        received("PLAIN-YQ4", "0004");
        const std::string r4 = receipt("PLAIN-YQ4");
        const int keys0 = f.count("key");
        answer_y(prepare(r4));
        CHECK(f.count("key") == keys0 + 1);
        CHECK(wait_for([&] { return s.state(r4) == "sent"; }, 5000));
        CHECK(qsl_at("PLAIN-YQ4") > 0 && inbox_state("PLAIN-YQ4") == "QSL");

        // n on a release from held: held again, and it may be released again.
        const std::string h1 = from_held("RELEASED THEN N", false);
        answer_n(prepare(h1));
        CHECK(s.state(h1) == "held");
        CHECK(has(s.events_text(), "held again: the operator answered n"));
        CHECK(ok(call(*s.core, {{"cmd", "release"}, {"id", h1}})));
        CHECK(wait_for([&] { return s.state(h1) == "written"; }, 10000));
        // y on a release from held: keyed and sent, as before.
        const int keys1 = f.count("key");
        answer_y(prepare(h1));
        CHECK(f.count("key") == keys1 + 1);
        CHECK(wait_for([&] { return s.state(h1) == "sent"; }, 5000));

        // n on a requeue from held: held again. y on one: sent.
        const std::string h2 = from_held("REQUEUED THEN N", true);
        answer_n(prepare(h2));
        CHECK(s.state(h2) == "held");
        const std::string h3 = from_held("REQUEUED THEN Y", true);
        const int keys2 = f.count("key");
        answer_y(prepare(h3));
        CHECK(f.count("key") == keys2 + 1);
        CHECK(wait_for([&] { return s.state(h3) == "sent"; }, 5000));

        // A newer prepare of the same burst is no n: still written; n on it holds it.
        const std::string h4 = from_held("PREPARED TWICE", false);
        prepare(h4);
        const std::string p4 = prepare(h4);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(s.state(h4) == "written");
        answer_n(p4);
        CHECK(s.state(h4) == "held");

        // The dialog's connection closes (a page reloaded with it open): held again.
        const std::string h5 = from_held("CONNECTION CLOSED", true);
        std::thread([&] {
            KeyConnection kc;
            prepare(h5);
        }).join();
        CHECK(wait_for([&] { return s.state(h5) == "held"; }, 5000));

        // A message never held, answered n: it stays written, as before.
        const std::string w1 = s.written("FARSTN", "WRITTEN NOT HELD");
        answer_n(prepare(w1));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(s.state(w1) == "written");
        CHECK(no_secret(s.events_text(), f));
    }

    // ---- a station with no controller at all: the calls say so, status says why
    {
        GreybeardConfig gc;
        fs::path d = base / "D";
        fs::create_directories(d / "outbox");
        gc.mode = "600S";
        gc.tx_cmd = {"python3", "-I", kSrc + "/tools/stub_gale_tx.py"};
        gc.captures_dir = (d / "cap").string();
        gc.work_dir = (d / "work").string();
        gc.outbox_dir = (d / "outbox").string();
        gc.state_file = (d / "seen.txt").string();
        CoreConfig cc{"DDD", (d / "DDD.db").string(), 3, 1, true};
        Core c(cc, std::make_unique<GreybeardModem>(gc));
        c.set_services(test_services());
        start_released(c);
        CHECK(!ok(call(c, {{"cmd", "key_status"}})));
        JsonValue v = parsed(call(c, {{"cmd", "status"}}));
        CHECK(str(sub(v, "keying"), "controller") == "none" && str(sub(v, "keying"), "gale_key") == "none");
        c.stop();
    }

    fs::remove_all(base);
    return check::report("test_gale_key");
}
