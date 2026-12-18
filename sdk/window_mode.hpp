// The game's window mode: is it fullscreen, and switch between the game's two modes (Fullscreen and Windowed).
//
//   if (swml_window::available()) ...                   // once, at install; unavailable_reason() says why not
//   swml_window::set_fullscreen(hwnd, true);            // on the window's own thread, e.g. in an on_present callback
//
// A switch is what the game does when Window Mode is changed under Settings > Graphics: its own function on the primary
// monitor, and the choice is saved, so the next start keeps it and that page shows it (other unsaved edits stay). Fullscreen
// is always at the desktop's own resolution, so the screen's mode doesn't change. A window gets the place and size it had
// when it was last one, else the chosen resolution where it fits the screen with its frame, else a smaller one: the game
// would centre one as big as the screen with its title bar out of reach. The saved resolution follows. Client only;
// unavailable on a dedicated server or when the game's code isn't the known one.
#pragma once
#include "game.h"
#include "hooks.h"
#include "resolve.h"
#include "swml_v2.h"
#include "window_mode_core.h"
#include <windows.h>
#include <map>

namespace swml_window {
namespace detail {

struct State {
    bool tried = false;
    const char* reason = "not looked for yet";
    Sites sites;
    int32_t settings = 0;                 // application -> graphics settings
    Rect window;                          // where the window was when it was last one
    bool have_window = false, maximized = false;
    Page page;
    void* graphics = nullptr;             // the graphics settings, known from the first switch on
    uint32_t switches = 0;
    std::map<void*, uint32_t> pages;      // graphics tab -> the switch its Window Mode row shows
};
inline State& state() { static State s; return s; }

using SetMonitor_t = void(__fastcall*)(void* window, void* monitor, int64_t, int64_t, int32_t width, int32_t height);
using Save_t = void(__fastcall*)(void* graphics, void* app);
template <class T> T& at(void* base, size_t offset) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(base) + offset); }
inline Rect from(const RECT& r) { return {r.left, r.top, r.right, r.bottom}; }

using Show_t = void(__fastcall*)(void* tab, void* settings, void* ui);
using Changed_t = uint64_t(__fastcall*)(void* view, void* settings);
using SetChoice_t = void(__fastcall*)(void* choices, uint32_t value);
inline Show_t show_original = nullptr;
inline Changed_t changed_original = nullptr;

// Brings a tab's copies of the resolution and the window mode up to date, once after each switch. On an open page the
// Resolution row itself follows when the page is opened again.
inline void follow(void* tab, bool visible)
{
    State& s = state();
    if (!s.switches || !tab || s.pages[tab] == s.switches) return;
    s.pages[tab] = s.switches;
    const int32_t mode = at<int32_t>(s.graphics, kGfxMode);
    at<int32_t>(tab, s.page.mode - (kGfxMode - kGfxWidth)) = at<int32_t>(s.graphics, kGfxWidth);
    at<int32_t>(tab, s.page.mode - (kGfxMode - kGfxHeight)) = at<int32_t>(s.graphics, kGfxHeight);
    at<int32_t>(tab, s.page.mode) = mode;
    if (!visible) return; // the page fills its rows from the copies right after this
    void* row = at<void*>(tab, s.page.row);
    void* choices = row ? at<void*>(row, s.page.choices) : nullptr;
    if (choices) reinterpret_cast<SetChoice_t>(s.page.set_choice)(choices, uint32_t(mode));
}
inline void __fastcall show_detour(void* tab, void* settings, void* ui)
{
    follow(tab, false);
    show_original(tab, settings, ui);
}
inline uint64_t __fastcall changed_detour(void* view, void* settings) // every frame of the open settings
{
    if (view && at<uint8_t>(view, state().page.shown)) follow(at<void*>(view, state().page.tab), true);
    return changed_original(view, settings);
}

inline const uint8_t* function(uintptr_t game_address, size_t* size)
{
    const uintptr_t at = game_live(game_address);
    uintptr_t begin = 0, end = 0;
    if (!at || !native_function_bounds(at, &begin, &end) || begin != at) return nullptr;
    *size = end - begin;
    return reinterpret_cast<const uint8_t*>(at);
}

