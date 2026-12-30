#include "greybeard_modem.h"

#include "json.h"
#include "run_program.h"
#include "sha256.h"

#include <cstring>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace pna {

namespace {

long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool read_file(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return static_cast<bool>(f) || f.eof();
}

const std::string kListing = ".modems.json";

bool ends_with(const std::string& s, const std::string& t) {
    return s.size() >= t.size() && s.compare(s.size() - t.size(), t.size(), t) == 0;
}

// This adapter has no dependency on Link. The scanner reserves a leading
// 5066 sync even on a damaged header. At an interior sync require the
// length and header CRC used by Link's s5066_dts.h Deframer. Reserve a
// valid header even if the segment CRC failed or its tail was lost.
bool padded_node_header(const std::string& data) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(data.data());
    for (size_t i = data.find("\x90\xeb", 1); i != std::string::npos; i = data.find("\x90\xeb", i + 1)) {
        if (data.size() - i < 6) break;
        const auto* p = bytes + i;
        const size_t m = p[5] >> 5, h = p[5] & 31, size = 2 + m + h;
        if (m == 0 || h < 6 || size > data.size() - i) continue;
        // Link arq_ctl.crc16, reflected and stored low byte first.
        uint16_t crc = 0;
        for (size_t j = 2; j < size - 2; ++j) {
            crc ^= p[j];
            for (int k = 0; k < 8; ++k)
                crc = (crc >> 1) ^ ((crc & 1) ? 0x9299 : 0);
        }
        if (crc == (p[size - 2] | (p[size - 1] << 8))) return true;
    }
    return false;
}

// A payload file named in a listing must sit beside it: a bare name, no path.
bool plain_name(const std::string& n) {
    return !n.empty() && n.find('/') == std::string::npos && n.find('\\') == std::string::npos && n != "." &&
           n != "..";
}

// The entries of a listing. The orchestrator gave the content (file, byte count,
// sha256) but not the field names, so a few likely spellings are accepted until
// docs/gale-term or the capture docs fix them.
std::vector<const JsonValue*> entries_of(const JsonValue& v) {
    std::vector<const JsonValue*> out;
    const JsonValue* list = nullptr;
    if (v.is_array()) list = &v;
    for (const char* k : {"verdicts", "files", "modems", "outputs", "payloads", "bursts"})
        if (!list) {
            const JsonValue* c = v.get(k);
            if (c && c->is_array()) list = c;
        }
    if (list)
        for (auto& e : list->arr)
            if (e.is_object()) out.push_back(&e);
    return out;
}

// A folder as the state file names it: absolute, normal, no trailing slash.
std::string abs_dir(const std::string& d) {
    std::error_code ec;
    fs::path a = fs::absolute(fs::path(d), ec);
    std::string s = (ec ? fs::path(d) : a).lexically_normal().string();
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

// "YYYY-MM-DDTHH:MM:SS[.fff]Z" as unix seconds; -1 when it is not one.
double iso_unix(const std::string& s) {
    struct tm tm {};
    const char* end = strptime(s.c_str(), "%Y-%m-%dT%H:%M:%S", &tm);
    if (!end) return -1;
    double frac = 0;
    if (*end == '.') {
        double scale = 0.1;
        for (++end; *end >= '0' && *end <= '9'; ++end, scale /= 10) frac += (*end - '0') * scale;
    }
    if (*end != 'Z' || end[1] != 0) return -1;
    return static_cast<double>(timegm(&tm)) + frac;
}

// A capture name's leading YYYYMMDDTHHMMSSZ as unix seconds; -1 when it has none.
double name_unix(const std::string& name) {
    if (name.size() < 16 || name[8] != 'T' || name[15] != 'Z') return -1;
    struct tm tm {};
    const std::string head = name.substr(0, 16);
    const char* end = strptime(head.c_str(), "%Y%m%dT%H%M%SZ", &tm);
    if (!end || *end != 0) return -1;
    return static_cast<double>(timegm(&tm));
}

const JsonValue* first_of(const JsonValue& e, std::initializer_list<const char*> keys) {
    for (const char* k : keys)
        if (const JsonValue* v = e.get(k)) return v;
    return nullptr;
}

}  // namespace

