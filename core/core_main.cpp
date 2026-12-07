// swml_core.dll: loaded into the game by swml.exe. Sets up logging, crash capture and the shared
// event hooks, then loads every enabled mod from <root>\mods\<id>\ and calls its swml_mod_init.
//
// Root = the folder this DLL is in (%LOCALAPPDATA%\swml). Enabled mods: swml.ini [mods] <id>=1|0,
// or the mod's default_enabled when it isn't listed.
//
// Logs: logs\swml.log is the loader's own; each enabled mod with a DLL writes logs\mods\<id>.log. Five sessions each.
//
// Dedicated server (server64.exe, swml_bootstrap_start_v2 kind 2): root = the server's SWML root, start-up runs
// synchronously on the server's main thread before Steam and the world. No UI, no present/frame events, no client
// port data; only mods whose mod.ini says server=on load, the rest are skipped (not a fault). Several servers can
// share one root: each logs into logs\<instance>\ (server_instance.h), so the logs above are under that folder, and
// keeps its mods' status there too (logs\<instance>\status\<id>.ini instead of mods\<id>\status.ini).
//
// A server's swml folder (dedicated_setup.exe; the core is swml\runtime\swml_core.dll): swml.ini is the one SWML
// file, mods are the zips in swml\mods\ (unpacked into runtime\mods\ by the start-up sync, server_sync below), each
// mod's settings are the plain file swml\config\<id>.ini and logs go to swml\logs\<instance>\.

#include "core.h"
#include "settings_store.h"
#include "core_v2.h"
#include "core_v3.h"
#include "core_v4.h"
#include "render_scene.h"
#include "core_port.h"
#include "log_sessions.h"
#include "log_redact.h"
#include "health.h"
#include "status_display.h"
#include "status_line.h" // swml_api status_line
#include "multiplayer_gate.h"
#include "join_notice.h"
#include "resolve.h"
#include "server_instance.h"
#include "../bootstrap/contract.h" // swml_bootstrap::exported: a DLL's exports read from the file, without loading it
#include "../launcher/loader_version.h"

#include "game.h"
#include "log.h"
#include "mod_dependencies.h"
#include "mod_manifest.h"

#include <windows.h>
#include <MinHook.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

namespace {

HMODULE g_self = nullptr;
std::wstring g_root, g_logs, g_mods_dir, g_config;
std::wstring g_server_folder; // a dedicated server's swml folder (this core is in its runtime\), else empty
std::mutex g_log_mu;
FILE* g_log = nullptr;
std::map<std::string, FILE*> g_mod_logs; // by mod id, guarded by g_log_mu
std::vector<swml_mod*> g_mods;
uintptr_t g_base = 0;
bool g_build_known = false;
bool g_dedicated_server = false; // set before start-up, never changed after
std::atomic<bool> g_enabled_all{false};
std::mutex g_hook_mu;

// Several mods may hook the same game function. MinHook can hook a target only once, so each target gets one
// MinHook hook to a stub, "jmp [entry]", and the mods' detours form a chain behind it: entry = the newest detour,
// each detour's *original = the one hooked before it, the oldest's = MinHook's trampoline (the game code). The
// newest mod runs first and decides whether to call the rest. Links are only ever re-pointed with single
// 8-byte stores, so a thread already inside the chain finishes on the old path.
struct HookLink {
    swml_mod* mod;
    void* detour;
    void** original; // the mod's variable: what its detour calls next
};
struct HookChain {
    void* target;
    void* trampoline = nullptr;
    uint8_t* stub = nullptr; // jmp qword ptr [rip+0] ; dq entry
    std::vector<HookLink> links; // oldest first
    void* volatile* entry() const { return reinterpret_cast<void* volatile*>(stub + 8); }
};
std::vector<HookChain*> g_chains;

HookChain* find_chain(void* target)
{
    for (HookChain* c : g_chains)
        if (c->target == target) return c;
    return nullptr;
}

struct KnownBuild {
    const wchar_t* exe;
    uint32_t timestamp, size_of_image;
};
constexpr KnownBuild kKnownBuilds[] = {
    {L"stormworks64.exe", 0x6a9a9e20, 0xd8b000},
};

std::string narrow(const std::wstring& w)
{
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string result(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, result.data(), needed, nullptr, nullptr);
    result.resize(static_cast<size_t>(needed - 1)); return result;
}

// --- API implementation ----------------------------------------------------------------------
int api_session_rules(swml_session_rules* out)
{
    if (!out || out->size < sizeof(swml_session_rules)) return 0;
    out->size = sizeof(swml_session_rules);
    out->flags = core_session_rules();
    return 1;
}
void api_log(swml_mod* m, const char* msg) { core_log(m ? m->id.c_str() : "?", msg); }
const wchar_t* api_mod_dir(swml_mod* m) { return m->dir.c_str(); }
const wchar_t* api_logs_dir() { return g_logs.c_str(); }
const wchar_t* api_settings(swml_mod* m) { return m->settings.c_str(); }
uintptr_t api_game_base() { return g_base; }
int api_build_known() { return g_build_known ? 1 : 0; }

// SWML_HOST_SERVER_PORT_DATA: core_port.cpp resolved its dedicated-server data set (before any mod loads);
// SWML_HOST_SERVER_CLIENT_RANGES + server_client_build: it has the whole game keyed by client addresses too.
int api_host_info(swml_host_info* out)
{
    if (!out || out->size < SWML_HOST_INFO_V1_SIZE) return 0;
    uint32_t build = 0;
    if (g_base) {
        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
        build = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew)->FileHeader.TimeDateStamp;
    }
    const bool server_data = g_dedicated_server && core_port_server_data();
    const uint32_t client_build = server_data ? core_port_server_client_build() : 0u;
    const uint32_t flags = (server_data ? SWML_HOST_SERVER_PORT_DATA | SWML_HOST_SERVER_WRAP_RANGES : 0u) | (client_build ? SWML_HOST_SERVER_CLIENT_RANGES : 0u);
    const swml_host_info info{sizeof(swml_host_info), g_dedicated_server ? SWML_HOST_DEDICATED_SERVER : SWML_HOST_CLIENT, build, flags,
                              client_build};
    const uint32_t filled = out->size < sizeof(info) ? out->size : uint32_t(sizeof(info));
    memcpy(out, &info, filled);
    out->size = filled;
    return 1;
}

