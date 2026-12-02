// Command buffers and their submission: the frame slots, the end of a frame,
// and the title's occlusion queries, which live and die with the render passes.
#include "renderer_state.h"
#include "gpu_flight_recorder.h"
#include "capture.h"
#include "presenter.h"
#include "texture_cache.h"
#include "../gpu.h"
#include "../../log.h"
#include "../../pacing_trace.h"
#include "../../report.h"

#ifdef MW2_HAVE_VULKAN

namespace
{
    std::atomic<float> g_liveFps{ 0.0f };
    std::atomic<float> g_live1PctLowFps{ 0.0f };
    std::atomic<float> g_liveFrameMs{ 0.0f };
    std::atomic<float> g_liveWorldFps{ 0.0f };
    std::atomic<float> g_liveCpuMs{ 0.0f };
    std::atomic<float> g_liveGpuMs{ 0.0f };
    std::atomic<int>   g_graphicsPreset{ 1 };   // 0 = Low, 1 = Medium, 2 = High
    std::atomic<int>   g_gfxShadows{ 1 };       // 0 = Low, 1 = Med, 2 = High
    std::atomic<int>   g_gfxPostProcess{ 1 };   // 0 = Low, 1 = Med, 2 = High
    std::atomic<int>   g_gfxParticles{ 1 };     // 0 = Low, 1 = Med, 2 = High
    std::atomic<int>   g_gfxViewDistance{ 1 };  // 0 = Low, 1 = Med, 2 = High
    std::atomic<int>   g_gfxTextures{ 1 };      // 0 = Low, 1 = Med, 2 = High
    std::atomic<int>   g_gfxAntiAliasing{ 1 };  // 0 = Off, 1 = FXAA, 2 = SMAA, 3 = TAA
    std::atomic<int>   g_gfxCulledDrawsLastFrame{ 0 };
    std::atomic<int>   g_pendingScalePct{ 0 };
    std::atomic<int>   g_activeScalePct{ 100 };
}

extern "C" float bf3_perf_fps() { return g_liveFps.load(std::memory_order_relaxed); }
extern "C" float bf3_perf_1pct_low_fps() { return g_live1PctLowFps.load(std::memory_order_relaxed); }
extern "C" float bf3_perf_frame_ms() { return g_liveFrameMs.load(std::memory_order_relaxed); }
extern "C" float bf3_perf_world_fps() { return g_liveWorldFps.load(std::memory_order_relaxed); }
extern "C" float bf3_perf_cpu_ms() { return g_liveCpuMs.load(std::memory_order_relaxed); }
extern "C" float bf3_perf_gpu_ms() { return g_liveGpuMs.load(std::memory_order_relaxed); }

extern "C" void bf3_debug_trigger_flash(const char* tag)
{
    vk::renderer::FlashSeen(tag ? tag : "usb_debug");
}

extern "C" void bf3_debug_trigger_capture(int frames)
{
    vk::capture::RequestNow(frames > 0 ? static_cast<unsigned>(frames) : 1u);
}

extern "C" void bf3_set_render_scale(int /*pct*/)
{
    // Render resolution is locked to 100% native at all times.
    g_activeScalePct.store(100, std::memory_order_relaxed);
    g_pendingScalePct.store(0, std::memory_order_relaxed);
}

extern "C" int bf3_get_render_scale()
{
    return 100;
}

extern "C" void bf3_set_gfx_shadows(int level)
{
    const int l = std::clamp(level, 0, 2);
    g_gfxShadows.store(l, std::memory_order_relaxed);
    LOGI("[diag] gfx: shadows=%d (scale=100%%)", l);
}
extern "C" int bf3_get_gfx_shadows() { return g_gfxShadows.load(std::memory_order_relaxed); }

extern "C" void bf3_set_gfx_postprocess(int level)
{
    const int l = std::clamp(level, 0, 2);
    g_gfxPostProcess.store(l, std::memory_order_relaxed);
    LOGI("[diag] gfx: postprocess=%d (scale=100%%)", l);
}
extern "C" int bf3_get_gfx_postprocess() { return g_gfxPostProcess.load(std::memory_order_relaxed); }

extern "C" void bf3_set_gfx_particles(int level)
{
    const int l = std::clamp(level, 0, 2);
    g_gfxParticles.store(l, std::memory_order_relaxed);
    LOGI("[diag] gfx: particles=%d (scale=100%%)", l);
}
extern "C" int bf3_get_gfx_particles() { return g_gfxParticles.load(std::memory_order_relaxed); }

extern "C" void bf3_set_gfx_viewdistance(int level)
{
    const int l = std::clamp(level, 0, 2);
    g_gfxViewDistance.store(l, std::memory_order_relaxed);
    LOGI("[diag] gfx: viewdistance=%d (scale=100%%)", l);
}
extern "C" int bf3_get_gfx_viewdistance() { return g_gfxViewDistance.load(std::memory_order_relaxed); }

extern "C" void bf3_set_gfx_textures(int level)
{
    const int l = std::clamp(level, 0, 2);
    g_gfxTextures.store(l, std::memory_order_relaxed);
    vk::textures::SetTextureQuality(l);
    LOGI("[diag] gfx: textures=%d (scale=100%%)", l);
}
extern "C" int bf3_get_gfx_textures() { return g_gfxTextures.load(std::memory_order_relaxed); }

extern "C" void bf3_set_gfx_aa(int mode)
{
    const int m = std::clamp(mode, 0, 3);
    g_gfxAntiAliasing.store(m, std::memory_order_relaxed);
    static const char* const kAaNames[4] = { "OFF", "FXAA", "SMAA", "TAA" };
    LOGI("[diag] gfx: antialiasing=%d (%s) applied live", m, kAaNames[m]);
}
extern "C" int bf3_get_gfx_aa() { return g_gfxAntiAliasing.load(std::memory_order_relaxed); }

extern "C" void bf3_note_gfx_culled_draws(int count)
{
    g_gfxCulledDrawsLastFrame.store(count, std::memory_order_relaxed);
}
extern "C" int bf3_get_gfx_culled_draws()
{
    return g_gfxCulledDrawsLastFrame.load(std::memory_order_relaxed);
}

extern "C" void bf3_set_graphics_preset(int preset)
{
    const int p = std::clamp(preset, 0, 2);
    g_graphicsPreset.store(p, std::memory_order_relaxed);
    g_gfxShadows.store(p, std::memory_order_relaxed);
    g_gfxPostProcess.store(p, std::memory_order_relaxed);
    g_gfxParticles.store(p, std::memory_order_relaxed);
    g_gfxViewDistance.store(p, std::memory_order_relaxed);
    g_gfxTextures.store(p, std::memory_order_relaxed);
    vk::textures::SetTextureQuality(p);
    g_activeScalePct.store(100, std::memory_order_relaxed);
    g_pendingScalePct.store(0, std::memory_order_relaxed);
    LOGI("[diag] gfx: preset=%d applied (shadows=%d post=%d particles=%d dist=%d tex=%d scale=100%%)",
         p, p, p, p, p, p);
}

