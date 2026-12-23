// Stage 2, the sweep (greybeard-ale #18; docs/api.md, "Services"): a service is
// a table file and nothing else. A third service, added by its table alone, is
// listed, routed, refused across, turned off and on, and keeps its own identity
// and word log. The services worked go to the station controller, and the
// core's scanner calls go through it. Every call, label and dial is made up.
#include "../src/link_monitor.h"
#include "../src/ops.h"
#include "../src/services.h"
#include "../src/settings.h"
#include "../src/station_view.h"
#include "radio_calls_fixture.h"

#include <algorithm>
#include <sys/stat.h>

#include <ctime>

using namespace rc;

namespace {

std::string replace_all(std::string s, const std::string& a, const std::string& b) {
    for (size_t at = s.find(a); at != std::string::npos; at = s.find(a, at + b.size())) s.replace(at, a.size(), b);
    return s;
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void put_table(const fs::path& dir, const std::string& name, const std::string& text) {
    write(dir / (name + ".json"), text);
    fs::permissions(dir / (name + ".json"),
                    fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read);
}

// A table for a service no code names: the amateur fixture's shape, its own
// name, folders, rules and identity file.
std::string third_table(const std::string& name, bool worked) {
    std::string t = slurp(test_services_source_dir() + "/amateur.json");
    t = replace_all(t, "\"service\": \"amateur\"", "\"service\": \"" + name + "\"");
    t = replace_all(t, "\"display_name\": \"Amateur\"", "\"display_name\": \"Drill net\"");
    t = replace_all(t, "\"worked\": true", std::string("\"worked\": ") + (worked ? "true" : "false"));
    t = replace_all(t, "amateur/", name + "/");
    t = replace_all(t, "\"reference_old_s\": 259200", "\"reference_old_s\": 3600");
    t = replace_all(t, "\"names_private\": false", "\"names_private\": true");
    const size_t park = t.find("\"park_channel\": "), park_end = t.find_first_of(",\n", park);
    t.replace(park, park_end - park, "\"park_channel\": \"DRILL-1\"");
    // Start with a serial-modem-only service, without optional modes.
    const auto radio_modes = t.find("\"waveforms\": ");
    t.replace(radio_modes, t.find("\n  },", radio_modes) - radio_modes, R"("waveforms": ["110a"])");
    // The shipped table sets the optional step0_bench; start without it.
    t = replace_all(t, "    \"step0_bench\": true,\n", "");
    return test_identity_pattern(test_amateur_key_policy(t));
}

const pna::JsonValue* entry(const pna::JsonValue& list, const std::string& service) {
    const pna::JsonValue* a = list.get("services");
    if (!a || !a->is_array()) return nullptr;
    for (auto& e : a->arr)
        if (str(e, "service") == service) return &e;
    return nullptr;
}

bool names(const pna::JsonValue& v, const std::string& key, const std::string& name) {
    const pna::JsonValue* a = v.get(key);
    if (!a || !a->is_array()) return false;
    for (auto& e : a->arr)
        if (e.type == pna::JsonValue::Type::String && e.s == name) return true;
    return false;
}

// The drill table with its own identity on composed messages: the two optional
// columns (docs/api.md, compose_form, "Where the identity defaults come from").
std::string with_identity(std::string t, const std::string& prefix, const std::string& channel) {
    return replace_all(t, "\"names_private\": true",
                       "\"names_private\": true,\n    \"originator_prefix\": \"" + prefix +
                           "\",\n    \"channel_designator\": \"" + channel + "\"");
}

// compose_form's defaults, by field key.
std::map<std::string, std::string> form_defaults(pna::Core& core, const std::string& service) {
    std::map<std::string, std::string> out;
    pna::JsonValue v = parsed(api(core, R"({"cmd":"compose_form","template":"COMSPOT","procedure":"ACP127_PLAINDRESS")" +
                                            std::string(service.empty() ? "" : R"(,"service":")" + service + "\"") + "}"));
    if (const pna::JsonValue* f = v.get("fields"))
        for (auto& e : f->arr) out[str(e, "key")] = str(e, "default");
    return out;
}

bool no_freq(const std::string& s) { return s.find("khz") == std::string::npos && s.find("7102") == std::string::npos; }

}  // namespace

