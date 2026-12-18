// A key that works on every screen, with a row of its own in the game's Settings > Controls.
//
//   static swml4::input::AnywhereKey key;
//   key.add("my_mod.overlay", "My Overlay", "action_photo_mode", VK_F9);    // at install; check for SWML_OK
//   if (key.pressed(hwnd)) ...                                              // every frame, in an on_present callback
//
// SWML_INPUT_ROOT_GAMEPLAY actions follow the game's own controls, which only reach gameplay. This is such an action (the
// row rebinds and saves the same way), and while it is on F1-F24 it also works in menus, the editor and text boxes. Any
// other key could be typed there, so it works in gameplay only. Key messages are only looked at, never taken from the game.
#pragma once
#include "input_bindings.h"
#include "json.h"
#include "sdk_v4.hpp"
#include <windows.h>
#include <atomic>
#include <cstring>
#include <string>

namespace swml4::input {

// F1-F24 never type anything.
inline bool works_in_menus(uint32_t vk) { return vk >= VK_F1 && vk <= VK_F24; }

// Is this key message a new press (not a held key repeating) of `key` with at least its modifiers held?
inline bool is_press(uint32_t message, uint64_t vk, int64_t flags, uint32_t key, uint32_t modifiers, uint32_t held)
{
    return (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) && key && vk == key && !(flags & (1ll << 30)) && (held & modifiers) == modifiers;
}

class AnywhereKey {
public:
    AnywhereKey() = default;
    AnywhereKey(const AnywhereKey&) = delete;
    AnywhereKey& operator=(const AnywhereKey&) = delete;

    // name, label and after: as in swml_action_desc (name, native_label, native_after). SWML_UNAVAILABLE without
    // SWML_V4_CAP_INPUT_NATIVE_ROWS (older SWML, a dedicated server, changed game code). Keep the object for the session.
    swml_result add(const char* name, const char* label, const char* after, uint32_t vk)
    {
        if (handle_) return SWML_CONFLICT;
        if (!native_rows()) return SWML_UNAVAILABLE;
        int slot = 0;
        while (slot < kMax && keys()[slot].load()) ++slot;
        if (slot == kMax) return SWML_LIMIT;
        const auto r = input::add(action(name, SWML_INPUT_ROOT_GAMEPLAY, vk, 0, 0, label, after), &on_action, this, handle_);
        if (r != SWML_OK) return r;
        name_ = name;
        key_ = vk;
        read_binding();
        keys()[slot] = this;
        return SWML_OK;
    }

    // Was it pressed since the last call? One answer per press. hwnd: the game's window (WindowFromDC of on_present's hdc).
    bool pressed(HWND hwnd)
    {
        if (!handle_) return false;
        watch(hwnd);
        const ULONGLONG now = GetTickCount64();
        if (now - read_ > 1000) read_ = now, read_binding();
        return pressed_.exchange(false);
    }

    // As it is bound now, e.g. "F11" or "None".
    std::string binding() const { return swml_input::format({key_.load(), modifiers_.load()}); }

private:
    static constexpr int kMax = 16; // per mod
    static std::atomic<AnywhereKey*>* keys() { static std::atomic<AnywhereKey*> k[kMax]{}; return k; }

    static void on_action(const swml_event* e, void* self)
    {
        if (!e || e->data_size < sizeof(swml_action_event) || static_cast<const swml_action_event*>(e->data)->phase != SWML_INPUT_PRESS) return;
        auto& k = *static_cast<AnywhereKey*>(self);
        if (!works_in_menus(k.key_)) k.pressed_ = true; // a function key's press was seen in the window's messages already
    }

    static uint32_t held()
    {
        const auto down = [](int vk) { return (GetKeyState(vk) & 0x8000) != 0; };
        return (down(VK_CONTROL) ? 1u : 0u) | (down(VK_SHIFT) ? 2u : 0u) | (down(VK_MENU) ? 4u : 0u) | (down(VK_LWIN) || down(VK_RWIN) ? 8u : 0u);
    }

    static LRESULT CALLBACK on_message(int code, WPARAM wp, LPARAM lp)
    {
        if (code >= 0 && wp == PM_REMOVE) {
            const MSG& m = *reinterpret_cast<const MSG*>(lp);
            if ((m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) && works_in_menus(uint32_t(m.wParam)))
                for (int i = 0; i < kMax; ++i)
                    if (AnywhereKey* k = keys()[i].load())
                        if (is_press(m.message, m.wParam, m.lParam, k->key_, k->modifiers_, held())) k->pressed_ = true;
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    static void watch(HWND hwnd)
    {
        static HWND watched = nullptr;
        static HHOOK hook = nullptr;
        if (!hwnd || hwnd == watched) return;
        watched = hwnd;
        if (hook) UnhookWindowsHookEx(hook);
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&on_message), &self);
        hook = SetWindowsHookExW(WH_GETMESSAGE, &on_message, self, GetWindowThreadProcessId(hwnd, nullptr));
    }

    void read_binding()
    {
        uint32_t need = 0;
        api()->action_list(swml_self(), nullptr, 0, &need);
        if (!need) return;
        std::string json(need, '\0');
        if (api()->action_list(swml_self(), json.data(), need, &need) != SWML_OK) return;
        json.resize(std::strlen(json.c_str()));
        try {
            const auto list = swml_json::parse(json);
            for (const auto& item : list.array())
                if (item.text("name") == name_)
                    if (const auto b = swml_input::parse(item.text("binding"))) key_ = b->key, modifiers_ = b->modifiers;
        } catch (...) {
        }
    }

    swml_handle handle_ = 0;
    std::string name_;
    ULONGLONG read_ = 0;
    std::atomic<uint32_t> key_{0}, modifiers_{0};
    std::atomic<bool> pressed_{false};
};

} // namespace swml4::input
