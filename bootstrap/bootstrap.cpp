// Explicit local mod bootstrap. No remote process access, executable file changes,
// security configuration changes, or automatic core loading on direct client launches.
// Dedicated server (server64.exe): only with its opt-in (server_start.h), the proxy points one import slot of the
// running executable at its own start function, in memory, and puts it back on the first call.
#include "contract.h"
#include "exports.h"
#include "server_start.h"
#include "../core/server_instance.h"
#include <atomic>
#include <cstdio>
#include <string>
#include <iterator>

extern "C" void* swml_gl_slots[];
namespace {
HMODULE self_module=nullptr,system_gl=nullptr;
INIT_ONCE forwarding_once=INIT_ONCE_STATIC_INIT,start_once=INIT_ONCE_STATIC_INIT;
void log_line(const std::wstring& root,const wchar_t* text){
    OutputDebugStringW(text);if(root.empty())return;
    auto directory=root+L"\\logs";CreateDirectoryW(directory.c_str(),nullptr);FILE* file=nullptr;
    if(_wfopen_s(&file,(directory+L"\\bootstrap.log").c_str(),L"a, ccs=UTF-8")||!file)return;
    SYSTEMTIME t;GetLocalTime(&t);fwprintf(file,L"%02u:%02u:%02u [%lu] %ls\n",t.wHour,t.wMinute,t.wSecond,GetCurrentProcessId(),text);fclose(file);
}
BOOL CALLBACK forwarding(PINIT_ONCE,void*,void**){
    wchar_t path[32768]{};UINT n=GetSystemDirectoryW(path,32768);if(!n||n>=32740)return FALSE;
    wcscat_s(path,L"\\opengl32.dll");system_gl=LoadLibraryExW(path,nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!system_gl||system_gl==self_module)return FALSE;
    for(size_t i=0;i<std::size(kGlExports);++i){auto proc=GetProcAddress(system_gl,kGlExports[i]);if(!proc)return FALSE;InterlockedExchangePointer(&swml_gl_slots[i],reinterpret_cast<void*>(proc));}
    return TRUE;
}
BOOL start_impl(){
    const auto root=swml_bootstrap::environment(L"SWML_ROOT");
    if(swml_bootstrap::environment(L"SWML_MODE")!=L"1"||swml_bootstrap::environment(L"SWML_OFF")==L"1") {log_line(root,L"mods disabled; forwarding OpenGL only");return TRUE;}
    wchar_t exe[32768]{};GetModuleFileNameW(nullptr,exe,32768);const wchar_t* name=wcsrchr(exe,L'\\');name=name?name+1:exe;
    if(_wcsicmp(name,L"stormworks64.exe")){log_line(root,L"unsupported executable; core not loaded");return TRUE;}
    if(root.empty()||!std::filesystem::path(root).is_absolute()){log_line(root,L"missing absolute SWML_ROOT; core not loaded");return TRUE;}
    const auto core_path=root+L"\\swml_core.dll";
    if(!swml_bootstrap::exported(core_path,"swml_bootstrap_start_v1")){log_line(root,L"incompatible core; explicit-start export missing; core not loaded");return TRUE;}
    HMODULE core=LoadLibraryExW(core_path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!core){log_line(root,L"core load failed; see Windows error/debug output");return TRUE;}
    using Start=BOOL(WINAPI*)(uint32_t);auto begin=reinterpret_cast<Start>(GetProcAddress(core,"swml_bootstrap_start_v1"));
    if(!begin||!begin(1)){log_line(root,L"core initialization request failed");return TRUE;}
    // Core stays loaded for process lifetime: hooks/workers cannot be safely unloaded.
    log_line(root,L"core startup requested after successful wglMakeCurrent");return TRUE;
}
BOOL CALLBACK start(PINIT_ONCE,void*,void**){try{return start_impl();}catch(...){OutputDebugStringW(L"SWML bootstrap: startup failed; core left disabled");return TRUE;}}

// --- dedicated server --------------------------------------------------------------------------------------------
// steam_api64!SteamInternal_GameServer_Init (steam_api's signature).
using GameServerInit=bool(__cdecl*)(uint32_t,uint16_t,uint16_t,uint16_t,int,const char*);
GameServerInit server_steam_init=nullptr;
void** server_slot=nullptr;
volatile LONG server_armed=0;
std::wstring server_root,server_source;
constexpr uint32_t kServerKind=2; // swml_bootstrap_start_v2 kind: dedicated server, start synchronously
void server_start_core(){
    const auto& root=server_root;
    log_line(root,(L"dedicated server: SWML enabled by "+server_source+L"; starting the core before Steam").c_str());
    const auto core_path=swml_server_start::core_path(root);
    if(GetFileAttributesW(core_path.c_str())==INVALID_FILE_ATTRIBUTES){log_line(root,L"dedicated server: no swml_core.dll in the swml folder (run dedicated_setup.exe); server runs without SWML");return;}
    if(!swml_bootstrap::exported(core_path,"swml_bootstrap_start_v2")){log_line(root,L"dedicated server: this core can't run in a dedicated server (no swml_bootstrap_start_v2); server runs without SWML");return;}
    HMODULE core=LoadLibraryExW(core_path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!core){log_line(root,L"dedicated server: core load failed; server runs without SWML");return;}
    using Start=BOOL(WINAPI*)(uint32_t,uint32_t);auto begin=reinterpret_cast<Start>(GetProcAddress(core,"swml_bootstrap_start_v2"));
    // Core stays loaded for process lifetime: hooks/workers cannot be safely unloaded.
    if(!begin||!begin(kServerKind,0)){log_line(root,L"dedicated server: core start-up failed (see logs\\swml.log); Steam starts as usual");return;}
    log_line(root,L"dedicated server: core started; handing over to Steam");
}
bool __cdecl server_game_server_init(uint32_t ip,uint16_t steam_port,uint16_t game_port,uint16_t query_port,int mode,const char* version){
    const auto original=server_steam_init;
    if(InterlockedExchange(&server_armed,0)){
        // Put the slot back first: nothing of the game's goes through this function again, whatever the core does.
        if(!swml_server_start::write_slot(server_slot,reinterpret_cast<void*>(original)))log_line(server_root,L"dedicated server: could not restore the Steam import slot");
        try{server_start_core();}catch(...){log_line(server_root,L"dedicated server: start-up failed; Steam starts as usual");}
    }
    return original(ip,steam_port,game_port,query_port,mode,version);
}
// DllMain, under the loader lock: no library loads here; only reads the opt-in and swaps one pointer.
void server_arm(){
    wchar_t exe[32768]{};if(!GetModuleFileNameW(nullptr,exe,32768)||!swml_server_start::is_server_exe(exe))return;
    std::wstring dir=exe;dir.resize(dir.find_last_of(L'\\'));
    const auto choice=swml_server_start::opt_in(dir,swml_server_instance::server_dir_argument(swml_server_instance::split_command_line(GetCommandLineW())));
    if(!choice.enabled){if(!choice.source.empty())OutputDebugStringW((L"SWML bootstrap: dedicated server not enabled ("+choice.source+L")").c_str());return;}
    server_root=choice.root;server_source=choice.source;
    HMODULE steam=GetModuleHandleW(L"steam_api64.dll");
    void* target=steam?reinterpret_cast<void*>(GetProcAddress(steam,"SteamInternal_GameServer_Init")):nullptr;
    void** slot=swml_server_start::import_slot(GetModuleHandleW(nullptr),"steam_api64.dll","SteamInternal_GameServer_Init");
    // The slot must already hold Steam's function (imports bound); otherwise the loader would overwrite us later.
    if(!target||!slot||*slot!=target){log_line(server_root,L"dedicated server: steam_api64 SteamInternal_GameServer_Init import not found or not bound; server runs without SWML");return;}
    server_steam_init=reinterpret_cast<GameServerInit>(target);server_slot=slot;
    InterlockedExchange(&server_armed,1);
    if(!swml_server_start::write_slot(slot,reinterpret_cast<void*>(&server_game_server_init))){
        InterlockedExchange(&server_armed,0);log_line(server_root,L"dedicated server: could not write the Steam import slot; server runs without SWML");
    }
}
}
extern "C" void* swml_resolve_gl(unsigned index){
    const DWORD error=GetLastError();
    if(index>=std::size(kGlExports)||!InitOnceExecuteOnce(&forwarding_once,forwarding,nullptr,nullptr)){
        OutputDebugStringW(L"SWML bootstrap: cannot forward the real system OpenGL library");
        RaiseFailFastException(nullptr,nullptr,0);return nullptr;
    }
    void* result=swml_gl_slots[index];SetLastError(error);return result;
}
extern "C" BOOL WINAPI swml_wglMakeCurrent(HDC dc,HGLRC context){
    using MakeCurrent=BOOL(WINAPI*)(HDC,HGLRC);auto original=reinterpret_cast<MakeCurrent>(swml_resolve_gl(kMakeCurrent));
    BOOL ok=original(dc,context);const DWORD error=GetLastError();
    if(ok&&context){try{InitOnceExecuteOnce(&start_once,start,nullptr,nullptr);}catch(...){OutputDebugStringW(L"SWML bootstrap initialization failed; game continues without mods");}}
    SetLastError(error);return ok;
}
// 2: also starts the core in a dedicated server (server64.exe) through swml_bootstrap_start_v2.
extern "C" unsigned WINAPI swml_bootstrap_version(){return 2;}
// Present only in wrappers that can start a dedicated server from its swml folder (server_start.h):
// dedicated_setup.exe reads it from the file.
extern "C" unsigned WINAPI swml_bootstrap_server_v2(){return 2;}
BOOL WINAPI DllMain(HMODULE module,DWORD reason,void*){
    if(reason==DLL_PROCESS_ATTACH){
        self_module=module;
        try{server_arm();}catch(...){OutputDebugStringW(L"SWML bootstrap: dedicated server start not armed");}
    }
    return TRUE;
}
