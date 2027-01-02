// The core as the station controller's caller (greybeard-ale
// docs/station-controller.md; docs/api.md, "Keying: the core asks the station
// controller"). The file and class keep gale-key's name for one release; the
// requests are the controller's.
//
// The core is the networking controller and the station controller (gale-rx)
// is the link controller for the one radio (MIL-STD-188-141B D.4.2.8). The core
// never talks to gale-key: the controller orders it. Over the controller's
// socket (default /run/gale-rx/control.sock; one JSON object on one line per
// connection, one line back) each burst goes down as a network message in two
// parts: `message` ({"wav": ABS}), carried unopened, and `control` (the
// link-level addressee `to`, the `service`, the operator's `channel` label,
// kind, control, final, and the token or a standing mode).
//
//  - An operator's send: key_prepare asks the controller to `prepare`; the core
//    holds the one-shot token against that dialog and gives the kiosk the
//    confirm summary, with no token and no frequency. On the operator's Y
//    (key_confirm) the core sends `key` with the token in `control`.
//  - An automatic send (BBS routing, machine answers, auto-QSL): once its burst
//    is written, `key` with "standing": MODE, only while the core holds that
//    mode on. A mode goes on only through `prepare kind standing:MODE` and the
//    y (`grant`), and off with `revoke`. Until stage 5 the core asks for
//    automatic modes in MARS only, as it did before (greybeard-ale #18).
//  - The core's ACK and orderwire bursts key the same way, under "machine".
//
// The controller answers a `key` when it accepts the send, not when the key
// ends; the timeout bounds only that reply. The reply never changes a
// message's state: the result file BURST.key.json beside the burst is the one
// source of truth (docs/api.md, "Transmit: written, then sent").
//
// `status` gives the radio's channel and its service; that report is the core's
// radio_channel. It is read on this object's thread every poll interval, and
// whenever the core asks.
#pragma once

#include "json.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace pna {

constexpr const char* kControllerSocket = "/run/gale-rx/control.sock";
constexpr int kControllerTimeoutMs = 5000;  // bounds the accept reply, never the key
constexpr const char* kGaleKeySocket = kControllerSocket;  // the old name, one release
constexpr int kGaleKeyTimeoutMs = kControllerTimeoutMs;
constexpr double kGaleKeyTokenS = 120.0;  // gale-key's token life, at most
constexpr double kGaleKeySoonestS = 0.5;  // gale-key refuses a key sooner than this after the prompt
// While gale-key keys, the controller answers every request but status
// "busy: keyed" (greybeard-ale tools/gale_key.py, one()). A standing prepare,
// grant or revoke answered so is asked again (#27):
constexpr int kBusyRetryMs = 200;          // this often, while the answer is busy
constexpr double kBusyInlineS = 3.0;       // the request waits this long for it, under the kiosk's 5 s reply wait
constexpr double kGrantMarginS = 1.0;      // a grant is not asked again this close to its token's end
constexpr double kRevokeBusyShowS = 30.0;  // a revoke refused this long is shown

// The refusal of a y whose question began before EMCON was switched on.
constexpr const char* kEmconSince = "EMCON was switched on after this question; ask again";

// One reply from the controller.
struct GaleKeyReply {
    bool reached = false;   // the controller took the whole request line
    bool answered = false;  // and a reply line came back in time
    bool ok = false;
    bool accepted = false;  // a `key`: the controller took custody of the burst
    int exit = -1;          // gale-key's exit code, when the controller passes one on; -1 none
    std::string reason;     // the controller's reason, or ours when it wasn't reached or didn't answer
    JsonValue body;         // the whole reply, when answered
    bool pending = false;   // a grant or revoke answered busy: the core goes on asking it by itself
};

// The controller's report of where the radio is: a label and its service,
// never a frequency. known is false until the controller has answered.
struct RadioReport {
    bool known = false;
    std::string label, service, since, source;
    std::string radio;  // the controller's name for it in its radio table ("" when not given)
};

// One row of the controller's status.radios, as it gave it: a label, its
// service and the mode it read back, never a frequency. Network management.
struct ControllerRadio {
    std::string radio;
    bool transmit = false;
    std::string driver;                 // "" when it names none
    std::string channel, service;       // "" for none; a label naming a dial is ""
    std::string since, source;          // "" for none
    bool has_mode = false;              // the row carries a radioMode name
    bool mode_key = false;              // the row has the radioMode key at all (null or a name)
    bool no_cat = false;                // a row with a `services` list: driven by its own driver, no CAT
    bool driver_key = false;            // the row names a driver (a CAT row under the controller does too)
    std::string mode;                   // radioMode, the mode read back by CAT
    bool keyed = false;                 // radioKeyed
    bool has_claim = false;
    std::string claim, claim_owner, claim_service, claim_kind, claim_since;
    bool has_claim_priority = false;
    double claim_priority = 0;
    bool claim_keyed = false;
    std::string why;
};

using ControllerGrants = std::vector<std::pair<std::string, std::string>>;

// Read service/mode grants from a controller's grants array.
ControllerGrants read_controller_grants(const JsonValue& grants);

