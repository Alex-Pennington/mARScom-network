// The headless core: owns the store, the send queue and the modem, and
// answers to whatever front end is attached through the local API.
#pragma once

#include <map>
#include <utility>

#include "ale_host.h"
#include "cipher_slot.h"
#include "frame.h"
#include "gale_key.h"
#include "keys.h"
#include "station.h"
#include "link_monitor.h"
#include "ops.h"
#include "modem.h"
#include "tuner.h"
#include "route.h"
#include "services.h"
#include "store.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <set>
#include <thread>

namespace pna {
namespace acp127 { struct Message; }

namespace sv {
struct Paths;
}

// A decode whose burst left the air more than this many seconds before it
// reaches the core is late: it is still received traffic, but it is not the
// air heard now, so it never restarts tx_gap_s and never holds a send. The
// live paths hand a burst over within about a second of its end (live-110a's
// hand-over, then its SIS indication); a scanner capture's listing comes only
// after the capture closes and its verdict runs, tens of seconds on. Five
// seconds sits clear of both, and under CP's 6 s gap, so a decode let through
// as live is one the gap was meant for.
constexpr double kLateDecodeS = 5.0;

struct CoreConfig {
    std::string station;      // our station name, e.g. "AAM499"
    std::string db_path;      // SQLite file
    int max_attempts = 3;     // modem failures before a message is marked failed
    int retry_delay_s = 10;   // first retry delay; doubles each time
    bool send_acks = true;    // answer each received message with an ACK frame
    // Hold each message until greybeard-ale reports a link to its station
    // (needs a link monitor). ACKs are not held: they answer a station just heard.
    bool link_gate = false;
    // A message that went out and got no ack goes again after this long, up
    // to ack_retries more times, then waits as unacked (as CP's chat does,
    // src/cp dialogchat.cpp). It goes again by itself when its station is
    // heard. 0: no timer.
    int ack_timeout_s = 120;
    int ack_retries = 2;
    // Seconds to wait after the last send or the last received byte before
    // keying up again, ACKs included, so a half-duplex far end has turned
    // round (CP waits 6 s). 0: none.
    int tx_gap_s = 0;
    // Bare text with no PNA1 frame (an MSC station's traffic) that stops
    // part-way is taken as it stands after this many quiet seconds.
    int loose_quiet_s = 5;
    // With link_gate: a message that has waited this long for a link to its
    // station gives up and fails (requeue sends it again). 0: waits forever.
    int link_wait_s = 0;
    // Handling times by precedence, in minutes (FLASH, IMMEDIATE, PRIORITY,
    // ROUTINE). A message still not sent past its time is said once in the
    // log and shown as overdue. 0 for a precedence: no warning.
    int handling_min[4] = {10, 30, 180, 360};
    // A message still queued or unacked this many hours after it was filed
    // is marked expired and not sent (requeue sends it again). 0: never.
    int expire_h = 0;
    // Every burst heard, as heard, goes into a day file here
    // (YYYY-MM-DD.log). Empty: no raw receive log.
    std::string raw_rx_dir{};
    // A long tape or bundle sent in numbered parts (parts.h) is held until
    // every part has come. A set still incomplete this long after a part
    // came drops that part; a repeat starts afresh. 0: held forever.
    int parts_hold_s = 72 * 3600;
    // The service of traffic heard on a link that names no channel (the
    // loopback, STANAG 5066 and Appendix A links): the one network that link
    // belongs to. "" leaves such traffic with no service. Never used for a
    // modem decode: that takes its capture's channel's service, or none.
    std::string rx_service{};
    // Each store commit waits for the disk (store.h). Only tests turn it off:
    // thirty-odd cores on one busy disk otherwise wait on fsync, not on work.
    bool durable_commits = true;
    // A service's identity file for this core alone, by service name, read in
    // place of the host's (station_view.h service_own: --SERVICE-own-address, or
    // the table's keying.identity_file). Only a test stand sets it: several
    // cores in one process share the host's files, and each needs its own
    // address in a service (docs/api.md, Services, "Each service's address on a send").
    std::map<std::string, std::string> own_address_files{};
    // Only the zero-airtime practice pair opts in. Other transports keep their cadence.
    bool instant_loopback = false;
};

// How submit queues a message (docs/api.md, "Services").
struct SendOpts {
    bool held = false;     // queued as held, so it waits until released
    std::string service;   // the message's service: the operator's pick, or its source's ("" none)
    std::string channel;   // the channel label the operator picked ("" none: the radio's, as the controller reports it)
    std::string link;      // "plain": sent as the text alone whatever the station's link format (PLAIN)
    std::string route_service;  // the service of the routing rule it goes on ("" none)
    std::string format;         // its compose format (procedure id), checked against the service's cipher lock ("" not named)
    std::string resend_of;      // original outbound ID for a whole-message retransmit
    std::string transport;
    std::string payload_mode;  // empty leaves the mode to the controller
    bool enciphered = false;    // codress: only in a service whose table allows encryption
    bool require_controller_channel = false;  // internally generated traffic confined to its net's channel
    bool answers_heard = false;  // a receipt or machine answer: back to the call a message came from
    static SendOpts in(std::string service, std::string channel = "", std::string format = "") {
        SendOpts o;
        o.service = std::move(service);
        o.channel = std::move(channel);
        o.format = std::move(format);
        o.enciphered = o.format == "ACP127_CODRESS";
        return o;
    }
};

// How a station is reached on the air.
//  pna1   our own frame and ACK (appliance to appliance; the default)
//  plain  the message text alone, as an MSC CP station sends it. Chat goes
//         in CP's chat form and is answered "ack|ID"; other traffic gets no
//         ack on the air.
bool valid_link_format(const std::string& f);

struct CoreStatus {
    std::string station;
    std::string modem;
    bool modem_ready = false;
    bool modem_busy = false;
    std::string sending;  // id on the air now, empty if none
    QueueCounts counts;
    size_t frames_dropped = 0;
    int acks_waiting = 0;
    bool link_gate = false;
    bool emcon = false;       // transmit hold: nothing goes on the air
    int held_for_link = 0;    // queued messages waiting for a link
    LinkState link;           // socket empty: no link source
};

struct MessageView {
    Message message;
    std::optional<Store::OutReceipt> receipt;
    std::optional<Store::ReceptionRow> reception;
};

class Core : public AleHost {
public:
    Core(CoreConfig cfg, std::unique_ptr<ModemDriver> modem);
    ~Core();

