// The station's channel plan: each channel's label entry, and nothing of the
// radio (Network layer; docs/api.md, Services, "Channels belong to the link
// controller; the core keeps labels only"). The channel table of record, with
// each channel's frequency and mode, is the station controller's.
//
// One file beside the database (NAME.channels, mode 0600). A file written
// before keeps its frequency and mode columns: they are carried over as they
// are on every write, never set from a client and never served. The one read
// is the tuner's (tuner_hz, below), a written departure for one release.
// Before the first write a copy is kept as NAME.channels.pre-labels.
#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pna {

struct Channel {
    std::string name;     // the designator, upper case: what everyone else sees
    // The file's old frequency column, carried over unchanged. Read only to tell
    // the local LDG tuner daemon the channel (tuner.h), the departure in
    // docs/api.md; never set from a request, never shown or sent. 0: none.
    int64_t tuner_hz = 0;
    std::string legacy_mode;  // the file's old mode column, carried over unread
    std::string use;      // what the card says it's for, frequency-free
    std::string source;   // which import it came from
    // The LDG tuner's antenna port for this channel (Alex: "assign the ant1
    // or 2 by channel tx and rx"): 1 or 2. Only the station's channel table of
    // record sets them (channel_put and channels_reload take them from it;
    // channels_list serves the table's, never these). 0 on a channel being put means
    // "not given": the plan keeps what it held, or 1 for a new channel. A
    // record written before these fields existed reads as 1 and 1.
    int ant_rx = 0;       // the port the receiver listens on
    int ant_tx = 0;       // the port each transmit, tune and tuner memory is on
    // The service the channel belongs to: a name with a table. "" on a
    // channel being put means "not given": the plan keeps what it held, and a
    // new channel must name one. A record written before this field has none,
    // never a default.
    std::string world;
    // The channel's HFLink label (an amateur channel's everyday name), or "".
    // Never a frequency. On a channel being put, label_given false keeps the
    // plan's label.
    std::string label;
    bool label_given = false;
};

class ChannelPlan {
public:
    explicit ChannelPlan(std::string path);
    bool load(std::string* error);
    // Adds or replaces by designator and writes the file. False with *error
    // for a bad designator. A channel's tuner_hz and legacy_mode are never
    // taken from c: they keep what the plan held (none for a new channel).
    bool put(const Channel& c, std::string* error);
    bool put_all(const std::vector<Channel>& cs, std::vector<std::string>* errors);
    bool remove(const std::string& name);
    std::vector<Channel> list();
    std::optional<Channel> get(const std::string& name);
    // The channel whose label, else designator, is `label` (case folded).
    std::optional<Channel> by_label(const std::string& label);
    size_t size();

private:
    bool save_locked(std::string* error);
    std::string path_;
    std::vector<Channel> ch_;
    std::mutex mu_;
};

// A channel designator: 1 to 12 letters, digits or -, with at least one
// letter, and not shaped like a frequency.
bool valid_designator(const std::string& s);

// An HFLink label: 1 to 16 letters, digits, - / . or _, with a letter, and
// not shaped like a frequency.
bool valid_channel_label(const std::string& s);

// A frequency as a card writes it, to hertz. "7.3455" (MHz below 1000),
// "7345.5" (kHz), "7345500" (Hz), or with a unit (MHZ, KHZ). unit_hint is
// "mhz", "khz" or "hz" when the column's header says so. 0 when unreadable.
int64_t parse_frequency(const std::string& s, const std::string& unit_hint);

}  // namespace pna
