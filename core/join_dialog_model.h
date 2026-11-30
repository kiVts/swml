#pragma once
// What the join dialog says (join_dialog.cpp draws it with the game's own widgets): every line with its colour, the
// mod table and the buttons, built from the gate's offer. Pure, so the wording and the rules are tested on their own.
#include "multiplayer_gate.h"
#include "multiplayer_join.h"
#include <algorithm>
#include <string>
#include <vector>

namespace join_dialog {

// Native colours are AABBGGRR. The game's own: the joining screen's yellow status and its error red; the SDK's
// default button colours; link_tracer's panel grey.
inline constexpr uint32_t kPanel = 0xff222324, kWhite = 0xffffffff, kText = 0xffe6e6e6, kDim = 0xffa0a0a0,
                          kYellow = 0xff3ce2f4, kRed = 0xff4646ff, kGreen = 0xff5fd25f, kBox = 0xff2e3031;

struct Line {
    std::string text;
    uint32_t colour = kText;
};
struct Cell {
    std::string name, server, you;
    uint32_t you_colour = kText, server_colour = kText;
};
struct Model {
    std::string title;
    Line status;                  // under the title: what happens now (updated every second)
    bool has_motd = false;
    std::string motd;
    Line versions;
    std::vector<Line> rules;      // the server's rules, coloured by whether this PC meets them
    std::vector<Cell> rows;       // the rows in view (scrolled to `first`), SWML's row first when at the top
    size_t first = 0, total = 0;  // the first row in view and how many there are
    std::string more;             // "Mods 1-12 of 16. Scroll for the rest." when not all fit
    std::vector<Line> notes;      // problems (red) or warnings (yellow)
    bool connect_enabled = false;
    std::string connect_text = "Connect";
};

// Mods the other PCs take part in (both_or_host, everyone), as opposed to host-only and local ones.
inline bool needs_server(swml_join::Scope s) { return s == swml_join::Scope::both_or_host || s == swml_join::Scope::everyone; }
// What the You column adds to a mod whose differences don't keep anyone out.
inline std::string scope_tag(swml_join::Scope s, swml_join::Status status)
{
    switch (s) {
    case swml_join::Scope::local: return "  (local)";
    case swml_join::Scope::host: return "  (host only)";
    // both_or_host: works on the host alone or on both PCs, never on a player alone.
    case swml_join::Scope::both_or_host:
        return status == swml_join::Status::extra ? "  (inactive: server doesn't run it)" : "  (server only)";
    default: return "";
    }
}

inline std::string status_text(const JoinOffer& o)
{
    if (o.waiting) return "Connecting: waiting for the server to accept your mods.";
    const std::string left = std::to_string(o.seconds_left);
    if (!o.problems.empty()) return "You can't join this server as you are. The game stops waiting in " + left + " s.";
    return "Choose Connect to join. The game stops waiting in " + left + " s.";
}

// max_rows: table rows that fit; first: the row the table is scrolled to (clamped so the view stays full).
inline Model build(const JoinOffer& o, size_t max_rows, size_t first = 0)
{
    using swml_join::Status;
    Model m;
    const auto& rows = o.comparison.rows;
    const std::string own = o.own.swml.empty() ? "?" : o.own.swml;
    m.status = {status_text(o), o.problems.empty() ? kDim : kRed};
    if (o.vanilla) {
        m.title = "You are joining a vanilla server";
        m.versions = {"This server doesn't run SWML. You have SWML " + own + ".", kText};
        size_t shared = 0;
        for (size_t i = 1; i < rows.size(); ++i) shared += needs_server(rows[i].scope);
        if (shared) {
            m.notes.push_back({"Mods that change multiplayer can desync or break on a server without them. Turn them off "
                               "in the SWML launcher if you see problems.", kYellow});
        }
        m.notes.push_back({"Mods that only change your own game keep working.", kDim});
    } else {
        m.title = "You are joining an SWML modded server";
        if (o.server_known) {
            m.has_motd = !o.server.motd.empty();
            m.motd = o.server.motd;
            m.versions = {"This server runs SWML " + o.server.swml + ". You have SWML " + own + ".", kText};
            const auto& r = o.server.rules;
            const bool swml_ok = !o.comparison.swml_differs, mods_ok = !o.comparison.mods_differ;
            m.rules.push_back({r.allow_vanilla_clients ? "This server allows vanilla clients." : "This server does not allow vanilla clients.", kText});
            m.rules.push_back(r.allow_mismatching_mods ? Line{"This server allows mismatching mods.", kText}
                              : Line{std::string("This server requires an exact mod match.") + (mods_ok ? " You match." : " You don't match."),
                                     mods_ok ? kGreen : kRed});
            if (!r.allow_mismatching_mods) {
                bool extra = false;
                for (size_t i = 1; i < rows.size(); ++i) extra |= rows[i].status == swml_join::Status::extra && rows[i].blocking;
                m.rules.push_back(r.allow_clientside_mods
                                      ? Line{"This server allows client-side mods (mods that don't take part in multiplayer).", kText}
                                      : Line{std::string("This server allows no mods it doesn't run.") + (extra ? " You run some." : " You match."),
                                             extra ? kRed : kGreen});
            }
            m.rules.push_back(r.allow_mismatching_swml ? Line{"This server allows other SWML versions.", kText}
                              : Line{std::string("This server requires the exact SWML version.") + (swml_ok ? " You match." : " You don't match."),
                                     swml_ok ? kGreen : kRed});
            for (const auto& p : o.problems) m.notes.push_back({p, kRed});
        } else {
            m.versions = {"This server runs an SWML older than 4.7.15: it doesn't send its rules or mods. You have SWML " + own + ".", kText};
            m.notes.push_back({"The server checks your SWML when you connect; it can't tell you about its mods.", kDim});
        }
    }
    // The table. A server whose mods aren't known shows "?" in its column.
    const bool known = o.server_known;
    max_rows = max_rows ? max_rows : 1;
    m.total = rows.size();
    m.first = m.total > max_rows ? std::min(first, m.total - max_rows) : 0;
    for (size_t i = m.first; i < rows.size() && i < m.first + max_rows; ++i) {
        const auto& r = rows[i];
        Cell c;
        c.name = i == 0 ? "SWML" : r.name;
        c.server = o.vanilla ? "-" : !known ? (i == 0 ? "older" : "?") : r.host.empty() ? "-" : r.host;
        c.server_colour = c.server == "-" || c.server == "?" ? kDim : kText;
        const bool rule_off = i == 0 ? (known && o.server.rules.allow_mismatching_swml) : (known && o.server.rules.allow_mismatching_mods);
        const uint32_t bad = rule_off ? kYellow : kRed;
        const std::string tag = i > 0 ? scope_tag(r.scope, r.status) : std::string();
        if (o.vanilla || !known) {
            c.you = (r.joiner.empty() ? "-" : r.joiner) + tag;
            c.you_colour = i == 0 ? kText : o.vanilla && needs_server(r.scope) ? kYellow : needs_server(r.scope) ? kText : kDim;
        } else if (i > 0 && !r.blocking && r.status != Status::match) {
            // A difference this mod's scope allows (host-only, local, or both_or_host on one side only).
            c.you = (r.joiner.empty() ? "-" : r.joiner) + tag;
            c.you_colour = r.scope == swml_join::Scope::both_or_host && r.status == Status::extra ? kYellow : kDim;
        } else {
            switch (r.status) {
            case Status::match: c.you = r.joiner; c.you_colour = i > 0 && !needs_server(r.scope) ? kDim : kGreen; break;
            case Status::different: c.you = r.joiner.empty() ? "older" : r.joiner + "  (different)"; c.you_colour = bad; break;
            case Status::missing: c.you = i == 0 ? "older" : "Missing!"; c.you_colour = bad; break;
            case Status::extra: c.you = r.joiner + "  (not on server)"; c.you_colour = bad; break;
            }
        }
        m.rows.push_back(c);
    }
    if (m.total > m.rows.size())
        m.more = "Mods " + std::to_string(m.first + 1) + "-" + std::to_string(m.first + m.rows.size()) + " of " +
                 std::to_string(m.total) + ". Scroll for the rest.";
    m.connect_enabled = o.problems.empty() && !o.waiting;
    if (o.waiting) m.connect_text = "Connecting...";
    return m;
}

} // namespace join_dialog
