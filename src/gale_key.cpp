#include "gale_key.h"

#include "frequency_text.h"
#include "frame.h"
#include "s5066.h"
#include "s5066_client.h"
#include "sha256.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <atomic>
#include <ctime>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <random>
#include <regex>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <tuple>

namespace pna {

namespace fs = std::filesystem;

namespace {

GaleKeyReply not_reached(const std::string& why) {
    GaleKeyReply r;
    r.reason = why;
    return r;
}

// A y that can lead to a transmission: every one but a step that keys nothing
// and grants nothing that keys.
bool keying_step(const std::string& s) { return s == "bench" || s == "first_on_air" || s == "ale_answer"; }

GaleKeyReply emcon_refusal() {
    GaleKeyReply r;
    r.reached = r.answered = true;
    r.reason = kEmconSince;
    return r;
}

const JsonValue* member(const JsonValue& v, const char* k) { return v.is_object() ? v.get(k) : nullptr; }

std::string text_of(const JsonValue& v, const char* k) {
    const JsonValue* x = member(v, k);
    return x && x->type == JsonValue::Type::String ? x->s : std::string();
}

bool one_of(const std::string& s, std::initializer_list<const char*> set) {
    for (const char* x : set)
        if (s == x) return true;
    return false;
}

bool read_whole(const std::string& path, std::string& out) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return false;
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return static_cast<bool>(f) || f.eof();
}

// Every GaleKey alive, so a closing connection drops its dialogs in each.
// Never destroyed: a GaleKey held in a global (appliance-core's g_gale_key)
// is destroyed at exit after a function's static would be, and its
// destructor still erases itself from here.
std::mutex g_reg_mu;
std::set<GaleKey*>& registry() {
    static auto* r = new std::set<GaleKey*>;
    return *r;
}
std::atomic<unsigned long long> g_next_conn{1};
thread_local unsigned long long t_conn = 0;

}  // namespace

// ------------------------------------------------------------------ connections

KeyConnection::KeyConnection() : id_(g_next_conn++) { t_conn = id_; }

KeyConnection::~KeyConnection() {
    t_conn = 0;
    std::lock_guard<std::mutex> g(g_reg_mu);
    for (GaleKey* k : registry()) k->drop_connection(id_);
}

unsigned long long KeyConnection::current() { return t_conn; }

KeyConnection::Use::Use(unsigned long long id) : was_(t_conn) { t_conn = id; }
KeyConnection::Use::~Use() { t_conn = was_; }

// ------------------------------------------------------------------ socket

GaleKeySocket::GaleKeySocket(std::string path, int timeout_ms) : path_(std::move(path)), timeout_ms_(timeout_ms) {}

GaleKeyReply GaleKeySocket::call(const std::string& request) { return call_within(request, timeout_ms_); }

namespace {
std::atomic<bool> unanswered_said{false};
}  // namespace

GaleKeyReply GaleKeySocket::call_within(const std::string& request, int timeout_ms) {
    sockaddr_un addr{};
    if (path_.empty() || path_.size() >= sizeof(addr.sun_path)) return not_reached("no usable controller socket path");
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return not_reached(std::string("socket: ") + std::strerror(errno));
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path_.c_str(), path_.size());
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        const bool gone = errno == ENOENT || errno == ECONNREFUSED;
        std::string why = gone ? std::string("the station controller isn't running")
                               : "the controller's socket: " + std::string(std::strerror(errno));
        // The path is for the journal only, once until it answers again: an
        // operator reads this reason in the core log.
        if (gone && !unanswered_said.exchange(true))
            std::fprintf(stderr, "station controller: nothing answers on %s\n", path_.c_str());
        ::close(fd);
        return not_reached(why);
    }
    unanswered_said = false;
    const std::string line = request + "\n";
    // The controller acts only on a whole line: a request cut short is never acted on.
    if (::send(fd, line.data(), line.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(line.size())) {
        ::close(fd);
        return not_reached("the request didn't reach the controller");
    }
    GaleKeyReply r;
    r.reached = true;
    constexpr size_t reply_limit = 64 * 1024;
    std::string buf;
    size_t nl = std::string::npos;
    char chunk[4096];
    // Allow a newline after exactly reply_limit JSON bytes. If the next
    // byte is another JSON byte, the peer exceeded the size cap.
    while (nl == std::string::npos && buf.size() <= reply_limit) {
        const size_t start = buf.size();
        const size_t remaining = reply_limit + 1 - start;
        const ssize_t n = ::recv(fd, chunk, std::min(sizeof chunk, remaining), 0);
        if (n <= 0) break;
        buf.append(chunk, static_cast<size_t>(n));
        nl = buf.find('\n', start);
    }
    ::close(fd);
    if (nl == std::string::npos && buf.size() > reply_limit) {
        r.reason = "the controller's reply exceeds the 64 KiB limit (read " + std::to_string(buf.size()) +
                   " bytes without a newline)";
        return r;
    }
    if (nl == std::string::npos) {
        r.reason = "the controller didn't answer within " + std::to_string(timeout_ms) + " ms (it answers when it accepts a send: stuck?)";
        return r;
    }
    std::string reply = buf.substr(0, nl);
    if (!reply.empty() && reply.back() == '\r') reply.pop_back();
    if (!parse_json(reply, r.body) || !r.body.is_object()) {
        r.body = JsonValue();
        r.reason = "the controller's reply isn't one JSON object";
        return r;
    }
    r.answered = true;
    const JsonValue* ok = r.body.get("ok");
    r.ok = ok && ok->type == JsonValue::Type::Bool && ok->b;
    const JsonValue* acc = r.body.get("accepted");
    // An ok reply that leaves "accepted" out is taken as accepted: the
    // result file decides what became of it.
    r.accepted = acc ? acc->type == JsonValue::Type::Bool && acc->b : r.ok;
    const JsonValue* ex = r.body.get("exit");
    if (ex && ex->type == JsonValue::Type::Number) r.exit = static_cast<int>(ex->n);
    r.reason = text_of(r.body, "reason");
    return r;
}

// ------------------------------------------------------------------ helpers

const std::vector<std::string>& core_standing_modes() {
    static const std::vector<std::string> m = {"machine", "routing", "auto_qsl", "ale", "ale_follow_on"};
    return m;
}

bool core_standing_mode(const std::string& mode) {
    const auto& m = core_standing_modes();
    return std::find(m.begin(), m.end(), mode) != m.end();
}

ControllerGrants read_controller_grants(const JsonValue& grants) {
    ControllerGrants rows;
    for (const auto& grant : grants.arr) {
        auto service = text_of(grant, "service");
        auto mode = text_of(grant, "mode");
        if (!service.empty() && core_standing_mode(mode))
            rows.emplace_back(std::move(service), std::move(mode));
    }
    return rows;
}

bool gale_key_holds_no_grant(const GaleKeyReply& r, const std::string& mode) {
    // greybeard-ale tools/gale_key.py, the key under a grant:
    //   raise Refused(f"no standing grant for {standing}: the operator's y when turning it on grants it")
    // answered {"ok": false, "exit": EXIT_REFUSED (2), "reason": ...}. Exit 2
    // is every refusal (docs/gale-tx.md, Command line), so the wording is the
    // only mark. Bound to the mode asked for, so gale-key's other "no standing
    // grant for amateur_auto" refusal can't turn a MARS mode off.
    constexpr int kRefused = 2;
    return r.answered && !r.ok && r.exit == kRefused && r.reason.rfind("no standing grant for " + mode, 0) == 0;
}

bool controller_busy(const GaleKeyReply& r) {
    // greybeard-ale tools/gale_key.py one(), while keyed: every cmd but status
    // is answered {"ok": false, "exit": EXIT_REFUSED, "reason": "busy: keyed"},
    // and the controller passes gale-key's reply on unchanged.
    return r.answered && !r.ok && r.reason.rfind("busy:", 0) == 0;
}

// The controller is up and gale-key is not yet (a start of the computer): no
// grant is known to be off, so a revoke answered so is asked again.
bool keyer_not_up(const GaleKeyReply& r) {
    return r.answered && !r.ok && (r.reason.rfind("gale-key did not answer (FileNotFoundError", 0) == 0 ||
                                   r.reason.rfind("gale-key did not answer (ConnectionRefusedError", 0) == 0);
}

std::string without_iso_times(const std::string& s) {
    static const std::regex iso(
        R"((^|[^0-9A-Za-z.])\d{4}-\d{2}-\d{2}T\d{2}:\d{2}(?::\d{2}(?:[.,]\d+)?)?(?:Z|[+-]\d{2}:?\d{2})?(?![0-9A-Za-z]|\.\d))");
    return std::regex_replace(s, iso, "$1a time");
}

std::string no_frequency(const std::string& text) {
    const std::string s = without_iso_times(text);
    // A bare number of six digits or more standing on its own is taken as a
    // frequency in Hz. One joined to a name (a burst's time stamp, a path's
    // number) is not: those are bounded by a letter, -, _, /, . or :.
    auto joins = [](char c) {
        return std::isalpha(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '/' || c == '.' || c == ':';
    };
    bool hz = false;
    for (size_t i = 0; i < s.size() && !hz;) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) ++j;
        if (j - i >= 6 && (i == 0 || !joins(s[i - 1])) && (j == s.size() || !joins(s[j]))) hz = true;
        i = j;
    }
    if (hz || looks_like_frequency(s)) return "(gale-key's text named a frequency; not shown)";
    return text;
}

// ------------------------------------------------------------------ reception

std::string label_only(const std::string& s) { return no_frequency(s) == s ? s : std::string(); }

std::string iso_utc_ms(double t) {
    if (!(t > 0)) return "";
    const long long ms = static_cast<long long>(t * 1000.0 + 0.5);
    const time_t secs = static_cast<time_t>(ms / 1000);
    struct tm tm {};
    gmtime_r(&secs, &tm);
    char buf[96];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, static_cast<int>(ms % 1000));
    return buf;
}

bool mode_rate(const std::string& mode, double* rate_bps, std::string* interleave) {
    if (mode.size() < 2) return false;
    const char il = static_cast<char>(std::toupper(static_cast<unsigned char>(mode.back())));
    if (il != 'S' && il != 'L' && il != 'H' && il != 'V') return false;
    const std::string digits = mode.substr(0, mode.size() - 1);
    if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos) return false;
    if (rate_bps) *rate_bps = std::stod(digits);
    if (interleave) *interleave = (il == 'S' || il == 'L') ? std::string(1, il) : std::string();
    return true;
}

std::string heard_none_why(const std::string& service) {
    return "the controller's status named no burst with this sha256 on " + service;
}

namespace {
bool reception_interleave(const std::string& waveform, const std::string& il) {
    return il == "S" || il == "L" || (waveform == "110D" && (il == "U" || il == "M"));
}

bool hex64(const std::string& s) {
    return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}
std::string number_text(double v, bool whole) {
    char buf[40];
    if (whole) std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(v < 0 ? v - 0.5 : v + 0.5));
    else std::snprintf(buf, sizeof buf, "%.1f", v);
    return buf;
}
}  // namespace

void complete_reception_mode(Reception& r) {
    if (!reception_interleave(r.waveform, r.interleave)) r.interleave.clear();
    if (r.waveform == "110D") {
        if (r.interleave.empty() && (r.mode.size() == 3 || r.mode.size() == 4) && r.mode.front() == 'D') {
            const std::string wid = r.mode.substr(1, r.mode.size() - 2);
            const std::string il(1, r.mode.back());
            if (wid.find_first_not_of("0123456789") == std::string::npos &&
                (wid.size() == 1 || (wid >= "10" && wid <= "13")) &&
                reception_interleave(r.waveform, il))
                r.interleave = il;
        }
        return;
    }
    double rate = 0;
    std::string il;
    if (!mode_rate(r.mode, &rate, &il)) return;
    // Controller S/L reports keep their own fields. Capture listings may omit them.
    if (il.empty() ? r.waveform != "110A" : r.report != "capture") return;
    if (!r.has_rate) {
        r.has_rate = true;
        r.rate_bps = rate;
    }
    if (r.interleave.empty()) r.interleave = il;
}

