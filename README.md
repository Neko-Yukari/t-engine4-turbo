# T-Engine4 Turbo (1.7.6)

A performance-focused Windows build & C-engine optimization fork of **T-Engine4 (v1.7.6)** for *Tales of Maj'Eyal (ToME4)*.

Designed to work alongside [**Faster ToME4**](https://te4.org/games/addons/tome/faster) (by `yutio888`):
- **Faster ToME4** optimizes runtime Lua behavior (save snapshot cloning, FBO GC stalls, particle/memory leaks, UI batching).
- **T-Engine4 Turbo** targets the **C engine startup, archive I/O, compression, and VM bottlenecks** that pure Lua addons cannot reach.

## Key Engine Optimizations

1. **PhysFS ZIP Persistent Shared Handle + Bulk Central Directory Parser (`src/physfs/archivers/zip.c`)**
   - Stock PhysicsFS 2.0 opens a brand-new OS file handle (`CreateFileW`/`CloseHandle`) on *every single file* opened inside a `.team` / `.teaac` / `.teaa` / `.teaz` archive, triggering thousands of Windows NTFS/AV filter hooks during startup MD5 checks and asset loads.
   - Replaced with a thread-safe persistent read-only handle per mounted archive, a single bulk read for the entire ZIP Central Directory (replacing `16*N` tiny syscalls + CRT `mktime` locks), single 30-byte local header reads, and a 64 KB decompression buffer.
2. **Cross-Reboot Thread-Safe LRU Decompression Cache (`src/physfs/archivers/zip.c`)**
   - Small read-only ZIP entries (`<= 512 KB`, e.g., `.lua` scripts, entity definitions, small tiles) are cached in a 48 MB reference-counted LRU table keyed by `(archive path hash, file length, mtime, entry name hash, crc, sizes)`.
   - Survives `PHYSFS_deinit` / `PHYSFS_init` module reboots (Main Menu -> Load Save) so identical `.team`/`.teaac`/`.teaa` files are served from memory with zero disk I/O and zero decompression, while preserving **bit-for-bit identical MD5 hashes** for online validation.
   - Configurable via `TE4_ZIP_CACHE_MB=<N>` or disabled via `TE4_NO_ZIP_CACHE=1`.
3. **SIMD `zlib-ng` (2.2.3, ZLIB_COMPAT) Replacing Legacy 2012 `zlib`**
   - Runtime-dispatched SSE2 / SSSE3 / SSE4.2 / PCLMULQDQ / AVX2 / AVX-512 acceleration for PhysFS archive decompression, `libpng` tileset decoding, `lzlib`, and savegame ZIP writing.
4. **Upgraded LuaJIT 2.1 + 4 GB Address Space (`/LARGEADDRESSAWARE`)**
   - Upgraded embedded VM from 2013 **LuaJIT 2.0.2** to modern **LuaJIT 2.1**.
   - Linked with `--large-address-aware` so the 32-bit drop-in binary can address up to 4 GB of RAM on 64-bit Windows instead of hitting the stock 2 GB wall, while remaining 100% compatible with game-shipped 32-bit DLLs (`OpenAL32.dll`, `te4-web.dll`, `libcef.dll`, `discord-rpc.dll`).
5. **Fast Save Serialization & Configurable Compression (`src/serial.c`, `src/physfs.c`)**
   - Rewrote `lua_file_read` (pre-sized from `PHYSFS_fileLength`) and `lua_file_readline` (4 KB chunked `memchr` instead of 1-byte `PHYSFS_read` calls).
   - Span-batched `tbl_dump_string` and fixed buffer growth in `serial.c`.
   - Default background save ZIP compression set to `Z_BEST_SPEED (1)` (override via `TE4_SAVE_COMPRESSION=0..9`).
6. **Capped Particle Worker Threads & Buffered Logging (`src/particles.c`, `src/main.c`)**
   - Caps default particle threads to `min(nb_cpus - 1, 4)` instead of spawning 15+ separate LuaJIT VMs on high-core CPUs (which all tear down and recreate on every module reboot). Override with `--particle-threads <N>` or `TE4_PARTICLE_THREADS=<N>`.
   - Enables `NvOptimusEnablement` & `AmdPowerXpressRequestHighPerformance` exports so hybrid-GPU laptops prefer the discrete GPU.
   - Uses a 64 KB `te4_log.txt` buffer and adds `--no-log` / `TE4_NO_LOG=1`.

7. **Dynamic `te4-steam.dll` Runtime Bridge (`src/steam_bridge.c`)**
   - Contains **zero** closed-source Valve Steamworks SDK code; at runtime it dynamically resolves the C ABI exports of the game-shipped `te4-steam.dll` via `LoadLibraryA`.
   - Enables true **Steam one-click launch** with Steam status, Steam Overlay, Steam Achievements, Steam session-ticket auto-login, and Steam Cloud sync. Gracefully falls back when `te4-steam.dll` is absent (non-Steam builds).

## Benchmarks

Real-world measurement on Windows 11 (16-core Intel laptop, NVMe SSD, ToME4 1.7.6 with all 3 official DLCs + 10 addons, loading an existing character save without `--flush-stdout`):

| Metric / Archive | Stock `t-engine.exe` (LuaJIT 2.0.2 + zlib) | **T-Engine4 Turbo** (LuaJIT 2.1 + zlib-ng + PhysFS) | Speedup | MD5 Identical |
| :--- | ---: | ---: | ---: | :---: |
| `tome.team` (main module) | 1829 ms | **538 ms** | **3.40×** | ✅ |
| `orcs.teaac` (Embers of Rage) | 1494 ms | **642 ms** | **2.33×** | ✅ |
| `cults.teaac` (Forbidden Cults) | 608 ms | **225 ms** | **2.70×** | ✅ |
| `ashes-urhrok.teaac` (Ashes) | 219 ms | **78 ms** | **2.81×** | ✅ |
| `tome-possessors.teaa` | 43 ms | **15 ms** | **2.87×** | ✅ |
| `tome-items-vault.teaa` | 17 ms | **5 ms** | **3.40×** | ✅ |
| `tome-weekly-adventurer.teaa` | 43 ms | **23 ms** | **1.87×** | ✅ |
| `tome-audiomancy.teaa` | 24 ms | **12 ms** | **2.00×** | ✅ |
| **Total MD5 load (all 14 archives, cold start)** | **4289 ms** | **1554 ms** | **2.76×** | **14 / 14 ✅** |
| Particle worker VMs per boot/reboot | 15 VMs | **4 VMs** | **-73% VM init** | — |
| 32-bit Virtual Memory Limit | 2 GB | **4 GB (`LARGEADDRESSAWARE`)** | **2.0×** | — |
| Lua Errors on Real Save Load | 0 | **0** | — | — |

> On top of cold-start gains, the cross-reboot 48 MB LRU cache eliminates repeated decompression & I/O when transitioning from the main menu (`boot`) into a savegame (`tome`).

## Installation (Drop-in Replacement)

1. Back up your original `t-engine.exe` in your Tales of Maj'Eyal folder (e.g., rename to `t-engine.orig.exe`).
2. Copy the built `t-engine.exe` into the Tales of Maj'Eyal game directory alongside `OpenAL32.dll`, `bootstrap/`, and `game/`.
3. Recommended: also install [**Faster ToME4**](https://te4.org/games/addons/tome/faster) into `game/addons/`.

> **Note on Steam Integration:** Because `t-engine.exe` dynamically loads the game-shipped `te4-steam.dll` at runtime (without bundling any closed-source Steamworks SDK), replacing `t-engine.exe` in your Steam install preserves Steam one-click launch, Steam Overlay, Steam Achievements, Steam Cloud, and `profiles.te4.org` online validation.

## Building from Source (Windows MinGW 32-bit)

```bash
cmake -S . -B build-win32 -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_FLAGS="-m32 -O2" \
  -DCMAKE_CXX_FLAGS="-m32 -O2" \
  -DCMAKE_ASM_FLAGS="-m32" \
  -DCMAKE_EXE_LINKER_FLAGS="-m32" \
  -DCMAKE_RC_FLAGS="--target=pe-i386"
cmake --build build-win32 --parallel
```

## License

All engine source code in this repository is licensed under **GNU GPL v3.0** (see [COPYING](COPYING)), derived from T-Engine4 1.7.6 by Nicolas Casalini ("DarkGod"). No proprietary game artwork, tilesets, fonts, or audio assets are included in this repository.
