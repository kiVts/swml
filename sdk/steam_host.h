#pragma once
// steam_api64.dll exports for this process's own Steam context. The game client initialises Steam as a user
// (SteamAPI_Init); the dedicated server (server64.exe) only as a game server (SteamGameServer_Init), so the user
// accessors find no interfaces there and its peers talk through the game server's ones. ISteamNetworkingUtils is
// global (its accessor falls back to the game server's), so SteamAPI_SteamNetworkingUtils_SteamAPI_v004 serves both.
#include "game.h"

#include <windows.h>

// GetProcAddress(GetModuleHandleW(L"steam_api64.dll"), ...) of the ISteamNetworkingMessages accessor (v002): the object
// the game sends and receives its peer messages through. Prefer steam_networking_messages() below, which also gets
// the object when this accessor's cached answer is a stale null.
inline const char* steam_networking_messages_export()
{
    return dedicated_server() ? "SteamAPI_SteamGameServerNetworkingMessages_SteamAPI_v002"
                              : "SteamAPI_SteamNetworkingMessages_SteamAPI_v002";
}

// The export this process calls to shut Steam down (hook it to stop a thread of yours that calls Steam first). The
// dedicated server doesn't import one: its Steam lives until the process ends, and hooking this one is harmless.
inline const char* steam_shutdown_export()
{
    return dedicated_server() ? "SteamGameServer_Shutdown" : "SteamAPI_Shutdown";
}

inline bool steam_context_ready(HMODULE api)
{
    if (!api) return false;
    using Handle_t = int(__cdecl*)();
    const bool server = dedicated_server();
    auto pipe = reinterpret_cast<Handle_t>(
        GetProcAddress(api, server ? "SteamGameServer_GetHSteamPipe" : "SteamAPI_GetHSteamPipe"));
    auto user = reinterpret_cast<Handle_t>(
        GetProcAddress(api, server ? "SteamGameServer_GetHSteamUser" : "SteamAPI_GetHSteamUser"));
    return (!pipe || pipe() != 0) && (!user || user() != 0);
}

namespace steam_host_detail {
using Get_t = void*(__cdecl*)();
using Handle_t = int(__cdecl*)();
using Find_t = void*(__cdecl*)(int user, const char* version);

inline void* call_accessor(HMODULE api, const char* name)
{
    auto get = reinterpret_cast<Get_t>(GetProcAddress(api, name));
    return get ? get() : nullptr;
}

inline void* find(HMODULE api, bool server, int user, const char* version)
{
    auto fn = reinterpret_cast<Find_t>(GetProcAddress(
        api, server ? "SteamInternal_FindOrCreateGameServerInterface" : "SteamInternal_FindOrCreateUserInterface"));
    return fn ? fn(user, version) : nullptr;
}
} // namespace steam_host_detail

// The flat accessors (SteamAPI_Steam*_SteamAPI_v00N) keep their first answer, null included, until Steam is initialised
// again (SteamInternal_ContextInit compares a counter that Steam's init bumps before it creates the pipe and the user).
// One asked too early answers null for the whole session although the game's own Steam works. The two functions below
// ask the accessor first and, when it answers null with the context up, Steam's interface lookup itself
// (SteamInternal_FindOrCreate*Interface, which the accessors call once and which caches nothing): the same object
// the game uses. Null while the context isn't up (steam_context_ready).

// ISteamNetworkingMessages (v002) of this process's Steam context: the object the game's peer messages go through.
inline void* steam_networking_messages(HMODULE api)
{
    if (!steam_context_ready(api)) return nullptr;
    if (void* p = steam_host_detail::call_accessor(api, steam_networking_messages_export())) return p;
    const bool server = dedicated_server();
    auto user = reinterpret_cast<steam_host_detail::Handle_t>(
        GetProcAddress(api, server ? "SteamGameServer_GetHSteamUser" : "SteamAPI_GetHSteamUser"));
    const int u = user ? user() : 0;
    return u ? steam_host_detail::find(api, server, u, "SteamNetworkingMessages002") : nullptr;
}

// ISteamNetworkingUtils (v004): global, so asked for without a user, on the client's Steam first and then the game
// server's (as its accessor does; on a dedicated server the game server's first, where the user one only logs a miss).
inline void* steam_networking_utils(HMODULE api)
{
    if (!steam_context_ready(api)) return nullptr;
    if (void* p = steam_host_detail::call_accessor(api, "SteamAPI_SteamNetworkingUtils_SteamAPI_v004")) return p;
    const bool server = dedicated_server();
    if (void* p = steam_host_detail::find(api, server, 0, "SteamNetworkingUtils004")) return p;
    return steam_host_detail::find(api, !server, 0, "SteamNetworkingUtils004");
}
