// Each service's address, end to end (docs/api.md, Services, "Each service's
// address on a send"; core.cpp, submit: the source is the service's own
// address, never a station-wide one). Two of the test services (greybeard-ale
// tests/make_test_services.py; Alex, 2026-12-07: tests needing several
// services use AMARS, AFMARS and ARS), with made-up calls and addresses:
//   - A, the two-service station: AFMARS and ARS, each with an address of its
//     own, and a call that differs from both;
//   - its peers, one-service stations whose call is their address: one in
//     AFMARS, one in ARS.
// Both ways in each service, the message goes out under the sender's address
// there, the far station takes it as its own, the far station's ACK and its
// operator's QSL receipt come back from the far station's address in that
// service, and the sender matches each one:
//   - AFMARS, framed (PNA1): the message, its frame ACK, the receipt;
//   - AFMARS, CP chat (plain): the chat and CP's ack|ID;
//   - ARS, plain ACP 127: the message and the receipt (its table allows no
//     automatic sends, so no automatic ACKs).
// A never answers under its call: nor does its BBS machine answer a command
// sent to its AFMARS address, nor does its orderwire go out under the call. An
// orderwire in a service with no address of its own is refused.
// A station the book holds under a short and a further address: a receipt from
// either matches the message sent to it, whichever of the two that went to; a
// receipt from a different station matches nothing.
#include "../src/api_server.h"
#include "../src/bbs.h"
#include "../src/core.h"
#include "../src/json.h"
#include "../src/loopback_modem.h"
#include "../src/ops.h"
#include "check.h"
#include "services_fixture.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <thread>
#include <unistd.h>

using namespace pna;
namespace fs = std::filesystem;

static bool wait_for(const std::function<bool()>& cond, int ms = 10000) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return cond();
}

static JsonValue call(Core& c, std::initializer_list<std::pair<std::string, std::string>> kv) {
    std::string line = "{";
    bool first = true;
    for (auto& [k, v] : kv) {
        if (!first) line += ",";
        first = false;
        line += "\"" + k + "\":\"" + v + "\"";
    }
    line += "}";
    JsonValue out;
    parse_json(ApiServer::handle(c, line), out);
    return out;
}
static bool flag(const JsonValue& v, const char* k) {
    const JsonValue* o = v.get(k);
    return o && o->type == JsonValue::Type::Bool && o->b;
}
static std::string str(const JsonValue& v, const char* k) {
    const JsonValue* x = v.get(k);
    return x && x->type == JsonValue::Type::String ? x->s : "";
}
static bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
static JsonValue msg(Core& c, const std::string& id) {
    JsonValue g = call(c, {{"cmd", "get"}, {"id", id}});
    const JsonValue* a = g.get("messages");
    return a && a->is_array() && !a->arr.empty() ? a->arr[0] : JsonValue();
}
static std::string state_of(Core& c, const std::string& id) {
    auto m = c.get(id);
    return m ? m->state : "";
}
static bool logged(Core& c, const std::string& part) {
    for (auto& ev : c.events(0, 100000))
        if (has(ev.text, part)) return true;
    return false;
}
static void dump(const char* who, Core& c) {
    for (auto& ev : c.events(0, 100000)) std::cerr << "  " << who << " " << ev.msg_id << ": " << ev.text << "\n";
}

static std::string acp127_fixture(const std::string& to, const std::string& de, const std::string& serial,
                          const std::string& text) {
    return "VZCZC\r\nRR " + to + " DE " + de + " #" + serial + " 3331200\r\nR 291200Z NOV 2099\r\nFM " + de + "\r\nTO " +
           to + "\r\nBT\r\nUNCLAS\r\n" + text + "\r\nBT\r\nNNNN\r\n";
}

// The test services' tables, greybeard-ale tests/make_test_services.py's
// output, kept apart from tests/fixtures/services so the tests that load every
// table there are unchanged.
static std::string test_service_tables_dir() { return std::string(PNA_SOURCE_DIR) + "/tests/fixtures/test-services"; }

