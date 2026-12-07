#include "native_keybinds.h"
#include "core.h"
#include "core_v3.h"
#include "input_runtime.h"
#include "keybind_rows.h"
#include "native_keybind_signatures.h"
#include "native_ui_signatures.h"
#include "resolve.h"
#include <windows.h>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {
// cppcheck-suppress invalidPointerCast
template<class T> T& field(void* p, size_t offset) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(p) + offset); }
using kb_rows::Entry;
using kb_rows::Ring;
using Alloc = void* (*)(size_t);
using Grow = void (*)(Ring*, uint32_t);
using Attach = void* (*)(void*, uintptr_t, void*);
using Refresh = void (*)(void*, uintptr_t);
using Getter = uint8_t* (*)();
using Populate = void (*)(void*, uintptr_t, uintptr_t, uintptr_t, uint8_t*);
using ViewAction = uint64_t (*)(void*, uintptr_t, uintptr_t, uintptr_t);
using Dirty = uint64_t (*)(void*, uintptr_t);
using Dispatch = uint64_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uint64_t, uint64_t, uint64_t);

// Settings-screen layout: every displacement below is literal in a checked signature.
constexpr size_t kViewTab = 0x60, kViewControls = 0xd0, kControlsTable = 0xb0;   // apply, reset, key_target_ctor
constexpr size_t kTableWidth = 0x10, kTableHeight = 0x14, kTableChildren = 0x30, kTableRows = 0x78; // populate
constexpr size_t kRowY = 0x0c, kRowHeight = 0x14, kRowEntry = 0x58, kRowSize = 0xb0, kRowRefreshSlot = 40;
constexpr int32_t kControlsTab = 2;
constexpr float kRowHeightValue = 0.075f;

struct Bindings {
    Alloc alloc = nullptr; Grow grow = nullptr; Attach attach = nullptr; Getter getter = nullptr;
    uintptr_t populate = 0, apply = 0, reset = 0, dirty = 0, dispatch_key = 0, dispatch_mouse = 0;
    uintptr_t key_table = 0, key_action = 0, key_action_axis = 0;
    uint32_t gate = 0; float gap = 0;
};
Bindings g;
std::once_flag resolve_once;
bool resolved = false;
std::mutex install_mutex;
bool rows_attempted = false, gameplay_attempted = false;
std::atomic<bool> rows_live{false}, gameplay_live{false};
Populate original_populate; ViewAction original_apply, original_reset; Dirty original_dirty;
Dispatch original_key, original_mouse;

struct Row {
    swml_handle handle = 0;
    std::string name, label, after;   // storage the entries point at; kept for the process lifetime
    Entry committed{};
    uint8_t* buffer = nullptr;        // game heap, 2 * stride, never freed: a row of a closed screen may still point here
    Entry* working = nullptr;         // inside buffer, aliased for the Controls screen built last
    uint8_t* table = nullptr;         // that screen's working table (controls_tab + 0xb0)
    bool removed = false, persist_pending = false;
};
std::mutex mutex;
std::vector<std::unique_ptr<Row>> rows; // registration order; never shrinks (entries keep pointing at the strings)

