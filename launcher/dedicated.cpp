// Dedicated server setup and management (dedicated.h). File changes are checked like the client install: the
// OpenGL wrapper is copied only from the release kit and never over an opengl32.dll that isn't SWML's, files are
// copied to a temporary name, verified and renamed into place, and mods go through swml_manager::install (validated,
// staged, the previous version kept in runtime\backups\).
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING // steam_install.h
#include "dedicated.h"
#include "json.h"
#include "management.h"
#include "mod_dependencies.h"
#include "mod_manifest.h"
#include "platform.h"
#include "semver.h"
#include "updates.h"
#include "zip.h"
#include "loader_version.h"
#include "../bootstrap/contract.h"
#include "../bootstrap/steam_install.h"

#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

#define SWML_WIDEN_(text) L##text
#define SWML_WIDEN(text) SWML_WIDEN_(text)
#define SWML_LOADER_VERSION_WIDE SWML_WIDEN(SWML_LOADER_VERSION)

namespace swml_dedicated {
namespace {
namespace fs = std::filesystem;
using swml_json::Value;
constexpr const char* kWrapperRecordKind = "swml-server-v2";
constexpr const wchar_t* kWrapperRecord = L"swml-server-install.json";
constexpr const char* kWrapperExport = "swml_bootstrap_server_v2";
constexpr const char* kCoreExport = "swml_bootstrap_start_v2";
constexpr size_t kPackageLimit = 128ull * 1024 * 1024;

std::wstring wide(const std::string& s) { return swml_manifest::wide(s); }
std::string narrow(const std::wstring& s) { return swml_manifest::utf8(s); }
std::string lower(std::string s)
{
    for (auto& c : s) c = char(tolower(static_cast<unsigned char>(c)));
    return s;
}
std::wstring wlower(std::wstring s) { return swml_platform::lower(std::move(s)); }

struct Paths {
    fs::path root, ini, mods, config, logs, runtime, unpacked, backups, record;
};
Paths paths(const fs::path& root)
{
    Paths p;
    p.root = root;
    p.ini = root / L"swml.ini";
    p.mods = root / L"mods";
    p.config = root / L"config";
    p.logs = root / L"logs";
    p.runtime = root / L"runtime";
    p.unpacked = p.runtime / L"mods";
    p.backups = p.runtime / L"backups";
    p.record = p.runtime / L"installed.json";
    return p;
}
fs::path absolute(const std::wstring& path) { return fs::absolute(fs::path(path)).lexically_normal(); }

std::string file_hash(const fs::path& path) { return swml_platform::sha256_hex(swml_platform::read_bytes(path, kPackageLimit)); }

// No folder links anywhere on the path: a junction could point an install somewhere else.
void no_links(const fs::path& folder)
{
    for (fs::path at = folder; !at.empty();) {
        std::error_code error;
        if (fs::exists(at, error) && swml_platform::is_link(at)) throw std::runtime_error("folder links are not accepted: " + narrow(at.wstring()));
        const fs::path up = at.parent_path();
        if (up == at) break;
        at = up;
    }
}

// A server64.exe started from this folder is running (one whose path can't be read counts as this folder's).
bool server_running(const fs::path& server)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot check running processes");
    bool running = false;
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok && !running; ok = Process32NextW(snapshot, &entry)) {
        if (_wcsicmp(entry.szExeFile, L"server64.exe")) continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        wchar_t image[32768]{};
        DWORD size = 32768;
        const bool known = process && QueryFullProcessImageNameW(process, 0, image, &size);
        if (process) CloseHandle(process);
        running = !known || !_wcsicmp(fs::path(image).parent_path().lexically_normal().c_str(), server.c_str());
    }
    CloseHandle(snapshot);
    return running;
}

// Copies to a temporary name next to the target, checks it and renames it over the target. False: already the same.
bool copy_verified(const fs::path& source, const fs::path& target)
{
    const std::string expected = file_hash(source);
    if (fs::is_regular_file(target) && file_hash(target) == expected) return false;
    fs::path temporary = target;
    temporary += L".swml-" + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    fs::copy_file(source, temporary, fs::copy_options::overwrite_existing);
    try {
        if (file_hash(temporary) != expected) throw std::runtime_error("copy of " + narrow(source.wstring()) + " failed verification");
        if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            // A loaded DLL or running exe can't be overwritten, but it can be renamed: the running server keeps the
            // old file under <name>.swml-old (deleted at a later start) and the next start loads the new one.
            fs::path aside = target;
            aside += L".swml-old";
            std::error_code gone;
            fs::remove(aside, gone);
            if (!MoveFileExW(target.c_str(), aside.c_str(), MOVEFILE_WRITE_THROUGH) ||
                !MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH))
                throw std::runtime_error("cannot replace " + narrow(target.wstring()) + " (is a server using it?)");
        }
    } catch (...) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
    return true;
}

void install_wrapper(const fs::path& server, const fs::path& source, std::wstring& report)
{
    const fs::path proxy = server / L"opengl32.dll", record = server / kWrapperRecord;
    const std::string wanted = file_hash(source);
    if (fs::exists(proxy)) {
        if (swml_platform::is_link(proxy) || !swml_bootstrap::exported(proxy.wstring(), "swml_bootstrap_version"))
            throw std::runtime_error("this server folder already has an opengl32.dll that isn't SWML's; SWML never replaces it "
                                     "(remove it yourself if nothing needs it, then run the setup again)");
        const std::string current = file_hash(proxy);
        bool ours = false; // installed by this setup: its record holds the file's hash
        try {
            const Value r = swml_json::parse(swml_platform::read_bytes(record, 1 << 20));
            ours = (r.text("kind") == kWrapperRecordKind || r.text("kind") == "swml-server-v1") && r.text("proxyHash") == current;
        } catch (...) {
        }
        if (!ours) {
            // The game's own SWML install (server64.exe shares the Stormworks folder): its updates keep it current.
            if (swml_bootstrap::exported(proxy.wstring(), kWrapperExport)) {
                report += L"OpenGL wrapper: the game install's SWML wrapper, can start this server\n";
                return;
            }
            throw std::runtime_error("this folder's opengl32.dll is the SWML wrapper of the game install, and it is older than this "
                                     "release; update SWML for the game first (it updates its wrapper), then run the setup again");
        }
        if (current == wanted) {
            report += L"OpenGL wrapper: up to date\n";
            return;
        }
    }
    const bool replace = fs::exists(proxy);
    copy_verified(source, proxy);
    const Value::Object entry{{"kind", kWrapperRecordKind}, {"server", narrow(server.wstring())}, {"proxyHash", wanted}};
    swml_platform::write_bytes_atomic(record, swml_json::dump(Value(entry)));
    report += std::wstring(replace ? L"OpenGL wrapper: updated" : L"OpenGL wrapper: installed") + L" (" + proxy.wstring() + L")\n";
}

