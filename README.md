# SWML

[![Join Discord](https://swml.kivts.net/brand/badges/dark/discord.svg)](https://discord.gg/bX4RzunsxC)
[![Download SWML](https://swml.kivts.net/brand/badges/dark/download-swml.svg)](https://github.com/kiVts/swml/releases/latest)
[![SWML website](https://swml.kivts.net/brand/badges/dark/website.svg)](https://swml.kivts.net/)
[![GitHub releases](https://swml.kivts.net/brand/badges/dark/github.svg)](https://github.com/kiVts/swml/releases)
[![Support on Buy Me a Coffee](https://swml.kivts.net/brand/badges/dark/coffee.svg)](https://buymeacoffee.com/kivts)

Stormworks Mod Loader: `swml.exe` (the mod window and launcher) and `swml_core.dll` (loaded into the game, it loads the mods).

| `core/` | `swml_core.dll`: logging, crash capture, shared hooks, mod loading |
| `launcher/` | `swml.exe` / `swml`: the mod list, settings, starting the game |
| `sdk/` | The headers and helpers mods are built with |
| `linux/` | Installer, Proton wrapper and static release build for Linux |

## Install

Extract the release zip and run `install.bat`. It copies the loader to your appdata/local and opens it. After that copy the launch options & add them to stormworks properties.
After that start stormworks from steam normally, you can then click "Add Mods..." and select a zipfile for a mod. Be careful what you install.
For existing mods that you could use, go to [SWML Website](https://swml.kivts.net/mods.html)


**Since SWML 4.8.0 dedicated servers are supported**

### Linux (Steam + Proton)

Run Stormworks once with Proton so its prefix exists, then from the extracted kit:

```
sh linux/install_linux.sh
```

It finds the prefix, installs the native mod window plus the Windows loader into it, and prints the Steam launch option to paste
(`sh ".../swml_proton.sh" %command%`). Starting the game from Steam then opens the native mod window first; **Play** hands the
game back to Proton, which runs `swml.exe --run` headless to install the enabled mods' game data and load `swml_core.dll`.
`SWML_OFF=1 %command%` starts the game untouched. Re-running the installer updates the loader but keeps your mods and settings.

## Build

The launcher (mod window) builds on Windows, Linux and macOS, and cross-builds with mingw. The in-game core, startup bootstrap
and dedicated server setup are Windows-only and need Visual Studio Build Tools 2022. The game's tables ship in `sdk/`; the
dedicated server's tables (`port_server_table.h`, `port_server_sigs.h`, `port_server_fields.h`, `port_server_wrap.h`) are
generated per server build and aren't in this repository, so point the build at them:

```
cmake -B build -A x64 -DSWML_GAME_DATA_DIR=path/to/server/headers -DSWML_STARTUP_LOADER=ON
cmake --build build --config Release
```

This builds `swml.exe`, `swml_core.dll`, `opengl32.dll` (the startup loader), `swml_startup_setup.exe` and
`dedicated_setup.exe`. Leave out `-DSWML_STARTUP_LOADER=ON` for just `swml.exe` and `swml_core.dll`.

```
cmake -B build -DSWML_BUILD_CORE=OFF
cmake --build build
ctest --test-dir build
```

Linux dependencies: a C++20 compiler, CMake, libcurl + OpenSSL dev packages; for Wayland support also
`libwayland-dev`, `libxkbcommon-dev` and `wayland-protocols` (SDL dlopens the Wayland client libs at runtime).
For the single-file static release: `sh linux/build-release.sh` (builds a minimal HTTPS-only static libcurl, then links everything statically).

To build a mod, see `sdk/README.md`.
