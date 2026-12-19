std::optional<Net> Ops::load_net(const std::string& id) {
    Stmt s(db_, (std::string("SELECT ") + kNetCols + " FROM nets WHERE id = ?").c_str());
    s.bind(1, book_key(id));
    if (!s.step()) return std::nullopt;
    Net n;
    n.id = s.text(0);
    n.name = s.text(1);
    n.ncs = s.text(2);
    n.exercise = s.i64(3) != 0;
    n.opened_at = s.i64(4);
    n.closed_at = s.i64(5);
    n.roster = split(s.text(6), "\n");
    n.note = s.text(7);
    n.channel = s.text(8);
    n.sitting_end = s.i64(9);
    Stmt c(db_,
           "SELECT station, at, out_at, via, traffic, remark, in_roster FROM checkins WHERE net = ? ORDER BY at, "
           "station");
    c.bind(1, n.id);
    while (c.step()) {
        CheckIn ci;
        ci.station = c.text(0);
        ci.at = c.i64(1);
        ci.out_at = c.i64(2);
        ci.via = c.text(3);
        ci.traffic = static_cast<int>(c.i64(4));
        ci.remark = c.text(5);
        ci.in_roster = c.i64(6) != 0;
        n.checkins.push_back(ci);
    }
    return n;
}

std::string Ops::net_open(const std::string& name, const std::vector<std::string>& roster, bool exercise,
                          const std::string& ncs, const std::string& note, std::string* error,
                          const std::string& channel) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::string nm = book_key(name);
    const std::string ch = book_key(channel);
    if (nm.empty()) {
        if (error) *error = "name: give the net a name";
        return "";
    }
    std::vector<std::string> calls;
    for (auto& r : roster)
        for (auto& c : send_targets(r))
            if (std::find(calls.begin(), calls.end(), c) == calls.end() && c != station_) calls.push_back(c);
    exec("INSERT OR IGNORE INTO ops_meta(key, value) VALUES('net', 0)");
    exec("UPDATE ops_meta SET value = value + 1 WHERE key = 'net'");
    // The read ends here, before the writes below. A statement left on its row
    // holds this connection's read open, and in WAL a connection reading an
    // older snapshot than the file's can't write: a store write landing in
    // between failed the net at once (SQLITE_BUSY, phoenix_nest_mars#9).
    std::string id;
    {
        Stmt q(db_, "SELECT value FROM ops_meta WHERE key = 'net'");
        q.step();
        id = "NET-" + std::to_string(q.i64(0));
    }
    std::string control = ncs.empty() ? station_ : canonical(ncs);
    Stmt(db_, "INSERT INTO nets(id, name, ncs, exercise, opened_at, roster, note, channel) VALUES(?,?,?,?,?,?,?,?)")
        .bind(1, id)
        .bind(2, nm)
        .bind(3, control)
        .bind(4, static_cast<int64_t>(exercise))
        .bind(5, now())
        .bind(6, join(calls, '\n'))
        .bind(7, note)
        .bind(8, ch)
        .step();
    log_add("net",
            std::string(exercise ? "exercise " : "") + "net " + nm + " opened" + (ch.empty() ? "" : " on " + ch) +
                ", net control " + control + ", " +
                std::to_string(calls.size()) + " on the roster",
            id, exercise);
    return id;
}

bool Ops::net_checkin(const std::string& net, const std::string& station, const std::string& via, int traffic,
                      const std::string& remark, std::string* error) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::string id = net.empty() ? current_net() : book_key(net);
    auto n = load_net(id);
    if (!n || n->closed_at) {
        if (error) *error = n ? "that net is closed" : (net.empty() ? "no net is open, or more than one is" : "no such net");
        return false;
    }
    std::string st = canonical(station);
    if (!valid_call(st)) {
        if (error) *error = "station: 2 to 12 letters, digits or -";
        return false;
    }
    bool in_roster = std::find(n->roster.begin(), n->roster.end(), st) != n->roster.end();
    bool again = false;
    for (auto& c : n->checkins)
        if (c.station == st) again = true;
    if (again) {
        Stmt(db_, "UPDATE checkins SET out_at = 0, traffic = ?, remark = ? WHERE net = ? AND station = ?")
            .bind(1, static_cast<int64_t>(traffic))
            .bind(2, remark)
            .bind(3, id)
            .bind(4, st)
            .step();
    } else {
        Stmt(db_, "INSERT INTO checkins(net, station, at, via, traffic, remark, in_roster) VALUES(?,?,?,?,?,?,?)")
            .bind(1, id)
            .bind(2, st)
            .bind(3, now())
            .bind(4, via.empty() ? std::string("manual") : via)
            .bind(5, static_cast<int64_t>(traffic))
            .bind(6, remark)
            .bind(7, static_cast<int64_t>(in_roster))
            .step();
    }
    std::string t = st + (again ? " checked in again" : " checked in") + (via == "radio" ? " (heard)" : "");
    if (traffic) t += ", " + std::to_string(traffic) + " for the net";
    if (!in_roster) t += ", not on the roster";
    log_add("checkin", t, id, n->exercise);
    return true;
}