std::vector<HeardEntry> heard_entries(const JsonValue& body, bool* has_list) {
    std::vector<HeardEntry> out;
    const JsonValue* h = member(body, "heard");
    if (has_list) *has_list = h && h->is_array();
    if (!h || !h->is_array()) return out;
    auto num = [](const JsonValue& e, const char* k, double* v) {
        const JsonValue* x = member(e, k);
        if (!x || x->type != JsonValue::Type::Number) return false;
        *v = x->n;
        return true;
    };
    for (auto& e : h->arr) {
        if (!e.is_object()) continue;
        HeardEntry x;
        double v = 0;
        if (!num(e, "seq", &v) || v < 1) continue;
        x.seq = static_cast<long long>(v);
        x.boot = text_of(e, "boot");
        x.sha256 = text_of(e, "sha256");
        for (auto& c : x.sha256) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (x.boot.empty() || !hex64(x.sha256)) continue;
        if (num(e, "bytes", &v)) x.bytes = static_cast<long long>(v);
        if (num(e, "delivered", &v)) x.delivered = static_cast<long long>(v);
        x.service = text_of(e, "service");
        // A table label or null, never a dial: anything that reads as a frequency is null.
        x.channel = label_only(text_of(e, "channel"));
        x.radio = label_only(text_of(e, "radio"));
        x.waveform = label_only(text_of(e, "waveform"));
        x.mode = label_only(text_of(e, "mode"));
        const std::string il = text_of(e, "interleave");
        if (reception_interleave(x.waveform, il)) x.interleave = il;
        if (num(e, "rate_bps", &v) && v > 0) {
            x.has_rate = true;
            x.rate_bps = v;
        }
        if (num(e, "quality_db", &v)) {
            x.has_quality = true;
            x.quality_db = v;
        }
        x.carrier_utc = label_only(text_of(e, "carrier_utc"));
        x.last_data_utc = label_only(text_of(e, "last_data_utc"));
        x.no_carrier_utc = label_only(text_of(e, "no_carrier_utc"));
        if (const auto* voice = member(e, "voice"); voice && x.waveform == "110A" &&
            num(*voice, "seconds", &v) && v > 0 && v <= 120) {
            const auto profile = text_of(*voice, "profile");
            if ((profile == "codec2-700c" && x.mode == "1200S") ||
                (profile == "melpe-600" && (x.mode == "600S" || x.mode == "600H")) ||
                (profile == "melpe-1200" && (x.mode == "1200S" || x.mode == "1200H")) ||
                (profile == "melpe-2400" && (x.mode == "2400S" || x.mode == "2400V")))
                x.voice = VoiceReception{profile, x.boot, x.seq, v};
        }
        if (const auto* check = member(e, "check"); check && check->is_object()) {
            const std::string state = text_of(*check, "state");
            x.check.state = check_rank(state) < 0 || state == "no_result" ? "none" : state;
            x.check.why = no_frequency(text_of(*check, "why"));
            if (num(*check, "verified", &v) && v >= 0) x.check.verified = static_cast<long long>(v);
            if (num(*check, "bytes", &v) && v >= 0) x.check.bytes = static_cast<long long>(v);
        }
        out.push_back(std::move(x));
    }
    return out;
}

int check_rank(const std::string& state) {
    static const char* kOrder[] = {"waiting", "no_result", "none", "other", "part", "good", "wrong"};
    for (int i = 0; i < 7; ++i)
        if (state == kOrder[i]) return i;
    return -1;
}

Reception reception_of(const HeardEntry& e) {
    Reception r;
    r.voice = e.voice;
    r.check = e.check;
    r.report = "controller";
    r.service = e.service;
    r.channel = e.channel;
    r.radio = e.radio;
    r.waveform = e.waveform.empty() ? std::string("110A (assumed)") : e.waveform;
    r.mode = e.mode;
    r.interleave = e.interleave;
    r.has_rate = e.has_rate;
    r.rate_bps = e.rate_bps;
    r.has_quality = e.has_quality;
    r.quality_db = e.quality_db;
    r.start_utc = e.carrier_utc;
    r.end_utc = !e.no_carrier_utc.empty() ? e.no_carrier_utc : e.last_data_utc;
    complete_reception_mode(r);
    return r;
}

Reception reception_none(const std::string& service, const std::string& why) {
    Reception r;
    r.report = "none";
    r.why = why;
    r.service = service;
    r.waveform = "110A (assumed)";
    return r;
}

std::string reception_json(const Reception& r) {
    JsonWriter w;
    w.begin_object().field("report", r.report);
    if (!r.why.empty()) w.field("why", no_frequency(r.why));
    auto text = [&](const char* k, const std::string& v) {
        const std::string t = label_only(v);
        if (t.empty()) w.field_null(k);
        else w.field(k, t);
    };
    text("service", r.service);
    text("channel", r.channel);
    text("radio", r.radio);
    text("waveform", r.waveform);
    text("mode", r.mode);
    if (r.has_rate) w.raw("rate_bps", number_text(r.rate_bps, true));
    else w.field_null("rate_bps");
    text("interleave", reception_interleave(r.waveform, r.interleave) ? r.interleave : std::string());
    if (r.has_quality) w.raw("quality_db", number_text(r.quality_db, false));
    else w.field_null("quality_db").field("quality_note", kNoQuality);
    text("start_utc", r.start_utc);
    text("end_utc", r.end_utc);
    if (r.voice) {
        w.begin_object("voice").field("profile", r.voice->profile).field("boot", r.voice->boot)
            .field("seq", r.voice->seq).raw("seconds", std::to_string(r.voice->seconds)).end_object();
    }
    w.end_object();
    return w.str();
}

std::vector<HeardMatcher::Taken> HeardMatcher::take(const std::vector<HeardEntry>& heard,
                                                    const std::vector<HeardWait>& waits,
                                                    std::vector<std::string>* log) {
    auto say = [&](const std::string& s) {
        if (log) log->push_back(s);
    };
    const std::string newest = heard.empty() ? boot_ : heard.front().boot;
    if (!known_) {
        // The first answered read: what is there already was heard before
        // this core started, except one entry for each indication already waiting.
        known_ = true;
        boot_ = newest;
        std::map<std::string, std::vector<long long>> seqs;
        for (auto& e : heard)
            if (e.boot == boot_ && e.delivered > 0) seqs[e.service].push_back(e.seq);
        std::map<std::string, size_t> waiting;
        for (auto& w : waits) ++waiting[w.service];
        std::string floors;
        for (auto& [svc, v] : seqs) {
            std::sort(v.rbegin(), v.rend());
            const size_t p = waiting[svc];
            floor_[svc] = p < v.size() ? v[p] : 0;
            floors += (floors.empty() ? "" : ", ") + svc + " " + std::to_string(floor_[svc]);
        }
        if (!boot_.empty())
            say("the station controller's heard list: boot " + no_frequency(boot_) + "; entries up to seq " +
                (floors.empty() ? std::string("0") : floors) + " were heard before this start and are not taken");
    } else if (newest != boot_) {
        say("the station controller started again (boot " + no_frequency(newest) + ", was " +
            (boot_.empty() ? std::string("none seen") : no_frequency(boot_)) + "): every seq floor goes back to 0");
        boot_ = newest;
        floor_.clear();
    }
    std::vector<Taken> out;
    std::map<std::string, bool> held;  // a service whose oldest wait is not matched yet
    for (auto& w : waits) {
        if (held[w.service]) continue;
        // An entry under this sha256 in another service: refused, never taken.
        for (auto& e : heard) {
            if (e.boot != boot_ || e.sha256 != w.sha256 || e.service == w.service) continue;
            const std::string k = "r|" + e.boot + "|" + std::to_string(e.seq);
            if (told_[k]) continue;
            told_[k] = true;
            say("the station controller's heard entry seq " + std::to_string(e.seq) + " names service " +
                no_frequency(e.service) + ", not " + w.service + " whose socket the burst came on; refused");
        }
        std::vector<const HeardEntry*> cands;
        for (auto& e : heard)
            if (e.boot == boot_ && e.service == w.service && e.delivered > 0 && e.seq > floor(w.service))
                cands.push_back(&e);
        std::sort(cands.begin(), cands.end(), [](const HeardEntry* a, const HeardEntry* b) { return a->seq < b->seq; });
        const HeardEntry* hit = nullptr;
        for (const HeardEntry* c : cands)
            if (c->sha256 == w.sha256) {
                hit = c;
                break;
            }
        if (!hit) {
            if (!w.final) held[w.service] = true;  // its entry may come: the later ones wait behind it
            continue;
        }
        for (const HeardEntry* c : cands) {
            if (c->seq >= hit->seq) break;
            const std::string k = "p|" + c->boot + "|" + std::to_string(c->seq);
            if (told_[k]) continue;
            told_[k] = true;
            say("the station controller's heard entry seq " + std::to_string(c->seq) + " on " + w.service +
                " matched no indication the core took (its sha256 differs); passed over");
        }
        floor_[w.service] = hit->seq;
        out.push_back(Taken{w.id, *hit});
    }
    if (told_.size() > 400) told_.clear();
    return out;
}

// ------------------------------------------------------------------ GaleKey

GaleKey::GaleKey(std::shared_ptr<GaleKeyLink> link, std::string outbox_dir)
    : link_(std::move(link)), outbox_(std::move(outbox_dir)) {
    clock_ = [] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    thread_ = std::thread([this] { worker(); });
    check_thread_ = std::thread([this] { check_worker(); });
    busy_thread_ = std::thread([this] { busy_worker(); });
    std::lock_guard<std::mutex> g(g_reg_mu);
    registry().insert(this);
}

GaleKey::~GaleKey() {
    {
        std::lock_guard<std::mutex> g(g_reg_mu);
        registry().erase(this);
    }
    halt();
}

void GaleKey::halt() {
    {
        std::lock_guard<std::mutex> g(mu_);
        stop_ = true;
        jobs_.clear();
        sis_result_ = nullptr;  // no SIS answer reaches a core going away
        sis_rx_ = nullptr;      // nor received traffic
        sis_check_ = nullptr;
    }
    cv_.notify_all();
    check_cv_.notify_all();
    if (check_thread_.joinable() && check_thread_.get_id() != std::this_thread::get_id()) check_thread_.join();
    busy_cv_.notify_all();
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
    // A grant or revoke still answered busy is not asked again: the core is going away.
    if (busy_thread_.joinable() && busy_thread_.get_id() != std::this_thread::get_id()) busy_thread_.join();
    if (sis_) sis_->stop();
}

namespace {
// An answered y whose time ended while it waited for the message store.
constexpr const char* kAnsweredExpired = "the y's time ended before it keyed";
}  // namespace

void GaleKey::set_clock(std::function<double()> clock) {
    std::lock_guard<std::mutex> g(mu_);
    clock_ = std::move(clock);
}

void GaleKey::set_log(std::function<void(const std::string&, const std::string&)> log) {
    std::lock_guard<std::mutex> g(mu_);
    log_ = std::move(log);
}

void GaleKey::set_unanswered(Unanswered f) {
    std::lock_guard<std::mutex> g(mu_);
    unanswered_ = std::move(f);
}

GaleKey::NoKey::NoKey(GaleKey& k, std::string msg_id) : k_(k), id_(std::move(msg_id)) {
    std::lock_guard<std::mutex> g(k_.mu_);
    k_.no_key_.insert(id_);
    for (auto it = k_.held_.begin(); it != k_.held_.end();)
        it = it->second.answered && it->second.item.msg_id == id_ ? k_.held_.erase(it) : std::next(it);
}

