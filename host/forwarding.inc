int64_t Engine::next_due(const std::string& sched, int64_t now) {
    if (sched.empty()) return now;
    int hh = std::stoi(sched.substr(0, 2)), mm = std::stoi(sched.substr(2, 2));
    int64_t day = now - now % 86400;
    int64_t t = day + hh * 3600 + mm * 60;
    if (t <= now) t += 86400;  // passed today: same time tomorrow
    return t;
}

std::optional<Rule> Engine::rule_for(const Held& m, const std::vector<Rule>& rs, const Settings& s) {
    auto rec = recipients(m.body);
    // The broadcast RI is struck off before a routed message goes, so it
    // doesn't pick the route either (UHW would otherwise take UHWHHCF).
    for (auto& r : rs)
        for (auto& x : rec)
            if (x != s.broadcast_ri && matches(r.match, x)) return r;
    return std::nullopt;
}

Routed Engine::route_one(const Held& m, const Rule& r, const Settings&, bool dry_run) {
    Routed rt;
    rt.msg_id = m.id;
    rt.rule = r.id;
    rt.state = "due";
    rt.due = next_due(r.sched, clock_());
    rt.why = r.sched.empty() ? "" : "waits for " + r.sched;
    if (dry_run) return rt;
    Stmt s(db_, "INSERT OR IGNORE INTO bbs_routed (msg_id, rule, state, due, at, why) VALUES (?, ?, 'due', ?, ?, ?)");
    s.bind(1, m.id).bind(2, r.id).bind(3, rt.due).bind(4, clock_()).bind(5, rt.why);
    s.step();
    if (rt.due <= clock_()) send_routed(rt);
    return rt;
}

bool Engine::send_routed(Routed& rt) {
    // A row due again whose copy the operator asked to cancel is not sent: it
    // stands queued on that copy again, at that copy's address.
    if (!rt.out_id.empty() && core_.stop_asked(rt.out_id)) {
        rt.state = "queued";
        rt.ale_pos = std::max(0, rt.ale_pos - 1);
        Stmt u(db_, "UPDATE bbs_routed SET state = 'queued', ale_pos = ? WHERE msg_id = ?");
        u.bind(1, static_cast<int64_t>(rt.ale_pos)).bind(2, rt.msg_id);
        u.step();
        if (told_receipted_.insert("stop:" + rt.out_id).second)
            core_.note("BBS: routed " + rt.msg_id + ": the operator asked to cancel " + rt.out_id +
                       ", so the rule's next ALE address is not called");
        return false;
    }
    std::string why = gate(true);
    auto save = [&]() {
        Stmt u(db_, "UPDATE bbs_routed SET state = ?, out_id = ?, processed = ?, why = ?, ale_pos = ? WHERE msg_id = ?");
        u.bind(1, rt.state).bind(2, rt.out_id).bind(3, static_cast<int64_t>(rt.processed)).bind(4, rt.why)
            .bind(5, static_cast<int64_t>(rt.ale_pos)).bind(6, rt.msg_id);
        u.step();
    };
    if (!why.empty()) {
        rt.why = "waits: " + why;
        save();
        return false;
    }
    std::optional<Rule> rule;
    for (auto& r : rules())
        if (r.id == rt.rule) rule = r;
    // Read and let go of the row before anything writes: a read left open
    // across the core's write would pin an old snapshot and lock our own.
    bool found = false;
    std::string p, raw, src;
    {
        Stmt q(db_, "SELECT src, prec, body FROM messages WHERE id = ? AND scanner_only = 0");
        q.bind(1, rt.msg_id);
        if (q.step()) {
            found = true;
            src = q.text(0);
            p = q.text(1);
            raw = q.blob(2);
        }
    }
    if (!rule || !found) {
        rt.state = "refused";
        rt.why = !rule ? "its rule was removed" : "the message is gone";
        save();
        return false;
    }
    // Checked again when it goes, so a rule, a re-run or a sitting that comes
    // due later can't carry traffic across services. Routing is an automatic
    // mode: the message's and the rule's service must be one, and its table
    // must allow routing.
    std::string why_block = world_block(rt.msg_id, src, "routing");
    if (why_block.empty() && rule->world != msg_service(rt.msg_id))
        why_block = "refused: crossing: its rule is of the " + (rule->world.empty() ? std::string("(no)") : rule->world) +
                    " service, the message of the " + msg_service(rt.msg_id) + " service";
    if (std::string why = why_block; !why.empty()) {
        rt.state = "refused";
        rt.why = why;
        save();
        core_.note("BBS: routing " + rt.msg_id + " refused: " + why);
        return false;
    }
    char prec = p.empty() ? 'R' : p[0];
    std::string body = strip_ri(raw, load().broadcast_ri);
    // The rule's ALE addresses in calling order, from the one it is on (audit
    // A): an address the core refuses is passed over for the next.
    std::string err, id, dst, refusals;
    for (int pos = std::max(0, rt.ale_pos); pos < static_cast<int>(rule->ale.size()) && id.empty(); ++pos) {
        dst = rule->ale[pos];
        err.clear();
        if (!rule->key.empty() && !codress::is_codress(body)) {
            // Our own cipher only (the cipher slot), as compose_send does.
            std::string ind = resolve_key(core_.keyring(), rule->key), secret, out;
            if (ind.empty() || !core_.keyring()->send_key(ind, secret, &err)) {
                if (err.empty()) err = "no key " + rule->key + " to send with";
            } else if (!codress::encipher(*core_.cipher(), body, ind, secret, out, &err)) {
                // err says why
            } else {
                SendOpts o = SendOpts::in(rule->world);
                o.route_service = rule->world;
                id = core_.submit_codress(dst, prec, out, body, ind, &err, o);
            }
            crypto::wipe(secret);
        } else {
            SendOpts o = SendOpts::in(rule->world);
            o.route_service = rule->world;
            id = core_.submit(dst, prec, body, &err, o);
        }
        if (id.empty()) {
            refusals += (refusals.empty() ? "" : "; ") + dst + ": " + err;
            if (pos + 1 < static_cast<int>(rule->ale.size()))
                core_.note("BBS: routing " + rt.msg_id + " to " + dst + " refused (" + err + "); calling " +
                           rule->ale[pos + 1] + " next");
        } else {
            rt.ale_pos = pos;
        }
    }
    if (id.empty()) {
        rt.state = "refused";
        rt.why = refusals.empty() ? "the rule has no ALE address left to call" : refusals;
        save();
        core_.note("BBS: routing " + rt.msg_id + " by rule " + std::to_string(rule->id) + " refused: " + rt.why);
        return false;
    }
    count_auto("route", id);
    rt.state = "queued";
    rt.out_id = id;
    rt.processed = rule->mark_processed;
    rt.why = "";
    save();
    core_.note("BBS: routed " + rt.msg_id + " by rule " + std::to_string(rule->id) + " (" + rule->route +
               "), queued as " + id + " for " + dst + " (ALE address " + std::to_string(rt.ale_pos + 1) + " of " +
               std::to_string(rule->ale.size()) + "); ALE call order " + join(rule->ale, ",") +
               (rule->compress ? " (compress asked; sent uncompressed)" : ""));
    return true;
}

