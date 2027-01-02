// What the MSC Communications Processor (src/cp) does with traffic, and our
// core now does too: a message with no ack goes again, then waits as
// unacked and goes again when its station is heard; EMCON; hold, release,
// cancel and requeue; a quiet gap before keying up; garbled and overheard
// copies kept; bare text from a CP station cut into messages; CP's chat
// form answered "ack|ID". Calls are made up; nothing here is CP's cipher,
// which stays an opaque step outside the core.
#include "../src/acp201.h"
#include "../src/api_server.h"
#include "../src/core.h"
#include "../src/frame.h"
#include "../src/json.h"
#include "../src/ops.h"
#include "check.h"
#include "services_fixture.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <unistd.h>

using namespace pna;
namespace fs = std::filesystem;

// A modem the test drives: it keeps what was sent, and the test says when a
// send is done and what came in.
class ScriptModem : public ModemDriver {
public:
    void start(Callbacks cb) override { cb_ = std::move(cb); }
    void stop() override {}
    bool ready() const override { return true; }
    bool busy() const override {
        std::lock_guard<std::mutex> g(mu_);
        return on_air_;
    }
    bool send(const std::string& bytes) override {
        std::lock_guard<std::mutex> g(mu_);
        if (on_air_) return false;
        on_air_ = true;
        sent_.push_back(bytes);
        return true;
    }
    std::string describe() const override { return "script"; }

    void finish(bool ok = true) {
        {
            std::lock_guard<std::mutex> g(mu_);
            if (!on_air_) return;
            on_air_ = false;
        }
        cb_.on_tx_done(ok, ok ? "" : "test failure");
    }
    void rx(const std::string& b) { cb_.on_rx(b); }
    // A whole burst, as a modem or a capture's listing gives it: the decode, then its bytes.
    void decode(const ModemDecode& d) {
        if (cb_.on_decode) cb_.on_decode(d);
        cb_.on_rx(d.bytes);
    }
    size_t count() const {
        std::lock_guard<std::mutex> g(mu_);
        return sent_.size();
    }
    std::string last() const {
        std::lock_guard<std::mutex> g(mu_);
        return sent_.empty() ? "" : sent_.back();
    }
    bool on_air() const { return busy(); }

private:
    Callbacks cb_;
    mutable std::mutex mu_;
    bool on_air_ = false;
    std::vector<std::string> sent_;
};

static bool wait_for(const std::function<bool()>& cond, int ms = 5000) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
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
static JsonValue api(Core& c, const std::string& line) {
    JsonValue v;
    parse_json(ApiServer::handle(c, line), v);
    return v;
}
static std::string str(const JsonValue& v, const char* k) {
    const JsonValue* x = v.get(k);
    return x && x->type == JsonValue::Type::String ? x->s : "";
}
static bool ok(const JsonValue& v) {
    const JsonValue* o = v.get("ok");
    return o && o->type == JsonValue::Type::Bool && o->b;
}
static Frame msg_frame(const std::string& id, const std::string& src, const std::string& dst, const std::string& body) {
    Frame f;
    f.id = id;
    f.src = src;
    f.dst = dst;
    f.prec = 'R';
    f.body = body;
    return f;
}
static Frame ack_frame(const std::string& id, const std::string& src, const std::string& dst) {
    Frame f = msg_frame(id, src, dst, "");
    f.type = FrameType::Ack;
    return f;
}
// Finds the message in `in` from src, newest first.
static std::optional<Message> inbound(Core& c, const std::string& state) {
    for (auto& m : c.list(100))
        if (m.direction == "in" && m.state == state) return m;
    return std::nullopt;
}

