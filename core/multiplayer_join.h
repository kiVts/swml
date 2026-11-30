#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace swml_join {

// What a host lets in. All off by default (swml.ini [server]).
struct Rules {
    bool allow_mismatching_mods = false;
    bool allow_vanilla_clients = false;
    bool allow_mismatching_swml = false;
    bool allow_clientside_mods = true; // players may run mods the host doesn't, if they don't take part in multiplayer
};

// A host's join settings: its rules and message of the day.
struct HostSettings {
    Rules rules;
    std::string motd;
    bool password_required = false; // the game asks joining players for a password (dedicated: server_config.xml)
    std::string password;           // that password (dedicated server only; never sent, only checked against a proof)
};

// Who needs a mod in a multiplayer game (mod.ini multiplayer=): local changes only its own PC; host is needed only by
// the host; both_or_host works on the host alone or on both; everyone must run on every PC.
enum class Scope : uint8_t { local, host, both_or_host, everyone };
inline Scope scope_of(const std::string& manifest_value)
{
    if (manifest_value.empty() || manifest_value == "local") return Scope::local;
    if (manifest_value == "host") return Scope::host;
    if (manifest_value == "both_or_host") return Scope::both_or_host;
    return Scope::everyone; // everyone, or a value this core doesn't know: the strict reading
}
struct Mod {
    std::string id, version;
    Scope scope = Scope::everyone;
    bool operator==(const Mod&) const = default;
};

enum class Role : uint8_t { unknown = 0, host = 1, joiner = 2 };
enum class Decision : uint8_t { none = 0, connect = 1, cancel = 2 };
enum class Verdict : uint8_t { none = 0, accepted = 1, refused = 2 };

struct Info {
    Role role = Role::unknown;
    std::string swml;
    std::string motd;  // host only
    Rules rules;       // host only
    std::vector<Mod> mods;
    // Host only: how the host classes the mods only the joining player runs (from its own copies of them and the
    // mod index, never from the player's word). The comparison uses these for those mods.
    std::vector<std::pair<std::string, Scope>> scopes;
    bool knows_joiner = false; // host only: it has the joining player's mod list, so `scopes` is complete
    bool password_required = false; // host only: its game asks for a password (the dialog then waits for it)
    Decision decision = Decision::none; // joiner only
    Verdict verdict = Verdict::none;    // host only
    std::string refusal;                // host only, with verdict refused: why (shown to the player under its own heading)
    std::string proof;
};
inline constexpr char kProofLabel[] = "SWML join password v1";

inline constexpr char magic[] = "SWMLINFO";
inline constexpr uint16_t format = 1;
inline constexpr size_t max_bytes = 16 * 1024, max_mods = 256, max_motd = 300, max_refusal = 600, max_field = 64;

