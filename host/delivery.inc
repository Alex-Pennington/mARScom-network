// Caller holds mu_. A written message whose burst the station controller has
// been handed (key_asked) is the controller's until its result is in: a
// requeue now would hand the same message down twice.
// True, with *error set, when it is.
bool Core::handed_down(const Message& m, std::string* error) {
    if (m.state != "written") return false;
    auto r = store_.key_row(m.id);
    if (!r || !r->asked) return false;
    refuse(error, m.id + " has been handed to the station controller; wait for its result");
    return true;
}

// The mark is a flag of the store, by the outgoing message's id. Ids are never
// used again, so a mark that stays after its message is gone does nothing.
bool Core::stop_marked(const std::string& id) { return store_.flag("stop_asked:" + id); }

void Core::set_stop_mark(const std::string& id, bool v) {
    if (v || stop_marked(id)) store_.set_flag("stop_asked:" + id, v);
}

bool Core::stop_asked(const std::string& id) {
    std::lock_guard<std::mutex> g(mu_);
    return stop_marked(id);
}

int Core::cancel_wait_s() const {
    if (cancel_wait_s_ >= 0) return cancel_wait_s_;
    if (!sis_link()) return 300;
    const auto& c = gk_->sis()->config();
    const int ttl = c.ttl_seconds ? static_cast<int>(c.ttl_seconds) : 600;  // 0: no limit
    return ttl + c.answer_grace_s + c.settle_wait_s + 10;
}

bool Core::cancel(const std::string& id, std::string* error, const std::string& by) {
    // Before the wait for the store: a y that waits for the same store must not
    // get it first and key what this answers "ok" to.
    std::optional<GaleKey::NoKey> no_key;
    if (gk_) no_key.emplace(*gk_, id);
    StoreTurn g(*this, Turn::operate);
    auto m = store_.get(id);
    if (!m || m->direction != "out") return refuse(error, "no message " + id + " of ours");
    if (on_air_ && on_air_->id == id && on_air_->type == FrameType::Msg)
        return refuse(error, id + " is on the air now; cancel it when the send ends");
    if (m->state != "queued" && m->state != "held" && m->state != "sent" && m->state != "unacked" &&
        m->state != "failed" && m->state != "written")
        return refuse(error, id + " is " + m->state +
                                 "; only queued, held, written, sent, unacked or failed traffic can be cancelled");
    // A handed-down message is on its way to the air and the cancel cannot stop
    // it, so it is not answered "ok" while its result can still come
    // (cancel_wait_s). After that time cancel is the way out for a message whose
    // result never came.
    std::string handed;
    const bool was_handed = handed_down(*m, &handed);
    if (was_handed) {
        const auto at = handed_at_.find(id);
        if (at != handed_at_.end() &&
            std::chrono::steady_clock::now() - at->second < std::chrono::seconds(cancel_wait_s())) {
            log(id, "cancel by " + by + " not done: it was already handed to the station controller");
            // The operator's stop is kept though the cancel is refused: the
            // refusal returns false and does not roll the turn back, so g
            // commits the mark as it goes. The BBS's own cancel leaves none.
            if (by == "the operator") set_stop_mark(id, true);
            return refuse(error, id + " is already with the transmitter and can be on the air. Wait for its result. "
                                      "If no result comes in " +
                                      std::to_string((cancel_wait_s() + 59) / 60) + " minutes, cancel it again.");
        }
    }
    store_.set_state(id, "cancelled", "cancelled by " + by);
    y_undo_.erase(id);
    log(id, "cancelled by " + by + " (was " + m->state + ")" +
                (was_handed ? "; it had been handed to the station controller and no result came, so it may have "
                              "been transmitted: check the log before requeueing it"
                            : std::string()));
    return true;
}

bool Core::hold(const std::string& id, std::string* error) {
    std::optional<GaleKey::NoKey> no_key;  // as in cancel
    if (gk_) no_key.emplace(*gk_, id);
    StoreTurn g(*this, Turn::operate);
    auto m = store_.get(id);
    if (!m || m->direction != "out") return refuse(error, "no message " + id + " of ours");
    if (m->state != "queued") return refuse(error, id + " is " + m->state + "; only queued traffic can be held");
    store_.set_state(id, "held", "held by the operator");
    y_undo_.erase(id);
    log(id, "held by the operator");
    return true;
}

void Core::put_part_ask(const Store::PartAsk& a) {
    StoreTurn g(*this, Turn::operate);
    store_.put_part_ask(a);
}