// A copy of the test-service tables named in `only` (all when empty), mode
// 0644 as the loader wants.
static std::shared_ptr<const Services> tables_in(const fs::path& dir, const std::vector<std::string>& only) {
    fs::create_directories(dir);
    for (auto& e : fs::directory_iterator(test_service_tables_dir())) {
        if (e.path().extension() != ".json") continue;
        const std::string stem = e.path().stem().string();
        if (!only.empty() && std::find(only.begin(), only.end(), stem) == only.end()) continue;
        const fs::path out = dir / e.path().filename();
        fs::copy_file(e.path(), out, fs::copy_options::overwrite_existing);
        fs::permissions(out, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                                 fs::perms::others_read);
    }
    Services::Options o;
    o.require_root = false;
    std::vector<std::string> refused;
    auto s = std::shared_ptr<const Services>(Services::load(dir.string(), o, &refused));
    for (auto& r : refused) std::cerr << "  table refused: " << r << "\n";
    return s;
}

// A station: its call, and its own address file per service (none: the call).
struct Station {
    std::string call;
    std::map<std::string, std::string> own;
};
// The services: FR, framed with automatic ACKs and machine answers allowed;
// PL, plain with no automatic sends. Each address fits its table's
// call_pattern.
static const std::string FR = "afmars", PL = "ars";
// The two-service station: neither address is its call.
static const Station kA{"QQ9AAA1", {{"ars", "QQRAA1"}, {"afmars", "QQ2AAA1"}}};
// One-service peers: their identity file holds the call, so the call is the address.
static const Station kM{"QQ2MMM2", {{"afmars", "QQ2MMM2"}}};
static const Station kH{"QQRHH2", {{"ars", "QQRHH2"}}};

static CoreConfig config(const fs::path& dir, const Station& s, const std::string& rx_service) {
    CoreConfig c{s.call, (dir / (s.call + "-" + rx_service + ".db")).string(), 3, 1, true};
    c.durable_commits = false;  // the disk is not under test; a slow sync outlasts the waits here
    c.rx_service = rx_service;
    c.ack_timeout_s = 2;
    c.ack_retries = 50;
    c.loose_quiet_s = 1;
    for (auto& [svc, addr] : s.own) {
        const fs::path own = dir / (s.call + "-" + svc + "-own.txt");
        std::ofstream(own) << addr << "\n";
        c.own_address_files[svc] = own.string();
    }
    return c;
}

// The operator at `at` presses K on a message in: the receipt goes from
// `addr`, its address in the message's service, and never names `call`
// unless that is the address. Returns the receipt's out id.
static std::string k_at(Core& at, const std::string& id, const std::string& addr, const std::string& own_call) {
    JsonValue q = call(at, {{"cmd", "qsl"}, {"id", id}, {"send", "Y"}});
    CHECK(flag(q, "sent") && !str(q, "out_id").empty());
    if (!flag(q, "sent")) std::cerr << "  qsl: " << str(q, "error") << str(q, "not_sent") << "\n";
    const std::string out = str(q, "out_id");
    auto r = at.get(out);
    CHECK(r && r->src == addr);
    CHECK(r && has(r->body, " DE " + addr + "-CM") && has(r->body, "/" + addr));
    if (own_call != addr) CHECK(r && !has(r->body, own_call));
    if (r) std::cerr << "  receipt from " << addr << ": " << r->body << "\n";
    return out;
}

// `from`'s message, receipted by `by` at `to`.
static void receipted(Core& from, Core& to, const std::string& id, const std::string& by) {
    const bool got = wait_for([&] { return flag(msg(from, id), "receipted"); });
    CHECK(got);
    if (!got) {
        dump("sender", from);
        dump("receiver", to);
    }
    const JsonValue m = msg(from, id);
    const JsonValue* r = m.get("receipt");
    CHECK(r && str(*r, "by") == by);
}

