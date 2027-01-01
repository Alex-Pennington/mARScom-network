// A QSL receipt back (docs/api.md, "A receipt back"): A sends ACP 127 to B,
// B's operator presses K, and B's receipt comes back to A. A's message shows
// receipted, by B, and the core sends it no more by itself: not by the ack
// timer, not when B is heard. Framed (PNA1) and plain alike. A receipt from a
// third station, or for a serial A never sent, changes nothing; the same
// receipt heard twice makes one match; a second receipt is logged only; the
// match survives a restart. The amateur service allows no automatic ACKs, so
// A's messages stay sent and its ack timer would send them again. Every call
// here is made up.
#include "../src/api_server.h"
#include "../src/core.h"
#include "../src/frame.h"
#include "../src/json.h"
#include "../src/loopback_modem.h"
#include "../src/ops.h"
#include "check.h"
#include "services_fixture.h"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unistd.h>

using namespace pna;
namespace fs = std::filesystem;

// Every wait is for something that must happen, so its limit only ends a run
// that has failed. A slow computer gets far longer than `ms`; a fast one goes
// on as soon as the thing has happened.
static constexpr int kSlowMs = 3600000;
static bool wait_for(const std::function<bool()>& cond, int ms = 10000) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(ms, kSlowMs));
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

// get's message object.
static JsonValue msg(Core& c, const std::string& id) {
    JsonValue g = call(c, {{"cmd", "get"}, {"id", id}});
    const JsonValue* a = g.get("messages");
    return a && a->is_array() && !a->arr.empty() ? a->arr[0] : JsonValue();
}
// The receipt_id of a message's receipt back, "" for none.
static std::string receipt_id_of(const JsonValue& m) {
    const JsonValue* r = m.get("receipt");
    return r && r->type == JsonValue::Type::Object ? str(*r, "receipt_id") : "";
}
static bool logged(Core& c, const std::string& id, const std::string& part) {
    for (auto& e : c.events(0, 100000))
        if ((id.empty() || e.msg_id == id) && has(e.text, part)) return true;
    return false;
}
static void sql(const std::string& db, const std::string& q) {
    sqlite3* h = nullptr;
    sqlite3_open(db.c_str(), &h);
    sqlite3_busy_timeout(h, 5000);
    char* e = nullptr;
    if (sqlite3_exec(h, q.c_str(), nullptr, nullptr, &e) != SQLITE_OK) std::cerr << "  sql: " << (e ? e : "") << "\n";
    sqlite3_free(e);
    sqlite3_close(h);
}

static std::string acp127_fixture(const std::string& to, const std::string& de, const std::string& serial,
                          const std::string& text) {
    return "VZCZC\r\nRR " + to + " DE " + de + " #" + serial + " 3331200\r\nR 291200Z NOV 2099\r\nFM " + de + "\r\nTO " +
           to + "\r\nBT\r\nUNCLAS\r\n" + text + "\r\nBT\r\nNNNN\r\n";
}
static std::string receipt_line(const std::string& to, const std::string& from, const std::string& of,
                                const std::string& serial, const std::string& by, const std::string& time = "3331200") {
    return to + "-CM DE " + from + "-CM//QSL _R_" + of + " #" + serial + " " + time + "/" + by + "  //1200K";
}

class RecordingModem : public LoopbackModem {
public:
    bool send(const std::string& bytes) override {
        if (!LoopbackModem::send(bytes)) return false;
        std::lock_guard<std::mutex> lock(mu_);
        last_ = bytes;
        return true;
    }

    std::string last_send() {
        std::lock_guard<std::mutex> lock(mu_);
        return last_;
    }

private:
    std::mutex mu_;
    std::string last_;
};

// A modem that ends each send only when the test says so, and hears only what
// the test gives it.
class HandModem : public ModemDriver {
public:
    void start(Callbacks cb) override { cb_ = std::move(cb); }
    void stop() override {}
    bool ready() const override { return true; }
    bool busy() const override { return false; }
    bool send(const std::string&) override {
        ++sends_;
        return true;
    }
    std::string describe() const override { return "hand"; }
    int sends() const { return sends_; }
    void hear(const std::string& bytes) { cb_.on_rx(bytes); }
    void done() { cb_.on_tx_done(true, ""); }

private:
    Callbacks cb_;
    std::atomic<int> sends_{0};
};