// The controller's last answered status: every radio-table row it reported.
struct ControllerStatus {
    bool answered = false;   // an answer has come since start
    bool last_ok = false;    // and the last read was answered
    double at_unix = 0;      // when the answered status was read (wall clock)
    double age_s = 0;        // how long ago (this object's clock)
    std::string why;         // why the last read gave nothing (frequency-free)
    // gale-key's own state (status.keyer): "answering", "not answering" or "not known"; "" when the last read gave
    // none (no answer, a station with no gale-key, or an older controller).
    std::string keyer;
    bool no_radio = false;  // the controller's status says radio = none: no transmitter
    std::vector<ControllerRadio> radios;
    bool grants_known = false;
    ControllerGrants grants;
};

// Where the core sends gale-key requests. Abstract so tests use a fake.
class GaleKeyLink {
public:
    virtual ~GaleKeyLink() = default;
    // request: one JSON object's text, no newline.
    virtual GaleKeyReply call(const std::string& request) = 0;
    // The same, waiting at most timeout_ms for the reply (a read-only request,
    // or one bounded otherwise than a key's accept). A link with no timeout of
    // its own answers as call does.
    virtual GaleKeyReply call_within(const std::string& request, int /*timeout_ms*/) { return call(request); }
    virtual std::string where() const = 0;
};

// gale-key's Unix socket.
class GaleKeySocket : public GaleKeyLink {
public:
    GaleKeySocket(std::string path, int timeout_ms);
    GaleKeyReply call(const std::string& request) override;
    GaleKeyReply call_within(const std::string& request, int timeout_ms) override;
    std::string where() const override { return path_; }

private:
    std::string path_;
    int timeout_ms_;
};

// The standing modes the core asks for: machine, routing, auto_qsl, ale. The
// core never keys ale itself: the station controller makes the ALE answer and
// gale-key keys it under the grant; the core prepares, reports and revokes it.
// The core asks only for the modes a service's table allows (automatic_modes).
bool core_standing_mode(const std::string& mode);
const std::vector<std::string>& core_standing_modes();

// gale-key refused a key under a standing mode because it holds no grant for
// that mode (it never gave one, or revoked it). gale-key has no exit code of
// its own for this: it is exit 2, as every refusal is, so the reason's
// wording is read here and nowhere else.
bool gale_key_holds_no_grant(const GaleKeyReply& r, const std::string& mode);

// The controller answered busy: gale-key is keying and takes no request but
// status until the key is down ("busy: keyed", exit 2). Read from the
// reason's wording, as above.
bool controller_busy(const GaleKeyReply& r);

// s with every ISO 8601 date-time in it ("2026-11-29T16:52:07.123Z": a date,
// T, hh:mm, optional :ss with an optional fraction, an optional Z or offset,
// standing on its own; a full stop may end it) replaced by "a time". What is
// left is still checked whole. For the frequency check on text
// from another program only; never for a message's own text.
std::string without_iso_times(const std::string& s);

// Text for the kiosk from another program (gale-key, the controller, the
// scanner) with no frequency in it: s itself, or a fixed line when s names a
// frequency (looks_like_frequency, or six digits or more in a row, a
// frequency in Hz). Its ISO 8601 date-times are set aside first
// (without_iso_times) and shown as given. Never the check for a message's own
// text: that is compose's, and a time there is still refused.
std::string no_frequency(const std::string& s);

// The connection a request comes on. The API and web servers run one thread
// per connection and make one of these at its start. A y dialog belongs to
// the connection that opened it: it is confirmed only on that connection, and
// dropped when that connection closes (a page reloaded with the dialog open).
class KeyConnection {
public:
    KeyConnection();
    ~KeyConnection();  // drops this connection's held y dialogs, in every GaleKey
    KeyConnection(const KeyConnection&) = delete;
    KeyConnection& operator=(const KeyConnection&) = delete;
    // This thread's connection; 0 for none (a call the core makes itself, a test).
    static unsigned long long current();
    unsigned long long id() const { return id_; }

    // Runs a call of this connection on another thread (a WebSocket call
    // that waits on the controller): that thread is this connection while it
    // lives. It drops nothing when it goes; the connection does, when it closes.
    class Use {
    public:
        explicit Use(unsigned long long id);
        ~Use();
        Use(const Use&) = delete;
        Use& operator=(const Use&) = delete;

    private:
        unsigned long long was_;
    };

private:
    unsigned long long id_;
};

// A burst the core may hand the controller: the message it carries, the
// burst's file name in the outbox, the message's service, the channel label
// it goes on, and the link-level addressee.
struct KeyItem {
    std::string msg_id, burst, service, channel, to;
    bool station_id = false;  // the service's table sends a station ID (the y shows it)
    std::string payload_mode{};
    std::string transport{};
    std::string required_channel{};
    uint64_t machine_epoch = 0;  // nonzero only for an automatic transport receipt
    // GaleKey::now(): an automatic ACK is not handed over later (0: no limit). Over SIS
    // the time left is its TTL. The plain socket key request and a 5066 node link get no
    // TTL: after the hand-over nothing looks at the age.
    double expires_at = 0;
};

