// One interface for every modem the core can drive. The core never talks to a
// modem any other way, so swapping the MS-DMT modem for another (or for the
// loopback used in tests) changes no other part.
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace pna {

// One decoded burst: its bytes, where they came from (the payload file's
// name), the waveform ("110A", "110D"...), and its sha256 when the modem gave one.
struct ModemDecode {
    std::string bytes, source, waveform, sha256;
    // The capture's own sidecar (CAPTURE.json): the channel it was heard on, by
    // label, and its service, when the engine wrote them. Never a dial.
    std::string label, service;
    // How it was heard (docs/api.md, In box, "reception"). live: an
    // S_UNIDATA_INDICATION, whose report comes later from the controller's
    // status; else a capture, whose listing entry and sidecar give these.
    bool live = false;
    // The STANAG 5066 node a live indication came from (A.2.1.9), as
    // s5066::format_address writes it: "0.0.1.2". "" when the indication named
    // none (source address 0, a bare burst), and for every capture. It is a
    // node address, never a call.
    std::string sender;
    std::string mode, interleave, radio;  // "" for none
    bool has_rate = false, has_quality = false;
    double rate_bps = 0, quality_db = 0;
    double start_unix = -1, end_unix = -1;  // the burst in the capture; -1 not known
    bool waveform_assumed = false;  // only the configured transmit waveform was available
    bool again = false;             // given before and not stored then (Callbacks::stored)
};

class ModemDriver {
public:
    struct Callbacks {
        // Decoded bytes from the far station, in whatever chunks they arrive.
        std::function<void(const std::string& bytes)> on_rx;
        // The last send() finished. Called once per send, never from inside send().
        std::function<void(bool ok, const std::string& error)> on_tx_done;
        // Human-readable state changes for the log.
        std::function<void(const std::string& text)> on_event;
        // One whole decoded burst, as the modem gave it, before the core reads
        // it (issue 3 ruling: decodes go into the inbox flagged UNVERIFIED,
        // with no bytes hidden). Called just before on_rx gets the same bytes.
        // Optional: a modem that has no bursts never calls it.
        std::function<void(const ModemDecode& d)> on_decode;
        // The send ended as an audio file in the outbox that is not on the air
        // yet (greybeard-ale's gale-key keys it). Called just before
        // on_tx_done(true) for that send, with the burst's file name. A modem
        // that keys itself never calls it.
        std::function<void(const std::string& burst)> on_tx_written;
        // What gale-key did with a burst it was written: keyed on the air, or
        // refused (why says why). Called once per result, from the modem's
        // own thread, at any later time.
        std::function<void(const std::string& burst, bool keyed, const std::string& why)> on_key_result;
        // False when something given to on_decode or on_rx since the last
        // call was not stored: the modem then gives it again, and does not
        // count it as taken. Optional.
        std::function<bool()> stored;
    };

    virtual ~ModemDriver() = default;
    virtual void start(Callbacks cb) = 0;
    virtual void stop() = 0;
    // Connected and configured, so a send can start.
    virtual bool ready() const = 0;
    // Sending, or busy receiving, so the core should hold its next send.
    virtual bool busy() const = 0;
    // Starts transmitting bytes. Returns false if it could not start; on true,
    // on_tx_done follows later.
    virtual bool send(const std::string& bytes) = 0;
    // True when send() hands the bytes to be keyed later (a burst file), so
    // nothing is on the air yet when it returns.
    virtual bool keys_later() const { return false; }
    // Short text for status, e.g. "MS-DMT 127.0.0.1:4998/4999 600S".
    virtual std::string describe() const = 0;
    // True for a modem that asks Callbacks::stored and gives again what was
    // not stored: the core then leaves the telling to problems().
    virtual bool gives_again() const { return false; }
    // What of its own waits to be stored, for the operator. Never waits.
    virtual std::vector<std::string> problems() const { return {}; }
    // A burst on_tx_written named has its final result (keyed, or refused):
    // a modem that writes burst files removes that one. Never called for a
    // burst whose result is unknown, which may still be settled from it.
    virtual void drop_burst(const std::string& burst) { (void)burst; }
};

}  // namespace pna
