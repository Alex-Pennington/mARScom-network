// The service tables, read by the core itself (Network management; greybeard-ale
// docs/services.md, "The loader", rule 7; docs/api.md, "Services").
//
// The station works one or more services. Each is one network, named by a
// table file DIR/<service>.json (default /etc/greybeard-ale/services). The core
// reads the directory once at start, under the loader's contract:
//
//  - a file is refused whole when it is not a regular file, is writable by
//    anyone but its owner, is not root's (unless the caller lifts that for a
//    test stand), or fails the format: version 1, `service` equal to the file's
//    stem, a name of 1 to 16 of a-z, 0-9 and -, starting with a letter and never
//    "both", every column written out (but messages.formats, messages.originator_prefix,
//    messages.channel_designator and messages.module, which are optional), no unknown key, each
//    value of its type.
//    The other files still load.
//  - a service is valid when it has a table. A name with none is refused with
//    "no table for service `NAME`", never read as MARS or any default.
//  - nothing here logs a range or a frequency.
//
// The core reads only the columns it uses (identity, messages, the ID rule, the
// waveforms, trim and park, the word log and the store); it checks the rest only for their shape.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pna {

struct Service {
    std::string name;  // the table's `service`
    std::string display_name;
    bool worked = false;
    bool transmit = false;
    std::optional<std::vector<std::string>> formats;  // messages.formats: absent allows all, empty allows none
    bool encryption = false;                   // messages.encryption: the cipher lock
    std::vector<std::string> automatic_modes;  // messages.automatic_modes
    bool station_id = false;                   // keying.station_id is set: an ID goes out
    std::string identity_file;                 // keying.identity_file, "" for null
    std::string call_pattern;                  // keying.call_pattern, "" for null
    bool listen_only_without_call = false;     // keying.listen_only_without_call
    double id_interval_s = 0, id_margin_s = 0, id_wpm = 0;  // keying.station_id, when set
    std::string id_form;
    std::string acks;                          // messages.acks: "none", or how the core ACKs
    long long reference_old_s = 0;             // messages.reference_old_s
    bool names_private = false;                // messages.names_private
    // Optional (absent: ""). The service's identity on a composed message:
    std::string originator_prefix;             // messages.originator_prefix: before $CALL on FM and MSGID
    std::string channel_designator;            // messages.channel_designator: the letters after VZCZC
    // Optional. messages.module: the service's rules module (Apps, msg_form.h).
    // No value: the table has no column. "": null, ACP as written.
    std::optional<std::string> module;
    std::vector<std::string> waveforms;        // radio.waveforms
    std::vector<std::string> voice_modes;      // optional radio.voice_modes
    std::vector<std::string> payload_modes;    // optional radio.payload_modes
    std::string trim;                          // receive.trim, "" for null
    std::string park_channel;                  // receive.park_channel, "" for null (a label)
    std::string word_log;                      // data.word_log (a folder; "<terminal>/" leads a store path)
    std::string store;                         // data.store (a folder; its LQA database is lqa/lqa.sqlite)
    std::string captures;                      // data.captures (a folder: the scanner's captures of its channels)
    std::string fallback;                      // data.fallback (a folder: captures/ in it while the store fails)
    bool allows(const std::string& automatic_mode) const;  // messages.automatic_modes lists it
    // Lists a mode the core itself sends (any but ale, the controller's ALE
    // answer): the service needs the core's automatic sender, SAP 14.
    bool core_sends_automatic() const;
    bool acks_traffic() const { return acks != "none"; }
};

class Services {
public:
    struct Options {
        bool require_root = true;  // a test stand's fixture tables are not root's
    };
    // Reads every *.json in dir. Each refused file adds one line to *refused
    // (the file's name and why; never a value).
    static std::shared_ptr<Services> load(const std::string& dir, const Options& opt,
                                          std::vector<std::string>* refused);
    // From texts already read (tests): file stem -> text.
    static std::shared_ptr<Services> from_texts(const std::map<std::string, std::string>& files,
                                                std::vector<std::string>* refused);

    const Service* find(const std::string& name) const;
    bool valid(const std::string& name) const { return find(name) != nullptr; }
    std::vector<const Service*> all() const;  // by name
    const std::string& dir() const { return dir_; }
    // The root check was lifted (--services-unlocked, or tables given as
    // texts): a test stand's tables, never a station's.
    bool unlocked() const { return unlocked_; }

    // Whether a service needs a call and has none: listen_only_without_call
    // and no line of identity_file (under local_dir) matches call_pattern.
    bool listen_only(const Service& s, const std::string& local_dir) const;

private:
    std::string dir_;
    bool unlocked_ = false;
    std::map<std::string, Service> by_name_;
};

// The name a sentence for a person gives a service: the display_name of its
// loaded table when that is another word than the id, else the id as it is.
// Never for a field, a key, a file name or anything on the air.
std::string shown_service(const std::string& id);
// "no table for service `NAME`" (an empty name: "no service named").
std::string no_table(const std::string& name);
// A service name's shape: 1 to 16 of a-z, 0-9 and -, a letter first, not "both".
bool valid_service_name(const std::string& name);
// Install once at startup, before loading tables. ALE alone accepts any format id.
void set_format_validator(bool (*validator)(const std::string&));
// Parses and checks one table's text. False with *why (no value in it).
bool parse_service_table(const std::string& stem, const std::string& text, Service& out, std::string* why);

}  // namespace pna
