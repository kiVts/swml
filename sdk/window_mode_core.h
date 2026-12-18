// The parts of window_mode.hpp that need no running game: what the game's own graphics Apply does to the window, read
// from its code, and where the window goes when it leaves fullscreen. Mods include window_mode.hpp.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace swml_window::detail {

// The game's window object (GLFW), as Apply uses it: the size and refresh rate it wants, its monitor (null: windowed).
constexpr size_t kUser = 0x20, kWidth = 0x28, kHeight = 0x2c, kRefresh = 0x3c, kMonitor = 0x40;
// The game's graphics settings: resolution and window mode (0 windowed, 1 fullscreen).
constexpr size_t kGfxWidth = 0x2c, kGfxHeight = 0x30, kGfxMode = 0x34;

struct Sites {
    uintptr_t set_monitor = 0;   // (window, monitor or null, -, -, width, height): switches the window
    uintptr_t save = 0;          // (graphics settings, application): writes graphics_config.xml
    uintptr_t monitors = 0;      // pointer to the monitor list, the primary one first
    uintptr_t monitor_count = 0; // int
    uint32_t app_window = 0;     // application -> window
    uint32_t app_refresh = 0;    // application -> the desktop's refresh rate
};

// the only place in [code, code + n) that matches `bytes` (-1: any); nullptr when there is none or more than one
template <size_t N>
inline const uint8_t* only(const uint8_t* code, size_t n, const int16_t (&bytes)[N])
{
    const uint8_t* found = nullptr;
    for (size_t i = 0; i + N <= n; ++i) {
        size_t k = 0;
        while (k < N && (bytes[k] < 0 || code[i + k] == uint8_t(bytes[k]))) ++k;
        if (k != N) continue;
        if (found) return nullptr;
        found = code + i;
    }
    return found;
}

