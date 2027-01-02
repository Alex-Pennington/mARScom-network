void Core::set_gale_key(std::shared_ptr<GaleKey> g) {
    gk_ = std::move(g);
    if (!gk_) return;
    gk_->set_shown(shown_service);
    gk_->set_standing_check([this](const std::string& mode, const std::string& service) -> std::string {
        std::shared_ptr<const Services> s = std::atomic_load(&services_);
        const Service* sv = s ? s->find(service) : nullptr;
        if (!sv) return no_table(service);
        if (!sv->allows(mode)) return "its table allows no automatic mode " + mode;
        if (!service_on(service)) return "the " + shown_service(service) + " service is off on this station";
        return "";
    });
    gk_->set_log([this](const std::string& id, const std::string& text) {
        std::lock_guard<std::mutex> lk(mu_);
        log(id, text);
    });
    // A y dialog dropped without its y: its undo runs under mu_, later
    // (y_unanswered, or the loop's tick). Never mu_ here (gale_key.h).
    gk_->set_unanswered([this](const KeyItem& it, const std::string& why) {
        std::lock_guard<std::mutex> lk(y_mu_);
        y_gone_.emplace_back(it.msg_id, why);
    });
    // No tuner sequence here: the controller tells the tuner daemon the
    // channel as part of its own sequence (docs/api.md, Keying).
    // link = controller: the SIS answer is the result (docs/api.md, Transmit).
    gk_->set_sis_result([this](const std::string& burst, SisOutcome outcome, const std::string& why) {
        if (outcome == SisOutcome::unknown) handle_key_unknown(burst, why);
        else handle_key_result(burst, outcome == SisOutcome::keyed || outcome == SisOutcome::delivered,
                               why, "the station controller",
                               outcome == SisOutcome::delivered, outcome == SisOutcome::undelivered);
    });
    // link = controller: received traffic comes up as S_UNIDATA_INDICATION
    // (docs/api.md, Keying), from the link's thread with no lock held.
    gk_->set_sis_rx([this](const SisIndication& in) { sis_in(in); });
    // How each indication was heard, from the controller's status.heard, on
    // GaleKey's thread with none of its locks held (docs/api.md, "reception").
    gk_->set_sis_heard([this](const std::string& service, const std::string& sha256, const Reception& r) {
        guarded("reception", [&] {
            StoreTurn g(*this, Turn::traffic);
            put_reception(sha256, r,
                          r.report == "controller" ? "from the station controller's status for " + shown_service(service)
                                                   : "no report from the station controller for " + shown_service(service));
            // It answered and named no such burst (a 5066 node's traffic): no check will come.
            if (r.report == "none" && r.why == heard_none_why(service)) {
                put_check(sha256, BurstCheck{"none", kCheckNotNamed, -1, -1});
                gk_->check_forget(sha256);
            }
        });
    });
    // The content check of a live burst, which ends after the burst is in the in box.
    gk_->set_sis_check([this](const std::string& sha256, const BurstCheck& c) {
        guarded("check", [&] {
            StoreTurn g(*this, Turn::traffic);
            put_check(sha256, c);
        });
    });
    // Rows still waiting from before this start.
    for (auto& c : store_.checks_in("waiting"))
        gk_->check_wait(c.sha256, static_cast<double>(std::max<int64_t>(0, now_utc() - c.at)));
}

bool Core::key_checks(const Store::KeyRow& r, std::string* error, const std::string* channel) {
    auto fail = [&](const std::string& why) {
        if (error) *error = why;
        return false;
    };
    if (r.state != "written" || r.burst.empty())
        return fail(r.id + " is " + r.state + ", not a burst written to the outbox waiting for its key");
    const bool sis = sis_link();
    if (r.asked)
        return fail("the controller already has " + r.burst + (sis ? "; its SIS answer decides" : "; its BURST.key.json decides"));
    const std::string& ch = channel ? *channel : r.channel;
    if (!sis && r.channel.empty())
        return fail(r.burst + " has no channel (none picked, and the controller reported none when it was "
                              "written): never handed down; requeue it once one is set");
    if (!r.mode.empty()) {
        // An automatic send: its service's table must allow the mode.
        if (std::string why = auto_refusal(r.dst, r.world, r.mode); !why.empty())
            return fail("not keyed to " + r.dst + ": " + why);
    }
    // The route function: the burst's, the message's, the destination's and
    // the channel's services are one.
    if (Route rt = route_for(r.world.empty() ? std::string("(none)") : r.world, r.dst, ch); !rt.ok)
        return fail("not keyed: " + rt.refusal);
    if (emcon_.on()) return fail("EMCON is on: nothing is handed to the controller until it is off");
    return true;
}