const char* kIniTemplate =
    "; SWML for this dedicated server. Changes apply when the server starts.\r\n"
    "[swml]\r\n"
    "; 0 starts the server without SWML (nothing else changes).\r\n"
    "enabled=1\r\n"
    "; 1: each time the server starts, update SWML and the mod zips in mods\\ from the SWML mod index first\r\n"
    "; (a new SWML runs from the start after). 0: only by hand, at any time: dedicated_setup.exe update\r\n"
    "auto_update=1\r\n"
    "\r\n"
    "; Who may join, and what players see in SWML's join dialog before they connect.\r\n"
    "[server]\r\n"
    "; Message of the day, shown to every player joining with SWML.\r\n"
    "motd=\r\n"
    "; 1: players whose mods differ from the server's may join. Mods that change only one PC (local mods)\r\n"
    "; never have to match.\r\n"
    "allow_mismatching_mods=0\r\n"
    "; 1: players may also run mods the server doesn't, as long as they don't take part in multiplayer (local\r\n"
    "; or host-only mods, as their mod.ini and the SWML mod index class them). 0: only the server's mods.\r\n"
    "allow_clientside_mods=1\r\n"
    "; 1: players without SWML may join.\r\n"
    "allow_vanilla_clients=0\r\n"
    "; 1: players with another SWML version may join. Recommended: leave this at 0. Older SWML versions can\r\n"
    "; have bugs or exploits that newer ones fixed, and a different SWML can desync the server's mods.\r\n"
    "allow_mismatching_swml=0\r\n"
    "\r\n"
    "; One line per mod found in mods\\ (added when it first appears): 1 = on, 0 = off.\r\n"
    "[mods]\r\n";

// --- mods in swml\mods ----------------------------------------------------------------------------------------
// A mod the admin put into swml\mods: a .zip, or a folder (the mod.ini in it or one level below).
struct Package {
    fs::path path;   // swml\mods\<name>
    bool zip = false;
    std::string hash; // zips: SHA-256 of the file
    fs::path folder;  // the mod's folder (inside a staging folder for a zip just extracted, empty when known)
    std::string id, version;
    swml_manifest::ServerRole role = swml_manifest::ServerRole::off;
    std::string game_data;
    std::string multiplayer; // mod.ini multiplayer= (local, host, both_or_host, everyone)
    std::string problem;
    bool known = false; // the zip is the one already unpacked (installed.json)
};

