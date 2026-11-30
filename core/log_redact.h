#pragma once
// Steam IDs never reach a log file in full: every line the core writes (its own and every mod's) passes through
// redact_steam_ids, which keeps the first 4 digits of each Steam ID and replaces the rest with "...".
// SteamID64 in decimal: 17 digits starting 7656119 / 7656120 (individual accounts) -> 7656...
// SteamID64 in hex: 16 hex digits starting 0110000 (individual accounts) -> 0110...
// SteamID3: [U:1:<account>] -> [U:1:1234...]
// A run is only matched on its own (not inside a longer run of digits), so other numbers are left alone.
#include <cctype>
#include <cstring>
#include <string>
#include <string_view>

namespace swml_log {

inline bool is_hex(char c) { return isxdigit(static_cast<unsigned char>(c)) != 0; }
inline bool is_dec(char c) { return c >= '0' && c <= '9'; }

// `in` with every Steam ID shortened to its first 4 digits
inline std::string redact_steam_ids(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        const char c = in[i];
        // [U:1:<digits>]
        if (c == '[' && in.substr(i, 5) == "[U:1:") {
            size_t j = i + 5;
            while (j < in.size() && is_dec(in[j])) ++j;
            if (j > i + 5) {
                const size_t digits = j - (i + 5);
                out.append(in.substr(i, 5));
                out.append(in.substr(i + 5, digits < 4 ? digits : 4));
                if (digits > 4) out.append("...");
                i = j;
                continue;
            }
        }
        if (is_hex(c) && (i == 0 || !is_hex(in[i - 1]))) {
            size_t dec = i, hex = i;
            while (dec < in.size() && is_dec(in[dec])) ++dec;
            while (hex < in.size() && is_hex(in[hex])) ++hex;
            const std::string_view run_dec = in.substr(i, dec - i), run_hex = in.substr(i, hex - i);
            const bool steam64 = dec == hex && run_dec.size() == 17 &&
                                 (run_dec.starts_with("7656119") || run_dec.starts_with("7656120"));
            const bool steam64_hex = run_hex.size() == 16 && run_hex.starts_with("0110000");
            if (steam64 || steam64_hex) {
                out.append(in.substr(i, 4));
                out.append("...");
                i = steam64 ? dec : hex;
                continue;
            }
            // not a Steam ID: copy the whole run, so its tail isn't matched as a run of its own
            out.append(run_hex);
            i = hex;
            continue;
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

} // namespace swml_log
