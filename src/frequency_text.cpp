// See frequency_text.h.
#include "frequency_text.h"

#include <cctype>
#include <string>

namespace pna {

bool looks_like_frequency(const std::string& raw) {
    std::string s = raw;
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    size_t n = s.size();
    for (size_t i = 0; i < n; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) continue;
        if (i > 0 && (std::isalnum(static_cast<unsigned char>(s[i - 1])) || s[i - 1] == '.')) continue;
        size_t j = i;
        while (j < n && std::isdigit(static_cast<unsigned char>(s[j]))) ++j;
        size_t int_digits = j - i, dec = 0;
        if (j + 1 < n && s[j] == '.' && std::isdigit(static_cast<unsigned char>(s[j + 1]))) {
            size_t k = j + 1;
            while (k < n && std::isdigit(static_cast<unsigned char>(s[k]))) ++k;
            dec = k - j - 1;
            j = k;
        }
        size_t u = j;
        while (u < n && s[u] == ' ') ++u;
        auto unit = [&](const char* w) {
            size_t len = std::char_traits<char>::length(w);
            return s.compare(u, len, w) == 0 && (u + len == n || !std::isalpha(static_cast<unsigned char>(s[u + len])));
        };
        if (unit("MHZ") || unit("KHZ") || unit("HZ") || unit("MC") || unit("KC")) return true;
        if (dec >= 3 && int_digits <= 2) return true;
        if (dec >= 1 && (int_digits == 4 || int_digits == 5)) return true;
        i = j;
    }
    for (size_t p = s.find("FREQ"); p != std::string::npos; p = s.find("FREQ", p + 1)) {
        size_t q = p + 4;
        while (q < n && std::isalpha(static_cast<unsigned char>(s[q]))) ++q;
        while (q < n && (s[q] == ' ' || s[q] == ':' || s[q] == '=')) ++q;
        if (q < n && std::isdigit(static_cast<unsigned char>(s[q]))) return true;
    }
    return false;
}

}  // namespace pna
