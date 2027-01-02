void Core::sis_in(const SisIndication& in) {
    // As GreybeardModem::handle_listing gives a capture's burst: the decode,
    // then its bytes. Its source is the live stream, not a capture's file, and
    // its service is the socket's (never a dial). The indication names no
    // channel, so it gives no label.
    ModemDecode d;
    d.bytes = in.data;
    d.source = "SIS sis-" + in.service + ".sock SAP " + std::to_string(in.sap);
    d.sha256 = sha256_hex(in.data);
    d.service = in.service;
    d.live = true;  // its reception report comes from the controller's status (GaleKey::set_sis_heard)
    if (in.src != 0) d.sender = s5066::format_address(in.src);  // 0: the controller names no node
    guarded("decode", [&] { decode_in(d); });
    // Kept in the decode row's events, one line per indication: the same bytes
    // can come again from another node. Provenance only; nothing acts on it.
    if (!d.sender.empty())
        guarded("sender", [&] {
            StoreTurn g(*this, Turn::traffic);
            const std::string id = "DEC-" + d.sha256.substr(0, 12);
            if (store_.exists(id)) log(id, "sender: 5066 node " + d.sender + ", over SIS");
        });
    // A complete MELPe container is speech, not a stream of message frames.
    if (melpe_clip_rate(d.bytes).empty())
        guarded("receive", [&] { handle_rx(d.bytes, true); });
}

// Takes the piece and returns true when it only adds to a frame that is not all
// in yet: then nothing is stored, sent or told for it. Otherwise nothing is
// touched. Caller holds mu_.
bool Core::rx_quiet_piece(const std::string& bytes) {
    const auto self = std::this_thread::get_id();
    if (pending_sha_.count(self)) return false;  // a decode's bytes are a whole burst
    FrameParser look = parser_;
    if (!look.feed(bytes).empty() || !look.take_garbled().empty() || !look.take_loose().empty() ||
        look.dropped() != parser_.dropped())
        return false;
    const auto late = pending_late_.find(self);
    const auto service = pending_service_.find(self);
    const std::string svc = service != pending_service_.end() ? service->second : cfg_.rx_service;
    const bool passive = sis_link();
    if (!loose_.empty() && (loose_service_ != svc || loose_passive_ != passive)) return false;
    if (!bytes.empty() && !passive && !(late != pending_late_.end() && late->second))
        last_air_ = std::chrono::steady_clock::now();
    parser_ = std::move(look);
    if (late != pending_late_.end()) pending_late_.erase(late);
    if (service != pending_service_.end()) pending_service_.erase(service);
    loose_passive_ = passive;
    rx_service_ = loose_service_ = svc;
    rx_sha_.clear();
    loose_sha_.clear();
    rx_at_ = loose_at_ = answer_now();
    return true;
}

