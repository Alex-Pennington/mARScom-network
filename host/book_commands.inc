    if (cmd == "book_put") {
        BookEntry e;
        e.name = req["name"];
        e.kind = req["kind"];
        e.call = req["call"];
        e.ri = req["ri"];
        e.ale = req["ale"];
        // Members split on ; or , (STA-B;STA-C or STA-B, STA-C).
        std::string members = req["members"];
        std::replace(members.begin(), members.end(), ',', ';');
        e.members = list_of(members, ';');
        e.note = req["note"];
        e.world = req["service"].empty() ? req["world"] : req["service"];
        if (!ops->book_put(e, &err)) return err_reply(err);
        return ok_reply();
    }
    if (cmd == "book_remove") return ops->book_remove(req["name"]) ? ok_reply() : err_reply("no such name in the book");
    if (cmd == "book_get") {
        auto e = ops->book_find(req["name"]);
        if (!e) return err_reply("not in the book");
        JsonWriter w;
        w.begin_object().field("ok", true).begin_array("entries");
        write_entry(w, *e);
        w.end_array().end_object();
        return w.str();
    }
    if (cmd == "book_list") {
        JsonWriter w;
        w.begin_object().field("ok", true).begin_array("entries");
        for (auto& e : ops->book_list()) write_entry(w, e);
        w.end_array().end_object();
        return w.str();
    }
    if (cmd == "book_import") {
        std::vector<std::string> dropped, errors;
        int n = ops->book_import(req["csv"], req["source"], &dropped, &errors,
                                 req["service"].empty() ? req["world"] : req["service"]);
        JsonWriter w;
        w.begin_object().field("ok", errors.empty() || n > 0).field("imported", n);
        strings(w, "dropped_columns", dropped);
        strings(w, "errors", errors);
        if (!dropped.empty())
            w.field("note", "the book keeps no personal details; those columns were not imported");
        w.end_object();
        return w.str();
    }
    if (cmd == "mars_import") {
        // A roster, address book, frequency card or net schedule: data is the
        // file in base64 (a spreadsheet or text), or text is the text itself.
        std::string bytes = req["text"];
        if (!req["data"].empty() && !base64_decode(req["data"], bytes)) return err_reply("data isn't base64");
        if (bytes.empty()) return err_reply("give the file as data (base64) or text");
        if (bytes.size() > (16u << 20)) return err_reply("the file is over 16 MB");
        auto res = marsio::import_file(*ops, bytes, req["kind"], req["source"], &err, req["service"]);
        if (res.empty()) return err_reply(err.empty() ? "nothing in the file to read" : err);
        int total = 0;
        JsonWriter w;
        w.begin_object().begin_array("sheets");
        for (auto& r : res) {
            total += r.imported;
            w.begin_object()
                .field("sheet", r.sheet)
                .field("kind", r.kind)
                .field("header_row", r.header_row)
                .field("rows", r.rows)
                .field("imported", r.imported);
            strings(w, "names", r.names);
            strings(w, "left_out", r.left_out);
            strings(w, "problems", r.problems);
            if (r.frequencies_withheld)
                w.field("frequencies_withheld", r.frequencies_withheld)
                    .field("note", "some rows gave a frequency the channel plan doesn't hold; load the frequency "
                                   "card first, or give the channel's designator");
            w.end_object();
        }
        w.end_array().field("ok", total > 0).field("imported", total);
        if (total == 0) w.field("error", "nothing was imported");
        w.end_object();
        core.note("import" + (req["source"].empty() ? std::string() : " from " + req["source"]) + ": " +
                  std::to_string(total) + " entries");
        return w.str();
    }