struct Staging {
    fs::path path;
    explicit Staging(const fs::path& runtime)
    {
        path = runtime / L"staging" / (L"sync-" + swml_platform::make_unique_id());
        fs::create_directories(path);
    }
    ~Staging()
    {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

void describe(Package& p, const fs::path& folder)
{
    const std::wstring manifest = (folder / L"mod.ini").wstring();
    p.folder = folder;
    p.id = narrow(swml_manifest::read(manifest, L"mod", L"id"));
    if (p.id.empty()) p.id = narrow(folder.filename().wstring());
    p.version = narrow(swml_manifest::read(manifest, L"mod", L"version"));
    p.role = swml_manifest::server_role(manifest);
    p.game_data = narrow(swml_manifest::read(manifest, L"mod", L"game_data"));
    p.multiplayer = narrow(swml_manifest::read(manifest, L"mod", L"multiplayer"));
    if (!swml_manifest::valid_id(p.id)) p.problem = "its mod.ini has no valid id";
}

// Every package in swml\mods. Zips the record says are already unpacked aren't opened again.
std::vector<Package> packages(const Paths& P, const Value& record, Staging& staging, std::wstring& report)
{
    std::vector<Package> out;
    std::error_code error;
    std::vector<fs::path> entries;
    for (fs::directory_iterator it(P.mods, error), end; !error && it != end; it.increment(error)) entries.push_back(it->path());
    std::sort(entries.begin(), entries.end());
    const Value* sources = record.find("sources");
    int serial = 0;
    for (const fs::path& path : entries) {
        const std::wstring name = path.filename().wstring();
        if (name.empty() || name[0] == L'.') continue;
        if (swml_platform::is_link(path)) {
            report += L"mods\\" + name + L": links are not accepted, ignored\n";
            continue;
        }
        Package p;
        p.path = path;
        if (fs::is_directory(path)) {
            const std::wstring folder = swml_updates::find_mod_root(path.wstring());
            if (folder.empty()) {
                report += L"mods\\" + name + L": a folder without mod.ini, ignored\n";
                continue;
            }
            describe(p, folder);
        } else if (wlower(path.extension().wstring()) == L".zip") {
            p.zip = true;
            try {
                p.hash = file_hash(path);
            } catch (const std::exception& e) {
                p.problem = std::string("can't be read: ") + e.what();
                out.push_back(std::move(p));
                continue;
            }
            const Value* known = sources ? sources->find(narrow(name)) : nullptr;
            if (known && known->text("sha256") == p.hash && fs::is_directory(P.unpacked / wide(known->text("id")))) {
                describe(p, P.unpacked / wide(known->text("id")));
                p.known = true;
            } else {
                const fs::path into = staging.path / std::to_wstring(++serial);
                fs::create_directories(into);
                std::wstring why;
                if (!zip_extract(path.wstring(), into.wstring(), why)) {
                    p.problem = "not a readable zip: " + narrow(why);
                } else {
                    const std::wstring folder = swml_updates::find_mod_root(into.wstring());
                    if (folder.empty()) p.problem = "no mod.ini in it";
                    else describe(p, folder);
                }
            }
        } else {
            continue; // notes, readmes: not mods
        }
        out.push_back(std::move(p));
    }
    return out;
}

bool version_above(const std::string& a, const std::string& b) { return swml_updates::newer(a, b); }

Value read_record(const Paths& P)
{
    try {
        if (fs::is_regular_file(P.record)) return swml_json::parse(swml_platform::read_bytes(P.record, 1 << 20));
    } catch (...) {
    }
    return Value(Value::Object{});
}

std::string read_text(const fs::path& path)
{
    return fs::is_regular_file(path) ? swml_platform::read_bytes(path, 16 << 20) : std::string();
}

void append_log(const Paths& P, const std::wstring& report)
{
    try {
        fs::create_directories(P.logs);
        const fs::path log = P.logs / L"sync.log";
        std::string old = read_text(log);
        if (old.size() > (1 << 20)) old.erase(0, old.size() - (1 << 19));
        SYSTEMTIME t{};
        GetLocalTime(&t);
        char when[64];
        snprintf(when, sizeof when, "--- %04d-%02d-%02d %02d:%02d:%02d\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        std::string body = narrow(report);
        if (body.empty()) body = "no changes\n";
        swml_platform::write_bytes_atomic(log, old + when + body);
    } catch (...) {
    }
}

std::wstring list_names(const std::vector<std::string>& names)
{
    std::wstring out;
    for (const auto& n : names) out += (out.empty() ? L"" : L", ") + wide(n);
    return out;
}

const wchar_t* role_text(swml_manifest::ServerRole role)
{
    return role == swml_manifest::ServerRole::on     ? L"runs on the server"
           : role == swml_manifest::ServerRole::data ? L"game data only"
                                                     : L"no dedicated-server part";
}

bool mod_on(const Paths& P, const std::string& id, const fs::path& folder)
{
    const int fallback = swml_platform::ini_read_int((folder / L"mod.ini").wstring(), L"mod", L"default_enabled", 1);
    return swml_platform::ini_read_int(P.ini.wstring(), L"mods", wide(id), fallback) != 0;
}

std::string xml_escape(const std::string& s)
{
    std::string out;
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out += c;
    }
    return out;
}
std::string xml_unescape(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        static const std::pair<const char*, char> names[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
        bool done = false;
        for (const auto& [name, c] : names)
            if (s.compare(i, strlen(name), name) == 0) { out += c; i += strlen(name) - 1; done = true; break; }
        if (!done) out += s[i];
    }
    return out;
}
std::wstring path_key(std::wstring p)
{
    for (auto& c : p) if (c == L'/') c = L'\\';
    return wlower(p);
}
} // namespace

// --- text edits ----------------------------------------------------------------------------------------------
std::string merge_settings(const std::string& defaults, const std::string& current, std::vector<std::string>& added)
{
    auto split = [](const std::string& text) {
        std::vector<std::string> lines;
        size_t begin = 0;
        for (size_t i = 0; i <= text.size(); ++i) {
            if (i == text.size() || text[i] == '\n') {
                std::string line = text.substr(begin, i - begin);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (i < text.size() || !line.empty()) lines.push_back(line);
                begin = i + 1;
            }
        }
        return lines;
    };
    auto trim = [](std::string s) {
        const size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    auto section_of = [&](const std::string& line, std::string& name) {
        const std::string t = trim(line);
        if (t.size() < 2 || t.front() != '[') return false;
        const size_t close = t.find(']');
        if (close == std::string::npos) return false;
        name = trim(t.substr(1, close - 1));
        return true;
    };
    auto key_of = [&](const std::string& line, std::string& key) {
        const std::string t = trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#' || t[0] == '[') return false;
        const size_t eq = t.find('=');
        if (eq == std::string::npos) return false;
        key = lower(trim(t.substr(0, eq)));
        return !key.empty();
    };
    const std::string eol = current.find("\r\n") != std::string::npos || current.empty() ? "\r\n" : "\n";

    struct Key { std::string key, line; std::vector<std::string> comments; };
    struct Section { std::string name; std::vector<Key> keys; };
    std::vector<Section> wanted{{"", {}}};
    std::vector<std::string> comments;
    for (const std::string& line : split(defaults)) {
        std::string name, key;
        const std::string t = trim(line);
        if (section_of(line, name)) { wanted.push_back({name, {}}); comments.clear(); }
        else if (key_of(line, key)) { wanted.back().keys.push_back({key, line, comments}); comments.clear(); }
        else if (!t.empty() && (t[0] == ';' || t[0] == '#')) comments.push_back(line);
        else comments.clear();
    }

    std::vector<std::string> lines = split(current);
    std::map<std::string, size_t> section_end; // lower name -> index after its last non-blank line
    std::set<std::pair<std::string, std::string>> have;
    std::string at = "";
    section_end[""] = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        std::string name, key;
        if (section_of(lines[i], name)) { at = lower(name); section_end[at] = i + 1; continue; }
        if (key_of(lines[i], key)) have.insert({at, key});
        if (!trim(lines[i]).empty()) section_end[at] = i + 1;
    }
    std::map<size_t, std::vector<std::string>, std::greater<>> inserts;
    std::vector<std::string> appended;
    for (const Section& s : wanted) {
        std::vector<std::string> block;
        for (const Key& k : s.keys) {
            if (have.count({lower(s.name), k.key})) continue;
            block.insert(block.end(), k.comments.begin(), k.comments.end());
            block.push_back(k.line);
            added.push_back((s.name.empty() ? "" : s.name + ".") + k.key);
        }
        if (block.empty()) continue;
        const auto found = section_end.find(lower(s.name)); // keys before any [section] go before the first one
        if (found != section_end.end()) {
            auto& slot = inserts[found->second];
            slot.insert(slot.end(), block.begin(), block.end());
        } else {
            if (!appended.empty() || !lines.empty()) appended.push_back("");
            appended.push_back("[" + s.name + "]");
            appended.insert(appended.end(), block.begin(), block.end());
        }
    }
    if (inserts.empty() && appended.empty()) return current;
    for (auto& [index, block] : inserts) lines.insert(lines.begin() + std::ptrdiff_t(index), block.begin(), block.end());
    lines.insert(lines.end(), appended.begin(), appended.end());
    std::string out;
    for (const auto& line : lines) out += line + eol;
    return out;
}

std::string set_server_mods(const std::string& xml, const std::wstring& owned, const std::vector<std::wstring>& wanted)
{
    auto tag_at = [&](const std::string& name, size_t from) {
        for (size_t at = xml.find("<" + name, from); at != std::string::npos; at = xml.find("<" + name, at + 1)) {
            const char next = at + name.size() + 1 < xml.size() ? xml[at + name.size() + 1] : '\0';
            if (next == ' ' || next == '\t' || next == '\r' || next == '\n' || next == '/' || next == '>') return at;
        }
        return std::string::npos;
    };
    const size_t data = tag_at("server_data", 0);
    if (data == std::string::npos) throw std::runtime_error("server_config.xml has no <server_data> element");
    const size_t data_close = xml.find("</server_data>", data);
    if (data_close == std::string::npos) throw std::runtime_error("server_config.xml has no </server_data>");

    size_t begin = tag_at("mods", data), end = std::string::npos;
    std::string body;
    if (begin != std::string::npos && begin < data_close) {
        const size_t open_end = xml.find('>', begin);
        if (open_end == std::string::npos) throw std::runtime_error("server_config.xml: unfinished <mods>");
        if (xml[open_end - 1] == '/') {
            end = open_end + 1;
        } else {
            const size_t close = xml.find("</mods>", open_end);
            if (close == std::string::npos) throw std::runtime_error("server_config.xml: <mods> without </mods>");
            body = xml.substr(open_end + 1, close - open_end - 1);
            end = close + 7;
        }
    } else {
        begin = std::string::npos;
    }
    // The entries of the current list, as written.
    struct Entry { std::string text; std::wstring path; };
    std::vector<Entry> entries;
    for (size_t at = body.find("<path"); at != std::string::npos; at = body.find("<path", at + 1)) {
        const size_t close = body.find('>', at);
        if (close == std::string::npos) break;
        Entry e{body.substr(at, close - at + 1), {}};
        const size_t attr = e.text.find("path=\"", 5);
        if (attr != std::string::npos) {
            const size_t q = e.text.find('"', attr + 6);
            if (q != std::string::npos) e.path = wide(xml_unescape(e.text.substr(attr + 6, q - attr - 6)));
        }
        entries.push_back(std::move(e));
        at = close;
    }
    const std::wstring own = path_key(owned);
    std::set<std::wstring> want;
    for (const auto& w : wanted) want.insert(path_key(w));
    std::vector<std::string> kept;
    std::set<std::wstring> present;
    bool changed = false;
    for (const Entry& e : entries) {
        const std::wstring key = path_key(e.path);
        if (!own.empty() && key.starts_with(own) && !want.count(key)) { changed = true; continue; }
        if (!own.empty() && key.starts_with(own) && present.count(key)) { changed = true; continue; } // a duplicate of ours
        present.insert(key);
        kept.push_back(e.text);
    }
    for (const auto& w : wanted)
        if (!present.count(path_key(w))) {
            kept.push_back("<path path=\"" + xml_escape(narrow(w)) + "\"/>");
            present.insert(path_key(w));
            changed = true;
        }
    if (!changed) return xml;
    const std::string eol = xml.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    std::string block = kept.empty() ? "<mods/>" : "<mods>" + eol;
    for (const auto& k : kept) block += "\t\t" + k + eol;
    if (!kept.empty()) block += "\t</mods>";
    if (begin != std::string::npos) return xml.substr(0, begin) + block + xml.substr(end);
    // No <mods> yet: before </server_data>, on its own line.
    return xml.substr(0, data_close) + "\t" + block + eol + xml.substr(data_close);
}

// --- setup ---------------------------------------------------------------------------------------------------
std::wstring root_of(const std::wstring& server_dir) { return (absolute(server_dir) / L"swml").wstring(); }
bool installed(const std::wstring& server_dir) { return fs::is_regular_file(fs::path(root_of(server_dir)) / L"swml.ini"); }

int install(const std::wstring& server_dir, const std::wstring& kit_dir, std::wstring& report)
{
    try {
        const fs::path server = absolute(server_dir), kit = absolute(kit_dir);
        no_links(server);
        if (!fs::is_regular_file(server / L"server64.exe")) throw std::runtime_error("choose the folder that holds server64.exe");
        if (server_running(server)) throw std::runtime_error("stop the server first (server64.exe from this folder is running)");
        const fs::path core = kit / L"swml_core.dll", wrapper = kit / L"opengl32.dll", tool = kit / L"dedicated_setup.exe";
        for (const fs::path& file : {core, wrapper, tool})
            if (!fs::is_regular_file(file))
                throw std::runtime_error("the release's dedicated_server folder is incomplete (" + narrow(file.filename().wstring()) +
                                         " missing); extract the whole zip again");
        if (!swml_bootstrap::exported(core.wstring(), kCoreExport)) throw std::runtime_error("this kit's swml_core.dll can't run in a server");
        if (!swml_bootstrap::exported(wrapper.wstring(), kWrapperExport))
            throw std::runtime_error("this kit's opengl32.dll can't start a server");
        const bool fresh = !installed(server.wstring());
        install_wrapper(server, wrapper, report);
        const Paths P = paths(server / L"swml");
        no_links(P.root);
        for (const fs::path& dir : {P.mods, P.config, P.logs, P.runtime}) fs::create_directories(dir);
        report += std::wstring(copy_verified(core, P.runtime / L"swml_core.dll") ? L"SWML core: installed" : L"SWML core: up to date") +
                  L"\n";
        std::error_code same_error;
        if (!fs::equivalent(tool, P.root / L"dedicated_setup.exe", same_error)) copy_verified(tool, P.root / L"dedicated_setup.exe");
        if (!fs::exists(P.ini)) {
            swml_platform::write_bytes_atomic(P.ini, kIniTemplate);
            report += L"swml.ini: created (SWML on)\n";
        } else {
            report += std::wstring(L"swml.ini: kept (SWML ") +
                      (swml_platform::ini_read_int(P.ini.wstring(), L"swml", L"enabled", 1) == 1 ? L"on" : L"off") + L")\n";
        }
        // The in-development layout before this one (swml_server.ini + swml_server\): no longer read.
        const fs::path old = server / L"swml_server.ini";
        if (fs::is_regular_file(old) && read_text(old).find("swml.exe --server-setup") != std::string::npos) {
            fs::rename(old, server / L"swml_server.ini.old");
            report += L"swml_server.ini: an older SWML layout, renamed to swml_server.ini.old (its swml_server folder isn't used)\n";
        }
        report += (fresh ? L"\nSWML is set up for this server.\n" : L"\nSWML is updated for this server.\n");
        report += L"  Mods:     put mod zips into   " + P.mods.wstring() + L"\n";
        report += L"  Settings: one file per mod in " + P.config.wstring() + L" (written when the server starts)\n";
        report += L"  SWML:     " + P.ini.wstring() + L"\n";
        report += L"  Then start server64.exe as usual; its console shows what SWML did. Logs: " + P.logs.wstring() + L"\n";
        return 0;
    } catch (const std::exception& e) {
        report += L"setup failed: " + wide(e.what()) + L"\n";
        return 1;
    }
}

// --- update from the mod index -------------------------------------------------------------------------------
Source internet()
{
    Source s;
    s.index = [] { return swml_updates::fetch_index_text(); };
    s.get = [](const std::string& url, size_t limit) { return swml_updates::https_get(url, limit); };
    return s;
}

// --- SWML itself ---------------------------------------------------------------------------------------------
namespace {
// Leftovers of files replaced while a server had them loaded (replace_in_use): deleted once nothing holds them.
void remove_replaced(const Paths& P)
{
    for (const fs::path& dir : {P.root, P.runtime, P.root.parent_path()}) {
        std::error_code error;
        for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error))
            if (it->path().extension() == L".swml-old") {
                std::error_code ignored;
                fs::remove(it->path(), ignored);
            }
    }
}
// SWML from the index's server package (the release zip with dedicated_server\), when it is newer than this tool.
// The core, this tool and the wrapper the setup installed are replaced on disk; a running server keeps the old ones
// loaded (they are moved aside to <name>.swml-old) and runs the new SWML from its next start. 1 updated, 0 nothing to
// do, -1 failed (the old SWML stays as it was).
int update_swml(const Paths& P, const swml_updates::Index& index, const Source& source, bool named, std::wstring& report)
{
    if (index.loader_server_url.empty() || !swml_updates::newer(index.loader_version, SWML_LOADER_VERSION)) {
        if (named) report += L"SWML " SWML_LOADER_VERSION_WIDE L": up to date\n";
        return 0;
    }
    try {
        const std::string zip = source.get(index.loader_server_url, kPackageLimit);
        if (swml_updates::sha256_hex(zip) != index.loader_server_sha256) throw std::runtime_error("the download does not match the mod index");
        Staging staging(P.runtime);
        const fs::path file = staging.path / L"swml.zip", into = staging.path / L"x";
        fs::create_directories(into);
        swml_platform::write_bytes_atomic(file, zip);
        std::wstring why;
        if (!zip_extract(file.wstring(), into.wstring(), why)) throw std::runtime_error("not a readable zip: " + narrow(why));
        const fs::path kit = into / L"dedicated_server";
        const fs::path core = kit / L"swml_core.dll", wrapper = kit / L"opengl32.dll", tool = kit / L"dedicated_setup.exe";
        for (const fs::path& f : {core, wrapper, tool})
            if (!fs::is_regular_file(f)) throw std::runtime_error("the download has no dedicated_server\\" + narrow(f.filename().wstring()));
        if (!swml_bootstrap::exported(core.wstring(), kCoreExport) || !swml_bootstrap::exported(wrapper.wstring(), kWrapperExport))
            throw std::runtime_error("the download's core or wrapper can't run a server");
        copy_verified(core, P.runtime / L"swml_core.dll");
        copy_verified(tool, P.root / L"dedicated_setup.exe");
        std::wstring wrapper_report;
        try {
            install_wrapper(P.root.parent_path(), wrapper, wrapper_report);
        } catch (const std::exception& e) {
            wrapper_report = L"OpenGL wrapper: not updated: " + wide(e.what()) + L"\n";
        }
        report += L"SWML " SWML_LOADER_VERSION_WIDE L" -> " + wide(index.loader_version) + L": installed; it runs from the next server start\n";
        if (wrapper_report.find(L"game install") == std::wstring::npos && wrapper_report.find(L"up to date") == std::wstring::npos)
            report += wrapper_report;
        return 1;
    } catch (const std::exception& e) {
        report += L"SWML " + wide(index.loader_version) + L": not installed: " + wide(e.what()) + L"\n";
        return -1;
    }
}
} // namespace

