#include "frame.h"

#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace pna {

namespace {
constexpr char SOH = 0x01;
constexpr char EOT = 0x04;
constexpr const char* kMagic = "PNA1";

uint32_t crc_table[256];
bool crc_ready = false;

void init_crc() {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
    crc_ready = true;
}

std::string hex(uint32_t v, int digits) {
    char b[16];
    std::snprintf(b, sizeof b, "%0*X", digits, v);
    return b;
}

bool parse_hex(const std::string& s, size_t digits, uint32_t& out) {
    if (s.size() != digits) return false;
    uint32_t v = 0;
    for (char c : s) {
        v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return false;
    }
    out = v;
    return true;
}

bool parse_len(const std::string& s, size_t& out) {
    if (s.empty() || s.size() > 5) return false;
    size_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

bool valid_id(const std::string& id) {
    if (id.empty() || id.size() > 28) return false;
    for (char c : id)
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return false;
    return true;
}
}  // namespace

bool codec2_700c_clip(const std::string& bytes) {
    constexpr size_t header = 7;
    constexpr size_t frame = 4;
    return bytes.size() > header && bytes.size() <= kMaxBody &&
           bytes.compare(0, 3, "\xc0\xde\xc2") == 0 && bytes[5] == 8 && bytes[6] == 0 &&
           (bytes.size() - header) % frame == 0;
}

std::string melpe_clip_rate(const std::string& bytes) {
    constexpr size_t header = 6;
    constexpr size_t frame_size[] = {7, 11, 7};
    constexpr size_t samples[] = {720, 540, 180};
    constexpr const char* rates[] = {"600", "1200", "2400"};
    if (bytes.size() <= header || bytes.size() > kMaxBody || bytes.compare(0, 5, "MELP\x01") != 0)
        return {};
    const unsigned rate = static_cast<unsigned char>(bytes[5]);
    if (rate >= 3 || (bytes.size() - header) % frame_size[rate] != 0 ||
        (bytes.size() - header) / frame_size[rate] * samples[rate] > 120 * 8000)
        return {};
    return rates[rate];
}

std::string melpe_mode_rate(const std::string& mode) {
    if (mode == "600V" || mode == "1200V" || mode == "2400V")
        return mode.substr(0, mode.size() - 1);
    return {};
}

uint32_t crc32(const void* data, size_t len, uint32_t seed) {
    if (!crc_ready) init_crc();
    uint32_t c = seed ^ 0xFFFFFFFFu;
    const unsigned char* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < len; ++i) c = crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

bool valid_station(const std::string& s) {
    if (s.empty() || s.size() > 16) return false;
    for (char c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return false;
    return true;
}

bool valid_prec(char p) { return p == 'Z' || p == 'O' || p == 'P' || p == 'R'; }

int prec_rank(char p) {
    switch (p) {
        case 'Z': return 0;
        case 'O': return 1;
        case 'P': return 2;
        default: return 3;
    }
}

const char* prec_name(char p) {
    switch (p) {
        case 'Z': return "FLASH";
        case 'O': return "IMMEDIATE";
        case 'P': return "PRIORITY";
        default: return "ROUTINE";
    }
}

std::string encode(const Frame& f) {
    std::string head = std::string(kMagic) + " " + (f.type == FrameType::Ack ? "ACK" : "MSG") + " " +
                       f.id + " " + f.src + " " + f.dst + " " + std::string(1, f.prec) + " " +
                       std::to_string(f.body.size());
    uint32_t hck = crc32(head.data(), head.size()) & 0xFFFF;
    uint32_t crc = crc32(f.body.data(), f.body.size(), crc32(head.data(), head.size()));
    std::string out;
    out.reserve(head.size() + f.body.size() + 20);
    out += SOH;
    out += head;
    out += " " + hex(hck, 4) + " " + hex(crc, 8) + "\n";
    out += f.body;
    out += EOT;
    return out;
}

std::vector<Frame> FrameParser::feed(const std::string& bytes) {
    std::vector<Frame> out;
    buf_ += bytes;
    for (;;) {
        size_t soh = buf_.find(SOH);
        if (soh == std::string::npos) {
            loose_ += buf_;
            buf_.clear();
            break;
        }
        if (soh) {
            loose_ += buf_.substr(0, soh);
            buf_.erase(0, soh);
        }

        size_t nl = buf_.find('\n');
        if (nl == std::string::npos || nl > kMaxHeader) {
            if (nl == std::string::npos && buf_.size() <= kMaxHeader) break;  // wait for more
            buf_.erase(0, 1);
            ++dropped_;
            continue;
        }

        std::istringstream hs(buf_.substr(1, nl - 1));
        std::string magic, type, id, src, dst, prec, len_s, hck_s, crc_s, extra;
        hs >> magic >> type >> id >> src >> dst >> prec >> len_s >> hck_s >> crc_s;
        bool ok = !hs.fail() && !(hs >> extra);
        size_t len = 0;
        uint32_t hck = 0, crc = 0;
        ok = ok && magic == kMagic && (type == "MSG" || type == "ACK") && valid_id(id) &&
             valid_station(src) && valid_station(dst) && prec.size() == 1 && valid_prec(prec[0]) &&
             parse_len(len_s, len) && len <= kMaxBody && parse_hex(hck_s, 4, hck) &&
             parse_hex(crc_s, 8, crc);
        std::string head;
        if (ok) {
            head = magic + " " + type + " " + id + " " + src + " " + dst + " " + prec + " " + len_s;
            ok = (crc32(head.data(), head.size()) & 0xFFFF) == hck;
        }
        if (!ok) {
            buf_.erase(0, 1);
            ++dropped_;
            continue;
        }

        size_t total = nl + 1 + len + 1;
        if (buf_.size() < total) break;  // header is good, body still arriving

        std::string body = buf_.substr(nl + 1, len);
        bool good = buf_[nl + 1 + len] == EOT &&
                    crc32(body.data(), body.size(), crc32(head.data(), head.size())) == crc;
        if (!good) {
            // The header checked, so the length is right: keep the damaged
            // copy and skip past it whole.
            Frame g;
            g.type = type == "ACK" ? FrameType::Ack : FrameType::Msg;
            g.id = id;
            g.src = src;
            g.dst = dst;
            g.prec = prec[0];
            g.body = printable(body);
            if (g.type == FrameType::Msg) garbled_.push_back(std::move(g));
            buf_.erase(0, total);
            ++dropped_;
            continue;
        }

        Frame f;
        f.type = type == "ACK" ? FrameType::Ack : FrameType::Msg;
        f.id = id;
        f.src = src;
        f.dst = dst;
        f.prec = prec[0];
        f.body = body;
        out.push_back(std::move(f));
        buf_.erase(0, total);
    }
    return out;
}

std::vector<Frame> FrameParser::take_garbled() {
    std::vector<Frame> out;
    out.swap(garbled_);
    return out;
}

size_t FrameParser::cut_short() {
    const size_t n = buf_.size();
    if (n) {
        buf_.clear();
        ++dropped_;
    }
    return n;
}

std::string FrameParser::take_loose() {
    std::string out;
    out.swap(loose_);
    return out;
}

std::string printable(const std::string& bytes) {
    std::string out = bytes;
    for (char& c : out) {
        unsigned char u = static_cast<unsigned char>(c);
        if (!(u == '\r' || u == '\n' || u == '\t' || (u >= 0x20 && u < 0x7f))) c = '.';
    }
    return out;
}

}  // namespace pna