class SisControllerLink;
struct SisIndication;

// link = controller: what became of a frame handed down over SIS.
//  keyed    local non-ARQ transmission indication, or status.last says keyed
//  delivered    matching ARQ S_UNIDATA_REQUEST_CONFIRM
//  undelivered  ARQ rejection
//  refused  S_UNIDATA_REQUEST_REJECTED, or status.last says refused
//  unknown  nobody is waiting on its answer and the controller's status does
//           not say: it may or may not have been keyed
enum class SisOutcome { keyed, delivered, refused, undelivered, unknown };
constexpr const char* kSisResultUnknown = "result unknown: check the log before resending";

// ---- How a received burst was heard (docs/api.md, In box, "reception").
// Data link, Network management. No field ever holds a frequency: a label
// that reads as one is dropped.

// ---- The content check of a live burst (docs/api.md, In box, "check"). The burst
// is in the in box before the check ends. The check marks it; it removes, holds,
// acknowledges and answers nothing.
// state: waiting, good (every byte verified), wrong, part (the check ran and
// verified only `verified` of `bytes`), other (the check decoded other bytes),
// none (no check was possible), no_result (no result came in time). verified
// and bytes are -1 when not given.
struct BurstCheck {
    std::string state, why;  // state "": the controller's entry has no check field
    long long verified = -1, bytes = -1;
};
// Which of two states of the same bytes is kept: the higher rank. A result
// never goes back to a less informative one, and nothing replaces wrong.
int check_rank(const std::string& state);

// One entry of gale-rx's status.heard (greybeard-ale docs/station-controller.md).
struct VoiceReception {
    std::string profile, boot;
    long long seq = 0;
    double seconds = 0;
};

struct HeardEntry {
    long long seq = 0, bytes = -1, delivered = 0;
    std::string boot, sha256, service;
    std::string channel, radio, waveform, mode, interleave;  // "" for none or null
    std::string carrier_utc, last_data_utc, no_carrier_utc;  // "" for none
    bool has_rate = false, has_quality = false;
    double rate_bps = 0, quality_db = 0;
    std::optional<VoiceReception> voice;
    BurstCheck check;
};
// status.heard as read, newest first: every entry with a seq, a boot and a
// 64-hex sha256. *has_list: the reply carries a heard array at all.
std::vector<HeardEntry> heard_entries(const JsonValue& status_body, bool* has_list = nullptr);

// The reception block, as get shows it and the core stores it.
struct Reception {
    std::string report;  // "controller", "capture" or "none"
    std::string why;     // report none only
    std::string service, channel, radio, waveform, mode, interleave, start_utc, end_utc;  // "" is null
    bool has_rate = false, has_quality = false;
    double rate_bps = 0, quality_db = 0;
    std::optional<VoiceReception> voice;
    BurstCheck check;  // not part of the reception block
};
constexpr const char* kCheckNoResult = "gale-rx gave no check result in time";
constexpr const char* kCheckNotReported = "gale-rx on this station reports no content check";
constexpr const char* kCheckNotNamed = "the station controller named no content check for this burst";
constexpr const char* kNoQuality = "the modem does not report quality";
constexpr const char* kHeardWaiting = "no report yet: the controller's status is read at once and again 2 s later";
constexpr const char* kHeardNoAnswer = "the controller's status did not answer";
// "the controller's status named no burst with this sha256 on S"
std::string heard_none_why(const std::string& service);
std::string reception_json(const Reception& r);
Reception reception_of(const HeardEntry& e);  // report controller
Reception reception_none(const std::string& service, const std::string& why);
// Rate from digits followed by S, L, H or V. Only S and L supply an interleaver.
bool mode_rate(const std::string& mode, double* rate_bps, std::string* interleave);
void complete_reception_mode(Reception& r);
// Text another program gave as a label or name: itself, or "" when it names a frequency.
std::string label_only(const std::string& s);
// unix seconds as "YYYY-MM-DDTHH:MM:SS.mmmZ"; "" for none (t <= 0).
std::string iso_utc_ms(double t);

// One indication waiting for its heard entry. final: this read is its last.
struct HeardWait {
    unsigned long long id = 0;
    std::string service, sha256;
    bool final = false;
};

// The match (docs/api.md, "reception", "The match"). Per service, the k-th
// indication pairs with the k-th entry delivered (delivered > 0) in that
// service and the current boot whose seq is above the last one taken, oldest
// seq first; its sha256 must match. Waits are taken in their order: one
// that is not final and not matched holds back the later ones of its service.
class HeardMatcher {
public:
    struct Taken {
        unsigned long long id = 0;
        HeardEntry entry;
    };
    // One answered status. waits: oldest first. log: lines for the log.
    std::vector<Taken> take(const std::vector<HeardEntry>& heard, const std::vector<HeardWait>& waits,
                            std::vector<std::string>* log);
    bool known() const { return known_; }
    const std::string& boot() const { return boot_; }
    long long floor(const std::string& service) const {
        auto it = floor_.find(service);
        return it == floor_.end() ? 0 : it->second;
    }

private:
    bool known_ = false;
    std::string boot_;
    std::map<std::string, long long> floor_;
    std::map<std::string, bool> told_;  // "boot|seq" already logged as refused or passed over
};