    void start();
    void stop();

    // Queues a message. Returns its id, or an empty string with *error set.
    // Its service comes from the one route function (route.h): the
    // destination's book entry, else o.service; a crossing is refused.
    std::string transport_refusal(const std::string& transport) const;
    std::string payload_mode_refusal(const std::string& service, const std::string& mode) const;
    std::string submit(const std::string& to, char prec, const std::string& body, std::string* error,
                       const SendOpts& o = SendOpts());
    // Why submit refuses this send, or "". A caller that takes serial numbers
    // asks first, so a refused message uses up none. *route and *source are set
    // when nothing refuses.
    std::string send_refusal(const std::string& to, char prec, const std::string& body, const SendOpts& o,
                             Route* route = nullptr, std::string* source = nullptr);

    // The messages one request queues are stored together or not at all
    // (mARScom-network #30). While a Batch is open on a thread, submit gives
    // each message its id and holds it: it is not in the store, so it is not
    // counted, released or sent. batch_commit() stores them, with what belongs to
    // them (clear copies, resend queue marks, log lines), in one transaction;
    // without it they are gone. A Batch inside another of the same core
    // does nothing.
    class Batch {
    public:
        explicit Batch(Core& c);
        ~Batch();
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;

    private:
        friend class Core;
        Core& core;
        Batch* outer;
        bool open;
        std::vector<std::function<void()>> writes;  // run in the commit's turn
        std::vector<std::string> told;              // event lines for on_log
    };
    // Stores what this thread's batch holds, before a handler's own work that
    // must come after it; what is submitted later is stored at once. Throws,
    // with nothing stored, when the store refuses. No batch: does nothing.
    void batch_commit();
    void batch_drop();  // what the batch holds is gone, never stored
    // The same for a part of it: what was submitted since the mark is gone.
    using BatchMark = std::pair<size_t, size_t>;
    BatchMark batch_mark() const;
    void batch_drop_since(const BatchMark& m);

    // The one route function (route.h), with this station's tables and book.
    Route route_for(const std::string& service, const std::string& to, const std::string& channel = "",
                    const std::string& route_service = "");

    // The service tables (services.h). Set before start(); none: every
    // service is refused.
    void set_services(std::shared_ptr<const Services> s) { std::atomic_store(&services_, std::move(s)); }
    const Services* services() const override { return std::atomic_load(&services_).get(); }
    std::shared_ptr<const Services> services_ptr() const { return std::atomic_load(&services_); }

    // The radio's channel as the station controller reports it (gale_key.h);
    // unknown when no controller is set or it has not answered.
    RadioReport radio_channel() override;
    // AleHost: what `status`, voice_audio, station_log and the guide ask of the
    // message side (api_server.cpp, core.cpp, api_guide.cpp).
    StatusHead status_head() override;
    void usage_sources(std::vector<UsageSource>& sources, std::set<std::string>& sent_ids) override;
    std::vector<KeyedBurst> keyed_bursts_last_hour() override;
    std::string advisor_name() override;
    DutyView duty_view() override;
    std::optional<std::string> reception_block(const std::string& msg_id) override;
    int64_t log_now() override;
    std::vector<StationLogEntry> station_log(int64_t from, int64_t to, int limit) override;
    std::string guide_dir() const override;
    bool identity_from_station_file() const override { return false; }
    bool reload_plan_without_controller() const override { return false; }
    // AleHost: the channel labels and the route function's refusal, from this core's tables.
    ChannelPlan* channel_plan() override { return ops_ ? &ops_->channels() : nullptr; }
    std::string route_refusal(const std::string& service, const std::string& to, const std::string& channel) override;

    // The services worked now (docs/api.md, "The services worked"): the
    // settings row `services`, each a table marked worked. Until set: every
    // table marked worked.
    void set_services_on(const std::vector<std::string>& on);
    bool service_on(const std::string& name) const override;
    std::vector<std::string> services_on() const override;

