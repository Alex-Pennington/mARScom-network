// Milestone 7: address book, a full exercise net from open to close, operator
// duty and turnover, the station log and the monthly report, all through the
// local API with two stations on the loopback modem. Calls here are made up.
#include "../src/api_server.h"
#include "../src/core.h"
#include "../src/json.h"
#include "../src/loopback_modem.h"
#include "../src/ops.h"
#include "check.h"
#include "services_fixture.h"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <functional>
#include <sstream>
#include <thread>
#include <unistd.h>

using namespace pna;
namespace fs = std::filesystem;

static bool wait_for(const std::function<bool()>& cond, int ms = 5000) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return cond();
}

static std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        if (c == '\n') {
            o += "\\n";
            continue;
        }
        o += c;
    }
    return o;
}

// One API call from key/value pairs.
static JsonValue call(Core& c, std::initializer_list<std::pair<std::string, std::string>> kv) {
    std::string line = "{";
    bool first = true;
    for (auto& [k, v] : kv) {
        if (!first) line += ",";
        first = false;
        line += "\"" + k + "\":\"" + esc(v) + "\"";
    }
    line += "}";
    JsonValue out;
    parse_json(ApiServer::handle(c, line), out);
    return out;
}

static bool ok(const JsonValue& v) {
    const JsonValue* o = v.get("ok");
    return o && o->type == JsonValue::Type::Bool && o->b;
}
static double num(const JsonValue& v, const char* k) {
    const JsonValue* x = v.get(k);
    return x && x->type == JsonValue::Type::Number ? x->n : -1;
}
static std::string str(const JsonValue& v, const char* k) {
    const JsonValue* x = v.get(k);
    return x && x->type == JsonValue::Type::String ? x->s : "";
}
static const JsonValue& first(const JsonValue& v, const char* k) {
    static JsonValue none;
    const JsonValue* a = v.get(k);
    return a && a->is_array() && !a->arr.empty() ? a->arr[0] : none;
}

