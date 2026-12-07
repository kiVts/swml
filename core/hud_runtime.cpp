#include "hud_runtime.h"
#include "core.h"
#include "json.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>

namespace {
std::mutex mutex;
std::set<swml_mod*> attached;
std::set<swml_mod*> hiders;
std::deque<sdk_hud::Notice> queue;
std::atomic<bool> any_hidden{false}, any_pending{false};
const NativeHudBackend* test_backend = nullptr;
uint64_t (*test_clock)() = nullptr;
const NativeHudBackend& backend() { return test_backend ? *test_backend : native_hud_backend(); }
uint64_t now() { return test_clock ? test_clock() : GetTickCount64(); }
bool available() { const auto& b = backend(); return b.available && b.enable && b.available(); }
void publish_locked() { any_hidden.store(!hiders.empty()); any_pending.store(!queue.empty()); }
void expire_locked(uint64_t at) {
    queue.erase(std::remove_if(queue.begin(), queue.end(), [&](const sdk_hud::Notice& n) {
        return at > n.queued_ms && at - n.queued_ms > sdk_hud::kExpiryMs; }), queue.end());
}
}

namespace sdk_hud {
void attach(swml_mod* mod) { std::lock_guard lock(mutex); attached.insert(mod); }
void drop(swml_mod* mod) {
    std::lock_guard lock(mutex);
    attached.erase(mod); hiders.erase(mod);
    queue.erase(std::remove_if(queue.begin(), queue.end(), [&](const Notice& n) { return n.owner == mod; }), queue.end());
    publish_locked();
}
uint64_t capabilities() {
    return available() ? uint64_t(SWML_V4_CAP_HUD_HIDE) | uint64_t(SWML_V4_CAP_NOTIFY) : 0;
}
bool text_ok(const char* text, uint32_t limit, bool newline) {
    if (!text) return false;
    const size_t length = strnlen_s(text, size_t(limit) + 1);
    if (length > limit || !swml_json::valid_utf8(std::string_view(text, length))) return false;
    for (size_t i = 0; i < length; ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if ((c < 0x20 && !(newline && c == '\n')) || c == 0x7f) return false;
    }
    return true;
}
swml_result hide(swml_mod* mod, int hidden) {
    {
        std::lock_guard lock(mutex);
        if (!attached.contains(mod)) return SWML_DENIED;
        if (!hidden) { hiders.erase(mod); publish_locked(); return SWML_OK; } // clearing never needs the game code
    }
    // Hooks install outside the lock: enable() may scan the image. A request made before it succeeded is not kept.
    if (!available() || !backend().enable()) return SWML_UNAVAILABLE;
    std::lock_guard lock(mutex);
    if (!attached.contains(mod)) return SWML_DENIED;
    hiders.insert(mod); publish_locked(); return SWML_OK;
}
swml_result notify(swml_mod* mod, const char* title, const char* message, uint32_t type) {
    if (!text_ok(title, kTitleBytes, false) || !text_ok(message, kMessageBytes, true) || type > kHighestType) return SWML_INVALID;
    {
        std::lock_guard lock(mutex);
        if (!attached.contains(mod)) return SWML_DENIED;
    }
    if (!available() || !backend().enable()) return SWML_UNAVAILABLE;
    Notice notice{mod, title, message, type, now()};
    std::lock_guard lock(mutex);
    if (!attached.contains(mod)) return SWML_DENIED;
    expire_locked(notice.queued_ms);
    const auto owned = size_t(std::count_if(queue.begin(), queue.end(), [&](const Notice& n) { return n.owner == mod; }));
    if (queue.size() >= kQueueTotal || owned >= kQueuePerOwner) return SWML_LIMIT;
    queue.push_back(std::move(notice)); publish_locked(); return SWML_OK;
}
bool hidden() { return any_hidden.load(std::memory_order_relaxed); }
bool pending() { return any_pending.load(std::memory_order_relaxed); }
size_t take(std::vector<Notice>& out, size_t max) {
    std::lock_guard lock(mutex);
    expire_locked(now());
    size_t moved = 0;
    while (moved < max && !queue.empty()) { out.push_back(std::move(queue.front())); queue.pop_front(); ++moved; }
    publish_locked(); return moved;
}
size_t queued(swml_mod* owner) {
    std::lock_guard lock(mutex);
    return owner ? size_t(std::count_if(queue.begin(), queue.end(), [&](const Notice& n) { return n.owner == owner; })) : queue.size();
}
void set_backend_for_tests(const NativeHudBackend* b) { test_backend = b; }
void set_clock_for_tests(uint64_t (*clock)()) { test_clock = clock; }
}
