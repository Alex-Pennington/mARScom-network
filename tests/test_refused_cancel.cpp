// A cancel refused because the transmitter has the message, on a message that the BBS
// routed (mARScom-network#34; 391fcd1, 52a8bd1). Real core code; only the station
// controller is faked, as in test_sis_controller.cpp, whose fake controller and station
// this file repeats (one test does not include another). Every call is made up; the
// channel plan holds only made-up dial values, as in test_sis_controller.
//
// Wanted: when the operator's cancel was refused because the transmitter had the copy,
// and that transmission then fails, NO new copy goes to the rule's next address. Shown
// with the standing routing grant on, with it off (the operator's y), with the BBS's
// routing switched off and on again around the failure, and across a restart of the core
// between the failure and the next BBS pump. A control case first: with no cancel, a
// failed copy still goes on to the next address, as test_route_next shows on a loopback
// link.
#include "../src/api_server.h"
#include "../src/bbs.h"
#include "../src/core.h"
#include "../src/gale_key.h"
#include "../src/greybeard_modem.h"
#include "../src/json.h"
#include "../src/ops.h"
#include "../src/s5066.h"
#include "../src/s5066_client.h"
#include "../src/sha256.h"
#include "check.h"
#include "services_fixture.h"

#include <sqlite3.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <tuple>
#include <vector>

using namespace pna;
namespace fs = std::filesystem;

// Every wait is for something that must happen, so its limit only ends a run
// that has failed. A slow computer gets far longer than `ms` (at least kSlowMs); a fast
// one goes on as soon as the thing has happened. Each wait here is for an event of a few
// seconds, so the floor is 4 minutes, not the hour of test_sis_controller: a failed wait
// ends its case in minutes.
static constexpr int kSlowMs = 240000;
static bool wait_for(const std::function<bool()>& cond, int ms) {
    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(ms, kSlowMs));
    while (std::chrono::steady_clock::now() < until) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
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
static JsonValue parsed(const std::string& s) {
    JsonValue v;
    parse_json(s, v);
    return v;
}
static bool ok(const std::string& reply) { return flag(parsed(reply), "ok"); }
static long long num(const JsonValue& v, const char* k) {
    const JsonValue* x = v.is_object() ? v.get(k) : nullptr;
    return x && x->type == JsonValue::Type::Number ? static_cast<long long>(x->n) : -999;
}
// A check in the setup of a case: a failure is counted and printed as CHECK does, and ends
// the case at once (the exception is caught in run_case), so a later wait that can only
// fail does not run on.
struct SetupFailed {};
#define SETUP(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            ++check::failures();                                                              \
            std::cout << __FILE__ << ":" << __LINE__ << ": CHECK failed (case ends): " #cond "\n"; \
            throw SetupFailed{};                                                              \
        }                                                                                     \
    } while (0)
static void run_case(const char* name, const std::function<void()>& body) {
    try {
        body();
    } catch (const SetupFailed&) {
        std::cout << "  case " << name << " ended at a failed setup check\n";
    }
}
static bool has(const std::string& s, const std::string& p) { return s.find(p) != std::string::npos; }

static int listen_on(const fs::path& p) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, p.c_str(), sizeof a.sun_path - 1);
    ::unlink(p.c_str());
    SETUP(p.string().size() < sizeof a.sun_path);
    SETUP(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
    SETUP(::listen(fd, 8) == 0);
    return fd;
}

// ---------------------------------------------------------------- the fake controller

