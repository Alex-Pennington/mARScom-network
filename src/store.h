// Message store: every message the station sends or receives, kept in one
// SQLite file so the queue survives a restart or power loss.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

struct sqlite3;

namespace pna {
class Stmt;

// Outgoing states: queued -> sending -> sent -> acked. Off that path:
// failed (the modem would not send it), unacked (no ack after every try),
// held (the operator holds it back), cancelled, expired (not through in
// time, core.h expire_h).
// Incoming states: received; overheard (traffic for another station, kept
// as CP keeps every burst, never acked); garbled (a damaged copy, kept so
// the operator can ask for a repeat, never acked); unverified (a modem
// decode, kept whole as it came, checked by nobody, never acked: core.cpp
// decode_in).
struct Message {
    std::string id;
    std::string direction;  // "out" or "in"
    std::string src;
    std::string dst;
    char prec = 'R';
    std::string body;
    std::string state;
    int attempts = 0;
    int64_t created_at = 0;  // unix seconds, UTC
    int64_t updated_at = 0;
    int64_t next_try_at = 0;
    std::string last_error;
    int sends = 0;  // times it went out whole on the air (for the ack timer)
    // Every item carries its service (`world` keeps its old name until the
    // stage 2 sweep): a sent message's from its route, a received one's from
    // the channel it was heard on. "" is no service, never read as MARS.
    std::string world;
    std::string channel;  // the channel the operator picked for a send ("" none)
    std::string transport;  // explicit ARQ or non-ARQ, empty for automatic selection
    std::string payload_mode;  // chosen at compose, or empty for the controller default
    std::string resend_of; // original outbound row of a whole-message retransmit
    std::string link;     // "plain": sent as the text alone (PLAIN); "" the station's link format
    // True until this exact controller-mode recovery is also heard on live SIS.
    bool scanner_only = false;
};

// One line of the event log (events table rowid is its number).
struct Event {
    int64_t seq = 0;
    int64_t ts = 0;
    std::string msg_id;
    std::string text;
};

struct QueueCounts {
    int queued = 0, sending = 0, sent = 0, delivered = 0, acked = 0, failed = 0, received = 0;
    int unacked = 0, held = 0, cancelled = 0, overheard = 0, garbled = 0, unverified = 0, written = 0;
    // Transport, beside the link states (docs/api.md, status): messages of ours
    // with a QSL receipt back, and unacked ones with none (the operator's count).
    int receipted = 0, unacked_not_receipted = 0;
};

class Store {
public:
    // durable: each commit waits for the disk (synchronous=FULL), so a
    // message said to be queued survives a power cut. false (NORMAL, still
    // safe from a crash) is for tests that run many stores on one disk.
    explicit Store(const std::string& path, bool durable = true);
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    // Next sequence number for this station's message ids.
    int64_t next_seq();

    // Next value of a named counter, 1..wrap, then back to 1 (format line
    // serial numbers). Kept in the meta table beside the id sequence.
    int64_t next_counter(const std::string& key, int64_t wrap);

    // Synchronous, non-nesting batch. The caller must serialize access and
    // publish effects outside the database only after this returns.
    // Inside a begun transaction it is a savepoint of it.
    void atomic(const std::function<void()>& writes);
    // As atomic(), but never waits for another connection's lock: false, and
    // nothing written, when there is one. Inside atomic() it just runs.
    bool try_atomic(const std::function<void()>& writes);
    // Takes the write lock if it is free now: false when another connection
    // holds it. What is written then never waits, up to commit().
    bool try_begin();
    void commit();  // throws, and rolls back, when the store refuses it
    void insert(const Message& m);
    // Caller has matched the live copy under the Core lock.
    bool confirm_live(const std::string& id, const std::string& service);
    bool exists(const std::string& id);
    // Deletes a message and its plain copy (purge). Its event lines stay.
    void remove(const std::string& id);
    std::optional<Message> get(const std::string& id);
    std::vector<Message> list(int limit);
    // Outgoing messages not yet sent (queued or sending), in the order they
    // will go: precedence first, then age.
    std::vector<Message> queue(int limit);
    // Outgoing messages written to the outbox, waiting for their key, in
    // sending order.
    std::vector<Message> written_out(int limit);
    // Outgoing messages not yet through: queued, held or unacked, oldest first.
    std::vector<Message> unfinished(int limit);
    // Event lines with seq > after, oldest first, at most limit.
    std::vector<Event> events(int64_t after, int limit);

    // The outgoing message to send next: highest precedence first, then the
    // oldest, skipping any still waiting out a retry delay.
    std::optional<Message> next_to_send(int64_t now);
    // The first in sending order whose destination `may` allows.
    std::optional<Message> next_to_send(int64_t now, const std::function<bool(const std::string& dst)>& may);