class GaleKey {
public:
    // outbox_dir: where the bursts are (gale-key is given absolute paths).
    GaleKey(std::shared_ptr<GaleKeyLink> link, std::string outbox_dir);
    ~GaleKey();
    GaleKey(const GaleKey&) = delete;
    GaleKey& operator=(const GaleKey&) = delete;

    // Monotonic seconds; tests set it to run a token past its life.
    void set_clock(std::function<double()> clock);
    // Log lines, against a message ("" for none). Never given a token.
    void set_log(std::function<void(const std::string& msg_id, const std::string& text)> log);
    std::string where() const { return link_ ? link_->where() : std::string(); }

    // Runs around every `key` request (the operator's and the standing ones):
    // it is given the burst and a function that sends the key and returns
    // gale-key's reply. It returns that reply, or, when it did not send the
    // key, a reply with reached false and the reason.
    using Around = std::function<GaleKeyReply(const KeyItem&, const std::function<GaleKeyReply()>& send)>;
    void set_around(Around around);

    // A token held against one y dialog. The token never leaves this object.
    struct Held {
        std::string id;     // the prepare_id the kiosk holds
        std::string kind;   // "air" (one burst), "standing" (a mode), "step" (a station step),
                            // "ale_call" (the operator's ALE call: the core's own y, no token), or
                            // "retransmit" and "roundtrip_start" (an order's y, the core's own too)
        KeyItem item;       // air
        std::string wav, sha256;  // air: the WAV gale-key bound the token to, and its bytes' sha256
        std::string mode, service;  // standing; service also for a step
        std::string step, phrase;   // step: which, and the typed answer its prepare asked for.
                                    // An order: phrase is what its question named
        double at = 0, until = 0;
        unsigned long long conn = 0;  // the connection that opened it (KeyConnection)
        std::string token;
        std::string follow_on;  // optional traffic role bound to an ALE call's y
        std::string amd;  // Expanded-64 text shown to the operator, empty when omitted
        bool ale_lqa_poll = false;
        // emcon_period() when the question began. A step's or an ALE call's is
        // set by the caller, before it looks at EMCON and asks the controller.
        uint64_t emcon = 0;
        bool answered = false;  // its y is in, and waits (answer)
    };

    // What the kiosk is given for its y dialog.
    struct Prepared {
        bool ok = false;
        std::string error;       // frequency-free
        std::string prepare_id;
        int expires_s = 0;
        std::string confirm;     // JSON object text: gale-key's summary, frequency-free
    };
    // prepare an operator's key (control local). A new prepare for a burst
    // drops any older token held for that burst.
    Prepared prepare(const KeyItem& it);
    // prepare kind standing:MODE in one service, for the y that turns a mode on.
    Prepared prepare_standing(const std::string& mode, const std::string& service);

    // Takes a held token out for its y. False with *error, and the token still
    // held, when it is sooner than 0.5 s after its prepare. False with *error
    // when there is no such prepare, or it has expired (then it is gone).
    // step: true takes only a step's token (step_confirm), false only an air or
    // standing one (key_confirm); any other kind is refused and stays held.
    bool take(const std::string& prepare_id, Held& out, std::string* error, bool step = false);
    // key_confirm's y, which may have to wait for the message store: the same
    // checks as take, but the token stays held, so EMCON, n, a newer prepare,
    // its expiry and a cancel or hold of its message (NoKey) still void it. A
    // second answer is refused.
    bool answer(const std::string& prepare_id, Held& out, std::string* error);
    // An answered token that is still good; false with *error once it is void.
    // use: it is taken now, and keys.
    bool answered(const std::string& prepare_id, bool use, std::string* error);
    // A cancel or hold of msg_id: while one lives, no y keys a burst of it. A y
    // already in (answered) is dropped at once, with no undo, and one that comes
    // meanwhile is refused. Takes only this object's lock, so it is made before
    // the core waits for its store.
    class NoKey {
    public:
        NoKey(GaleKey& k, std::string msg_id);
        ~NoKey();
        NoKey(const NoKey&) = delete;
        NoKey& operator=(const NoKey&) = delete;

    private:
        GaleKey& k_;
        const std::string id_;
    };
    // Drops a held token, never a step's (step_cancel drops those) nor an ALE
    // call's (ale_call_cancel). False when there was none (unknown, spent or
    // expired). unanswered: the operator's n (key_cancel), told as below; false
    // when the core drops a prepare it made itself and never showed.
    bool cancel(const std::string& prepare_id, bool unanswered = true);

