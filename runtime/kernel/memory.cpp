// Nt*VirtualMemory / Mm* -- guest memory management over the heaps in kernel.cpp.
#include "import_trace.h"
#include <ppc_recomp_shared.h>
#include "kernel.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include "../guest.h"
#include "../bf3_xex.h"
#include "../gpu/vulkan/renderer.h"
#include "../gpu/vulkan/gpu_flight_recorder.h"
#include "../gpu/vulkan/texture_cache.h"
#include "../log.h"

namespace
{
    constexpr uint32_t X_MEM_COMMIT  = 0x00001000;
    constexpr uint32_t X_MEM_RESERVE = 0x00002000;
    constexpr uint32_t X_MEM_RELEASE = 0x00008000;

    // Frostbite 2 tracks 64 KB pages (va >> 16) -> MemoryArena* in 0x84043BC8.
    // Pages poisoned with 0xFFFFFFFE (-2) on arena teardown cause sub_830113C8
    // to return NULL if the OS heap later reuses the 64 KB page.
    void ClearPoisonedArenaMapPages(uint32_t va, uint32_t bytes)
    {
        if (!bytes || !guest::Base()) return;
        constexpr uint32_t kArenaPageMap = 0x84043BC8u;
        const auto* mainMod = bf3::MainModule();
        if (!mainMod || !mainMod->imageSize ||
            kArenaPageMap < mainMod->imageBase ||
            kArenaPageMap + 0x40000u > mainMod->imageBase + mainMod->imageSize)
            return;
        const uint32_t firstPage = va >> 16;
        const uint32_t lastPage = uint32_t(
            std::min<uint64_t>(uint64_t(va) + bytes - 1u, 0xFFFFFFFFull) >> 16);
        for (uint32_t page = firstPage; page <= lastPage; ++page)
        {
            be32* slot = GuestPtr<be32>(kArenaPageMap + page * 4u);
            if (*slot == 0xFFFFFFFEu) *slot = 0u;
        }
    }
}

PPC_FUNC(__imp__NtAllocateVirtualMemory)
{ BF3_TRACE_IMPORT("NtAllocateVirtualMemory");
    auto* basePtr = GuestPtr<be32>(ctx.r3.u32);
    auto* sizePtr = GuestPtr<be32>(ctx.r4.u32);
    uint32_t type = ctx.r5.u32;

    if (!basePtr || !sizePtr) { ctx.r3.u64 = X_STATUS_INVALID_PARAMETER; return; }

    uint32_t requested = *sizePtr;
    uint32_t wanted    = *basePtr;
    uint32_t size = (requested + 0xFFF) & ~0xFFFu;
    if (!size) { ctx.r3.u64 = X_STATUS_INVALID_PARAMETER; return; }

    // A commit onto an existing reservation just succeeds in place.
    if (wanted && (type & X_MEM_COMMIT) && !(type & X_MEM_RESERVE))
    {
        *sizePtr = size;
        ctx.r3.u64 = X_STATUS_SUCCESS;
        return;
    }

    // Reserve on 64 KB boundaries and 64 KB multiples so distinct virtual slabs
    // never share a 64 KB slot (va >> 16) in Frostbite's arena page table.
    const auto t0 = std::chrono::steady_clock::now();
    const uint32_t allocSize = (size + 0xFFFFu) & ~0xFFFFu;
    uint32_t addr = kernel::AllocateGuest(allocSize, 0x10000);
    if (!addr)
    {
        std::fprintf(stderr, "[diag] ERROR: NtAllocateVirtualMemory OOM (%u bytes)\n", size);
        std::fflush(stderr);
        LOGW("NtAllocateVirtualMemory: out of guest heap (%u bytes)", size);
        ctx.r3.u64 = X_STATUS_NO_MEMORY;
        return;
    }

    ClearPoisonedArenaMapPages(addr, allocSize);
    const uint64_t tookUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count());
    bf3::ftrace::NoteGuestMemoryOp("VirtAlloc", addr, allocSize, tookUs);
    *basePtr = addr;
    *sizePtr = size;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtFreeVirtualMemory)
{ BF3_TRACE_IMPORT("NtFreeVirtualMemory");
    // (BaseAddress*, RegionSize*, FreeType, DebugMemory). A decommit keeps the
    // reservation, which here is the allocation itself.
    auto* basePtr = GuestPtr<be32>(ctx.r3.u32);
    if (!basePtr) { ctx.r3.u64 = X_STATUS_INVALID_PARAMETER; return; }
    if (!(ctx.r5.u32 & X_MEM_RELEASE)) { ctx.r3.u64 = X_STATUS_SUCCESS; return; }
    const uint32_t va = *basePtr;
    const uint32_t freed = kernel::FreeGuest(va);
    if (freed) ClearPoisonedArenaMapPages(va, freed);
    ctx.r3.u64 = freed ? X_STATUS_SUCCESS : X_STATUS_INVALID_PARAMETER;
}