void Core::handle_rx(const std::string& bytes, bool from_sis) {
    raw_rx(bytes);
    // An instant loopback port feeds seven-byte fragments. Buffer incomplete
    // frames without contending with the sender's durable completion record.
    // Keep ordered delivery and the original parser for timed or radio input.
    const bool streaming = cfg_.instant_loopback && cfg_.tx_gap_s == 0;
    std::unique_lock<std::mutex> stream(pair_stream_mu_, std::defer_lock);
    std::vector<Frame> frames, damaged;
    std::string outside;
    if (streaming) {
        stream.lock();
        const auto dropped = pair_parser_.dropped();
        frames = pair_parser_.feed(bytes);
        damaged = pair_parser_.take_garbled();
        outside = pair_parser_.take_loose();
        if (frames.empty() && damaged.empty() && outside.empty() && pair_parser_.dropped() == dropped)
            return;
    }
    // Destroyed after the lock guard, including on a later callback failure.
    // Keep each condition alive if a reader times out during the handoff.
    struct Notify {
        std::vector<std::shared_ptr<Arrival>> pending;
        ~Notify() {
            for (auto& a : pending) a->ready.notify_all();
        }
    } notify;
    // A link that gives bytes in pieces mostly completes nothing with one: there
    // is nothing to store, so mu_ is enough and no turn is taken. The look is on
    // a copy of the parser; a piece that completes something is left as it was
    // and read again in the turn.
    if (!streaming && !from_sis) {
        std::lock_guard<std::mutex> look(mu_);
        if (rx_quiet_piece(bytes)) return;
    }
    StoreTurn g(*this, Turn::traffic);
    // The air heard now restarts the gap; a late decode's bytes do not (kLateDecodeS).
    bool late = false;
    if (auto p = pending_late_.find(std::this_thread::get_id()); p != pending_late_.end()) {
        late = p->second;
        pending_late_.erase(p);
    }
    double age = 0;
    if (auto p = pending_age_.find(std::this_thread::get_id()); p != pending_age_.end()) {
        age = p->second;
        pending_age_.erase(p);
    }
    // These bytes' service: their decode's (given on this thread), else the link's.
    std::string svc = cfg_.rx_service;
    if (auto p = pending_service_.find(std::this_thread::get_id()); p != pending_service_.end()) {
        svc = p->second;
        pending_service_.erase(p);
    }
    std::string sha;  // the decode's, for the rows these bytes make (reception)
    if (auto p = pending_sha_.find(std::this_thread::get_id()); p != pending_sha_.end()) {
        sha = p->second;
        pending_sha_.erase(p);
    }
    // In controller mode SIS owns live responses. A scanner can recover
    // traffic before or after that indication, or after a restart. Keep the
    // message and its reception evidence but never turn a replay into a new
    // on-air event. In particular, a payload hash cannot distinguish a real
    // retransmission on SIS from a second copy of the same scanner verdict.
    const bool passive = !from_sis && sis_link();
    if (!bytes.empty() && !late && !passive) last_air_ = std::chrono::steady_clock::now();
    // Never concatenate held text across services or response authorities.
    if (!loose_.empty() && (loose_service_ != svc || loose_passive_ != passive)) {
        rx_service_ = loose_service_;
        rx_sha_ = loose_sha_;
        rx_at_ = loose_at_;
        flush_loose();
    }
    loose_passive_ = passive;
    rx_service_ = loose_service_ = svc;
    rx_sha_ = loose_sha_ = sha;
    rx_at_ = loose_at_ = answer_now() - age;
    // A whole decode begins a new burst. An earlier incremental transfer
    // may have stopped mid-frame and must not consume any of this burst.
    if (!sha.empty())
        if (size_t n = parser_.cut_short())
            log("DEC-" + sha.substr(0, 12), "new burst: discarded " + std::to_string(n) +
                                                " incomplete bytes from the preceding transfer");
    if (streaming)
        pair_drops_ = pair_parser_.dropped();
    else
        frames = parser_.feed(bytes);
    // A decode's bytes (a sha256 came with them) are one whole burst: a frame
    // still short at its end never gets the rest, so it is dropped here and
    // the next decode starts clean. Bytes a link gives in pieces (no decode)
    // keep the frame waiting for its next piece.
    if (!sha.empty())
        if (size_t n = parser_.cut_short())
            log("DEC-" + sha.substr(0, 12), "the burst ended inside a PNA1 frame: its last " + std::to_string(n) +
                                                " bytes dropped, not carried into the next decode");
    if (!streaming) damaged = parser_.take_garbled();
    // One burst can contain loose text and several frames from the
    // same peer. Process all ACKs and receipts before a hearing can
    // requeue an unacknowledged send and reset its completed-send count.
    Hearings hearings;
    for (const Frame& f : damaged) {
        // The header checked, the body didn't: keep what came, ack nothing,
        // so the sender's ack timer sends it again.
        if (!is_own_address(f.dst) && !is_broadcast(f.dst)) continue;
        if (!passive) hearings.peers.push_back(f.src);
        if (store_.exists(f.id)) continue;
        const std::string gid = f.id + "-G" + std::to_string(now_utc());
        // A damaged frame can occur twice in one burst, or on both
        // inputs in the same second. Do not abort the following frames.
        if (store_.exists(gid)) continue;
        store_in(gid, f.src, f.dst, f.prec, f.body, "garbled",
                 "garbled copy of " + f.id + " from " + f.src + ": not acked, so it should come again; or ask for a repeat");
        store_.frame_ack(gid, "none", "heard garbled: not acked, so it should come again", true);
    }
    loose_in(streaming ? outside : parser_.take_loose(), hearings);
    // A mixed SIS burst can end in a bare QSL or CP ACK without LF.
    // Resolve it before any frame in this burst can schedule retries.
    // This includes a complete chat followed by an unterminated reply.
    // Keep a lone partial unit and incremental modem input on the quiet timer.
    if (from_sis && !loose_.empty() && (!frames.empty() || !hearings.peers.empty()))
        cut_loose(true, hearings);
    for (const Frame& f : frames) {
        const bool to_all = is_broadcast(f.dst);
        if (!to_all && !is_own_address(f.dst)) {
            if (f.type == FrameType::Msg && !store_.exists(f.id)) {
                store_in(f.id, f.src, f.dst, f.prec, f.body, "overheard",
                         std::string("overheard ") + prec_name(f.prec) + " from " + f.src + " for " + f.dst);
                store_.frame_ack(f.id, "none", "overheard: traffic for " + f.dst + " is acked by " + f.dst, true);
            } else {
                if (passive) continue;
                if (f.type == FrameType::Msg &&
                    !live_copy(f.id, f.src, f.dst, f.prec, f.body, "overheard")) continue;
                log(f.id, "heard traffic for " + f.dst + ", not for us");
            }
            if (!passive) hearings.peers.push_back(f.src);
            continue;
        }
        if (to_all && f.type == FrameType::Ack) {
            log(f.id, "heard an ack to ALL from " + f.src + ", ignored");
            continue;
        }
        if (f.type == FrameType::Ack) {
            if (passive) continue;  // a historical ACK cannot settle a current send
            auto m = store_.get(f.id);
            if (m && m->direction == "out" && m->dst == f.src && (!sis_link() || m->world == rx_service_)) {
                if (m->state != "acked" && m->state != "delivered") {
                    // The peer can answer before this send's own result: before
                    // our TX callback, or before the station controller's result
                    // for a burst it was handed. The ACK shows the send went out,
                    // so count it now, before "acked" is visible: a receipt can
                    // then match the message. handle_tx_done and
                    // handle_key_result do not count an acked message again.
                    const bool uncounted = (m->state == "sending" && on_air_ && on_air_->id == f.id) ||
                                           handed_down(*m, nullptr);
                    auto settle = [&] {
                        if (uncounted) store_.mark_sent(f.id, 0);
                        store_.set_state(f.id, "acked");
                    };
                    if (cfg_.instant_loopback) {
                        const auto event = without_dial_tags("acked by " + f.src);
                        store_.atomic([&] {
                            settle();
                            record_event(f.id, event);
                        });
                        if (log_fn_) log_fn_(f.id + ": " + event);
                    } else {
                        store_.atomic(settle);
                        log(f.id, "acked by " + f.src);
                    }
                }
                hearings.peers.push_back(f.src);
            } else {
                log(f.id, "ack from " + f.src + " for a message we did not send on this service");
            }
            continue;
        }
        const bool duplicate = store_.exists(f.id);
        const bool new_batch = cfg_.instant_loopback && !duplicate;
        auto save_ack = [&] {
            if (cfg_.send_acks && !to_all)
                store_.frame_ack(f.id, "pending", "", true);
            else
                store_.frame_ack(f.id, "none", to_all ? "a broadcast: no station acks it" : "this station sends no ACKs",
                                 true);
        };
        if (duplicate) {
            if (passive) continue;  // preserve the live frame ACK's state
            if (!live_copy(f.id, f.src, f.dst, f.prec, f.body, "received")) continue;
            if (t_again) continue;  // stored at an earlier try, and answered then
            log(f.id, to_all ? "heard the broadcast from " + f.src + " again"
                             : "duplicate from " + f.src + ", acking again");
        } else {
            Message m;
            m.id = f.id;
            m.direction = "in";
            m.src = f.src;
            m.dst = f.dst;
            m.prec = f.prec;
            m.body = f.body;
            m.state = "received";
            m.scanner_only = passive;
            m.world = rx_service_;  // the service of the channel it was heard on
            m.created_at = m.updated_at = now_utc();
            const auto event = without_dial_tags(std::string("received ") + prec_name(f.prec) + " from " +
                                                  f.src + (to_all ? " to all stations" : ""));
            auto insert = [&] {
                store_.insert(m);
                tie_reception(f.id);
                record_event(f.id, event);
                if (new_batch) save_ack();
            };
            // Never queue an ACK or invoke application callbacks before commit.
            if (new_batch) {
                store_.atomic(insert);
                if (auto it = arrivals_.find(f.id); it != arrivals_.end()) {
                    it->second->committed = true;
                    notify.pending.push_back(it->second);
                }
            } else insert();
            if (log_fn_) log_fn_(f.id + ": " + event);
            read_codress(f.id, f.body);
            note_file(f.id, f.body);
            // Station keys that came over the air wait for the operator.
            station::SealedHead sh;
            if (f.body.find("PNA STATION CARD 1") != std::string::npos)
                log(f.id, "a station card came in: load it with cards import " + f.id);
            parts::Head ph;
            std::string pk, ptag;
            std::vector<int> pmissing;
            if (parts::head(f.body, ph))
                log(f.id, "part " + std::to_string(ph.n) + " of " + std::to_string(ph.of) + " of " +
                              (ph.kind == "TAPE" ? "a sealed key tape" : "a startup bundle") + " (" + ph.tag + ") from " +
                              f.src + " came in: parts_list shows what is still missing");
            else if (parts::read_request(f.body, pk, ptag, pmissing))
                log(f.id, f.src + " asks for " + std::to_string(pmissing.size()) + " missing part(s) of " + ptag +
                              ": send them again with parts_resend " + f.id);
            if (station::sealed_head(f.body, sh) && id_ && sh.to == id_->station)
                log(f.id, "a sealed key tape for " + sh.net + " from " + sh.from + " came in: open it with keys open " + f.id);
        }
        if (passive) {
            store_.frame_ack(f.id, "none", "scanner recovery: live SIS owns responses", true);
            continue;
        }
        // A QSL receipt in a frame: its body is the chat line (Transport).
        receipt_in(f.id, f.body);
        hearings.peers.push_back(f.src);
        // Nobody acks a broadcast: every station on the net would answer at once.
        if (cfg_.send_acks && !to_all) {
            Answer a;
            a.f.type = FrameType::Ack;
            a.f.id = f.id;
            a.world = rx_service_;
            a.at = rx_at_;
            a.f.src = f.dst;  // the address it was sent to: this station's in that service
            a.f.dst = f.src;
            a.f.prec = f.prec;
            if (gk_) a.machine_epoch = gk_->machine_epoch(a.world);
            acks_.push_back(a);
            wake_loopback_locked();
        }
        if (!new_batch) save_ack();
    }
    for (const auto& station : hearings.peers) heard(station, hearings.nacked);
}