extern "C" int bf3_get_graphics_preset()
{
    return g_graphicsPreset.load(std::memory_order_relaxed);
}

namespace vk::renderer::detail
{
    void DestroyResolvePool();
    void DiscardDeferredCbs();
    static std::atomic<bool> g_pendingLevelTransition{ false };
    // Frames the window keeps showing the last good picture after a mission purge,
    // while textures, virtual terrain and light tiles stream back in.
    std::atomic<int> g_postTransitionHold{ 0 };
}

void vk::renderer::NotifyLevelTransition(const char* levelName)
{
    LOGI("[diag] renderer: scheduled inter-mission GPU pool purge & cache flush for \"%s\"",
         levelName ? levelName : "");
    vk::renderer::detail::g_pendingLevelTransition.store(true, std::memory_order_release);
}

namespace vk::renderer::detail
{

    // Destroying an image the GPU may still use. Waiting for the device is not
    // enough on its own: it covers work already submitted, and the command buffer
    // being recorded -- a render pass open on the very view about to go, or a
    // copy out of it -- has not been. Destroying under it leaves that buffer
    // pointing at freed memory, and submitting it has the GPU write through
    // addresses nothing backs: the page faults every run of this runtime logged
    // until one of them hung the driver and took the machine down. So the open
    // buffer is finished and waited for first, and a fresh one is begun if the
    // caller was in the middle of recording. Commands the recorder thread has
    // not made yet name it too, so it is waited for as well.
    void RetireBeforeDestroy()
    {
        const bool wasRecording = g.recording;
        if (wasRecording) Submit(true);
        vk::record::Drain();
        // The queue is in order, so nothing is outstanding afterwards.
        vkDeviceWaitIdle(g.device);
        for (State::Slot& slot : g.slots) slot.inFlight = false;
        if (wasRecording) BeginFrame();
    }

    void DeferDestroy(State::RetiredResource res)
    {
        res.retireAfterSerial = g.submissionSerial + kFrameSlots + 1;
        g.retiredResources.push_back(res);
    }

    void ReapRetiredResources(bool forceAll)
    {
        if (!g.device || g.retiredResources.empty()) return;
        size_t keep = 0;
        for (size_t i = 0; i < g.retiredResources.size(); i++)
        {
            State::RetiredResource& r = g.retiredResources[i];
            if (!forceAll && g.completedSerial < r.retireAfterSerial)
            {
                if (keep != i) g.retiredResources[keep] = r;
                keep++;
                continue;
            }
            if (r.descSets[0] && r.descPool)
                vkFreeDescriptorSets(g.device, r.descPool, r.descSets[1] ? 2u : 1u, r.descSets);
            if (r.view) vkDestroyImageView(g.device, r.view, nullptr);
            if (r.extraView) vkDestroyImageView(g.device, r.extraView, nullptr);
            if (r.image) vkDestroyImage(g.device, r.image, nullptr);
            if (r.memory) vkFreeMemory(g.device, r.memory, nullptr);
            if (r.buffer) vkDestroyBuffer(g.device, r.buffer, nullptr);
            if (r.bufferMemory) vkFreeMemory(g.device, r.bufferMemory, nullptr);
        }
        g.retiredResources.resize(keep);
    }

    bool FinishedQuery(const State::PendingQuery& query)
    {
        if (query.serial > g.submissionSerial) return false;
        const State::Slot& slot = g.slots[query.slot];
        if (slot.serial != query.serial || !slot.inFlight) return true;
        return vk::record::Done(slot.queuedAt) &&
               vkGetFenceStatus(g.device, slot.fence) == VK_SUCCESS;
    }