PPC_FUNC(__imp__NtQueryVirtualMemory)
{ BF3_TRACE_IMPORT("NtQueryVirtualMemory");
    // X_MEMORY_BASIC_INFORMATION; report the whole heap as committed and RW.
    auto* info = GuestPtr<be32>(ctx.r4.u32);
    if (info)
    {
        info[0] = guest::kHeapBase;                       // BaseAddress
        info[1] = guest::kHeapBase;                       // AllocationBase
        info[2] = 0x04;                                   // AllocationProtect = PAGE_READWRITE
        info[3] = guest::kHeapEnd - guest::kHeapBase;      // RegionSize
        info[4] = 0x1000;                                 // State = MEM_COMMIT
        info[5] = 0x04;                                   // Protect
        info[6] = 0x20000;                                // Type = MEM_PRIVATE
    }
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__MmAllocatePhysicalMemoryEx)
{ BF3_TRACE_IMPORT("MmAllocatePhysicalMemoryEx");
    uint32_t size      = ctx.r4.u32;
    uint32_t minAddr   = ctx.r6.u32;
    uint32_t maxAddr   = ctx.r7.u32;
    uint32_t alignment = ctx.r8.u32 ? ctx.r8.u32 : 0x1000;
    // The console hands physical memory out in 64 KB pages (16 MB for the
    // largest requests), so a block is never at an odd 4 KB offset whatever
    // alignment the caller asked for -- and the title relies on it. MW2 takes
    // one 444 MB block for nearly all of its memory with alignment 0x1000, and
    // on a 4 KB boundary its own sub-allocators corrupt the script compiler's
    // data during level loads (docs/runtime.md).
    constexpr uint32_t kPageAlignment = 0x10000;
    if (alignment < kPageAlignment) alignment = kPageAlignment;
    const auto t0 = std::chrono::steady_clock::now();
    const uint32_t alignedSize = (size + 0xFFFFu) & ~0xFFFFu;
    uint32_t addr = kernel::AllocatePhysical(alignedSize, alignment);
    if (!addr)
    {
        std::fprintf(stderr,
            "[diag] ERROR: MmAllocatePhysicalMemoryEx OOM (%u bytes, align %u, range %08X..%08X; %u MB handed out)\n",
            size, alignment, minAddr, maxAddr,
            (kernel::PhysicalHighWater() - guest::kPhysicalBase) / (1024 * 1024));
        std::fflush(stderr);
        LOGW("MmAllocatePhysicalMemoryEx: out of physical heap (%u bytes, align %u, range %08X..%08X; %u MB already handed out)",
             size, alignment, minAddr, maxAddr,
             (kernel::PhysicalHighWater() - guest::kPhysicalBase) / (1024 * 1024));
    }
    else if (addr >= guest::kPhysicalBase && alignedSize)
    {
        ClearPoisonedArenaMapPages(addr, alignedSize);
        // Queue texture/primitive cache invalidation for the GPU ring thread rather
        // than mutating vk::textures::g.images unlocked from guest CPU threads.
        const uint32_t phys = addr - guest::kPhysicalBase;
        vk::renderer::InvalidatePhysicalRange(phys, alignedSize);
        const uint64_t tookUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0).count());
        bf3::ftrace::NoteGuestMemoryOp("PhysAlloc", phys, alignedSize, tookUs);
    }
    ctx.r3.u64 = addr;
}

PPC_FUNC(__imp__MmFreePhysicalMemory)
{ BF3_TRACE_IMPORT("MmFreePhysicalMemory");
    // (Type, BaseAddress)
    const auto t0 = std::chrono::steady_clock::now();
    const uint32_t va = ctx.r4.u32;
    const uint32_t freed = kernel::FreePhysical(va);
    if (freed && va >= guest::kPhysicalBase)
    {
        ClearPoisonedArenaMapPages(va, freed);
        const uint32_t phys = va - guest::kPhysicalBase;
        vk::renderer::InvalidatePhysicalRange(phys, freed);
        const uint64_t tookUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0).count());
        bf3::ftrace::NoteGuestMemoryOp("PhysFree", phys, freed, tookUs);
    }
    ctx.r3.u64 = 0;
}

// MmGetPhysicalAddress is in video.cpp, next to the Vd* calls that consume it.
PPC_FUNC(__imp__MmQueryAddressProtect) { BF3_TRACE_IMPORT("MmQueryAddressProtect"); ctx.r3.u64 = 0x04; }
PPC_FUNC(__imp__MmSetAddressProtect)   { BF3_TRACE_IMPORT("MmSetAddressProtect"); ctx.r3.u64 = 0; }

PPC_FUNC(__imp__MmQueryStatistics)
{ BF3_TRACE_IMPORT("MmQueryStatistics");
    auto* s = GuestPtr<be32>(ctx.r3.u32);
    if (s)
    {
        uint32_t total = guest::kPhysicalEnd - guest::kPhysicalBase;
        s[1] = total >> 12;   // TotalPhysicalPages (4 KB pages)
        s[2] = (guest::kPhysicalEnd - kernel::PhysicalHighWater()) >> 12;
    }
    ctx.r3.u64 = X_STATUS_SUCCESS;
}