    // The operator's ALE call (docs/api.md, "ALE calls"; link control,
    // 141B D.4.2.8.1). The y is the core's own, as key_prepare's is on the
    // controller link: no gale-key token, h.token empty. h.service,
    // item.to and item.channel are the caller's. Bound to this thread's
    // connection, for kGaleKeyTokenS; an older ALE call held on the same
    // connection is dropped. Returns the prepare_id ("AC-...") and *expires_s;
    // "" and nothing held when EMCON was ordered since h.emcon.
    std::string hold_ale_call(Held h, int* expires_s);
    // take for an ALE call's y (ale_call_confirm): the same rules as take
    // (0.5 s, its connection, its life), only for kind ale_call.
    bool take_ale_call(const std::string& prepare_id, Held& out, std::string* error);

    // Told of each air y dialog dropped without its y: answered n
    // (key_cancel), past its life, or its connection closed. Never of one a
    // newer prepare of the same burst replaced, nor of one taken for its y.
    // Called with no lock of this object held, on whichever thread dropped
    // it, which may hold the core's lock: it must not take that lock.
    using Unanswered = std::function<void(const KeyItem& item, const std::string& why)>;
    void set_unanswered(Unanswered f);

    // The y of an order that names no burst: `order` is "retransmit" or
    // "roundtrip_start", and binding what the question named. No token: the y
    // is the core's own. Bound to this thread's connection, for
    // kGaleKeyTokenS; an older question of the same order held on the same
    // connection is dropped. Returns the prepare_id ("OQ-...") and *expires_s;
    // "" and nothing held when EMCON was ordered since period.
    std::string hold_order(const std::string& order, const std::string& binding, uint64_t period, int* expires_s);
    // take for an order's y: the same rules as take, only for kind `order`.
    bool take_order(const std::string& order, const std::string& prepare_id, Held& out, std::string* error);

    // ---- EMCON and the y dialogs. A y answers a question asked since the last
    // EMCON; an older one never keys.
    //
    // The count of EMCON orders: read it where a question begins.
    uint64_t emcon_period();
    // EMCON was ordered: every held token that can lead to a transmission is
    // dropped (air, standing, ALE call, an order, the steps bench, first_on_air and
    // ale_answer) and no question begun before now is held or sent. Memory
    // only: it waits for neither the disk nor the controller.
    void drop_for_emcon();
    bool emcon_since(uint64_t period);
    // prepare_id was dropped by drop_for_emcon (its life not yet over).
    bool dropped_for_emcon(const std::string& prepare_id);
    // A confirmed request on its way to the controller, from the question of
    // `period`. ok() false: EMCON was ordered since, send nothing. While one
    // that is ok() lives, sending() is true and EMCON is not released, so no
    // request begun before an EMCON is still going out after its release.
    class Sending {
    public:
        Sending(GaleKey& k, uint64_t period);
        ~Sending();
        Sending(const Sending&) = delete;
        Sending& operator=(const Sending&) = delete;
        bool ok() const { return ok_; }

    private:
        GaleKey& k_;
        bool ok_ = false;
    };
    bool sending();

    // The station's steps (docs/api.md, "Steps"; Network management). The
    // core holds the step's token as a y dialog's: bound to this thread's
    // connection, at most kGaleKeyTokenS, counted from sent_at (this object's
    // clock, read with now() before the prepare was sent) so it never
    // outlives the controller's. h.kind, step, service, item.channel, phrase
    // and token are the caller's; an older token of the same step is dropped.
    // Returns the prepare_id ("SP-...") and *expires_s; "" and nothing held
    // when the step keys (or grants ale) and EMCON was ordered since h.emcon.
    std::string hold_step(Held h, double sent_at, double life_s, int* expires_s);
    double now();
    enum class StepDrop { dropped, none, other_connection };
    // Drops a step's token held by this connection. other_connection (and
    // still held) when another connection holds it.
    StepDrop cancel_step(const std::string& prepare_id);
    // Drops an ALE call's y held by this connection (ale_call_cancel).
    StepDrop cancel_ale_call(const std::string& prepare_id);
    // A token of a step that keys (bench, first_on_air) is held now.
    bool keying_step_held();
    // The step a held step token is for; "" when none is held under that id.
    std::string held_step(const std::string& prepare_id);
    // Drops every token held for a connection (it closed). Returns how many.
    size_t drop_connection(unsigned long long conn);
    // An air token's burst is the very one it was prepared for: the same WAV,
    // still there, with the same sha256. False with *error otherwise.
    bool unchanged(const Held& h, std::string* error) const;
    // How many tokens are held now (expired ones dropped first).
    size_t held();

    // `key` with a taken token (control local).
    GaleKeyReply key(const Held& h);
    // `grant` with a taken standing token; on gale-key's ok the mode is on here.
    // Answered busy, it is asked again every kBusyRetryMs: here for up to
    // kBusyInlineS, then on this object's retry thread (the reply is pending),
    // never later than kGrantMarginS before the token's end. When the token
    // runs out first the grant fails, in the log and in standing_failed().
    // A grant waits behind a revoke of its mode still being asked.
    GaleKeyReply grant(const Held& h);
    // The mode ("all" for every one) goes off here first, then `revoke` is sent.
    // A grant of it still being asked is dropped. Answered busy, it is asked
    // again as a grant is, with no end: EMCON's revoke of every grant depends
    // on it. One refused for kRevokeBusyShowS is told in the log, once, and
    // standing_waiting() marks it overdue.
    GaleKeyReply revoke(const std::string& mode, const std::string& why);