    // A station's service: its book entry's, else the service whose identity
    // file or word log names its call (station_view.h service_calls). "" when
    // neither knows it. *why says how it is known.
    std::string call_service(const std::string& call, std::string* why = nullptr) const;
    // The automatic modes are the tables' (docs/api.md, "Automatic modes come
    // from the table"). Why an automatic send of `service` in `mode`
    // (routing, machine, auto_qsl, or "ack" for the core's ACKs and answers;
    // never ale, which the core does not send)
    // to `call` may not go ("" when it may): the service has no table, is
    // off, or does not allow the mode, or the station is of a service that
    // does not. Operator sends never ask this: the route function decides them.
    std::string auto_refusal(const std::string& call, const std::string& service, const std::string& mode) const;
    // The station alone: why `call`'s own service allows no `mode` ("" when it
    // does, or the station's service is not known).
    std::string station_refusal(const std::string& call, const std::string& mode) const;

    // Next value of a named counter, 1..wrap (see Store::next_counter).
    int64_t next_counter(const std::string& key, int64_t wrap);

    std::string submit_acp127(const std::string& to, acp127::Message& msg, std::string& text,
                              std::string* error, const SendOpts& options);
    // Reserve both ACP127 serials under one lock and one durable commit.
    std::pair<int, int> next_acp127_serials(const std::string& channel, const std::string& originator);

    const std::string& station() const override { return cfg_.station; }
    // The address a send of `service` goes out under (docs/api.md, Services,
    // "Each service's address on a send"): the first address in the file its
    // table names as keying.identity_file, read now, '@' taken off; for a table
    // with no identity file, the station's call. "" with *why when the service
    // has none of its own: "the S service has no address of its own: ...".
    // Never another service's address, and never the station's for a service
    // whose table names an identity file.
    std::string service_address(const std::string& service, std::string* why = nullptr) const;
    // True when a frame to `call` is this station's: its call, or an address
    // in any service's identity file.
    bool is_own_address(const std::string& call) const;
    // A QSL receipt back (docs/api.md, "A receipt back"): for a message of
    // ours, and the message a received receipt answers.
    std::optional<Store::OutReceipt> out_receipt(const std::string& out_id);
    std::optional<Store::OutReceipt> receipt_for(const std::string& receipt_id);
    const std::string& db_path() const { return cfg_.db_path; }
    int parts_hold_s() const { return cfg_.parts_hold_s; }
    // The resend queue (Store::PartAsk). Held resends go to the queue by
    // themselves at their time (the next net slot); EMCON still holds them.
    void put_part_ask(const Store::PartAsk& a);
    void set_part_ask(const std::string& request_id, int part, const std::string& state, const std::string& sent_id,
                      int64_t at);
    std::vector<Store::PartAsk> part_asks();
    // Bursts the station controller reported keyed in the hour before now
    // (Store::Keyed): the status strip's `keyed` source (docs/api.md, status).
    std::vector<Store::Keyed> keyed_last_hour();

    CoreStatus status();
    std::vector<std::string> store_problems() const override;
    // greybeard-ale's link state (see link_monitor.h). Set before start().
    void set_link_monitor(std::shared_ptr<LinkMonitor> m) { link_ = std::move(m); }
    LinkMonitor* link_monitor() const override { return link_.get(); }
    // The LDG tuner and the keying sequence around it (tuner.h). Set before
    // start(). Without one, or with one holding no daemon, the core still
    // records the channel tuner_channel names (gale-key keys on it); the
    // other tuner calls answer that no tuner is set up.
    void set_tuner(std::shared_ptr<TunerKeying> t) {
        tuner_ = t ? std::move(t) : std::make_shared<TunerKeying>(nullptr);
    }
    TunerKeying* tuner() const override { return tuner_.get(); }
    // Whether a message to `station` would wait for a link now. A broadcast
    // (ALL) never waits: it goes out for whoever is listening.
    bool waits_for_link(const std::string& station) const;
    // Whole seconds (rounded up) the turnaround gap (tx_gap_s) still holds a
    // write: 0 when none holds it. Every burst heard restarts it.
    int tx_gap_left_s();
    // The station book (ops.h): nets hear stations through it. Set before start().
    // The book and plan refuse a service with no table (valid means "has a table").
    void set_ops(std::shared_ptr<Ops> ops);
    Ops* ops() const { return ops_.get(); }
    // The station's codress keys (keys.h). Set before start(); none: codress
    // is neither sent nor read.
    void set_keyring(std::shared_ptr<keys::Keyring> k) {
        keys_ = std::move(k);
        tie_cipher();
    }
    keys::Keyring* keyring() const { return keys_.get(); }
    // The cipher slot (cipher_slot.h): built-in pna-aes until a module is
    // installed. dir is where an installed module lives (STATION.cipher).
    // A new slot takes effect at once; the keyring follows it.
    void set_cipher(std::shared_ptr<cipher::Slot> s) {
        {
            std::lock_guard<std::mutex> g(cipher_mu_);
            cipher_ = s ? std::move(s) : cipher::Slot::builtin();
        }
        tie_cipher();
    }
    std::shared_ptr<cipher::Slot> cipher() const {
        std::lock_guard<std::mutex> g(cipher_mu_);
        return cipher_;
    }
    void set_cipher_dir(std::string d) { cipher_dir_ = std::move(d); }
    const std::string& cipher_dir() const { return cipher_dir_; }
    // Queues a codress copy and keeps its plain copy beside it (Store::set_clear).
    std::string submit_codress(const std::string& to, char prec, const std::string& codress, const std::string& clear,
                               const std::string& key, std::string* error, const SendOpts& o = SendOpts());
    std::optional<std::pair<std::string, std::string>> clear(const std::string& id);
    // Writes a line to the station's event log (key loads and zeroizes).
    void note(const std::string& text) override;
    // The same, against one message (its EVENTS tab): operator marks, QSLs, retransmits.
    void note_on(const std::string& msg_id, const std::string& text) override;
    // Deletes these messages (the in box's purge, api_inbox.cpp, which picks
    // them) and writes one line saying so. Returns how many went.
    int purge(const std::vector<std::string>& ids, const std::string& why);

