// K (qsl send=Y) on a framed message whose automatic ACK the table refused
// (docs/api.md, qsl): the receipt is Transport and the frame ACK Data link, so
// the receipt goes whatever became of the ACK. Two stations on one loopback in
// the amateur service, which allows no automatic ACKs: X receives a PNA1 frame
// holding ACP 127 text and its ACK is refused. K queues one receipt; K again
// says "already sent", also after X restarts; a cancelled receipt lets K queue
// a new one. Only a message for this station takes one: an overheard or a
// garbled row is refused by name, and send=N still marks it. purge keeps a
// processed message that still takes a receipt (owed_qsl), framed or plain.
// Every call here is made up.
#include "../src/api_server.h"
#include "../src/core.h"
#include "../src/json.h"
#include "../src/loopback_modem.h"
#include "check.h"
#include "services_fixture.h"

#include <sqlite3.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <thread>
#include <unistd.h>

using namespace pna;
namespace fs = std::filesystem;

static bool wait_for(const std::function<bool()>& cond, int ms = 8000) {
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

// The in-box row of one message, from list dir=in.
static JsonValue row(Core& c, const std::string& id) {
    JsonValue l = call(c, {{"cmd", "list"}, {"dir", "in"}, {"include_processed", "true"}});
    const JsonValue* a = l.get("messages");
    if (a && a->is_array())
        for (auto& m : a->arr)
            if (str(m, "id") == id) return m;
    return JsonValue();
}

static int outgoing(Core& c) {
    int n = 0;
    for (auto& m : c.list(1000)) n += m.direction == "out";
    return n;
}

int main() {
    fs::path dir = fs::temp_directory_path() / ("pna_qsl_any_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string xdb = (dir / "x.db").string();
    std::string e;

    auto mx = std::make_unique<LoopbackModem>(0);
    auto my = std::make_unique<LoopbackModem>(0);
    LoopbackModem::connect(*mx, *my);
    LoopbackModem* yraw = my.get();
    // Each core's amateur address, from its own identity file (docs/api.md,
    // Services, "Each service's address on a send"). The COMSPOT below names
    // these calls on its DE and FM lines, so each file holds the core's call.
    for (const char* call : {"TEST-AMX", "TEST-AMY"}) std::ofstream(dir / (std::string(call) + "-own.txt")) << call << "\n";
    CoreConfig cx{"TEST-AMX", xdb, 3, 1, true};
    cx.rx_service = "amateur";
    cx.own_address_files["amateur"] = (dir / "TEST-AMX-own.txt").string();
    auto x = std::make_unique<Core>(cx, std::move(mx));
    x->set_services(test_services_with_amateur_key_policy());
    CoreConfig cy{"TEST-AMY", (dir / "y.db").string(), 3, 1, true};
    cy.rx_service = "amateur";
    cy.ack_timeout_s = 600;
    cy.own_address_files["amateur"] = (dir / "TEST-AMY-own.txt").string();
    Core y(cy, std::move(my));
    y.set_services(test_services());
    start_released(*x);
    start_released(y);

    // ---- a COMSPOT in ACP 127 form, sent in the link format (PNA1) ----
    const std::string comspot =
        "VZCZC\r\nRR TEST-AMX DE TEST-AMY #0001 3331200\r\nR 291200Z NOV 2099\r\nFM TEST-AMY\r\nTO TEST-AMX\r\nBT\r\n"
        "UNCLAS\r\nCOMSPOT\r\nNOTHING TO REPORT\r\nBT\r\nNNNN\r\n";
    const std::string id = y.submit("TEST-AMX", 'R', comspot, &e, SendOpts::in("amateur"));
    CHECK(!id.empty());
    CHECK(wait_for([&] { auto m = x->get(id); return m && m->state == "received" && m->world == "amateur"; }));
    // Its ACK is refused by the amateur table, and the row says so.
    CHECK(wait_for([&] { return str(row(*x, id), "frame_ack") == "refused"; }));
    {
        JsonValue r = row(*x, id);
        CHECK(str(r, "frame_ack_reason") == "the amateur service's table allows no automatic ACKs or answers");
        CHECK(flag(r, "mine") && flag(r, "takes_receipt") && str(r, "receipt_id").empty());
    }

    // EMCON holds the receipt queued, so it is live across the restart below.
    x->emcon_on();

    // ---- K: a receipt is queued, whatever became of the frame ACK ----
    JsonValue q = call(*x, {{"cmd", "qsl"}, {"id", id}, {"send", "Y"}});
    const std::string r1 = str(q, "out_id");
    CHECK(flag(q, "ok") && flag(q, "marked") && flag(q, "sent") && !r1.empty());
    if (r1.empty()) std::cerr << "  qsl: " << str(q, "error") << str(q, "not_sent") << "\n";
    CHECK(str(q, "frame_ack") == "refused" && has(str(q, "frame_ack_reason"), "allows no automatic ACKs"));
    {
        auto rc = x->get(r1);
        CHECK(rc && rc->state == "queued" && rc->dst == "TEST-AMY" && rc->world == "amateur" && has(rc->body, "QSL"));
        JsonValue r = row(*x, id);
        CHECK(str(r, "receipt_id") == r1 && !flag(r, "takes_receipt") && str(r, "state") == "QSL");
    }

    // ---- K again: already sent, nothing marked or queued ----
    auto already = [&](Core& c, const std::string& rid) {
        const int before = outgoing(c);
        JsonValue a = call(c, {{"cmd", "qsl"}, {"id", id}, {"send", "Y"}});
        CHECK(flag(a, "ok") && a.get("marked") && !flag(a, "marked") && !flag(a, "sent") && str(a, "out_id").empty());
        CHECK(has(str(a, "not_sent"), "a receipt for it was already sent: " + rid));
        CHECK(str(a, "receipt_id") == rid);
        CHECK(outgoing(c) == before);
    };
    already(*x, r1);

    // ---- a restart: "already" is read from the store, not from memory ----
    x->stop();
    x.reset();
    {
        auto mx2 = std::make_unique<LoopbackModem>(0);
        LoopbackModem::connect(*mx2, *yraw);
        x = std::make_unique<Core>(cx, std::move(mx2));
        x->set_services(test_services_with_amateur_key_policy());
        x->start();  // in EMCON, as each start
    }
    CHECK(x->emcon() && x->get(r1) && x->get(r1)->state == "queued");
    already(*x, r1);
    CHECK(str(row(*x, id), "receipt_id") == r1);

    // ---- the receipt cancelled: K queues a new one ----
    CHECK(flag(call(*x, {{"cmd", "cancel"}, {"id", r1}}), "ok"));
    CHECK(x->get(r1) && x->get(r1)->state == "cancelled");
    CHECK(flag(row(*x, id), "takes_receipt") && str(row(*x, id), "receipt_id").empty());
    JsonValue q2 = call(*x, {{"cmd", "qsl"}, {"id", id}, {"send", "Y"}});
    const std::string r2 = str(q2, "out_id");
    CHECK(flag(q2, "sent") && !r2.empty() && r2 != r1);
    // Sent on the air, it still counts.
    release_emcon(*x);
    CHECK(wait_for([&] { auto m = x->get(r2); return m && (m->state == "sent" || m->state == "acked"); }));
    already(*x, r2);

    // ---- not ACP 127: the first reason, as before, and no receipt ----
    const std::string bare = y.submit("TEST-AMX", 'R', "JUST A LINE OF TEXT", &e, SendOpts::in("amateur"));
    CHECK(!bare.empty());
    CHECK(wait_for([&] { auto m = x->get(bare); return m && m->state == "received"; }));
    {
        const int before = outgoing(*x);
        JsonValue n = call(*x, {{"cmd", "qsl"}, {"id", bare}, {"send", "Y"}});
        CHECK(flag(n, "ok") && !flag(n, "marked") && !flag(n, "sent"));
        CHECK(str(n, "not_sent") == "only ACP 127 traffic takes a QSL receipt");
        CHECK(outgoing(*x) == before && !flag(row(*x, bare), "takes_receipt"));
    }

    // ---- overheard: not ours to answer; send=N still marks it ----
    const std::string other =
        "VZCZC\r\nRR TEST-AMZ DE TEST-AMY #0003 3331200\r\nR 291200Z NOV 2099\r\nFM TEST-AMY\r\nTO TEST-AMZ\r\nBT\r\n"
        "UNCLAS\r\nFOR ANOTHER STATION\r\nBT\r\nNNNN\r\n";
    const std::string heard = y.submit("TEST-AMZ", 'R', other, &e, SendOpts::in("amateur"));
    CHECK(!heard.empty());
    CHECK(wait_for([&] { auto m = x->get(heard); return m && m->state == "overheard"; }));
    // A garbled copy of a message for us, as the core stores one (id-G...).
    const std::string garbled = "TEST-AMY-0099-G1";
    {
        sqlite3* h = nullptr;
        sqlite3_open(xdb.c_str(), &h);
        sqlite3_busy_timeout(h, 5000);
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(h,
                           "INSERT INTO messages (id, direction, src, dst, prec, body, state, created_at, updated_at,"
                           " world) VALUES (?, 'in', 'TEST-AMY', 'TEST-AMX', 'R', ?, 'garbled', 1, 1, 'amateur')",
                           -1, &st, nullptr);
        sqlite3_bind_text(st, 1, garbled.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_blob(st, 2, comspot.data(), static_cast<int>(comspot.size()), SQLITE_TRANSIENT);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
        sqlite3_close(h);
    }
    auto not_ours = [&](const std::string& mid, const std::string& why) {
        const int before = outgoing(*x);
        JsonValue n = call(*x, {{"cmd", "qsl"}, {"id", mid}, {"send", "Y"}});
        CHECK(flag(n, "ok") && n.get("marked") && !flag(n, "marked") && !flag(n, "sent") && str(n, "out_id").empty());
        CHECK(str(n, "not_sent") == why);
        if (str(n, "not_sent") != why) std::cerr << "  not_sent: " << str(n, "not_sent") << "\n";
        CHECK(outgoing(*x) == before);
        JsonValue r = row(*x, mid);
        CHECK(!flag(r, "mine") && !flag(r, "takes_receipt") && str(r, "state") != "QSL");
        // send=N marks it: the mark is local and sends nothing.
        JsonValue m = call(*x, {{"cmd", "qsl"}, {"id", mid}});
        CHECK(flag(m, "ok") && flag(m, "marked") && !flag(m, "sent") && outgoing(*x) == before);
        CHECK(str(row(*x, mid), "state") == "QSL");
    };
    not_ours(heard, "it was not addressed to this station (overheard); no receipt is ours to send");
    not_ours(garbled, "it was heard garbled; ask for a repeat, and K the good copy");

    // ---- purge keeps a processed framed message that still takes a receipt ----
    const std::string owed = y.submit("TEST-AMX", 'R',
                                      "VZCZC\r\nRR TEST-AMX DE TEST-AMY #0004 3331200\r\nBT\r\nUNCLAS\r\nOWED A RECEIPT\r\n"
                                      "BT\r\nNNNN\r\n",
                                      &e, SendOpts::in("amateur"));
    CHECK(wait_for([&] { auto m = x->get(owed); return m && m->state == "received"; }));
    CHECK(flag(row(*x, owed), "takes_receipt") && str(row(*x, owed), "frame_ack") != "not framed");
    // Overheard ACP 127 with no QSL mark: it takes no receipt, so it is owed none.
    std::string other2 = other;
    other2.replace(other2.find("#0003"), 5, "#0005");
    const std::string heard2 = y.submit("TEST-AMZ", 'R', other2, &e, SendOpts::in("amateur"));
    CHECK(wait_for([&] { auto m = x->get(heard2); return m && m->state == "overheard"; }));
    for (auto& mid : {owed, heard, heard2, garbled, bare})
        CHECK(flag(call(*x, {{"cmd", "mark"}, {"id", mid}, {"state", "processed"}}), "ok"));
    auto age = [&] {
        sqlite3* h = nullptr;
        sqlite3_open(xdb.c_str(), &h);
        sqlite3_busy_timeout(h, 5000);
        sqlite3_exec(h, "UPDATE inbox_flags SET done_at = done_at - 864000 WHERE done_at > 0", nullptr, nullptr, nullptr);
        sqlite3_close(h);
    };
    age();
    auto picked = [&](const JsonValue& p, const std::string& mid) {
        const JsonValue* a = p.get("items");
        if (a && a->is_array())
            for (auto& it : a->arr)
                if (str(it, "id") == mid) return true;
        return false;
    };
    {
        JsonValue p = call(*x, {{"cmd", "purge"}, {"dry_run", "Y"}, {"days", "1"}});
        CHECK(flag(p, "ok"));
        const JsonValue* k = p.get("kept");
        const JsonValue* o = k ? k->get("owed_qsl") : nullptr;
        CHECK(o && o->n >= 1);
        // Owed: never picked. The rest as before: overheard and garbled (marked
        // QSL here, and taking none) and non-ACP 127 go.
        CHECK(!picked(p, owed));
        CHECK(picked(p, heard) && picked(p, heard2) && picked(p, garbled) && picked(p, bare));
    }
    // Its receipt queued (and the QSL mark set), it is owed nothing.
    x->emcon_on();
    CHECK(flag(call(*x, {{"cmd", "qsl"}, {"id", owed}, {"send", "Y"}}), "sent"));
    age();
    CHECK(picked(call(*x, {{"cmd", "purge"}, {"dry_run", "Y"}, {"days", "1"}}), owed));

    x->stop();
    y.stop();
    fs::remove_all(dir);
    return check::report("test_qsl_any");
}