GreybeardModem::GreybeardModem(GreybeardConfig cfg) : cfg_(std::move(cfg)) {}

GreybeardModem::~GreybeardModem() { stop(); }

void GreybeardModem::event(const std::string& text) {
    if (cb_.on_event) cb_.on_event(text);
}

void GreybeardModem::start(Callbacks cb) {
    cb_ = std::move(cb);
    for (const std::string& d : {cfg_.work_dir, cfg_.outbox_dir, cfg_.captures_dir, cfg_.captures_fallback_dir})
        if (!d.empty()) fs::create_directories(d);

    // Bursts already handled. On a first start, every listing already in any
    // folder counts as handled: old traffic is not fed in again. On a later
    // start, a folder the state file doesn't know is taken in when first seen
    // (scan_captures): its listings from before this start count as handled.
    start_time_ = fs::file_time_type::clock::now();
    bool first = cfg_.state_file.empty() || !fs::exists(cfg_.state_file);
    if (!first) {
        std::ifstream f(cfg_.state_file);
        for (std::string line; std::getline(f, line);) {
            if (line.empty()) continue;
            if (line.back() == '/') known_dirs_.insert(line.substr(0, line.size() - 1));
            else seen_.insert(line);
        }
    } else if (!cfg_.captures_dir.empty()) {
        if (!cfg_.state_file.empty()) std::ofstream(cfg_.state_file, std::ios::app);
        for (auto& d : capture_dirs()) {
            std::error_code ec;
            if (!d.home && !fs::is_directory(d.dir, ec)) continue;  // taken in when it is there
            take_in(d, true);
        }
    }

    running_ = true;
    tx_thread_ = std::thread([this] { tx_loop(); });
    if (!cfg_.captures_dir.empty()) rx_thread_ = std::thread([this] { rx_loop(); });
    event("greybeard-ale modem: " + describe());
}

void GreybeardModem::stop() {
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    if (tx_thread_.joinable()) tx_thread_.join();
    if (rx_thread_.joinable()) rx_thread_.join();
}

std::string GreybeardModem::describe() const {
    if (cfg_.frames_only) return "greybeard-ale station controller over STANAG 5066 SIS (frames to the outbox)";
    return "greybeard-ale " + cfg_.waveform + " " + (cfg_.mode.empty() ? "(no mode)" : cfg_.mode) + " via " +
           (cfg_.tx_cmd.empty() ? "?" : fs::path(cfg_.tx_cmd.back()).filename().string());
}

std::string GreybeardModem::last_burst() const {
    std::lock_guard<std::mutex> g(mu_);
    return last_burst_;
}

bool GreybeardModem::send(const std::string& bytes) {
    if (!ready() || sending_) return false;
    sending_ = true;
    {
        std::lock_guard<std::mutex> g(mu_);
        tx_q_.push_back(bytes);
    }
    cv_.notify_all();
    return true;
}