// The peer's ACK is heard before the send has returned. The send counts, once,
// and the peer's receipt is taken, whether it comes before the send returns or
// after. A message that was never sent still counts none and takes no receipt.
static void early_ack(const fs::path& dir, bool instant, bool receipt_first) {
    fs::create_directories(dir);
    auto modem = std::make_unique<HandModem>();
    auto* wire = modem.get();
    CoreConfig cfg{"TEST-RXA", (dir / "a.db").string(), 3, 1, false};
    cfg.rx_service = "amateur";
    cfg.ack_timeout_s = 0;
    cfg.instant_loopback = instant;
    const auto own = dir / "own.txt";
    std::ofstream(own) << "TEST-RXA\n";
    cfg.own_address_files["amateur"] = own.string();
    Core a(cfg, std::move(modem));
    a.set_services(test_services_with_amateur_key_policy());
    start_released(a);
    std::string error;
    auto hear = [&](FrameType type, const std::string& id, const std::string& body) {
        Frame f;
        f.type = type;
        f.id = id;
        f.src = "TEST-RXB";
        f.dst = "TEST-RXA";
        f.prec = 'R';
        f.body = body;
        wire->hear(encode(f));
    };
    auto receipt = [&](const std::string& rid, const std::string& serial) {
        hear(FrameType::Msg, rid, receipt_line("TEST-RXA", "TEST-RXB", "TEST-RXA", serial, "TEST-RXB"));
    };
    auto submit = [&](const std::string& serial) {
        return a.submit("TEST-RXB", 'R', acp127_fixture("TEST-RXB", "TEST-RXA", serial, "EARLY ACK"), &error,
                        SendOpts::in("amateur"));
    };

    const auto sent = submit("0061");
    CHECK(!sent.empty() && wait_for([&] { return wire->sends() == 1; }));
    hear(FrameType::Ack, sent, "");
    CHECK(a.get(sent) && a.get(sent)->state == "acked" && a.get(sent)->sends == 1);
    hear(FrameType::Ack, sent, "");  // heard twice: still one send
    if (receipt_first) receipt("EARLY-QSL", "0061");
    wire->done();
    if (!receipt_first) receipt("EARLY-QSL", "0061");
    CHECK(a.get(sent) && a.get(sent)->state == "acked" && a.get(sent)->sends == 1);
    CHECK(receipt_id_of(msg(a, sent)) == "EARLY-QSL");

    a.emcon_on();
    const auto unsent = submit("0062");
    CHECK(!unsent.empty());
    hear(FrameType::Ack, unsent, "");
    receipt("UNSENT-QSL", "0062");
    CHECK(a.get(unsent) && a.get(unsent)->sends == 0);
    CHECK(receipt_id_of(msg(a, unsent)).empty());
    CHECK(logged(a, "UNSENT-QSL", unsent + ": no completed send"));
    a.stop();
}

