// Mod-side runtime, linked into every mod DLL: the swml_mod_init export, and the familiar helpers
// (swlog, hook_*, present_add_callback, ...) implemented on top of the core's swml_api table.

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "port_fields.h"
#include "port_runtime.h"
#include "port_sigs.h"
#include "port_table.h"
#include "present.h"
#include "sdk.h"
#include "status_line.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
const swml_api* g_api = nullptr;
swml_mod* g_mod = nullptr;

std::vector<HookDef>& registry()
{
    static std::vector<HookDef> defs; // function-local: safe regardless of static init order
    return defs;
}
std::vector<bool (*)()>& setups()
{
    static std::vector<bool (*)()> fns;
    return fns;
}

void present_trampoline(void* hdc, void* ctx) { reinterpret_cast<PresentCallback>(ctx)(static_cast<HDC>(hdc)); }
} // namespace

const swml_api* swml() { return g_api; }
swml_mod* swml_self() { return g_mod; }

// The core loads this DLL into a dedicated server only with this export (swml_api.h SWML_MOD_SERVER_EXPORT) and
// [mod] server=on: this runtime never uses client port data there (not_client() below).
extern "C" __declspec(dllexport) uint32_t swml_mod_server_v1(void) { return 1; }

namespace {
// Where this mod runs (swml_api host_info). A core without host_info is older, and older cores only start in the
// client (the bootstrap starts a server only with a core that has swml_bootstrap_start_v2, which has host_info).
const swml_host_info* host()
{
    if (!g_api) return nullptr; // before swml_mod_init: not known yet, so not cached either
    static swml_host_info info{};
    static const bool ok = [] {
        if (!SWML_API_HAS_HOST_INFO(g_api)) return false;
        info.size = sizeof(info);
        return g_api->host_info(&info) != 0 && info.size >= SWML_HOST_INFO_V1_SIZE;
    }();
    return ok ? &info : nullptr;
}
// Anything but the client (a dedicated server, or a kind this SDK doesn't know): client port data is never used.
bool not_client()
{
    const swml_host_info* h = host();
    return h && h->kind != SWML_HOST_CLIENT;
}
// A dedicated server whose loader has port data made for this server build.
bool server_port_data()
{
    const swml_host_info* h = host();
    return h && h->kind == SWML_HOST_DEDICATED_SERVER && (h->flags & SWML_HOST_SERVER_PORT_DATA);
}
} // namespace

bool dedicated_server()
{
    const swml_host_info* h = host();
    return h && h->kind == SWML_HOST_DEDICATED_SERVER;
}

int64_t session_rules()
{
    if (!SWML_API_HAS_SESSION_RULES(g_api)) return -1;
    swml_session_rules r{sizeof(swml_session_rules), 0};
    return g_api->session_rules(&r) ? int64_t(r.flags) : -1;
}

HookRegistrar::HookRegistrar(const HookDef& def) { registry().push_back(def); }
ModSetup::ModSetup(bool (*fn)()) { setups().push_back(fn); }

void swlog(const char* fmt, ...)
{
    char msg[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);
    if (g_api) g_api->log(g_mod, msg);
}

void mod_status(const char* fmt, ...)
{
    char msg[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);
    if (g_api) g_api->set_status(g_mod, msg);
}

const wchar_t* log_dir() { return g_api ? g_api->logs_dir() : L"."; }
const wchar_t* settings_ini() { return g_api ? g_api->settings_path(g_mod) : L"settings.ini"; }
const wchar_t* mod_dir() { return g_api ? g_api->mod_dir(g_mod) : L"."; }

uintptr_t game_base() { return g_api ? g_api->game_base() : 0; }

