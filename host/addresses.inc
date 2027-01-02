bool Ops::book_put(BookEntry e, std::string* error) {
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        return false;
    };
    e.name = book_key(e.name);
    e.kind = e.kind.empty() ? (e.members.empty() ? "station" : "collective") : book_key(e.kind);
    for (auto& c : e.kind) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    e.call = book_key(e.call);
    e.ri = book_key(e.ri);
    e.ale = book_key(e.ale);
    for (auto& m : e.members) m = book_key(m);
    const bool unsourced = e.source.empty();  // an operator's save, not an import
    if (unsourced) e.source = "local";
    for (auto& c : e.world) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (e.world.empty()) return fail("service: give the entry's service; none is never read as any service");
    if (!service_known(e.world)) return fail("service: " + no_table(e.world));
    if (e.name.empty() || e.name.size() > 64 || !chars_ok(e.name, " -/."))
        return fail("name: use letters, digits, spaces, - / or ., up to 64");
    if (e.note.size() > 80) return fail("note: keep it to 80 characters");
    if (e.kind == "station") {
        if (e.call.empty()) e.call = e.name;
        if (!valid_call(e.call)) return fail("call: 2 to 12 letters, digits or -");
        // A message goes only to a call that the message rules take. A short
        // one is kept for ALE calls (its ALE address given, or heard on the
        // air), and an entry that has it now keeps it.
        if (!compose::own_call(e.call)) {
            if (e.source == "heard" && e.ale.empty() && chars_ok(e.call, "@?")) e.ale = e.call;
            const auto old = book_get(e.name);
            if (e.ale.empty() && !(old && old->call == e.call))
                return fail("call: 3 to 12 of A-Z, 0-9 and -, with at least one letter, no - first or last, not "
                            "ALL. For ALE calls only, give the ALE address too");
        }
        if (!e.members.empty()) return fail("members: only a collective has members");
    } else if (e.kind == "collective") {
        if (e.members.empty()) return fail("members: a collective needs at least one");
        for (auto& m : e.members)
            if (m == e.name) return fail("members: a collective can't hold itself");
        e.call.clear();
    } else {
        return fail("kind: station or collective");
    }
    if (!e.ri.empty() && (e.ri.size() < 3 || e.ri.size() > 12 || !chars_ok(e.ri, "-")))
        return fail("ri: 3 to 12 letters, digits or -");
    if (!e.ale.empty() && (e.ale.size() > 15 || !chars_ok(e.ale, "@?")))
        return fail("ale: up to 15 letters, digits, @ or ?");
    std::lock_guard<std::recursive_mutex> g(mu_);
    // A save with no change is not the operator's entry: it keeps its source.
    if (unsourced) {
        const auto old = book_get(e.name);
        if (old && std::tie(e.kind, e.call, e.ri, e.ale, e.members, e.note, e.world) ==
                       std::tie(old->kind, old->call, old->ri, old->ale, old->members, old->note, old->world))
            e.source = old->source;
    }
    Stmt(db_, "INSERT OR REPLACE INTO book (name, kind, call, ri, ale, members, note, source, world) "
              "VALUES(?,?,?,?,?,?,?,?,?)")
        .bind(1, e.name)
        .bind(2, e.kind)
        .bind(3, e.call)
        .bind(4, e.ri)
        .bind(5, e.ale)
        .bind(6, join(e.members, '\n'))
        .bind(7, e.note)
        .bind(8, e.source)
        .bind(9, e.world)
        .step();
    return true;
}

bool Ops::book_remove(const std::string& name) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt(db_, "DELETE FROM book WHERE name = ?").bind(1, book_key(name)).step();
    return sqlite3_changes(db_) > 0;
}

std::optional<BookEntry> Ops::book_get(const std::string& name) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    ReadCursor cursor(book_name_read_, db_, "SELECT name, kind, call, ri, ale, members, note, source, world FROM book WHERE name = ?");
    auto& s = cursor.get();
    s.bind(1, book_key(name));
    if (!s.step()) return std::nullopt;
    return row_entry(s);
}

std::optional<BookEntry> Ops::book_find(const std::string& any) {
    std::string k = book_key(any);
    if (k.empty()) return std::nullopt;
    if (auto e = book_get(k)) return e;
    std::lock_guard<std::recursive_mutex> g(mu_);
    ReadCursor cursor(book_alias_read_, db_,
           "SELECT name, kind, call, ri, ale, members, note, source, world FROM book"
           " WHERE call = ?1 OR ri = ?1 OR ale = ?1 ORDER BY name LIMIT 1");
    auto& s = cursor.get();
    s.bind(1, k);
    if (!s.step()) return std::nullopt;
    return row_entry(s);
}

std::optional<BookEntry> Ops::message_blocked(const std::string& to) {
    const std::string k = book_key(to);
    if (k.empty() || k == "ALL") return std::nullopt;  // the broadcast, not a station
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT name, kind, call, ri, ale, members, note, source, world FROM book"
                " WHERE kind = 'station' AND call = ?1 ORDER BY name LIMIT 1");
    s.bind(1, k);
    if (s.step()) return compose::own_call(k) ? std::nullopt : std::optional<BookEntry>(row_entry(s));
    auto e = book_get(k);
    if (e && e->kind == "station" && !compose::own_call(e->call)) return e;
    return std::nullopt;
}

