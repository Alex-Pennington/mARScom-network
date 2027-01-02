// A message from station A goes to station C by the routing rule of station B
// (network#2). Three real cores and B's BBS, on the simulated modem. C takes
// the place of a station A does not reach: it is not on the air while A
// sends. Every call and routing indicator here is made up.
#include "../src/api_server.h"
#include "../src/bbs.h"
#include "../src/core.h"
#include "../src/json.h"
#include "../src/loopback_modem.h"
#include "check.h"
#include "services_fixture.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <thread>
#include <unistd.h>

using namespace pna;
namespace fs = std::filesystem;

static const char* A = "AAR7ZZ";
static const char* B = "AAM499";
static const char* C = "AAR9AA";

static bool wait_for(const std::function<bool()>& cond, int ms = 15000) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return cond();
}
static JsonValue call(Core& c, std::initializer_list<std::pair<std::string, std::string>> kv) {
    std::string line = "{";
    for (auto& [k, v] : kv) line += (line.size() > 1 ? ",\"" : "\"") + k + "\":\"" + v + "\"";
    line += "}";
    JsonValue out;
    parse_json(ApiServer::handle(c, line), out);
    return out;
}
static bool ok(const JsonValue& v) {
    const JsonValue* o = v.get("ok");
    return o && o->type == JsonValue::Type::Bool && o->b;
}
static std::string str(const JsonValue& v, const char* k) {
    const JsonValue* x = v.get(k);
    return x && x->type == JsonValue::Type::String ? x->s : "";
}
static std::string traffic(const std::string& ri, int serial, const std::string& text) {
    return "VZCZC\r\nRR " + ri + " DE " + A + " #000" + std::to_string(serial) + " 3291200\r\nBT\r\nUNCLAS\r\n" + text +
           "\r\nBT\r\nNNNN\r\n";
}
static std::vector<Message> with_text(Core& c, const std::string& text) {
    std::vector<Message> o;
    for (auto& m : c.list(1000))
        if (m.body.find(text) != std::string::npos) o.push_back(m);
    return o;
}
// The messages a core has queued or sent to one station.
static std::vector<Message> out_to(Core& c, const std::string& dst) {
    std::vector<Message> o;
    for (auto& m : c.list(1000))
        if (m.direction == "out" && m.dst == dst) o.push_back(m);
    return o;
}
static JsonValue route_list(Core& c) { return call(c, {{"cmd", "route_list"}}); }
// The routed row for one held message; empty when there is none.
static JsonValue routed_row(Core& c, const std::string& msg_id) {
    const JsonValue r = route_list(c);
    if (const JsonValue* rows = r.get("routed"))
        for (auto& x : rows->arr)
            if (str(x, "msg_id") == msg_id) return x;
    return JsonValue();
}

