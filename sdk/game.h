#pragma once
#include <cstddef>
#include <cstdint>
#include "swml_api.h"

inline constexpr uintptr_t kGhidraImageBase = 0x140000000;
bool game_build_matches(); // fixed addresses usable: the original build, or a ported build this mod declared
uintptr_t game_base();
uint32_t game_build();     // the running exe's PE timestamp
bool game_build_ported();  // running a translated build (offsets that changed must use the new values)
// Running in a dedicated server (server64.exe; swml_api host_info): no screen, no input, no local player. Game
// addresses and fields there come only from the loader's server port data: game_live() and game_field() return 0 for
// what it doesn't map (a part needing it is "not ported to dedicated servers yet", not a fault), and without it
// needs_known_build parts are skipped. Client port data is never used on a server. Steam: steam_host.h.
bool dedicated_server();
// The current session's join rules (swml_api session_rules): SWML_SESSION_* flags, or -1 when the loader is older and
// can't tell. Cheap; may change while the game runs (joining or leaving a game, the host's swml.ini edited).
int64_t session_rules();


// The mod's struct offsets were checked against this build (call from a ModSetup, before hooks install).
void mod_ported_to(uint32_t build_timestamp);

inline constexpr uint32_t kGameBuild_1_15_28 = 0x6b17ced0;
inline constexpr uint32_t kGameContractBuild = kGameBuild_1_15_28;
static_assert(kGameContractBuild == SWML_GAME_CONTRACT_BUILD, "swml_api.h and game.h name the same contract build");
// A part whose game contract changed in build `since` and that hasn't been reworked for it: true on that build and
// later, logged and counted as a port miss (the part switches off, like a game_live() miss); false before it.
bool game_changed_since(uint32_t since, const char* what);
// The n bytes of game code at `live` are as in the game exe on disk (no other mod or tool has patched them), from the
// exe mapped again from disk; true when that mapping isn't available (nothing to compare with, logged once).
bool game_code_unpatched(uintptr_t live, size_t n);

uintptr_t game_live(uintptr_t ghidra_address);
// Same, for addresses that may legitimately be gone from a ported build: 0 without logging a port miss.
uintptr_t game_live_if_mapped(uintptr_t ghidra_address);
// Game code a part needs isn't available on this build in a form it can use, found some way other than an address
// lookup (an exact-build gate without rows for this build, a byte check that failed): logged and counted like a
// game_live() miss. On a game client the part is then a fault; on a dedicated server it is "not ported yet".
void game_code_missing(const char* what);
uintptr_t game_live_native(uintptr_t sig_build_address);
uintptr_t game_live_server_native(uint32_t key_build, uintptr_t server_address);
uintptr_t game_ghidra(uintptr_t live);

template <typename T = void*>
T game_ptr(uintptr_t ghidra_address)
{
    return reinterpret_cast<T>(game_live(ghidra_address));
}

size_t game_field(const char* owner, size_t original_offset);

// Pick the value for the running build. Two builds only: on any later build it returns `ported` unchecked. Not for
// struct offsets (use game_field); only for values a part verifies at run time before relying on them.
template <typename T>
T per_build(T original, T ported)
{
    return game_build_ported() ? ported : original;
}
