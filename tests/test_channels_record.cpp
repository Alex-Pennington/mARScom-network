// The channel plan beside the station controller's channel table of record
// (docs/api.md, "The channel table of record"; Network management, MIL-STD-
// 187-721D). channels_list reads the table by label, service and mode and
// stores nothing of it; channels_reload puts each row's label entry; a row of
// the table keeps its service and stays in the plan; training never reloads.
// No reply carries a dial. Every label and value here is made up.
#include "../src/api_ops.h"
#include "../src/gale_key.h"
#include "../src/ops.h"
#include "radio_calls_fixture.h"
#include "emcon_release.h"

using namespace rc;

namespace {

// Two services with a table in the test fixture; the core names neither.
const std::string A = "amateur";
const std::string B = "mars";

// The station controller's socket, as GaleKey reaches it: `channels` and
// `channels_reload`.
class FakeController : public pna::GaleKeyLink {
public:
    std::string channels, reload;
    bool answer = true;
    std::vector<std::string> got;
    pna::GaleKeyReply call(const std::string& request) override { return reply(request); }
    pna::GaleKeyReply call_within(const std::string& request, int timeout_ms) override {
        timeouts.push_back(timeout_ms);
        return reply(request);
    }
    std::vector<int> timeouts;
    std::string where() const override { return "fake"; }
    int asked(const std::string& cmd) const {
        int n = 0;
        for (auto& g : got)
            if (g == "{\"cmd\":\"" + cmd + "\"}") ++n;
        return n;
    }

private:
    pna::GaleKeyReply reply(const std::string& request) {
        got.push_back(request);
        pna::GaleKeyReply r;
        r.reached = true;
        if (!answer) {
            r.reason = "the controller didn't answer within 1000 ms";
            return r;
        }
        const std::string& body = contains(request, "channels_reload") ? reload : channels;
        r.answered = pna::parse_json(body, r.body);
        auto ok = r.body.get("ok");
        r.ok = ok && ok->type == pna::JsonValue::Type::Bool && ok->b;
        return r;
    }
};

const pna::JsonValue& row(const pna::JsonValue& v, const std::string& name, const std::string& service) {
    static pna::JsonValue none;
    for (auto& r : sub(v, "channels").arr)
        if (str(r, "name") == name && str(r, "service") == service) return r;
    return none;
}
bool is_null(const pna::JsonValue& v, const std::string& k) {
    auto x = v.get(k);
    return x && x->type == pna::JsonValue::Type::Null;
}
std::vector<std::string> names(const pna::JsonValue& v, const std::string& k) {
    std::vector<std::string> out;
    for (auto& e : sub(v, k).arr) out.push_back(e.type == pna::JsonValue::Type::String ? e.s : str(e, "name"));
    return out;
}
// No dial anywhere in a reply: the made-up dials below are repeated digits.
bool no_dial(const std::string& r) {
    return !contains(r, "dial_hz") && !contains(r, "1111000") && !contains(r, "2222000") && !contains(r, "3333500");
}

std::string put(pna::Core& c, const std::string& name, const std::string& service, const std::string& extra = "") {
    return api(c, R"({"cmd":"channel_put","name":")" + name + R"(","service":")" + service + "\"" + extra + "}");
}

// The controller's `channels` reply (station-controller.md, "The view and the
// reload"), with a careless dial_hz on two rows that must never come out.
std::string table(const std::string& rows, const std::string& from = "start", const std::string& refused = "[]") {
    return R"({"ok":true,"record":"table of record","loaded_at":"2099-12-31T15:00:00.000Z","from":")" + from +
           R"(","count":0,"channels":[)" + rows + R"(],"refused":)" + refused +
           R"(,"names_file":{"written_at":"2099-12-31T15:00:00.000Z","rows":3,"left_out":0}})";
}

const std::string kRows =
    R"({"label":"prac-a","service":"amateur","mode":"USB","tuned":true,"dial_hz":1111000},)"
    R"({"label":"PRAC-R","service":"amateur","mode":"USB","tuned":true,"use":"NET","ant_rx":2,"ant_tx":1},)"
    R"({"label":"Prac wide","service":"amateur","mode":"LSB","tuned":false},)"
    R"({"label":"PRAC-B","service":"mars","mode":"USB","tuned":true,"dial_hz":2222000})";

