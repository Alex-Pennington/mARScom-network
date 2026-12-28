#include "services.h"

#include "json.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <strings.h>
#include <regex>
#include <set>
#include <sstream>
#include <sys/stat.h>

namespace pna {

namespace fs = std::filesystem;

namespace {

bool (*format_validator)(const std::string&) = nullptr;

// shown_service's names, from the tables last read.
std::mutex names_mu;
std::map<std::string, std::string> names;

// The column kinds of docs/services.md, "The columns".
// There is no sideband column: all digital traffic is USB, and a table that
// still carries radio.default_sideband is refused as an unknown key.
// OptStr: an optional column. A table may leave it out (read as ""); when it is
// there, it is a string. OptStrOrNull: the same, and it may be null.
enum class K { Bool, OptBool, Num, PosInt, Str, StrOrNull, StrList, Ranges, RangesOrNull, StationId, Formats, OptStr, OptStrOrNull, PayloadModes, VoiceModes };

struct Col {
    const char* key;
    K kind;
};

const std::vector<std::pair<const char*, std::vector<Col>>>& groups() {
    static const std::vector<std::pair<const char*, std::vector<Col>>> g = {
        {"radio",
         {{"bands_hz", K::RangesOrNull},
          {"data_segments_hz", K::RangesOrNull},
          {"auto_segments_hz", K::RangesOrNull},
          {"default_mode", K::Str},
          {"passband_hz", K::Num},
          {"waveforms", K::StrList},
          {"payload_modes", K::PayloadModes}, {"voice_modes", K::VoiceModes}}},
        {"keying",
         {{"station_id", K::StationId},
          {"identity_file", K::StrOrNull},
          {"call_pattern", K::StrOrNull},
          {"listen_only_without_call", K::Bool},
          {"step0_bench", K::OptBool}}},
        {"priority", {{"radio", K::Num}, {"operator", K::Num}, {"automatic", K::Num}}},
        {"messages",
         {{"formats", K::Formats},
          {"encryption", K::Bool},
          {"key_source", K::StrOrNull},
          {"acks", K::Str},
          {"automatic_modes", K::StrList},
          {"reference_old_s", K::PosInt},
          {"names_private", K::Bool},
          // The service's own identity on a composed message (docs/api.md,
          // compose_form, "Where the identity defaults come from"). Both optional.
          // originator_prefix: the plain-language words before this station's call
          // in the originator's designation, the FM line (ACP 127(G) Annex B,
          // format line 6, "Prosign FM; originator's designation"; para 133, FM
          // "Originator's sign"); the MSGID signer takes it too.
          // channel_designator: the three letters after VZCZC (ACP 127(G) para
          // 112.a, "Station and Channel Designator"; para 202.c.(1), the TI).
          {"originator_prefix", K::OptStr},
          {"channel_designator", K::OptStr},
          // The service's rules module (Apps, msg_form.h). Optional. null: ACP
          // as written. No column: the program's rules from before the column.
          {"module", K::OptStrOrNull}}},
        {"receive",
         {{"scan_plan", K::StrOrNull},
          {"schedule_source", K::StrOrNull},
          {"park_channel", K::StrOrNull},
          {"overflow_engine", K::Bool},
          {"trim", K::StrOrNull}}},
        {"data",
         {{"word_log", K::Str}, {"captures", K::Str}, {"spool", K::Str}, {"store", K::Str}, {"fallback", K::Str}}},
    };
    return g;
}

const std::vector<Col>& station_id_cols() {
    static const std::vector<Col> c = {{"interval_s", K::Num}, {"margin_s", K::Num}, {"form", K::Str},
                                       {"wpm", K::Num},        {"tone_hz", K::Num},  {"level_dbfs", K::Num},
                                       {"gap_s", K::Num},      {"counts", K::StrList}};
    return c;
}

bool is_str_list(const JsonValue& v) {
    if (!v.is_array()) return false;
    for (auto& e : v.arr)
        if (e.type != JsonValue::Type::String) return false;
    return true;
}

// Whole Hz, [low, high], low <= high, within HF (1.5 to 30 MHz).
bool is_ranges(const JsonValue& v) {
    if (!v.is_array()) return false;
    for (auto& r : v.arr) {
        if (!r.is_array() || r.arr.size() != 2) return false;
        for (auto& x : r.arr)
            if (x.type != JsonValue::Type::Number || x.n != std::floor(x.n) || x.n < 1500000 || x.n > 30000000)
                return false;
        if (r.arr[0].n > r.arr[1].n) return false;
    }
    return true;
}

bool check_cols(const JsonValue& obj, const std::vector<Col>& cols, const std::string& where, std::string* why);

// An unknown key as a refusal names it: itself when it is shaped like a column
// or a service name (so it can carry no value), else "(a key)".
std::string key_text(const std::string& k) {
    static const std::regex col("^[a-z][a-z_]{0,31}$");
    return valid_service_name(k) || std::regex_match(k, col) ? k : std::string("(a key)");
}

bool check_one(const JsonValue& v, K kind, const std::string& name, std::string* why) {
    bool ok = false;
    switch (kind) {
    case K::Bool:
    case K::OptBool: ok = v.type == JsonValue::Type::Bool; break;
    case K::Num: ok = v.type == JsonValue::Type::Number; break;
    case K::PosInt: ok = v.type == JsonValue::Type::Number && v.n == std::floor(v.n) && v.n > 0; break;
    case K::Str: ok = v.type == JsonValue::Type::String; break;
    case K::OptStrOrNull:
    case K::StrOrNull: ok = v.type == JsonValue::Type::String || v.type == JsonValue::Type::Null; break;
    case K::OptStr: ok = v.type == JsonValue::Type::String; break;
    case K::StrList: ok = is_str_list(v); break;
    case K::PayloadModes: {
        if (!is_str_list(v)) break;
        // Match the station controller's tools/services.py payload mode names.
        static const std::regex mode(
            "(?:75|150|300|600|1200|2400)[SL]|4800S|"
            "D(?:0[SML]|(?:[1-9]|1[0-3])[USML])|"
            "C(?:(?:3200|4800|6400|8000|9600)(?:US|VS|S|M|L|VL)|12800US)");
        std::set<std::string> seen;
        ok = std::all_of(v.arr.begin(), v.arr.end(), [&](const auto& item) {
            return std::regex_match(item.s, mode) && seen.insert(item.s).second;
        });
        break;
    }
    case K::VoiceModes: {
        if (!is_str_list(v)) break;
        static const std::set<std::string> supported{"codec2-700c", "melpe-600", "melpe-1200", "melpe-2400"};
        std::set<std::string> seen;
        ok = std::all_of(v.arr.begin(), v.arr.end(), [&](const auto& item) {
            return supported.count(item.s) && seen.insert(item.s).second;
        });
        break;
    }
    case K::Ranges: ok = is_ranges(v); break;
    case K::RangesOrNull: ok = v.type == JsonValue::Type::Null || is_ranges(v); break;
    case K::Formats:
        if (!is_str_list(v)) break;
        for (const auto& item : v.arr)
            if (format_validator && !format_validator(item.s)) {
                if (why) *why = name + " contains an unknown format id";
                return false;
            }
        return true;
    case K::StationId:
        if (v.type == JsonValue::Type::Null) return true;
        if (!v.is_object()) break;
        return check_cols(v, station_id_cols(), name, why);
    }
    if (!ok && why) *why = name + " is not of its type";
    return ok;
}

bool check_cols(const JsonValue& obj, const std::vector<Col>& cols, const std::string& where, std::string* why) {
    std::set<std::string> known;
    for (auto& c : cols) {
        known.insert(c.key);
        const JsonValue* v = obj.get(c.key);
        const std::string name = where + "." + c.key;
        if (!v && (c.kind == K::Formats || c.kind == K::OptStr || c.kind == K::OptStrOrNull || c.kind == K::OptBool || c.kind == K::PayloadModes || c.kind == K::VoiceModes)) continue;
        if (!v) {
            if (why) *why = "missing column " + name;
            return false;
        }
        if (!check_one(*v, c.kind, name, why)) return false;
    }
    // Accept obsolete columns in installed tables without reading or requiring them.
    if (where == "keying") known.insert({"max_key_s", "keys_per_hour"});
    for (auto& [k, _] : obj.obj)
        if (!known.count(k)) {
            if (why) *why = "unknown key " + where + "." + key_text(k);
            return false;
        }
    return true;
}

std::vector<std::string> strs(const JsonValue& v) {
    std::vector<std::string> out;
    for (auto& e : v.arr) out.push_back(e.s);
    return out;
}

std::string str_or_empty(const JsonValue* v) {
    return v && v->type == JsonValue::Type::String ? v->s : std::string();
}

}  // namespace

void set_format_validator(bool (*validator)(const std::string&)) {
    format_validator = validator;
}

bool Service::allows(const std::string& mode) const {
    return std::find(automatic_modes.begin(), automatic_modes.end(), mode) != automatic_modes.end();
}

bool Service::core_sends_automatic() const {
    return std::any_of(automatic_modes.begin(), automatic_modes.end(), [](const std::string& m) { return m != "ale" && m != "ale_follow_on"; });
}

std::string shown_service(const std::string& id) {
    std::lock_guard<std::mutex> lock(names_mu);
    auto it = names.find(id);
    return it == names.end() || ::strcasecmp(it->second.c_str(), id.c_str()) == 0 ? id : it->second;
}

std::string no_table(const std::string& name) {
    if (name.empty()) return "no service named";
    return "no table for service `" + (valid_service_name(name) ? name : std::string("(not a service name)")) + "`";
}

bool valid_service_name(const std::string& name) {
    static const std::regex re("^[a-z][a-z0-9-]{0,15}$");
    return name != "both" && std::regex_match(name, re);
}

bool parse_service_table(const std::string& stem, const std::string& text, Service& out, std::string* why) {
    auto fail = [&](const std::string& w) {
        if (why) *why = w;
        return false;
    };
    if (!valid_service_name(stem)) return fail("the file's name is not a service name");
    JsonValue v;
    if (!parse_json(text, v) || !v.is_object()) return fail("not one JSON object");
    const JsonValue* ver = v.get("version");
    if (!ver || ver->type != JsonValue::Type::Number || ver->n != 1) return fail("version is not 1");
    const JsonValue* sv = v.get("service");
    if (!sv || sv->type != JsonValue::Type::String) return fail("missing column service");
    if (sv->s != stem) return fail("service does not equal the file's name");
    std::vector<Col> top = {{"version", K::Num}, {"service", K::Str}, {"display_name", K::Str},
                            {"worked", K::Bool}, {"transmit", K::Bool}};
    std::set<std::string> known;
    for (auto& c : top) {
        known.insert(c.key);
        const JsonValue* x = v.get(c.key);
        if (!x) return fail(std::string("missing column ") + c.key);
        if (!check_one(*x, c.kind, c.key, why)) return false;
    }
    for (auto& [g, cols] : groups()) {
        known.insert(g);
        const JsonValue* x = v.get(g);
        if (!x) return fail(std::string("missing group ") + g);
        if (!x->is_object()) return fail(std::string(g) + " is not an object");
        if (!check_cols(*x, cols, g, why)) return false;
    }
    for (auto& [k, _] : v.obj)
        if (!known.count(k)) return fail("unknown key " + key_text(k));

    const JsonValue& keying = *v.get("keying");
    const JsonValue& msgs = *v.get("messages");
    const JsonValue& radio = *v.get("radio");
    const JsonValue& recv = *v.get("receive");
    const JsonValue& data = *v.get("data");
    Service s;
    s.name = stem;
    s.display_name = v.get("display_name")->s;
    s.worked = v.get("worked")->b;
    s.transmit = v.get("transmit")->b;
    if (const auto* formats = msgs.get("formats")) s.formats = strs(*formats);
    s.encryption = msgs.get("encryption")->b;
    s.automatic_modes = strs(*msgs.get("automatic_modes"));
    s.station_id = keying.get("station_id")->type != JsonValue::Type::Null;
    if (s.station_id) {
        const JsonValue& id = *keying.get("station_id");
        s.id_interval_s = id.get("interval_s")->n;
        s.id_margin_s = id.get("margin_s")->n;
        s.id_form = id.get("form")->s;
        s.id_wpm = id.get("wpm")->n;
    }
    s.acks = msgs.get("acks")->s;
    s.reference_old_s = static_cast<long long>(msgs.get("reference_old_s")->n);
    s.names_private = msgs.get("names_private")->b;
    if (const auto* module = msgs.get("module")) {
        static const std::regex name("^[a-z0-9-]{1,32}$");
        if (module->type != JsonValue::Type::Null && !std::regex_match(module->s, name))
            return fail("messages.module is not null and not 1 to 32 of a-z, 0-9 and -");
        s.module = str_or_empty(module);
    }
    s.originator_prefix = str_or_empty(msgs.get("originator_prefix"));
    s.channel_designator = str_or_empty(msgs.get("channel_designator"));
    {
        // Words of A-Z, 0-9 and -, one space between them: the FM line is
        // capitals only, and a '/' would split the RI from the plain name and
        // the MSGID line's fields.
        static const std::regex prefix("^[A-Z0-9-]+( [A-Z0-9-]+)*$");
        if (!s.originator_prefix.empty() &&
            (s.originator_prefix.size() > 32 || !std::regex_match(s.originator_prefix, prefix)))
            return fail("messages.originator_prefix is not capital words of A-Z, 0-9 and - (at most 32)");
        static const std::regex chan("^[A-Z]{3}$");
        if (!s.channel_designator.empty() && !std::regex_match(s.channel_designator, chan))
            return fail("messages.channel_designator is not three capital letters");
    }
    s.waveforms = strs(*radio.get("waveforms"));
    if (const auto* modes = radio.get("payload_modes")) s.payload_modes = strs(*modes);
    if (const auto* modes = radio.get("voice_modes")) s.voice_modes = strs(*modes);
    s.trim = str_or_empty(recv.get("trim"));
    s.park_channel = str_or_empty(recv.get("park_channel"));
    s.word_log = data.get("word_log")->s;
    s.store = data.get("store")->s;
    s.captures = data.get("captures")->s;
    s.fallback = data.get("fallback")->s;
    s.identity_file = str_or_empty(keying.get("identity_file"));
    s.call_pattern = str_or_empty(keying.get("call_pattern"));
    s.listen_only_without_call = keying.get("listen_only_without_call")->b;
    if (!s.call_pattern.empty()) {
        try {
            std::regex re(s.call_pattern);
        } catch (const std::regex_error&) {
            return fail("keying.call_pattern is not a regular expression");
        }
    }
    out = s;
    return true;
}

std::shared_ptr<Services> Services::from_texts(const std::map<std::string, std::string>& files,
                                               std::vector<std::string>* refused) {
    auto out = std::make_shared<Services>();
    out->unlocked_ = true;  // never read from root's files
    for (auto& [stem, text] : files) {
        Service s;
        std::string why;
        if (parse_service_table(stem, text, s, &why)) {
            out->by_name_[s.name] = s;
            std::lock_guard<std::mutex> lock(names_mu);
            names[s.name] = s.display_name;
        } else if (refused) refused->push_back(stem + ".json refused: " + why);
    }
    return out;
}

std::shared_ptr<Services> Services::load(const std::string& dir, const Options& opt,
                                         std::vector<std::string>* refused) {
    std::map<std::string, std::string> texts;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        if (refused) refused->push_back("no service tables: " + dir + " is not a directory");
        auto none = std::make_shared<Services>();
        none->dir_ = dir;
        none->unlocked_ = !opt.require_root;
        return none;
    }
    std::vector<fs::path> files;
    for (auto& e : fs::directory_iterator(dir, ec))
        if (e.path().extension() == ".json") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (auto& p : files) {
        const std::string name = p.filename().string();
        struct stat sb {};
        if (::lstat(p.c_str(), &sb) != 0 || !S_ISREG(sb.st_mode)) {
            if (refused) refused->push_back(name + " refused: not a regular file");
            continue;
        }
        if (sb.st_mode & (S_IWGRP | S_IWOTH)) {
            if (refused) refused->push_back(name + " refused: writable by others than its owner");
            continue;
        }
        if (opt.require_root && sb.st_uid != 0) {
            if (refused) refused->push_back(name + " refused: not owned by root");
            continue;
        }
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        texts[p.stem().string()] = ss.str();
    }
    auto out = from_texts(texts, refused);
    out->dir_ = dir;
    out->unlocked_ = !opt.require_root;
    return out;
}

const Service* Services::find(const std::string& name) const {
    auto it = by_name_.find(name);
    return it == by_name_.end() ? nullptr : &it->second;
}

std::vector<const Service*> Services::all() const {
    std::vector<const Service*> out;
    for (auto& [_, s] : by_name_) out.push_back(&s);
    return out;
}

bool Services::listen_only(const Service& s, const std::string& local_dir) const {
    if (!s.listen_only_without_call) return false;
    if (s.identity_file.empty()) return true;
    std::ifstream f(fs::path(local_dir.empty() ? "." : local_dir) / s.identity_file);
    if (!f) return true;
    std::regex re;
    try {
        re = std::regex(s.call_pattern.empty() ? std::string(".+") : s.call_pattern);
    } catch (const std::regex_error&) {
        return true;
    }
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos || line[a] == '#') continue;
        std::string call = line.substr(a);
        call = call.substr(0, call.find_first_of(" \t"));
        if (std::regex_match(call, re)) return false;
    }
    return true;
}

}  // namespace pna
