bool Core::waits_for_link(const std::string& station) const {
    if (is_broadcast(station)) return false;
    return cfg_.link_gate && (!link_ || !link_->link_up(station));
}

int Core::tx_gap_left_s() {
    std::lock_guard<std::mutex> g(mu_);
    if (cfg_.tx_gap_s <= 0 || emcon_.on()) return 0;
    const auto left = std::chrono::seconds(cfg_.tx_gap_s) - (std::chrono::steady_clock::now() - last_air_);
    if (left <= std::chrono::steady_clock::duration::zero()) return 0;
    return static_cast<int>(std::chrono::ceil<std::chrono::seconds>(left).count());
}

std::vector<Message> Core::list(int limit) {
    std::lock_guard<std::mutex> g(mu_);
    return store_.list(limit);
}

std::vector<Message> Core::queue(int limit) {
    std::lock_guard<std::mutex> g(mu_);
    return store_.queue(limit);
}

std::vector<Message> Core::written_out(int limit) {
    std::lock_guard<std::mutex> g(mu_);
    return store_.written_out(limit);
}

std::vector<Event> Core::events(int64_t after, int limit) {
    std::lock_guard<std::mutex> g(mu_);
    return store_.events(after, limit);
}

std::optional<Store::OutReceipt> Core::out_receipt(const std::string& out_id) {
    std::lock_guard<std::mutex> g(mu_);
    return store_.out_receipt(out_id);
}

std::optional<Store::OutReceipt> Core::receipt_for(const std::string& receipt_id) {
    std::lock_guard<std::mutex> g(mu_);
    return store_.receipt_for(receipt_id);
}

std::optional<Message> Core::get(const std::string& id) {
    std::lock_guard<std::mutex> g(mu_);
    return store_.get(id);
}

std::optional<MessageView> Core::message_view(const std::string& id) {
    std::unique_lock<std::mutex> lock(mu_);
    auto m = store_.get(id);
    if (!m && cfg_.instant_loopback && running_) {
        // Registration and commit are serialized by mu_. Unrelated deliveries
        // neither wake us nor cause another database lookup.
        auto it = arrivals_.find(id);
        if (it == arrivals_.end()) it = arrivals_.emplace(id, std::make_shared<Arrival>()).first;
        auto arrival = it->second;
        ++arrival->readers;
        try {
            arrival->ready.wait_for(lock, std::chrono::milliseconds(2), [&] {
                return arrival->committed || !running_;
            });
        } catch (...) {
            if (!--arrival->readers) arrivals_.erase(it);
            throw;
        }
        if (!--arrival->readers) arrivals_.erase(it);
        if (arrival->committed) m = store_.get(id);
    }
    if (!m) return std::nullopt;
    auto receipt = m->direction == "out" ? store_.out_receipt(id) : store_.receipt_for(id);
    auto rec = store_.reception(id);
    if (rec && rec->block.empty()) rec.reset();
    return MessageView{std::move(*m), std::move(receipt), std::move(rec)};
}

std::optional<Store::ReceptionRow> Core::reception(const std::string& id) {
    std::lock_guard<std::mutex> g(mu_);
    auto r = store_.reception(id);
    if (r && r->block.empty()) return std::nullopt;
    return r;
}