GaleKey::NoKey::~NoKey() {
    std::lock_guard<std::mutex> g(k_.mu_);
    k_.no_key_.erase(k_.no_key_.find(id_));
}

void GaleKey::gone(const Held& h, const char* why) {
    if (h.kind == "air") gone_.emplace_back(h.item, why);
}

void GaleKey::tell_gone() {
    std::vector<std::pair<KeyItem, std::string>> v;
    Unanswered f;
    {
        std::lock_guard<std::mutex> g(mu_);
        v.swap(gone_);
        f = unanswered_;
    }
    if (f)
        for (auto& [item, why] : v) f(item, why);
}

void GaleKey::set_around(Around around) {
    std::lock_guard<std::mutex> g(mu_);
    around_ = std::move(around);
}

uint64_t GaleKey::emcon_period() {
    std::lock_guard<std::mutex> g(mu_);
    return emcon_period_;
}

bool GaleKey::emcon_since(uint64_t period) { return emcon_period() != period; }

void GaleKey::drop_for_emcon() {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    ++emcon_period_;
    drop_expired();
    for (auto it = held_.begin(); it != held_.end();) {
        if (it->second.kind == "step" && !keying_step(it->second.step)) {
            ++it;
            continue;
        }
        gone(it->second, it->second.answered ? "EMCON ended the y before it keyed" : "EMCON was switched on");
        emcon_dropped_[it->first] = it->second.until;
        it = held_.erase(it);
    }
}

bool GaleKey::dropped_for_emcon(const std::string& prepare_id) {
    std::lock_guard<std::mutex> g(mu_);
    const auto d = emcon_dropped_.find(prepare_id);
    return d != emcon_dropped_.end() && clock_() <= d->second;
}

GaleKey::Sending::Sending(GaleKey& k, uint64_t period) : k_(k) {
    std::lock_guard<std::mutex> g(k_.mu_);
    ok_ = period == k_.emcon_period_;
    if (ok_) ++k_.sending_;
}

GaleKey::Sending::~Sending() {
    if (!ok_) return;
    std::lock_guard<std::mutex> g(k_.mu_);
    --k_.sending_;
}

bool GaleKey::sending() {
    std::lock_guard<std::mutex> g(mu_);
    return sending_ > 0;
}

GaleKeyReply GaleKey::send_key(const KeyItem& it, const std::string& request, const std::string& sha256,
                                  const std::string& standing, const uint64_t* period) {
    Around a;
    {
        std::lock_guard<std::mutex> g(mu_);
        a = around_;
    }
    // The local SIS binding supplies the standing mode for an automatic send.
    std::function<GaleKeyReply()> send = [this, &request] { return ask(request); };
    if (sis_) send = [this, &it, &standing, &sha256, period] { return submit_sis(it, standing, sha256, period); };
    // Looked at as late as can be: after around, which may wait.
    if (period)
        send = [this, send, period] {
            Sending s(*this, *period);
            return s.ok() ? send() : not_reached(kEmconSince);
        };
    if (!a) return send();
    return a(it, send);
}

void GaleKey::note(const std::string& msg_id, const std::string& text) {
    std::function<void(const std::string&, const std::string&)> f;
    {
        std::lock_guard<std::mutex> g(mu_);
        f = log_;
    }
    if (f) f(msg_id, text);
}

GaleKeyReply GaleKey::ask(const std::string& request) {
    GaleKeyReply r = link_ ? link_->call(request) : not_reached("no controller socket is set (controller-socket)");
    std::lock_guard<std::mutex> g(mu_);
    // The controller answers when it accepts: a reply later than the timeout
    // is a controller that took the request and is stuck, not one gone.
    last_ = r.answered ? "answering" : r.reached ? "busy" : "not answering";
    last_why_ = r.answered ? std::string() : no_frequency(r.reason);
    return r;
}

GaleKeyReply GaleKey::ask_within(const std::string& request, int timeout_ms) {
    return link_ ? link_->call_within(request, timeout_ms) : not_reached("no controller socket is set (controller-socket)");
}

std::string GaleKey::last_state(std::string* why) {
    std::lock_guard<std::mutex> g(mu_);
    if (why) *why = last_why_;
    return last_;
}

std::string GaleKey::wav_path(const std::string& burst) const {
    std::error_code ec;
    fs::path p = fs::absolute(fs::path(outbox_) / burst, ec);
    return (ec ? fs::path(outbox_) / burst : p).lexically_normal().string();
}

std::string GaleKey::air_request(const char* cmd, const KeyItem& it, const std::string& control,
                                 const std::string& extra) const {
    // D.4.2.8.3: the message, carried unopened, and its control information.
    JsonWriter m;
    m.begin_object().field("wav", wav_path(it.burst)).end_object();
    JsonWriter c;
    c.begin_object()
        .field("to", it.to)
        .field("service", it.service)
        .field("channel", it.channel)
        .field("kind", "air")
        .field("control", control)
        .field("final", false)
        .end_object();
    std::string ctl = c.str();
    if (!extra.empty()) ctl = ctl.substr(0, ctl.size() - 1) + "," + extra + "}";
    JsonWriter w;
    w.begin_object().field("cmd", cmd).raw("message", m.str()).raw("control", ctl).end_object();
    return w.str();
}

std::string GaleKey::new_id(const char* prefix) {
    static const char* hex = "0123456789abcdef";
    std::random_device rd;
    std::string id = prefix;
    for (int i = 0; i < 16; ++i) id += hex[rd() & 15];
    return id;
}

void GaleKey::drop_expired() {
    const double now = clock_();
    for (auto it = emcon_dropped_.begin(); it != emcon_dropped_.end();)
        it = now > it->second ? emcon_dropped_.erase(it) : std::next(it);
    for (auto it = held_.begin(); it != held_.end();) {
        if (now > it->second.until) {
            gone(it->second, it->second.answered ? kAnsweredExpired : "the y expired unanswered");
            it = held_.erase(it);
        } else {
            ++it;
        }
    }
}

size_t GaleKey::held() {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    drop_expired();
    return held_.size();
}

GaleKey::Prepared GaleKey::prepare(const KeyItem& it) {
    TellGone tg{*this};
    if (sis_) return prepare_sis(it);
    Prepared p;
    const uint64_t period = emcon_period();
    // gale-key binds its token to the WAV's bytes, so a prepare is only for a
    // burst already whole in the outbox, never for the next one written.
    const std::string wav = wav_path(it.burst);
    std::string bytes;
    if (it.burst.empty() || !read_whole(wav, bytes) || bytes.empty()) {
        p.error = (it.burst.empty() ? std::string("no burst") : it.burst) +
                  " is not in the outbox: nothing to prepare (a prepare is only for a burst already written)";
        return p;
    }
    const std::string digest = sha256_hex(bytes);
    GaleKeyReply r = ask(air_request("prepare", it, "local", ""));
    if (!r.answered) {
        p.error = "not prepared: " + no_frequency(r.reason);
        return p;
    }
    if (!r.ok) {
        p.error = "the controller refused: " + no_frequency(r.reason.empty() ? "no reason given" : r.reason);
        return p;
    }
    const std::string token = text_of(r.body, "token");
    if (token.empty()) {
        p.error = "the controller answered ok but gave no token: nothing to confirm";
        return p;
    }
    const JsonValue* c = member(r.body, "confirm");
    static const JsonValue none;
    const JsonValue& cf = c && c->is_object() ? *c : none;
    // The core's own channel label and service are what was asked for; the
    // controller's summary must agree, or the y would confirm something else.
    // `world` is read as `service` for one release.
    std::string cs = text_of(cf, "service");
    if (cs.empty()) cs = text_of(cf, "world");
    const std::string cc = text_of(cf, "channel");
    if ((!cs.empty() && cs != it.service) || (!cc.empty() && cc != it.channel)) {
        p.error = "the controller's summary names another service or channel than the core asked for: not held";
        return p;
    }
    // The summary for the kiosk: only fields it shows, only values it knows.
    JsonWriter w;
    w.begin_object()
        .field("kind", "air")
        .field("service", it.service)
        .field("world", it.service)
        .field("channel", no_frequency(it.channel));
    const std::string control = text_of(cf, "control");
    w.field("control", one_of(control, {"local", "automatic"}) ? control : std::string("local"));
    if (const JsonValue* id = member(cf, "id"); id && id->type == JsonValue::Type::Bool) w.field("id", id->b);
    const std::string ptt = text_of(cf, "ptt");
    if (one_of(ptt, {"rts", "dtr", "cat"})) w.field("ptt", ptt);
    w.field("msg_id", it.msg_id).field("burst", it.burst).end_object();

    double life = kGaleKeyTokenS;
    if (const JsonValue* e = member(r.body, "expires_s"); e && e->type == JsonValue::Type::Number && e->n > 0)
        life = std::min(life, e->n);
    Held h;
    h.kind = "air";
    h.item = it;
    h.wav = wav;
    h.sha256 = digest;
    h.conn = KeyConnection::current();
    h.token = token;
    h.emcon = period;
    {
        std::lock_guard<std::mutex> g(mu_);
        drop_expired();
        if (period != emcon_period_) {
            p.error = kEmconSince;
            return p;
        }
        for (auto x = held_.begin(); x != held_.end();) {
            if (x->second.kind == "air" && x->second.item.burst == it.burst) x = held_.erase(x);
            else ++x;
        }
        h.id = new_id();
        h.at = clock_();
        h.until = h.at + life;
        held_[h.id] = h;
    }
    p.ok = true;
    p.prepare_id = h.id;
    p.expires_s = static_cast<int>(life);
    p.confirm = w.str();
    note(it.msg_id, "the controller prepared " + it.burst + " (" + shown_(it.service) + ") on " + it.channel +
                        " for the operator's y");
    return p;
}

GaleKey::Prepared GaleKey::prepare_standing(const std::string& mode, const std::string& service) {
    TellGone tg{*this};
    Prepared p;
    if (!core_standing_mode(mode)) {
        p.error = "mode is machine, routing, auto_qsl, ale or ale_follow_on";
        return p;
    }
    // The table decides (docs/api.md, "Automatic modes come from the table").
    if (service.empty()) {
        p.error = "service not given: a standing mode is for one service";
        return p;
    }
    if (std::string why = allow_standing_ ? allow_standing_(mode, service) : std::string("no service tables");
        !why.empty()) {
        p.error = "service " + no_frequency(shown_(service)) + ": " + why;
        return p;
    }
    // Also with link = controller: a grant carries the token of gale-key's
    // standing prepare, so prepare kind standing:MODE stays on the local socket
    // (greybeard-ale docs/station-controller.md, Network management).
    const uint64_t period = emcon_period();
    JsonWriter w0;
    w0.begin_object().field("cmd", "prepare").field("kind", "standing:" + mode).field("service", service).end_object();
    GaleKeyReply r = ask(w0.str());
    // While gale-key keys it answers busy (#27): asked again, for as long as
    // the kiosk waits for this reply. No token is taken, so none can be lost.
    const auto t0 = std::chrono::steady_clock::now();
    int busy = 0;
    while (controller_busy(r) &&
           std::chrono::steady_clock::now() - t0 < std::chrono::duration<double>(kBusyInlineS)) {
        ++busy;
        std::this_thread::sleep_for(std::chrono::milliseconds(kBusyRetryMs));
        r = ask(w0.str());
    }
    if (!r.answered) {
        p.error = "not prepared: " + no_frequency(r.reason);
        return p;
    }
    if (controller_busy(r)) {
        p.error = "the controller refused: " + no_frequency(r.reason) + " (asked " + std::to_string(busy + 1) +
                  " times: gale-key is keying): ask again once the key is down";
        note("", "standing " + mode + " (" + shown_(service) + ") not prepared: the controller answered " +
                     no_frequency(r.reason) + " for " + std::to_string(static_cast<int>(kBusyInlineS)) + " s");
        return p;
    }
    if (!r.ok) {
        p.error = "the controller refused: " + no_frequency(r.reason.empty() ? "no reason given" : r.reason);
        return p;
    }
    const std::string token = text_of(r.body, "token");
    if (token.empty()) {
        p.error = "the controller answered ok but gave no token: nothing to confirm";
        return p;
    }
    const JsonValue* c = member(r.body, "confirm");
    static const JsonValue none;
    const JsonValue& cf = c && c->is_object() ? *c : none;
    std::string cs = text_of(cf, "service");
    if (cs.empty()) cs = text_of(cf, "world");
    if (!cs.empty() && cs != service) {
        p.error = "the controller's summary names service " + no_frequency(cs) + ", not " + service + ": not held";
        return p;
    }
    JsonWriter w;
    w.begin_object()
        .field("kind", "standing")
        .field("mode", mode)
        .field("service", service)
        .field("world", service)
        .end_object();
    double life = kGaleKeyTokenS;
    if (const JsonValue* e = member(r.body, "expires_s"); e && e->type == JsonValue::Type::Number && e->n > 0)
        life = std::min(life, e->n);
    Held h;
    h.kind = "standing";
    h.mode = mode;
    h.service = service;
    h.conn = KeyConnection::current();
    h.token = token;
    h.emcon = period;
    {
        std::lock_guard<std::mutex> g(mu_);
        drop_expired();
        if (period != emcon_period_) {
            p.error = kEmconSince;
            return p;
        }
        h.id = new_id();
        h.at = clock_();
        h.until = h.at + life;
        held_[h.id] = h;
    }
    p.ok = true;
    p.prepare_id = h.id;
    p.expires_s = static_cast<int>(life);
    p.confirm = w.str();
    note("", "the controller prepared standing " + mode + " (" + shown_(service) + ") for the operator's y");
    return p;
}