namespace {
constexpr uint32_t kOriginalBuild = kPortFromBuild;
uint32_t g_ported_to = 0;
std::atomic<int> g_port_misses{0}; // game_live()/game_field() calls that found nothing (a part using one is switched off)
std::atomic<int> g_hooks_made{0};  // hooks this mod placed (a part that fails after placing one leaves it in place)
// The hooks the part being installed placed (swml_mod_init's thread only), so a dedicated-server part that stops at game
// code its server's port data doesn't map can take them off again (swml_api unhook) instead of leaving them half-done.
DWORD g_part_thread = 0;
std::vector<void*> g_part_hooks;
const char* g_part_name = nullptr; // the part being installed (its yielding hooks are one group, see hook_address_yielding)
void note_part_hook(void* target)
{
    if (target && g_part_thread == GetCurrentThreadId()) g_part_hooks.push_back(target);
}

// One part's install(), with a crash (e.g. reading through an unmapped address) turned into a failed part instead of
// the whole mod. No C++ objects in this frame, so SEH is allowed here.
enum InstallResult { kInstalled, kFailed, kCrashed };
InstallResult run_install(bool (*install)())
{
    __try {
        return install() ? kInstalled : kFailed;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return kCrashed;
    }
}

uint32_t read_build(uint32_t* size_of_image)
{
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(game_base());
    if (!dos) return 0;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(game_base() + dos->e_lfanew);
    if (size_of_image) *size_of_image = nt->OptionalHeader.SizeOfImage;
    return nt->FileHeader.TimeDateStamp;
}

// swml.ini [port] force_signatures=1: use the signatures even on the port table's build (tests the start-up path)
bool force_signatures()
{
    std::wstring ini = log_dir();
    ini = ini.substr(0, ini.find_last_of(L"\\/")) + L"\\swml.ini";
    return GetPrivateProfileIntW(L"port", L"force_signatures", 0, ini.c_str()) != 0;
}

bool is_table_build()
{
    if (not_client()) return false; // the port table is for client builds
    static const bool table = [] {
        uint32_t size = 0;
        return read_build(&size) == kPortToBuild && size == kPortToSize && !force_signatures();
    }();
    return table;
}

// The game exe mapped again from disk (port_runtime.h): the bytes before any mod's hooks patched them (the mods load
// one after another, so the live image has the earlier mods' detours in it).
uintptr_t signature_image()
{
    static const uintptr_t image = [] {
        if (uintptr_t p = port_pristine_image(game_base())) return p;
        swlog("port: could not map the game exe from disk; signatures read the live image (other mods' hooks may hide some)");
        return game_base();
    }();
    return image;
}

// --- where the port data comes from ---------------------------------------------------------------------------
// The core (swml_api port_*) resolves the port data it was built with once for every mod. This mod uses it when it is
// newer than its own: a loader released for a new game build then ports mods built before that build. Its own data
// stays the fallback (older core, or an address/field the core's data doesn't know).
const swml_port_info* core_port()
{
    static swml_port_info info{};
    static const bool ok = [] {
        if (!SWML_API_HAS_PORT(g_api)) return false;
        info.size = sizeof(info);
        info.contract_build = kGameContractBuild; // a core newer than this SDK's contract refuses (see swml_api.h)
        return g_api->port_info(&info) && info.original_build == kPortFromBuild;
    }();
    return ok ? &info : nullptr;
}

bool use_core_port()
{
    if (not_client()) return server_port_data() && core_port(); // a server's only data is its loader's server data
    static const bool use = [] {
        const swml_port_info* c = core_port();
        if (!c || is_table_build()) return false; // this mod's own table is exact for the running build
        return c->table_build == read_build(nullptr) || c->sig_build >= kSigBuild;
    }();
    return use;
}

std::vector<swml_port_range> core_ranges(int native)
{
    std::vector<swml_port_range> v(g_api->port_ranges(native, nullptr, 0));
    v.resize(g_api->port_ranges(native, v.data(), v.size()));
    return v;
}

std::vector<PortRange> found_only(const std::vector<swml_port_range>& v)
{
    std::vector<PortRange> out;
    for (const swml_port_range& r : v)
        if (r.new_rva != ~0u) out.push_back({r.old_rva, r.size, r.new_rva});
    return out;
}

const std::vector<PortRange>& own_ranges()
{
    static const std::vector<PortRange> none;
    if (not_client()) return none; // client signatures and tables never run against a server's code
    static const std::vector<PortRange> v = [] {
        if (is_table_build()) return std::vector<PortRange>(std::begin(kPortRanges), std::end(kPortRanges));
        return port_resolve_signatures(signature_image(), false);
    }();
    return v;
}

// Every range key the core's data has (found or not): an address outside all of them is unknown to the core.
const std::vector<swml_port_range>& core_keys()
{
    static const std::vector<swml_port_range> v = use_core_port() ? core_ranges(0) : std::vector<swml_port_range>{};
    return v;
}

// The ranges in use.
const std::vector<PortRange>& ranges()
{
    static const std::vector<PortRange> v = use_core_port() ? found_only(core_keys()) : own_ranges();
    return v;
}

const std::vector<PortRange>& by_new()
{
    static const std::vector<PortRange> v = [] {
        std::vector<PortRange> r = ranges();
        std::sort(r.begin(), r.end(), [](const PortRange& a, const PortRange& b) { return a.new_rva < b.new_rva; });
        return r;
    }();
    return v;
}

// Ranges are few (one per address the sources name); the smallest containing range wins.
template <typename R>
const R* containing(const std::vector<R>& v, uint32_t rva)
{
    const R* best = nullptr;
    for (const R& r : v)
        if (rva >= r.old_rva && rva - r.old_rva < r.size && (!best || r.size < best->size)) best = &r;
    return best;
}

const std::vector<PortField>& own_fields()
{
    static const std::vector<PortField> none;
    if (not_client()) return none; // client field anchors never run against a server's code
    static const std::vector<PortField> v = [] {
        if (is_table_build() && kFieldBuild == kPortToBuild) return port_fields_compiled();
        return port_resolve_fields(signature_image());
    }();
    return v;
}

const std::vector<PortField>& fields()
{
    static const std::vector<PortField> v = [] {
        if (!use_core_port()) return own_fields();
        std::vector<swml_port_field> c(g_api->port_fields(nullptr, 0));
        c.resize(g_api->port_fields(c.data(), c.size()));
        std::vector<PortField> out;
        for (const swml_port_field& f : c) {
            PortField p{};
            memcpy(p.owner, f.owner, sizeof(p.owner));
            p.owner[sizeof(p.owner) - 1] = 0;
            p.original = f.original;
            p.value = f.value;
            out.push_back(p);
        }
        return out;
    }();
    return v;
}
} // namespace