// RC-E01: a QSL identifies the transmission heading, not the local row ID.
static void repeated_copies(const fs::path& dir, const std::string& service) {
    fs::create_directories(dir);
    auto ma = std::make_unique<RecordingModem>();
    auto* wire = ma.get();
    auto mb = std::make_unique<LoopbackModem>(0);
    auto* receive_wire = mb.get();
    LoopbackModem::share({ma.get(), mb.get()});
    auto config = [&](const std::string& station) {
        CoreConfig cfg{station, (dir / (station + ".db")).string(), 3, 1, false};
        cfg.rx_service = service;
        cfg.ack_timeout_s = 0;
        const auto own = dir / (station + "-own.txt");
        std::ofstream(own) << station << "\n";
        cfg.own_address_files[service] = own.string();
        return cfg;
    };
    Core a(config("TEST-RXA"), std::move(ma));
    auto receive_config = config("TEST-RXB");
    receive_config.send_acks = test_services_with_amateur_key_policy()->find(service)->allows("machine");
    Core b(receive_config, std::move(mb));
    a.set_services(test_services_with_amateur_key_policy());
    b.set_services(test_services_with_amateur_key_policy());
    start_released(a);
    start_released(b);
    std::string error;
    CHECK(a.set_link_format("TEST-RXB", "plain", &error));

    for (const std::string serial : {"0041", "0042", "0043"}) {
        const bool later_sent = serial != "0041";
        const bool collision = serial == "0043";
        const std::string body = acp127_fixture("TEST-RXB", "TEST-RXA", serial, "REPEATED COPY");
        const auto first = a.submit("TEST-RXB", 'R', body, &error, SendOpts::in(service));
        auto state = [&](const std::string& id) {
            auto row = a.get(id);
            return row ? row->state : "";
        };
        CHECK(wait_for([&] { return state(first) == "sent"; }, 3000));
        // ACP 127(G) §§115–116, 122, 129, 419.e and Annex B, format line 3:
        // the calling station's routing indicator, station serial number,
        // and filing time identify the message. A rerun repeats the message.
        const auto original_bytes = wire->last_send();
        CHECK(original_bytes == body);
        CHECK(has(original_bytes, "DE TEST-RXA #" + serial + " 3331200\r\n"));
        if (later_sent) release_emcon(a);
        else a.emcon_on();
        std::string second;
        if (collision) {
            const auto other = acp127_fixture("TEST-RXB", "TEST-RXA", serial, "INDEPENDENT MESSAGE");
            second = a.submit("TEST-RXB", 'R', other, &error, SendOpts::in(service));
        } else {
            // As a screen resends: the core holds the question, and the y comes over 0.5 s after it.
            const auto asked = str(call(a, {{"cmd", "retransmit_prepare"}, {"id", first}, {"to", "TEST-RXB"}}),
                                   "prepare_id");
            std::this_thread::sleep_for(std::chrono::milliseconds(550));
            second = str(call(a, {{"cmd", "retransmit"}, {"id", first}, {"to", "TEST-RXB"}, {"prepare_id", asked},
                                  {"confirm", "Y"}}),
                         "out_id");
        }
        CHECK(!second.empty() && first != second);
        const std::string expected = later_sent ? "sent" : "queued";
        CHECK(wait_for([&] { return state(second) == expected; }, 3000));
        if (later_sent && !collision) CHECK(wire->last_send() == original_bytes);
        if (later_sent)
            sql(a.db_path(), "UPDATE messages SET next_try_at = " + std::to_string(now_utc() + 300) +
                             " WHERE id IN ('" + first + "', '" + second + "')");
        const auto receipt = b.submit("TEST-RXA", 'R', receipt_line("TEST-RXA", "TEST-RXB", "TEST-RXA",
                                                                    serial, "TEST-RXB"),
                                      &error, SendOpts::in(service, "", "ACP201_CHAT"));
        CHECK(!receipt.empty());
        CHECK(wait_for([&] { return logged(a, receipt, "the receipt for ") ||
                                    logged(a, receipt, "ambiguous receipt"); }, 3000));
        CHECK(str(msg(a, receipt), "receipt_for") == (collision ? "" : first));
        CHECK(receipt_id_of(msg(a, first)) == (collision ? "" : receipt));
        CHECK(receipt_id_of(msg(a, second)) == (collision ? "" : receipt));
        CHECK(state(first) == "sent" && state(second) == (later_sent ? "sent" : "cancelled"));
        if (later_sent) {
            const auto original = a.get(first);
            const auto resent = a.get(second);
            CHECK(original && resent && (original->next_try_at > 0) == collision &&
                  (resent->next_try_at > 0) == collision);
        }
        CHECK(logged(a, receipt, "fault: ambiguous receipt") == collision);
        CHECK(a.status().counts.receipted == (serial == "0041" ? 1 : 2));
        release_emcon(a);
    }
    if (a.services()->find(service)->allows("machine")) {
        // Hold the air so the receipt and machine ACK are both ready at arbitration.
        receive_wire->hold(true);
        CHECK(a.set_link_format(b.station(), "pna1", &error));
        const auto sent = a.submit(b.station(), 'R', acp127_fixture(b.station(), a.station(), "0044", "QUEUE ORDER"),
                                   &error, SendOpts::in(service));
        CHECK(!sent.empty());
        CHECK(wait_for([&] { return b.status().acks_waiting == 1; }));
        const auto qsl = call(b, {{"cmd", "qsl"}, {"id", sent}, {"send", "Y"}});
        const auto receipt = str(qsl, "out_id");
        CHECK(flag(qsl, "sent") && !receipt.empty());
        const auto following = b.submit(a.station(), 'R', "FOLLOWING TRAFFIC", &error, SendOpts::in(service));
        CHECK(!following.empty());
        receive_wire->hold(false);

        CHECK(wait_for([&] { return logged(b, sent, "sending ack to"); }));
        CHECK(wait_for([&] { return flag(msg(a, sent), "receipted"); }));
        CHECK(wait_for([&] { return logged(b, following, "sending"); }));
        int64_t receipt_start = 0, ack_start = 0, following_start = 0;
        for (const auto& event : b.events(0, 200)) {
            if (event.msg_id == receipt && event.text.find("sending") == 0) receipt_start = event.seq;
            if (event.msg_id == sent && event.text.find("sending ack to") == 0) ack_start = event.seq;
            if (event.msg_id == following && event.text.find("sending") == 0) following_start = event.seq;
        }
        CHECK(receipt_start > 0 && receipt_start < ack_start && ack_start < following_start);
    }
    b.stop();
    a.stop();
}