bool Core::key_item(const std::string& msg_id, const std::string& burst, KeyItem& it, std::string* error) {
    std::lock_guard<std::mutex> g(mu_);
    std::optional<std::string> id = msg_id.empty() ? store_.id_by_burst(burst) : std::optional<std::string>(msg_id);
    auto r = id ? store_.key_row(*id) : std::nullopt;
    if (!r) {
        if (error)
            *error = msg_id.empty() ? (burst.empty() ? std::string("name a msg_id or a burst: a prepare is only for a "
                                                                   "burst already written to the outbox")
                                                     : burst + " is no burst of a message of ours: never handed down")
                                    : "no outgoing message " + msg_id;
        return false;
    }
    if (!burst.empty() && r->burst != burst) {
        if (error) *error = burst + " is not " + r->id + "'s burst now";
        return false;
    }
    if (!key_checks(*r, error)) return false;
    it = KeyItem{r->id, r->burst, r->world, r->channel, r->dst, false, r->payload_mode, r->transport};
    if (sis_link()) it.required_channel = r->channel;
    if (const Services* sv = services())
        if (const Service* t = sv->find(r->world)) it.station_id = t->station_id;
    return true;
}

bool Core::claim_key(const KeyItem& it, std::string* error, const std::function<bool(std::string*)>& take) {
    // One try, and it keys only what is committed: a y that finds the store
    // busy waits and tries again (key_confirm), with mu_ let go.
    StoreTurn g(*this, Turn::once);
    if (!g) {
        if (error) *error = kKeyStoreBusy;
        return false;
    }
    auto r = store_.key_row(it.msg_id);
    if (!r) {
        if (error) *error = "no outgoing message " + it.msg_id;
        return false;
    }
    // The y's channel is the controller's current choice; a net call-up can require a match.
    const bool sis = sis_link();
    if (sis && !r->channel.empty() && it.channel != r->channel) {
        if (error) *error = "not keyed: this message requires channel " + r->channel;
        return false;
    }
    if (r->burst != it.burst || (!sis && r->channel != it.channel) || r->world != it.service) {
        if (error) *error = it.msg_id + "'s burst changed since the y dialog opened: open it again";
        return false;
    }
    if (!key_checks(*r, error, sis ? &it.channel : nullptr)) return false;
    if (before_take_) before_take_();
    // The y is taken inside the turn: an EMCON, n or newer question that came
    // after the caller's last look claims nothing.
    if (take && !take(error)) return false;
    if (!store_.claim_key(it.msg_id, it.burst)) {
        if (error) *error = "the controller already has " + it.burst;
        return false;
    }
    try {
        g.commit();
    } catch (const std::exception& e) {
        if (error) *error = std::string("not keyed: ") + e.what();
        return false;
    }
    handed_at_[it.msg_id] = std::chrono::steady_clock::now();
    return true;
}

void Core::unclaim_key(const KeyItem& it) {
    StoreTurn g(*this, Turn::traffic);
    store_.unclaim_key(it.msg_id, it.burst);
}

void Core::undo_on_n(const std::string& out_id, const std::string& qsl_of, int64_t qsl_at) {
    if (out_id.empty()) return;
    StoreTurn g(*this, Turn::operate);
    YUndo u;
    u.qsl_of = qsl_of;
    u.qsl_at = qsl_at;
    y_undo_[out_id] = u;
}

void Core::y_unanswered() {
    StoreTurn g(*this, Turn::once);
    if (g) undo_unanswered();  // else the loop does it
}

// Caller holds mu_.
void Core::undo_unanswered() {
    std::vector<std::pair<std::string, std::string>> gone;
    {
        std::lock_guard<std::mutex> lk(y_mu_);
        gone.swap(y_gone_);
    }
    for (auto& [id, why] : gone) {
        auto u = y_undo_.find(id);
        if (u == y_undo_.end()) continue;
        const YUndo x = u->second;
        y_undo_.erase(u);
        // Only while no y has handed it down: written and not asked, or queued again.
        auto m = store_.get(id);
        auto r = store_.key_row(id);
        if (!m || !(m->state == "queued" || (m->state == "written" && r && !r->asked))) continue;
        if (!x.qsl_of.empty()) {
            store_.set_state(id, "cancelled", "cancelled: " + why);
            log(id, "QSL receipt cancelled: " + why + " (was " + m->state + ")");
            bool cleared = false;
            if (x.qsl_at != 0) {
                try {
                    cleared = store_.clear_qsl(x.qsl_of, x.qsl_at);
                } catch (const std::exception& e) {
                    log(x.qsl_of, std::string("QSL mark not cleared: ") + e.what());
                }
            }
            if (cleared) log(x.qsl_of, "QSL mark cleared: " + why + " to the receipt " + id);
        } else if (x.held) {
            store_.set_state(id, "held", "held again: " + why);
            log(id, "held again: " + why + " (it was released or requeued from held; was " + m->state + ")");
        }
    }
}