uint32_t game_build() { return read_build(nullptr); }

uintptr_t game_live_native(uintptr_t sig_build_address)
{
    uint32_t rva = static_cast<uint32_t>(sig_build_address - kGhidraImageBase);
    if (!g_api || game_build() == kOriginalBuild || not_client()) return 0; // native addresses are client code
    if (is_table_build()) return game_base() + rva;
    // The core's native ranges are keyed by its signatures' build: usable only when that is this mod's too.
    if (use_core_port() && core_port()->sig_build == kSigBuild) {
        static const std::vector<swml_port_range> native = core_ranges(1);
        for (const swml_port_range& r : native)
            if (r.old_rva == rva) return r.new_rva == ~0u ? 0 : game_base() + r.new_rva;
    }
    static const std::vector<PortRange> native = port_resolve_signatures(signature_image(), true);
    for (const PortRange& r : native)
        if (r.old_rva == rva) return game_base() + r.new_rva;
    return 0;
}

uintptr_t game_live_server_native(uint32_t key_build, uintptr_t server_address)
{
    // On a server the core's native ranges are keyed by addresses on its server-native key build (port_info sig_build).
    if (!g_api || !server_port_data() || !core_port()) return 0;
    if (core_port()->sig_build != key_build) {
        if (g_port_misses.fetch_add(1) < 20)
            swlog("PORT: server address %llx is written for server build %08x, the loader's server-native addresses are "
                  "for %08x", static_cast<unsigned long long>(server_address), key_build, core_port()->sig_build);
        return 0;
    }
    const uint32_t rva = static_cast<uint32_t>(server_address - kGhidraImageBase);
    static const std::vector<swml_port_range> native = core_ranges(1);
    for (const swml_port_range& r : native)
        if (r.old_rva == rva) return r.new_rva == ~0u ? 0 : game_base() + r.new_rva;
    if (g_port_misses.fetch_add(1) < 20)
        swlog("PORT: server address %llx (build %08x) is not in the loader's server data or not found on this server",
              static_cast<unsigned long long>(server_address), key_build);
    return 0;
}