    // The station's own keypair (station.h). Set before start(); none: no
    // signing, no cards, no sealed tapes.
    void set_identity(std::shared_ptr<station::Identity> id, std::string path) {
        id_ = std::move(id);
        id_path_ = std::move(path);
    }
    const station::Identity* identity() const { return id_.get(); }
    // Replaces the keypair (a restore from backup) and saves it.
    bool replace_identity(const station::Identity& id, std::string* error);
    // Cards of other stations. card_for() gives this station's own card too.
    std::optional<station::Card> card_for(const std::string& call);
    // Adds a card. A station already held with other keys is refused unless
    // replace is set (a new card for a rebuilt station); then it must be
    // checked again. *what is "added", "same" or "replaced".
    bool add_card(const std::string& text, const std::string& source, bool replace, station::Card& card,
                  std::string& what, std::string* error);
    std::vector<Store::CardRow> cards();
    // The operator read the fingerprint back with the station by voice.
    bool verify_card(const std::string& call, const std::string& fingerprint, std::string* error);
    bool card_verified(const std::string& call);
    // Names a station as a keymaster (its sealed key tapes open here) or
    // takes that away. Naming needs the card checked by voice first.
    bool set_card_keymaster(const std::string& call, bool keymaster, std::string* error);
    bool card_keymaster(const std::string& call);
    // A card that arrived on a trusted path (a handout carried by hand, or
    // this station's own backup): held as checked, keymaster as given. A
    // different card already held for that station is refused unless
    // replace is set. *what as add_card's.
    bool add_trusted_card(const std::string& text, const std::string& source, bool keymaster, bool replace,
                          station::Card& card, std::string& what, std::string* error);
    // The member's choice of keymasters (docs/crypto.md). accept: the
    // fingerprint is checked against the card held, the card is marked
    // checked and keymaster, and any refusal is taken back; how says how it
    // was confirmed ("voice", "in person"). refuse: the keymaster mark comes
    // off and the refusal is kept with the card's fingerprint. Neither
    // removes the card: signed plain traffic still checks.
    bool accept_keymaster(const std::string& call, const std::string& fingerprint, const std::string& how,
                          std::string* error);
    bool refuse_keymaster(const std::string& call, std::string* error);
    // "accepted", "refused" (this fingerprint was refused) or "undecided".
    std::string keymaster_choice(const std::string& call, const std::string& fingerprint);
    void put_pending_handout(const Store::PendingHandout& p);
    void remove_pending_handout(const std::string& key);
    std::vector<Store::PendingHandout> pending_handouts();
    std::vector<Message> list(int limit);
    std::optional<Message> get(const std::string& id);
    std::optional<MessageView> message_view(const std::string& id);
    // How a received row's burst was heard (docs/api.md, In box,
    // "reception"): its stored row, or nothing for a row with no block.
    std::optional<Store::ReceptionRow> reception(const std::string& id);
    std::vector<Message> queue(int limit);
    std::vector<Message> written_out(int limit);  // written, waiting for their key
    std::vector<Event> events(int64_t after, int limit);

    // Called for each event line (also written to the store's event table).
    void on_log(std::function<void(const std::string&)> fn) { log_fn_ = std::move(fn); }

    // Transmit hold (EMCON): nothing goes on the air, ACKs included, until
    // the operator releases it. On at each start, whatever it was before
    // (emcon.h).
    void emcon_on() override;
    bool emcon() override;
    std::string emcon_cause() override;
    // The automatic modes a layer above has on by its settings (the BBS). Read
    // for the question a release asks, never with mu_ held. Null: none.
    void set_setting_modes(std::function<std::vector<EmconMode>()> f);
    EmconAsk emcon_ask() override;
    bool release_emcon(const std::string& prepare_id, EmconAsk* now) override;
    // The operator's hand on the queue. Each returns false with *error when
    // the message isn't one of ours or isn't in a state it can leave.
    bool cancel(const std::string& id, std::string* error,     // not while on the air
                const std::string& by = "the operator");
    bool hold(const std::string& id, std::string* error);     // queued -> held
    bool release(const std::string& id, std::string* error);  // held -> queued
    bool requeue(const std::string& id, std::string* error);  // failed, unacked, cancelled, expired -> queued