    void ReadQuery(State::PendingQuery& query)
    {
        stutters::Timed timed(stutters::kQueryReads);
        uint64_t samples[kMaxGuestQueries]{};
        query.read = true;
        query.samples = 0;
        if (vkGetQueryPoolResults(g.device, g.guestQueries, query.first, query.count,
                                  sizeof(uint64_t) * query.count, samples, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)
            return;
        for (uint32_t i = 0; i < query.count; i++) query.samples += samples[i];
        query.samples = uint64_t(double(query.samples) * double(g.invScale) * double(g.invScale));
    }

    bool BeginFrame()
    {
        if (g.recording) return true;

        if (g_pendingLevelTransition.exchange(false, std::memory_order_acq_rel) && g.device)
        {
            uint32_t preLiveMB = 0, preBudgetMB = 0, preFail = 0, preEvict = 0, preFb = 0, preMemMB = 0;
            vk::textures::ReadExtendedStats(preLiveMB, preBudgetMB, preFail, preEvict, preFb, preMemMB);

            DrainAsyncPipelinesForLoad();
            vk::record::Drain();
            vkDeviceWaitIdle(g.device);
            DiscardDeferredCbs();
            for (State::Slot& s : g.slots) s.inFlight = false;
            for (auto& [key, target] : g.targets) DestroyTarget(target);
            g.targets.clear();
            InvalidateTargetCache();
            vk::textures::ForgetBorrowedViews();
            DestroyResolvePool();
            for (auto& [address, ring] : g.resolvedTo)
                for (Resolved& resolved : ring.copies)
                    if (resolved.memory)
                    {
                        if (resolved.view) vkDestroyImageView(g.device, resolved.view, nullptr);
                        if (resolved.gammaView) vkDestroyImageView(g.device, resolved.gammaView, nullptr);
                        if (resolved.image) vkDestroyImage(g.device, resolved.image, nullptr);
                        vkFreeMemory(g.device, resolved.memory, nullptr);
                    }
            g.resolvedTo.clear();
            ReapRetiredResources(true);
            vk::textures::PurgeForLevelTransition();
            vk::renderer::SaveCachesSoon();
            PersistCaches();

            uint32_t postLiveMB = 0, postBudgetMB = 0, postFail = 0, postEvict = 0, postFb = 0, postMemMB = 0;
            vk::textures::ReadExtendedStats(postLiveMB, postBudgetMB, postFail, postEvict, postFb, postMemMB);
            g_postTransitionHold.store(60, std::memory_order_relaxed);
            LOGI("[diag] renderer: mission transition purge complete (procMem %uMB -> %uMB, texLive %uMB -> %uMB)",
                 preMemMB, postMemMB, preLiveMB, postLiveMB);
        }

        if (const int wantedPct = g_pendingScalePct.exchange(0, std::memory_order_relaxed);
            wantedPct >= 25 && wantedPct <= 200)
        {
            auto gcdU32 = [](uint32_t a, uint32_t b) {
                while (b) { const uint32_t t = a % b; a = b; b = t; }
                return a ? a : 1u;
            };
            const uint32_t pct = uint32_t(wantedPct);
            const uint32_t div = gcdU32(pct, 100u);
            const uint32_t newNum = pct / div;
            const uint32_t newDen = 100u / div;
            g_activeScalePct.store(int(pct), std::memory_order_relaxed);
            if (newNum != g.scaleNum || newDen != g.scaleDen)
            {
                vk::record::Drain();
                vkDeviceWaitIdle(g.device);
                for (State::Slot& s : g.slots) s.inFlight = false;
                for (auto& [key, target] : g.targets) DestroyTarget(target);
                g.targets.clear();
                InvalidateTargetCache();
                vk::textures::ForgetBorrowedViews();
                DestroyResolvePool();
                for (auto& [address, ring] : g.resolvedTo)
                    for (Resolved& resolved : ring.copies)
                        if (resolved.memory)
                        {
                            if (resolved.view) vkDestroyImageView(g.device, resolved.view, nullptr);
                            if (resolved.gammaView) vkDestroyImageView(g.device, resolved.gammaView, nullptr);
                            if (resolved.image) vkDestroyImage(g.device, resolved.image, nullptr);
                            vkFreeMemory(g.device, resolved.memory, nullptr);
                        }
                g.resolvedTo.clear();
                ReapRetiredResources(true);
                g.scaleNum = newNum;
                g.scaleDen = newDen;
                g.scaleFloat = float(newNum) / float(newDen);
                g.invScale = float(newDen) / float(newNum);
                LOGI("renderer: live resolution scale switched to %u%% (%u/%u)", pct, newNum, newDen);
            }
        }

        // Round to the next slot and wait only if the GPU has not finished with
        // it. With three of them and a wait at the present, that is normally
        // already true and this costs nothing.
        g.slot = (g.slot + 1) % kFrameSlots;
        State::Slot& slot = g.slots[g.slot];
        if (!WaitForSlot(slot, "a frame slot's fence")) return false;
        if (g.timestampPool && slot.tsBegun && slot.tsEnded)
        {
            const uint32_t qBase = g.slot * State::kTimestampsPerSlot;
            uint64_t ts[State::kTimestampsPerSlot]{};
            uint64_t avail[State::kTimestampsPerSlot * 2]{};
            const VkResult qr = vkGetQueryPoolResults(
                g.device, g.timestampPool, qBase, State::kTimestampsPerSlot,
                sizeof(avail), avail, sizeof(uint64_t) * 2,
                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            if (qr == VK_SUCCESS || qr == VK_NOT_READY)
            {
                for (uint32_t i = 0; i < State::kTimestampsPerSlot; i++)
                    ts[i] = avail[i * 2] & g.timestampMask;
                if (avail[0 * 2 + 1] && avail[3 * 2 + 1])
                {
                    const uint64_t dTot = (ts[3] - ts[0]) & g.timestampMask;
                    const double totMs = double(dTot) * g.timestampPeriodNs / 1e6;
                    if (totMs >= 0.0 && totMs < 2000.0)
                    {
                        g.lastGpuTotalMs = totMs;
                        g.gpuSumTotalMs += totMs;
                        g.gpuTimedFrames++;
                        if (slot.tsWorld && slot.tsPost && avail[1 * 2 + 1] && avail[2 * 2 + 1])
                        {
                            const double offMs   = double((ts[1] - ts[0]) & g.timestampMask) * g.timestampPeriodNs / 1e6;
                            const double worldMs = double((ts[2] - ts[1]) & g.timestampMask) * g.timestampPeriodNs / 1e6;
                            const double postMs  = double((ts[3] - ts[2]) & g.timestampMask) * g.timestampPeriodNs / 1e6;
                            if (offMs >= 0.0 && offMs < 2000.0 && worldMs >= 0.0 && worldMs < 2000.0 &&
                                postMs >= 0.0 && postMs < 2000.0)
                            {
                                g.lastGpuOffMs = offMs;
                                g.lastGpuWorldMs = worldMs;
                                g.lastGpuPostMs = postMs;
                                g.gpuSumOffMs += offMs;
                                g.gpuSumWorldMs += worldMs;
                                g.gpuSumPostMs += postMs;
                            }
                        }
                    }
                }
            }
        }
        slot.tsBegun = slot.tsWorld = slot.tsPost = slot.tsEnded = false;
        NoteCompleted();
        ReapRetiredResources(false);
        if (g.frames > 0 && (g.frames % 120) == 0)
            SweepIdleResolveRings();
        g.arenaBase = slot.arenaBase;
        vk::textures::BeginUploads(g.slot);
        g.ended.clear();
        g.segment = 0;
        g.command = slot.buffers[0];
        vk::record::Into(g.command);
        const VkDevice device = g.device;
        const VkCommandPool pool = slot.commands;
        Record([=](VkCommandBuffer) { vkResetCommandPool(device, pool, 0); });
        BeginSegmentBuffer();
        if (g.timestampPool)
        {
            const VkQueryPool tsPool = g.timestampPool;
            const uint32_t qBase = g.slot * State::kTimestampsPerSlot;
            Record([=](VkCommandBuffer command) {
                vkCmdResetQueryPool(command, tsPool, qBase, State::kTimestampsPerSlot);
                vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, tsPool, qBase + 0);
            });
            slot.tsBegun = true;
        }
        if (g.guestQueries && !g.guestCounting &&
            g.guestQueryResetEnd + kGuestQueryChunk <= kGuestQueryRing &&
            g.guestQueryNext + kGuestQueryChunk / 2 > g.guestQueryResetEnd)
        {
            const uint32_t qFirst = g.guestQueryResetEnd;
            const uint32_t qLast  = qFirst + kGuestQueryChunk;
            bool blockedByInFlight = false;
            for (State::PendingQuery& query : g.pendingQueries)
            {
                if (!query.read && query.first < qLast && qFirst < query.first + query.count)
                {
                    if (FinishedQuery(query)) ReadQuery(query);
                    else { blockedByInFlight = true; break; }
                }
            }
            if (!blockedByInFlight)
            {
                const VkQueryPool qPool = g.guestQueries;
                Record([=](VkCommandBuffer command) {
                    vkCmdResetQueryPool(command, qPool, qFirst, kGuestQueryChunk);
                });
                g.guestQueryResetEnd = qLast;
            }
        }
        g.arenaUsed = 0;
        g.constantWindows[0].valid = g.constantWindows[1].valid = false;
        g.fetchBlock.valid = g.booleans.valid = g.loops.valid = false;
        g.recording = true;
        return true;
    }

    // Begins g.command. Set 2 is the arena as dwords and is the same for every
    // draw in the frame, so it is bound once a command buffer instead of eight
    // million times.
    void BeginSegmentBuffer()
    {
        const VkPipelineLayout layout = static_cast<VkPipelineLayout>(vk::pipeline::Layout());
        const VkDescriptorSet memorySet = g.memorySet;
        Record([=](VkCommandBuffer command) {
            VkCommandBufferBeginInfo begin{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (vkBeginCommandBuffer(command, &begin) != VK_SUCCESS)
                LOGW("renderer: a frame's command buffer would not begin");
            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
                                    bindings::kArenaSet, 1, &memorySet, 0, nullptr);
        });
        // A fresh command buffer remembers nothing.
        g.bound = State::Bound{};
        g.passOpen = false;
        g.needAttachmentBarrier = true;
        g.currentColourCount = 0;
        for (VkImageView& c : g.currentColours) c = VK_NULL_HANDLE;
        for (Target*& t : g.currentColourTargets) t = nullptr;
        g.currentDepth = VK_NULL_HANDLE;
        g.currentDepthTarget = nullptr;
        g.segmentDraws = false;
    }

    // The command processor is about to report the draws so far done
    // (vk::renderer::BeforeCompletion): the segment's textures are read for
    // the last time, and its draws closed off in a command buffer of their
    // own, so what is read after this reaches only the draws after it. The
    // submission goes on in the next command buffer, and is still one.
    void CloseSegment()
    {
        EndPass("segment");
        if (void* uploads = vk::textures::EndSegment())
            g.ended.push_back(static_cast<VkCommandBuffer>(uploads));
        g.ended.push_back(g.command);
        Record([](VkCommandBuffer command) {
            if (vkEndCommandBuffer(command) != VK_SUCCESS)
                LOGW("renderer: a segment's command buffer would not end");
        });
        State::Slot& slot = g.slots[g.slot];
        if (++g.segment >= slot.buffers.size())
        {
            // The recorder may be making calls into the pool's other buffers:
            // it has to be done with them before the pool is touched here.
            vk::record::Drain();
            VkCommandBufferAllocateInfo allocate{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
            allocate.commandPool = slot.commands;
            allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocate.commandBufferCount = kSegmentBuffers;
            const size_t had = slot.buffers.size();
            slot.buffers.resize(had + kSegmentBuffers);
            if (vkAllocateCommandBuffers(g.device, &allocate, slot.buffers.data() + had) != VK_SUCCESS)
                LOGE("renderer: no command buffers for another segment");
        }
        g.command = slot.buffers[g.segment];
        vk::record::Into(g.command);
        BeginSegmentBuffer();
        g.segments++;
    }

    // The title brackets the draws it wants counted with two EVENT_WRITE_ZPD
    // events, which can be minutes of draws apart in command-buffer terms and
    // can cross any number of render passes. A Vulkan occlusion query has to
    // begin and end inside one render pass instance, so the bracket becomes one
    // query per pass it covers and the counts are added up.
    void OpenGuestQuery()
    {
        if (!g.guestCounting || g.guestQueryOpen) return;
        if (!g.guestQueries || g.guestQueryCount >= kMaxGuestQueries) return;
        const VkQueryPool pool = g.guestQueries;
        const uint32_t query = g.guestQueryFirst + g.guestQueryCount;
        const VkQueryControlFlags flags =
            vk::pipeline::PreciseOcclusionQueries() ? VK_QUERY_CONTROL_PRECISE_BIT : 0;
        Record([=](VkCommandBuffer command) { vkCmdBeginQuery(command, pool, query, flags); });
        g.guestQueryOpen = true;
    }

    void CloseGuestQuery()
    {
        if (!g.guestQueryOpen) return;
        const VkQueryPool pool = g.guestQueries;
        const uint32_t query = g.guestQueryFirst + g.guestQueryCount++;
        Record([=](VkCommandBuffer command) { vkCmdEndQuery(command, pool, query); });
        g.guestQueryOpen = false;
    }

    void EndPass(const char* reason)
    {
        CloseGuestQuery();
        if (g.passOpen)
        {
            bf3::ftrace::NotePassEnd(reason);
            Record([](VkCommandBuffer command) {
                dispatch.endRendering(command);
                VkMemoryBarrier after{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
                after.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                      VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                after.dstAccessMask = kColourAccess | kDepthAccess | VK_ACCESS_TRANSFER_READ_BIT |
                                      VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
                vkCmdPipelineBarrier(command, kColourStages | kDepthStages,
                                     kColourStages | kDepthStages | VK_PIPELINE_STAGE_TRANSFER_BIT |
                                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                     0, 1, &after, 0, nullptr, 0, nullptr);
            });
            g.needAttachmentBarrier = false;
        }
        g.passOpen = false;
        g.currentColourCount = 0;
        for (VkImageView& c : g.currentColours) c = VK_NULL_HANDLE;
        for (Target*& t : g.currentColourTargets) t = nullptr;
        g.currentDepth = VK_NULL_HANDLE;
        g.currentDepthTarget = nullptr;
    }

    // `wait` when the CPU is about to read what the submission produced -- a
    // frame read back, an occlusion query's count -- or free what it uses.
    // Otherwise it is queued and the caller carries straight on, with up to
    // kFrameSlots submissions on the GPU at once. The window thread's copy of a
    // finished frame goes into the same queue after it, and the frame's last
    // barrier orders the two.
    //
    // The submission itself is the recorder thread's, after the commands before
    // it; the serial is the consumer's, counted here.
    bool Submit(bool wait)
    {
        Stopwatch watch(g.submitNanoseconds);
        if (!g.recording) return true;
        EndPass("submit");
        if (g.arenaUsed > g.arenaPeak) g.arenaPeak = g.arenaUsed;
        g.arenaBytesTotal += g.arenaUsed;
        g.recording = false;

        State::Slot& slot = g.slots[g.slot];
        const VkQueryPool tsPool = slot.tsBegun ? g.timestampPool : VK_NULL_HANDLE;
        const uint32_t tsEndIdx = g.slot * State::kTimestampsPerSlot + 3;
        if (tsPool) slot.tsEnded = true;
        // The last segment's textures are read for the last time, and its
        // uploads go just ahead of its draws, after the segments before.
        std::vector<VkCommandBuffer> buffers;
        buffers.swap(g.ended);
        if (void* uploads = vk::textures::EndSubmission())
            buffers.push_back(static_cast<VkCommandBuffer>(uploads));
        buffers.push_back(g.command);
        const VkDevice device = g.device;
        const VkQueue queue = g.queue;
        const VkFence fence = slot.fence;
        Record([=, buffers = std::move(buffers)](VkCommandBuffer command) {
            if (tsPool)
                vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, tsPool, tsEndIdx);
            const bool ended = vkEndCommandBuffer(command) == VK_SUCCESS;
            if (!ended) LOGW("renderer: a frame's command buffer would not end");
            VkSubmitInfo submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
            submit.commandBufferCount = uint32_t(buffers.size());
            submit.pCommandBuffers = buffers.data();
            std::lock_guard lock(vk::pipeline::QueueMutex());
            vkResetFences(device, 1, &fence);
            // Whatever happens the fence is signalled, or whoever waits for
            // this slot waits for ever.
            if (!ended || vk::pipeline::Failed(vkQueueSubmit(queue, 1, &submit, fence),
                                               "a frame's submission"))
                vkQueueSubmit(queue, 0, nullptr, fence);
        });
        slot.inFlight = true;
        slot.serial = ++g.submissionSerial;
        slot.queuedAt = vk::record::Position();
        g.submits++;
        if (!wait) return true;

        if (!WaitForSlot(slot, "a frame slot's fence")) return false;
        // One queue, submitted in order: this one being done says all of them are.
        for (State::Slot& other : g.slots) other.inFlight = false;
        return true;
    }

    bool WaitForSlot(State::Slot& slot, const char* what)
    {
        if (!slot.inFlight) return true;
        const auto waitBegan = std::chrono::steady_clock::now();
        stutters::Timed timed(stutters::kGpuWaits);
        vk::record::WaitFor(slot.queuedAt);
        report::Timed spent(report::kGpuWait);
        if (vk::pipeline::Failed(vkWaitForFences(g.device, 1, &slot.fence, VK_TRUE, UINT64_MAX),
                                 what))
            return false;
        const uint64_t waitedNs = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - waitBegan).count());
        g.fenceNanoseconds += waitedNs;
        bf3::ftrace::NoteFenceWait(what, uint32_t(&slot - g.slots), slot.serial, waitedNs / 1000u);
        slot.inFlight = false;
        return true;
    }

