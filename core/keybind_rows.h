#pragma once
#include "input_bindings.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace kb_rows {
constexpr uint32_t kStride = 0x58, kCount = 0x87;
constexpr int32_t kNoKey = 0x6a, kNoMouse = 9, kNoPad = 0x31;
struct GameString { char* data; uint32_t length, capacity; };
struct Entry {
    GameString name;
    int32_t id, category;
    GameString label;
    int32_t key, default_key, mouse, default_mouse, pad, default_pad, pad_index, default_pad_index, axis, default_axis;
    uint8_t invert, default_invert, is_axis, has_pad;
    uint8_t reserved[4];
};
static_assert(sizeof(Entry) == kStride && offsetof(Entry, id) == 0x10 && offsetof(Entry, category) == 0x14 &&
              offsetof(Entry, label) == 0x18 && offsetof(Entry, key) == 0x28 && offsetof(Entry, mouse) == 0x30 &&
              offsetof(Entry, pad) == 0x38 && offsetof(Entry, pad_index) == 0x40 && offsetof(Entry, axis) == 0x48 &&
              offsetof(Entry, invert) == 0x50 && offsetof(Entry, is_axis) == 0x52 && offsetof(Entry, has_pad) == 0x53);
struct Ring { void** data; uint32_t capacity, head, count; };
static_assert(sizeof(Ring) == 0x18);

// Game key codes (sdk/keynames.h order) -> Windows virtual keys. 0 = no virtual key.
inline constexpr uint8_t kGameKeyVk[0x69] = {
    32, 222, 188, 189, 190, 191, 186, 187, 219, 220, 221, 192,           // space ' , - . / ; = [ \ ] `
    '0', '1', '2', '3', '4', '5', '6', '7', '8', '9',
    'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V',
    'W', 'X', 'Y', 'Z',
    112, 113, 114, 115, 116, 117, 118, 119, 120, 121, 122, 123,         // f1..f12
    27, 13, 9, 8, 45, 46, 37, 39, 40, 38, 34, 33, 36, 35,                // escape enter tab backspace insert delete
                                                                         // left right down up pgdn pgup home end
    20, 145, 144, 44, 19,                                                // capslock scroll num printscr pause
    96, 97, 98, 99, 100, 101, 102, 103, 104, 105,                        // num 0..9
    110, 111, 106, 109, 107, 0, 0,                                       // num . / * - + (num enter, num = : none)
    160, 162, 164, 91, 161, 163, 165, 92, 93,                            // lshift lctrl lalt lsuper r... menu
};
inline uint32_t vk_from_game_key(int32_t code) { return code >= 0 && code < int32_t(sizeof(kGameKeyVk)) ? kGameKeyVk[code] : 0; }
inline int32_t game_key_from_vk(uint32_t vk) {
    if (!vk) return kNoKey;
    for (int32_t i = 0; i < int32_t(sizeof(kGameKeyVk)); ++i) if (kGameKeyVk[i] == vk) return i;
    return kNoKey;
}
// Game mouse buttons: 0 lmb 1 rmb 2 mmb 3 mb4 4 mb5 (5..7 = mb6..mb8 have no virtual key).
inline uint32_t vk_from_game_mouse(int32_t button) {
    constexpr uint8_t map[5] = {1, 2, 4, 5, 6};
    return button >= 0 && button < 5 ? map[button] : 0;
}
inline int32_t game_mouse_from_vk(uint32_t vk) {
    for (int32_t i = 0; i < 5; ++i) if (vk_from_game_mouse(i) == vk) return i;
    return kNoMouse;
}
inline bool is_mouse_vk(uint32_t vk) { return vk == 1 || vk == 2 || (vk >= 4 && vk <= 6); }