// A plan channel, or an empty one (name "") when the plan has none.
pna::Channel ch(pna::Core& c, const std::string& name) {
    auto x = c.ops()->channels().get(name);
    return x ? *x : pna::Channel{};
}

// A stored plan with other ports, as a box written before this rule holds it.
void stored_ports(pna::Core& c, const std::string& name, int rx, int tx) {
    pna::Channel x = ch(c, name);
    x.ant_rx = rx;
    x.ant_tx = tx;
    std::string err;
    CHECK(c.ops()->channels().put(x, &err));
}

// The CHANNEL form's value for a port field.
std::string form_port(pna::Core& c, const std::string& name, const std::string& key) {
    pna::JsonValue v = parsed(api(c, R"({"cmd":"form_get","form":"CHANNEL","name":")" + name + "\"}"));
    for (auto& f : sub(v, "fields").arr)
        if (str(f, "key") == key) return str(f, "value");
    return "(no field)";
}

// A core with a station book (its channel plan), started.
std::unique_ptr<pna::Core> booked(const fs::path& dir, const std::string& call) {
    auto core = make_core(dir, call);
    core->set_ops(std::make_shared<pna::Ops>(call, (dir / (call + ".db")).string()));
    start_released(*core);
    return core;
}

}  // namespace

int main() {
    Scratch s("pna_channels_record");
    auto core = booked(s.dir, "STA-A");
    CHECK(okv(parsed(put(*core, "PRAC-A", A, R"(,"label":"PRAC-NET-A","use":"NET")"))));
    CHECK(okv(parsed(put(*core, "PRAC-B", A))));
    CHECK(okv(parsed(put(*core, "PRAC-C", A, R"(,"use":"SCAN")"))));
    stored_ports(*core, "PRAC-A", 2, 2);
    stored_ports(*core, "PRAC-C", 2, 2);

    // ---- No station controller set up: the plan rows, and record none.
    {
        std::string r = api(*core, R"({"cmd":"channels_list"})");
        pna::JsonValue v = parsed(r);
        CHECK(okv(v) && sub(v, "channels").arr.size() == 3);
        const pna::JsonValue& a = row(v, "PRAC-A", A);
        CHECK(is_null(a, "mode") && has(a, "in_record") && !bl(a, "in_record") && bl(a, "held"));
        CHECK(str(sub(v, "record"), "state") == "none" && contains(str(sub(v, "record"), "why"), "controller-socket"));
        // No controller: no port is known, whatever the plan holds.
        CHECK(is_null(a, "ant_rx") && is_null(a, "ant_tx") && form_port(*core, "PRAC-A", "ant_tx").empty());
        v = parsed(api(*core, R"({"cmd":"channels_list"})"));
        v = parsed(api(*core, R"({"cmd":"channels_reload"})"));
        CHECK(!okv(v) && contains(str(v, "error"), "controller-socket") && contains(str(v, "error"), "nothing reloaded"));
    }

    auto ctl = std::make_shared<FakeController>();
    auto gk = std::make_shared<pna::GaleKey>(ctl, (s.dir / "outbox").string());
    core->set_gale_key(gk);
    ctl->channels = table(kRows);

    // ---- channels_list: plan rows matched and unmatched, table-only rows.
    {
        std::string r = api(*core, R"({"cmd":"channels_list"})");
        pna::JsonValue v = parsed(r);
        CHECK(okv(v) && no_dial(r));
        CHECK(ctl->asked("channels") == 1 && !ctl->timeouts.empty() && ctl->timeouts.back() <= 2000);
        // prac-a is PRAC-A in its own service: matched, by upper-cased label.
        const pna::JsonValue& a = row(v, "PRAC-A", A);
        CHECK(str(a, "mode") == "USB" && bl(a, "in_record") && bl(a, "held") && str(a, "label") == "PRAC-NET-A");
        CHECK(!has(a, "loadable"));
        // PRAC-B: the plan holds it in A, the table in B. The plan row is not
        // the table's; the table's row is listed apart.
        const pna::JsonValue& b = row(v, "PRAC-B", A);
        CHECK(is_null(b, "mode") && !bl(b, "in_record") && bl(b, "held"));
        const pna::JsonValue& bt = row(v, "PRAC-B", B);
        CHECK(str(bt, "mode") == "USB" && bl(bt, "in_record") && has(bt, "held") && !bl(bt, "held"));
        CHECK(bl(bt, "loadable") && str(bt, "source") == "table of record" && str(bt, "label").empty());
        // PRAC-C: the table has none.
        CHECK(is_null(row(v, "PRAC-C", A), "mode") && !bl(row(v, "PRAC-C", A), "in_record"));
        // The ports are the table's: a row that names none is 1, whatever the
        // plan holds; a channel the table does not have is not known.
        CHECK(nm(a, "ant_rx") == 1 && nm(a, "ant_tx") == 1);
        CHECK(is_null(row(v, "PRAC-C", A), "ant_tx") && is_null(b, "ant_rx"));
        CHECK(form_port(*core, "PRAC-A", "ant_tx") == "1" && form_port(*core, "PRAC-C", "ant_tx").empty());
        // A table row with a designator the plan doesn't hold.
        const pna::JsonValue& t = row(v, "PRAC-R", A);
        CHECK(!bl(t, "held") && bl(t, "in_record") && bl(t, "loadable") && str(t, "use") == "NET");
        CHECK(nm(t, "ant_rx") == 2 && nm(t, "ant_tx") == 1 && str(t, "world") == A && str(t, "mode") == "USB");
        // A label that is not a designator: as given, not loadable.
        const pna::JsonValue& w = row(v, "Prac wide", A);
        CHECK(str(w, "mode") == "LSB" && has(w, "loadable") && !bl(w, "loadable") && !bl(w, "held"));
        CHECK(nm(w, "ant_rx") == 1 && nm(w, "ant_tx") == 1 && str(w, "use").empty());
        CHECK(sub(v, "channels").arr.size() == 6);
        // Plan rows first, then the table's.
        CHECK(str(sub(v, "channels").arr[0], "source") != "table of record" && bl(sub(v, "channels").arr[2], "held"));
        const pna::JsonValue& rec = sub(v, "record");
        CHECK(str(rec, "state") == "table of record" && str(rec, "loaded_at") == "2099-12-31T15:00:00.000Z");
        CHECK(str(rec, "from") == "start" && nm(rec, "count") == 4 && sub(rec, "refused").is_array());
        CHECK(sub(rec, "refused").arr.empty() && !has(rec, "why"));
        // Nothing of the reply is stored: the plan is as it was.
        CHECK(core->ops()->channels().size() == 3);
    }
    // Refused files.
    {
        ctl->channels = table(kRows, "start", R"([{"file":"mars.json","why":"not a JSON object"}])");
        pna::JsonValue v = parsed(api(*core, R"({"cmd":"channels_list"})"));
        const pna::JsonValue& rf = sub(sub(v, "record"), "refused");
        CHECK(rf.arr.size() == 1 && str(rf.arr[0], "file") == "mars.json" && str(rf.arr[0], "why") == "not a JSON object");
    }
    // No table of record at the controller.
    {
        ctl->channels =
            R"({"ok":true,"record":"none","why":"no channel table of record (channels-dir): the core's plan is read for one release","count":0,"channels":[],"refused":[],"names_file":null})";
        pna::JsonValue v = parsed(api(*core, R"({"cmd":"channels_list"})"));
        CHECK(okv(v) && sub(v, "channels").arr.size() == 3 && str(sub(v, "record"), "state") == "none");
        CHECK(contains(str(sub(v, "record"), "why"), "channels-dir") && !bl(row(v, "PRAC-A", A), "in_record"));
        CHECK(is_null(row(v, "PRAC-A", A), "ant_tx"));
    }
    // The controller not answering: the plan still listed.
    {
        ctl->answer = false;
        pna::JsonValue v = parsed(api(*core, R"({"cmd":"channels_list"})"));
        CHECK(okv(v) && sub(v, "channels").arr.size() == 3 && str(sub(v, "record"), "state") == "not answering");
        CHECK(contains(str(sub(v, "record"), "why"), "isn't answering") && is_null(row(v, "PRAC-A", A), "mode"));
        CHECK(is_null(row(v, "PRAC-A", A), "ant_tx"));
        // Silent: channel_put and channel_remove can't tell, and aren't refused.
        CHECK(okv(parsed(put(*core, "PRAC-T", A))));
        CHECK(okv(parsed(api(*core, R"({"cmd":"channel_remove","name":"PRAC-T"})"))));
        // channels_reload with no answer.
        v = parsed(api(*core, R"({"cmd":"channels_reload"})"));
        CHECK(!okv(v) && str(v, "error") == "the station controller isn't answering: nothing reloaded");
        CHECK(!ctl->timeouts.empty() && ctl->timeouts.back() >= 5000);
        ctl->answer = true;
    }
    ctl->channels = table(kRows);

    // ---- channel_put and channel_remove on a row of the table of record.
    {
        pna::JsonValue v = parsed(put(*core, "PRAC-A", B));
        CHECK(!okv(v) && str(v, "error") ==
                             "channel PRAC-A is a channel of the table of record, in service amateur: the table gives its service");
        CHECK(ch(*core, "PRAC-A").world == A);
        // Label and use work by hand; a port sent is ignored and the table's is kept.
        v = parsed(put(*core, "PRAC-A", A, R"(,"label":"PRAC-NET-1","ant_tx":"2")"));
        CHECK(okv(v) && str(v, "result") == "replaced" && str(v, "label") == "PRAC-NET-1" && nm(v, "ant_tx") == 1);
        CHECK(names(v, "ignored") == std::vector<std::string>{"ant_tx"});
        CHECK(contains(str(v, "note"), "channel table sets the tuner ports") && ch(*core, "PRAC-A").ant_tx == 1);
        CHECK(ch(*core, "PRAC-A").source == "ENTERED BY HAND");
        // A channel the table doesn't hold in its service moves as before.
        CHECK(okv(parsed(put(*core, "PRAC-C", B))) && ch(*core, "PRAC-C").world == B);
        CHECK(okv(parsed(put(*core, "PRAC-C", A))));
        v = parsed(api(*core, R"({"cmd":"channel_remove","name":"prac-a"})"));
        CHECK(!okv(v) && str(v, "error") == "channel PRAC-A is a channel of the table of record: it leaves with the table");
        CHECK(core->ops()->channels().get("PRAC-A").has_value());
        CHECK(okv(parsed(put(*core, "PRAC-T", A))));
        CHECK(okv(parsed(api(*core, R"({"cmd":"channel_remove","name":"PRAC-T"})"))));
        CHECK(!okv(parsed(api(*core, R"({"cmd":"channel_remove","name":"PRAC-T"})"))));
    }

    // ---- channels_reload: added, replaced, same, moved, not_loadable, not_in_record.
    {
        // The controller's reply: its channels view, `from` reload, plus
        // changed and scan (null: this station's controller has no scanner).
        auto reload_reply = [](const std::string& rows) {
            std::string t = table(rows, "reload");
            return t.substr(0, t.size() - 1) + R"(,"changed":{"added":[],"removed":[],"changed":[]},"scan":null})";
        };
        ctl->reload = reload_reply(
            kRows +
            R"(,{"label":"PRAC-OLD","service":"amateur","mode":"USB","tuned":true,"dial_hz":3333500},)"
            R"({"label":"PRAC-Z","service":"no-such","mode":"USB","tuned":false},)"
            R"({"label":"prac-d","service":"amateur","mode":"USB","tuned":true},{"label":"PRAC-D","service":"mars","mode":"USB","tuned":true})");
        std::string r = api(*core, R"({"cmd":"channels_reload"})");
        pna::JsonValue v = parsed(r);
        CHECK(okv(v) && no_dial(r) && !contains(r, "\"mode\"") && !contains(r, "USB") && !contains(r, "scan"));
        CHECK(ctl->asked("channels_reload") == 2);  // the silent one, and this
        // PRAC-A (by hand) and PRAC-B (moved) replaced; PRAC-R and PRAC-OLD added.
        CHECK(nm(v, "added") == 2 && nm(v, "replaced") == 2 && nm(v, "same") == 0);
        CHECK(sub(v, "moved").arr.size() == 1 && str(sub(v, "moved").arr[0], "name") == "PRAC-B");
        CHECK(sub(v, "moved").arr.size() == 1 && str(sub(v, "moved").arr[0], "from") == A && str(sub(v, "moved").arr[0], "to") == B);
        CHECK((names(v, "not_loadable") == std::vector<std::string>{"Prac wide", "PRAC-Z", "PRAC-D", "PRAC-D"}));
        CHECK(names(v, "not_in_record").empty());
        CHECK(nm(sub(v, "names_file"), "rows") == 3 && str(sub(v, "names_file"), "written_at") == "2099-12-31T15:00:00.000Z");
        auto& plan = core->ops()->channels();
        CHECK(ch(*core, "PRAC-A").label == "PRAC-NET-1" && ch(*core, "PRAC-A").source == "TABLE OF RECORD");
        CHECK(ch(*core, "PRAC-A").ant_tx == 1);  // the row gives no port: 1
        // A channel the table does not have: its stored port is put back to 1.
        CHECK(ch(*core, "PRAC-C").ant_rx == 1 && ch(*core, "PRAC-C").ant_tx == 1);
        // A port sent for a row that names 2: the plan keeps the table's.
        {
            pna::JsonValue p = parsed(put(*core, "PRAC-R", A, R"(,"ant_rx":"1")"));
            CHECK(okv(p) && str(p, "result") == "same" && nm(p, "ant_rx") == 2 && ch(*core, "PRAC-R").ant_rx == 2);
        }
        CHECK(ch(*core, "PRAC-B").world == B && ch(*core, "PRAC-B").label == "PRAC-B");
        CHECK(ch(*core, "PRAC-R").use == "NET" && ch(*core, "PRAC-R").ant_rx == 2 && ch(*core, "PRAC-R").world == A);
        CHECK(ch(*core, "PRAC-OLD").label == "PRAC-OLD" && ch(*core, "PRAC-OLD").source == "TABLE OF RECORD");
        CHECK(ch(*core, "PRAC-OLD").tuner_hz == 0);  // no dial is ever taken
        CHECK(!plan.get("PRAC-D") && !plan.get("PRAC-Z") && ch(*core, "PRAC-C").source == "ENTERED BY HAND");

        // Again, with PRAC-OLD gone from the table: kept, and named.
        ctl->reload = reload_reply(kRows);
        v = parsed(api(*core, R"({"cmd":"channels_reload"})"));
        CHECK(okv(v) && nm(v, "added") == 0 && nm(v, "replaced") == 0 && nm(v, "same") == 3);
        CHECK(sub(v, "moved").arr.empty() && (names(v, "not_in_record") == std::vector<std::string>{"PRAC-OLD"}));
        CHECK(plan.get("PRAC-OLD").has_value());
        // The view after: every table row is held now but Prac wide.
        ctl->channels = table(kRows);
        v = parsed(api(*core, R"({"cmd":"channels_list"})"));
        CHECK(bl(row(v, "PRAC-B", B), "held") && bl(row(v, "PRAC-B", B), "in_record") && bl(row(v, "PRAC-R", A), "held"));
        CHECK(!bl(row(v, "Prac wide", A), "held") && !bl(row(v, "PRAC-OLD", A), "in_record"));
        // A loaded row's source is served as the API writes it.
        CHECK(str(row(v, "PRAC-R", A), "source") == "table of record" && str(row(v, "PRAC-R", A), "mode") == "USB");
        // A channel of the table, removed by hand: refused. One no longer in it: removed.
        CHECK(!okv(parsed(api(*core, R"({"cmd":"channel_remove","name":"PRAC-R"})"))));
        CHECK(okv(parsed(api(*core, R"({"cmd":"channel_remove","name":"PRAC-OLD"})"))));
    }

    // ---- The controller refuses the reload: nothing changes.
    {
        const size_t before = core->ops()->channels().size();
        ctl->reload = R"({"ok":false,"reason":"a claim is held or a send waits: reload when the radios are free"})";
        pna::JsonValue v = parsed(api(*core, R"({"cmd":"channels_reload"})"));
        CHECK(!okv(v) && str(v, "error") ==
                             "the station controller: a claim is held or a send waits: reload when the radios are free");
        ctl->reload =
            R"({"ok":false,"reason":"the reload is refused whole: a file is refused; the table in force is kept","refused":[{"file":"mars.json","why":"not a JSON object"}]})";
        v = parsed(api(*core, R"({"cmd":"channels_reload"})"));
        CHECK(!okv(v) && contains(str(v, "error"), "the station controller: the reload is refused whole"));
        CHECK(sub(v, "refused").arr.size() == 1 && str(sub(v, "refused").arr[0], "file") == "mars.json");
        CHECK(core->ops()->channels().size() == before);
    }

    // ---- Over a real socket, as GaleKeySocket reaches the controller.
    {
        Scratch k("pna_chrec_sock");
        std::string reload_line;
        FakeSocket sock((k.dir / "ctl.sock").string(), [&](const std::string& line) -> std::string {
            if (line == R"({"cmd":"channels"})") return table(kRows);
            return reload_line;  // "" : a line that is no reply
        });
        auto sk = std::make_shared<pna::GaleKeySocket>((k.dir / "ctl.sock").string(), 5000);
        auto core2 = booked(k.dir, "STA-B");
        core2->set_gale_key(std::make_shared<pna::GaleKey>(sk, (k.dir / "outbox").string()));
        std::string r = api(*core2, R"({"cmd":"channels_list"})");
        pna::JsonValue v = parsed(r);
        CHECK(okv(v) && no_dial(r) && str(sub(v, "record"), "state") == "table of record");
        CHECK(sub(v, "channels").arr.size() == 4 && bl(row(v, "PRAC-A", A), "loadable"));
        v = parsed(api(*core2, R"({"cmd":"channels_reload"})"));
        CHECK(!okv(v) && str(v, "error") == "the station controller isn't answering: nothing reloaded");
        CHECK(core2->ops()->channels().size() == 0);
        core2->set_gale_key(nullptr);
    }

    // ---- Training: the reload is refused and nothing is sent; the list reads the real table.
    {
        CHECK(okv(parsed(api(*core, R"({"cmd":"training","on":"Y"})"))));
        const int reloads = ctl->asked("channels_reload");
        pna::JsonValue v = parsed(api(*core, R"({"cmd":"channels_reload"})"));
        CHECK(!okv(v) && str(v, "error") == pna::kChannelsReloadTraining && bl(v, "training"));
        CHECK(ctl->asked("channels_reload") == reloads);
        const int lists = ctl->asked("channels");
        std::string r = api(*core, R"({"cmd":"channels_list"})");
        v = parsed(r);
        CHECK(okv(v) && bl(v, "training") && no_dial(r) && str(sub(v, "record"), "state") == "table of record");
        CHECK(ctl->asked("channels") == lists + 1 && row(v, "Prac wide", A).is_object());
        CHECK(okv(parsed(api(*core, R"({"cmd":"training","on":"N"})"))));
    }

    // ---- The controller's text: an ISO 8601 time with milliseconds is shown
    // as given (a row's use, its label, the table's from); a frequency beside
    // it still hides the text.
    {
        const std::string at = "2026-11-29T16:52:07.123Z";
        ctl->channels = table(R"({"label":"PRAC-T1","service":"amateur","mode":"USB","tuned":true,"use":"NET )" + at +
                                  R"("},)"
                                  R"({"label":"PRAC-T2","service":"amateur","mode":"USB","tuned":true,"use":"NET )" +
                                  at + R"( 7.0715 MHz"},)"
                                  R"({"label":"Prac )" + at + R"(","service":"amateur","mode":"USB","tuned":false},)"
                                  R"({"label":"Prac )" + at + R"( 7.0715 MHz","service":"mars","mode":"USB","tuned":false})",
                              "file of " + at);
        std::string r = api(*core, R"({"cmd":"channels_list"})");
        pna::JsonValue v = parsed(r);
        CHECK(okv(v) && str(row(v, "PRAC-T1", A), "use") == "NET " + at);
        CHECK(row(v, "PRAC-T2", A).is_object() && str(row(v, "PRAC-T2", A), "use").empty());
        CHECK(row(v, "Prac " + at, A).is_object());
        CHECK(row(v, "(a label shaped like a frequency; not shown)", B).is_object());
        CHECK(str(sub(v, "record"), "from") == "file of " + at);
        CHECK(!contains(r, "7.0715"));
        ctl->channels = table(kRows, "file of " + at + " at 7.0715 MHz");
        r = api(*core, R"({"cmd":"channels_list"})");
        v = parsed(r);
        CHECK(okv(v) && !contains(r, "7.0715") && str(sub(v, "record"), "from") != "file of " + at + " at 7.0715 MHz");
    }

    core->set_gale_key(nullptr);
    core.reset();
    return check::report("test_channels_record");
}
