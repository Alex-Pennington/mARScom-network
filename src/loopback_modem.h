// Loopback modem: two of these wired together stand in for two radios, so the
// core runs and is tested with no modem or radio at all.
#pragma once

#include "modem.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace pna {

class LoopbackModem : public ModemDriver {
public:
    // bps sets the simulated airtime; 0 delivers at once.
    explicit LoopbackModem(int bps = 0);
    ~LoopbackModem() override;

    // Wires a and b so each one's transmissions reach the other.
    static void connect(LoopbackModem& a, LoopbackModem& b);
    // Wires many on one channel, as stations on one net frequency: each
    // one's transmissions reach all the others. Set up before start().
    static void share(const std::vector<LoopbackModem*>& all);

    // Test hooks: fail the next n sends, or flip a bit in the next n deliveries.
    void fail_next_sends(int n) { fail_sends_ = n; }
    void corrupt_next_deliveries(int n) { corrupt_ = n; }
    // While held, the modem reports not ready, so the core queues traffic.
    void hold(bool on) { held_ = on; }
    // Puts bytes on the channel as if this radio sent them, past the queue:
    // training plays its sample traffic this way.
    void play(const std::string& bytes) { deliver(bytes); }

    void start(Callbacks cb) override;
    void stop() override;
    bool ready() const override { return running_ && !peers_.empty() && !held_; }
    bool busy() const override { return sending_; }
    bool send(const std::string& bytes) override;
    std::string describe() const override;

private:
    void run();
    void deliver(const std::string& bytes);

    // A modem's receiving end, held by its peers rather than the modem: a
    // delivery runs under its lock, and stop() closes it under the same lock.
    // So stop() waits for a delivery under way, and nothing reaches a station
    // once it has stopped, nor after its modem is gone (phoenix_nest_mars#9:
    // a core torn down while its peer still sent took a receive into a closed
    // store, and the heap broke).
    struct Port {
        std::recursive_mutex mu;
        Callbacks cb;
        bool open = false;
    };

    int bps_;
    std::shared_ptr<Port> port_ = std::make_shared<Port>();
    std::vector<std::shared_ptr<Port>> peers_;
    std::shared_ptr<std::mutex> channel_;  // shared: one burst on the channel at a time
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> pending_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> sending_{false};
    std::atomic<int> fail_sends_{0};
    std::atomic<int> corrupt_{0};
    std::atomic<bool> held_{false};
};

}  // namespace pna
