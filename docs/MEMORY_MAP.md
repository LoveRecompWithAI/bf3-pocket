# Memory map

**Read this before touching any memory code.** The most expensive lesson of the project lives here.

## Guest address space (4 GiB, one `mmap` reservation)

Guest address `A` lives at host `base + A`. Defined in `runtime/guest_memory.h`, constants in `runtime/title.h`.

| Guest range | Size | What |
|---|---|---|
| `0x00000000..0x00010000` | 64 KB | Guard page (null dereference faults at the exact instruction) |
| `0x10000000..0x7EC00000` | 1772 MB | Low virtual heap (`g_lowHeap`): big allocations (≥ 8 MB) and spill-over |
| `0x7FC80000..0x7FD00000` | – | Xenos GPU register window (MMIO, intercepted by `mmio_hook.h`) |
| `0x7FEA0000..0x7FEB0000` | – | XMA register window |
| `0x82000000..0x820C0000` | – | `Default.xex` (launcher) image; function table at `0x82100000` |
| `0x82D80000..0x84260000` | 20.9 MB | `BF.Main.xex` image; function table `0x84260000..0x862AD488` |
| `0x89000000..0x89100000` | 1 MB | `Engine.BuildInfo.xex`; function table `0x89100000` |
| `0x89200000..0xA0000000` | 366 MB | High virtual heap (`g_highHeap`), primary heap |
| `0xA0000000..0xC0000000` | **512 MB** | **Physical RAM** (`g_phys`), "cached" window |
| `0xC0000000..0xE0000000` | 512 MB | **Same physical RAM, second window** (aliased) |

The two physical windows are one memory object mapped twice (Mach `mach_make_memory_entry_64` + `vm_map` on Apple;
`memfd_create` + two `mmap(MAP_SHARED|MAP_FIXED)` on Linux). A write through either window is visible in the other.
`gpu/memory_watch.cpp` protects **both** windows.

## Physical addresses

```cpp
// runtime/kernel/kernel.cpp
uint32_t kernel::ToPhysical(uint32_t va)   // retail Xbox 360 rule
{
    return (va & 0x1FFFFFFFu) + ((((va >> 20) + 0x200u) & 0x1000u));
}
uint32_t kernel::FromPhysical(uint32_t phys)
{
    uint32_t arena = guest::kPhysicalBase + phys;                          // 0xA0000000 + phys
    if (phys < (g_phys.HighWater() - guest::kPhysicalBase)) return arena;  // inside what was handed out
    uint32_t cached = 0x80000000u + phys;                                  // image / high heap
    if (cached >= 0x82000000u && cached < guest::kHeapEnd) return cached;
    return 0;
}
```

GPU fetch constants (textures, vertex buffers) carry **physical** addresses `0..0x1FFFFFFF`. The renderer converts
them with `FromPhysical`.

## The "1 GiB DevKit" mistake (do not repeat)

**Idea:** give the game 1 GiB of physical RAM (`0xA0000000..0xE0000000`), with `phys = va - 0x80000000`, to fit
bigger streaming pools and more foliage.

**Result:** every in-game 3D frame was black (menus fine).

**Why:** the game's *own* PowerPC code converts between physical and virtual addresses with retail constants. Examples
(all in `recomp/ppc/ppc_recomp.*.cpp`, i.e. regenerated from the XEX):

- `sub_83140EC8` (in-game software occlusion / visibility rasteriser), `sub_83157560` (dynamic vertex / skinning stream
  reader) and `sub_82FCA8C0` (D3D ring / resource lock) rebuild a cached virtual address from a physical one with
  `lis rX, 16384; subf rVA, rX, rPhys` (i.e. `phys + 0xC0000000` in 32-bit modular arithmetic) or use
  `lis r7, -16384` (`0xC0000000`) as a base register.
- With `phys` in `0x20000000..0x3FFFFFFF` that arithmetic produced `0xE0000000..0xFFFFFFFF`: unmapped memory, so
  culling read zeros (everything culled) and vertex streams read zeros.
- `sub_83139BF0` (`XGSetMemExportStreamConstantFromTexture`) masks addresses `< 0x80000000` with `0x1FFFFFFF`, stripping
  the extra bit and corrupting addresses in the extended range.

The game also never allocates above 512 MB itself (`highest physical allocation = 507 MB` in `sp_valley`), so extra
memory buys nothing unless the *game's* pools are enlarged, which is limited by the above.

**Rule:** keep the retail layout (512 MB physical, two windows). To use more memory, enlarge **host-side** pools
(texture cache budget, shader/pipeline caches, staging) and **do not** change guest physical addressing.

## Streaming pools (`runtime/kernel/files.cpp`)

The `initfs_Xenon` config is patched at open time (cache key `initfs_Xenon_v23_cfg<preset>`; bump it whenever you
change a patch). Pool sizes must fit **inside** the 512 MB guest arena together with everything else the engine
allocates physically (render targets, vertex/index heaps, audio, animation).

| Preset (`txLvl`/`vdLvl`) | `TextureStreaming.PoolSize` | `MeshStreaming.PoolSize` | `VisualTerrain.TextureLevelOffset` |
|---|---|---|---|
| 2 (high) | 85000 | 72000 | 1 |
| 1 (medium) | 80000 | 68000 | 1 |
| 0 (low) | 70000 | 60000 | 1 |

Sizes are in KB. Raising them to 340000 / 185000 (tried) exceeded the arena: `MmAllocatePhysicalMemoryEx` OOMs
(look for `[diag] ERROR: MmAllocatePhysicalMemoryEx OOM` in the log) and textures stop loading.

Other tuned CVars: undergrowth/3D-tree density and distance (`VegetationSystem.*`, `VisualTerrain.MeshScattering*`),
`TerrainStreaming.DataLoadJobCount`, `Occlusion.MaxTriangleCount`, `Core.HttpDvdSimulation 0`. Beware:
`WorldRender.XenonOutdoorLightTilingEnable` **must stay 1** (0 skips an allocation that two functions dereference
unconditionally, giving a SIGBUS).

## Debugging memory

- `kernel::ReportMemory()` prints each heap's in-use / free / high-water at exit (needs `BF3_DIAGNOSTICS`).
- `MW2_WATCH`, `watchpoint.cpp`: watch a guest address.
- `BF3_FLIGHT_RECORDER`: ring of recent guest memory ops (`NoteGuestMemoryOp`), dumped on crash.