// A receipt heard in another service than its message went out in matches
// nothing, and the log names both services (phoenix_nest_mars#22): A's link
// gives its heard traffic no service, as a burst link with no capture did.
static void service_mismatch(const fs::path& dir) {
    fs::create_directories(dir);
    auto ma = std::make_unique<LoopbackModem>(0);
    auto mb = std::make_unique<LoopbackModem>(0);
    LoopbackModem::share({ma.get(), mb.get()});
    auto config = [&](const std::string& station, const std::string& rx) {
        CoreConfig cfg{station, (dir / (station + ".db")).string(), 3, 1, false};
        cfg.rx_service = rx;
        cfg.ack_timeout_s = 0;
        const auto own = dir / (station + "-own.txt");
        std::ofstream(own) << station << "\n";
        cfg.own_address_files["mars"] = own.string();
        return cfg;
    };
    Core a(config("TEST-RXA", ""), std::move(ma));
    Core b(config("TEST-RXB", "mars"), std::move(mb));
    a.set_services(test_services_with_amateur_key_policy());
    b.set_services(test_services_with_amateur_key_policy());
    start_released(a);
    start_released(b);
    std::string error;
    CHECK(a.set_link_format("TEST-RXB", "plain", &error) && b.set_link_format("TEST-RXA", "plain", &error));
    const auto sent = a.submit("TEST-RXB", 'R', acp127_fixture("TEST-RXB", "TEST-RXA", "0051", "SERVICE MISMATCH"), &error,
                               SendOpts::in("mars"));
    CHECK(!sent.empty());
    CHECK(wait_for([&] { auto m = a.get(sent); return m && m->state == "sent"; }, 3000));
    const auto receipt = b.submit("TEST-RXA", 'R', receipt_line("TEST-RXA", "TEST-RXB", "TEST-RXA", "0051", "TEST-RXB"),
                                  &error, SendOpts::in("mars", "", "ACP201_CHAT"));
    CHECK(!receipt.empty());
    CHECK(wait_for([&] { return logged(a, "", "a receipt for no message of ours"); }, 3000));
    CHECK(logged(a, "", "not " + sent + ": sent in mars, heard in (no service)"));
    CHECK(receipt_id_of(msg(a, sent)).empty());
    b.stop();
    a.stop();
}

// The book keeps a station whose call messages do not take. No message of the
// operator's goes to it, but a message received from it is receipted as before.
static void short_call_receipt(const fs::path& dir) {
    fs::create_directories(dir);
    auto ma = std::make_unique<LoopbackModem>(0);
    auto mb = std::make_unique<LoopbackModem>(0);
    LoopbackModem::share({ma.get(), mb.get()});
    auto cfg = [&](const std::string& station) {
        CoreConfig c{station, (dir / (station + ".db")).string(), 3, 1, true};
        c.rx_service = "amateur";
        const fs::path own = dir / (station + "-own.txt");
        std::ofstream(own) << station << "\n";
        c.own_address_files["amateur"] = own.string();
        return c;
    };
    Core a(cfg("AB"), std::move(ma));
    Core b(cfg("TEST-RXB"), std::move(mb));
    a.set_services(test_services_with_amateur_key_policy());
    b.set_services(test_services_with_amateur_key_policy());
    auto book = std::make_shared<Ops>("TEST-RXB", (dir / "TEST-RXB.db").string());
    std::string e;
    BookEntry two;
    two.name = "TWO";
    two.call = two.ale = "AB";
    two.world = "amateur";
    CHECK(book->book_put(two, &e));
    b.set_ops(book);
    start_released(a);
    start_released(b);
    CHECK(b.submit("AB", 'R', "TO A SHORT CALL", &e, SendOpts::in("amateur")).empty() &&
          has(e, "TWO has the call AB"));
    const auto sent = a.submit("TEST-RXB", 'R', acp127_fixture("TEST-RXB", "AB", "0051", "FROM A SHORT CALL"), &e,
                               SendOpts::in("amateur"));
    CHECK(!sent.empty() && wait_for([&] { auto m = b.get(sent); return m && m->state == "received"; }));
    const JsonValue q = call(b, {{"cmd", "qsl"}, {"id", sent}, {"send", "Y"}});
    CHECK(flag(q, "sent") && !str(q, "out_id").empty());
    if (!flag(q, "sent")) std::cerr << "  qsl: " << str(q, "error") << str(q, "not_sent") << "\n";
    b.stop();
    a.stop();
}

