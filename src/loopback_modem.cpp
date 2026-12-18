#include "loopback_modem.h"

#include <chrono>

namespace pna {

LoopbackModem::LoopbackModem(int bps) : bps_(bps) {}

LoopbackModem::~LoopbackModem() { stop(); }

void LoopbackModem::connect(LoopbackModem& a, LoopbackModem& b) {
    a.peers_ = {b.port_};
    b.peers_ = {a.port_};
}

void LoopbackModem::share(const std::vector<LoopbackModem*>& all) {
    auto channel = std::make_shared<std::mutex>();
    for (auto* m : all) {
        m->channel_ = channel;
        m->peers_.clear();
        for (auto* o : all)
            if (o != m) m->peers_.push_back(o->port_);
    }
}

void LoopbackModem::start(Callbacks cb) {
    {
        std::lock_guard<std::recursive_mutex> g(port_->mu);
        port_->cb = std::move(cb);
        port_->open = true;
    }
    running_ = true;
    worker_ = std::thread([this] { run(); });
}

void LoopbackModem::stop() {
    {
        // Waits for a peer's delivery under way, and takes no more.
        std::lock_guard<std::recursive_mutex> g(port_->mu);
        port_->open = false;
        port_->cb = Callbacks{};
    }
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

bool LoopbackModem::send(const std::string& bytes) {
    if (!ready() || sending_) return false;
    sending_ = true;
    {
        std::lock_guard<std::mutex> g(mu_);
        pending_.push_back(bytes);
    }
    cv_.notify_all();
    return true;
}

std::string LoopbackModem::describe() const {
    return bps_ ? "loopback " + std::to_string(bps_) + " bps" : "loopback";
}

void LoopbackModem::deliver(const std::string& bytes) {
    std::string b = bytes;
    if (corrupt_ > 0 && !b.empty()) {
        --corrupt_;
        b[b.size() / 2] ^= 0x20;
    }
    std::unique_lock<std::mutex> on_air;
    if (channel_) on_air = std::unique_lock<std::mutex>(*channel_);
    for (auto& peer : peers_) {
        std::lock_guard<std::recursive_mutex> g(peer->mu);
        if (!peer->open || !peer->cb.on_rx) continue;
        // Deliver in small chunks, as a modem data port does.
        for (size_t off = 0; off < b.size(); off += 7) peer->cb.on_rx(b.substr(off, 7));
    }
}

void LoopbackModem::run() {
    while (running_) {
        std::string bytes;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this] { return !running_ || !pending_.empty(); });
            if (!running_) break;
            bytes = std::move(pending_.front());
            pending_.pop_front();
        }
        bool ok = true;
        std::string err;
        if (fail_sends_ > 0) {
            --fail_sends_;
            ok = false;
            err = "simulated modem failure";
        } else {
            if (bps_ > 0) {
                auto ms = static_cast<long>(bytes.size() * 8 * 1000 / bps_);
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            }
            deliver(bytes);
        }
        sending_ = false;
        Callbacks cb;
        {
            std::lock_guard<std::recursive_mutex> g(port_->mu);
            cb = port_->cb;
        }
        if (cb.on_tx_done) cb.on_tx_done(ok, err);
    }
}

}  // namespace pna
