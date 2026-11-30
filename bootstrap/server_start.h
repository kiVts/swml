#pragma once
// Dedicated server start (server64.exe). A server has no OpenGL context, so the proxy starts the core from the
// server's own call to steam_api64!SteamInternal_GameServer_Init: in DllMain it points that one import slot of the
// executable at a function of its own (in memory, this process only, nothing on disk changes). The first call puts
// the slot back, starts the core synchronously and then calls Steam, so every hook is in before the server goes
// online. Only with an explicit opt-in (below).
#include <windows.h>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>

namespace swml_server_start {

struct OptIn {
    bool enabled = false;
    std::wstring root;   // absolute SWML folder of this server (swml.ini, mods\, config\, logs\, runtime\)
    std::wstring source; // what enabled it, for the log
};

inline std::wstring env(const wchar_t* name) {
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (!n || n > 32768) return {};
    std::wstring value(n, L'\0');
    DWORD got = GetEnvironmentVariableW(name, value.data(), n);
    if (!got || got >= n) return {};
    value.resize(got);
    return value;
}

// The core a server's SWML folder starts (dedicated_setup.exe puts it into runtime\). A folder without one is a flat
// SWML root (swml_core.dll, mods\, swml.ini at its top, as a SWML_SERVER_ROOT test rig lays it out): its swml_core.dll,
// which then runs that layout (no start-up sync).
inline std::wstring core_path(const std::wstring& root) {
    const std::wstring managed = root + L"\\runtime\\swml_core.dll", flat = root + L"\\swml_core.dll";
    if (GetFileAttributesW(managed.c_str()) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(flat.c_str()) != INVALID_FILE_ATTRIBUTES)
        return flat;
    return managed;
}

// SWML_OFF=1 always wins. SWML_SERVER_ROOT (an absolute SWML folder) enables it. Otherwise the server's swml folder:
// <+server_dir>\swml (one server's own mods and config, when that server has one), else <server64 folder>\swml (what
// dedicated_setup.exe installs). A folder counts when it holds swml.ini; [swml] enabled=0 there switches SWML off.
// No folder and no variable: a vanilla server, the proxy forwards OpenGL only. `server_dir` is the +server_dir
// argument (empty when there is none).
inline OptIn opt_in(const std::wstring& exe_dir, const std::wstring& server_dir = {}) {
    OptIn out;
    if (env(L"SWML_OFF") == L"1") { out.source = L"SWML_OFF=1"; return out; }
    namespace fs = std::filesystem;
    const auto from_env = env(L"SWML_SERVER_ROOT");
    if (!from_env.empty()) {
        out.source = L"SWML_SERVER_ROOT";
        if (fs::path(from_env).is_absolute()) { out.enabled = true; out.root = fs::path(from_env).lexically_normal().wstring(); }
        while (out.root.size() > 3 && (out.root.back() == L'\\' || out.root.back() == L'/')) out.root.pop_back();
        return out;
    }
    for (const std::wstring& base : {server_dir, exe_dir}) {
        if (base.empty()) continue;
        std::error_code error; // a relative +server_dir is relative to the working folder, as the server reads it
        const fs::path folder = fs::path(base).is_absolute() ? fs::path(base) : fs::absolute(base, error);
        if (error) continue;
        const std::wstring root = (folder / L"swml").lexically_normal().wstring();
        const std::wstring ini = root + L"\\swml.ini";
        if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        out.source = ini;
        if (GetPrivateProfileIntW(L"swml", L"enabled", 1, ini.c_str()) != 1) return out;
        out.enabled = true;
        out.root = root;
        return out;
    }
    return out;
}

// The executable's IAT slot for dll!name (by-name imports only), or null. Reads the mapped image's own import
// directory; every offset is checked against SizeOfImage.
inline void** import_slot(HMODULE module, const char* dll, const char* name) {
    if (!module) return nullptr;
    auto* base = reinterpret_cast<const uint8_t*>(module);
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return nullptr;
    const size_t image = nt->OptionalHeader.SizeOfImage;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    auto inside = [&](size_t rva, size_t bytes) { return rva < image && bytes <= image - rva; };
    if (!dir.VirtualAddress || !inside(dir.VirtualAddress, sizeof(IMAGE_IMPORT_DESCRIPTOR))) return nullptr;
    auto name_at = [&](size_t rva, const char* want) {
        const size_t n = std::strlen(want) + 1;
        return inside(rva, n) && _strnicmp(reinterpret_cast<const char*>(base + rva), want, n) == 0;
    };
    for (size_t at = dir.VirtualAddress; inside(at, sizeof(IMAGE_IMPORT_DESCRIPTOR)); at += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + at);
        if (!d->Name) break;
        if (!name_at(d->Name, dll)) continue;
        const size_t names = d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk;
        for (size_t i = 0;; ++i) {
            const size_t thunk = names + i * 8, slot = size_t(d->FirstThunk) + i * 8;
            if (!inside(thunk, 8) || !inside(slot, 8)) return nullptr;
            uint64_t entry = 0;
            std::memcpy(&entry, base + thunk, 8);
            if (!entry) break;
            if (entry & IMAGE_ORDINAL_FLAG64) continue;
            if (name_at(size_t(entry & 0x7fffffff) + 2, name))
                return reinterpret_cast<void**>(const_cast<uint8_t*>(base) + slot);
        }
    }
    return nullptr;
}

// Writes one pointer-sized slot that may be read-only; restores the page protection.
inline bool write_slot(void** slot, void* value) {
    DWORD old = 0;
    if (!slot || !VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(slot, value);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    return true;
}

inline bool is_server_exe(const wchar_t* path) {
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsicmp(name, L"server64.exe") == 0;
}

} // namespace swml_server_start
