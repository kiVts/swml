#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace hud_filter {
struct Ring { void** data; uint32_t capacity, head, count; };
constexpr size_t kVisible = 0x1c, kParent = 0x20, kChildren = 0x30;
constexpr uint32_t kMaxChildren = 64; // the HUD root has 5 children, the hud_interface 9
struct Flag { uint8_t* at; uint8_t value; };
struct Saved { Flag flags[2 * kMaxChildren]; uint32_t count = 0; };

inline uintptr_t vtable_of(const void* object) { uintptr_t table = 0; memcpy(&table, object, sizeof(table)); return table; }
inline const Ring* ring(const void* composite) {
    const auto* r = reinterpret_cast<const Ring*>(static_cast<const uint8_t*>(composite) + kChildren);
    if (!r->count) return r;
    return r->data && r->capacity && r->count <= r->capacity && r->count <= kMaxChildren ? r : nullptr;
}
inline void* child(const Ring& r, uint32_t i) { return r.data[(uint64_t(r.head) + i) % r.capacity]; }
inline void* parent(const void* object) { void* p = nullptr; memcpy(&p, static_cast<const uint8_t*>(object) + kParent, sizeof(p)); return p; }

inline void* hud_child(void* root, uintptr_t hud_table) {
    if (!root || !hud_table) return nullptr;
    const Ring* r = ring(root);
    if (!r) return nullptr;
    void* found = nullptr;
    for (uint32_t i = 0; i < r->count; ++i) {
        void* c = child(*r, i);
        if (c && vtable_of(c) == hud_table && parent(c) == root) { if (found) return nullptr; found = c; }
    }
    return found;
}
inline void restore(Saved& saved) {
    while (saved.count) { const Flag& f = saved.flags[--saved.count]; *f.at = f.value; }
}
inline bool hide(void* root, void* hud, uintptr_t notification_table, Saved& saved) {
    saved.count = 0;
    const Ring* outer = ring(root); const Ring* inner = ring(hud);
    if (!outer || !inner || !notification_table) return false;
    bool kept = false;
    for (uint32_t i = 0; i < inner->count; ++i) { void* c = child(*inner, i); if (c && vtable_of(c) == notification_table) kept = true; }
    if (!kept) return false;
    auto clear = [&](void* c) {
        auto* flag = static_cast<uint8_t*>(c) + kVisible;
        if (*flag) { saved.flags[saved.count++] = {flag, *flag}; *flag = 0; }
    };
    for (uint32_t i = 0; i < outer->count; ++i) { void* c = child(*outer, i); if (c && c != hud) clear(c); }
    for (uint32_t i = 0; i < inner->count; ++i) { void* c = child(*inner, i); if (c && vtable_of(c) != notification_table) clear(c); }
    return true;
}
}
