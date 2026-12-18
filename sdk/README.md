# SWML SDK

The SWML SDK is the C API, C++ helpers and CMake function that native Stormworks mods are built with. It targets
Windows x64 with MSVC (Visual Studio 2022), like the loader. It is this project's SDK, not an official Stormworks SDK.

## Start a mod

Start from the [SWML mod template](https://github.com/kiVts/swml-mod-template): click **Use this template** on GitHub
(or download it), set your mod's id in `mod.ini`, and build:

```powershell
cmake -B build -A x64
cmake --build build --config Release
```

The template downloads this SDK at a release tag (`sdk-vX.Y.Z`) the first time it configures. To build against a
local copy instead, pass `-DSWML_SDK_DIR=path/to/swml/sdk`. The build leaves a ready-to-add mod in `build/mod/`:
the folder and a `.zip`. Add it in the SWML window with **Add mod...** and restart the game; a running game doesn't
reload a rebuilt DLL. The [template's README](https://github.com/kiVts/swml-mod-template#readme) covers `mod.ini`,
logs, and what the community build expects.

To have a mod listed in the launcher's Community tab, see
[Publishing a mod on SWML](https://github.com/kiVts/swml-mod-submissions/blob/main/MOD_PUBLISHING_REQUIREMENTS.md).
SWML builds listed mods from their source with the same compiler settings as the template.

Without the template, any CMake project can use the SDK:

```cmake
cmake_minimum_required(VERSION 3.24)
project(my_mod LANGUAGES C CXX)
add_subdirectory(path/to/swml/sdk swml_sdk)   # defines swml_add_mod()
swml_add_mod(my_mod SOURCES src/main.cpp)
```

`swml_add_mod` builds a DLL with the SDK's compiler settings (C++ 20, `/W4 /permissive- /utf-8`, static runtime) and links
the SDK into it.

## Guides

| Guide | What it covers |
|---|---|
| This page | The core API: lifecycle, events, tasks, services, settings, storage, multiplayer messages, native discovery |
| [V3.md](V3.md) | Native game UI (the game's own panels, labels and buttons), commands, logging, writable settings, dependencies |
| [V4.md](V4.md) | Settings schemas, input actions and keybinds, translations, content catalogues, native controls, world context |
| [CHANGELOG.md](CHANGELOG.md) | One line per SDK release |

## What is implemented

| Area | SDK support |
|---|---|
| Compatibility | Size-checked API tables and capability bits: mods built on an older SDK keep running on newer SWML. |
| Lifecycle | Callback-only mods; `swml.mods.ready`; automatic removal of failed-mod subscriptions, tasks, services and queued work. |
| Scheduling | Game/render lanes, copied task input, deferred execution, delays, repeating timers, explicit cancellation and bounded queues. |
| Events | Namespaced, copied, deferred mod events; built-in game/render events; owner-scoped cancellation. |
| Mod interoperability | Namespaced version/size-checked service tables; no private globals or hard-linked mod DLLs needed. |
| Settings | UTF-16 INI reads; C++ boolean, bounded integer and finite numeric helpers. |
| Persistence | Bounded mod-local blobs with flush-and-replace writes, size probes and constrained filenames. |
| Multiplayer | Negotiated session-scoped peers, namespaced reliable Steam messages, copied game-lane delivery and send results. Network Fixes provides the transport. |
| Native discovery | Byte-pattern scanning, class lookup by type name and function bounds; game addresses that follow game updates. |
| Diagnostics | Capability bits, registration/queue/callback statistics, explicit errors and isolated failing callbacks. |
| Authoring | Standalone CMake SDK with `swml_add_mod`, and the mod template. |

The SDK does not pretend that generic material registration, atomic native editor billing, coordinated world saving
or arbitrary game-object manipulation exist. A service for one of them is reported as unavailable until a mod or SWML
provides it. Mod-local blob storage is not an atomic transaction with a Stormworks world save.

## Compatibility

Mods built with an older SDK keep working on newer SWML without being rebuilt: existing API tables, their layouts and
their behaviour don't change, and new functions are appended behind a size or capability check. A mod built with a
newer SDK can still load on an older SWML as long as it checks for what it uses (see below) and the mod.ini `api`
value isn't higher than that SWML's core API.

## Minimal C++ mod

```cpp
#include "sdk_v2.hpp"

namespace {
void tick(const swml_event* event, void*) {
    // The game-logic thread. Keep this short.
}
bool setup() {
    if (!swml2::require(SWML_CAP_GAME_LOOP, "My feature")) return false;
    swml_handle handle = 0;
    return swml2::on("swml.loop.begin", tick, nullptr, handle) == SWML_OK;
}
ModSetup registration{setup};
}
```

The SDK exports `swml_mod_init` and runs the registered setup functions. A mod no longer needs to manufacture a private hook just to stay loaded. Existing `HookRegistrar`, `hook_game`, `hook_address`, `present_add_callback`, logging and overlay helpers remain available.

## API tables and capabilities

Include `swml_v2.h` for the C interface or `sdk_v2.hpp` for convenience helpers. Obtain the extension with `swml_get_v2(api)` or `swml2::api()`. Never read `api->v2` before checking the original table's size. `SWML_API_V1_SIZE` is the frozen prefix size; on Windows x64 it is 104 bytes. The v2 pointer is appended after it.

A v1 binary continues using that prefix on a v2 core. Newly compiled v1-style mods can run on a v1 core when they require no v2 services. A mod requiring v2 should fail with a clear status when `swml_get_v2` returns null. Version/size checks are part of the contract, not optional boilerplate.

`capabilities()` reports available core facilities. In particular, game-loop and render bits depend on successfully installed native hooks. The network bit means at least one compatible transport peer is currently registered; it does not identify the host or grant authority over the world. Network-capable mods should wait for peers rather than require that bit during startup.

## Events and threads

| Topic | Lane | Payload |
|---|---|---|
| `swml.mods.ready` | Game | None; once after all mods initialize. |
| `swml.loop.begin` | Game | None. |
| `swml.loop.end` | Game | `double` tick duration in milliseconds. |
| `swml.render.present` | Render | `void*` HDC; before SwapBuffers, GL context current. |
| `swml.render.frame` | Render | `double` frame milliseconds. |
| `<id>.net.result` | Game | `swml_network_result`. |

`mods.ready` is **loader initialization**, not “world loaded.” It is the right time to query another mod's service after alphabetical initialization has finished. Real world/save/vehicle lifecycle events need an audited provider; do not reinterpret a render or loader event as one.

Mods publish only inside their own `<mod-id>.` namespace. Other mods can subscribe to those topics. Topic names are 1–95 ASCII letters, digits, underscores, hyphens or dots. There are no wildcard subscriptions.

```cpp
swml_handle listener = 0;
swml2::on("my_mod.changed", callback, context, listener);
uint32_t value = 42;
swml_result result = swml2::emit("my_mod.changed", &value, sizeof(value));
```

Custom events are copied and queued to the game lane. They are not synchronous or latched; an event with no subscribers is discarded successfully. A callback's event/topic/sender/data pointers expire when it returns. Put stable IDs and serialized values in payloads, not unowned pointers to native objects. Custom local events and network messages should use different topic names because their payload envelopes differ.

Callbacks may register/cancel work without holding a core callback-list lock. Built-in listeners run synchronously at their native hook; custom event fanout runs during the bounded game pump. A C++ exception or hardware fault in a v2 callback disables that registration and increments diagnostics. This contains a callback failure; it cannot roll back native state already changed by the callback.

Lane ownership does not make every native write safe. Physics/editing can have worker jobs outstanding. Use the game's verified event/fence boundary for actual object mutation, and immutable snapshots for UI.

## Tasks, timers and cancellation

```cpp
swml_handle timer = 0;
swml2::task(SWML_LANE_GAME, callback, context, timer, 1000, 5000);
// Runs after at least 1 s, then again at least 5 s after each run completes.
```

Tasks are deferred to the selected lane; no SDK worker thread is created. Task input bytes are copied. Time is monotonic **wall time**, not simulated world time. Pausing, loading and time acceleration therefore need explicit handling for gameplay timers. Timers skip missed intervals, avoiding catch-up storms. Repeating work is scheduled from completion time and may drift; it is not a fixed-step physics clock.

Cancel with `swml2::cancel(handle)` or the C function. `OK`/`NOT_FOUND` mean no future callback can start for that registration and no callback is still using its context. `PENDING` means a callback already started; keep its context alive and retry later. Cancellation is nonblocking, including self-cancellation, so game/render threads cannot deadlock waiting on one another. A self-cancelling callback can finish normally.

There is intentionally no RAII wrapper that silently frees callback context while a different thread is still executing it. Native mod DLLs remain pinned by the loader; runtime DLL hot-unloading is not supported.

## Shared services

Providers publish a static C-compatible table with `swml_service_header {version, size}` first:

```cpp
struct InventoryService {
    swml_service_header header;
    int (*count)(uint64_t container, uint32_t material, int64_t* quantity);
};
// Provider owns the table and documents thread, authority and handle-lifetime rules.
static const InventoryService service{{1, sizeof(InventoryService)}, count_impl};
swml2::api()->service_publish(swml_self(), "my_mod.inventory", &service.header);

// Consumer, typically from swml.mods.ready:
const auto* inventory = swml2::service<InventoryService>("my_mod.inventory", 1);
```

Version matching is exact. Append fields within a compatible service version and request the minimum size needed; change version for incompatible behavior/layout. Duplicate publications are rejected. Tables and anything they reference must remain valid for the process lifetime. A failed mod's services are withdrawn before `mods.ready`. Query after readiness and do not retain a service from a provider still initializing.

The registry is in-process interoperability, not a sandbox. A table lookup does not make its functions thread-safe, host-authoritative or transactional. Providers must state those contracts. No allocator-owned C++ objects should cross DLL boundaries.

## Settings and storage

```cpp
bool enabled = swml2::boolean(L"feature", L"enabled", true);
int64_t count = swml2::integer(L"feature", L"count", 8, 1, 64);
double gain = swml2::number(L"feature", L"gain", 1.0, 0.0, 4.0);
std::vector<uint8_t> bytes;
swml_result result = swml2::read(L"state.bin", bytes);
result = swml2::write(L"state.bin", data, size);
```

Typed reads reject malformed/out-of-range values and NaN/infinity; they return the supplied fallback. They do not change the file. Missing and intentionally empty string settings are distinct. String lengths include the terminator when reported by the C setting API.

Storage writes create a unique temporary file, write and flush it, then replace the named file with write-through publication. Reads support size probes. Files are limited to 16 MiB. Names are single filename components with letters/digits/underscore/hyphen/dot; separators, `..`, trailing dots and directory/reparse targets are rejected. This is a convenience boundary, not protection from a malicious native DLL.

Storage calls perform synchronous IO. Call them on a suitable worker with copied immutable data when they might stall, then schedule a game-lane completion. They are mod-local persistence; world IDs, checkpoints, schema migration and coordinated native saves remain the mod/provider's responsibility. Atomic replacement of one file does not make multiple files atomic.

## Multiplayer

The core owns the application queue. NetworkFixes remains the only receiver of Steam channel 11, extending its existing `SWRD` envelope with types 12 (SDK capability) and 13 (SDK payload). Other mods never poll that channel. Vanilla game packets and existing redundancy message types are unchanged.

Both peers advertise wire version 1. Only peers with recent native game traffic and fresh matching capabilities register with the SDK. Peer identities include a local session generation; disconnect/reconnect invalidates previously enumerated endpoints. The provider can coexist with a v1 core, in which case SDK messaging stays off.

```cpp
std::vector<swml_peer> peers;
if (swml2::peers(peers) == SWML_OK) {
    for (const auto& peer : peers) {
        swml_handle operation = 0;
        swml_result result = swml2::send(peer, "my_mod.command", payload, size, operation);
    }
}
```

Subscribe to `my_mod.command` to receive `swml_network_message`. Check `event->data_size` before reading its header, then verify `message.data_size` against the available bytes. The peer is supplied by the authenticated transport identity, not an application field supplied by the sender. Your payload is at `message.data`. Payload limit is 896 bytes; larger transfers need application chunking with explicit bounds and acknowledgement.

`network_send(OK)` means queued locally. `<id>.net.result` reports whether Steam accepted it or the endpoint/send failed. This is **not** confirmation that the remote application executed an operation. Steam reliable delivery does not replace operation IDs, world/rules handshakes, host checks, application acknowledgements, timeout/retry and idempotency. Queue saturation can reject receive delivery; the receiver records this in rejected statistics, and critical applications must retry unacknowledged operations. Core lifecycle and transport-result topics cannot be injected by remote packets.

Network IO is performed on the existing network thread; received callbacks run on the game lane. Queue/provider ownership prevents mods from stealing messages, but a native mod is still trusted code. The transport does not decide host/client roles or provide automatic host migration. Live two-machine behavior must be validated for each gameplay protocol.

## Native hooks and discovery

`game.h` reaches game code through the SDK's game tables: `game_live`, `game_ptr` and `hook_game` take a game address and find it in the running build by signature, and return 0 when it can't be found there (switch that part of the mod off then). Don't compute addresses from the executable's base yourself: such an address breaks with the next game update.

For reusable dynamic discovery, include `resolve.h`:

```cpp
uintptr_t match = native_find_pattern("48 8B ?? ?? ?? 89", ".text");
uintptr_t table = native_find_vtable("c_example_class");
uintptr_t begin = 0, end = 0;
bool bounded = native_function_bounds(match, &begin, &end);
```

The example pattern/class are illustrative, not verified game integration points. Pattern lookup accepts up to 512 bytes and returns zero for malformed, missing or ambiguous matches. Scanning is restricted to `.text`, `.rdata` or `.data` in the current executable. It scans the live image: earlier detours may hide a pattern. Do it at initialization/feature activation, never every tick.

`native_find_vtable` finds a class's primary MSVC virtual function table by its type name. Function bounds come from unwind data; leaf functions can legitimately have none. Neither a matching pattern nor a found class proves structure offsets or a function's signature: check those separately before hooking or dereferencing.

## Limits and performance

Current limits are 2,048 registrations globally, 256 per mod, 1,024 queued custom events, 8 MiB copied task/event input, 256 pending outgoing network messages, 64 registered peers, 256 services, and 64 KiB local payloads. Network payloads have their smaller bound. Invalid input and full queues return explicit result codes.

Each lane pump processes at most 64 queued operations and checks a 2 ms budget between operations. Broadcast fanout and individual callbacks cannot be preempted; this is not a hard frame-time guarantee. Built-in callbacks also run synchronously. Keep all callbacks short and profile real workloads. Cancelled/finished tasks and old v1 callback snapshots are reclaimed instead of leaking on every registration change.

`stats()` reports current registrations, queue sizes/bytes and cumulative callbacks/rejections/failures. These are core-wide diagnostics, not per-feature CPU measurements.