bool GaleKey::take(const std::string& prepare_id, Held& out, std::string* error, bool step) {
    return take_kind(prepare_id, step ? "step" : "", out, error);
}

bool GaleKey::take_ale_call(const std::string& prepare_id, Held& out, std::string* error) {
    return take_kind(prepare_id, "ale_call", out, error);
}

namespace {
bool order_kind(const std::string& kind) { return kind == "retransmit" || kind == "roundtrip_start"; }
// The kinds a confirm takes: "step", "ale_call", an order's own, or "" for air and standing.
std::string confirm_kind(const std::string& kind) {
    return kind == "step" || kind == "ale_call" || order_kind(kind) ? kind : std::string();
}
std::string confirm_call(const std::string& kind) {
    return kind == "step" ? "step_confirm" : kind == "ale_call" ? "ale_call_confirm"
                                                                : order_kind(kind) ? kind : "key_confirm";
}
std::string dialog_of(const std::string& kind) {
    return kind == "step" ? "a step's dialog" : kind == "ale_call" ? "an ALE call's dialog"
                          : order_kind(kind) ? "a " + kind + " dialog" : "";
}
}  // namespace

bool GaleKey::answer(const std::string& prepare_id, Held& out, std::string* error) {
    return take_kind(prepare_id, "", out, error, true);
}

bool GaleKey::answered(const std::string& prepare_id, bool use, std::string* error) {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    const auto it = held_.find(prepare_id);
    if (it == held_.end()) {
        const auto d = emcon_dropped_.find(prepare_id);
        if (error)
            *error = d != emcon_dropped_.end() && clock_() <= d->second
                         ? kEmconSince
                         : "no such y dialog held (cancelled, used or expired): open it again";
        return false;
    }
    if (no_key_.count(it->second.item.msg_id)) {
        held_.erase(it);
        if (error) *error = "no such y dialog held (cancelled, used or expired): open it again";
        return false;
    }
    if (clock_() > it->second.until) {
        gone(it->second, kAnsweredExpired);
        held_.erase(it);
        if (error) *error = "that y dialog has expired (gale-key's token lasts 120 s): open it again";
        return false;
    }
    if (use) held_.erase(it);
    return true;
}

bool GaleKey::take_kind(const std::string& prepare_id, const std::string& want, Held& out, std::string* error,
                        bool keep) {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    auto it = held_.find(prepare_id);
    if (it == held_.end() || it->second.answered) {
        const auto d = emcon_dropped_.find(prepare_id);
        if (error)
            *error = d != emcon_dropped_.end() && clock_() <= d->second
                         ? kEmconSince
                         : "no such y dialog held (cancelled, used or expired): open it again";
        return false;
    }
    if (const std::string have = confirm_kind(it->second.kind); have != want) {
        if (error) {
            const std::string with = std::string(": confirm it with ") + confirm_call(have);
            *error = want == "step"       ? "that is not a step's dialog" + with
                     : want == "ale_call" ? "that is not an ALE call's dialog" + with
                     : order_kind(want)   ? "that is not a " + want + " dialog" + with
                                          : "that is " + dialog_of(have) + with;
        }
        return false;
    }
    const double now = clock_();
    if (now > it->second.until) {
        gone(it->second, "the y expired unanswered");
        held_.erase(it);
        if (error) *error = "that y dialog has expired (gale-key's token lasts 120 s): open it again";
        return false;
    }
    if (it->second.conn != 0 && it->second.conn != KeyConnection::current()) {
        if (error) *error = "that y dialog was opened on another connection: confirm it there, or open it again here";
        return false;
    }
    if (now - it->second.at < kGaleKeySoonestS) {
        if (error) *error = "too soon after the prompt (under 0.5 s): gale-key would refuse it; still held";
        return false;
    }
    out = it->second;
    if (keep) it->second.answered = true;
    else held_.erase(it);
    return true;
}

bool GaleKey::cancel(const std::string& prepare_id, bool unanswered) {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    drop_expired();
    auto it = held_.find(prepare_id);
    if (it == held_.end() || it->second.kind == "step" || it->second.kind == "ale_call") return false;
    if (unanswered) gone(it->second, "the operator answered n");
    held_.erase(it);
    return true;
}

std::string GaleKey::hold_order(const std::string& order, const std::string& binding, uint64_t period,
                                 int* expires_s) {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    drop_expired();
    if (!order_kind(order) || period != emcon_period_) return "";
    Held h;
    h.kind = order;
    h.phrase = binding;
    h.emcon = period;
    h.conn = KeyConnection::current();
    for (auto x = held_.begin(); x != held_.end();) {
        if (x->second.kind == order && x->second.conn == h.conn) x = held_.erase(x);
        else ++x;
    }
    h.id = new_id("OQ-");
    h.at = clock_();
    h.until = h.at + kGaleKeyTokenS;
    if (expires_s) *expires_s = static_cast<int>(kGaleKeyTokenS);
    held_[h.id] = h;
    return h.id;
}

bool GaleKey::take_order(const std::string& order, const std::string& prepare_id, Held& out, std::string* error) {
    return take_kind(prepare_id, order, out, error);
}

double GaleKey::now() {
    std::lock_guard<std::mutex> g(mu_);
    return clock_();
}

std::string GaleKey::hold_step(Held h, double sent_at, double life_s, int* expires_s) {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    drop_expired();
    if (keying_step(h.step) && h.emcon != emcon_period_) return "";
    for (auto x = held_.begin(); x != held_.end();) {
        if (x->second.kind == "step" && x->second.step == h.step) x = held_.erase(x);
        else ++x;
    }
    h.kind = "step";
    h.conn = KeyConnection::current();
    h.id = new_id("SP-");
    h.at = clock_();
    h.until = sent_at + std::min(life_s, kGaleKeyTokenS);
    if (expires_s) *expires_s = std::max(0, static_cast<int>(h.until - h.at));
    held_[h.id] = h;
    return h.id;
}

GaleKey::StepDrop GaleKey::cancel_step(const std::string& prepare_id) {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    drop_expired();
    auto it = held_.find(prepare_id);
    if (it == held_.end() || it->second.kind != "step") return StepDrop::none;
    if (it->second.conn != 0 && it->second.conn != KeyConnection::current()) return StepDrop::other_connection;
    held_.erase(it);
    return StepDrop::dropped;
}

std::string GaleKey::hold_ale_call(Held h, int* expires_s) {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    drop_expired();
    if (h.emcon != emcon_period_) return "";
    h.kind = "ale_call";
    h.conn = KeyConnection::current();
    h.token.clear();
    for (auto x = held_.begin(); x != held_.end();) {
        if (x->second.kind == "ale_call" && x->second.conn == h.conn) x = held_.erase(x);
        else ++x;
    }
    h.id = new_id("AC-");
    h.at = clock_();
    h.until = h.at + kGaleKeyTokenS;
    if (expires_s) *expires_s = static_cast<int>(kGaleKeyTokenS);
    held_[h.id] = h;
    return h.id;
}

GaleKey::StepDrop GaleKey::cancel_ale_call(const std::string& prepare_id) {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    drop_expired();
    auto it = held_.find(prepare_id);
    if (it == held_.end() || it->second.kind != "ale_call") return StepDrop::none;
    if (it->second.conn != 0 && it->second.conn != KeyConnection::current()) return StepDrop::other_connection;
    held_.erase(it);
    return StepDrop::dropped;
}

std::string GaleKey::held_step(const std::string& prepare_id) {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    drop_expired();
    auto it = held_.find(prepare_id);
    return it == held_.end() || it->second.kind != "step" ? std::string() : it->second.step;
}

bool GaleKey::keying_step_held() {
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    drop_expired();
    for (auto& [id, h] : held_)
        if (h.kind == "step" && (h.step == "bench" || h.step == "first_on_air")) return true;
    return false;
}

size_t GaleKey::drop_connection(unsigned long long conn) {
    if (conn == 0) return 0;
    TellGone tg{*this};
    std::lock_guard<std::mutex> g(mu_);
    size_t n = 0;
    for (auto it = held_.begin(); it != held_.end();) {
        if (it->second.conn == conn) {
            gone(it->second, "the y dialog's connection closed");
            it = held_.erase(it);
            ++n;
        } else {
            ++it;
        }
    }
    return n;
}

bool GaleKey::unchanged(const Held& h, std::string* error) const {
    std::string bytes;
    if (h.wav != wav_path(h.item.burst) || !read_whole(h.wav, bytes) || bytes.empty()) {
        if (error) *error = h.item.burst + " is no longer in the outbox: not keyed";
        return false;
    }
    if (sha256_hex(bytes) != h.sha256) {
        if (error) *error = h.item.burst + " changed since the y dialog opened (its sha256 differs): not keyed; open it again";
        return false;
    }
    return true;
}

GaleKeyReply GaleKey::key(const Held& h) {
    if (sis_) {
        // The y's sha256 goes with it: the bytes submitted are the bytes checked.
        GaleKeyReply r = send_key(h.item, "", h.sha256, "", &h.emcon);
        note(h.item.msg_id, "handed " + h.item.burst + " (" + shown_(h.item.service) + ") to the station controller on SAP 13 " +
                                "on the operator's y, for " + h.item.channel + ": " +
                                (r.reached ? std::string("its SIS answer decides") : no_frequency(r.reason)));
        return r;
    }
    JsonWriter t;
    t.begin_object().field("token", h.token).end_object();
    const std::string tok = t.str().substr(1, t.str().size() - 2);  // "token":"..."
    GaleKeyReply r = send_key(h.item, air_request("key", h.item, "local", tok), "", "", &h.emcon);
    note(h.item.msg_id, "handed " + h.item.burst + " to the controller on the operator's y: " +
                            (r.answered ? (r.ok && r.accepted ? std::string("it accepted it")
                                                              : "it answered " + no_frequency(r.reason))
                                        : no_frequency(r.reason)) +
                            "; its BURST.key.json decides");
    return r;
}