struct FakeController {
    struct Bind {
        std::string service;
        uint8_t sap = 0, tx_mode = 0, confirm = 0;
    };
    struct Req {
        std::string service;
        uint8_t sap = 0;  // the connection's bound SAP
        s5066::Prim p;
        int fd = -1;
        bool answered = false;
    };
    fs::path dir;
    uint16_t bind_mtu = 2048;
    std::map<std::string, std::string> send_channel{{"mars", "P1"}, {"amateur", "AMX"}};
    // confirm, reject, hold, drop (the connection closes on the request), drop-keyed (it
    // closes after the key: status.last says keyed, and no answer was sent)
    std::string mode = "confirm";
    std::string radio_channel = "P1", radio_service = "mars";  // where the transmitting radio is
    std::optional<bool> no_radio;                              // status "no_radio"; absent when not set
    std::string reject_why = "refused: channel P1: passband outside the data segments of service mars";
    std::mutex mu;
    std::vector<Bind> binds;
    std::vector<uint8_t> sis_types;  // every primitive type received on a SIS socket
    int unbound_sends = 0;
    std::vector<Req> reqs;
    std::vector<JsonValue> json;  // every local request
    std::vector<std::string> last;  // status.last entries, JSON text, newest first
    std::string linked = "[]";      // status.linked, JSON text (greybeard-ale tools/arq_ctl.py adds arq)
    // status.heard (docs/api.md, In box, "reception"): the bursts gale-rx heard, newest first.
    struct Heard {
        long long seq = 0;
        std::string boot = "BOOT-1", data, service = "mars";
        std::string channel = "CH-A", radio = "rx-1", waveform = "110A", mode = "600S", interleave = "S";
        long long rate_bps = 600;
        std::string quality = "12.5";  // JSON text: a number, or "null"
        std::string carrier = "2099-01-01T00:00:01.250Z", last_data = "2099-01-01T00:00:03.500Z",
                    no_carrier = "2099-01-01T00:00:03.750Z";
        long long delivered = 1;
        std::string check;  // JSON text of the entry's content check; "" for none (an older gale-rx)
    };
    std::vector<Heard> heard;
    bool repeats_recipient = true;  // false: an older controller, which ignores the field
    bool promote = false;           // a non-ARQ request went on the 5066 link: status.last says delivered, by ARQ
    bool needs_modes = false;       // it refuses metadata for a service with no payload modes, as an older one does
    bool status_silent = false;  // status gets no answer
    std::function<void()> on_status;  // run once, as the next status arrives (under no lock)
    std::function<void()> after_metadata;  // moved to on_status when metadata arrives: run at the status after it
    std::atomic<bool> run{false};
    std::vector<int> lfds;
    std::vector<std::string> lnames;  // the service of each SIS listener ("" the local socket)
    std::vector<std::thread> threads;
    std::vector<int> conns;
    // Each bound SIS connection: its service, its SAP and its descriptor.
    struct Conn {
        std::string service;
        uint8_t sap = 0;
        int fd = -1;
    };
    std::vector<Conn> sis_conns;

    void start(const std::vector<std::string>& services) {
        run = true;
        for (auto& s : services) {
            lfds.push_back(listen_on(dir / ("sis-" + s + ".sock")));
            lnames.push_back(s);
        }
        lfds.push_back(listen_on(dir / "control.sock"));
        lnames.push_back("");
        threads.emplace_back([this] { accept_loop(); });
    }
    void stop() {
        if (!run.exchange(false)) return;
        for (auto& t : threads) t.join();
        for (int f : lfds) ::close(f);
        std::lock_guard<std::mutex> g(mu);
        for (int c : conns) ::close(c);
    }
    ~FakeController() { stop(); }

    void accept_loop() {
        std::vector<std::thread> mine;
        while (run) {
            fd_set r;
            FD_ZERO(&r);
            int mx = 0;
            for (int f : lfds) {
                FD_SET(f, &r);
                mx = std::max(mx, f);
            }
            timeval tv{0, 50000};
            if (::select(mx + 1, &r, nullptr, nullptr, &tv) <= 0) continue;
            for (size_t i = 0; i < lfds.size(); ++i) {
                if (!FD_ISSET(lfds[i], &r)) continue;
                int c = ::accept(lfds[i], nullptr, nullptr);
                if (c < 0) continue;
                if (lnames[i].empty()) {
                    local(c);
                    continue;
                }
                {
                    std::lock_guard<std::mutex> g(mu);
                    conns.push_back(c);
                }
                mine.emplace_back([this, c, s = lnames[i]] { sis(c, s); });
            }
        }
        for (auto& t : mine) t.join();
    }