    // Orderwire: operator-to-operator text, sent as typed with no frame, no
    // serial and no ack, ahead of traffic. Not kept as a message; the log
    // holds it. Held by EMCON like everything else. It goes in `service`, else
    // the service of the station it goes to in the book, else the service this
    // station receives in, and from this station's address in that service.
    bool orderwire(const std::string& to, const std::string& text, std::string* error,
                   const std::string& service = "");
    // The end of today's raw receive log, at most max bytes, non-printing
    // bytes as dots. Empty when there is no raw log.
    std::string raw_rx_tail(size_t max) override;
    // Messages past their handling time and still not sent or acked.
    std::vector<std::string> overdue();
    // How a station is reached (LinkFormat above).
    bool set_link_format(const std::string& station, const std::string& format, std::string* error);
    std::string link_format(const std::string& station);
    std::vector<std::pair<std::string, std::string>> link_formats();

    // The station controller's caller (gale_key.h). Set before start(); none:
    // nothing is ever handed down and every burst stays written.
    void set_gale_key(std::shared_ptr<GaleKey> g);
    GaleKey* gale_key() const override { return gk_.get(); }
    // Where the y of an order with no burst is held (GaleKey::hold_order):
    // the station controller's caller, else one with no link, so a station
    // without a controller holds its questions the same way.
    GaleKey& orders();
    // The y of an order (retransmit, roundtrip_start): takes its held question,
    // which named `binding`. Null with *error when there is none, it was held
    // before an EMCON, or it named something else. While the result lives,
    // EMCON is not released (GaleKey::Sending).
    std::unique_ptr<GaleKey::Sending> answer_order(const std::string& order, const std::string& prepare_id,
                                                   const std::string& binding, std::string* error);
    // The burst an operator's y would key: by message id, or by burst file
    // name. False with *error when it may not be handed to the controller: not
    // a written burst of ours, already asked, no route (the route function
    // refuses a crossing of message, destination and channel), no channel,
    // or EMCON on.
    bool key_item(const std::string& msg_id, const std::string& burst, KeyItem& it, std::string* error) override;
    // The same checks again, then the burst is marked asked (once) just
    // before the key goes: false with *error when it may not go now.
    bool claim_key(const KeyItem& it, std::string* error,
                   const std::function<bool(std::string*)>& take = {}) override;
    // For tests: how long after a hand-down cancel waits for the result.
    void set_cancel_wait(int seconds) { cancel_wait_s_ = seconds; }
    // For tests: as if id had been handed down this much earlier.
    void age_handed(const std::string& id, int seconds) {
        std::lock_guard<std::mutex> g(mu_);
        handed_at_[id] -= std::chrono::seconds(seconds);
    }
    // For tests: run in claim_key's turn, just before the y is taken.
    void set_before_take(std::function<void()> f) { before_take_ = std::move(f); }
    // gale-key never got the key: the burst may be asked again.
    void unclaim_key(const KeyItem& it) override;
    // What a y dialog answered n undoes (docs/api.md, qsl and "hold, release,
    // cancel, requeue"). A y dialog dropped without its y (key_cancel, past
    // its life, its connection closed) for a message of ours still written
    // and not handed down, or still queued: a qsl receipt is cancelled and
    // the in-box QSL mark its qsl set is cleared; a message a release or a
    // requeue took from held is held again. Network management.
    //
    // qsl with send=Y: out_id is its receipt; qsl_at the qsl_at the call set
    // on the received message qsl_of (0 when it was marked already).
    void undo_on_n(const std::string& out_id, const std::string& qsl_of, int64_t qsl_at);
    // Runs the undo of every y dialog dropped so far (the loop runs it too).
    void y_unanswered() override;
    // The BBS marks each automatic send with its standing mode (machine,
    // routing, auto_qsl): once written, its burst is keyed under that
    // standing grant, only while the mode is on.
    void set_key_mode(const std::string& msg_id, const std::string& mode);
    // A mode turned off (BBS-SETUP, or the operator's standing_off): off here,
    // and gale-key is told to revoke it.
    void standing_off(const std::string& mode, const std::string& why);
    // ACK and orderwire bursts written to the outbox and not yet answered by
    // gale-key's result: keyed under standing "machine" only, MARS only.
    size_t answer_bursts() override;

