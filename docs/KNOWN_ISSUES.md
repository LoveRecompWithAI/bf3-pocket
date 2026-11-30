# Known issues

Three open problems, in priority order. For each: what you see, what we know, what we suspect, where to look, and
ideas to try. If you solve any of them, please open a PR. You will have made a lot of people very happy.

---

## 1. Frame-time stutter (priority #1)

**Symptom.** The game holds 30 FPS on average, but now and then a frame is displayed for two vblanks instead of one
(a "duplicated frame"). Small, regular, and annoying; most visible when turning the camera or entering a new area.
Pad **Y** (or **F7** on keyboard) puts a mark in the log so you can correlate "I felt it now" with a logged hitch.

**Measure it first.**

```bash
MW2_STUTTERS=1 MW2_TRACE_PACING=/tmp/pacing.txt ./bf3      # Linux build
# iOS: the app sets/reads the same variables; logs go to Documents/bf3_diagnostic.log
```

`runtime/stutters.cpp` logs each stutter with the time spent in seven cost buckets since the previous good frame
and prints a summary at exit:

| Bucket | Where it is timed | What it means |
|---|---|---|
| `translating shaders` | `vulkan/shader_translator.cpp` | First-use Xenos microcode → SPIR-V |
| `building pipelines` | `vulkan/renderer_pipelines.cpp`, `pipeline.cpp` | First-use `vkCreateGraphicsPipelines` on the draw path |
| `reading new textures` | `gpu/texture.cpp`, `vulkan/texture_cache.cpp` | Untile / decode / upload of a texture seen for the first time |
| `re-checking watched textures` | `gpu/memory_watch.cpp`, `texture_cache.cpp` | Signing/validation of textures whose pages were written |
| `waiting on the GPU` | `renderer_frame.cpp`, `texture_cache.cpp` (`vkWaitForFences`) | CPU blocked on a previous submission |
| `reading occlusion queries` | `renderer_resolve.cpp` / query code | Read-back of occlusion results |
| `executing ring batches` | `gpu/command_processor.cpp` | The consumer simply had a lot of PM4 to chew |

`MW2_TRACE_PACING` gives a microsecond timeline (`B/E` batch begin/end, swaps, thread waits) to see *which thread* is
late.

**What is already done to reduce it**

- Async pipeline compilation (`MW2_ASYNC_PIPELINES`), Vulkan pipeline libraries (`renderer_libraries.cpp`), the
  `PipeCompiler` thread at raised QoS, and an on-disk pipeline/shader cache (`MW2_SHADER_CACHE`, `MW2_PIPELINE_CACHE`).
- Write-watch shadow: vertex data in untouched pages is read in place (no per-draw copy).
- `Run4Slices` parallel `MemExport` fast path; `WaitRegMem` timing tuning; SuperBundle (`.sb`) prewarming so level
  data is page-resident before the engine reads it; DVD simulation disabled.
- Fixed-size pools, no per-frame Vulkan allocations.

**Suspects (unproven, roughly in order)**

1. **First-use pipeline creation** for state combinations not covered by the cache/libraries, causing a hitch the first
   time each combination is drawn. Try: capture all pipeline keys seen in a full mission and pre-create them during
   loading; widen the pipeline-library coverage; make a draw whose pipeline isn't ready *skip or use a fallback* instead
   of blocking.
2. **First-use shader translation** in the render path. Try: translate on a worker thread when the guest first uploads
   a shader (the register/`SET_SHADER` event), not at first draw; persist translated SPIR-V keyed by microcode hash.
3. **Texture uploads on the render thread** (decode + staging + `vkCmdCopyBufferToImage`) as the game streams.
   Try: decode on a worker pool, upload on a dedicated transfer queue, cap bytes/frame.
4. **Write-watch churn.** Pages rewritten every frame (dynamic vertex rings) hit `kLoose/kArming` cycles, costing
   `mprotect` + faults (the `g_strikes` back-off exists for this). Try: exclude known dynamic rings from
   watching; batch `mprotect`.
5. **Occlusion query read-back** stalling the CPU. Try: use results from frame N-2 / non-blocking availability.
6. **Memory pressure** (iOS jetsam / page-ins of memory-mapped bundles). Check `phys_footprint` in the log.

**How to prove a theory.** Run a mission with `MW2_STUTTERS=1`; if a bucket dominates the logged hitches, that's the
culprit. Please attach the stutter summary to your issue/PR.

---

## 2. Ferns / undergrowth that do not load

**Symptom.** Some **ferns, bushes and leaf cards** (alpha-cutout `DXT3/DXT5` vegetation) are missing or show a flat
placeholder, sometimes only until the texture streams in, sometimes forever.

**What we know**

- The engine streams these textures "on demand". When a texture's mips are still all-zero in guest memory,
  `gpu/texture.cpp` (`ReadTexture`, block "If base level 0 … is completely unpopulated") substitutes a placeholder and
  logs `[diag] tex-fallback: unstreamed WxH fmt=… base=… mip=…`. Grep your log for `tex-fallback` and look at the
  `spvalley_bushes_*` / `spvalley_trees_*` textures.
- The placeholder for unstreamed DXT3/DXT5 is deliberately an **opaque neutral colour** (`kDxt3Concrete`,
  `kDxt5Concrete`). A previous attempt that used *transparent* placeholders made unstreamed surfaces invisible and, with
  other changes, black. Don't go back to alpha 0 for the generic path.
- The streaming pools are bounded by the 512 MB guest arena (see [`MEMORY_MAP.md`](MEMORY_MAP.md)); too small a pool
  means eviction before use.

**Suspects**

1. The texture is *requested* but the streaming job never completes (pool full, `MaxPendingLoadCount`, or I/O not
   serviced).
2. The texture streams in **after** the host image was created and the texture cache doesn't notice (write-watch
   miss / signature unchanged). Look at `texture_cache.cpp` (`lateRestages`, `rereadRewritten`) and `memory_watch.cpp`.
3. Alpha handling on the translated shader side (alpha-to-coverage / alpha test with format-specific unpack: see
   `isFmt8` list in `shader_translator.cpp`).

**Try:** log per-texture stream completion vs. first bind; force a re-read when the page range is written after the
first bind; compare against a build with pools temporarily shrunk to see if eviction is involved.

---

## 3. A few RARE textures never load

**Symptom.** A handful of textures stay at low resolution/placeholder for the whole mission. Rare and mostly cosmetic.

**Suspects.** Same family as #2: (a) pool pressure, (b) a mip level that lands on pages the cache considers unchanged,
(c) a format the converter doesn't expand correctly (check `TextureFormatName` in the `tex-fallback` log line against
`texture_formats.cpp` / `texture.cpp`: CTX1 (60) is handled by `ExpandCtx1`; verify the `isFmt8` list in the shader
translator also covers it).

**Try:** `MW2_DUMP_TEXTURES=1` / `MW2_MARK_EMPTY=1` (paints textures uploaded from an empty block magenta) to identify
them in-world.

---

## Other things worth knowing

- **30 FPS is by design** (Frostbite 2 logic/physics are 30 Hz).
- Multiplayer isn't supported (campaign disc only).
- `ios/Sources/BF3Launcher/seed_shader_cache.h` is a stub in this repository (the real seed is derived from game
  shaders and cannot be redistributed); first launches therefore translate/compile more at run time. That makes
  first-run hitching worse than a seeded build.