    // A grant or revoke the controller answered busy, still being asked.
    struct StandingWait {
        std::string what;      // "grant" or "revoke"
        std::string mode, service;  // service: a grant's ("" for a revoke)
        int busy = 0;          // busy answers so far
        double for_s = 0;      // since the first busy answer
        double left_s = -1;    // a grant: its token's life left; -1 for a revoke
        bool overdue = false;  // a revoke refused for kRevokeBusyShowS or more
    };
    std::vector<StandingWait> standing_waiting();
    // The last grant of each mode that failed while the controller was busy
    // (its token ran out, or the controller refused it when asked again):
    // mode -> why. Cleared by a later grant or revoke of the mode.
    std::map<std::string, std::pair<std::string, std::string>> standing_failed();  // mode -> (service, why)
    // The mode goes off here only (gale-key already dropped it); nothing is sent.
    void forget(const std::string& mode);
    // Every mode granted for this service goes off here only; nothing is sent.
    // The controller's standing gate is per service (station-controller.md,
    // part 3). Returns the modes turned off.
    std::vector<std::string> forget_service(const std::string& service);
        bool standing_on(const std::string& mode);
        uint64_t machine_epoch(const std::string& service);
    std::vector<std::string> standing();
    // Every standing grant that may be on, as (mode, service): the core's own,
    // and those the controller reported last (it can outlive a core).
    std::vector<std::pair<std::string, std::string>> standing_services();

    // An automatic key under a standing grant (control automatic), run on this
    // object's own thread. There, claim is called first and the key is sent
    // only when it returns true (the core marks the burst asked, once); then
    // done is called with gale-key's reply. A job still waiting when the
    // object halts is never sent and never claimed.
    void key_standing(const KeyItem& it, const std::string& mode, std::function<bool(const KeyItem&)> claim,
                      std::function<void(const KeyItem&, const GaleKeyReply&)> done);
    // Stops the thread; jobs not yet started are dropped. Called by the core's
    // stop() so no callback reaches a core that is going away.
    void halt();
    GaleKeyReply key_standing_now(const KeyItem& it, const std::string& mode);

    // link = controller (docs/api.md, "Keying"): frames go down over STANAG 5066
    // SIS on this link, never as prepare, key or cancel on the local socket,
    // and their SIS answer is the result. The local socket keeps status, grant
    // and revoke. Set before the core's set_gale_key; this starts the link.
    void set_sis(std::shared_ptr<SisControllerLink> sis);
    bool controller_link() const { return sis_ != nullptr; }
    SisControllerLink* sis() const { return sis_.get(); }
    // Called once per frame handed down over SIS, from the link's thread or
    // this object's: local transmission, ARQ delivery or refusal, or a result
    // recovered through status.last if the response is missing, with
    // why: the controller's
    // sentence from status.last under the frame's sha256, else the Annex A
    // reason. For a keyed frame, why names the channel status.last gives (""
    // when it gives none). For unknown it is kSisResultUnknown.
    using SisResult = std::function<void(const std::string& burst, SisOutcome outcome, const std::string& why)>;
    void set_sis_result(SisResult r);
    // Received traffic: each S_UNIDATA_INDICATION the link takes (SAP 13 or 14,
    // with a U_PDU), passed on from the link's thread with no lock of ours held.
    // One that comes before this is set is logged and dropped.
    using SisRx = std::function<void(const SisIndication& in)>;
    void set_sis_rx(SisRx r);
    // How each indication was heard (docs/api.md, "reception"). After the
    // core has the row (SisRx returned), status is read on this object's
    // thread at once and again kHeardRecheckMs later; the answer is given
    // once per indication: report controller with the matched entry, or
    // report none with why after the second read. Called on this object's
    // thread with no lock of ours held.
    using SisHeard = std::function<void(const std::string& service, const std::string& sha256, const Reception& r)>;
    void set_sis_heard(SisHeard h);
    // An indication on service's socket, with its U_PDU's sha256, waits for
    // its heard entry. Called by the SIS receive path; public for tests.
    void heard_wait(const std::string& service, const std::string& sha256);
    size_t heard_waiting();
    static constexpr int kHeardRecheckMs = 2000;
    // Live bursts whose content check has not ended. While any waits, status is
    // read every kCheckPollMs on a thread of its own; each entry's result is
    // given once, on that thread with no lock of ours held. After kCheckLimitS
    // with no result the state is no_result: the longest check measured on the
    // stations took 13 s, and the checker holds at most 4 bursts behind the one
    // it runs (about 65 s). A later result is still taken until kCheckLateS, the
    // check program's own time limit, read every kCheckLatePollMs.
    using SisCheck = std::function<void(const std::string& sha256, const BurstCheck& c)>;
    void set_sis_check(SisCheck h);
    // age_s: how long ago the wait began (a restart of the core).
    void check_wait(const std::string& sha256, double age_s = 0);
    void check_forget(const std::string& sha256);
    size_t check_waiting();
    void check_pass();  // one read now; public for tests
    static constexpr int kCheckPollMs = 1000, kCheckLatePollMs = 5000;
    static constexpr int kCheckLimitS = 120, kCheckLateS = 3600;
    // Frames handed down whose answer nobody is waiting for (the core stopped
    // before it came): each is settled from the controller's status.last
    // under the frame's sha256, on this object's thread, through the SIS
    // result. keyed and refused are the controller's word. A frame status.last
    // does not name is unknown. One it names with no result yet (gale-key has
    // the order) waits, as does every one while status does not answer; the
    // wait ends as unknown after settle_wait_s. Status is read at once, again
    // at every bind of the link, and every settle_retry_ms while any waits.
    // because: said in the log, for example "the core restarted".
    void settle(const std::vector<KeyItem>& asked, const std::string& because);
    size_t unsettled();
    // The controller's status.send_channel for a service: the label it would
    // send on now. "" with *why (the controller's) when it names none.
    std::string send_channel(const std::string& service, std::string* why);

