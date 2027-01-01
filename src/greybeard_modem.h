// The core's modem is greybeard-ale, run as separate programs on the same box
// (Alex's ruling; greybeard-ale's own integration plan). Nothing goes over a
// network: the core and greybeard-ale meet only through files.
//
// Send: the frame's bytes go to a payload file, and the core runs
//   gale-tx --waveform 110a --mode MODE --in PAYLOAD.bin --out BURST.wav
// which writes an 8 kHz 16-bit mono WAV holding one whole 110A message and
// prints a one-line JSON summary. The WAV lands in the outbox, for greybeard-ale's
// transmit stage (dummy load first, on air only after the ATO). This driver never
// keys a radio.
//
// Receive: for each burst greybeard-ale writes CAPTURE.m110a.N.bin (or .m110d.N.bin)
// beside the capture, and CAPTURE.modems.json listing each payload file with its
// byte count and sha256. The driver watches the captures directory, checks every
// listed file against its count and digest, and hands the bytes to the core.
//
// Two capture folders (phoenix_nest_mars#3, ask 11): the station's engine writes
// to the data store and, while the store fails, to a local fallback folder. Both
// are watched. A listing is known by its file name, whichever folder holds it,
// so one moved from the fallback into the store is handled once. A listing's
// payload files are read from its own folder, else from the other one (a move
// may be half done).
//
// The scanner's other capture folders (Data link): besides those two, the
// scanner folders of those captures_list reads, given by listing_dirs (in the
// core, the shared sv::decode_folders): each service's capture folder and its
// fallback. A radio recordings folder's captures/ is never read here: the
// recorder is not in the receive path, and live receive comes over SIS. A
// listing in those other folders is known by its folder pair and its name, so
// two folders' same-named listings are both read; one in --captures or
// --captures-fallback is known by its name alone, as before, so the state
// file's old entries still hold.
//
// Old traffic is not fed in: on the first start (no state file) every listing
// already in any folder counts as handled. On a later start, a folder the
// state file does not know yet (one added since) is taken the same way when
// it is first seen: its listings written before this start count as handled;
// later ones are read.
//
// The listing is read as greybeard-ale's tools/modem_verdict.py writes it
// ("verdicts", each decoded data burst with payload_file, payload_bytes and
// sha256). Tested against greybeard-ale main a5a4cda with the real 110A modem on
// audio files (see README); tools/stub_gale_tx.py stands in for tests.
#pragma once

#include "modem.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace pna {

// A folder of listings besides --captures and --captures-fallback. `pair` is
// the store folder of its store-and-fallback pair (its own folder when none):
// a listing is known by its pair and name, so one moved between the two is
// handled once.
struct ListingDir {
    std::string dir, pair;
};

struct GreybeardConfig {
    std::vector<std::string> tx_cmd = {"gale-tx"};  // program, plus any leading arguments
    std::string waveform = "110a";
    std::string mode;            // gale-tx --mode: 75S..4800L, 600H, 1200H. Required.
    std::string tx_level_dbfs;  // empty leaves the peak to gale-tx
    std::string work_dir;        // payload files go here
    std::string outbox_dir;      // BURST.wav files go here, for the transmit stage
    std::string captures_dir;    // greybeard-ale's capture directory, watched
    std::string captures_fallback_dir;  // its local fallback, watched too (empty: none)
    // The station's other listing folders, asked again every dirs_refresh_ms
    // (none when unset). Folders that are --captures or its fallback are left out.
    std::function<std::vector<ListingDir>()> listing_dirs;
    int dirs_refresh_ms = 5000;
    // modems.json files already handled, one per line: a bare name for one in
    // --captures or its fallback, PAIR/NAME for any other; and DIR/ for each
    // other folder already taken in (see "Old traffic" above).
    std::string state_file;
    int tx_timeout_ms = 60000;
    int poll_ms = 500;
    int settle_ms = 30000;       // how long a listed file may stay missing or short
    // A listing with something not stored is tried again after retry_first_ms,
    // then at double the wait each time, up to retry_max_ms.
    int retry_first_ms = 5000;
    int retry_max_ms = 600000;
    // The outbox write-back: a burst is "written", not "sent", until gale-key
    // leaves BURST.key.json beside it saying it keyed it (or refused to).
    bool await_key = true;
    // link = controller (docs/api.md, "Transmit"): no gale-tx here. Each frame
    // is written to the outbox whole as BURST.frame, and the station
    // controller builds the burst from it once it is handed down over SIS.
    // Its answer is the result, so no BURST.key.json is read.
    bool frames_only = false;
};

class GreybeardModem : public ModemDriver {
public:
    explicit GreybeardModem(GreybeardConfig cfg);
    ~GreybeardModem() override;

    void start(Callbacks cb) override;
    void stop() override;
    bool ready() const override { return running_ && (cfg_.frames_only || !cfg_.mode.empty()); }
    bool busy() const override { return sending_; }
    bool send(const std::string& bytes) override;
    bool keys_later() const override { return cfg_.frames_only || cfg_.await_key; }
    bool gives_again() const override { return true; }
    std::vector<std::string> problems() const override;
    std::string describe() const override;
    // Removes BURST.frame or BURST.wav from the outbox (its own file; never
    // a path, a dot file or another name).
    void drop_burst(const std::string& burst) override;

    // One pass over the capture folders; the watcher thread calls it, tests may too.
    void scan_captures();
    // One pass over the outbox for gale-key's results (BURST.key.json); the
    // watcher thread calls it, tests may too.
    void scan_key_results();
    // The last burst written to the outbox (for status and tests).
    std::string last_burst() const;

private:
    void tx_loop();
    void rx_loop();
    void event(const std::string& text);
    // A folder the reader reads: `home` for --captures and its fallback,
    // whose listings are known by their name alone.
    struct Folder {
        std::string dir, pair;  // pair: absolute and normal
        bool home = false;
    };
    // Returns true when the modems.json is finished with (handled or given up).
    bool handle_listing(const std::string& key, const std::string& name, const Folder& in,
                        const std::vector<Folder>& all);
    // The folders: the store's first, then the fallback, then listing_dirs'
    // (empty ones and repeats left out). Asks listing_dirs at most every
    // dirs_refresh_ms.
    std::vector<Folder> capture_dirs();
    // The key a listing is known by in seen_ and the state file.
    static std::string key_of(const Folder& f, const std::string& name);
    // A folder not taken in before: its listings older than this start are handled.
    void take_in(const Folder& f, bool all);
    void mark_seen(const std::string& key);
    void append_state(const std::string& line);

    GreybeardConfig cfg_;
    Callbacks cb_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> tx_q_;
    std::thread tx_thread_, rx_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> sending_{false};
    std::set<std::string> seen_;
    std::set<std::string> known_dirs_;  // other folders already taken in (absolute, normal)
    std::map<std::string, long long> first_seen_ms_;
    // Listings with something not stored, by key (under mu_): tried again
    // later, each try after double the wait. A restart tries them at once.
    struct Stuck {
        std::string name;
        long long next_ms = 0, wait_ms = 0;
        std::set<std::string> taken;  // sha256 of the payloads that are stored
    };
    std::map<std::string, Stuck> stuck_;
    std::vector<ListingDir> more_dirs_;  // listing_dirs' last answer
    long long more_dirs_ms_ = -1;
    std::filesystem::file_time_type start_time_{};
    std::string last_burst_;
    unsigned long long seq_ = 0;
};

}  // namespace pna
