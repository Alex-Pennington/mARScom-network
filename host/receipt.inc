void Core::receipt_in(const std::string& rid, const std::string& text) {
    acp201::Chat c;
    if (!acp201::parse(text, c, nullptr, true) || c.kind != acp201::Kind::Receipt) return;
    const std::string from = up_call(first_word(c.from));
    if (auto done = store_.receipt_for(rid)) {
        log(rid, "the receipt from " + from + " heard again: it is " + done->out_id + "'s already");
        return;
    }
    std::set<std::string> by;
    for (auto& b : c.receipt_by) by.insert(up_call(b));
    const std::string of = up_call(c.receipt_of);
    const long serial = serial_number(c.receipt_serial);
    const std::string what = "QSL _" + std::string(1, c.prec) + "_" + c.receipt_of + " #" + c.receipt_serial + " " +
                             c.receipt_time + " from " + from;
    // The station it went to sent it, and names itself as a receiving station.
    std::optional<Message> hit;
    const auto original_id = [](const Message& m) { return m.resend_of.empty() ? m.id : m.resend_of; };
    // Each candidate that didn't match, with the condition it failed: said in
    // the log when nothing matches, so a miss names its cause.
    std::vector<std::string> misses;
    auto miss = [&](const Message& m, const std::string& why) { misses.push_back(m.id + ": " + why); };
    const auto addresses = receipt_addresses(ops_.get(), rx_service_, from);
    const bool named = std::any_of(by.begin(), by.end(), [&](const auto& b) { return addresses.count(b); });
    std::vector<Message> candidates;
    for (const auto& address : addresses) {
        auto rows = store_.out_for(address);
        candidates.insert(candidates.end(), std::make_move_iterator(rows.begin()), std::make_move_iterator(rows.end()));
    }
    for (const Message& m : candidates) {
        if (m.world != rx_service_) {
            miss(m, "sent in " + (m.world.empty() ? std::string("(no service)") : m.world) + ", heard in " +
                        (rx_service_.empty() ? std::string("(no service)") : rx_service_));
            continue;
        }
        const std::string to = up_call(first_word(m.dst));
        if (!addresses.count(to)) {
            miss(m, "sent to " + to + ", not to " + from);
            continue;
        }
        if (!named) {
            miss(m, "the receipt's receiving stations don't name " + to);
            continue;
        }
        received::Message rm;
        if (!received::parse(m.body, rm, nullptr)) {
            miss(m, "its body is not ACP 127");
            continue;
        }
        if (rm.time_filed != c.receipt_time) {
            miss(m, "time filed " + (rm.time_filed.empty() ? std::string("(none)") : rm.time_filed) + ", not " +
                        c.receipt_time);
            continue;
        }
        if (serial < 0 || serial_number(rm.serial) != serial) {
            miss(m, "serial " + (rm.serial.empty() ? std::string("(none)") : rm.serial) + ", not " + c.receipt_serial);
            continue;
        }
        // ACP 127(G) §§115–116, 129 and Annex B (p. B-1): format line 3
        // identifies the message by the DE station's routing indicator,
        // the station serial number and the filing time. Section 419.e
        // distinguishes this reference from a rerun's new channel number.
        const std::string de = up_call(first_word(rm.originator));
        if (of != de) {
            miss(m, "went out under " + de + ", not " + of);
            continue;
        }
        // A receipt can precede the ARQ confirm that counts the first send.
        // A burst still waiting for operator approval has not been handed down.
        if (m.sends == 0 && !handed_down(m, nullptr)) {
            miss(m, "no completed send");
            continue;
        }
        if (hit && original_id(*hit) != original_id(m)) {
            log(rid, "fault: ambiguous receipt (" + what + "): matches " + hit->id + " and " + m.id +
                         "; nothing changes");
            return;
        }
        // Copies for each destination are newest first. Prefer the original sent copy.
        hit = m;
    }
    if (!hit) {
        std::string why;
        if (candidates.empty()) why = "; no message of ours went to " + from;
        for (size_t i = 0; i < misses.size() && i < 8; ++i) why += (i ? "; " : "; not ") + misses[i];
        if (misses.size() > 8) why += "; and " + std::to_string(misses.size() - 8) + " more";
        log(rid, "a receipt for no message of ours (" + what + "): nothing changes" + why);
        return;
    }

    const auto copies = store_.out_copies(original_id(*hit), rx_service_);
    std::optional<Store::OutReceipt> previous;
    for (const Message& copy : copies)
        if (auto r = store_.out_receipt(copy.id)) previous = r;
    if (previous) {
        store_.close_receipted_copies(*previous, copies);
        log(rid, "a second receipt for " + hit->id + " (" + what + "): it was receipted by " + previous->by +
                     " at " + utc_text(previous->at) + " (" + previous->receipt_id + "); already recorded");
        log(hit->id, "another receipt from " + from + " (" + rid + "): receipted already");
        return;
    }
    const int64_t at = now_utc();
    const bool dropped = store_.close_receipted_copies({hit->id, rid, from, at}, copies);
    log(hit->id, "receipted by " + from + " at " + utc_text(at) + ": resends stopped" +
                         (dropped ? " (the resend the ack timer queued is dropped)" : "") + "; receipt " + rid);
    log(rid, "the receipt for " + hit->id + ", our message to " + hit->dst);
}