int main() {
    fs::path dir = fs::temp_directory_path() / ("pna_ops_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);

    // Pure helpers.
    CHECK(book_key("  exer   net ") == "EXER NET");
    CHECK(is_exercise_body("EXERCISE EXERCISE EXERCISE\nTEXT\n"));
    CHECK(is_exercise_body("UNCLAS\n exercise exercise\n"));
    CHECK(!is_exercise_body("NOT AN EXERCISE LINE FIRST\n"));

    // A clock the test moves: starts three hours ago, inside this month.
    std::atomic<int64_t> t{0};
    {
        std::time_t n = std::time(nullptr);
        std::tm u{};
        gmtime_r(&n, &u);
        u.tm_mday = 1;
        u.tm_hour = u.tm_min = u.tm_sec = 0;
        int64_t month_start = static_cast<int64_t>(timegm(&u));
        t = std::max<int64_t>(n - 3 * 3600, month_start);
    }
    auto clock = [&] { return t.load(); };

    auto ma = std::make_unique<LoopbackModem>(0);
    auto mb = std::make_unique<LoopbackModem>(0);
    LoopbackModem::connect(*ma, *mb);
    std::string adb = (dir / "a.db").string(), bdb = (dir / "b.db").string();
    Core a(on_mars_link(CoreConfig{"NCS-A", adb, 3, 1, true}), std::move(ma));
    a.set_services(test_services());
    Core b(on_mars_link(CoreConfig{"STA-B", bdb, 3, 1, true}), std::move(mb));
    b.set_services(test_services());
    auto opsa = std::make_shared<Ops>("NCS-A", adb);
    opsa->set_clock(clock);
    a.set_ops(opsa);
    b.set_ops(std::make_shared<Ops>("STA-B", bdb));
    start_released(a);
    start_released(b);

    // Address book: import, with a personal column dropped.
    std::string csv =
        "name,kind,call,ri,ale,members,note,phone\n"
        "STA-B,station,,RXXXB,STAB,,practice station,555\n"
        "STATION C,station,STA-C,,STAC,,,\n"
        "EXER NET,collective,,,,STA-B;STATION C,the practice roster,\n"
        "LOOP ONE,collective,,,,LOOP TWO,,\n"
        "LOOP TWO,collective,,,,LOOP ONE;STA-B,,\n"
        "BAD,station,not a call!,,,,,\n";
    JsonValue r = call(a, {{"cmd", "book_import"}, {"csv", csv}, {"source", "test"}, {"service", "mars"}});
    CHECK(ok(r) && num(r, "imported") == 5);
    CHECK(first(r, "dropped_columns").s == "phone" && !str(r, "note").empty());
    CHECK(first(r, "errors").s.find("line 7") == 0);
    // A save that changes nothing keeps the entry's source (mARScom-web#67).
    {
        auto save = [&](const char* note) {
            CHECK(ok(call(a, {{"cmd", "book_put"}, {"world", "mars"}, {"name", "STA-B"}, {"ri", "RXXXB"},
                              {"ale", "STAB"}, {"note", note}})));
            return str(first(call(a, {{"cmd", "book_get"}, {"name", "STA-B"}}), "entries"), "source");
        };
        CHECK(save("practice station") == "test");
        CHECK(save("changed") == "local");
        // An import gives its own source, also when every field is as stored.
        CHECK(ok(call(a, {{"cmd", "book_import"}, {"source", "install"}, {"service", "mars"},
                          {"csv", "name,ri,ale,note\nSTA-B,RXXXB,STAB,changed\n"}})));
        CHECK(str(first(call(a, {{"cmd", "book_get"}, {"name", "STA-B"}}), "entries"), "source") == "install");
        CHECK(save("changed") == "install");
    }

    r = call(a, {{"cmd", "book_resolve"}, {"to", "exer net"}});
    CHECK(ok(r) && r.get("stations")->arr.size() == 2);
    CHECK(str(r.get("stations")->arr[1], "call") == "STA-C");
    r = call(a, {{"cmd", "book_resolve"}, {"to", "LOOP ONE, NOBODY"}});
    CHECK(r.get("stations")->arr.size() == 1 && first(r, "loops").s == "LOOP ONE" && first(r, "unknown").s == "NOBODY");
    r = call(a, {{"cmd", "book_get"}, {"name", "RXXXB"}});  // found by RI
    CHECK(ok(r) && str(first(r, "entries"), "name") == "STA-B");
    r = call(a, {{"cmd", "book_put"}, {"world", "mars"}, {"name", "STA-D"}, {"note", std::string(90, 'X')}});
    CHECK(!ok(r) && str(r, "error").find("80") != std::string::npos);
    CHECK(ok(call(a, {{"cmd", "book_put"}, {"world", "mars"}, {"name", "STA-D"}})));
    CHECK(call(a, {{"cmd", "book_export"}}).get("csv")->s.find("EXER NET,collective,,,,STA-B;STATION C") !=
          std::string::npos);

    // A new call is one that the message rules take; a shorter one is kept for
    // ALE calls only, and the list says that no message goes to it.
    {
        auto put = [&](const std::string& name, const std::string& ale) {
            return call(a, {{"cmd", "book_put"}, {"world", "mars"}, {"name", name}, {"ale", ale}});
        };
        auto takes = [&](const char* name) {
            const JsonValue g = call(a, {{"cmd", "book_get"}, {"name", name}});
            const JsonValue* m = ok(g) ? first(g, "entries").get("messages") : nullptr;
            return m && m->b;
        };
        for (const char* bad : {"AB", "1234", "-AB", "AB-", "ALL"}) {
            r = put(bad, "");
            CHECK(!ok(r) && str(r, "error").find("call: 3 to 12") == 0);
        }
        JsonValue imp = call(a, {{"cmd", "book_import"}, {"csv", "name,kind,call\nQQ,station,\n"}, {"service", "mars"}});
        CHECK(num(imp, "imported") == 0);
        CHECK(ok(put("AB", "AB")) && !takes("AB") && takes("STA-D"));
        // The entry as it is in the book stays, also with no ALE address.
        CHECK(ok(put("AB", "")) && !takes("AB"));
        CHECK(!ok(call(a, {{"cmd", "book_put"}, {"world", "mars"}, {"name", "AB"}, {"call", "CD"}})));
        CHECK(ok(call(a, {{"cmd", "book_remove"}, {"name", "AB"}})));
    }

    // No message goes to such an entry, by whatever way it is named, and the
    // refusal names it. Nothing is queued.
    {
        for (const auto& [name, short_call] :
             {std::pair<const char*, const char*>{"TWO", "AB"}, {"DIGITS", "12345"}})
            CHECK(ok(call(a, {{"cmd", "book_put"}, {"world", "mars"}, {"name", name}, {"call", short_call},
                              {"ale", short_call}})));
        CHECK(ok(call(a, {{"cmd", "book_put"}, {"world", "mars"}, {"name", "SHORTGRP"}, {"kind", "collective"},
                          {"members", "STA-B;TWO"}})));
        auto queued = [&] { return call(a, {{"cmd", "list"}}).get("messages")->arr.size(); };
        const size_t before = queued();
        auto refused = [&](const JsonValue& v, const char* name, const char* short_call) {
            std::string all = str(v, "error");
            if (const JsonValue* i = v.get("issues"))
                for (const auto& x : i->arr) all += " " + str(x, "text") + " " + str(x, "fix");
            const std::string want = std::string(name) + " has the call " + short_call + ", which messages do not take.";
            const bool good = !ok(v) && all.find(want) != std::string::npos &&
                              all.find(std::string("In BOOK, give ") + name + " a call of 3 to 12") != std::string::npos &&
                              queued() == before;
            if (!good) std::cerr << "  not refused for " << name << ": " << all << "\n";
            return good;
        };
        auto send = [&](const char* to) {
            return call(a, {{"cmd", "send"}, {"service", "mars"}, {"to", to}, {"body", "X\n"}});
        };
        CHECK(refused(send("TWO"), "TWO", "AB"));
        CHECK(refused(send("AB"), "TWO", "AB"));
        CHECK(refused(send("12345"), "DIGITS", "12345"));
        CHECK(refused(send("SHORTGRP"), "TWO", "AB"));  // no copy to STA-B either
        auto compose = [&](const char* to) {
            return call(a, {{"cmd", "compose_send"}, {"service", "mars"}, {"template", "FREE_FORM"},
                            {"procedure", "ACP127_PLAINDRESS"}, {"prec", "R"}, {"routing", to},
                            {"originator", "NCS-A"}, {"from", "NCS-A"}, {"to", "UHAAAA/NET"}, {"class", "UNCLAS"},
                            {"text", "SHORT CALL"}});
        };
        CHECK(refused(compose("TWO"), "TWO", "AB"));
        CHECK(refused(compose("AB"), "TWO", "AB"));
        CHECK(refused(compose("DIGITS"), "DIGITS", "12345"));
        CHECK(refused(compose("12345"), "DIGITS", "12345"));
        CHECK(refused(compose("SHORTGRP"), "TWO", "AB"));
        // The check before the send says the same, so no serial number is taken.
        const JsonValue checked = call(a, {{"cmd", "compose_check"}, {"service", "mars"}, {"template", "FREE_FORM"},
                                           {"procedure", "ACP127_PLAINDRESS"}, {"prec", "R"}, {"routing", "TWO"},
                                           {"originator", "NCS-A"}, {"from", "NCS-A"}, {"to", "UHAAAA/NET"},
                                           {"class", "UNCLAS"}, {"text", "SHORT CALL"}});
        const JsonValue* ready = checked.get("ready");
        CHECK(ready && !ready->b && checked.get("issues") &&
              str(first(checked, "issues"), "text").size() > 0);
        bool said = false;
        for (const auto& x : checked.get("issues")->arr)
            said = said || str(x, "text") == "TWO has the call AB, which messages do not take.";
        CHECK(said);
        std::string why;
        CHECK(a.submit("AB", 'R', "X\n", &why, SendOpts::in("mars")).empty() && why.find("TWO has the call AB") != std::string::npos);
        CHECK(queued() == before);
        for (const char* name : {"SHORTGRP", "TWO", "DIGITS"})
            CHECK(ok(call(a, {{"cmd", "book_remove"}, {"name", name}})));
    }

    // Operator on duty, then the exercise net opens on the collective.
    CHECK(ok(call(a, {{"cmd", "duty_on"}, {"operator", "op1"}})));
    CHECK(!ok(call(a, {{"cmd", "duty_on"}, {"operator", "op2"}})));
    r = call(a, {{"cmd", "net_open"}, {"name", "Practice net"}, {"roster", "EXER NET"}, {"exercise", "true"}});
    CHECK(ok(r) && str(r, "id") == "NET-1");
    const JsonValue& net = first(r, "net");
    CHECK(net.get("roster") && net.get("roster")->arr.size() == 2 && str(net, "ncs") == "NCS-A");
    CHECK(str(call(a, {{"cmd", "status"}}), "net") == "NET-1");
    CHECK(str(call(a, {{"cmd", "status"}}), "on_duty") == "OP1");

    // STA-B calls in by radio: the net hears it and checks it in.
    std::string err;
    std::string in_id = b.submit("NCS-A", 'R', "EXERCISE EXERCISE EXERCISE\nSTA-B CHECKING IN\n", &err, SendOpts::in("mars"));
    CHECK(!in_id.empty());
    CHECK(wait_for([&] { return num(first(call(a, {{"cmd", "net_status"}}), "net"), "checked_in") == 1; }));
    r = first(call(a, {{"cmd", "net_status"}}), "net");
    CHECK(str(first(r, "checkins"), "station") == "STA-B" && str(first(r, "checkins"), "via") == "radio");
    CHECK(first(r, "missing").s == "STA-C");

    // STA-C by hand with one message for the net, and a station off the roster.
    t += 600;
    CHECK(ok(call(a, {{"cmd", "net_checkin"}, {"station", "station c"}, {"traffic", "1"}, {"remark", "weak"}})));
    CHECK(ok(call(a, {{"cmd", "net_checkin"}, {"station", "STA-D"}})));
    r = first(call(a, {{"cmd", "net_status"}}), "net");
    CHECK(num(r, "checked_in") == 3 && r.get("missing")->arr.empty());
    CHECK(!r.get("checkins")->arr[2].get("in_roster")->b);

    // NCS sends to the whole roster by its collective name: one copy each.
    r = call(a, {{"cmd", "send"}, {"service", "mars"}, {"to", "EXER NET"}, {"body", "EXERCISE EXERCISE EXERCISE\nNET TRAFFIC 1\n"}});
    CHECK(ok(r) && r.get("ids")->arr.size() == 2);
    std::string to_b = r.get("ids")->arr[0].s;
    CHECK(wait_for([&] { return a.get(to_b) && a.get(to_b)->state == "acked"; }));
    CHECK(a.get(r.get("ids")->arr[1].s)->dst == "STA-C");

    CHECK(ok(call(a, {{"cmd", "log_add"}, {"kind", "comspot"}, {"text", "Band noisy, signals fair"}})));
    CHECK(!ok(call(a, {{"cmd", "log_add"}, {"kind", "chatter"}, {"text", "x"}})));

    // STA-D checks out; hearing it again doesn't put it back.
    CHECK(ok(call(a, {{"cmd", "net_checkout"}, {"station", "STA-D"}})));
    opsa->heard("STA-D");
    r = first(call(a, {{"cmd", "net_status"}}), "net");
    CHECK(r.get("checkins")->arr[2].get("out_at")->n > 0);

    // Close at 45 minutes; operator off at two hours with a turnover note.
    t += 45 * 60 - 600;
    r = call(a, {{"cmd", "net_close"}});
    CHECK(ok(r) && !first(r, "net").get("open")->b);
    CHECK(!ok(call(a, {{"cmd", "net_close"}})));
    CHECK(str(call(a, {{"cmd", "status"}}), "net").empty());
    t += 2 * 3600 - 45 * 60;
    CHECK(ok(call(a, {{"cmd", "duty_off"}, {"turnover", "Net closed, STA-C listed one message"}})));
    r = call(a, {{"cmd", "duty_status"}});
    CHECK(!r.get("on_duty")->b && str(r, "last_turnover").find("STA-C") != std::string::npos);

    // The station log tells the story in order.
    r = call(a, {{"cmd", "station_log"}, {"limit", "100"}});
    std::string story;
    for (auto& e : r.get("entries")->arr) story += str(e, "kind") + ":" + str(e, "text") + "\n";
    CHECK(story.find("duty:OP1 on duty") != std::string::npos);
    CHECK(story.find("net:exercise net PRACTICE NET opened") != std::string::npos);
    CHECK(story.find("checkin:STA-B checked in (heard)") != std::string::npos);
    CHECK(story.find("checkin:STA-D checked in, not on the roster") != std::string::npos);
    CHECK(story.find("net:net PRACTICE NET closed after 45 min, 3 checked in, 1 listed traffic") != std::string::npos);
    CHECK(story.find("duty:OP1 off duty after 2.0 h") != std::string::npos);
    CHECK(story.find("turnover:Net closed") != std::string::npos);
    CHECK(story.find("comspot:") != std::string::npos);

    // The month's report.
    r = call(a, {{"cmd", "report_monthly"}});
    CHECK(ok(r));
    CHECK(num(r, "duty_tenths") == 20);
    CHECK(num(r, "nets") == 1 && num(r, "nets_exercise") == 1 && num(r, "nets_as_ncs") == 1);
    CHECK(num(r, "checkins") == 3 && num(r, "sent") == 2 && num(r, "sent_acked") == 1 && num(r, "received") == 1);
    CHECK(num(r, "exercise_messages") == 3 && num(r, "comspots") == 1);
    std::string text = str(r, "text");
    std::istringstream lines(text);
    int n = 0;
    for (std::string l; std::getline(lines, l); ++n) CHECK(l.size() <= 69);
    CHECK(n >= 8);
    CHECK(text.rfind("MONTHLY STATION REPORT ", 0) == 0);
    CHECK(text.find("DUTY HOURS 2.0\n  OP1 2.0\n") != std::string::npos);
    CHECK(text.find("NET-1 ") != std::string::npos && text.find(" 45 MIN 3 IN EXER PRACTICE NET") != std::string::npos);
    CHECK(text.find("SENT 2: Z 0 O 0 P 0 R 2, ACKED 1, FAILED 0") != std::string::npos);
    CHECK(!ok(call(a, {{"cmd", "report_monthly"}, {"month", "2026-13"}})));
    CHECK(ok(call(a, {{"cmd", "report_monthly"}, {"month", "2001-01"}})));

    a.stop();
    b.stop();

    // Everything is still there after a restart.
    {
        Ops again("NCS-A", adb);
        CHECK(again.book_get("EXER NET") && again.book_get("EXER NET")->members.size() == 2);
        auto nets = again.net_list(10);
        CHECK(nets.size() == 1 && nets[0].checkins.size() == 3 && nets[0].closed_at > 0);
        CHECK(!again.log_list(0, INT64_MAX, 500).empty());
    }

    // The book shares its file with the store, which writes from the core's
    // own threads. A write of the store's landing between a net_open's reads
    // and writes doesn't fail it: in WAL a connection still reading an older
    // snapshot can't write, and SQLite says so at once (SQLITE_BUSY, no wait).
    // The clock is read inside net_open, so it lands the store's write there
    // (phoenix_nest_mars#9: test_sched:291, "not done: sqlite step").
    {
        std::string db = (dir / "shared.db").string();
        Ops o("NCS-A", db);
        sqlite3* store = nullptr;
        CHECK(sqlite3_open(db.c_str(), &store) == SQLITE_OK);
        sqlite3_busy_timeout(store, 2000);
        CHECK(sqlite3_exec(store, "CREATE TABLE store_writes(n INTEGER)", nullptr, nullptr, nullptr) == SQLITE_OK);
        int writes = 0;
        o.set_clock([&] {
            if (sqlite3_exec(store, "INSERT INTO store_writes VALUES(1)", nullptr, nullptr, nullptr) == SQLITE_OK) ++writes;
            return static_cast<int64_t>(std::time(nullptr));
        });
        std::string err, id;
        try {
            id = o.net_open("BIG NET", {"STA-B", "STA-C"}, true, "", "", &err);
        } catch (const std::exception& e) {
            err = e.what();
        }
        if (id.empty()) std::cout << "net_open with a store write inside it: " << err << "\n";
        CHECK(!id.empty() && o.net_get(id) && o.net_get(id)->name == "BIG NET" && writes > 0);
        sqlite3_close(store);
    }

    // A collective's member that the book doesn't have goes as written, so it
    // is a call that messages take, or nothing of the send is queued
    // (mARScom-apps #74). The refusal names it and the collective that holds it.
    {
        auto put = [&](const std::string& name, const std::string& members) {
            return ok(call(a, {{"cmd", "book_put"}, {"world", "mars"}, {"name", name}, {"kind", "collective"},
                              {"members", members}}));
        };
        CHECK(put("SHORTM", "STA-B;AB"));
        CHECK(put("DIGITM", "12345"));
        CHECK(put("SPACEM", "STA-B;HAM NOBODY"));
        CHECK(put("OUTER", "STA-B;SHORTM"));
        // A call sign and a routing indicator that the book doesn't have.
        CHECK(put("GOODM", "STA-B;AAR9ZZ;UHAAAA"));
        auto queued = [&] { return call(a, {{"cmd", "list"}}).get("messages")->arr.size(); };
        const size_t before = queued();
        auto refused = [&](const JsonValue& v, const char* holder, const char* member) {
            std::string all = str(v, "error");
            if (const JsonValue* i = v.get("issues"))
                for (const auto& x : i->arr) all += " " + str(x, "text") + " " + str(x, "fix");
            const bool good =
                !ok(v) && all.find(std::string(holder) + " lists " + member + ", which messages do not take.") !=
                              std::string::npos &&
                all.find(std::string("In BOOK, add ") + member + " with a call of 3 to 12") != std::string::npos &&
                queued() == before;
            if (!good) std::cerr << "  not refused for " << member << ": " << all << "\n";
            return good;
        };
        auto send = [&](const char* to) {
            return call(a, {{"cmd", "send"}, {"service", "mars"}, {"to", to}, {"body", "X\n"}});
        };
        auto compose = [&](const char* cmd, const char* to) {
            return call(a, {{"cmd", cmd}, {"service", "mars"}, {"template", "FREE_FORM"},
                            {"procedure", "ACP127_PLAINDRESS"}, {"prec", "R"}, {"routing", to},
                            {"originator", "NCS-A"}, {"from", "NCS-A"}, {"to", "UHAAAA/NET"}, {"class", "UNCLAS"},
                            {"text", "SHORT MEMBER"}});
        };
        CHECK(refused(send("SHORTM"), "SHORTM", "AB"));
        CHECK(refused(send("DIGITM"), "DIGITM", "12345"));
        CHECK(refused(send("SPACEM"), "SPACEM", "HAM NOBODY"));
        CHECK(refused(send("OUTER"), "SHORTM", "AB"));
        CHECK(refused(compose("compose_send", "SHORTM"), "SHORTM", "AB"));
        CHECK(refused(compose("compose_send", "DIGITM"), "DIGITM", "12345"));
        const JsonValue checked = compose("compose_check", "SHORTM");
        const JsonValue* ready = checked.get("ready");
        CHECK(ready && !ready->b);
        CHECK(refused(send("OUTER,GOODM"), "SHORTM", "AB"));
        const JsonValue sent = send("GOODM");
        CHECK(ok(sent) && sent.get("ids") && sent.get("ids")->arr.size() == 3);
        for (const char* name : {"SHORTM", "DIGITM", "SPACEM", "OUTER", "GOODM"})
            CHECK(ok(call(a, {{"cmd", "book_remove"}, {"name", name}})));
    }

    // What the queue refuses is refused before send_acp127 or send_acp126
    // takes a serial number (mARScom-apps #74).
    {
        CHECK(ok(call(a, {{"cmd", "book_put"}, {"world", "mars"}, {"name", "TWO"}, {"call", "AB"}, {"ale", "AB"}})));
        auto acp127 = [&](const char* to) {
            return call(a, {{"cmd", "send_acp127"}, {"service", "mars"}, {"to_station", to}, {"channel", "QQQ"},
                            {"routing", "UHAAAA"}, {"originator_ri", "UHCCCC"}, {"from", "NCS-A"}, {"to", "UHAAAA"},
                            {"text", "SERIAL CHECK"}});
        };
        auto acp126 = [&](const char* to) {
            return call(a, {{"cmd", "send_acp126"}, {"service", "mars"}, {"to_station", to}, {"channel", "QQQ"},
                            {"calls", "STA-B"}, {"station", "NCS-A"}, {"text", "SERIAL CHECK"}});
        };
        // The number after `mark` in the message: the station's serial.
        auto serial = [&](const JsonValue& v, const char* mark) {
            const std::string m = str(v, "message");
            const auto at = m.find(mark);
            if (!ok(v) || at == std::string::npos) {
                std::cerr << "  no serial: " << str(v, "error") << m << "\n";
                return -100;
            }
            return std::atoi(m.c_str() + at + std::string(mark).size());
        };
        const int first127 = serial(acp127("STA-B"), "#");
        const int first126 = serial(acp126("STA-B"), " NR ");
        CHECK(first127 > 0 && first126 > 0);
        CHECK(!ok(acp127("TWO")) && !ok(acp127("AB")) && !ok(acp126("TWO")));
        a.set_services(test_services_without({"ACP127_PLAINDRESS", "ACP126_SIMPLE"}));
        CHECK(!ok(acp127("STA-B")) && !ok(acp126("STA-B")));
        a.set_services(test_services());
        CHECK(serial(acp127("STA-B"), "#") == first127 + 1);
        CHECK(serial(acp126("STA-B"), " NR ") == first126 + 1);
        CHECK(ok(call(a, {{"cmd", "book_remove"}, {"name", "TWO"}})));
    }

    fs::remove_all(dir);
    return check::report("test_ops");
}