std::string Ops::unique_station_call(const std::string& address) {
    const auto key = book_key(address);
    if (key.empty()) return address;
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_,
           "SELECT DISTINCT call FROM book WHERE kind = 'station'"
           " AND (name = ?1 OR call = ?1 OR ri = ?1 OR ale = ?1) LIMIT 2");
    s.bind(1, key);
    if (!s.step()) return address;
    const auto call = s.text(0);
    return s.step() ? address : call;
}

std::vector<BookEntry> Ops::book_list() {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT name, kind, call, ri, ale, members, note, source, world FROM book ORDER BY kind DESC, name");
    std::vector<BookEntry> out;
    while (s.step()) out.push_back(row_entry(s));
    return out;
}

int Ops::book_import(const std::string& csv, const std::string& source, std::vector<std::string>* dropped,
                     std::vector<std::string>* errors, const std::string& service) {
    std::istringstream in(csv);
    std::vector<std::string> head, row;
    if (!csv_row(in, &head)) return 0;
    std::map<std::string, int> col;
    static const std::set<std::string> kKnown = {"name", "kind", "call", "ri", "ale", "members", "note", "world", "service"};
    for (size_t i = 0; i < head.size(); ++i) {
        std::string h = book_key(head[i]);
        for (auto& c : h) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (kKnown.count(h))
            col[h] = static_cast<int>(i);
        else if (dropped && !h.empty())
            dropped->push_back(head[i]);
    }
    if (!col.count("name")) {
        if (errors) errors->push_back("the header has no name column");
        return 0;
    }
    auto get = [&](const char* k) {
        auto it = col.find(k);
        return it != col.end() && it->second < static_cast<int>(row.size()) ? row[it->second] : std::string();
    };
    int n = 0, line = 1;
    std::lock_guard<std::recursive_mutex> g(mu_);
    // The write lock from the start: nothing read here can go stale before the
    // first write. A row that fails takes the whole import back.
    exec("BEGIN IMMEDIATE");
    try {
        while (csv_row(in, &row)) {
            ++line;
            if (row.size() == 1 && book_key(row[0]).empty()) continue;
            BookEntry e;
            e.name = get("name");
            e.kind = get("kind");
            e.call = get("call");
            e.ri = get("ri");
            e.ale = get("ale");
            e.members = split(get("members"), ";|");
            e.note = get("note");
            e.world = get("world");
            if (e.world.empty()) e.world = get("service");
            if (e.world.empty()) e.world = service;
            e.source = source.empty() ? "import" : source;
            std::string err;
            if (book_put(e, &err))
                ++n;
            else if (errors)
                errors->push_back("line " + std::to_string(line) + ": " + err);
        }
        exec("COMMIT");
    } catch (...) {
        if (!sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    return n;
}

std::string Ops::book_export() {
    // The last column is the entry's service (docs/api.md, Services).
    // book_import reads it under this name, and under `world` for one release.
    std::string out = "name,kind,call,ri,ale,members,note,service\n";
    for (auto& e : book_list())
        out += csv_cell(e.name) + "," + e.kind + "," + e.call + "," + e.ri + "," + e.ale + "," +
               csv_cell(join(e.members, ';')) + "," + csv_cell(e.note) + "," + e.world + "\n";
    return out;
}

Resolved Ops::resolve(const std::string& name_or_list) {
    Resolved r;
    std::set<std::string> seen;
    std::function<void(const std::string&, std::vector<std::string>&)> walk = [&](const std::string& n,
                                                                                    std::vector<std::string>& path) {
        auto e = book_find(n);
        if (!e) {
            if (std::find(r.unknown.begin(), r.unknown.end(), n) == r.unknown.end()) r.unknown.push_back(n);
            // Inside a collective it goes as written; ALL is the broadcast.
            if (!path.empty() && n != "ALL" && !compose::own_call(n)) r.unusable.emplace_back(n, path.back());
            return;
        }
        if (e->kind == "station") {
            if (seen.insert(e->call).second) r.stations.push_back(*e);
            return;
        }
        if (std::find(path.begin(), path.end(), e->name) != path.end() || path.size() > 8) {
            if (std::find(r.loops.begin(), r.loops.end(), e->name) == r.loops.end()) r.loops.push_back(e->name);
            return;
        }
        path.push_back(e->name);
        for (auto& m : e->members) walk(m, path);
        path.pop_back();
    };
    for (auto& n : split(name_or_list, ",")) {
        std::vector<std::string> path;
        walk(n, path);
    }
    return r;
}

std::vector<std::string> Ops::send_targets(const std::string& to, Resolved* why) {
    Resolved r = resolve(to);
    if (why) *why = r;
    std::vector<std::string> out;
    for (auto& s : r.stations) out.push_back(s.call);
    for (auto& u : r.unknown) out.push_back(u);  // not in the book: send as written
    return out;
}

std::string Ops::canonical(const std::string& station) {
    auto e = book_find(station);
    return e && e->kind == "station" ? e->call : book_key(station);
}