int update(const std::wstring& root_dir, const std::vector<std::wstring>& ids, const Source& source, std::wstring& report)
{
    try {
        const Paths P = paths(absolute(root_dir));
        if (!fs::is_regular_file(P.ini)) throw std::runtime_error("no swml.ini in " + narrow(P.root.wstring()) + "; run the setup first");
        swml_updates::Index index;
        try {
            index = swml_updates::parse_index(source.index());
        } catch (const std::exception& e) {
            report += L"mod index not reachable (" + wide(e.what()) + L"); mods not updated\n";
            return 1;
        }
        std::set<std::string> named;
        for (const auto& id : ids) named.insert(narrow(id));
        // "swml" names SWML itself; no names: SWML and every mod.
        const bool swml_named = named.erase("swml") > 0, only_swml = swml_named && named.empty();
        int failed = 0, updated = 0;
        if (ids.empty() || swml_named) {
            const int swml = update_swml(P, index, source, swml_named, report);
            failed += swml < 0;
            updated += swml > 0;
        }
        if (only_swml) return failed ? 1 : 0;
        Staging staging(P.runtime);
        std::wstring ignored;
        const Value record = read_record(P);
        std::set<std::string> seen;
        for (Package& p : packages(P, record, staging, ignored)) {
            if (!p.problem.empty() || (!named.empty() && !named.count(p.id)) || !seen.insert(p.id).second) continue;
            const std::wstring name = wide(p.id);
            if (!p.zip) {
                if (named.count(p.id)) report += name + L": a folder in mods\\, update it by hand\n";
                continue;
            }
            const auto entry = index.mods.find(p.id);
            if (entry == index.mods.end() || entry->second.obsolete) {
                if (named.count(p.id)) report += name + L": not in the SWML mod index, update it by hand\n";
                continue;
            }
            const auto& e = entry->second;
            if (!version_above(e.version, p.version)) {
                if (named.count(p.id)) report += name + L" " + wide(p.version) + L": up to date\n";
                continue;
            }
            if (e.api > SWML_API_VERSION) {
                report += name + L" " + wide(e.version) + L" needs a newer SWML: run a newer release's dedicated_setup.exe first\n";
                continue;
            }
            try {
                const std::string zip = source.get(e.url, kPackageLimit);
                if (swml_updates::sha256_hex(zip) != e.sha256) throw std::runtime_error("download does not match the mod index");
                const fs::path check = staging.path / (L"check-" + name);
                fs::create_directories(check / L"x");
                const fs::path file = check / L"package.zip";
                swml_platform::write_bytes_atomic(file, zip);
                std::wstring why;
                if (!zip_extract(file.wstring(), (check / L"x").wstring(), why)) throw std::runtime_error("not a readable zip: " + narrow(why));
                const std::wstring folder = swml_updates::find_mod_root((check / L"x").wstring());
                const std::wstring manifest = (fs::path(folder) / L"mod.ini").wstring();
                if (folder.empty() || narrow(swml_manifest::read(manifest, L"mod", L"id")) != p.id ||
                    narrow(swml_manifest::read(manifest, L"mod", L"version")) != e.version)
                    throw std::runtime_error("the download is not " + p.id + " " + e.version);
                const fs::path target = P.mods / wide(p.id + "-" + e.version + ".zip");
                swml_platform::write_bytes_atomic(target, zip);
                if (!fs::equivalent(target, p.path)) {
                    fs::create_directories(P.backups / L"zips");
                    const fs::path kept = P.backups / L"zips" / p.path.filename();
                    std::error_code gone;
                    fs::remove(kept, gone);
                    fs::rename(p.path, kept);
                }
                report += name + L" " + wide(p.version) + L" -> " + wide(e.version) + L" (mods\\" + target.filename().wstring() + L")\n";
                ++updated;
            } catch (const std::exception& error) {
                report += name + L": not updated: " + wide(error.what()) + L"\n";
                ++failed;
            }
        }
        for (const auto& id : named)
            if (!seen.count(id)) report += wide(id) + L": no such mod in mods\\\n";
        if (!updated && !failed && named.empty()) report += L"all mods from the mod index are up to date\n";
        return failed ? 1 : 0;
    } catch (const std::exception& e) {
        report += L"update failed: " + wide(e.what()) + L"\n";
        return 1;
    }
}

