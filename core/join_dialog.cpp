// The join dialog on the game's joining screen, built from the game's own widgets (native UI): a panel in the middle
// of the screen with the server's message of the day, its rules, the mod table and Cancel / Connect. What it says is
// join_dialog_model.h; this file only lays it out. It is rebuilt whenever the offer changes and removed when the
// join goes on (accepted) or ends (refused, cancelled). The mod table scrolls with the mouse wheel: only the rows in
// view exist; a scroll rebuilds the panel at the new position.
#include "join_dialog.h"
#include "core.h"
#include "health.h"
#include "join_dialog_model.h"
#include "multiplayer_gate.h"
#include "native_ui.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <string_view>

namespace {
using join_dialog::Model;
// Native UI units. One text line is 0.048 high whatever font_size says (font_size is the line spacing).
constexpr float kWidth = 1.76f, kPad = 0.06f, kLine = 0.05f, kGap = 0.03f, kButtonH = 0.09f, kButtonW = 0.34f;
constexpr float kServerX = 0.86f, kYouX = 1.18f;

struct Dialog {
    swml_ui_handle root = 0, container = 0, background = 0, status = 0, connect = 0, cancel = 0;
    uint64_t serial = 0;
    std::string status_text;
    bool built = false, connect_enabled = false;
};
Dialog dialog;
// The table's scroll position, kept across rebuilds of one offer (a new offer starts at the top).
size_t scroll_first = 0, scroll_rows = 0, scroll_total = 0;
uint64_t scroll_serial = 0;

// --- mouse wheel ----------------------------------------------------------------------------------------------
// The game's window (GLFW) gets the wheel; a message hook on its thread adds up the wheel turns while the dialog is
// shown. It only observes: the game still gets every message.
std::atomic<int> wheel_delta{0};
HHOOK wheel_hook = nullptr;
LRESULT CALLBACK wheel_message(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && wp == PM_REMOVE) {
        const auto* message = reinterpret_cast<const MSG*>(lp);
        if (message->message == WM_MOUSEWHEEL) wheel_delta.fetch_add(GET_WHEEL_DELTA_WPARAM(message->wParam));
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}
BOOL CALLBACK find_game_window(HWND window, LPARAM out)
{
    DWORD process = 0;
    GetWindowThreadProcessId(window, &process);
    wchar_t type[64]{};
    if (process == GetCurrentProcessId() && GetClassNameW(window, type, 64) && std::wstring_view(type).starts_with(L"GLFW")) {
        *reinterpret_cast<HWND*>(out) = window;
        return FALSE;
    }
    return TRUE;
}
void watch_wheel(bool on)
{
    if (!on) {
        if (wheel_hook) UnhookWindowsHookEx(wheel_hook);
        wheel_hook = nullptr;
        wheel_delta.store(0);
        return;
    }
    if (wheel_hook) return;
    HWND window = nullptr;
    EnumWindows(find_game_window, reinterpret_cast<LPARAM>(&window));
    if (!window) return;
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&wheel_message), &module);
    wheel_delta.store(0);
    wheel_hook = SetWindowsHookExW(WH_GETMESSAGE, wheel_message, module, GetWindowThreadProcessId(window, nullptr));
    if (!wheel_hook) corelog("join dialog: no mouse wheel hook (error %lu); the mod table won't scroll", GetLastError());
}

swml_ui_desc desc(uint32_t kind, swml_ui_rect rect, const char* text)
{
    swml_ui_desc d{sizeof(swml_ui_desc), kind, rect, text, 0xffe6e6e6, 0xff27292a, 0xffb49140, 0xff5678c0, 1.f, SWML_UI_TOP_LEFT, 1, 1};
    return d;
}

