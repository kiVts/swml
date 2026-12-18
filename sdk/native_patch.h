#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace swml4::patch {

struct Registers { // in stack order; rsp isn't included, handlers must not move the stack
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8, rdi, rsi, rbp, rdx, rcx, rbx, rax, flags;
};
using Handler = void (*)(Registers&);
struct XmmRegisters { // xmm0 to xmm5, four floats each. Changes stick.
    float xmm[6][4];
};
using XmmHandler = void (*)(Registers&, XmmRegisters&);

inline uint8_t* allocate_near(uintptr_t target, size_t size) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t step = si.dwAllocationGranularity;
    for (uintptr_t distance = step; distance < 0x70000000; distance += step)
        for (uintptr_t address : {target - distance, target + distance}) {
            address &= ~(step - 1);
            if (void* memory = VirtualAlloc(reinterpret_cast<void*>(address), size, MEM_COMMIT | MEM_RESERVE,
                                            PAGE_EXECUTE_READWRITE))
                return static_cast<uint8_t*>(memory);
        }
    return nullptr;
}

inline bool write_code(void* at, const void* bytes, size_t size) {
    DWORD old;
    if (!VirtualProtect(at, size, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, size);
    VirtualProtect(at, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, size);
    return true;
}

namespace unwind {

enum Reg : uint8_t { rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15 };
constexpr uint8_t kNoFrame = 0; // as a frame register: none (rax can't be one)

// Unwind codes, in the order Windows applies them: the prolog's last instruction first. `at` is the offset in the
// function entry right after the instruction a code describes; the code applies to every address from there on.
struct Codes {
    uint16_t slot[64] = {};
    uint8_t n = 0;
    bool ok = true;
    Codes& raw(uint16_t v) {
        if (n < 64) slot[n++] = v;
        else ok = false;
        return *this;
    }
    Codes& op(uint8_t at, uint8_t code, uint8_t info) { return raw(uint16_t(at | (code | info << 4) << 8)); }
    Codes& push(uint8_t at, Reg r) { return op(at, 0, r); } // UWOP_PUSH_NONVOL (any register: it is read back)
    Codes& alloc(uint8_t at, uint32_t bytes) {               // UWOP_ALLOC_SMALL / UWOP_ALLOC_LARGE
        if (bytes == 0 || bytes % 8) ok = false;
        else if (bytes <= 128) return op(at, 2, uint8_t(bytes / 8 - 1));
        else if (bytes / 8 <= 0xFFFF) return op(at, 1, 0).raw(uint16_t(bytes / 8));
        else op(at, 1, 1).raw(uint16_t(bytes)).raw(uint16_t(bytes >> 16));
        return *this;
    }
    Codes& frame(uint8_t at) { return op(at, 3, 0); }      // UWOP_SET_FPREG: rsp = frame register - frame offset
    Codes& save(uint8_t at, Reg r, uint32_t offset) {      // UWOP_SAVE_NONVOL: r at [establisher frame + offset]
        if (offset % 8 || offset / 8 > 0xFFFF) ok = false;
        return op(at, 4, r).raw(uint16_t(offset / 8));
    }
    Codes& machine_frame(uint8_t at) { return op(at, 10, 0); }
};

class Table {
public:
    // RVAs count from `base` (the block's start). Records are written in [data, end), which also holds up to `max`
    // function entries.
    Table(uint8_t* base, uint8_t* data, uint8_t* end, uint32_t max) : base_(base), at_(data), end_(end), max_(max) {
        fns_ = reinterpret_cast<RUNTIME_FUNCTION*>(take(sizeof(RUNTIME_FUNCTION) * max, 4));
    }

    // An UNWIND_INFO (version 1, no handler). frame: kNoFrame or the frame register, frame_offset in bytes (a multiple
    // of 16, at most 240). nullptr when it doesn't fit.
    const uint8_t* info(const Codes& c, uint8_t prolog_size = 0, uint8_t frame = kNoFrame, uint32_t frame_offset = 0) {
        if (!c.ok || frame_offset % 16 || frame_offset > 240) return fail();
        uint8_t* p = take(4 + 2 * ((c.n + 1) & ~1u), 4);
        if (!p) return nullptr;
        p[0] = 1, p[1] = prolog_size, p[2] = c.n, p[3] = uint8_t(frame | (frame_offset / 16) << 4);
        memcpy(p + 4, c.slot, 2 * c.n);
        return p;
    }

    // For code that runs in the frame of the game function at `game_pc`: nothing pushed, rsp and the frame register as
    // the game has them at game_pc. Its unwind data is the game function's own, as at game_pc (a copy of the function's
    // records, with no exception handler: they are reached through the game image's base). copied = the code is the
    // game's instructions from game_pc on, byte for byte (each then unwinds as the original instruction does);
    // otherwise game_pc must be past the function's prolog. Code without a function entry is taken for a leaf (its
    // return address at rsp). nullptr when it can't be described.
    const uint8_t* in_game_frame(uintptr_t game_pc, const void* code, bool copied) {
        DWORD64 image = 0;
        const RUNTIME_FUNCTION* fe = RtlLookupFunctionEntry(game_pc, &image, nullptr);
        if (!fe) return info(Codes{});
        if (fe->UnwindData & 1) fe = reinterpret_cast<const RUNTIME_FUNCTION*>(image + fe->UnwindData - 1);
        const uint8_t* ui = reinterpret_cast<const uint8_t*>(image + fe->UnwindData);
        const uint32_t off = uint32_t(game_pc - (image + fe->BeginAddress)), region = rva(code);
        if ((!copied && off < ui[1]) || region < 0x100 || region >= 0x80000000u) return fail();
        // Windows takes the establisher frame from the entry's own frame register (see RtlVirtualUnwind)
        uint8_t frame = ui[3];
        if ((frame & 15) && off < ui[1] && !(ui[0] >> 3 & UNW_FLAG_CHAININFO)) {
            for (uint8_t i = 0; i < ui[2]; i += code_slots(ui, i))
                if ((ui[5 + 2 * i] & 15) == 3) {
                    if (off < ui[4 + 2 * i]) frame = 0;
                    break;
                }
        }
        const uint32_t first = copy_chain(image, fe);
        if (!first) return fail();
        uint8_t* p = take(4 + sizeof(RUNTIME_FUNCTION), 4);
        if (!p) return nullptr;
        p[0] = 1 | UNW_FLAG_CHAININFO << 3, p[1] = 0, p[2] = 0, p[3] = (frame & 15) ? frame : 0;
        auto* chained = reinterpret_cast<RUNTIME_FUNCTION*>(p + 4);
        // the chained entry's begin only sets the prolog offset its codes are applied at: the original instruction's
        // offset when copied, past every code otherwise
        chained->BeginAddress = region - (copied ? (off < 255 ? off : 255) : 255);
        chained->EndAddress = chained->BeginAddress + 1;
        chained->UnwindData = first;
        return p;
    }

    // [begin, end) is described by `info`. Entries may be added in any order; they must not overlap.
    void add(const void* begin, const void* end, const uint8_t* info) {
        if (!info || !fns_ || n_ >= max_ || begin >= end) {
            ok_ = false;
            return;
        }
        fns_[n_++] = RUNTIME_FUNCTION{rva(begin), rva(end), rva(info)};
    }

    // Registers the entries (sorted). false when anything didn't fit or the registration failed: then nothing is
    // registered.
    bool commit() {
        if (!ok_ || !fns_ || !n_) return false;
        for (uint32_t i = 1; i < n_; i++)
            for (uint32_t j = i; j > 0 && fns_[j - 1].BeginAddress > fns_[j].BeginAddress; j--) {
                const RUNTIME_FUNCTION t = fns_[j];
                fns_[j] = fns_[j - 1];
                fns_[j - 1] = t;
            }
        for (uint32_t i = 1; i < n_; i++)
            if (fns_[i - 1].EndAddress > fns_[i].BeginAddress) return false;
        return RtlAddFunctionTable(fns_, n_, reinterpret_cast<DWORD64>(base_)) != FALSE;
    }

    bool ok() const { return ok_; }

private:
    uint8_t* base_;
    uint8_t* at_;
    uint8_t* end_;
    RUNTIME_FUNCTION* fns_ = nullptr;
    uint32_t n_ = 0, max_;
    bool ok_ = true;
    struct Copied {
        const uint8_t* from;
        uint32_t to;
    } copied_[8] = {};
    uint32_t ncopied_ = 0;

    uint8_t* fail() {
        ok_ = false;
        return nullptr;
    }
    uint8_t* take(size_t size, size_t align) {
        uint8_t* p = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(at_) + align - 1) & ~(uintptr_t(align) - 1));
        if (p + size > end_) return fail();
        memset(p, 0, size);
        at_ = p + size;
        return p;
    }
    DWORD rva(const void* p) const { return DWORD(reinterpret_cast<const uint8_t*>(p) - base_); }
    // slots taken by the code at index i of an UNWIND_INFO
    static uint8_t code_slots(const uint8_t* ui, uint8_t i) {
        const uint8_t op = ui[5 + 2 * i] & 15, info = ui[5 + 2 * i] >> 4;
        switch (op) {
        case 1: return info ? 3 : 2;             // ALLOC_LARGE
        case 4: case 8: return 2;                // SAVE_NONVOL, SAVE_XMM128
        case 5: case 9: return 3;                // SAVE_NONVOL_FAR, SAVE_XMM128_FAR
        case 6: return (ui[0] & 7) >= 2 ? 1 : 2; // EPILOG (version 2) / SAVE_XMM
        case 7: return 3;                        // SPARE / SAVE_XMM_FAR
        default: return 1;
        }
    }
    // A copy of the unwind records of `fe` and the entries it chains to, RVAs from base_ (the chained entries' begin
    // set so that all their codes apply, as for an address in a parent function's body). RVA of the first, 0 if not.
    uint32_t copy_chain(DWORD64 image, const RUNTIME_FUNCTION* fe) {
        const uint8_t* src = reinterpret_cast<const uint8_t*>(image + fe->UnwindData);
        for (uint32_t i = 0; i < ncopied_; i++)
            if (copied_[i].from == src) return copied_[i].to;
        uint32_t first = 0;
        DWORD* link = nullptr;
        for (int depth = 0; depth < 32; depth++) {
            if (fe->UnwindData & 1) fe = reinterpret_cast<const RUNTIME_FUNCTION*>(image + fe->UnwindData - 1);
            const uint8_t* ui = reinterpret_cast<const uint8_t*>(image + fe->UnwindData);
            const uint8_t version = ui[0] & 7, flags = ui[0] >> 3;
            if (version != 1 && version != 2) return 0;
            const size_t codes = 2 * ((ui[2] + 1u) & ~1u);
            const bool chained = flags & UNW_FLAG_CHAININFO;
            uint8_t* p = take(4 + codes + (chained ? sizeof(RUNTIME_FUNCTION) : 0), 4);
            if (!p) return 0;
            memcpy(p, ui, 4 + codes);
            p[0] = uint8_t(version | (chained ? UNW_FLAG_CHAININFO << 3 : 0)); // no handler: its RVA is the image's
            if (link) *link = rva(p);
            else first = rva(p);
            if (!chained) {
                if (ncopied_ < 8) copied_[ncopied_++] = Copied{src, first};
                return first;
            }
            const auto* next = reinterpret_cast<const RUNTIME_FUNCTION*>(ui + 4 + codes);
            auto* rf = reinterpret_cast<RUNTIME_FUNCTION*>(p + 4 + codes);
            rf->BeginAddress = 0; // code is >= 0x100 past base_: every code of the parent applies
            rf->EndAddress = 1;
            link = &rf->UnwindData;
            fe = next;
        }
        return 0;
    }
};

} // namespace unwind