uintptr_t relative_call(uintptr_t at) {
    if (*reinterpret_cast<const uint8_t*>(at) != 0xe8) return 0;
    int32_t delta = 0; memcpy(&delta, reinterpret_cast<const void*>(at + 1), 4);
    return at + 5 + delta;
}
uint32_t rd32(uintptr_t at) { uint32_t v = 0; memcpy(&v, reinterpret_cast<const void*>(at), 4); return v; }
uint8_t* call_getter(Getter getter) {
    __try { return getter(); } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
bool table_ok(const uint8_t* table) {
    __try { return kb_rows::plausible_table(table); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
kb_rows::GameString game_string(std::string& text) { return {text.data(), uint32_t(text.size()), uint32_t(text.size() + 1)}; }
uintptr_t vtable_of(void* object) { return object ? *static_cast<uintptr_t*>(object) : 0; }

bool resolve() {
    if (core_dedicated_server()) return false; // HookSide::client: Controls and gameplay keys have no place on a server
    std::map<std::string, uintptr_t> found;
    for (const auto& sig : kNativeKeybindSignatures) {
        auto address = native_find_pattern(sig.pattern);
        if (!address) { corelog("native keybind rows unavailable: %s changed or is ambiguous", sig.name); return false; }
        found[sig.name] = address;
    }
    const uintptr_t head = found["populate_head"];
    for (const char* block : {"populate_loop", "populate_rows", "populate_tail"})
        if (found[block] <= head || found[block] >= head + 0x1000) { corelog("native keybind rows unavailable: %s outside populate", block); return false; }
    if (relative_call(found["load_tab"] + kKbLoadTabPopulateCall) != head ||
        found["load_tab"] <= found["load_tab_head"] || found["load_tab"] - found["load_tab_head"] > 0x400) {
        corelog("native keybind rows unavailable: the Controls tab no longer builds its table with populate"); return false;
    }
    const uintptr_t target = native_find_vtable("key_target@c_ui_main_menu_settings_view");
    const char* captures[3] = {"capture_key", "capture_pad", "capture_mouse"};
    for (int i = 0; i < 3; ++i)
        if (!target || reinterpret_cast<const uintptr_t*>(target)[20 + i] != found[captures[i]]) {
            corelog("native keybind rows unavailable: key capture slot %d changed", 20 + i); return false;
        }
    g.key_table = native_find_vtable("key_table@c_ui_main_menu_settings_view");
    g.key_action = native_find_vtable("key_action@key_table@c_ui_main_menu_settings_view");
    g.key_action_axis = native_find_vtable("key_action_axis@key_table@c_ui_main_menu_settings_view");
    if (!g.key_table || !g.key_action || !g.key_action_axis) { corelog("native keybind rows unavailable: Controls RTTI"); return false; }
    g.alloc = reinterpret_cast<Alloc>(relative_call(found["populate_rows"] + kKbRowAllocCall));
    g.grow = reinterpret_cast<Grow>(relative_call(found["populate_rows"] + kKbRingGrowCall));
    uintptr_t attach = 0;
    for (const auto& sig : kNativeUiSignatures) if (!strcmp(sig.name, "attach")) attach = native_find_pattern(sig.pattern);
    g.attach = reinterpret_cast<Attach>(attach);
    const uintptr_t gap_load = head + kKbRowGapLoad;
    const uintptr_t gap_at = gap_load + kKbRowGapLoadSize + int32_t(rd32(gap_load + kKbRowGapLoadSize - 4));
    memcpy(&g.gap, reinterpret_cast<const void*>(gap_at), 4);
    if (!g.alloc || !g.grow || !g.attach || !(g.gap > 0.001f && g.gap < 0.1f)) { corelog("native keybind rows unavailable: helpers"); return false; }
    g.dispatch_key = found["dispatch_key"]; g.dispatch_mouse = found["dispatch_mouse"];
    const uint32_t gate_key = rd32(g.dispatch_key + kKbGate_dispatch_key), gate_mouse = rd32(g.dispatch_mouse + kKbGate_dispatch_mouse);
    const uintptr_t getter = relative_call(g.dispatch_key + kKbGetterCall_dispatch_key);
    if (gate_key != gate_mouse || gate_key > 0x100000 || !getter || getter != relative_call(g.dispatch_mouse + kKbGetterCall_dispatch_mouse)) {
        corelog("native keybind rows unavailable: gameplay dispatchers disagree"); return false;
    }
    g.gate = gate_key; g.getter = reinterpret_cast<Getter>(getter);
    uint8_t* table = call_getter(g.getter);
    if (!table_ok(table) || kb_rows::find(table, "action_return_to_workbench") < 0) {
        corelog("native keybind rows unavailable: the game's keybind table is not the expected 0x87 entries"); return false;
    }
    g.populate = head; g.apply = found["apply"]; g.reset = found["reset"]; g.dirty = found["dirty"];
    corelog("native keybind rows: bindings verified (gate +0x%x, row gap %.3f)", g.gate, g.gap);
    return true;
}

Row* row_for(swml_handle handle) {
    for (auto& row : rows) if (row->handle == handle && !row->removed) return row.get();
    return nullptr;
}

// Adds every registered mod row to a key_table populate just built. Runs on the UI thread at Controls open. Game
// code (mount/refresh) runs without this file's lock held: it can reach SDK hooks that take sdk_input's lock, and
// sdk_input calls row_set/row_remove with that lock held.
struct Placement { Row* row; std::string after, label; Entry committed; uint8_t* buffer; };
void add_rows(void* kt, uintptr_t ctx, uint8_t* table) {
    if (vtable_of(kt) != g.key_table || !table_ok(table)) return;
    std::vector<Placement> work;
    std::vector<const void*> known;
    {
        std::lock_guard lock(mutex);
        for (auto& row : rows) {
            if (row->working) known.push_back(row->working);
            if (!row->removed) work.push_back({row.get(), row->after, row->label, row->committed, row->buffer});
        }
    }
    auto& actions = field<Ring>(kt, kTableRows);
    auto& children = field<Ring>(kt, kTableChildren);
    auto row_entry = [&](uint32_t i) { return field<void*>(kb_rows::ring_at(actions, i), kRowEntry); };
    auto is_known = [&](const void* entry) { for (auto* item : known) if (item == entry) return true; return false; };
    for (auto& item : work) {
        const int32_t index = kb_rows::find(table, item.after.c_str());
        if (index < 0) { corelog("native keybind row \"%s\": no vanilla row %s", item.label.c_str(), item.after.c_str()); continue; }
        auto* anchor_entry = reinterpret_cast<Entry*>(table + uint32_t(index) * kb_rows::kStride);
        int64_t position = -1;
        for (uint32_t i = 0; i < actions.count; ++i) if (row_entry(i) == anchor_entry) position = i;
        if (position < 0) continue;
        void* anchor = kb_rows::ring_at(actions, uint32_t(position));
        if (vtable_of(anchor) != g.key_action && vtable_of(anchor) != g.key_action_axis) continue;
        bool present = false; // never twice on one table
        for (uint32_t i = 0; item.buffer && i < actions.count; ++i) {
            auto* entry = static_cast<uint8_t*>(row_entry(i));
            present |= entry >= item.buffer && entry < item.buffer + 2 * kb_rows::kStride;
        }
        if (present) continue;
        // Several mod rows after one vanilla row keep registration order.
        while (uint32_t(position) + 1 < actions.count && is_known(row_entry(uint32_t(position) + 1))) ++position;
        void* previous = kb_rows::ring_at(actions, uint32_t(position));
        if (!item.buffer) {
            item.buffer = static_cast<uint8_t*>(g.alloc(2 * kb_rows::kStride));
            if (!item.buffer) continue;
            memset(item.buffer, 0, 2 * kb_rows::kStride);
        }
        int32_t id = 0;
        Entry* working = kb_rows::alias(table, item.buffer, 2 * kb_rows::kStride, &id);
        if (!working) { corelog("native keybind row \"%s\": no entry id fits", item.label.c_str()); continue; }
        void* object = g.alloc(kRowSize);
        if (!object) continue;
        memset(object, 0, kRowSize);
        *working = item.committed;
        working->id = id;
        working->category = anchor_entry->category;
        const float width = field<float>(kt, kTableWidth);
        const float y = field<float>(previous, kRowY) - (field<float>(previous, kRowHeight) + g.gap);
        field<float>(object, kRowY) = y;
        field<float>(object, 0x10) = width;
        field<float>(object, kRowHeight) = kRowHeightValue;
        field<uint16_t>(object, 0x1c) = 1;
        field<float>(object, 0x28) = 1.0f;
        field<uint8_t>(object, 0x48) = width < 0.0f ? 1 : 0;
        field<void*>(object, kRowEntry) = working;
        field<uintptr_t>(object, 0) = g.key_action;
        // Everything below the row it follows moves down by one row.
        const float delta = kRowHeightValue + g.gap, limit = field<float>(previous, kRowY) - 1e-4f;
        for (uint32_t i = 0; i < children.count; ++i) {
            void* child = kb_rows::ring_at(children, i);
            if (child && field<float>(child, kRowY) < limit) field<float>(child, kRowY) -= delta;
        }
        g.attach(kt, ctx, object); // child ring + mount + parent, as populate does for every row
        if (!kb_rows::ring_insert_after(actions, uint32_t(position), object, g.grow))
            corelog("native keybind row \"%s\": row list did not grow", item.label.c_str());
        reinterpret_cast<Refresh>(reinterpret_cast<const uintptr_t*>(g.key_action)[kRowRefreshSlot])(object, ctx);
        field<float>(kt, kTableHeight) += delta;
        known.push_back(working);
        std::lock_guard lock(mutex);
        item.row->buffer = item.buffer;
        item.row->committed.category = working->category;
        item.row->working = working;
        item.row->table = table;
        if (item.row->removed) { working->key = kb_rows::kNoKey; working->mouse = kb_rows::kNoMouse; }
        else if (!kb_rows::same_binding(item.row->committed, item.committed)) kb_rows::copy_binding(*working, item.row->committed);
    }
}
void populate_hook(void* kt, uintptr_t ctx, uintptr_t unused, uintptr_t pad_axis, uint8_t* table) {
    original_populate(kt, ctx, unused, pad_axis, table);
    if (rows_live.load()) add_rows(kt, ctx, table);
}
uint8_t* controls_table(void* view) {
    if (!view || field<int32_t>(view, kViewTab) != kControlsTab) return nullptr;
    void* controls = field<void*>(view, kViewControls);
    return controls ? static_cast<uint8_t*>(controls) + kControlsTable : nullptr;
}
struct Applied { swml_handle handle; swml_input::Binding binding; bool persist; };
uint64_t apply_hook(void* view, uintptr_t ctx, uintptr_t r8, uintptr_t settings) {
    std::vector<Applied> applied;
    if (uint8_t* table = rows_live.load() ? controls_table(view) : nullptr) {
        std::lock_guard lock(mutex);
        for (auto& row : rows) {
            Entry* working = row->working;
            if (row->removed || !working || row->table != table) continue;
            if (kb_rows::same_binding(*working, row->committed) && (working->key != kb_rows::kNoKey || working->mouse != kb_rows::kNoMouse)) {
                // A vanilla row of the same section took this key in this session: the native conflict loops
                // only see the 0x87 entries, so steal it back the way they would have.
                for (uint32_t i = 0; i < kb_rows::kCount; ++i) {
                    const auto* entry = reinterpret_cast<const Entry*>(table + i * kb_rows::kStride);
                    if (entry->category != working->category) continue;
                    if ((working->key != kb_rows::kNoKey && entry->key == working->key) ||
                        (working->mouse != kb_rows::kNoMouse && entry->mouse == working->mouse)) {
                        working->key = kb_rows::kNoKey; working->mouse = kb_rows::kNoMouse;
                    }
                }
            }
            if (kb_rows::same_binding(*working, row->committed) && !row->persist_pending) continue;
            auto binding = kb_rows::binding(*working);
            if (!binding) { // a button SWML cannot deliver (mb6..mb8, num enter, num =): leave it unbound
                corelog("native keybind row \"%s\": that button can't be used, unbound", row->label.c_str());
                working->key = kb_rows::kNoKey; working->mouse = kb_rows::kNoMouse; binding = swml_input::Binding{};
            }
            kb_rows::copy_binding(row->committed, *working);
            row->persist_pending = false;
            applied.push_back({row->handle, *binding, true});
        }
    }
    auto result = original_apply(view, ctx, r8, settings);
    for (const auto& item : applied) sdk_input::native_row_applied(item.handle, item.binding, item.persist);
    return result;
}
uint64_t reset_hook(void* view, uintptr_t ctx, uintptr_t r8, uintptr_t settings) {
    std::vector<Applied> applied;
    if (uint8_t* table = rows_live.load() ? controls_table(view) : nullptr) {
        // The game resets the working table and makes it live without saving; mod rows do the same and are
        // written to the mod's settings on the next Apply.
        std::lock_guard lock(mutex);
        for (auto& row : rows) {
            if (row->removed || !row->working || row->table != table) continue;
            kb_rows::reset_binding(*row->working);
            if (kb_rows::same_binding(*row->working, row->committed)) continue;
            kb_rows::copy_binding(row->committed, *row->working);
            row->persist_pending = true;
            auto binding = kb_rows::binding(row->committed);
            applied.push_back({row->handle, binding ? *binding : swml_input::Binding{}, false});
        }
    }
    auto result = original_reset(view, ctx, r8, settings);
    for (const auto& item : applied) sdk_input::native_row_applied(item.handle, item.binding, item.persist);
    return result;
}
uint64_t dirty_hook(void* controls, uintptr_t settings) {
    auto result = original_dirty(controls, settings);
    if ((result & 0xff) || !rows_live.load() || !controls) return result;
    uint8_t* table = static_cast<uint8_t*>(controls) + kControlsTable;
    std::lock_guard lock(mutex);
    for (auto& row : rows)
        if (!row->removed && row->working && row->table == table && !kb_rows::same_binding(*row->working, row->committed))
            return (result & ~uint64_t(0xff)) | 1;
    return result;
}
void observe(void* simulation, uint32_t vk, uint64_t action) {
    if (gameplay_live.load() && simulation && !field<uint8_t>(simulation, g.gate)) sdk_input::gameplay_key(vk, int32_t(action));
}
uint64_t key_hook(void* simulation, uintptr_t a, uintptr_t b, uintptr_t c, uint64_t d, uint64_t key, uint64_t action) {
    observe(simulation, kb_rows::vk_from_game_key(int32_t(key)), action);
    return original_key(simulation, a, b, c, d, key, action);
}
uint64_t mouse_hook(void* simulation, uintptr_t a, uintptr_t b, uintptr_t c, uint64_t d, uint64_t button, uint64_t action) {
    observe(simulation, kb_rows::vk_from_game_mouse(int32_t(button)), action);
    return original_mouse(simulation, a, b, c, d, button, action);
}
bool hook(uintptr_t target, void* detour, void* original, const char* name) {
    return core_internal_hook(reinterpret_cast<void*>(target), detour, static_cast<void**>(original), name);
}
bool install_rows() {
    std::lock_guard lock(install_mutex);
    if (rows_live.load()) return true;
    if (rows_attempted || !native_keybinds::available()) return false;
    rows_attempted = true; // a partial chain stays installed but inert (rows_live false)
    bool okay = hook(g.populate, reinterpret_cast<void*>(&populate_hook), &original_populate, "SDK Controls rows (populate)") &&
                hook(g.apply, reinterpret_cast<void*>(&apply_hook), &original_apply, "SDK Controls rows (apply)") &&
                hook(g.reset, reinterpret_cast<void*>(&reset_hook), &original_reset, "SDK Controls rows (reset)") &&
                hook(g.dirty, reinterpret_cast<void*>(&dirty_hook), &original_dirty, "SDK Controls rows (unsaved changes)");
    rows_live.store(okay);
    return okay;
}
} // namespace

namespace native_keybinds {
bool available() {
    std::call_once(resolve_once, [] { resolved = resolve(); });
    return resolved;
}
bool gameplay_enable() {
    std::lock_guard lock(install_mutex);
    if (gameplay_live.load()) return true;
    if (gameplay_attempted || !available()) return false;
    gameplay_attempted = true;
    bool okay = hook(g.dispatch_key, reinterpret_cast<void*>(&key_hook), &original_key, "SDK gameplay keys (keyboard)") &&
                hook(g.dispatch_mouse, reinterpret_cast<void*>(&mouse_hook), &original_mouse, "SDK gameplay keys (mouse)");
    gameplay_live.store(okay);
    return okay;
}
bool row_add(swml_handle action, const char* label, const char* after, swml_input::Binding current, swml_input::Binding defaults) {
    if (!install_rows()) return false;
    auto row = std::make_unique<Row>();
    row->handle = action; row->label = label; row->after = after;
    row->name = "swml_action_" + std::to_string(action);
    row->committed = kb_rows::make(game_string(row->name), game_string(row->label), 0);
    kb_rows::store(row->committed, current);
    kb_rows::store(row->committed, defaults, true);
    std::lock_guard lock(mutex);
    if (row_for(action)) return false;
    rows.push_back(std::move(row));
    return true;
}
void row_set(swml_handle action, swml_input::Binding current) {
    std::lock_guard lock(mutex);
    Row* row = row_for(action);
    if (!row) return;
    const Entry previous = row->committed;
    kb_rows::store(row->committed, current);
    // An open screen whose row still shows the old binding follows the change instead of reporting it unsaved.
    if (row->working && kb_rows::same_binding(*row->working, previous)) kb_rows::copy_binding(*row->working, row->committed);
}
void row_remove(swml_handle action) {
    std::lock_guard lock(mutex);
    Row* row = row_for(action);
    if (!row) return;
    row->removed = true;
    if (row->working) { row->working->key = kb_rows::kNoKey; row->working->mouse = kb_rows::kNoMouse; }
}
} // namespace native_keybinds
