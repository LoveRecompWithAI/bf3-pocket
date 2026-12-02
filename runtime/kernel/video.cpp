// Vd* -- the kernel's video/GPU surface. These are the only calls between the
// title's statically linked D3D9 and the hardware, so they are where the
// command processor (gpu/) attaches.
#include "import_trace.h"
#include <ppc_recomp_shared.h>
#include "kernel.h"
#include "../guest.h"
#include "../log.h"
#include "../gpu/gpu.h"
#include "../display_shape.h"

namespace
{
    struct X_VIDEO_MODE
    {
        be32 displayWidth;
        be32 displayHeight;
        be32 isInterlaced;
        be32 isWidescreen;
        be32 isHiDef;
        be32 refreshRate;      // float bits
        be32 videoStandard;
        be32 unknown0x8A;
        be32 unknown0x01;
        be32 reserved[3];
    };

    constexpr uint32_t kDisplayWidth  = 1280;
    constexpr uint32_t kDisplayHeight = 720;

    uint32_t FloatBits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

    void FillVideoMode(X_VIDEO_MODE* m)
    {
        if (!m) return;
        m->displayWidth   = kDisplayWidth;
        m->displayHeight  = kDisplayHeight;
        m->isInterlaced   = 0;
        m->isWidescreen   = display::FourByThree() ? 0 : 1;
        m->isHiDef        = 1;
        m->refreshRate    = FloatBits(60.0f);
        m->videoStandard  = 1;          // NTSC
        m->unknown0x8A    = 0x8A;
        m->unknown0x01    = 0x01;
        m->reserved[0] = m->reserved[1] = m->reserved[2] = 0;
    }
}