int api_hook(swml_mod* m, void* target, void* detour, void** original, const char* what)
{
    std::lock_guard<std::mutex> lock(g_hook_mu);
    char msg[256];
    HookChain* c = find_chain(target);
    if (!c) {
        auto* stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!stub) {
            snprintf(msg, sizeof(msg), "hook %s failed: no memory for the stub", what ? what : "?");
            api_log(m, msg);
            return 0;
        }
        // jmp qword ptr [rip+2] (rip = stub+6, so it reads stub+8: entry, 8-aligned for atomic stores); int3 padding.
        static const uint8_t kJmp[8] = {0xff, 0x25, 0x02, 0x00, 0x00, 0x00, 0xcc, 0xcc};
        memcpy(stub, kJmp, sizeof(kJmp));
        void* tramp = nullptr;
        MH_STATUS st = MH_CreateHook(target, stub, &tramp);
        if (st != MH_OK) {
            VirtualFree(stub, 0, MEM_RELEASE);
            snprintf(msg, sizeof(msg), "hook %s failed: %s", what ? what : "?", MH_StatusToString(st));
            api_log(m, msg);
            return 0;
        }
        c = new HookChain{target};
        c->trampoline = tramp;
        c->stub = stub;
        *c->entry() = tramp;
        g_chains.push_back(c);
    } else {
        snprintf(msg, sizeof(msg), "hook %s: also hooked by mod '%s', chained (this mod's detour runs first)",
                 what ? what : "?", c->links.back().mod->id.c_str());
        api_log(m, msg);
    }
    *original = *c->entry();             // next in line: the previous newest detour, or the game code
    MemoryBarrier();
    *c->entry() = detour;                // publish
    c->links.push_back({m, detour, original});
    m->hooks.push_back(target);
    if (g_enabled_all && c->links.size() == 1) MH_EnableHook(target); // created after start-up (e.g. once Steam is ready)
    return 1;
}

// Takes one mod's link out of a target's chain; the last one out removes the MinHook hook.
void unhook(swml_mod* m, void* target)
{
    HookChain* c = find_chain(target);
    if (!c) return;
    for (size_t i = 0; i < c->links.size(); i++) {
        if (c->links[i].mod != m) continue;
        void* next = *c->links[i].original;
        if (i + 1 < c->links.size()) *c->links[i + 1].original = next; // the newer detour now skips this one
        else *c->entry() = next;
        c->links.erase(c->links.begin() + i);
        break;
    }
    if (c->links.empty()) {
        MH_DisableHook(target);
        MH_RemoveHook(target);
        // The stub stays allocated: a thread may still be on its way through it.
        g_chains.erase(std::remove(g_chains.begin(), g_chains.end(), c), g_chains.end());
        delete c;
    }
}

// swml_api unhook: one of this mod's hooks off again (the SDK takes a dedicated-server part's hooks off when the part
// stops at game code the server's port data doesn't map; at start-up they were never enabled).
void api_unhook(swml_mod* m, void* target)
{
    std::lock_guard<std::mutex> lock(g_hook_mu);
    auto it = std::find(m->hooks.begin(), m->hooks.end(), target);
    if (it == m->hooks.end()) return;
    unhook(m, target);
    m->hooks.erase(it);
}

int api_hook_export(swml_mod* m, const wchar_t* module, const char* proc, void* detour, void** original)
{
    HMODULE h = GetModuleHandleW(module);
    if (!h) h = LoadLibraryW(module);
    void* target = h ? reinterpret_cast<void*>(GetProcAddress(h, proc)) : nullptr;
    if (!target) {
        char msg[256];
        snprintf(msg, sizeof(msg), "hook %ls!%s failed: not found", module, proc);
        api_log(m, msg);
        return 0;
    }
    char what[160];
    snprintf(what, sizeof(what), "%ls!%s", module, proc);
    return api_hook(m, target, detour, original, what);
}