void GreybeardModem::tx_loop() {
    while (running_) {
        std::string bytes;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(200), [this] { return !tx_q_.empty() || !running_; });
            if (tx_q_.empty()) continue;
            bytes = std::move(tx_q_.front());
            tx_q_.pop_front();
        }
        char stamp[32];
        std::time_t t = std::time(nullptr);
        std::strftime(stamp, sizeof stamp, "%Y%m%dT%H%M%SZ", std::gmtime(&t));
        std::string base = std::string(stamp) + "-" + std::to_string(++seq_);
        fs::path payload = fs::path(cfg_.work_dir) / (base + ".bin");
        fs::path burst = fs::path(cfg_.outbox_dir) / (base + ".wav");
        fs::path part = fs::path(cfg_.work_dir) / (base + ".wav");  // moved to the outbox when whole

        bool ok = false;
        std::string why;
        if (cfg_.frames_only) {
            // The frame, whole, appears in the outbox only when written.
            fs::path frame = fs::path(cfg_.outbox_dir) / (base + ".frame");
            fs::path tmp = fs::path(cfg_.outbox_dir) / ("." + base + ".frame.tmp");
            {
                std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
                f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                if (!f) why = "cannot write the frame to the outbox";
            }
            std::error_code ec;
            if (why.empty()) fs::rename(tmp, frame, ec);
            if (why.empty() && ec) why = "cannot move the frame into the outbox";
            if (!why.empty()) fs::remove(tmp, ec);
            ok = why.empty();
            if (ok) {
                std::lock_guard<std::mutex> g(mu_);
                last_burst_ = frame.string();
            }
            sending_ = false;
            if (ok && cb_.on_tx_written) cb_.on_tx_written(frame.filename().string());
            if (cb_.on_tx_done) cb_.on_tx_done(ok, why);
            continue;
        }
        {
            std::ofstream f(payload, std::ios::binary | std::ios::trunc);
            f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            if (!f) why = "cannot write payload file";
        }
        if (why.empty()) {
            std::vector<std::string> argv = cfg_.tx_cmd;
            for (const std::string& a : {std::string("--waveform"), cfg_.waveform, std::string("--mode"), cfg_.mode,
                                         std::string("--in"), payload.string(), std::string("--out"), part.string()})
                argv.push_back(a);
            if (!cfg_.tx_level_dbfs.empty()) argv.insert(argv.end(), {"--level-dbfs", cfg_.tx_level_dbfs});
            RunResult r = run_program(argv, cfg_.tx_timeout_ms);
            std::error_code ec;
            if (!r.started) why = "cannot start " + cfg_.tx_cmd.back() + ": " + r.err;
            else if (r.timed_out) why = "gale-tx timed out";
            else if (r.exit_code != 0) {
                why = "gale-tx exited " + std::to_string(r.exit_code);
                std::string e = r.err.substr(0, r.err.find('\n'));
                if (!e.empty()) why += ": " + e.substr(0, 160);
            } else if (fs::file_size(part, ec) <= 44 || ec) {
                why = "gale-tx wrote no audio";
            } else {
                // The WAV appears in the outbox only when whole.
                fs::rename(part, burst, ec);
                if (ec) {  // another file system: copy beside, then rename
                    ec.clear();
                    fs::path tmp = fs::path(cfg_.outbox_dir) / ("." + base + ".wav.tmp");
                    fs::copy_file(part, tmp, fs::copy_options::overwrite_existing, ec);
                    if (!ec) fs::rename(tmp, burst, ec);
                }
                if (ec) why = "cannot move burst into the outbox";
                else {
                    ok = true;
                    std::string summary = r.out.substr(0, r.out.find('\n'));
                    JsonValue j;
                    event("burst " + burst.filename().string() + (parse_json(summary, j) ? " " + summary.substr(0, 200)
                                                                                          : ""));
                    std::lock_guard<std::mutex> g(mu_);
                    last_burst_ = burst.string();
                }
            }
            if (!ok) fs::remove(part, ec);
        }
        std::error_code ec;
        fs::remove(payload, ec);
        sending_ = false;
        if (ok && cfg_.await_key && cb_.on_tx_written) cb_.on_tx_written(burst.filename().string());
        if (cb_.on_tx_done) cb_.on_tx_done(ok, why);
    }
}

void GreybeardModem::drop_burst(const std::string& burst) {
    if (cfg_.outbox_dir.empty() || burst.empty() || burst[0] == '.' || burst.find('/') != std::string::npos) return;
    auto ends = [&](const std::string& x) {
        return burst.size() > x.size() && burst.compare(burst.size() - x.size(), x.size(), x) == 0;
    };
    if (!ends(".frame") && !ends(".wav")) return;
    const fs::path p = fs::path(cfg_.outbox_dir) / burst;
    std::error_code ec;
    if (fs::is_regular_file(fs::symlink_status(p, ec))) fs::remove(p, ec);
}

void GreybeardModem::rx_loop() {
    while (running_) {
        scan_captures();
        if (cfg_.await_key && !cfg_.frames_only) scan_key_results();
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(cfg_.poll_ms), [this] { return !running_.load(); });
    }
}