bool game_build_ported()
{
    if (!g_api) return false; // before swml_mod_init (static initializers): not known yet, so not cached either
    if (not_client()) return true; // a server's addresses are never used as they are, only through its port data
    static const bool ported = [] {
        if (is_table_build()) return true;
        if (game_build() == kOriginalBuild) return false;
        return !ranges().empty(); // any other build: ported by signature
    }();
    return ported;
}

bool game_build_matches()
{
    if (!g_api) return false;
    if (not_client()) return server_port_data(); // the loader's server data covers this server build
    if (game_build_ported()) return g_ported_to == kPortToBuild;
    return g_api->game_build_known() && game_build() == kOriginalBuild;
}

bool game_code_unpatched(uintptr_t live, size_t n)
{
    const uintptr_t base = game_base(), pristine = signature_image();
    if (!base || !live || live < base) return false;
    if (pristine == base) return true; // signature_image() fell back to the live image (logged there)
    return memcmp(reinterpret_cast<const void*>(live), reinterpret_cast<const void*>(pristine + (live - base)), n) == 0;
}

bool game_changed_since(uint32_t since, const char* what)
{
    if (game_build() < since) return false;
    if (g_port_misses.fetch_add(1) < 20)
        swlog("PORT: %s: the game changed it in build %08x (running %08x); off until reworked for it", what ? what : "part",
              since, game_build());
    return true;
}

void mod_ported_to(uint32_t build_timestamp)
{
    g_ported_to = build_timestamp;
    if (not_client()) {
        if (server_port_data())
            swlog("dedicated server build %08x with the loader's server port data: %zu ranges", game_build(), ranges().size());
        else
            swlog("dedicated server build %08x: the loader has no port data for it; parts that need game addresses or "
                  "fields stay off", game_build());
        return;
    }
    if (!game_build_ported()) return;
    const char* not_ported = build_timestamp == kPortToBuild ? "" : "; this mod is NOT ported to its own data's build";
    size_t fields_found = 0;
    for (const PortField& f : fields()) fields_found += f.value != kPortFieldUnresolved;
    if (is_table_build())
        swlog("running on build %08x through the port table (%zu ranges from %08x), %zu/%zu fields%s", game_build(),
              std::size(kPortRanges), kPortFromBuild, fields_found, fields().size(), not_ported);
    else if (use_core_port())
        swlog("running on build %08x with the loader's port data (%s, signatures %08x; this mod's own: %08x): %zu of %zu "
              "ranges, %zu/%zu fields; parts needing the others switch off%s", game_build(),
              core_port()->table_build == game_build() ? "ported to it" : "not ported yet", core_port()->sig_build,
              kSigBuild, ranges().size(), core_keys().size(), fields_found, fields().size(), not_ported);
    else
        swlog("running on build %08x, not ported yet: %zu of %zu ranges found by signature (from %08x), %zu/%zu fields; "
              "parts needing the others switch off%s", game_build(), ranges().size(), std::size(kSigRanges), kSigBuild,
              fields_found, fields().size(), not_ported);
}

// Dedicated server, a loader with the whole game keyed by client addresses (SWML_HOST_SERVER_CLIENT_RANGES) for the
// client build this mod's own port table maps to: an address the loader's server table doesn't have (this mod is newer
// than the loader) goes original -> client through this mod's table, then client -> server through the loader's.
const std::vector<PortRange>& server_client_ranges()
{
    static const std::vector<PortRange> v = [] {
        const swml_host_info* h = host();
        if (!h || h->kind != SWML_HOST_DEDICATED_SERVER || !(h->flags & SWML_HOST_SERVER_CLIENT_RANGES) ||
            h->size < offsetof(swml_host_info, server_client_build) + sizeof(uint32_t) || h->server_client_build != kPortToBuild ||
            !SWML_API_HAS_PORT(g_api))
            return std::vector<PortRange>{};
        return found_only(core_ranges(2));
    }();
    return v;
}