std::vector<Routed> Engine::rerun(bool dry_run, std::string*) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Settings s = load();
    auto rs = rules();
    auto guard_list = guard();
    std::vector<Routed> out;
    for (auto& h : pool()) {
        if (h.src == core_.station()) continue;
        {
            Stmt q(db_, "SELECT 1 FROM bbs_routed WHERE msg_id = ?");
            q.bind(1, h.id);
            if (q.step()) continue;  // already routed (or waiting)
        }
        if (!held_for(h, s, guard_list)) continue;
        auto r = rule_for(h, rs, s);
        if (!r) continue;
        out.push_back(route_one(h, *r, s, dry_run));
    }
    if (!dry_run) {
        // route_one may have sent: read the rows back as they stand.
        for (auto& o : out) {
            Stmt q(db_, "SELECT state, out_id, processed, why FROM bbs_routed WHERE msg_id = ?");
            q.bind(1, o.msg_id);
            if (q.step()) {
                o.state = q.text(0);
                o.out_id = q.text(1);
                o.processed = q.i64(2) != 0;
                o.why = q.text(3);
            }
        }
        core_.note("BBS: rules re-run over held traffic: " + std::to_string(out.size()) + " matched");
    }
    return out;
}

std::vector<Routed> Engine::routed(int limit) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::vector<Routed> out;
    Stmt s(db_, "SELECT msg_id, rule, state, out_id, due, processed, why, ale_pos FROM bbs_routed"
                " ORDER BY at DESC, rowid DESC LIMIT ?");
    s.bind(1, static_cast<int64_t>(limit));
    while (s.step()) {
        Routed r;
        r.msg_id = s.text(0);
        r.rule = s.i64(1);
        r.state = s.text(2);
        r.out_id = s.text(3);
        r.due = s.i64(4);
        r.processed = s.i64(5) != 0;
        r.why = s.text(6);
        r.ale_pos = static_cast<int>(s.i64(7));
        out.push_back(r);
    }
    return out;
}

