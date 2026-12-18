void Core::age_queue() {
    int64_t now = now_utc();
    for (auto& m : store_.unfinished(1000)) {
        int64_t age = now - m.created_at;
        if (cfg_.expire_h > 0 && age >= int64_t(cfg_.expire_h) * 3600 && !no_expire_.count(m.id)) {
            std::string was = m.state;
            store_.set_state(m.id, "expired", "not through " + std::to_string(cfg_.expire_h) + " h after it was filed");
            overdue_.erase(m.id);
            log(m.id, "expired: still " + was + " " + std::to_string(cfg_.expire_h) +
                          " h after it was filed; requeue to send it again");
            continue;
        }
        int r = prec_rank(m.prec);
        int lim = (r >= 0 && r < 4) ? cfg_.handling_min[r] : 0;
        if (lim > 0 && age >= int64_t(lim) * 60 && overdue_.insert(m.id).second)
            log(m.id, std::string("past the handling time for ") + prec_name(m.prec) + " (" + std::to_string(lim) +
                          " min) and still " + m.state);
    }
}

std::vector<std::string> Core::overdue() {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<std::string> out;
    for (auto& m : store_.unfinished(1000))
        if (overdue_.count(m.id)) out.push_back(m.id);
    return out;
}