namespace detail {
inline std::string escape(const std::string& s)
{
    std::string out;
    for (char c : s) {
        if (c == '%') out += "%25";
        else if (c == '\n') out += "%0A";
        else if (c == '\r') out += "%0D";
        else if (c == '|') out += "%7C";
        else out += c;
    }
    return out;
}
inline int hex(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
inline std::string unescape(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int a = hex(s[i + 1]), b = hex(s[i + 2]);
            if (a >= 0 && b >= 0) { out += char(a * 16 + b); i += 2; continue; }
        }
        out += s[i];
    }
    return out;
}
// Length of the valid UTF-8 sequence at s[i] (1..4), 0 when it isn't one (overlong, surrogate, past U+10FFFF, cut).
inline size_t utf8_sequence(const std::string& s, size_t i)
{
    const auto byte = [&](size_t k) { return static_cast<unsigned char>(s[k]); };
    const unsigned char c = byte(i);
    if (c < 0x80) return 1;
    size_t n = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
    if (!n || i + n > s.size()) return 0;
    for (size_t k = 1; k < n; ++k)
        if ((byte(i + k) & 0xc0) != 0x80) return 0;
    const unsigned char d = byte(i + 1);
    if ((c == 0xe0 && d < 0xa0) || (c == 0xed && d > 0x9f) || (c == 0xf0 && d < 0x90) || (c == 0xf4 && d > 0x8f)) return 0;
    return n;
}
inline constexpr size_t max_lines = 10; // shown text: at most this many lines, at most one blank line in a row
// Text a peer sent, made safe to show: valid UTF-8 only (anything else becomes '?'), no control characters, at most
// max_lines lines without runs of blank ones, at most `limit` bytes (cut on a UTF-8 boundary).
inline std::string clean(const std::string& s, size_t limit)
{
    std::string out;
    size_t lines = 1, newlines_in_row = 0;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '\n') {
            ++i;
            if (out.empty() || newlines_in_row >= 2 || lines >= max_lines) continue;
            out += '\n';
            ++newlines_in_row;
            ++lines;
            continue;
        }
        const size_t n = utf8_sequence(s, i);
        if (!n) { out += '?'; ++i; newlines_in_row = 0; continue; }
        if (n == 1 && (c < 0x20 || c == 0x7f)) { ++i; continue; }
        if (n == 2 && c == 0xc2 && static_cast<unsigned char>(s[i + 1]) < 0xa0) { i += 2; continue; } // C1 controls
        out.append(s, i, n);
        i += n;
        newlines_in_row = 0;
    }
    while (!out.empty() && out.back() == '\n') out.pop_back();
    if (out.size() > limit) {
        size_t cut = limit;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xc0) == 0x80) --cut;
        out.resize(cut);
    }
    return out;
}
inline bool token(const std::string& s)
{
    if (s.empty() || s.size() > max_field) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-' || c == '+';
    });
}
} // namespace detail

inline constexpr char kScopeCodes[] = {'L', 'H', 'B', 'E'};
inline std::string encode(const Info& info)
{
    using detail::escape;
    std::string out(magic, 8);
    out += char(format & 0xff);
    out += char(format >> 8);
    out += "role=" + std::to_string(int(info.role)) + "\n";
    out += "swml=" + escape(info.swml) + "\n";
    if (info.role == Role::host) {
        out += "motd=" + escape(info.motd.substr(0, max_motd)) + "\n";
        out += std::string("rules=") + (info.rules.allow_mismatching_mods ? 'M' : '-') + (info.rules.allow_vanilla_clients ? 'V' : '-') +
               (info.rules.allow_mismatching_swml ? 'S' : '-') + (info.rules.allow_clientside_mods ? 'C' : '-') + "\n";
        out += "verdict=" + std::to_string(int(info.verdict)) + "\n";
        if (info.knows_joiner) out += "seen=1\n";
        if (info.password_required) out += "password=1\n";
        if (info.verdict == Verdict::refused) out += "refusal=" + escape(info.refusal.substr(0, max_refusal)) + "\n";
    } else {
        out += "decision=" + std::to_string(int(info.decision)) + "\n";
        if (info.proof.size() == 64) out += "proof=" + info.proof + "\n";
    }
    size_t scope_count = 0;
    for (const auto& [id, scope] : info.scopes) {
        if (scope_count++ == max_mods) break;
        out += "scope=" + escape(id) + "|" + kScopeCodes[int(scope) & 3] + "\n";
    }
    size_t count = 0;
    for (const auto& m : info.mods) {
        if (count++ == max_mods) break;
        out += "mod=" + escape(m.id) + "|" + escape(m.version) + "|" + kScopeCodes[int(m.scope) & 3] + "\n";
    }
    return out;
}

inline bool is_info(const void* data, size_t size)
{
    return data && size >= 10 && size <= max_bytes && std::memcmp(data, magic, 8) == 0;
}