// ---- the pump ----

void Engine::process(const std::string& id, std::set<std::string>& passive) {
    if (passive.count(id)) return;
    {
        Stmt q(db_, "SELECT 1 FROM bbs_seen WHERE msg_id = ?");
        q.bind(1, id);
        if (q.step()) return;
    }
    // A read alone cannot authorize an action. Win a durable claim first,
    // including for refusals and commands heard with machine mode off.
    auto claim = [&] {
        Stmt q(db_, "INSERT OR IGNORE INTO bbs_seen (msg_id) VALUES (?)");
        q.bind(1, id);
        q.step();
        return sqlite3_changes(db_) != 0;
    };
    Held h;
    {
        // A controller scanner recovery can reach this pump after a restart.
        // Leave it unclaimed until live SIS releases it with a new event.
        Stmt q(db_, "SELECT src, dst, prec, body, state, created_at FROM messages"
                    " WHERE id = ? AND direction = 'in' AND scanner_only = 0");
        q.bind(1, id);
        if (!q.step()) return;
        h.id = id;
        h.src = q.text(0);
        h.dst = q.text(1);
        std::string p = q.text(2);
        h.prec = p.empty() ? 'R' : p[0];
        h.body = q.blob(3);
        h.state = q.text(4);
        h.created = q.i64(5);
    }
    if (h.state != "received" && h.state != "overheard") {
        claim();
        return;
    }
    // No machine answer, QSL or route for traffic of a service whose table
    // allows no machine mode.
    answer_service_ = msg_service(id);
    if (std::string why = world_block(id, h.src); !why.empty()) {
        if (!claim()) return;
        core_.note("BBS: " + id + " not answered or routed: " + why);
        return;
    }
    Settings s = load();
    // A machine command's address: any address of ours (the station's call,
    // or a service's own) with -CM.
    auto to_our_cm = [&](const std::string& w) {
        const std::string u = upper(w);
        return u.size() > 3 && u.compare(u.size() - 3, 3, kSuffix) == 0 && core_.is_own_address(strip_cm(u));
    };

    // A machine command: an ACP 201 line to an address of ours with -CM.
    std::string text = h.body;
    bool enciphered = false;
    if (auto c = core_.clear(id)) {
        text = c->first;
        enciphered = true;
    } else if (codress::is_codress(h.body)) {
        // Enciphered and not read yet: the core deciphers it as it stores it
        // and logs either "deciphered" or why not. Until one of those is in,
        // look again on that event rather than take it as unreadable.
        bool settled = false;
        {
            Stmt q(db_, "SELECT 1 FROM events WHERE msg_id = ? AND (text LIKE 'deciphered%' OR text LIKE 'codress in key%')"
                        " LIMIT 1");
            q.bind(1, id);
            settled = q.step();
        }
        if (!settled) return;  // Leave unclaimed for the decipher event.
    }
    {
        std::string first = trim(text.substr(0, text.find_first_of("\r\n")));
        if (enciphered) {
            // A command sent enciphered is a codress message whose text
            // (after the class line) starts with the -CM line.
            received::Message cm;
            if (received::parse(text, cm, nullptr))
                for (auto& l : cm.text) {
                    std::string t = trim(l);
                    if (t.empty()) continue;
                    // The compose form won't take "//" in text, so a command
                    // written there uses single slashes:
                    // "AAM499-CM DE AAR9AA / QRU / 1737Z K".
                    if (to_our_cm(first_word_of(t)) && t.find("//") == std::string::npos) {
                        std::string n;
                        for (size_t k = 0; k < t.size(); ++k) {
                            if (t[k] == '/' && k > 0 && k + 1 < t.size() && t[k - 1] == ' ' && t[k + 1] == ' ')
                                n += "//";
                            else
                                n += t[k];
                        }
                        t = n;
                    }
                    first = t;
                    break;
                }
        }
        acp201::Chat c;
        if (h.state == "received" && acp201::parse(first, c, nullptr) && to_our_cm(first_word_of(c.to)) &&
            c.kind != acp201::Kind::Receipt) {
            if (!claim()) return;
            if (!s.machine_mode) {
                core_.note("BBS: machine command from " + strip_cm(c.from) + " not answered: machine mode is off");
                return;
            }
            command(h, first, enciphered);
            return;
        }
    }

    // No reply, routing, or other side effect remains for passive traffic.
    // Commit these IDs with the scan cursor, outside all Core calls.
    if (!s.routing && !s.machine_mode) {
        passive.insert(id);
        return;
    }
    if (!claim()) return;
    // Traffic: auto QSL for plain traffic (it gets no ack on the air), then routing.
    received::Message rm;
    if (!received::parse(h.body, rm, nullptr)) return;
    if (h.state == "received" && s.machine_mode && s.ack == "auto" && id.compare(0, 6, "PLAIN-") == 0) {
        acp201::Chat r;
        std::string to = s.ack_to.empty() ? strip_cm(rm.originator.empty() ? h.src : rm.originator) : s.ack_to;
        // From this station's address in the service the QSL goes in (the
        // message's, as answer() sends it), never the station-wide call: the
        // far end matches the receipt against the address its message went to.
        std::string qsl_svc = msg_service(id);
        if (qsl_svc.empty()) qsl_svc = core_.call_service(strip_cm(to));
        std::string why_no_address;
        const std::string qme = qsl_svc.empty() ? std::string() : core_.service_address(qsl_svc, &why_no_address);
        int64_t now = clock_();
        std::time_t tt = static_cast<std::time_t>(now);
        std::tm tm{};
        gmtime_r(&tt, &tm);
        r.to = to + kSuffix;
        r.from = qme + kSuffix;
        r.kind = acp201::Kind::Receipt;
        r.prec = rm.prec ? rm.prec : h.prec;
        r.receipt_of = rm.originator.empty() ? h.src : rm.originator;
        r.receipt_serial = rm.serial.empty() ? "0" : rm.serial;
        r.receipt_time = rm.time_filed;
        r.receipt_by.push_back(qme);
        for (auto& gd : guard()) r.receipt_by.push_back(gd);
        r.hour = tm.tm_hour;
        r.minute = tm.tm_min;
        std::string err;
        std::string line = qme.empty() ? std::string() : acp201::build(r, &err);
        if (qme.empty()) {
            core_.note("BBS: no QSL for " + id + ": " +
                       (qsl_svc.empty() ? std::string("it has no service") : why_no_address));
        } else if (line.empty()) {
            core_.note("BBS: no QSL for " + id + ": " + err);
        } else {
            qsls_.push_back({id, to, line, std::chrono::steady_clock::now() + std::chrono::milliseconds(s.ack_delay_ms)});
        }
    }
    if (s.routing && !core_.is_own_address(h.src)) {  // never route our own
        if (!held_for(h, s, guard())) return;
        auto rs = rules();
        if (auto r = rule_for(h, rs, s)) route_one(h, *r, s, false);
    }
}

