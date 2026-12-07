#include "status_display.h"
#include "core.h"
#include "health.h"
#include "native_ui.h"
#include "core_v3.h"
#include "core_v4.h"
#include "native_settings.hpp"
#include "swml_v2.h"
#include "../launcher/loader_version.h"
#include "multiplayer_gate.h"
#include "status_line.h"
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {
// Mods' segments (status_line.h), in the order they were first set.
struct Segment { const swml_mod* mod; std::string text; uint32_t color; };
std::mutex segments_mutex;
std::vector<Segment> segments;

// The mods' part of the line, plain and with colour markup: "<n>" switches the label to markup style n, whose colour
// is styles[n - 1] (up to three distinct colours; a fourth keeps the label's own). "<" in text is written "<<".
struct Segments { std::string plain, styled; std::vector<uint32_t> styles; };
Segments segments_text() {
    std::lock_guard lock(segments_mutex);
    Segments out;
    for (const auto& s : segments) {
        std::string escaped;
        for (char c : s.text) { if (c == '<') escaped += '<'; escaped += c; }
        out.plain += " | " + escaped;
        auto style = std::find(out.styles.begin(), out.styles.end(), s.color);
        if (s.color && style == out.styles.end() && out.styles.size() < 3) style = out.styles.insert(out.styles.end(), s.color);
        if (!s.color || style == out.styles.end()) { out.styled += " | " + escaped; continue; }
        out.styled += " | <" + std::to_string(style - out.styles.begin() + 1) + ">" + escaped + "<0>";
    }
    return out;
}

struct Label { std::string base, last; std::vector<uint32_t> styles; bool styled = true; };
std::map<swml_ui_handle, Label> labels;
swml_mod owner = [] { swml_mod value; value.id = "swml.status"; return value; }();
std::atomic<bool> hide_version{false};
std::wstring preferences;
// One row per General page. It works like the game's own rows: a flip waits for the settings view's Apply/Save
// (on General), Reset sets it back to shown, and reopening the view drops an unsaved flip. Builds where the core
// can't follow those buttons keep the older behaviour: every flip is saved and applied at once.
struct SettingRow { swml_ui_handle row = 0; bool follows = false; SettingsPageEvents seen; };
std::map<swml_ui_handle, SettingRow> setting_rows;

bool row_value(swml_ui_handle row, bool& value) {
    char text[6]{}; uint32_t needed = 0;
    if (sdk_ui::value_get(&owner, row, text, sizeof(text), &needed) != SWML_OK) return false;
    value = std::string_view(text) == "true";
    return true;
}
void show_value(swml_ui_handle row, bool value) {
    bool shown = false;
    if (!row_value(row, shown) || shown != value) sdk_ui::value_set(&owner, row, value ? "true" : "false");
}
// Saves and applies the preference; false (logged) when swml.ini can't be written.
bool commit(bool wanted) {
    if (wanted == hide_version.load()) return true;
    if (!WritePrivateProfileStringW(L"ui", L"hide_version", wanted ? L"1" : L"0", preferences.c_str())) {
        corelog("could not save version display setting");
        swml_health::note_fault();
        return false;
    }
    hide_version.store(wanted);
    return true;
}
// The view's Save/Reset/open since this row last looked, in the order they happened.
void follow_buttons(swml_ui_handle page, SettingRow& setting) {
    SettingsPageEvents now;
    if (sdk_ui::settings_page_events(&owner, page, &now) != SWML_OK) return;
    enum Kind { save, reset, open };
    std::pair<uint64_t, Kind> steps[] = {{now.saved, save}, {now.reset, reset}, {now.opened, open}};
    std::sort(std::begin(steps), std::end(steps));
    const uint64_t seen[] = {setting.seen.saved, setting.seen.reset, setting.seen.opened};
    for (const auto& [at, kind] : steps) {
        if (at <= seen[kind]) continue;
        bool value = false;
        if (kind == save) { if (row_value(setting.row, value)) commit(value); }
        else if (kind == reset) commit(false);
        show_value(setting.row, hide_version.load()); // saved, reset or reopened: the row shows what is in force
    }
    setting.seen = now;
}

void settings_screen(const swml_ui_event* event, void*) {
    if (event->kind == SWML_UI_UNMOUNT) {
        sdk_ui::settings_page_pending(&owner, event->root, false);
        setting_rows.erase(event->root);
        return;
    }
    if (event->kind == SWML_UI_MOUNT) {
        swml_ui_control_desc desc{};
        desc.size = sizeof(desc);
        desc.widget.size = sizeof(desc.widget);
        desc.widget.kind = SWML_UI_NAMED_TOGGLE;
        desc.widget.rect = {0, 0, 0, 0, SWML_UI_TOP_LEFT}; // the size of the game's own rows above it
        desc.widget.text = "Hide Version Number";
        desc.widget.foreground = 0xffe6e6e6;
        desc.widget.font_size = 1;
        desc.widget.visible = desc.widget.enabled = 1;
        desc.value_json = hide_version.load() ? "true" : "false";
        SettingRow setting;
        const auto result = swml4::ui::append_settings_control(core_v3_api(), core_v4_api(), &owner, event->root, desc, setting.row);
        if (result != SWML_OK) { corelog("version display setting unavailable (%d)", result); swml_health::note_fault(); return; }
        setting.follows = sdk_ui::settings_page_events(&owner, event->root, &setting.seen) == SWML_OK;
        setting_rows[event->root] = setting;
        return;
    }
    auto found = setting_rows.find(event->root);
    if (found == setting_rows.end()) return;
    auto& setting = found->second;
    if (event->kind == SWML_UI_UPDATE &&
        swml4::ui::sync_settings_control(core_v3_api(), core_v4_api(), &owner, event->root, setting.row) != SWML_OK) {
        corelog("version display setting lost its native page binding");
        swml_health::note_fault();
        setting_rows.erase(found);
        return;
    }
    if (setting.follows) {
        if (event->kind == SWML_UI_UPDATE) follow_buttons(event->root, setting);
        // A flip (SWML_UI_CHANGE) stays on the row until Apply/Save, which it enables like the game's own rows.
        bool value = false;
        if (row_value(setting.row, value)) sdk_ui::settings_page_pending(&owner, event->root, value != hide_version.load());
        return;
    }
    bool value = false;
    if (event->kind == SWML_UI_CHANGE && event->element == setting.row) {
        if (row_value(setting.row, value) && !commit(value)) show_value(setting.row, hide_version.load());
    } else if (event->kind == SWML_UI_UPDATE) {
        show_value(setting.row, hide_version.load()); // a second open settings view follows changes made by the first
    }
}

bool native_version(std::string_view text) {
    if (!text.starts_with('v') || !text.ends_with(" 64Bit")) return false;
    text.remove_prefix(1); text.remove_suffix(6);
    int dots = 0;
    bool digit = false;
    for (char c : text) {
        if (c >= '0' && c <= '9') digit = true;
        else if (c == '.' && digit) { ++dots; digit = false; }
        else return false;
    }
    return digit && dots == 2;
}

void screen(const swml_ui_event* event, void*) {
    if (event->kind == SWML_UI_UNMOUNT) { labels.erase(event->root); return; }
    if (event->kind != SWML_UI_MOUNT && event->kind != SWML_UI_UPDATE) return;
    swml_runtime_status status{sizeof(status)};
    if (!swml_health::snapshot(&status) || !status.ready) return;

    char buffer[384]{};
    char* text = buffer;
    std::vector<char> extended;
    uint32_t needed = 0;
    auto read = sdk_ui::get_text(&owner, event->root, text, sizeof(buffer), &needed);
    if (read == SWML_BUFFER_SMALL && needed <= 16385) {
        extended.resize(needed); text = extended.data();
        read = sdk_ui::get_text(&owner, event->root, text, needed, &needed);
    }
    if (read != SWML_OK) {
        labels.erase(event->root);
        return;
    }
    auto found = labels.find(event->root);
    if (found == labels.end()) {
        swml_ui_info info{sizeof(info)};
        if (sdk_ui::inspect(&owner, event->root, &info) != SWML_OK || info.kind != SWML_UI_LABEL ||
            info.rect.anchor != SWML_UI_BOTTOM_LEFT || !native_version(text)) return;
        found = labels.emplace(event->root, Label{text, {}}).first;
    }
    auto& label = found->second;
    if (label.base != text && label.last != text) {
        if (!native_version(text)) return; // Preserve unrelated text/another owner's edit.
        label.base = text;
    }
    if (hide_version.load()) {
        if (!*text) return;
        if (sdk_ui::set_text(&owner, event->root, "") == SWML_OK) label.last.clear();
        else swml_health::note_fault();
        return;
    }
    auto wanted = label.base + " | SWML V" SWML_LOADER_VERSION " " +
        std::to_string(status.loaded_mods) + " mods loaded" + (status.fault_found ? ", fault found" : "");
    if (const auto* message = core_multiplayer_notice(); *message) wanted += std::string(" | ") + message;
    const auto mods = segments_text();
    if (label.styled && !mods.styles.empty()) {
        const auto styled = wanted + mods.styled;
        if (styled == text && label.styles == mods.styles) return;
        const auto result = sdk_ui::set_text_styled(&owner, event->root, styled.c_str(), mods.styles.data(), int(mods.styles.size()));
        if (result == SWML_OK) { label.last = styled; label.styles = mods.styles; return; }
        if (result != SWML_UNAVAILABLE) { swml_health::note_fault(); return; }
        label.styled = false; // this label's styles aren't the layout we know: no colours, plain text from now on
        corelog("status line: label colours unavailable; mods' text is shown in the label's colour");
    }
    wanted += mods.plain;
    if (wanted == text) return;
    if (sdk_ui::set_text(&owner, event->root, wanted.c_str()) == SWML_OK) label.last = wanted;
    else swml_health::note_fault();
}
}

