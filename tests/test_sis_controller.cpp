// link = controller (docs/api.md, "Keying" and "Transmit"; decision D11, "lean
// SIS"): the core hands each frame to greybeard-ale's station controller over
// STANAG 5066 SIS, one Unix socket per service, against a fake controller. The
// fake speaks SIS as Annex A v1.2 encodes it (A.2.2) on sis-<service>.sock, and
// the controller's local JSON socket for status, grant and revoke. Every call
// and channel label is made up; no frequency appears.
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
// that has failed. A slow computer gets far longer than `ms`; a fast one goes
// on as soon as the thing has happened.
static constexpr int kSlowMs = 3600000;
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
static JsonValue sub(const JsonValue& v, const char* k) {
    const JsonValue* x = v.is_object() ? v.get(k) : nullptr;
    return x ? *x : JsonValue();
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
// status.usage's source `name`, or null when it is not listed.
static JsonValue cap_source(const JsonValue& cap, const std::string& name) {
    const JsonValue* a = cap.is_object() ? cap.get("sources") : nullptr;
    if (a && a->is_array())
        for (auto& x : a->arr)
            if (str(x, "source") == name) return x;
    return JsonValue();
}
static bool has(const std::string& s, const std::string& p) { return s.find(p) != std::string::npos; }
static std::string hex(const std::string& b) {
    static const char* h = "0123456789abcdef";
    std::string o;
    for (unsigned char c : b) {
        o += h[c >> 4];
        o += h[c & 15];
    }
    return o;
}

static int listen_on(const fs::path& p) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, p.c_str(), sizeof a.sun_path - 1);
    ::unlink(p.c_str());
    CHECK(p.string().size() < sizeof a.sun_path);
    CHECK(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
    CHECK(::listen(fd, 8) == 0);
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
            CHECK(ok(call(*core, {{"cmd", "channel_put"}, {"name", label}, {"frequency", khz}, {"service", svc}})));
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

// Controller-mode capture admission. Use the production BBS event pump,
// including its independent SQLite reader, with only the controller faked.
static void capture_admission(const fs::path& base) {
    const std::string plain = "VZCZC\r\nRR AAA DE FARSTN #0033 3280320\r\nBT\r\nUNCLAS\r\nCAPTURE THEN SIS\r\nBT\r\nNNNN\r\n";
    const std::string command = "AAA-CM DE FARSTN // VER // 1737Z K";
    auto frame = [](const std::string& id, const std::string& body, bool ack = false) {
        Frame f;
        f.type = ack ? FrameType::Ack : FrameType::Msg;
        f.id = id;
        f.src = "FARSTN";
        f.dst = "AAA";
        f.prec = 'R';
        f.body = body;
        return encode(f);
    };
    auto capture = [](Station& s, const std::string& name, const std::string& data, bool service = true) {
        const fs::path cap(s.gc.captures_dir);
        const auto bin = name + ".m110d.1.bin";
        std::ofstream(cap / bin, std::ios::binary) << data;
        std::ofstream(cap / (name + ".modems.json"))
            << (service ? "{\"service\":\"mars\"," : "{")
            << "\"verdicts\":[{\"waveform\":\"110D\",\"payload_file\":\""
            << bin << "\",\"payload_bytes\":" << data.size() << ",\"sha256\":\"" << sha256_hex(data)
            << "\",\"success\":1,\"eom\":1}]}";
        CHECK(wait_for([&] {
            std::ifstream in(s.gc.state_file);
            for (std::string line; std::getline(in, line);)
                if (line == name + ".modems.json") return true;
            return false;
        }, 3000));
    };
    auto bound = [](Station& s) {
        CHECK(wait_for([&] { return s.link->bound("mars", false) && s.link->bound("mars", true)
                                    && s.link->bound("amateur", false); }, 5000));
    };
    int seq = 0;
    auto live = [&](FakeController& f, Station& s, const std::string& data, const std::string& svc = "mars") {
        auto send = [&](const std::string& bytes) {
            CHECK(f.indicate(svc, 13, s5066::unidata_indication(
                0, 13, s5066::kBroadcastAddress, s5066::kNonArqBroadcast, 0, 0, bytes)));
        };
        send(data);
        // Wait for the following decode on this socket, including when
        // the first message was already in the store.
        const auto tag = "BARRIER " + std::to_string(++seq) + "\n";
        send(tag);
        CHECK(wait_for([&] { return s.core->get("DEC-" + sha256_hex(tag).substr(0, 12)).has_value(); }, 3000));
    };
    auto machine = [](Station& s, const std::string& mode) {
        auto& b = bbs::engine(*s.core);
        CHECK(ok(call(*s.core, {{"cmd", "bbs_set"}, {"machine_mode", "true"}, {"ack_delay_ms", "0"},
                                {"commands_ct_only", "false"}})));
        auto prep = parsed(call(*s.core, {{"cmd", "standing_prepare"}, {"mode", mode}, {"service", "mars"}}));
        CHECK(flag(prep, "ok"));
        s.now = s.now + 2;
        auto grant = parsed(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(prep, "prepare_id")},
                                           {"confirm", "Y"}}));
        CHECK(flag(grant, "ok") && flag(grant, "on"));
        b.pump();
    };
    for (const std::string kind : {"frame", "chat", "traffic"}) {
        const auto home = base / ("machine-" + kind);
        const auto data = kind == "traffic" ? plain : kind == "chat" ? command + "\n" : frame("CMD-1", command);
        FakeController f;
        f.dir = base;
        f.start({"mars", "amateur"});
        {
            Station s(home, base);
            bound(s);
            machine(s, kind == "traffic" ? "auto_qsl" : "machine");
            auto& b = bbs::engine(*s.core);
            capture(s, "only", data);
            b.pump();
            capture(s, "retry", data);
            b.pump();
            CHECK(b.auto_sent_last_hour() == 0 && f.count_reqs() == 0 && s.core->status().acks_waiting == 0);
            if (kind == "frame") {
                // Neither another service nor another body may release the stored command.
                live(f, s, data, "amateur");
                live(f, s, frame("CMD-1", "CONFLICT"));
                b.pump();
                auto row = s.core->get("CMD-1");
                CHECK(row && row->scanner_only && row->body == command);
                CHECK(b.auto_sent_last_hour() == 0 && f.count_reqs() == 0 && s.core->status().acks_waiting == 0);
            }
        }
        {
            Station s(home, base);
            bound(s);
            // A standing grant is deliberately process-local. Re-arm it
            // before replaying any events, just as on a fresh start.
            machine(s, kind == "traffic" ? "auto_qsl" : "machine");
            auto& b = bbs::engine(*s.core);
            CHECK(b.auto_sent_last_hour() == 0 && f.count_reqs() == 0);
            live(f, s, data);
            b.pump();
            CHECK(wait_for([&] { return f.count_reqs() >= 1; }, 5000));
            // The count is written after the send is queued, so it can trail the request.
            CHECK(wait_for([&] { return b.auto_sent_last_hour() >= 1; }, 5000));
            CHECK(b.auto_sent_last_hour() == 1);
            if (f.count_reqs()) CHECK(f.req(0).sap == 14 && f.req(0).service == "mars");
            capture(s, "late", data);
            live(f, s, data);
            b.pump();
            CHECK(b.auto_sent_last_hour() == 1);
        }
        f.stop();
    }

    FakeController f;
    f.dir = base;
    f.start({"mars", "amateur"});
    {
        Station s(base / "cuts", base);
        bound(s);
        s.core->emcon_on();
        const std::string broken = "chat|TST|AAA DE FARSTN // INCOMPLETE";
        for (int i = 0; i < 3; ++i) {
            const std::string n = std::to_string(i);
            capture(s, "broken" + n, broken);
            live(f, s, frame("OK-" + n, "FOLLOWING"));
            CHECK(s.state("OK-" + n) == "received");
            CHECK(s.core->status().acks_waiting == i + 1);
        }
        int garbled = 0;
        for (const auto& m : s.core->list(100))
            if (m.state == "garbled" && m.body == broken) ++garbled;
        CHECK(garbled == 1);
        // Two real live truncations must both get NACKs. Switching to the
        // capture flushes held live text without joining the sources.
        for (int i = 0; i < 2; ++i) {
            live(f, s, broken);
            capture(s, "flush" + std::to_string(i), "NOISE\n");
            CHECK(s.core->status().acks_waiting == 4 + i);
        }
        CHECK(f.count_reqs() == 0);
    }
    {
        // A listing without a usable label has no service. Only the exact
        // live copy supplies it, for both a PNA1 frame and CP chat.
        Station s(base / "no-service", base);
        bound(s);
        s.core->emcon_on();
        const auto data = frame("EMPTY-SVC", "KNOWN");
        const std::string chat = "chat|NOCHANNEL|AAA DE FARSTN // HOW COPY // K 24-0202Z";
        capture(s, "pna", data, false);
        capture(s, "cp", chat, false);
        live(f, s, frame("EMPTY-SVC", "OTHER"));
        for (const char* id : {"EMPTY-SVC", "CHAT-NOCHANNEL"}) {
            auto row = s.core->get(id);
            CHECK(row && row->scanner_only && row->world.empty());
        }
        CHECK(s.core->status().acks_waiting == 0);
        for (int i = 1; i <= 2; ++i) {
            live(f, s, data);
            live(f, s, chat);
            CHECK(s.core->status().acks_waiting == 2 * i);
        }
        for (const char* id : {"EMPTY-SVC", "CHAT-NOCHANNEL"}) {
            auto row = s.core->get(id);
            CHECK(row && !row->scanner_only && row->world == "mars");
        }
        CHECK(f.count_reqs() == 0);
    }
    {
        Station s(base / "corrupt", base);
        bound(s);
        s.core->emcon_on();
        auto damaged = frame("BAD", "DAMAGED BODY");
        damaged[damaged.size() - 4] ^= 1;
        const auto mixed = damaged + damaged + frame("GOOD", "INTACT BODY");
        capture(s, "both", mixed);
        auto row = s.core->get("GOOD");
        CHECK(row && row->scanner_only && !s.core->get("BAD"));
        CHECK(s.core->status().acks_waiting == 0);
        for (int i = 1; i <= 2; ++i) {
            live(f, s, mixed);
            row = s.core->get("GOOD");
            CHECK(row && !row->scanner_only && row->body == "INTACT BODY");
            CHECK(s.core->status().acks_waiting == i);
        }
        CHECK(f.count_reqs() == 0);
    }
    // ACK and CP settlement is bound to the send service. Preserve a delayed
    // QSL's completed-send evidence until receipt_in has matched it.
    auto seed = [](const fs::path& home, const std::string& id, const std::string& body, const std::string& state) {
        fs::create_directories(home);
        Store db((home / "AAA.db").string());
        Message m;
        m.direction = "out";
        m.id = id;
        m.body = body;
        m.src = "AAA";
        m.dst = "FARSTN";
        m.state = state;
        m.world = "mars";
        m.created_at = m.updated_at = now_utc();
        db.insert(m);
        db.mark_sent(id, 0);
        db.set_state(id, state);
        db.set_key_mode(id, "machine");
    };
    const std::string outgoing = "VZCZC\r\nRR FARSTN DE AAA #0041 3331200\r\nR 291200Z NOV 2099\r\n"
                                 "FM AAA\r\nTO FARSTN\r\nBT\r\nUNCLAS\r\nWANTS A RECEIPT\r\nBT\r\nNNNN\r\n";
    const std::string receipt = "AAA-CM DE FARSTN-CM//QSL _R_AAA #0041 3331200/FARSTN  //1200K";
    for (const std::string order : {"scanner", "live", "mixed"}) {
        const auto home = base / ("settle-" + order);
        seed(home, "AAA-F", "RETRY", "sent");
        seed(home, "AAA-C", "chat|OUTID|HELLO", "sent");
        seed(home, "AAA-Q", outgoing, "unacked");
        Station s(home, base);
        bound(s);
        s.core->emcon_on();
        const auto ack = frame("AAA-F", "", true);
        const std::string cp = "ack|OUTID\n";
        const auto rec = frame("FARSTN-REC", receipt);
        if (order != "live") {
            capture(s, "ack", ack);
            capture(s, "cp", cp);
            capture(s, "qsl", rec);
        }
        auto pending = [&] {
            CHECK(s.state("AAA-F") == "sent" && s.state("AAA-C") == "sent");
            CHECK(s.state("AAA-Q") == "unacked" && !s.core->out_receipt("AAA-Q"));
        };
        pending();
        for (const auto& data : {ack, cp, rec}) live(f, s, data, "amateur");
        pending();
        // The first hearing in a mixed burst must not reset sends before
        // the receipt later in the same burst has been processed.
        if (order == "mixed")
            live(f, s, "AAA DE FARSTN // FIRST // 1737Z K\n" + frame("BEFORE", "MSG") + ack + rec);
        else
            live(f, s, rec);
        auto r = s.core->out_receipt("AAA-Q");
        CHECK(r && r->receipt_id == "FARSTN-REC" && r->by == "FARSTN");
        live(f, s, ack);
        live(f, s, cp);
        CHECK(s.state("AAA-F") == "acked" && s.state("AAA-C") == "acked");
        CHECK(f.count_reqs() == 0);
    }
    for (const std::string tail : {"cp", "qsl", "qsl-first", "text-cp", "text-qsl"}) {
        const auto home = base / ("tail-" + tail);
        const bool chat = tail == "cp" || tail == "text-cp";
        seed(home, "AAA-T", chat ? "chat|OUTID|HELLO" : outgoing, "unacked");
        Station s(home, base);
        bound(s);
        s.core->emcon_on();
        const auto msg = tail.rfind("text-", 0) == 0 ? "AAA DE FARSTN // FIRST // 1737Z K\n" : frame("FIRST", "MSG");
        const auto text = chat ? "ack|OUTID" : receipt;
        live(f, s, tail == "qsl-first" ? text + msg : msg + text);
        auto row = s.core->get("AAA-T");
        CHECK(row && row->sends == 1);
        if (chat) CHECK(s.state("AAA-T") == "acked");
        else CHECK(s.core->out_receipt("AAA-T").has_value());
        CHECK(f.count_reqs() == 0);
    }
    {
        const auto home = base / "exhausted";
        seed(home, "AAA-N", "chat|OUTID|HELLO", "sent");
        {
            Store db((home / "AAA.db").string());
            db.mark_sent("AAA-N", 0);
            db.mark_sent("AAA-N", 0);
            db.set_state("AAA-N", "sent");
        }
        Station s(home, base);
        bound(s);
        s.core->emcon_on();
        capture(s, "negative", "nack|OUTID\n");
        CHECK(s.state("AAA-N") == "sent");
        for (int i = 0; i < 2; ++i) {
            live(f, s, "nack|OUTID\n");
            auto row = s.core->get("AAA-N");
            CHECK(row && row->state == "unacked" && row->sends == 3);
        }
        live(f, s, frame("LATER", "HEARD AGAIN"));
        CHECK(s.state("AAA-N") == "queued");
        CHECK(f.count_reqs() == 0);
    }
    {
        const auto home = base / "heard";
        seed(home, "AAA-R", "RETRY", "unacked");
        Station s(home, base);
        bound(s);
        s.core->emcon_on();
        capture(s, "traffic", plain);
        CHECK(s.state("AAA-R") == "unacked");
        live(f, s, plain);
        CHECK(s.state("AAA-R") == "queued");
        CHECK(f.count_reqs() == 0);
    }
    {
        // A QSL against a real BBS list has effects even under EMCON.
        Station s(base / "list", base);
        bound(s);
        auto& b = bbs::engine(*s.core);
        CHECK(ok(call(*s.core, {{"cmd", "bbs_set"}, {"ack", "off"}})));
        machine(s, "machine");
        live(f, s, "VZCZC\r\nRR FARSTN AAA DE SECOND #0033 3280320\r\nBT\r\nUNCLAS\r\nTEST STORED\r\nBT\r\nNNNN\r\n");
        b.pump();
        std::string id;
        for (const auto& m : s.core->list(100))
            if (m.id.rfind("PLAIN-", 0) == 0 && has(m.body, "TEST STORED")) id = m.id;
        CHECK(!id.empty());
        live(f, s, "AAA-CM DE FARSTN // QRU U,A // 1737Z K\n");
        b.pump();
        CHECK(wait_for([&] { return f.count_reqs() == 1; }, 3000));
        s.core->emcon_on();
        const std::string qsl = "AAA-CM DE FARSTN // QSL 1 // 1738Z K\n";
        capture(s, "qsl", qsl);
        b.pump();
        CHECK(b.qsl_of(id).empty());
        live(f, s, qsl);
        b.pump();
        CHECK(b.qsl_of(id) == std::vector<std::string>{"FARSTN"});
        CHECK(f.count_reqs() == 1);
    }
    f.stop();
}

// ---------------------------------------------------------------- a refused cancel stops the routing

// A station whose BBS routes UHW traffic to two ALE addresses in turn, with one
// such message heard and its copy to the first address made. The controller
// keeps each request until the test answers it.
struct RoutedCopy {
    fs::path base, dir;
    FakeController f;
    std::unique_ptr<Station> s;
    bbs::Engine* engine = nullptr;
    std::string one;  // the copy to the first address