// gale-key's write-back (docs/api.md, "Transmit: written, then sent"):
// BURST.key.json in the outbox, beside the BURST.wav it is about:
//   {"version":1,"burst":"BURST.wav","result":"keyed"|"refused","why":"..."}
// Read once, handed to the core, then removed; one that can't be read is
// renamed BURST.key.json.bad so it is looked at once and kept for a person.
void GreybeardModem::scan_key_results() {
    if (cfg_.outbox_dir.empty()) return;
    std::error_code ec;
    std::vector<fs::path> found;
    for (auto& de : fs::directory_iterator(cfg_.outbox_dir, ec)) {
        const std::string n = de.path().filename().string();
        const std::string suffix = ".key.json";
        if (n.empty() || n[0] == '.' || n.size() <= suffix.size() ||
            n.compare(n.size() - suffix.size(), suffix.size(), suffix) != 0)
            continue;
        found.push_back(de.path());
    }
    std::sort(found.begin(), found.end());
    for (auto& p : found) {
        const std::string n = p.filename().string();
        const std::string expect = n.substr(0, n.size() - 9) + ".wav";
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        f.close();
        JsonValue v;
        std::string bad;
        if (!parse_json(ss.str(), v) || !v.is_object()) bad = "not JSON";
        auto text = [&](const char* k) {
            const JsonValue* x = v.is_object() ? v.get(k) : nullptr;
            return x && x->type == JsonValue::Type::String ? x->s : std::string();
        };
        const std::string burst = text("burst").empty() ? expect : text("burst");
        const std::string result = text("result");
        if (bad.empty() && burst != expect) bad = "it names " + burst + ", not " + expect;
        if (bad.empty() && result != "keyed" && result != "refused") bad = "result must be keyed or refused";
        if (!bad.empty()) {
            fs::rename(p, fs::path(p.string() + ".bad"), ec);
            event("gale-key result " + n + " not read (" + bad + "); kept as " + n + ".bad");
            continue;
        }
        fs::remove(p, ec);
        if (cb_.on_key_result) cb_.on_key_result(burst, result == "keyed", text("why"));
    }
}

std::vector<GreybeardModem::Folder> GreybeardModem::capture_dirs() {
    std::vector<Folder> out;
    std::set<std::string> have;
    const std::string home_store = cfg_.captures_dir.empty() ? "" : abs_dir(cfg_.captures_dir);
    const std::string home_fb = cfg_.captures_fallback_dir.empty() ? "" : abs_dir(cfg_.captures_fallback_dir);
    auto home = [&](const std::string& a) { return !a.empty() && (a == home_store || a == home_fb); };
    auto add = [&](const std::string& d, const std::string& pair) {
        if (d.empty()) return;
        const std::string a = abs_dir(d);
        if (!have.insert(a).second) return;
        const std::string pa = pair.empty() ? a : abs_dir(pair);
        // A folder paired with --captures is one of the station's own two.
        out.push_back({d, home(a) || home(pa) ? home_store : pa, home(a) || home(pa)});
    };
    add(cfg_.captures_dir, "");
    add(cfg_.captures_fallback_dir, cfg_.captures_dir);
    if (cfg_.listing_dirs) {
        const long long t = now_ms();
        if (more_dirs_ms_ < 0 || t - more_dirs_ms_ >= cfg_.dirs_refresh_ms) {
            more_dirs_ = cfg_.listing_dirs();
            more_dirs_ms_ = t;
        }
        for (auto& d : more_dirs_) add(d.dir, d.pair);
    }
    return out;
}

std::string GreybeardModem::key_of(const Folder& f, const std::string& name) {
    return f.home ? name : f.pair + "/" + name;
}

void GreybeardModem::take_in(const Folder& f, bool all) {
    std::error_code ec;
    for (auto& de : fs::directory_iterator(f.dir, ec)) {
        std::string n = de.path().filename().string();
        if (!ends_with(n, kListing)) continue;
        std::error_code tec;
        const auto t = fs::last_write_time(de.path(), tec);
        if (all || tec || t < start_time_) mark_seen(key_of(f, n));
    }
    if (f.home) return;
    const std::string a = abs_dir(f.dir);
    {
        std::lock_guard<std::mutex> g(mu_);
        if (!known_dirs_.insert(a).second) return;
    }
    append_state(a + "/");
}