uintptr_t server_through_client(uint32_t rva)
{
    if (server_client_ranges().empty()) return 0;
    const PortRange* own = nullptr;
    for (const PortRange& r : kPortRanges) // this mod's own original -> client build table (the smallest range wins)
        if (rva >= r.old_rva && rva - r.old_rva < r.size && (!own || r.size < own->size)) own = &r;
    if (!own) return 0;
    const uint32_t client = own->new_rva + (rva - own->old_rva);
    if (const PortRange* r = containing(server_client_ranges(), client)) return game_base() + r->new_rva + (client - r->old_rva);
    return 0;
}

uintptr_t game_live_wrap(uintptr_t ghidra_address)
{
    if (dedicated_server()) {
        const auto* h = host();
        if (h && (h->flags & SWML_HOST_SERVER_WRAP_RANGES) && SWML_API_HAS_PORT(g_api)) {
            static const auto wraps = found_only(core_ranges(3));
            const uint32_t key = static_cast<uint32_t>(ghidra_address - kGhidraImageBase);
            if (const PortRange* r = containing(wraps, key)) return game_base() + r->new_rva;
        }
    }
    return game_live_if_mapped(ghidra_address);
}

bool hook_game_wrap(uintptr_t address, void* detour, void** original)
{
    const uintptr_t live = game_live_wrap(address);
    if (!live) { game_live(address); return false; }
    return hook_address(live, detour, original);
}

uintptr_t game_live_if_mapped(uintptr_t ghidra_address)
{
    uint32_t rva = static_cast<uint32_t>(ghidra_address - kGhidraImageBase);
    if (!game_build_ported()) return game_base() + rva;
    if (const PortRange* r = containing(ranges(), rva)) return game_base() + r->new_rva + (rva - r->old_rva);
    if (not_client()) return server_port_data() ? server_through_client(rva) : 0;
    // An address the core's data doesn't know (this mod is newer than the loader): this mod's own data.
    if (use_core_port() && !containing(core_keys(), rva))
        if (const PortRange* r = containing(own_ranges(), rva)) return game_base() + r->new_rva + (rva - r->old_rva);
    return 0;
}

void game_code_missing(const char* what)
{
    if (g_port_misses.fetch_add(1) < 20) swlog("PORT: %s isn't available on build %08x", what ? what : "game code", game_build());
}

uintptr_t game_live(uintptr_t ghidra_address)
{
    if (uintptr_t live = game_live_if_mapped(ghidra_address)) return live;
    if (g_port_misses.fetch_add(1) < 20)
        swlog(not_client() && !server_port_data() ? "PORT: %llx: no port data for this dedicated server build"
                                                  : "PORT: %llx is not in the port table",
              static_cast<unsigned long long>(ghidra_address));
    return 0;
}

size_t game_field(const char* owner, size_t original_offset)
{
    if (!g_api || !owner) return 0;
    if (game_build() == kOriginalBuild) return original_offset;
    const uint32_t original = static_cast<uint32_t>(original_offset);
    uint32_t value = 0;
    // On the loader's data, this mod's own anchors (read from the same running game) fill what that data can't place:
    // a loader older than the mod brackets a newly anchored field between anchors that moved differently.
    PortFieldLookup r = port_field_lookup(fields(), owner, original, &value);
    // (own_fields() maps the game exe and reads this mod's anchors: only when the loader's answer needs it.)
    if (r != PortFieldLookup::found && use_core_port())
        r = port_field_lookup_layered(fields(), own_fields(), owner, original, &value);
    if (r == PortFieldLookup::found) return value;
    if (g_port_misses.fetch_add(1) < 20)
        swlog("FIELD: %s+%x %s on build %08x", owner, original,
              not_client() && !server_port_data() ? "has no port data on this dedicated server"
              : r == PortFieldLookup::unresolved  ? "can't be trusted (its anchors changed, or a field was inserted next to it)"
                                                  : "is not anchored (sdk/port_fields.txt)", game_build());
    return 0;
}