void Core::set_part_ask(const std::string& request_id, int part, const std::string& state, const std::string& sent_id,
                        int64_t at) {
    if (Batch* b = batch()) {
        b->writes.push_back([this, request_id, part, state, sent_id, at] {
            store_.set_part_ask(request_id, part, state, sent_id, at);
        });
        return;
    }
    StoreTurn g(*this, Turn::operate);
    store_.set_part_ask(request_id, part, state, sent_id, at);
}

std::vector<Store::PartAsk> Core::part_asks() {
    std::lock_guard<std::mutex> g(mu_);
    return store_.part_asks();
}

std::vector<Store::Keyed> Core::keyed_last_hour() {
    std::lock_guard<std::mutex> g(mu_);
    return store_.keyed_since(now_utc() - 3600);
}

// Caller holds mu_.
void Core::release_due_parts() {
    const int64_t now = now_utc();
    std::set<std::string> done;
    for (auto& a : store_.part_asks("held")) {
        if (a.state != "held" || a.at > now) continue;
        if (!done.count(a.sent_id)) {
            auto m = store_.get(a.sent_id);
            if (m && m->state == "held") {
                store_.set_state(a.sent_id, "queued");
                log(a.sent_id, "resent part " + std::to_string(a.part) + " of " + a.tag + " released for the net slot");
            }
            done.insert(a.sent_id);
        }
        store_.set_part_ask(a.request_id, a.part, "sent", a.sent_id, a.at);
    }
}

bool Core::release(const std::string& id, std::string* error) {
    StoreTurn g(*this, Turn::operate);
    auto m = store_.get(id);
    if (!m || m->direction != "out") return refuse(error, "no message " + id + " of ours");
    if (m->state != "held") return refuse(error, id + " is " + m->state + ", not held");
    // The route function, with the message's own service and channel.
    if (Route rt = route_for(m->world.empty() ? std::string("(none)") : m->world, m->dst, m->channel); !rt.ok)
        return refuse(error, rt.refusal);
    store_.set_state(id, "queued");
    wake_loopback_locked();
    // The operator's own from here: no standing grant keys it, only a y.
    store_.set_key_mode(id, "");
    set_stop_mark(id, false);
    // Its y answered n puts it back on hold.
    y_undo_[id] = YUndo{};
    y_undo_[id].held = true;
    log(id, "released to the queue");
    return true;
}

namespace {
std::string up_call(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    while (!s.empty() && (s.back() == '/' || s.back() == ',')) s.pop_back();
    if (s.size() > 3 && s.compare(s.size() - 3, 3, "-CM") == 0) s.resize(s.size() - 3);
    return s;
}
// A station serial as a number: "0007" and "7" are one serial; none is 0.
long serial_number(const std::string& s) {
    if (s.empty()) return 0;
    for (char c : s)
        if (c < '0' || c > '9') return -1;
    return s.size() > 9 ? -1 : std::stol(s);
}
std::string utc_text(int64_t t) {
    std::time_t tt = static_cast<std::time_t>(t);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    char b[32];
    std::strftime(b, sizeof b, "%Y-%m-%d %H:%MZ", &tm);
    return b;
}
}  // namespace

bool Core::requeue(const std::string& id, std::string* error) {
    StoreTurn g(*this, Turn::operate);
    auto m = store_.get(id);
    if (!m || m->direction != "out") return refuse(error, "no message " + id + " of ours");
    // The next hop receipted this transmission, so do not send the copy again.
    if (auto r = store_.out_receipt(id))
        return refuse(error, "receipted by " + r->by + " at " + utc_text(r->at) + ": next hop receipted");
    if (m->state != "failed" && m->state != "unacked" && m->state != "cancelled" && m->state != "held" &&
        m->state != "expired" && m->state != "written")
        return refuse(error, id + " is " + m->state +
                                 "; only failed, unacked, cancelled, expired, written or held traffic can be requeued");
    if (handed_down(*m, error)) return false;
    // The route function, with the message's own service and channel.
    if (Route rt = route_for(m->world.empty() ? std::string("(none)") : m->world, m->dst, m->channel); !rt.ok)
        return refuse(error, rt.refusal);
    overdue_.erase(id);
    if (m->state == "expired") no_expire_.insert(id);
    store_.requeue(id, false);
    wake_loopback_locked();
    // The operator's own from here: no standing grant keys it, only a y.
    store_.set_key_mode(id, "");
    set_stop_mark(id, false);
    key_retry_.erase(id);
    // Taken from held: its y answered n puts it back on hold.
    y_undo_.erase(id);
    if (m->state == "held") y_undo_[id].held = true;
    log(id, "put back in the queue by the operator (was " + m->state + ")");
    return true;
}