// --- start-up sync -------------------------------------------------------------------------------------------
int sync(const std::wstring& root_dir, const std::wstring& server_config, const Source& source, std::wstring& report)
{
    const Paths P = paths(absolute(root_dir));
    int failed = 0;
    try {
        if (!fs::is_regular_file(P.ini)) throw std::runtime_error("no swml.ini in " + narrow(P.root.wstring()));
        for (const fs::path& dir : {P.mods, P.config, P.logs, P.unpacked}) fs::create_directories(dir);
        remove_replaced(P);
        // The mod index, once per start: for updates (auto_update) and for how the server classes players' mods
        // (mod_scopes.ini). Kept in runtime\index.json for starts without internet.
        const fs::path cache = P.runtime / L"index.json";
        std::string index_text;
        bool fresh = false;
        try {
            index_text = source.index();
            swml_updates::parse_index(index_text);
            swml_platform::write_bytes_atomic(cache, index_text);
            fresh = true;
        } catch (...) {
            index_text = read_text(cache);
        }
        if (swml_platform::ini_read_int(P.ini.wstring(), L"swml", L"auto_update", 1) == 1) {
            std::wstring updates;
            if (!fresh) {
                updates = L"mod index not reachable; SWML and mods not updated\n";
            } else {
                Source cached = source;
                cached.index = [&] { return index_text; };
                update(P.root.wstring(), {}, cached, updates);
            }
            if (updates != L"all mods from the mod index are up to date\n") report += updates;
        }
        Value record = read_record(P);
        Staging staging(P.runtime);
        std::vector<Package> found = packages(P, record, staging, report);
        // How the server classes mods it doesn't run, for the join check (core_mod_scopes): the mod index first, then
        // every package in mods\ (client-only ones too), whose own mod.ini wins.
        {
            std::map<std::string, std::string> scopes;
            try {
                if (!index_text.empty())
                    for (const auto& [id, entry] : swml_updates::parse_index(index_text).mods)
                        if (!entry.multiplayer.empty()) scopes[id] = entry.multiplayer;
            } catch (...) {
            }
            for (const Package& p : found)
                if (p.problem.empty() && swml_manifest::valid_id(p.id)) scopes[p.id] = p.multiplayer.empty() ? "local" : p.multiplayer;
            std::string text = "; How this server classes mods it doesn't run (written at every start; not a setting).\r\n[scopes]\r\n";
            for (const auto& [id, scope] : scopes)
                if (swml_manifest::valid_id(id) && scope.find_first_of("\r\n=[]") == std::string::npos) text += id + "=" + scope + "\r\n";
            swml_platform::write_bytes_atomic(P.runtime / L"mod_scopes.ini", text);
        }

        // One package per mod id: the highest version.
        std::map<std::string, Package*> chosen;
        for (Package& p : found) {
            const std::wstring name = L"mods\\" + p.path.filename().wstring();
            if (!p.problem.empty()) {
                report += name + L": " + wide(p.problem) + L", not used\n";
                ++failed;
                continue;
            }
            auto [at, fresh] = chosen.emplace(p.id, &p);
            if (fresh) continue;
            Package*& other = at->second;
            Package* loser = &p;
            if (version_above(p.version, other->version)) std::swap(loser, other);
            report += L"mods\\" + loser->path.filename().wstring() + L": ignored, the same mod as mods\\" +
                      other->path.filename().wstring() + L" (" + wide(other->version) + L")\n";
        }
        Value::Object sources;
        std::vector<std::string> ready;
        for (auto& [id, p] : chosen) {
            const std::wstring name = wide(id);
            if (p->role == swml_manifest::ServerRole::off) {
                report += L"mods\\" + p->path.filename().wstring() + L" (" + name +
                          L"): has no dedicated-server part (a game-client mod), not used on a server\n";
                continue;
            }
            bool current = true; // runtime\mods\<id> is this package
            if (!p->known) {
                std::wstring error;
                const bool had = fs::exists(P.unpacked / name);
                std::string old_version;
                if (had) old_version = narrow(swml_manifest::read((P.unpacked / name / L"mod.ini").wstring(), L"mod", L"version"));
                if (!swml_manager::install(P.runtime.wstring(), p->folder.wstring(), name, error)) {
                    report += name + L": not installed: " + error +
                              (had ? L" (is another server running from this folder? the previous version stays)" : L"") + L"\n";
                    ++failed;
                    if (!had) continue;
                    current = false; // tried again at the next start
                } else {
                    // A folder in mods\ is copied at every start; only a new version is worth a line.
                    if (p->zip || !had || old_version != p->version)
                        report += name + L" " + wide(p->version) +
                                  (had ? (old_version == p->version ? L": reinstalled" : L": updated from " + wide(old_version)) : L": installed") +
                                  L"\n";
                    p->folder = P.unpacked / name;
                }
            }
            if (p->zip && current)
                sources[narrow(p->path.filename().wstring())] = Value(Value::Object{{"sha256", p->hash}, {"id", id}, {"version", p->version}});
            ready.push_back(id);
        }
        // Unpacked mods whose package is gone (or no longer used) go to runtime\backups.
        std::error_code error;
        for (fs::directory_iterator it(P.unpacked, error), end; !error && it != end; it.increment(error)) {
            const std::string id = narrow(it->path().filename().wstring());
            if (std::find(ready.begin(), ready.end(), id) != ready.end()) continue;
            try {
                fs::create_directories(P.backups);
                const fs::path kept = P.backups / it->path().filename();
                fs::remove_all(kept);
                fs::rename(it->path(), kept);
                report += wide(id) + L": removed (its zip is no longer in mods\\)\n";
            } catch (const std::exception&) {
                report += wide(id) + L": could not be removed (is another server running from this folder?)\n";
                ++failed;
            }
        }
        swml_platform::write_bytes_atomic(P.record, swml_json::dump(Value(Value::Object{{"sources", Value(sources)}})));

        // swml.ini: settings a newer SWML added (e.g. [server]), with their comments; the admin's values stay.
        {
            std::vector<std::string> added;
            const std::string current = read_text(P.ini), merged = merge_settings(kIniTemplate, current, added);
            if (merged != current) {
                swml_platform::write_bytes_atomic(P.ini, merged);
                report += L"swml.ini: " + std::to_wstring(added.size()) + L" new setting" + (added.size() == 1 ? L"" : L"s") +
                          L" added (" + list_names(added) + L")\n";
            }
        }
        // swml.ini [mods], config\<id>.ini, server_config.xml.
        std::vector<std::wstring> game_data;
        std::vector<std::string> data_ids;
        for (const std::string& id : ready) {
            const std::wstring name = wide(id);
            const fs::path folder = P.unpacked / name;
            if (swml_platform::ini_read(P.ini.wstring(), L"mods", name, L"").empty()) {
                const int on = swml_platform::ini_read_int((folder / L"mod.ini").wstring(), L"mod", L"default_enabled", 1);
                const std::wstring value = on ? L"1" : L"0";
                swml_platform::ini_write(P.ini.wstring(), L"mods", name, &value);
                swml_platform::ini_flush(P.ini.wstring());
                report += name + L": listed in swml.ini, " + (on ? L"on" : L"off") + L"\n";
            }
            const fs::path defaults = folder / L"settings.default.ini", config = P.config / (name + L".ini");
            if (fs::is_regular_file(defaults)) {
                const std::string base = read_text(defaults);
                if (!fs::exists(config)) {
                    const std::string title = narrow(swml_manifest::read((folder / L"mod.ini").wstring(), L"mod", L"name", name.c_str()));
                    swml_platform::write_bytes_atomic(config, "; " + title + " settings for this server. Edit, then restart the server.\r\n"
                                                              "; Delete this file to get the defaults back.\r\n\r\n" + base);
                    report += L"config\\" + name + L".ini: created\n";
                } else {
                    std::vector<std::string> added;
                    const std::string current = read_text(config), merged = merge_settings(base, current, added);
                    if (merged != current) {
                        swml_platform::write_bytes_atomic(config, merged);
                        report += L"config\\" + name + L".ini: " + std::to_wstring(added.size()) + L" new setting" +
                                  (added.size() == 1 ? L"" : L"s") + L" added (" + list_names(added) + L")\n";
                    }
                }
            }
            const std::string data = narrow(swml_manifest::read((folder / L"mod.ini").wstring(), L"mod", L"game_data"));
            if (!data.empty() && mod_on(P, id, folder)) {
                game_data.push_back((folder / wide(data)).lexically_normal().wstring());
                data_ids.push_back(id);
            }
        }
        if (!server_config.empty()) {
            const fs::path xml_path = server_config;
            if (fs::is_regular_file(xml_path)) {
                const std::string xml = read_text(xml_path);
                const std::string next = set_server_mods(xml, P.unpacked.wstring() + L"\\", game_data);
                if (next != xml) {
                    fs::path backup = xml_path;
                    backup += L".swml-backup";
                    fs::copy_file(xml_path, backup, fs::copy_options::overwrite_existing);
                    swml_platform::write_bytes_atomic(xml_path, next);
                    report += L"server_config.xml: <mods> lists " + (data_ids.empty() ? std::wstring(L"no SWML game data") : L"the game data of " + list_names(data_ids)) +
                              L" (previous file: " + backup.filename().wstring() + L")\n";
                }
            } else if (!game_data.empty()) {
                report += L"server_config.xml not found yet (the server writes it on its first start): the game data of " +
                          list_names(data_ids) + L" loads from the next start\n";
            }
        }
    } catch (const std::exception& e) {
        report += L"sync stopped: " + wide(e.what()) + L"\n";
        ++failed;
    }
    append_log(P, report);
    return failed ? 1 : 0;
}

