// dedicated_setup.exe: SWML for a Stormworks dedicated server (dedicated.h). Console program.
//
// dedicated_setup.exe set up or update SWML for a server (asks which; from the release zip)
// dedicated_setup.exe install <folder> the same for the folder that holds server64.exe, without asking
// dedicated_setup.exe update [swml|mod ...] update SWML and the mod zips in mods\ from the SWML mod index
// dedicated_setup.exe list | doctor what's installed and how each server instance runs it / checks
// dedicated_setup.exe enable|disable <mod> switch a mod on or off (swml.ini [mods])
// dedicated_setup.exe sync what the server runs at start-up (unpack, config files, auto update)
// The commands after install work on the swml folder this copy is in, or on --server <folder> / --root <swml folder>.
#include "dedicated.h"
#include "loader_version.h"

#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;
bool g_prefix = false; // sync: lines go to the server's console, marked as SWML's

void out(const std::wstring& text)
{
    HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0, written = 0;
    std::wstring body;
    size_t begin = 0;
    for (size_t i = 0; i < text.size(); ++i)
        if (text[i] == L'\n') {
            body += (g_prefix ? L"SWML: " : L"") + text.substr(begin, i - begin) + L"\r\n";
            begin = i + 1;
        }
    if (begin < text.size()) body += (g_prefix ? L"SWML: " : L"") + text.substr(begin);
    if (handle && handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode)) {
        WriteConsoleW(handle, body.c_str(), DWORD(body.size()), &written, nullptr);
        return;
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, body.c_str(), int(body.size()), nullptr, 0, nullptr, nullptr);
    std::string bytes(size_t(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, body.c_str(), int(body.size()), bytes.data(), n, nullptr, nullptr);
    if (handle && handle != INVALID_HANDLE_VALUE) WriteFile(handle, bytes.data(), DWORD(bytes.size()), &written, nullptr);
}

std::wstring read_line()
{
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    std::wstring line;
    if (in && in != INVALID_HANDLE_VALUE && GetConsoleMode(in, &mode)) {
        wchar_t buffer[2048];
        DWORD got = 0;
        if (ReadConsoleW(in, buffer, 2047, &got, nullptr)) line.assign(buffer, got);
    } else {
        wchar_t buffer[2048];
        if (fgetws(buffer, 2048, stdin)) line = buffer;
    }
    while (!line.empty() && (line.back() == L'\n' || line.back() == L'\r' || line.back() == L' ')) line.pop_back();
    while (!line.empty() && line.front() == L' ') line.erase(line.begin());
    if (line.size() >= 2 && line.front() == L'"' && line.back() == L'"') line = line.substr(1, line.size() - 2); // dragged in
    return line;
}

// Started by double-click (this program owns its console window): wait before it closes.
void pause_if_own_console()
{
    DWORD processes[4];
    if (GetConsoleProcessList(processes, 4) == 1) {
        out(L"\nPress Enter to close.");
        read_line();
    }
}

fs::path self_folder()
{
    wchar_t path[32768]{};
    GetModuleFileNameW(nullptr, path, 32768);
    return fs::path(path).parent_path();
}

bool has_server(const fs::path& dir) { return !dir.empty() && fs::is_regular_file(dir / L"server64.exe"); }

int run_install(const std::wstring& server)
{
    std::wstring report;
    out(L"Setting up SWML for " + server + L"\n\n");
    const int code = swml_dedicated::install(server, self_folder().wstring(), report);
    out(report);
    return code;
}

