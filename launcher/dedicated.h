#pragma once
// Dedicated server setup and management (dedicated_setup.exe, Windows). A server's SWML lives in one folder next to
// server64.exe, laid out like a game server's mods and config:
//
// <server folder>\opengl32.dll SWML's start-up wrapper (starts SWML when server64.exe starts)
// <server folder>\swml\swml.ini the one SWML file: [swml] enabled, auto_update; [mods] <id>=1|0
// <server folder>\swml\mods\ mod zips (or unpacked mod folders) the admin puts there
// <server folder>\swml\config\ one plain settings file per mod, <id>.ini, edited by the admin
// <server folder>\swml\logs\ logs of each server instance
// <server folder>\swml\runtime\ managed by SWML: the core, the mods unpacked from the zips, backups
// <server folder>\swml\dedicated_setup.exe this tool (update, list, enable, disable, doctor)
//
// install() puts that in place from the release's dedicated_server folder (the kit). sync() runs at every server start
// (the core starts it before any mod loads). Changes apply when the server starts; none of this starts a server.
#include <functional>
#include <string>
#include <vector>

namespace swml_dedicated {

// Where mod updates come from: the SWML mod index and its downloads (the launcher's). Tests pass their own.
struct Source {
    std::function<std::string()> index;                                   // index.json text; throws when unreachable
    std::function<std::string(const std::string& url, size_t limit)> get; // a package; throws on failure
};
Source internet();

// Exit code 0 on success; `report` holds the lines to print.
int install(const std::wstring& server_dir, const std::wstring& kit_dir, std::wstring& report);
int sync(const std::wstring& root, const std::wstring& server_config, const Source& source, std::wstring& report);
int update(const std::wstring& root, const std::vector<std::wstring>& ids, const Source& source, std::wstring& report);
int list(const std::wstring& root, std::wstring& report);
int set_enabled(const std::wstring& root, const std::wstring& id, bool on, std::wstring& report);
int doctor(const std::wstring& root, std::wstring& report);

// Folders that hold server64.exe on this PC (Steam libraries), for the interactive setup.
std::vector<std::wstring> find_servers();
// The swml folder of a server folder, and whether SWML is set up there.
std::wstring root_of(const std::wstring& server_dir);
bool installed(const std::wstring& server_dir);

// --- text edits (pure, tested) ------------------------------------------------------------------------------
// The admin's settings file with every key of `defaults` it lacks added (with the comment lines above it in the
// defaults), in its section; nothing the admin wrote is changed or removed. `added` gets "section.key" per key.
std::string merge_settings(const std::string& defaults, const std::string& current, std::vector<std::string>& added);
// server_config.xml with its <mods> list holding exactly `wanted` among the paths that start with `owned` (the
// runtime mods folder): missing ones added, stale ones removed, every other entry kept as it is. Returns `xml`
// unchanged when nothing differs. Throws when the file has no <server_data> element.
std::string set_server_mods(const std::string& xml, const std::wstring& owned, const std::vector<std::wstring>& wanted);

} // namespace swml_dedicated