void Engine::pump() {
    std::lock_guard<std::recursive_mutex> g(mu_);
    int64_t after = 0;
    {
        std::string a = meta("scan_after");
        if (!a.empty()) after = std::stoll(a);
    }
    // New messages since the last look, by the event log.
    std::vector<std::pair<int64_t, std::string>> ev;
    {
        // Advance across every event, but only claim inbound messages.
        // Marking outbound IDs seen used to force a durable write per send.
        Stmt s(db_, "SELECT e.rowid, COALESCE(m.id, '') FROM events e "
                    "LEFT JOIN messages m ON m.id = e.msg_id AND m.direction = 'in' "
                    "WHERE e.rowid > ? ORDER BY e.rowid LIMIT 500");
        s.bind(1, after);
        while (s.step()) ev.push_back({s.i64(0), s.text(1)});
    }
    std::set<std::string> passive;
    for (auto& [seq, id] : ev) {
        after = seq;
        if (!id.empty()) {
            try {
                process(id, passive);
            } catch (const std::exception& e) {
                core_.note(std::string("BBS: ") + e.what() + " on " + id);
            }
        }
    }
    if (!passive.empty()) {
        exec("BEGIN IMMEDIATE");
        try {
            for (const auto& id : passive) {
                Stmt q(db_, "INSERT OR IGNORE INTO bbs_seen (msg_id) VALUES (?)");
                q.bind(1, id);
                q.step();
            }
            set_meta("scan_after", std::to_string(after));
            exec("COMMIT");
        } catch (...) {
            if (!sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    } else if (!ev.empty()) {
        set_meta("scan_after", std::to_string(after));
    }

    // QSLs whose delay is up.
    auto now = std::chrono::steady_clock::now();
    for (auto it = qsls_.begin(); it != qsls_.end();) {
        if (it->due > now) {
            ++it;
            continue;
        }
        answer(it->to, it->text, "QSL " + it->msg_id, msg_service(it->msg_id));
        it = qsls_.erase(it);
    }
    // Routed traffic whose time has come and whose gate is open.
    std::vector<Routed> due;
    {
        Stmt s(db_, "SELECT msg_id, rule, due, ale_pos, out_id, processed FROM bbs_routed WHERE state = 'due' AND due <= ?"
                    " ORDER BY due, rowid");
        s.bind(1, clock_());
        while (s.step()) {
            Routed r;
            r.msg_id = s.text(0);
            r.rule = s.i64(1);
            r.due = s.i64(2);
            r.ale_pos = static_cast<int>(s.i64(3));
            r.out_id = s.text(4);
            r.processed = s.i64(5) != 0;  // save() writes it back
            r.state = "due";
            due.push_back(r);
        }
    }
    for (auto& r : due)
        if (!send_routed(r) && r.state == "due") break;  // gate shut: the rest wait too
    next_ale();
}

void Engine::next_ale() {
    struct Q {
        std::string msg_id, out_id;
        int64_t rule = 0;
        int ale_pos = 0;
        bool processed = false;
    };
    std::vector<Q> qs;
    {
        Stmt s(db_, "SELECT msg_id, out_id, rule, ale_pos, processed FROM bbs_routed WHERE state = 'queued' AND out_id != ''");
        while (s.step()) qs.push_back({s.text(0), s.text(1), s.i64(2), static_cast<int>(s.i64(3)), s.i64(4) != 0});
    }
    for (auto& q : qs) {
        auto m = core_.get(q.out_id);
        if (!m || (m->state != "failed" && m->state != "unacked" && m->state != "expired")) continue;
        // The next hop receipted the transmission, whatever its link state. Its copy is
        // not cancelled and the next address is not called (docs/api.md, BBS).
        if (auto r = core_.out_receipt(q.out_id)) {
            if (told_receipted_.insert(q.out_id).second)
                core_.note("BBS: routed " + q.msg_id + " was receipted by " + r->by + " (" + q.out_id +
                           "): next hop receipted, so the rule's next ALE address is not called");
            continue;
        }
        // The operator asked to cancel this copy while the controller had it:
        // no further address is called. The row stays "queued".
        if (core_.stop_asked(q.out_id)) {
            if (told_receipted_.insert("stop:" + q.out_id).second)
                core_.note("BBS: routed " + q.msg_id + ": the operator asked to cancel " + q.out_id +
                           ", so the rule's next ALE address is not called");
            continue;
        }
        std::optional<Rule> rule;
        for (auto& r : rules())
            if (r.id == q.rule) rule = r;
        Routed rt;
        rt.msg_id = q.msg_id;
        rt.rule = q.rule;
        rt.processed = q.processed;
        rt.out_id = q.out_id;
        const std::string what = m->dst + " (" + m->state + (m->last_error.empty() ? "" : ": " + m->last_error) + ")";
        const int next = q.ale_pos + 1;
        if (!rule || next >= static_cast<int>(rule->ale.size())) {
            rt.state = "failed";
            rt.ale_pos = q.ale_pos;
            rt.why = !rule ? "its rule was removed; last tried " + what
                           : "no ALE address of rule " + std::to_string(rule->id) + " answered; last tried " + what;
            if (m->state == "unacked") rt.why += "; that copy still goes if " + m->dst + " is heard";
            Stmt u(db_, "UPDATE bbs_routed SET state = ?, why = ? WHERE msg_id = ?");
            u.bind(1, rt.state).bind(2, rt.why).bind(3, rt.msg_id);
            u.step();
            core_.note("BBS: routing " + rt.msg_id + " failed: " + rt.why);
            continue;
        }
        // An unacked copy would go again by itself when its station is heard:
        // it is stopped, to prevent sending the same traffic on both routes.
        if (m->state == "unacked") core_.cancel(q.out_id, nullptr, "the BBS, calling the rule's next ALE address");
        core_.note("BBS: routed " + rt.msg_id + " got no answer from " + what + "; calling " + rule->ale[next] +
                   ", ALE address " + std::to_string(next + 1) + " of " + std::to_string(rule->ale.size()));
        rt.state = "due";
        rt.ale_pos = next;
        rt.due = clock_();
        rt.why = "calling " + rule->ale[next] + " next";
        {
            Stmt u(db_, "UPDATE bbs_routed SET state = 'due', due = ?, ale_pos = ?, why = ? WHERE msg_id = ?");
            u.bind(1, rt.due).bind(2, static_cast<int64_t>(rt.ale_pos)).bind(3, rt.why).bind(4, rt.msg_id);
            u.step();
        }
        send_routed(rt);
    }
}
