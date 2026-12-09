#pragma once
#include <cstdint>

// Each feature file of a mod declares one HookRegistrar at file scope:
//
//   static HookRegistrar reg{{"frametime", /*needs_known_build=*/false, &install}};
//
// swml_mod_init (swml_sdk.cpp) runs every registered install(); install() calls hook_api() /
// hook_game() / hook_address() and returns false on failure. needs_known_build=true parts are
// skipped when the running exe isn't the build their fixed addresses came from.
//
// A part can run on one side only (dedicated servers, game.h dedicated_server()):
//   static HookRegistrar reg{{"spawn screen", false, &install, HookSide::client}};
// client parts are skipped in a dedicated server (no screen, input or local player), server parts in the game client.
// Skipped parts don't count against the mod's "OK".
enum class HookSide { both, client, server };
struct HookDef {
    const char* name;
    bool needs_known_build;
    bool (*install)();
    HookSide side = HookSide::both;
};

struct HookRegistrar {
    explicit HookRegistrar(const HookDef& def);
};

bool hook_api(const wchar_t* module, const char* proc, void* detour, void** original);
bool hook_address(uintptr_t target, void* detour, void** original); // address found at runtime
bool hook_game(uintptr_t ghidra_address, void* detour, void** original); // fixed address, known build only

// For a fix that must not stack on another mod's change of the same game function (that mod may fix it its own way):
// stepped_aside when another mod's hook is already there; once hooked, the loader takes this hook off again if another
// mod hooks the target later (logged in this mod's log). On a loader without yielding hooks: an ordinary hook.
enum class HookYield { hooked, stepped_aside, failed };
HookYield hook_address_yielding(uintptr_t target, void* detour, void** original);
// Takes one of this mod's hooks off again (a loader without unhook: nothing happens, false).
bool unhook_address(uintptr_t target);
// Transparent wrappers forward every argument and preserve the native return value.
// Any object fields the wrapper itself accesses still need game_field().
uintptr_t game_live_wrap(uintptr_t ghidra_address);
bool hook_game_wrap(uintptr_t ghidra_address, void* detour, void** original);