    // Asked once a submission rather than whenever it is wanted: a fence's
    // status is a system call, and the shadow wanted it for every draw that
    // touched a page the title keeps rewriting -- 7% of the consumer thread. A
    // value from a little earlier only makes the answer more cautious.
    void NoteCompleted()
    {
        uint64_t oldestRunning = UINT64_MAX;
        for (State::Slot& slot : g.slots)
            if (slot.inFlight && slot.serial < oldestRunning &&
                (!vk::record::Done(slot.queuedAt) ||
                 vkGetFenceStatus(g.device, slot.fence) != VK_SUCCESS))
                oldestRunning = slot.serial;
        g.completedSerial = oldestRunning == UINT64_MAX ? g.submissionSerial : oldestRunning - 1;
    }

    uint64_t CompletedSerial() { return g.completedSerial; }

    // The frame's image is complete in `present`: submit it, move the frame
    // counters on, look at it if asked to, and hand it to the window.
    void FinishFrame(VkImage present)
    {
        // The frame's image is complete in `present`: submit it, move the frame
        // counters on, look at it if asked to, and hand it to the window.
        const uint32_t frameArenaUsed = g.arenaUsed;
        static uint64_t s_prevArenaOverflows = 0;
        const uint32_t frameArenaOverflows = uint32_t(
            g.arenaOverflows >= s_prevArenaOverflows ? (g.arenaOverflows - s_prevArenaOverflows) : 0ull);
        s_prevArenaOverflows = g.arenaOverflows;
        const FrameReadBacks plan = PlanReadBacks();
        if (plan.Any()) RecordReadBack(present);
        if (!Submit(plan.Any())) { Skip("frame submission failed"); return; }
        g.frames++;
        vk::textures::NewFrame();

        // The title does not redraw the world every time it presents -- better than
        // half the frames of the training level are the interface over whatever the
        // last world pass left in EDRAM. The world pass is the only one drawn
        // multisampled (2x, 4x on the pass beside it; the interface is 1x) in both
        // executables, so a handful of multisampled draws says it happened. 200
        // draws into any target is the fallback for a device drawing at 1x.
        constexpr uint64_t kWorldDraws = 200;
        constexpr uint64_t kMultisampledDraws = 8;
        bool worldDrawn = false;
        uint64_t offscreenDraws = 0;
        uint64_t totalColourDraws = 0;
        for (auto& [key, target] : g.targets)
        {
            if (!target.depth)
            {
                totalColourDraws += target.colourDrawsThisFrame;
                if (key.baseTile != 0 || target.height != 720)
                    offscreenDraws += target.colourDrawsThisFrame;
                if (target.colourDrawsThisFrame >= kWorldDraws ||
                    (key.samples > 0 && target.colourDrawsThisFrame >= kMultisampledDraws))
                    worldDrawn = true;
            }
            target.colourDrawsThisFrame = 0;
        }
        if (offscreenDraws >= 64 || totalColourDraws >= 96) worldDrawn = true;
        pacing::Note(pacing::kFrame, worldDrawn ? 1 : 0);
        stutters::Finished(g.frames, worldDrawn);
        report::Frame(worldDrawn);
        NoteFrame(worldDrawn);
        PersistCaches();
        {
            static auto s_winStart = std::chrono::steady_clock::now();
            static auto s_profStart = s_winStart;
            static auto s_diagStart = s_winStart;
            static auto s_prevFrame = s_winStart;
            static uint32_t s_winTotal = 0, s_winWorld = 0;
            static uint32_t s_profTotal = 0, s_profWorld = 0;
            static uint32_t s_diagTotal = 0, s_diagWorld = 0;
            static double s_winMaxMs = 0.0, s_profMaxMs = 0.0, s_diagMaxMs = 0.0;
            static size_t s_prevShaders = 0, s_prevPipes = 0;
            static uint64_t s_prevTranslateUs = 0, s_prevCompileUs = 0;
            static uint64_t s_prevFenceNs = 0, s_prevPresentWaitNs = 0, s_prevResolves = 0;
            static uint64_t s_prevDraws = 0, s_prevPasses = 0;
            static uint32_t s_prevTexUploads = 0;
            static gpu::PerfSnapshot s_prevCp{};

            static size_t s_profPipes0 = 0;
            static uint64_t s_profDraws0 = 0, s_profPasses0 = 0, s_profResolves0 = 0;
            static uint64_t s_profPipeBinds0 = 0, s_profTexBinds0 = 0, s_profArena0 = 0, s_profArenaOver0 = 0;
            static uint64_t s_profFenceNs0 = 0, s_profPresentWaitNs0 = 0, s_profTargets0 = 0;
            static uint32_t s_profArenaMaxKB = 0;
            if ((g.arenaUsed >> 10) > s_profArenaMaxKB) s_profArenaMaxKB = g.arenaUsed >> 10;
            static uint32_t s_profTexUp0 = 0, s_profDescSets0 = 0;
            static uint64_t s_profTexRef0 = 0;
            static uint64_t s_profGpuFrames0 = 0;
            static double s_profGpuTot0 = 0.0, s_profGpuOff0 = 0.0, s_profGpuWorld0 = 0.0, s_profGpuPost0 = 0.0;
            static gpu::PerfSnapshot s_profCp0{};
            static bool s_profInit = false;

            const auto now = std::chrono::steady_clock::now();
            const double dtMs = std::chrono::duration<double, std::milli>(now - s_prevFrame).count();
            s_prevFrame = now;
            bf3::ftrace::EndFrame(g.frames, worldDrawn, dtMs,
                                  g.lastGpuTotalMs, g.lastGpuOffMs, g.lastGpuWorldMs, g.lastGpuPostMs,
                                  frameArenaUsed, frameArenaOverflows);

            const gpu::PerfSnapshot curCp = gpu::ReadPerfSnapshot();
            uint32_t curTexUp = 0, curDescSets = 0;
            uint64_t curTexRef = 0;
            vk::textures::ReadStats(curTexUp, curDescSets, curTexRef);

            if (!s_profInit)
            {
                s_profInit = true;
                s_prevCp = s_profCp0 = curCp;
                s_prevTexUploads = s_profTexUp0 = curTexUp;
                s_profDescSets0 = curDescSets;
                s_profTexRef0 = curTexRef;
                s_profPipes0 = g.pipelines.size();
                s_profDraws0 = g.drawsRecorded;
                s_profPasses0 = g.renderPasses;
                s_profResolves0 = g.resolves;
                s_profPipeBinds0 = g.pipeBinds;
                s_profTexBinds0 = g.texSetBinds;
                s_profArena0 = g.arenaBytesTotal;
                s_profFenceNs0 = g.fenceNanoseconds;
                s_profPresentWaitNs0 = g.presentWaitNs;
                s_profTargets0 = g.targetsCreated;
                s_profGpuFrames0 = g.gpuTimedFrames;
                s_profGpuTot0 = g.gpuSumTotalMs;
                s_profGpuOff0 = g.gpuSumOffMs;
                s_profGpuWorld0 = g.gpuSumWorldMs;
                s_profGpuPost0 = g.gpuSumPostMs;
            }

            const size_t curShaders = g.shaders.size();
            const size_t curPipes = g.pipelines.size();
            const uint64_t curTransUs = g.translateMicroseconds;
            const uint64_t curCompUs = g.compileMicroseconds;
            const uint64_t curFenceNs = g.fenceNanoseconds;
            const uint64_t curPresWaitNs = g.presentWaitNs;
            const uint64_t curResolves = g.resolves;
            const uint64_t curDraws = g.drawsRecorded;
            const uint64_t curPasses = g.renderPasses;

            if (worldDrawn && g.frames > 120 && dtMs > 35.0)
            {
                const size_t dShaders = curShaders >= s_prevShaders ? (curShaders - s_prevShaders) : 0;
                const size_t dPipes = curPipes >= s_prevPipes ? (curPipes - s_prevPipes) : 0;
                const uint64_t dTransUs = curTransUs >= s_prevTranslateUs ? (curTransUs - s_prevTranslateUs) : 0;
                const uint64_t dCompUs = curCompUs >= s_prevCompileUs ? (curCompUs - s_prevCompileUs) : 0;
                const uint64_t dFenceNs = curFenceNs >= s_prevFenceNs ? (curFenceNs - s_prevFenceNs) : 0;
                const uint64_t dPresWaitNs = curPresWaitNs >= s_prevPresentWaitNs ? (curPresWaitNs - s_prevPresentWaitNs) : 0;
                const uint64_t dResolves = curResolves >= s_prevResolves ? (curResolves - s_prevResolves) : 0;
                const uint64_t dDraws = curDraws >= s_prevDraws ? (curDraws - s_prevDraws) : 0;
                const uint64_t dPasses = curPasses >= s_prevPasses ? (curPasses - s_prevPasses) : 0;
                const uint32_t dTexUp = curTexUp >= s_prevTexUploads ? (curTexUp - s_prevTexUploads) : 0;
                const double dCpuRingMs = double(curCp.consumerBusyNs - s_prevCp.consumerBusyNs) / 1e6;
                const double dDrawMs    = double(curCp.drawCallNs - s_prevCp.drawCallNs) / 1e6;
                const double dResMs     = double(curCp.resolveCallNs - s_prevCp.resolveCallNs) / 1e6;
                const double dPsExpMs   = double(curCp.memExportPsNs - s_prevCp.memExportPsNs) / 1e6;
                const uint64_t dPsExpPx = curCp.memExportPsPixels - s_prevCp.memExportPsPixels;
                const double dVsExpMs   = double(curCp.memExportVsNs - s_prevCp.memExportVsNs) / 1e6;
                const double dWrmMs     = double(curCp.regMemWaitUs - s_prevCp.regMemWaitUs) / 1e3;
                char hitchSample[512]{};
                bf3::ftrace::SampleHitchThreadsAndStack(hitchSample, sizeof(hitchSample));
                // Probable cause, for the next test's numbers (telemetry only).
                const char* hitchCause =
                    dtMs < 38.0                                   ? "jitter(<38ms)" :
                    (dShaders || dPipes)                          ? "pipeline/shader-compile" :
                    (double(dPresWaitNs) / 1e6) > 20.0            ? "present-wait" :
                    (double(dFenceNs) / 1e6) > 8.0                ? "fence-wait" :
                    dTexUp >= 8                                   ? "texture-upload-burst" :
                    dCpuRingMs > 20.0                             ? "cpu-ring" :
                    g.lastGpuTotalMs > 20.0                       ? "gpu-heavy-frame" :
                                                                    "pacing/other";
                LOGW("[diag] HITCH-CAUSE %s dt=%.1f ms", hitchCause, dtMs);
                LOGW("[diag] STUTTER %.1f ms [frame %llu]: cpuRing=%.2fms (draw=%.2f res=%.2f psExp=%.2f[%llupx,%016llx] vsExp=%.2f wrm=%.2f presWait=%.2f fence=%.2f) gpu=%.2fms | draws=%llu passes=%llu +res=%llu +tex=%u +shaders=%zu(%.2fms) +pipes=%zu(%.2fms) | %s",
                     dtMs, (unsigned long long)g.frames,
                     dCpuRingMs, dDrawMs, dResMs, dPsExpMs,
                     (unsigned long long)dPsExpPx, (unsigned long long)curCp.lastMemExportPsHash,
                     dVsExpMs, dWrmMs, double(dPresWaitNs) / 1e6, double(dFenceNs) / 1e6,
                     g.lastGpuTotalMs,
                     (unsigned long long)dDraws, (unsigned long long)dPasses,
                     (unsigned long long)dResolves, dTexUp,
                     dShaders, double(dTransUs) / 1000.0,
                     dPipes, double(dCompUs) / 1000.0,
                     hitchSample);
            }
            s_prevShaders = curShaders;
            s_prevPipes = curPipes;
            s_prevTranslateUs = curTransUs;
            s_prevCompileUs = curCompUs;
            s_prevFenceNs = curFenceNs;
            s_prevPresentWaitNs = curPresWaitNs;
            s_prevResolves = curResolves;
            s_prevDraws = curDraws;
            s_prevPasses = curPasses;
            s_prevTexUploads = curTexUp;
            s_prevCp = curCp;

            static constexpr size_t kDtWindowCap = 120;
            static float s_dtWindow[kDtWindowCap]{};
            static size_t s_dtWinCount = 0;
            static size_t s_dtWinCursor = 0;
            if (dtMs >= 5.0 && dtMs <= 250.0)
            {
                s_dtWindow[s_dtWinCursor] = float(dtMs);
                s_dtWinCursor = (s_dtWinCursor + 1) % kDtWindowCap;
                if (s_dtWinCount < kDtWindowCap) s_dtWinCount++;
            }

            s_winTotal++;
            s_profTotal++;
            s_diagTotal++;
            if (worldDrawn) { s_winWorld++; s_profWorld++; s_diagWorld++; }
            if (dtMs > s_winMaxMs) s_winMaxMs = dtMs;
            if (dtMs > s_profMaxMs) s_profMaxMs = dtMs;
            if (dtMs > s_diagMaxMs) s_diagMaxMs = dtMs;

            const double elapsed = std::chrono::duration<double>(now - s_winStart).count();
            if (elapsed >= 1.0)
            {
                const float fps = float(double(s_winTotal) / elapsed);
                const float wfps = float(double(s_winWorld) / elapsed);
                const float avgMs = s_winTotal ? float(elapsed * 1000.0 / double(s_winTotal)) : 0.0f;
                float low1PctFps = fps;
                if (s_dtWinCount >= 8)
                {
                    float sorted[kDtWindowCap];
                    for (size_t i = 0; i < s_dtWinCount; i++) sorted[i] = s_dtWindow[i];
                    std::sort(sorted, sorted + s_dtWinCount);
                    const size_t idx99 = std::min(s_dtWinCount - 1, (s_dtWinCount * 98) / 100);
                    const float worstMs = std::max(sorted[idx99], avgMs);
                    if (worstMs > 1.0f) low1PctFps = std::min(fps, 1000.0f / worstMs);
                }
                g_liveFps.store(fps, std::memory_order_relaxed);
                g_live1PctLowFps.store(low1PctFps, std::memory_order_relaxed);
                g_liveWorldFps.store(wfps, std::memory_order_relaxed);
                g_liveFrameMs.store(avgMs, std::memory_order_relaxed);
                g_liveGpuMs.store(float(g.lastGpuTotalMs), std::memory_order_relaxed);
                if constexpr (diag::kOn)
                {
                    if (s_winWorld > 0)
                        LOGI("perf: %.1f FPS (world %.1f FPS), avg %.2f ms, max %.2f ms [frame %llu]",
                             fps, wfps, avgMs, s_winMaxMs, (unsigned long long)g.frames);
                }
                s_winStart = now;
                s_winTotal = 0;
                s_winWorld = 0;
                s_winMaxMs = 0.0;
            }

            const double profElapsed = std::chrono::duration<double>(now - s_profStart).count();
            if (profElapsed >= 2.0 && s_profTotal > 0)
            {
                const double invN = 1.0 / double(s_profTotal);
                const double pFps = double(s_profTotal) / profElapsed;
                const double pWfps = double(s_profWorld) / profElapsed;
                const double wallMs = (profElapsed * 1000.0) * invN;
                const double cpuBusyMs = (double(curCp.consumerBusyNs - s_profCp0.consumerBusyNs) / 1e6) * invN;
                const double ringIdleMs = std::max(0.0, wallMs - cpuBusyMs);
                const double drawMs = (double(curCp.drawCallNs - s_profCp0.drawCallNs) / 1e6) * invN;
                const double resMs  = (double(curCp.resolveCallNs - s_profCp0.resolveCallNs) / 1e6) * invN;
                const double swapMs = (double(curCp.swapCallNs - s_profCp0.swapCallNs) / 1e6) * invN;
                const double psExpMs = (double(curCp.memExportPsNs - s_profCp0.memExportPsNs) / 1e6) * invN;
                const uint64_t psExpPx = (curCp.memExportPsPixels - s_profCp0.memExportPsPixels) / s_profTotal;
                const double vsExpMs = (double(curCp.memExportVsNs - s_profCp0.memExportVsNs) / 1e6) * invN;
                const double wrmMs   = (double(curCp.regMemWaitUs - s_profCp0.regMemWaitUs) / 1e3) * invN;
                const double fenceMs = (double(curFenceNs - s_profFenceNs0) / 1e6) * invN;
                const double presWaitMs = (double(curPresWaitNs - s_profPresentWaitNs0) / 1e6) * invN;

                g_liveCpuMs.store(float(cpuBusyMs), std::memory_order_relaxed);

                const uint64_t dGpuF = g.gpuTimedFrames - s_profGpuFrames0;
                const double gpuInv = dGpuF ? (1.0 / double(dGpuF)) : 0.0;
                const double gpuTotMs   = (g.gpuSumTotalMs - s_profGpuTot0) * gpuInv;
                const double gpuOffMs   = (g.gpuSumOffMs - s_profGpuOff0) * gpuInv;
                const double gpuWorldMs = (g.gpuSumWorldMs - s_profGpuWorld0) * gpuInv;
                const double gpuPostMs  = (g.gpuSumPostMs - s_profGpuPost0) * gpuInv;

                LOGI("[diag] frame-prof: %.1f FPS (w %.1f) wall=%.2fms(max %.1f) | cpu=%.2fms(idle=%.2f draw=%.2f res=%.2f swap=%.2f psExp=%.2f[%llupx] vsExp=%.2f wrm=%.2f fence=%.2f presW=%.2f) | gpu=%.2fms(off=%.2f world=%.2f post=%.2f) | draws=%.0f passes=%.1f res=%.1f pBind=%.0f tBind=%.0f arena=%.0fKB(max %uKB,ovf=%llu) +pipes=%zu +tex=%u(ref=%llu) +sets=%u +rt=%llu | gfx=%d/%d/%d/%d/%d [f=%llu]",
                     pFps, pWfps, wallMs, s_profMaxMs,
                     cpuBusyMs, ringIdleMs, drawMs, resMs, swapMs,
                     psExpMs, (unsigned long long)psExpPx, vsExpMs, wrmMs, fenceMs, presWaitMs,
                     gpuTotMs, gpuOffMs, gpuWorldMs, gpuPostMs,
                     double(curDraws - s_profDraws0) * invN,
                     double(curPasses - s_profPasses0) * invN,
                     double(curResolves - s_profResolves0) * invN,
                     double(g.pipeBinds - s_profPipeBinds0) * invN,
                     double(g.texSetBinds - s_profTexBinds0) * invN,
                     double(g.arenaBytesTotal - s_profArena0) * invN / 1024.0,
                     s_profArenaMaxKB,
                     (unsigned long long)(g.arenaOverflows - s_profArenaOver0),
                     curPipes >= s_profPipes0 ? (curPipes - s_profPipes0) : 0,
                     curTexUp >= s_profTexUp0 ? (curTexUp - s_profTexUp0) : 0,
                     (unsigned long long)(curTexRef - s_profTexRef0),
                     curDescSets >= s_profDescSets0 ? (curDescSets - s_profDescSets0) : 0,
                     (unsigned long long)(g.targetsCreated - s_profTargets0),
                     bf3_get_gfx_shadows(), bf3_get_gfx_postprocess(), bf3_get_gfx_particles(),
                     bf3_get_gfx_viewdistance(), bf3_get_gfx_textures(),
                     (unsigned long long)g.frames);

                s_profStart = now;
                s_profTotal = 0;
                s_profWorld = 0;
                s_profMaxMs = 0.0;
                s_profArenaMaxKB = 0;
                s_profArenaOver0 = g.arenaOverflows;
                s_profCp0 = curCp;
                s_profPipes0 = curPipes;
                s_profDraws0 = curDraws;
                s_profPasses0 = curPasses;
                s_profResolves0 = curResolves;
                s_profPipeBinds0 = g.pipeBinds;
                s_profTexBinds0 = g.texSetBinds;
                s_profArena0 = g.arenaBytesTotal;
                s_profFenceNs0 = curFenceNs;
                s_profPresentWaitNs0 = curPresWaitNs;
                s_profTargets0 = g.targetsCreated;
                s_profTexUp0 = curTexUp;
                s_profDescSets0 = curDescSets;
                s_profTexRef0 = curTexRef;
                s_profGpuFrames0 = g.gpuTimedFrames;
                s_profGpuTot0 = g.gpuSumTotalMs;
                s_profGpuOff0 = g.gpuSumOffMs;
                s_profGpuWorld0 = g.gpuSumWorldMs;
                s_profGpuPost0 = g.gpuSumPostMs;
            }

            const double diagElapsed = std::chrono::duration<double>(now - s_diagStart).count();
            if (diagElapsed >= 5.0 && s_diagTotal > 0)
            {
                const float dfps = float(double(s_diagTotal) / diagElapsed);
                const float dwfps = float(double(s_diagWorld) / diagElapsed);
                const float davgMs = float(diagElapsed * 1000.0 / double(s_diagTotal));
                const float dlow1 = g_live1PctLowFps.load(std::memory_order_relaxed);
                uint32_t texLiveMB = 0, texBudgetMB = 0, texFail = 0, texEvict = 0, texFb = 0, procMemMB = 0;
                vk::textures::ReadExtendedStats(texLiveMB, texBudgetMB, texFail, texEvict, texFb, procMemMB);
                const uint32_t vkErrs = vk::pipeline::ErrorCount();
                LOGI("[diag] perf: %.1f FPS (1%%L %.1f, world %.1f), avg %.2f ms, max %.2f ms | mem=%uMB/4500MB tex=%u/%uMB (up=%u fail=%u evict=%u fb=%u) | vkErr=%u | frame=%llu draws=%llu shaders=%zu pipes=%zu resolves=%llu",
                     dfps, dlow1 > 0.01f ? dlow1 : dfps, dwfps, davgMs, s_diagMaxMs,
                     procMemMB, texLiveMB, texBudgetMB, curTexUp, texFail, texEvict, texFb,
                     vkErrs,
                     (unsigned long long)g.frames, (unsigned long long)g.drawsRecorded,
                     curShaders, curPipes, (unsigned long long)curResolves);
                s_diagStart = now;
                s_diagTotal = 0;
                s_diagWorld = 0;
                s_diagMaxMs = 0.0;
            }
        }
        if (worldDrawn)
        {
            const auto now = std::chrono::steady_clock::now();
            if (!g.worldStreak++) g.streakFrom = now;
            if (g.worldFrames)
            {
                g.lastWorldAt = now;
                g.worldFrames++;
            }
            else if (g.worldStreak == State::kPlayStreak)
            {
                g.firstWorldAt = g.streakFrom;
                g.lastWorldAt = now;
                g.worldFrames = State::kPlayStreak;
            }
        }
        else g.worldStreak = 0;
        EndFrameDraws(g.frames, worldDrawn);
        g.emptyTextureSet = VK_NULL_HANDLE;
        // A capture ends and begins between submissions as the GPU gets them,
        // and the window must not copy the frame out before it is submitted:
        // both come after the submission, on the recorder thread.
        const uint64_t frame = g.frames;
        vk::record::Host([=] { vk::capture::FrameBoundary(worldDrawn, frame); });
        g.presentSerial[g.presentIndex] = frame;
        g.presentIndex = (g.presentIndex + 1) % kPresentImages;
        ExamineFrame(worldDrawn, plan);
        const uint32_t width = g.presentWidth, height = g.presentHeight;
        vk::record::Host([=] { vk::ShowImage(present, width, height, frame); });
    }
}

