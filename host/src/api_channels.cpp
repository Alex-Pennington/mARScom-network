// The channel plan's calls beside the station controller's channel table of
// record (api_channels.h).
#include "api_channels.h"

#include "ale_host.h"
#include "channels.h"
#include "frame.h"
#include "frequency_text.h"
#include "gale_key.h"
#include "json.h"
#include "services.h"

#include <algorithm>
#include <cctype>
#include <set>

namespace pna {

namespace {

std::string err_reply(const std::string& why) {
    JsonWriter w;
    w.begin_object().field("ok", false).field("error", why).end_object();
    return w.str();
}

std::string ok_reply() {
    JsonWriter w;
    w.begin_object().field("ok", true).end_object();
    return w.str();
}

void strings(JsonWriter& w, const std::string& key, const std::vector<std::string>& v) {
    w.begin_array(key);
    for (auto& s : v) w.field("", s);
    w.end_array();
}

// ---- The channel table of record (docs/api.md; greybeard-ale
// docs/station-controller.md, "The view and the reload"). Network
// management: the controller's table by label, service and mode. Nothing of
// its reply is stored, and no dial is read from it.

constexpr int kChannelsAskMs = 1000;     // `channels`, read only
constexpr int kChannelsReloadMs = 10000;  // `channels_reload`, which rebuilds the scan set before it answers
constexpr const char* kSourceRecord = "table of record";
constexpr const char* kNoController = "no station controller is set up for this station (controller-socket)";

std::string upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string trimmed(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::string text_in(const JsonValue& v, const std::string& k, bool* present = nullptr) {
    const JsonValue* x = v.is_object() ? v.get(k) : nullptr;
    const bool is = x && x->type == JsonValue::Type::String;
    if (present) *present = is;
    return is ? x->s : "";
}

// A port as the table gives it: 1 or 2, else 0 (not given).
int port_in(const JsonValue& v, const std::string& k) {
    const JsonValue* x = v.is_object() ? v.get(k) : nullptr;
    if (!x || x->type != JsonValue::Type::Number) return 0;
    return x->n == 1 ? 1 : x->n == 2 ? 2 : 0;
}

// Text from the controller for a reply: never a frequency.
std::string shown(const std::string& s) { return printable(no_frequency(s)); }

// A time as the controller writes it (2026-11-29T15:00:00.000Z): digits and
// - : . T Z only, else "". Never read as a frequency, never anything else.
std::string time_text(const std::string& s) {
    if (s.empty() || s.size() > 40) return "";
    for (char c : s)
        if (!std::isdigit(static_cast<unsigned char>(c)) && c != '-' && c != ':' && c != '.' && c != 'T' && c != 'Z')
            return "";
    return s;
}

// The plan file keeps a channel's source in capitals; the reply gives the
// table of record's as the API writes it.
bool from_record(const std::string& source) { return upper(source) == upper(kSourceRecord); }
std::string source_text(const std::string& source) { return from_record(source) ? kSourceRecord : source; }

struct RecordRow {
    std::string label;    // as the table gives it
    std::string service;  // lower case
    std::string mode;     // for display only
    bool has_mode = false;
    std::string use;      // "" when the row has none
    bool has_use = false;
    int ant_rx = 0, ant_tx = 0;  // 0: the row has none
    std::string designator() const { return upper(label); }
};

struct ChannelRecord {
    std::string state;  // "table of record", "none" or "not answering"
    std::string why, loaded_at, from;
    int count = 0;
    std::vector<std::pair<std::string, std::string>> refused;  // file, why
    std::vector<RecordRow> rows;
    // The row of the table for a designator in a service, or nullptr.
    const RecordRow* find(const std::string& name, const std::string& service) const {
        if (service.empty()) return nullptr;
        for (auto& r : rows)
            if (r.service == service && r.designator() == name) return &r;
        return nullptr;
    }
};

std::vector<std::pair<std::string, std::string>> refused_in(const JsonValue& body) {
    std::vector<std::pair<std::string, std::string>> out;
    const JsonValue* rf = body.get("refused");
    if (rf && rf->is_array())
        for (auto& e : rf->arr) out.emplace_back(shown(text_in(e, "file")), shown(text_in(e, "why")));
    return out;
}

// The controller's rows, by label, service and mode. Any dial_hz is never read.
std::vector<RecordRow> rows_in(const JsonValue& body) {
    std::vector<RecordRow> out;
    const JsonValue* ch = body.get("channels");
    if (!ch || !ch->is_array()) return out;
    for (auto& e : ch->arr) {
        RecordRow r;
        r.label = trimmed(text_in(e, "label"));
        r.service = trimmed(text_in(e, "service"));
        for (auto& c : r.service) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (r.label.empty() || r.service.empty()) continue;
        r.mode = shown(trimmed(text_in(e, "mode", &r.has_mode)));
        r.use = trimmed(text_in(e, "use", &r.has_use));
        if (no_frequency(r.use) != r.use) r.use.clear();  // the controller's text: no_frequency's rule
        r.ant_rx = port_in(e, "ant_rx");
        r.ant_tx = port_in(e, "ant_tx");
        out.push_back(r);
    }
    return out;
}

// The tuner port the controller takes from a row: 1 when the row names none.
int keyed_port(int given) { return given ? given : 1; }

// A channel's tuner ports for a reply: its row of the table of record, else null
// (not known). The plan's stored ports are never given.
void write_ports(JsonWriter& w, const RecordRow* r) {
    if (r) {
        w.field("ant_rx", keyed_port(r->ant_rx)).field("ant_tx", keyed_port(r->ant_tx));
    } else {
        w.field_null("ant_rx");
        w.field_null("ant_tx");
    }
}

ChannelRecord read_record(GaleKey* gk) {
    ChannelRecord rec;
    if (!gk) {
        rec.state = "none";
        rec.why = kNoController;
        return rec;
    }
    GaleKeyReply r = gk->ask_within("{\"cmd\":\"channels\"}", kChannelsAskMs);
    if (!r.answered) {
        rec.state = "not answering";
        rec.why = "the station controller isn't answering: " + shown(r.reason);
        return rec;
    }
    if (!r.ok) {
        std::string why = text_in(r.body, "reason");
        if (why.empty()) why = text_in(r.body, "error");
        rec.state = "not answering";
        rec.why = "the station controller: " + (why.empty() ? std::string("it refused channels") : shown(why));
        return rec;
    }
    if (text_in(r.body, "record") != kSourceRecord) {
        rec.state = "none";
        rec.why = shown(text_in(r.body, "why"));
        if (rec.why.empty()) rec.why = "the station controller has no channel table of record";
        return rec;
    }
    rec.state = kSourceRecord;
    rec.loaded_at = time_text(text_in(r.body, "loaded_at"));
    rec.from = shown(text_in(r.body, "from"));
    rec.refused = refused_in(r.body);
    rec.rows = rows_in(r.body);
    rec.count = static_cast<int>(rec.rows.size());
    return rec;
}

// A table row's name on the screen: its designator, else its label as given
// (never one shaped like a frequency).
std::string row_name(const RecordRow& r) {
    if (valid_designator(r.designator())) return r.designator();
    if (no_frequency(r.label) != r.label)  // the controller's text: no_frequency's rule
        return "(a label shaped like a frequency; not shown)";
    return printable(r.label);
}

// How many rows of the table carry each designator.
std::map<std::string, int> designator_count(const ChannelRecord& rec) {
    std::map<std::string, int> n;
    for (auto& r : rec.rows) ++n[r.designator()];
    return n;
}

// Why the reload would not put a row in the plan ("" when it would).
std::string not_loadable_why(AleHost& plan, const RecordRow& r, const std::map<std::string, int>& counts) {
    if (!valid_designator(r.designator())) return "not a designator";
    if (!plan.services() || !plan.services()->valid(r.service)) return "no table for its service";
    auto it = counts.find(r.designator());
    if (it != counts.end() && it->second > 1) return "the table holds the designator twice";
    return "";
}

void write_refused(JsonWriter& w, const std::vector<std::pair<std::string, std::string>>& refused) {
    w.begin_array("refused");
    for (auto& f : refused) w.begin_object().field("file", f.first).field("why", f.second).end_object();
    w.end_array();
}

std::string channels_list_reply(AleHost& plan, ChannelPlan& channels, GaleKey* gk, bool full) {
    const ChannelRecord rec = read_record(gk);
    const auto counts = designator_count(rec);
    auto list = channels.list();
    std::set<std::pair<std::string, std::string>> held;  // (designator, service) the plan holds
    JsonWriter w;
    w.begin_object().field("ok", true).begin_array("channels");
    for (auto& c : list) {
        // The channel's service as the plan holds it (docs/api.md, Services),
        // never mapped here; `world` carries the same value for one release.
        held.insert({c.name, c.world});
        const RecordRow* r = rec.find(c.name, c.world);
        w.begin_object()
            .field("name", c.name)
            .field("service", c.world)
            .field("world", c.world)
            .field("label", c.label)
            .field("use", c.use)
            .field("source", source_text(c.source));
        write_ports(w, r);
        // The table's mode, for the screen only: the plan holds none.
        if (r && r->has_mode) w.field("mode", r->mode);
        else w.field_null("mode");
        w.field("in_record", r != nullptr).field("held", true).end_object();
    }
    for (auto& r : rec.rows) {
        if (held.count({r.designator(), r.service})) continue;
        w.begin_object()
            .field("name", row_name(r))
            .field("label", "")
            .field("service", r.service)
            .field("world", r.service)
            .field("use", r.use)
            .field("source", kSourceRecord);
        write_ports(w, &r);
        if (r.has_mode) w.field("mode", r.mode);
        else w.field_null("mode");
        w.field("in_record", true).field("held", false).field("loadable", not_loadable_why(plan, r, counts).empty());
        w.end_object();
    }
    w.end_array();
    w.begin_object("record").field("state", rec.state);
    if (rec.state == kSourceRecord) {
        w.field("loaded_at", rec.loaded_at).field("from", rec.from).field("count", rec.count);
        write_refused(w, rec.refused);
    } else {
        w.field("why", rec.why);
    }
    w.end_object();
    // channels_get_full retires: for one release it answers as channels_list does.
    if (full) w.field("note", "frequencies and modes are the station controller's channel table");
    w.end_object();
    return w.str();
}

std::string channels_reload_reply(AleHost& plan, ChannelPlan& channels, GaleKey* gk) {
    if (!gk && !plan.reload_plan_without_controller()) return err_reply(std::string(kNoController) + ": nothing reloaded");
    if (!gk) {
        // No controller (a box with no core never has one): the plan is read
        // again from its own file, the one the plan keeps beside the database.
        std::string e;
        if (!channels.load(&e)) {
            plan.note("channels reload: the channel plan: " + e);
            return err_reply("the channel plan isn't read: " + e);
        }
        plan.note("channels reloaded from the plan file: " + std::to_string(channels.size()) + " channel(s)");
        JsonWriter w;
        w.begin_object().field("ok", true).field("source", "plan file").field("channels", static_cast<int>(channels.size()))
            .field("added", 0).field("replaced", 0).field("same", static_cast<int>(channels.size()));
        w.begin_array("moved").end_array();
        strings(w, "not_loadable", {});
        strings(w, "not_in_record", {});
        w.field_null("names_file").end_object();
        return w.str();
    }
    GaleKeyReply r = gk->ask_within("{\"cmd\":\"channels_reload\"}", kChannelsReloadMs);
    if (!r.answered) {
        plan.note("channels reload: the station controller isn't answering");
        return err_reply("the station controller isn't answering: nothing reloaded");
    }
    if (!r.ok) {
        std::string why = text_in(r.body, "reason");
        if (why.empty()) why = text_in(r.body, "error");
        why = why.empty() ? std::string("it refused the reload") : shown(why);
        plan.note("channels reload refused by the station controller: " + why);
        JsonWriter w;
        w.begin_object().field("ok", false).field("error", "the station controller: " + why);
        auto refused = refused_in(r.body);
        if (!refused.empty()) write_refused(w, refused);
        w.end_object();
        return w.str();
    }
    ChannelRecord rec;
    rec.rows = rows_in(r.body);
    const auto counts = designator_count(rec);
    int added = 0, replaced = 0, same = 0;
    struct Move { std::string name, from, to; };
    std::vector<Move> moved;
    std::vector<std::string> not_loadable, not_in_record;
    std::vector<Channel> puts;
    for (auto& row : rec.rows) {
        if (!not_loadable_why(plan, row, counts).empty()) {
            not_loadable.push_back(row_name(row) == row.designator() ? row.designator() : row_name(row));
            continue;
        }
        const std::string name = row.designator();
        auto old = channels.get(name);
        Channel c;
        c.name = name;
        c.world = row.service;
        // A label the plan holds is kept; a channel with none takes its designator when it fits.
        c.label = old && !old->label.empty() ? old->label : valid_channel_label(name) ? name : "";
        c.label_given = true;
        if (row.has_use) {
            c.use = upper(row.use);
            if (c.use.size() > 40) c.use.resize(40);
        } else {
            c.use = old ? old->use : "";
        }
        c.ant_rx = keyed_port(row.ant_rx);
        c.ant_tx = keyed_port(row.ant_tx);
        c.source = kSourceRecord;
        if (!old) {
            ++added;
            puts.push_back(c);
            continue;
        }
        if (!old->world.empty() && old->world != c.world) moved.push_back({name, old->world, c.world});
        if (old->world == c.world && old->label == c.label && old->use == c.use && old->ant_rx == c.ant_rx &&
            old->ant_tx == c.ant_tx && from_record(old->source)) {
            ++same;
            continue;
        }
        ++replaced;
        puts.push_back(c);
    }
    // Every other channel of the plan takes its row's ports, or 1: a stored port
    // the table does not give is not kept. Not counted as replaced.
    int ports_reset = 0;
    for (auto c : channels.list()) {
        if (c.world.empty() || std::any_of(puts.begin(), puts.end(), [&](const Channel& x) { return x.name == c.name; }))
            continue;
        const RecordRow* r = rec.find(c.name, c.world);
        const int rx = keyed_port(r ? r->ant_rx : 0), tx = keyed_port(r ? r->ant_tx : 0);
        if (c.ant_rx == rx && c.ant_tx == tx) continue;
        c.ant_rx = rx;
        c.ant_tx = tx;
        ++ports_reset;
        puts.push_back(c);
    }
    if (!puts.empty()) {
        std::vector<std::string> errors;
        if (!channels.put_all(puts, &errors) || !errors.empty()) {
            std::string e;
            for (auto& x : errors) e += (e.empty() ? "" : "; ") + x;
            plan.note("channels reload: the channel plan: " + e);
            return err_reply("the channel plan isn't written whole: " + e);
        }
    }
    // A table row the new table no longer holds is kept, and named.
    for (auto& c : channels.list())
        if (from_record(c.source) && !rec.find(c.name, c.world)) not_in_record.push_back(c.name);
    plan.note("channels reloaded from the table of record: " + std::to_string(added) + " added, " +
              std::to_string(replaced) + " replaced, " + std::to_string(same) + " same, " +
              std::to_string(moved.size()) + " moved, " + std::to_string(not_loadable.size()) + " not loadable, " +
              std::to_string(not_in_record.size()) + " no longer in the table, " + std::to_string(ports_reset) +
              " more with ports put back to the table's");
    JsonWriter w;
    w.begin_object().field("ok", true).field("added", added).field("replaced", replaced).field("same", same);
    w.begin_array("moved");
    for (auto& m : moved) w.begin_object().field("name", m.name).field("from", m.from).field("to", m.to).end_object();
    w.end_array();
    strings(w, "not_loadable", not_loadable);
    strings(w, "not_in_record", not_in_record);
    const JsonValue* nf = r.body.get("names_file");
    if (nf && nf->is_object()) {
        w.begin_object("names_file").field("written_at", time_text(text_in(*nf, "written_at")));
        for (const char* k : {"rows", "left_out"}) {
            const JsonValue* x = nf->get(k);
            if (x && x->type == JsonValue::Type::Number) w.field(k, static_cast<long long>(x->n));
        }
        w.end_object();
    } else {
        w.field_null("names_file");
        std::string why = shown(text_in(r.body, "names_why"));
        if (!why.empty()) w.field("names_why", why);
    }
    w.end_object();
    return w.str();
}

}  // namespace

std::optional<std::string> handle_channels(AleHost& plan, GaleKey* gk, const std::string& cmd,
                                           std::map<std::string, std::string>& req) {
    if (cmd != "channels_list" && cmd != "channels_get_full" && cmd != "channel_put" && cmd != "channel_remove" &&
        cmd != "channels_reload")
        return std::nullopt;
    ChannelPlan* ops = plan.channel_plan();
    if (!ops) return err_reply("this station has no book");
    std::string err;
    AleHost& core = plan;
    if (cmd == "channels_list" || cmd == "channels_get_full")
        return channels_list_reply(plan, *ops, gk, cmd == "channels_get_full");
    if (cmd == "channels_reload") return channels_reload_reply(plan, *ops, gk);
    if (cmd == "channel_put") {
        // One channel's label entry, by hand (docs/api.md, "Station files"). No
        // frequency and no mode: an older client's are ignored, with a note, for
        // one release, and nothing of them is read or stored.
        const bool has_use = req.count("use") > 0;
        Channel c;
        c.name = req["name"];
        for (auto& ch : c.name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        std::vector<std::string> ignored;
        for (const char* k : {"frequency", "unit", "mode"})
            if (req.count(k)) ignored.push_back(k);
        const bool dial_ignored = !ignored.empty();
        // Only the station's channel table sets the tuner ports: an older
        // client's or station tool's are ignored, with a note, never stored.
        const bool ports_ignored = req.count("ant_rx") || req.count("ant_tx");
        for (const char* k : {"ant_rx", "ant_tx"})
            if (req.count(k)) ignored.push_back(k);
        auto old = ops->get(c.name);
        // The channel's service and HFLink label. Left out, each keeps what
        // the channel had (a new channel must name its service); an empty
        // label clears it.
        if (req.count("world") || req.count("service")) {
            c.world = req["service"].empty() ? req["world"] : req["service"];
            for (auto& ch : c.world) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (!core.services() || !core.services()->valid(c.world)) return err_reply("service: " + no_table(c.world));
        }
        if (req.count("label")) {
            c.label = req["label"];
            for (auto& ch : c.label) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            if (!c.label.empty() && !valid_channel_label(c.label))
                return err_reply("label: the HFLink label, 1 to 16 letters, digits or - / . _, never a frequency");
            c.label_given = true;
        }
        c.use = req["use"];
        for (auto& ch : c.use) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        if (looks_like_frequency(c.use)) c.use.clear();
        c.source = "entered by hand";
        if (old && !has_use) c.use = old->use;
        if (c.world.empty() && old) c.world = old->world;  // a new channel names its service: no default
        const ChannelRecord rec = read_record(gk);
        // A channel of the table of record keeps the table's service (docs/api.md,
        // "The channel table of record"): the controller is asked only for a move.
        if (old && !old->world.empty() && c.world != old->world && rec.find(old->name, old->world))
            return err_reply("channel " + old->name + " is a channel of the table of record, in service " + old->world +
                             ": the table gives its service");
        if (!c.label_given) c.label = old ? old->label : "";
        c.label_given = true;
        // The ports follow the table. With none to read, the plan keeps what it
        // holds (1 for a new channel), and no reply gives it as the port.
        const RecordRow* row = rec.find(c.name, c.world);
        c.ant_rx = row ? keyed_port(row->ant_rx) : old ? old->ant_rx : 1;
        c.ant_tx = row ? keyed_port(row->ant_tx) : old ? old->ant_tx : 1;
        bool same = old && old->use == c.use && old->ant_rx == c.ant_rx && old->ant_tx == c.ant_tx &&
                    old->world == c.world && old->label == c.label;
        if (!same && !ops->put(c, &err)) return err_reply(err);
        auto now = ops->get(c.name);
        std::string result = same ? "same" : old ? "replaced" : "added";
        if (!same) core.note("channel " + c.name + " " + result + " by hand");
        JsonWriter w;
        w.begin_object()
            .field("ok", true)
            .field("name", now ? now->name : c.name)
            .field("result", result)
            .field("use", now ? now->use : c.use)
            .field("service", now ? now->world : c.world)
            .field("world", now ? now->world : c.world)
            .field("label", now ? now->label : c.label);
        write_ports(w, row);
        if (!ignored.empty()) {
            w.begin_array("ignored");
            for (auto& k : ignored) w.field("", k);
            std::string note;
            if (dial_ignored) note = "frequency and mode are the station controller's: not stored";
            if (ports_ignored)
                note += std::string(note.empty() ? "" : "; ") + "the station's channel table sets the tuner ports: not stored";
            w.end_array().field("note", note);
        }
        w.end_object();
        return w.str();
    }
    if (cmd == "channel_remove") {
        auto old = ops->get(req["name"]);
        if (!old) return err_reply("no such channel in the plan");
        // A channel of the table of record leaves the plan with the table.
        if (read_record(gk).find(old->name, old->world))
            return err_reply("channel " + old->name + " is a channel of the table of record: it leaves with the table");
        return ops->remove(old->name) ? ok_reply() : err_reply("no such channel in the plan");
    }
    return std::nullopt;
}

}  // namespace pna