inline const char* find()
{
    State& s = state();
    constexpr uintptr_t kApply = 0x1406f0ad0, kShow = 0x1406ef2c0, kChanged = 0x1406fade0;
    size_t apply_size = 0, show_size = 0, changed_size = 0;
    const uint8_t *apply = function(kApply, &apply_size), *show = function(kShow, &show_size), *changed = function(kChanged, &changed_size);
    if (!apply || !show || !changed) return "the game's graphics settings code wasn't found";
    if (const char* why = decode_apply(apply, apply_size, reinterpret_cast<uintptr_t>(apply), s.sites)) return why;
    if (const char* why = decode_page(show, show_size, reinterpret_cast<uintptr_t>(show), changed, changed_size, s.page)) return why;
    const uintptr_t open = native_find_pattern(kOpenWindowPattern);
    s.settings = open ? settings_offset(reinterpret_cast<const uint8_t*>(open)) : 0;
    if (!s.settings) return "the graphics settings weren't found";
    if (!hook_game(kShow, reinterpret_cast<void*>(&show_detour), reinterpret_cast<void**>(&show_original)) ||
        !hook_game(kChanged, reinterpret_cast<void*>(&changed_detour), reinterpret_cast<void**>(&changed_original)))
        return "the graphics settings page couldn't be hooked";
    return nullptr;
}

// The primary monitor's current mode. Asked for only while the game is a window: that is the desktop's own.
inline bool desktop_mode(int32_t& width, int32_t& height, int32_t& refresh)
{
    MONITORINFOEXW info{};
    info.cbSize = sizeof info;
    DEVMODEW mode{};
    mode.dmSize = sizeof mode;
    if (!GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &info) ||
        !EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) ||
        !settings_plausible(int32_t(mode.dmPelsWidth), int32_t(mode.dmPelsHeight), 1)) return false;
    width = int32_t(mode.dmPelsWidth), height = int32_t(mode.dmPelsHeight);
    refresh = mode.dmDisplayFrequency > 1 ? int32_t(mode.dmDisplayFrequency) : -1; // 0 and 1: the hardware's default
    return true;
}

// Both leave the resolution the window ended up with in the settings.
inline void to_window(HWND hwnd, void* window, void* app, int32_t& width, int32_t& height)
{
    State& s = state();
    RECT outer{}, inner{};
    const int32_t w = s.have_window ? s.window.width() - 16 : width, h = s.have_window ? s.window.height() - 39 : height; // a usual frame
    at<int32_t>(window, kWidth) = w;
    at<int32_t>(window, kHeight) = h;
    at<int32_t>(window, kRefresh) = at<int32_t>(app, s.sites.app_refresh);
    reinterpret_cast<SetMonitor_t>(s.sites.set_monitor)(window, nullptr, 0, 0, w, h);
    // Only now: in a fullscreen mode of another resolution the screen had that size until here.
    MONITORINFO info{sizeof info};
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &info)) SystemParametersInfoW(SPI_GETWORKAREA, 0, &info.rcWork, 0);
    const Rect work = from(info.rcWork);
    const bool back = s.have_window && usable(s.window, work);
    Rect r = s.window;
    if (!back) {
        const bool framed = GetWindowRect(hwnd, &outer) && GetClientRect(hwnd, &inner);
        r = first_window(work, framed ? (outer.right - outer.left) - inner.right : 16, framed ? (outer.bottom - outer.top) - inner.bottom : 39,
                         width, height);
    }
    SetWindowPos(hwnd, nullptr, r.left, r.top, r.width(), r.height(), SWP_NOZORDER | SWP_NOACTIVATE);
    if (GetClientRect(hwnd, &inner) && settings_plausible(inner.right, inner.bottom, 0)) width = inner.right, height = inner.bottom;
    if (back && s.maximized) ShowWindow(hwnd, SW_MAXIMIZE);
}