// false: not a join-details packet, or one this core can't read (it is then ignored).
inline bool decode(const void* data, size_t size, Info& info)
{
    if (!is_info(data, size)) return false;
    const auto* bytes = static_cast<const uint8_t*>(data);
    if (uint16_t(bytes[8] | (uint16_t(bytes[9]) << 8)) != format) return false;
    info = {};
    const std::string body(reinterpret_cast<const char*>(bytes) + 10, size - 10);
    size_t begin = 0;
    bool have_role = false;
    while (begin < body.size()) {
        size_t end = body.find('\n', begin);
        if (end == std::string::npos) end = body.size();
        const std::string line = body.substr(begin, end - begin);
        begin = end + 1;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "role") {
            const int r = std::atoi(value.c_str());
            if (r != 1 && r != 2) return false;
            info.role = Role(r);
            have_role = true;
        } else if (key == "swml") {
            const auto v = detail::unescape(value);
            info.swml = detail::token(v) ? v : "";
        } else if (key == "motd") {
            info.motd = detail::clean(detail::unescape(value), max_motd);
        } else if (key == "rules" && value.size() == 4) {
            info.rules = {value[0] == 'M', value[1] == 'V', value[2] == 'S', value[3] == 'C'};
        } else if (key == "scope" && info.scopes.size() < max_mods) {
            const size_t bar = value.find('|');
            if (bar == std::string::npos) continue;
            const std::string id = detail::unescape(value.substr(0, bar)), s = value.substr(bar + 1);
            if (!detail::token(id)) continue;
            info.scopes.emplace_back(id, s == "L" ? Scope::local : s == "H" ? Scope::host : s == "B" ? Scope::both_or_host : Scope::everyone);
        } else if (key == "decision") {
            const int d = std::atoi(value.c_str());
            info.decision = d >= 0 && d <= 2 ? Decision(d) : Decision::none;
        } else if (key == "verdict") {
            const int v = std::atoi(value.c_str());
            info.verdict = v >= 0 && v <= 2 ? Verdict(v) : Verdict::none;
        } else if (key == "password") {
            info.password_required = value == "1";
        } else if (key == "seen") {
            info.knows_joiner = value == "1";
        } else if (key == "proof") {
            if (value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos) info.proof = value;
        } else if (key == "refusal") {
            info.refusal = detail::clean(detail::unescape(value), max_refusal);
        } else if (key == "mod" && info.mods.size() < max_mods) {
            const size_t a = value.find('|'), b = a == std::string::npos ? a : value.find('|', a + 1);
            if (b == std::string::npos) continue;
            const std::string s = value.substr(b + 1);
            const Scope scope = s == "L" ? Scope::local : s == "H" ? Scope::host : s == "B" ? Scope::both_or_host : Scope::everyone;
            Mod m{detail::unescape(value.substr(0, a)), detail::unescape(value.substr(a + 1, b - a - 1)), scope};
            if (!detail::token(m.id) || (!m.version.empty() && !detail::token(m.version))) continue;
            if (std::any_of(info.mods.begin(), info.mods.end(), [&](const Mod& o) { return o.id == m.id; })) continue;
            info.mods.push_back(std::move(m));
        }
    }
    return have_role;
}

// --- comparison ---------------------------------------------------------------------------------------------
enum class Status : uint8_t {
    match,     // both run it, same version
    different, // both run it, other versions
    missing,   // the host runs it, the joining player doesn't
    extra      // the joining player runs it, the host doesn't
};
struct Row {
    std::string name; // "SWML" or the mod id
    std::string host, joiner; // versions; empty = not running there
    Status status = Status::match;
    Scope scope = Scope::everyone;
    bool blocking = false; // this difference breaks "exact mod match" (SWML has its own rule)
};
struct Comparison {
    std::vector<Row> rows; // SWML first, then mods by how strictly they must match (everyone ... local), by name
    bool swml_differs = false, mods_differ = false;
    bool joiner_unknown = false; // the joining player's SWML predates join details: its mods aren't known
};

// Whether a difference in a mod of this scope keeps a player out: everyone must match exactly; both_or_host only
// when both run it at other versions; host and local never.
// A mod only the joining player runs blocks too when the host allows no client-side mods.
inline bool blocking(Scope scope, Status status, const Rules& rules)
{
    if (status == Status::match) return false;
    if (status == Status::extra && !rules.allow_clientside_mods) return true;
    if (scope == Scope::everyone) return true;
    return scope == Scope::both_or_host && status == Status::different;
}

