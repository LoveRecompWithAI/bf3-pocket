# Debugging

## Where the logs are

| Where | What |
|---|---|
| iPhone: `Files ▸ On My iPhone ▸ BF3App ▸ bf3_diagnostic.log` | Main log (boot, `[diag]` lines, OOMs, `tex-fallback`, stutters, end-of-run reports) |
| iPhone: `bf3_vulkan_metal_trace.log` | Vulkan/Metal trace |
| Linux build | stderr, or `BF3_TRACE_LOG_PATH` |

When you open an issue, **attach `bf3_diagnostic.log`**. It contains the device, iOS version, preset and every
`[diag]` event.

Useful strings to grep:

| String | Meaning |
|---|---|
| `MmAllocatePhysicalMemoryEx OOM` | Guest physical arena exhausted → pools too big ([`MEMORY_MAP.md`](MEMORY_MAP.md)) |
| `NtAllocateVirtualMemory OOM` | Guest virtual heap exhausted |
| `tex-fallback` | Texture sampled before it was streamed in; placeholder used |
| `arena-overflow` | Per-frame draw arena too small for this frame |
| `initfs-cfg` | Config patch generated (shows preset and cache key) |
| `unimplemented:` | A kernel import with only a logging stub was reached |

## Environment variables

Read through `runtime/env.h`: a flag is on when set to anything but empty or `0`. On iOS they are set by the launcher;
on Linux export them before running. `grep -rn '"MW2_' runtime` finds the consumer of any of them.

**Performance & pacing**

| Variable | Effect |
|---|---|
| `MW2_TARGET_FPS` (30), `MW2_VBLANK_HZ` (60) | Target frame rate / emulated vblank rate |
| `MW2_FPS_LIMIT` | Host-side frame limiter |
| `MW2_STUTTERS=1` | Stutter detector ([`KNOWN_ISSUES.md`](KNOWN_ISSUES.md)) |
| `MW2_TRACE_PACING=<file>` | Timeline of ring consumer / title threads |
| `MW2_TIME_RENDER`, `MW2_REPORT`, `MW2_REPORT_EVERY` | Render timing and periodic reports |
| `MW2_ASYNC_PIPELINES`, `MW2_NO_PIPELINE_LIBRARIES` | Toggle async compile / pipeline libraries |
| `MW2_SHADER_CACHE`, `MW2_PIPELINE_CACHE` | On-disk caches |
| `MW2_RECORD_THREAD`, `MW2_USE_SHADOW`, `MW2_WATCH`, `MW2_WATCH_REPORTS` | Recorder thread, write-watch shadow and its reports |
| `MW2_TEXTURE_BUDGET_MB`, `MW2_ARENA_MB` | Texture cache budget / per-frame arena size |

**Rendering debug**

| Variable | Effect |
|---|---|
| `MW2_NO_CULL`, `MW2_NO_DEPTH_TEST`, `MW2_NO_MSAA`, `MW2_MSAA` | Force state to isolate a bug |
| `MW2_ONLY_SHADER`, `MW2_SKIP_SHADER` | Draw only / skip one shader (by hash) |
| `MW2_MARK_EMPTY=1` | Paint textures uploaded from empty memory magenta |
| `MW2_DUMP_SHADERS`, `MW2_DUMP_TEXTURES(_RAW/_AFTER)`, `MW2_DUMP_TARGETS`, `MW2_DUMP` | Dump shaders/textures/targets to disk |
| `MW2_DUMP_FRAMES`, `MW2_DUMP_FRAME_EVERY`, `MW2_SCREENSHOTS`, `MW2_SCREENSHOT_AT` | Frame/screenshot capture |
| `MW2_TRACE_DRAWS(_AFTER)`, `MW2_TRACE_PASSES`, `MW2_TRACE_FRAME`, `MW2_TRACE_SHADER_*` | Draw / pass / shader tracing |
| `MW2_RENDERDOC`, `MW2_RENDERDOC_OUT` | In-app RenderDoc capture (`third_party/renderdoc`) |
| `MW2_FLASH_*` | "Flash hunt": find which draw causes a flash |

**Game/BF3 specific**

| Variable | Effect |
|---|---|
| `BF3_INITFS_PATH` | Use this `initfs_Xenon` instead of the patched one |
| `BF3_RAW_INITFS` | Skip the config patcher entirely (test stock settings) |
| `BF3_CMDLINE_EXTRA` | Extra Frostbite command-line / console variables |
| `BF3_RUN_SECONDS` | Exit after N seconds (automated runs) |
| `BF3_TEST_TRANSITION_LEVEL`, `BF3_TEST_TRANSITION_FRAME` | Auto level transition test |
| `BF3_FLIGHT_RECORDER`, `BF3_HEAVY_CENSUS` | GPU/memory flight recorder; heavy census |
| `BF3_DUMP_MEMEXPORT_UCODE` | Dump MemExport microcode |
| `BF3_TRACE_LOG_PATH` | Log destination |
| `MW2_INPUT_LOG`, `MW2_INPUT_SCRIPT` | Log / script gamepad input |
| `MW2_NO_AUDIO`, `MW2_TRACE_XMA` | Audio off / XMA trace |
| `MW2_TRACE_FILES` | File I/O trace (`kernel/files.cpp`) |

## Live telemetry from the phone

`tools/ios_usb_debug.py` connects over **USB (usbmuxd, port 28333)** or LAN to the launcher's telemetry bridge
(`launcher.m`: ring buffer of recent log, up to 4 clients) and streams the log live, sends commands and pulls
files. Run `python3 tools/ios_usb_debug.py --help`.

## Linux build for fast iteration

The same `CMakeLists.txt` builds a Linux x86-64 executable (`bf3`, Vulkan + optional SDL3). GPU and kernel work is much
faster to iterate there with RenderDoc. Recompiled code is built with `-mavx2 -mfma` and `MW2_TRACE_INDIRECT=1` (reports
bad indirect calls).

## Typical diagnoses

- **Black 3D, menus fine** → physical address arithmetic (see `MEMORY_MAP.md`), or occlusion culling reading zeros.
- **SIGBUS at `+0x38D0`** in `sub_83D287D0` / `sub_83D2C8F0` → `WorldRender.XenonOutdoorLightTilingEnable` set to 0.
- **Triangle stretched across the screen** → stale dynamic vertex ring served from a cache; check write-watch /
  `renderer_arena.cpp` copy lifetime (copies must not outlive a draw).
- **Freeze at level load** → `bf3_transition.cpp` watchdog output; look for `Client::allowLoad` / `ServerLoad`.