// `from` sends ACP 127 to `to_addr` from `from_addr` in `svc`; `to` takes it
// as its own. Returns {the out id, the id at the receiver}.
static std::pair<std::string, std::string> send_in(Core& from, Core& to, const std::string& svc,
                                                   const std::string& from_addr, const std::string& to_addr,
                                                   const std::string& serial, const std::string& text) {
    std::string e;
    const std::string id = from.submit(to_addr, 'R', acp127_fixture(to_addr, from_addr, serial, text), &e, SendOpts::in(svc));
    CHECK(!id.empty());
    if (id.empty()) std::cerr << "  submit " << text << ": " << e << "\n";
    CHECK(from.get(id) && from.get(id)->src == from_addr);
    std::string at;
    const bool came = wait_for([&] {
        for (auto& m : to.list(500))
            if (m.direction == "in" && has(m.body, text)) at = m.id;
        return !at.empty();
    });
    CHECK(came);
    auto in = to.get(at);
    CHECK(in && in->state == "received" && in->dst == to_addr);
    if (in && (in->state != "received" || in->dst != to_addr)) {
        std::cerr << "  " << text << " at the receiver: " << in->state << ", to " << in->dst << "\n";
        dump("receiver", to);
    }
    return {id, at};
}

int main() {
    fs::path dir = fs::temp_directory_path() / ("pna_ra_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    auto two = tables_in(dir / "svc-two", {FR, PL});
    auto fr_only = tables_in(dir / "svc-fr", {FR});
    auto pl_only = tables_in(dir / "svc-pl", {PL});
    CHECK(two && two->find(FR) && two->find(PL));
    CHECK(fr_only && fr_only->find(FR) && !fr_only->find(PL));
    CHECK(pl_only && pl_only->find(PL) && !pl_only->find(FR));
    if (!two || !fr_only || !pl_only) return check::report("test_receipt_address");
    const std::string a_fr = kA.own.at(FR), a_pl = kA.own.at(PL);
    std::string e;

    // ---- FR (AFMARS): A and its one-service peer M ----
    {
        auto ma = std::make_unique<LoopbackModem>(0);
        auto mm = std::make_unique<LoopbackModem>(0);
        LoopbackModem::share({ma.get(), mm.get()});
        Core a(config(dir, kA, FR), std::move(ma));
        Core m(config(dir, kM, FR), std::move(mm));
        a.set_services(two);
        m.set_services(fr_only);
        // A: two services, two addresses, neither its call. M: its call.
        CHECK(a.service_address(FR) == a_fr && a.service_address(PL) == a_pl);
        CHECK(a_fr != kA.call && a_pl != kA.call);
        CHECK(m.service_address(FR) == kM.call);
        start_released(a);
        start_released(m);

        // A sends framed: M's ACK and M's receipt come back, and A matches each.
        auto [a1, a1_at_m] = send_in(a, m, FR, a_fr, kM.call, "0021", "FR FROM A");
        CHECK(wait_for([&] { return state_of(a, a1) == "acked"; }));
        k_at(m, a1_at_m, kM.call, kM.call);
        receipted(a, m, a1, kM.call);

        // M sends framed to A's FR address: A's ACK and A's receipt, from
        // that address, and M matches each.
        auto [m1, m1_at_a] = send_in(m, a, FR, kM.call, a_fr, "0022", "FR FROM M");
        const bool m1_acked = wait_for([&] { return state_of(m, m1) == "acked"; });
        CHECK(m1_acked);
        if (!m1_acked) dump("M", m);
        k_at(a, m1_at_a, a_fr, kA.call);
        receipted(m, a, m1, a_fr);

        // CP chat, plain both ways: each side's ack|ID comes back.
        CHECK(a.set_link_format(kM.call, "plain", &e) && m.set_link_format(a_fr, "plain", &e));
        JsonValue r = call(m, {{"cmd", "send_chat"}, {"service", FR}, {"call", a_fr}, {"station", kM.call},
                               {"text", "HOW COPY A"}, {"to_station", a_fr}});
        CHECK(flag(r, "ok") && str(r, "message").compare(0, 5, "chat|") == 0);
        const std::string mchat = str(r, "id");
        const bool mchat_acked = wait_for([&] { return state_of(m, mchat) == "acked"; });
        CHECK(mchat_acked);
        if (!mchat_acked) {
            dump("A", a);
            dump("M", m);
        }
        r = call(a, {{"cmd", "send_chat"}, {"service", FR}, {"call", kM.call}, {"station", a_fr},
                     {"text", "HOW COPY M"}, {"to_station", kM.call}});
        CHECK(flag(r, "ok"));
        const std::string achat = str(r, "id");
        CHECK(a.get(achat) && a.get(achat)->src == a_fr);
        CHECK(wait_for([&] { return state_of(a, achat) == "acked"; }));

        // A BBS machine command to A's FR address with -CM: A's machine
        // takes it as its own and answers from that address, never the call.
        {
            bbs::Engine& bbs_a = bbs::engine(a);
            r = call(a, {{"cmd", "bbs_set"}, {"machine_mode", "true"}, {"commands_ct_only", "false"},
                         {"ack_delay_ms", "0"}});
            CHECK(flag(r, "machine_mode"));
            const std::string cmd = a_fr + "-CM DE " + kM.call + " // VER // 1200Z K";
            CHECK(!m.submit(a_fr, 'R', cmd, &e, SendOpts::in(FR)).empty());
            std::string ans;
            const bool answered = wait_for([&] {
                bbs_a.pump();
                for (auto& x : a.list(500))
                    if (x.direction == "out" && x.dst == kM.call && has(x.body, bbs::kVersion)) ans = x.id;
                return !ans.empty();
            });
            CHECK(answered);
            if (!answered) dump("A", a);
            auto ar = a.get(ans);
            CHECK(ar && ar->src == a_fr);
            CHECK(ar && has(ar->body, "DE " + a_fr + "-CM") && !has(ar->body, kA.call));
            if (ar) std::cerr << "  machine answer: " << ar->body << "\n";
        }

        // An orderwire goes out under A's FR address: in the service named,
        // and with none named, to ALL, in the service A receives in.
        r = call(a, {{"cmd", "orderwire"}, {"to", kM.call}, {"text", "QRV"}, {"service", FR}});
        CHECK(flag(r, "ok"));
        CHECK(logged(a, "orderwire to " + kM.call + " queued, from " + a_fr + " in the " + FR + " service"));
        r = call(a, {{"cmd", "orderwire"}, {"text", "QST QRV"}});
        CHECK(flag(r, "ok"));
        CHECK(logged(a, "orderwire to ALL queued, from " + a_fr + " in the " + FR + " service"));
        a.stop();
        m.stop();
    }

    // ---- PL (ARS), plain ACP 127: A and its one-service peer H ----
    {
        auto ma = std::make_unique<LoopbackModem>(0);
        auto mh = std::make_unique<LoopbackModem>(0);
        LoopbackModem::share({ma.get(), mh.get()});
        Core a(config(dir, kA, PL), std::move(ma));
        Core h(config(dir, kH, PL), std::move(mh));
        a.set_services(two);
        h.set_services(pl_only);
        CHECK(h.service_address(PL) == kH.call);
        start_released(a);
        start_released(h);
        CHECK(a.set_link_format(kH.call, "plain", &e) && h.set_link_format(a_pl, "plain", &e));

        // A sends: H's receipt comes back, and A matches it.
        auto [a1, a1_at_h] = send_in(a, h, PL, a_pl, kH.call, "0031", "PL FROM A");
        k_at(h, a1_at_h, kH.call, kH.call);
        receipted(a, h, a1, kH.call);

        // H sends to A's PL address: A takes it as its own, and its
        // receipt from that address is matched at H.
        auto [h1, h1_at_a] = send_in(h, a, PL, kH.call, a_pl, "0032", "PL FROM H");
        k_at(a, h1_at_a, a_pl, kA.call);
        receipted(h, a, h1, a_pl);

        // An orderwire to ALL, no service named: the service A receives in,
        // from A's address there.
        JsonValue r = call(a, {{"cmd", "orderwire"}, {"text", "QST QRV"}});
        CHECK(flag(r, "ok"));
        CHECK(logged(a, "orderwire to ALL queued, from " + a_pl + " in the " + PL + " service"));
        a.stop();
        h.stop();
    }

    // ---- PL: one station, a short and a further address in A's book ----
    {
        const fs::path sub = dir / "book";
        fs::create_directories(sub);
        auto ma = std::make_unique<LoopbackModem>(0);
        auto mh = std::make_unique<LoopbackModem>(0);
        LoopbackModem::share({ma.get(), mh.get()});
        const CoreConfig ca = config(sub, kA, PL);
        Core a(ca, std::move(ma));
        Core h(config(sub, kH, PL), std::move(mh));
        a.set_services(two);
        h.set_services(pl_only);
        // The further address is the call; the short one is the ALE address.
        BookEntry peer, other;
        peer.name = peer.call = kH.call;
        peer.ale = "QRH";
        other.name = other.call = "QQRKK3";
        other.ale = "QRK";
        peer.world = other.world = PL;
        auto book = std::make_shared<Ops>(a.station(), ca.db_path);
        CHECK(book->book_put(peer, &e) && book->book_put(other, &e));
        a.set_ops(book);
        start_released(a);
        start_released(h);

        // A receipt line heard at A from `from`, naming `by` as the receiving
        // station. H's modem carries every one: A reads the sender in the text.
        auto receipt = [&](const std::string& from, const std::string& by, const std::string& serial) {
            const std::string line = a_pl + "-CM DE " + from + "-CM//QSL _R_" + a_pl + " #" + serial +
                                     " 3331200/" + by + "  //1200K";
            const std::string id = h.submit(a_pl, 'R', line, &e, SendOpts::in(PL, "", "ACP201_CHAT"));
            CHECK(!id.empty());
            return id;
        };
        auto receipt_id = [&](const std::string& id) {
            const JsonValue m = msg(a, id);
            const JsonValue* r = m.get("receipt");
            return r && r->type == JsonValue::Type::Object ? str(*r, "receipt_id") : "";
        };
        int serial = 41;
        for (const std::string& to : {peer.ale, peer.call}) {
            for (const std::string& from : {peer.ale, peer.call}) {
                const std::string n = "00" + std::to_string(serial++);
                const std::string id = a.submit(to, 'R', acp127_fixture(to, a_pl, n, "BOOK " + n), &e, SendOpts::in(PL));
                CHECK(!id.empty() && a.get(id) && a.get(id)->dst == to);
                CHECK(wait_for([&] { return state_of(a, id) == "sent"; }));
                // A different station, under either of its own addresses and
                // naming the right receiving station: no match.
                for (const std::string& wrong : {other.ale, other.call}) {
                    const std::string rid = receipt(wrong, to, n);
                    CHECK(wait_for([&] {
                        for (auto& ev : a.events(0, 100000))
                            if (ev.msg_id == rid && has(ev.text, "a receipt for no message of ours")) return true;
                        return false;
                    }));
                    CHECK(!flag(msg(a, id), "receipted"));
                }
                const std::string rid = receipt(from, from, n);
                const bool matched = wait_for([&] { return receipt_id(id) == rid; }, 3000);
                std::cerr << "  sent to " << to << ", receipt from " << from << ": "
                          << (matched ? "matched" : "NOT MATCHED") << "\n";
                CHECK(matched);
                if (matched) receipted(a, h, id, from);
            }
        }
        a.stop();
        h.stop();
    }

    // ---- an orderwire in a service with no address of its own: refused ----
    {
        // Its identity file holds no address; the call never stands in.
        static const Station kX{"QQ9XXX3", {{"ars", ""}}};
        Core x(config(dir, kX, PL), std::make_unique<LoopbackModem>(0));
        x.set_services(pl_only);
        CHECK(x.service_address(PL).empty());
        JsonValue r = call(x, {{"cmd", "orderwire"}, {"text", "QST QRV"}});
        CHECK(!flag(r, "ok") && has(str(r, "error"), "no address of its own"));
        if (flag(r, "ok")) std::cerr << "  orderwire with no address was taken\n";
    }

    fs::remove_all(dir);
    return check::report("test_receipt_address");
}
