// Shared by the tests of the calls gale-web asked of the core in greybeard-ale
// #17 (setup_status, scanner_trim, capture_audio, rx_log, receivers_status):
// a core on a scratch folder, JSON reading helpers, and a Unix socket that
// stands in for the scanner's control socket. Every value is made up.
#pragma once

#include "../src/api_server.h"
#include "../src/core.h"
#include "../src/json.h"
#include "../src/loopback_modem.h"
#include "check.h"
#include "services_fixture.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rc {

namespace fs = std::filesystem;

inline bool contains(const std::string& s, const std::string& w) { return s.find(w) != std::string::npos; }
inline pna::JsonValue parsed(const std::string& s) {
    pna::JsonValue v;
    pna::parse_json(s, v);
    return v;
}
inline bool okv(const pna::JsonValue& v) {
    auto o = v.get("ok");
    return o && o->type == pna::JsonValue::Type::Bool && o->b;
}
inline std::string str(const pna::JsonValue& v, const std::string& k) {
    auto x = v.get(k);
    return x && x->type == pna::JsonValue::Type::String ? x->s : "";
}
inline bool bl(const pna::JsonValue& v, const std::string& k) {
    auto x = v.get(k);
    return x && x->type == pna::JsonValue::Type::Bool && x->b;
}
inline bool has(const pna::JsonValue& v, const std::string& k) { return v.get(k) != nullptr; }
inline double nm(const pna::JsonValue& v, const std::string& k) {
    auto x = v.get(k);
    return x && x->type == pna::JsonValue::Type::Number ? x->n : -1;
}
inline const pna::JsonValue& sub(const pna::JsonValue& v, const std::string& k) {
    static pna::JsonValue none;
    auto x = v.get(k);
    return x ? *x : none;
}
inline void write(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}
inline void append(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::app) << s;
}
inline std::string api(pna::Core& c, const std::string& line) { return pna::ApiServer::handle(c, line); }

// A scratch folder under the temp dir (TMPDIR), removed when it goes.
struct Scratch {
    fs::path dir;
    explicit Scratch(const std::string& name) {
        dir = fs::temp_directory_path() / (name + "_" + std::to_string(::getpid()));
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

inline std::unique_ptr<pna::Core> make_core(const fs::path& dir, const std::string& call = "STA-A") {
    auto core = std::make_unique<pna::Core>(
        on_mars_link(pna::CoreConfig{call, (dir / (call + ".db")).string(), 3, 1, true}),
        std::make_unique<pna::LoopbackModem>(0));
    core->set_services(test_services());
    return core;
}

// One JSON line in, one line back, on a Unix stream socket: the scanner's
// control socket, or the station controller's. `answer` gets each request line
// (no newline) and returns the reply line; every line is kept.
class FakeSocket {
public:
    FakeSocket(std::string path, std::function<std::string(const std::string&)> answer)
        : path_(std::move(path)), answer_(std::move(answer)) {
        sockaddr_un a{};
        // A longer path is cut short with no error, and every check after it
        // fails for a reason it doesn't give: say it, and stop.
        if (path_.size() >= sizeof a.sun_path) {
            std::fprintf(stderr, "fake socket path is %zu bytes, over the %zu a Unix socket takes: set a shorter TMPDIR (%s)\n",
                         path_.size(), sizeof a.sun_path - 1, path_.c_str());
            std::exit(1);
        }
        ::unlink(path_.c_str());
        fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, path_.c_str(), sizeof a.sun_path - 1);
        ::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a);
        ::listen(fd_, 8);
        th_ = std::thread([this] { run(); });
    }
    ~FakeSocket() {
        stop_ = true;
        ::shutdown(fd_, SHUT_RDWR);
        ::close(fd_);
        th_.join();
        ::unlink(path_.c_str());
    }
    std::vector<std::string> lines() {
        std::lock_guard<std::mutex> g(mu_);
        return lines_;
    }

private:
    void run() {
        while (!stop_) {
            int c = ::accept(fd_, nullptr, nullptr);
            if (c < 0) continue;
            std::string line;
            char buf[1024];
            while (line.find('\n') == std::string::npos) {
                ssize_t n = ::recv(c, buf, sizeof buf, 0);
                if (n <= 0) break;
                line.append(buf, static_cast<size_t>(n));
            }
            while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
            std::string r;
            {
                std::lock_guard<std::mutex> g(mu_);
                lines_.push_back(line);
                r = answer_(line);
            }
            r += "\n";
            ::send(c, r.data(), r.size(), MSG_NOSIGNAL);
            ::close(c);
        }
    }
    std::string path_;
    std::function<std::string(const std::string&)> answer_;
    int fd_ = -1;
    std::thread th_;
    std::atomic<bool> stop_{false};
    std::mutex mu_;
    std::vector<std::string> lines_;
};

}  // namespace rc
