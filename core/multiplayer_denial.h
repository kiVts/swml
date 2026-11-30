#pragma once
// Text for the joining screen when SWML refused the server. Replaces the game's "Connecting to server..." line, so
// it says what was refused, why, and what to do. Plain ASCII; the native label renders "\n" as a line break.
#include "multiplayer_protocol.h"
#include <string>

namespace swml_gate {
// The first SWML release with the join check; a server without it cannot answer.
inline constexpr const char* first_gated_version = "4.6";

inline bool denial_shown(Reason reason) {
    return reason != Reason::none && reason != Reason::unreachable;
}

inline std::string denial_text(Reason reason, uint16_t remote_protocol, const char* own_version) {
    const std::string mine = std::string("You have SWML ") + own_version + ".";
    const std::string both = std::string("Both players need SWML ") + first_gated_version + " or newer.";
    switch (reason) {
    case Reason::no_swml:
        return "SWML BLOCKED THIS JOIN: the server did not answer SWML's check\n\n"
               "The server is not running SWML " + std::string(first_gated_version) +
               " or newer, so it cannot confirm a compatible SWML.\n" + both + " " + mine +
               "\nAsk the host to install or update SWML, then join again.";
    case Reason::protocol: {
        const auto theirs = std::to_string(remote_protocol);
        const auto ours = std::to_string(protocol);
        const char* fix = remote_protocol > protocol ? "Update your SWML in the SWML launcher, then join again."
                                                     : "Ask the host to update SWML in the SWML launcher, then join again.";
        return "SWML BLOCKED THIS JOIN: different SWML versions\n\n"
               "The server uses SWML join protocol " + theirs + ", yours uses protocol " + ours + ".\n" +
               "Both players need matching SWML versions. " + mine + "\n" + fix;
    }
    case Reason::incomplete:
        return "SWML BLOCKED THIS JOIN: the SWML check did not finish\n\n"
               "The server runs SWML, but its check did not complete within 30 seconds of connecting.\n"
               "The connection may be unstable. Join again. " + mine;
    case Reason::flood:
        return "SWML BLOCKED THIS JOIN: game data arrived before the SWML check\n\n"
               "The server sent more than 8 MB before confirming a compatible SWML.\n" + both + " " + mine +
               "\nJoin again; if it repeats, the host should update SWML.";
    case Reason::capacity:
        return "SWML BLOCKED THIS JOIN: too many connections at once\n\n"
               "More than 64 players were waiting for SWML's check. Join again in a minute.";
    case Reason::local:
        return "SWML BLOCKED THIS JOIN: this PC could not run SWML's check\n\n"
               "Windows did not provide secure random numbers for the check. Restart the game and join again.";
    case Reason::cancelled:
        return "SWML: YOU CANCELLED THIS JOIN\n\nJoin again when you're ready.";
    case Reason::rules: // the host's own text (multiplayer_join.h refusal_text) is shown instead; this is the fallback
        return "SWML: THIS SERVER'S RULES REFUSED THE JOIN\n\nThe server needs a matching SWML and mods. " + mine;
    default:
        return {};
    }
}
}
