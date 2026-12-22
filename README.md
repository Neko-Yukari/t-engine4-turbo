# T-Engine4 Turbo (1.7.6)

A performance-focused Windows build and C/C++ engine fork of **T-Engine4 (v1.7.6)** for *Tales of Maj'Eyal (ToME4)*.

**T-Engine4 Turbo** targets the **C/C++ engine bottlenecks** of T-Engine4 1.7.6: rendering backend, windowing/audio stack, archive I/O, compression, serialization, and VM memory footprint.

## Key Engine Optimizations

1. **Native Vulkan 1.1 Backend & Unified RHI (`src/rhi/`)**
   - Implements a unified Rendering Hardware Interface supporting **Vulkan 1.1** (default on Vulkan-capable GPUs, preferring discrete GPUs) and **OpenGL 2.1+** (selectable via `--renderer auto|vulkan|opengl`).
   - Built-in **GLSL 1.10 → 450 / SPIR-V transpiler** (`glslang`) with `std140` layout reflection verification and an atomic on-disk cache (`%USERPROFILE%\T-Engine\4.0\shader_cache_vk\`), avoiding repeated shader compilation across launches.
   - Uses `RGBA8 + D16_UNORM` offscreen rendering (half the depth VRAM of D32/D24S8), a **16 MB GPU image memory sub-allocator** (keeping live `VkDeviceMemory` allocations well under NVIDIA's 4096 cap even with 10,000+ textures), **growable per-frame descriptor pools**, a **per-frame async staging ring** for stutter-free 2D texture uploads, zero-copy row-pitched uploads, native NPOT textures (without the legacy 64 MB static scratch buffer), dirty-state filtering, and quad batching.
   - Disallows driver-forced exclusive fullscreen on Windows (`VK_EXT_full_screen_exclusive` / `VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT`) and hands off `oldSwapchain` during recreation for seamless borderless Alt-Tab.
2. **Modern Windowing, Audio, Chinese IME & Input (`src/main.c`, `src/music.c`, `src/windows/manifest.xml`)**
   - Statically links **SDL2 2.30.10**, **SDL2_image (libpng)**, **SDL2_ttf**, and **OpenAL-Soft (WASAPI)** with zero extra runtime DLLs.
   - Embeds a **Per-Monitor-V2 DPI** & long-path manifest; enables Windows 11 immersive dark title bars; creates the initial window hidden until resolution setup finishes (eliminating startup resize flashes); uses in-place borderless/fullscreen transitions without recreating the window or GPU context; leaves desktop hardware gamma untouched when fullscreen shader gamma is active.
   - **Smart Windows Chinese IME support**: detaches Win32 IME (`ImmAssociateContextEx`) outside free-text inputs while keeping `WM_CHAR` ASCII bindings (`>`, `<`, inventory hotkeys) working cleanly; re-attaches IME and tracks the candidate window to focused `Textbox` / `DebugConsole` widgets; splits multi-character UTF-8 IME commits per codepoint so backspace and CEF deduplication behave correctly.
   - High-resolution mouse wheel / trackpad accumulation (`preciseX`/`preciseY` and `SDL_MOUSEWHEEL_FLIPPED`), microsecond-precision hybrid sleep + spin-wait frame pacer, optional `--fps <N>` / `TE4_FPS` cap, and single-threaded OpenAL audio without redundant startup device enumeration.
3. **PhysFS ZIP Shared Handle, Bulk Directory Parser & Cross-Reboot LRU Cache (`src/physfs/archivers/zip.c`)**
   - Replaces per-entry OS file handles with a thread-safe persistent read-only handle per mounted archive, a single bulk read for the entire ZIP Central Directory, single 30-byte local header reads, and a 64 KB decompression buffer.
   - Caches small read-only ZIP entries (`<= 512 KB`, such as `.lua` scripts, entity definitions, and small tiles) in a cross-reboot 20 MB thread-safe LRU table keyed by archive metadata, entry hash, CRC, and sizes.
   - Survives `PHYSFS_deinit` / `PHYSFS_init` module reboots (Main Menu → Load Save) with zero disk I/O and zero decompression while preserving **bit-for-bit identical MD5 hashes** for online validation.
4. **SIMD `zlib-ng` (2.2.3) & Fast Save Serialization (`src/serial.c`, `src/physfs.c`)**
   - Runtime-dispatched SSE2 / SSSE3 / SSE4.2 / PCLMULQDQ / AVX2 / AVX-512 acceleration for PhysFS archive decompression, `libpng` tileset decoding, `lzlib`, and savegame ZIP writing.
   - Pre-sized `lua_file_read`, 4 KB chunked `memchr` `lua_file_readline`, span-batched `tbl_dump_string`, and `Z_BEST_SPEED (1)` default background save ZIP compression.
5. **Updated LuaJIT 2.0 (`v2.0` HEAD) & 4 GB Address Space (`/LARGEADDRESSAWARE`)**
   - Ships an updated **LuaJIT 2.0 (`BCDUMP_VERSION=1`, `\x1bLJ\x01`)** runtime for low memory overhead and **100% bidirectional savefile bytecode compatibility** with official ToME4 1.7.6.
   - Linked with `--large-address-aware` so the 32-bit binary can address up to 4 GB of RAM on 64-bit Windows while staying compatible with game-shipped 32-bit DLLs (`OpenAL32.dll`, `te4-web.dll`, `libcef.dll`, `discord-rpc.dll`, `te4-steam.dll`).
6. **Capped Particle Workers & Buffered Logging (`src/particles.c`, `src/main.c`)**
   - Caps default particle worker threads to `min(nb_cpus - 1, 4)` to avoid spawning excessive LuaJIT VMs on high-core CPUs during every module reboot.
   - Exports `NvOptimusEnablement` and `AmdPowerXpressRequestHighPerformance` for hybrid-GPU laptops.
   - Buffers `te4_log.txt` writes with a 64 KB buffer.
7. **Dynamic `te4-steam.dll` Runtime Bridge (`src/steam_bridge.c`)**
   - Contains **zero** closed-source Valve Steamworks SDK code; resolves the C ABI exports of the game-shipped `te4-steam.dll` at runtime via `LoadLibraryA`.
   - Preserves Steam one-click launch, Steam Overlay, Steam Achievements, Steam session-ticket auto-login, Steam Cloud sync, and `te4.org` online hash validation. Gracefully falls back when `te4-steam.dll` is absent.
8. **C↔Lua Lifetime & Concurrency Fixes (`src/particles.c`, `src/map.c`, `src/shaders.c`, `src/core_lua.c`)**
   - Pins Lua references (`luaL_ref`) for particle `texture`, `shader`, and `sub` systems and map `default_shader`; clears dangling `pdls_head` entries in `particles_free` and `obj->shader` in `map_object_free`.
   - Enforces consistent `pt->lock → ps->lock` ordering in `particles_free` and `thread_particle_die`, checks particle buffers under `ps->lock` in `particles_draw`, and pins map objects across display callbacks.
   - Fixes Lua stack leaks in `display_map_quad` / `map_object_set_move_anim` and guards `program_free` and `gl_fbo_posteffects` against null/non-userdata shaders.
9. **Zone-Switch, Cache & Save-Path Optimizations (`src/rhi/rhi_vk.c`, `src/img_cache.c`, `src/bc_cache.c`, `src/serial.c`, `src/core_lua.c`)**
   - Batches off-frame Vulkan 2D texture uploads (`DeferTexUpload`, soft flush at 24 MB / 512 ops) instead of per-tile synchronous `vkQueueSubmit` + `vkWaitForFences` stalls.
   - Adds a 192 MB on-demand decoded ABGR8888 image LRU cache (`TE4_IMG_CACHE_MB`), with optional low-priority background prewarming for `/data/gfx/shockbolt/*` tiles (off by default; `TE4_IMG_PREWARM=1` enables).
   - Adds a 32 MB thread-safe LuaJIT bytecode LRU cache (`TE4_BC_CACHE_MB`) hooked into `luaL_loadfilex`.
   - Formats Lua numbers on the C stack during save serialization (eliminating temporary Lua strings), hoists `TE4_SAVE_COMPRESSION` out of the save-thread loop, and encodes savefile thumbnails (`cur.png`) with `PNG_FILTER_NONE` + 2×2 box downsampling (leaving F12 screenshots unchanged).

## Benchmarks

### Save Load & Memory Footprint

Measured on Windows 11 (Intel Iris Xe laptop, NVMe SSD, ToME4 1.7.6 with all 3 official DLCs + addons, loading a real character save):

| Build | Load / Boot Time | Working Set | Peak WS | Private RAM | Virtual Size |
| :--- | ---: | ---: | ---: | ---: | ---: |
| Stock `t-engine.exe` | 27.4 s (load) | 696.7 MB | 719.4 MB | 624.9 MB | 1170.2 MB |
| **T-Engine4 Turbo (OpenGL RHI)** | **6.96 s** (boot) / **11.0 s** (load) | **498.1 MB** (-28.5%) | **557.2 MB** (-22.5%) | **406.4 MB** (-35.0%) | **922.7 MB** (-21.2%) |
| **T-Engine4 Turbo (Vulkan 1.1, warm cache)** | **7.54 s** (boot) | **322.9 MB** (-53.7%) | **553.7 MB** (-23.0%) | **243.0 MB** (-61.1%) | **822.3 MB** (-29.7%) |

- On Vulkan 1.1, the atomic `.spvcache` disk cache cuts `shader_compile_total` (32 calls) from `87.23 ms` (cold) to **`4.44 ms`** (warm).
- Static UI parity (OpenGL vs Vulkan 1.1): **59.92 dB** PSNR on minimap, **57.51 dB** on stats text, and **59.46 dB** on bottom hotbar.
- Verified on a desktop **NVIDIA GeForce RTX 4080 SUPER** with Steam integration enabled: `SteamAPI init => OK`, `[MODULE] All hashes validation: true`, `Private 479.0 MB`, `0` Lua errors.

### Cold-Start Archive MD5 Loading

Windows 11, NVMe SSD, ToME4 1.7.6 with all 3 official DLCs + 10 addons:

| Metric / Archive | Stock `t-engine.exe` | **T-Engine4 Turbo** (`zlib-ng` + PhysFS) | Speedup | MD5 Identical |
| :--- | ---: | ---: | ---: | :---: |
| `tome.team` (main module) | 1829 ms | **538 ms** | **3.40×** | Yes |
| `orcs.teaac` (Embers of Rage) | 1494 ms | **642 ms** | **2.33×** | Yes |
| `cults.teaac` (Forbidden Cults) | 608 ms | **225 ms** | **2.70×** | Yes |
| `ashes-urhrok.teaac` (Ashes) | 219 ms | **78 ms** | **2.81×** | Yes |
| `tome-possessors.teaa` | 43 ms | **15 ms** | **2.87×** | Yes |
| `tome-items-vault.teaa` | 17 ms | **5 ms** | **3.40×** | Yes |
| `tome-weekly-adventurer.teaa` | 43 ms | **23 ms** | **1.87×** | Yes |
| `tome-audiomancy.teaa` | 24 ms | **12 ms** | **2.00×** | Yes |
| **Total MD5 load (14 archives)** | **4289 ms** | **1554 ms** | **2.76×** | **14 / 14** |
| Particle worker VMs per boot/reboot | 15 VMs | **4 VMs** | **-73% VM init** | — |
| 32-bit Virtual Memory Limit | 2 GB | **4 GB (`LARGEADDRESSAWARE`)** | **2.0×** | — |

### Zone-Switch & Save Pipeline (`v1.7.6-turbo.6` vs `v1.7.6-turbo.7`)

Measured on Windows 11 (Intel Iris Xe laptop, NVMe SSD, ToME4 1.7.6, automated `wilderness → endless_rift+sanctuary → trollmire → eidolon-plane → saveGame() + forceWait()` on a Lv 24 save):

| Metric | `turbo.6` | **`turbo.7`** | Delta |
| :--- | ---: | ---: | ---: |
| Total benchmark wall time | 18.06 s | **16.63 s** | **-7.9%** |
| `Game.changeLevelReal` (4 transitions) | 5,169 ms | **4,564 ms** | **-11.7%** |
| `zone_wilderness` | 1,951 ms | **1,586 ms** | **-18.7%** |
| `zone_endless_rift_sanctuary` | 792 ms | **624 ms** | **-21.2%** |
| `class.save` (5,722 calls) | 326 ms | **198 ms** | **-39.3%** |
| `Savefile.saveObject` (11 calls) | 3,015 ms | **2,633 ms** | **-12.7%** |
| `collectgarbage("collect")` (16 calls) | 1,563 ms | **1,390 ms** | **-11.1%** |
| `Entity.loadList` (270 calls) | 1,264 ms | **1,110 ms** | **-12.2%** |
| `cur.png` save thumbnail | 142,930 B | **23,669 B** | **-83.4%** |
| Peak Working Set | 561.2 MB | **778.2 MB** | +217 MB |

On the `turbo.7` run: `deferred_uploads=402` into `deferred_batches=46`, `IMG_CACHE hits=157 prewarmed=4664 used_mb=182.1`, `BC_CACHE hits=275 used_mb=14.54`, `validation_errors=0`.

In `v1.7.6-turbo.8`, image prewarming is opt-in (`TE4_IMG_PREWARM=1`, cutting ~135 MB Peak WS and eliminating boot-time PhysFS lock contention) and the LuaJIT build flag is fixed so `LJ_52=0` (Lua 5.1 `coroutine.running()` parity).

## CLI Options & Environment Variables

| Option / Variable | Description |
| :--- | :--- |
| `--renderer auto\|vulkan\|opengl` | Select graphics backend (`auto` prefers Vulkan 1.1 and falls back to OpenGL 2.1+). |
| `--fps <N>` / `TE4_FPS=<N>` | Override active frame rate cap (15–500 FPS). |
| `--vsync` | Enable vertical sync (`VK_PRESENT_MODE_FIFO_KHR` on Vulkan). |
| `--vk-validation` | Enable Vulkan validation / `VK_EXT_debug_utils` messenger logging. |
| `--no-steam` | Skip loading `te4-steam.dll` for offline/isolated runs. |
| `--particle-threads <N>` / `TE4_PARTICLE_THREADS=<N>` | Override particle worker thread count (default `min(nb_cpus - 1, 4)`). |
| `--no-log` / `TE4_NO_LOG=1` | Disable writing `te4_log.txt`. |
| `--profile-boot` | Print per-stage boot timing breakdown (`[PROFILE:boot]`). |
| `--dump-frame <path.png>` | Export a rendered gameplay frame to PNG. |
| `TE4_ZIP_CACHE_MB=<N>` | Override PhysFS ZIP LRU cache size in MB (default `20`). |
| `TE4_NO_ZIP_CACHE=1` | Disable PhysFS ZIP LRU cache. |
| `TE4_SAVE_COMPRESSION=<0..9>` | Override background save ZIP compression level (default `1`). |
| `TE4_IMG_CACHE_MB=<N>` | Override decoded RGBA image LRU cache size in MB (default `192`, `0` disables). |
| `TE4_IMG_PREWARM=1` | Enable optional low-priority background PNG prewarming (off by default). |
| `TE4_BC_CACHE_MB=<N>` | Override LuaJIT bytecode LRU cache size in MB (default `32`, `0` disables). |

## Installation (Drop-in Replacement)

1. Back up your original `t-engine.exe` in your Tales of Maj'Eyal folder (e.g., rename to `t-engine.orig.exe`).
2. Copy the built `t-engine.exe` into the Tales of Maj'Eyal game directory alongside `OpenAL32.dll`, `bootstrap/`, and `game/`.

> **Steam users:** Launch directly from Steam as usual. To force OpenGL instead of Vulkan, add `--renderer opengl` to Steam Launch Options.

## Building from Source (Windows MinGW 32-bit)

```bash
cmake -S . -B build-win32 -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_FLAGS="-O2 -Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-pointer-types -fcommon" \
  -DCMAKE_CXX_FLAGS="-O2 -include cstdint"
cmake --build build-win32 --parallel
```

## License

All engine source code in this repository is licensed under **GNU GPL v3.0** (see [COPYING](COPYING)), derived from T-Engine4 1.7.6 by Nicolas Casalini ("DarkGod"). No proprietary game artwork, tilesets, fonts, or audio assets are included in this repository.