    // One request on the controller socket, waiting at most timeout_ms (the
    // channel table's `channels` and `channels_reload`, Network management).
    // It changes no state here: neither last_state nor the radio report.
    GaleKeyReply ask_within(const std::string& request, int timeout_ms);

    // `status`, as the controller answers it. Every status read updates radio().
    GaleKeyReply status();
    // The last report of the radio's channel (status's `radio`).
    RadioReport radio();
    // The last answered status's radio rows, and how old it is.
    ControllerStatus controller_status();
    // Reads status now (blocking, up to the timeout).
    void refresh_radio();
    // Reads status on this object's thread every ms (0: only when asked).
    void set_poll_ms(int ms);
    // Why a standing mode may not go on in a service ("" when it may): its
    // table's automatic_modes, and the service worked (set by the core).
    // The name a note or an error gives a service (the core's shown_service).
    // Set before use; unset, the id as it is.
    void set_shown(std::function<std::string(const std::string&)> f);
    void set_standing_check(std::function<std::string(const std::string&, const std::string&)> f) {
        allow_standing_ = std::move(f);
    }

    // How the last request went, for the core's status: "" (nothing asked
    // yet), "answering", "busy" (it took the request and answered after the
    // timeout: a key runs until it ends) or "not answering", and why
    // (frequency-free).
    std::string last_state(std::string* why);

private:
    std::function<std::string(const std::string&, const std::string&)> allow_standing_;
    std::function<std::string(const std::string&)> shown_ = [](const std::string& id) { return id; };

    GaleKeyReply ask(const std::string& request);
    // Through around_. sha256: link = controller, the operator's y; the frame's
    // sha256 the y was given for ("" for an automatic send, which has no y).
    // period: the y's emcon_period(); nullptr for a standing key.
    GaleKeyReply send_key(const KeyItem& it, const std::string& request, const std::string& sha256 = "",
                          const std::string& standing = "", const uint64_t* period = nullptr);
    // {"cmd":CMD,"message":{"wav":ABS},"control":{to, service, channel, kind, control, final, EXTRA}}.
    // extra: members for `control`, as JSON text "\"k\":v,..." ("" none).
    std::string air_request(const char* cmd, const KeyItem& it, const std::string& control,
                            const std::string& extra) const;
    void take_radio(const GaleKeyReply& r);
    std::string wav_path(const std::string& burst) const;
    std::string new_id(const char* prefix = "KP-");
    // take, for the kinds `want` names: "step", "ale_call", or "" for air and standing.
    bool take_kind(const std::string& prepare_id, const std::string& want, Held& out, std::string* error,
                   bool keep = false);
    void drop_expired();  // caller holds mu_
    // An air token dropped without a key (caller holds mu_): kept for tell_gone.
    void gone(const Held& h, const char* why);
    std::multiset<std::string> no_key_;  // msg ids of the NoKey alive; guarded by mu_
    // Tells unanswered_ of every token gone; takes mu_, so never call it holding mu_.
    void tell_gone();
    // Runs tell_gone when it goes: declared before a method's lock, it runs after the lock is released.
    struct TellGone {
        GaleKey& k;
        ~TellGone() { k.tell_gone(); }
    };
    uint64_t emcon_period_ = 0;                    // guarded by mu_
    int sending_ = 0;                              // Sending alive and ok()
    std::map<std::string, double> emcon_dropped_;  // prepare_id -> its token's end
    Unanswered unanswered_;
    std::vector<std::pair<KeyItem, std::string>> gone_;
    void note(const std::string& msg_id, const std::string& text);
    void worker();