void GreybeardModem::scan_captures() {
    const std::vector<Folder> dirs = capture_dirs();
    // A folder read for the first time: what it held before this start is old.
    for (auto& d : dirs) {
        if (d.home) continue;
        bool known;
        {
            std::lock_guard<std::mutex> g(mu_);
            known = known_dirs_.count(abs_dir(d.dir)) > 0;
        }
        std::error_code ec;
        if (!known && fs::is_directory(d.dir, ec)) take_in(d, false);
    }
    // (name, key) -> folder; sorted by name first, since capture names start
    // with their time. A pair's store folder is read before its fallback, so
    // a listing in both is read from the store.
    std::map<std::pair<std::string, std::string>, size_t> todo;
    for (size_t i = 0; i < dirs.size(); ++i) {
        std::error_code ec;
        for (auto& de : fs::directory_iterator(dirs[i].dir, ec)) {
            std::string n = de.path().filename().string();
            if (!ends_with(n, kListing)) continue;
            const std::string k = key_of(dirs[i], n);
            std::lock_guard<std::mutex> g(mu_);
            // An old state file names a listing in --captures by its name alone.
            if (!seen_.count(k)) todo.emplace(std::make_pair(n, k), i);
        }
    }
    {
        // A listing that is gone is told no more; one that waits is left alone.
        std::lock_guard<std::mutex> g(mu_);
        std::set<std::string> present;
        for (auto& [nk, i] : todo) present.insert(nk.second);
        for (auto it = stuck_.begin(); it != stuck_.end();)
            it = present.count(it->first) ? std::next(it) : stuck_.erase(it);
        const long long t = now_ms();
        for (auto it = todo.begin(); it != todo.end();) {
            const auto s = stuck_.find(it->first.second);
            it = s != stuck_.end() && t < s->second.next_ms ? todo.erase(it) : std::next(it);
        }
    }
    for (auto& [nk, i] : todo)
        if (handle_listing(nk.second, nk.first, dirs[i], dirs)) mark_seen(nk.second);
}

void GreybeardModem::append_state(const std::string& line) {
    if (cfg_.state_file.empty()) return;
    std::ofstream f(cfg_.state_file, std::ios::app);
    f << line << "\n";
}

std::vector<std::string> GreybeardModem::problems() const {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<std::string> out;
    for (const auto& [key, s] : stuck_)
        out.push_back("message store: capture " + s.name + " is not stored; it is tried again");
    return out;
}

void GreybeardModem::mark_seen(const std::string& key) {
    {
        std::lock_guard<std::mutex> g(mu_);
        if (!seen_.insert(key).second) return;
        first_seen_ms_.erase(key);
        stuck_.erase(key);
    }
    append_state(key);
}

