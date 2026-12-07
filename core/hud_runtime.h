#pragma once
#include "swml_v4.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct NativeHudBackend {
    bool (*available)() = nullptr; // every binding resolved on this build (client only); cached, installs nothing
    bool (*enable)() = nullptr;    // installs the HUD root draw/update hooks once; false: unavailable
};
const NativeHudBackend& native_hud_backend();

namespace sdk_hud {
// Bytes, excluding the NUL. The game draws the text as given; the title row is one line.
constexpr uint32_t kTitleBytes = 128, kMessageBytes = 512;
constexpr size_t kQueueTotal = 32, kQueuePerOwner = 8, kDeliverPerFrame = 4;
constexpr uint64_t kExpiryMs = 10000; // a notice not delivered by then (no HUD: menus, loading) is dropped
constexpr uint32_t kHighestType = 11;  // research_complete; every type 0..11 has a proven style

struct Notice { swml_mod* owner; std::string title, message; uint32_t type; uint64_t queued_ms; };

void attach(swml_mod*);
void drop(swml_mod*); // forgets the owner's hide request and its queued notices
uint64_t capabilities();
swml_result hide(swml_mod*, int hidden);
swml_result notify(swml_mod*, const char* title, const char* message, uint32_t type);

// UTF-8, at most limit bytes, no control characters other than '\n' (and not in a title).
bool text_ok(const char* text, uint32_t limit, bool newline);
// Native side. hidden()/pending() take no lock.
bool hidden();
bool pending();
// Drops expired notices, then moves up to max of the oldest into out (main thread, outside any game lock).
size_t take(std::vector<Notice>& out, size_t max);
size_t queued(swml_mod* owner); // nullptr: every owner

void set_backend_for_tests(const NativeHudBackend*);
void set_clock_for_tests(uint64_t (*now_ms)());
}