namespace detail {
constexpr size_t kCaveCode = 0x100, kCaveData = 0x200, kCaveSize = 0x1000;
constexpr uint8_t kMachineFrame = 0x30; // below rbp

inline bool build_cave(uint8_t* block, const uint8_t* at, const uint8_t* expected, size_t size, Handler handler) {
    uint8_t* cave = block + kCaveCode;
    uint8_t* p = cave;
    auto emit = [&](std::initializer_list<uint8_t> bytes) { for (uint8_t b : bytes) *p++ = b; };
    auto emit64 = [&](uint64_t v) { memcpy(p, &v, 8), p += 8; };
    memcpy(p, expected, size);
    p += size;
    uint8_t* pushes = p;
    emit({0x9C});                                                       // pushfq
    emit({0x50, 0x53, 0x51, 0x52, 0x55, 0x56, 0x57});
    emit({0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});
    emit({0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57});             // push r12 r13 r14 r15
    emit({0x48, 0x89, 0xE1});                                           // mov rcx, rsp      (Registers*)
    emit({0x48, 0x89, 0xE5});                                           // mov rbp, rsp
    emit({0x48, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00});                   // sub rsp, 0x90     (machine frame, xmm)
    emit({0x48, 0x83, 0xE4, 0xF0});                                     // and rsp, -16
    emit({0x48, 0x8D, 0x85, 0x80, 0x00, 0x00, 0x00});
    emit({0x48, 0x89, 0x45, 0xE8});                                     // mov [rbp-0x18], rax  rsp
    emit({0x48, 0x8B, 0x45, 0x78});
    emit({0x48, 0x89, 0x45, 0xE0});                                     // mov [rbp-0x20], rax  eflags
    emit({0x48, 0xC7, 0x45, 0xD8, 0x33, 0x00, 0x00, 0x00});             // mov qword [rbp-0x28], 0x33  cs
    emit({0x48, 0xC7, 0x45, 0xF0, 0x2B, 0x00, 0x00, 0x00});             // mov qword [rbp-0x10], 0x2b  ss
    emit({0x48, 0xB8});                                                 // mov rax, resume point
    emit64(reinterpret_cast<uint64_t>(at + size));
    emit({0x48, 0x89, 0x45, 0xD0});                                     // mov [rbp-0x30], rax  rip
    uint8_t* framed = p;
    for (uint8_t i = 0; i < 6; ++i)                                     // movups [rsp+i*16], xmmi
        emit({0x0F, 0x11, uint8_t(0x44 | i << 3), 0x24, uint8_t(i * 16)});
    emit({0x48, 0x89, 0xE2});
    emit({0x48, 0x83, 0xEC, 0x20});                                     // sub rsp, 0x20     (shadow space)
    emit({0x48, 0xB8});                                                 // mov rax, handler
    emit64(reinterpret_cast<uint64_t>(handler));
    emit({0xFF, 0xD0});                                                 // call rax
    emit({0x48, 0x83, 0xC4, 0x20});                                     // add rsp, 0x20
    for (uint8_t i = 0; i < 6; ++i)                                     // movups xmmi, [rsp+i*16]
        emit({0x0F, 0x10, uint8_t(0x44 | i << 3), 0x24, uint8_t(i * 16)});
    emit({0x48, 0x89, 0xEC});                                           // mov rsp, rbp
    uint8_t* framed_end = p;
    emit({0x41, 0x5F, 0x41, 0x5E, 0x41, 0x5D, 0x41, 0x5C});             // pop r15 r14 r13 r12
    emit({0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58});
    emit({0x5F, 0x5E, 0x5D, 0x5A, 0x59, 0x5B, 0x58});
    emit({0x9D});                                                       // popfq
    const auto back = reinterpret_cast<intptr_t>(at + size) - reinterpret_cast<intptr_t>(p + 5);
    if (back != int32_t(back) || p + 5 > block + kCaveData) return false;
    emit({0xE9});
    memcpy(p, &back, 4);
    p += 4;
    FlushInstructionCache(GetCurrentProcess(), block, kCaveSize);

    // Unwind data. Without it (no room, registration refused) the cave still works, as before.
    using namespace unwind;
    Table t(block, block + kCaveData, block + kCaveSize, 2);
    t.add(cave, pushes + 1, t.in_game_frame(reinterpret_cast<uintptr_t>(at), cave, true)); // up to pushfq
    Codes c;
    c.frame(0); // rsp = rbp - 0x30, the machine frame (rbp is still the cave's here)
    static const Reg order[15] = {r15, r14, r13, r12, r11, r10, r9, r8, rdi, rsi, rbp, rdx, rcx, rbx, rax};
    for (uint32_t i = 0; i < 15; i++) c.save(0, order[i], kMachineFrame + 8 * i); // establisher frame = rbp - 0x30
    c.machine_frame(0);
    t.add(framed, framed_end, t.info(c, 0, rbp, kMachineFrame));
    if (!t.commit()) { // the frame alone, then
        Table framed_only(block, block + kCaveData, block + kCaveSize, 1);
        framed_only.add(framed, framed_end, framed_only.info(c, 0, rbp, kMachineFrame));
        framed_only.commit();
    }
    return true;
}
} // namespace detail

inline bool mid_hook(uint8_t* at, const uint8_t* expected, size_t size, Handler handler) {
    if (!at || !handler || size < 5 || size > 32 || memcmp(at, expected, size) != 0) return false;
    uint8_t* block = allocate_near(reinterpret_cast<uintptr_t>(at), detail::kCaveSize);
    if (!block) return false;
    if (!detail::build_cave(block, at, expected, size, handler)) {
        VirtualFree(block, 0, MEM_RELEASE);
        return false;
    }
    uint8_t* cave = block + detail::kCaveCode;
    uint8_t jump[32];
    memset(jump, 0x90, sizeof jump); // nop out whatever the 5-byte jump leaves over
    const auto to = reinterpret_cast<intptr_t>(cave) - reinterpret_cast<intptr_t>(at + 5);
    jump[0] = 0xE9;
    memcpy(jump + 1, &to, 4);
    return write_code(at, jump, size);
}
inline bool mid_hook(uint8_t* at, const uint8_t* expected, size_t size, XmmHandler handler) {
    return mid_hook(at, expected, size, reinterpret_cast<Handler>(handler));
}

} // namespace swml4::patch
