// Link state for the core, read from greybeard-ale. The core does no ALE:
// scanning, calling and linking are greybeard-ale's (its scope, Alex's
// ruling). The core only asks.
//
// The source is a local Unix socket that takes "status" and answers one JSON
// line: ale-scan --control PATH (greybeard-ale src/control_socket.h). From that
// reply the core reads the scanner's state, plan, hold, engine link and clock
// source ("wwv" when WWV has set the clock, "host" when not).
//
// Per-station link state: greybeard-ale has no link control yet (its stage 6),
// so ale-scan's status has no such field today. The core reads, when present,
//   "links": [{"station": "AAR4XY", "state": "linked", "since": UNIX}, ...]
// (or one such object as "link"). greybeard-ale agreed this shape and leaves
// the field out until its link controller exists; tools/stub_ale_scan.py answers with it.
// Until a station is reported linked, link_up() is false for it.
#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pna {

struct StationLink {
    std::string station;
    std::string state;      // as reported: "linked", "calling", "down", ...
    long long since = 0;    // UNIX time, 0 if not given
    bool up() const;        // "linked", "up" or "active"
};

struct LinkState {
    std::string socket;         // where it is read from; empty: no link source
    bool reachable = false;     // the last poll got a good reply
    std::string error;          // why not, when not
    long long polled_at = 0;    // UNIX time of the last poll
    long long last_ok_at = 0;   // and of the last good one
    // From ale-scan's status.
    std::string scanner;        // its "state"
    std::string plan;
    bool engine = false;
    std::string clock;          // "wwv", "host" or ""
    long long last_wwv_at = 0;  // UNIX time WWV last set the clock, 0 if never
    int hold_window = 0;        // 0: scanning, not held
    std::string note;
    // Per-station links, when the source reports them.
    bool links_reported = false;
    std::vector<StationLink> links;
    // The last good status reply, whole, as the scanner sent it (it holds
    // frequencies: station_view.cpp names channels before passing it on).
    // Kept from the last good poll while the scanner isn't answering.
    std::string raw;
    // Through the station controller (scan_status): its `services` block,
    // whole ({"S":{"worked","on","scanned","why"}}), and the receiver's name.
    std::string services_raw;
    std::string radio;
    // The controller's scan_status answered, and its radio table has no
    // receiver that scans: no scanner is fitted (Har's controller drives a
    // radio head and nothing scans). Not a fault. False until it answers so.
    bool no_scanner = false;
};

// station_health's words for a station with no scanner (no_scanner above).
constexpr const char* kNoScannerFitted =
    "no scanner is fitted: the station controller's radio table has no receiver that scans";

// Reads one status reply into *s (keeps socket and times). False, with
// s->error set, when it isn't a good reply.
bool parse_link_status(const std::string& line, LinkState* s);

// The clock check, in words for the operator: whether WWV set the clock and
// how long ago. Empty when there is no link source.
std::string clock_note(const LinkState& s, long long now);

// One request on a Unix stream socket: sends line + "\n", returns the first
// line of the answer. False with *error on anything else.
bool unix_request(const std::string& path, const std::string& line, int timeout_ms, std::string* reply,
                  std::string* error);

// Reads the scanner's status, and carries the core's scanner orders. With
// via_controller the socket is the station controller's (greybeard-ale
// docs/station-controller.md, "The scanner: the RSP2's driver"): the poll is
// scan_status, the orders are scan_*, and the services worked go down as
// services_on. Otherwise it is the scanner's own control socket.
class LinkMonitor {
public:
    explicit LinkMonitor(std::string socket_path, int poll_ms = 2000, bool via_controller = false);
    bool via_controller() const { return via_controller_; }
    // The services worked, as the operator set them: sent now as services_on
    // (via the controller only), and again after a poll shows the controller
    // holds another list (at most every 30 s). Returns "told", or why not.
    std::string set_services_on(const std::vector<std::string>& on);
    ~LinkMonitor();
    void start();
    void stop();
    void poll_once();           // the thread calls it; tests may too
    LinkState state() const;
    bool link_up(const std::string& station) const;

private:
    void loop();
    std::string send_services_on(const std::vector<std::string>& on);
    const std::string path_;
    const int poll_ms_;
    const bool via_controller_;
    bool have_on_ = false;
    std::vector<std::string> on_;
    long long on_sent_at_ = 0;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    LinkState st_;
    std::thread thread_;
    std::atomic<bool> running_{false};
};

}  // namespace pna
