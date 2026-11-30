#pragma once
#include "swml_api.h"

#include "multiplayer_join.h"
#include <windows.h>
#include <map>
#include <string>
#include <vector>

// Internal to swml_core.dll.

struct swml_mod {
    std::string id;
    std::wstring dir;      // %LOCALAPPDATA%\swml\mods\<id>
    std::wstring settings; // generated defaults + sparse overrides; not user-owned
    HMODULE module = nullptr;
    bool operational = false;
    uintptr_t image_begin = 0, image_end = 0;
    std::vector<void*> hooks; // targets created for this mod
    std::string status;
    uint32_t log_threshold = 0, profiling = 0; // access through atomic_ref
    uint64_t profiled_callbacks = 0, callback_ns = 0, longest_callback_ns = 0;
};

// core_main.cpp
bool core_dedicated_server(); // started by the bootstrap inside server64.exe (swml_bootstrap_start_v2 kind 2)
void core_console_line(const char* utf8); // dedicated server: one line on the server console (also logged)
int core_server_max_players(); // dedicated server: max_players from its server_config.xml, 0 when unreadable
// Multiplayer join details (multiplayer_join.h): the mods this side runs (after start-up; empty before), and the join
// settings it applies as a host (swml.ini [server]: motd, allow_mismatching_mods, allow_vanilla_clients,
// allow_mismatching_swml; read at every join).
std::vector<swml_join::Mod> core_join_mods();
swml_join::HostSettings core_join_settings();
std::string core_join_version(); // SWML_LOADER_VERSION
// As a host: how it classes mods by id (multiplayer scope) from what it knows itself, never from a player: every mod
// installed here (running or not) and, on a dedicated server, runtime\mod_scopes.ini (dedicated_setup.exe sync: the
// mod zips in swml\mods, client-only ones included, and the SWML mod index). Mods missing here count as everyone.
std::map<std::string, swml_join::Scope> core_mod_scopes();
// Mod settings. A dedicated server's swml folder gives every mod one plain file, swml\config\<id>.ini (m->settings),
// that the admin edits; a client keeps settings.default.ini + settings.overrides.ini -> .settings.effective.ini.
void core_settings_use_plain(bool plain); // core_main: a server started from its swml folder
void core_settings_prepare(swml_mod* m);
void core_settings_set(swml_mod* m, const std::wstring& section, const std::wstring& key, const std::wstring& value,
                       const std::wstring* initial);
const std::wstring& core_root();
const std::wstring& core_logs();
void core_log(const char* tag, const char* msg);
void corelog(const char* fmt, ...); // tagged "core"
std::vector<swml_mod*>& core_mods();
swml_mod* core_mod_at(uintptr_t address); // the mod whose DLL contains address, or null
void core_write_status(swml_mod* m);

// core_events.cpp: shared hook points owned by the core
bool core_events_install(); // SwapBuffers (present/frame) + update loop (if found); server: Steam tick + loop
void core_on_present(swml_mod* m, swml_present_cb cb, void* ctx);
void core_on_frame(swml_mod* m, swml_frame_cb cb, void* ctx);
bool core_on_loop(swml_mod* m, swml_loop_begin_cb b, swml_loop_end_cb e, swml_loop_idle_cb i, void* ctx);
void core_events_drop(swml_mod* m); // remove a mod's callbacks (mod failed to load)

// core_crash.cpp
void core_crash_install();