bool GreybeardModem::handle_listing(const std::string& key, const std::string& name, const Folder& in,
                                    const std::vector<Folder>& all) {
    fs::path dir(in.dir);
    long long t = now_ms();
    long long first;
    {
        std::lock_guard<std::mutex> g(mu_);
        first = first_seen_ms_.emplace(key, t).first->second;
    }
    bool give_up = t - first >= cfg_.settle_ms;

    std::string text;
    JsonValue v;
    if (!read_file(dir / name, text) || !parse_json(text, v)) {
        if (give_up) event("skipped " + name + ": not readable JSON");
        return give_up;  // may still be being written
    }
    // A worker result is recovery evidence only. Normally decode_folders
    // excludes these entirely. Do not replay one even if a staging directory
    // was copied or mistakenly mounted under a scanner's watched folder.
    auto marked = [](const JsonValue* x) { return x && !(x->type == JsonValue::Type::Bool && !x->b); };
    if (v.get("recording") || v.get("recording_sha256") || marked(v.get("archive_only"))) {
        event("skipped " + name + ": offline recording or historical replay");
        return true;
    }
    // A malformed verdict collection must not fall back to a stale files list.
    const auto* verdicts = v.get("verdicts");
    if (verdicts && !verdicts->is_array()) return true;
    auto entries = entries_of(v);
    // The capture's sidecar, beside its listing: its channel's label and service.
    std::string side_label, side_service, side_radio;
    double cap_start = -1;  // the capture's start, unix seconds (docs/api.md, "reception")
    {
        const std::string base = name.substr(0, name.size() - kListing.size());
        std::string st;
        JsonValue sv;
        if (read_file(dir / (base + ".json"), st) && parse_json(st, sv) && sv.is_object()) {
            if (const JsonValue* l = sv.get("label"); l && l->type == JsonValue::Type::String) side_label = l->s;
            for (const char* k : {"service", "world"})
                if (const JsonValue* x = sv.get(k); x && x->type == JsonValue::Type::String && side_service.empty())
                    side_service = x->s;
            if (const JsonValue* x = sv.get("radio"); x && x->type == JsonValue::Type::String) side_radio = x->s;
            if (const JsonValue* x = sv.get("start_utc"); x && x->type == JsonValue::Type::String)
                cap_start = iso_unix(x->s);
            if (const JsonValue* x = sv.get("utc_start_unix"); x && x->type == JsonValue::Type::Number && cap_start <= 0)
                cap_start = x->n;
        }
        // A listing with no sidecar beside it may carry the service and label itself.
        if (v.is_object()) {
            if (const JsonValue* l = v.get("label"); l && l->type == JsonValue::Type::String && side_label.empty())
                side_label = l->s;
            if (const JsonValue* x = v.get("service"); x && x->type == JsonValue::Type::String && side_service.empty())
                side_service = x->s;
            if (const JsonValue* x = v.get("radio"); x && x->type == JsonValue::Type::String && side_radio.empty())
                side_radio = x->s;
        }
        // Else the capture name's leading YYYYMMDDTHHMMSSZ.
        if (cap_start <= 0) cap_start = name_unix(base);
    }
    std::vector<ModemDecode> payloads;
    size_t listed = 0;
    for (const JsonValue* e : entries) {
        // modem_verdict.py: one verdict per burst found; only a decoded data
        // burst has a payload file. Voice payloads are vocoder bits, not frames.
        const JsonValue* kind = e->get("payload_kind");
        if (e->get("waveform") && !first_of(*e, {"payload_file", "file", "name", "path", "bin"})) continue;
        if (kind && kind->type == JsonValue::Type::String && kind->s.find("harris") != std::string::npos) continue;
        // Respect an explicit refusal even if a stale payload is still present.
        auto affirmative = [](const JsonValue& x) {
            return (x.type == JsonValue::Type::Bool && x.b) || (x.type == JsonValue::Type::Number && x.n == 1);
        };
        if (marked(e->get("withheld"))) continue;
        auto accepted = [](const JsonValue* x) {
            return x && x->type == JsonValue::Type::String && (x->s == "real" || x->s == "UNVERIFIED");
        };
        const auto* result = e->get("result");
        const auto* content = e->get("content");
        const auto* success = e->get("success");
        const bool modern = verdicts || result || content || success || e->get("modem_verdict") ||
                            e->get("eom") || e->get("complete");
        if (result && !accepted(result)) continue;
        if (content) {
            const auto* nested = content->get("verdict");
            if (!accepted(nested) || (result && result->s != nested->s)) continue;
        }
        if (modern && (!success || !affirmative(*success))) continue;
        if (const auto* verdict = e->get("modem_verdict"); verdict && verdict->s != "accepted") continue;
        ++listed;
        const JsonValue* f = first_of(*e, {"payload_file", "file", "name", "path", "bin"});
        const JsonValue* n = first_of(*e, {"payload_bytes", "bytes", "size", "byte_count", "length"});
        const JsonValue* h = first_of(*e, {"sha256", "sha_256", "digest"});
        const auto* wf = first_of(*e, {"waveform", "modem"});
        if (modern && (!wf || wf->type != JsonValue::Type::String || wf->s.empty() || !h || !n)) continue;
        if (!f || f->type != JsonValue::Type::String || !plain_name(f->s)) {
            event("skipped an entry in " + name + ": no plain file name");
            continue;
        }
        // The payload beside its listing, else in the other folder of its pair
        // (a move from the fallback into the store may be half done); it must
        // match either way.
        std::string data;
        auto whole = [&](const std::string& d) {
            bool ok = read_file(fs::path(d) / f->s, data);
            if (ok && n && (n->type != JsonValue::Type::Number || static_cast<double>(data.size()) != n->n)) ok = false;
            if (ok && h && (h->type != JsonValue::Type::String || sha256_hex(data) != h->s)) ok = false;
            return ok;
        };
        bool good = whole(in.dir);
        for (auto& d : all)
            if (!good && d.dir != in.dir && d.pair == in.pair) good = whole(d.dir);
        if (!good) {
            if (!give_up) return false;  // wait for the file to be finished
            event("skipped " + f->s + ": missing, wrong size or wrong digest");
            continue;
        }
        if (!h) event("note: " + f->s + " has no sha256 in " + name);
        ModemDecode d;
        d.source = f->s;
        if (wf && wf->type == JsonValue::Type::String) d.waveform = wf->s;
        else if (f->s.find(".m110d.") != std::string::npos) d.waveform = "110D";
        else if (f->s.find(".m110a.") != std::string::npos) d.waveform = "110A";
        else {
            d.waveform = cfg_.waveform;
            d.waveform_assumed = true;
        }
        for (auto& c : d.waveform) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (modern && d.waveform != "110A" && d.waveform != "110D" && d.waveform != "110B-APPC") continue;
        if (d.waveform == "110D" || d.waveform == "110B-APPC") {
            // Modern verdicts carry EOM. Older files-only listings have no verdict fields.
            const auto* end = e->get("eom");
            if (end ? !affirmative(*end) : modern) continue;
            if (const auto* complete = e->get("complete"); complete && !affirmative(*complete)) continue;
        }
        // D_PDUs belong to the link node. A file replay must never feed them
        // to the core as a fresh U_PDU (also withheld by the scanner hook).
        if (data.compare(0, 2, "\x90\xeb") == 0 ||
            ((d.waveform == "110A" || d.waveform_assumed) && padded_node_header(data))) continue;
        d.sha256 = sha256_hex(data);
        d.bytes = std::move(data);
        d.label = side_label;
        d.service = side_service;
        d.radio = side_radio;
        // The entry's own fields only; never a free-text line.
        auto num = [&](const char* k, double* out) {
            const JsonValue* x = e->get(k);
            if (!x || x->type != JsonValue::Type::Number) return false;
            *out = x->n;
            return true;
        };
        if (const JsonValue* m = e->get("mode"); m && m->type == JsonValue::Type::String) d.mode = m->s;
        if (const JsonValue* il = e->get("interleave"); il && il->type == JsonValue::Type::String) d.interleave = il->s;
        d.has_rate = num("rate_bps", &d.rate_bps) && d.rate_bps > 0;
        d.has_quality = num("quality_db", &d.quality_db);
        double a = -1, b = -1;
        if (cap_start > 0 && num("start_s", &a) && a >= 0) {
            d.start_unix = cap_start + a;
            if (num("end_s", &b) && b >= a) d.end_unix = cap_start + b;
        }
        payloads.push_back(std::move(d));
    }
    Stuck before;
    bool again = false;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (auto s = stuck_.find(key); s != stuck_.end()) before = s->second, again = true;
    }
    bool all_stored = true;
    for (auto& p : payloads) {
        if (p.bytes.empty() || before.taken.count(p.sha256)) continue;
        p.again = again;
        if (cb_.on_decode) cb_.on_decode(p);
        if (cb_.on_rx) cb_.on_rx(p.bytes);
        if (cb_.stored && !cb_.stored()) all_stored = false;
        else before.taken.insert(p.sha256);
    }
    // Not taken: the listing stays unseen and is read again, later.
    if (!all_stored) {
        before.name = name;
        before.wait_ms = before.wait_ms ? std::min<long long>(before.wait_ms * 2, cfg_.retry_max_ms) : cfg_.retry_first_ms;
        before.next_ms = now_ms() + before.wait_ms;
        std::lock_guard<std::mutex> g(mu_);
        stuck_[key] = std::move(before);
        return false;
    }
    if (listed == 0) event(name + " lists no payload files");
    return true;
}

}  // namespace pna