std::string GaleKey::grant_request(const Held& h) {
    JsonWriter w;
    w.begin_object()
        .field("cmd", "grant")
        .field("mode", h.mode)
        .field("service", h.service);
    if (!h.token.empty()) w.field("token", h.token);
    w.end_object();
    return w.str();
}

std::string GaleKey::revoke_request(const std::string& mode) {
    JsonWriter w;
    w.begin_object().field("cmd", "revoke").field("mode", mode).end_object();
    return w.str();
}

namespace {
std::string n_times(int n) { return std::to_string(n) + (n == 1 ? " time" : " times"); }
std::string n_secs(double s) { return std::to_string(static_cast<long long>(s + 0.5)) + " s"; }
}  // namespace

bool GaleKey::granted(const Held& h, const GaleKeyReply& r, int busy) {
    bool on = r.answered && r.ok, stale = false;
    const std::string after = busy ? " (after " + n_times(busy) + " busy: keyed)" : std::string();
    {
        std::lock_guard<std::mutex> g(mu_);
        if (on && h.emcon != emcon_period_) {
            stale = true;
            on = false;
        } else if (on) {
            if (h.mode == "machine") ++machine_epoch_;
            standing_[h.mode] = true;
            standing_service_[h.mode] = h.service;
            failed_.erase(h.mode);
        } else if (busy) {
            failed_[h.mode] = {h.service, "the controller refused it when asked again: " + no_frequency(r.reason)};
        }
    }
    note("", on ? "standing " + h.mode + " ON: the controller granted it on the operator's y" + after
                : "standing " + h.mode + " not granted: " + (stale ? std::string(kEmconSince) : no_frequency(r.reason)) + after);
    return !stale;
}

void GaleKey::revoked(const std::string& mode, const std::string& why, const GaleKeyReply& r, int busy) {
    if (mode == "all" && r.answered && r.ok) {
        std::lock_guard<std::mutex> g(mu_);
        ctl_.grants.clear();  // until its next report
    }
    note("", "standing " + mode + " OFF (" + why + "); the controller " +
                 (r.answered ? (r.ok ? std::string("revoked it") : "answered " + no_frequency(r.reason))
                             : no_frequency(r.reason)) +
                 (busy ? " (after " + n_times(busy) + " busy: keyed)" : std::string()));
}

GaleKeyReply GaleKey::grant(const Held& h) {
    const auto t0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> ol(order_mu_);
    bool behind = false, not_up = false;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (auto& b : busy_)
            if (b.cmd == "revoke" && (b.mode == "all" || b.mode == h.mode)) behind = true, not_up = b.not_up;
    }
    Busy b;
    b.cmd = "grant";
    b.h = h;
    b.since = now();
    if (behind) {
        // A revoke of this mode is still answered busy: it goes first.
        ol.unlock();
        GaleKeyReply r;
        r.reached = r.answered = true;
        r.reason = std::string(not_up ? "busy: the keying service is not up yet" : "busy: keyed") + ": a revoke of " +
                   h.mode + " is still being asked";
        return busy_wait(std::move(b), t0, r);
    }
    // Over the request and over the revoke of a grant EMCON overtook.
    Sending sending(*this, h.emcon);
    if (!sending.ok()) return emcon_refusal();
    GaleKeyReply r = ask(grant_request(h));
    ol.unlock();
    if (!controller_busy(r)) {
        if (granted(h, r, 0)) return r;
        revoke(h.mode, "EMCON on");
        return emcon_refusal();
    }
    b.busy = 1;
    return busy_wait(std::move(b), t0, r);
}

GaleKeyReply GaleKey::revoke(const std::string& mode, const std::string& why) {
    const auto t0 = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> ol(order_mu_);
    std::vector<std::string> dropped;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (mode == "all") {
            standing_.clear();
            standing_service_.clear();
            failed_.clear();
        } else {
            standing_.erase(mode);
            standing_service_.erase(mode);
            failed_.erase(mode);
        }
        // A grant still asked never lands after its revoke; an older revoke
        // this one covers is asked no more.
        for (auto it = busy_.begin(); it != busy_.end();) {
            const std::string m = it->cmd == "grant" ? it->h.mode : it->mode;
            if (mode == "all" || m == mode) {
                GaleKeyReply d;
                d.reached = d.answered = true;
                if (it->cmd == "grant") {
                    d.reason = "not granted: revoked (" + why + ") while the controller was busy";
                    dropped.push_back(m);
                } else {
                    d.pending = true;
                    d.reason = "busy: keyed: asked again as the revoke of " + mode;
                }
                if (it->waiter) busy_done_[it->id] = d;
                it = busy_.erase(it);
            } else {
                ++it;
            }
        }
    }
    busy_cv_.notify_all();
    GaleKeyReply r = ask(revoke_request(mode));
    ol.unlock();
    for (auto& m : dropped)
        note("", "standing " + m + ": the grant still being asked is dropped (" + why + "): it never lands");
    const bool not_up = keyer_not_up(r);
    if (!controller_busy(r) && !not_up) {
        revoked(mode, why, r, 0);
        return r;
    }
    Busy b;
    b.not_up = not_up;
    b.cmd = "revoke";
    b.mode = mode;
    b.why = why;
    b.since = now();
    b.busy = 1;
    return busy_wait(std::move(b), t0, r);
}

GaleKeyReply GaleKey::busy_wait(Busy b, std::chrono::steady_clock::time_point t0, const GaleKeyReply& last) {
    const std::string what = b.cmd == "grant" ? "standing " + b.h.mode + " not granted yet"
                                              : "standing " + b.mode + " OFF (" + b.why + ") here, not revoked yet";
    const std::string until =
        b.cmd == "grant" ? "until it grants it or the y's token runs out" : "until it revokes it, with no end";
    const bool not_up = b.cmd == "revoke" && b.not_up;
    unsigned long long id = 0;
    {
        std::unique_lock<std::mutex> lk(mu_);
        if (!stop_) {
            id = b.id = ++busy_n_;
            b.waiter = true;
            busy_.push_back(std::move(b));
        }
    }
    if (!id) {
        GaleKeyReply r = last;
        r.reason = no_frequency(last.reason) + ": not asked again (the core is stopping)";
        return r;
    }
    if (not_up)
        note("", "standing permissions are off here; the keying service is not up yet. The core asks it again");
    else
        note("", what + ": the controller answered " + no_frequency(last.reason) + "; asked again every " +
                     std::to_string(kBusyRetryMs) + " ms " + until);
    busy_cv_.notify_all();
    std::unique_lock<std::mutex> lk(mu_);
    const auto deadline = t0 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                   std::chrono::duration<double>(kBusyInlineS));
    busy_cv_.wait_until(lk, deadline, [&] { return stop_ || busy_done_.count(id) > 0; });
    if (auto it = busy_done_.find(id); it != busy_done_.end()) {
        GaleKeyReply r = it->second;
        busy_done_.erase(it);
        return r;
    }
    for (auto& x : busy_)
        if (x.id == id) x.waiter = false;  // answered from now on in the log and the status only
    GaleKeyReply r = last;
    r.pending = true;
    r.reason = no_frequency(last.reason) + ": the core asks again " + until;
    return r;
}

void GaleKey::busy_worker() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(mu_);
            busy_cv_.wait(lk, [this] { return stop_ || !busy_.empty(); });
            if (stop_) return;
            busy_cv_.wait_for(lk, std::chrono::milliseconds(kBusyRetryMs), [this] { return stop_; });
            if (stop_) return;
        }
        busy_pass();
    }
}

void GaleKey::busy_pass() {
    std::vector<unsigned long long> ids;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (auto& b : busy_) ids.push_back(b.id);
    }
    std::set<std::string> revoking;  // modes with a revoke still asked ahead ("all" for every one)
    for (unsigned long long id : ids) {
        std::unique_lock<std::mutex> ol(order_mu_);
        Busy b;
        double t = 0;
        {
            std::lock_guard<std::mutex> g(mu_);
            if (stop_) return;
            auto it = std::find_if(busy_.begin(), busy_.end(), [&](const Busy& x) { return x.id == id; });
            if (it == busy_.end()) continue;  // a revoke dropped it meanwhile
            b = *it;
            t = clock_();
        }
        auto settle = [&](const GaleKeyReply& r) {  // answered: out of the queue, its waiter told
            std::lock_guard<std::mutex> g(mu_);
            auto it = std::find_if(busy_.begin(), busy_.end(), [&](const Busy& x) { return x.id == id; });
            if (it == busy_.end()) return false;
            if (it->waiter) busy_done_[id] = r;
            busy_.erase(it);
            return true;
        };
        if (b.cmd == "grant") {
            if (revoking.count("all") || revoking.count(b.h.mode)) continue;  // its revoke goes first
            if (t >= b.h.until - kGrantMarginS) {
                // The y's token is spent: the grant is not asked again.
                GaleKeyReply r;
                r.reached = r.answered = true;
                r.reason = "the controller answered busy: keyed " + n_times(b.busy) + " over " + n_secs(t - b.since) +
                           ", and the y's token ran out (" + n_secs(b.h.until - b.h.at) +
                           "): the operator's y turns it on again";
                if (!settle(r)) continue;
                {
                    std::lock_guard<std::mutex> g(mu_);
                    failed_[b.h.mode] = {b.h.service, r.reason};
                }
                ol.unlock();
                note("", "standing " + b.h.mode + " not granted: " + r.reason);
                busy_cv_.notify_all();
                continue;
            }
            Sending sending(*this, b.h.emcon);
            if (!sending.ok()) {
                settle(emcon_refusal());
                ol.unlock();
                busy_cv_.notify_all();
                continue;
            }
            GaleKeyReply r = ask(grant_request(b.h));
            if (controller_busy(r)) {
                std::lock_guard<std::mutex> g(mu_);
                for (auto& x : busy_)
                    if (x.id == id) ++x.busy;
                continue;
            }
            const bool stale = r.ok && emcon_since(b.h.emcon);
            if (!settle(stale ? emcon_refusal() : r)) continue;
            ol.unlock();
            if (!granted(b.h, r, b.busy)) revoke(b.h.mode, "EMCON on");
            busy_cv_.notify_all();
            continue;
        }
        GaleKeyReply r = ask(revoke_request(b.mode));
        if (controller_busy(r) || keyer_not_up(r)) {
            bool show = false;
            int n = 0;
            {
                std::lock_guard<std::mutex> g(mu_);
                for (auto& x : busy_)
                    if (x.id == id) {
                        n = ++x.busy;
                        if (!x.shown && clock_() - x.since >= kRevokeBusyShowS) show = x.shown = true;
                    }
            }
            revoking.insert(b.mode);
            ol.unlock();
            if (show)
                note("", "standing " + b.mode + " still not revoked (" + b.why + "): the controller has answered " +
                             no_frequency(r.reason) + " " + n_times(n) + " over " + n_secs(now() - b.since) +
                             ". The core goes on asking");
            continue;
        }
        if (!settle(r)) continue;
        ol.unlock();
        revoked(b.mode, b.why, r, b.not_up ? 0 : b.busy);
        busy_cv_.notify_all();
    }
}

std::vector<GaleKey::StandingWait> GaleKey::standing_waiting() {
    std::lock_guard<std::mutex> g(mu_);
    const double t = clock_();
    std::vector<StandingWait> out;
    for (auto& b : busy_) {
        StandingWait w;
        w.what = b.cmd;
        w.busy = b.busy;
        w.for_s = t - b.since;
        if (b.cmd == "grant") {
            w.mode = b.h.mode;
            w.service = b.h.service;
            w.left_s = std::max(0.0, b.h.until - t);
        } else {
            w.mode = b.mode;
            w.overdue = w.for_s >= kRevokeBusyShowS;
        }
        out.push_back(w);
    }
    return out;
}

std::map<std::string, std::pair<std::string, std::string>> GaleKey::standing_failed() {
    std::lock_guard<std::mutex> g(mu_);
    return failed_;
}