uintptr_t game_ghidra(uintptr_t live)
{
    if (!live || live < game_base()) return 0;
    uint32_t rva = static_cast<uint32_t>(live - game_base());
    if (!game_build_ported()) return kGhidraImageBase + rva;
    const auto& v = by_new();
    auto it = std::upper_bound(v.begin(), v.end(), rva, [](uint32_t x, const PortRange& r) { return x < r.new_rva; });
    while (it != v.begin()) {
        --it;
        if (rva - it->new_rva < it->size) return kGhidraImageBase + it->old_rva + (rva - it->new_rva);
        if (rva - it->new_rva > 0x100000) break;
    }
    return 0;
}

bool hook_api(const wchar_t* module, const char* proc, void* detour, void** original)
{
    if (g_api->hook_export(g_mod, module, proc, detour, original) == 0) return false;
    g_hooks_made.fetch_add(1);
    if (HMODULE h = GetModuleHandleW(module)) note_part_hook(reinterpret_cast<void*>(GetProcAddress(h, proc))); // the core's target
    return true;
}

bool hook_address(uintptr_t target, void* detour, void** original)
{
    char what[32];
    uintptr_t ghidra = game_ghidra(target);
    snprintf(what, sizeof(what), "%llx", static_cast<unsigned long long>(ghidra ? ghidra : target - game_base() + kGhidraImageBase));
    if (g_api->hook(g_mod, reinterpret_cast<void*>(target), detour, original, what) == 0) return false;
    g_hooks_made.fetch_add(1);
    note_part_hook(reinterpret_cast<void*>(target));
    return true;
}

HookYield hook_address_yielding(uintptr_t target, void* detour, void** original)
{
    if (!SWML_API_HAS_HOOK_YIELDING(g_api)) return hook_address(target, detour, original) ? HookYield::hooked : HookYield::failed;
    // The part's name is the group: when one of its yielding hooks has to step aside later (another mod hooks the
    // same function after it), the core takes all of them off, so a fix made of several hooks never runs half.
    char what[160];
    uintptr_t ghidra = game_ghidra(target);
    const unsigned long long key = ghidra ? ghidra : target - game_base() + kGhidraImageBase;
    if (g_part_name && g_part_thread == GetCurrentThreadId()) snprintf(what, sizeof(what), "%s", g_part_name);
    else snprintf(what, sizeof(what), "%llx", key);
    const int r = g_api->hook_yielding(g_mod, reinterpret_cast<void*>(target), detour, original, what);
    if (r == 2) return HookYield::stepped_aside;
    if (r != 1) return HookYield::failed;
    g_hooks_made.fetch_add(1);
    note_part_hook(reinterpret_cast<void*>(target));
    return HookYield::hooked;
}

bool unhook_address(uintptr_t target)
{
    if (!SWML_API_HAS_UNHOOK(g_api)) return false;
    g_api->unhook(g_mod, reinterpret_cast<void*>(target));
    return true;
}

bool hook_game(uintptr_t ghidra_address, void* detour, void** original)
{
    if (!game_build_matches()) {
        swlog("hook %llx refused: unknown game build", static_cast<unsigned long long>(ghidra_address));
        return false;
    }
    uintptr_t live = game_live(ghidra_address);
    if (!live) return false;
    return hook_address(live, detour, original);
}

bool status_line(const char* text, uint32_t color)
{
    if (!SWML_API_HAS_STATUS_LINE(g_api)) return false;
    g_api->status_line(g_mod, text, color);
    return true;
}

void present_add_callback(PresentCallback cb) { g_api->on_present(g_mod, &present_trampoline, reinterpret_cast<void*>(cb)); }

