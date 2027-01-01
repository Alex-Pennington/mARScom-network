void Core::start() {
    stopping_ = false;
    {
        std::lock_guard<std::mutex> g(mu_);
        int n = store_.requeue_interrupted();
        if (n) log("", std::to_string(n) + " interrupted message(s) put back in the queue");
        log("", "station " + cfg_.station + " starting on " + modem_->describe());
        // Each start of the program is in EMCON, before any thread can send.
        emcon_.by_start();
        if (gk_) gk_->drop_for_emcon();
        store_.set_flag("emcon", true);
        log("", "EMCON is on because the station started again: nothing is sent until the operator releases it");
        // link = controller: a row written and asked was handed down by a core
        // that stopped before its SIS answer. Nobody waits for that answer now,
        // so each is settled from the controller's status.last (gale_key.h).
        std::vector<KeyItem> asked;
        for (auto& r : store_.written_asked()) {
            handed_at_[r.id] = std::chrono::steady_clock::now();
            if (sis_link()) asked.push_back(KeyItem{r.id, r.burst, r.world, r.channel, r.dst});
        }
        if (!asked.empty()) {
            log("", std::to_string(asked.size()) + " message(s) were handed to the station controller before this "
                                                     "start and have no answer: each is settled from its status");
            gk_->settle(asked, "the core restarted before its answer");
        }
    }
    // A controller that kept running holds the grants of the core before this
    // one: they go off with the start's EMCON, before any thread can send.
    if (gk_) guarded("revoke at the start", [this] { gk_->revoke("all", "the station started again"); });
    ModemDriver::Callbacks cb;
    cb.on_rx = [this](const std::string& b) {
        t_modem_tells = modem_->gives_again();
        if (!guarded("receive", [&] { handle_rx(b); })) rx_lost_ = true;
        t_modem_tells = t_again = false;
    };
    cb.on_decode = [this](const ModemDecode& d) {
        t_modem_tells = modem_->gives_again();
        t_again = d.again;
        if (!guarded("decode", [&] { decode_in(d); })) rx_lost_ = true;
        t_modem_tells = false;
    };
    cb.stored = [this] { return !rx_lost_.exchange(false); };
    cb.on_tx_done = [this](bool ok, const std::string& e) { guarded("send done", [&] { handle_tx_done(ok, e); }); };
    cb.on_tx_written = [this](const std::string& burst) {
        std::lock_guard<std::mutex> g(mu_);
        written_burst_ = burst;
    };
    cb.on_key_result = [this](const std::string& burst, bool keyed, const std::string& why) {
        guarded("key result", [&] { handle_key_result(burst, keyed, why); });
    };
    cb.on_event = [this](const std::string& t) {
        std::lock_guard<std::mutex> g(mu_);
        log("", t);
    };
    modem_->start(cb);
    running_ = true;
    thread_ = std::thread([this] { loop(); });
}

void Core::stop() {
    stopping_ = true;  // ends every wait for the store, before the threads are joined
    if (gk_) gk_->halt();
    if (!running_.exchange(false)) return;
    if (cfg_.instant_loopback) {
        std::lock_guard<std::mutex> g(mu_);
        dispatch_cv_.notify_one();
        for (auto& item : arrivals_) item.second->ready.notify_all();
    }
    if (thread_.joinable()) thread_.join();
    modem_->stop();
}

std::string Core::transport_refusal(const std::string& transport) const {
    if (transport.empty()) return {};
    if (transport != "arq" && transport != "non-arq") return "transport must be arq or non-arq";
    if (!sis_link()) return "transport selection requires the station controller";
    return {};
}

std::string Core::payload_mode_refusal(const std::string& service, const std::string& mode) const {
    if (mode.empty()) return {};
    auto tables = std::atomic_load(&services_);
    const Service* table = tables ? tables->find(service) : nullptr;
    const auto voice_rate = melpe_mode_rate(mode);
    const bool offered = table && (voice_rate.empty()
        ? std::find(table->payload_modes.begin(), table->payload_modes.end(), mode) != table->payload_modes.end()
        : std::find(table->voice_modes.begin(), table->voice_modes.end(), "melpe-" + voice_rate) != table->voice_modes.end());
    if (!offered)
        return "payload mode is not offered by the message's service";
    if (!sis_link()) return "a payload mode requires the station controller";
    return {};
}

thread_local Core::Batch* Core::t_batch_ = nullptr;

Core::Batch::Batch(Core& c) : core(c), outer(t_batch_), open(!c.batch()) { t_batch_ = this; }