    void set_state(const std::string& id, const std::string& state, const std::string& error = "");
    void mark_sending(const std::string& id);
    void schedule_retry(const std::string& id, int64_t at, const std::string& error);
    // After a crash, anything left "sending" goes back to the queue.
    int requeue_interrupted();
    // Went out whole: state sent, one more send, and the time an ack is due
    // (0: none is expected).
    void mark_sent(const std::string& id, int64_t ack_due, bool delivered = false);
    // Written to the outbox as `burst`, not on the air yet (the write-back),
    // for `channel` (the designator the core sent it on; "" for none). A new
    // burst has not been asked of gale-key yet.
    void mark_written(const std::string& id, const std::string& burst, const std::string& channel = "");
    // What gale-key is asked about one written burst (gale_key.h).
    struct KeyRow {
        std::string id, dst, world, state, burst, channel;
        std::string mode;  // the standing mode of an automatic send; "" for the operator's own
        bool asked = false;
        std::string payload_mode, transport;
    };
    std::optional<KeyRow> key_row(const std::string& id);
    // Written bursts of automatic sends not yet asked of gale-key, oldest first.
    std::vector<KeyRow> written_automatic(int limit);
    // Written and asked: handed down, with no result yet.
    std::vector<KeyRow> written_asked();
    // Marks an automatic send with its standing mode (machine, routing, auto_qsl);
    // "" makes it the operator's own again (his requeue or release).
    void set_key_mode(const std::string& id, const std::string& mode);
    // Marks the burst asked of gale-key, once: false when it already was, or the
    // message is no longer written with that burst.
    bool claim_key(const std::string& id, const std::string& burst);
    // gale-key never got the request: the burst may be asked again.
    void unclaim_key(const std::string& id, const std::string& burst);
    // The in-box QSL mark a qsl call set at `at` (inbox_flags.qsl_at, the
    // in-box calls' table) is cleared; a mark set at another time stays.
    // False when there was none to clear.
    bool clear_qsl(const std::string& msg_id, int64_t at);
    // A received frame's automatic ACK (Data link, docs/api.md qsl `frame_ack`):
    // pending, sent, refused, failed or none, with the core's reason. create
    // starts the frame's row (when it is received); otherwise only a frame
    // that has a row is updated, so orderwires and chat replies leave none.
    void frame_ack(const std::string& msg_id, const std::string& state, const std::string& reason, bool create = false);
    std::optional<std::pair<std::string, std::string>> frame_ack_of(const std::string& msg_id);  // state, reason
    // The message of ours a burst file holds, if any.
    std::optional<std::string> id_by_burst(const std::string& burst);
    // Sent messages whose ack is overdue.
    std::vector<Message> overdue_acks(int64_t now);
    // Back to the queue with fresh counts (the operator's requeue, or a
    // station heard again). keep_sends keeps the ack-try count.
    void requeue(const std::string& id, bool keep_sends = false);
    void requeue_automatic(const std::string& id, bool keep_sends);
    // Outgoing messages to dst in one state.
    std::vector<Message> out_to(const std::string& dst, const std::string& state);
    // A QSL receipt back for a message of ours (Transport, docs/api.md "A
    // receipt back"): the message, the received receipt's row, who sent it, when.
    struct OutReceipt {
        std::string out_id, receipt_id, by;
        int64_t at = 0;
    };
    // Every outgoing message to dst (its first word), newest first.
    std::vector<Message> out_for(const std::string& dst);
    std::vector<Message> out_copies(const std::string& original_id, const std::string& service);
    // False when that message was receipted already (the first stays).
    bool close_receipted_copies(const OutReceipt& r, const std::vector<Message>& copies);
    std::optional<OutReceipt> out_receipt(const std::string& out_id);
    std::optional<OutReceipt> receipt_for(const std::string& receipt_id);  // by the received receipt's row
    // A receipted message goes no more by itself: its ack timer is cleared,
    // and a resend the timer queued goes back to sent (true when one did).
    // An outgoing CP chat by ID. Standalone links may omit the service filter.
    std::optional<Message> out_with_prefix(const std::string& prefix, const std::string& service = {});

    // How each station is reached (core.h LinkFormat): "pna1" (the
    // default) or "plain".
    void set_link_format(const std::string& station, const std::string& format);
    std::string link_format(const std::string& station);
    std::vector<std::pair<std::string, std::string>> link_formats();

    // A named flag in the meta table.
    void set_flag(const std::string& key, bool v);
    bool flag(const std::string& key);
    QueueCounts counts();

    void log_event(const std::string& msg_id, const std::string& text);

    // The plain copy of a codress message (codress.h): what the station sent
    // before it was enciphered, or what it read after deciphering, and the
    // key indicator. Kept so the operator can read it after the key is gone.
    void set_clear(const std::string& id, const std::string& text, const std::string& key);
    std::optional<std::pair<std::string, std::string>> clear(const std::string& id);  // text, key