class Builder {
public:
    Builder(swml_mod* owner, swml_ui_handle parent) : owner_(owner), parent_(parent) {}
    bool ok() const { return ok_; }
    // A label at the running y; wrap: auto height (native layout measures it), else one line.
    swml_ui_handle label(float x, float width, const std::string& text, uint32_t colour, bool wrap = false)
    {
        auto d = desc(SWML_UI_LABEL, {x, -y_, width, wrap ? 0.f : kLine, SWML_UI_TOP_LEFT}, text.c_str());
        d.foreground = colour;
        swml_ui_handle h = 0;
        if (ok_ && sdk_ui::create(owner_, parent_, &d, &h) != SWML_OK) ok_ = false;
        return h;
    }
    // Height of what the label measured (wrapped text), at least one line.
    float height(swml_ui_handle h) const
    {
        swml_ui_info info{sizeof(info)};
        if (!h || sdk_ui::inspect(owner_, h, &info) != SWML_OK) return kLine;
        return std::max(kLine, info.rect.height);
    }
    // One row of text, advancing y.
    swml_ui_handle line(const join_dialog::Line& l, bool wrap = true)
    {
        auto h = label(kPad, kWidth - 2 * kPad, l.text, l.colour, wrap);
        y_ += wrap ? height(h) : kLine;
        return h;
    }
    swml_ui_handle block(float x, float width, float height, uint32_t colour)
    {
        auto d = desc(SWML_UI_BUTTON, {x, -y_, width, height, SWML_UI_TOP_LEFT}, "");
        d.background = d.hover = d.pressed = colour;
        swml_ui_handle h = 0;
        if (ok_ && sdk_ui::create(owner_, parent_, &d, &h) != SWML_OK) ok_ = false;
        return h;
    }
    swml_ui_handle button(float x_from_right, const char* text, bool enabled)
    {
        auto d = desc(SWML_UI_BUTTON, {-x_from_right, -y_, kButtonW, kButtonH, SWML_UI_TOP_RIGHT}, text);
        d.text_align = SWML_UI_CENTER;
        d.enabled = enabled;
        if (!enabled) d.background = d.hover = d.pressed = 0xff3a3a3a, d.foreground = 0xff808080;
        swml_ui_handle h = 0;
        if (ok_ && sdk_ui::create(owner_, parent_, &d, &h) != SWML_OK) ok_ = false;
        return h;
    }
    float y_ = kPad;

private:
    swml_mod* owner_;
    swml_ui_handle parent_;
    bool ok_ = true;
};

void place(swml_mod* owner, swml_ui_handle h, const swml_ui_rect& r)
{
    if (h) sdk_ui::set_rect(owner, h, &r);
}

void remove(swml_mod* owner, bool closing = true)
{
    if (dialog.container) sdk_ui::destroy(owner, dialog.container);
    dialog = {};
    if (closing) watch_wheel(false);
}

// Rows that fit the screen: the view's height minus everything that isn't the table (generous: text wraps).
size_t rows_that_fit(swml_mod* owner, swml_ui_handle root, const JoinOffer& o)
{
    swml_ui_info info{sizeof(info)};
    float screen = 1.3f;
    if (sdk_ui::inspect(owner, root, &info) == SWML_OK && info.rect.height > 0.5f) screen = info.rect.height;
    const float fixed = 0.62f + (o.server.motd.empty() ? 0.f : 0.16f) + 0.06f * float(o.problems.size() + 1);
    const float room = screen * 0.9f - fixed;
    return size_t(std::clamp(std::floor(room / kLine), 4.f, 24.f));
}

