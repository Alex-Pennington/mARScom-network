GaleKey& Core::orders() {
    if (gk_) return *gk_;
    std::lock_guard<std::mutex> g(orders_mu_);
    if (!orders_) orders_ = std::make_unique<GaleKey>(nullptr, "");
    return *orders_;
}

GaleKey* Core::orders_made() {
    if (gk_) return gk_.get();
    std::lock_guard<std::mutex> g(orders_mu_);
    return orders_.get();
}

std::unique_ptr<GaleKey::Sending> Core::answer_order(const std::string& order, const std::string& prepare_id,
                                                     const std::string& binding, std::string* error) {
    GaleKey& q = orders();
    GaleKey::Held h;
    if (!q.take_order(order, prepare_id, h, error)) return nullptr;
    if (h.phrase != binding) {
        *error = "that question named something else: ask again";
        return nullptr;
    }
    auto sending = std::make_unique<GaleKey::Sending>(q, h.emcon);
    if (sending->ok()) return sending;
    *error = kEmconSince;
    return nullptr;
}

void Core::emcon_on() {
    bool newly;
    {
        std::lock_guard<std::mutex> g(mu_);
        // Every y asked before this order is void, also when EMCON was on
        // already. Under mu_, so no release comes between; memory only.
        if (GaleKey* q = orders_made()) q->drop_for_emcon();
        newly = emcon_.turn_on();
        if (newly) emcon_unwritten_ = true;
    }
    // gale-key revokes every standing grant on EMCON, and a revoked grant
    // doesn't come back by itself: the core's modes go off with them. Nothing
    // of the store comes before this, and a repeated order sends it again.
    if (gk_) gk_->revoke("all", "EMCON on");
    if (!newly) return;
    std::lock_guard<std::mutex> g(mu_);
    log("", "EMCON on: nothing is sent, acks included, until the operator releases it");
}

bool Core::emcon() {
    std::lock_guard<std::mutex> g(mu_);
    return emcon_.on();
}

std::string Core::emcon_cause() {
    std::lock_guard<std::mutex> g(mu_);
    return emcon_.cause();
}

void Core::set_setting_modes(std::function<std::vector<EmconMode>()> f) {
    std::lock_guard<std::mutex> g(setting_modes_mu_);
    setting_modes_ = std::move(f);
}

std::vector<EmconMode> Core::setting_modes() {
    std::lock_guard<std::mutex> g(setting_modes_mu_);
    return setting_modes_ ? setting_modes_() : std::vector<EmconMode>();
}

// What a release would let go. Caller holds mu_; `modes` were read before
// it was taken (the BBS engine calls the core under its own lock).
EmconAsk Core::emcon_facts_locked(std::vector<EmconMode> modes) {
    EmconAsk a;
    a.automatic = std::move(modes);
    if (gk_)
        for (auto& [mode, service] : gk_->standing_services()) a.automatic.push_back({mode, "grant", service});
    // With a station controller an ack is keyed only under standing machine.
    else if (cfg_.send_acks)
        a.automatic.push_back({"acks", "setting", ""});
    const QueueCounts c = store_.counts();
    a.queued = c.queued;
    a.written = c.written;
    a.answers = static_cast<int>(acks_.size() + answer_bursts_.size());
    std::set<std::string> timed;
    for (auto& p : store_.part_asks("held"))
        if (auto m = store_.get(p.sent_id); m && m->state == "held") timed.insert(p.sent_id);
    a.timed = static_cast<int>(timed.size());
    if (a.timed) a.automatic.push_back({"timed_sends", "setting", ""});
    // Which messages, so a y never covers one that took another's place.
    std::set<std::string> ids(timed);
    for (auto& m : store_.queue(-1)) ids.insert(m.id);
    for (auto& m : store_.written_out(-1)) ids.insert(m.id);
    for (auto& id : ids) a.detail += id + " ";
    emcon_.stamp(a);
    return a;
}

EmconAsk Core::emcon_ask() {
    auto modes = setting_modes();
    std::lock_guard<std::mutex> g(mu_);
    return emcon_facts_locked(std::move(modes));
}

bool Core::release_emcon(const std::string& prepare_id, EmconAsk* now) {
    auto modes = setting_modes();
    StoreTurn g(*this, Turn::operate);
    EmconAsk a = emcon_facts_locked(std::move(modes));
    // A request confirmed before the EMCON is still going out: not yet.
    GaleKey* q = orders_made();
    if ((q && q->sending()) || !emcon_.release(prepare_id, a)) {
        if (now) *now = std::move(a);
        return false;
    }
    // Only a stored release lets anything go. mu_ is held from the memory flag
    // going off to the commit, and every reader of it takes mu_: nobody sees
    // "off" for a release that is not stored.
    try {
        store_.set_flag("emcon", false);
        g.commit();
    } catch (const std::exception& e) {
        emcon_.turn_on();  // a new period: the y just given releases nothing later
        throw std::runtime_error(std::string("EMCON stays on: the release could not be stored (") + e.what() + ")");
    }
    emcon_unwritten_ = false;
    wake_loopback_locked();
    log("", "EMCON off: released by the operator; " + std::to_string(a.waiting()) + " message(s) waited");
    return true;
}