static void chat_forms() {
    acp201::Chat c;
    c.to = "STA-B";
    c.from = "NCS-A";
    c.text = "NET OPENS AT 0200Z";
    c.hour = 1;
    c.minute = 55;
    c.day = 24;
    c.cp_id = acp201::cp_chat_id("NCS-A", 1795489200123LL);
    CHECK(c.cp_id.size() == 5 + 11 && c.cp_id.compare(0, 5, "NCS-A") == 0 && c.cp_id.substr(c.cp_id.size() - 3) == "123");
    std::string err, line = acp201::build(c, &err);
    CHECK(line.compare(0, 5 + c.cp_id.size() + 1, "chat|" + c.cp_id + "|") == 0);
    CHECK(line.find(" // \r\n\r\nNET OPENS AT 0200Z\r\n\r\n // K 24-0155Z") != std::string::npos);
    acp201::Chat back;
    CHECK(acp201::parse(line, back, &err) && back.cp_id == c.cp_id && back.text == c.text && back.to == "STA-B" &&
          back.from == "NCS-A" && back.day == 24 && back.hour == 1 && back.minute == 55 && !back.over);
    CHECK(acp201::looks_like_chat(line));
    // Instructions and AR.
    c.instructions = "QSL WHEN READY";
    c.over = true;
    line = acp201::build(c, &err);
    CHECK(line.find(" // QSL WHEN READY AR 24-0155Z") != std::string::npos);
    CHECK(acp201::parse(line, back, &err) && back.over && back.instructions == "QSL WHEN READY");
    // The older MARS line still reads.
    CHECK(acp201::parse("STA-B DE NCS-A // QRU U,A // 2001Z K", back, &err) && back.cp_id.empty() &&
          back.kind == acp201::Kind::QruUA && back.day == -1);
    // A bad ending is refused.
    CHECK(!acp201::parse("chat|NCS-A24015500123|STA-B DE NCS-A // HI // K 24-015Z", back, &err));
    // Answers.
    acp201::CpReply r;
    CHECK(acp201::parse_cp_reply("ack|NCS-A24015500123", r) && r.kind == acp201::CpReply::Kind::Ack &&
          r.id == "NCS-A24015500123" && r.from.empty());
    CHECK(acp201::parse_cp_reply("ack|NCS-A24015500123|STA-C\r\n", r) && r.from == "STA-C");
    CHECK(acp201::parse_cp_reply("nack|X1", r) && r.kind == acp201::CpReply::Kind::Nack);
    CHECK(acp201::parse_cp_reply("canx|X1", r) && r.kind == acp201::CpReply::Kind::Canx);
    CHECK(!acp201::parse_cp_reply("nack|X1|STA-C", r) && !acp201::parse_cp_reply("ack|", r) &&
          !acp201::parse_cp_reply("ackX1", r) && !acp201::parse_cp_reply("ok|X1", r));
    CHECK(acp201::build_cp_reply({acp201::CpReply::Kind::Nack, "X1", ""}) == "nack|X1");
}

static void parser_keeps_more() {
    FrameParser p;
    Frame good = msg_frame("STA-B-1", "STA-B", "NCS-A", "HELLO");
    std::string bad = encode(msg_frame("STA-B-2", "STA-B", "NCS-A", "WORLD"));
    bad[bad.find("WORLD") + 1] = '\x7f';  // the body no longer checks; the header does
    auto frames = p.feed("ZCZC SOME BARE TEXT\r\n" + encode(good) + bad + "NNNN\r\n");
    CHECK(frames.size() == 1 && frames[0].body == "HELLO");
    auto g = p.take_garbled();
    CHECK(g.size() == 1 && g[0].id == "STA-B-2" && g[0].body == "W.RLD");
    CHECK(p.take_loose() == "ZCZC SOME BARE TEXT\r\nNNNN\r\n" && p.take_loose().empty());
    CHECK(p.dropped() == 1);
    CHECK(printable(std::string("A\x01" "B\r\n", 5)) == "A.B\r\n");
}

static std::unique_ptr<Core> make_core(const fs::path& dir, const std::string& call, ScriptModem*& modem,
                                       std::function<void(CoreConfig&)> tune = nullptr, bool released = true) {
    fs::create_directories(dir);
    auto m = std::make_unique<ScriptModem>();
    modem = m.get();
    CoreConfig cfg{call, (dir / (call + ".db")).string(), 3, 1, true};
    cfg.rx_service = "mars";  // a channel-less test link: MARS traffic
    cfg.ack_timeout_s = 1;
    cfg.ack_retries = 1;
    cfg.loose_quiet_s = 1;
    if (tune) tune(cfg);
    auto c = std::make_unique<Core>(cfg, std::move(m));
    c->set_services(test_services());
    c->start();
    if (released) release_emcon(*c);
    return c;
}