void build(swml_mod* owner, swml_ui_handle root, const JoinOffer& o)
{
    remove(owner, false);
    if (o.serial != scroll_serial) { scroll_serial = o.serial; scroll_first = 0; }
    const Model m = join_dialog::build(o, rows_that_fit(owner, root, o), scroll_first);
    scroll_first = m.first; scroll_rows = m.rows.size(); scroll_total = m.total;
    auto c = desc(SWML_UI_CONTAINER, {0, 0, kWidth, 1.f, SWML_UI_CENTER}, "");
    if (sdk_ui::create(owner, root, &c, &dialog.container) != SWML_OK) { dialog = {}; swml_health::note_fault(); return; }
    dialog.root = root;
    Builder b(owner, dialog.container);
    dialog.background = b.block(0, kWidth, 1.f, join_dialog::kPanel); // sized at the end
    b.label(kPad, kWidth - 2 * kPad, m.title, join_dialog::kWhite);
    b.y_ += kLine + 0.01f;
    dialog.status = b.line(m.status);
    dialog.status_text = m.status.text;
    b.y_ += kGap;
    if (m.has_motd) {
        // The message of the day in its own darker box, under a yellow heading (the joining screen's yellow).
        const float top = b.y_;
        auto box = b.block(kPad - 0.02f, kWidth - 2 * kPad + 0.04f, 0.1f, join_dialog::kBox);
        b.y_ += 0.015f;
        b.line({"Message from the server", join_dialog::kYellow}, false);
        auto text = b.line({m.motd, join_dialog::kWhite});
        b.y_ += 0.02f;
        place(owner, box, {kPad - 0.02f, -top, kWidth - 2 * kPad + 0.04f, b.y_ - top, SWML_UI_TOP_LEFT});
        (void)text;
        b.y_ += kGap;
    }
    b.line(m.versions);
    for (const auto& r : m.rules) b.line(r);
    b.y_ += kGap;
    // Table: header in yellow, one line per mod.
    b.label(kPad, kServerX - kPad, "Mod", join_dialog::kYellow);
    b.label(kServerX, kYouX - kServerX, "Server", join_dialog::kYellow);
    b.label(kYouX, kWidth - kYouX - kPad, "You", join_dialog::kYellow);
    b.y_ += kLine + 0.01f;
    for (const auto& row : m.rows) {
        b.label(kPad, kServerX - kPad - 0.02f, row.name, join_dialog::kText);
        b.label(kServerX, kYouX - kServerX - 0.02f, row.server, row.server_colour);
        b.label(kYouX, kWidth - kYouX - kPad, row.you, row.you_colour);
        b.y_ += kLine;
    }
    if (!m.more.empty()) b.line({m.more, join_dialog::kDim}, false);
    if (!m.notes.empty()) b.y_ += kGap;
    for (const auto& n : m.notes) b.line(n);
    b.y_ += kGap + 0.01f;
    dialog.connect = b.button(kPad, m.connect_text.c_str(), m.connect_enabled);
    dialog.cancel = b.button(kPad + kButtonW + 0.03f, "Cancel", true);
    b.y_ += kButtonH + kPad;
    const float height = b.y_;
    place(owner, dialog.container, {0, 0, kWidth, height, SWML_UI_CENTER});
    place(owner, dialog.background, {0, 0, kWidth, height, SWML_UI_TOP_LEFT});
    if (!b.ok()) {
        corelog("join dialog: the game's widgets could not be created; Connect / Cancel unavailable (the game's own Cancel works)");
        swml_health::note_fault();
        remove(owner);
        return;
    }
    dialog.serial = o.serial;
    dialog.connect_enabled = m.connect_enabled;
    dialog.built = true;
    watch_wheel(m.total > m.rows.size());
}
} // namespace

void join_dialog_event(swml_mod* owner, const swml_ui_event* event)
{
    if (event->kind == SWML_UI_UNMOUNT) {
        // The player left the joining screen (the game's own Cancel): a join still waiting on them is cancelled.
        if (dialog.built && event->root == dialog.root) {
            const auto o = core_multiplayer_offer();
            if (o.active && !o.waiting) core_multiplayer_choose(false);
        }
        dialog = {};
        watch_wheel(false);
        return;
    }
    if (event->kind == SWML_UI_CLICK && dialog.built) {
        if (event->element == dialog.cancel) core_multiplayer_choose(false);
        else if (event->element == dialog.connect && dialog.connect_enabled) core_multiplayer_choose(true);
        return;
    }
    if (event->kind != SWML_UI_MOUNT && event->kind != SWML_UI_UPDATE) return;
    const auto o = core_multiplayer_offer();
    if (!o.active) {
        if (dialog.built) remove(owner);
        return;
    }
    if (!dialog.built || dialog.serial != o.serial || dialog.root != event->root) {
        build(owner, event->root, o);
        return;
    }
    // Wheel turns since the last frame: one row per notch, up = towards the top.
    if (const int delta = wheel_delta.exchange(0); delta && scroll_total > scroll_rows) {
        const int notches = delta / WHEEL_DELTA != 0 ? delta / WHEEL_DELTA : (delta > 0 ? 1 : -1);
        const long long next = std::clamp<long long>((long long)scroll_first - notches, 0, (long long)(scroll_total - scroll_rows));
        if (size_t(next) != scroll_first) {
            scroll_first = size_t(next);
            build(owner, event->root, o);
            return;
        }
    }
    const auto status = join_dialog::status_text(o);
    if (status != dialog.status_text && sdk_ui::set_text(owner, dialog.status, status.c_str()) == SWML_OK) dialog.status_text = status;
}
