#include "hud_runtime.h"
#include "hud_filter.h"
#include "core.h"
#include "core_v3.h"
#include "native_hud_signatures.h"
#include "native_ui_signatures.h"
#include "resolve.h"
#include <windows.h>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace {
struct String { char* data; uint32_t length, capacity; };
using RootCall = void (*)(void*, uintptr_t);
using Reserve = void (*)(String*, uint32_t);
using Release = void (*)(void*);
using Notify = void (*)(void*, String*, String*, int32_t);

struct Bindings {
    uintptr_t root_draw = 0, root_update = 0, notify = 0;
    Reserve reserve = nullptr; Release release = nullptr;
    uintptr_t hud_table = 0, notification_table = 0, mission_map_table = 0;
};
Bindings g;
std::once_flag resolve_once;
bool resolved = false;
std::mutex install_mutex;
bool attempted = false;
std::atomic<bool> live{false};
RootCall original_draw = nullptr, original_update = nullptr;

uintptr_t relative_call(uintptr_t at) {
    if (*reinterpret_cast<const uint8_t*>(at) != 0xe8) return 0;
    int32_t delta = 0; memcpy(&delta, reinterpret_cast<const void*>(at + 1), 4);
    return at + 5 + delta;
}
uintptr_t slot(uintptr_t table, size_t index) { return table ? reinterpret_cast<const uintptr_t*>(table)[index] : 0; }
uintptr_t ui_pattern(const char* name) {
    for (const auto& sig : kNativeUiSignatures) if (!strcmp(sig.name, name)) return native_find_pattern(sig.pattern);
    return 0;
}

bool resolve() {
    if (core_dedicated_server()) return false; // HookSide::client: no HUD on a server
    std::map<std::string, uintptr_t> found;
    for (const auto& sig : kNativeHudSignatures) {
        const auto address = native_find_pattern(sig.pattern);
        if (!address) { corelog("native HUD unavailable: %s changed or is ambiguous", sig.name); return false; }
        found[sig.name] = address;
    }
    const uintptr_t reserve = ui_pattern("reserve_string"), text_ctor = ui_pattern("text_ctor");
    const uintptr_t release = text_ctor ? relative_call(text_ctor + kUiStringReleaseCallOffset) : 0;
    if (!reserve || !release || relative_call(found["mm_notify"] + kHudNotifyReserveCall) != reserve ||
        relative_call(found["mm_notify"] + kHudNotifyFreeCall) != release) {
        corelog("native HUD unavailable: the notification strings are no longer the game-heap strings the SDK builds"); return false;
    }
    if (relative_call(found["mm_update_head"] + kHudMmUpdateRootCall) != found["root_update"]) {
        corelog("native HUD unavailable: c_mission_map no longer updates its HUD root with the UI root update"); return false;
    }
    const uintptr_t composite_draw = slot(native_find_vtable("mm_ui_element_composite"), 4);
    if (!composite_draw || relative_call(found["root_draw"] + kHudRootDrawCompositeCall) != composite_draw) {
        corelog("native HUD unavailable: the UI root draw no longer draws through the composite draw"); return false;
    }
    g.hud_table = native_find_vtable("c_ui_element_hud_interface");
    g.notification_table = native_find_vtable("c_ui_element_notification_system");
    g.mission_map_table = native_find_vtable("c_mission_map");
    // The filter relies on the composite draw skipping children whose visible byte is 0.
    if (!g.hud_table || !g.notification_table || slot(g.hud_table, 4) != composite_draw ||
        slot(g.notification_table, 4) != composite_draw) {
        corelog("native HUD unavailable: hud_interface / notification system RTTI or draw changed"); return false;
    }
    if (!g.mission_map_table || slot(g.mission_map_table, 0) != found["mm_notify"]) {
        corelog("native HUD unavailable: c_mission_map slot 0 is not the signed notification function"); return false;
    }
    g.root_draw = found["root_draw"]; g.root_update = found["root_update"]; g.notify = found["mm_notify"];
    g.reserve = reinterpret_cast<Reserve>(reserve); g.release = reinterpret_cast<Release>(release);
    corelog("native HUD: hide filter and notifications available");
    return true;
}
bool available() {
    std::call_once(resolve_once, [] { resolved = resolve(); });
    return resolved;
}