void api_on_present(swml_mod* m, swml_present_cb cb, void* ctx) { core_on_present(m, cb, ctx); }
void api_on_frame(swml_mod* m, swml_frame_cb cb, void* ctx) { core_on_frame(m, cb, ctx); }
int api_on_loop(swml_mod* m, swml_loop_begin_cb b, swml_loop_end_cb e, swml_loop_idle_cb i, void* ctx)
{
    return core_on_loop(m, b, e, i, ctx) ? 1 : 0;
}
void api_set_status(swml_mod* m, const char* text)
{
    if (text && swml_health::bad_status(text)) swml_health::note_fault();
    m->status = text ? text : "";
    core_write_status(m);
}

const swml_api g_api = {
    SWML_API_VERSION, sizeof(swml_api), &api_log,         &api_mod_dir,    &api_logs_dir, &api_settings,
    &api_game_base,   &api_build_known, &api_hook,        &api_hook_export, &api_on_present, &api_on_frame,
    &api_on_loop,     &api_set_status,
    core_v2_api(),
    core_v3_api(),
    core_v4_api(),
    swml_health::snapshot,
    [](swml_mod*) { swml_health::note_fault(); },
    core_port_info(),
    core_port_ranges(),
    core_port_fields(),
    [](swml_mod* m, const char* text, uint32_t color) { core_status_line_set(m, text, color); },
    &api_host_info,
    &api_unhook,
    &api_session_rules,
};