inline int32_t i32(const uint8_t* p)
{
    int32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

// Reads Sites from the game's graphics Apply: `code` holds its bytes, `address` is where they run. nullptr when all of it
// was found and agrees, else what is missing.
inline const char* decode_apply(const uint8_t* code, size_t n, uintptr_t address, Sites& out)
{
    const auto target = [&](const uint8_t* disp) { return address + uintptr_t(disp - code) + 4 + intptr_t(i32(disp)); };
    // the window and its refresh rate
    static const int16_t kApp[] = {0x41, 0x8b, 0x87, -1, -1, -1, -1, 0x49, 0x8b, 0x8f, -1, -1, -1, -1, 0x75};
    // switching to a window
    static const int16_t kWindowed[] = {0x89, 0x71, 0x28, 0x89, 0x79, 0x2c, 0x89, 0x41, 0x3c, 0xe8, -1, -1, -1, -1};
    // switching to fullscreen
    static const int16_t kFullscreen[] = {0x89, 0x71, 0x28, 0x89, 0x79, 0x2c, 0xc7, 0x41, 0x3c, 0xff, 0xff, 0xff, 0xff,
                                          0xe8, -1, -1, -1, -1};
    // the primary monitor
    static const int16_t kPrimary[] = {0x39, 0x2d, -1, -1, -1, -1, 0x75, -1, 0x48, 0x8b, 0xc5, 0xeb, -1, 0x48, 0x8b, 0x05,
                                       -1, -1, -1, -1, 0x48, 0x8b, 0x00, 0x49, 0x8b, 0x8f, -1, -1, -1, -1};
    // saving the settings
    static const int16_t kSave[] = {0x89, 0x47, 0x40, 0xe8, -1, -1, -1, -1};
    // a window without a monitor is a windowed one
    static const int16_t kIsWindowed[] = {0x49, 0x39, 0x69, 0x40, 0x0f, 0x85};
    const uint8_t *app = only(code, n, kApp), *windowed = only(code, n, kWindowed), *full = only(code, n, kFullscreen),
                  *primary = only(code, n, kPrimary), *save = only(code, n, kSave);
    if (!app || !windowed || !full || !primary || !save || !only(code, n, kIsWindowed)) return "the window switch isn't the known code";
    Sites s;
    s.app_refresh = uint32_t(i32(app + 3));
    s.app_window = uint32_t(i32(app + 10));
    s.set_monitor = target(windowed + 10);
    s.monitor_count = target(primary + 2);
    s.monitors = target(primary + 16);
    s.save = target(save + 4);
    if (target(full + 14) != s.set_monitor) return "the two window modes call different functions";
    if (uint32_t(i32(primary + 26)) != s.app_window) return "the window is read from two places";
    if (s.app_window > 0x10000 || s.app_refresh > 0x10000) return "the application's fields are out of range";
    out = s;
    return nullptr;
}

// The Settings > Graphics page keeps its own copy of the window mode, read once when the menu is built.
struct Page {
    uintptr_t set_choice = 0; // (the Window Mode row's choices, value)
    uint32_t mode = 0;        // tab -> its copy
    uint32_t row = 0, choices = 0; // tab -> the Window Mode row -> its choices
    uint32_t shown = 0, tab = 0;   // settings view -> is it open (byte), its graphics tab
};

// `show` (tab, settings, ui context) puts the tab's copies into its rows, `changed` (view, settings) compares them with
// the settings while the view is open. nullptr when both are the known code.
inline const char* decode_page(const uint8_t* show, size_t show_size, uintptr_t show_address, const uint8_t* changed, size_t changed_size,
                               Page& out)
{
    // filling the Window Mode row
    static const int16_t kRow[] = {0x48, 0x8b, 0x49, -1, 0x49, 0x8b, 0xf0, 0x8b, 0x97, -1, -1, -1, -1, 0x48, 0x8b, 0x49, -1, 0xe8, -1, -1, -1, -1};
    // is the view open
    static const int16_t kShown[] = {0x80, 0x79, -1, 0x00, 0x4c, 0x8b, 0xca};
    // its graphics tab
    static const int16_t kTab[] = {0x85, 0xc0, 0x0f, 0x85, -1, -1, -1, -1, 0x48, 0x8b, 0x99, -1, -1, -1, -1};
    const uint8_t *row = only(show, show_size, kRow), *shown = only(changed, changed_size, kShown), *tab = only(changed, changed_size, kTab);
    if (!row || !shown || !tab) return "the graphics settings page isn't the known code";
    Page p;
    p.row = row[3];
    p.mode = uint32_t(i32(row + 9));
    p.choices = row[16];
    p.set_choice = show_address + uintptr_t(row + 18 - show) + 4 + intptr_t(i32(row + 18));
    p.shown = shown[2];
    p.tab = uint32_t(i32(tab + 11));
    // the comparison reads the same copy, and the resolution's right before it as in the settings
    for (const uint32_t back : {0u, uint32_t(kGfxMode - kGfxHeight), uint32_t(kGfxMode - kGfxWidth)}) {
        const uint32_t f = p.mode - back;
        const int16_t same[] = {0x8b, 0x83, int16_t(f & 0xff), int16_t(f >> 8 & 0xff), int16_t(f >> 16 & 0xff), int16_t(f >> 24), 0x39, 0x82};
        if (!only(changed, changed_size, same)) return "the graphics settings page keeps the window mode elsewhere";
    }
    if (p.mode > 0x10000 || p.tab > 0x10000) return "the graphics settings page's fields are out of range";
    out = p;
    return nullptr;
}

// Where the game opens its window with the saved settings (one place).
inline constexpr char kOpenWindowPattern[] = "48 8D 8D ? ? ? ? E8 ? ? ? ? 88 44 24 20 44 8B 8D ? ? ? ? 44 8B 85 ? ? ? ? "
                                             "8B 95 ? ? ? ? 48 8D 4D ? E8";
// The graphics settings' distance from the application there; 0 when the fields aren't the known ones.
inline int32_t settings_offset(const uint8_t* at)
{
    const int32_t settings = i32(at + 3);
    if (i32(at + 19) - settings != int32_t(kGfxHeight) || i32(at + 26) - settings != int32_t(kGfxWidth) ||
        i32(at + 32) - settings != int32_t(kGfxMode)) return 0;
    const int32_t offset = settings - int8_t(at[39]);
    return offset > 0 && offset < 0x20000 ? offset : 0;
}

inline bool settings_plausible(int32_t width, int32_t height, int32_t mode)
{
    return width >= 320 && width <= 16384 && height >= 200 && height <= 16384 && (mode == 0 || mode == 1);
}

struct Rect {
    int32_t left = 0, top = 0, right = 0, bottom = 0;
    int32_t width() const { return right - left; }
    int32_t height() const { return bottom - top; }
};

// A window the player can see as one: it fits the screen's work area and its title bar can be reached.
inline bool usable(const Rect& r, const Rect& work)
{
    constexpr int32_t kEdge = 16; // Windows' invisible resize border, and windows snapped a little outside
    return r.width() >= 320 && r.height() >= 200 && r.width() <= work.width() + kEdge && r.height() <= work.height() + kEdge &&
           r.top >= work.top - kEdge && r.top < work.bottom - 64 && r.left < work.right - 64 && r.right > work.left + 64;
}

// The window after leaving fullscreen for the first time: the game's resolution when it fits the work area with its frame,
// else (a resolution as big as the screen) four fifths of what fits, in the same proportions. Centred.
inline Rect first_window(const Rect& work, int32_t frame_w, int32_t frame_h, int32_t width, int32_t height)
{
    const int32_t room_w = work.width() - frame_w, room_h = work.height() - frame_h;
    if (room_w < 320 || room_h < 200) return work;
    if (width > room_w || height > room_h) {
        // the smaller of the two scales: width * room_h against height * room_w
        const int64_t w = int64_t(width), h = int64_t(height);
        if (w * room_h > h * room_w) height = int32_t(h * room_w * 4 / (w * 5)), width = room_w * 4 / 5;
        else width = int32_t(w * room_h * 4 / (h * 5)), height = room_h * 4 / 5;
    }
    Rect r;
    r.left = work.left + (work.width() - width - frame_w) / 2;
    r.top = work.top + (work.height() - height - frame_h) / 2;
    r.right = r.left + width + frame_w;
    r.bottom = r.top + height + frame_h;
    return r;
}

} // namespace swml_window::detail