// No ack: again, then unacked, then again when the station is heard.
// ack_timeout_s is also the age limit of our own ACK. With 1 s a slow disk
// makes our ACK for STA-B-7 too old, so this case uses 10 s.
static void no_ack(const fs::path& dir) {
    ScriptModem* m = nullptr;
    auto c = make_core(dir, "NCS-A", m, [](CoreConfig& cfg) { cfg.ack_timeout_s = 10; });
    std::string err, id = c->submit("STA-B", 'P', "TEST ONE", &err, SendOpts::in("mars"));
    CHECK(wait_for([&] { return m->count() == 1; }));
    m->finish();
    CHECK(state_of(*c, id) == "sent" && c->get(id)->sends == 1);
    // No ack in 10 s: it goes again.
    CHECK(wait_for([&] { return m->count() == 2; }, 15000));
    m->finish();
    // Still none: it waits as unacked.
    CHECK(wait_for([&] { return state_of(*c, id) == "unacked"; }, 15000));
    CHECK(c->get(id)->sends == 2 && m->count() == 2);
    CHECK(c->status().counts.unacked == 1);
    // STA-B comes up with traffic of its own: we ack it, and ours goes again.
    m->rx(encode(msg_frame("STA-B-7", "STA-B", "NCS-A", "ARE YOU THERE")));
    CHECK(wait_for([&] { return m->count() == 3; }, 15000));
    CHECK(m->last().find("PNA1 ACK STA-B-7") != std::string::npos);
    m->finish();
    CHECK(wait_for([&] { return m->count() == 4; }, 15000));
    CHECK(m->last().find("PNA1 MSG " + id) != std::string::npos);
    m->finish();
    // Its ack arrives late: acked, and nothing more goes.
    m->rx(encode(ack_frame(id, "STA-B", "NCS-A")));
    CHECK(wait_for([&] { return state_of(*c, id) == "acked"; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(11500));  // past ack_timeout_s
    CHECK(m->count() == 4);
    // An ack while it is queued for another try stops the try.
    std::string id2 = c->submit("STA-B", 'R', "TEST TWO", &err, SendOpts::in("mars"));
    CHECK(wait_for([&] { return m->count() == 5; }));
    m->finish();
    CHECK(wait_for([&] { return m->count() == 6; }, 15000));
    m->rx(encode(ack_frame(id2, "STA-B", "NCS-A")));
    m->finish();
    CHECK(wait_for([&] { return state_of(*c, id2) == "acked"; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(11500));  // past ack_timeout_s
    CHECK(state_of(*c, id2) == "acked" && m->count() == 6);
    c->stop();
}

// EMCON, and the operator's hand on the queue.
static void operator_hand(const fs::path& dir) {
    ScriptModem* m = nullptr;
    auto c = make_core(dir, "NCS-A", m, [](CoreConfig& cfg) { cfg.ack_timeout_s = 0; });
    std::string err;
    CHECK(ok(api(*c, R"({"cmd":"emcon","on":"Y"})")));
    CHECK(c->emcon() && c->status().emcon);
    std::string id = c->submit("STA-B", 'Z', "FLASH TEST", &err, SendOpts::in("mars"));
    // A station heard while in EMCON is not acked on the air either.
    m->rx(encode(msg_frame("STA-B-9", "STA-B", "NCS-A", "CHECK")));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(m->count() == 0 && state_of(*c, id) == "queued");
    // A restart is in EMCON, and what waited still waits.
    c->stop();
    c.reset();
    c = make_core(dir, "NCS-A", m, [](CoreConfig& cfg) { cfg.ack_timeout_s = 0; }, false);
    CHECK(c->emcon());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(m->count() == 0);
    // Hold it, lift EMCON: it stays.
    JsonValue r = api(*c, "{\"cmd\":\"hold\",\"id\":\"" + id + "\"}");
    CHECK(ok(r) && str(r, "state") == "held");
    CHECK(!ok(api(*c, "{\"cmd\":\"hold\",\"id\":\"" + id + "\"}")));
    release_emcon(*c);
    CHECK(!c->emcon());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(m->count() == 0 && state_of(*c, id) == "held");
    // Release: it goes.
    CHECK(ok(api(*c, "{\"cmd\":\"release\",\"id\":\"" + id + "\"}")));
    CHECK(wait_for([&] { return m->count() == 1; }));
    // Not cancelled while on the air.
    r = api(*c, "{\"cmd\":\"cancel\",\"id\":\"" + id + "\"}");
    CHECK(!ok(r) && str(r, "error").find("on the air") != std::string::npos);
    // The failed send is due again in 1 s of whole-second time, which can be
    // milliseconds away: EMCON keeps it queued while it is cancelled.
    CHECK(ok(api(*c, R"({"cmd":"emcon","on":"Y"})")) && c->emcon());
    m->finish(false);
    CHECK(wait_for([&] { return state_of(*c, id) == "queued"; }));
    CHECK(ok(api(*c, "{\"cmd\":\"cancel\",\"id\":\"" + id + "\"}")) && state_of(*c, id) == "cancelled");
    release_emcon(*c);
    CHECK(!c->emcon());
    // Past the retry time: a cancelled message does not go.
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    CHECK(m->count() == 1);
    CHECK(!ok(api(*c, "{\"cmd\":\"release\",\"id\":\"" + id + "\"}")));
    // Stop dispatch while inspecting the reset. Otherwise the sender can
    // increment attempts between requeue, the API state read and get().
    CHECK(ok(api(*c, R"({"cmd":"emcon","on":"Y"})")) && c->emcon());
    r = api(*c, "{\"cmd\":\"requeue\",\"id\":\"" + id + "\"}");
    CHECK(ok(r) && str(r, "state") == "queued" && c->get(id)->attempts == 0);
    CHECK(m->count() == 1);
    release_emcon(*c);
    CHECK(!c->emcon());
    CHECK(wait_for([&] { return m->count() == 2; }));
    m->finish();
    CHECK(!ok(api(*c, R"({"cmd":"cancel","id":"NOPE-1"})")) && !ok(api(*c, R"({"cmd":"requeue"})")));
    c->stop();
}

// The quiet gap before keying up.
static void tx_gap(const fs::path& dir) {
    ScriptModem* m = nullptr;
    auto c = make_core(dir, "NCS-A", m, [](CoreConfig& cfg) {
        cfg.tx_gap_s = 2;
        cfg.ack_timeout_s = 0;
    });
    std::string err;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    c->submit("STA-B", 'R', "ONE", &err, SendOpts::in("mars"));
    CHECK(wait_for([&] { return m->count() == 1; }));
    m->finish();
    auto done = std::chrono::steady_clock::now();
    c->submit("STA-B", 'R', "TWO", &err, SendOpts::in("mars"));
    CHECK(wait_for([&] { return m->count() == 2; }, 5000));
    CHECK(std::chrono::steady_clock::now() - done >= std::chrono::milliseconds(1900));
    m->finish();
    // A byte heard restarts the gap.
    m->rx("noise");
    auto heard = std::chrono::steady_clock::now();
    c->submit("STA-B", 'R', "THREE", &err, SendOpts::in("mars"));
    CHECK(wait_for([&] { return m->count() == 3; }, 5000));
    CHECK(std::chrono::steady_clock::now() - heard >= std::chrono::milliseconds(1900));
    m->finish();
    // While the gap holds a queued write, the row says so (held_for_gap_s); it goes once the gap ends.
    m->rx("noise");
    c->submit("STA-B", 'R', "FOUR", &err, SendOpts::in("mars"));
    auto q = api(*c, "{\"cmd\":\"queue\",\"limit\":10}");
    const JsonValue* rows = q.get("messages");
    CHECK(rows && rows->is_array() && !rows->arr.empty());
    const JsonValue* gl = rows && rows->is_array() && !rows->arr.empty() ? rows->arr[0].get("held_for_gap_s") : nullptr;
    CHECK(gl && gl->n >= 1 && gl->n <= 2);
    CHECK(wait_for([&] { return m->count() == 4; }, 5000));
    m->finish();
    c->stop();
}

// A decode heard late (a capture's listing, its burst long off the air) is
// received but is not the air heard now: it never holds a queued send. A
// decode stamped now still restarts the gap (kLateDecodeS).
static void late_decode(const fs::path& dir) {
    ScriptModem* m = nullptr;
    auto c = make_core(dir, "NCS-A", m, [](CoreConfig& cfg) {
        cfg.tx_gap_s = 3;
        cfg.ack_timeout_s = 0;
        cfg.send_acks = false;
    });
    std::string err;
    c->submit("STA-B", 'R', "ONE", &err, SendOpts::in("mars"));
    CHECK(wait_for([&] { return m->count() == 1; }));
    m->finish();
    // Past the gap from that send: the air is quiet.
    std::this_thread::sleep_for(std::chrono::milliseconds(3200));
    auto burst = [](double ago, const std::string& tag) {
        const double now_s = std::chrono::duration<double>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        ModemDecode d;
        d.bytes = std::string("\x90\xeb") + tag;  // not a PNA1 frame: received, nothing to answer
        d.source = "a capture";
        d.waveform = "110A";
        d.start_unix = now_s - ago - 2;
        d.end_unix = now_s - ago;
        return d;
    };
    // Its burst left the air 60 s ago: the send goes at once.
    m->decode(burst(60, "late"));
    auto t0 = std::chrono::steady_clock::now();
    c->submit("STA-B", 'R', "TWO", &err, SendOpts::in("mars"));
    CHECK(wait_for([&] { return m->count() == 2; }, 5000));
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1500));
    m->finish();
    // Let the previous capture timestamp age past the late-decode threshold.
    // The next decode still represents audio that just ended.
    std::this_thread::sleep_for(std::chrono::duration<double>(kLateDecodeS));
    // Its burst ended a moment ago: the gap starts over from it, as for any byte heard.
    m->decode(burst(0.5, "live"));
    auto heard = std::chrono::steady_clock::now();
    c->submit("STA-B", 'R', "THREE", &err, SendOpts::in("mars"));
    CHECK(wait_for([&] { return m->count() == 3; }, 6000));
    CHECK(std::chrono::steady_clock::now() - heard >= std::chrono::milliseconds(2900));
    m->finish();
    c->stop();
}

// An ACK older than ack_timeout_s is not sent: here a capture says that its
// message left the air long before the core read it. The CP chat answer too.
static void late_ack(const fs::path& dir) {
    ScriptModem* m = nullptr;
    auto c = make_core(dir, "NCS-A", m, [](CoreConfig& cfg) { cfg.ack_timeout_s = 120; });
    auto burst = [](double ago, const std::string& bytes) {
        const double now_s = std::chrono::duration<double>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        ModemDecode d;
        d.bytes = bytes;
        d.source = "a capture";
        d.waveform = "110A";
        d.start_unix = now_s - ago - 2;
        d.end_unix = now_s - ago;
        return d;
    };
    const auto late_lines = [&](const std::string& id) {
        int n = 0;
        for (auto& e : c->events(0, 1000))
            if (e.msg_id == id &&
                e.text.find("the ACK waited longer than 120 s (ack-timeout): not sent") != std::string::npos)
                ++n;
        return n;
    };
    m->decode(burst(1000, encode(msg_frame("STA-B-1", "STA-B", "NCS-A", "AN OLD ONE"))));
    CHECK(wait_for([&] { return late_lines("STA-B-1") == 1; }));
    m->decode(burst(1000, "chat|STA-C24020200555|NCS-A DE STA-C // \r\n\r\nHOW COPY\r\n\r\n // K 24-0202Z\r\n"));
    CHECK(wait_for([&] { return late_lines("CHAT-STA-C24020200555") == 1; }));
    CHECK(m->count() == 0);
    CHECK(state_of(*c, "STA-B-1") == "received");
    // A fresh one is answered.
    m->decode(burst(0.5, encode(msg_frame("STA-B-2", "STA-B", "NCS-A", "A NEW ONE"))));
    CHECK(wait_for([&] { return m->count() == 1; }));
    m->finish();
    c->stop();
}

// A new decoded burst must start clean even after incremental input.
static void decoded_burst_after_fragment(const fs::path& dir) {
    ScriptModem* m = nullptr;
    auto c = make_core(dir, "NCS-A", m, [](CoreConfig& cfg) { cfg.send_acks = false; });
    ModemDecode burst;
    burst.bytes = encode(msg_frame("STA-B-5", "STA-B", "NCS-A", "COMPLETE COPY"));
    burst.source = "test decode";
    burst.waveform = "110A";
    m->rx(burst.bytes.substr(0, burst.bytes.find("COMPLETE COPY") + 2));
    m->decode(burst);
    const auto message = c->get("STA-B-5");
    CHECK(message && message->state == "received" && message->body == "COMPLETE COPY");
    CHECK(c->status().counts.garbled == 0);
    c->stop();
}

// Garbled and overheard copies are kept; neither is acked.
static void keeps_copies(const fs::path& dir) {
    ScriptModem* m = nullptr;
    auto c = make_core(dir, "NCS-A", m, [](CoreConfig& cfg) { cfg.ack_timeout_s = 0; });
    std::string bad = encode(msg_frame("STA-B-3", "STA-B", "NCS-A", "PLEASE REPEAT"));
    bad[bad.find("REPEAT")] = '\x02';
    m->rx(bad);
    m->rx(encode(msg_frame("STA-B-4", "STA-B", "STA-C", "FOR STATION C")));
    CHECK(wait_for([&] { return inbound(*c, "garbled").has_value() && inbound(*c, "overheard").has_value(); }));
    auto g = inbound(*c, "garbled");
    CHECK(g && g->body == "PLEASE .EPEAT" && g->src == "STA-B");
    auto o = inbound(*c, "overheard");
    CHECK(o && o->id == "STA-B-4" && o->dst == "STA-C" && o->body == "FOR STATION C");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(m->count() == 0);
    // The good copy, when it comes again, is received and acked.
    m->rx(encode(msg_frame("STA-B-3", "STA-B", "NCS-A", "PLEASE REPEAT")));
    CHECK(wait_for([&] { return state_of(*c, "STA-B-3") == "received" && m->count() == 1; }));
    m->finish();
    CHECK(c->status().counts.garbled == 1 && c->status().counts.overheard == 1);
    c->stop();
}

static void station_formats(const fs::path& dir) {
    fs::create_directories(dir);
    CoreConfig cfg{"NCS-A", (dir / "formats.db").string(), 3, 1, true};
    cfg.rx_service = "mars";
    auto modem = std::make_unique<ScriptModem>();
    auto* m = modem.get();
    Core c(cfg, std::move(modem));
    c.set_services(test_services());
    std::string err;

    // A call-keyed row predating the book must remain visible through every alias.
    CHECK(c.set_link_format("STA-C", "plain", &err));
    auto book = std::make_shared<Ops>(c.station(), cfg.db_path);
    c.set_ops(book);
    BookEntry peer;
    peer.world = cfg.rx_service;
    peer.name = "TEST PEER";
    peer.call = "STA-C";
    peer.ale = "SHORTC";
    peer.ri = "RTEST";
    CHECK(book->book_put(peer, &err));
    CHECK(c.link_format(peer.call) == "plain");
    CHECK(c.link_format(peer.ale) == "plain");
    CHECK(c.link_format(peer.name) == "plain");
    CHECK(c.link_format(peer.ri) == "plain");
    CHECK(c.set_link_format(peer.name, "pna1", &err));
    CHECK(c.link_formats().empty());
    CHECK(c.set_link_format(peer.call, "plain", &err));
    CHECK(c.link_format(peer.ale) == "plain");
    CHECK(c.set_link_format(peer.call, "pna1", &err));

    CHECK(c.set_link_format("UNKNOWN", "plain", &err));
    CHECK(c.link_format("UNKNOWN") == "plain");
    CHECK(c.link_format("unknown") == "pna1");
    BookEntry other = peer;
    other.name = other.call = "STA-B";
    other.ale = "SHORTB";
    CHECK(book->book_put(other, &err));
    CHECK(c.set_link_format(peer.ri, "plain", &err));  // shared RI
    CHECK(c.link_format(peer.ri) == "plain");
    CHECK(c.link_format(peer.call) == "pna1");
    CHECK(c.link_format(other.call) == "pna1");

    CHECK(c.set_link_format(peer.ale, "plain", &err));
    start_released(c);
    const std::string body = "PLAIN TEST";
    CHECK(!c.submit(peer.call, 'R', body, &err, SendOpts::in("mars")).empty());
    CHECK(wait_for([&] { return m->count() == 1; }));
    CHECK(m->last() == body);
    m->finish();
    c.stop();
}

// A CP station: plain text both ways, CP chat with its ack.
static void cp_station(const fs::path& dir) {
    ScriptModem* m = nullptr;
    auto c = make_core(dir, "NCS-A", m);
    JsonValue r = api(*c, R"({"cmd":"link_format","station":"STA-C","format":"plain"})");
    CHECK(ok(r) && str(r, "format") == "plain");
    CHECK(!ok(api(*c, R"({"cmd":"link_format","station":"STA-C","format":"morse"})")));
    CHECK(!ok(api(*c, R"({"cmd":"link_format","station":"ALL","format":"plain"})")));
    CHECK(c->link_format("STA-B") == "pna1");

    // Formal traffic goes as its text alone, with no ack expected.
    std::string text = "VZCZC\r\nRR STA-C DE NCS-A #0001 3280155\r\nBT\r\nUNCLAS\r\nTEST\r\nBT\r\nNNNN\r\n";
    std::string err, id = c->submit("STA-C", 'R', text, &err, SendOpts::in("mars"));
    CHECK(wait_for([&] { return m->count() == 1; }));
    CHECK(m->last() == text);
    m->finish();
    CHECK(state_of(*c, id) == "sent");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK(state_of(*c, id) == "sent" && m->count() == 1);

    // Chat goes in CP's form, and CP's ack|ID answers it.
    r = api(*c, R"({"cmd":"send_chat","service":"mars","call":"STA-C","station":"NCS-A","text":"QSL TEST","to_station":"STA-C"})");
    CHECK(ok(r) && str(r, "message").compare(0, 10, "chat|NCS-A") == 0);
    std::string chat_id = str(r, "id"), body = str(r, "message");
    std::string cp_id = body.substr(5, body.find('|', 5) - 5);
    CHECK(wait_for([&] { return m->count() == 2; }));
    CHECK(m->last() == body);
    m->finish();
    CHECK(state_of(*c, chat_id) == "sent");
    m->rx("..noise..ack|" + cp_id + "\r\n");
    CHECK(wait_for([&] { return state_of(*c, chat_id) == "acked"; }));

    // A burst from STA-C: two messages, then a CP chat to us.
    std::string in1 = "VZCZC\r\nRR NCS-A DE STA-C #0011 3280200\r\nBT\r\nUNCLAS\r\nFIRST\r\nBT\r\nNNNN\r\n";
    std::string in2 = "VZCZC\r\nRR STA-D DE STA-C #0012 3280201\r\nBT\r\nUNCLAS\r\nSECOND\r\nBT\r\nNNNN\r\n";
    std::string cp_chat = "chat|STA-C24020200555|NCS-A DE STA-C // \r\n\r\nHOW COPY\r\n\r\n // K 24-0202Z";
    m->rx("\x7f" + in1.substr(0, 20));
    m->rx(in1.substr(20) + in2 + cp_chat + "\r\n");
    CHECK(wait_for([&] { return m->count() == 3; }));
    CHECK(m->last() == "ack|STA-C24020200555\r\n");
    m->finish();
    int recv = 0, over = 0;
    bool chat_in = false;
    for (auto& x : c->list(100)) {
        if (x.direction != "in") continue;
        if (x.state == "received" && x.body.find("FIRST") != std::string::npos && x.src == "STA-C" && x.dst == "NCS-A") ++recv;
        if (x.state == "overheard" && x.body.find("SECOND") != std::string::npos) ++over;
        if (x.id == "CHAT-STA-C24020200555" && x.state == "received" && x.src == "STA-C") chat_in = true;
    }
    CHECK(recv == 1 && over == 1 && chat_in);
    // The same chat again is acked again but kept once.
    m->rx(cp_chat + "\r\n");
    CHECK(wait_for([&] { return m->count() == 4; }));
    m->finish();
    // A message cut short is kept as garbled once the channel goes quiet.
    m->rx("VZCZC\r\nRR NCS-A DE STA-C #0013 3280203\r\nBT\r\nUNCLAS\r\nTHIRD AND");
    CHECK(wait_for([&] { return inbound(*c, "garbled").has_value(); }, 4000));
    auto g = inbound(*c, "garbled");
    CHECK(g && g->body.find("THIRD AND") != std::string::npos);
    // A CP chat to us cut short gets nack|ID.
    m->rx("chat|STA-C24020400001|NCS-A DE STA-C // \r\n\r\nWHAT IS YOUR");
    CHECK(wait_for([&] { return m->count() == 5; }, 4000));
    CHECK(m->last() == "nack|STA-C24020400001\r\n");
    m->finish();
    // CP's nack for our chat sends it again.
    r = api(*c, R"({"cmd":"send_chat","service":"mars","call":"STA-C","station":"NCS-A","text":"AGAIN","to_station":"STA-C"})");
    std::string id3 = str(r, "id"), body3 = str(r, "message");
    CHECK(wait_for([&] { return m->count() == 6; }));
    m->finish();
    m->rx("nack|" + body3.substr(5, body3.find('|', 5) - 5) + "\r\n");
    CHECK(wait_for([&] { return m->count() == 7; }));
    CHECK(m->last() == body3);
    m->finish();
    // The second negative reply exhausts this test's single retry. It
    // must not count as a new hearing that resets the retry budget.
    m->rx("nack|" + body3.substr(5, body3.find('|', 5) - 5) + "\r\n");
    auto exhausted = c->get(id3);
    CHECK(exhausted && exhausted->state == "unacked" && exhausted->sends == 2);
    c->stop();
}

// Standalone links may have no --rx-service. Both ACK forms still work
// when the outgoing message has a service and the modem has none.
static void unlabelled_link(const fs::path& dir) {
    ScriptModem* m = nullptr;
    auto c = make_core(dir, "NCS-A", m, [](CoreConfig& cfg) {
        cfg.rx_service.clear();
        cfg.ack_timeout_s = 600;
    });
    std::string err;
    auto id = c->submit("STA-B", 'P', "TEST ONE", &err, SendOpts::in("mars"));
    CHECK(wait_for([&] { return m->count() == 1; }));
    m->finish();
    m->rx(encode(ack_frame(id, "STA-B", "NCS-A")));
    CHECK(state_of(*c, id) == "acked");
    CHECK(ok(api(*c, R"({"cmd":"link_format","station":"STA-C","format":"plain"})")));
    auto r = api(*c, R"({"cmd":"send_chat","service":"mars","call":"STA-C","station":"NCS-A","text":"TEST TWO","to_station":"STA-C"})");
    const auto body = str(r, "message");
    CHECK(ok(r) && body.rfind("chat|", 0) == 0);
    CHECK(wait_for([&] { return m->count() == 2; }));
    m->finish();
    m->rx("ack|" + body.substr(5, body.find('|', 5) - 5) + "\r\n");
    CHECK(state_of(*c, str(r, "id")) == "acked");
    c->stop();
}

int main() {
    fs::path dir = fs::temp_directory_path() / ("pna_cp_link_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    chat_forms();
    parser_keeps_more();
    no_ack(dir / "noack");
    operator_hand(dir / "hand");
    tx_gap(dir / "gap");
    late_decode(dir / "late");
    late_ack(dir / "lateack");
    keeps_copies(dir / "copies");
    decoded_burst_after_fragment(dir / "fragment");
    station_formats(dir / "formats");
    cp_station(dir / "cp");
    unlabelled_link(dir / "unlabelled");
    fs::remove_all(dir);
    return check::report("test_cp_link");
}
