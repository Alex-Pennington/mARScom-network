#include "check.h"
#include "route.h"
#include "services.h"
#include "store.h"
#include "s5066.h"
#include <filesystem>
#include <unistd.h>

using namespace pna;

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::vector<std::string> refused;
    auto tables = Services::load(argv[1], {false}, &refused);
    CHECK(refused.empty());
    Lookup book = [](const std::string& call) -> std::optional<RouteEntry> {
        if (call == "B") return RouteEntry{"mars", "Bravo"};
        return std::nullopt;
    };
    Lookup plan = [](const std::string&) { return RouteEntry{"amateur", "A1"}; };
    auto resolve = [&](RouteAsk ask) { return resolve_route(tables.get(), ask, book, plan); };
    auto good = resolve({"", " @b "});
    CHECK(good.ok && good.service == "mars");
    CHECK(!resolve({"amateur", "B"}).ok);
    CHECK(!resolve({"mars", "B", "A1"}).ok);
    CHECK(!resolve({"mars", "B", "", "amateur"}).ok);
    CHECK(!resolve({"", "ALL"}).ok);
    CHECK(resolve({"mars", "ALL"}).ok);
    std::set<std::string> off;
    CHECK(resolve({"mars", "B", "", "", &off}).no_table);

    CHECK(s5066::priority_for('Z') == 15);
    CHECK(s5066::priority_for('O') == 10);
    CHECK(s5066::priority_for('P') == 5);
    CHECK(s5066::priority_for('R') == 0);
    std::string payload(500, 'Q');
    payload[17] = '\0';
    auto pieces = s5066::split(payload, 7, 80);
    if (pieces.size() < 3) return 1;
    s5066::Joiner rx;
    CHECK(rx.add(1, pieces.front()).empty());
    CHECK(rx.add(1, pieces[2]).empty());
    CHECK(rx.dropped() == 1);
    for (size_t i = 0; i + 1 < pieces.size(); ++i)
        CHECK(rx.add(2, pieces[i]).empty());
    CHECK(rx.add(2, pieces.back()) == std::vector<std::string>{payload});

    char dir[] = "queue-XXXXXX";
    if (!mkdtemp(dir)) return 2;
    auto db = std::string(dir) + "/queue.db";
    {
        Store q(db);
        Store observer(db);
        CHECK(observer.counts().queued == q.counts().queued);
        Message row;
        row.direction = "out";
        row.state = "queued";
        row.dst = "B";
        row.id = "routine";
        q.insert(row);
        row.prec = 'Z';
        row.id = "flash";
        q.insert(row);
        CHECK(q.next_to_send(100).value().id == "flash");
        q.mark_sending("flash");
        CHECK(observer.counts().sending == 1);
        CHECK(q.counts().sending == 1);
        q.schedule_retry("flash", 130, "busy");
        CHECK(q.next_to_send(129).value().id == "routine");
        CHECK(q.next_to_send(130).value().id == "flash");
        q.set_state("routine", "held");
        CHECK(!q.next_to_send(129));
        q.mark_sending("flash");
        CHECK(observer.counts().sending == 1);
        CHECK(q.counts().sending == 1);
    }
    {
        Store q(db);
        Store observer(db);
        CHECK(observer.counts().queued == q.counts().queued);
        CHECK(q.requeue_interrupted() == 1);
        CHECK(q.requeue_interrupted() == 0);
        CHECK(q.get("flash").value().attempts == 2);
        CHECK(q.get("routine").value().state == "held");
        q.mark_sent("flash", 150);
        CHECK(observer.counts().sent == 1);
        CHECK(observer.counts().held == 1);
        CHECK(q.counts().sent == 1);
        CHECK(!q.next_to_send(151));
        CHECK(q.get("flash").value().state == "sent");
    }
    std::filesystem::remove_all(dir);
    return check::report("network");
}