void GaleKey::forget(const std::string& mode) {
    std::lock_guard<std::mutex> g(mu_);
    standing_.erase(mode);
}

std::vector<std::string> GaleKey::forget_service(const std::string& service) {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<std::string> off;
    for (auto it = standing_service_.begin(); it != standing_service_.end();) {
        if (it->second == service) {
            if (standing_.erase(it->first)) off.push_back(it->first);
            it = standing_service_.erase(it);
        } else {
            ++it;
        }
    }
    return off;
}

uint64_t GaleKey::machine_epoch(const std::string& service) {
    std::lock_guard<std::mutex> g(mu_);
    auto held = standing_service_.find("machine");
    return !service.empty() && standing_.count("machine") && held != standing_service_.end() &&
           held->second == service ? machine_epoch_ : 0;
}

bool GaleKey::standing_on(const std::string& mode) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = standing_.find(mode);
    return it != standing_.end() && it->second;
}

std::vector<std::string> GaleKey::standing() {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<std::string> out;
    for (auto& m : core_standing_modes())
        if (standing_.count(m) && standing_[m]) out.push_back(m);
    return out;
}

std::vector<std::pair<std::string, std::string>> GaleKey::standing_services() {
    std::lock_guard<std::mutex> g(mu_);
    std::set<std::pair<std::string, std::string>> out;
    for (auto& [mode, on] : standing_)
        if (on) out.emplace(mode, standing_service_.count(mode) ? standing_service_[mode] : std::string());
    if (ctl_.grants_known)
        for (auto& [service, mode] : ctl_.grants) out.emplace(mode, service);
    return {out.begin(), out.end()};
}

GaleKeyReply GaleKey::key_standing_now(const KeyItem& it, const std::string& mode) {
    if (mode == "ale_follow_on") return not_reached("the ALE follow-on grant is for the controller's reply only");
    if (!core_standing_mode(mode) || !standing_on(mode)) return not_reached("standing " + mode + " is off");
    if (mode == "machine" && it.machine_epoch && machine_epoch(it.service) != it.machine_epoch)
        return not_reached("receipt belongs to an expired machine grant");
    if (sis_) {
        GaleKeyReply r = send_key(it, "", "", mode);
        note(it.msg_id, "handed " + it.burst + " (" + shown_(it.service) + ") to the station controller on SAP 14 under standing " +
                            mode + ": " +
                            (r.reached ? std::string("its SIS answer decides")
                                       : no_frequency(r.reason) + "; not handed down, it stays written"));
        return r;
    }
    JsonWriter t;
    t.begin_object().field("standing", mode).end_object();
    const std::string st = t.str().substr(1, t.str().size() - 2);
    GaleKeyReply r = send_key(it, air_request("key", it, "automatic", st));
    // gale-key revokes grants itself (e.g. EMCON). Told it holds
    // none for this mode, the core turns the mode off too, so its next bursts
    // wait for the operator's y instead of failing.
    if (gale_key_holds_no_grant(r, mode)) {
        {
            std::lock_guard<std::mutex> g(mu_);
            standing_.erase(mode);
        }
        note("", "standing " + mode + " OFF: gale-key holds no grant for it any more; the operator's y turns it on again");
    }
    note(it.msg_id, "handed " + it.burst + " to the controller on " + it.channel + " under standing " + mode + ": " +
                        (r.answered ? (r.ok && r.accepted ? std::string("it accepted it")
                                                          : "it answered " + no_frequency(r.reason))
                                    : no_frequency(r.reason)) +
                        (r.reached ? "; its BURST.key.json decides" : "; not asked, the burst stays written"));
    return r;
}

void GaleKey::key_standing(const KeyItem& it, const std::string& mode, std::function<bool(const KeyItem&)> claim,
                           std::function<void(const KeyItem&, const GaleKeyReply&)> done) {
    {
        std::lock_guard<std::mutex> g(mu_);
        if (stop_) return;
        jobs_.push_back(Job{it, mode, std::move(claim), std::move(done)});
    }
    cv_.notify_all();
}

void GaleKey::worker() {
    for (;;) {
        Job j;
        bool poll = false, settle = false, heard = false;
        {
            std::unique_lock<std::mutex> lk(mu_);
            auto ready = [this] { return stop_ || !jobs_.empty() || settle_now_ || heard_kick_; };
            // The radio's channel every poll_ms_; while a frame is unsettled,
            // status at least every settle_retry_ms_; a received burst's
            // second heard read when it is due.
            int wait_ms = poll_ms_;
            if (!unsettled_.empty()) wait_ms = wait_ms > 0 ? std::min(wait_ms, settle_retry_ms_) : settle_retry_ms_;
            auto heard_due = [this] {
                const auto now = std::chrono::steady_clock::now();
                for (auto& w : heard_waits_)
                    if (w.next <= now) return true;
                return false;
            };
            if (!heard_waits_.empty() && !heard_kick_) {
                auto next = heard_waits_.front().next;
                for (auto& w : heard_waits_) next = std::min(next, w.next);
                const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         next - std::chrono::steady_clock::now()).count() + 1;
                if (ms <= 1) heard_kick_ = true;
                else wait_ms = static_cast<int>(wait_ms > 0 ? std::min<long long>(wait_ms, ms) : ms);
            }
            bool timed_out = false;
            if (wait_ms > 0) {
                timed_out = !cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), ready);
            } else {
                // A poll interval set while waiting wakes the wait too.
                cv_.wait(lk, [&] { return ready() || poll_ms_ > 0; });
                if (!stop_ && jobs_.empty() && !settle_now_ && !heard_kick_) continue;
            }
            if (stop_) return;
            if (heard_kick_ || heard_due()) {
                heard_kick_ = false;
                heard = true;
            } else if (settle_now_ || (timed_out && !unsettled_.empty())) {
                settle = true;  // its status read is the poll's too
                settle_now_ = false;
            } else if (timed_out) {
                poll = true;
            } else if (!jobs_.empty()) {
                j = std::move(jobs_.front());
                jobs_.pop_front();
            } else {
                continue;
            }
        }
        if (heard) {
            heard_pass();
            continue;
        }
        if (settle) {
            settle_pass();
            continue;
        }
        if (poll) {
            refresh_radio();
            continue;
        }
        if (j.claim && !j.claim(j.item)) continue;
        GaleKeyReply r = key_standing_now(j.item, j.mode);
        if (j.done) j.done(j.item, r);
    }
}

void GaleKey::set_poll_ms(int ms) {
    {
        std::lock_guard<std::mutex> g(mu_);
        poll_ms_ = ms > 0 ? ms : 0;
    }
    cv_.notify_all();
}

void GaleKey::take_radio(const GaleKeyReply& r) {
    // station-controller.md, status: "radios":[{"radio","transmit","radioChannel","service","since",
    // "source","radioKeyed","claim"}, ...]. The transmitting radio's entry is the radio_channel. The
    // older "radio":{"channel","service","since","source"} is read too, for one release.
    RadioReport rr;
    if (r.answered && r.ok) {
        const JsonValue* x = member(r.body, "radios");
        if (x && x->is_array()) {
            for (auto& e : x->arr) {
                const JsonValue* tx = member(e, "transmit");
                if (!(tx && tx->type == JsonValue::Type::Bool && tx->b)) continue;
                rr.known = true;
                rr.label = no_frequency(text_of(e, "radioChannel"));
                rr.service = text_of(e, "service");
                rr.since = text_of(e, "since");
                rr.source = text_of(e, "source");
                rr.radio = no_frequency(text_of(e, "radio"));
                break;
            }
            x = nullptr;
        } else {
            x = member(r.body, "radio");
        }
        if (x && x->is_object()) {
            rr.known = true;
            rr.label = no_frequency(text_of(*x, "channel"));
            rr.service = text_of(*x, "service");
            if (rr.service.empty()) rr.service = text_of(*x, "world");
            rr.since = text_of(*x, "since");
            rr.source = text_of(*x, "source");
        }
    }
    // Every radio-table row, for receivers_status. A read that gives nothing
    // keeps the last answered rows, so their age says how old they are.
    std::vector<ControllerRadio> rows;
    bool got = false;
    if (r.answered && r.ok) {
        const JsonValue* x = member(r.body, "radios");
        if (x && x->is_array()) {
            got = true;
            for (auto& e : x->arr) {
                if (!e.is_object()) continue;
                ControllerRadio c;
                c.radio = no_frequency(text_of(e, "radio"));
                const JsonValue* tx = member(e, "transmit");
                c.transmit = tx && tx->type == JsonValue::Type::Bool && tx->b;
                c.driver = no_frequency(text_of(e, "driver"));
                c.channel = no_frequency(text_of(e, "radioChannel"));
                c.service = text_of(e, "service");
                c.since = text_of(e, "since");
                c.source = no_frequency(text_of(e, "source"));
                if (const JsonValue* m = member(e, "radioMode")) {
                    c.mode_key = true;
                    if (m->type == JsonValue::Type::String && !m->s.empty()) {
                        c.has_mode = true;
                        c.mode = no_frequency(m->s);
                    }
                }
                const JsonValue* sl = member(e, "services");
                c.no_cat = sl && sl->is_array();
                c.driver_key = member(e, "driver") != nullptr;
                const JsonValue* k = member(e, "radioKeyed");
                c.keyed = k && k->type == JsonValue::Type::Bool && k->b;
                if (const JsonValue* cl = member(e, "claim"); cl && cl->is_object()) {
                    c.has_claim = true;
                    c.claim = no_frequency(text_of(*cl, "claim"));
                    c.claim_owner = no_frequency(text_of(*cl, "owner"));
                    c.claim_service = text_of(*cl, "service");
                    c.claim_kind = no_frequency(text_of(*cl, "kind"));
                    c.claim_since = text_of(*cl, "since");
                    if (const JsonValue* pr = member(*cl, "priority"); pr && pr->type == JsonValue::Type::Number) {
                        c.has_claim_priority = true;
                        c.claim_priority = pr->n;
                    }
                    const JsonValue* ck = member(*cl, "keyed");
                    c.claim_keyed = ck && ck->type == JsonValue::Type::Bool && ck->b;
                }
                c.why = no_frequency(text_of(e, "why"));
                rows.push_back(std::move(c));
            }
        }
    }
    const double wall = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::lock_guard<std::mutex> g(mu_);
    const auto* grants = r.answered && r.ok ? member(r.body, "grants") : nullptr;
    ctl_.grants_known = grants && grants->is_array();
    ctl_.grants = ctl_.grants_known ? read_controller_grants(*grants) : ControllerGrants{};
    const auto* keyer = r.answered && r.ok ? member(r.body, "keyer") : nullptr;
    ctl_.keyer = keyer ? text_of(*keyer, "state") : std::string();
    if (ctl_.keyer != "answering" && ctl_.keyer != "not answering" && ctl_.keyer != "not known") ctl_.keyer.clear();
    const auto* none = r.answered && r.ok ? member(r.body, "no_radio") : nullptr;
    ctl_.no_radio = none && none->type == JsonValue::Type::Bool && none->b;
    radio_ = rr;
    if (got) {
        ctl_.answered = true;
        ctl_.last_ok = true;
        ctl_.at_unix = wall;
        ctl_.why.clear();
        ctl_.radios = std::move(rows);
        ctl_at_ = clock_();
    } else {
        ctl_.last_ok = false;
        ctl_.why = no_frequency(!r.answered ? r.reason
                                : !r.ok    ? (r.reason.empty() ? std::string("the station controller refused status") : r.reason)
                                           : std::string("the station controller's status has no radios"));
    }
}

ControllerStatus GaleKey::controller_status() {
    std::lock_guard<std::mutex> g(mu_);
    ControllerStatus s = ctl_;
    s.age_s = s.answered ? std::max(0.0, clock_() - ctl_at_) : 0;
    return s;
}

