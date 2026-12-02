// C++20, xenos_gpu.cpp, Xenos GPU -> Metal framebuffer & Vd* bridge
#include "xenon_runtime.h"
#include "guest_memory.h"
#include "ppc/ppc_recomp_shared.h"

#include <atomic>
#include <cstring>
#include <vector>

namespace {

constexpr uint32_t kFbWidth = 1280;
constexpr uint32_t kFbHeight = 720;
std::vector<uint8_t> g_framebuffer(kFbWidth * kFbHeight * 4, 0);
std::atomic<uint64_t> g_gpu_frames{0};

} // namespace

extern "C" {

const uint8_t* bf3_gpu_get_framebuffer(uint32_t* out_width, uint32_t* out_height) {
    if (out_width) *out_width = kFbWidth;
    if (out_height) *out_height = kFbHeight;
    return g_framebuffer.data();
}

} // extern "C"

void __imp__VdInitializeEngines(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 1;
}

void __imp__VdSetDisplayMode(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void __imp__VdInitializeRingBuffer(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void __imp__VdEnableRingBufferRPtrWriteBack(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void __imp__VdSetGraphicsInterruptCallback(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void __imp__VdSwap(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t fb_guest_addr = ctx.r3.u32;
    if (fb_guest_addr && xenon::guest_base()) {
        std::memcpy(g_framebuffer.data(), xenon::guest_to_host(fb_guest_addr), g_framebuffer.size());
    }
    g_gpu_frames.fetch_add(1, std::memory_order_relaxed);
    ctx.r3.u64 = 0;
}