int interactive()
{
    out(L"SWML " SWML_LOADER_VERSION L" - dedicated server setup\n\n");
    if (!fs::is_regular_file(self_folder() / L"swml_core.dll")) {
        out(L"This copy manages an installed server (try: dedicated_setup.exe list). To install or update SWML, run the\n"
            L"dedicated_setup.exe in the release zip's dedicated_server folder.\n");
        return 1;
    }
    std::vector<std::wstring> servers;
    for (fs::path at = self_folder(); !at.empty() && at.has_relative_path(); at = at.parent_path())
        if (has_server(at)) { servers.push_back(at.wstring()); break; } // the zip extracted inside a server folder
    for (const auto& found : swml_dedicated::find_servers())
        if (std::find_if(servers.begin(), servers.end(), [&](const std::wstring& s) { return !_wcsicmp(s.c_str(), found.c_str()); }) ==
            servers.end())
            servers.push_back(found);
    if (!servers.empty()) {
        out(L"Stormworks servers found on this PC:\n");
        for (size_t i = 0; i < servers.size(); ++i)
            out(L"  " + std::to_wstring(i + 1) + L") " + servers[i] +
                (swml_dedicated::installed(servers[i]) ? L"   (SWML installed: update it)" : L"") + L"\n");
        out(L"\nType a number, or the folder that holds server64.exe (or drag it in). Enter alone quits.\n> ");
    } else {
        out(L"No Stormworks server found in the Steam libraries. Type the folder that holds server64.exe\n"
            L"(or drag it in). Enter alone quits.\n> ");
    }
    for (;;) {
        const std::wstring answer = read_line();
        if (answer.empty()) return 1;
        std::wstring chosen;
        if (answer.find_first_not_of(L"0123456789") == std::wstring::npos) {
            const size_t n = std::stoul(answer);
            if (n >= 1 && n <= servers.size()) chosen = servers[n - 1];
        } else {
            fs::path dir = answer;
            if (fs::is_regular_file(dir) && !_wcsicmp(dir.filename().c_str(), L"server64.exe")) dir = dir.parent_path();
            if (has_server(dir)) chosen = fs::absolute(dir).lexically_normal().wstring();
        }
        if (!chosen.empty()) {
            out(L"\n");
            return run_install(chosen);
        }
        out(L"That isn't a folder with server64.exe in it. Try again (Enter alone quits):\n> ");
    }
}

std::wstring option(std::vector<std::wstring>& args, const wchar_t* name)
{
    for (size_t i = 0; i + 1 < args.size(); ++i)
        if (!_wcsicmp(args[i].c_str(), name)) {
            std::wstring value = args[i + 1];
            args.erase(args.begin() + std::ptrdiff_t(i), args.begin() + std::ptrdiff_t(i) + 2);
            return value;
        }
    return {};
}

void usage()
{
    out(L"SWML " SWML_LOADER_VERSION L" dedicated server setup\n"
        L"  dedicated_setup.exe                       set up or update SWML for a server (asks which)\n"
        L"  dedicated_setup.exe install <folder>      the same for the folder that holds server64.exe\n"
        L"  dedicated_setup.exe update [swml|mod ...] update SWML and the mod zips in mods\\ from the SWML mod index\n"
        L"  dedicated_setup.exe list                  mods, their state and each server instance\n"
        L"  dedicated_setup.exe enable|disable <mod>  switch a mod on or off\n"
        L"  dedicated_setup.exe doctor                check the installation\n"
        L"Commands after install use the swml folder this copy is in, or --server <server folder> / --root <swml folder>.\n"
        L"Changes apply when the server starts next.\n");
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    std::vector<std::wstring> args(argv + 1, argv + argc);
    if (args.empty()) {
        const int code = interactive();
        pause_if_own_console();
        return code;
    }
    const std::wstring command = args[0];
    args.erase(args.begin());
    if (command == L"help" || command == L"--help" || command == L"/?") { usage(); return 0; }
    // A folder dropped onto the exe: install there.
    if (has_server(command) || (fs::is_regular_file(command) && !_wcsicmp(fs::path(command).filename().c_str(), L"server64.exe"))) {
        const fs::path dir = fs::is_regular_file(command) ? fs::path(command).parent_path() : fs::path(command);
        const int code = run_install(fs::absolute(dir).lexically_normal().wstring());
        pause_if_own_console();
        return code;
    }
    if (command == L"install") {
        if (args.empty()) {
            const int code = interactive();
            pause_if_own_console();
            return code;
        }
        return run_install(args[0]);
    }
    std::wstring root = option(args, L"--root");
    const std::wstring server = option(args, L"--server");
    if (root.empty() && !server.empty()) root = swml_dedicated::root_of(server);
    if (root.empty()) {
        if (!fs::is_regular_file(self_folder() / L"swml.ini")) {
            out(L"Run this from a server's swml folder (where the setup put dedicated_setup.exe), or pass --server <folder>.\n");
            return 2;
        }
        root = self_folder().wstring();
    }
    std::wstring report;
    int code = 2;
    if (command == L"sync") {
        g_prefix = true;
        const std::wstring config = option(args, L"--server-config");
        code = swml_dedicated::sync(root, config, swml_dedicated::internet(), report);
    } else if (command == L"update") {
        code = swml_dedicated::update(root, args, swml_dedicated::internet(), report);
        if (code == 0) report += L"Applies when the server starts next.\n";
    } else if (command == L"list" && args.empty()) {
        code = swml_dedicated::list(root, report);
    } else if (command == L"doctor" && args.empty()) {
        code = swml_dedicated::doctor(root, report);
    } else if ((command == L"enable" || command == L"disable") && args.size() == 1) {
        code = swml_dedicated::set_enabled(root, args[0], command == L"enable", report);
    } else {
        usage();
        return 2;
    }
    out(report);
    return code;
}