using namespace vk::renderer::detail;

// The title's own occlusion query. Everything drawn between the two calls is
// counted, however many render passes and command buffers that takes.
void vk::renderer::BeginOcclusionQuery()
{
    if (!g.guestQueries) return;
    CloseGuestQuery();
    if (g.guestQueryCount)
    {
        g.guestQueryNext = g.guestQueryFirst + g.guestQueryCount;
        g.guestQueryCount = 0;
    }
    g.guestCounting = false;
    if (!BeginFrame()) return;

    if (g.guestQueryNext + kMaxGuestQueries > g.guestQueryResetEnd)
    {
        EndPass();
        if (g.guestQueryResetEnd + kMaxGuestQueries > kGuestQueryRing)
        {
            g.guestQueryNext = 0;
            g.guestQueryResetEnd = 0;
        }
        const uint32_t first = g.guestQueryResetEnd;
        const uint32_t chunkCount = std::min(kGuestQueryChunk, kGuestQueryRing - first);
        const uint32_t last = first + chunkCount;
        for (State::PendingQuery& query : g.pendingQueries)
            if (!query.read && query.first < last && first < query.first + query.count)
            {
                if (query.serial > g.submissionSerial)
                {
                    if (!Submit(true) || !BeginFrame()) return;
                }
                State::Slot& slot = g.slots[query.slot];
                if (slot.serial == query.serial) WaitForSlot(slot, "an occlusion query's submission");
                ReadQuery(query);
            }
        if (g.guestQueryResetEnd < last)
        {
            const uint32_t rFirst = g.guestQueryResetEnd;
            const uint32_t rCount = last - rFirst;
            const VkQueryPool pool = g.guestQueries;
            Record([=](VkCommandBuffer command) {
                vkCmdResetQueryPool(command, pool, rFirst, rCount);
            });
            g.guestQueryResetEnd = last;
        }
    }

    g.guestQueryFirst = g.guestQueryNext;
    g.guestQueryCount = 0;
    g.guestCounting = true;
    if (g.passOpen) OpenGuestQuery();
}

