void Core::set_emcon(bool on) {
    {
        std::lock_guard<std::mutex> g(mu_);
        if (emcon_ == on) return;
        emcon_ = on;
        store_.set_flag("emcon", on);
        if (!on) wake_loopback_locked();
        log("", on ? "EMCON on: nothing is sent, acks included, until it is turned off"
                   : "EMCON off: the queue goes out again");
    }
    // gale-key revokes every standing grant on EMCON, and a revoked grant
    // doesn't come back by itself: the core's modes go off with them.
    if (on && gk_) gk_->revoke("all", "EMCON on");
}

bool Core::emcon() {
    std::lock_guard<std::mutex> g(mu_);
    return emcon_;
}
