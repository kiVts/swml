#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <initializer_list>


namespace preserving_thunk {

constexpr uint32_t kFrame = 0xb0, kGprs = 0x20, kXmms = 0x50;
constexpr uint8_t kPrologSize = 4; // push rbp; mov rbp, rsp
constexpr size_t kUnwindAt = 0x100, kFunctionAt = 0x110, kBlock = 0x1000;

struct Emit {
    uint8_t* p;
    void b(std::initializer_list<uint8_t> v)
    {
        for (uint8_t x : v) *p++ = x;
    }
    void d32(uint32_t v)
    {
        memcpy(p, &v, 4);
        p += 4;
    }
    void d64(uint64_t v)
    {
        memcpy(p, &v, 8);
        p += 8;
    }
};

// Writes the thunk's code at `at`; returns its size (under kUnwindAt).
inline size_t write(uint8_t* at, const void* impl)
{
    const uint8_t rex[6] = {0x48, 0x48, 0x4C, 0x4C, 0x4C, 0x4C};
    const uint8_t modrm[6] = {0x4C, 0x54, 0x44, 0x4C, 0x54, 0x5C};
    Emit e{at};
    e.b({0x55});                   // push rbp
    e.b({0x48, 0x89, 0xE5});       // mov rbp, rsp
    e.b({0x48, 0x83, 0xE4, 0xF0}); // and rsp, -16
    e.b({0x48, 0x81, 0xEC});       // sub rsp, kFrame
    e.d32(kFrame);
    for (int r = 0; r < 6; r++) e.b({rex[r], 0x89, modrm[r], 0x24, uint8_t(kGprs + 8 * r)});
    for (int x = 0; x < 6; x++) { // movdqu [rsp+kXmms+16x], xmmx
        e.b({0xF3, 0x0F, 0x7F, uint8_t(0x84 | x << 3), 0x24});
        e.d32(kXmms + 16 * x);
    }
    e.b({0x48, 0xB8}); // mov rax, impl
    e.d64(reinterpret_cast<uint64_t>(impl));
    e.b({0xFF, 0xD0}); // call rax
    for (int x = 0; x < 6; x++) { // movdqu xmmx, [rsp+kXmms+16x]
        e.b({0xF3, 0x0F, 0x6F, uint8_t(0x84 | x << 3), 0x24});
        e.d32(kXmms + 16 * x);
    }
    for (int r = 0; r < 6; r++) e.b({rex[r], 0x8B, modrm[r], 0x24, uint8_t(kGprs + 8 * r)});
    e.b({0x48, 0x8D, 0x65, 0x00}); // lea rsp, [rbp]
    e.b({0x5D});                   // pop rbp
    e.b({0xC3});                   // ret
    return static_cast<size_t>(e.p - at);
}

// A block of its own (never freed): code, unwind data registered with RtlAddFunctionTable, read+execute. nullptr if
// the memory, protection or unwind registration fails.
inline void* build(const void* impl)
{
    auto* block = static_cast<uint8_t*>(VirtualAlloc(nullptr, kBlock, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!block) return nullptr;
    const size_t size = write(block, impl);
    const uint8_t unwind[8] = {
        0x01,        // version 1, no flags
        kPrologSize, // prolog size
        2,           // unwind codes
        0x05,        // frame register rbp, frame offset 0
        0x04, 0x03,  // offset 4: UWOP_SET_FPREG
        0x01, 0x50,  // offset 1: UWOP_PUSH_NONVOL rbp
    };
    memcpy(block + kUnwindAt, unwind, sizeof unwind);
    auto* function = reinterpret_cast<RUNTIME_FUNCTION*>(block + kFunctionAt);
    function->BeginAddress = 0;
    function->EndAddress = static_cast<DWORD>(size);
    function->UnwindData = static_cast<DWORD>(kUnwindAt);
    DWORD old = 0;
    if (size > kUnwindAt || !VirtualProtect(block, kBlock, PAGE_EXECUTE_READ, &old) ||
        !RtlAddFunctionTable(function, 1, reinterpret_cast<DWORD64>(block))) {
        VirtualFree(block, 0, MEM_RELEASE);
        return nullptr;
    }
    FlushInstructionCache(GetCurrentProcess(), block, size);
    return block;
}

} // namespace preserving_thunk