bool vk::renderer::EndOcclusionQuery(uint32_t tag, uint64_t& samples)
{
    samples = 0;
    if (!g.guestQueries || !g.guestCounting) return true;
    CloseGuestQuery();
    g.guestCounting = false;
    const uint32_t counted = g.guestQueryCount;
    g.guestQueryCount = 0;
    if (!counted) return true;
    g.guestQueryNext = g.guestQueryFirst + counted;
    g.pendingQueries.push_back({ g.guestQueryFirst, counted, tag, g.slot, g.submissionSerial + 1 });
    return false;
}

uint64_t vk::renderer::CompletedSubmission() { return CompletedSerial(); }

void vk::renderer::BeforeStreamWrite(uint32_t physical, uint32_t size)
{
    if (!g.device || !g.recording) return;
    if (!vk::textures::BoundInThisSegment(physical, size)) return;
    CloseSegment();
    g.streamWriteSegments++;
    bf3::ftrace::NoteSegmentClosed("streamWrite", physical, size);
}

void vk::renderer::BeforeCompletion()
{
    g.completions++;
    if (!g.device || !g.recording) return;
    vk::textures::BeforeCompletion();
    static const bool strict = env::Flag("MW2_STRICT_SEGMENTS");
    if (!strict || !g.segmentDraws) return;
    CloseSegment();
    bf3::ftrace::NoteSegmentClosed("completion", 0, 0);
}

void vk::renderer::CollectOcclusionQueries(void (*deliver)(uint32_t tag, uint64_t samples))
{
    // In the order the title closed them; a later bracket is not handed over
    // before an earlier one.
    size_t done = 0;
    for (State::PendingQuery& query : g.pendingQueries)
    {
        if (!query.read && !FinishedQuery(query)) break;
        if (!query.read) ReadQuery(query);
        deliver(query.tag, query.samples);
        done++;
    }
    g.pendingQueries.erase(g.pendingQueries.begin(), g.pendingQueries.begin() + done);
}

#endif  // MW2_HAVE_VULKAN