// At the desktop's own resolution and refresh rate, whatever the settings say: the picture isn't stretched, and the screen
// keeps its mode, so it doesn't go black while it changes.
inline void to_fullscreen(HWND hwnd, void* window, void* monitor, int32_t& width, int32_t& height)
{
    State& s = state();
    s.maximized = IsZoomed(hwnd) != FALSE;
    if (s.maximized) ShowWindow(hwnd, SW_RESTORE);
    RECT r{};
    s.have_window = GetWindowRect(hwnd, &r) != FALSE;
    s.window = from(r);
    int32_t refresh = -1;
    desktop_mode(width, height, refresh);
    at<int32_t>(window, kWidth) = width;
    at<int32_t>(window, kHeight) = height;
    at<int32_t>(window, kRefresh) = refresh;
    reinterpret_cast<SetMonitor_t>(s.sites.set_monitor)(window, monitor, 0, 0, width, height);
}

inline const char* change(HWND hwnd, bool toggle, bool want, bool* now)
{
    State& s = state();
    __try {
        void* window = GetPropW(hwnd, L"GLFW");
        void* app = window ? at<void*>(window, kUser) : nullptr;
        if (!app || at<void*>(app, s.sites.app_window) != window) return "the game's window isn't where it was expected";
        void* graphics = static_cast<uint8_t*>(app) + s.settings;
        int32_t width = at<int32_t>(graphics, kGfxWidth), height = at<int32_t>(graphics, kGfxHeight);
        if (!settings_plausible(width, height, at<int32_t>(graphics, kGfxMode))) return "the graphics settings aren't where they were expected";
        const bool full = at<void*>(window, kMonitor) != nullptr;
        if (toggle) want = !full;
        if (now) *now = full;
        if (want == full) return nullptr;
        if (want) {
            void** monitors = *reinterpret_cast<void***>(s.sites.monitors);
            if (*reinterpret_cast<int32_t*>(s.sites.monitor_count) < 1 || !monitors || !monitors[0]) return "no monitor";
            to_fullscreen(hwnd, window, monitors[0], width, height);
        } else {
            to_window(hwnd, window, app, width, height);
        }
        if ((at<void*>(window, kMonitor) != nullptr) != want) return "the window stayed as it was";
        if (now) *now = want;
        at<int32_t>(graphics, kGfxWidth) = width;
        at<int32_t>(graphics, kGfxHeight) = height;
        at<int32_t>(graphics, kGfxMode) = want ? 1 : 0;
        s.graphics = graphics;
        ++s.switches;
        reinterpret_cast<Save_t>(s.sites.save)(graphics, app);
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "the game's code faulted";
    }
}

inline swml_result run(HWND hwnd, bool toggle, bool want, bool* now);

} // namespace detail

// Can the window mode be switched here? The first call looks through the game's code and hooks its settings page: make it
// at install.
inline bool available()
{
    detail::State& s = detail::state();
    if (!s.tried) s.tried = true, s.reason = detail::find();
    return s.reason == nullptr;
}
// Why not, or why the last switch failed; "" when neither.
inline const char* unavailable_reason() { const char* r = detail::state().reason; return r ? r : ""; }

// SWML_OK also when it is in that mode already. SWML_DENIED off the window's own thread, SWML_INVALID for another
// window or a minimized one, SWML_UNAVAILABLE when the switch failed (then for the rest of the session).
inline swml_result set_fullscreen(HWND hwnd, bool on) { return detail::run(hwnd, false, on, nullptr); }
// The other mode; *now: is it fullscreen now.
inline swml_result toggle_fullscreen(HWND hwnd, bool* now = nullptr) { return detail::run(hwnd, true, false, now); }

inline swml_result detail::run(HWND hwnd, bool toggle, bool want, bool* now)
{
    if (!available()) return SWML_UNAVAILABLE;
    if (!hwnd || !GetPropW(hwnd, L"GLFW") || IsIconic(hwnd)) return SWML_INVALID;
    if (GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId()) return SWML_DENIED;
    state().reason = change(hwnd, toggle, want, now);
    return state().reason ? SWML_UNAVAILABLE : SWML_OK;
}

} // namespace swml_window
