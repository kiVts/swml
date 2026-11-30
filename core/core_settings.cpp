// Mod settings files (core.h). A client keeps shipped defaults and the user's changes apart
// (settings.default.ini + settings.overrides.ini, merged into .settings.effective.ini, which the mod reads). A dedicated
// server's swml folder gives each mod one plain file instead, swml\config\<id>.ini: dedicated_setup.exe writes it from
// the mod's defaults when the server starts and adds keys a mod update brings; the admin edits it like any server
// config. The mod reads it directly (m->settings), and a setting the mod changes is written into it in place.
#include "core.h"
#include "settings_store.h"

#include <windows.h>
#include <stdexcept>

namespace {
bool g_plain = false;
}

void core_settings_use_plain(bool plain) { g_plain = plain; }

void core_settings_prepare(swml_mod* m)
{
    if (!g_plain) {
        swml_settings_store::prepare(m->dir);
        return;
    }
    // The start-up sync wrote it; when that couldn't run, the mod's own defaults are the starting point.
    if (GetFileAttributesW(m->settings.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    const std::wstring defaults = m->dir + L"\\settings.default.ini";
    if (GetFileAttributesW(defaults.c_str()) != INVALID_FILE_ATTRIBUTES) CopyFileW(defaults.c_str(), m->settings.c_str(), TRUE);
}

void core_settings_set(swml_mod* m, const std::wstring& section, const std::wstring& key, const std::wstring& value,
                       const std::wstring* initial)
{
    if (!g_plain) {
        swml_settings_store::set(m->dir, section, key, value, initial);
        return;
    }
    if (!WritePrivateProfileStringW(section.c_str(), key.c_str(), value.c_str(), m->settings.c_str()))
        throw std::runtime_error("settings file not writable");
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, m->settings.c_str()); // flush the profile cache
}