void* mission_map_of(void* root, void* hud) {
    auto* mm = static_cast<uint8_t*>(root) - kMmHudRoot;
    if (hud_filter::vtable_of(mm) != g.mission_map_table || slot(g.mission_map_table, 0) != g.notify) return nullptr;
    void* field = nullptr; memcpy(&field, mm + kMmHudInterface, sizeof(field));
    if (field != hud) return nullptr;
    void* system = nullptr; memcpy(&system, static_cast<uint8_t*>(hud) + kHudNotificationSystem, sizeof(system));
    return system && hud_filter::vtable_of(system) == g.notification_table ? mm : nullptr;
}
void* hud_mission_map(void* root) {
    __try {
        void* hud = hud_filter::hud_child(root, g.hud_table);
        return hud ? mission_map_of(root, hud) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
bool filter(void* root, hud_filter::Saved& saved) {
    __try {
        void* hud = hud_filter::hud_child(root, g.hud_table);
        if (!hud || !mission_map_of(root, hud)) return false;
        return hud_filter::hide(root, hud, g.notification_table, saved);
    } __except (EXCEPTION_EXECUTE_HANDLER) { hud_filter::restore(saved); return false; }
}

bool game_string(String& out, const std::string& text) {
    out = {}; out.length = uint32_t(text.size());
    g.reserve(&out, out.length + 1);
    if (!out.data) return false;
    memcpy(out.data, text.c_str(), text.size() + 1);
    return true;
}
void deliver(void* root) {
    void* mm = hud_mission_map(root);
    if (!mm) return;
    std::vector<sdk_hud::Notice> notices;
    if (!sdk_hud::take(notices, sdk_hud::kDeliverPerFrame)) return;
    for (const auto& notice : notices) {
        String title{}, message{};
        if (!game_string(title, notice.title)) continue;
        if (!game_string(message, notice.message)) { g.release(title.data); continue; }
        // Consumes both strings (frees them with the game's _aligned_free and zeroes length/capacity).
        reinterpret_cast<Notify>(g.notify)(mm, &title, &message, int32_t(notice.type));
    }
}
void update_hook(void* root, uintptr_t context) {
    if (sdk_hud::pending()) deliver(root);
    original_update(root, context);
}
void draw_hook(void* root, uintptr_t renderer) {
    if (!sdk_hud::hidden()) { original_draw(root, renderer); return; }
    hud_filter::Saved saved;
    const bool filtered = filter(root, saved);
    original_draw(root, renderer);
    if (filtered) hud_filter::restore(saved);
}
bool enable() {
    if (!available()) return false;
    std::lock_guard lock(install_mutex);
    if (live.load()) return true;
    if (attempted) return false; // never chain a partially installed detour to itself on retry
    attempted = true;
    // check_hook_args: 2 register arguments each; check_hook_preserved: no caller keeps a volatile register.
    const bool okay =
        core_internal_hook(reinterpret_cast<void*>(g.root_update), reinterpret_cast<void*>(update_hook),
                           reinterpret_cast<void**>(&original_update), "SDK HUD notification delivery") &&
        core_internal_hook(reinterpret_cast<void*>(g.root_draw), reinterpret_cast<void*>(draw_hook),
                           reinterpret_cast<void**>(&original_draw), "SDK HUD hide filter");
    if (!okay) corelog("native HUD unavailable: hooks could not be installed");
    live.store(okay);
    return okay;
}
const NativeHudBackend backend{available, enable};
}
const NativeHudBackend& native_hud_backend() { return backend; }