// --- list, enable, disable, doctor ---------------------------------------------------------------------------
namespace {
// logs\server*\ folders: one per server instance that ran from this folder.
std::vector<fs::path> instances(const Paths& P)
{
    std::vector<fs::path> out;
    std::error_code error;
    for (fs::directory_iterator it(P.logs, error), end; !error && it != end; it.increment(error))
        if (it->is_directory() && it->path().filename().wstring().starts_with(L"server")) out.push_back(it->path());
    std::sort(out.begin(), out.end());
    return out;
}
// The server holding logs\<instance>\instance.lock open is running (the core keeps it open for its lifetime).
bool instance_running(const fs::path& instance)
{
    HANDLE lock = CreateFileW((instance / L"instance.lock").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock != INVALID_HANDLE_VALUE) { CloseHandle(lock); return false; }
    return GetLastError() == ERROR_SHARING_VIOLATION;
}
Paths existing(const std::wstring& root_dir)
{
    const Paths P = paths(absolute(root_dir));
    if (!fs::is_regular_file(P.ini)) throw std::runtime_error("no swml.ini in " + narrow(P.root.wstring()) + "; run the setup first");
    return P;
}
} // namespace

int list(const std::wstring& root_dir, std::wstring& report)
{
    try {
        const Paths P = existing(root_dir);
        const std::wstring ini = P.ini.wstring();
        report += L"SWML " + std::wstring(swml_platform::ini_read_int(ini, L"swml", L"enabled", 1) == 1 ? L"on" : L"off") +
                  L", auto_update " + (swml_platform::ini_read_int(ini, L"swml", L"auto_update", 1) == 1 ? L"on" : L"off") + L" (" + ini + L")\n";
        const Value record = read_record(P);
        std::map<std::string, std::wstring> package_of;
        if (const Value* sources = record.find("sources"); sources && sources->is_object())
            for (const auto& [file, value] : sources->object()) package_of[value.text("id")] = wide(file);
        const auto runs = instances(P);
        std::error_code error;
        int count = 0;
        for (fs::directory_iterator it(P.unpacked, error), end; !error && it != end; it.increment(error)) {
            if (!it->is_directory()) continue;
            const std::string id = narrow(it->path().filename().wstring());
            const std::wstring manifest = (it->path() / L"mod.ini").wstring();
            const std::wstring version = swml_manifest::read(manifest, L"mod", L"version");
            ++count;
            report += L"  " + wide(id) + L" " + version + L": " + (mod_on(P, id, it->path()) ? L"on" : L"off") + L", " +
                      role_text(swml_manifest::server_role(manifest));
            if (package_of.count(id)) report += L", mods\\" + package_of[id];
            if (fs::is_regular_file(P.config / (wide(id) + L".ini"))) report += L", config\\" + wide(id) + L".ini";
            report += L"\n";
            for (const fs::path& run : runs) {
                const std::wstring status = (run / L"status" / (wide(id) + L".ini")).wstring();
                const std::wstring text = swml_platform::ini_read(status, L"status", L"text", L"");
                if (!text.empty())
                    report += L"      " + run.filename().wstring() + L": " + text + L" (" +
                              swml_platform::ini_read(status, L"status", L"time", L"") + L")\n";
            }
        }
        if (!count) report += L"  no mods yet: put mod zips into " + P.mods.wstring() + L" and start the server\n";
        for (const fs::path& run : runs)
            report += L"instance " + run.filename().wstring() + L": " + (instance_running(run) ? L"running" : L"stopped") + L"\n";
        return 0;
    } catch (const std::exception& e) {
        report += L"list failed: " + wide(e.what()) + L"\n";
        return 1;
    }
}