std::string Core::link_format_key(const std::string& station) {
    return ops_ ? ops_->unique_station_call(station) : station;
}

std::string Core::link_format_locked(const std::string& station) {
    return store_.link_format(link_format_key(station));
}

bool Core::set_link_format(const std::string& station, const std::string& format, std::string* error) {
    StoreTurn g(*this, Turn::operate);
    const auto key = link_format_key(station);
    if (is_broadcast(station) || !valid_station(key) || is_broadcast(key))
        return refuse(error, "give one station, not ALL");
    if (!valid_link_format(format)) return refuse(error, "link format must be pna1 or plain");
    store_.set_link_format(key, format);
    log("", key + (format == "plain" ? " is reached as plain text (an MSC CP station)" : " is reached with PNA1 frames"));
    return true;
}

std::string Core::link_format(const std::string& station) {
    std::lock_guard<std::mutex> g(mu_);
    return link_format_locked(station);
}

std::vector<std::pair<std::string, std::string>> Core::link_formats() {
    std::lock_guard<std::mutex> g(mu_);
    return store_.link_formats();
}

// ---- receiving: what helps the far station and the operator ----

void Core::heard(const std::string& who, const std::set<std::string>& nacked) {
    std::string src = who;
    if (src.size() > 3 && src.compare(src.size() - 3, 3, "-CM") == 0) src.resize(src.size() - 3);
    if (src.empty() || src == cfg_.station || is_broadcast(src)) return;
    // Audit C: a net takes only stations heard on its own channel (the one
    // the radio was last set to through the tuner calls), and never a station
    // of another service than the net's. The station's service: its book
    // entry's, else what its calls are known by, else where it was heard.
    if (ops_) {
        const std::string ch = tuner_ ? tuner_->current_channel() : std::string();
        std::string svc = call_service(src);
        if (svc.empty()) svc = rx_service_;
        if (!sis_link())
            after_commit([ops = ops_, src, ch, svc] {
                ops->heard(src, ch, svc);
                return Lines();
            });
        // Ask 30: with book-auto-add-heard on, a station heard that the book
        // doesn't know goes in it, in the service of the channel it was heard on.
        if (settings::value("book-auto-add-heard") == "yes" && !ops_->book_find(src) && !rx_service_.empty()) {
            BookEntry e;
            e.name = src;
            e.kind = "station";
            e.call = src;
            e.source = "heard";
            e.world = rx_service_;
            after_commit([ops = ops_, e, src] {
                std::string err;
                Lines lines;
                if (ops->book_put(e, &err)) lines.emplace_back("", "heard " + src + ": added to the book");
                return lines;
            });
        }
    }
    // Traffic that went unanswered goes again now the station is on frequency.
    auto un = store_.out_to(src, "unacked");
    if (un.empty()) return;
    // Each goes again on its own route: a station now known to be of another
    // service is a crossing, refused, never sent again.
    size_t again = 0;
    for (auto& m : un) {
        if (sis_link() && m.world != rx_service_) continue;
        if (nacked.count(m.id)) continue;  // wait for a later, independent hearing
        if (waits_for_y(m.id)) continue;  // the operator's requeue sends it, never the core by itself
        if (stop_marked(m.id)) continue;  // he asked to cancel it: only his requeue sends it again
        if (store_.out_receipt(m.id)) continue;  // the next hop receipted this copy
        Route rt = route_for(m.world.empty() ? std::string("(none)") : m.world, m.dst, m.channel);
        if (!rt.ok && !rt.no_table) {
            store_.set_state(m.id, "failed", rt.refusal);
            log(m.id, "not sent again: " + rt.refusal);
            continue;
        }
        store_.requeue_automatic(m.id, false);
        ++again;
    }
    if (!again) return;
    log("", "heard " + src + ": sending its " + std::to_string(again) + " unacked message(s) again");
}

bool Core::waits_for_y(const std::string& id) {
    if (!gk_) return false;
    auto r = store_.key_row(id);
    return r && r->mode.empty();
}