void Core::tick() {
    run_after();  // no lock held
    {
        // What is not in the store is done at every pass, also while the store is busy.
        std::lock_guard<std::mutex> g(mu_);
        write_waiting();
        if (link_) {
            // Log when the clock source changes, so the log shows when message
            // times stopped (or started) coming from WWV.
            LinkState ls = link_->state();
            std::string c = ls.reachable ? (ls.clock == "wwv" ? "wwv" : "host") : "";
            if (!c.empty() && c != told_clock_) {
                log("", c == "wwv" ? "clock set by WWV" : "clock not set by WWV: times come from this computer's clock");
                told_clock_ = c;
            }
        }
        // Keys past their receive hold are zeroized (keys.h).
        if (keys_)
            for (auto& line : keys_->sweep()) log("", line);
        if (gk_) gk_->held();  // drops y dialogs past their time
    }
    if (turns_waiting_) return;  // received traffic first: an ack that waits is read before its timer
    StoreTurn turn(*this, Turn::once);
    if (!turn) return;
    if (ops_ && std::chrono::steady_clock::now() >= next_sched_) {
        // Scheduled nets: open the ones set to open themselves, say the rest once.
        next_sched_ = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        after_commit([ops = ops_] {
            Lines lines;
            for (auto& line : ops->sched_tick()) lines.emplace_back("", line);
            return lines;
        });
    }
    // Messages whose ack is overdue go again, or wait as unacked.
    if (cfg_.ack_timeout_s > 0)
        for (auto& m : store_.overdue_acks(now_utc()))
            no_ack(m, "no ack from " + m.dst + " after " + std::to_string(cfg_.ack_timeout_s) + " s");
    // Resends held for a net slot go to the queue at its start.
    release_due_parts();
    // Automatic sends already written: gale-key is asked under their standing mode.
    key_automatic();
    // y dialogs dropped without their y (answered n, expired, closed): undone.
    undo_unanswered();
    // Handling times, expiry.
    age_queue();
    // Bare text that stopped part-way is taken as it stands.
    if (!loose_.empty() &&
        std::chrono::steady_clock::now() - last_loose_ >= std::chrono::seconds(cfg_.loose_quiet_s)) {
        rx_service_ = loose_service_;  // the held text's own service
        rx_sha_ = loose_sha_;          // and its burst's
        rx_at_ = loose_at_;
        flush_loose();
    }

    if (emcon_.on()) return;
    if (on_air_ || !modem_->ready() || modem_->busy()) return;
    if (cfg_.tx_gap_s > 0 && std::chrono::steady_clock::now() - last_air_ < std::chrono::seconds(cfg_.tx_gap_s))
        return;

    std::optional<Message> next;
    if (cfg_.link_gate) {
        next = store_.next_to_send(now_utc(), [this](const std::string& dst) {
            return !waits_for_link(dst);
        });
        // Say once per message that it waits, and for whom. One that has
        // waited link_wait_s gives up.
        auto now_s = std::chrono::steady_clock::now();
        for (auto& m : store_.queue(1000)) {
            if (m.state != "queued" || !waits_for_link(m.dst)) {
                waiting_since_.erase(m.id);
                continue;
            }
            auto since = waiting_since_.emplace(m.id, now_s).first->second;
            if (told_waiting_.insert(m.id).second) log(m.id, "waiting for a link to " + m.dst);
            if (cfg_.link_wait_s > 0 && now_s - since >= std::chrono::seconds(cfg_.link_wait_s)) {
                std::string why = "no link to " + m.dst + " after " + std::to_string(cfg_.link_wait_s) + " s";
                store_.set_state(m.id, "failed", why);
                log(m.id, "gave up: " + why + "; requeue to try again");
                waiting_since_.erase(m.id);
                told_waiting_.erase(m.id);
            }
        }
    } else {
        next = store_.next_to_send(now_utc());
    }
    // Newly queued operator traffic gets one turn ahead of machine answers.
    // Keep the ACK before automated traffic and retransmissions, and let a
    // waiting answer go after one operator send even if more traffic is ready.
    bool operator_first = false;
    if (!acks_.empty() && next && !acks_.front().orderwire && !sent_with_ack_waiting_) {
        const auto row = store_.key_row(next->id);
        operator_first = row && row->mode.empty();
    }
    if (!acks_.empty() && !operator_first) {
        Answer a = acks_.front();
        // The airtime point: an ACK is an automatic send, so the table of the
        // message it answers must allow it, and so must the station's own.
        std::string why = a.orderwire ? station_refusal(a.f.dst, "ack") : auto_refusal(a.f.dst, a.world, "ack");
        // An old ACK is not sent (answer_too_late).
        const bool late = answer_too_late(a.at);
        if (late) why = answer_late_why();
        if (!why.empty()) {
            acks_.pop_front();
            sent_with_ack_waiting_ = false;
            log(a.orderwire ? "" : a.f.id, (late ? "ack to " : "not sent to ") + a.f.dst + ": " + why);
            if (!a.orderwire) store_.frame_ack(a.f.id, "refused", why);
            return;
        }
        turn.commit();  // what the ack answers is stored before it leaves
        if (modem_->send(a.raw.empty() ? encode(a.f) : a.raw + "\r\n")) {
            acks_.pop_front();
            sent_with_ack_waiting_ = false;
            answer_service_ = a.world;
            answer_epoch_ = a.machine_epoch;
            answer_at_ = a.at;
            on_air_orderwire_ = a.orderwire;
            on_air_ = a.f;
            on_air_plain_ = !a.raw.empty();
            if (a.orderwire) log("", "orderwire to " + a.f.dst + ": " + a.raw);
            else
                log(a.f.id, (a.raw.empty() ? "sending ack to " : "sending " + a.raw.substr(0, a.raw.find('|')) + " to ") +
                                a.f.dst);
        }
        return;
    }

    if (!next) return;
    // The airtime point: the route function again, with the message's own
    // service and channel, so a book entry changed since it was queued is caught.
    if (Route rt = route_for(next->world.empty() ? std::string("(none)") : next->world, next->dst, next->channel);
        !rt.ok) {
        const std::string why = rt.refusal;
        if (rt.no_table) {
            // Its service has no table (an upgrade before the tables are
            // installed): it waits queued, with the reason, and is never failed for it.
            const std::string wait = "waits: " + rt.refusal.substr(rt.refusal.rfind("refused: ", 0) == 0 ? 9 : 0);
            store_.schedule_retry(next->id, now_utc() + 5, wait);
            if (told_no_table_.insert(next->id).second) log(next->id, wait + "; it goes once the table is there");
            return;
        }
        told_no_table_.erase(next->id);
        store_.set_state(next->id, "failed", why);
        log(next->id, "refused at the air: " + why);
        waiting_since_.erase(next->id);
        told_waiting_.erase(next->id);
        return;
    }
    waiting_since_.erase(next->id);
    if (told_waiting_.erase(next->id)) log(next->id, "link to " + next->dst + " is up");
    Frame f;
    f.type = FrameType::Msg;
    f.id = next->id;
    f.src = next->src;
    f.dst = next->dst;
    f.prec = next->prec;
    f.body = next->body;
    const bool plain = next->link == "plain" || (!is_broadcast(f.dst) && link_format_locked(f.dst) == "plain");
    // An ACP 201 chat line sent plain ends its line, as an orderwire or CP
    // answer does: a receiver cuts these lines (a QSL receipt among them) only
    // at a line end or after a quiet spell, so two with none run into one.
    // ACP 127 ends at NNNN and CP's chat form at its "K DD-HHMMZ": both go as
    // they are.
    bool line = false;
    if (plain && !f.body.empty() && f.body.back() != '\n' && f.body.compare(0, 5, "chat|") != 0) {
        acp201::Chat lc;
        line = acp201::parse(f.body, lc, nullptr);
    }
    const std::string bytes = plain ? (line ? f.body + "\r\n" : f.body) : encode(f);
    if (sis_link()) {
        const uint16_t mtu = gk_->sis()->bound_mtu(next->world, false);
        if (mtu > 0 && bytes.size() > mtu) {
            const std::string why = "too long for one burst: " + std::to_string(bytes.size()) +
                                    " bytes, the station controller takes " + std::to_string(mtu);
            store_.set_state(f.id, "failed", why);
            log(f.id, "refused: " + why);
            return;
        }
    }
    // A burst that is keyed later can still be refused before its question:
    // the history says an attempt started, never that it is on the air.
    const bool later = modem_->keys_later();
    const auto attempt = std::string(later ? "send attempt " : plain ? "sending as plain text, attempt " : "sending, attempt ") +
                         std::to_string(next->attempts + 1) +
                         (later ? (plain ? " as plain text, not keyed yet" : ", not keyed yet") : "") +
                         (next->sends ? " (sent " + std::to_string(next->sends) + " time(s) before)" : "");
    if (cfg_.instant_loopback) {
        // This records the attempt, never completion. Commit before the modem
        // can deliver to a peer. No callback or modem I/O inside the transaction.
        store_.atomic([&] {
            store_.mark_sending(f.id);
            store_.log_event(f.id, attempt);
        });
    } else {
        store_.mark_sending(f.id);
    }
    turn.commit();  // the attempt is stored before the bytes leave
    if (modem_->send(bytes)) {
        sent_with_ack_waiting_ = !acks_.empty();
        on_air_ = f;
        on_air_plain_ = plain;
        if (!cfg_.instant_loopback) log(f.id, attempt);
        else if (log_fn_) log_fn_(f.id + ": " + attempt);
    } else {
        store_.schedule_retry(f.id, now_utc() + 2, "modem would not start the send");
        if (cfg_.instant_loopback) log(f.id, "modem would not start the send");
    }
}