// VdInitializeRingBuffer(physicalBase, log2(sizeBytes) - 3)
PPC_FUNC(__imp__VdInitializeRingBuffer)
{ BF3_TRACE_IMPORT("VdInitializeRingBuffer");
    gpu::SetRingBuffer(ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdEnableRingBufferRPtrWriteBack)
{ BF3_TRACE_IMPORT("VdEnableRingBufferRPtrWriteBack");
    gpu::SetReadPointerWriteBack(ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdSetGraphicsInterruptCallback)
{ BF3_TRACE_IMPORT("VdSetGraphicsInterruptCallback");
    gpu::SetInterruptCallback(ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdInitializeEngines)
{ BF3_TRACE_IMPORT("VdInitializeEngines");
    ctx.r3.u64 = 1;
}

PPC_FUNC(__imp__VdShutdownEngines) { BF3_TRACE_IMPORT("VdShutdownEngines"); ctx.r3.u64 = 0; }

PPC_FUNC(__imp__VdQueryVideoMode)
{ BF3_TRACE_IMPORT("VdQueryVideoMode");
    FillVideoMode(GuestPtr<X_VIDEO_MODE>(ctx.r3.u32));
    ctx.r3.u64 = 0;
}

// XGetVideoMode is XAM's view of the same structure.
PPC_FUNC(__imp__XGetVideoMode)
{ BF3_TRACE_IMPORT("XGetVideoMode");
    FillVideoMode(GuestPtr<X_VIDEO_MODE>(ctx.r3.u32));
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdQueryVideoFlags)
{ BF3_TRACE_IMPORT("VdQueryVideoFlags");
    // Widescreen | HiDef; the title only tests individual bits.
    ctx.r3.u64 = display::FourByThree() ? 0x00000002 : 0x00000003;
}

PPC_FUNC(__imp__VdGetCurrentDisplayInformation)
{ BF3_TRACE_IMPORT("VdGetCurrentDisplayInformation");
    // The first fields overlap XVIDEO_MODE; the rest is front-buffer geometry the
    // title does not read before a mode is set.
    if (auto* p = GuestPtr<be32>(ctx.r3.u32))
    {
        std::memset(p, 0, 0x60);
        FillVideoMode(reinterpret_cast<X_VIDEO_MODE*>(p));
    }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdGetCurrentDisplayGamma)
{ BF3_TRACE_IMPORT("VdGetCurrentDisplayGamma");
    if (auto* type = GuestPtr<be32>(ctx.r3.u32)) *type = 2;
    if (auto* gamma = GuestPtr<be32>(ctx.r4.u32)) *gamma = FloatBits(2.22222233f);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdSetDisplayMode)
{ BF3_TRACE_IMPORT("VdSetDisplayMode");
    ctx.r3.u64 = 0;
}

// VdSwap -- the title asks the kernel to build a present command list.
//
// The first argument is 64 dwords D3D9 reserved in its own command stream for
// the kernel's commands, between the frame's last resolve and the flip
// handshake. Left unwritten they hold whatever the arena held on its previous
// lap: zeros at first, then stale packets once it wraps, which the command
// processor walks straight into -- it swallowed the handshake and the title
// stopped a second into a level. Filled as Xenia fills them: a swap packet
// naming the front buffer, then type-2 no-ops. Xenia also writes the front
// buffer's fetch constant to slot 0 first; not here, where the renderer would
// take it for a texture binding.
PPC_FUNC(__imp__VdSwap)
{ BF3_TRACE_IMPORT("VdSwap");
    constexpr uint32_t kReservedDwords = 64;
    constexpr uint32_t kSwapSignature  = 0x53574150;               // 'SWAP'
    constexpr uint32_t kXeSwapPacket   = 0xC0000000u | (3u << 16) | (0x64u << 8);
    constexpr uint32_t kType2Nop       = 0x80000000u;
    if (auto* dwords = GuestPtr<be32>(ctx.r3.u32))
    {
        // The fetch constant D3D9 keeps in the front buffer's texture header:
        // base address in dword 1, size in dword 2.
        const auto* fetch = GuestPtr<be32>(ctx.r4.u32);
        const uint32_t frontBuffer = ctx.r8.u32 ? uint32_t(*GuestPtr<be32>(ctx.r8.u32)) : 0;
        const uint32_t size = fetch ? uint32_t(fetch[2]) : 0;
        uint32_t i = 0;
        dwords[i++] = kXeSwapPacket;
        dwords[i++] = kSwapSignature;
        dwords[i++] = frontBuffer ? kernel::ToPhysical(frontBuffer) : 0;
        dwords[i++] = fetch ? (size & 0x1FFF) + 1 : kDisplayWidth;
        dwords[i++] = fetch ? ((size >> 13) & 0x1FFF) + 1 : kDisplayHeight;
        while (i < kReservedDwords) dwords[i++] = kType2Nop;
    }
    gpu::Swap();
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdGetSystemCommandBuffer)
{ BF3_TRACE_IMPORT("VdGetSystemCommandBuffer");
    // A scratch buffer the title may append to; it is never submitted.
    static uint32_t buffer = 0;
    if (!buffer) buffer = kernel::AllocatePhysical(64 * 1024, 0x1000);
    if (auto* p = GuestPtr<be32>(ctx.r3.u32)) *p = buffer;
    if (auto* id = GuestPtr<be32>(ctx.r4.u32)) *id = 0;
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdSetSystemCommandBufferGpuIdentifierAddress) { BF3_TRACE_IMPORT("VdSetSystemCommandBufferGpuIdentifierAddress"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdCallGraphicsNotificationRoutines)           { BF3_TRACE_IMPORT("VdCallGraphicsNotificationRoutines"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdIsHSIOTrainingSucceeded)                    { BF3_TRACE_IMPORT("VdIsHSIOTrainingSucceeded"); ctx.r3.u64 = 1; }
PPC_FUNC(__imp__VdPersistDisplay)                             { BF3_TRACE_IMPORT("VdPersistDisplay"); ctx.r3.u64 = 1; }
PPC_FUNC(__imp__VdEnableDisableClockGating)                   { BF3_TRACE_IMPORT("VdEnableDisableClockGating"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdRetrainEDRAM)                               { BF3_TRACE_IMPORT("VdRetrainEDRAM"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdRetrainEDRAMWorker)                         { BF3_TRACE_IMPORT("VdRetrainEDRAMWorker"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__VdInitializeScalerCommandBuffer)              { BF3_TRACE_IMPORT("VdInitializeScalerCommandBuffer"); ctx.r3.u64 = 0; }

// This has to match the masking sequence the title also inlines, or the two
// disagree.
PPC_FUNC(__imp__MmGetPhysicalAddress) { BF3_TRACE_IMPORT("MmGetPhysicalAddress"); ctx.r3.u64 = kernel::ToPhysical(ctx.r3.u32); }