    // For tests: run one scheduler pass now.
    void tick();

private:
    std::pair<int, int> reserve_serials_locked(const std::string& channel, const std::string& originator);
    std::string admit(const std::string& to, char prec, const std::string& body, std::string* error,
                      const SendOpts& options, const std::function<std::string()>& render);
    void loop();
    void wake_loopback_locked();  // caller holds mu_
    bool rx_quiet_piece(const std::string& bytes);  // caller holds mu_
    void handle_rx(const std::string& bytes, bool from_sis = false);
    void decode_in(const ModemDecode& d);
    // link = controller: one S_UNIDATA_INDICATION, one decoded bare 110A burst
    // (docs/api.md, Keying). Read as a capture's decode is: decode_in, then
    // handle_rx, in the service of the socket it came on. Called from the
    // link's thread, never under mu_.
    void sis_in(const SisIndication& in);
    void handle_tx_done(bool ok, const std::string& err);
    // The outbox write-back: gale-key keyed a burst (sent from now) or
    // refused it (failed, with why).
    // by names who keyed it, for the log ("gale-key", "the station controller").
    void handle_key_result(const std::string& burst, bool keyed, const std::string& why,
                           const std::string& by = "gale-key", bool delivered = false, bool undelivered = false);
    // link = controller: a frame handed down whose result the controller's
    // status does not give (gale_key.h, settle). The message fails with why,
    // never as "not keyed": it may have been.
    void handle_key_unknown(const std::string& burst, const std::string& why);
    // link = controller: frames go down over STANAG 5066 SIS (gale_key.h set_sis).
    bool sis_link() const { return gk_ && gk_->controller_link(); }
    // link = controller: a reject saying "no standing grant for service S"
    // turns off every mode granted for S here too (caller holds mu_).
    void no_grant_for(const std::string& service, const std::string& why);
    // The service of the channel a capture was heard on, from the dial its
    // name carries ("" when no channel of the plan is on that dial).
    std::string heard_service(const ModemDecode& d);
    // The label of the radio's channel, as the controller last reported it ("" unknown).
    std::string radio_label_locked();
    std::string link_format_key(const std::string& station);
    std::string link_format_locked(const std::string& station);
    // Every line goes through without_dial_tags first (no capture name with its
    // _<dial>kHz tag reaches the log).
    void record_event(const std::string& msg_id, const std::string& text);
    // The EMCON flag and the log lines the store has not taken yet: written
    // only if that needs no wait. Caller holds mu_.
    void write_waiting();
    std::atomic<bool> rx_lost_{false};  // the modem asks: ModemDriver::Callbacks::stored
    // Whoever writes under mu_ takes a turn: mu_ and the store's write lock
    // together. No thread waits for another connection's lock while it holds
    // mu_, so EMCON, status and the loop are never behind that lock.
    enum class Turn {
        once,     // one try: the loop and a key order
        operate,  // an operator's command: waits kOperatorWait, then nothing is done
        traffic,  // received and sent traffic: waits until the core stops
    };
    // Below the screen's request limit (mARScom-web REQUEST_TIMEOUT_MS, 5 s).
    static constexpr std::chrono::seconds kOperatorWait{3};
    // The one lock order of the core: mu_, then the station book's lock
    // (Ops::mu_), then the store's write lock. The write lock is always taken
    // last. A turn reads the book while it holds the write lock, and a book
    // write holds the book's lock while it waits for the write lock: a turn
    // that had the write lock first would wait for that writer, and the writer
    // for the turn. So a turn takes all three or none, and waits for none of
    // the two locks while it holds mu_. No other mutex a turn takes is held by
    // a writer of another connection.
    struct StoreTurn {
        StoreTurn(Core& core, Turn turn);
        ~StoreTurn() noexcept(false);  // commits, then lets mu_ go
        explicit operator bool() const { return lock.owns_lock(); }
        void commit();  // ends the store's part; mu_ stays held
        Core& c;
        std::unique_lock<std::mutex> lock;
        std::unique_lock<std::recursive_mutex> book;  // let go before mu_
        bool open = false;
        bool traffic = false;
        bool counted = false;  // a failure goes in store_failed_
        size_t acks = 0;   // acks_ and after_ at the start: a failed commit takes
        size_t after = 0;  // the later ones back
        int uncaught;
    };
    using Lines = std::vector<std::pair<std::string, std::string>>;  // log lines: msg id, text
    // A write of another connection (the station book, the clear bytes) would
    // wait for this thread's own transaction: it runs after the commit, and
    // with mu_ let go, so no wait for the write lock is under it (what is
    // queued outside a turn is run by the loop). Caller holds mu_.
    void after_commit(std::function<Lines()> f);
    void run_after();  // caller holds no lock
    void say(const Lines& lines);  // caller holds mu_
    std::atomic<int64_t> waiting_since_s_{0};  // steady clock: since when traffic waits; 0: none
    std::atomic<int> store_failed_{0};         // writes given up or refused since the start
    std::vector<std::function<Lines()>> after_;
    bool in_turn_ = false;
    std::atomic<bool> stopping_{false};
    std::atomic<int> turns_waiting_{0};  // traffic turns: the loop lets them go first
    bool emcon_unwritten_ = false;
    static thread_local Batch* t_batch_;  // the innermost on this thread
    Batch* batch() const;                 // this core's open one on this thread
    std::deque<std::pair<std::string, std::string>> log_waiting_;  // msg id, text
    void log(const std::string& msg_id, const std::string& text);
    std::string without_dial_tags(const std::string& text);
    void release_due_parts();  // caller holds mu_
    void read_codress(const std::string& id, const std::string& body);  // caller holds mu_
    // caller holds mu_ for these:
    struct Hearings {
        std::vector<std::string> peers;
        // A negative answer cannot itself restart the retry budget it used.
        std::set<std::string> nacked;
    };
    void heard(const std::string& src, const std::set<std::string>& nacked);
    // The station controller (or gale-key) keys every send, and this one is the
    // operator's own (no standing mode): only his y keys it, so the core never
    // writes it again by itself. Caller holds mu_.
    bool waits_for_y(const std::string& id);
    void no_ack(const Message& m, const std::string& why);
    void loose_in(const std::string& bytes, Hearings& hearings);
    void flush_loose();
    void cut_loose(bool flush, Hearings& hearings);
    void plain_unit(const std::string& unit, bool complete, Hearings& hearings);
    void plain_chat(const std::string& text, Hearings& hearings);
    // Caller holds mu_ and has a duplicate from a live source.
    bool live_copy(const std::string& id, const std::string& src, const std::string& dst, char prec,
                   const std::string& body, const std::string& state);
    // A QSL receipt received (row rid): matched to the message of ours it answers.
    void receipt_in(const std::string& rid, const std::string& text);
    bool for_us(const std::string& call) const;
    // A service's identity file for this core: its own_address_files entry, else the host's.
    std::string own_file(const Service& sv, const sv::Paths& p) const;
    void store_in(const std::string& id, const std::string& src, const std::string& dst, char prec,
                  const std::string& body, const std::string& state, const std::string& what);
    // reception (docs/api.md, In box): a row read from the bytes being read
    // now (rx_sha_) takes their burst's block. Caller holds mu_.
    void tie_reception(const std::string& id);
    // The content check of the live burst with this sha256 (mu_ held).
    void put_check(const std::string& sha256, const BurstCheck& c);
    // A report of how the burst with this sha256 was heard: the block of each
    // row read from it that has none yet (or only "none"), and a line in the
    // DEC- row's events. Caller holds mu_.
    void put_reception(const std::string& sha256, const Reception& r, const std::string& how);
    // The controller's status: the one receive-only radio it names for the
    // scanner, "" when it names none or more than one. Never under mu_.
    std::string scanner_radio();