    // link = controller
    Prepared prepare_sis(const KeyItem& it);
    // Reads the frame once and submits those bytes. With sha256 given (the
    // y's), bytes of another sha256 are not submitted.
    GaleKeyReply submit_sis(const KeyItem& it, const std::string& standing, const std::string& sha256,
                            const uint64_t* period);
    // True while the controller's status.linked says ARQ for service's link to `to`.
    bool linked_arq(const std::string& service, const std::string& to);
    // True when service has a link to a station that is not `to`, or the
    // controller does not say. Asked only of a controller that did not repeat
    // the recipient: it would send the message to the linked station.
    bool linked_elsewhere(const std::string& service, const std::string& to);
    // late: the answer of a request that had ended unanswered. It settles that
    // frame, waiting on status or already settled, and no other.
    void on_sis(const std::string& burst, const std::string& msg_id, const std::string& sha256, SisOutcome outcome,
                const std::string& why, bool late);
    // A request that ended with no answer: its frame joins the unsettled.
    void unanswered(const std::string& burst, const std::string& msg_id, const std::string& sha256,
                    const std::string& because);
    std::shared_ptr<SisControllerLink> sis_;
    SisResult sis_result_;
    SisRx sis_rx_;
    struct Unsettled {
        std::string burst, msg_id;
        std::string sha256;   // "" until read from the frame in the outbox
        std::string because;
        std::chrono::steady_clock::time_point until;
    };
    std::deque<Unsettled> unsettled_;
    bool settle_now_ = false;
    int settle_wait_s_ = 270, settle_retry_ms_ = 2000;  // the link's (SisLinkConfig)
    void settle_pass();  // on the worker thread

    // How received bursts were heard (set_sis_heard).
    struct Wait {
        unsigned long long id = 0;
        std::string service, sha256;
        int reads = 0;
        std::chrono::steady_clock::time_point next{};
    };
    std::deque<Wait> heard_waits_;
    unsigned long long heard_n_ = 0;
    bool heard_kick_ = false;  // a wait came, or the floors are to be read
    HeardMatcher matcher_;
    SisHeard sis_heard_;
    void heard_pass();  // on the worker thread

    struct CheckWait {
        double since = 0;     // clock_() when the wait began
        bool expired = false; // no_result was given
        std::set<std::string> seen;  // "boot|seq" whose result was given
    };
    std::map<std::string, CheckWait> check_waits_;  // by sha256
    SisCheck sis_check_;
    std::condition_variable check_cv_;
    std::thread check_thread_;
    void check_worker();

    std::shared_ptr<GaleKeyLink> link_;
    std::string outbox_;
    std::function<double()> clock_;
    std::function<void(const std::string&, const std::string&)> log_;
    Around around_;
    std::mutex mu_;
    std::map<std::string, Held> held_;
    std::map<std::string, bool> standing_;
    uint64_t machine_epoch_ = 0;
    std::map<std::string, std::string> standing_service_;  // mode -> the service it was granted for
    std::string last_, last_why_;
    RadioReport radio_;
    ControllerStatus ctl_;   // at_unix, answered, last_ok, why, radios
    double ctl_at_ = 0;      // clock_() at the answered read
    int poll_ms_ = 0;

    struct Job {
        KeyItem item;
        std::string mode;
        std::function<bool(const KeyItem&)> claim;
        std::function<void(const KeyItem&, const GaleKeyReply&)> done;
    };
    std::deque<Job> jobs_;
    std::condition_variable cv_;
    std::thread thread_;
    bool stop_ = false;

    // Standing grants and revokes answered busy, in the order asked (#27).
    struct Busy {
        unsigned long long id = 0;
        std::string cmd;      // "grant" or "revoke"
        Held h;               // a grant's taken token (mode, service, until)
        std::string mode, why;  // a revoke's
        double since = 0;     // clock_() at the first busy answer
        int busy = 0;
        bool shown = false;   // a revoke told overdue
        bool not_up = false;  // a revoke: gale-key was not up yet
        bool waiter = false;  // the request that queued it still waits for its answer
    };
    std::deque<Busy> busy_;
    std::map<unsigned long long, GaleKeyReply> busy_done_;  // answers for a waiting request
    unsigned long long busy_n_ = 0;
    std::map<std::string, std::pair<std::string, std::string>> failed_;  // mode -> (service, why)
    std::condition_variable busy_cv_;
    std::thread busy_thread_;
    // Held around each grant and revoke request, so one asked again on the
    // retry thread and one asked by a caller reach the controller in order.
    // Taken before mu_, never while holding it.
    std::mutex order_mu_;
    static std::string grant_request(const Held& h);
    static std::string revoke_request(const std::string& mode);
    // Queues b and waits up to the rest of kBusyInlineS (from t0) for its
    // answer; the pending reply when it is still being asked.
    GaleKeyReply busy_wait(Busy b, std::chrono::steady_clock::time_point t0, const GaleKeyReply& last);
    // One pass over busy_: each one asked once, in order. On the retry thread.
    void busy_pass();
    void busy_worker();
    // The effects of a grant's or revoke's answer, and its log line.
    // False when the controller granted a y from before an EMCON: not on here,
    // and the caller revokes it.
    bool granted(const Held& h, const GaleKeyReply& r, int busy);
    void revoked(const std::string& mode, const std::string& why, const GaleKeyReply& r, int busy);
};

}  // namespace pna
