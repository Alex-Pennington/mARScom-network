// --rx-service on the link it was given (phoenix_nest_mars#22).
//
// 1. A loopback pair reads no capture on any --link, so it keeps the
//    --rx-service it was given: --check says nothing is ignored, and traffic
//    the running pair hears is in that service.
// 2. A station's burst link reads captures: its heard traffic takes its
//    capture's channel's service, and --rx-service is ignored, as before.
//
// Every call here is made up.
#include "../src/json.h"
#include "check.h"
#include "services_fixture.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using namespace pna;

static const std::string kBuild = PNA_BUILD_DIR;
static const char* kIgnored = "rx-service: ignored on link";

static bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

// Every wait is for something that must happen, so its limit only ends a run
// that has failed. A slow computer gets far longer than `ms`; a fast one goes
// on as soon as the thing has happened.
static constexpr int kSlowMs = 3600000;
static bool wait_for(const std::function<bool()>& cond, int ms = 10000) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(ms, kSlowMs));
    while (std::chrono::steady_clock::now() < end) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return cond();
}

static std::string run(const std::string& cmd) {
    std::string out;
    FILE* p = ::popen((cmd + " 2>&1").c_str(), "r");
    if (!p) return out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    ::pclose(p);
    return out;
}

// Two free ports in a row: the pair's A and B.
static uint16_t free_port_pair() {
    for (int tries = 0; tries < 50; ++tries) {
        int s = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
        socklen_t len = sizeof sa;
        ::getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len);
        uint16_t p = ntohs(sa.sin_port);
        ::close(s);
        if (p >= 65535) continue;
        int t = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in sb = sa;
        sb.sin_port = htons(static_cast<uint16_t>(p + 1));
        bool free = ::bind(t, reinterpret_cast<sockaddr*>(&sb), sizeof sb) == 0;
        ::close(t);
        if (free) return p;
    }
    return 0;
}

static std::string api(uint16_t port, const std::string& args) {
    return run(kBuild + "/appliance-cli --port " + std::to_string(port) + " api " + args);
}

// Every received message's service in a list reply.
static std::vector<std::string> received_services(const std::string& reply) {
    std::vector<std::string> out;
    JsonValue v;
    if (!parse_json(reply, v)) return out;
    const JsonValue* a = v.get("messages");
    if (!a || !a->is_array()) return out;
    for (auto& m : a->arr) {
        const JsonValue* dir = m.get("direction");
        const JsonValue* w = m.get("service");
        if (dir && dir->type == JsonValue::Type::String && dir->s == "in" && w && w->type == JsonValue::Type::String)
            out.push_back(w->s);
    }
    return out;
}

static std::string pair_args(const fs::path& dir, const std::string& tables) {
    return " --loopback-pair TEST-LA,TEST-LB --loopback-bps 0 --db-dir " + (dir / "db").string() + " --services-dir " +
           tables + " --services-unlocked --services mars --rx-service mars";
}

static void check_says(const fs::path& dir, const std::string& tables) {
    // The pair, on the default link (burst) and on controller: nothing ignored.
    for (const char* link : {"", " --link burst", " --link controller"}) {
        const std::string out = run(kBuild + "/appliance-core --check" + pair_args(dir / "check", tables) + link);
        CHECK(!has(out, kIgnored));
        if (has(out, kIgnored)) std::cerr << "  pair" << link << ": " << out << "\n";
    }
    // A station's burst link reads captures: --rx-service is ignored there.
    fs::create_directories(dir / "captures");
    const std::string out = run(kBuild + "/appliance-core --check --station TEST-LA --link burst --tx-mode 600S --captures " +
                                (dir / "captures").string() + " --db-dir " + (dir / "station").string() +
                                " --services-dir " + tables + " --services-unlocked --rx-service mars");
    CHECK(has(out, std::string(kIgnored) + " burst"));
    if (!has(out, std::string(kIgnored) + " burst")) std::cerr << "  station burst: " << out << "\n";
}

static void pair_hears_in_its_service(const fs::path& dir, const std::string& tables) {
    const uint16_t port = free_port_pair();
    CHECK(port != 0);
    if (!port) return;
    const fs::path log = dir / "pair.log";
    fs::create_directories(dir);
    pid_t pid = ::fork();
    if (pid == 0) {
        int lf = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        ::dup2(lf, 1);
        ::dup2(lf, 2);
        if (::chdir(dir.c_str()) != 0) _exit(127);
        std::string exe = kBuild + "/appliance-core";
        std::vector<std::string> a = {exe,           "--loopback-pair", "TEST-LA,TEST-LB",
                                      "--loopback-bps", "0",            "--db-dir",
                                      (dir / "db").string(), "--api-port", std::to_string(port),
                                      "--services-dir", tables,         "--services-unlocked",
                                      "--services",  "mars",            "--rx-service",
                                      "mars"};
        std::vector<char*> av;
        for (auto& s : a) av.push_back(const_cast<char*>(s.c_str()));
        av.push_back(nullptr);
        ::execv(exe.c_str(), av.data());
        _exit(127);
    }
    const uint16_t a_port = port, b_port = static_cast<uint16_t>(port + 1);
    CHECK(wait_for([&] { return has(api(a_port, "status"), "\"ok\":true") && has(api(b_port, "status"), "\"ok\":true"); }));
    // Each core starts in EMCON: the operator's y, by the CLI as he gives it.
    for (uint16_t p : {a_port, b_port}) {
        const std::string q = api(p, "emcon on=N"), key = "\"prepare_id\":\"";
        CHECK(has(q, "\"emcon\":true") && has(q, key));
        if (!has(q, key)) continue;
        const std::string id = q.substr(q.find(key) + key.size(), 16);
        CHECK(has(api(p, "emcon on=N confirm=Y prepare_id=" + id), "\"emcon\":false"));
    }
    const std::string sent =
        api(a_port, "send to=TEST-LB service=mars 'body=TEST-LB-CM DE TEST-LA-CM // HEARD IN ITS SERVICE // 1200Z K'");
    CHECK(has(sent, "\"ok\":true"));
    if (!has(sent, "\"ok\":true")) std::cerr << "  send: " << sent << "\n";
    std::vector<std::string> svcs;
    CHECK(wait_for([&] {
        svcs = received_services(api(b_port, "list"));
        return !svcs.empty();
    }));
    for (auto& s : svcs) CHECK(s == "mars");
    ::kill(pid, SIGTERM);
    int st = 0;
    for (int i = 0; i < 100 && ::waitpid(pid, &st, WNOHANG) == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ::kill(pid, SIGKILL);
    ::waitpid(pid, &st, 0);
    const std::string text = run("cat " + log.string());
    CHECK(!has(text, kIgnored));
    if (check::failures() > 0) std::cerr << "  pair log:\n" << text << "\n";
}

int main() {
    fs::path dir = fs::temp_directory_path() / ("pna_rxsvc_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string tables = test_services_dir();
    check_says(dir, tables);
    pair_hears_in_its_service(dir / "live", tables);
    fs::remove_all(dir);
    return check::report("test_rx_service_link");
}
