// phoenix_nest_mars#32: raw send checks and preserves payload_mode and transport,
// using the same service and transport rules as compose_send.
#include "../src/gale_key.h"
#include "../src/s5066_client.h"
#include "radio_calls_fixture.h"

using namespace rc;

namespace {

std::string replace_all(std::string s, const std::string& a, const std::string& b) {
    for (size_t at = s.find(a); at != std::string::npos; at = s.find(a, at + b.size())) s.replace(at, a.size(), b);
    return s;
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

const std::string kNotOffered = "payload mode is not offered by the message's service";
const std::string kBadTransport = "transport must be arq or non-arq";

}  // namespace

int main() {
    Scratch s("pna_send_mode");

    // MARS offers four payload modes and the codec2 voice profile; amateur offers none.
    std::string mars = slurp(test_services_source_dir() + "/mars.json");
    mars = replace_all(mars, R"("waveforms": ["110a"])",
                       R"("waveforms": ["110a"], "payload_modes": ["600S", "75S", "75L", "1200S"], )"
                       R"("voice_modes": ["codec2-700c"])");
    std::string amateur = slurp(test_services_source_dir() + "/amateur.json");
    const auto modes = amateur.find('[', amateur.find("\"payload_modes\""));
    amateur.replace(modes, amateur.find(']', modes) - modes + 1, "[]");
    std::vector<std::string> refused;
    auto tables = pna::Services::from_texts({{"mars", mars}, {"amateur", amateur}}, &refused);
    CHECK(refused.empty() && tables->find("mars") && tables->find("mars")->payload_modes.size() == 4);
    CHECK(tables->find("amateur") && tables->find("amateur")->payload_modes.empty());

    auto core = std::make_unique<pna::Core>(
        on_mars_link(pna::CoreConfig{"STA-A", (s.dir / "STA-A.db").string(), 3, 1, true}),
        std::make_unique<pna::LoopbackModem>(0));
    core->set_services(tables);
    // A station controller link: a mode is the controller's to send. Never
    // started or connected here: nothing keys, the queue is what is read.
    pna::SisLinkConfig sc;
    sc.dir = s.dir.string();
    auto gk = std::make_shared<pna::GaleKey>(std::make_shared<pna::GaleKeySocket>((s.dir / "gk.sock").string(), 200),
                                             (s.dir / "outbox").string());
    gk->set_sis(std::make_shared<pna::SisControllerLink>(sc));
    core->set_gale_key(gk);

    auto queued = [&] { return core->status().counts.queued; };
    auto row = [&](const std::string& reply) {
        pna::JsonValue v = parsed(reply);
        if (!okv(v)) std::cout << "  refused: " << reply << "\n";
        auto m = core->get(str(v, "id"));
        return m ? *m : pna::Message{};
    };
    auto error_of = [&](const std::string& reply) {
        pna::JsonValue v = parsed(reply);
        return okv(v) ? std::string("(ok)") : str(v, "error");
    };

    // ---- send: the mode and the transport reach the queued message ----------
    {
        auto m = row(api(*core, R"({"cmd":"send","service":"mars","to":"STA-B","body":"SLOW ONE","payload_mode":"75S"})"));
        CHECK(m.payload_mode == "75S" && m.transport.empty() && m.world == "mars");
        m = row(api(*core, R"({"cmd":"send","service":"mars","to":"STA-B","body":"FAST ONE","payload_mode":"1200S",)"
                           R"("transport":"arq"})"));
        CHECK(m.payload_mode == "1200S" && m.transport == "arq");
        m = row(api(*core, R"({"cmd":"send","service":"mars","to":"STA-B","body":"LONG ONE","payload_mode":"75L",)"
                           R"("transport":"non-arq"})"));
        CHECK(m.payload_mode == "75L" && m.transport == "non-arq");
        // None named: as before, both left to the controller.
        m = row(api(*core, R"({"cmd":"send","service":"mars","to":"STA-B","body":"AS BEFORE"})"));
        CHECK(!m.id.empty() && m.payload_mode.empty() && m.transport.empty());
        m = row(api(*core, R"({"cmd":"send","service":"mars","to":"STA-B","body":"EMPTY","payload_mode":"","transport":""})"));
        CHECK(!m.id.empty() && m.payload_mode.empty() && m.transport.empty());
    }

    // ---- send: refused in compose_send's own words, nothing queued ----------
    {
        const auto before = queued();
        const std::string off_list =
            api(*core, R"({"cmd":"send","service":"mars","to":"STA-B","body":"X","payload_mode":"2400L"})");
        CHECK(error_of(off_list) == kNotOffered);
        // compose_send, with a form that is ready, refuses the same mode in the same words.
        const std::string comspot = R"({"cmd":"compose_send","service":"mars","to_station":"STA-B","template":"COMSPOT",)"
                                    R"("procedure":"ACP127_PLAINDRESS","routing":"UHAAAA","to":"UHAAAA/TEST NET",)"
                                    R"("area":"AREA 1","remarks":"TEST",)";
        CHECK(error_of(api(*core, comspot + R"("payload_mode":"2400L"})")) == error_of(off_list));
        CHECK(error_of(api(*core, R"({"cmd":"send","service":"amateur","to":"TEST-HM1","body":"X","payload_mode":"75S"})")) ==
              kNotOffered);
        const std::string bad_t = api(*core, R"({"cmd":"send","service":"mars","to":"STA-B","body":"X","transport":"fast"})");
        CHECK(error_of(bad_t) == kBadTransport);
        CHECK(error_of(api(*core, comspot + R"("transport":"fast"})")) == error_of(bad_t));
        CHECK(queued() == before);
        // The same form with an offered mode goes, so the refusal above was the mode's.
        auto c = row(api(*core, comspot + R"("payload_mode":"75S"})"));
        CHECK(c.payload_mode == "75S");
    }

    return check::report("test_send_payload_mode");
}