bool Ops::net_checkout(const std::string& net, const std::string& station, std::string* error) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::string id = net.empty() ? current_net() : book_key(net);
    auto n = load_net(id);
    std::string st = canonical(station);
    bool found = false;
    if (n)
        for (auto& c : n->checkins)
            if (c.station == st && !c.out_at) found = true;
    if (!found) {
        if (error) *error = n ? st + " isn't checked in to " + id : "no such net";
        return false;
    }
    Stmt(db_, "UPDATE checkins SET out_at = ? WHERE net = ? AND station = ?").bind(1, now()).bind(2, id).bind(3, st).step();
    log_add("checkin", st + " checked out", id, n->exercise);
    return true;
}

bool Ops::net_close(const std::string& net, std::string* error) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::string id = net.empty() ? current_net() : book_key(net);
    auto n = load_net(id);
    if (!n || n->closed_at) {
        if (error) *error = n ? "that net is already closed" : (net.empty() ? "no net is open, or more than one is" : "no such net");
        return false;
    }
    int64_t t = now();
    Stmt(db_, "UPDATE nets SET closed_at = ? WHERE id = ?").bind(1, t).bind(2, id).step();
    Stmt(db_, "UPDATE checkins SET out_at = ? WHERE net = ? AND out_at = 0").bind(1, t).bind(2, id).step();
    int traffic = 0;
    for (auto& c : n->checkins) traffic += c.traffic;
    std::string text = "net " + n->name + " closed after " + std::to_string((t - n->opened_at) / 60) + " min, " +
                       std::to_string(n->checkins.size()) + " checked in";
    auto miss = n->missing();
    if (!miss.empty()) text += ", not heard: " + join(miss, ' ');
    if (traffic) text += ", " + std::to_string(traffic) + " listed traffic";
    log_add("net", text, id, n->exercise);
    return true;
}

std::optional<Net> Ops::net_get(const std::string& net) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    return load_net(net.empty() ? current_net() : net);
}

std::vector<Net> Ops::net_list(int limit) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::vector<std::string> ids;
    {
        Stmt s(db_, "SELECT id FROM nets ORDER BY opened_at DESC, rowid DESC LIMIT ?");
        s.bind(1, static_cast<int64_t>(limit));
        while (s.step()) ids.push_back(s.text(0));
    }
    std::vector<Net> out;
    for (auto& i : ids)
        if (auto n = load_net(i)) out.push_back(*n);
    return out;
}

std::string Ops::current_net() {
    std::lock_guard<std::recursive_mutex> g(mu_);
    ReadCursor cursor(net_read_, db_, "SELECT id FROM nets WHERE closed_at = 0 LIMIT 2");
    Stmt& s = cursor.get();
    std::vector<std::string> ids;
    while (s.step()) ids.push_back(s.text(0));
    return ids.size() == 1 ? ids[0] : "";
}

void Ops::heard(const std::string& station) { heard(station, "", ""); }

bool Ops::service_known(const std::string& name) const {
    return service_ok_ ? service_ok_(name) : valid_service_name(name);
}

std::vector<std::string> Ops::heard(const std::string& station, const std::string& channel,
                                    const std::string& service) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::vector<std::string> in;
    std::string st = canonical(station);
    if (st == station_ || !valid_call(st)) return in;
    const std::string ch = book_key(channel);
    const int64_t t = now();
    struct O {
        std::string id, channel;
        int64_t sitting_end;
    };
    std::vector<O> open;
    {
        Stmt s(db_, "SELECT id, COALESCE(channel, ''), COALESCE(sitting_end, 0) FROM nets WHERE closed_at = 0");
        while (s.step()) open.push_back({s.text(0), s.text(1), s.i64(2)});
    }
    for (auto& n : open) {
        // Only the net heard on its own channel, at its own time (audit C).
        if (!n.channel.empty() && n.channel != ch) continue;           // another channel, or not known
        if (n.channel.empty() && open.size() > 1) continue;            // can't tell which net it called
        if (n.sitting_end > 0 && t > n.sitting_end) continue;          // after its sitting
        // A net has its channel's service; a station of another is never checked in.
        if (!n.channel.empty() && !service.empty())
            if (auto c = channels_->get(n.channel); c && !c->world.empty() && c->world != service) continue;
        Stmt s(db_, "SELECT 1 FROM checkins WHERE net = ? AND station = ?");
        s.bind(1, n.id).bind(2, st);
        if (s.step()) continue;  // already in, or checked out: radio doesn't undo a check-out
        if (net_checkin(n.id, st, "radio", 0, "", nullptr)) in.push_back(n.id);
    }
    return in;
}