// --- start-up ----------------------------------------------------------------------------------
void game_init()
{
    HMODULE exe = GetModuleHandleW(nullptr);
    g_base = reinterpret_cast<uintptr_t>(exe);
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(exe, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\') ? wcsrchr(path, L'\\') + 1 : path;
    for (const KnownBuild& b : kKnownBuilds) {
        if (_wcsicmp(name, b.exe) == 0 && nt->FileHeader.TimeDateStamp == b.timestamp && nt->OptionalHeader.SizeOfImage == b.size_of_image)
            g_build_known = true;
    }
    if (g_dedicated_server) {
        corelog("game: %ls timestamp=0x%08x size=0x%x -> dedicated server", name, nt->FileHeader.TimeDateStamp,
                nt->OptionalHeader.SizeOfImage);
        return;
    }
    corelog("game: %ls timestamp=0x%08x size=0x%x -> %s", name, nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage,
            g_build_known ? "original build" : "a later build: mods port their addresses (see the port line)");
}

void ensure_settings(swml_mod* m)
{
    core_settings_prepare(m);
}

bool mod_enabled(const std::wstring& id, const std::wstring& manifest)
{
    // [profile] default_disabled: written by install_linux.sh on a fresh Linux install, unlisted mods stay off there.
    int def = GetPrivateProfileIntW(L"profile",L"default_disabled",0,g_config.c_str())?0:GetPrivateProfileIntW(L"mod", L"default_enabled", 1, manifest.c_str());
    return GetPrivateProfileIntW(L"mods", id.c_str(), def, g_config.c_str()) != 0;
}

// SEH can't share a function with C++ objects that need unwinding.
int call_init(swml_mod_init_fn init, swml_mod* m, bool* crashed)
{
    __try {
        return init(&g_api, m);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *crashed = true;
        return 0;
    }
}

void unload(swml_mod* m)
{
    core_v4_drop(m);
    core_v3_drop(m);
    core_v2_drop(m);
    {
        std::lock_guard<std::mutex> lock(g_hook_mu);
        for (void* t : m->hooks) unhook(m, t);
        m->hooks.clear();
    }
    core_events_drop(m);
    core_status_line_set(m, nullptr, 0);
    // The DLL stays loaded: a thread it started may still be running; with no hooks or callbacks
    // left it does nothing.
}

std::string session_line()
{
    SYSTEMTIME t{};
    GetLocalTime(&t);
    char line[64];
    snprintf(line, sizeof(line), "session started %04d-%02d-%02d %02d:%02d:%02d local", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return line;
}

// If the file can't be opened the mod's lines stay in swml.log.
void open_mod_log(const swml_mod* m, const std::wstring& id)
{
    auto session = swml_logs::open_session(g_logs + L"\\mods", id);
    if (!session.warning.empty()) corelog("mod %s: log history: %s", m->id.c_str(), session.warning.c_str());
    if (!session.file) return;
    {
        std::lock_guard<std::mutex> lock(g_log_mu);
        g_mod_logs[m->id] = session.file;
    }
    core_log(m->id.c_str(), session_line().c_str());
}

void load_mods()
{
    g_config = (g_server_folder.empty() ? g_root : g_server_folder) + L"\\swml.ini";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_mods_dir + L"\\*").c_str(), &fd);
    std::vector<std::wstring> ids;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.') {
                if (!_wcsicmp(fd.cFileName, L"mod_status")) {
                    corelog("mod_status is built into SWML; ignoring the legacy standalone mod");
                    continue;
                }
                ids.push_back(fd.cFileName);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(ids.begin(), ids.end());
    std::vector<swml_dependencies::Mod> dependency_input;
    std::map<std::string, std::wstring> native_ids;
    // Dedicated server: each mod's [mod] server role, read once; a value that can't be read counts as off.
    std::map<std::wstring, swml_manifest::ServerRole> server_roles;
    for (const auto& id : ids) {
        std::wstring manifest = g_mods_dir + L"\\" + id + L"\\mod.ini";
        if (GetFileAttributesW(manifest.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        auto name = narrow(id); native_ids[name] = id;
        if (g_dedicated_server) {
            auto role = swml_manifest::ServerRole::off;
            try { role = swml_manifest::server_role(manifest); } catch (const std::exception&) {}
            server_roles[id] = role;
        }
        try {
            auto described = swml_manifest::inspect(g_mods_dir + L"\\" + id, id, g_config);
            // On a dedicated server a mod without a server part is absent for its dependants (game data only counts).
            if (g_dedicated_server && server_roles[id] == swml_manifest::ServerRole::off) described.enabled = false;
            dependency_input.push_back(std::move(described));
        }
        catch (const std::exception& e) { swml_dependencies::Mod bad{name}; bad.problem = e.what(); dependency_input.push_back(std::move(bad)); }
    }
    auto dependency_plan = swml_dependencies::plan(dependency_input);
    std::vector<std::wstring> ordered_ids;
    for (const auto& name : dependency_plan.order) ordered_ids.push_back(native_ids[name]);
    for (const auto& id : ids) if (std::find(ordered_ids.begin(), ordered_ids.end(), id) == ordered_ids.end()) ordered_ids.push_back(id);
    for (const std::wstring& id : ordered_ids) {
        std::wstring dir = g_mods_dir + L"\\" + id, manifest = dir + L"\\mod.ini";
        if (GetFileAttributesW(manifest.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        auto* m = new swml_mod();
        m->id = narrow(id);
        m->dir = dir;
        m->settings = g_server_folder.empty() ? swml_settings_store::effective(dir)
                                              : g_server_folder + L"\\config\\" + id + L".ini";
        g_mods.push_back(m);
        if (!mod_enabled(id, manifest)) {
            m->status = "disabled";
            core_write_status(m);
            continue;
        }
        if (g_dedicated_server) {
            const auto found = server_roles.find(id);
            const auto role = found != server_roles.end() ? found->second : swml_manifest::ServerRole::off;
            if (role != swml_manifest::ServerRole::on) {
                // No DLL load, no hooks, no log file: the mod has no part in a dedicated server.
                m->operational = role == swml_manifest::ServerRole::data;
                m->status = m->operational ? "game data only (dedicated server)" : "skipped: no dedicated-server part";
                core_write_status(m);
                continue;
            }
        }
        uint32_t required_api = GetPrivateProfileIntW(L"mod", L"api", 1, manifest.c_str());
        if (required_api > SWML_API_VERSION) {
            m->status = "failed: requires a newer SWML core API";
            core_write_status(m);
            continue;
        }
        auto dependency_error = dependency_plan.blocked.find(m->id);
        if (dependency_error != dependency_plan.blocked.end()) {
            m->status = "failed: " + dependency_error->second;
            core_write_status(m);
            continue;
        }
        bool dependency_failed = false;
        for (const auto& descriptor : dependency_input) if (descriptor.id == m->id) {
            for (const auto& requirement : descriptor.required) {
                auto name = swml_version::requirement(requirement).first;
                auto found = std::find_if(g_mods.begin(), g_mods.end(), [&](const auto* loaded) { return loaded->id == name; });
                if (found == g_mods.end() || !(*found)->operational) {
                    m->status = "failed: required dependency did not initialize: " + name; dependency_failed = true; break;
                }
            }
        }
        if (dependency_failed) { core_write_status(m); continue; }
        wchar_t dll[MAX_PATH] = L"";
        GetPrivateProfileStringW(L"mod", L"dll", L"", dll, MAX_PATH, manifest.c_str());
        if (!dll[0]) { // data-only mod: the launcher installs its game data
            m->operational = true;
            m->status = "OK (game data only)";
            core_write_status(m);
            continue;
        }
        // A dedicated server loads only DLLs built with an SDK that knows servers (swml_api.h SWML_MOD_SERVER_EXPORT),
        // checked in the file before anything of it runs: an older DLL would use client game addresses in the server.
        if (g_dedicated_server && !swml_bootstrap::exported(dir + L"\\" + dll, SWML_MOD_SERVER_EXPORT)) {
            corelog("mod %s: %ls has no %s export (built before dedicated-server support); not loaded", m->id.c_str(), dll,
                    SWML_MOD_SERVER_EXPORT);
            m->status = "failed: this DLL was built without dedicated-server support (rebuild it with the current SDK)";
            core_write_status(m);
            continue;
        }
        try {ensure_settings(m);} catch(const std::exception& error) {
            m->status=std::string("failed: settings: ")+error.what();core_write_status(m);continue;
        }
        open_mod_log(m, id);
        HMODULE mod = LoadLibraryExW((dir + L"\\" + dll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mod) {
            corelog("mod %s: could not load %ls (error %lu)", m->id.c_str(), dll, GetLastError());
            m->status = "failed: DLL could not be loaded";
            core_write_status(m);
            continue;
        }
        m->module = mod;
        auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(mod);
        auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const uint8_t*>(mod) + dos->e_lfanew);
        m->image_begin = reinterpret_cast<uintptr_t>(mod);
        m->image_end = m->image_begin + nt->OptionalHeader.SizeOfImage;
        auto init = reinterpret_cast<swml_mod_init_fn>(GetProcAddress(mod, SWML_MOD_INIT_NAME));
        if (!init) {
            m->status = "failed: not a swml mod (no swml_mod_init)";
            core_write_status(m);
            continue;
        }
        m->status = "starting";
        core_v2_attach(m);
        core_v3_attach(m);
        if (!core_v4_attach(m)) { unload(m);core_write_status(m);continue; }
        bool crashed = false;
        int ok = call_init(init, m, &crashed);
        if (crashed) {
            corelog("mod %s: crashed during start-up", m->id.c_str());
            m->status = "failed: crashed during start-up";
        }
        if (!ok) {
            unload(m);
            if (m->status == "starting" || m->status == "OK") m->status = "failed to start (see swml.log)";
            core_write_status(m);
        }
        m->operational = ok != 0;
        corelog("mod %s: %s", m->id.c_str(), m->status.c_str());
    }
}

// The mods a joining player and a host compare (multiplayer_join.h): those that run (a DLL started, or game data),
// with their mod.ini version and multiplayer scope (multiplayer=local/host/both_or_host/everyone). Set once start-up
// has finished; the gate reads it from network threads.
std::mutex g_join_mods_mu;
std::vector<swml_join::Mod> g_join_mods;
std::map<std::string, swml_join::Scope> g_join_scopes;
void publish_join_mods()
{
    std::vector<swml_join::Mod> mods;
    std::map<std::string, swml_join::Scope> scopes;
    // A dedicated server's table from its start-up step first; its own installed mods override it.
    if (!g_server_folder.empty()) {
        const std::wstring file = g_root + L"\\mod_scopes.ini";
        std::wstring section(65536, L'\0');
        const DWORD n = GetPrivateProfileSectionW(L"scopes", section.data(), DWORD(section.size()), file.c_str());
        for (const wchar_t* at = section.c_str(); at < section.c_str() + n && *at; at += wcslen(at) + 1) {
            const std::wstring entry = at;
            const size_t eq = entry.find(L'=');
            if (eq != std::wstring::npos) scopes[narrow(entry.substr(0, eq))] = swml_join::scope_of(narrow(entry.substr(eq + 1)));
        }
    }
    for (const auto* m : g_mods) {
        const std::wstring manifest = m->dir + L"\\mod.ini";
        const auto scope = swml_join::scope_of(narrow(swml_manifest::read(manifest, L"mod", L"multiplayer", L"local")));
        scopes[m->id] = scope;
        if (!m->operational) continue;
        swml_join::Mod mod;
        mod.id = m->id;
        mod.version = narrow(swml_manifest::read(manifest, L"mod", L"version"));
        mod.scope = scope;
        mods.push_back(std::move(mod));
    }
    std::lock_guard lock(g_join_mods_mu);
    g_join_mods = std::move(mods);
    g_join_scopes = std::move(scopes);
}

// One line on the server console (the admin's interface); everything else goes to the log files.
void server_console_summary(bool protected_ok)
{
    int running = 0, data = 0, skipped = 0, failed = 0, off = 0;
    for (const auto* m : g_mods) {
        if (m->status.starts_with("skipped")) ++skipped;
        else if (m->status == "game data only (dedicated server)") ++data;
        else if (m->status == "disabled") ++off;
        else if (m->operational) ++running;
        else ++failed;
    }
    // The console window's title says it too, so a modded server is told apart at a glance (the game's own title kept).
    HWND console = GetConsoleWindow();
    wchar_t title[512]{};
    if (console && GetConsoleTitleW(title, 400) && !wcsstr(title, L"SWML server")) {
        wcscat_s(title, title[0] ? L" - SWML server" : L"SWML server");
        SetConsoleTitleW(title);
    }
    wchar_t line[1024];
    swprintf(line, 1024, L"SWML server %hs: %d mods running, %d game data only, %d skipped (no dedicated-server part), %d disabled, "
             L"%d failed%ls; logs: %ls", SWML_LOADER_VERSION, running, data, skipped, off, failed,
             protected_ok ? L"" : L"; multiplayer protection unavailable, no mods loaded", g_logs.c_str());
    char utf8[4096];
    if (WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), nullptr, nullptr) > 1) core_console_line(utf8);
}

// This server's server_config.xml: in +server_dir, else %APPDATA%\Stormworks\ (the server's own lookup).
std::wstring server_config_file()
{
    using namespace swml_server_instance;
    wchar_t appdata[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    return server_config_path(server_dir_argument(split_command_line(GetCommandLineW())),
                              n && n < MAX_PATH ? std::wstring(appdata) : std::wstring());
}

// Start-up sync of a server's swml folder, before any mod loads: swml\dedicated_setup.exe sync unpacks new or
// changed mod zips from swml\mods\ into runtime\mods\, writes missing swml\config\<id>.ini files (and adds keys a mod
// update brings), lists new mods in swml.ini, keeps server_config.xml's <mods> entries for their game data and, with
// [swml] auto_update=1, updates the zips from the mod index first. It shares the server's console (its lines are the
// admin's). When it can't run, the server starts with the mods unpacked last time.
void server_sync()
{
    const std::wstring tool = g_server_folder + L"\\dedicated_setup.exe";
    if (GetFileAttributesW(tool.c_str()) == INVALID_FILE_ATTRIBUTES) {
        corelog("server sync: %ls missing; using the mods unpacked last time", tool.c_str());
        return;
    }
    auto quote = [](const std::wstring& s) {
        std::wstring out = L"\"";
        size_t slashes = 0;
        for (wchar_t c : s) {
            if (c == L'\\') { ++slashes; continue; }
            out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
            out += c;
            slashes = 0;
        }
        out.append(slashes * 2, L'\\');
        return out + L'"';
    };
    std::wstring command = quote(tool) + L" sync --root " + quote(g_server_folder);
    const std::wstring config = server_config_file();
    if (!config.empty()) command += L" --server-config " + quote(config);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(tool.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, g_server_folder.c_str(), &startup,
                        &child)) {
        corelog("server sync: could not start %ls (error %lu); using the mods unpacked last time", tool.c_str(), GetLastError());
        return;
    }
    CloseHandle(child.hThread);
    // Downloads (auto_update) have their own timeouts; this only stops a sync that hangs.
    const DWORD waited = WaitForSingleObject(child.hProcess, 10 * 60 * 1000);
    DWORD code = 0;
    GetExitCodeProcess(child.hProcess, &code);
    if (waited != WAIT_OBJECT_0) {
        TerminateProcess(child.hProcess, 1);
        corelog("server sync: still running after 10 minutes, stopped; using what it finished");
    } else if (code) {
        corelog("server sync: finished with problems (exit %lu, see logs\\sync.log)", code);
    } else {
        corelog("server sync: done");
    }
    CloseHandle(child.hProcess);
}

// A dedicated server's own log folder, logs\<instance>\: named after its +server_dir, taken for this process with
// logs\<instance>\instance.lock (kept open until the process ends, so a second server with the same name gets the
// next folder). The lock file says which process holds it.
std::wstring claim_server_logs(const std::wstring& logs)
{
    using namespace swml_server_instance;
    CreateDirectoryW(logs.c_str(), nullptr);
    const std::wstring base = instance_name(server_dir_argument(split_command_line(GetCommandLineW())));
    auto try_claim = [&](const std::wstring& name) {
        const std::wstring dir = logs + L"\\" + name;
        CreateDirectoryW(dir.c_str(), nullptr);
        HANDLE lock = CreateFileW((dir + L"\\instance.lock").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (lock == INVALID_HANDLE_VALUE) return GetLastError() != ERROR_SHARING_VIOLATION; // held by another server
        SYSTEMTIME t{};
        GetLocalTime(&t);
        char text[96];
        const int n = snprintf(text, sizeof(text), "pid=%lu\nstarted=%04d-%02d-%02d %02d:%02d:%02d\n", GetCurrentProcessId(),
                               t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        DWORD written = 0;
        if (n > 0 && WriteFile(lock, text, DWORD(n), &written, nullptr)) SetEndOfFile(lock);
        return true; // the handle stays open: the claim lasts as long as this process
    };
    return logs + L"\\" + claim_instance(base, GetCurrentProcessId(), try_claim);
}

DWORD WINAPI init_thread(void*)
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(g_self, path, MAX_PATH);
    g_root = path;
    g_root.resize(g_root.find_last_of(L'\\'));
    if (g_dedicated_server) {
        // A server's swml folder has the core in its runtime\ (dedicated_setup.exe); the rest is a level up.
        const size_t cut = g_root.find_last_of(L'\\');
        const std::wstring up = cut == std::wstring::npos ? std::wstring() : g_root.substr(0, cut);
        if (cut != std::wstring::npos && !_wcsicmp(g_root.c_str() + cut + 1, L"runtime") &&
            GetFileAttributesW((up + L"\\swml.ini").c_str()) != INVALID_FILE_ATTRIBUTES) {
            g_server_folder = up;
            core_settings_use_plain(true);
        }
    }
    const std::wstring logs_parent = g_server_folder.empty() ? g_root : g_server_folder;
    g_logs = g_dedicated_server ? claim_server_logs(logs_parent + L"\\logs") : logs_parent + L"\\logs";
    g_mods_dir = g_root + L"\\mods";
    auto session = swml_logs::open_session(g_logs);
    g_log = session.file;
    corelog("swml core loaded (built " __DATE__ " " __TIME__ ")");
    corelog("%s", session_line().c_str());
    if (!session.warning.empty()) {
        corelog("log history: %s", session.warning.c_str());
        if (!g_log) OutputDebugStringA(("SWML log history: " + session.warning + "\n").c_str());
    }
    if (!g_server_folder.empty()) server_sync();
    game_init();
    core_port_init();
    if (!game_addrs_layout_ok()) {
        // A core built against a different copy of sdk/resolve.h would hook the wrong game addresses.
        corelog("build error: GameAddrs layout differs between core (%llx) and swml_lookup (%llx); no hooks installed",
                static_cast<unsigned long long>(kGameAddrsLayout), static_cast<unsigned long long>(game_addrs_layout()));
        swml_health::note_fault();
        return 0;
    }
    if (MH_STATUS st = MH_Initialize(); st != MH_OK) {
        corelog("MH_Initialize failed: %s", MH_StatusToString(st));
        return 0;
    }
    core_crash_install();
    core_events_install();
    const bool multiplayer_protected = core_multiplayer_install();
    if (!multiplayer_protected) {
        swml_health::note_fault();
        corelog("multiplayer protection could not be installed; refusing to load mods");
    }
    // The status display and the joining-screen notice are game UI: a dedicated server has none.
    if (!g_dedicated_server && !core_status_install()) swml_health::note_fault();
    if (!g_dedicated_server) core_render_scene_install(); // its own log line; off is not a fault (game render code changed)
    if (!g_dedicated_server && multiplayer_protected && !core_join_notice_install()) swml_health::note_fault();
    if (multiplayer_protected) load_mods();
    uint32_t loaded = 0;
    for (const auto* m : g_mods) {
        loaded += m->operational;
        if ((!m->operational && m->status != "disabled" && !m->status.starts_with("skipped")) || swml_health::bad_status(m->status))
            swml_health::note_fault();
    }
    swml_health::loaded.store(loaded, std::memory_order_relaxed);
    publish_join_mods();
    core_v2_ready();
    if (MH_STATUS st = MH_EnableHook(MH_ALL_HOOKS); st != MH_OK) {
        swml_health::note_fault();
        corelog("MH_EnableHook failed: %s", MH_StatusToString(st));
    }
    g_enabled_all = true;
    swml_health::ready.store(true, std::memory_order_release);
    int running = 0;
    for (auto* m : g_mods) running += m->module && !m->hooks.empty();
    corelog("start-up done: %zu mods found, %d running with hooks", g_mods.size(), running);
    if (g_dedicated_server) server_console_summary(multiplayer_protected);
#ifdef SWML_STARTUP_LOADER
    wchar_t event_name[256]{};
    DWORD n=GetEnvironmentVariableW(L"SWML_READY_EVENT",event_name,256);
    if(n&&n<256)if(HANDLE event=OpenEventW(EVENT_MODIFY_STATE,FALSE,event_name)){SetEvent(event);CloseHandle(event);}
#endif
    return 0;
}

} // namespace

// --- core-wide helpers -------------------------------------------------------------------------
const std::wstring& core_root() { return g_root; }
bool core_internal_hook(void* target, void* detour, void** original, const char* name) {
    static swml_mod owner = [] { swml_mod m; m.id = "swml.ui"; return m; }();
    return api_hook(&owner, target, detour, original, name) != 0;
}
const std::wstring& core_logs() { return g_logs; }
std::vector<swml_mod*>& core_mods() { return g_mods; }

void core_log(const char* tag, const char* msg)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    // Steam IDs are shortened to their first 4 digits in every log line (log_redact.h)
    const std::string line = swml_log::redact_steam_ids(msg ? msg : "");
    std::lock_guard<std::mutex> lock(g_log_mu);
    auto own = g_mod_logs.find(tag);
    FILE* out = own != g_mod_logs.end() ? own->second : g_log;
    if (out) {
        fprintf(out, "%02d:%02d:%02d.%03d [%5lu] [%s] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId(), tag,
                line.c_str());
        fflush(out);
    }
}

void corelog(const char* fmt, ...)
{
    char msg[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);
    core_log("core", msg);
}

swml_mod* core_mod_at(uintptr_t a)
{
    for (auto* m : g_mods)
        if (a >= m->image_begin && a < m->image_end) return m;
    return nullptr;
}

void core_write_status(swml_mod* m)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t when[64], text[600];
    swprintf(when, 64, L"%04d-%02d-%02d %02d:%02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    MultiByteToWideChar(CP_UTF8, 0, m->status.c_str(), -1, text, 600);
    std::wstring f = m->dir + L"\\status.ini";
    if (g_dedicated_server) {
        // Servers sharing a root share the mod folders: each keeps its mods' status in its own log folder.
        const std::wstring status_dir = g_logs + L"\\status";
        CreateDirectoryW(status_dir.c_str(), nullptr);
        f = status_dir + L"\\" + m->dir.substr(m->dir.find_last_of(L'\\') + 1) + L".ini";
    }
    WritePrivateProfileStringW(L"status", L"text", text, f.c_str());
    WritePrivateProfileStringW(L"status", L"time", when, f.c_str());
}

// The core's own code (resolve.cpp from the SDK) logs through these, tagged "core".
void swlog(const char* fmt, ...)
{
    char msg[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);
    core_log("core", msg);
}
const wchar_t* log_dir() { return g_logs.c_str(); }
const wchar_t* settings_ini()
{
    static std::wstring ini = (g_server_folder.empty() ? g_root : g_server_folder) + L"\\swml.ini";
    return ini.c_str();
}
const wchar_t* mod_dir() { return g_root.c_str(); }
bool game_build_matches() { return g_build_known; }
bool core_dedicated_server() { return g_dedicated_server; }
std::vector<swml_join::Mod> core_join_mods()
{
    std::lock_guard lock(g_join_mods_mu);
    return g_join_mods;
}
std::string server_config_text(); // below
std::string core_join_version() { return SWML_LOADER_VERSION; }
std::map<std::string, swml_join::Scope> core_mod_scopes()
{
    std::lock_guard lock(g_join_mods_mu);
    return g_join_scopes;
}
// Read again at most once a second: every join-details answer asks, and a player can make the host answer often.
swml_join::HostSettings core_join_settings()
{
    static std::mutex mu;
    static swml_join::HostSettings cached;
    static uint64_t read_at = 0;
    const uint64_t now = GetTickCount64();
    std::lock_guard lock(mu);
    if (read_at && now - read_at < 1000) return cached;
    swml_join::HostSettings out;
    const wchar_t* ini = settings_ini();
    out.rules.allow_mismatching_mods = GetPrivateProfileIntW(L"server", L"allow_mismatching_mods", 0, ini) == 1;
    out.rules.allow_vanilla_clients = GetPrivateProfileIntW(L"server", L"allow_vanilla_clients", 0, ini) == 1;
    out.rules.allow_mismatching_swml = GetPrivateProfileIntW(L"server", L"allow_mismatching_swml", 0, ini) == 1;
    out.rules.allow_clientside_mods = GetPrivateProfileIntW(L"server", L"allow_clientside_mods", 1, ini) != 0;
    wchar_t motd[1024]{};
    GetPrivateProfileStringW(L"server", L"motd", L"", motd, 1024, ini);
    out.motd = narrow(motd);
    // A dedicated server's password is in its server_config.xml. (A game hosted from the menu: not known yet, so its
    // players see the dialog before the game asks them for the password.)
    if (g_dedicated_server) {
        std::string config = server_config_text();
        out.password_required = swml_server_instance::password_set(config);
        out.password = swml_server_instance::password_value(config);
        if (!config.empty()) SecureZeroMemory(config.data(), config.size());
    }
    if (!cached.password.empty()) SecureZeroMemory(cached.password.data(), cached.password.size());
    cached = std::move(out);
    read_at = now;
    return cached;
}
// This dedicated server's server_config.xml text (the settings are a few KB), empty when unreadable.
std::string server_config_text()
{
    const std::wstring path = server_config_file();
    if (path.empty()) return {};
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0) {
        CloseHandle(file);
        return {};
    }
    std::string text(size_t(std::min<LONGLONG>(size.QuadPart, 1 << 20)), '\0');
    DWORD got = 0;
    const BOOL ok = ReadFile(file, text.data(), DWORD(text.size()), &got, nullptr);
    CloseHandle(file);
    if (!ok) return {};
    text.resize(got);
    return text;
}
int core_server_max_players()
{
    return swml_server_instance::max_players_attribute(server_config_text());
}
void core_console_line(const char* text)
{
    if (!text) return;
    corelog("console: %s", text);
    const std::string redacted = swml_log::redact_steam_ids(text); // hosts often send the console to a file
    const char* utf8 = redacted.c_str();
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0, written = 0;
    if (!out || out == INVALID_HANDLE_VALUE) return;
    if (GetConsoleMode(out, &mode)) {
        wchar_t wide[2048];
        int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, 2046);
        if (n <= 0) return;
        wide[n - 1] = L'\n';
        WriteConsoleW(out, wide, DWORD(n), &written, nullptr);
        return;
    }
    WriteFile(out, utf8, DWORD(strlen(utf8)), &written, nullptr); // redirected: UTF-8 as is
    WriteFile(out, "\n", 1, &written, nullptr);
}
uintptr_t game_base() { return g_base; }

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = module;
        DisableThreadLibraryCalls(module);
