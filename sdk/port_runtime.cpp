// Signature and field-anchor resolution (port_runtime.h) of this binary's port data, with port_resolve.h.
#include "port_runtime.h"
#include "port_resolve.h"

#include "port_fields.h"
#include "port_sigs.h"

#include <windows.h>
#include <algorithm>
#include <cstring>
#include <iterator>
#include <unordered_map>

static_assert(kSigBuild == kPortToBuild, "port_sigs.h and port_table.h are from different builds");

std::vector<PortRange> port_resolve_signatures(uintptr_t base, bool native)
{
    std::vector<int64_t> live = port_resolve::find_functions(base, port_resolve::functions_by_length(base), kSigFuncs, kSigSpans);
    return native ? port_resolve::ranges(base, live, std::begin(kSigNative), std::end(kSigNative), kSigWindows, kSigWindowBytes)
                  : port_resolve::ranges(base, live, std::begin(kSigRanges), std::end(kSigRanges), kSigWindows, kSigWindowBytes);
}

uintptr_t port_pristine_image(uintptr_t game_base)
{
    wchar_t path[MAX_PATH];
    if (!game_base || !GetModuleFileNameW(reinterpret_cast<HMODULE>(game_base), path, MAX_PATH)) return 0;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return 0;
    HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY | SEC_IMAGE_NO_EXECUTE, 0, 0, nullptr);
    CloseHandle(f);
    if (!m) return 0;
    void* v = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(m);
    return reinterpret_cast<uintptr_t>(v);
}

std::vector<PortField> port_fields_compiled() { return port_resolve::fields_compiled(kFieldOwners, kFieldAnchors); }

std::vector<PortField> port_resolve_fields(uintptr_t base)
{
    return port_resolve::fields(base, kFieldOwners, kFieldFuncs, kFieldSpans, kFieldSites, kFieldAnchors);
}

PortFieldLookup port_field_lookup(const std::vector<PortField>& fields, const char* owner, uint32_t original, uint32_t* out)
{
    const PortField* below = nullptr;
    const PortField* above = nullptr;
    for (const PortField& f : fields) {
        if (strncmp(f.owner, owner, sizeof(f.owner)) != 0) continue;
        if (f.original == original) {
            if (f.value == kPortFieldUnresolved) return PortFieldLookup::unresolved;
            *out = f.value;
            return PortFieldLookup::found;
        }
        if (f.original < original && (!below || f.original > below->original)) below = &f;
        if (f.original > original && (!above || f.original < above->original)) above = &f;
    }
    if (!below || !above) return PortFieldLookup::not_covered;
    if (below->value == kPortFieldUnresolved || above->value == kPortFieldUnresolved) return PortFieldLookup::unresolved;
    int64_t d_below = int64_t(below->value) - below->original, d_above = int64_t(above->value) - above->original;
    if (d_below != d_above) return PortFieldLookup::unresolved; // something was inserted or removed in between
    *out = static_cast<uint32_t>(original + d_below);
    return PortFieldLookup::found;
}

PortFieldLookup port_field_lookup_layered(const std::vector<PortField>& core, const std::vector<PortField>& own,
                                          const char* owner, uint32_t original, uint32_t* out)
{
    const PortFieldLookup r = port_field_lookup(core, owner, original, out);
    if (r == PortFieldLookup::found) return r;
    if (r == PortFieldLookup::not_covered) return port_field_lookup(own, owner, original, out);
    for (const PortField& f : core) // the core anchors this very offset and can't trust it: that verdict stands
        if (f.original == original && strncmp(f.owner, owner, sizeof(f.owner)) == 0) return r;
    for (const PortField& f : own) // the core's bracket is untrusted: only this data's own anchor of exactly this offset
        if (f.original == original && f.value != kPortFieldUnresolved && strncmp(f.owner, owner, sizeof(f.owner)) == 0) {
            *out = f.value;
            return PortFieldLookup::found;
        }
    return r;
}

PortDataInfo port_data_info() { return {kPortFromBuild, kPortToBuild, kPortToSize, kSigBuild, kFieldBuild}; }