// SDK binding -> entry key/mouse (one of them; modifiers have no column and are dropped from the row).
inline void store(Entry& entry, swml_input::Binding binding, bool defaults = false) {
    int32_t key = kNoKey, mouse = kNoMouse;
    if (is_mouse_vk(binding.key)) mouse = game_mouse_from_vk(binding.key); else key = game_key_from_vk(binding.key);
    if (defaults) { entry.default_key = key; entry.default_mouse = mouse; } else { entry.key = key; entry.mouse = mouse; }
}
// Entry -> SDK binding. Empty when the row holds a button SWML cannot deliver (mb6..mb8, num enter, num =).
inline std::optional<swml_input::Binding> binding(const Entry& entry) {
    if (entry.key != kNoKey) { auto vk = vk_from_game_key(entry.key); if (!vk) return std::nullopt; return swml_input::Binding{vk, 0}; }
    if (entry.mouse != kNoMouse) { auto vk = vk_from_game_mouse(entry.mouse); if (!vk) return std::nullopt; return swml_input::Binding{vk, 0}; }
    return swml_input::Binding{};
}
inline bool same_binding(const Entry& a, const Entry& b) {
    return a.key == b.key && a.mouse == b.mouse && a.pad == b.pad && a.pad_index == b.pad_index;
}
inline void copy_binding(Entry& to, const Entry& from) {
    to.key = from.key; to.mouse = from.mouse; to.pad = from.pad; to.pad_index = from.pad_index;
}
inline void reset_binding(Entry& entry) {
    entry.key = entry.default_key; entry.mouse = entry.default_mouse; entry.pad = entry.default_pad; entry.pad_index = entry.default_pad_index;
}
inline Entry make(GameString name, GameString label, int32_t category) {
    Entry entry{};
    entry.name = name; entry.label = label; entry.category = category;
    entry.key = entry.default_key = kNoKey; entry.mouse = entry.default_mouse = kNoMouse;
    entry.pad = entry.default_pad = kNoPad; entry.pad_index = entry.default_pad_index = -1;
    entry.axis = entry.default_axis = -1;
    entry.has_pad = 0; // no gamepad column: SWML delivers keyboard and mouse only
    return entry;
}

// The Controls screen writes a captured key to table[row->entry->id] (sign-extended id, stride 0x58). Place a
// mod entry so that address is inside buffer: id = ceil((buffer - table) / stride). Needs size >= 2 * stride.
// Null when the id would collide with the native entries or not fit 32 bits.
inline Entry* alias(uint8_t* table, uint8_t* buffer, size_t size, int32_t* id) {
    if (!table || !buffer || size < 2 * kStride) return nullptr;
    const int64_t distance = int64_t(reinterpret_cast<intptr_t>(buffer) - reinterpret_cast<intptr_t>(table));
    int64_t index = distance >= 0 ? (distance + kStride - 1) / kStride : -((-distance) / kStride);
    if (index >= 0 && index < int64_t(kCount)) return nullptr;
    if (index > INT32_MAX || index < INT32_MIN) return nullptr;
    uint8_t* at = table + index * int64_t(kStride);
    if (at < buffer || at + kStride > buffer + size) return nullptr;
    if (id) *id = int32_t(index);
    return reinterpret_cast<Entry*>(at);
}
inline int32_t find(const uint8_t* table, const char* name) {
    const size_t length = strlen(name);
    for (uint32_t i = 0; i < kCount; ++i) {
        const auto* entry = reinterpret_cast<const Entry*>(table + i * kStride);
        if (entry->name.data && entry->name.length == length && !memcmp(entry->name.data, name, length)) return int32_t(i);
    }
    return -1;
}
inline bool plausible_table(const uint8_t* table) {
    if (!table) return false;
    for (uint32_t i = 0; i < kCount; ++i) {
        const auto* entry = reinterpret_cast<const Entry*>(table + i * kStride);
        if (entry->id != int32_t(i) || entry->category < 0 || entry->category > 8 || !entry->name.data || entry->name.length > 64) return false;
    }
    return true;
}

inline void* ring_at(const Ring& ring, uint32_t i) { return ring.data[(ring.head + i) % ring.capacity]; }
inline int64_t ring_index(const Ring& ring, const void* item) {
    for (uint32_t i = 0; i < ring.count; ++i) if (ring_at(ring, i) == item) return i;
    return -1;
}
// Inserts item right after position `after` (append when after is the last). grow(ring, capacity) is the game's
// own ring grow (keeps order, resets head). False if the ring cannot grow.
template<class Grow> bool ring_insert_after(Ring& ring, uint32_t after, void* item, Grow grow) {
    if (after >= ring.count) return false;
    if (ring.count == ring.capacity) {
        uint32_t capacity = ring.capacity * 2 < 0x20 ? 0x20 : ring.capacity * 2;
        grow(&ring, capacity);
        if (ring.capacity < ring.count + 1 || !ring.data) return false;
    }
    ++ring.count;
    for (uint32_t i = ring.count - 1; i > after + 1; --i) ring.data[(ring.head + i) % ring.capacity] = ring_at(ring, i - 1);
    ring.data[(ring.head + after + 1) % ring.capacity] = item;
    return true;
}
} // namespace kb_rows