extern "C" __declspec(dllexport) int swml_mod_init(const swml_api* api, swml_mod* mod)
{
    // A newly compiled mod may still use only the v1 prefix on an older core.
    if (!api || api->version < 1 || api->size < SWML_API_V1_SIZE) return 0;
    g_api = api;
    g_mod = mod;
    for (auto fn : setups()) {
        if (!fn()) return 0;
    }
    int ok = 0, considered = 0, unported = 0;
    const bool client = !not_client(), server = dedicated_server();
    for (const HookDef& h : registry()) {
        if ((h.side == HookSide::client && !client) || (h.side == HookSide::server && !server)) {
            swlog("skip %s: %s only", h.name, h.side == HookSide::client ? "game client" : "dedicated server");
            continue;
        }
        ++considered;
        if (h.needs_known_build && !game_build_matches()) {
            swlog(not_client() ? "skip %s: needs game addresses this dedicated server has no port data for"
                               : "skip %s: needs the known game build", h.name);
            continue;
        }
        int misses = g_port_misses.load(), hooks = g_hooks_made.load();
        g_part_hooks.clear();
        g_part_thread = GetCurrentThreadId();
        g_part_name = h.name;
        InstallResult r = run_install(h.install);
        g_part_name = nullptr;
        g_part_thread = 0;
        bool missed = g_port_misses.load() != misses;
        // On a dedicated server the loader's server port data maps only the game code it could prove the same as the
        // client's: a part that stops at code it doesn't map, before hooking anything, isn't ported to servers yet and
        // nothing is broken (on a client that's a fault: its build's port is incomplete). A part that hooked first has
        // those hooks taken off again (swml_api unhook; at start-up they were never enabled), so it is just as off. With
        // a core that can't, or hooks this thread didn't see, they would keep running without the rest: a fault.
        // A part that crashed right after a miss read the missing (0) address: the same, logged as such (parts write
        // code only after their last lookup, so the read came before any write).
        if (!client && missed && (r == kFailed || r == kCrashed)) {
            const int made = g_hooks_made.load() - hooks;
            const char* crash = r == kCrashed ? "; it read the missing address while installing (caught)" : "";
            if (made == 0) {
                swlog("off %s: needs game code not ported to dedicated servers yet (PORT: above)%s", h.name, crash);
                ++unported;
                continue;
            }
            if (SWML_API_HAS_UNHOOK(g_api) && g_part_hooks.size() == size_t(made)) {
                for (auto it = g_part_hooks.rbegin(); it != g_part_hooks.rend(); ++it) g_api->unhook(g_mod, *it);
                g_part_hooks.clear();
                swlog("off %s: needs game code not ported to dedicated servers yet (PORT: above)%s; its %d hook%s taken off "
                      "again", h.name, crash, made, made == 1 ? "" : "s");
                ++unported;
                continue;
            }
            swlog("%s hooked game code before it reached game code not ported to dedicated servers: those hooks stay "
                  "(the part should find all its addresses first)", h.name);
        }
        // A part that went on without a piece the server data doesn't map (it checked the address and left that piece
        // off): running, the piece just isn't ported to servers yet. On a client the port should be complete: a fault.
        if (!client && missed && r == kInstalled) {
            swlog("installed %s, without game code not ported to dedicated servers yet (PORT: above)", h.name);
            ++ok;
            continue;
        }
        if (r != kInstalled || missed) swml_report_fault(g_api, g_mod);
        if (r == kCrashed)
            swlog("FAILED %s: crashed while installing%s; the other parts carry on", h.name,
                  missed ? " (it used an address missing from the port table)" : "");
        else if (r == kInstalled && missed)
            swlog("installed %s, but it asked for an address missing from the port table (see PORT: above)", h.name);
        else
            swlog("%s %s", r == kInstalled ? "installed" : "FAILED", h.name);
        ok += r == kInstalled;
    }
    if (considered == 0 && !registry().empty()) {
        // A dedicated-server-only mod has nothing to do in the game client: running, not a fault there.
        if (client) { mod_status("OK (nothing to do in the game client: it works in dedicated servers)"); return 1; }
        mod_status("nothing to do in a dedicated server (all its parts are for the game client)");
        return 0;
    }
    // Callback/service-only mods need no private native hooks.
    if (ok == 0 && (!registry().empty() || setups().empty())) {
        if (unported && unported == considered)
            mod_status("not running: none of its parts is ported to this dedicated server build yet");
        else
            mod_status("nothing could be installed (see this mod's log in logs\\mods)");
        return 0;
    }
    if (ok < considered && ok + unported == considered)
        mod_status("running %d of %d parts (the others aren't ported to dedicated servers yet; see logs\\mods)", ok, considered);
    else if (ok < considered)
        mod_status("partly running: %d of %d parts (see this mod's log in logs\\mods)", ok, considered);
    else
        mod_status("OK");
    return 1;
}