Core::Batch::~Batch() { t_batch_ = outer; }

Core::Batch* Core::batch() const {
    for (Batch* b = t_batch_; b; b = b->outer)
        if (&b->core == this && b->open) return b;
    return nullptr;
}

void Core::batch_commit() {
    Batch* b = batch();
    if (!b) return;
    b->open = false;
    if (b->writes.empty()) return;
    StoreTurn g(*this, Turn::operate);
    store_.atomic([&] {
        for (auto& w : b->writes) w();
    });
    g.commit();  // stored before it is scheduled or told
    wake_loopback_locked();
    if (log_fn_)
        for (auto& line : b->told) log_fn_(line);
}

void Core::batch_drop() {
    if (Batch* b = batch()) b->open = false;
}

Core::BatchMark Core::batch_mark() const {
    const Batch* b = batch();
    return b ? BatchMark{b->writes.size(), b->told.size()} : BatchMark{};
}

void Core::batch_drop_since(const BatchMark& m) {
    if (Batch* b = batch()) {
        b->writes.resize(m.first);
        b->told.resize(m.second);
    }
}

std::string Core::submit(const std::string& to, char prec, const std::string& body, std::string* error,
                         const SendOpts& o) {
    return admit(to, prec, body, error, o, {});
}

std::string Core::send_refusal(const std::string& to, char prec, const std::string& body, const SendOpts& o,
                               Route* route, std::string* source) {
    if (!valid_station(to)) return "station must be 1-16 characters of A-Z, 0-9 or '-'";
    if (to == cfg_.station) return "that is this station";
    if (is_broadcast(cfg_.station)) return "this station can't be called ALL: ALL is the broadcast address";
    if (!valid_prec(prec)) return "precedence must be Z, O, P or R";
    if (body.empty()) return "message is empty";
    if (body.size() > kMaxBody) return "message is longer than " + std::to_string(kMaxBody) + " bytes";
    if (!o.link.empty() && o.link != "plain") return "link must be plain or left out";
    // A station of the book whose call messages do not take gets no message,
    // by whatever way the destination came here. A receipt or answer to a
    // message received goes as before.
    if (ops_ && !o.answers_heard)
        if (auto e = ops_->message_blocked(to))
            return "refused: " + compose::call_problem(e->name, e->call) + " " + compose::call_repair(e->name);
    // link = controller: channel selection is the link controller's (D.4.2.8.2).
    if (sis_link() && !o.channel.empty() && !o.require_controller_channel)
        return "refused: the station controller chooses the channel";
    // The one route function: the message's service, or the crossing refused.
    const Route rt = route_for(o.service, to, o.channel, o.route_service);
    if (!rt.ok) return rt.refusal;
    if (const auto why = transport_refusal(o.transport); !why.empty()) return why;
    const auto voice_rate = melpe_mode_rate(o.payload_mode);
    if (!voice_rate.empty() && (o.transport != "non-arq" || o.link != "plain" ||
                               melpe_clip_rate(body) != voice_rate))
        return "a digital voice mode requires a matching MELPe clip sent without ARQ";
    if (const auto why = payload_mode_refusal(rt.service, o.payload_mode); !why.empty()) return why;
    // Check both the cipher lock and the optional format list before queuing.
    std::shared_ptr<const Services> tables = std::atomic_load(&services_);
    if (const Service* sv = tables ? tables->find(rt.service) : nullptr) {
        if (o.enciphered && !sv->encryption)
            return "refused: the " + shown_service(rt.service) + " service carries no enciphered traffic";
        if (std::string why = compose::format_refusal(o.format, *sv); !why.empty())
            return "refused: " + why;
    }
    // The source is the service's own address, never a station-wide one.
    std::string why_no_address;
    const std::string from = service_address(rt.service, &why_no_address);
    if (from.empty()) return "refused: " + why_no_address;
    if (route) *route = rt;
    if (source) *source = from;
    return {};
}

