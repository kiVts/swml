#pragma once
// Dedicated server instances. Several server64.exe processes can share one SWML root (its mods and settings); each
// writes its logs into a folder of its own, named after the server's +server_dir (the folder the game keeps that
// server's config and saves in). Pure functions, so they can be tested without a server.
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace swml_server_instance {

// Splits a command line the way the C runtime fills argv (as the server reads its arguments): spaces and tabs separate
// arguments, double quotes group, 2n backslashes before a quote become n backslashes and the quote groups, 2n+1
// become n backslashes and a literal quote, "" inside quotes is a literal quote. The first argument (the program)
// ends at the first space or tab outside quotes, without escapes.
inline std::vector<std::wstring> split_command_line(const std::wstring& line)
{
    std::vector<std::wstring> args;
    const size_t n = line.size();
    size_t i = 0;
    auto blank = [](wchar_t c) { return c == L' ' || c == L'\t'; };
    std::wstring program;
    for (bool quoted = false; i < n; ++i) {
        const wchar_t c = line[i];
        if (c == L'"') { quoted = !quoted; continue; }
        if (!quoted && blank(c)) break;
        program += c;
    }
    args.push_back(program);
    for (;;) {
        while (i < n && blank(line[i])) ++i;
        if (i >= n) break;
        std::wstring arg;
        bool quoted = false;
        while (i < n) {
            const wchar_t c = line[i];
            if (c == L'\\') {
                size_t slashes = 0;
                while (i < n && line[i] == L'\\') { ++slashes; ++i; }
                if (i < n && line[i] == L'"') {
                    arg.append(slashes / 2, L'\\');
                    if (slashes % 2) { arg += L'"'; ++i; }
                } else {
                    arg.append(slashes, L'\\');
                }
                continue;
            }
            if (c == L'"') {
                if (quoted && i + 1 < n && line[i + 1] == L'"') { arg += L'"'; i += 2; continue; }
                quoted = !quoted;
                ++i;
                continue;
            }
            if (!quoted && blank(c)) break;
            arg += c;
            ++i;
        }
        args.push_back(arg);
    }
    return args;
}

// The value after "+server_dir" as the server reads it: exact, case-sensitive match, any position, the last one
// wins. Empty when there is none.
inline std::wstring server_dir_argument(const std::vector<std::wstring>& args)
{
    std::wstring dir;
    for (size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == L"+server_dir") dir = args[i + 1];
    return dir;
}

// This instance's log folder name: "server" without +server_dir, else "server-" and the directory's last component
// reduced to ASCII letters, digits, '-', '_' and '.', at most 48 characters. Never a reserved or empty name.
inline std::wstring instance_name(const std::wstring& server_dir)
{
    std::wstring path = server_dir;
    auto trailing = [](wchar_t c) { return c == L'\\' || c == L'/' || c == L' ' || c == L'.' || c == L'"'; };
    while (!path.empty() && trailing(path.back())) path.pop_back();
    const size_t cut = path.find_last_of(L"\\/:");
    const std::wstring leaf = cut == std::wstring::npos ? path : path.substr(cut + 1);
    std::wstring safe;
    for (wchar_t c : leaf) {
        if (safe.size() >= 48) break;
        const bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'-' ||
                        c == L'_' || c == L'.';
        safe += ok ? c : L'_';
    }
    while (!safe.empty() && (safe.back() == L'.' || safe.back() == L'_')) safe.pop_back();
    while (!safe.empty() && (safe.front() == L'.' || safe.front() == L'_')) safe.erase(safe.begin());
    return safe.empty() ? L"server" : L"server-" + safe;
}

// server_config.xml as the server finds it: in +server_dir when given (as written, a relative one from the current
// folder), else in %APPDATA%\Stormworks\. Empty when neither is known.
inline std::wstring server_config_path(const std::wstring& server_dir, const std::wstring& appdata)
{
    if (!server_dir.empty()) {
        std::wstring dir = server_dir;
        if (dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
        return dir + L"server_config.xml";
    }
    if (appdata.empty()) return {};
    return appdata + (appdata.back() == L'\\' ? L"" : L"\\") + L"Stormworks\\server_config.xml";
}

// The max_players="N" attribute of server_config.xml, or 0 when it isn't there or isn't a plain positive number.
inline int max_players_attribute(const std::string& xml)
{
    static const std::string key = "max_players=\"";
    for (size_t at = xml.find(key); at != std::string::npos; at = xml.find(key, at + 1)) {
        if (at && xml[at - 1] != ' ' && xml[at - 1] != '\t' && xml[at - 1] != '\n' && xml[at - 1] != '\r') continue;
        long long value = 0;
        size_t i = at + key.size(), digits = 0;
        for (; i < xml.size() && xml[i] >= '0' && xml[i] <= '9' && digits < 7; ++i, ++digits) value = value * 10 + (xml[i] - '0');
        if (digits && i < xml.size() && xml[i] == '"' && value > 0) return int(value);
        return 0;
    }
    return 0;
}

// Whether server_config.xml sets a non-empty password="..." (players must enter it to join).
inline bool password_set(const std::string& xml)
{
    static const std::string key = "password=\"";
    for (size_t at = xml.find(key); at != std::string::npos; at = xml.find(key, at + 1)) {
        if (at && xml[at - 1] != ' ' && xml[at - 1] != '\t' && xml[at - 1] != '\n' && xml[at - 1] != '\r') continue;
        const size_t end = xml.find('"', at + key.size());
        return end != std::string::npos && end > at + key.size();
    }
    return false;
}

// The password="..." value of server_config.xml with the XML entities resolved; empty when there is none.
inline std::string password_value(const std::string& xml)
{
    static const std::string key = "password=\"";
    for (size_t at = xml.find(key); at != std::string::npos; at = xml.find(key, at + 1)) {
        if (at && xml[at - 1] != ' ' && xml[at - 1] != '\t' && xml[at - 1] != '\n' && xml[at - 1] != '\r') continue;
        const size_t end = xml.find('"', at + key.size());
        if (end == std::string::npos) return {};
        const std::string raw = xml.substr(at + key.size(), end - at - key.size());
        std::string out;
        static const std::pair<const char*, char> entities[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
        for (size_t i = 0; i < raw.size();) {
            bool matched = false;
            if (raw[i] == '&')
                for (const auto& [text, c] : entities)
                    if (raw.compare(i, strlen(text), text) == 0) { out += c; i += strlen(text); matched = true; break; }
            if (!matched) out += raw[i++];
        }
        return out;
    }
    return {};
}

// Two running servers can still end up with one name (no +server_dir and different +bind_ip, or two server folders
// with the same name): `try_claim(name)` takes the folder for this process and fails while another process holds it.
// The second gets "<name>-2" and so on, then one with its process id.
template <class TryClaim>
std::wstring claim_instance(const std::wstring& name, unsigned long pid, TryClaim try_claim)
{
    if (try_claim(name)) return name;
    for (int k = 2; k <= 9; ++k) {
        const std::wstring next = name + L"-" + std::to_wstring(k);
        if (try_claim(next)) return next;
    }
    const std::wstring own = name + L"-pid" + std::to_wstring(pid);
    try_claim(own);
    return own;
}

} // namespace swml_server_instance