void Core::no_ack(const Message& m, const std::string& why) {
    if (waits_for_y(m.id)) {
        // Written again it would only wait for a y nobody was asked for, and
        // show as written though it went (ROADMAP Later 7). It was sent and no
        // ack came: that is unacked, and the operator's requeue sends it again.
        store_.set_state(m.id, "unacked", why);
        log(m.id, why + ", after " + std::to_string(m.sends) +
                      " send(s): unacked. The station controller keys it only on your y, so it is not written again "
                      "by itself: requeue it to send it again");
        return;
    }
    // The operator asked to cancel it while the controller had it: it is not
    // written again by itself.
    if (stop_marked(m.id)) {
        store_.set_state(m.id, "unacked", why);
        log(m.id, why + ", after " + std::to_string(m.sends) + " send(s): unacked");
        return;
    }
    if (m.sends <= cfg_.ack_retries) {
        store_.requeue_automatic(m.id, true);
        log(m.id, why + ", sending again (" + std::to_string(m.sends + 1) + " of " +
                      std::to_string(cfg_.ack_retries + 1) + ")");
    } else {
        store_.set_state(m.id, "unacked", why);
        log(m.id, why + ", after " + std::to_string(m.sends) + " sends: unacked. It goes again when " + m.dst +
                      " is heard, or requeue it");
    }
}

bool Core::for_us(const std::string& call) const {
    return call == cfg_.station || (call.size() > cfg_.station.size() && call.compare(0, cfg_.station.size(), cfg_.station) == 0 &&
                                    call[cfg_.station.size()] == '-');
}

bool Core::live_copy(const std::string& id, const std::string& src, const std::string& dst, char prec,
                     const std::string& body, const std::string& state) {
    if (!sis_link()) return true;
    // An ID alone can collide across services, senders or text. Never let a
    // different indication authorize the saved body or settle its receipt.
    auto m = store_.get(id);
    if (!m || m->direction != "in" || rx_service_.empty() || m->state != state ||
        m->src != (src.empty() ? "UNKNOWN" : src) || m->dst != (dst.empty() ? "UNKNOWN" : dst) ||
        m->prec != prec || m->body != body) {
        log(id, "live SIS copy conflicts with stored message, no automatic action");
        return false;
    }
    if (m->world != rx_service_ && !(m->scanner_only && m->world.empty())) {
        // IDs are global. A byte-identical, addressed QSL may have first
        // arrived on another service. Check this live receipt against
        // current-service sends only. Never release, answer or re-route the
        // other service's stored message.
        log(id, "live SIS copy on another service: checking only for a receipt on " + rx_service_);
        if (state == "received") receipt_in(id, body);
        return false;
    }
    // A capture without a usable service/label does not name a service.
    // Only a matching live indication may supply it, in the release commit.
    return !m->scanner_only || store_.confirm_live(id, rx_service_);
}

void Core::store_in(const std::string& id, const std::string& src, const std::string& dst, char prec,
                    const std::string& body, const std::string& state, const std::string& what) {
    Message m;
    m.id = id;
    m.direction = "in";
    m.src = src.empty() ? "UNKNOWN" : src;
    m.dst = dst.empty() ? "UNKNOWN" : dst;
    m.prec = valid_prec(prec) ? prec : 'R';
    m.body = body;
    m.state = state;
    m.world = rx_service_;  // the service of the channel it was heard on ("" not known)
    m.scanner_only = loose_passive_ && (state == "received" || state == "overheard");
    m.created_at = m.updated_at = now_utc();
    store_.insert(m);
    tie_reception(id);
    log(id, what);
    if (state == "received") note_file(id, body);
}

namespace {
const char* const kStarts[] = {"chat|", "nack|", "ack|", "canx|", "ZCZC"};

std::string crc_id(const std::string& prefix, const std::string& text) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%08X", crc32(text.data(), text.size()));
    return prefix + buf;
}

std::string first_word(const std::string& s) {
    std::istringstream in(s);
    std::string w;
    in >> w;
    return w;
}

// As in the station book's resolution, entries with the same call name
// one station. A shared address cannot identify which station sent a QSL.
std::set<std::string> receipt_addresses(Ops* ops, const std::string& service, const std::string& from) {
    std::set<std::string> addresses{from};
    if (!ops) return addresses;
    std::map<std::string, std::string> owners;
    for (const auto& entry : ops->book_list()) {
        if (entry.kind != "station" || entry.world != service) continue;
        for (const auto& address : {entry.name, entry.call, entry.ri, entry.ale}) {
            if (address.empty() || address != first_word(address)) continue;
            auto [it, added] = owners.emplace(address, entry.call);
            if (!added && it->second != entry.call) it->second.clear();
        }
    }
    auto sender = owners.find(from);
    if (sender != owners.end() && !sender->second.empty())
        for (const auto& [address, owner] : owners)
            if (owner == sender->second) addresses.insert(address);
    return addresses;
}
}  // namespace