RadioReport GaleKey::radio() {
    std::lock_guard<std::mutex> g(mu_);
    return radio_;
}

void GaleKey::refresh_radio() { status(); }

GaleKeyReply GaleKey::status() {
    GaleKeyReply r = ask(R"({"cmd":"status"})");
    take_radio(r);
    return r;
}

// ------------------------------------------------------------------ link = controller

void GaleKey::set_shown(std::function<std::string(const std::string&)> f) {
    shown_ = std::move(f);
    if (sis_) sis_->set_shown(shown_);
}

void GaleKey::set_sis(std::shared_ptr<SisControllerLink> sis) {
    sis_ = std::move(sis);
    if (!sis_) return;
    sis_->set_shown(shown_);
    {
        std::lock_guard<std::mutex> g(mu_);
        settle_wait_s_ = sis_->config().settle_wait_s;
        settle_retry_ms_ = std::max(50, sis_->config().settle_retry_ms);
    }
    sis_->start(
        [this](const SisSend& s, SisControllerLink::End end, uint8_t, const std::string& why, bool late) {
            // No answer in time, or a drop: it may have been keyed, so status.last decides.
            if (end == SisControllerLink::End::unanswered) unanswered(s.burst, s.msg_id, s.sha256, why);
            else {
                SisOutcome result = s.arq ? SisOutcome::undelivered : SisOutcome::refused;
                if (end == SisControllerLink::End::confirmed) result = SisOutcome::delivered;
                if (end == SisControllerLink::End::sent) result = SisOutcome::keyed;
                on_sis(s.burst, s.msg_id, s.sha256, result, why, late);
            }
        },
        [this](const std::string& text) { note("", text); },
        // Every bind, the first and each reconnect: what is unsettled is looked up now.
        [this](const std::string&, bool) {
            {
                std::lock_guard<std::mutex> g(mu_);
                settle_now_ = true;
            }
            cv_.notify_all();
        },
        // Received traffic: handed to the core without our lock.
        [this](const SisIndication& in) {
            SisRx f;
            {
                std::lock_guard<std::mutex> g(mu_);
                f = sis_rx_;
            }
            if (f) {
                f(in);
                // The row is stored: now how it was heard, from status, on our thread.
                heard_wait(in.service, sha256_hex(in.data));
            } else {
                note("", "SIS " + in.service + ": an S_UNIDATA_INDICATION came before the core was ready; dropped");
            }
        });
    // The heard list's floors: read status once at start.
    {
        std::lock_guard<std::mutex> g(mu_);
        heard_kick_ = true;
    }
    cv_.notify_all();
}

void GaleKey::set_sis_heard(SisHeard h) {
    std::lock_guard<std::mutex> g(mu_);
    sis_heard_ = std::move(h);
}

void GaleKey::heard_wait(const std::string& service, const std::string& sha256) {
    {
        std::lock_guard<std::mutex> g(mu_);
        if (stop_) return;
        Wait w;
        w.id = ++heard_n_;
        w.service = service;
        w.sha256 = sha256;
        w.next = std::chrono::steady_clock::now();
        heard_waits_.push_back(std::move(w));
        heard_kick_ = true;
    }
    cv_.notify_all();
}

void GaleKey::set_sis_check(SisCheck h) {
    std::lock_guard<std::mutex> g(mu_);
    sis_check_ = std::move(h);
}

void GaleKey::check_wait(const std::string& sha256, double age_s) {
    {
        std::lock_guard<std::mutex> g(mu_);
        if (stop_) return;
        CheckWait w;
        w.since = clock_() - age_s;
        check_waits_[sha256] = std::move(w);  // the same bytes again: a new wait
    }
    check_cv_.notify_all();
}

void GaleKey::check_forget(const std::string& sha256) {
    std::lock_guard<std::mutex> g(mu_);
    check_waits_.erase(sha256);
}

size_t GaleKey::check_waiting() {
    std::lock_guard<std::mutex> g(mu_);
    return check_waits_.size();
}

void GaleKey::check_worker() {
    std::unique_lock<std::mutex> lk(mu_);
    while (!stop_) {
        if (check_waits_.empty()) {
            check_cv_.wait(lk, [this] { return stop_ || !check_waits_.empty(); });
            continue;
        }
        bool fresh = false;
        for (auto& [sha, w] : check_waits_) fresh = fresh || !w.expired;
        check_cv_.wait_for(lk, std::chrono::milliseconds(fresh ? kCheckPollMs : kCheckLatePollMs),
                           [this] { return stop_; });
        if (stop_) return;
        lk.unlock();
        check_pass();
        lk.lock();
    }
}

void GaleKey::check_pass() {
    if (!check_waiting()) return;
    GaleKeyReply st = status();
    std::vector<std::pair<std::string, BurstCheck>> out;
    SisCheck f;
    {
        std::lock_guard<std::mutex> g(mu_);
        const auto entries = st.answered && st.ok ? heard_entries(st.body) : std::vector<HeardEntry>();
        const double now = clock_();
        for (auto it = check_waits_.begin(); it != check_waits_.end();) {
            CheckWait& w = it->second;
            bool pending = false, ended = false;
            for (auto e = entries.rbegin(); e != entries.rend(); ++e) {  // oldest first
                if (e->sha256 != it->first) continue;
                if (e->check.state == "waiting") {
                    pending = true;
                    continue;
                }
                ended = true;
                if (!w.seen.insert(e->boot + "|" + std::to_string(e->seq)).second) continue;
                BurstCheck c = e->check;
                if (c.state.empty()) c = BurstCheck{"none", kCheckNotReported, -1, -1};
                out.emplace_back(it->first, std::move(c));
            }
            const double age = now - w.since;
            if (!(ended && !pending) && !w.expired && age >= kCheckLimitS) {
                w.expired = true;
                out.emplace_back(it->first, BurstCheck{"no_result", kCheckNoResult, -1, -1});
            }
            if ((ended && !pending) || age >= kCheckLateS)
                it = check_waits_.erase(it);
            else
                ++it;
        }
        f = sis_check_;
    }
    for (auto& [sha, c] : out)
        if (f) f(sha, c);
}

size_t GaleKey::heard_waiting() {
    std::lock_guard<std::mutex> g(mu_);
    return heard_waits_.size();
}

void GaleKey::heard_pass() {
    std::vector<HeardWait> waits;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> g(mu_);
        for (auto& w : heard_waits_) waits.push_back(HeardWait{w.id, w.service, w.sha256, w.next <= now && w.reads >= 1});
        if (waits.empty() && matcher_.known()) return;
    }
    // status.heard (greybeard-ale station-controller.md): the last 20 bursts heard, newest first.
    GaleKeyReply st = status();
    const bool answered = st.answered && st.ok;
    std::vector<std::string> lines;
    std::vector<std::tuple<std::string, std::string, Reception>> out;
    SisHeard f;
    {
        std::lock_guard<std::mutex> g(mu_);
        std::vector<HeardMatcher::Taken> taken;
        if (answered) {
            bool has_list = false;
            const auto entries = heard_entries(st.body, &has_list);
            if (!has_list && !waits.empty()) lines.push_back("the station controller's status has no heard list");
            taken = matcher_.take(entries, waits, &lines);
        }
        for (auto& t : taken)
            for (auto it = heard_waits_.begin(); it != heard_waits_.end(); ++it)
                if (it->id == t.id) {
                    out.emplace_back(it->service, it->sha256, reception_of(t.entry));
                    heard_waits_.erase(it);
                    break;
                }
        for (auto it = heard_waits_.begin(); it != heard_waits_.end();) {
            const bool snap = std::any_of(waits.begin(), waits.end(), [&](const HeardWait& w) { return w.id == it->id; });
            if (!snap || it->next > now) {
                ++it;
                continue;
            }
            if (++it->reads >= 2) {
                out.emplace_back(it->service, it->sha256,
                                 reception_none(it->service, answered ? heard_none_why(it->service) : kHeardNoAnswer));
                it = heard_waits_.erase(it);
            } else {
                it->next = now + std::chrono::milliseconds(kHeardRecheckMs);
                ++it;
            }
        }
        f = sis_heard_;
    }
    for (auto& l : lines) note("", l);
    for (auto& [svc, sha, r] : out)
        if (f) f(svc, sha, r);
}

void GaleKey::settle(const std::vector<KeyItem>& asked, const std::string& because) {
    if (!sis_ || asked.empty()) return;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (stop_) return;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(settle_wait_s_);
        for (auto& it : asked) {
            if (it.burst.empty()) continue;
            if (std::any_of(unsettled_.begin(), unsettled_.end(),
                            [&](const Unsettled& u) { return u.burst == it.burst; }))
                continue;
            unsettled_.push_back(Unsettled{it.burst, it.msg_id, "", because, until});
        }
        settle_now_ = true;
    }
    cv_.notify_all();
}

void GaleKey::unanswered(const std::string& burst, const std::string& msg_id, const std::string& sha256,
                         const std::string& because) {
    {
        std::lock_guard<std::mutex> g(mu_);
        if (stop_) return;
        if (std::none_of(unsettled_.begin(), unsettled_.end(), [&](const Unsettled& u) { return u.burst == burst; }))
            unsettled_.push_back(Unsettled{burst, msg_id, sha256, because,
                                           std::chrono::steady_clock::now() + std::chrono::seconds(settle_wait_s_)});
        settle_now_ = true;
    }
    cv_.notify_all();
}

size_t GaleKey::unsettled() {
    std::lock_guard<std::mutex> g(mu_);
    return unsettled_.size();
}

void GaleKey::settle_pass() {
    std::vector<Unsettled> items;
    {
        std::lock_guard<std::mutex> g(mu_);
        items.assign(unsettled_.begin(), unsettled_.end());
    }
    if (items.empty()) return;
    // station-controller.md, status: "last":[{"send","sha256","service","channel",
    // "result":"keyed"|"refused"|"unknown","why"}, ...], the last 20 sends, newest first.
    GaleKeyReply st = status();
    const JsonValue* last = st.answered ? member(st.body, "last") : nullptr;
    const auto now = std::chrono::steady_clock::now();
    struct Verdict {
        Unsettled u;
        SisOutcome outcome;
        std::string why, how;
    };
    std::vector<Verdict> out;
    for (auto& u : items) {
        if (u.sha256.empty()) {
            std::string bytes;
            if (read_whole(wav_path(u.burst), bytes) && !bytes.empty()) u.sha256 = sha256_hex(bytes);
        }
        bool decided = false;
        Verdict v{u, SisOutcome::unknown, kSisResultUnknown, ""};
        if (st.answered) {
            const JsonValue* e = nullptr;
            if (!u.sha256.empty() && last && last->is_array())
                for (auto& x : last->arr)
                    if (text_of(x, "sha256") == u.sha256) {
                        e = &x;  // the newest under this sha256
                        break;
                    }
            const std::string result = e ? text_of(*e, "result") : std::string();
            if (result == "keyed") {
                decided = true;
                v.outcome = SisOutcome::keyed;
                v.why = no_frequency(text_of(*e, "channel"));
                v.how = "its status says keyed";
            } else if (result == "refused") {
                decided = true;
                v.outcome = SisOutcome::refused;
                v.why = no_frequency(text_of(*e, "why"));
                v.how = "its status says refused";
            } else if (!e) {
                decided = true;
                v.how = u.sha256.empty() ? "the frame is no longer in the outbox, so its sha256 can't be looked up"
                                         : "its status does not name the frame's sha256";
            }
            // Otherwise gale-key has the order and has not answered: its result comes.
        }
        if (!decided && now >= u.until) {
            decided = true;
            v.how = std::string(st.answered ? "its status gave no result" : "its status did not answer") + " within " +
                    std::to_string(settle_wait_s_) + " s";
        }
        if (decided) out.push_back(std::move(v));
    }
    SisResult f;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (auto& v : out)
            unsettled_.erase(std::remove_if(unsettled_.begin(), unsettled_.end(),
                                            [&](const Unsettled& u) { return u.burst == v.u.burst; }),
                             unsettled_.end());
        f = sis_result_;
    }
    for (auto& v : out) {
        note(v.u.msg_id, v.u.burst + ": no SIS answer is waited for (" + v.u.because +
                             "); settled from the station controller's status: " + v.how);
        if (f) f(v.u.burst, v.outcome, v.why);
    }
}

