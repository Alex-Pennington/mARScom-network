// A decode received over SIS records its sender: the source node of its
// S_UNIDATA_INDICATION (A.2.1.9). The bytes go through the real link, the real
// Core::sis_in (CMake cuts it out of host/receive.inc) and the real store. The
// rest of Core lives with the appliance host, so this stand-in has only what
// sis_in calls; decode_in here stores the row, as the host's does.
#include "check.h"
#include "modem.h"
#include "frame.h"
#include "s5066_client.h"
#include "sha256.h"
#include "store.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace pna {
struct Core {
    explicit Core(const std::string& db) : store_(db, false) {}
    void sis_in(const SisIndication& in);
    void guarded(const char*, const std::function<void()>& f) { f(); }
    void decode_in(const ModemDecode& d) {
        std::lock_guard<std::mutex> g(mu_);
        decodes.push_back(d);
        Message m;
        m.id = "DEC-" + d.sha256.substr(0, 12);
        m.direction = "in";
        m.state = "unverified";
        m.world = d.service;
        m.body = d.bytes;
        if (keep_rows && !store_.exists(m.id)) store_.insert(m);
    }
    void handle_rx(const std::string& bytes, bool from_sis) {
        std::lock_guard<std::mutex> g(mu_);
        CHECK(from_sis);
        rx.push_back(bytes);
    }
    void log(const std::string& id, const std::string& text) { store_.log_event(id, text); }

    std::mutex mu_;
    Store store_;
    bool keep_rows = true;
    std::vector<ModemDecode> decodes;
    std::vector<std::string> rx;
};
#include "sis_in.inc"
}  // namespace pna

using namespace pna;

static std::vector<std::string> senders(Store& db, const std::string& data) {
    std::vector<std::string> out;
    for (auto& e : db.events(0, 1000))
        if (e.msg_id == "DEC-" + sha256_hex(data).substr(0, 12) && e.text.rfind("sender: ", 0) == 0)
            out.push_back(e.text);
    return out;
}

int main() {
    char dir[] = "sender-XXXXXX";
    if (!mkdtemp(dir)) return 2;
    const std::string db = std::string(dir) + "/core.db";
    const std::string known = "FROM A KNOWN NODE", bare = "A BARE BURST", unkept = "NO ROW KEPT";
    uint32_t node = 0, other = 0;
    CHECK(s5066::parse_address("1.2.3.4", node) && s5066::parse_address("0.0.1.2", other));
    {
        Core core(db);
        SisLinkConfig cfg;
        cfg.dir = dir;
        SisControllerLink link(cfg);
        link.add("mars", false);

        // The node: one socket, one bind, then its indications.
        const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, link.path_for("mars").c_str(), sizeof a.sun_path - 1);
        if (listener < 0 || ::bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
            ::listen(listener, 1) != 0)
            return 2;
        const timeval limit{5, 0};
        ::setsockopt(listener, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        link.start([](const SisSend&, SisControllerLink::End, uint8_t, const std::string&, bool) {},
                   [](const std::string&) {}, {}, [&](const SisIndication& in) { core.sis_in(in); });
        const int fd = ::accept(listener, nullptr, nullptr);
        if (fd < 0) return 2;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        s5066::Reader reader;
        bool asked = false;
        for (char buf[512]; !asked;) {
            const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n <= 0) return 2;
            for (auto& raw : reader.feed(std::string(buf, static_cast<size_t>(n)))) {
                s5066::Prim p;
                asked = asked || (s5066::parse(raw, p) && p.type == s5066::kBindRequest);
            }
        }
        auto give = [&](const std::string& bytes) {
            CHECK(::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(bytes.size()));
        };
        give(s5066::bind_accepted(13, 2048));
        size_t count = 0;
        auto indicate = [&](uint32_t src, const std::string& data) {
            give(s5066::unidata_indication(0, 13, s5066::kBroadcastAddress, s5066::kNonArqBroadcast, 0, src, data));
            ++count;
            for (int i = 0; i < 500; ++i) {
                {
                    std::lock_guard<std::mutex> g(core.mu_);
                    if (core.rx.size() == count) return true;  // handle_rx: sis_in's last call
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return false;
        };

        CHECK(indicate(node, known));
        CHECK(indicate(0, bare));       // the controller's bare burst: no node named
        CHECK(indicate(other, known));  // the same bytes, from another node
        {
            std::lock_guard<std::mutex> g(core.mu_);
            core.keep_rows = false;
        }
        CHECK(indicate(node, unkept));
        link.stop();
        ::close(fd);
        ::close(listener);

        CHECK(core.decodes.size() == 4);
        if (core.decodes.size() == 4) {
            CHECK(core.decodes[0].sender == "1.2.3.4");
            CHECK(core.decodes[1].sender.empty());
            CHECK(core.decodes[2].sender == "0.0.1.2");
            // The rest of the record is as it was.
            CHECK(core.decodes[0].source == "SIS sis-mars.sock SAP 13" && core.decodes[0].service == "mars" &&
                  core.decodes[0].live && core.decodes[0].bytes == known);
        }
    }
    // Read back after the core is gone: it is on disk.
    Store again(db);
    CHECK((senders(again, known) == std::vector<std::string>{"sender: 5066 node 1.2.3.4, over SIS",
                                                             "sender: 5066 node 0.0.1.2, over SIS"}));
    CHECK(senders(again, bare).empty());
    CHECK(senders(again, unkept).empty());
    std::filesystem::remove_all(dir);
    return check::report("test_sis_sender");
}
