    if (cmd == "book_export") {
        JsonWriter w;
        w.begin_object().field("ok", true).field("csv", ops->book_export()).end_object();
        return w.str();
    }
    if (cmd == "book_resolve") {
        Resolved r = ops->resolve(req["to"]);
        JsonWriter w;
        w.begin_object().field("ok", true).begin_array("stations");
        for (auto& e : r.stations) write_entry(w, e);
        w.end_array();
        strings(w, "unknown", r.unknown);
        strings(w, "loops", r.loops);
        w.end_object();
        return w.str();
    }

    if (cmd == "net_open") {
        const std::string ch = book_key(req["channel"]);
        auto plan_ch = ch.empty() ? std::nullopt : ops->channels().get(ch);
        if (!ch.empty() && !plan_ch) return err_reply("no channel " + ch + " in the channel plan");
        std::string id = ops->net_open(req["name"], list_of(req["roster"], ','), truthy(req["exercise"]), req["ncs"],
                                       req["note"], &err, ch);
        if (id.empty()) return err_reply(err);
        auto n = ops->net_get(id);
        JsonWriter out;
        out.begin_object().field("ok", true).field("id", id).begin_array("net");
        if (n) write_net(out, *n, false);
        out.end_array().end_object();
        return out.str();
    }
    if (cmd == "net_checkin") {
        long long traffic = 0;
        if (!req["traffic"].empty() && !to_int(req["traffic"], &traffic)) return err_reply("traffic must be a number");
        if (!ops->net_checkin(req["net"], req["station"], "manual", static_cast<int>(traffic), req["remark"], &err))
            return err_reply(err);
        return ok_reply();
    }
    if (cmd == "net_checkout")
        return ops->net_checkout(req["net"], req["station"], &err) ? ok_reply() : err_reply(err);
    if (cmd == "net_close") {
        std::string id = req["net"].empty() ? ops->current_net() : req["net"];
        if (!ops->net_close(id, &err)) return err_reply(err);
        auto n = ops->net_get(id);
        JsonWriter w;
        w.begin_object().field("ok", true).begin_array("net");
        if (n) write_net(w, *n, true);
        w.end_array().end_object();
        return w.str();
    }
    if (cmd == "net_status") {
        auto n = ops->net_get(req["net"]);
        if (!n) return err_reply(req["net"].empty() ? "no net is open, or more than one is" : "no such net");
        JsonWriter w;
        w.begin_object().field("ok", true).begin_array("net");
        write_net(w, *n, true);
        w.end_array().end_object();
        return w.str();
    }
    if (cmd == "net_list") {
        long long limit = 20;
        if (!req["limit"].empty() && !to_int(req["limit"], &limit)) return err_reply("limit must be a number");
        JsonWriter w;
        w.begin_object().field("ok", true).begin_array("nets");
        for (auto& n : ops->net_list(static_cast<int>(limit < 1 || limit > 500 ? 20 : limit))) write_net(w, n, false);
        w.end_array().end_object();
        return w.str();
    }