std::string Core::admit(const std::string& to, char prec, const std::string& body, std::string* error,
                        const SendOpts& o, const std::function<std::string()>& render) {
    auto fail = [&](const std::string& e) {
        if (error) *error = e;
        return std::string();
    };
    Route rt;
    std::string source;
    if (const std::string why = send_refusal(to, prec, body, o, &rt, &source); !why.empty()) return fail(why);
    const bool held = o.held;

    Message m;
    m.world = rt.service;
    m.channel = o.channel;
    m.link = o.link;
    m.payload_mode = o.payload_mode;
    m.transport = o.transport;
    m.direction = "out";
    m.src = source;
    m.dst = to;
    m.prec = prec;
    m.body = body;
    m.state = held ? "held" : "queued";
    const auto event = without_dial_tags(std::string(held ? "held " : "queued ") + prec_name(prec) +
        " for " + to + " (" + shown_service(m.world) + (m.channel.empty() ? std::string() : ", channel " + m.channel) + ")");
    StoreTurn g(*this, Turn::operate);
    if (!o.resend_of.empty()) {
        auto original = store_.get(o.resend_of);
        if (original && original->direction == "out" && original->world == m.world && original->body == m.body)
            m.resend_of = original->resend_of.empty() ? original->id : original->resend_of;
    }
    m.created_at = m.updated_at = now_utc();
    struct InvalidRender {};
    // A rendered message is the one message of its call, and its serials are
    // taken with its insert: it is stored at once, or neither is.
    Batch* const held_back = render ? nullptr : batch();
    auto insert = [&] {
        // The final serial can have more digits than the validation placeholder.
        if (render) {
            m.body = render();
            if (m.body.empty() || m.body.size() > kMaxBody) throw InvalidRender{};
        }
        m.id = cfg_.station + "-" + std::to_string(store_.next_seq());
        if (held_back) return;
        store_.insert(m);
        record_event(m.id, event);
    };
    // One durable admission before scheduler wakeup or external notification.
    try {
        if (cfg_.instant_loopback) store_.atomic(insert);
        else insert();
    } catch (const InvalidRender&) {
        if (m.body.empty()) return {};
        return fail("message is longer than " + std::to_string(kMaxBody) + " bytes");
    }
    g.commit();  // stored before it is scheduled or told
    if (held_back) {
        held_back->writes.push_back([this, m, event] {
            store_.insert(m);
            record_event(m.id, event);
        });
        held_back->told.push_back(m.id + ": " + event);
        return m.id;
    }
    if (!held) wake_loopback_locked();
    if (log_fn_) log_fn_(m.id + ": " + event);
    return m.id;
}

Route Core::route_for(const std::string& service, const std::string& to, const std::string& channel,
                      const std::string& route_service) {
    RouteAsk a;
    a.service = service;
    a.to = to;
    a.channel = channel;
    a.route_service = route_service;
    std::set<std::string> on;
    {
        std::lock_guard<std::mutex> g(on_mu_);
        if (on_set_) {
            on = on_;
            a.on = &on;
        }
    }
    std::shared_ptr<const Services> s = std::atomic_load(&services_);
    return route(s.get(), ops_.get(), a);
}

void Core::set_ops(std::shared_ptr<Ops> ops) {
    ops_ = std::move(ops);
    if (ops_)
        ops_->set_service_check([this](const std::string& name) {
            std::shared_ptr<const Services> s = std::atomic_load(&services_);
            return s && s->valid(name);
        });
}

void Core::set_services_on(const std::vector<std::string>& on) {
    std::lock_guard<std::mutex> g(on_mu_);
    on_ = std::set<std::string>(on.begin(), on.end());
    on_set_ = true;
}

bool Core::service_on(const std::string& name) const {
    std::shared_ptr<const Services> s = std::atomic_load(&services_);
    const Service* sv = s ? s->find(name) : nullptr;
    if (!sv || !sv->worked) return false;
    std::lock_guard<std::mutex> g(on_mu_);
    return !on_set_ || on_.count(name) > 0;
}

std::vector<std::string> Core::services_on() const {
    std::vector<std::string> out;
    std::shared_ptr<const Services> s = std::atomic_load(&services_);
    if (s)
        for (const Service* x : s->all())
            if (service_on(x->name)) out.push_back(x->name);
    return out;
}

namespace {
// The addresses in an identity file, in file order: the first word of each
// line, '#' comments and blank lines skipped, upper case, '@' taken off, each a
// valid station address. *found is whether the file could be read.
std::vector<std::string> identity_addresses(const std::string& file, bool* found) {
    std::vector<std::string> out;
    std::ifstream f(file);
    *found = static_cast<bool>(f);
    for (std::string line; std::getline(f, line);) {
        if (size_t h = line.find('#'); h != std::string::npos) line.resize(h);
        std::istringstream in(line);
        std::string a;
        if (!(in >> a)) continue;
        std::string c;
        for (char ch : a)
            if (ch != '@') c += static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        if (valid_station(c) && std::find(out.begin(), out.end(), c) == out.end()) out.push_back(c);
    }
    return out;
}
}  // namespace

