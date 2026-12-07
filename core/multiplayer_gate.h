#pragma once
#include <string>
bool core_multiplayer_install();
void core_multiplayer_tick();
// Static text; safe to read from the UI thread without touching Steam.
const char* core_multiplayer_notice();
// The joining screen's text for the latest join SWML refused on this PC (what was refused, why, what to do), or
// empty. It stays until the game starts another join or core_multiplayer_denial_clear().
std::string core_multiplayer_denial();
void core_multiplayer_denial_clear();

#include "multiplayer_join.h"
#include <cstdint>
#include <vector>
// The join dialog's content for the server this PC is joining (join_notice.cpp shows it on the joining screen).
struct JoinOffer {
    bool active = false;
    uint64_t serial = 0;         // changes when anything below except seconds_left changes
    bool vanilla = false;        // the server runs no SWML
    bool server_known = false;
    bool waiting = false;        // Connect was chosen; waiting for the server's verdict
    swml_join::Info server;      // its details (empty unless server_known)
    swml_join::Info own;         // this PC's
    swml_join::Comparison comparison;
    std::vector<std::string> problems; // the server's rules this PC breaks: Connect does nothing while any remain
    uint64_t seconds_left = 0;   // until the game itself gives up on this join
};
JoinOffer core_multiplayer_offer();
// The player's answer. Connect is refused (false) while the offer has problems. Cancel ends the join.
bool core_multiplayer_choose(bool connect);
// The current session's join rules as SWML_SESSION_* flags (swml_api session_rules); any thread.
uint32_t core_session_rules();