// `joiner` null: an older SWML that sends no join details (version and mods unknown: every mod counts as missing).
inline Comparison compare(const Info& host, const Info* joiner)
{
    Comparison c;
    Row swml{"SWML", host.swml, joiner ? joiner->swml : std::string()};
    c.joiner_unknown = !joiner;
    c.swml_differs = !joiner || joiner->swml.empty() || host.swml != joiner->swml;
    swml.status = c.swml_differs ? (joiner ? Status::different : Status::missing) : Status::match;
    c.rows.push_back(swml);
    std::vector<Row> mods;
    for (const auto& m : host.mods) {
        const Mod* other = nullptr;
        if (joiner)
            for (const auto& o : joiner->mods) if (o.id == m.id) other = &o;
        Row r{m.id, m.version, other ? other->version : std::string()};
        r.status = !other ? Status::missing : other->version == m.version ? Status::match : Status::different;
        r.scope = other ? std::max(m.scope, other->scope) : m.scope; // the stricter of the two declarations
        r.blocking = blocking(r.scope, r.status, host.rules);
        mods.push_back(r);
    }
    if (joiner)
        for (const auto& o : joiner->mods) {
            if (std::any_of(host.mods.begin(), host.mods.end(), [&](const Mod& m) { return m.id == o.id; })) continue;
            // The host's classification when it sent one; the player's own claim only until then (the dialog
            // updates when the host's arrives, and the host always judges with its own).
            Scope scope = o.scope;
            for (const auto& [id, s] : host.scopes) if (id == o.id) scope = s;
            Row r{o.id, {}, o.version, Status::extra, scope};
            r.blocking = blocking(r.scope, r.status, host.rules);
            mods.push_back(r);
        }
    std::sort(mods.begin(), mods.end(), [](const Row& a, const Row& b) {
        return a.scope != b.scope ? a.scope > b.scope : a.name < b.name;
    });
    c.rows.insert(c.rows.end(), mods.begin(), mods.end());
    c.mods_differ = std::any_of(c.rows.begin() + 1, c.rows.end(), [](const Row& r) { return r.blocking; });
    return c;
}

// Why the host's rules refuse this player, one sentence per broken rule; empty: the rules let them in.
inline std::vector<std::string> problems(const Info& host, const Comparison& c)
{
    std::vector<std::string> out;
    if (c.swml_differs && !host.rules.allow_mismatching_swml) {
        if (c.joiner_unknown || c.rows[0].joiner.empty())
            out.push_back("This server requires SWML " + host.swml + ". Your SWML is older; update it in the SWML launcher.");
        else
            out.push_back("This server requires SWML " + host.swml + ". You have " + c.rows[0].joiner + "; update in the SWML launcher.");
    }
    if (c.mods_differ && !host.rules.allow_mismatching_mods) {
        std::string missing, different, extra;
        for (size_t i = 1; i < c.rows.size(); ++i) {
            const auto& r = c.rows[i];
            auto add = [&](std::string& list, const std::string& text) { list += (list.empty() ? "" : ", ") + text; };
            if (!r.blocking) continue;
            if (r.status == Status::missing) add(missing, r.name + " " + r.host);
            else if (r.status == Status::different) add(different, r.name + " " + r.host);
            else if (r.status == Status::extra) add(extra, r.name);
        }
        if (c.joiner_unknown) out.push_back("This server requires an exact mod match, and your SWML is too old to show its mods.");
        if (!missing.empty()) out.push_back("Missing mods: " + missing + ".");
        if (!different.empty()) out.push_back("Needs other versions: " + different + ".");
        if (!extra.empty()) out.push_back("Turn off for this server: " + extra + ".");
    }
    return out;
}

// The text a refused player sees, built from problems().
inline std::string refusal_text(const std::vector<std::string>& problems)
{
    std::string out = "SWML: THIS SERVER'S RULES REFUSED THE JOIN\n\n";
    for (const auto& p : problems) out += p + "\n";
    return out;
}

} // namespace swml_join