    RoutedCopy(const fs::path& b, const std::string& name, bool standing, int ack_timeout_s = 600)
        : base(b), dir(b / name) {
        std::cout << "  case " << name << std::endl;
        f.dir = base;
        f.mode = "hold";
        f.start({"mars", "amateur"});
        s = std::make_unique<Station>(
            dir, base,
            [](SisLinkConfig& c) {
                c.ttl_seconds = 600;
                c.answer_grace_s = 270;
                c.settle_wait_s = 270;
                c.settle_retry_ms = 60000;
            },
            ack_timeout_s);
        CHECK(wait_for([&] { return s->link->bound("mars", false) && s->link->bound("mars", true); }, 5000));
        engine = &bbs::engine(*s->core);
        CHECK(ok(call(*s->core, {{"cmd", "bbs_set"}, {"machine_mode", "true"}, {"routing", "true"},
                                 {"accept", "all"}, {"ack_delay_ms", "0"}})));
        CHECK(ok(call(*s->core, {{"cmd", "route_set"}, {"service", "mars"}, {"match", "UHW"}, {"route", "ALE WEST"},
                                 {"ale", "FARONE,FARTWO"}, {"mark_processed", "true"}})));
        if (standing) {
            JsonValue prep = parsed(call(*s->core, {{"cmd", "standing_prepare"}, {"mode", "routing"}, {"service", "mars"}}));
            CHECK(flag(prep, "ok"));
            s->now = s->now + 2;
            CHECK(flag(parsed(call(*s->core, {{"cmd", "key_confirm"}, {"prepare_id", str(prep, "prepare_id")},
                                              {"confirm", "Y"}})), "on"));
        }
        CHECK(f.indicate("mars", 13, s5066::unidata_indication(
                                         0, 13, s5066::kBroadcastAddress, s5066::kNonArqBroadcast, 0, 0,
                                         "VZCZC\r\nRR UHWTST DE FARSRC #0041 3291200\r\nBT\r\nUNCLAS\r\n"
                                         "ROUTED, THEN STOPPED\r\nBT\r\nNNNN\r\n")));
        CHECK(pump_until([&] {
            auto o = out_to("FARONE");
            if (!o.empty()) one = o[0].id;
            return !one.empty();
        }));
        // Made is not yet written: a y before that is refused.
        CHECK(wait_for([&] { return s->state(one) == "written"; }, 10000));
    }
    ~RoutedCopy() {
        s.reset();
        f.stop();
    }
    std::vector<Message> out_to(const std::string& dst) {
        std::vector<Message> o;
        for (auto& m : s->core->list(1000))
            if (m.direction == "out" && m.dst == dst) o.push_back(m);
        return o;
    }
    JsonValue row() {
        JsonValue r = parsed(call(*s->core, {{"cmd", "route_list"}}));
        const JsonValue* rows = r.get("routed");
        return rows && rows->is_array() && !rows->arr.empty() ? rows->arr[0] : JsonValue();
    }
    bool pump_until(const std::function<bool()>& cond, int ms = 5000) {
        return wait_for([&] {
            engine->pump();
            return cond();
        }, ms);
    }
    void pump_a_while() {
        for (int i = 0; i < 20; ++i) {
            engine->pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    // The operator's y on the copy, and the operator's cancel while the controller has it.
    void y() {
        const size_t n = f.count_reqs();
        CHECK(flag(s->y(one), "asked"));
        CHECK(wait_for([&] { return f.count_reqs() == n + 1; }, 5000));
    }
    void refused_cancel(const std::string& by = "the operator") {
        std::string why;
        CHECK(!s->core->cancel(one, &why, by) && s->state(one) == "written");
        CHECK(has(why, "is already with the transmitter and can be on the air"));
    }
    // The first address's ack frame for the copy.
    void ack() {
        Frame x;
        x.type = FrameType::Ack;
        x.id = one;
        x.src = "FARONE";
        x.dst = "AAA";
        x.prec = 'R';
        CHECK(f.indicate("mars", 13, s5066::unidata_indication(0, 13, s5066::kBroadcastAddress,
                                                               s5066::kNonArqBroadcast, 0, 0, encode(x))));
    }
    void fails() {
        CHECK(f.answer_one(false));
        CHECK(wait_for([&] { return s->state(one) == "failed"; }, 5000));
    }
    // Rows of the stop mark in the store, read on a connection of its own.
    int marks(const std::string& where = "value = 1") {
        sqlite3* db = nullptr;
        CHECK(sqlite3_open((s->dir / "AAA.db").string().c_str(), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        int n = -1;
        const std::string sql = "SELECT count(*) FROM meta WHERE key LIKE 'flag:stop_asked:%' AND " + where;
        CHECK(sqlite3_exec(db, sql.c_str(), [](void* p, int, char** v, char**) {
                  *static_cast<int*>(p) = std::atoi(v[0]);
                  return 0;
              }, &n, nullptr) == SQLITE_OK);
        sqlite3_close(db);
        return n;
    }
};

static void refused_cancel_stops(const fs::path& base) {
    // ---- no operator cancel: the next address is called. The BBS's own cancel,
    //      refused the same way, leaves no mark, and an ordinary requeue writes none.
    {
        RoutedCopy r(base, "N0", false);
        r.y();
        r.refused_cancel("the BBS, calling the rule's next ALE address");
        CHECK(r.marks("1") == 0);
        r.fails();
        CHECK(r.pump_until([&] { return r.out_to("FARTWO").size() == 1; }));
        std::string err;
        CHECK(r.s->core->requeue(r.one, &err));
        CHECK(r.marks("1") == 0);
    }

    // ---- refused cancel: the mark is committed. The operator's requeue ends it,
    //      and when the copy fails again the next address is called.
    {
        RoutedCopy r(base, "N1", false);
        r.y();
        r.refused_cancel();
        CHECK(r.marks() == 1);
        r.fails();
        r.pump_a_while();
        CHECK(r.out_to("FARTWO").empty());
        std::string err;
        CHECK(r.s->core->requeue(r.one, &err));
        CHECK(r.marks() == 0);
        CHECK(wait_for([&] { return r.s->state(r.one) == "written"; }, 5000));
        r.y();
        r.fails();
        CHECK(r.pump_until([&] { return r.out_to("FARTWO").size() == 1; }));
    }

    // ---- refused cancel, and the message then goes out well: the record is what it
    //      is with no cancel (acknowledged, acknowledged late, receipted by the next
    //      hop), and nothing new goes to any address. Green before the repair too.
    for (const std::string how : {"ack", "late", "receipt"}) {
        std::string seen[2];
        for (const bool cancel : {false, true}) {
            RoutedCopy r(base, "E" + how + (cancel ? "1" : "0"), false, how == "late" ? 1 : 600);
            r.y();
            if (cancel) r.refused_cancel();
            CHECK(r.f.answer_one(true));
            if (how == "late") {
                // No ack in time: the core writes it again for a y, or (the mark, second
                // commit) leaves it unacked. The BBS is not pumped before the ack comes.
                CHECK(wait_for([&] { return has(r.s->events_text(), "sent, waiting for ack"); }, 5000));
                CHECK(wait_for([&] { return r.s->state(r.one) != "sent"; }, 10000));
            } else {
                CHECK(wait_for([&] { return r.s->state(r.one) == "sent"; }, 5000));
            }
            if (how == "receipt") {
                // The receipt's row as the core keeps a match (test_receipt_back has the matching).
                sqlite3* db = nullptr;
                CHECK(sqlite3_open((r.s->dir / "AAA.db").string().c_str(), &db) == SQLITE_OK);
                sqlite3_busy_timeout(db, 5000);
                const std::string sql = "INSERT INTO out_receipts (out_id, receipt_msg_id, by, at) VALUES ('" + r.one +
                                        "', 'CHAT-TESTRCPT', 'FARONE', 1)";
                CHECK(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
                sqlite3_close(db);
            } else {
                r.ack();
                CHECK(wait_for([&] { return r.s->state(r.one) == "acked"; }, 5000));
            }
            r.pump_a_while();
            CHECK(r.out_to("FARTWO").empty() && r.out_to("FARONE").size() == 1 && r.f.count_reqs() == 1);
            const JsonValue view = parsed(call(*r.s->core, {{"cmd", "get"}, {"id", r.one}}));
            const JsonValue* rows = view.get("messages");
            CHECK(rows && rows->is_array() && rows->arr.size() == 1);
            seen[cancel] = r.s->state(r.one) + " / " +
                           (rows && !rows->arr.empty() ? str(rows->arr[0], "delivery_state") : "") + " / " +
                           str(r.row(), "state") + " / " + str(r.row(), "why");
        }
        CHECK(seen[0] == seen[1]);
        std::cout << "  " << how << ": no cancel [" << seen[0] << "], refused cancel [" << seen[1] << "]\n";
    }

    // ---- a row due again (the gate shut) whose copy is marked is not sent
    {
        RoutedCopy r(base, "N3", false);
        r.y();
        CHECK(ok(call(*r.s->core, {{"cmd", "bbs_set"}, {"routing", "false"}})));
        r.fails();
        r.pump_a_while();
        CHECK(str(r.row(), "state") == "due" && str(r.row(), "out_id") == r.one);
        // The rule marks the received message processed: a due row keeps that.
        CHECK(flag(r.row(), "processed"));
        std::string err;
        CHECK(r.s->core->requeue(r.one, &err));
        CHECK(wait_for([&] { return r.s->state(r.one) == "written"; }, 5000));
        r.y();
        r.refused_cancel();
        CHECK(ok(call(*r.s->core, {{"cmd", "bbs_set"}, {"routing", "true"}})));
        r.pump_a_while();
        CHECK(r.out_to("FARTWO").empty() && r.f.count_reqs() == 2);
        CHECK(str(r.row(), "state") == "queued" && str(r.row(), "out_id") == r.one && num(r.row(), "ale_pos") == 0);
        CHECK(flag(r.row(), "processed"));
    }
}

// A copy under the standing routing grant gets no ack (Core::no_ack): marked, it
// is not written again by itself. The control, not cancelled, is.
static void refused_cancel_no_ack(const fs::path& base) {
    for (const bool cancel : {false, true}) {
        RoutedCopy r(base, cancel ? "A1" : "A0", true, 1);
        CHECK(wait_for([&] { return r.f.count_reqs() == 1; }, 5000));
        if (cancel) r.refused_cancel();
        CHECK(r.f.answer_one(true));
        if (!cancel) {
            CHECK(wait_for([&] { return r.f.count_reqs() == 2; }, 10000));
            continue;
        }
        CHECK(wait_for([&] { return r.s->state(r.one) == "unacked" || r.f.count_reqs() > 1; }, 10000));
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        CHECK(r.s->state(r.one) == "unacked" && r.f.count_reqs() == 1);
        // A late ack is still recorded.
        r.ack();
        CHECK(wait_for([&] { return r.s->state(r.one) == "acked"; }, 5000));
    }
}

// An unacked copy goes again when its station is heard (Core::heard): marked, it
// does not. The control, not cancelled, does.
static void refused_cancel_heard(const fs::path& base) {
    for (const bool cancel : {false, true}) {
        RoutedCopy r(base, cancel ? "H1" : "H0", true, 1);
        CHECK(wait_for([&] { return r.f.count_reqs() == 1; }, 5000));
        if (cancel) r.refused_cancel();
        // Each send is keyed and none is acked, until it stands unacked.
        size_t sends = 0;
        CHECK(wait_for([&] {
            if (r.f.count_reqs() > sends && r.f.answer_one(true)) ++sends;
            return r.s->state(r.one) == "unacked";
        }, 30000));
        const size_t before = r.f.count_reqs();
        Frame x;
        x.type = FrameType::Msg;
        x.id = "FARONE-1";
        x.src = "FARONE";
        x.dst = "AAA";
        x.prec = 'R';
        x.body = "HEARD AGAIN";
        CHECK(r.f.indicate("mars", 13, s5066::unidata_indication(0, 13, s5066::kBroadcastAddress,
                                                                 s5066::kNonArqBroadcast, 0, 0, encode(x))));
        CHECK(wait_for([&] { return r.s->core->get("FARONE-1").has_value(); }, 5000));
        if (!cancel) {
            CHECK(wait_for([&] { return r.f.count_reqs() > before; }, 10000));
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        CHECK(r.s->state(r.one) == "unacked" && r.f.count_reqs() == before);
    }
}

// The controller was not reached (unclaim_key, as the standing send's reply
// does): the message stands written, and the standing grant offers it again.
// Marked, it is not keyed. The control, not cancelled, is.
static void refused_cancel_standing(const fs::path& base) {
    for (const bool cancel : {false, true}) {
        RoutedCopy r(base, cancel ? "K1" : "K0", true);
        CHECK(wait_for([&] { return r.f.count_reqs() == 1; }, 5000));
        if (cancel) r.refused_cancel();
        sqlite3* db = nullptr;
        CHECK(sqlite3_open((r.s->dir / "AAA.db").string().c_str(), &db) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
        const auto column = [&](const std::string& name) {
            std::string v;
            const std::string sql = "SELECT " + name + " FROM messages WHERE id = '" + r.one + "'";
            CHECK(sqlite3_exec(db, sql.c_str(), [](void* p, int, char** x, char**) {
                      *static_cast<std::string*>(p) = x[0] ? x[0] : "";
                      return 0;
                  }, &v, nullptr) == SQLITE_OK);
            return v;
        };
        KeyItem it;
        it.msg_id = r.one;
        it.burst = column("burst");
        r.s->core->unclaim_key(it);
        if (!cancel) {
            CHECK(wait_for([&] { return column("key_asked") == "1" || r.s->state(r.one) != "written"; }, 10000));
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            CHECK(column("key_asked") == "0" && r.s->state(r.one) == "written");
        }
        sqlite3_close(db);
    }
}

int main() {
    // A short directory: a Unix socket path holds at most 107 bytes.
    const fs::path base = fs::temp_directory_path() / ("sis" + std::to_string(::getpid()));
    fs::remove_all(base);
    fs::create_directories(base);

    capture_admission(base);

    // ---- the codec against Annex A v1.2, worked by hand from its figures
    {
        s5066::ServiceType st;
        st.tx_mode = s5066::kNonArqBroadcast;
        st.confirm = s5066::kNoConfirm;
        // A.2.2.2 preamble 0x90 0xEB, version 0, size 4; A.2.2.3 type 1, SAP 13
        // rank 0, service type 0010 00 0 0, retransmissions 0.
        CHECK(hex(s5066::bind_request(13, 0, st)) == "90eb00000401d02000");
        // A.2.2.20: type 20, priority 15 | SAP 13, the all-stations group
        // address (A.2.2.28.1: size 7, group 1, 28 bits of 1), delivery mode
        // 0x20, retransmissions 0 | TTL 600 s in 2 s units (300), size 2, "AB".
        CHECK(hex(s5066::unidata_request(15, 13, s5066::kBroadcastAddress, st, 600, "AB")) ==
              "90eb00000e" "14" "fd" "ffffffff" "20" "00012c" "0002" "4142");
        // A.2.2.22 and A.2.2.23: reason in the top nibble beside the SAP.
        s5066::Prim p;
        CHECK(s5066::parse(s5066::unidata_rejected(4, 13, s5066::kBroadcastAddress, "AB").substr(5), p));
        CHECK(p.type == s5066::kUnidataRequestRejected && p.reason == 4 && p.sap == 13 && p.data == "AB");
        CHECK(SisLinkConfig().mtu == 2048);  // Annex A A.2.1.3 (7), general-purpose node default
    }

    // ---- bind SAP 13 on every service that transmits, SAP 14 on MARS only
    {
        FakeController f;
        f.dir = base;
        f.start({"mars", "amateur"});
        Station s(base / "A", base);
        CHECK(wait_for([&] { return s.link->bound("mars", false) && s.link->bound("mars", true) &&
                                    s.link->bound("amateur", false); }, 5000));
        CHECK(f.bound("mars", 13) && f.bound("mars", 14) && f.bound("amateur", 13));
        CHECK(!f.bound("amateur", 14) && !s.link->has("amateur", true));
        {
            std::lock_guard<std::mutex> g(f.mu);
            for (auto& b : f.binds) CHECK(b.tx_mode == s5066::kNonArqBroadcast && b.confirm == s5066::kNoConfirm);
        }

        // ---- radio_channel from the real status shape: the transmitting radio's entry in radios[]
        s.gk->refresh_radio();
        JsonValue rc = sub(parsed(call(*s.core, {{"cmd", "status"}})), "radio_channel");
        CHECK(str(rc, "label") == "P1" && str(rc, "service") == "mars" && str(rc, "since") == "2026-11-27T10:00:00Z");

        // ---- the operator's y: send_channel shown, SAP 13, CONFIRM -> sent
        std::string prep;
        const std::string id = s.written("FARSTN", "KEY ME ON SIS");
        CHECK(s.core->get(id)->channel.empty());  // the controller chooses it
        const std::string id_burst = s.burst_of(id);
        CHECK(id_burst.size() > 6 && id_burst.compare(id_burst.size() - 6, 6, ".frame") == 0 && s.in_outbox(id_burst));
        JsonValue v = s.y(id, &prep);
        JsonValue cf = sub(parsed(prep), "confirm");
        if (str(cf, "channel") != "P1") std::cout << "  prepare: " << prep << "\n";
        CHECK(str(cf, "kind") == "air" && str(cf, "service") == "mars" && str(cf, "channel") == "P1");
        CHECK(cf.get("id") && !flag(cf, "id"));  // the MARS fixture sends no station ID
        CHECK(flag(v, "ok") && flag(v, "asked") && has(str(v, "note"), "SIS answer"));
        CHECK(wait_for([&] { return s.state(id) == "sent"; }, 5000));
        CHECK(f.count_reqs() == 1);
        FakeController::Req r = f.req(0);
        CHECK(r.service == "mars" && r.sap == 13 && r.p.sap == 13);
        CHECK(r.p.dst == s5066::kBroadcastAddress && r.p.dst_group);
        CHECK(r.p.service.tx_mode == s5066::kNonArqBroadcast && r.p.service.confirm == s5066::kNoConfirm);
        CHECK(r.p.priority == 10);  // O
        CHECK(r.p.ttl_seconds == 4);
        CHECK(has(r.p.data, "KEY ME ON SIS"));
        // The Transport ack clock starts at the confirm, and the log names the channel.
        auto m = s.core->get(id);
        CHECK(m && m->sends == 1 && m->next_try_at > 0);
        CHECK(has(s.events_text(), "keyed by the station controller on P1: sent, waiting for ack"));
        // The keyed result is final: the core's frame file is gone from the outbox.
        CHECK(!s.in_outbox(id_burst));
        // Nothing went to the local socket for a send: no prepare, key or cancel.
        CHECK(f.count_json("prepare") == 0 && f.count_json("key") == 0 && f.count_json("cancel") == 0);
        CHECK(!ok(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}})));

        // ---- an amateur message: its own socket, and the y says the ID goes out
        const std::string am = s.written("FARAM", "AMATEUR ON SIS", "amateur");
        CHECK(s.core->get(am) && s.core->get(am)->src == "QQ0QQ");
        v = s.y(am, &prep);
        cf = sub(parsed(prep), "confirm");
        CHECK(str(cf, "service") == "amateur" && str(cf, "channel") == "AMX" && flag(cf, "id"));
        CHECK(wait_for([&] { return s.state(am) == "sent"; }, 5000));
        CHECK(f.count_reqs() == 2 && f.req(1).service == "amateur" && f.req(1).sap == 13);

        // ---- REJECTED -> failed, with the controller's sentence from status.last
        f.mode = "reject";
        const std::string rj = s.written("FARSTN", "REJECT ME");
        const std::string rj_burst = s.burst_of(rj);
        CHECK(s.in_outbox(rj_burst));
        v = s.y(rj);
        CHECK(flag(v, "ok") && flag(v, "asked"));
        CHECK(wait_for([&] { return s.state(rj) == "failed"; }, 5000));
        m = s.core->get(rj);
        CHECK(m && has(m->last_error, "not keyed: refused: channel P1: passband outside the data segments"));
        CHECK(!s.in_outbox(rj_burst));  // a reject is final too

        // ---- a frame cut ON THE AIR is not "not keyed": a part of it went out.
        // The reasons are the controller's own, for a gale-key radio and for a
        // radio head. The message is failed, so only a requeue sends it again.
        {
            const std::string was = f.reject_why;
            const std::vector<std::pair<std::string, std::string>> cuts = {
                {"stopped on the air", "cut: EMCON is on"},
                {"stopped on the air",
                 "cut on the air: EMCON is on. Part or all of the frame may have gone out. PTT is off (the Pi's pin "
                 "reads low)."},
                {"stopped on the air", "cut: playback deadline 30 s"},
                {"stopped on the air", "keyed, then cut short: cut: EMCON is on"},
                {"may have gone out", "EMCON is on: not known, may have gone out. This radio sends nothing now."},
                {"keyed with a fault", "keyed, then: PTT off is not proved"},
                {"not keyed", "EMCON is on: the frame was stopped before PTT on, and nothing was keyed"},
                // The controller's own 5066 link: the core did not ask for ARQ.
                {"not keyed", "not delivered: this station did not transmit: the radio was not free"},
                {"may have gone out", "not delivered: this station has no confirmed transmission: no key result"},
                {"ARQ delivery failed", "not delivered: the far station's node did not respond"}};
            int n = 0;
            for (const auto& [words, why] : cuts) {
                f.reject_why = why;
                const std::string cut = s.written("FARSTN", "CUT " + std::to_string(++n) + " " + words);
                CHECK(flag(s.y(cut), "asked"));
                CHECK(wait_for([&] { return s.state(cut) == "failed"; }, 5000));
                const auto got = s.core->get(cut);
                CHECK(got && has(got->last_error, words + ": ") && has(got->last_error, why.substr(0, 30)));
                if (words != "not keyed") CHECK(got && !has(got->last_error, "not keyed"));
            }
            f.reject_why = was;
        }

        // ---- the status strip's usage counts the controller's keys: two keyed
        //      (one in each service), the refused one not.
        {
            JsonValue cap = sub(parsed(call(*s.core, {{"cmd", "status"}})), "usage");
            JsonValue k = cap_source(cap, "keyed");
            if (num(k, "used") != 2) std::cout << "  cap: " << call(*s.core, {{"cmd", "status"}}) << "\n";
            CHECK(flag(k, "active") && num(k, "used") == 2 && !k.get("per_hour") && !k.get("room"));
            CHECK(num(cap, "used") == 2 && !cap.get("per_hour") && !cap.get("room"));
        }

        // ---- ARQ while the controller's status.linked says it for the message's station: mode 1, client
        // A legacy entry without addresses still matches on to. The ARQ request
        // is written until the SIS delivery confirmation arrives.
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.linked = R"([{"radio":"ft897d","service":"amateur","to":"FARAM","role":"caller","arq":true},)"
                       R"({"radio":"ft897d","service":"amateur","to":"OTHER","role":"caller","arq":false}])";
        }
        f.mode = "hold";
        const size_t r0 = f.count_reqs();
        const std::string aq = s.written("FARAM", "ARQ ON THE LINK", "amateur");
        s.y(aq);
        CHECK(wait_for([&] { return f.count_reqs() == r0 + 1; }, 5000));
        const auto arq = f.req(r0);
        const auto local = s5066::local_sent(arq.p.data);
        CHECK(::send(arq.fd, local.data(), local.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(local.size()));
        CHECK(wait_for([&] {
            return has(s.events_text(), "an answer for no request waiting");
        }, 5000));
        CHECK(s.state(aq) == "written");
        CHECK(f.answer_one(true));
        CHECK(wait_for([&] { return s.state(aq) == "delivered"; }, 5000));
        CHECK(f.req(r0).p.service.tx_mode == s5066::kArq && f.req(r0).p.service.confirm == s5066::kClientConfirm);
        CHECK(has(s.events_text(), "goes with ARQ: the controller's 5066 node, on the ALE link to FARAM"));
        CHECK(has(s.events_text(), "5066 ARQ confirmed the link transfer"));
        // another station, or a link the controller does not say ARQ for: non-ARQ, as before
        const std::string nq = s.written("OTHER", "NOT ARQ", "amateur");
        s.y(nq);
        CHECK(wait_for([&] { return f.count_reqs() == r0 + 2; }, 5000));
        const auto plain = f.req(r0 + 1);
        CHECK(plain.p.service.tx_mode == s5066::kNonArqBroadcast);
        const auto confirm = s5066::unidata_confirm(plain.sap, s5066::kBroadcastAddress, plain.p.data);
        CHECK(::send(plain.fd, confirm.data(), confirm.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(confirm.size()));
        CHECK(s.state(nq) == "written");
        CHECK(f.answer_one(true));
        CHECK(wait_for([&] { return s.state(nq) == "sent"; }, 5000));
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.linked = R"([{"service":"amateur","to":"label","addresses":["label","rEpLy"],"arq":true},)"
                       R"({"service":"mars","to":"peer","addresses":["peer","absent"],"arq":true}])";
        }
        auto check_mode = [&](const std::string& destination, bool expect_arq) {
            const auto before = f.count_reqs();
            const auto id = s.written(destination, "CHECK LINK", "amateur");
            s.y(id);
            CHECK(wait_for([&] { return f.count_reqs() == before + 1; }, 5000));
            CHECK(f.req(before).p.service.tx_mode == (expect_arq ? s5066::kArq : s5066::kNonArqBroadcast));
            CHECK(f.answer_one(true));
            CHECK(wait_for([&] { return s.state(id) == (expect_arq ? "delivered" : "sent"); }, 5000));
        };
        check_mode("LABEL", true);
        check_mode("REPLY", true);
        check_mode("ABSENT", false);  // only listed on another service

        // ---- the recipient (mARScom-web #11): told to the controller with every send
        auto told = [&] {
            std::lock_guard<std::mutex> g(f.mu);
            for (auto j = f.json.rbegin(); j != f.json.rend(); ++j)
                if (str(*j, "cmd") == "sis_payload_mode") return str(*j, "arq_peer") + "/" + str(*j, "recipient");
            return std::string("no metadata");
        };
        CHECK(told() == "/ABSENT");
        check_mode("REPLY", true);
        CHECK(told() == "REPLY/REPLY");
        // An older controller does not repeat it, and would send on its link: not handed down
        // while a link to another station is up. The message stays, for a later y.
        for (const bool needs_modes : {false, true}) {
            {
                std::lock_guard<std::mutex> g(f.mu);
                f.repeats_recipient = false;
                f.needs_modes = needs_modes;
            }
            check_mode("REPLY", true);
            const size_t n = f.count_reqs();
            const std::string el = s.written("ABSENT", "ANOTHER STATION", "amateur");
            const JsonValue no = s.y(el);
            CHECK(!flag(no, "ok") && has(str(no, "error"), "End that link, then send the message again"));
            CHECK(f.count_reqs() == n && s.state(el) == "written");
            CHECK(wait_for([&] { return s.link->bound("amateur", false); }, 5000));
            {
                std::lock_guard<std::mutex> g(f.mu);
                f.linked = R"([{"service":"mars","to":"peer","arq":true}])";
            }
            s.y(el);  // its link is ended: the same message goes now
            CHECK(wait_for([&] { return f.count_reqs() == n + 1; }, 5000));
            CHECK(f.req(n).p.service.tx_mode == s5066::kNonArqBroadcast);
            CHECK(f.answer_one(true));
            CHECK(wait_for([&] { return s.state(el) == "sent"; }, 5000));
            std::lock_guard<std::mutex> g(f.mu);
            f.repeats_recipient = true;
            f.needs_modes = false;
            f.linked = R"([{"service":"amateur","to":"label","addresses":["label","rEpLy"],"arq":true}])";
        }
        // An older controller, and EMCON comes while the core reads its links: nothing is handed down.
        {
            const std::string em = s.written("ABSENT", "EMCON DURING THE READ", "amateur");
            const size_t n = f.count_reqs();
            {
                std::lock_guard<std::mutex> g(f.mu);
                f.repeats_recipient = false;
                f.linked = "[]";
                f.after_metadata = [&] { s.gk->drop_for_emcon(); };
            }
            const JsonValue no = s.y(em);
            CHECK(!flag(no, "ok") && has(str(no, "error"), "EMCON was switched on after this question"));
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            CHECK(f.count_reqs() == n && s.state(em) == "written");
            std::string why;
            CHECK(s.core->cancel(em, &why));
            CHECK(wait_for([&] { return s.link->bound("amateur", false); }, 5000));
            std::lock_guard<std::mutex> g(f.mu);
            f.repeats_recipient = true;
        }
        // The controller sent a non-ARQ request on its link by itself: shown as the link gives it.
        {
            const size_t n = f.count_reqs();
            const std::string pr = s.written("ABSENT", "PROMOTED", "amateur");
            s.y(pr);
            CHECK(wait_for([&] { return f.count_reqs() == n + 1; }, 5000));
            const auto sent = f.req(n);
            CHECK(sent.p.service.tx_mode == s5066::kNonArqBroadcast);
            {
                std::lock_guard<std::mutex> g(f.mu);
                f.promote = true;
            }
            CHECK(f.answer_one(true));
            CHECK(wait_for([&] { return s.state(pr) == "delivered"; }, 5000));
            std::lock_guard<std::mutex> g(f.mu);
            f.promote = false;
        }
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.linked = "[]";
        }

        // ---- over 2048 bytes: refused before the y, nothing handed down
        f.mode = "confirm";
        const size_t before = f.count_reqs();
        std::string err;
        const std::string big = s.core->submit("FARSTN", 'R', std::string(3000, 'X'), &err, SendOpts::in("mars"));
        CHECK(!big.empty());
        CHECK(wait_for([&] { return s.state(big) == "failed"; }, 5000));
        m = s.core->get(big);
        CHECK(m && has(m->last_error, "too long for one burst:") && has(m->last_error, "the station controller takes 2048"));
        CHECK(!ok(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", big}})));
        CHECK(f.count_reqs() == before);

        // ---- a y from before an EMCON hands nothing down (issue #26)
        {
            const std::string since = "EMCON was switched on after this question; ask again";
            const std::string em = s.written("FARSTN", "ASKED BEFORE EMCON");
            const size_t at = f.count_reqs();
            JsonValue p = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", em}}));
            CHECK(flag(p, "ok"));
            s.now = s.now + 2;
            s.core->emcon_on();
            release_emcon(*s.core);
            JsonValue r = parsed(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(p, "prepare_id")}, {"confirm", "Y"}}));
            CHECK(!flag(r, "ok") && str(r, "error") == since);
            // Taken for its y, then EMCON and a release before the submit.
            p = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", em}}));
            s.now = s.now + 2;
            GaleKey::Held h;
            std::string why;
            CHECK(s.gk->take(str(p, "prepare_id"), h, &why));
            s.core->emcon_on();
            release_emcon(*s.core);
            const GaleKeyReply k = s.gk->key(h);
            CHECK(!k.reached && k.reason == since);
            CHECK(f.count_reqs() == at && s.state(em) == "written");
            CHECK(s.core->cancel(em, &why));
        }

        // ---- the channel moves between the y and the submit: re-asked, nothing sent
        const std::string mv = s.written("FARSTN", "CHANNEL MOVES");
        JsonValue p1 = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", mv}}));
        CHECK(str(sub(p1, "confirm"), "channel") == "P1");
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.send_channel["mars"] = "P2";
        }
        s.now = s.now + 2;
        v = parsed(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(p1, "prepare_id")}, {"confirm", "Y"}}));
        CHECK(flag(v, "ok") && v.get("asked") && !flag(v, "asked"));
        CHECK(str(v, "channel") == "P2" && str(v, "channel_was") == "P1" && str(sub(v, "confirm"), "channel") == "P2");
        CHECK(f.count_reqs() == before && s.state(mv) == "written");
        // The old dialog is spent; the new one sends.
        CHECK(!ok(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(p1, "prepare_id")}, {"confirm", "Y"}})));
        s.now = s.now + 2;
        v = parsed(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(v, "prepare_id")}, {"confirm", "Y"}}));
        CHECK(flag(v, "ok") && flag(v, "asked"));
        CHECK(wait_for([&] { return s.state(mv) == "sent"; }, 5000));
        CHECK(f.count_reqs() == before + 1);
        CHECK(has(s.events_text(), "on P2"));

        // ---- the channel moves while the y waits for the store: re-asked too
        {
            const std::string mw = s.written("FARSTN", "CHANNEL MOVES IN THE WAIT");
            JsonValue p = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", mw}}));
            const std::string was = str(sub(p, "confirm"), "channel");
            const std::string to = was == "P2" ? "P1" : "P2";
            const size_t at = f.count_reqs();
            s.now = s.now + 2;
            sqlite3* db = nullptr;
            CHECK(sqlite3_open(s.core->db_path().c_str(), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 60000);
            CHECK(sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
            JsonValue r;
            std::thread t([&] {
                r = parsed(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(p, "prepare_id")}, {"confirm", "Y"}}));
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            {
                std::lock_guard<std::mutex> g(f.mu);
                f.send_channel["mars"] = to;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            CHECK(sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(db);
            t.join();
            CHECK(flag(r, "ok") && r.get("asked") && !flag(r, "asked"));
            CHECK(str(r, "channel") == to && str(r, "channel_was") == was);
            CHECK(f.count_reqs() == at && s.state(mw) == "written");
            std::string why;
            CHECK(ok(call(*s.core, {{"cmd", "key_cancel"}, {"prepare_id", str(r, "prepare_id")}})));
            CHECK(s.core->cancel(mw, &why));
            std::lock_guard<std::mutex> g(f.mu);
            f.send_channel["mars"] = was;
        }

        // ---- an n or an EMCON during the status read that shows the move: no new question
        for (const bool by_emcon : {false, true}) {
            const std::string mq = s.written("FARSTN", by_emcon ? "EMCON IN THE READ" : "N IN THE READ");
            JsonValue p = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", mq}}));
            const std::string id = str(p, "prepare_id");
            const std::string was = str(sub(p, "confirm"), "channel");
            const std::string to = was == "P2" ? "P1" : "P2";
            const size_t at = f.count_reqs();
            s.now = s.now + 2;
            sqlite3* db = nullptr;
            CHECK(sqlite3_open(s.core->db_path().c_str(), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 60000);
            CHECK(sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
            JsonValue r;
            std::thread t([&] {
                r = parsed(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", id}, {"confirm", "Y"}}));
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            {
                std::lock_guard<std::mutex> g(f.mu);
                f.on_status = [&] {
                    if (by_emcon) s.gk->drop_for_emcon();
                    else s.gk->cancel(id);
                    std::lock_guard<std::mutex> h(f.mu);
                    f.send_channel["mars"] = to;
                };
            }
            t.join();
            CHECK(sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(db);
            CHECK(!flag(r, "ok") && str(r, "prepare_id").empty());
            CHECK(has(str(r, "error"), by_emcon ? "EMCON was switched on after this question" : "no such y dialog held"));
            CHECK(s.gk->held() == 0 && f.count_reqs() == at && s.state(mq) == "written");
            std::string why;
            CHECK(s.core->cancel(mq, &why));
            std::lock_guard<std::mutex> g(f.mu);
            f.send_channel["mars"] = was;
        }

        // ---- the frame changes after the y's check: the changed bytes are never submitted
        {
            const std::string sw = s.written("FARSTN", "VERIFIED BYTES");
            KeyItem it;
            std::string why;
            CHECK(s.core->key_item(sw, "", it, &why));
            GaleKey::Prepared p = s.gk->prepare(it);
            CHECK(p.ok);
            s.now = s.now + 2;
            GaleKey::Held h;
            CHECK(s.gk->take(p.prepare_id, h, &why));
            CHECK(s.gk->unchanged(h, &why));
            // Swapped between the check and the submit.
            {
                std::ofstream o(fs::path(s.gc.outbox_dir) / h.item.burst, std::ios::binary | std::ios::trunc);
                o << "NOT THE FRAME THE OPERATOR SAW";
            }
            const size_t b0 = f.count_reqs();
            GaleKeyReply r = s.gk->key(h);
            CHECK(!r.reached && has(r.reason, "sha256 differs"));
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            CHECK(f.count_reqs() == b0);
            CHECK(s.state(sw) == "written");
            CHECK(s.core->cancel(sw, &why));
        }

        // ---- no send_channel for the service: refused with the controller's why
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.send_channel["mars"] = "";
        }
        const std::string nc = s.written("FARSTN", "NO CHANNEL");
        std::string rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", nc}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "no channel for service mars"));
        // A station with no transmitter says that first (web#67). It refuses the same message;
        // a controller that says a radio, or does not say, keeps the words.
        for (const std::optional<bool> none : {std::optional<bool>(true), std::optional<bool>(false),
                                               std::optional<bool>()}) {
            {
                std::lock_guard<std::mutex> g(f.mu);
                f.no_radio = none;
            }
            rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", nc}});
            const std::string lead = none.value_or(false) ? "this station has no transmitter; " : "";
            CHECK(!ok(rep) &&
                  str(parsed(rep), "error") == "not prepared: " + lead + "no channel for service mars (no park)");
        }
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.send_channel["mars"] = "P1";
            f.no_radio.reset();
        }

        const auto net = parsed(call(*s.core, {{"cmd", "net_open"}, {"name", "BENCH NET"}, {"channel", "P1"}}));
        CHECK(flag(net, "ok"));
        const auto callup = parsed(call(*s.core, {{"cmd", "net_callup"}, {"net", str(net, "id")},
                                                 {"service", "mars"}, {"who", "all"}}));
        const auto net_burst = str(callup, "id");
        CHECK(flag(callup, "ok") && wait_for([&] { return s.state(net_burst) == "written"; }, 5000));
        const auto net_y = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", net_burst}}));
        CHECK(flag(net_y, "ok") && str(sub(net_y, "confirm"), "channel") == "P1");
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.send_channel["mars"] = "P2";
        }
        s.now = s.now + 2;
        const auto before_net_y = f.count_reqs();
        auto wrong = parsed(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(net_y, "prepare_id")},
                                           {"confirm", "Y"}}));
        CHECK(!flag(wrong, "ok") && has(str(wrong, "error"), "requires channel"));
        wrong = parsed(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", net_burst}}));
        CHECK(!flag(wrong, "ok") && has(str(wrong, "error"), "requires channel"));
        CHECK(f.count_reqs() == before_net_y);
        CHECK(ok(call(*s.core, {{"cmd", "cancel"}, {"id", net_burst}})));
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.send_channel["mars"] = "P1";
        }

        // ---- the controller chooses the channel: one given is refused
        err.clear();
        CHECK(s.core->submit("FARSTN", 'R', "PICKED", &err, SendOpts::in("mars", "P1")).empty());
        CHECK(has(err, "the station controller chooses the channel"));

        // ---- automatic sends: SAP 14, MARS only
        rep = call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "routing"}, {"service", "amateur"}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "its table allows no automatic mode"));
        CHECK(!ok(call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "routing"}})));  // needs service
        JsonValue sp = parsed(call(*s.core, {{"cmd", "standing_prepare"}, {"mode", "routing"}, {"service", "mars"}}));
        CHECK(flag(sp, "ok") && f.count_json("prepare") == 1);
        s.now = s.now + 2;
        v = parsed(call(*s.core, {{"cmd", "key_confirm"}, {"prepare_id", str(sp, "prepare_id")}, {"confirm", "Y"}}));
        CHECK(flag(v, "ok") && flag(v, "on") && f.count_json("grant") == 1);
        {
            std::lock_guard<std::mutex> g(f.mu);
            for (auto& j : f.json)
                if (str(j, "cmd") == "grant") CHECK(str(j, "service") == "mars" && str(j, "token") == "TOK-STANDING-1");
        }
        const size_t b2 = f.count_reqs();
        err.clear();
        const std::string au = s.core->submit("FARSTN", 'R', "AUTOMATIC", &err, SendOpts::in("mars"));
        CHECK(!au.empty());
        s.core->set_key_mode(au, "routing");
        CHECK(wait_for([&] { return s.state(au) == "sent"; }, 8000));
        CHECK(f.count_reqs() == b2 + 1 && f.req(b2).service == "mars" && f.req(b2).sap == 14);
        {
            std::lock_guard<std::mutex> g(f.mu);
            auto metadata = std::find_if(f.json.begin(), f.json.end(), [](const JsonValue& req) {
                return str(req, "cmd") == "sis_payload_mode" && num(req, "sap") == 14;
            });
            CHECK(metadata != f.json.end() && str(*metadata, "standing") == "routing" &&
                  num(*metadata, "sap") == 14);
        }
        // An amateur item under a mode never goes, on any SAP.
        const std::string aa = s.core->submit("FARAM", 'R', "AMATEUR AUTOMATIC", &err, SendOpts::in("amateur"));
        CHECK(!aa.empty());
        s.core->set_key_mode(aa, "routing");
        CHECK(wait_for([&] { return s.state(aa) == "written"; }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        CHECK(f.count_reqs() == b2 + 1 && s.state(aa) == "written");
        CHECK(wait_for([&] { return has(s.events_text(), "the amateur service's table allows no automatic mode routing"); }, 5000));

        // ---- the controller holds no grant for the service: the mode goes off in the core too
        {
            std::vector<std::string> on = s.gk->standing();
            CHECK(std::find(on.begin(), on.end(), "routing") != on.end());
        }
        f.mode = "reject";
        f.reject_why = "no standing grant for service mars";
        const std::string ng = s.core->submit("FARSTN", 'R', "NO GRANT", &err, SendOpts::in("mars"));
        CHECK(!ng.empty());
        s.core->set_key_mode(ng, "routing");
        CHECK(wait_for([&] { return s.state(ng) == "failed"; }, 8000));
        CHECK(has(s.core->get(ng)->last_error, "no standing grant for service mars"));
        CHECK(s.gk->standing().empty());
        CHECK(has(s.events_text(), "standing routing OFF"));
        f.reject_why = "refused: channel P1: passband outside the data segments of service mars";

        // ---- no answer within the TTL plus the grace: not failed outright, but settled
        //      from status.last under the frame's sha256
        f.mode = "hold";
        const size_t h0 = f.count_reqs();
        const std::string ho = s.written("FARSTN", "NO ANSWER AND NO WORD");
        const std::string ho_burst = s.burst_of(ho);
        CHECK(flag(s.y(ho), "asked"));
        const std::string hk = s.written("FARSTN", "NO ANSWER BUT KEYED");
        CHECK(flag(s.y(hk), "asked"));
        const std::string hr = s.written("FARSTN", "NO ANSWER BUT REFUSED");
        CHECK(flag(s.y(hr), "asked"));
        CHECK(wait_for([&] { return f.count_reqs() == h0 + 3; }, 5000));
        f.note_last(f.req(h0 + 1).p.data, "mars", "keyed");
        f.note_last(f.req(h0 + 2).p.data, "mars", "refused", "refused: the radio was not free");
        CHECK(wait_for([&] { return s.state(hk) == "sent"; }, 10000));  // keyed is never failed
        CHECK(s.core->get(hk)->sends == 1);
        CHECK(wait_for([&] { return s.state(hr) == "failed"; }, 5000));
        CHECK(has(s.core->get(hr)->last_error, "not keyed: refused: the radio was not free"));
        CHECK(wait_for([&] { return s.state(ho) == "failed"; }, 5000));
        CHECK(s.core->get(ho)->last_error == kSisResultUnknown);
        CHECK(has(s.events_text(), "no answer from the station controller within 5 s"));
        CHECK(s.in_outbox(ho_burst));  // unknown: kept, a late answer is read against it
        // The grace past the TTL covers the controller response window.
        CHECK(SisLinkConfig().answer_grace_s >= 120 + 150);

        // ---- a dropped connection: what it held is settled the same way, and the link binds again
        f.mode = "drop-keyed";
        const std::string dk = s.written("FARSTN", "KEYED, THEN THE CONNECTION DROPPED");
        CHECK(flag(s.y(dk), "asked"));
        CHECK(wait_for([&] { return s.state(dk) == "sent"; }, 5000));  // keyed is never failed
        CHECK(s.core->get(dk)->sends == 1);
        CHECK(has(s.events_text(), "the connection to the station controller dropped"));
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        f.mode = "drop";
        const std::string dr = s.written("FARSTN", "DROPPED");
        v = s.y(dr);
        CHECK(flag(v, "asked"));
        CHECK(wait_for([&] { return s.state(dr) == "failed"; }, 5000));
        CHECK(s.core->get(dr)->last_error == kSisResultUnknown);
        f.mode = "confirm";
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        const std::string again = s.written("FARSTN", "AFTER THE DROP");
        CHECK(flag(s.y(again), "asked"));
        CHECK(wait_for([&] { return s.state(again) == "sent"; }, 5000));
        {
            // Each connection bound once, and nothing was sent before a bind.
            std::lock_guard<std::mutex> g(f.mu);
            CHECK(f.unbound_sends == 0);
        }
        f.stop();
    }

    // ---- the core restarts with frames handed down and unanswered: each asked row is
    //      settled from status.last under the frame's sha256, and nothing is sent again
    {
        FakeController f;
        f.dir = base;
        f.mode = "hold";
        f.start({"mars", "amateur"});
        std::string keyed, refused, gone, slow, down, stuck;
        // These cores stop with their frames unanswered. No frame may time out
        // first, however slowly the next ones are written.
        const auto unanswered = [](SisLinkConfig& c) { c.answer_grace_s = 3600; };
        {
            Station s(base / "R", base, unanswered);
            CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
            keyed = s.written("FARSTN", "KEYED WHILE THE CORE WAS AWAY");
            CHECK(flag(s.y(keyed), "asked"));
            refused = s.written("FARSTN", "REFUSED WHILE THE CORE WAS AWAY");
            CHECK(flag(s.y(refused), "asked"));
            gone = s.written("FARSTN", "NOTHING KNOWN OF IT");
            CHECK(flag(s.y(gone), "asked"));
            slow = s.written("FARSTN", "GALE-KEY STILL HAS THE ORDER");
            CHECK(flag(s.y(slow), "asked"));
            CHECK(wait_for([&] { return f.count_reqs() == 4; }, 5000));
            CHECK(s.state(keyed) == "written" && s.state(slow) == "written");
        }
        // What the controller made of them while the core was away.
        f.note_last(f.req(0).p.data, "mars", "keyed");
        f.note_last(f.req(1).p.data, "mars", "refused", "refused: the radio was not free");
        f.note_last(f.req(3).p.data, "mars", "unknown");
        {
            Station s(base / "R", base, unanswered);
            CHECK(wait_for([&] { return s.state(keyed) == "sent"; }, 5000));
            auto m = s.core->get(keyed);
            CHECK(m && m->sends == 1 && m->next_try_at > 0);
            CHECK(has(s.events_text(), "keyed by the station controller on P1: sent, waiting for ack"));
            CHECK(wait_for([&] { return s.state(refused) == "failed"; }, 5000));
            CHECK(has(s.core->get(refused)->last_error, "not keyed: refused: the radio was not free"));
            CHECK(wait_for([&] { return s.state(gone) == "failed"; }, 5000));
            CHECK(s.core->get(gone)->last_error == "result unknown: check the log before resending");
            // gale-key still has the fourth's order: the row waits for its result.
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            CHECK(s.state(slow) == "written");
            CHECK(!ok(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", slow}})));  // still the controller's
            f.note_last(f.req(3).p.data, "mars", "keyed");
            CHECK(wait_for([&] { return s.state(slow) == "sent"; }, 6000));
            CHECK(f.count_reqs() == 4);  // nothing went down a second time

            // Two more, handed down and unanswered when this core stops.
            down = s.written("FARSTN", "THE CONTROLLER IS AWAY AT START");
            CHECK(flag(s.y(down), "asked"));
            stuck = s.written("FARSTN", "ITS RESULT NEVER COMES");
            CHECK(flag(s.y(stuck), "asked"));
            CHECK(wait_for([&] { return f.count_reqs() == 6; }, 5000));
        }
        const std::string frame = f.req(4).p.data, frame2 = f.req(5).p.data;
        f.stop();
        FakeController f2;
        f2.dir = base;
        f2.note_last(frame, "mars", "keyed");
        f2.note_last(frame2, "mars", "unknown");
        {
            // The controller is not there when the core starts: the rows wait. They are
            // settled when the link binds, not at the next reading (set a minute away).
            Station s(base / "R", base, [](SisLinkConfig& c) { c.settle_retry_ms = 60000; });
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            CHECK(s.state(down) == "written" && s.gk->unsettled() == 2);
            f2.start({"mars", "amateur"});
            CHECK(wait_for([&] { return s.state(down) == "sent"; }, 5000));
            CHECK(s.state(stuck) == "written" && s.gk->unsettled() == 1);
        }
        {
            // A result that never comes: after settle_wait_s the row fails as unknown.
            Station s(base / "R", base, [](SisLinkConfig& c) {
                c.settle_wait_s = 8;  // long enough to see it written first on a slow disk
                c.settle_retry_ms = 200;
            });
            CHECK(s.state(stuck) == "written");
            CHECK(wait_for([&] { return s.state(stuck) == "failed"; }, 5000));
            CHECK(s.core->get(stuck)->last_error == kSisResultUnknown);
            CHECK(has(s.events_text(), "its status gave no result within 8 s"));
            CHECK(s.gk->unsettled() == 0);
            // The usage count holds across the restarts: keyed, slow and down were keyed.
            JsonValue k = cap_source(sub(parsed(call(*s.core, {{"cmd", "status"}})), "usage"), "keyed");
            CHECK(num(k, "used") == 3 && !k.get("room"));
        }
        CHECK(f2.count_reqs() == 0);  // nothing went down a second time
        f2.stop();
        // The settle wait covers the controller response window.
        CHECK(SisLinkConfig().settle_wait_s >= 120 + 150);
    }

    // ---- no ack after the key (ROADMAP Later 7): the operator's message is unacked, not
    //      written again to wait for a y nobody asked for
    {
        FakeController f;
        f.dir = base;
        f.start({"mars", "amateur"});
        // The controller answers at once; a slow disk must not use up the answer limit.
        Station s(base / "U", base, [](SisLinkConfig& c) { c.answer_grace_s = 3600; }, 1);
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        const std::string id = s.written("FARSTN", "NOBODY ACKS THIS");
        CHECK(flag(s.y(id), "asked"));
        // "sent" lasts only the 1 s of the ack timer, which a slow disk can hide
        // from a poll: its log line stays.
        CHECK(wait_for([&] {
            for (auto& e : s.core->events(0, 5000))
                if (e.msg_id == id && has(e.text, "sent, waiting for ack")) return true;
            return false;
        }, 5000));
        CHECK(wait_for([&] { return s.state(id) != "sent"; }, 8000));
        if (s.state(id) != "unacked") std::cout << "  after the ack timer: " << s.state(id) << "\n";
        CHECK(s.state(id) == "unacked");
        CHECK(s.core->get(id)->sends == 1 && f.count_reqs() == 1);
        CHECK(has(s.events_text(), "requeue it to send it again"));
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        CHECK(s.state(id) == "unacked" && f.count_reqs() == 1);  // nothing written or sent by itself
        // The operator's requeue writes it again, for his y.
        std::string err;
        CHECK(s.core->requeue(id, &err));
        CHECK(wait_for([&] { return s.state(id) == "written"; }, 5000));
        f.stop();
    }

    // ---- a late answer settles the request that ran out of time, never a resend of the same bytes
    {
        FakeController f;
        f.dir = base;
        f.mode = "hold";
        f.start({"mars", "amateur"});
        // Status is read at the deadline and then not for a minute: only the late answer
        // can settle what is left after that.
        Station s(base / "L", base, [](SisLinkConfig& c) { c.settle_retry_ms = 60000; });
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        const std::string a = s.written("FARSTN", "ANSWERED LATE, AND SENT AGAIN MEANWHILE");
        CHECK(flag(s.y(a), "asked"));
        const std::string c = s.written("FARSTN", "ANSWERED LATE");
        CHECK(flag(s.y(c), "asked"));
        const std::string d = s.written("FARSTN", "REFUSED LATE, GALE-KEY HAD THE ORDER");
        CHECK(flag(s.y(d), "asked"));
        CHECK(wait_for([&] { return f.count_reqs() == 3; }, 5000));
        f.note_last(f.req(2).p.data, "mars", "unknown");
        // No answer within 5 s. Status has no word of the first two; the third waits on gale-key.
        CHECK(wait_for([&] { return s.state(a) == "failed" && s.state(c) == "failed"; }, 10000));
        CHECK(s.core->get(a)->last_error == kSisResultUnknown && s.core->get(c)->last_error == kSisResultUnknown);
        CHECK(wait_for([&] { return s.gk->unsettled() == 1 && s.link->outstanding() == 0; }, 3000));
        CHECK(s.state(d) == "written");
        // The operator sends the first again: the same bytes, a new request.
        std::string why;
        CHECK(s.core->requeue(a, &why));
        CHECK(wait_for([&] { return s.state(a) == "written"; }, 10000));
        CHECK(flag(s.y(a), "asked"));
        CHECK(wait_for([&] { return f.count_reqs() == 4; }, 5000));
        CHECK(f.req(0).p.data == f.req(3).p.data);
        // The first request's confirm comes now. It is not the resend's.
        CHECK(f.answer_one(true));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        CHECK(s.state(a) == "written" && s.link->outstanding() == 1);
        CHECK(wait_for([&] { return has(s.events_text(), "came late"); }, 5000));
        // The second's confirm: it was failed as unknown, and its own answer says keyed.
        CHECK(f.answer_one(true));
        CHECK(wait_for([&] { return s.state(c) == "sent"; }, 3000));
        CHECK(s.core->get(c)->sends == 1 && s.core->get(c)->last_error.empty());
        // The third's reject: it settles the row still waiting on status.
        CHECK(f.answer_one(false));
        CHECK(wait_for([&] { return s.state(d) == "failed"; }, 3000));
        CHECK(has(s.core->get(d)->last_error, "not keyed: refused: channel P1"));
        CHECK(s.gk->unsettled() == 0);
        // The resend's own answer decides the resend.
        CHECK(s.state(a) == "written");
        CHECK(f.answer_one(true));
        CHECK(wait_for([&] { return s.state(a) == "sent"; }, 3000));
        CHECK(s.core->get(a)->sends == 1 && s.link->outstanding() == 0);
        f.stop();
    }

    // ---- cancelled while the controller had it, then the result is unknown: it stays
    //      cancelled, so the BBS does not send a new copy to the rule's next address
    {
        FakeController f;
        f.dir = base;
        f.mode = "hold";
        f.start({"mars", "amateur"});
        Station s(base / "CU", base, [](SisLinkConfig& c) { c.settle_retry_ms = 60000; });
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        bbs::Engine& engine = bbs::engine(*s.core);
        CHECK(ok(call(*s.core, {{"cmd", "route_set"}, {"service", "mars"}, {"match", "UHW"}, {"route", "ALE WEST"},
                                {"ale", "FARSTN,FARTWO"}})));
        const std::string m = s.written("FARSTN", "ROUTED, CANCELLED, RESULT UNKNOWN");
        const auto routed = [&] {
            JsonValue r = parsed(call(*s.core, {{"cmd", "route_list"}}));
            const JsonValue* rows = r.get("routed");
            return rows && rows->is_array() && !rows->arr.empty() ? rows->arr[0] : JsonValue();
        };
        {
            // The BBS row of a routed message whose copy to the first address is this one.
            sqlite3* db = nullptr;
            CHECK(sqlite3_open((s.dir / "AAA.db").string().c_str(), &db) == SQLITE_OK);
            sqlite3_busy_timeout(db, 5000);
            const std::string sql =
                "INSERT INTO bbs_routed (msg_id, rule, state, out_id, due, at) SELECT 'ROUTED-1', id, 'queued', '" + m +
                "', 0, 0 FROM bbs_rule LIMIT 1";
            CHECK(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
            CHECK(sqlite3_changes(db) == 1);
            sqlite3_close(db);
        }
        s.core->set_cancel_wait(0);
        CHECK(flag(s.y(m), "asked"));
        CHECK(wait_for([&] { return f.count_reqs() == 1; }, 5000));
        CHECK(ok(call(*s.core, {{"cmd", "cancel"}, {"id", m}})) && s.state(m) == "cancelled");
        CHECK(wait_for([&] { return has(s.events_text(), "it stays cancelled: result unknown"); }, 10000));
        engine.pump();
        CHECK(s.state(m) == "cancelled");
        CHECK(has(s.core->get(m)->last_error, "cancelled by ") && has(s.core->get(m)->last_error, kSisResultUnknown));
        CHECK(str(routed(), "state") == "queued" && num(routed(), "ale_pos") == 0);
        CHECK(!has(s.events_text(), "calling FARTWO"));
        CHECK(s.core->list(100).size() == 1 && f.count_reqs() == 1);  // no new copy, nothing handed down again
        // The answer comes late and says keyed: it is shown as sent, and the note is gone.
        CHECK(f.answer_one(true));
        CHECK(wait_for([&] { return s.state(m) == "sent"; }, 3000));
        CHECK(!has(s.core->get(m)->last_error, kSisResultUnknown));
        f.stop();
    }

    // ---- the result of a cancelled message comes after all: it stays cancelled, and says
    //      when it can have gone on the air
    {
        FakeController f;
        f.dir = base;
        f.mode = "hold";
        f.start({"mars", "amateur"});
        Station s(base / "CR", base, [](SisLinkConfig& c) { c.settle_retry_ms = 60000; });
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        s.core->set_cancel_wait(0);
        const auto cancelled = [&](const std::string& body) {
            const std::string m = s.written("FARSTN", body);
            const size_t n = f.count_reqs();
            CHECK(flag(s.y(m), "asked"));
            CHECK(wait_for([&] { return f.count_reqs() == n + 1; }, 5000));
            std::string why;
            CHECK(s.core->cancel(m, &why) && s.state(m) == "cancelled");
            return m;
        };
        const auto said = [&](const std::string& m) { return s.core->get(m)->last_error; };
        const std::vector<std::pair<std::string, std::string>> on_air = {
            {"stopped on the air", "cut: EMCON is on"},
            {"may have gone out", "EMCON is on: not known, may have gone out. This radio sends nothing now."},
            {"keyed with a fault", "keyed, then: PTT off is not proved"},
            {"ARQ delivery failed", "not delivered: the far station's node did not respond"}};
        for (const auto& [words, why] : on_air) {
            const std::string m = cancelled("CANCELLED, THEN " + words);
            f.reject_why = why;
            CHECK(f.answer_one(false));
            CHECK(wait_for([&] { return has(said(m), words + ": "); }, 5000));
            CHECK(s.state(m) == "cancelled" && has(said(m), "cancelled by ") && has(said(m), why.substr(0, 30)));
        }
        // Unknown first, then "not keyed": the note that the result is unknown goes.
        const std::string m = cancelled("CANCELLED, UNKNOWN, THEN NOT KEYED");
        CHECK(wait_for([&] { return has(said(m), kSisResultUnknown); }, 10000));
        f.reject_why = "EMCON is on: the frame was stopped before PTT on, and nothing was keyed";
        CHECK(f.answer_one(false));
        CHECK(wait_for([&] { return !has(said(m), kSisResultUnknown); }, 5000));
        CHECK(s.state(m) == "cancelled" && has(said(m), "cancelled by ") && !has(said(m), "not keyed"));
        f.stop();
    }

    // ---- cancel is refused as long as the controller can still hold the message, not for
    //      300 s; with no controller after a restart it is accepted at that limit
    {
        // The station controller's own times: 600 + 270 + 270 + 10 = 1150 s.
        const auto real_times = [](SisLinkConfig& c) {
            c.ttl_seconds = 600;
            c.answer_grace_s = 270;
            c.settle_wait_s = 270;
            c.settle_retry_ms = 60000;
        };
        std::string lost;
        {
            FakeController f;
            f.dir = base;
            f.mode = "hold";
            f.start({"mars", "amateur"});
            Station s(base / "CW", base, real_times);
            CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
            const std::string m = s.written("FARSTN", "HELD BY THE CONTROLLER");
            CHECK(flag(s.y(m), "asked"));
            CHECK(wait_for([&] { return f.count_reqs() == 1; }, 5000));
            s.core->age_handed(m, 301);
            std::string why;
            CHECK(!s.core->cancel(m, &why) && s.state(m) == "written");
            CHECK(has(why, "If no result comes in 20 minutes, cancel it again."));
            CHECK(f.answer_one(false));
            CHECK(wait_for([&] { return s.state(m) == "failed"; }, 5000));
            CHECK(s.core->cancel(m, &why) && s.state(m) == "cancelled");
            lost = s.written("FARSTN", "HANDED DOWN, THEN THE CORE STOPPED");
            CHECK(flag(s.y(lost), "asked"));
            CHECK(wait_for([&] { return f.count_reqs() == 2; }, 5000));
            f.stop();
        }
        Station s(base / "CW", base, real_times);
        CHECK(s.state(lost) == "written");
        s.core->age_handed(lost, 1149);
        std::string why;
        CHECK(!s.core->cancel(lost, &why) && s.state(lost) == "written");
        s.core->age_handed(lost, 2);
        CHECK(s.core->cancel(lost, &why) && s.state(lost) == "cancelled");
        CHECK(has(s.events_text(), "no result came, so it may have been transmitted"));
    }

    // ---- the bound MTU governs: a controller binding 1024 refuses 1500 bytes before the y
    {
        FakeController f;
        f.dir = base;
        f.bind_mtu = 1024;
        f.start({"mars", "amateur"});
        Station s(base / "M1", base);
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        CHECK(s.link->bound_mtu("mars", false) == 1024);
        JsonValue listed;
        CHECK(parse_json(call(*s.core, {{"cmd", "services_list"}}), listed));
        const auto rows = listed.get("services");
        const JsonValue* limit = nullptr;
        if (rows)
            for (const auto& row : rows->arr)
                if (row.get("service") && row.get("service")->s == "mars")
                    limit = row.get("voice_clip_max_bytes");
        CHECK(limit && limit->type == JsonValue::Type::Number && limit->n == 1024);
        const size_t before = f.count_reqs();
        std::string err;
        const std::string big = s.core->submit("FARSTN", 'R', std::string(1500, 'X'), &err, SendOpts::in("mars"));
        CHECK(!big.empty());
        CHECK(wait_for([&] { return s.state(big) == "failed"; }, 5000));
        auto m = s.core->get(big);
        CHECK(m && has(m->last_error, "too long for one burst:") && has(m->last_error, "the station controller takes 1024"));
        CHECK(!ok(call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", big}})));
        CHECK(f.count_reqs() == before);
        f.stop();
    }

    // ---- a controller binding 4096 accepts a 3000-byte frame (no 2048 cap)
    {
        FakeController f;
        f.dir = base;
        f.bind_mtu = 4096;
        f.start({"mars", "amateur"});
        Station s(base / "M4", base);
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        CHECK(s.link->bound_mtu("mars", false) == 4096);
        JsonValue listed;
        CHECK(parse_json(call(*s.core, {{"cmd", "services_list"}}), listed));
        const auto rows = listed.get("services");
        const JsonValue* limit = nullptr;
        if (rows)
            for (const auto& row : rows->arr)
                if (row.get("service") && row.get("service")->s == "mars")
                    limit = row.get("voice_clip_max_bytes");
        CHECK(limit && limit->type == JsonValue::Type::Number && limit->n == 4096);
        const std::string id = s.written("FARSTN", std::string(3000, 'Y'));
        JsonValue v = s.y(id);
        CHECK(flag(v, "ok") && flag(v, "asked"));
        CHECK(wait_for([&] { return s.state(id) == "sent"; }, 5000));
        CHECK(f.count_reqs() == 1 && f.req(0).p.data.size() > 2048);
        f.stop();
    }

    // ---- a controller binding 2048 behaves as before: 3000 bytes refused, 1500 accepted
    {
        FakeController f;
        f.dir = base;
        f.bind_mtu = 2048;
        f.start({"mars", "amateur"});
        Station s(base / "M2", base);
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        CHECK(s.link->bound_mtu("mars", false) == 2048);
        const size_t before = f.count_reqs();
        std::string err;
        const std::string big = s.core->submit("FARSTN", 'R', std::string(3000, 'X'), &err, SendOpts::in("mars"));
        CHECK(!big.empty());
        CHECK(wait_for([&] { return s.state(big) == "failed"; }, 5000));
        auto m = s.core->get(big);
        CHECK(m && has(m->last_error, "too long for one burst:") && has(m->last_error, "the station controller takes 2048"));
        CHECK(f.count_reqs() == before);
        const std::string ok_id = s.written("FARSTN", std::string(1500, 'Z'));
        JsonValue v = s.y(ok_id);
        CHECK(flag(v, "ok") && flag(v, "asked"));
        CHECK(wait_for([&] { return s.state(ok_id) == "sent"; }, 5000));
        f.stop();
    }

    // ---- the client sends no address-setting primitive: only bind, unbind, unidata, keep-alive
    {
        FakeController f;
        f.dir = base;
        f.start({"mars", "amateur"});
        Station s(base / "NA", base);
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        const std::string id = s.written("FARSTN", "SAFE PRIMITIVES");
        CHECK(flag(s.y(id), "asked"));
        CHECK(wait_for([&] { return s.state(id) == "sent"; }, 5000));
        {
            std::lock_guard<std::mutex> g(f.mu);
            for (uint8_t t : f.sis_types)
                CHECK(t == s5066::kBindRequest || t == s5066::kUnbindRequest ||
                      t == s5066::kUnidataRequest || t == s5066::kKeepAlive);
        }
        f.stop();
    }

    // ---- received traffic over SIS (docs/api.md, Keying): each decoded bare 110A burst comes
    //      up as S_UNIDATA_INDICATION on its service's socket. As the controller fills it: dest
    //      SAP 13, the all-stations destination, source address 0 (unknown), non-ARQ.
    {
        FakeController f;
        f.dir = base;
        f.start({"mars", "amateur"});
        Station s(base / "RX", base);
        CHECK(wait_for([&] { return s.link->bound("mars", false) && s.link->bound("mars", true) &&
                                    s.link->bound("amateur", false); }, 5000));
        auto ind = [](uint8_t sap, const std::string& data) {
            return s5066::unidata_indication(0, sap, s5066::kBroadcastAddress, s5066::kNonArqBroadcast, 0, 0, data);
        };
        auto dec_id = [](const std::string& data) { return "DEC-" + sha256_hex(data).substr(0, 12); };
        // The rows whose body holds text, by kind (DEC-, PLAIN-, anything else).
        auto rows_with = [&](const std::string& text) {
            std::map<std::string, int> n;
            for (auto& m : s.core->list(500))
                if (m.direction == "in" && has(m.body, text))
                    ++n[m.id.rfind("DEC-", 0) == 0 ? "DEC" : m.id.rfind("PLAIN-", 0) == 0 ? "PLAIN" : "other"];
            return n;
        };
        auto plain_of = [&](const std::string& text) -> std::optional<Message> {
            for (auto& m : s.core->list(500))
                if (m.id.rfind("PLAIN-", 0) == 0 && has(m.body, text)) return m;
            return std::nullopt;
        };

        // SAP 13 on the MARS socket: an UNVERIFIED decode row in mars, its source the live
        // stream with no waveform report; and plain ACP 127 in it makes a PLAIN- row qsl takes.
        const std::string t1 = "VZCZC\r\nRR AAA DE FARSTN #0031 3280300\r\nBT\r\nUNCLAS\r\nHEARD OVER SIS\r\nBT\r\nNNNN\r\n";
        CHECK(f.indicate("mars", 13, ind(13, t1)));
        CHECK(wait_for([&] { return s.core->get(dec_id(t1)).has_value(); }, 5000));
        if (auto m = s.core->get(dec_id(t1))) {
            CHECK(m->direction == "in" && m->state == "unverified" && m->world == "mars");
            CHECK(has(m->body, "HEARD OVER SIS"));
        }
        CHECK(has(s.events_text(), "UNVERIFIED modem decode: waveform not known yet (see reception), " +
                                       std::to_string(t1.size()) + " bytes from SIS sis-mars.sock SAP 13, sha256 " +
                                       sha256_hex(t1)));
        CHECK(wait_for([&] { return plain_of("HEARD OVER SIS").has_value(); }, 5000));
        if (auto p = plain_of("HEARD OVER SIS")) {
            CHECK(p->state == "received" && p->src == "FARSTN" && p->dst == "AAA" && p->world == "mars");
            JsonValue q = parsed(call(*s.core, {{"cmd", "qsl"}, {"id", p->id}}));
            if (!flag(q, "ok")) std::cout << "  qsl: " << str(q, "error") << "\n";
            CHECK(flag(q, "ok") && str(q, "id") == p->id);
        }

        // A.2.1.9 (3): a connection reads only the SAP it bound. SAP 14 on MARS's automatic
        // connection is accepted, in mars.
        const std::string t14 = "FOURTEEN ON THE MARS AUTOMATIC SOCKET";
        CHECK(f.indicate("mars", 14, ind(14, t14)));
        CHECK(wait_for([&] { return s.core->get(dec_id(t14)).has_value(); }, 5000));
        CHECK(s.core->get(dec_id(t14)) && s.core->get(dec_id(t14))->world == "mars");
        CHECK(wait_for([&] { return has(s.events_text(), "from SIS sis-mars.sock SAP 14"); }, 6000));
        // SAP 14 on a SAP 13 connection (MARS's operator one, and amateur's) is dropped and said.
        const std::string tm = "FOURTEEN ON THE MARS OPERATOR SOCKET";
        CHECK(f.indicate("mars", 13, ind(14, tm)));
        CHECK(wait_for([&] {
            return has(s.events_text(),
                       "SIS mars SAP 13: an S_UNIDATA_INDICATION for SAP 14, not this connection's SAP 13; dropped");
        }, 5000));
        const std::string ta = "FOURTEEN ON THE AMATEUR SOCKET";
        CHECK(f.indicate("amateur", 13, ind(14, ta)));
        CHECK(wait_for([&] {
            return has(s.events_text(),
                       "SIS amateur SAP 13: an S_UNIDATA_INDICATION for SAP 14, not this connection's SAP 13; dropped");
        }, 5000));
        // SAP 13 on MARS's automatic (SAP 14) connection: dropped too.
        const std::string t13a = "THIRTEEN ON THE MARS AUTOMATIC SOCKET";
        CHECK(f.indicate("mars", 14, ind(13, t13a)));
        CHECK(wait_for([&] {
            return has(s.events_text(),
                       "SIS mars SAP 14: an S_UNIDATA_INDICATION for SAP 13, not this connection's SAP 14; dropped");
        }, 5000));

        // SAP 5: dropped and said; malformed ones the same. The link stays bound and reading.
        const size_t binds0 = f.bind_count();
        const std::string t5 = "FOR SAP FIVE";
        CHECK(f.indicate("mars", 13, ind(5, t5)));
        CHECK(wait_for([&] {
            return has(s.events_text(), "an S_UNIDATA_INDICATION for SAP 5, not this connection's SAP 13; dropped");
        }, 5000));
        // Short: no source address or size.
        CHECK(f.indicate("mars", 13, s5066::wrap(std::string("\x15\x0d\xff\xff", 4))));
        // A size past its end.
        std::string over = ind(13, "SHORT");
        over[5 + 11] = 0x01;  // the U_PDU size field (A.2.2.21), high byte: 256 + 5
        CHECK(f.indicate("mars", 13, over));
        // Non-ARQ with errors, never asked for.
        CHECK(f.indicate("mars", 13, s5066::unidata_indication(0, 13, s5066::kBroadcastAddress, 3, 0, 0, "ERRORED")));
        CHECK(wait_for([&] { return has(s.events_text(), "a malformed S_UNIDATA_INDICATION (4 bytes); dropped"); }, 5000));
        CHECK(wait_for([&] {
            const std::string e = s.events_text();
            size_t n = 0;
            for (size_t at = 0; (at = e.find("a malformed S_UNIDATA_INDICATION", at)) != std::string::npos; ++at) ++n;
            return n == 3;
        }, 5000));
        const std::string after = "AFTER THE BAD ONES";
        CHECK(f.indicate("mars", 13, ind(13, after)));
        CHECK(wait_for([&] { return s.core->get(dec_id(after)).has_value(); }, 5000));
        CHECK(!s.core->get(dec_id(t5)) && rows_with("FOR SAP FIVE").empty());
        CHECK(!s.core->get(dec_id(tm)) && rows_with("FOURTEEN ON THE MARS OPERATOR").empty());
        CHECK(!s.core->get(dec_id(ta)) && rows_with("FOURTEEN ON THE AMATEUR").empty());
        CHECK(!s.core->get(dec_id(t13a)) && rows_with("THIRTEEN ON THE MARS AUTOMATIC").empty());
        CHECK(rows_with("SHORT").empty() && rows_with("ERRORED").empty());
        CHECK(s.link->bound("mars", false) && f.bind_count() == binds0);  // never dropped, never bound again
        CHECK(!has(s.events_text(), "the connection to the station controller dropped"));

        // The same burst over SIS and in a captures listing: one DEC- row and one PLAIN- row,
        // whichever comes first.
        auto listing = [&](const std::string& base_name, const std::string& data) {
            const fs::path cap(s.gc.captures_dir);
            fs::create_directories(cap);
            {
                std::ofstream o(cap / (base_name + ".m110a.0.bin"), std::ios::binary);
                o << data;
            }
            std::ofstream o(cap / (base_name + ".modems.json"), std::ios::binary);
            o << "{\"service\":\"mars\",\"files\":[{\"file\":\"" << base_name << ".m110a.0.bin\",\"bytes\":"
              << data.size() << ",\"sha256\":\"" << sha256_hex(data) << "\"}]}";
        };
        auto read_listing = [&](const std::string& base_name) {
            std::ifstream in(s.gc.state_file);
            std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            return has(all, base_name + ".modems.json");
        };
        const std::string t2 = "VZCZC\r\nRR AAA DE FARSTN #0032 3280310\r\nBT\r\nUNCLAS\r\nSIS THEN CAPTURE\r\nBT\r\nNNNN\r\n";
        CHECK(f.indicate("mars", 13, ind(13, t2)));
        CHECK(wait_for([&] { return plain_of("SIS THEN CAPTURE").has_value(); }, 5000));
        listing("20991231T003000Z_net-1", t2);
        CHECK(wait_for([&] { return read_listing("20991231T003000Z_net-1"); }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        auto n2 = rows_with("SIS THEN CAPTURE");
        CHECK(n2["DEC"] == 1 && n2["PLAIN"] == 1 && n2["other"] == 0);
        CHECK(has(s.events_text(), "the same modem decode came again (20991231T003000Z_net-1.m110a.0.bin)"));
        CHECK(has(s.events_text(), "heard the plain traffic from FARSTN again"));

        const std::string t3 = "VZCZC\r\nRR AAA DE FARSTN #0033 3280320\r\nBT\r\nUNCLAS\r\nCAPTURE THEN SIS\r\nBT\r\nNNNN\r\n";
        listing("20991231T003100Z_net-1", t3);
        CHECK(wait_for([&] { return plain_of("CAPTURE THEN SIS").has_value(); }, 5000));
        CHECK(f.indicate("mars", 13, ind(13, t3)));
        CHECK(wait_for([&] { return has(s.events_text(), "the same modem decode came again (SIS sis-mars.sock SAP 13)"); },
                       5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        auto n3 = rows_with("CAPTURE THEN SIS");
        CHECK(n3["DEC"] == 1 && n3["PLAIN"] == 1 && n3["other"] == 0);
        f.stop();
    }

    // ---- reception (docs/api.md, In box, "reception"): how each burst was heard, from gale-rx's
    //      status.heard, matched by the socket's service and the U_PDU's full sha256 in seq order.
    {
        FakeController f;
        f.dir = base;
        // Heard before this core started: the floor, never taken.
        FakeController::Heard old;
        old.seq = 3;
        old.data = "HEARD BEFORE THE CORE STARTED";
        f.heard.push_back(old);
        f.start({"mars", "amateur"});
        const fs::path sdir = base / "RC";
        auto st = std::make_unique<Station>(sdir, base);
        CHECK(wait_for([&] { return st->link->bound("mars", false) && st->link->bound("mars", true); }, 5000));
        auto ind = [](uint8_t sap, const std::string& data) {
            return s5066::unidata_indication(0, sap, s5066::kBroadcastAddress, s5066::kNonArqBroadcast, 0, 0, data);
        };
        auto dec_id = [](const std::string& data) { return "DEC-" + sha256_hex(data).substr(0, 12); };
        auto get = [&](const std::string& id) { return parsed(call(*st->core, {{"cmd", "get"}, {"id", id}})); };
        auto rec = [&](const std::string& id) { return sub(get(id), "reception"); };
        auto is_null = [](const JsonValue& v, const char* k) {
            const JsonValue* x = v.is_object() ? v.get(k) : nullptr;
            return x && x->type == JsonValue::Type::Null;
        };
        auto settled = [&](const std::string& id) {
            return wait_for([&] {
                JsonValue r = rec(id);
                return r.is_object() && !(str(r, "report") == "none" && str(r, "why") == kHeardWaiting);
            }, 6000);
        };
        auto plain_of = [&](const std::string& text) -> std::string {
            for (auto& m : st->core->list(500))
                if (m.id.rfind("PLAIN-", 0) == 0 && has(m.body, text)) return m.id;
            return "";
        };
        auto count_in = [](const std::string& all, const std::string& p) {
            size_t n = 0;
            for (size_t at = 0; (at = all.find(p, at)) != std::string::npos; ++at) ++n;
            return n;
        };
        auto dec_events = [&](const std::string& id) {
            std::string all;
            JsonValue g = get(id);
            if (const JsonValue* e = g.get("events"); e && e->is_array())
                for (auto& x : e->arr) all += str(x, "text") + "\n";
            return all;
        };
        // The block's keys, in order: both paths give one shape.
        auto keys_of = [](const JsonValue& v) {
            std::set<std::string> k;
            for (auto& [n, x] : v.obj) k.insert(n);
            k.erase("why");
            return k;
        };
        // No field carries a frequency.
        auto no_dial = [](const JsonValue& v) {
            for (auto& [n, x] : v.obj)
                if (x.type == JsonValue::Type::String && (no_frequency(x.s) != x.s || has(x.s, "kHz") || has(x.s, "khz")))
                    return false;
            return true;
        };

        // One live burst and its heard entry: written before the indication with delivered 0,
        // delivered set after it, so the second read finds it. Report controller, every field.
        const std::string a = "VZCZC\r\nRR AAA DE FARSTN #0041 3300100\r\nBT\r\nUNCLAS\r\nRECEPTION ONE\r\nBT\r\nNNNN\r\n";
        FakeController::Heard ha;
        ha.seq = 4;
        ha.data = a;
        ha.delivered = 0;
        const auto net = parsed(call(*st->core, {{"cmd", "net_open"}, {"name", "Reception net"},
                                                 {"channel", "P1"}, {"roster", "FARSTN"}}));
        const auto net_id = str(net, "id");
        CHECK(!net_id.empty());
        const auto other = parsed(call(*st->core, {{"cmd", "net_open"}, {"name", "Other net"},
                                                   {"channel", "P2"}, {"roster", "FARSTN"}}));
        const auto other_id = str(other, "id");
        CHECK(!other_id.empty());
        auto radio_checkin = [&](const std::string& id) {
            return has(call(*st->core, {{"cmd", "net_status"}, {"net", id}}), "\"via\":\"radio\"");
        };
        ha.channel = "P1";
        f.put_heard(ha);
        CHECK(f.indicate("mars", 13, ind(13, a)));
        CHECK(wait_for([&] { return st->core->get(dec_id(a)).has_value(); }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(!radio_checkin(net_id));
        f.set_delivered(4, "BOOT-1", 1);
        CHECK(settled(dec_id(a)));
        // The core writes the reception first and checks the station in after it.
        CHECK(wait_for([&] { return radio_checkin(net_id); }, 6000));
        CHECK(!radio_checkin(other_id));
        JsonValue ra = rec(dec_id(a));
        CHECK(str(ra, "report") == "controller" && !ra.get("why"));
        CHECK(str(ra, "service") == "mars" && str(ra, "channel") == "P1" && str(ra, "radio") == "rx-1");
        CHECK(str(ra, "waveform") == "110A" && str(ra, "mode") == "600S" && num(ra, "rate_bps") == 600);
        CHECK(str(ra, "interleave") == "S" && ra.get("quality_db") && ra.get("quality_db")->n == 12.5);
        CHECK(!ra.get("quality_note"));
        CHECK(str(ra, "start_utc") == "2099-01-01T00:00:01.250Z" && str(ra, "end_utc") == "2099-01-01T00:00:03.750Z");
        CHECK(no_dial(ra));
        JsonValue pa = sub(get(dec_id(a)), "props");
        CHECK(str(pa, "data_rate") == "600 bps" && str(pa, "interleave") == "short");
        CHECK(str(pa, "props_note") == "from the station controller's report of this burst");
        // The PLAIN- row read from the same bytes carries the same block.
        const std::string pid = plain_of("RECEPTION ONE");
        CHECK(!pid.empty());
        JsonValue rp = rec(pid);
        CHECK(str(rp, "report") == "controller" && str(rp, "channel") == "P1" && str(rp, "mode") == "600S");
        CHECK(str(sub(get(pid), "props"), "data_rate") == "600 bps");
        CHECK(has(dec_events(dec_id(a)), "reception, from the station controller's status for mars: report controller"));
        const JsonValue keys_live = ra;

        // Two close bursts with different bytes, behind the entry of an indication the core
        // dropped (SAP 14 on the operator's SAP 13 socket): each matches its own entry by sha256.
        const std::string dropped = "DROPPED BY THE LINK";
        FakeController::Heard hd;
        hd.seq = 5;
        hd.data = dropped;
        hd.mode = "75S";
        f.put_heard(hd);
        CHECK(f.indicate("mars", 13, ind(14, dropped)));
        const std::string b1 = "CLOSE BURST ONE", b2 = "CLOSE BURST TWO";
        FakeController::Heard h1, h2;
        h1.seq = 6;
        h1.data = b1;
        h1.mode = "1200L";
        h1.rate_bps = 1200;
        h1.interleave = "L";
        h2.seq = 7;
        h2.data = b2;
        h2.mode = "300S";
        h2.rate_bps = 300;
        h2.radio = "rx-2";
        f.put_heard(h1);
        f.put_heard(h2);
        CHECK(f.indicate("mars", 13, ind(13, b1)));
        CHECK(f.indicate("mars", 13, ind(13, b2)));
        CHECK(settled(dec_id(b1)) && settled(dec_id(b2)));
        JsonValue r1 = rec(dec_id(b1)), r2 = rec(dec_id(b2));
        CHECK(str(r1, "report") == "controller" && str(r1, "mode") == "1200L" && num(r1, "rate_bps") == 1200 &&
              str(r1, "interleave") == "L");
        CHECK(str(r2, "report") == "controller" && str(r2, "mode") == "300S" && str(r2, "radio") == "rx-2");
        CHECK(str(sub(get(dec_id(b1)), "props"), "interleave") == "long");
        CHECK(has(st->events_text(), "heard entry seq 5 on mars matched no indication the core took"));

        // The same bytes twice: one DEC- row, the first report its block, the second in its events.
        const std::string twice = "THE SAME BYTES TWICE";
        FakeController::Heard t1, t2;
        t1.seq = 8;
        t1.data = twice;
        t1.radio = "rx-1";
        t2.seq = 9;
        t2.data = twice;
        t2.radio = "rx-3";
        // Both entries are there at the first read: they are taken in seq order.
        f.put_heard(t1);
        f.put_heard(t2);
        CHECK(f.indicate("mars", 13, ind(13, twice)));
        CHECK(wait_for([&] { return st->core->get(dec_id(twice)).has_value(); }, 5000));
        CHECK(f.indicate("mars", 13, ind(13, twice)));
        CHECK(wait_for([&] { return count_in(dec_events(dec_id(twice)), "report controller") == 2; }, 6000));
        {
            size_t n = 0;
            for (auto& m : st->core->list(500))
                if (m.id.rfind("DEC-", 0) == 0 && has(m.body, twice)) ++n;
            CHECK(n == 1);
        }
        const std::string te = dec_events(dec_id(twice));
        CHECK(count_in(te, "UNVERIFIED modem decode:") == 1);
        CHECK(count_in(te, "report controller") == 2 && has(te, "reception: a second report of the same bytes"));
        CHECK(has(te, "radio rx-3") && str(rec(dec_id(twice)), "radio") == "rx-1");

        // No entry: report none with why, only after the second read.
        const std::string lone = "NOBODY REPORTED THIS ONE";
        CHECK(f.indicate("mars", 13, ind(13, lone)));
        CHECK(wait_for([&] { return st->core->get(dec_id(lone)).has_value(); }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        CHECK(str(rec(dec_id(lone)), "why") == kHeardWaiting);  // the first read has been, the second not yet
        CHECK(settled(dec_id(lone)));
        JsonValue rn = rec(dec_id(lone));
        CHECK(str(rn, "report") == "none" &&
              str(rn, "why") == "the controller's status named no burst with this sha256 on mars");
        CHECK(str(rn, "service") == "mars" && str(rn, "waveform") == "110A (assumed)");
        for (const char* k : {"channel", "radio", "mode", "rate_bps", "interleave", "quality_db", "start_utc", "end_utc"})
            CHECK(is_null(rn, k));
        CHECK(str(rn, "quality_note") == kNoQuality);
        CHECK(keys_of(rn) == keys_of(keys_live) || keys_of(rn).count("quality_note"));
        CHECK(str(sub(get(dec_id(lone)), "props"), "props_note") == "the station controller gave no report of this burst");
        CHECK(str(sub(get(dec_id(lone)), "props"), "data_rate").empty());

        // An entry under the burst's sha256 in another service: refused and logged, never taken.
        const std::string wrong = "WRONG SERVICE ENTRY";
        FakeController::Heard hw;
        hw.seq = 10;
        hw.data = wrong;
        hw.service = "amateur";
        f.put_heard(hw);
        CHECK(f.indicate("mars", 13, ind(13, wrong)));
        CHECK(settled(dec_id(wrong)));
        CHECK(str(rec(dec_id(wrong)), "report") == "none");
        CHECK(has(st->events_text(), "heard entry seq 10 names service amateur, not mars whose socket the burst came on; refused"));

        // A new boot (gale-rx restarted): seq counts from 1 again, below the old floor, and is taken.
        const std::string reboot = "AFTER GALE-RX RESTARTED";
        FakeController::Heard hb;
        hb.seq = 1;
        hb.boot = "BOOT-2";
        hb.data = reboot;
        hb.mode = "150L";
        hb.channel = "";  // null: no table label
        f.put_heard(hb);
        CHECK(f.indicate("mars", 13, ind(13, reboot)));
        CHECK(settled(dec_id(reboot)));
        JsonValue rb = rec(dec_id(reboot));
        CHECK(str(rb, "report") == "controller" && str(rb, "mode") == "150L" && is_null(rb, "channel"));
        CHECK(has(st->events_text(), "the station controller started again (boot BOOT-2, was BOOT-1)"));

        // No field ever carries a kHz value: a channel or radio that reads as a frequency is null.
        const std::string dial = "A DIAL IN THE CHANNEL FIELD";
        FakeController::Heard hk;
        hk.seq = 2;
        hk.boot = "BOOT-2";
        hk.data = dial;
        hk.channel = "7102.5 kHz";
        hk.radio = "14070000";
        hk.quality = "null";
        f.put_heard(hk);
        CHECK(f.indicate("mars", 13, ind(13, dial)));
        CHECK(settled(dec_id(dial)));
        JsonValue rk = rec(dec_id(dial));
        CHECK(str(rk, "report") == "controller" && is_null(rk, "channel") && is_null(rk, "radio"));
        CHECK(is_null(rk, "quality_db") && str(rk, "quality_note") == kNoQuality);
        CHECK(no_dial(rk) && !has(call(*st->core, {{"cmd", "get"}, {"id", dec_id(dial)}}), "7102"));

        // Status does not answer: report none, "did not answer".
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.status_silent = true;
        }
        const std::string silent = "STATUS DID NOT ANSWER";
        CHECK(f.indicate("mars", 13, ind(13, silent)));
        CHECK(settled(dec_id(silent)));
        CHECK(str(rec(dec_id(silent)), "why") == "the controller's status did not answer");
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.status_silent = false;
        }

        // A capture: report capture, in the same shape, from its listing and sidecar.
        const std::string capd = "VZCZC\r\nRR AAA DE FARSTN #0042 3300110\r\nBT\r\nUNCLAS\r\nRECEPTION BY CAPTURE\r\nBT\r\nNNNN\r\n";
        {
            const fs::path cap(st->gc.captures_dir);
            fs::create_directories(cap);
            const std::string nm = "20990102T030405Z_net-2";
            std::ofstream(cap / (nm + ".m110a.0.bin"), std::ios::binary) << capd;
            std::ofstream(cap / (nm + ".json"), std::ios::binary)
                << R"({"label":"CH-B","service":"mars","radio":"rx-4","start_utc":"2099-01-02T03:04:05.000Z"})";
            std::ofstream(cap / (nm + ".modems.json"), std::ios::binary)
                << "{\"files\":[{\"file\":\"" << nm << ".m110a.0.bin\",\"bytes\":" << capd.size() << ",\"sha256\":\""
                << sha256_hex(capd) << "\",\"waveform\":\"110A\",\"mode\":\"600L\",\"start_s\":1.5,\"end_s\":2.25}]}";
        }
        CHECK(wait_for([&] { return rec(dec_id(capd)).is_object(); }, 6000));
        JsonValue rc = rec(dec_id(capd));
        CHECK(str(rc, "report") == "capture" && !rc.get("why"));
        CHECK(str(rc, "service") == "mars" && str(rc, "channel") == "CH-B" && str(rc, "radio") == "rx-4");
        CHECK(str(rc, "waveform") == "110A" && str(rc, "mode") == "600L" && num(rc, "rate_bps") == 600 &&
              str(rc, "interleave") == "L");
        CHECK(is_null(rc, "quality_db") && str(rc, "quality_note") == kNoQuality);
        CHECK(str(rc, "start_utc") == "2099-01-02T03:04:06.500Z" && str(rc, "end_utc") == "2099-01-02T03:04:07.250Z");
        CHECK(keys_of(rc) == keys_of(rn));  // one shape (quality_note both, since both have no quality)
        {
            std::set<std::string> live = keys_of(keys_live);
            live.insert("quality_note");
            CHECK(keys_of(rc) == live);
        }
        CHECK(no_dial(rc));
        CHECK(str(sub(get(dec_id(capd)), "props"), "props_note") == "from the capture's listing");
        CHECK(wait_for([&] { return !plain_of("RECEPTION BY CAPTURE").empty(); }, 5000));
        CHECK(str(rec(plain_of("RECEPTION BY CAPTURE")), "report") == "capture");
        // An Appendix D capture uses the interleaver suffix and the listing's rate.
        const std::string cap110d = "APPENDIX D CAPTURE";
        {
            const fs::path cap(st->gc.captures_dir);
            const std::string nm = "20990102T030406Z_appendix-d";
            std::ofstream(cap / (nm + ".m110d.0.bin"), std::ios::binary) << cap110d;
            std::ofstream(cap / (nm + ".modems.json"), std::ios::binary)
                << "{\"files\":[{\"file\":\"" << nm << ".m110d.0.bin\",\"mode\":\"D13U\",\"rate_bps\":9600}]}";
        }
        CHECK(wait_for([&] { return rec(dec_id(cap110d)).is_object(); }, 6000));
        const auto rd = rec(dec_id(cap110d));
        CHECK(str(rd, "report") == "capture" && str(rd, "waveform") == "110D");
        const auto capture_events = dec_events(dec_id(cap110d));
        CHECK(count_in(capture_events, "UNVERIFIED modem decode:") == 1);
        CHECK(has(capture_events, "UNVERIFIED modem decode: 110D D13U, "));
        CHECK(!has(capture_events, "110A"));
        CHECK(str(rd, "mode") == "D13U" && num(rd, "rate_bps") == 9600 && str(rd, "interleave") == "U");
        CHECK(str(sub(get(dec_id(cap110d)), "props"), "interleave") == "ultra short");

        // A capture without waveform evidence cannot use the configured transmit waveform.
        const std::string unknown = "UNLABELLED CAPTURE";
        {
            const fs::path cap(st->gc.captures_dir);
            std::ofstream(cap / "unknown.bin", std::ios::binary) << unknown;
            std::ofstream(cap / "unknown.modems.json") << R"({"files":[{"file":"unknown.bin"}]})";
        }
        CHECK(wait_for([&] { return rec(dec_id(unknown)).is_object(); }, 6000));
        CHECK(has(dec_events(dec_id(unknown)), "UNVERIFIED modem decode: waveform not known, "));

        // A row with no block: a message this station sent.
        const std::string out_id = st->written("FARSTN", "SENT FROM HERE");
        CHECK(is_null(get(out_id), "reception"));
        CHECK(str(sub(get(out_id), "props"), "data_rate").empty());

        // The mode names survive SIS reception and its controller report.
        long long seq = 2;
        auto check_mode = [&](const char* waveform, const char* mode, long long reported_rate,
                              const char* reported_il, long long rate, const char* il, const char* props_il) {
            FakeController::Heard h;
            h.seq = ++seq;
            h.boot = "BOOT-2";
            h.data = std::string("MODE BURST ") + mode;
            h.waveform = waveform;
            h.mode = mode;
            h.rate_bps = reported_rate;
            h.interleave = reported_il;
            f.put_heard(h);
            CHECK(f.indicate("mars", 13, ind(13, h.data)));
            const auto id = dec_id(h.data);
            CHECK(settled(id));
            const auto r = rec(id);
            CHECK(str(r, "report") == "controller" && str(r, "waveform") == waveform && str(r, "mode") == mode);
            const auto events = dec_events(id);
            CHECK(count_in(events, "UNVERIFIED modem decode:") == 1);
            CHECK(has(events, "UNVERIFIED modem decode: waveform not known yet (see reception), "));
            CHECK(has(events, std::string(", ") + waveform + " " + mode));
            if (std::string(waveform) != "110A") CHECK(!has(events, "110A"));
            if (rate > 0) CHECK(num(r, "rate_bps") == rate);
            else CHECK(is_null(r, "rate_bps"));
            if (*il) CHECK(str(r, "interleave") == il);
            else CHECK(is_null(r, "interleave"));
            const auto props = sub(get(id), "props");
            CHECK(str(props, "data_rate") == (rate > 0 ? std::to_string(rate) + " bps" : ""));
            CHECK(str(props, "interleave") == props_il);
            if (*il) CHECK(has(dec_events(id), std::string(", interleave ") + il));
        };
        check_mode("110D", "D6S", 3200, "S", 3200, "S", "short");
        check_mode("App C", "C1S", 600, "S", 600, "S", "short");
        check_mode("110D", "D0U", 3200, "", 3200, "U", "ultra short");
        check_mode("110D", "D13M", 9600, "M", 9600, "M", "medium");
        check_mode("110D", "D1S", 2400, "", 2400, "S", "short");
        check_mode("110D", "D2L", 4800, "L", 4800, "L", "long");
        check_mode("110D", "D12M", 0, "", 0, "M", "medium");
        check_mode("110A", "600H", 650, "", 650, "", "");
        check_mode("110A", "1200H", 0, "", 1200, "", "");
        check_mode("110A", "600V", 0, "", 600, "", "");
        check_mode("110A", "1200V", 1250, "", 1250, "", "");
        check_mode("110A", "2400V", 0, "", 2400, "", "");

        // The block survives a restart.
        const std::string block_before = json_text(rec(dec_id(a)));
        st.reset();
        st = std::make_unique<Station>(sdir, base);
        CHECK(json_text(rec(dec_id(a))) == block_before && str(rec(dec_id(a)), "report") == "controller");
        CHECK(str(rec(pid), "mode") == "600S");
        CHECK(str(rec(dec_id(capd)), "report") == "capture");
        st.reset();
        f.stop();
    }

    // The same PNA frame can arrive on SIS and in a scanner listing in either
    // order. Hold answers under EMCON so we count attempts without any send.
    {
        FakeController f;
        f.dir = base;
        f.start({"mars", "amateur"});
        const auto home = base / "RX-BOTH";
        auto s = std::make_unique<Station>(home, base);
        s->core->emcon_on();
        CHECK(wait_for([&] { return s->link->bound("mars", false); }, 5000));
        auto frame = [](std::string id) {
            Frame x;
            x.type = FrameType::Msg;
            x.id = id;
            x.src = "FARSTN";
            x.dst = "AAA";
            x.prec = 'R';
            x.body = "RX " + id;
            return encode(x);
        };
        auto live = [&](const std::string& data, int count) {
            auto ind = s5066::unidata_indication(0, 13, s5066::kBroadcastAddress,
                                                  s5066::kNonArqBroadcast, 0, 0, data);
            CHECK(f.indicate("mars", 13, ind));
            CHECK(wait_for([&] { return s->core->status().acks_waiting >= count; }, 3000));
            CHECK(s->core->status().acks_waiting == count);
        };
        auto capture = [&](const std::string& name, const std::string& data, bool archive = false) {
            const fs::path cap(s->gc.captures_dir);
            const auto bin = name + ".m110d.1.bin";
            std::ofstream(cap / bin, std::ios::binary) << data;
            {
                std::ofstream o(cap / (name + ".modems.json"));
                if (archive) o << "{\"recording\":\"rec/2000-01-01/archive.flac\",";
                else o << "{";
                o << "\"service\":\"mars\",\"verdicts\":[{\"waveform\":\"110D\",\"payload_file\":\""
                  << bin << "\",\"payload_bytes\":" << data.size() << ",\"sha256\":\"" << sha256_hex(data)
                  << "\",\"success\":1,\"eom\":1}]}";
            }
            CHECK(wait_for([&] {
                std::ifstream in(s->gc.state_file);
                for (std::string line; std::getline(in, line);)
                    if (line == name + ".modems.json") return true;
                return false;
            }, 3000));
        };
        auto rows = [&](const std::string& id) {
            const auto dec = "DEC-" + sha256_hex(frame(id)).substr(0, 12);
            int messages = 0, decodes = 0;
            for (const auto& row : s->core->list(100)) {
                if (row.id == id) ++messages;
                if (row.id == dec) ++decodes;
            }
            CHECK(messages == 1 && decodes == 1);
            CHECK(!s->core->receipt_for(id));
        };
        live(frame("LIVE-FIRST"), 1);
        capture("late", frame("LIVE-FIRST"));
        capture("retry", frame("LIVE-FIRST"));
        rows("LIVE-FIRST");
        CHECK(s->core->status().acks_waiting == 1);
        capture("early", frame("CAP-FIRST"));
        rows("CAP-FIRST");
        live(frame("CAP-FIRST"), 2);
        rows("CAP-FIRST");
        // A genuine live repeat still needs an ACK.
        live(frame("LIVE-FIRST"), 3);
        rows("LIVE-FIRST");
        const std::string chat = "chat|FARSTN24020200555|AAA DE FARSTN // \r\n\r\nHOW COPY\r\n\r\n // K 24-0202Z";
        capture("chat-first", chat);
        CHECK(s->core->status().acks_waiting == 3);
        live(chat, 4);
        capture("chat-again", chat);
        CHECK(s->core->get("CHAT-FARSTN24020200555").has_value());
        capture("misplaced", frame("ARCHIVE"), true);
        CHECK(!s->core->get("ARCHIVE"));
        CHECK(s->core->status().acks_waiting == 4);
        CHECK(f.count_reqs() == 0);
        s.reset();
        s = std::make_unique<Station>(home, base, std::function<void(SisLinkConfig&)>{}, 600, false);
        CHECK(s->core->emcon());
        capture("after-restart", frame("LIVE-FIRST"));
        rows("LIVE-FIRST");
        CHECK(s->core->status().acks_waiting == 0);
        CHECK(f.count_reqs() == 0);
        s.reset();
        f.stop();
    }

    // ---- each decode is a whole burst: a frame cut short at its end (the scanner caught only part
    //      of it) is dropped there, and never swallows the next decode's bytes. A complete receipt
    //      over SIS after it, or a complete frame in the next capture, is still read.
    {
        FakeController f;
        f.dir = base;
        f.start({"mars", "amateur"});
        Station s(base / "CUT", base);
        CHECK(wait_for([&] { return s.link->bound("mars", false); }, 5000));
        auto ind = [](const std::string& data) {
            return s5066::unidata_indication(0, 13, s5066::kBroadcastAddress, s5066::kNonArqBroadcast, 0, 0, data);
        };
        auto dec_id = [](const std::string& data) { return "DEC-" + sha256_hex(data).substr(0, 12); };
        auto listing = [&](const std::string& base_name, const std::string& data) {
            const fs::path cap(s.gc.captures_dir);
            fs::create_directories(cap);
            {
                std::ofstream o(cap / (base_name + ".m110a.0.bin"), std::ios::binary);
                o << data;
            }
            std::ofstream o(cap / (base_name + ".modems.json"), std::ios::binary);
            o << "{\"service\":\"mars\",\"files\":[{\"file\":\"" << base_name << ".m110a.0.bin\",\"bytes\":"
              << data.size() << ",\"sha256\":\"" << sha256_hex(data) << "\"}]}";
        };
        // Read and handed to the core: the modem marks a listing seen after its callbacks return.
        auto read_listing = [&](const std::string& base_name) {
            std::ifstream in(s.gc.state_file);
            std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            return has(all, base_name + ".modems.json");
        };
        auto frame = [](const std::string& id, const std::string& src, const std::string& dst, const std::string& body) {
            Frame x;
            x.type = FrameType::Msg;
            x.id = id;
            x.src = src;
            x.dst = dst;
            x.prec = 'R';
            x.body = body;
            return encode(x);
        };
        // A frame whose header checks, with only part of its body: the header declares 382 bytes,
        // 290 arrive.
        auto truncated = [&](const std::string& id) {
            const std::string whole = frame(id, "AAA", "FARSTN", std::string(382, 'X'));
            return whole.substr(0, whole.find('\n') + 1 + 290);
        };
        const std::string cut_note = "the burst ended inside a PNA1 frame";

        // A truncated capture decode, then the far station's receipt in a complete frame over SIS.
        const std::string out = s.written(
            "FARSTN", "VZCZC\r\nRR FARSTN DE AAA #0041 3331200\r\nR 291200Z NOV 2099\r\nFM AAA\r\nTO FARSTN\r\nBT\r\n"
                      "UNCLAS\r\nWANTS A RECEIPT\r\nBT\r\nNNNN\r\n");
        CHECK(flag(s.y(out), "ok"));
        CHECK(wait_for([&] { return s.state(out) == "sent"; }, 5000));
        CHECK(!s.core->out_receipt(out));
        const std::string t1 = truncated("AAA-CUT-ONE");
        listing("20991231T004000Z_net-1", t1);
        CHECK(wait_for([&] { return read_listing("20991231T004000Z_net-1"); }, 5000));
        const std::string rcpt =
            frame("FARSTN-QSL-0041", "FARSTN", "AAA", "AAA-CM DE FARSTN-CM//QSL _R_AAA #0041 3331200/FARSTN  //1200K");
        // Recovery records the frame and DEC evidence without settling the
        // outgoing send. Its live receipt is authoritative even when second.
        listing("scan-rcpt", rcpt);
        CHECK(wait_for([&] { return read_listing("scan-rcpt"); }, 5000));
        CHECK(s.core->get("FARSTN-QSL-0041") && s.core->get(dec_id(rcpt)));
        CHECK(!s.core->out_receipt(out) && !s.core->receipt_for("FARSTN-QSL-0041"));
        CHECK(f.indicate("mars", 13, ind(rcpt)));
        const bool receipted = wait_for([&] { return s.core->out_receipt(out).has_value(); }, 5000);
        CHECK(receipted);
        if (!receipted)
            for (auto& ev : s.core->events(0, 5000)) std::cerr << "  " << ev.msg_id << ": " << ev.text << "\n";
        if (auto r = s.core->out_receipt(out)) CHECK(r->by == "FARSTN" && r->receipt_id == "FARSTN-QSL-0041");
        CHECK(s.core->get("FARSTN-QSL-0041").has_value());
        listing("retry-rcpt", rcpt);
        CHECK(wait_for([&] { return read_listing("retry-rcpt"); }, 5000));
        CHECK(s.core->receipt_for("FARSTN-QSL-0041").has_value());
        int settled = 0;
        for (const auto& ev : s.core->events(0, 5000))
            if (ev.msg_id == out && has(ev.text, "receipted by FARSTN at ")) ++settled;
        CHECK(settled == 1);
        CHECK(!has(s.events_text(), "the receipt from FARSTN heard again"));
        // The cut is said once, on the truncated burst's own row, and counted.
        bool said = false;
        for (auto& ev : s.core->events(0, 5000))
            if (ev.msg_id == dec_id(t1) && has(ev.text, cut_note) && has(ev.text, "not carried into the next decode"))
                said = true;
        CHECK(said);
        CHECK(num(parsed(call(*s.core, {{"cmd", "status"}})), "frames_dropped") >= 1);

        // A truncated capture decode, then a complete frame in the next capture.
        const std::string t2 = truncated("AAA-CUT-TWO");
        listing("20991231T004100Z_net-1", t2);
        CHECK(wait_for([&] { return read_listing("20991231T004100Z_net-1"); }, 5000));
        const std::string whole = frame("FARSTN-0042", "FARSTN", "AAA", "THE NEXT CAPTURE IS WHOLE");
        listing("20991231T004200Z_net-1", whole);
        CHECK(wait_for([&] { return read_listing("20991231T004200Z_net-1"); }, 5000));
        CHECK(wait_for([&] { return s.state("FARSTN-0042") == "received"; }, 5000));
        if (auto m = s.core->get("FARSTN-0042")) CHECK(m->body == "THE NEXT CAPTURE IS WHOLE" && m->world == "mars");
        // A whole frame is never cut.
        for (auto& ev : s.core->events(0, 5000)) CHECK(!(ev.msg_id == dec_id(whole) && has(ev.text, cut_note)));

        // A receipt can reach the core before the same transmission's ARQ confirm.
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.linked = R"([{"service":"mars","to":"FARSTN","arq":true}])";
        }
        f.mode = "hold";
        // So can the peer's ACK: the send counts once, at the ACK.
        for (const std::string order : {"receipt-early", "receipt-late", "ack-early"}) {
            const bool early = order == "receipt-early", ack_early = order == "ack-early";
            const std::string serial = early ? "0051" : ack_early ? "0053" : "0052";
            const std::string id = s.written(
                "FARSTN", "VZCZC\r\nRR FARSTN DE AAA #" + serial +
                          " 3331200\r\nR 291200Z NOV 2099\r\nFM AAA\r\nTO FARSTN\r\nBT\r\nUNCLAS\r\nARQ\r\nBT\r\nNNNN\r\n");
            auto receipt = [&](const std::string& rid) {
                const auto data = frame(rid, "FARSTN", "AAA", "AAA-CM DE FARSTN-CM//QSL _R_AAA #" + serial +
                                                             " 3331200/FARSTN  //1200K");
                CHECK(f.indicate("mars", 13, ind(data)));
                CHECK(wait_for([&] { return s.state(rid) == "received"; }, 5000));
            };
            if (early) {
                // Written to the outbox, still waiting for the operator.
                receipt("QSL-UNSENT");
                CHECK(has(s.events_text(), id + ": no completed send"));
                CHECK(!s.core->out_receipt(id));
            }
            const auto before = f.count_reqs();
            CHECK(flag(s.y(id), "asked"));
            CHECK(wait_for([&] { return f.count_reqs() > before; }, 5000));
            CHECK(f.req(before).p.service.tx_mode == s5066::kArq);
            const auto rid = "QSL-" + serial;
            if (early) {
                receipt(rid);
                CHECK(s.state(id) == "written" && s.core->get(id)->sends == 0);
                CHECK(s.core->out_receipt(id).has_value());
            }
            if (ack_early) {
                Frame ack;
                ack.type = FrameType::Ack;
                ack.id = id;
                ack.src = "FARSTN";
                ack.dst = "AAA";
                ack.prec = 'R';
                CHECK(f.indicate("mars", 13, ind(encode(ack))));
                CHECK(wait_for([&] { return s.state(id) == "acked"; }, 5000));
                CHECK(s.core->get(id)->sends == 1);
                receipt(rid);
                CHECK(s.core->out_receipt(id).has_value());
            }
            CHECK(f.answer_one(true));
            CHECK(wait_for([&] { return s.state(id) == "delivered"; }, 5000));
            if (order == "receipt-late") receipt(rid);
            const auto recorded = s.core->out_receipt(id);
            CHECK(recorded && recorded->receipt_id == rid);
            CHECK(s.state(id) == "delivered" && s.core->get(id)->sends == 1);
        }
        f.stop();
    }

    // ---- the content check of a live burst (docs/api.md, In box, "check"): the row is there at
    //      once, the result arrives later on the heard entry and marks every row made from the bytes.
    {
        const fs::path cdir = base / "checks";
        fs::create_directories(cdir);
        FakeController f;
        f.dir = cdir;
        f.start({"mars", "amateur"});
        auto st = std::make_unique<Station>(base / "CK", cdir);
        CHECK(wait_for([&] { return st->link->bound("mars", false); }, 5000));
        auto ind = [](const std::string& data) {
            return s5066::unidata_indication(0, 13, s5066::kBroadcastAddress, s5066::kNonArqBroadcast, 0, 0, data);
        };
        auto dec_id = [](const std::string& data) { return "DEC-" + sha256_hex(data).substr(0, 12); };
        auto row = [&](const std::string& id) {
            JsonValue g = parsed(call(*st->core, {{"cmd", "get"}, {"id", id}}));
            const JsonValue* x = g.get("inbox");
            return x && x->type == JsonValue::Type::Array && !x->arr.empty() ? x->arr[0] : JsonValue{};
        };
        auto state = [&](const std::string& id) { return str(sub(row(id), "check"), "state"); };
        auto becomes = [&](const std::string& id, const std::string& want) {
            return wait_for([&] { return state(id) == want; }, 8000);
        };
        auto revision = [&] {  // status leaves it out while no row has a check
            return std::max(0LL, num(parsed(call(*st->core, {{"cmd", "status"}})), "checks"));
        };
        auto events = [&](const std::string& id) {
            std::string all;
            JsonValue g = parsed(call(*st->core, {{"cmd", "get"}, {"id", id}}));
            if (const JsonValue* e = g.get("events"); e && e->is_array())
                for (auto& x : e->arr) all += str(x, "text") + "\n";
            return all;
        };
        long long seq = 0;
        auto hear = [&](const std::string& data, const std::string& check) {
            FakeController::Heard h;
            h.seq = ++seq;
            h.data = data;
            h.channel = "P1";
            h.check = check;
            f.put_heard(h);
            CHECK(f.indicate("mars", 13, ind(data)));
            CHECK(wait_for([&] { return st->core->get(dec_id(data)).has_value(); }, 5000));
            return seq;
        };
        const std::string waiting = R"({"state":"waiting"})";
        const std::string good = R"({"state":"good","verified":5,"bytes":5,"why":"content check verified every byte"})";

        CHECK(revision() == 0);
        const std::string a = "VZCZC\r\nRR AAA DE FARSTN #0042 3300101\r\nBT\r\nUNCLAS\r\nCHECK ONE\r\nBT\r\nNNNN\r\n";
        const auto sa = hear(a, waiting);
        CHECK(becomes(dec_id(a), "waiting"));
        std::string pid;
        for (auto& m : st->core->list(500))
            if (m.id.rfind("PLAIN-", 0) == 0 && has(m.body, "CHECK ONE")) pid = m.id;
        CHECK(!pid.empty() && state(pid) == "waiting");
        const auto before = st->core->get(pid);
        const auto rev = revision();
        CHECK(rev > 0);
        // Wrong: both rows are marked, and nothing else about them or what the station sends changes.
        const size_t reqs = f.count_reqs();
        f.set_check(sa, R"({"state":"wrong","why":"content check: window check NOT REAL in block 1"})");
        CHECK(becomes(dec_id(a), "wrong") && becomes(pid, "wrong"));
        CHECK(revision() > rev);
        const auto after = st->core->get(pid);
        CHECK(after && before && after->state == before->state && after->body == before->body);
        CHECK(f.count_reqs() == reqs);
        CHECK(has(events(dec_id(a)), "content check: wrong"));
        CHECK(wait_for([&] { return st->gk->check_waiting() == 0; }, 3000));
        // The list carries it too.
        CHECK(has(call(*st->core, {{"cmd", "list"}, {"dir", "in"}}), "\"check\":{\"state\":\"wrong\""));

        // The result is there before the core has made the row: the row gets it.
        const std::string b = "GOODY";
        hear(b, good);
        CHECK(becomes(dec_id(b), "good"));
        CHECK(num(sub(row(dec_id(b)), "check"), "verified") == 5 && num(sub(row(dec_id(b)), "check"), "bytes") == 5);

        // Each other state, and an older gale-rx whose entry has no check.
        hear("PARTLY", R"({"state":"part","verified":3,"bytes":6})");
        CHECK(becomes(dec_id("PARTLY"), "part") && num(sub(row(dec_id("PARTLY")), "check"), "verified") == 3);
        hear("OTHERS", R"({"state":"other"})");
        CHECK(becomes(dec_id("OTHERS"), "other"));
        hear("NOTAPPLICABLE", R"({"state":"none"})");
        CHECK(becomes(dec_id("NOTAPPLICABLE"), "none"));
        hear("OLD GALE RX", "");
        CHECK(becomes(dec_id("OLD GALE RX"), "none"));
        // A burst status names no entry for (a 5066 node's traffic): no check will come.
        CHECK(f.indicate("mars", 13, ind("FROM A NODE")));
        CHECK(becomes(dec_id("FROM A NODE"), "none"));

        // The same bytes heard again never hide a better-known result; wrong replaces good and stays.
        hear(b, R"({"state":"none"})");
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        CHECK(state(dec_id(b)) == "good");
        hear(b, R"({"state":"wrong"})");
        CHECK(becomes(dec_id(b), "wrong"));
        CHECK(has(events(dec_id(b)), "It replaces good for the same bytes"));
        hear(b, good);
        CHECK(wait_for([&] { return has(events(dec_id(b)), "The mark stays wrong"); }, 6000));
        CHECK(state(dec_id(b)) == "wrong");

        // Two receptions of equal bytes, one row. Each entry gets its own result, and the first's
        // arrives after the second was received: good then wrong, wrong then good, and the second
        // ended while the first still waits.
        auto twice = [&](const std::string& data, const std::string& second) {
            const auto first = hear(data, waiting);
            CHECK(becomes(dec_id(data), "waiting"));
            return std::pair{first, hear(data, second)};
        };
        {
            const auto [s1, s2] = twice("GOOD THEN WRONG", waiting);
            f.set_check(s1, good);
            CHECK(becomes(dec_id("GOOD THEN WRONG"), "good"));
            f.set_check(s2, R"({"state":"wrong"})");
            CHECK(becomes(dec_id("GOOD THEN WRONG"), "wrong"));
        }
        {
            const auto [s1, s2] = twice("WRONG THEN GOOD", waiting);
            f.set_check(s1, R"({"state":"wrong"})");
            CHECK(becomes(dec_id("WRONG THEN GOOD"), "wrong"));
            f.set_check(s2, good);
            CHECK(wait_for([&] { return has(events(dec_id("WRONG THEN GOOD")), "The mark stays wrong"); }, 6000));
            CHECK(state(dec_id("WRONG THEN GOOD")) == "wrong");
            CHECK(wait_for([&] { return st->gk->check_waiting() == 0; }, 3000));
        }
        {
            const auto [s1, s2] = twice("SECOND ENDS FIRST", good);
            (void)s2;
            CHECK(becomes(dec_id("SECOND ENDS FIRST"), "good"));
            CHECK(st->gk->check_waiting() == 1);  // the first is still awaited
            f.set_check(s1, R"({"state":"wrong"})");
            CHECK(becomes(dec_id("SECOND ENDS FIRST"), "wrong"));
        }
        {
            const auto [s1, s2] = twice("SECOND HAS NO CHECK", R"({"state":"none"})");
            (void)s2;
            CHECK(becomes(dec_id("SECOND HAS NO CHECK"), "none"));
            f.set_check(s1, good);
            CHECK(becomes(dec_id("SECOND HAS NO CHECK"), "good"));
        }

        // No result in time: no row waits for ever. A later result is still taken.
        const std::string c = "SLOW CHECK";
        const auto sc = hear(c, waiting);
        CHECK(becomes(dec_id(c), "waiting"));
        st->now = st->now.load() + GaleKey::kCheckLimitS - 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        CHECK(state(dec_id(c)) == "waiting");
        st->now = st->now.load() + 2;
        CHECK(becomes(dec_id(c), "no_result"));
        f.set_check(sc, good);
        CHECK(wait_for([&] { return state(dec_id(c)) == "good"; }, 12000));

        // A restart of the core: a row still waiting takes its result, the others keep theirs. A
        // restart of the controller (its list is gone) changes no row.
        const std::string d = "ACROSS A RESTART";
        const auto sd = hear(d, waiting);
        CHECK(becomes(dec_id(d), "waiting"));
        const auto kept = revision();
        st.reset();
        f.set_check(sd, good);
        st = std::make_unique<Station>(base / "CK", cdir);
        CHECK(becomes(dec_id(d), "good"));
        CHECK(state(dec_id(a)) == "wrong" && state(pid) == "wrong" && state(dec_id("PARTLY")) == "part");
        CHECK(revision() > kept);
        {
            std::lock_guard<std::mutex> g(f.mu);
            f.heard.clear();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        CHECK(state(dec_id(d)) == "good" && state(dec_id(a)) == "wrong");
        st.reset();
        f.stop();
    }

    // ---- no controller: nothing is handed down, the message stays written
    {
        const fs::path empty = base / "none";
        fs::create_directories(empty);
        Station s(base / "B", empty);
        const std::string id = s.written("FARSTN", "NOBODY THERE");
        std::string rep = call(*s.core, {{"cmd", "key_prepare"}, {"msg_id", id}});
        CHECK(!ok(rep) && has(str(parsed(rep), "error"), "not prepared"));
        CHECK(s.state(id) == "written");
        // The operator reads plain words and no path (mARScom-web#67).
        const std::string said = "no station controller answers for the amateur service: ";
        // A limit of their own: wait_for gives an hour, and a text that never comes
        // must fail the run soon, with its words.
        auto said_soon = [&](const std::string& text) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            while (!has(s.events_text(), text) && std::chrono::steady_clock::now() < until)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            return has(s.events_text(), text);
        };
        CHECK(said_soon(said + "your messages in it are not sent until one does"));
        CHECK(said_soon("service: nothing automatic is sent in it until one does"));
        CHECK(!has(s.events_text(), empty.string()));
        SisSend send;
        send.service = "amateur";
        std::string why;
        CHECK(!s.link->submit(send, &why));
        CHECK(why == said + "this message is not sent");
        send.service = "mars";
        send.automatic = true;
        CHECK(!s.link->submit(send, &why));
        CHECK(why == "no station controller answers for the mars service: nothing automatic is sent in it");
        // The name comes from outside: the link has no service tables of its own.
        s.link->set_shown([](const std::string&) { return std::string("SHOWN"); });
        CHECK(!s.link->submit(send, &why));
        CHECK(why == "no station controller answers for the SHOWN service: nothing automatic is sent in it");
    }

    refused_cancel_stops(base);
    refused_cancel_no_ack(base);
    refused_cancel_heard(base);
    refused_cancel_standing(base);

    fs::remove_all(base);
    return check::report("test_sis_controller");
}