int set_enabled(const std::wstring& root_dir, const std::wstring& id, bool on, std::wstring& report)
{
    try {
        const Paths P = existing(root_dir);
        if (!swml_manifest::valid_id(narrow(id))) throw std::runtime_error("not a mod id: " + narrow(id));
        const std::wstring value = on ? L"1" : L"0";
        if (!swml_platform::ini_write(P.ini.wstring(), L"mods", id, &value)) throw std::runtime_error("could not write swml.ini");
        swml_platform::ini_flush(P.ini.wstring());
        report += id + (on ? L" on" : L" off") + L"; applies when the server starts next\n";
        if (!fs::is_directory(P.unpacked / id)) report += L"  (no mod " + id + L" is unpacked yet: is its zip in mods\\?)\n";
        return 0;
    } catch (const std::exception& e) {
        report += wide(e.what()) + L"\n";
        return 1;
    }
}

int doctor(const std::wstring& root_dir, std::wstring& report)
{
    try {
        const Paths P = existing(root_dir);
        const fs::path server = P.root.parent_path();
        int bad = 0;
        auto line = [&](bool ok, const std::wstring& text) {
            report += (ok ? L"  ok    " : L"  FAIL  ") + text + L"\n";
            bad += !ok;
        };
        line(fs::is_regular_file(server / L"server64.exe"), L"server64.exe in " + server.wstring() +
                                                                L" (or this folder is a +server_dir's own swml folder)");
        const fs::path proxy = server / L"opengl32.dll";
        if (fs::is_regular_file(server / L"server64.exe"))
            line(fs::is_regular_file(proxy) && swml_bootstrap::exported(proxy.wstring(), kWrapperExport),
                 L"SWML's opengl32.dll next to server64.exe starts this folder (run the setup again if not)");
        const fs::path core = P.runtime / L"swml_core.dll";
        line(fs::is_regular_file(core) && swml_bootstrap::exported(core.wstring(), kCoreExport), L"runtime\\swml_core.dll can run in a server");
        line(fs::is_regular_file(P.root / L"dedicated_setup.exe"), L"dedicated_setup.exe in the swml folder (the server runs it at start-up)");
        line(swml_platform::ini_read_int(P.ini.wstring(), L"swml", L"enabled", 1) == 1, L"swml.ini [swml] enabled=1");
        std::vector<swml_dependencies::Mod> mods;
        std::error_code error;
        for (fs::directory_iterator it(P.unpacked, error), end; !error && it != end; it.increment(error))
            if (it->is_directory() && fs::is_regular_file(it->path() / L"mod.ini")) {
                auto described = swml_manifest::inspect(it->path().wstring(), it->path().filename().wstring(), P.ini.wstring());
                if (swml_manifest::server_role((it->path() / L"mod.ini").wstring()) == swml_manifest::ServerRole::off) described.enabled = false;
                mods.push_back(std::move(described));
            }
        auto plan = swml_dependencies::plan(mods);
        for (const auto& mod : mods) {
            if (!mod.enabled) continue;
            const auto blocked = plan.blocked.find(mod.id);
            line(blocked == plan.blocked.end() && mod.problem.empty(),
                 wide(mod.id) + L" " + wide(mod.version) +
                     (blocked != plan.blocked.end() ? L": " + wide(blocked->second) : mod.problem.empty() ? L"" : L": " + wide(mod.problem)));
        }
        report += bad ? L"problems found\n" : L"everything looks right\n";
        return bad ? 1 : 0;
    } catch (const std::exception& e) {
        report += L"doctor failed: " + wide(e.what()) + L"\n";
        return 1;
    }
}