int main() {
    fs::path dir = fs::temp_directory_path() / ("pna_rb_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string adb = (dir / "a.db").string();
    std::string e;

    auto ma = std::make_unique<LoopbackModem>(0);
    auto mb = std::make_unique<LoopbackModem>(0);
    auto mc = std::make_unique<LoopbackModem>(0);
    LoopbackModem::share({ma.get(), mb.get(), mc.get()});
    auto cfg = [&](const std::string& call, const std::string& db) {
        CoreConfig c{call, db, 3, 1, true};
        // The disk is not under test. With a slow sync, the three cores' one
        // second resends and the ACKs A refuses keep a new message queued past
        // any wait here.
        c.durable_commits = false;
        c.rx_service = "amateur";
        c.ack_timeout_s = 1;  // no ACK comes in amateur: the timer would send it again
        c.ack_retries = 50;
        c.loose_quiet_s = 1;
        // Its amateur address, from its own identity file: the call itself.
        const fs::path own = dir / (call + "-own.txt");
        std::ofstream(own) << call << "\n";
        c.own_address_files["amateur"] = own.string();
        return c;
    };
    const CoreConfig ca = cfg("TEST-RXA", adb);
    auto a = std::make_unique<Core>(ca, std::move(ma));
    a->set_services(test_services_with_amateur_key_policy());
    Core b(cfg("TEST-RXB", (dir / "b.db").string()), std::move(mb));
    b.set_services(test_services_with_amateur_key_policy());
    Core c(cfg("TEST-RXC", (dir / "c.db").string()), std::move(mc));
    c.set_services(test_services_with_amateur_key_policy());
    auto book = std::make_shared<Ops>(a->station(), adb);
    BookEntry peer;
    peer.name = peer.call = b.station();
    peer.world = ca.rx_service;
    peer.ale = b.station().substr(1).erase(3, 1);
    CHECK(book->book_put(peer, &e));
    BookEntry other;
    other.name = other.call = c.station();
    other.world = ca.rx_service;
    other.ale = c.station().substr(1).erase(3, 1);
    CHECK(book->book_put(other, &e));
    a->set_ops(book);
    start_released(*a);
    start_released(b);
    start_released(c);

    // B's operator presses K on a message from A, once it is in.
    auto k_at_b = [&](const std::string& id) {
        CHECK(wait_for([&] { auto m = b.get(id); return m && m->state == "received"; }));
        JsonValue q = call(b, {{"cmd", "qsl"}, {"id", id}, {"send", "Y"}});
        CHECK(flag(q, "sent") && !str(q, "out_id").empty());
        if (!flag(q, "sent")) std::cerr << "  qsl at B: " << str(q, "error") << str(q, "not_sent") << "\n";
        return str(q, "out_id");
    };
    // A's message, receipted by B: fields, the receipt's row, the log, no more sends.
    auto receipted_by_b = [&](const std::string& id) {
        const bool got = wait_for([&] { return flag(msg(*a, id), "receipted"); });
        CHECK(got);
        if (!got) {
            // Say why: A's log and B's, for the message and every receipt line.
            for (Core* x : {a.get(), &b})
                for (auto& ev : x->events(0, 100000))
                    if (ev.msg_id == id || has(ev.text, "receipt") || has(ev.text, "QSL"))
                        std::cerr << "  " << (x == &b ? "B" : "A") << " " << ev.msg_id << ": " << ev.text << "\n";
            for (auto& m : b.list(500))
                if (m.id.rfind("PLAIN-", 0) == 0) {
                    std::string body = m.body;
                    for (auto& ch : body)
                        if (ch == '\r' || ch == '\n') ch = '|';
                    std::cerr << "  B row " << m.id << " " << m.state << ": " << body << "\n";
                }
            for (auto& m : a->list(500))
                if (m.id.rfind("CHAT-", 0) == 0) std::cerr << "  A row " << m.id << " " << m.state << ": " << m.body << "\n";
            for (auto& ev : b.events(0, 100000))
                if (ev.msg_id.rfind("PLAIN-", 0) == 0) std::cerr << "  B " << ev.msg_id << ": " << ev.text << "\n";
        }
        JsonValue m = msg(*a, id);
        const JsonValue* r = m.get("receipt");
        CHECK(r && str(*r, "by") == "TEST-RXB" && r->get("at") && r->get("at")->n > 0);
        const std::string rid = r ? str(*r, "receipt_id") : "";
        CHECK(!rid.empty() && str(msg(*a, rid), "receipt_for") == id && str(msg(*a, rid), "direction") == "in");
        CHECK(str(m, "state") != "acked");  // acked stays the frame ACK, which amateur never sends
        CHECK(logged(*a, id, "receipted by TEST-RXB at ") && logged(*a, id, ": resends stopped"));
        return rid;
    };
    auto sends_of = [&](const std::string& id) { auto m = a->get(id); return m ? m->sends : -1; };
    auto resends_stopped = [&](const std::string& id) {
        // Give any send already on its way time to finish, then watch the timer.
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        const int n = sends_of(id);
        std::this_thread::sleep_for(std::chrono::milliseconds(3500));
        CHECK(sends_of(id) == n);
        auto m = a->get(id);
        CHECK(m && m->state == "sent");
    };

    // ---- framed (PNA1): A's message, B's K, the receipt back in a frame ----
    const std::string f1 = a->submit("TEST-RXB", 'R', acp127_fixture("TEST-RXB", "TEST-RXA", "0011", "FRAMED FOR A RECEIPT"), &e,
                                     SendOpts::in("amateur"));
    CHECK(!f1.empty());
    if (f1.empty()) std::cerr << "  submit: " << e << "\n";
    CHECK(!flag(msg(*a, f1), "receipted") && msg(*a, f1).get("receipt") &&
          msg(*a, f1).get("receipt")->type == JsonValue::Type::Null);
    // The ack timer sends it again while no receipt has come.
    CHECK(wait_for([&] { return sends_of(f1) >= 2; }));
    k_at_b(f1);
    const std::string rf1 = receipted_by_b(f1);
    resends_stopped(f1);
    // B's receipt is unacked too, so B sends it again: heard twice, one match.
    CHECK(wait_for([&] { return logged(*a, rf1, "heard again"); }));
    {
        int matches = 0;
        for (auto& ev : a->events(0, 100000)) matches += ev.msg_id == f1 && has(ev.text, "receipted by ");
        CHECK(matches == 1);
    }
    // Queue view carries the same fields.
    a->emcon_on();
    const std::string waiting = a->submit("TEST-RXB", 'R', "WAITS IN THE QUEUE", &e, SendOpts::in("amateur"));
    {
        const std::string q = ApiServer::handle(*a, "{\"cmd\":\"queue\"}");
        CHECK(has(q, waiting) && has(q, "\"receipted\":false") && has(q, "\"receipt\":null"));
    }
    CHECK(a->cancel(waiting, &e));
    release_emcon(*a);

    // Heard: an unacked message is not sent again once receipted.
    sql(adb, "UPDATE messages SET state = 'unacked', next_try_at = 0 WHERE id = '" + f1 + "'");
    const std::string ping = b.submit("TEST-RXA", 'R', "JUST A LINE", &e, SendOpts::in("amateur"));
    CHECK(wait_for([&] { auto m = a->get(ping); return m && m->state == "received"; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(a->get(f1) && a->get(f1)->state == "unacked");
    // Status: unacked stays the link count; the receipt is counted apart.
    {
        JsonValue st = call(*a, {{"cmd", "status"}});
        auto n = [&](const char* k) { const JsonValue* x = st.get(k); return x ? static_cast<int>(x->n) : -1; };
        CHECK(n("unacked") == 1 && n("receipted") == 1 && n("unacked_not_receipted") == 0);
    }
    // requeue (R) is refused, and nothing changes.
    {
        const int before = sends_of(f1);
        JsonValue rq = call(*a, {{"cmd", "requeue"}, {"id", f1}});
        CHECK(!flag(rq, "ok") && str(rq, "error").rfind("receipted by TEST-RXB at ", 0) == 0 &&
              has(str(rq, "error"), ": next hop receipted"));
        CHECK(a->get(f1) && a->get(f1)->state == "unacked" && sends_of(f1) == before);
    }
    sql(adb, "UPDATE messages SET state = 'sent' WHERE id = '" + f1 + "'");

    // ---- a second, different receipt from B for it: logged, nothing changes ----
    const std::string again = b.submit("TEST-RXA", 'R', receipt_line("TEST-RXA", "TEST-RXB", "TEST-RXA", "0011", "TEST-RXB"),
                                       &e, SendOpts::in("amateur", "", "ACP201_CHAT"));
    CHECK(!again.empty());
    CHECK(wait_for([&] { return logged(*a, again, "a second receipt for " + f1); }));
    CHECK(receipt_id_of(msg(*a, f1)) == rf1 && str(msg(*a, again), "receipt_for").empty());

    // ---- a third station's receipt is not taken, whatever it names ----
    const std::string f3 = a->submit("TEST-RXB", 'R', acp127_fixture("TEST-RXB", "TEST-RXA", "0013", "NOT FOR C TO RECEIPT"), &e,
                                     SendOpts::in("amateur"));
    CHECK(wait_for([&] { auto m = b.get(f3); return m && m->state == "received"; }));
    for (const char* by : {"TEST-RXC", "TEST-RXB"}) {
        const std::string forged = c.submit("TEST-RXA", 'R', receipt_line("TEST-RXA", "TEST-RXC", "TEST-RXA", "0013", by),
                                            &e, SendOpts::in("amateur", "", "ACP201_CHAT"));
        CHECK(!forged.empty());
        CHECK(wait_for([&] { return logged(*a, forged, "a receipt for no message of ours"); }));
    }
    CHECK(!flag(msg(*a, f3), "receipted"));

    // ---- a serial A never sent: no match ----
    const std::string unknown = b.submit("TEST-RXA", 'R', receipt_line("TEST-RXA", "TEST-RXB", "TEST-RXA", "9999", "TEST-RXB"),
                                         &e, SendOpts::in("amateur", "", "ACP201_CHAT"));
    CHECK(wait_for([&] { return logged(*a, unknown, "a receipt for no message of ours"); }));
    // The miss names the condition each message of ours failed.
    CHECK(logged(*a, unknown, f1 + ": serial 0011, not 9999"));
    CHECK(!flag(msg(*a, f3), "receipted") && str(msg(*a, unknown), "receipt_for").empty());
    // The station book works without a live link. Check both ends of the
    // receipt association and retain the address that actually sent it.
    for (const std::string serial : {"0016", "0017"}) {
        const auto& local = a->station();
        const auto id = a->submit(peer.call, 'R', acp127_fixture(peer.call, local, serial, "BOOK ADDRESS"), &e,
                                  SendOpts::in(peer.world));
        CHECK(!id.empty());
        CHECK(wait_for([&] { auto m = b.get(id); return m && m->state == "received"; }));
        auto send_receipt = [&](Core& station, const std::string& from, const std::string& by) {
            return station.submit(local, 'R', receipt_line(local, from, local, serial, by), &e,
                                  SendOpts::in(peer.world, "", "ACP201_CHAT"));
        };
        const auto wrong = send_receipt(c, other.ale, peer.call);
        CHECK(!wrong.empty() && wait_for([&] { return logged(*a, wrong, "a receipt for no message of ours"); }));
        CHECK(!flag(msg(*a, id), "receipted"));
        const auto& sender = serial == "0016" ? peer.call : peer.ale;
        const auto rid = send_receipt(b, sender, sender);
        CHECK(!rid.empty() && wait_for([&] { return receipt_id_of(msg(*a, id)) == rid; }));
        const auto out = msg(*a, id);
        CHECK(out.get("receipt") && str(*out.get("receipt"), "by") == sender);
        CHECK(str(msg(*a, rid), "receipt_for") == id);
    }

    // ---- plain: the message and its receipt as bare text ----
    CHECK(a->set_link_format("TEST-RXB", "plain", &e) && b.set_link_format("TEST-RXA", "plain", &e));
    // Two plain lines back to back are two messages: each burst ends its line,
    // so A's cutter doesn't run them into one (they once came as one CHAT row,
    // and the second receipt in it was never read).
    {
        b.emcon_on();
        const std::string l1 = "TEST-RXA-CM DE TEST-RXB-CM // BACK TO BACK ONE // 1200Z K";
        const std::string l2 = "TEST-RXA-CM DE TEST-RXB-CM // BACK TO BACK TWO // 1200Z K";
        CHECK(!b.submit("TEST-RXA", 'R', l1, &e, SendOpts::in("amateur", "", "ACP201_CHAT")).empty());
        CHECK(!b.submit("TEST-RXA", 'R', l2, &e, SendOpts::in("amateur", "", "ACP201_CHAT")).empty());
        release_emcon(b);
        auto rows = [&](const std::string& t) {
            int n = 0, both = 0;
            for (auto& m : a->list(1000))
                if (m.direction == "in" && has(m.body, t)) {
                    ++n;
                    both += has(m.body, "ONE") && has(m.body, "TWO");
                }
            return both ? -1 : n;
        };
        CHECK(wait_for([&] { return rows("BACK TO BACK ONE") >= 1 && rows("BACK TO BACK TWO") >= 1; }, 4000));
        CHECK(rows("BACK TO BACK ONE") >= 1 && rows("BACK TO BACK TWO") >= 1);  // never one row holding both
    }
    const std::string p1 = a->submit("TEST-RXB", 'R', acp127_fixture("TEST-RXB", "TEST-RXA", "0012", "PLAIN FOR A RECEIPT"), &e,
                                     SendOpts::in("amateur"));
    CHECK(!p1.empty());
    std::string p1_at_b;
    CHECK(wait_for([&] {
        for (auto& m : b.list(500))
            if (m.direction == "in" && m.id.rfind("PLAIN-", 0) == 0 && has(m.body, "PLAIN FOR A RECEIPT")) p1_at_b = m.id;
        return !p1_at_b.empty();
    }));
    k_at_b(p1_at_b);
    const std::string rp1 = receipted_by_b(p1);
    CHECK(rp1.rfind("CHAT-", 0) == 0);
    // The in-box rows carry it too: A's out row and the receipt's own row.
    {
        JsonValue out = call(*a, {{"cmd", "list"}, {"dir", "out"}, {"limit", "200"}});
        bool seen = false;
        if (const JsonValue* arr = out.get("messages"))
            for (auto& r : arr->arr)
                if (str(r, "id") == p1) seen = flag(r, "receipted") && r.get("receipt") &&
                                               str(*r.get("receipt"), "receipt_id") == rp1;
        CHECK(seen);
        JsonValue g = call(*a, {{"cmd", "get"}, {"id", rp1}});
        const JsonValue* in = g.get("inbox");
        CHECK(in && in->is_array() && !in->arr.empty() && str(in->arr[0], "receipt_for") == p1);
    }
    CHECK(a->set_link_format("TEST-RXB", "pna1", &e) && b.set_link_format("TEST-RXA", "pna1", &e));

    // ---- from B, but naming another receiving station, or another time filed: no match.
    for (auto& line : {receipt_line("TEST-RXA", "TEST-RXB", "TEST-RXA", "0013", "TEST-RXZ"),
                       receipt_line("TEST-RXA", "TEST-RXB", "TEST-RXA", "0013", "TEST-RXB", "3331201")}) {
        const std::string r = b.submit("TEST-RXA", 'R', line, &e, SendOpts::in("amateur", "", "ACP201_CHAT"));
        CHECK(!r.empty());
        CHECK(wait_for([&] { return logged(*a, r, "a receipt for no message of ours"); }));
        CHECK(logged(*a, r, "the receipt's receiving stations don't name TEST-RXB") ||
              logged(*a, r, f3 + ": time filed 3331200, not 3331201"));
    }
    CHECK(!flag(msg(*a, f3), "receipted"));

    // ---- a resend the ack timer queued when the receipt comes: back to sent ----
    const std::string f4 = a->submit("TEST-RXB", 'R', acp127_fixture("TEST-RXB", "TEST-RXA", "0014", "RESEND WAITING"), &e,
                                     SendOpts::in("amateur"));
    CHECK(wait_for([&] { auto m = b.get(f4); return m && m->state == "received"; }));
    CHECK(wait_for([&] { auto m = a->get(f4); return m && m->state == "sent" && m->sends >= 1; }));
    a->emcon_on();  // A holds its queue; it still hears
    sql(adb, "UPDATE messages SET state = 'queued', next_try_at = 0 WHERE id = '" + f4 + "'");
    const int f4_sends = sends_of(f4);
    k_at_b(f4);
    CHECK(wait_for([&] { return flag(msg(*a, f4), "receipted"); }));
    CHECK(a->get(f4) && a->get(f4)->state == "sent");
    CHECK(logged(*a, f4, "the resend the ack timer queued is dropped"));
    release_emcon(*a);
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    CHECK(sends_of(f4) == f4_sends && a->get(f4)->state == "sent");


    // ---- a restart: the match is read from the store ----
    // B and C stop first: their modems hold A's old one as a peer.
    b.stop();
    c.stop();
    a->stop();
    a.reset();
    a = std::make_unique<Core>(ca, std::make_unique<LoopbackModem>(0));  // on no channel: nothing goes out
    a->set_services(test_services_with_amateur_key_policy());
    start_released(*a);
    CHECK(flag(msg(*a, f1), "receipted") && receipt_id_of(msg(*a, f1)) == rf1);
    CHECK(flag(msg(*a, p1), "receipted") && str(msg(*a, rf1), "receipt_for") == f1);
    CHECK(!flag(msg(*a, f3), "receipted"));
    // An unacked message with no receipt is the operator's count.
    sql(adb, "UPDATE messages SET state = 'unacked', next_try_at = 0 WHERE id = '" + f3 + "'");
    {
        JsonValue st = call(*a, {{"cmd", "status"}});
        auto n = [&](const char* k) { const JsonValue* x = st.get(k); return x ? static_cast<int>(x->n) : -1; };
        CHECK(n("unacked") == 1 && n("unacked_not_receipted") == 1 && n("receipted") >= 3);
    }
    // Its ack timer due again: passed by, since it is receipted; the other one goes again.
    sql(adb, "UPDATE messages SET state = 'sent', next_try_at = 1 WHERE id IN ('" + f1 + "', '" + f3 + "')");
    CHECK(wait_for([&] { auto m = a->get(f3); return m && m->state != "sent"; }));
    CHECK(a->get(f1) && a->get(f1)->state == "sent");

    a->stop();
    repeated_copies(dir / "amateur", "amateur");
    repeated_copies(dir / "mars", "mars");
    service_mismatch(dir / "mismatch");
    short_call_receipt(dir / "short");
    for (const bool instant : {false, true})
        for (const bool receipt_first : {false, true})
            early_ack(dir / ("early-" + std::to_string(instant) + std::to_string(receipt_first)), instant,
                      receipt_first);
    fs::remove_all(dir);
    return check::report("test_receipt_back");
}
