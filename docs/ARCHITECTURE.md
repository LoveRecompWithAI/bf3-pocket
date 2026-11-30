# Architecture

This is the map for anyone who wants to continue the work. Every source file is listed with what it does.
Line counts: `runtime/` ≈ 4.5k, `kernel/` ≈ 8.4k, `gpu/` ≈ 7.4k, `gpu/vulkan/` ≈ 24.7k, `apu/` ≈ 1.8k.

> Note on naming: the runtime descends from [mw2-recompiled-ios](https://github.com/vrcnx/mw2-recompiled-ios)
> (Modern Warfare 2). Many switches, macros and log tags still say `MW2_*`. They are the same on BF3.
> BF3-specific code is in files/functions prefixed `bf3_` / `bf3::`.

## 1. The big picture

```
 XEX binaries ──XenonRecomp──▶ C++ (one function per PPC function, big-endian aware)
                                         │ compiled -mcpu=apple-a18 (iOS) or -mavx2 (Linux)
                                         ▼
 ┌───────────────────────────── the process ─────────────────────────────┐
 │ guest address space: 4 GiB mmap reservation, guest A  ==  host base+A │
 │                                                                       │
 │  guest threads  ──imports──▶ runtime/kernel   (Nt/Mm/Ke/Ex/Rtl/Vd/Xam)│
 │       │                                                               │
 │       └─ writes PM4 packets into a ring buffer in guest memory        │
 │                         │                                             │
 │            runtime/gpu/command_processor.cpp (ring consumer thread)   │
 │                         │ register file + draws                       │
 │            runtime/gpu/vulkan/*  (translate, cache, record, present)  │
 │                         ▼                                             │
 │                MoltenVK ─▶ Metal ─▶ screen                            │
 └───────────────────────────────────────────────────────────────────────┘
```

### Boot flow

1. iOS: `ios/Sources/BF3App/BF3App.swift` and `BF3Launcher/main.m` start the app; `launcher.m` locates the game
   folder (`DirectoryHasBF3Files`: needs `BF.Main.xex` + `Data/layout.toc`), shows the install help screen when
   missing, then calls `bf3_ios_run(gameRoot, xexDir)`.
2. `runtime/main.cpp` `Run()` → `GuestMain()`: `guest::Initialise()` reserves the 4 GiB space and aliases the
   physical bank; `kernel::Initialise(gameRoot)` mounts the virtual devices (`d:`, `game:`, `dvd:`, `cache:`,
   `hdd:`); `bf3_xex.cpp` loads the three XEX images (`Default.xex` launcher, `BF.Main.xex`, `Engine.BuildInfo.xex`)
   into guest memory and builds function tables; `bf3::InstallTransitionHooks()` installs engine hooks.
3. The launcher module's `_xstart` (`0x82017B98`) runs as the first guest thread. It calls `XexLoadImage("BF.Main.xex")`
   which `bf3_kernel.cpp` serves from the already-loaded module; control passes to the Frostbite 2 entry
   (`BF3_MAIN_ENTRY`/export ordinal 1).
4. Frostbite boots, reads `Data/layout.toc`, `initfs_Xenon` (patched on the fly by `files.cpp`), the `.sb`/`.toc`
   bundles, and starts issuing GPU work.

## 2. Guest address space

See [`MEMORY_MAP.md`](MEMORY_MAP.md). Short version: image at `0x82D80000`, virtual heaps below `0xA0000000`,
**512 MB physical RAM at `0xA0000000..0xC0000000` aliased at `0xC0000000..0xE0000000`**.

## 3. Source map

### `runtime/` (top level)

| File | Role |
|---|---|
| `main.cpp` | Process entry (`Run`, `GuestMain`, `bf3_ios_run`). Creates guest threads, wires subsystems, runs the watchdog. |
| `title.h` | **Title constants**: Title ID `0x45410950`, base/size/code range/function table/entry of all 3 XEX modules. If an address looks wrong, start here. |
| `guest.h`, `guest_memory.{h,cpp}` | Guest address space: 4 GiB `mmap`, `guest::Translate`, `GuestPtr<T>`, physical aperture aliasing (Mach `vm_map` on Apple, `memfd` on Linux). |
| `bf3_xex.{h,cpp}` | XEX2 loader: decrypt/decompress (via XenonUtils `xex_patcher`), relocations, module list, export ordinals (`XexGetProcedureAddress`), `EnsureModuleAttached`. |
| `bf3_transition.{h,cpp}` | Hooks on Frostbite level/movie transition functions: heals a lock-free Dekker race between `Client::allowLoad`/`Server` side, instruments transitions, stall watchdog. |
| `bf3_stubs.cpp` | Hand-written BF3-specific stubs/overrides of engine functions. |
| `stubs_generated.cpp` | **Generated** by `tools/gen_stubs.py`: logging stub for every kernel import no kernel file implements. Do not edit by hand. |
| `platform.{h,cpp}` | Host abstraction: windows/input/clock/paths. Save dir (`SaveRoot()`), timing. |
| `settings.{h,cpp}` | User settings (quality presets 0/1/2 for shader, post-process, particles, view distance, texture level). Presets feed the `initfs` patcher. |
| `crash.{h,cpp}` | Signal handlers, `RequestExit`, crash/fault report. Also lets the memory watch handle protection faults. |
| `diagnostics.h`, `log.h`, `counter.h`, `report.{h,cpp}` | Logging macros (`LOGI/LOGW/LOGE`), `diag::kOn` compile switch (`BF3_DIAGNOSTICS`), counters, end-of-run reports. |
| `env.h` | `MW2_*`/`BF3_*` env var helpers (`env::Flag/Text/Number/Real`). |
| `frame_rate.h` | FPS counter (HUD, 1 % low). |
| `stutters.{h,cpp}` | **Stutter detector** (`MW2_STUTTERS=1`): finds duplicated frames, attributes time to seven cost buckets, marks with pad Y / F7. Start here for the stutter problem. |
| `pacing_trace.{h,cpp}` | `MW2_TRACE_PACING=<file>`: timeline of ring consumer batches/swaps and title thread waits. |
| `watchpoint.{h,cpp}` | Guest address watchpoints for debugging memory corruption. |
| `mmio_hook.h` | Force-included in recompiled code: intercepts loads/stores to MMIO windows (GPU registers `0x7FC80000`, XMA `0x7FEA0000`). |
| `display_shape.h`, `field_of_view.h`, `image_move.h`, `player.h`, `signin.h`, `console.h`, `engine.h`, `words_hash.h` | Small shared headers: aspect/FOV handling, sign-in state, hashing for texture/set keys, etc. |
| `menu/menu.h` | In-game overlay menu data. |
| `online/service.{h,cpp}` | Offline "online" service stubs (the campaign only needs profile/session answers). |

### `runtime/kernel/` (Xbox 360 kernel & XAM)

| File | Role |
|---|---|
| `kernel.{h,cpp}` | **Heaps** (`Heap` class: high-virtual, low-virtual, physical), `AllocateGuest/AllocatePhysical`, `ToPhysical/FromPhysical`, TLS template + per-thread KPCR/KTHREAD blocks, time-stamp bundle, `CallGuest`, APC delivery. |
| `memory.cpp` | `NtAllocateVirtualMemory`, `MmAllocatePhysicalMemoryEx`, `MmFreePhysicalMemory`, queries. Invalidates GPU caches when physical ranges are (re)allocated. Clears Frostbite's poisoned arena page-map entries. |
| `physical.h` | Helpers for the physical bank. |
| `files.cpp` | `NtCreateFile/NtReadFile/…`, case-insensitive path resolution with directory cache, mmap'd read-only assets, **SuperBundle prewarming**, and the **`initfs_Xenon` config patcher** (streaming pool sizes, LOD, vegetation, DVD simulation off). Cache key `initfs_Xenon_v23_cfg<preset>`. |
| `threads.cpp` | Thread creation, affinity/priority mapping to iOS QoS, thread-name handling. |
| `sync.cpp`, `sync_objects.cpp` | Events, semaphores, mutants, critical sections, waits (`KeWaitForMultipleObjects`, `NtWaitForSingleObjectEx`), DPC-ish primitives. |
| `objects.{h,cpp}` | Kernel handle table and object types (`Event`, `Semaphore`, `FileObject`, …). |
| `video.cpp` | `Vd*` calls: ring buffer setup, front buffer, swap, `VdSwap`, `MmGetPhysicalAddress`, GPU interrupt/callback delivery. |
| `input.cpp` | `XamInputGetState` etc. mapped to the host gamepad. |
| `audio.cpp` | `XAudio*` imports and XMA context plumbing (calls `runtime/apu`). |
| `content.cpp` | XContent packages, saves, cache device. |
| `profile.cpp` | Gamertag/profile, stats, settings. |
| `net.cpp` | XNet/Winsock import stubs. |
| `xam.cpp`, `misc.cpp`, `bf3_kernel.cpp` | XAM UI/notification stubs; misc exports; **BF3 specific**: `XexLoadImage/XexGetModuleHandle`, pools, `RtlRaiseException` (SetThreadName), printf family, `MmMapIoSpace`, `XamGetExecutionId`. |

### `runtime/gpu/` (Xenos front end)

| File | Role |
|---|---|
| `gpu.{h,cpp}`, `internal.h` | GPU init/shutdown, ring buffer state, interrupts, shared internal types. |
| `command_processor.cpp` | **PM4 parser**: consumes the ring, executes type-0/2/3 packets (`SET_CONSTANT`, `DRAW_INDX`, `EVENT_WRITE`, `MEM_WRITE`, `WAIT_REG_MEM`, `INDIRECT_BUFFER`, `SWAP`, …). `WaitRegMem` timing is tuned here. |
| `registers.h` | Xenos register file, constant windows, `TextureFetch` helpers (`BaseAddress()`, `Format()`, …). |
| `texture.{h,cpp}` | Texture reading from guest memory: untiling, endian swap, mip layout, 3D/cube, **format conversion** (including CTX1/format 60 → `ExpandCtx1`, DXT3A, 16-bit float clamp), **unstreamed-texture placeholders** (`tex-fallback`, relevant for the fern issue). |
| `memory_watch.{h,cpp}` | **Write-watch shadow** of the physical bank via `mprotect` + fault handler (Xenia style). Lets draws read vertex data in place instead of copying. Tracks pages as Never/Loose/Arming/Watched. |
| `arena.cpp` | Frame arena helpers. |
| `census.cpp` | Heavy diagnostic census (`BF3_HEAVY_CENSUS`). |
| `fast_memexport_9b32.inc` | **MemExport** fast path for the vertex shader `9B32…` (skinning / foliage / terrain), executed on the CPU with 4-slice parallelism. |

### `runtime/gpu/vulkan/` (renderer)

| File | Role |
|---|---|
| `shader_translator.{h,cpp}` | **Xenos microcode → SPIR-V** translator (ALU/fetch/export clauses, predication, vertex fetch, texture fetch, format-dependent unpack like `isFmt8`). The biggest and most delicate file. |
| `spirv.{h,cpp}` | Minimal SPIR-V module builder used by the translator. |
| `xenos_ucode.h`, `bindings.h` | Microcode encodings; the fixed descriptor layout every translated shader shares (no reflection needed). |
| `pipeline.{h,cpp}` | Vulkan device/queue, pipeline layout, pipeline cache and compile queue (`PipeCompiler` thread with QoS). |
| `renderer.{h,cpp}`, `renderer_state.h` | Renderer core and shared state `g`. |
| `renderer_draw.cpp` | Draw call assembly: state → pipeline key, index/vertex setup, rectlists/quads/primitives. |
| `renderer_arena.cpp` | Per-draw **constants, vertex data and indices** copied into the per-frame arena (`WriteConstants`, rect-list expansion, shadow serving). |
| `renderer_pipelines.cpp`, `renderer_libraries.cpp` | Pipeline creation, async compile, Vulkan pipeline libraries (vertex-input/fragment-output split). |
| `renderer_targets.cpp`, `renderer_resolve.cpp` | Render target (EDRAM emulation) management and **resolves** (copy to texture, exp bias). |
| `renderer_frame.cpp` | Frame begin/end, submission, swapchain hand-off, fences. |
| `renderer_diagnostics.cpp` | Draw tracing, stats. |
| `texture_cache.{h,cpp}`, `texture_formats.{h,cpp}` | Guest texture → `VkImage` cache: signing/invalidation by write-watch, staging/upload slots, eviction budget, sampler cache, descriptor-set cache, fallbacks. |
| `image_memory.{h,cpp}` | Device memory sub-allocation for images. |
| `presenter.{h,cpp}`, `display_table.{h,cpp}` | Swapchain presentation and frame pacing against the display. |
| `menu_overlay.{h,cpp}` | FPS / stats / debug overlay. |
| `capture.{h,cpp}`, `recorder.{h,cpp}`, `gpu_flight_recorder.{h,cpp}` | Screenshot/RenderDoc capture, command recording thread, "flight recorder" ring of recent GPU/memory events (`BF3_FLIGHT_RECORDER`). |
| `util.h` | Small helpers. |

### `runtime/apu/`

`audio.{h,cpp}` host audio output; `xma.{h,cpp}` XMA2 decoding through `third_party/ffmpeg-xenia`.

### `ios/`

| File | Role |
|---|---|
| `Package.swift`, `xtool.yml` | SwiftPM + `xtool` packaging (bundle id `io.bf3recomp.ios`). |
| `Info.plist`, `BF3.entitlements` | Landscape only, file sharing on, game mode; **extended virtual addressing** + **increased memory limit**. |
| `Sources/BF3Launcher/launcher.m` | UIKit launcher: game folder detection/install screen, FPS badge, USB/LAN telemetry bridge, log export (`bf3_diagnostic.log`). |
| `Sources/BF3Launcher/seed_shader_cache.h` | Embedded shader-cache seed (see `docs/BUILDING.md` on regenerating). |
| `Sources/BF3App`, `BF3Entry` | Swift app entry. |
| `build_ipa.sh` | CMake/Ninja cross-compile + `xtool dev build --ipa`. |

### `recomp/`

`bf3_main.toml`, `buildinfo.toml`, `default_launcher.toml`: **switch-table (jump table) data** from XenonAnalyse for each module.
`bf3.toml`, `bf3_func_bounds.txt`: recompiler configuration and manually fixed function boundaries.
`ppc*/ppc_context.h`, `ppc_config.h`: recompiled-code ABI (register context, which registers are locals). The generated
`ppc_recomp.*.cpp` are **not** in this repository.

## 4. Threading model

| Thread | Source | Notes |
|---|---|---|
| Guest threads | `kernel/threads.cpp` | One host thread per guest thread; priorities mapped to QoS. |
| GPU ring consumer | `gpu/command_processor.cpp` | Executes PM4 and calls the renderer. Paced against vblank. |
| Recorder | `vulkan/recorder.cpp` | Records Vulkan command buffers (`MW2_RECORD_THREAD`). |
| `PipeCompiler` | `vulkan/pipeline.cpp` | Compiles pipelines in the background (QoS raised). |
| Presenter | `vulkan/presenter.cpp` | Acquire/present, frame pacing. |
| Audio | `apu/audio.cpp` | XMA decode + output. |
| Watchdog / telemetry | `main.cpp`, `launcher.m` | Stall detection, USB/LAN log bridge. |

## 5. Frame life cycle

1. Guest builds command buffers and pokes the ring write pointer (`VdSwap`, ring doorbell via MMIO hook).
2. Consumer reads packets; register writes update the register file with **stamps** (`StampOf`), enabling cheap "did this
   constant window change" checks.
3. On `DRAW`: translate/lookup shaders (`shader_translator`), lookup/create pipeline, resolve textures
   (`texture_cache` + `texture.cpp`), copy constants/vertices into the arena (`renderer_arena.cpp`) or serve them from the
   write-watch shadow.
4. `EVENT_WRITE` resolve → `renderer_resolve.cpp` copies EDRAM targets to textures.
5. `SWAP` → `renderer_frame.cpp` submits the frame, `presenter.cpp` presents on the next vblank.

## 6. Conventions

- Recompiled functions are `PPC_FUNC(name)`; kernel imports are `PPC_FUNC(__imp__Name)` with args in `ctx.r3..r10`,
  return in `ctx.r3`.
- Guest memory is big-endian: use `be32`, `be64`, `GuestPtr<T>()` from `guest.h` instead of raw pointers.
- Don't allocate Vulkan objects per frame; pools are fixed at load.
- New diagnostics go behind `diag::kOn` / `MW2_DIAGNOSTICS` so release builds stay free.