std::vector<std::wstring> find_servers()
{
    std::vector<fs::path> libraries;
    try {
        for (const auto& root : swml_steam_install::roots()) {
            swml_steam_install::add(libraries, root);
            for (const auto& file : {root / "steamapps/libraryfolders.vdf", root / "config/libraryfolders.vdf"}) {
                const auto document = swml_steam_install::read(file);
                const auto* folder = swml_steam_install::find(document, "libraryfolders");
                if (!folder || !folder->object) continue;
                for (const auto& entry : folder->children) {
                    const auto* path = entry.object ? swml_steam_install::find(entry.children, "path") : &entry;
                    if (path && !path->object && path->value.find('\0') == std::string::npos)
                        swml_steam_install::add(libraries, swml_steam_install::utf8_path(path->value));
                }
            }
        }
    } catch (...) {
    }
    std::vector<std::wstring> out;
    for (const auto& library : libraries) {
        std::error_code error;
        for (fs::directory_iterator it(library / "steamapps" / "common", error), end; !error && it != end; it.increment(error))
            if (it->is_directory() && fs::is_regular_file(it->path() / L"server64.exe")) {
                std::error_code real; // Steam library paths come lowercased; show the folder as it is on disk
                fs::path shown = fs::canonical(it->path(), real);
                const std::wstring dir = (real ? it->path() : shown).lexically_normal().wstring();
                if (std::find_if(out.begin(), out.end(), [&](const std::wstring& o) { return !_wcsicmp(o.c_str(), dir.c_str()); }) == out.end())
                    out.push_back(dir);
            }
    }
    return out;
}

} // namespace swml_dedicated
