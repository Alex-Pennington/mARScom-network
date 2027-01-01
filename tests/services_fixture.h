// The service tables the tests route by: tests/fixtures/services, in the
// format of greybeard-ale docs/services.md (amateur as it ships; mars with
// the structure and made-up values only). They are the test user's, not
// root's, so the loader's root check is lifted here only.
#pragma once

#include "../src/core.h"
#include "../src/services.h"
#include "emcon_release.h"

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#ifndef PNA_SOURCE_DIR
#error "PNA_SOURCE_DIR is set by CMakeLists.txt for every test"
#endif

// The tables as the checkout holds them. Git keeps no mode but the exec bit, so
// a checkout made under umask 0002 has them group-writable, and the loader
// refuses such a file. The tests load a copy instead.
inline std::string test_services_source_dir() { return std::string(PNA_SOURCE_DIR) + "/tests/fixtures/services"; }

// Some routing cases use synthetic identities outside the shipped call pattern.
inline std::string test_identity_pattern(std::string table) {
    const auto start = table.find("\"call_pattern\": \"");
    const auto end = table.find("\",\n", start);
    table.replace(start, end - start + 1, "\"call_pattern\": \"^TEST[A-Z0-9]+$\"");
    return table;
}

// An explicit test policy for cases that exercise an ID-bearing service with
// no automatic data sends.
inline std::string test_amateur_key_policy(std::string table) {
    const auto modes = table.find("[", table.find("\"automatic_modes\""));
    table.replace(modes, table.find("]", modes) - modes + 1, R"(["ale"])");
    const auto id = table.find("null", table.find("\"station_id\""));
    table.replace(id, 4, R"({"interval_s":600,"margin_s":30,"form":"cw","wpm":20,"tone_hz":1000,
                            "level_dbfs":-10,"gap_s":0.3,"counts":["air","first"]})");
    return table;
}

inline std::shared_ptr<const pna::Services> test_services_with_amateur_key_policy(bool synthetic_identity = false,
                                                                                 bool follow_on = false) {
    const auto read = [](const std::string& service) {
        std::ifstream in(test_services_source_dir() + "/" + service + ".json");
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    auto amateur = test_amateur_key_policy(read("amateur"));
    if (follow_on) {
        const auto mode = amateur.find('"', amateur.find('[', amateur.find("\"automatic_modes\"")));
        amateur.insert(mode, "\"ale_follow_on\",");
    }
    if (synthetic_identity) amateur = test_identity_pattern(std::move(amateur));
    return pna::Services::from_texts({{"amateur", amateur}, {"mars", read("mars")}}, nullptr);
}

// The same tables with a message format left out of the mars one, so that the
// queue refuses a message of that format.
inline std::shared_ptr<const pna::Services> test_services_without(const std::vector<std::string>& formats) {
    const auto read = [](const std::string& service) {
        std::ifstream in(test_services_source_dir() + "/" + service + ".json");
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    std::string mars = read("mars");
    for (const std::string& f : formats)
        if (const auto at = mars.find("\"" + f + "\", "); at != std::string::npos) mars.erase(at, f.size() + 4);
    return pna::Services::from_texts({{"amateur", read("amateur")}, {"mars", mars}}, nullptr);
}

// A copy of the fixture tables, mode 0644, in this process's own temp
// directory: the tests never depend on the checkout's umask. The loader stays
// as strict as on a station. Removed when the process ends.
inline std::string test_services_dir() {
    namespace fs = std::filesystem;
    struct Copy {
        fs::path dir;
        Copy() {
            dir = fs::temp_directory_path() / ("pna-svc-" + std::to_string(::getpid()));
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);
            for (auto& e : fs::directory_iterator(test_services_source_dir())) {
                if (e.path().extension() != ".json") continue;
                fs::path to = dir / e.path().filename();
                fs::copy_file(e.path(), to, fs::copy_options::overwrite_existing);
                fs::permissions(to, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                                        fs::perms::others_read);
            }
        }
        ~Copy() {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    };
    static Copy c;
    return c.dir.string();
}

inline std::shared_ptr<const pna::Services> test_services() {
    static std::shared_ptr<const pna::Services> s = [] {
        pna::Services::Options o;
        o.require_root = false;
        std::vector<std::string> refused;
        return std::shared_ptr<const pna::Services>(pna::Services::load(test_services_dir(), o, &refused));
    }();
    return s;
}

// A channel-less test link (loopback, STANAG 5066, Appendix A) carries the
// fixture's MARS traffic: what it hears is of that service (--rx-service).
inline pna::CoreConfig on_mars_link(pna::CoreConfig c) {
    c.rx_service = "mars";
    return c;
}