// Coalesce arrivals between scheduler passes. Only loop() calls tick for a
// wakeup, so the same lock, precedence, EMCON and gap checks still apply.
void Core::wake_loopback_locked() {
    if (!cfg_.instant_loopback) return;
    dispatch_pending_ = true;
    dispatch_cv_.notify_one();
}

void Core::loop() {
    while (running_) {
        guarded("tick", [this] { tick(); });
        constexpr auto interval = std::chrono::milliseconds(100);
        if (!cfg_.instant_loopback) {
            std::this_thread::sleep_for(interval);
            continue;
        }
        // Keep a bounded idle wait for timed retries and housekeeping.
        std::unique_lock<std::mutex> lock(mu_);
        dispatch_cv_.wait_for(lock, interval, [this] { return !running_ || dispatch_pending_; });
        dispatch_pending_ = false;
    }
}

void Core::handle_tx_done(bool ok, const std::string& err) {
    StoreTurn g(*this, Turn::traffic);
    if (!on_air_) return;
    Frame f = *on_air_;
    const bool plain = on_air_plain_;
    on_air_.reset();
    wake_loopback_locked();  // drain work queued while the modem was busy
    on_air_plain_ = false;
    last_air_ = std::chrono::steady_clock::now();
    const std::string burst = ok ? written_burst_ : std::string();
    written_burst_.clear();

    if (f.type == FrameType::Ack) {
        const bool ow = on_air_orderwire_;
        if (!ok) log(ow ? "" : f.id, (ow ? "orderwire to " : "ack to ") + f.dst + " failed: " + err);
        if (!ow) {
            if (!ok) store_.frame_ack(f.id, "failed", err.empty() ? "the modem gave no reason" : err);
            else if (burst.empty()) store_.frame_ack(f.id, "sent", "");
            else store_.frame_ack(f.id, "pending", "written to the outbox as " + burst + "; not keyed yet");
        }
        if (ok && !burst.empty()) {
            // Written to the outbox, not on the air: the controller keys it under
            // standing machine (key_answers), on the channel the radio is on.
            // A later grant cannot authorize accumulated transport receipts.
            if (!ow && gk_ && (!answer_epoch_ || gk_->machine_epoch(answer_service_) != answer_epoch_)) {
                store_.frame_ack(f.id, "refused", "no matching machine grant at reception");
                log(f.id, "receipt discarded: no matching machine grant at reception");
                modem_->drop_burst(burst);
                return;
            }
            AnswerBurst a;
            a.about = ow ? std::string() : f.id;
            a.what = (ow ? "orderwire to " : "ack to ") + f.dst;
            a.dst = f.dst;
            a.world = answer_service_;
            a.machine_epoch = answer_epoch_;
            a.at = answer_at_;
            a.channel = sis_link() ? std::string() : radio_label_locked();  // the controller chooses it
            answer_bursts_[burst] = a;
            log(a.about, a.what + " written to the outbox as " + burst +
                             "; not on the air until gale-key keys it (under standing machine)");
        }
        return;
    }
    if (ok) {
        auto now_m = store_.get(f.id);
        if (now_m && now_m->state == "acked") {
            log(f.id, "sent again, but it was acked meanwhile");
            return;
        }
        if (now_m && now_m->state == "cancelled") return;
        if (!burst.empty()) {
            // The write-back: a file in the outbox is not on the air. It is
            // sent only when its result file says it was keyed
            // (handle_key_result). Its channel is the operator's pick, else
            // the one the controller reports the radio on (docs/api.md, "A
            // send's channel"); the route function checks it before it is
            // handed down.
            // A net call-up keeps its required channel through write-back.
            // Other SIS sends have no channel until the controller chooses it.
            const std::string ch = now_m && !now_m->channel.empty()
                ? now_m->channel : sis_link() ? std::string() : radio_label_locked();
            store_.mark_written(f.id, burst, ch);
            log(f.id, "written to the outbox as " + burst + "; not on the air until the controller keys it");
            return;
        }
        // Only our own frames and CP's chat form are answered on the air.
        const bool cp_chat = plain && f.body.compare(0, 5, "chat|") == 0;
        const bool awaits = !is_broadcast(f.dst) && cfg_.send_acks && (!plain || cp_chat);
        const auto deadline = awaits && cfg_.ack_timeout_s > 0 ? now_utc() + cfg_.ack_timeout_s : 0;
        const std::string event = is_broadcast(f.dst) ? "sent to all stations, no ack expected"
            : plain && !cp_chat ? "sent as plain text; this link has no ack on the air"
            : awaits ? "sent, waiting for ack" : "sent";
        if (cfg_.instant_loopback) {
            store_.atomic([&] {
                store_.mark_sent(f.id, deadline);
                record_event(f.id, event);
            });
            if (log_fn_) log_fn_(f.id + ": " + event);
        } else {
            store_.mark_sent(f.id, deadline);
            log(f.id, event);
        }
        return;
    }
    auto m = store_.get(f.id);
    int attempts = m ? m->attempts : cfg_.max_attempts;
    if (attempts >= cfg_.max_attempts) {
        store_.set_state(f.id, "failed", err);
        log(f.id, "failed after " + std::to_string(attempts) + " attempts: " + err);
    } else {
        int delay = cfg_.retry_delay_s << (attempts - 1);
        store_.schedule_retry(f.id, now_utc() + delay, err);
        log(f.id, "send failed (" + err + "), retry in " + std::to_string(delay) + " s");
    }
}