void core_status_line_set(const swml_mod* mod, const char* text, uint32_t color) {
    std::string value = text ? text : "";
    if (value.size() > SWML_STATUS_LINE_MAX) {
        size_t cut = SWML_STATUS_LINE_MAX;
        while (cut && (static_cast<unsigned char>(value[cut]) & 0xC0) == 0x80) --cut; // whole UTF-8 characters
        value.resize(cut);
    }
    for (char& c : value) if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = ' ';
    std::lock_guard lock(segments_mutex);
    auto found = std::find_if(segments.begin(), segments.end(), [&](const auto& s) { return s.mod == mod; });
    if (value.empty()) { if (found != segments.end()) segments.erase(found); }
    else if (found != segments.end()) { found->text = std::move(value); found->color = color; }
    else segments.push_back({mod, std::move(value), color});
}

bool core_status_install() {
    preferences = core_root() + L"\\swml.ini";
    hide_version.store(GetPrivateProfileIntW(L"ui", L"hide_version", 0, preferences.c_str()) != 0);
    sdk_ui::attach(&owner);
    const swml_ui_rect filter{.03f, .01f, 2, -1, SWML_UI_BOTTOM_LEFT};
    swml_handle watch = 0;
    const auto result = sdk_ui::watch_rect(&owner, "mm_ui_element_text", &filter, screen, nullptr, &watch);
    if (result != SWML_OK) {
        sdk_ui::drop(&owner);
        corelog("built-in status display unavailable (%d); native version left unchanged", result);
        return false;
    }
    corelog("built-in SWML version and mod status display enabled");
    swml_handle settings_watch = 0;
    const auto settings_result = sdk_ui::watch(&owner, swml4::ui::general_settings_tab, settings_screen, nullptr, &settings_watch);
    if (settings_result != SWML_OK) {
        corelog("version display settings tab unavailable (%d)", settings_result);
        return false;
    }
    return true;
}