int main() {
    Scratch s("pna_svc_s2");
    const fs::path tables = s.dir / "tables", gale = s.dir / "gale";
    fs::create_directories(tables);
    fs::create_directories(gale);
    put_table(tables, "amateur", test_identity_pattern(slurp(test_services_source_dir() + "/amateur.json")));
    put_table(tables, "mars", slurp(test_services_source_dir() + "/mars.json"));
    // The third service, and one whose table is not worked: table files only.
    put_table(tables, "drill", with_identity(third_table("drill", true), "DRILL NET", "DRL"));
    put_table(tables, "spare", third_table("spare", false));

    pna::Services::Options so;
    so.require_root = false;
    std::vector<std::string> refused;
    std::shared_ptr<const pna::Services> svc = pna::Services::load(tables.string(), so, &refused);
    CHECK(refused.empty() && svc->valid("drill") && svc->valid("spare") && !svc->valid("nosuch"));

    // A table missing a column the loader requires is refused whole.
    {
        std::string t = replace_all(third_table("broken", true), ",\n    \"names_private\": true", "");
        std::vector<std::string> r;
        auto one = pna::Services::from_texts({{"broken", t}}, &r);
        CHECK(!one->valid("broken") && r.size() == 1 && contains(r[0], "missing column messages.names_private"));
    }

    // Installed tables may still contain the retired controller columns.
    {
        auto legacy = replace_all(third_table("legacy", true), R"("keying": {)",
                                  R"("keying": { "keys_per_hour": 1, "max_key_s": 1,)");
        std::vector<std::string> refused;
        auto old = pna::Services::from_texts({{"legacy", legacy}}, &refused);
        CHECK(old->valid("legacy") && refused.empty());
    }

    // The Step 0 keyed tools read an optional boolean from the service table.
    {
        const auto table = [](const std::string& name, const std::string& value) {
            return replace_all(third_table(name, true), R"("keying": {)",
                               R"("keying": { "step0_bench": )" + value + ",");
        };
        std::vector<std::string> r;
        auto bench = pna::Services::from_texts({{"allowed", table("allowed", "true")},
                                               {"invalid", table("invalid", "17")},
                                               {"legacy", third_table("legacy", true)}}, &r);
        CHECK(bench->valid("allowed") && !bench->valid("invalid") && bench->valid("legacy"));
        CHECK(r.size() == 1 && contains(r[0], "keying.step0_bench"));
    }

    // Payload modes are optional and separate from waveform capabilities.
    {
        const auto table = [](const std::string& name, const std::string& modes) {
            return replace_all(third_table(name, true), R"("waveforms": ["110a"])",
                               R"("waveforms": ["110a"], "payload_modes": )" + modes);
        };
        const std::vector<std::string> expected{"75S", "D0S", "C12800US"};
        std::vector<std::string> all;
        for (const char* rate : {"75", "150", "300", "600", "1200", "2400"})
            for (const char* suffix : {"S", "L"}) all.push_back(std::string(rate) + suffix);
        all.push_back("4800S");
        for (const char* suffix : {"S", "M", "L"}) all.push_back(std::string("D0") + suffix);
        for (int width = 1; width <= 13; ++width)
            for (const char* suffix : {"U", "S", "M", "L"}) all.push_back("D" + std::to_string(width) + suffix);
        for (const char* rate : {"3200", "4800", "6400", "8000", "9600"})
            for (const char* suffix : {"US", "VS", "S", "M", "L", "VL"}) all.push_back(std::string("C") + rate + suffix);
        all.push_back("C12800US");
        CHECK(all.size() == 99);
        std::string full = "[";
        for (const auto& mode : all) {
            if (full.size() > 1) full += ", ";
            full += "\"" + mode + "\"";
        }
        full += "]";

        std::vector<std::string> r;
        auto modes = pna::Services::from_texts({{"payload", table("payload", R"(["75S", "D0S", "C12800US"])")},
                                               {"full", table("full", full)},
                                               {"legacy", third_table("legacy", true)}}, &r);
        CHECK(r.empty());
        CHECK(modes->find("payload") && modes->find("payload")->payload_modes == expected);
        CHECK(modes->find("full") && modes->find("full")->payload_modes == all);
        CHECK(modes->find("legacy") && modes->find("legacy")->payload_modes.empty());

        for (const char* invalid : {R"(["D14S"])", R"(["D0U"])", R"(["C12800L"])", R"(["600X"])",
                                    R"(["ale"])", R"(["75S", "75S"])"}) {
            r.clear();
            auto bad = pna::Services::from_texts({{"invalid", table("invalid", invalid)}}, &r);
            CHECK(!bad->valid("invalid") && r.size() == 1 && contains(r.front(), "radio.payload_modes"));
        }
    }

    // Voice requires an explicit, ordered list of supported profiles.
    {
        const auto table = [](const std::string& name, const std::string& modes) {
            return replace_all(third_table(name, true), R"("waveforms": ["110a"])",
                               R"("waveforms": ["110a"], "voice_modes": )" + modes);
        };
        std::vector<std::string> r;
        const auto modes = pna::Services::from_texts({
            {"voice", table("voice", R"(["codec2-700c", "melpe-1200"])")},
            {"duplicate", table("duplicate", R"(["codec2-700c", "codec2-700c"])")},
            {"invalid", table("invalid", R"(["unknown"])")},
            {"legacy", third_table("legacy", true)}
        }, &r);
        CHECK(modes->valid("voice") && modes->valid("legacy"));
        CHECK(!modes->valid("duplicate") && !modes->valid("invalid"));
        CHECK(r.size() == 2);
        const std::vector<std::string> expected{"codec2-700c", "melpe-1200"};
        CHECK(modes->find("voice") && modes->find("voice")->voice_modes == expected);
        CHECK(modes->find("legacy") && modes->find("legacy")->voice_modes.empty());
    }

    // ---- the identity columns: optional, and checked when there ------------------
    {
        // A table without them loads, and gives none; the MARS fixture's gives its words.
        CHECK(svc->find("amateur") && svc->find("amateur")->originator_prefix.empty() &&
              svc->find("amateur")->channel_designator.empty());
        CHECK(svc->find("mars") && svc->find("mars")->originator_prefix == "MARS STATION" &&
              svc->find("mars")->channel_designator == "MMM");
        CHECK(svc->find("drill") && svc->find("drill")->originator_prefix == "DRILL NET" &&
              svc->find("drill")->channel_designator == "DRL");
        std::vector<std::string> r;
        auto bad = pna::Services::from_texts(
            {{"slash", with_identity(third_table("slash", true), "DRILL/NET", "DRL")},
             {"lower", with_identity(third_table("lower", true), "Drill net", "DRL")},
             {"chan", with_identity(third_table("chan", true), "DRILL NET", "DR")},
             {"chanlow", with_identity(third_table("chanlow", true), "DRILL NET", "drl")}},
            &r);
        CHECK(r.size() == 4 && !bad->valid("slash") && !bad->valid("lower") && !bad->valid("chan") &&
              !bad->valid("chanlow"));
        int prefix_refusals = 0, chan_refusals = 0;
        for (auto& x : r) {
            prefix_refusals += contains(x, "messages.originator_prefix is not");
            chan_refusals += contains(x, "messages.channel_designator is not three capital letters");
        }
        CHECK(prefix_refusals == 2 && chan_refusals == 2);
    }

    auto core = std::make_unique<pna::Core>(pna::CoreConfig{"STA-A", (s.dir / "STA-A.db").string(), 3, 1, true},
                                            std::make_unique<pna::LoopbackModem>(0));
    core->set_services(svc);
    CHECK(contains(api(*core, R"({"cmd":"compose_check","template":"FREE_FORM","service":"drill","payload_mode":"75L"})"),
                   "payload mode is not offered"));

    auto ops = std::make_shared<pna::Ops>("STA-A", (s.dir / "STA-A-ops.db").string());
    core->set_ops(ops);
    {
        pna::settings::Start st;
        st.db_dir = s.dir.string();
        st.gale_dir = gale.string();
        pna::settings::init(st);
        pna::sv::Paths p;
        p.gale_dir = gale.string();
        pna::sv::set_paths(p);
    }
    std::shared_ptr<pna::LinkMonitor> link;
    pna::settings::set_services(svc, [&](const std::vector<std::string>& on) {
        core->set_services_on(on);
        return link ? link->set_services_on(on) : std::string("no station controller carries the scan");
    });
    core->set_services_on(pna::settings::services_worked());

    // ---- listed, with its own rules, from its table alone --------------------
    std::string raw = api(*core, R"({"cmd":"services_list"})");
    pna::JsonValue v = parsed(raw);
    CHECK(okv(v) && no_freq(raw) && raw.find("_hz") == std::string::npos);
    const pna::JsonValue* d = entry(v, "drill");
    CHECK(d && str(*d, "display_name") == "Drill net" && bl(*d, "worked") && bl(*d, "can_turn_on"));
    CHECK(d && bl(*d, "transmit") && bl(*d, "listen_only") && !bl(*d, "keys") && bl(*d, "identity"));
    CHECK(d && nm(*d, "reference_old_s") == 3600 && bl(*d, "names_private") && str(*d, "trim") == "auto_only");
    CHECK(d && d->get("id") && nm(*d->get("id"), "interval_s") == 600 && str(*d->get("id"), "form") == "cw");
    CHECK(d && names(*d, "formats", "PLAIN") && str(*d, "park_channel") == "DRILL-1");
    const pna::JsonValue* sp = entry(v, "spare");
    CHECK(sp && !bl(*sp, "worked") && !bl(*sp, "can_turn_on"));
    CHECK(names(v, "worked", "drill") && names(v, "worked", "mars") && !names(v, "worked", "spare"));

    // ---- each service's address on a send, and its compose defaults --------------
    // (docs/api.md, Services, "Each service's address on a send"; compose_form.)
    {
        pna::JsonValue c;
        std::string err;
        // A service whose table names an identity file, with none there: refused,
        // never the station's address or another service's, and nothing queued.
        const std::string no_file =
            "refused: the amateur service has no address of its own: its identity file own_address.txt is not there";
        c = parsed(api(*core, R"({"cmd":"compose_form","template":"COMSPOT","service":"amateur"})"));
        CHECK(!okv(c) && str(c, "error") == no_file);
        CHECK(core->submit("TEST-HM1", 'R', "NO ADDRESS", &err, pna::SendOpts::in("amateur", "", "PLAIN")).empty() &&
              err == no_file);
        CHECK(core->status().counts.queued == 0);
        c = parsed(api(*core, R"({"cmd":"compose_send","service":"amateur","template":"FREE_FORM","procedure":"PLAIN",)"
                               R"("to_station":"TEST-HM1","text":"NO ADDRESS"})"));
        CHECK(!okv(c) && str(c, "error") == no_file);
        // A file with no address in it: refused the same way.
        write(gale / "amateur/own_address.txt", "# made up, no address yet\n");
        CHECK(core->submit("TEST-HM1", 'R', "NO ADDRESS", &err, pna::SendOpts::in("amateur", "", "PLAIN")).empty() &&
              err == "refused: the amateur service has no address of its own: its identity file own_address.txt "
                     "holds no address");
        // The file's first address, '@' taken off, read at each send.
        write(gale / "amateur/own_address.txt", "# made up\nTESTAM1@\nTESTAM2\n");
        write(gale / "drill/own_address.txt", "TESTDR0\n");
        CHECK(core->service_address("amateur") == "TESTAM1" && core->service_address("drill") == "TESTDR0");
        CHECK(core->service_address("mars") == "STA-A");  // no identity file: the station's call

        // The defaults: $CALL is the service's own address.
        auto am = form_defaults(*core, "amateur");
        CHECK(am["from"] == "TESTAM1" && am["msgid_from"] == "TESTAM1" && am["originator"] == "TESTAM1" &&
              am["channel"].empty());
        for (auto& [k, d] : am) CHECK(!contains(d, "MARS") && !contains(d, "MMM") && !contains(d, "STA-A"));
        auto ma = form_defaults(*core, "mars");
        CHECK(ma["from"] == "MARS STATION STA-A" && ma["msgid_from"] == "MARS STATION STA-A" &&
              ma["originator"] == "STA-A" && ma["channel"] == "MMM");
        auto dr = form_defaults(*core, "drill");
        CHECK(dr["from"] == "DRILL NET TESTDR0" && dr["msgid_from"] == "DRILL NET TESTDR0" &&
              dr["originator"] == "TESTDR0" && dr["channel"] == "DRL");
        // No service: the station's call, no prefix, no channel.
        auto none = form_defaults(*core, "");
        CHECK(none["from"] == "STA-A" && none["channel"].empty());
        // A name with no table is refused, never read as MARS or any default.
        pna::JsonValue ns = parsed(api(*core, R"({"cmd":"compose_form","template":"COMSPOT","service":"nosuch"})"));
        CHECK(!okv(ns) && contains(str(ns, "error"), "no table for service `nosuch`"));

        // An amateur ACP 127 send: DE, FM and the MSGID signer carry the amateur
        // address, and with no designator the heading is a bare VZCZC.
        c = parsed(api(*core, R"({"cmd":"compose_check","service":"amateur","template":"COMSPOT",)"
                               R"("procedure":"ACP127_PLAINDRESS","routing":"UHAAAA","to":"UHAAAA/TEST NET",)"
                               R"("area":"AREA 1","remarks":"TEST"})"));
        const std::string ap = str(c, "preview");
        CHECK(okv(c) && bl(c, "ready") && ap.rfind("VZCZC     UU\r", 0) == 0 && contains(ap, "\nDE TESTAM1 #") &&
              contains(ap, "FM TESTAM1\r") && contains(ap, "MSGID/COMSPOT/TESTAM1/") && !contains(ap, "STA-A") &&
              !contains(ap, "MARS"));
        // A MARS send carries MARS's: the station's call, and its table's words.
        c = parsed(api(*core, R"({"cmd":"compose_check","service":"mars","template":"COMSPOT",)"
                               R"("procedure":"ACP127_PLAINDRESS","routing":"UHAAAA","to":"UHAAAA/TEST NET",)"
                               R"("area":"AREA 1","remarks":"TEST"})"));
        const std::string mp = str(c, "preview");
        CHECK(okv(c) && bl(c, "ready") && contains(mp, "VZCZCMMM001") && contains(mp, "\nDE STA-A #") &&
              contains(mp, "FM MARS STATION STA-A\r") && contains(mp, "MSGID/COMSPOT/MARS STATION STA-A/"));

        // The frame's source is the service's address: the stored row, which the
        // airtime frame copies (core.cpp, the send).
        const std::string ida = core->submit("TEST-HM1", 'R', "FROM TESTAM1", &err, pna::SendOpts::in("amateur", "", "PLAIN"));
        CHECK(!ida.empty() && core->get(ida) && core->get(ida)->src == "TESTAM1" && core->get(ida)->world == "amateur");
        const std::string idm = core->submit("STA-B", 'R', "FROM STA-A", &err, pna::SendOpts::in("mars", "", "PLAIN"));
        CHECK(!idm.empty() && core->get(idm) && core->get(idm)->src == "STA-A");
        // An identity_set counts for the next send.
        write(gale / "amateur/own_address.txt", "TESTAM2\n");
        const std::string id2 = core->submit("TEST-HM1", 'R', "FROM TESTAM2", &err, pna::SendOpts::in("amateur", "", "PLAIN"));
        CHECK(!id2.empty() && core->get(id2) && core->get(id2)->src == "TESTAM2");
        for (const std::string& id : {ida, idm, id2}) core->cancel(id, &err);

        // ---- one keypair, one call (docs/api.md, Services, "One keypair, one call") --
        // STA-A's keypair names STA-A; its amateur address is TESTAM1.
        write(gale / "amateur/own_address.txt", "TESTAM1\n");
        auto me = std::make_shared<pna::station::Identity>();
        CHECK(pna::station::make_identity("STA-A", static_cast<int64_t>(std::time(nullptr)), *me, &err));
        core->set_identity(me, (s.dir / "sta-a.id").string());
        auto on_message = [&](const std::string& id, const std::string& text) {
            for (auto& ev : core->events(0, 100000))
                if (ev.msg_id == id && ev.text == text) return true;
            return false;
        };
        const std::string comspot = R"("template":"COMSPOT","procedure":"ACP127_PLAINDRESS","routing":"UHAAAA",)"
                                    R"("to":"UHAAAA/TEST NET","area":"AREA 1","remarks":"TEST")";
        const std::string why_am = "the amateur service's address TESTAM1 is not this station's keypair STA-A";
        // An amateur COMSPOT goes unsigned, and says why, on the reply and the message.
        c = parsed(api(*core, R"({"cmd":"compose_send","service":"amateur","to_station":"TEST-HM1",)" + comspot + "}"));
        CHECK(okv(c) && c.get("signed") && !bl(c, "signed") && str(c, "unsigned_why") == why_am + ": sent unsigned");
        CHECK(!contains(str(c, "message"), "[SIG:") && contains(str(c, "message"), "\nDE TESTAM1 "));
        CHECK(on_message(str(c, "id"), why_am + ": sent unsigned"));
        core->cancel(str(c, "id"), &err);
        // A MARS one is signed by the keypair, and carries no unsigned_why.
        c = parsed(api(*core, R"({"cmd":"compose_send","service":"mars","to_station":"STA-B",)" + comspot + "}"));
        CHECK(okv(c) && bl(c, "signed") && !c.get("unsigned_why") && contains(str(c, "message"), "[SIG:STA-A:"));
        core->cancel(str(c, "id"), &err);
        // sign N and PLAIN stay as they were: unsigned, with no unsigned_why.
        c = parsed(api(*core, R"({"cmd":"compose_send","service":"amateur","to_station":"TEST-HM1","sign":"N",)" +
                                  comspot + "}"));
        CHECK(okv(c) && !bl(c, "signed") && !c.get("unsigned_why"));
        core->cancel(str(c, "id"), &err);
        c = parsed(api(*core, R"({"cmd":"compose_send","service":"amateur","template":"PLAIN","procedure":"PLAIN",)"
                               R"("to_station":"TEST-HM1","text":"HELLO"})"));
        CHECK(okv(c) && !bl(c, "signed") && !c.get("unsigned_why"));
        core->cancel(str(c, "id"), &err);

        // The keypair's documents are refused in amateur, and nothing is queued.
        const std::string refusal = "refused: " + why_am + "; per-service keys are not built yet";
        const int before = core->status().counts.queued;
        for (const std::string line :
             {R"({"cmd":"card_send","service":"amateur","to":"TEST-HM1"})",
              R"({"cmd":"bundle_send","service":"amateur","to":"TEST-HM1"})",
              R"({"cmd":"tape_seal","service":"amateur","to":"TEST-HM1","tape":"X"})",
              R"({"cmd":"net_tape","service":"amateur","to":"TEST-HM1"})",
              R"({"cmd":"parts_request","service":"amateur","id":"X"})",
              R"({"cmd":"parts_resend","service":"amateur","id":"X"})",
              R"({"cmd":"parts_queue_send","service":"amateur"})"}) {
            c = parsed(api(*core, line));
            CHECK(!okv(c) && str(c, "error") == refusal);
            if (str(c, "error") != refusal) std::cerr << "  " << line << ": " << str(c, "error") << "\n";
        }
        CHECK(core->status().counts.queued == before);
        // With no service named, the service is the station's (send_block): refused the same.
        CHECK(okv(parsed(api(*core, R"({"cmd":"book_put","name":"HAM ONE","call":"TEST-HM1","service":"amateur"})"))));
        c = parsed(api(*core, R"({"cmd":"card_send","to":"TEST-HM1"})"));
        CHECK(!okv(c) && str(c, "error") == refusal);
        CHECK(core->status().counts.queued == before);
        // card_send in MARS works: DE STA-A, FM with the table's prefix.
        c = parsed(api(*core, R"({"cmd":"card_send","service":"mars","to":"STA-B"})"));
        if (auto m = core->get(str(c, "id"))) {
            CHECK(m->src == "STA-A" && contains(m->body, "\nDE STA-A ") && contains(m->body, "FM MARS STATION STA-A\r"));
            core->cancel(m->id, &err);
        } else {
            CHECK(false);
        }
        // A card whose fingerprint reads as a number and a unit ("3MC4") still
        // goes: the FP line is not text (phoenix_nest_mars#9, 1 card in ~700).
        // The same line outside a card is still refused.
        const std::string fp_send = R"({"cmd":"compose_send","service":"mars","to_station":"STA-B",)"
                                    R"("template":"FREE_FORM","procedure":"ACP127_PLAINDRESS","prec":"R",)"
                                    R"("routing":"STA-B","to":"STA-B","text":")";
        c = parsed(api(*core, fp_send + R"(PNA STATION CARD 1\nSTATION STA-A\nFP 3MC4 ABCD EFGH JKLM\nEND\n"})"));
        CHECK(okv(c));
        if (okv(c)) core->cancel(str(c, "id"), &err);
        const std::string bare_fp = api(*core, fp_send + R"(FP 3MC4 ABCD EFGH JKLM"})");
        CHECK(!okv(parsed(bare_fp)) && contains(bare_fp, "Text looks like it holds a frequency."));
        // A startup bundle names its signer's fingerprint on its SIGNER line,
        // and a later part can carry the card's FP line without the card head:
        // both go. A SIGNER line outside a bundle is still refused.
        c = parsed(api(*core, fp_send + R"(PNA STARTUP BUNDLE 1\nBY STA-A\nSIGNER STA-A 3MC4 ABCD EFGH JKLM\nEND BUNDLE\n"})"));
        CHECK(okv(c));
        if (okv(c)) core->cancel(str(c, "id"), &err);
        c = parsed(api(*core, fp_send + R"(PART 2 OF 2 PNA BUNDLE ABCD2345\nSELF 0123\nFP 3MC4 ABCD EFGH JKLM\nEND\nEND BUNDLE\nEND PART 2 OF 2\n"})"));
        CHECK(okv(c));
        if (okv(c)) core->cancel(str(c, "id"), &err);
        const std::string bare_signer = api(*core, fp_send + R"(SIGNER STA-A 3MC4 ABCD EFGH JKLM"})");
        CHECK(!okv(parsed(bare_signer)) && contains(bare_signer, "Text looks like it holds a frequency."));
        const std::string after_bundle =
            api(*core, fp_send + R"(PNA STARTUP BUNDLE 1\nEND BUNDLE\nSIGNER STA-A 3MC4 ABCD EFGH JKLM"})");
        CHECK(!okv(parsed(after_bundle)) && contains(after_bundle, "Text looks like it holds a frequency."));
        // A member handout sent as a message (handout_import takes one by id)
        // names its keymasters and members by fingerprint: those lines go. The
        // same lines outside a handout are still refused.
        c = parsed(api(*core, fp_send + R"(PNA MEMBER HANDOUT 1\nNET PRACTICE NET\nFOR STA-B\nBY STA-A\n)"
                                        R"(KEYMASTER STA-A 3MC4 ABCD EFGH JKLM\nMEMBER STA-B 47HZ ABCD EFGH JKLM\nEND HANDOUT\n"})"));
        CHECK(okv(c));
        if (okv(c)) core->cancel(str(c, "id"), &err);
        for (const char* line : {"KEYMASTER STA-A 3MC4 ABCD EFGH JKLM", "MEMBER STA-B 47HZ ABCD EFGH JKLM"}) {
            const std::string bare = api(*core, fp_send + line + R"("})");
            CHECK(!okv(parsed(bare)) && contains(bare, "Text looks like it holds a frequency."));
        }
        const std::string after_handout = api(
            *core, fp_send + R"(PNA MEMBER HANDOUT 1\nEND HANDOUT\nKEYMASTER STA-A 3MC4 ABCD EFGH JKLM"})");
        CHECK(!okv(parsed(after_handout)) && contains(after_handout, "Text looks like it holds a frequency."));
        // Where the amateur address is the keypair's call, amateur stays signed.
        write(gale / "amateur/own_address.txt", "STA-A\n");
        c = parsed(api(*core, R"({"cmd":"compose_send","service":"amateur","to_station":"TEST-HM1",)" + comspot + "}"));
        CHECK(okv(c) && bl(c, "signed") && !c.get("unsigned_why") && contains(str(c, "message"), "[SIG:STA-A:"));
        core->cancel(str(c, "id"), &err);
        c = parsed(api(*core, R"({"cmd":"card_send","service":"amateur","to":"TEST-HM1"})"));
        CHECK(okv(c));
        if (okv(c)) core->cancel(str(c, "id"), &err);
        write(gale / "amateur/own_address.txt", "TESTAM1\n");
        core->set_identity(nullptr, "");
        // An ACP 126 call-up in a service: DE is that service's address.
        const std::string hn = ops->net_open("HAM NET", {"TEST-HM1"}, false, "", "", &err);
        CHECK(!hn.empty());
        c = parsed(api(*core, R"({"cmd":"net_callup","service":"amateur"})"));
        CHECK(okv(c) && contains(str(c, "message"), "TEST-HM1 DE TESTAM1 NR "));
        if (okv(c)) core->cancel(str(c, "id"), &err);
        // With no address of its own, the call-up is refused too.
        fs::remove(gale / "amateur/own_address.txt");
        c = parsed(api(*core, R"({"cmd":"net_callup","service":"amateur"})"));
        CHECK(!okv(c) && str(c, "error") == no_file);
        CHECK(ops->net_close(hn, &err));
        // The amateur file goes again: the identity section below checks it is untouched.
        fs::remove(gale / "amateur/own_address.txt");
    }

    // ---- book, channels and the route function ---------------------------------
    CHECK(okv(parsed(api(*core, R"({"cmd":"book_put","name":"DRILL ONE","call":"TEST-DR1","service":"drill"})"))));
    CHECK(okv(parsed(api(*core, R"({"cmd":"book_put","name":"HAM ONE","call":"TEST-HM1","service":"amateur"})"))));
    v = parsed(api(*core, R"({"cmd":"book_put","name":"NOBODY","call":"TEST-NB1","service":"nosuch"})"));
    CHECK(!okv(v) && contains(str(v, "error"), "no table for service `nosuch`"));
    // Every call refuses a service with no table, the reads too: never read as MARS.
    for (const char* line : {R"({"cmd":"word_feed","service":"nosuch"})", R"({"cmd":"identity_get","world":"nosuch"})",
                             R"({"cmd":"channels_list","service":"nosuch"})"}) {
        v = parsed(api(*core, line));
        CHECK(!okv(v) && contains(str(v, "error"), "no table for service `nosuch`"));
    }
    v = parsed(api(*core, R"({"cmd":"channel_put","name":"DR1","service":"drill","label":"DRILL-1"})"));
    CHECK(okv(v) && str(v, "service") == "drill");
    v = parsed(api(*core, R"({"cmd":"channels_list"})"));
    {
        bool found = false;
        for (auto& c : v.get("channels")->arr) found = found || (str(c, "name") == "DR1" && str(c, "service") == "drill");
        CHECK(found);
    }
    std::string err;
    const std::string sent = core->submit("TEST-DR1", 'R', "A DRILL MESSAGE", &err, pna::SendOpts::in("drill", "", "PLAIN"));
    CHECK(!sent.empty() && core->get(sent) && core->get(sent)->world == "drill");
    CHECK(core->submit("TEST-HM1", 'R', "ACROSS", &err, pna::SendOpts::in("drill", "", "PLAIN")).empty() &&
          contains(err, "crossing") && contains(err, "drill") && contains(err, "amateur"));
    CHECK(core->submit("TEST-DR1", 'R', "ACROSS", &err, pna::SendOpts::in("mars")).empty() && contains(err, "crossing"));
    CHECK(core->submit("TEST-DR1", 'R', "ON ITS CHANNEL", &err, pna::SendOpts::in("drill", "DR1", "PLAIN")).size() > 0);
    // Its formats are not its table's list: every plain format goes, and a
    // format enciphered by definition does not, its cipher lock being plaintext.
    CHECK(!core->submit("TEST-DR1", 'R', "X", &err, pna::SendOpts::in("drill", "", "ACP127_PLAINDRESS")).empty());
    {
        pna::SendOpts cod = pna::SendOpts::in("drill", "", "ACP127_CODRESS");
        cod.enciphered = false;
        CHECK(core->submit("TEST-DR1", 'R', "X", &err, cod).empty() &&
              contains(err, "ACP127_CODRESS is enciphered by definition; the drill service is locked to plaintext"));
    }
    // No automatic mode: its table lists none.
    CHECK(contains(core->auto_refusal("TEST-DR1", "drill", "routing"), "allows no automatic mode routing"));

    // ---- turned off and on: from what the core works, never from its records ---
    v = parsed(api(*core, R"({"cmd":"settings_set","key":"services","value":"amateur mars"})"));
    CHECK(okv(v) && names(v, "turned_off", "drill") && !names(v, "services", "drill"));
    CHECK(!core->service_on("drill"));
    CHECK(core->submit("TEST-DR1", 'R', "WHILE OFF", &err, pna::SendOpts::in("drill", "", "PLAIN")).empty() &&
          contains(err, "the drill service is off on this station"));
    v = parsed(api(*core, R"({"cmd":"services_list"})"));
    CHECK(entry(v, "drill") && !bl(*entry(v, "drill"), "worked") && bl(*entry(v, "drill"), "can_turn_on"));
    CHECK(!names(v, "worked", "drill") && ops->book_get("DRILL ONE"));
    v = parsed(api(*core, R"({"cmd":"settings_set","key":"services","value":"amateur drill mars"})"));
    CHECK(okv(v) && names(v, "turned_on", "drill"));
    CHECK(!core->submit("TEST-DR1", 'R', "ON AGAIN", &err, pna::SendOpts::in("drill", "", "PLAIN")).empty());
    // A table not worked can never be turned on.
    v = parsed(api(*core, R"({"cmd":"settings_set","key":"services","value":"spare"})"));
    CHECK(!okv(v) && contains(str(v, "error"), "cannot be turned on") && core->service_on("drill"));

    // ---- its identity, from its table's identity file ------------------------------
    v = parsed(api(*core, R"({"cmd":"identity_set","service":"drill","addresses":"testdr0"})"));
    CHECK(okv(v) && str(v, "service") == "drill" && !bl(v, "listen_only"));
    CHECK(slurp(gale / "drill/own_address.txt").find("\nTESTDR0\n") != std::string::npos);
    CHECK(!fs::exists(gale / "amateur/own_address.txt"));  // the amateur file is untouched
    v = parsed(api(*core, R"({"cmd":"identity_get","service":"drill"})"));
    CHECK(okv(v) && bl(v, "file_found") && sub(v, "addresses").arr.size() == 1);
    // services_list: the file read, its calls listed, and no own_error.
    {
        const pna::JsonValue sl = parsed(api(*core, R"({"cmd":"services_list"})"));
        const pna::JsonValue* dr = entry(sl, "drill");
        CHECK(dr && bl(*dr, "identity_found") && sub(*dr, "addresses").arr.size() == 1);
        CHECK(dr && dr->get("own_error") && dr->get("own_error")->type == pna::JsonValue::Type::Null);
    }
    v = parsed(api(*core, R"({"cmd":"identity_get","service":"mars"})"));
    CHECK(!okv(v) && contains(str(v, "error"), "keys without a call of its own"));
    v = parsed(api(*core, R"({"cmd":"identity_get"})"));
    CHECK(okv(v) && v.get("identities") && v.get("identities")->arr.size() == 3);  // amateur, drill, spare
    // Three services name an identity file: identity_set needs its service.
    v = parsed(api(*core, R"({"cmd":"identity_set","addresses":"TESTX1"})"));
    CHECK(!okv(v) && contains(str(v, "error"), "name the service"));

    // ---- its words, in its own log (data.word_log), never another's ---------------
    {
        const double now = static_cast<double>(std::time(nullptr));
        char line[256];
        std::snprintf(line, sizeof line,
                      R"({"unix":%.1f,"khz":7102.5,"sinad":9.0,"type":"TO","chars":"TES","word":"0x123456"})"
                      "\n"
                      R"({"unix":%.1f,"khz":7102.5,"sinad":9.0,"type":"TIS","chars":"TEST-DR9","word":"0x654321"})"
                      "\n",
                      now - 5, now - 4.5);
        write(gale / "drill/words/words-20991231.jsonl", line);
        raw = api(*core, R"({"cmd":"word_feed","service":"drill"})");
        v = parsed(raw);
        CHECK(okv(v) && bl(v, "available") && str(v, "service") == "drill" && str(v, "world") == "drill" && no_freq(raw));
        CHECK(sub(v, "transmissions").arr.size() == 1 &&
              str(sub(v, "transmissions").arr[0], "service") == "drill" &&
              // Labels only: the core's plan holds no dial, so a dial the scanner's plan
              // doesn't name is "unlisted", never a frequency.
              str(sub(v, "transmissions").arr[0], "channel") == "unlisted");
        v = parsed(api(*core, R"({"cmd":"word_feed","service":"amateur"})"));
        CHECK(okv(v) && !bl(v, "available"));  // the amateur log is its own, and there is none
        // The service's own call is known to be of that service.
        CHECK(core->call_service("TESTDR0") == "drill" && core->call_service("TESTZZ9").empty());
    }

    // ---- the scan, through the station controller ----------------------------------
    std::vector<std::string> on_held = {"amateur", "drill", "mars"};
    FakeSocket ctl((s.dir / "ctl.sock").string(), [&](const std::string& line) -> std::string {
        pna::JsonValue q;
        if (!pna::parse_json(line, q) || !q.is_object()) return R"({"ok":false,"reason":"not JSON"})";
        const std::string cmd = str(q, "cmd");
        if (cmd == "scan_status") {
            std::string svcs;
            for (const char* n : {"amateur", "drill", "mars"}) {
                bool on = std::find(on_held.begin(), on_held.end(), n) != on_held.end();
                svcs += std::string(svcs.empty() ? "" : ",") + "\"" + n + "\":{\"worked\":true,\"on\":" +
                        (on ? "true" : "false") + ",\"scanned\":" + (on ? "true" : "false") + ",\"why\":\"\"}";
            }
            return R"({"ok":true,"receivers":[{"radio":"rsp2","driver":"ale-scan","reachable":true,"why":"",)"
                   R"("services":["drill"],"scanner":{"state":"scan","plan":"merged","windows":2,"window":1,)"
                   R"("channel_labels":["DRILL-1"],"channel_count":1,"channel_worlds":["drill"],"world":"both",)"
                   R"("trim_available":true,"trim_active":false}}],"services":{)" + svcs + "}}";
        }
        if (cmd == "services_on") {
            on_held.clear();
            for (auto& e : q.get("on")->arr) on_held.push_back(e.s);
            return R"({"ok":true,"on":[],"scanned":[],"radio":"rsp2","plan":"merged","why":""})";
        }
        if (cmd == "scan_hold") return R"({"ok":true,"radio":"rsp2","order":"hold","window":1,"seconds":600})";
        if (cmd == "scan_release") return R"({"ok":true,"released":["rsp2"]})";
        if (cmd == "scan_record") return R"({"ok":true,"radio":"rsp2","order":"record","channel":"DR1","seconds":30})";
        if (cmd == "scan_trim")
            return str(q, "service") == "mars" ? std::string(R"({"ok":false,"reason":"service mars has no trim"})")
                                               : std::string(R"({"ok":true,"radio":"rsp2","service":"drill","trim_active":true})");
        if (cmd == "scan_identity") return R"({"ok":true,"radio":"rsp2","service":"drill","own":["TESTDR0"],"listen_only":false,"own_error":null})";
        return R"({"ok":false,"reason":"unknown request"})";
    });
    link = std::make_shared<pna::LinkMonitor>((s.dir / "ctl.sock").string(), 60000, true);
    link->poll_once();
    core->set_link_monitor(link);
    CHECK(link->state().reachable && link->state().plan == "merged" && link->state().radio == "rsp2");

    // The services worked go down whole, on every change.
    v = parsed(api(*core, R"({"cmd":"settings_set","key":"services","value":"amateur mars"})"));
    CHECK(okv(v) && str(v, "controller") == "told" && (on_held == std::vector<std::string>{"amateur", "mars"}));
    v = parsed(api(*core, R"({"cmd":"settings_set","key":"services","value":"amateur drill mars"})"));
    CHECK(okv(v) && str(v, "controller") == "told" && on_held.size() == 3);

    // The scanner's status, with the retired world fields gone and no dial.
    raw = api(*core, R"({"cmd":"scanner_status"})");
    v = parsed(raw);
    CHECK(okv(v) && str(v, "view") == "scanning" && no_freq(raw));
    CHECK(!sub(v, "scanner").get("world") && !sub(v, "scanner").get("channel_worlds") &&
          sub(v, "scanner").get("channel_services") && sub(v, "scanner").get("channel_services")->arr[0].s == "drill");

    // The orders, as the controller's requests.
    CHECK(okv(parsed(api(*core, R"({"cmd":"scanner_hold","window":"1","seconds":"60"})"))));
    CHECK(okv(parsed(api(*core, R"({"cmd":"scanner_release"})"))));
    CHECK(okv(parsed(api(*core, R"({"cmd":"scanner_record","channel":"DR1","seconds":"30"})"))));
    CHECK(okv(parsed(api(*core, R"({"cmd":"scanner_trim","on":"Y","service":"drill"})"))));
    v = parsed(api(*core, R"({"cmd":"scanner_trim","on":"Y","service":"mars"})"));
    CHECK(!okv(v) && str(v, "error") == "service mars has no trim");
    // Two services worked have a trim rule (amateur and drill): name one.
    v = parsed(api(*core, R"({"cmd":"scanner_trim","on":"Y"})"));
    CHECK(!okv(v) && contains(str(v, "error"), "name the service to trim"));
    v = parsed(api(*core, R"({"cmd":"scanner_plan","name":"night.plan"})"));
    CHECK(!okv(v) && str(v, "error") == "the scan plan comes from the service tables");
    v = parsed(api(*core, R"({"cmd":"identity_set","service":"drill","addresses":"TESTDR0"})"));
    CHECK(okv(v) && bl(v, "scanner_reloaded") && sub(v, "scanner_own").arr.size() == 1);
    {
        std::vector<std::string> seen;
        for (auto& l : ctl.lines()) {
            pna::JsonValue q;
            if (pna::parse_json(l, q) && q.is_object() && str(q, "cmd") != "scan_status") seen.push_back(l);
        }
        CHECK(seen.size() == 8);
        if (seen.size() == 8) {
            CHECK(contains(seen[0], "\"cmd\":\"services_on\"") && contains(seen[0], "[\"amateur\",\"mars\"]"));
            CHECK(contains(seen[2], "\"cmd\":\"scan_hold\"") && contains(seen[2], "\"plan\":\"merged\"") &&
                  contains(seen[2], "\"window\":1") && contains(seen[2], "\"seconds\":60"));
            CHECK(seen[3] == R"({"cmd":"scan_release"})");
            CHECK(contains(seen[4], "\"cmd\":\"scan_record\"") && contains(seen[4], "\"channel\":\"DR1\"") &&
                  contains(seen[4], "\"service\":\"drill\""));
            CHECK(contains(seen[5], "\"cmd\":\"scan_trim\"") && contains(seen[5], "\"service\":\"drill\"") &&
                  contains(seen[5], "\"on\":true"));
            CHECK(contains(seen[6], "\"cmd\":\"scan_trim\"") && contains(seen[6], "\"service\":\"mars\""));
            CHECK(seen[7] == R"({"cmd":"scan_identity","service":"drill"})");
        }
        bool identity = false;
        for (auto& l : ctl.lines()) identity = identity || contains(l, R"({"cmd":"scan_identity","service":"drill"})");
        CHECK(identity);
        for (auto& l : ctl.lines()) CHECK(no_freq(l) && !contains(l, "reload-identity"));
    }

    return check::report("test_services_s2");
}