#ifndef SWML_STARTUP_LOADER
        if (HANDLE t = CreateThread(nullptr, 0, init_thread, nullptr, 0, nullptr)) CloseHandle(t);
#endif
    }
    return TRUE;
}
#ifdef SWML_STARTUP_LOADER
namespace {
volatile LONG g_started = 0;
BOOL start_client()
{
    if(InterlockedCompareExchange(&g_started,1,0)!=0)return TRUE;
    HANDLE worker=CreateThread(nullptr,0,init_thread,nullptr,0,nullptr);
    if(!worker){InterlockedExchange(&g_started,0);return FALSE;}CloseHandle(worker);return TRUE;
}
} // namespace
extern "C" __declspec(dllexport) BOOL WINAPI swml_bootstrap_start_v1(uint32_t version)
{
    if(version!=1||!g_self)return FALSE;
    return start_client();
}
// kind 1: game client, as (start-up on its own thread). kind 2: dedicated server (server64.exe): start-up runs on
// the calling thread, which the bootstrap holds before Steam's game-server init, so every hook is in before the
// world loads. flags: 0 (reserved). An old bootstrap never calls this; a new bootstrap starts a server only here.
extern "C" __declspec(dllexport) BOOL WINAPI swml_bootstrap_start_v2(uint32_t kind, uint32_t flags)
{
    if(!g_self||flags!=0)return FALSE;
    if(kind==1)return start_client();
    if(kind!=2)return FALSE;
    if(InterlockedCompareExchange(&g_started,1,0)!=0)return TRUE;
    g_dedicated_server=true;
    // Nothing leaves this C ABI: on an unexpected exception start-up stops here, the bootstrap logs it and Steam starts.
    try{init_thread(nullptr);}catch(...){swml_health::note_fault();corelog("start-up stopped by an unexpected error");return FALSE;}
    return swml_health::ready.load(std::memory_order_acquire) ? TRUE : FALSE;
}
#endif
