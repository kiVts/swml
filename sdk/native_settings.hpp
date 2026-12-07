#pragma once
#include "swml_v4.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace swml4::ui {
inline constexpr const char* general_settings_tab = "general_tab@c_ui_main_menu_settings_view";

// Append a named control below a settings page's children, including rows added by other owners.
// Call once per root, from its native UI callback. The caller owns persistence. A width or height of 0 takes the size
// of the lowest existing child (the native row above), so the row lines up with the page's own; a page without
// children then gives SWML_INVALID. No room, unknown geometry or missing native support leaves the page unchanged.
inline swml_result append_settings_control(const swml_api_v3* ui, const swml_api_v4* controls,
                                          swml_mod* owner, swml_ui_handle page,
                                          swml_ui_control_desc desc, swml_ui_handle& out,
                                          float gap = .025f) {
    out = 0;
    if (!ui || ui->size < SWML_V3_BASE_SIZE || !controls || controls->size < SWML_V4_BASE_SIZE ||
        (ui->capabilities() & (SWML_V3_CAP_UI_APPLICATION_CONTEXT | SWML_V3_CAP_UI_FOREIGN_INSPECTION)) !=
            (SWML_V3_CAP_UI_APPLICATION_CONTEXT | SWML_V3_CAP_UI_FOREIGN_INSPECTION) ||
        !SWML_V4_HAS_SETTINGS_PAGES(controls) ||
        (controls->capabilities() & (uint64_t(SWML_V4_CAP_UI_NAMED_CONTROLS) | uint64_t(SWML_V4_CAP_UI_SETTINGS_PAGES))) !=
            (uint64_t(SWML_V4_CAP_UI_NAMED_CONTROLS) | uint64_t(SWML_V4_CAP_UI_SETTINGS_PAGES))) return SWML_UNAVAILABLE;
    if ((desc.widget.kind != SWML_UI_NAMED_TOGGLE && desc.widget.kind != SWML_UI_NAMED_SLIDER) ||
        !std::isfinite(gap) || gap < 0 || !std::isfinite(desc.widget.rect.width) || desc.widget.rect.width < 0 ||
        !std::isfinite(desc.widget.rect.height) || desc.widget.rect.height < 0) return SWML_INVALID;
    swml_ui_info parent{sizeof(parent)};
    auto result = ui->ui_inspect(owner, page, &parent);
    if (result != SWML_OK) return result;
    if (!std::isfinite(parent.rect.width) || !std::isfinite(parent.rect.height) || parent.rect.height <= 0)
        return SWML_UNAVAILABLE;
    int active = 0;
    result = controls->ui_settings_page_active(owner, page, &active);
    if (result != SWML_OK) return result;
    uint32_t count = 0;
    result = ui->ui_children(owner, page, nullptr, 0, &count);
    if (result != SWML_OK && result != SWML_BUFFER_SMALL) return result;
    if (count > 512) return SWML_LIMIT;
    std::vector<swml_ui_handle> children(count);
    result = ui->ui_children(owner, page, children.data(), count, &count);
    if (result != SWML_OK) return result;
    children.resize(count);
    float bottom = 0, above_width = 0, above_height = 0;
    for (auto child : children) {
        swml_ui_info info{sizeof(info)};
        result = ui->ui_inspect(owner, child, &info);
        if (result != SWML_OK) return result;
        const auto& r = info.rect;
        if (r.anchor > SWML_UI_BOTTOM_RIGHT || !std::isfinite(r.y) || !std::isfinite(r.height) || r.height < 0)
            return SWML_UNAVAILABLE;
        const float anchor = float(r.anchor / 3) * .5f;
        const float child_bottom = -r.y + parent.rect.height * anchor + r.height * (1 - anchor);
        if (child_bottom >= bottom) { bottom = child_bottom; above_width = r.width; above_height = r.height; }
    }
    if (desc.widget.rect.width == 0) desc.widget.rect.width = above_width;
    if (desc.widget.rect.height == 0) desc.widget.rect.height = above_height;
    if (!std::isfinite(desc.widget.rect.width) || desc.widget.rect.width <= 0 ||
        !std::isfinite(desc.widget.rect.height) || desc.widget.rect.height <= 0) return SWML_INVALID;
    if (parent.rect.width < desc.widget.rect.width) return SWML_UNAVAILABLE;
    if (bottom + gap + desc.widget.rect.height + gap > parent.rect.height) return SWML_UNAVAILABLE;
    desc.widget.rect.x = 0;
    desc.widget.rect.y = -bottom - gap;
    desc.widget.rect.anchor = SWML_UI_TOP_LEFT;
    desc.widget.visible = active != 0;
    return controls->ui_control_create(owner, page, &desc, &out);
}

// Call on UPDATE so the row is hidden when its native tab or the settings menu closes.
inline swml_result sync_settings_control(const swml_api_v3* ui, const swml_api_v4* controls,
                                        swml_mod* owner, swml_ui_handle page, swml_ui_handle row) {
    if (!ui || ui->size < SWML_V3_BASE_SIZE || !SWML_V4_HAS_SETTINGS_PAGES(controls)) return SWML_UNAVAILABLE;
    int active = 0;
    const auto result = controls->ui_settings_page_active(owner, page, &active);
    if (result != SWML_OK) { ui->ui_set_visible(owner, row, 0); return result; }
    swml_ui_info info{sizeof(info)};
    const auto inspected = ui->ui_inspect(owner, row, &info);
    if (inspected != SWML_OK) return inspected;
    return (info.visible != 0) == (active != 0) ? SWML_OK : ui->ui_set_visible(owner, row, active);
}
} // namespace swml4::ui
