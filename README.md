# europa1400-networkfix

A network stability patch for *Europa 1400: The Guild* that fixes multiplayer desynchronization issues over VPNs and modern internet connections. Implemented as a non-invasive `.asi` plugin using runtime API hooking.

![Europa 1400 Gold main menu rendered on a headless X root](docs/img/harness-main-menu.png)

The game running with no host X server and no GPU. `harness/` boots this in
Docker under Wine, loads the plugin, drives two peers into one lobby and
injects packet loss between them.

## Features

- **Improved network stability:** Fixes desynchronization and disconnection issues caused by packet loss, making the game playable over VPNs (Hamachi, Radmin) and modern internet connections
- **Resilient network communication:** Adds retry logic and proper error handling to the game's network code, allowing it to recover from temporary network interruptions
- **Non-invasive:** Works as a plugin without modifying any game files; drop it into the game directory
- **Proven stability:** 15 in-game years of multiplayer over a Radmin VPN link without a desync (manual testing, see [what is and is not verified](#what-is-and-is-not-verified))

## Why?

The game's original multiplayer mode depends on `server.dll` for all network
communication. That implementation assumes perfect packet delivery and will
desynchronize or disconnect clients on even minor packet loss. Playing over
VPNs such as Hamachi or Radmin is therefore nearly impossible because the game
quickly throws "out of sync" errors.

This project draws on research from [The-Guild-1-HookDLLs](https://github.com/HarryTheBird/The-Guild-1-HookDLLs)
and provides a lightweight fix aimed at making the network stack resilient to
real-world connections.

## How It Works

On a real Windows install the Gold Edition ASI loader picks up `networkfix.asi` from the game directory. Under Wine (including `harness/`) that loader never fires: the ASI is loaded by dxwrapper (`[Plugins] LoadPlugins=1` + `WINEDLLOVERRIDES=…;d3d8=n,b`). The plugin uses [MinHook](https://github.com/TsudaKageyu/minhook) to intercept key functions at runtime:

1. **Windows Socket API hooks** (`recv`/`send`): converts `WSAEWOULDBLOCK` into a 0-byte `recv` and retries a partial `send` instead of treating either as fatal
2. **`TCP_NODELAY`**: disables Nagle on `server.dll` sockets (latency-sensitive small messages; off with `NETWORKFIX_NODELAY=0`)
3. **Game-specific hook** (`srv_gameStreamReader`): resets the persistent `ctx[0xE]` error flag that causes "Out of Sync"
4. **Fast sync**: clamps `server.dll`'s pump `Sleep(30)` to 1 ms via its KERNEL32 IAT (off with `NETWORKFIX_FASTSYNC=0`)
5. **Receive counter fix**: patches an uninitialized variable in `server.dll`'s receive routine that corrupts the byte counter whenever a message's payload arrives in a later `recv` than its header. Symptom: `recv` called with a negative length (WSAEFAULT 10014) and a dropped connection (off with `NETWORKFIX_RECVFIX=0`)
6. **Idle timeout**: raises `server.dll`'s per-connection idle limit from 5 to 30 minutes. The limit only becomes active because of the `WSAEWOULDBLOCK` conversion in (1), and it dropped clients who waited at the change of year (off with `NETWORKFIX_IDLETIMEOUT=0`)
7. **Fade overlay leak**: the game executable creates one full-screen fade-in overlay that is never freed. After 32 of them the overlay table is full and the game crashes with an access violation (`Europa1400Gold.exe`, offset `0x000D2479`). The patch lets that overlay free itself like every other fade-in (off with `NETWORKFIX_FADEFIX=0`)
8. **KillEmitter guard**: the game crashes when a script kills a particle emitter with a NULL handle (`Europa1400Gold.exe`, offset `0x00047CDB`). The handle check treats NULL as valid, `KillEmitter` dereferences it. A hook makes `KillEmitter(NULL)` a no-op (off with `NETWORKFIX_EMITTERFIX=0`)

### Technical Stack

- **Language:** C (compiled with [Zig](https://ziglang.org/) for cross-compilation)
- **Hooking library:** [MinHook](https://github.com/TsudaKageyu/minhook) for x86 function interception
- **Target:** 32-bit Windows executable (Europa 1400 Gold Edition)

## Building

### Prerequisites

- [Zig](https://ziglang.org/) (version 0.17.1, pinned in `Makefile:ZIG_VERSION_EXPECTED` and `.github/workflows/build.yml`) - Cross-platform C compiler
- [make](https://www.gnu.org/software/make/) - Build automation
- [clang-format](https://clang.llvm.org/docs/ClangFormat.html) (optional) - Code formatting

### Build Instructions

1. Clone the repository with submodules:
```bash
git clone --recursive https://github.com/maci0/europa1400-networkfix.git
cd europa1400-networkfix
```

2. Build the release version:
```bash
make
```

3. Or build the debug version (includes debug symbols):
```bash
make debug
```

The compiled plugins will be in:
- **Release:** `bin/networkfix.asi`
- **Debug:** `bin/networkfix-debug.asi`

### Build Targets

- `make` or `make all` - Build release version with optimizations
- `make debug` - Build debug version with symbols (logging is identical to release)
- `make test` - Build and run the automated test suite under Wine (see [Testing](docs/development-guide.md#automated-testing))
- `make clean` - Remove compiled binaries
- `make format` - Format source code with clang-format
- `make install` - Copy plugin into `GAME_DIR` (default `~/.wine/drive_c/Guild`, Linux only)
- `make dist` - Build `dist/networkfix-<version>.zip` plus its SBOM and checksums

## Installation

### Supported Game Versions

- **Europa 1400: The Guild - Gold Edition** (primary support)
  - Steam version (German) - Fully tested
  - GOG version - Supported with different hook offsets
  - Other localizations - May require version detection

### Get the plugin

Either build it (see [Building](#building)) or download `networkfix-<version>.zip`
from the [releases page](https://github.com/maci0/europa1400-networkfix/releases).
The release also carries `networkfix-<version>.sha256`; unzip beside it and check
both files:

```bash
unzip networkfix-0.4.1.zip
sha256sum -c networkfix-0.4.1.sha256
```

The zip holds `networkfix.asi`, `LICENSE`, `README.md`, `CHANGELOG.md` and a
CycloneDX `sbom.json`. Only the `.asi` goes into the game directory.

### Installation Steps

1. **Locate your game directory**
   - Find the folder containing `Europa1400Gold_TL.exe`
   - Steam default: `C:\Program Files (x86)\Steam\steamapps\common\Europa 1400`
   - GOG default: `C:\GOG Games\Europa 1400`

2. **Copy the plugin**
   - Copy `networkfix.asi` (from the zip, or `bin/networkfix.asi` after a build) to the game directory
   - Place it in the same folder as the game executable

3. **Verify installation**
   - Launch the game
   - Check for `hook_log.txt` in the game directory
   - Look for `[HOOK] All hooks enabled successfully` (and `[HOOK] Initialization completed successfully`)

4. **Test multiplayer**
   - Start or join a multiplayer game
   - The plugin works silently in the background
   - Network errors should now be handled gracefully

## Troubleshooting

### Common Issues

#### Plugin Not Loading
- **Symptoms:** No `hook_log.txt` file appears in game directory
- **Solutions:**
  - Ensure you're using Europa 1400 Gold Edition (not the original version)
  - Verify `networkfix.asi` is in the same directory as `Europa1400Gold_TL.exe`
  - Check Windows didn't block the file: Right-click → Properties → Unblock

#### Connection Still Failing
- **Symptoms:** "Out of sync" errors persist, disconnections continue
- **Solutions:**
  - Check `hook_log.txt` for error messages like "Failed to load server.dll"
  - Verify your `game.ini` has correct server path in `[Network]` section
  - Try the debug version: `make debug` and use `networkfix-debug.asi`

#### Disconnect With "recv: Suspicious parameters ... len=-63xxx"
- **Symptoms:** The session aborts, sometimes right after a change of year, and `hook_log.txt` shows `recv: Suspicious parameters` with a large negative length followed by error 10014 (WSAEFAULT).
- **Cause:** An uninitialized variable in `server.dll`'s receive routine (`0x10009B28` in the German Steam build). When the header of a message arrived in an earlier `recv` call than its payload, the low 16 bits of the connection address are added to the received-byte counter, so the remaining length turns negative.
- **Fix:** Patched in memory at startup (`[RECVFIX]` in the log). Check the log for `[RECVFIX] Patched server.dll`.

#### Disconnect After Waiting 5 Minutes
- **Symptoms:** The session ends when players wait (for example at the change of year) for about 5 minutes, without an error in the log.
- **Cause:** `server.dll` closes a connection after 300000 ms without traffic. The check only runs when `recv` returns 0, which the unpatched game never does for an idle socket but networkfix does.
- **Fix:** The limit is raised to 30 minutes (`[IDLETIMEOUT]` in the log).

#### Game Closes Without Error After Playing for a While
- **Symptoms:** The game simply quits. The Windows reliability history shows an `APPCRASH` in `Europa1400Gold.exe` with exception code `c0000005` at offset `000d2479`.
- **Cause:** A leaked fade-in overlay in the game executable fills the fixed table of 32 overlays; the next fade gets NULL and the game dereferences it.
- **Fix:** Patched in memory at startup (`[FADEFIX]` in the log).

#### Hook Creation Failures
- **Symptoms:** Log shows "Failed to create hook" messages
- **Solutions:**
  - Ensure no antivirus is blocking the plugin
  - Run game as administrator
  - Check server.dll is a supported version: compare the `server.dll SHA256` and detected RVA in `hook_log.txt` against [docs/server-dll-versions.md](docs/server-dll-versions.md)

#### Log File Issues
- **Symptoms:** No logging or partial logs
- **Solutions:**
  - Check directory permissions - plugin needs write access
  - Look for Windows Event Viewer entries if initialization fails
  - Ensure game directory isn't read-only

#### Loading Screen Hangs for Minutes, Then Recovers
- **Symptoms:** Starting/loading a multiplayer game (even localhost/LAN) freezes the loading screen for 1 to 3 minutes before suddenly finishing. No OOS error.
- **Status:** Fixed. Verified 2026-08-09 with the `harness/` Xvfb + xdotool harness: `src/hooks.c:hook_send` retried `WSAEWOULDBLOCK` with `Sleep(1)` on the UI thread (up to `5000` retries ≙ ~5 s per `send` call, many calls during save/map sync). While in that loop, no `PeekMessage/DispatchMessage` was pumped, so the progress dialog appeared hung; localhost fills the loopback window just as fast as VPN.
- **Fix:** The retry wait now pumps pending window messages (`pump_pending_messages` in `src/hooks.c`), keeping the progress dialog responsive while the send drains. The transfer itself is additionally accelerated by fast sync (`NETWORKFIX_FASTSYNC`, on by default).

### Log Analysis

The `hook_log.txt` file contains detailed information:
- `[HOOK]` messages show initialization and hook creation status
- `[WS2 HOOK]` messages indicate network function interception
- `[SERVER HOOK]` messages show server.dll function patches
- `[CONFIG]` messages relate to game.ini parsing

### Advanced Diagnostics

For deeper investigation:
1. Use the debug build: `make debug`, then `networkfix-debug.asi`
2. `NETWORKFIX_DISABLE=1` runs with the hooks installed but passing through,
   which tells you whether a symptom is the fix or the game
3. `HARNESS_NET_TRACE=1` hex-dumps the first 48 bytes of each `server.dll`
   payload into `hook_log.txt`
4. Use Process Monitor to watch file/registry access
5. Check with Dependency Walker if server.dll loads correctly

All toggles are documented in [docs/configuration.md](docs/configuration.md).

### Getting Help

If issues persist, please create an issue on the [GitHub repository](https://github.com/maci0/europa1400-networkfix/issues) with:
- Your `hook_log.txt` file contents
- Game version and installation path
- Network configuration (VPN type, etc.)
- Steps to reproduce the problem

## Testing

### Automated tests

Run the full suite (70 tests) under Wine:

```bash
make test
```

Coverage spans `hook_recv` / `hook_send` retry semantics, the
`srv_gameStreamReader` fixes, pattern matching, prologue validation, SHA256
file hashing, and `game.ini` parsing. Drop one or more real `server*.dll`
files in the repo root (e.g. `server.dll` for GOG, `server-steam.dll` for
Steam) to also enable end-to-end integration tests: hash → version detection
→ pattern matcher → expected RVA. The fixture suite iterates every matching
file and skips cleanly when none are present. See
[Automated Testing](docs/development-guide.md#automated-testing) for details.

### What is and is not verified

- **VPN play**: 15 in-game years over Radmin VPN (mobile hotspot plus WiFi),
  manual, single tester. See
  [docs/problem-analysis.md](docs/problem-analysis.md).
- **Packet loss**: reproduced in `harness/` with `tc netem` at 0%, 10% and
  25% loss, patched against an `NETWORKFIX_DISABLE=1` baseline.
- **Performance impact**: not measured. The hooks sit on every `recv`/`send`
  from `server.dll` and no one has profiled that cost.

## Harness (game test: xdotool + Lua)

`harness/` runs `Europa1400Gold_TL.exe` fully headless: in-container `weston --backend=headless` + rootful `Xwayland :99 -geometry 1152x864` (`cur_res=2`; llvmpipe default, GPU via `harness/docker-compose.gpu.yml`), fresh `WINEARCH=win32` prefix (`setup_the_guild_gold_2.0.0.5.exe /VERYSILENT`), `gilde-net 10.10.0.0/24` isolated, ASI loaded via dxwrapper `LoadPlugins=1` (`d3d8=n,b`), A/B baseline via `NETWORKFIX_DISABLE=1` (hooks stay installed, fix behaviour off), `ffmpeg` + `import` screenshots, `tc netem` (`GC_LOSS` or `harness/netem.sh --scenario packet-loss`), and lua-driven lobby/gameplay (`docker-compose.lua.yml`) via `harness/LUA_INTEGRATION.md`. See `harness/README.md` and `docs/configuration.md`.

## Documentation

The [docs/](docs/) directory holds the rest:

### For Users
- **[README.md](README.md)** (this file) - Installation and basic usage
- **[Troubleshooting](#troubleshooting)** - Common issues and solutions
- **[docs/configuration.md](docs/configuration.md)** - Configuration options and tuning

### For Developers
- **[docs/development-guide.md](docs/development-guide.md)** - Building, debugging, and contributing
- **[docs/architecture.md](docs/architecture.md)** - Technical architecture and implementation
- **[docs/problem-analysis.md](docs/problem-analysis.md)** - Root cause analysis and solution design
- **[docs/server-dll-versions.md](docs/server-dll-versions.md)** - Game version compatibility

### Quick Links
- [How the fix works](docs/architecture.md#hook-implementation-details)
- [Building from source](docs/development-guide.md#building-from-source)
- [Adding new hooks](docs/development-guide.md#adding-new-hooks)
- [Configuration examples](docs/configuration.md#configuration-examples)

## Contributing

Contributions are welcome. See the [Development Guide](docs/development-guide.md) for instructions on building, testing, and submitting pull requests.

**Quick start:**
1. Fork the repository
2. Create a feature branch: `git checkout -b feat/my-feature`
3. Make your changes and test thoroughly
4. Follow the [code style guidelines](docs/development-guide.md#code-style-guidelines)
5. Submit a pull request with a clear description

## Credits

- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu
- [HarryTheBird](https://github.com/HarryTheBird) for the original fix

## Disclaimer

This is an unofficial patch and is not affiliated with or endorsed by the developers or publishers of *Europa 1400: The Guild*. Use at your own risk.

## License

GPLv3 (see [LICENSE](LICENSE)).