void Core::set_key_mode(const std::string& msg_id, const std::string& mode) {
    // ALE control grants cover the controller's frames only.
    if (!core_standing_mode(mode) || mode == "ale" || mode == "ale_follow_on") return;
    StoreTurn g(*this, Turn::operate);
    store_.set_key_mode(msg_id, mode);
}

void Core::standing_off(const std::string& mode, const std::string& why) {
    if (gk_) gk_->revoke(mode, why);
}

size_t Core::answer_bursts() {
    std::lock_guard<std::mutex> g(mu_);
    return answer_bursts_.size();
}

double Core::answer_now() {
    if (gk_) return gk_->now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool Core::answer_too_late(double at) {
    return at != 0 && cfg_.ack_timeout_s > 0 && answer_now() - at > cfg_.ack_timeout_s;
}

std::string Core::answer_late_why() const {
    return "the ACK waited longer than " + std::to_string(cfg_.ack_timeout_s) + " s (ack-timeout): not sent";
}

// Caller holds mu_. ACK and orderwire bursts: keyed under standing machine
// only, MARS only, on the channel they were written on (ask 40).
void Core::key_answers(bool machine_on) {
    const auto now = std::chrono::steady_clock::now();
    for (auto it = answer_bursts_.begin(); it != answer_bursts_.end();) {
        const std::string burst = it->first;
        AnswerBurst& a = it->second;
        if (a.queued || a.asked) {
            ++it;
            continue;
        }
        std::string why = auto_refusal(a.dst, a.world, "machine");
        if (a.machine_epoch && gk_->machine_epoch(a.world) != a.machine_epoch)
            why = "receipt belongs to an expired machine grant";
        if (why.empty() && a.channel.empty() && !sis_link())
            why = "the controller reported no channel when it was written: never handed down";
        if (why.empty())
            if (Route rt = route_for(a.world, a.dst, a.channel); !rt.ok) why = rt.refusal;
        const bool late = answer_too_late(a.at);
        if (late) why = answer_late_why();
        if (!why.empty()) {
            // Never to be keyed: said once, and not held any longer.
            log(a.about, a.what + " (" + burst + (late ? "): " : ") not handed to the controller: ") + why);
            store_.frame_ack(a.about, "refused", why);
            key_told_.erase(burst);
            it = answer_bursts_.erase(it);
            if (late) modem_->drop_burst(burst);
            continue;
        }
        ++it;
        if (!machine_on || now < a.retry) continue;
        // Bind operator orderwires to the active service grant when selected.
        const auto epoch = gk_->machine_epoch(a.world);
        if (!epoch || (a.machine_epoch && a.machine_epoch != epoch)) continue;
        a.queued = true;
        KeyItem item{a.about, burst, a.world, a.channel, a.dst, false, {}, {}, {}, epoch};
        // The controller gets only the time that is left as the send's TTL.
        if (a.at != 0 && cfg_.ack_timeout_s > 0) item.expires_at = a.at + cfg_.ack_timeout_s;
        gk_->key_standing(
            item, "machine",
            [this](const KeyItem& it) {
                StoreTurn g(*this, Turn::once);
                if (!g) {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (auto x = answer_bursts_.find(it.burst); x != answer_bursts_.end()) x->second.queued = false;
                    return false;  // the loop offers it again
                }
                auto x = answer_bursts_.find(it.burst);
                if (x == answer_bursts_.end()) return false;
                x->second.queued = false;
                if (emcon_.on() || x->second.asked || !auto_refusal(x->second.dst, x->second.world, "machine").empty())
                    return false;
                if (it.machine_epoch && gk_->machine_epoch(it.service) != it.machine_epoch) return false;
                if (answer_too_late(x->second.at)) return false;  // the loop discards it
                // The route function again, as it goes.
                if (!route_for(x->second.world, x->second.dst, x->second.channel).ok) return false;
                x->second.asked = true;
                return true;
            },
            [this](const KeyItem& it, const GaleKeyReply& rep) {
                if (rep.reached && (!rep.answered || rep.accepted)) return;  // its result file decides
                StoreTurn g(*this, Turn::traffic);
                auto x = answer_bursts_.find(it.burst);
                if (x == answer_bursts_.end()) return;
                if (rep.answered) {
                    // Refused at the controller: no result file comes. Logged once, not tried again.
                    log(x->second.about, x->second.what + " (" + it.burst + ") not accepted by the controller: " +
                                             no_frequency(rep.reason));
                    store_.frame_ack(x->second.about, "refused",
                                     "not accepted by the controller: " + no_frequency(rep.reason));
                    answer_bursts_.erase(x);
                    modem_->drop_burst(it.burst);  // final: its file is done with
                    return;
                }
                x->second.asked = false;
                x->second.retry = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            });
    }
}

void Core::key_automatic() {
    if (!gk_) return;
    gk_->held();  // y dialogs past gale-key's 120 s are dropped here, even if never touched again
    if (emcon_.on()) return;
    const std::vector<std::string> on = gk_->standing();
    key_answers(std::find(on.begin(), on.end(), "machine") != on.end());
    if (on.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    for (auto& r : store_.written_automatic(16)) {
        if (std::find(on.begin(), on.end(), r.mode) == on.end() || key_queued_.count(r.id)) continue;
        if (auto t = key_retry_.find(r.id); t != key_retry_.end()) {
            if (now < t->second) continue;
            key_retry_.erase(t);
        }
        std::string why;
        if (!key_checks(r, &why)) {
            if (key_told_.insert(r.burst).second) log(r.id, "not handed to the controller: " + why);
            continue;
        }
        key_queued_.insert(r.id);
        gk_->key_standing(
            KeyItem{r.id, r.burst, r.world, r.channel, r.dst, false, r.payload_mode, r.transport}, r.mode,
            [this, mode = r.mode](const KeyItem& it) {
                StoreTurn g(*this, Turn::once);
                if (!g) {
                    std::lock_guard<std::mutex> lk(mu_);
                    key_queued_.erase(it.msg_id);
                    return false;  // the loop offers it again
                }
                key_queued_.erase(it.msg_id);
                auto row = store_.key_row(it.msg_id);
                std::string why;
                // Still that mode's: an operator's requeue or release made it his own.
                if (!row || row->burst != it.burst || row->mode != mode || !key_checks(*row, &why)) return false;
                if (!store_.claim_key(it.msg_id, it.burst)) return false;
                if (!guarded("claim", [&] { g.commit(); })) return false;  // committed, then keyed
                handed_at_[it.msg_id] = std::chrono::steady_clock::now();
                return true;
            },
            [this](const KeyItem& it, const GaleKeyReply& rep) {
                if (rep.reached && (!rep.answered || rep.accepted)) return;  // its result file decides
                StoreTurn g(*this, Turn::traffic);
                if (rep.answered) {
                    // Refused at the controller: no result file comes, so the refusal decides.
                    auto row = store_.key_row(it.msg_id);
                    if (!row || row->state != "written" || row->burst != it.burst) return;
                    const std::string why = "not accepted by the controller: " +
                                            no_frequency(rep.reason.empty() ? "no reason given" : rep.reason);
                    store_.set_state(it.msg_id, "failed", why);
                    log(it.msg_id, it.burst + " " + why + "; failed (requeue to try again)");
                    modem_->drop_burst(it.burst);  // final: a requeue writes a new one
                    return;
                }
                store_.unclaim_key(it.msg_id, it.burst);
                key_retry_[it.msg_id] = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            });
    }
}

void Core::no_grant_for(const std::string& service, const std::string& why) {
    // station-controller.md, part 3: "With none granted, the message is
    // rejected: \"no standing grant for service S\"". Its gate is per service.
    // The controller words the service as its table shows it, or by the id.
    if (!sis_link() || service.empty() || (why.rfind("no standing grant for service " + service, 0) != 0 &&
                                           why.rfind("no standing grant for service " + shown_service(service), 0) != 0))
        return;
    for (auto& mode : gk_->forget_service(service))
        log("", "standing " + mode + " OFF: the station controller holds no grant for service " + shown_service(service) +
                    " any more; the operator's y turns it on again");
}

namespace {
// The words in front of the controller's reason for a frame that did not go out
// whole. "not keyed" is said only where nothing went on the air. Neither the SIS
// answer nor BURST.key.json has a field for a cut, so the start of the reason
// tells it: gale-key writes "cut: <cause>" ("keyed, then cut short: " before it
// in BURST.key.json), a radio head "cut on the air: <cause>". A part of such a
// frame, or all of it, went out. The controller's 5066 link says "not delivered: <why>"
// (arq_ctl.py reject_text): the far node did not confirm, and only its own two
// sentences say whether this station transmitted.
std::string unsent_words(const std::string& why, bool undelivered) {
    const auto has = [&](const char* s) { return why.find(s) != std::string::npos; };
    const auto starts = [&](const char* s) { return why.rfind(s, 0) == 0; };
    if (starts("not delivered: ")) {
        if (starts("not delivered: this station did not transmit: ")) return "not keyed";
        if (starts("not delivered: this station has no confirmed transmission: ")) return "may have gone out";
        return "ARQ delivery failed";
    }
    if (starts("cut on the air: ") || starts("cut: ") || starts("keyed, then cut short: ")) return "stopped on the air";
    // No proof either way: a radio head says so, and gale-key after a restart mid-key.
    if (has("may have gone out") || has("may have partly transmitted")) return "may have gone out";
    if (starts("keyed, then: ")) return "keyed with a fault";
    return undelivered ? "ARQ delivery failed" : "not keyed";
}
}  // namespace

void Core::handle_key_result(const std::string& burst, bool keyed, const std::string& why, const std::string& by,
                             bool delivered, bool undelivered) {
    StoreTurn g(*this, Turn::traffic);
    auto id = store_.id_by_burst(burst);
    auto m = id ? store_.get(*id) : std::nullopt;
    // A result, keyed or refused, is final for this burst: the core's outbox
    // file (BURST.frame, or BURST.wav on link = burst) is removed, as nothing
    // else does. A requeue writes a new one. Only a burst the core knows of.
    struct Drop {
        ModemDriver* modem;
        std::string burst;
        bool known;
        ~Drop() {
            if (known) modem->drop_burst(burst);
        }
    } drop{modem_.get(), burst, m.has_value() || answer_bursts_.count(burst) > 0};
    // From the station controller a keyed result's why names the channel it keyed on.
    const bool sis = by != "gale-key";
    const std::string kd = "keyed by " + by + (sis && keyed && !why.empty() ? " on " + why : std::string());
    const std::string failure = unsent_words(why, undelivered);
    const std::string said = keyed ? kd : failure + " by " + by + ": " + (why.empty() ? "no reason given" : why);
    // Count reported keys for usage statistics regardless of message state.
    if (keyed) {
        auto a = answer_bursts_.find(burst);
        store_.add_keyed(Store::Keyed{burst, m ? m->id : std::string(),
                                      m ? m->world : a != answer_bursts_.end() ? a->second.world : std::string(),
                                      now_utc()});
    }
    if (auto a = answer_bursts_.find(burst); a != answer_bursts_.end() && !m) {
        // An ACK or orderwire: its result is logged only.
        log(a->second.about, a->second.what + " (" + burst + ") " + said);
        store_.frame_ack(a->second.about, keyed ? "sent" : "refused", keyed ? std::string() : said);
        if (!keyed) no_grant_for(a->second.world, why);
        key_told_.erase(burst);
        answer_bursts_.erase(a);
        return;
    }
    if (!m) {
        log("", burst + " " + said + " (an ack, an orderwire or traffic no longer held)");
        return;
    }
    y_undo_.erase(m->id);  // its result is in: no y of it is answered n now
    // Cancelled while the controller had it (no result came in time), and its
    // result comes now.
    if (m->state == "cancelled") {
        // The note that its result was unknown is no longer true.
        std::string note = m->last_error;
        const std::string unknown_note = std::string("; ") + kSisResultUnknown;
        if (auto at = note.find(unknown_note); at != std::string::npos) note.erase(at, unknown_note.size());
        // Keyed after all: it was transmitted, and the state says so. Nothing
        // more is sent: no acknowledgement is waited for.
        if (keyed) {
            if (note != m->last_error) store_.set_state(m->id, "cancelled", note);
            store_.mark_sent(m->id, 0, delivered);
            log(m->id, burst + " " + kd + ": it was transmitted before the cancel could apply, so it is shown as sent");
            return;
        }
        // A failure that can have gone on the air: the message says so. It
        // stays cancelled, so nothing sends it again.
        if (failure != "not keyed") {
            const std::string words = "; " + failure + ": " + (why.empty() ? by + " gave no reason" : why);
            if (note.find(words) == std::string::npos) note += words;
        }
        if (note != m->last_error) store_.set_state(m->id, "cancelled", note);
        log(m->id, burst + " " + said + " (it stays cancelled)");
        return;
    }
    // A message failed as "result unknown" is still this burst's, and its
    // result was never known: an answer that comes late for it decides it.
    const bool unknown = m->state == "failed" && m->last_error == kSisResultUnknown;
    if (m->state != "written" && !(delivered && m->state == "acked") && !unknown) {
        log(m->id, burst + " " + said + " (it is " + m->state + " now, so nothing changes)");
        return;
    }
    if (unknown) store_.set_state(m->id, "written", "");
    if (!keyed) {
        // gale-key revokes grants itself (e.g. EMCON). A burst keyed
        // under a grant it no longer holds comes back refused with its wording,
        // and that mode goes off here too, so the next bursts wait for the y.
        if (auto row = store_.key_row(m->id); row && !row->mode.empty() && gk_ &&
                                               why.rfind("no standing grant for " + row->mode, 0) == 0) {
            gk_->forget(row->mode);
            log("", "standing " + row->mode +
                        " OFF: gale-key holds no grant for it any more; the operator's y turns it on again");
        }
        no_grant_for(m->world, why);
        store_.set_state(m->id, "failed", failure + ": " + (why.empty() ? by + " gave no reason" : why));
        log(m->id, burst + " " + said + "; failed (requeue to try again)");
        return;
    }
    const bool plain = m->link == "plain" || (!is_broadcast(m->dst) && link_format_locked(m->dst) == "plain");
    const bool cp_chat = plain && m->body.compare(0, 5, "chat|") == 0;
    const bool awaits = !delivered && !is_broadcast(m->dst) && cfg_.send_acks && (!plain || cp_chat);
    // Acked before this result: the ACK counted the send (receive.inc).
    if (m->state == "acked") store_.set_state(m->id, "delivered", "");
    else store_.mark_sent(m->id, awaits && cfg_.ack_timeout_s > 0 ? now_utc() + cfg_.ack_timeout_s : 0, delivered);
    // The Transport ack clock (QSL, resend) starts here, at the key's result.
    if (delivered) log(m->id, burst + " delivered by 5066 ARQ");
    else if (is_broadcast(m->dst)) log(m->id, burst + " " + kd + ": sent to all stations, no ack expected");
    else if (plain && !cp_chat) log(m->id, burst + " " + kd + ": sent as plain text; this link has no ack on the air");
    else log(m->id, burst + " " + kd + (awaits ? ": sent, waiting for ack" : ": sent"));
}

void Core::handle_key_unknown(const std::string& burst, const std::string& why) {
    StoreTurn g(*this, Turn::traffic);
    auto id = store_.id_by_burst(burst);
    auto m = id ? store_.get(*id) : std::nullopt;
    const std::string said = "the station controller does not say whether it was keyed";
    if (auto a = answer_bursts_.find(burst); a != answer_bursts_.end() && !m) {
        // An ACK or orderwire: logged only, as its result would be.
        log(a->second.about, a->second.what + " (" + burst + "): " + said);
        store_.frame_ack(a->second.about, "failed", said);
        key_told_.erase(burst);
        answer_bursts_.erase(a);
        return;
    }
    if (!m) {
        log("", burst + ": " + said + " (an ack, an orderwire or traffic no longer held)");
        return;
    }
    // Cancelled while the controller had it: it stays cancelled, as a failed
    // message is one the core may send again by itself (the BBS calls the
    // rule's next address). The reason says it may have been transmitted.
    if (m->state == "cancelled") {
        if (m->last_error.find(why) == std::string::npos)
            store_.set_state(m->id, "cancelled", m->last_error.empty() ? why : m->last_error + "; " + why);
        log(m->id, burst + ": " + said + "; it stays cancelled: " + why);
        return;
    }
    if (m->state != "written") {
        log(m->id, burst + ": " + said + " (it is " + m->state + " now, so nothing changes)");
        return;
    }
    // Not "not keyed": it may be on the air already. The operator reads the
    // log (the controller's, and the far station's answer) before a requeue.
    store_.set_state(m->id, "failed", why);
    log(m->id, burst + ": " + said + "; failed: " + why);
}