    // Station cards (station.h) this station holds: other stations' public
    // keys, as their card text, with whether the operator checked the
    // fingerprint with that station by voice, and whether that station is
    // named as a keymaster here (only a keymaster's sealed key tapes open).
    struct CardRow {
        std::string station, card, fingerprint, source;
        bool verified = false;
        bool keymaster = false;
        int64_t added = 0;
    };
    void put_card(const CardRow& c);
    std::optional<CardRow> card(const std::string& station);
    std::vector<CardRow> cards();
    void set_card_verified(const std::string& station, bool v);
    void set_card_keymaster(const std::string& station, bool v);

    // The member's choice about a keymaster (docs/crypto.md, "Choosing your
    // keymasters"): refused, with the fingerprint refused. An accepted
    // keymaster is a card with its keymaster mark; a refusal is kept here so
    // the same keymaster isn't asked about again until the member changes
    // their mind.
    void set_keymaster_refused(const std::string& station, const std::string& fingerprint, int64_t at);
    void clear_keymaster_refused(const std::string& station);
    std::optional<std::string> keymaster_refused(const std::string& station);  // the fingerprint refused

    // Handouts waiting on the member's choice of keymaster: kept so the tape
    // they carry opens once the member accepts the issuer.
    struct PendingHandout {
        std::string key, issuer, text, packet;
        int64_t added = 0;
    };
    void put_pending_handout(const PendingHandout& p);
    void remove_pending_handout(const std::string& key);
    std::vector<PendingHandout> pending_handouts();

    // The resend queue for parts other stations asked for (docs/crypto.md,
    // Parts). One row per part asked for in one request. state: "waiting",
    // "held" (a resend made, held until `at`), "sent", "dropped", "not_ours" (never sent to that
    // station from here) or "unchecked" (the request's signature didn't check).
    struct PartAsk {
        std::string request_id;
        int part = 0;
        std::string station, kind, tag, state, sent_id;
        int64_t asked = 0, at = 0;  // when asked; when the resend went or goes
    };
    // A new row; an existing one is kept. An "unchecked" row takes the state and the
    // station of a later check, a "dropped" row only the station.
    void put_part_ask(const PartAsk& a);
    void set_part_ask(const std::string& request_id, int part, const std::string& state, const std::string& sent_id,
                      int64_t at);
    std::vector<PartAsk> part_asks(const std::string& state = "");  // one state, or all

    // Bursts the station controller (or gale-key) reported keyed, for the
    // status strip's hourly usage (docs/api.md, status `usage`, source `keyed`).
    // One row per burst file name; a second result for the same burst is not
    // counted again. msg_id is "" for an ACK or orderwire, service "" when the
    // burst was no longer known. Rows older than a day are dropped.
    struct Keyed {
        std::string burst, msg_id, service;
        int64_t at = 0;
    };
    void add_keyed(const Keyed& k);
    std::vector<Keyed> keyed_since(int64_t t);  // at > t, oldest first

    // How a received burst was heard (docs/api.md, In box, "reception"): one
    // row per message id, with the burst's sha256, its report ("controller",
    // "capture", "none"; "" while the block is not made yet) and the block's
    // JSON text. Removed with the message.
    struct ReceptionRow {
        std::string msg_id, sha256, report, block;
        int64_t at = 0;
    };
    void put_reception(const ReceptionRow& r);  // inserts or replaces
    std::optional<ReceptionRow> reception(const std::string& msg_id);
    std::vector<ReceptionRow> receptions_of(const std::string& sha256);

    // The content check of a live burst (docs/api.md, In box, "check"): one row
    // per burst sha256, kept with the message rows made from those bytes.
    // verified and bytes are -1 when not given; at is when the state was set.
    struct CheckRow {
        std::string sha256, state, why;
        long long verified = -1, bytes = -1;
        int64_t at = 0;
    };
    void put_check(const CheckRow& r);  // inserts or replaces; advances check_revision
    std::optional<CheckRow> check(const std::string& sha256);
    std::vector<CheckRow> checks_in(const std::string& state);
    long long check_revision();  // 0 with no row; grows with every put_check

private:
    void requeue_impl(const std::string& id, bool keep_sends, bool automatic);
    void exec(const char* sql);
    void commit_after(const std::function<void()>& writes);
    static constexpr int kBusyMs = 2000;  // how long one statement waits for a lock
    sqlite3* db_ = nullptr;
    std::unique_ptr<Stmt> message_read_, back_read_, receipt_read_, reception_read_;
    std::unique_ptr<Stmt> all_asks_, filtered_asks_;
    struct WriteQueries;
    std::unique_ptr<WriteQueries> writes_;
    struct SerialQuery;
    std::unique_ptr<SerialQuery> serials_;
    struct CountQueries;
    std::unique_ptr<CountQueries> counts_;
};

int64_t now_utc();

}  // namespace pna