    std::string status_text() {
        JsonWriter w;
        w.begin_object().field("ok", true);
        // As greybeard-ale tools/gale_rx.py req_status: the transmitting radio,
        // and a receive-only one driven by the scanner.
        w.begin_array("radios")
            .begin_object()
            .field("radio", "rsp2")
            .field("transmit", false)
            .field_null("radioChannel")
            .field_null("service")
            .field("radioKeyed", false)
            .field_null("claim")
            .field("driver", "ale-scan")
            .end_object()
            .begin_object()
            .field("radio", "ft897d")
            .field("transmit", true)
            .field("radioChannel", radio_channel)
            .field("service", radio_service)
            .field("since", "2026-11-27T10:00:00Z")
            .field("source", "schedule")
            .field("radioKeyed", false)
            .field_null("claim")
            .end_object()
            .end_array();
        w.begin_object("send_channel");
        for (auto& [k, v] : send_channel)
            if (v.empty()) w.field_null(k);
            else w.field(k, v);
        w.end_object();
        if (no_radio) w.field("no_radio", *no_radio);
        w.begin_array("waiting");
        for (auto& [k, v] : send_channel)
            if (v.empty())
                w.begin_object().field("service", k).field("why", "no channel for service " + k + " (no park)").end_object();
        w.end_array().end_object();
        std::string out = w.str();
        out.pop_back();  // the closing brace: "last" goes in by hand
        out += ",\"linked\":" + linked + ",\"last\":[";
        for (size_t i = 0; i < last.size(); ++i) out += (i ? "," : "") + last[i];
        out += "],\"heard\":[";
        for (size_t i = 0; i < heard.size(); ++i) {
            const Heard& h = heard[i];
            JsonWriter e;
            e.begin_object()
                .field("seq", h.seq)
                .field("boot", h.boot)
                .field("sha256", sha256_hex(h.data))
                .field("bytes", static_cast<long long>(h.data.size()))
                .field("service", h.service);
            if (h.channel.empty()) e.field_null("channel");
            else e.field("channel", h.channel);
            e.field("radio", h.radio).field("waveform", h.waveform).field("mode", h.mode);
            if (h.rate_bps > 0) e.field("rate_bps", h.rate_bps);
            if (!h.check.empty()) e.raw("check", h.check);
            e.field("interleave", h.interleave).raw("quality_db", h.quality).field("carrier_utc", h.carrier)
                .field("last_data_utc", h.last_data).field("no_carrier_utc", h.no_carrier).field("time_basis", "rtcp")
                .field("delivered", h.delivered)
                .end_object();
            out += (i ? "," : "") + e.str();
        }
        out += "]}";
        return out;
    }

    void local(int c) {
        std::string buf;
        char ch[4096];
        while (buf.find('\n') == std::string::npos) {
            ssize_t k = ::recv(c, ch, sizeof ch, 0);
            if (k <= 0) break;
            buf.append(ch, static_cast<size_t>(k));
        }
        JsonValue req;
        parse_json(buf.substr(0, buf.find('\n')), req);
        std::function<void()> hook;
        if (str(req, "cmd") == "status") {
            std::lock_guard<std::mutex> g(mu);
            hook.swap(on_status);
        }
        if (hook) hook();
        std::string reply;
        {
            std::lock_guard<std::mutex> g(mu);
            json.push_back(req);
            const std::string cmd = str(req, "cmd");
            if (cmd == "status" && status_silent) {
                ::close(c);
                return;
            }
            if (cmd == "status") reply = status_text();
            else if (cmd == "prepare" && str(req, "kind").rfind("standing:", 0) == 0) {
                // Stays local: gale-key's standing prepare, passed on with its token.
                JsonWriter w;
                w.begin_object()
                    .field("ok", true)
                    .field("token", "TOK-STANDING-1")
                    .field("expires_s", 120)
                    .begin_object("confirm")
                    .field("service", str(req, "service"))
                    .end_object()
                    .end_object();
                reply = w.str();
            } else if (cmd == "prepare") reply = R"({"ok":false,"reason":"prepare is for standing:MODE only"})";
            else if (cmd == "grant")
                reply = str(req, "token") == "TOK-STANDING-1" ? R"({"ok":true})"
                                                              : R"({"ok":false,"reason":"grant needs the standing prepare's token"})";
            else if (cmd == "sis_payload_mode") {
                if (after_metadata) std::swap(on_status, after_metadata);
                const auto* sap = req.get("sap");
                const bool automatic = sap && sap->type == JsonValue::Type::Number && sap->n == 14;
                JsonWriter w;
                w.begin_object().field("ok", true);
                if (repeats_recipient) w.field("recipient", str(req, "recipient"));
                w.end_object();
                reply = str(req, "sha256").size() == 64 && (!automatic || !str(req, "standing").empty())
                            ? w.str()
                            : R"({"ok":false,"reason":"submission metadata is incomplete"})";
                if (needs_modes && !automatic && str(req, "payload_mode").empty() && str(req, "arq_peer").empty())
                    reply = R"({"ok":false,"reason":"payload mode is not configured for this service"})";
            } else if (cmd == "revoke") reply = R"({"ok":true})";
            else reply = R"({"ok":false,"reason":"not a request the core sends"})";
        }
        reply += "\n";
        (void)::send(c, reply.data(), reply.size(), MSG_NOSIGNAL);
        ::close(c);
    }