int main() {
    fs::path dir = fs::temp_directory_path() / ("pna_third_station_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    auto ma = std::make_unique<LoopbackModem>(0);
    auto mb = std::make_unique<LoopbackModem>(0);
    auto mc = std::make_unique<LoopbackModem>(0);
    LoopbackModem::share({ma.get(), mb.get(), mc.get()});
    Core a(on_mars_link(CoreConfig{A, (dir / "a.db").string(), 3, 1, true}), std::move(ma));
    Core b(on_mars_link(CoreConfig{B, (dir / "b.db").string(), 3, 1, true}), std::move(mb));
    Core c(on_mars_link(CoreConfig{C, (dir / "c.db").string(), 3, 1, true}), std::move(mc));
    a.set_services(test_services());
    b.set_services(test_services());
    c.set_services(test_services());
    start_released(a);
    start_released(b);
    // C is not started: it hears nothing that A sends.
    std::string e;
    bbs::Engine& bbs_b = bbs::engine(b);
    CHECK(ok(call(b, {{"cmd", "bbs_set"}, {"machine_mode", "true"}, {"routing", "true"}, {"accept", "all"}, {"ack_delay_ms", "0"}})));

    // A sends to B and to nobody else, and B acknowledges it. Returns the id
    // B holds it by, before B's BBS has looked at it.
    auto a_to_b = [&](const std::string& text) {
        const std::string id = a.submit(B, 'R', text, &e, SendOpts::in("mars"));
        CHECK(!id.empty());
        CHECK(wait_for([&] { auto m = a.get(id); return m && m->state == "acked"; }));
        std::vector<Message> in = with_text(b, text);
        CHECK(in.size() == 1 && in[0].direction == "in" && in[0].state == "received" && in[0].src == A && in[0].dst == B);
        return in.empty() ? std::string() : in[0].id;
    };

    // ---- B has no rule: nothing goes on to C -------------------------------
    const std::string unruled = traffic("UHWTST", 1, "SENT BEFORE B HAD A RULE");
    const std::string unruled_id = a_to_b(unruled);
    bbs_b.pump();
    CHECK(!routed_row(b, unruled_id).get("msg_id"));
    CHECK(out_to(b, C).empty());

    // ---- a rule of another service is refused ------------------------------
    CHECK(ok(call(b, {{"cmd", "route_set"}, {"service", "amateur"}, {"match", "UHX"}, {"route", "ALE OTHER"}, {"ale", C}})));
    const std::string crossing = traffic("UHXTST", 2, "NOT FOR THE OTHER SERVICE");
    const std::string crossing_id = a_to_b(crossing);
    bbs_b.pump();
    {
        const JsonValue r = routed_row(b, crossing_id);
        CHECK(str(r, "state") == "refused");
        CHECK(str(r, "why").find("crossing") != std::string::npos);
        CHECK(str(r, "out_id").empty());
        CHECK(out_to(b, C).empty());
    }

    // ---- B's rule takes A's message to C -----------------------------------
    CHECK(ok(call(b, {{"cmd", "route_set"}, {"service", "mars"}, {"match", "UHW"}, {"route", "ALE WEST"}, {"ale", C}})));
    const std::string text = traffic("UHWTST", 3, "FOR THE THIRD STATION");
    const std::string held_id = a_to_b(text);
    start_released(c);  // only now on the air; B has yet to route
    CHECK(with_text(c, "FOR THE THIRD STATION").empty());
    bbs_b.pump();
    const std::vector<Message> onward = out_to(b, C);
    CHECK(onward.size() == 1);
    const std::string out_id = onward.empty() ? std::string() : onward[0].id;
    CHECK(wait_for([&] { auto m = b.get(out_id); return m && m->state == "acked"; }));
    for (int i = 0; i < 25; ++i) {  // nothing more goes on a later look
        bbs_b.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // C has the exact text one time, from B.
    const std::vector<Message> at_c = with_text(c, "FOR THE THIRD STATION");
    CHECK(at_c.size() == 1);
    if (!at_c.empty())
        CHECK(at_c[0].direction == "in" && at_c[0].state == "received" && at_c[0].src == B && at_c[0].dst == C &&
              at_c[0].body == text);
    // A never addressed C.
    CHECK(out_to(a, C).empty());
    // The two messages that had no route never got there.
    CHECK(with_text(c, "SENT BEFORE B HAD A RULE").empty());
    CHECK(with_text(c, "NOT FOR THE OTHER SERVICE").empty());
    CHECK(out_to(b, C).size() == 1);

    // B says that it routed the message, and for whom.
    {
        const JsonValue r = routed_row(b, held_id);
        CHECK(str(r, "state") == "queued" && str(r, "out_id") == out_id && !out_id.empty());
        const JsonValue held = call(b, {{"cmd", "get"}, {"id", held_id}});
        const JsonValue* rows = held.get("inbox");
        CHECK(rows && rows->arr.size() == 1);
        if (rows && !rows->arr.empty()) {
            CHECK(str(rows->arr.front(), "state") == "FWDQ");
            CHECK(str(rows->arr.front(), "delivery_state") == "forward_queued");
            CHECK(str(rows->arr.front(), "from") == A);
        }
        const JsonValue sent = call(b, {{"cmd", "get"}, {"id", out_id}});
        const JsonValue* copy = sent.get("inbox");
        CHECK(copy && copy->arr.size() == 1 && str(copy->arr.front(), "to") == C);
        bool told = false;
        for (auto& ev : b.events(0, 100000))
            told = told || (ev.text.find("BBS: routed " + held_id) != std::string::npos &&
                            ev.text.find("queued as " + out_id + " for " + C) != std::string::npos);
        CHECK(told);
    }

    a.stop();
    b.stop();
    c.stop();
    fs::remove_all(dir);
    return check::report("test_third_station");
}