    CoreConfig cfg_;
    std::unique_ptr<ModemDriver> modem_;
    Store store_;
    FrameParser parser_;
    // Only the instant pair has one serialized byte stream with no decode metadata.
    std::mutex pair_stream_mu_;
    FrameParser pair_parser_;
    size_t pair_drops_ = 0;  // published under mu_ for status readers

    std::mutex mu_;
    // An answer waiting to go out: a PNA1 ACK frame, or (raw set) CP's
    // "ack|ID" text for a plain station.
    struct Answer {
        uint64_t machine_epoch = 0;
        Frame f;
        std::string raw;
        bool orderwire = false;
        std::string world;  // the service of the message it answers ("" none)
        double at = 0;      // rx_at_ of the message it answers (0: no age limit)
    };
    // Seconds, for the age of an automatic answer: gale-key's clock when there
    // is one, else the steady clock.
    double answer_now();
    // The answer is older than ack_timeout_s. The sender's wait has ended then.
    // It would still accept a later ACK, but we do not send one: nobody expects
    // an old ACK on the air. The cost: a message that the sender keyed once
    // stays "unacked" there, although we have it.
    bool answer_too_late(double at);
    std::string answer_late_why() const;
    // The time, on answer_now()'s clock, at which the core read the bytes in
    // hand; for a capture with an end time, that end on the air. A SIS
    // indication carries no time, so a late one gets its full time again.
    double rx_at_ = 0, loose_at_ = 0;  // loose_at_: the held text's
    std::map<std::thread::id, double> pending_age_;  // a capture's age, as pending_late_
    std::deque<Answer> acks_;
    bool sent_with_ack_waiting_ = false;
    std::optional<Frame> on_air_;      // what the modem is sending now
    std::string answer_service_;
    uint64_t answer_epoch_ = 0;
    double answer_at_ = 0;
    bool on_air_orderwire_ = false;
    bool on_air_plain_ = false;        // ... as bare text, no PNA1 frame
    std::string written_burst_;        // the send ended as this outbox file, not on the air yet
    EmconHold emcon_;
    std::mutex setting_modes_mu_;  // taken before mu_
    std::function<std::vector<EmconMode>()> setting_modes_;
    std::vector<EmconMode> setting_modes();
    EmconAsk emcon_facts_locked(std::vector<EmconMode> modes);
    std::chrono::steady_clock::time_point last_air_{};    // last send done or byte heard
    std::string loose_;                                   // bare text not yet cut into messages
    std::chrono::steady_clock::time_point last_loose_{};
    std::condition_variable dispatch_cv_;
    struct Arrival {
        std::condition_variable ready;
        bool committed = false;
        unsigned readers = 0;
    };
    // Protected by mu_. Only IDs with active readers have entries.
    std::map<std::string, std::shared_ptr<Arrival>> arrivals_;
    bool dispatch_pending_ = false;  // protected by mu_
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::function<void(const std::string&)> log_fn_;
    std::shared_ptr<LinkMonitor> link_;
    std::shared_ptr<TunerKeying> tuner_ = std::make_shared<TunerKeying>(nullptr);
    std::shared_ptr<Ops> ops_;
    std::shared_ptr<const Services> services_;
    mutable std::mutex on_mu_;
    bool on_set_ = false;
    std::set<std::string> on_;
    // The service the bytes being read now were heard in: what store_in and
    // the answers they make take (caller holds mu_).
    std::string rx_service_;
    // A decode's service, waiting for its bytes (on_decode, then on_rx), per
    // thread: the modem's reader and the SIS link each give a decode and then
    // its bytes on their own thread, and one's never takes the other's.
    std::map<std::thread::id, std::string> pending_service_;
    // A late decode's bytes, waiting on the same thread (kLateDecodeS): they
    // do not set last_air_.
    std::map<std::thread::id, bool> pending_late_;
    // The same for a decode's sha256, and the sha256 of the bytes being read
    // now and of the bare text held in loose_ ("" for bytes with no decode).
    std::map<std::thread::id, std::string> pending_sha_;
    std::string rx_sha_, loose_sha_;
    // The service of the bare text held in loose_: a capture of another
    // service flushes it first, so two captures' text is never mixed.
    std::string loose_service_;
    bool loose_passive_ = false;  // held text came from a scanner alongside a live SIS controller
    std::shared_ptr<keys::Keyring> keys_;
    void tie_cipher();
    mutable std::mutex cipher_mu_;
    std::shared_ptr<cipher::Slot> cipher_ = cipher::Slot::builtin();
    std::string cipher_dir_;
    std::shared_ptr<station::Identity> id_;
    std::string id_path_;
    std::set<std::string> told_waiting_;  // messages already logged as waiting for a link
    std::set<std::string> told_no_table_;  // messages already logged as waiting for their service's table
    std::map<std::string, std::chrono::steady_clock::time_point> waiting_since_;
    std::set<std::string> overdue_;       // messages logged as past their handling time
    std::set<std::string> no_expire_;     // expired, then requeued by the operator: not expired again
    void age_queue();                     // caller holds mu_
    // Automatic sends whose burst is written: asked of gale-key under their
    // standing mode, once each (caller holds mu_).
    void key_automatic();
    // The checks key_item and claim_key share (caller holds mu_).
    // channel: the one it goes on when not the row's (the controller's
    // send_channel, link = controller; "" none known yet).
    bool key_checks(const Store::KeyRow& r, std::string* error, const std::string* channel = nullptr);
    bool handed_down(const Message& m, std::string* error);  // mu_ held; written, and the controller has it
    std::shared_ptr<GaleKey> gk_;
    // orders() without a controller; null until first asked. orders_mu_ is
    // taken with or without mu_, and nothing is taken under it.
    std::mutex orders_mu_;
    std::unique_ptr<GaleKey> orders_;
    GaleKey* orders_made();
    std::set<std::string> key_queued_;    // automatic keys handed to gale-key's thread, not yet claimed
    // When each message was handed to the station controller (or found handed
    // at the start): cancel is refused while its result can still come.
    std::map<std::string, std::chrono::steady_clock::time_point> handed_at_;
    int cancel_wait_s_ = -1;  // set_cancel_wait; -1: cancel_wait_s()
    // The longest a handed-down message stays "written" while its result can
    // still come, from its hand-down (or from the start that found it handed
    // down). link = controller: the frame's time to live, the wait for the
    // answer after it, the wait on status after that, and 10 s. A result that
    // comes, or ends as unknown, sooner changes the state, and cancel then goes
    // by the state. Else 300 s: nothing holds the burst but its result file.
    int cancel_wait_s() const;
    std::map<std::string, std::chrono::steady_clock::time_point> key_retry_;  // gale-key wasn't reached: not before
    std::set<std::string> key_told_;      // bursts already logged as never to be asked of gale-key
    // An ACK or orderwire written to the outbox (not a message: memory only).
    struct AnswerBurst {
        uint64_t machine_epoch = 0;
        std::string about;    // the message it answers ("" for an orderwire)
        std::string what;     // "ack to STA-B", "orderwire to STA-B"
        std::string dst, world, channel;  // world: the service
        bool queued = false;  // handed to gale-key's thread, not yet claimed
        bool asked = false;   // gale-key was sent its key
        double at = 0;        // as Answer::at
        std::chrono::steady_clock::time_point retry{};  // gale-key wasn't reached: not before
    };
    std::map<std::string, AnswerBurst> answer_bursts_;  // by burst file name
    // What a y answered n undoes, by message of ours (caller holds mu_).
    struct YUndo {
        bool held = false;   // a release or a requeue took it from held
        std::string qsl_of;  // a qsl receipt: the received message it is for
        int64_t qsl_at = 0;  // the qsl_at that qsl set on it (0: none)
    };
    std::map<std::string, YUndo> y_undo_;
    std::function<void()> before_take_;  // set_before_take
    // y dialogs GaleKey dropped without their y: message id, why. Its own
    // lock, never mu_: GaleKey tells of them on threads that may hold mu_.
    std::mutex y_mu_;
    std::vector<std::pair<std::string, std::string>> y_gone_;
    void undo_unanswered();  // caller holds mu_
    void key_answers(bool machine_on);  // caller holds mu_
    void raw_rx(const std::string& bytes);
    void note_file(const std::string& id, const std::string& body);
    std::mutex raw_mu_;
    int orderwire_seq_ = 0;
    std::string told_clock_;              // the clock source last logged
    std::chrono::steady_clock::time_point next_sched_{};  // when to look at net schedules again
};

}  // namespace pna