std::string Core::own_file(const Service& sv, const sv::Paths& p) const {
    // Only a table that names an identity file has one; a test stand's own file
    // stands in for the host's, never adds one to a table with none.
    const std::string host = sv::service_own(p, sv);
    if (host.empty()) return host;
    auto it = cfg_.own_address_files.find(sv.name);
    return it == cfg_.own_address_files.end() ? host : it->second;
}

std::string Core::service_address(const std::string& service, std::string* why) const {
    auto none = [&](const std::string& what) {
        if (why) *why = "the " + shown_service(service) + " service has no address of its own: " + what;
        return std::string();
    };
    std::shared_ptr<const Services> tables = std::atomic_load(&services_);
    const Service* sv = tables ? tables->find(service) : nullptr;
    if (!sv) {
        if (why) *why = no_table(service);
        return "";
    }
    const std::string file = own_file(*sv, sv::paths());
    if (file.empty()) {
        // A table with no identity file: the station's call is this service's address.
        if (cfg_.station.empty()) return none("this station has no call set");
        return cfg_.station;
    }
    // Read at each send: an identity_set counts for the next message.
    bool found = false;
    auto a = identity_addresses(file, &found);
    const std::string name = std::filesystem::path(file).filename().string();
    if (!found) return none("its identity file " + name + " is not there");
    if (a.empty()) return none("its identity file " + name + " holds no address");
    return a.front();
}

bool Core::is_own_address(const std::string& call) const {
    if (call == cfg_.station) return true;
    std::shared_ptr<const Services> tables = std::atomic_load(&services_);
    if (!tables) return false;
    const sv::Paths p = sv::paths();
    for (const Service* x : tables->all()) {
        const std::string file = own_file(*x, p);
        if (file.empty()) continue;
        bool found = false;
        for (auto& a : identity_addresses(file, &found))
            if (a == call) return true;
    }
    return false;
}

std::string Core::call_service(const std::string& call, std::string* why) const {
    std::string c;
    for (char ch : call)
        if (ch != '@' && !std::isspace(static_cast<unsigned char>(ch)))
            c += static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (c.empty() || is_broadcast(c)) return "";
    if (ops_)
        if (auto e = ops_->book_find(c); e && !e->world.empty()) {
            if (why) *why = "the station book has " + e->name + " in the " + shown_service(e->world) + " service";
            return e->world;
        }
    std::shared_ptr<const Services> s = std::atomic_load(&services_);
    auto known = sv::service_calls(s.get());
    if (auto it = known.find(c); it != known.end()) {
        if (why) *why = it->second.why;
        return it->second.service;
    }
    return "";
}

namespace {
// Whether a service's table allows an automatic mode; "ack" is the core's own
// ACKs and answers: its `acks`, or (until stage 5 sets `acks`) machine answers.
bool table_allows(const Service& sv, const std::string& mode) {
    if (mode == "ack") return sv.acks_traffic() || sv.allows("machine");
    return sv.allows(mode);
}
std::string mode_words(const std::string& mode) {
    return mode == "ack" ? std::string("automatic ACKs or answers") : "automatic mode " + mode;
}
}  // namespace

std::string Core::station_refusal(const std::string& call, const std::string& mode) const {
    std::string why;
    const std::string svc = call_service(call, &why);
    if (svc.empty()) return "";
    std::shared_ptr<const Services> s = std::atomic_load(&services_);
    const Service* sv = s ? s->find(svc) : nullptr;
    if (sv && table_allows(*sv, mode)) return "";
    return call + " is a station of the " + shown_service(svc) + " service (" + why + "), whose table allows no " + mode_words(mode);
}

std::string Core::auto_refusal(const std::string& call, const std::string& service, const std::string& mode) const {
    if (service.empty()) return "it has no service (the message it answers has none, or its station is not in the book)";
    std::shared_ptr<const Services> s = std::atomic_load(&services_);
    const Service* sv = s ? s->find(service) : nullptr;
    if (!sv) return no_table(service);
    if (!service_on(service)) return "the " + shown_service(service) + " service is off on this station";
    if (!table_allows(*sv, mode)) return "the " + shown_service(service) + " service's table allows no " + mode_words(mode);
    std::string why;
    const std::string theirs = call_service(call, &why);
    if (!theirs.empty() && theirs != service)
        return call + " is a station of the " + shown_service(theirs) + " service (" + why + "), not of the " + shown_service(service) + " service";
    return station_refusal(call, mode);
}