    // Writes the answer for one request, after putting it in status.last.
    void answer(Req& r, bool confirm, uint8_t reason = 0) {
        const std::string sha = sha256_hex(r.p.data);
        JsonWriter e;
        e.begin_object()
            .field("send", "K-1")
            .field("sha256", sha)
            .field("service", r.service)
            .field("channel", send_channel[r.service])
            .field("result", !confirm ? "refused" : promote || r.p.service.tx_mode == s5066::kArq ? "delivered" : "keyed")
            .field("arq", promote || r.p.service.tx_mode == s5066::kArq)
            .field("why", confirm ? std::string() : reject_why)
            .end_object();
        last.insert(last.begin(), e.str());
        // As the controller's SIS server: a copy of the U_PDU, its first 2048 bytes.
        const std::string part = r.p.data.substr(0, 2048);
        std::string out;
        if (!confirm) out = s5066::unidata_rejected(reason, r.sap, s5066::kBroadcastAddress, part);
        else if (r.p.service.tx_mode == s5066::kArq)
            out = s5066::unidata_confirm(r.sap, s5066::kBroadcastAddress, part);
        else out = s5066::local_sent(r.p.data);
        (void)::send(r.fd, out.data(), out.size(), MSG_NOSIGNAL);
        r.answered = true;
    }
    // A status.last entry written by hand, newest first: what the controller holds for a frame.
    void note_last(const std::string& frame, const std::string& service, const std::string& result,
                   const std::string& why = "") {
        std::lock_guard<std::mutex> g(mu);
        put_last(frame, service, result, why);
    }
    // The same, for a caller holding mu.
    void put_last(const std::string& frame, const std::string& service, const std::string& result,
                  const std::string& why = "") {
        JsonWriter e;
        e.begin_object()
            .field("send", "K-2")
            .field("sha256", sha256_hex(frame))
            .field("service", service)
            .field("channel", send_channel[service])
            .field("result", result)
            .field("why", why)
            .end_object();
        last.insert(last.begin(), e.str());
    }
    void clear_last() {
        std::lock_guard<std::mutex> g(mu);
        last.clear();
    }
    // Answers the oldest request still waiting.
    bool answer_one(bool confirm) {
        std::lock_guard<std::mutex> g(mu);
        for (auto& r : reqs)
            if (!r.answered) {
                answer(r, confirm);
                return true;
            }
        return false;
    }

    void sis(int c, const std::string& service) {
        s5066::Reader rd;
        uint8_t bound = 0;
        char ch[8192];
        while (run) {
            fd_set r;
            FD_ZERO(&r);
            FD_SET(c, &r);
            timeval tv{0, 50000};
            if (::select(c + 1, &r, nullptr, nullptr, &tv) <= 0) continue;
            ssize_t k = ::recv(c, ch, sizeof ch, 0);
            if (k <= 0) return;
            for (auto& raw : rd.feed(std::string(ch, static_cast<size_t>(k)))) {
                s5066::Prim p;
                if (!s5066::parse(raw, p)) continue;
                std::lock_guard<std::mutex> g(mu);
                sis_types.push_back(p.type);
                if (p.type == s5066::kBindRequest) {
                    binds.push_back(Bind{service, p.sap, p.service.tx_mode, p.service.confirm});
                    std::string out;
                    if (bound) out = s5066::bind_rejected(0);  // a second bind on a bound connection
                    else if (p.sap != 13 && p.sap != 14) out = s5066::bind_rejected(2);  // A.2.1.4: invalid SAP
                    else {
                        bound = p.sap;
                        sis_conns.push_back(Conn{service, p.sap, c});
                        out = s5066::bind_accepted(p.sap, bind_mtu);
                    }
                    (void)::send(c, out.data(), out.size(), MSG_NOSIGNAL);
                } else if (p.type == s5066::kUnidataRequest) {
                    reqs.push_back(Req{service, bound, p, c, false});
                    if (!bound) {
                        ++unbound_sends;  // a U_PDU before any bind: rejected, reason 0
                        const std::string out = s5066::unidata_rejected(0, p.sap, p.dst, p.data.substr(0, 2048));
                        (void)::send(c, out.data(), out.size(), MSG_NOSIGNAL);
                        reqs.back().answered = true;
                    } else if (mode == "confirm") answer(reqs.back(), true);
                    else if (mode == "reject") answer(reqs.back(), false, 0);
                    else if (mode == "drop" || mode == "drop-keyed") {
                        if (mode == "drop-keyed") put_last(p.data, service, "keyed");
                        ::shutdown(c, SHUT_RDWR);
                        return;
                    }
                }
            }
        }
    }

