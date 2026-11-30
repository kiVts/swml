// Joining screen: the join dialog (join_dialog.cpp) while a join waits on the player; and when SWML refused the
// server, the screen's status line ("Connecting to server...", or the game's own error after the join was stopped)
// shows what was refused, why and what to do instead.
//
// The status line is the joining view's full-width text label. The game rewrites it every frame, so the text is
// applied in the view's update and again right before the label draws. The draw-time watch matches labels by
// rectangle, which other screens share, so it only edits a label that shows the joining view's own text, and only
// exists while a refusal is shown on a visible joining view.
#include "join_notice.h"
#include "join_dialog.h"
#include "core.h"
#include "health.h"
#include "multiplayer_gate.h"
#include "native_ui.h"
#include <windows.h>
#include <mutex>
#include <string>

namespace {
swml_mod owner = [] { swml_mod value; value.id = "swml.join"; return value; }();
constexpr swml_ui_rect status_rect{0.f, 0.f, 2.4f, 0.075f, SWML_UI_CENTER};
constexpr uint64_t view_stale_ms = 1000;
std::mutex state_mutex;
std::string game_text;        // what the game itself last put in the joining view's status line
swml_handle label_watch = 0;
uint64_t last_view = 0;
bool view_seen = false;

bool same(const swml_ui_rect& a, const swml_ui_rect& b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height && a.anchor == b.anchor;
}
std::string text_of(swml_ui_handle handle) {
    char text[2048]{};
    uint32_t needed = 0;
    return sdk_ui::get_text(&owner, handle, text, sizeof(text), &needed) == SWML_OK ? std::string(text) : std::string();
}
void apply(swml_ui_handle handle, const std::string& wanted) {
    if (sdk_ui::set_text(&owner, handle, wanted.c_str()) != SWML_OK) swml_health::note_fault();
}
void label(const swml_ui_event* event, void*) {
    if (event->kind != SWML_UI_MOUNT && event->kind != SWML_UI_UPDATE) return;
    const auto wanted = core_multiplayer_denial();
    if (wanted.empty()) return;
    const auto current = text_of(event->root);
    if (current == wanted) return;
    {
        std::lock_guard lock(state_mutex);
        if (game_text.empty() || current != game_text) return; // another screen's label with the same rectangle
    }
    apply(event->root, wanted);
}
void view(const swml_ui_event* event, void*) {
    join_dialog_event(&owner, event); // the join dialog, while a join waits on the player
    if (event->kind == SWML_UI_UNMOUNT) {
        std::lock_guard lock(state_mutex);
        game_text.clear();
        if (label_watch) { sdk_ui::unwatch(&owner, label_watch); label_watch = 0; }
        if (view_seen) core_multiplayer_denial_clear(); // the player left the joining screen
        view_seen = false;
        return;
    }
    if (event->kind != SWML_UI_MOUNT && event->kind != SWML_UI_UPDATE) return;
    const auto wanted = core_multiplayer_denial();
    {
        std::lock_guard lock(state_mutex);
        last_view = GetTickCount64(); view_seen = true;
    }
    if (wanted.empty()) return;
    swml_ui_handle children[16]{};
    uint32_t count = 0;
    if (sdk_ui::children(&owner, event->root, children, 16, &count) != SWML_OK) return;
    for (uint32_t i = 0; i < count && i < 16; ++i) {
        swml_ui_info info{sizeof(info)};
        if (sdk_ui::inspect(&owner, children[i], &info) != SWML_OK || info.kind != SWML_UI_LABEL ||
            !same(info.rect, status_rect)) continue;
        const auto current = text_of(children[i]);
        {
            std::lock_guard lock(state_mutex);
            if (current != wanted) game_text = current;
            if (!label_watch &&
                sdk_ui::watch_rect(&owner, "c_ui_element_text", &status_rect, label, nullptr, &label_watch) != SWML_OK)
                label_watch = 0;
        }
        if (current != wanted) apply(children[i], wanted);
        return;
    }
}
}

bool core_join_notice_install() {
    sdk_ui::attach(&owner);
    swml_handle watch = 0;
    const auto result = sdk_ui::watch(&owner, "c_ui_main_menu_multiplayer_joining_view", view, nullptr, &watch);
    if (result != SWML_OK) {
        sdk_ui::drop(&owner);
        corelog("joining screen: SWML refusal text unavailable (%d); the game's own status is shown", result);
        return false;
    }
    return true;
}

void core_join_notice_tick() {
    std::lock_guard lock(state_mutex);
    if (!label_watch) return;
    const bool stale = GetTickCount64() - last_view >= view_stale_ms;
    if (!stale && !core_multiplayer_denial().empty()) return;
    sdk_ui::unwatch(&owner, label_watch);
    label_watch = 0;
    if (stale) game_text.clear();
}