void GaleKey::set_sis_result(SisResult r) {
    std::lock_guard<std::mutex> g(mu_);
    sis_result_ = std::move(r);
}

void GaleKey::set_sis_rx(SisRx r) {
    std::lock_guard<std::mutex> g(mu_);
    sis_rx_ = std::move(r);
}

std::string GaleKey::send_channel(const std::string& service, std::string* why) {
    // station-controller.md, status: "send_channel":{"S":"<LABEL>"|null}.
    GaleKeyReply r = status();
    if (!r.answered) {
        if (why) *why = "the station controller's status: " + no_frequency(r.reason);
        return "";
    }
    const JsonValue* sc = member(r.body, "send_channel");
    if (sc && sc->is_object())
        if (const JsonValue* c = sc->get(service); c && c->type == JsonValue::Type::String && !c->s.empty())
            return no_frequency(c->s);
    std::string w;
    if (const JsonValue* x = member(r.body, "waiting"); x && x->is_array())
        for (auto& e : x->arr)
            if (text_of(e, "service") == service && !text_of(e, "why").empty()) {
                w = no_frequency(text_of(e, "why"));
                break;
            }
    if (why) *why = w.empty() ? "no channel for service " + shown_(service) : w;
    return "";
}

GaleKey::Prepared GaleKey::prepare_sis(const KeyItem& it) {
    TellGone tg{*this};
    Prepared p;
    const uint64_t period = emcon_period();
    const std::string path = wav_path(it.burst);
    std::string bytes;
    if (it.burst.empty() || !read_whole(path, bytes) || bytes.empty()) {
        p.error = (it.burst.empty() ? std::string("no frame") : it.burst) +
                  " is not in the outbox: nothing to prepare (a prepare is only for a frame already written)";
        return p;
    }
    const uint16_t mtu = sis_->bound_mtu(it.service, false);
    if (mtu > 0 && bytes.size() > mtu) {
        p.error = "too long for one burst: " + std::to_string(bytes.size()) + " bytes, the station controller takes " +
                  std::to_string(mtu);
        return p;
    }
    std::string why;
    const std::string ch = send_channel(it.service, &why);
    if (ch.empty()) {
        p.error = "not prepared: " + why;
        return p;
    }
    if (!it.required_channel.empty() && ch != it.required_channel) {
        p.error = "not prepared: this message requires channel " + it.required_channel +
                  "; the station controller selected " + ch;
        return p;
    }
    KeyItem item = it;
    item.channel = ch;
    JsonWriter w;
    w.begin_object()
        .field("kind", "air")
        .field("service", it.service)
        .field("world", it.service)
        .field("channel", ch)
        .field("id", it.station_id)
        .field("msg_id", it.msg_id)
        .field("burst", it.burst)
        .end_object();
    Held h;
    h.kind = "air";
    h.item = item;
    h.wav = path;
    h.sha256 = sha256_hex(bytes);
    h.conn = KeyConnection::current();
    h.emcon = period;
    {
        std::lock_guard<std::mutex> g(mu_);
        drop_expired();
        if (period != emcon_period_) {
            p.error = kEmconSince;
            return p;
        }
        for (auto x = held_.begin(); x != held_.end();) {
            if (x->second.kind == "air" && x->second.item.burst == it.burst) x = held_.erase(x);
            else ++x;
        }
        h.id = new_id();
        h.at = clock_();
        h.until = h.at + kGaleKeyTokenS;
        held_[h.id] = h;
    }
    p.ok = true;
    p.prepare_id = h.id;
    p.expires_s = static_cast<int>(kGaleKeyTokenS);
    p.confirm = w.str();
    note(it.msg_id, it.burst + " (" + shown_(it.service) + ") on " + ch + " waits for the operator's y");
    return p;
}

namespace {
// The controller labels a linked node with its first address (to).
// A receipt may be addressed to any of the node's other addresses.
bool link_reaches(const JsonValue& e, const std::string& to) {
    if (to.empty()) return false;
    auto upper = [](std::string x) {
        for (auto& ch : x) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        return x;
    };
    const auto destination = upper(to);
    if (upper(text_of(e, "to")) == destination) return true;
    const auto* addresses = member(e, "addresses");
    if (!addresses || !addresses->is_array()) return false;
    for (const auto& address : addresses->arr)
        if (address.type == JsonValue::Type::String && upper(address.s) == destination) return true;
    return false;
}
}  // namespace

bool GaleKey::linked_arq(const std::string& service, const std::string& to) {
    if (to.empty()) return false;
    GaleKeyReply st = status();
    const JsonValue* l = st.answered ? member(st.body, "linked") : nullptr;
    if (!l || !l->is_array()) return false;
    for (const auto& e : l->arr) {
        const JsonValue* a = member(e, "arq");
        const bool arq = a && a->type == JsonValue::Type::Bool && a->b;
        if (arq && text_of(e, "service") == service && link_reaches(e, to)) return true;
    }
    return false;
}

bool GaleKey::linked_elsewhere(const std::string& service, const std::string& to) {
    GaleKeyReply st = status();
    if (!st.answered) return true;
    const JsonValue* l = member(st.body, "linked");
    if (!l || !l->is_array()) return false;
    return std::any_of(l->arr.begin(), l->arr.end(), [&](const JsonValue& e) {
        return text_of(e, "service") == service && !link_reaches(e, to);
    });
}

GaleKeyReply GaleKey::submit_sis(const KeyItem& it, const std::string& standing, const std::string& sha256,
                                  const uint64_t* period) {
    GaleKeyReply r;
    // Read once. These bytes are checked against the y's sha256, and these
    // bytes are submitted: the file is not read again in between.
    std::string bytes;
    if (!read_whole(wav_path(it.burst), bytes) || bytes.empty()) {
        r.reason = it.burst + " is no longer in the outbox";
        return r;
    }
    const std::string digest = sha256_hex(bytes);
    if (!sha256.empty() && digest != sha256) {
        r.reason = it.burst + " changed since the y dialog opened (its sha256 differs): not keyed; open it again";
        return r;
    }
    SisSend s;
    s.service = it.service;
    s.burst = it.burst;
    s.msg_id = it.msg_id;
    s.frame = bytes;
    s.sha256 = digest;
    s.automatic = !standing.empty();
    s.payload_mode = it.payload_mode;
    // The 5066 priority from the precedence the frame's header carries (Z 15,
    // O 10, P 5, R 0); a plain frame, with no header, goes at 0.
    {
        FrameParser fp;
        auto frames = fp.feed(bytes);
        s.priority = frames.size() == 1 ? s5066::priority_for(frames.front().prec) : 0;
    }
    s.arq = it.transport == "arq" || (it.transport.empty() && linked_arq(it.service, it.to));
    if (s.arq) s.arq_peer = it.to;
    s.to = it.to;
    if (it.expires_at != 0) {
        const double left = it.expires_at - now();
        // The TTL goes in 2 s units, rounded up (Figure A-20), and 0 is no limit.
        if (left < 2) {
            r.reason = "no time is left for this ACK";
            return r;
        }
        s.ttl_s = static_cast<uint32_t>(std::min(left, 86400.0)) & ~1u;
    }
    std::string why;
    const auto metadata = [this, &s, &standing, &it, period](uint8_t sap, std::string* error) {
        JsonWriter w;
        w.begin_object().field("cmd", "sis_payload_mode").field("service", s.service)
            .field("sap", static_cast<int>(sap)).field("sha256", s.sha256)
            .field("payload_mode", s.payload_mode).field("arq_peer", s.arq_peer)
            .field("recipient", s.to);
        if (s.automatic) w.field("standing", standing);
        if (!it.required_channel.empty()) w.field("required_channel", it.required_channel);
        w.end_object();
        auto reply = ask_within(w.str(), 2000);
        // EMCON ordered while the controller was asked: the frame is not written.
        if (period && emcon_since(*period)) {
            if (error) *error = kEmconSince;
            return false;
        }
        if (reply.ok && !it.required_channel.empty() &&
            text_of(reply.body, "required_channel") != it.required_channel) {
            if (error) *error = "the station controller did not accept the required net channel";
            return false;
        }
        // A controller that does not repeat the recipient is an older one. It gives
        // an operator's message to the linked station, whoever it is for.
        if (!s.automatic && !s.arq && (s.to.empty() || text_of(reply.body, "recipient") != s.to)) {
            // With no payload modes in the table it takes no metadata, and needs none.
            if (!reply.ok && s.payload_mode.empty() && it.required_channel.empty() &&
                reply.reason == "payload mode is not configured for this service")
                reply.ok = true;
            const bool elsewhere = reply.ok && linked_elsewhere(s.service, s.to);
            // EMCON ordered during that status read: the frame is not written.
            if (period && emcon_since(*period)) {
                if (error) *error = kEmconSince;
                return false;
            }
            if (elsewhere) {
                if (error)
                    *error = "a link to another station is up, and this station controller does not check who the "
                             "message is for. End that link, then send the message again";
                return false;
            }
        }
        if (!reply.ok && error)
            *error = reply.reason.empty() ? "the controller did not accept payload mode metadata" : reply.reason;
        return reply.ok;
    };
    if (!sis_->submit(s, &why, metadata)) {
        r.reason = why;
        return r;
    }
    if (s.arq) note(it.msg_id, it.burst + " goes with ARQ: the controller's 5066 node, on the ALE link to " + it.to);
    // Handed down: only its SIS answer decides what became of it.
    r.reached = r.answered = r.ok = r.accepted = true;
    return r;
}

void GaleKey::on_sis(const std::string& burst, const std::string& msg_id, const std::string& sha256, SisOutcome outcome,
                     const std::string& why, bool late) {
    const bool success = outcome == SisOutcome::keyed || outcome == SisOutcome::delivered;
    if (late) {
        // Its own answer after all: nothing more is read from status for it.
        {
            std::lock_guard<std::mutex> g(mu_);
            unsettled_.erase(std::remove_if(unsettled_.begin(), unsettled_.end(),
                                            [&](const Unsettled& u) { return u.burst == burst; }),
                             unsettled_.end());
        }
        note(msg_id, burst + ": its SIS answer came late, after the core stopped waiting for it: " +
                         (success ? "a successful result" : "a reject") + ", for this frame and no later one of the same bytes");
    }
    // The controller's sentence is in status.last under the frame's sha256,
    // because SIS carries only a reason code (station-controller.md, part 3).
    std::string said = success ? std::string() : why, channel;
    GaleKeyReply st = status();
    if (const JsonValue* last = member(st.body, "last"); st.answered && last && last->is_array())
        for (auto& e : last->arr)
            if (text_of(e, "sha256") == sha256) {
                channel = no_frequency(text_of(e, "channel"));
                if (!success && !text_of(e, "why").empty()) said = no_frequency(text_of(e, "why"));
                // The controller sent it on the 5066 link by itself: the far station confirmed it.
                if (const JsonValue* arq = member(e, "arq");
                    outcome == SisOutcome::keyed && arq && arq->type == JsonValue::Type::Bool && arq->b &&
                    text_of(e, "result") == "delivered")
                    outcome = SisOutcome::delivered;
                break;
            }
    SisResult f;
    {
        std::lock_guard<std::mutex> g(mu_);
        f = sis_result_;
    }
    if (outcome == SisOutcome::delivered) note(msg_id, burst + ": 5066 ARQ confirmed the link transfer");
    if (f) f(burst, outcome, success ? channel : said);
}

}  // namespace pna