    // As gale-rx: an entry written before its indication, newest first.
    void put_heard(const Heard& h) {
        std::lock_guard<std::mutex> g(mu);
        heard.insert(heard.begin(), h);
        if (heard.size() > 20) heard.pop_back();
    }
    // The content check's result, later, on the same entry.
    void set_check(long long seq, const std::string& check) {
        std::lock_guard<std::mutex> g(mu);
        for (auto& h : heard)
            if (h.seq == seq) h.check = check;
    }
    // And `delivered` set after it.
    void set_delivered(long long seq, const std::string& boot, long long n) {
        std::lock_guard<std::mutex> g(mu);
        for (auto& h : heard)
            if (h.seq == seq && h.boot == boot) h.delivered = n;
    }
    size_t count_json(const std::string& cmd) {
        std::lock_guard<std::mutex> g(mu);
        size_t n = 0;
        for (auto& j : json)
            if (str(j, "cmd") == cmd) ++n;
        return n;
    }
    size_t count_reqs() {
        std::lock_guard<std::mutex> g(mu);
        return reqs.size();
    }
    Req req(size_t i) {
        std::lock_guard<std::mutex> g(mu);
        return i < reqs.size() ? reqs[i] : Req{};
    }
    // As gale-rx: writes bytes (a whole SIS primitive) up the connection bound
    // on `sap` for `service`. False when there is none.
    bool indicate(const std::string& service, uint8_t sap, const std::string& bytes) {
        std::lock_guard<std::mutex> g(mu);
        // The fake retains its descriptors until stop(). After restarting
        // a Core, deliver to the newest binding instead of the closed peer.
        for (auto c = sis_conns.rbegin(); c != sis_conns.rend(); ++c)
            if (c->service == service && c->sap == sap)
                return ::send(c->fd, bytes.data(), bytes.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(bytes.size());
        return false;
    }
    size_t bind_count() {
        std::lock_guard<std::mutex> g(mu);
        return binds.size();
    }
    bool bound(const std::string& service, uint8_t sap) {
        std::lock_guard<std::mutex> g(mu);
        for (auto& b : binds)
            if (b.service == service && b.sap == sap) return true;
        return false;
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

struct Station {
    fs::path dir;
    GreybeardConfig gc;
    std::unique_ptr<Core> core;
    std::shared_ptr<GaleKey> gk;
    std::shared_ptr<SisControllerLink> link;
    std::atomic<double> now{1000.0};

    Station(const fs::path& d, const fs::path& sock_dir, const std::function<void(SisLinkConfig&)>& tweak = {},
            int ack_timeout_s = 600, bool released = true)
        : dir(d) {
        fs::create_directories(dir);
        gc.frames_only = true;
        gc.captures_dir = (dir / "cap").string();
        gc.work_dir = (dir / "work").string();
        gc.outbox_dir = (dir / "outbox").string();
        gc.state_file = (dir / "seen.txt").string();
        gc.poll_ms = 50;
        CoreConfig cc{"AAA", (dir / "AAA.db").string(), 3, 1, true};
        cc.ack_timeout_s = ack_timeout_s;
        // This station's amateur address, from its own identity file (made up).
        std::ofstream(dir / "amateur-own.txt") << "QQ0QQ\n";
        cc.own_address_files["amateur"] = (dir / "amateur-own.txt").string();
        core = std::make_unique<Core>(cc, std::make_unique<GreybeardModem>(gc));
        const auto services = test_services_with_amateur_key_policy();
        core->set_services(services);
        core->set_ops(std::make_shared<Ops>("AAA", cc.db_path));
        // The channel plan's labels, in their services (made-up dials).
        for (auto& [label, khz, svc] : std::vector<std::tuple<std::string, std::string, std::string>>{
                 {"P1", "5000", "mars"}, {"P2", "5300", "mars"}, {"AMX", "15000", "amateur"}})
            SETUP(ok(call(*core, {{"cmd", "channel_put"}, {"name", label}, {"frequency", khz}, {"service", svc}})));
        SisLinkConfig sc;
        sc.dir = sock_dir.string();
        sc.reconnect_ms = 200;
        sc.ttl_seconds = 4;
        sc.answer_grace_s = 1;
        if (tweak) tweak(sc);
        link = std::make_shared<SisControllerLink>(sc);
        // As main.cpp: each service that transmits; SAP 14 where its table lists a
        // mode the core sends (MARS only until stage 5; amateur lists only ale).
        for (const Service* x : services->all())
            if (x->transmit) {
                link->add(x->name, false);
                if (x->core_sends_automatic()) link->add(x->name, true);
            }
        gk = std::make_shared<GaleKey>(std::make_shared<GaleKeySocket>((sock_dir / "control.sock").string(), 2000),
                                       gc.outbox_dir);
        gk->set_clock([this] { return now.load(); });
        gk->set_sis(link);
        core->set_gale_key(gk);
        core->start();
        if (released) release_emcon(*core);
    }
    ~Station() {
        bbs::stop(*core);
        core->stop();
    }
    std::string state(const std::string& id) {
        auto m = core->get(id);
        return m ? m->state : std::string();
    }
    std::string written(const std::string& to, const std::string& body, const std::string& service = "mars") {
        std::string err;
        std::string id = core->submit(to, 'O', body, &err, SendOpts::in(service));
        CHECK(!id.empty());
        if (id.empty()) std::cerr << "  not queued: " << err << "\n";
        CHECK(wait_for([&] { return state(id) == "written"; }, 10000));
        return id;
    }
    // The burst file of a message still written (KeyItem::burst), "" when none.
    std::string burst_of(const std::string& id) {
        KeyItem it;
        std::string why;
        return core->key_item(id, "", it, &why) ? it.burst : std::string();
    }
    bool in_outbox(const std::string& burst) { return !burst.empty() && fs::exists(fs::path(gc.outbox_dir) / burst); }
    std::string events_text() {
        std::string all;
        for (auto& e : core->events(0, 5000)) all += e.text + "\n";
        return all;
    }
    // Opens the y and answers it: the reply of key_confirm.
    JsonValue y(const std::string& id, std::string* prepare_reply = nullptr) {
        std::string rep = call(*core, {{"cmd", "key_prepare"}, {"msg_id", id}});
        if (prepare_reply) *prepare_reply = rep;
        JsonValue v = parsed(rep);
        if (!flag(v, "ok")) return v;
        now = now + 2;
        return parsed(call(*core, {{"cmd", "key_confirm"}, {"prepare_id", str(v, "prepare_id")}, {"confirm", "Y"}}));
    }
};

// ---------------------------------------------------------------- the routed message

// The station controller's own times: cancel waits 600 + 270 + 270 + 10 = 1150 s for a
// result (host/delivery.inc:13-19 cancel_wait_s), as test_sis_controller's test of 52a8bd1.
static void real_times(SisLinkConfig& c) {
    c.ttl_seconds = 600;
    c.answer_grace_s = 270;
    c.settle_wait_s = 270;
    c.settle_retry_ms = 60000;
}

static const char* const kText = "ROUTED THEN CANCELLED";

// Plain traffic for the UHW route, as a far station sends it on the air.
static std::string traffic() {
    return std::string("VZCZC\r\nRR UHWTST DE FARSRC #0041 3291200\r\nBT\r\nUNCLAS\r\n") + kText +
           "\r\nBT\r\nNNNN\r\n";
}

struct Routing {
    fs::path base, dir;
    FakeController f;
    std::unique_ptr<Station> s;
    bbs::Engine* engine = nullptr;
    std::string in;  // the routed message: the one that came in

    // A station whose BBS routes UHW traffic to three ALE addresses in turn, and the
    // traffic, heard live (a SIS indication, as gale-rx gives it).
    Routing(const fs::path& b, const std::string& name, bool standing) : base(b), dir(b / name) {
        f.dir = base;
        f.mode = "hold";  // the controller keeps each request until the test answers it
        f.start({"mars", "amateur"});
        up();
        SETUP(ok(call(*s->core, {{"cmd", "bbs_set"}, {"machine_mode", "true"}, {"routing", "true"},
                                 {"accept", "all"}, {"ack_delay_ms", "0"}})));
        SETUP(ok(call(*s->core, {{"cmd", "route_set"}, {"service", "mars"}, {"match", "UHW"}, {"route", "ALE WEST"},
                                 {"ale", "FARONE,FARTWO,FARTRI"}})));
        if (standing) {
            // The operator's standing routing grant (gale_key.h), by its question and y.
            JsonValue prep = parsed(call(*s->core, {{"cmd", "standing_prepare"}, {"mode", "routing"}, {"service", "mars"}}));
            SETUP(flag(prep, "ok"));
            s->now = s->now + 2;
            JsonValue grant = parsed(call(*s->core, {{"cmd", "key_confirm"}, {"prepare_id", str(prep, "prepare_id")},
                                                     {"confirm", "Y"}}));
            SETUP(flag(grant, "ok") && flag(grant, "on"));
        }
        SETUP(f.indicate("mars", 13, s5066::unidata_indication(0, 13, s5066::kBroadcastAddress,
                                                                s5066::kNonArqBroadcast, 0, 0, traffic())));
        SETUP(wait_for([&] { return !(in = in_id()).empty(); }, 5000));
    }
    ~Routing() {
        s.reset();
        f.stop();
    }
    // The core on this station's store, started (again).
    void up() {
        s = std::make_unique<Station>(dir, base, real_times);
        SETUP(wait_for([&] { return s->link->bound("mars", false) && s->link->bound("mars", true); }, 5000));
        engine = &bbs::engine(*s->core);
    }
    // The core stops and starts again on the same store, as a restart of the service.
    void restart() {
        s.reset();
        up();
    }
    // The incoming row the BBS routes: the same text comes in twice, as the modem decode
    // (DEC-..., state "unverified": apps src/core.cpp:2137 store_in, host/receive.inc:19) and as
    // the plain traffic (PLAIN-..., state "received"/"overheard": src/core.cpp:3459). The BBS
    // takes only those two states (apps src/bbs.cpp:1264, host/forwarding.inc:230), so the state
    // (Message::state, src/store.h:34) picks the row, never the order of list().
    std::string in_id() {
        for (auto& m : s->core->list(1000))
            if (m.direction == "in" && (m.state == "received" || m.state == "overheard") && has(m.body, kText))
                return m.id;
        return "";
    }
    std::vector<Message> out_to(const std::string& dst) {
        std::vector<Message> o;
        for (auto& m : s->core->list(1000))
            if (m.direction == "out" && m.dst == dst) o.push_back(m);
        return o;
    }
    // The BBS row of the routed message (route_list).
    JsonValue row() {
        JsonValue r = parsed(call(*s->core, {{"cmd", "route_list"}}));
        const JsonValue* rows = r.get("routed");
        if (rows && rows->is_array())
            for (auto& x : rows->arr)
                if (str(x, "msg_id") == in) return x;
        return JsonValue();
    }
    // The routed message has its BBS row, and the row is the one in_id() picks: a wrong pick fails here.
    bool row_is_routed() {
        const JsonValue r = row();
        return !in.empty() && str(r, "msg_id") == in_id() && str(r, "msg_id") == in;
    }
    // Pumps the BBS until cond holds (the engine's thread is not started: each pump is the test's).
    bool pump_until(const std::function<bool()>& cond, int ms = 5000) {
        return wait_for([&] {
            engine->pump();
            return cond();
        }, ms);
    }
    // Pumps the BBS n times, a tenth of a second apart, for what must NOT happen.
    void pump_a_while(int n = 20) {
        for (int i = 0; i < n; ++i) {
            engine->pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    // The copy to `dst`, once the BBS has made it.
    std::string copy_to(const std::string& dst) {
        std::string id;
        SETUP(pump_until([&] {
            auto o = out_to(dst);
            if (!o.empty()) id = o[0].id;
            return !id.empty();
        }));
        return id;
    }
    // The copy to `dst`, and then its state "written": the burst is in the outbox and the
    // controller not yet asked. A y before that is refused by key_prepare (host/controller.inc:
    // 89-105 key_item, 67-68 key_checks: the message is "queued", not a written burst), so the
    // operator's y waits for this, as test_sis_controller's written().
    std::string copy_written(const std::string& dst) {
        const std::string id = copy_to(dst);
        SETUP(wait_for([&] { return s->state(id) == "written"; }, 10000));
        return id;
    }
    // The BBS routed the message to the rule's first address (host/forwarding.inc:20-33
    // route_one, 35-138 send_routed), and that copy is with the station controller: by itself
    // under the standing grant (apps appliance/src/bbs.cpp.in:773 count_auto, src/store.cpp:659
    // written_automatic), else by the operator's y. The operator's cancel is refused
    // (host/delivery.inc:40-49). The copy's id.
    std::string handed_and_refused(bool standing) {
        const std::string one = standing ? copy_to("FARONE") : copy_written("FARONE");
        SETUP(row_is_routed());
        SETUP(str(row(), "state") == "queued" && num(row(), "ale_pos") == 0 && str(row(), "out_id") == one);
        if (!standing) {
            SETUP(s->state(one) == "written" && f.count_reqs() == 0);
            SETUP(flag(s->y(one), "asked"));
        }
        SETUP(wait_for([&] { return f.count_reqs() == 1; }, 5000));
        std::string why;
        SETUP(!s->core->cancel(one, &why) && s->state(one) == "written");
        SETUP(has(why, "is already with the transmitter and can be on the air"));
        return one;
    }
    // The transmission fails: the controller refuses it.
    void fails(const std::string& id) {
        SETUP(f.answer_one(false));
        SETUP(wait_for([&] { return s->state(id) == "failed"; }, 5000));
    }
    // Nothing goes on: no copy to the second or third address and no further request to the
    // controller. The BBS row is not asserted: the repair may mark it.
    void nothing_further(const std::string& one) {
        CHECK(out_to("FARTWO").empty());
        CHECK(out_to("FARTRI").empty());
        CHECK(f.count_reqs() == 1);
        (void)one;
    }
};

int main() {
    // A short directory: a Unix socket path holds at most 107 bytes.
    const fs::path base = fs::temp_directory_path() / ("rc" + std::to_string(::getpid()));
    fs::remove_all(base);
    fs::create_directories(base);

    // ---- control: no cancel. A failed copy goes on to the rule's next address
    //      (host/forwarding.inc:455-500 next_ale). Passes before and after the repair.
    run_case("R0", [&] {
        Routing r(base, "R0", false);
        const std::string one = r.copy_written("FARONE");
        SETUP(r.row_is_routed());
        SETUP(flag(r.s->y(one), "asked"));
        SETUP(wait_for([&] { return r.f.count_reqs() == 1; }, 5000));
        r.fails(one);
        const std::string two = r.copy_to("FARTWO");
        CHECK(two != one && num(r.row(), "ale_pos") == 1 && str(r.row(), "out_id") == two);
    });

    // ---- refused cancel, standing routing on: no next copy.
    //      Fails at e7f6f2a: next_ale takes any failed copy with no receipt and calls the next
    //      address (host/forwarding.inc:455-460, 491-499); cancel kept no trace of the refusal
    //      (host/delivery.inc:44-48 returns before any write), so a copy goes to FARTWO and,
    //      under the grant, is handed down by itself.
    run_case("RS", [&] {
        Routing r(base, "RS", true);
        const std::string one = r.handed_and_refused(true);
        r.fails(one);
        r.pump_a_while();
        r.nothing_further(one);
    });

    // ---- refused cancel, standing routing off (the operator's y): no next copy.
    //      Fails at e7f6f2a for the same reason (host/forwarding.inc:455-460, 491-499): a copy to
    //      FARTWO is written (it waits for a y, so the controller gets no request).
    run_case("RY", [&] {
        Routing r(base, "RY", false);
        const std::string one = r.handed_and_refused(false);
        r.fails(one);
        r.pump_a_while();
        r.nothing_further(one);
    });

    // ---- refused cancel; the BBS's routing is off when the copy fails and on again after:
    //      still no next copy.
    //      Fails at e7f6f2a: next_ale sets the row "due" at the next address and send_routed
    //      waits while routing is off (host/forwarding.inc:36-46, apps appliance/src/bbs.cpp.in:758);
    //      when routing is on again the pump's due loop sends it (host/forwarding.inc:420-435).
    run_case("RF", [&] {
        Routing r(base, "RF", true);
        const std::string one = r.handed_and_refused(true);
        CHECK(ok(call(*r.s->core, {{"cmd", "bbs_set"}, {"routing", "false"}})));
        r.fails(one);
        r.pump_a_while();
        CHECK(ok(call(*r.s->core, {{"cmd", "bbs_set"}, {"routing", "true"}})));
        r.pump_a_while();
        r.nothing_further(one);
    });

    // ---- refused cancel, the copy fails, then the core restarts before the BBS pumps:
    //      still no next copy. (The restart point picked: between the failure and the next pump.
    //      The BBS engine's thread is not started here, so no pump runs before the restart.)
    //      Fails at e7f6f2a: next_ale works from the store alone (host/forwarding.inc:447-451:
    //      bbs_routed "queued" with its out_id; the copy "failed"), and the refusal was kept
    //      nowhere, not even in memory (host/delivery.inc:44-48), so after the restart it calls
    //      FARTWO.
    run_case("RR", [&] {
        Routing r(base, "RR", false);
        const std::string one = r.handed_and_refused(false);
        r.fails(one);
        r.restart();
        CHECK(r.s->state(one) == "failed");
        // The state came through the restart: the row still points at the first copy, and the
        // BBS's routing is still on, read from the restarted core.
        CHECK(str(r.row(), "out_id") == one);
        CHECK(flag(parsed(call(*r.s->core, {{"cmd", "bbs_get"}})), "routing"));
        r.pump_a_while();
        CHECK(r.out_to("FARTWO").empty());
        CHECK(r.out_to("FARTRI").empty());
        CHECK(r.f.count_reqs() == 1);
    });

    fs::remove_all(base);
    return check::report("test_refused_cancel");
}
