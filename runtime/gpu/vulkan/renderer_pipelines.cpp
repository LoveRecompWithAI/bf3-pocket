// Translated shaders, the pipelines built from them, and the shader cache that
// rebuilds a previous run's pipelines before the title asks for them.
#include "renderer_state.h"
#include "gpu_flight_recorder.h"
#include "../../diagnostics.h"
#include "../../log.h"
#include "../../report.h"
#include "../../crash.h"
#include "../../env.h"
#include "../../platform.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <unordered_set>
#include <string>
#include <thread>
#include <vector>

namespace
{
    std::atomic<int>      g_bootStageAtom{ 0 };
    std::atomic<uint32_t> g_prewarmDoneAtom{ 0 };
    std::atomic<uint32_t> g_prewarmTotalAtom{ 0 };
}

extern "C" void bf3_set_boot_stage(int stage)
{
    g_bootStageAtom.store(stage, std::memory_order_relaxed);
}

extern "C" int bf3_get_boot_stage()
{
    return g_bootStageAtom.load(std::memory_order_relaxed);
}

extern "C" uint32_t bf3_get_prewarm_done()
{
    return g_prewarmDoneAtom.load(std::memory_order_relaxed);
}

extern "C" uint32_t bf3_get_prewarm_total()
{
    return g_prewarmTotalAtom.load(std::memory_order_relaxed);
}

#ifdef MW2_HAVE_VULKAN

namespace vk::renderer::detail
{
    // A shader the title has not drawn with before here: taken from the ones
    // compiled when it was loaded (TakePrepared), or translated and compiled
    // now -- a stall, which is why the load-time path exists.
    const Shader* ShaderFor(shader::Type type, uint64_t hash, const uint32_t* code, size_t words,
                            bool alphaTest)
    {
        if (!code || !words) return nullptr;
        auto& last = g.lastShader[type == shader::Type::Pixel];
        if (last.shader && last.hash == hash) return last.shader;
        auto found = g.shaders.find(hash);
        if (found != g.shaders.end())
        {
            if (!found->second.module) return nullptr;
            last = { hash, &found->second };
            return &found->second;
        }

        Shader entry;
        if (alphaTest || !TakePrepared(hash, entry))
        {
            stutters::Timed timed(stutters::kShaders);
            const auto translateStart = std::chrono::steady_clock::now();
            entry = BuildShader(type, code, words, alphaTest);
            const uint64_t took = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - translateStart).count());
            g.translateMicroseconds += took;
            report::Add(report::kShader, took);
            g.shadersBuiltAtDraw++;
        }
        const bool ok = entry.module != VK_NULL_HANDLE;
        if (!ok)
            LOGW("renderer: %s shader %016llX not usable: %s",
                 type == shader::Type::Vertex ? "vertex" : "pixel",
                 (unsigned long long)hash,
                 entry.translation.ok ? "driver refused the module"
                                      : entry.translation.error.c_str());
        auto& stored = g.shaders.emplace(hash, std::move(entry)).first->second;
        return ok ? &stored : nullptr;
    }

    VkCompareOp CompareOp(uint32_t function)
    {
        switch (function & 7)
        {
        case 0: return VK_COMPARE_OP_NEVER;
        case 1: return VK_COMPARE_OP_LESS;
        case 2: return VK_COMPARE_OP_EQUAL;
        case 3: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case 4: return VK_COMPARE_OP_GREATER;
        case 5: return VK_COMPARE_OP_NOT_EQUAL;
        case 6: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        default: return VK_COMPARE_OP_ALWAYS;
        }
    }

    // Xenos's stencil operations are Vulkan's, in the same order.
    VkStencilOp StencilOp(uint32_t op)
    {
        constexpr VkStencilOp kOps[8] = {
            VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE,
            VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP,
            VK_STENCIL_OP_INVERT, VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP,
        };
        return kOps[op & 7];
    }

    VkBlendFactor BlendFactor(uint32_t factor)
    {
        switch (factor)
        {
        case 0:  return VK_BLEND_FACTOR_ZERO;
        case 1:  return VK_BLEND_FACTOR_ONE;
        case 4:  return VK_BLEND_FACTOR_SRC_COLOR;
        case 5:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 6:  return VK_BLEND_FACTOR_SRC_ALPHA;
        case 7:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 8:  return VK_BLEND_FACTOR_DST_COLOR;
        case 9:  return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 10: return VK_BLEND_FACTOR_DST_ALPHA;
        case 11: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 12: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 13: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 14: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        case 16: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        default: return VK_BLEND_FACTOR_ONE;
        }
    }

    VkBlendOp BlendOp(uint32_t op)
    {
        switch (op & 7)
        {
        case 1:  return VK_BLEND_OP_SUBTRACT;
        case 2:  return VK_BLEND_OP_MIN;
        case 3:  return VK_BLEND_OP_MAX;
        case 4:  return VK_BLEND_OP_REVERSE_SUBTRACT;
        default: return VK_BLEND_OP_ADD;
        }
    }

    VkPrimitiveTopology TopologyFor(uint32_t primitive)
    {
        switch (primitive)
        {
        case 1:  return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case 2:  return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case 3:  return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case 4:  return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case 5:  return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        case 6:  return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        // A rectangle list is expanded into two triangles a rectangle before the
        // draw, so by here it is an ordinary triangle list.
        case 8:  return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case 12: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;      // line loop
        case 13: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;   // quad list expanded to 2 triangles
        default: return VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
        }
    }

    DepthTests DepthTestsFor(uint32_t control)
    {
        const gpu::DepthControl depthControl{ control };
        DepthTests tests;
        tests.depthTest = depthControl.ZEnable();
        tests.depthWrite = depthControl.ZWrite();
        tests.depthCompare = CompareOp(depthControl.ZFunc());
        // The reference and the masks are set on their own. Back faces share
        // the front's operations unless the title gives them their own.
        tests.stencilTest = depthControl.StencilEnable();
        tests.front = { StencilOp(depthControl.StencilFail()), StencilOp(depthControl.StencilZPass()),
                        StencilOp(depthControl.StencilZFail()), CompareOp(depthControl.StencilFunc()),
                        0, 0, 0 };
        tests.back = tests.front;
        if (depthControl.BackfaceEnable())
            tests.back = { StencilOp(depthControl.StencilFailBack()),
                           StencilOp(depthControl.StencilZPassBack()),
                           StencilOp(depthControl.StencilZFailBack()),
                           CompareOp(depthControl.StencilFuncBack()), 0, 0, 0 };
        return tests;
    }

    void FacesFor(uint32_t modeCntl, VkCullModeFlags& cull, VkFrontFace& front)
    {
        const gpu::ModeCntl mode{ modeCntl };
        // A whole class of geometry missing and nothing else wrong is what a
        // winding read backwards looks like, so it is worth being able to take
        // the culling away in one run.
        static const bool noCull = diag::Flag("MW2_NO_CULL");
        cull = noCull ? 0u
                      : ((mode.CullFront() ? VK_CULL_MODE_FRONT_BIT : 0u) |
                         (mode.CullBack() ? VK_CULL_MODE_BACK_BIT : 0u));
        front = mode.FrontIsClockwise() ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    }

    PipelineState::PipelineState(const PipelineKey& key)
    {
        // Xenos has no fixed-function vertex input at all: the shader fetches its
        // own attributes out of set 2.
        assembly.topology = VkPrimitiveTopology(key.topology);
        viewport.viewportCount = 1;
        viewport.scissorCount = 1;

        raster.polygonMode = VK_POLYGON_MODE_FILL;
        // Culling and winding are set per draw (FacesFor).
        raster.lineWidth = 1.0f;
        // Always on, and set per draw: a shadow map drawn without the title's
        // bias shadows the very surfaces it was rendered from.
        raster.depthBiasEnable = VK_TRUE;

        multisample.rasterizationSamples = VkSampleCountFlagBits(std::max(key.samples, 1u));
        // The tests themselves are set per draw (DepthTestsFor); `depth` stays empty.

        const uint32_t count = std::min(key.colourCount, 4u);
        for (uint32_t i = 0; i < count; i++)
        {
            VkPipelineColorBlendAttachmentState& att = attachments[i];
            if (!key.colourFormats[i])
            {
                att.blendEnable = VK_FALSE;
                att.colorWriteMask = 0;
                colourFormats[i] = VK_FORMAT_UNDEFINED;
                continue;
            }
            const gpu::BlendControl blend{ key.blendControls[i] };
            att.blendEnable = !blend.IsPassThrough();
            att.srcColorBlendFactor = BlendFactor(blend.ColorSource());
            att.dstColorBlendFactor = BlendFactor(blend.ColorDestination());
            att.colorBlendOp = BlendOp(blend.ColorOp());
            att.srcAlphaBlendFactor = BlendFactor(blend.AlphaSource());
            att.dstAlphaBlendFactor = BlendFactor(blend.AlphaDestination());
            att.alphaBlendOp = BlendOp(blend.AlphaOp());
            // Four bits per target, ARGB on the console and RGBA here.
            const uint32_t mask = (key.colourMask >> (i * 4)) & 0xFu;
            att.colorWriteMask =
                ((mask & 1) ? VK_COLOR_COMPONENT_R_BIT : 0u) |
                ((mask & 2) ? VK_COLOR_COMPONENT_G_BIT : 0u) |
                ((mask & 4) ? VK_COLOR_COMPONENT_B_BIT : 0u) |
                ((mask & 8) ? VK_COLOR_COMPONENT_A_BIT : 0u);
            colourFormats[i] = VkFormat(key.colourFormats[i]);
        }
        blending.attachmentCount = count;
        blending.pAttachments = count ? attachments : nullptr;

        static constexpr VkDynamicState kDynamic[] = {
            VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
            VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE_EXT,
            VK_DYNAMIC_STATE_FRONT_FACE_EXT, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT,
            VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT,
            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT, VK_DYNAMIC_STATE_STENCIL_OP_EXT };
        dynamic.dynamicStateCount = uint32_t(std::size(kDynamic));
        dynamic.pDynamicStates = kDynamic;

        // Dynamic rendering: the formats of the targets stand where a render
        // pass would.
        rendering.colorAttachmentCount = count;
        rendering.pColorAttachmentFormats = count ? colourFormats : nullptr;
        rendering.depthAttachmentFormat = VkFormat(key.depthFormat);
        rendering.stencilAttachmentFormat = VkFormat(key.depthFormat);
    }

    // The whole pipeline in one call, both shaders compiled for it: what a
    // device without pipeline libraries gets (or a vertex-only depth pass).
    VkPipeline BuildPipeline(const PipelineKey& key, VkShaderModule vertexModule, VkShaderModule pixelModule)
    {
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertexModule;
        stages[0].pName = "main";
        stages[1] = stages[0];
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = pixelModule;

        const PipelineState state(key);
        VkGraphicsPipelineCreateInfo info{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
        info.pNext = &state.rendering;
        info.stageCount = pixelModule ? 2u : 1u;
        info.pStages = stages;
        info.pVertexInputState = &state.input;
        info.pInputAssemblyState = &state.assembly;
        info.pViewportState = &state.viewport;
        info.pRasterizationState = &state.raster;
        info.pMultisampleState = &state.multisample;
        info.pDepthStencilState = &state.depth;
        info.pColorBlendState = &state.blending;
        info.pDynamicState = &state.dynamic;
        info.layout = static_cast<VkPipelineLayout>(vk::pipeline::Layout());

        VkPipeline built = VK_NULL_HANDLE;
        if (vkCreateGraphicsPipelines(g.device, static_cast<VkPipelineCache>(vk::pipeline::Cache()),
                                      1, &info, nullptr, &built) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        return built;
    }

    VkPipeline BuildPipeline(const PipelineKey& key, const Shader& vertex, const Shader& pixel)
    {
        return BuildPipeline(key, vertex.module, pixel.module);
    }

    // Pipelines compiled off the draw. Without pipeline libraries (MoltenVK)
    // a pipeline is both shaders compiled for Metal, a quarter of a second to
    // more than one apiece on Apple's chips: a frame that met five new ones
    // stopped the game for a second, and a match's first minute met 150. So a
    // draw that needs one asks for it and is skipped, the way Xenia's
    // asynchronous shaders skip it, and the pipeline is ready a few frames
    // later -- something new on screen appears a moment late, the first time
    // only (the caches keep it). MW2_ASYNC_PIPELINES=0 compiles at the draw
    // again; =1 asks for this on a device with libraries too. On by default on
    // Apple's systems.
    bool AsyncPipelines()
    {
        static const bool on = [] {
            if (const char* value = env::Text("MW2_ASYNC_PIPELINES")) return std::strcmp(value, "0") != 0;
#ifdef __APPLE__
            return !vk::pipeline::PipelineLibraries();
#else
            return false;
#endif
        }();
        return on;
    }

    namespace
    {
        std::atomic<bool> g_saveAsked{ false };
        std::atomic<bool> g_forceSave{ false };

        struct AsyncJob
        {
            PipelineKey key;
            VkShaderModule vertex = VK_NULL_HANDLE, pixel = VK_NULL_HANDLE;
        };
        struct AsyncCompiles
        {
            std::mutex lock;
            std::condition_variable wake;
            std::condition_variable doneWake;
            std::deque<AsyncJob> jobs;
            std::vector<std::pair<PipelineKey, VkPipeline>> finished;
            std::atomic<bool> anyFinished{ false };
            bool stopping = false;
            std::vector<platform::GuestThread> workers;
            // The renderer's thread's own: asked for and not taken back yet.
            std::unordered_set<PipelineKey, WordsHash> pending;
            std::atomic<uint64_t> compileMicroseconds{ 0 }, longestMicroseconds{ 0 };
            uint64_t asked = 0, skippedDraws = 0;
        } a;

        struct PipelineL1Entry
        {
            PipelineKey key{};
            VkPipeline pipeline = VK_NULL_HANDLE;
            uint32_t gen = 0;
        };
        constexpr uint32_t kPipelineL1Size = 256u;
        PipelineL1Entry s_pipelineL1[kPipelineL1Size]{};
        uint32_t s_pipelineL1Gen = 1u;
        PipelineKey s_mruPipelineKey{};
        VkPipeline s_mruPipeline = VK_NULL_HANDLE;
        uint32_t s_mruPipelineGen = 0u;

        void CompileForDraws(unsigned workerIdx)
        {
            crash::RegisterThread("pipeline compiler");
            platform::SetThreadName("PipeCompiler");
            // Keep primary LIFO compiler (worker 0) on USER_INITIATED QoS so XNU never
            // starves on-screen pipeline variants for 2+ seconds behind guest PPC workers
            // ([FLICKER-ASYNC-SKIP]), while secondary workers absorb bursts on default/E-cores.
            if (workerIdx == 0u)
                platform::HighThreadPriority();
            else if (workerIdx >= 2u)
                platform::LowerThreadPriority();
            for (;;)
            {
                AsyncJob job;
                {
                    std::unique_lock held(a.lock);
                    a.wake.wait(held, [] { return a.stopping || !a.jobs.empty(); });
                    if (a.jobs.empty()) return;   // stopping
                    // The newest first: what was asked for last is what is on
                    // screen now.
                    job = a.jobs.back();
                    a.jobs.pop_back();
                }
                const auto start = std::chrono::steady_clock::now();
                const VkPipeline built = BuildPipeline(job.key, job.vertex, job.pixel);
                const uint64_t took = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start).count());
                a.compileMicroseconds.fetch_add(took, std::memory_order_relaxed);
                uint64_t longest = a.longestMicroseconds.load(std::memory_order_relaxed);
                while (took > longest && !a.longestMicroseconds.compare_exchange_weak(longest, took)) {}
                bf3::ftrace::NotePipelineCompile(job.key.vertexShader, job.key.pixelShader,
                                                 job.key.colourFormats[0], job.key.blendControls[0],
                                                 job.key.samples, true, built == VK_NULL_HANDLE, took);
                {
                    std::lock_guard held(a.lock);
                    a.finished.push_back({ job.key, built });
                    a.anyFinished.store(true, std::memory_order_release);
                }
                a.doneWake.notify_all();
            }
        }

        void TakeAsyncPipelines()
        {
            if (!a.anyFinished.load(std::memory_order_acquire)) return;
            std::vector<std::pair<PipelineKey, VkPipeline>> finished;
            {
                std::lock_guard held(a.lock);
                finished.swap(a.finished);
                a.anyFinished.store(false, std::memory_order_relaxed);
            }
            bool anyBuilt = false;
            for (auto& [key, built] : finished)
            {
                a.pending.erase(key);
                if (!built)
                    LOGW("renderer: pipeline for %016llX/%016llX rejected",
                         (unsigned long long)key.vertexShader, (unsigned long long)key.pixelShader);
                else
                    anyBuilt = true;
                g.pipelines[key] = built;   // a failure is remembered, so it fails once
            }
            InvalidatePipelineCache();
            if (anyBuilt) g_saveAsked.store(true, std::memory_order_relaxed);
        }

        void AskFor(const PipelineKey& key, const Shader& vertex, const Shader* pixel)
        {
            if (a.workers.empty())
            {
                const unsigned threads = 3u;
                for (unsigned i = 0; i < threads; i++)
                    a.workers.emplace_back([i] { CompileForDraws(i); });
                LOGI("renderer: pipelines are compiled on %u background threads (worker0 USER_INITIATED), and a draw"
                     " waiting for one is skipped (MW2_ASYNC_PIPELINES)", threads);
            }
            a.pending.insert(key);
            a.asked++;
            std::lock_guard held(a.lock);
            a.jobs.push_back({ key, vertex.module, pixel ? pixel->module : VK_NULL_HANDLE });
            a.wake.notify_one();
        }
    }

    void StopAsyncPipelines()
    {
        {
            std::lock_guard held(a.lock);
            a.stopping = true;
            a.jobs.clear();
        }
        a.wake.notify_all();
        for (platform::GuestThread& worker : a.workers) worker.join();
        a.workers.clear();
        TakeAsyncPipelines();
        if (a.asked)
            LOGI("renderer: %llu pipelines compiled off the draw in %llu ms (the longest %llu ms);"
                 " %llu draws waited for one",
                 (unsigned long long)a.asked, (unsigned long long)(a.compileMicroseconds.load() / 1000),
                 (unsigned long long)(a.longestMicroseconds.load() / 1000),
                 (unsigned long long)a.skippedDraws);
    }

    void DrainAsyncPipelinesForLoad()
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
        for (;;)
        {
            bool empty = true;
            {
                std::lock_guard held(a.lock);
                empty = a.jobs.empty();
            }
            if (empty) break;
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        TakeOptimisedPipelines();
        TakeAsyncPipelines();
        g_saveAsked.store(true, std::memory_order_relaxed);
    }

    void InvalidatePipelineCache()
    {
        if (++s_pipelineL1Gen == 0u)
        {
            std::memset(s_pipelineL1, 0, sizeof s_pipelineL1);
            s_pipelineL1Gen = 1u;
        }
        s_mruPipelineGen = 0u;
    }

    VkPipeline EnsurePipeline(const PipelineKey& key, const Shader& vertex, const Shader* pixel,
                              bool* made, bool* later)
    {
        TakeOptimisedPipelines();
        if (a.anyFinished.load(std::memory_order_relaxed)) TakeAsyncPipelines();

        if (s_mruPipelineGen == s_pipelineL1Gen &&
            std::memcmp(&s_mruPipelineKey, &key, sizeof(PipelineKey)) == 0)
        {
            return s_mruPipeline;
        }

        const size_t h = WordsHash{}(key);
        PipelineL1Entry& l1 = s_pipelineL1[h & (kPipelineL1Size - 1u)];
        if (l1.gen == s_pipelineL1Gen && std::memcmp(&l1.key, &key, sizeof(PipelineKey)) == 0)
        {
            s_mruPipelineKey = key;
            s_mruPipeline = l1.pipeline;
            s_mruPipelineGen = s_pipelineL1Gen;
            return l1.pipeline;
        }

        auto found = g.pipelines.find(key);
        if (found != g.pipelines.end())
        {
            l1.key = key;
            l1.pipeline = found->second;
            l1.gen = s_pipelineL1Gen;
            s_mruPipelineKey = key;
            s_mruPipeline = found->second;
            s_mruPipelineGen = s_pipelineL1Gen;
            return found->second;
        }
        // During active gameplay (g.worldStreak > 0), compile unforeseen pipelines on
        // the background worker threads so a draw never freezes a frame for 350 ms;
        // wait briefly for additive/HDR light draws (up to 12 ms) and state-only
        // variants (up to 2.5 ms) so lights never black out and cached-MSL variants
        // render on their very first frame.
        if (later && pixel != nullptr && g.worldStreak > 0 && AsyncPipelines())
        {
            if (!a.pending.count(key))
            {
                if (made) *made = true;
                AskFor(key, vertex, pixel);
            }
            static uint64_t s_waitFrame = UINT64_MAX;
            static uint64_t s_frameWaitUs = 0;
            if (s_waitFrame != g.frames)
            {
                s_waitFrame = g.frames;
                s_frameWaitUs = 0;
            }
            const bool isLightOrHdr =
                key.colourCount >= 1 &&
                (key.colourFormats[0] == uint32_t(VK_FORMAT_R16G16B16A16_SFLOAT) ||
                 gpu::BlendControl{ key.blendControls[0] }.ColorDestination() == 1);
            // Catch fast cached-MSL state variants (~0.3-1.2 ms) on the same frame
            // without stalling the PM4 ring thread for 12-16 ms on cold Metal shaders.
            const uint64_t maxFrameBudgetUs = isLightOrHdr ? 2500ull : 1200ull;
            const uint64_t singleWaitUs     = isLightOrHdr ? 1800ull : 900ull;
            if (s_frameWaitUs < maxFrameBudgetUs)
            {
                const uint64_t budgetUs = std::min(singleWaitUs, maxFrameBudgetUs - s_frameWaitUs);
                const auto waitStart = std::chrono::steady_clock::now();
                const auto deadline = waitStart + std::chrono::microseconds(budgetUs);
                for (;;)
                {
                    if (a.anyFinished.load(std::memory_order_acquire))
                    {
                        TakeAsyncPipelines();
                        if (auto ready = g.pipelines.find(key); ready != g.pipelines.end())
                        {
                            s_frameWaitUs += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - waitStart).count());
                            l1.key = key;
                            l1.pipeline = ready->second;
                            l1.gen = s_pipelineL1Gen;
                            s_mruPipelineKey = key;
                            s_mruPipeline = ready->second;
                            s_mruPipelineGen = s_pipelineL1Gen;
                            return ready->second;
                        }
                    }
                    std::unique_lock held(a.lock);
                    if (std::chrono::steady_clock::now() >= deadline) break;
                    a.doneWake.wait_until(held, deadline,
                                          [] { return a.anyFinished.load(std::memory_order_relaxed); });
                    if (!a.anyFinished.load(std::memory_order_relaxed) &&
                        std::chrono::steady_clock::now() >= deadline)
                        break;
                }
                s_frameWaitUs += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - waitStart).count());
                TakeAsyncPipelines();
                if (auto ready = g.pipelines.find(key); ready != g.pipelines.end())
                {
                    l1.key = key;
                    l1.pipeline = ready->second;
                    l1.gen = s_pipelineL1Gen;
                    s_mruPipelineKey = key;
                    s_mruPipeline = ready->second;
                    s_mruPipelineGen = s_pipelineL1Gen;
                    return ready->second;
                }
            }
            *later = true;
            a.skippedDraws++;
            return VK_NULL_HANDLE;
        }
        if (made) *made = true;

        const auto compileStart = std::chrono::steady_clock::now();
        stutters::Timed timed(stutters::kPipelines);
        VkPipeline built = VK_NULL_HANDLE;
        if (!pixel)
            built = BuildPipeline(key, vertex.module, VK_NULL_HANDLE);
        else
            built = (vertex.library && pixel->library) ? LinkPipeline(key, vertex, *pixel)
                                                       : BuildPipeline(key, vertex, *pixel);
        const uint64_t took = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - compileStart).count());
        g.compileMicroseconds += took;
        report::Add(report::kPipeline, took);
        if (g.frames > 0 || !built)
        {
            bf3::ftrace::NotePipelineCompile(key.vertexShader, key.pixelShader,
                                             key.colourFormats[0], key.blendControls[0],
                                             key.samples, false, built == VK_NULL_HANDLE, took);
        }
        if (!built)
            LOGW("renderer: pipeline for %016llX/%016llX rejected",
                 (unsigned long long)key.vertexShader, (unsigned long long)key.pixelShader);
        g.pipelines[key] = built;   // a failure is remembered, so it fails once
        l1.key = key;
        l1.pipeline = built;
        l1.gen = s_pipelineL1Gen;
        s_mruPipelineKey = key;
        s_mruPipeline = built;
        s_mruPipelineGen = s_pipelineL1Gen;
        return built;
    }

    // MW2_SHADER_CACHE=<file> records every pipeline a run needed and rebuilds
    // them at start-up on the next -- the "compiling shaders" pass the console
    // never needed. It cannot be built from the shaders alone: a pipeline is a
    // shader pair *and* the state it is drawn with, and a previous run is the only
    // place that state exists.
    const char* ShaderCachePath()
    {
        static const char* path = env::Text("MW2_SHADER_CACHE");
        return path;
    }

    constexpr uint32_t kCacheMagic = 0x32574D53;   // 'SMW2'
    constexpr uint32_t kCacheVersion = 17;   // 17: computed-index vfetch particle instancing + Xbox s1e5m10 float16 + full vertex formats

    // The cache as it would be written: on the renderer's thread, which owns
    // what goes in it.
    std::vector<uint8_t> SerialiseShaderCache()
    {
        std::vector<uint8_t> out;
        auto put = [&out](const void* data, size_t bytes) {
            const auto* at = static_cast<const uint8_t*>(data);
            out.insert(out.end(), at, at + bytes);
        };
        const uint32_t header[4] = { kCacheMagic, kCacheVersion,
                                     uint32_t(g.shaders.size()), uint32_t(g.recorded.size()) };
        put(header, sizeof header);
        for (const auto& [hash, shader] : g.shaders)
        {
            const uint32_t flags = uint32_t(shader.type == shader::Type::Pixel) |
                                   (shader.alphaTest ? 2u : 0u);
            const uint32_t entry[2] = { flags, uint32_t(shader.code.size()) };
            put(&hash, sizeof hash);
            put(entry, sizeof entry);
            put(shader.code.data(), 4 * shader.code.size());
        }
        put(g.recorded.data(), sizeof(Recorded) * g.recorded.size());
        return out;
    }

    // Beside the file and then over it, so a run killed while it writes --
    // which is how an iPad app ends -- leaves the last whole one.
    bool WriteWhole(const char* path, const std::vector<uint8_t>& data)
    {
        const std::string partial = std::string(path) + ".partial";
        std::FILE* file = std::fopen(partial.c_str(), "wb");
        if (!file) return false;
        const bool written = std::fwrite(data.data(), 1, data.size(), file) == data.size();
        if (std::fclose(file) != 0 || !written) { std::remove(partial.c_str()); return false; }
        return std::rename(partial.c_str(), path) == 0;
    }

    void WriteShaderCache()
    {
        const char* path = ShaderCachePath();
        if (!path || g.recorded.empty()) return;
        if (WriteWhole(path, SerialiseShaderCache()))
            LOGI("renderer: wrote %zu shaders and %zu pipelines to %s",
                 g.shaders.size(), g.recorded.size(), path);
    }

    namespace
    {
        std::atomic<bool> g_saving{ false };
    }

    // Both caches written while the run goes on, not only at its end: a run
    // that is killed -- an iPad app put away, the usual end of one -- kept
    // nothing, and compiled every pipeline again at its first draw the next
    // time. Every 15 seconds that built something new, or when asked (the app
    // going to the background). The file is made on a thread of its own; the
    // renderer's part is copying what goes in it.
    void PersistCaches()
    {
        // What the caches held when they were read counts as kept: a start
        // that built nothing new rewrote 76 MB of pipeline cache for nothing.
        static size_t saved = g.recorded.size();
        static auto lastSave = std::chrono::steady_clock::now();
        const char* path = ShaderCachePath();
        if (!path) return;
        const bool forced = g_forceSave.load(std::memory_order_relaxed);
        // Only serialize MoltenVK's ~140 MB VkPipelineCache on explicit lifecycle/level
        // checkpoints (`forced` / `g_saveAsked`, when async workers are drained or app
        // enters background), NEVER on a detached background thread mid-mission when a
        // single cutscene/pause frame resets `g.worldStreak` to 0: concurrent
        // `vkGetPipelineCacheData` + `vkCreateGraphicsPipelines` inside MoltenVK triggers
        // `VK_INCOMPLETE` stream errors and 2.5s+ lock stalls.
        const bool asked = forced || g_saveAsked.load(std::memory_order_relaxed);
        if (!asked) return;
        const auto now = std::chrono::steady_clock::now();
        if (!forced && !a.pending.empty()) return;
        if (g.recorded.size() == saved && !forced) { g_saveAsked = false; return; }
        if (!forced && now - lastSave < std::chrono::seconds(30)) return;
        if (g_saving.exchange(true)) return;
        g_saveAsked = false;
        g_forceSave = false;
        saved = g.recorded.size();
        lastSave = now;
        if (forced)
        {
            WriteWhole(path, SerialiseShaderCache());
            if (a.pending.empty())
                vk::pipeline::Persist();
            g_saving = false;
        }
        else
        {
            std::thread([data = SerialiseShaderCache(), path] {
                WriteWhole(path, data);
                g_saving = false;
            }).detach();
        }
    }

    // Work the draw path would otherwise do mid-frame, which is where a hitch
    // comes from -- the total is small, the moment it is paid is the problem.
    void PrewarmFromCache()
    {
        const char* path = ShaderCachePath();
        if (!path) return;
        std::FILE* file = std::fopen(path, "rb");
        if (!file) return;

        uint32_t header[4]{};
        if (std::fread(header, sizeof header, 1, file) != 1 ||
            header[0] != kCacheMagic || header[1] != kCacheVersion)
        {
            std::fclose(file);
            LOGW("renderer: %s is not a shader cache for this build, ignoring it", path);
            return;
        }

        const auto start = std::chrono::steady_clock::now();

        struct RawShaderEntry
        {
            uint64_t hash = 0;
            shader::Type type = shader::Type::Vertex;
            bool alphaTest = false;
            std::vector<uint32_t> code;
        };
        std::vector<RawShaderEntry> rawShaders;
        rawShaders.reserve(header[2]);
        std::unordered_set<uint64_t> seenHashes;
        seenHashes.reserve(header[2] * 2u + 1u);

        for (uint32_t i = 0; i < header[2]; i++)
        {
            uint64_t hash = 0;
            uint32_t entry[2]{};
            if (std::fread(&hash, sizeof hash, 1, file) != 1 ||
                std::fread(entry, sizeof entry, 1, file) != 1) { std::fclose(file); return; }
            std::vector<uint32_t> code(entry[1]);
            if (entry[1] && std::fread(code.data(), 4, code.size(), file) != code.size())
            { std::fclose(file); return; }
            if (!code.empty() && g.shaders.find(hash) == g.shaders.end() && seenHashes.insert(hash).second)
            {
                RawShaderEntry item;
                item.hash = hash;
                item.type = (entry[0] & 1u) ? shader::Type::Pixel : shader::Type::Vertex;
                item.alphaTest = (entry[0] & 2u) != 0u;
                item.code = std::move(code);
                rawShaders.push_back(std::move(item));
            }
        }

        std::vector<Recorded> wanted(header[3]);
        if (header[3] && std::fread(wanted.data(), sizeof(Recorded), wanted.size(), file)
                             != wanted.size())
        { std::fclose(file); return; }
        std::fclose(file);

        const unsigned workerCount = std::clamp(std::thread::hardware_concurrency(), 4u, 6u);

        // Stage 1: parallel SPIR-V translation + VkShaderModule creation across all cores.
        if (!rawShaders.empty())
        {
            std::vector<Shader> builtShaders(rawShaders.size());
            std::atomic<size_t> nextShader{ 0 };
            std::atomic<uint64_t> totalTranslateUs{ 0 };
            auto shaderWorker = [&] {
                platform::SetThreadName("PrewarmShader");
                platform::InteractiveThreadPriority();
                for (;;)
                {
                    const size_t idx = nextShader.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= rawShaders.size()) break;
                    const RawShaderEntry& item = rawShaders[idx];
                    const auto t0 = std::chrono::steady_clock::now();
                    Shader built;
                    if (!item.alphaTest && TakePrepared(item.hash, built))
                    {
                        builtShaders[idx] = std::move(built);
                        continue;
                    }
                    builtShaders[idx] = BuildShader(item.type, item.code.data(), item.code.size(), item.alphaTest);
                    const uint64_t took = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0).count());
                    totalTranslateUs.fetch_add(took, std::memory_order_relaxed);
                }
            };
            const unsigned nThreads = std::min<unsigned>(workerCount, unsigned(rawShaders.size()));
            std::vector<platform::GuestThread> pool;
            pool.reserve(nThreads);
            for (unsigned t = 0; t < nThreads; ++t) pool.emplace_back(shaderWorker);
            for (auto& th : pool) th.join();

            g.translateMicroseconds += totalTranslateUs.load(std::memory_order_relaxed);
            report::Add(report::kShader, totalTranslateUs.load(std::memory_order_relaxed));
            for (size_t i = 0; i < rawShaders.size(); ++i)
            {
                Shader& entry = builtShaders[i];
                if (!entry.module)
                {
                    LOGW("renderer: %s shader %016llX not usable: %s",
                         rawShaders[i].type == shader::Type::Vertex ? "vertex" : "pixel",
                         (unsigned long long)rawShaders[i].hash,
                         entry.translation.ok ? "driver refused the module"
                                              : entry.translation.error.c_str());
                }
                g.shaders.emplace(rawShaders[i].hash, std::move(entry));
            }
        }

        // Stage 2: deduplicate adapted PipelineKeys and prewarm PSOs in parallel across all cores.
        struct PrewarmTask
        {
            PipelineKey key{};
            Recorded adapted{};
            VkShaderModule vertexMod = VK_NULL_HANDLE;
            VkShaderModule pixelMod = VK_NULL_HANDLE;
            const Shader* vertexPtr = nullptr;
            const Shader* pixelPtr = nullptr;
        };
        std::vector<PrewarmTask> tasks;
        tasks.reserve(wanted.size());
        std::unordered_set<PipelineKey, WordsHash> seenKeys;
        seenKeys.reserve(wanted.size() * 2u + 1u);

        for (const Recorded& want : wanted)
        {
            auto vertex = g.shaders.find(want.vertexShader);
            if (vertex == g.shaders.end() || !vertex->second.module) continue;
            const Shader* pixelPtr = nullptr;
            if (want.pixelShader != 0)
            {
                auto pixel = g.shaders.find(want.pixelShader);
                if (pixel == g.shaders.end() || !pixel->second.module) continue;
                pixelPtr = &pixel->second;
            }
            PipelineKey key;
            key.vertexShader = want.vertexShader;
            key.pixelShader = want.pixelShader;
            key.colourCount = pixelPtr ? std::clamp(want.colourCount, 1u, 4u) : 0u;
            for (int c = 0; c < 4; c++)
            {
                key.colourFormats[c] = pixelPtr ? want.colourFormats[c] : 0u;
                key.blendControls[c] = pixelPtr ? want.blendControls[c] : 0u;
            }
            const gpu::DepthControl recDepth{ want.depthControl };
            const bool recUsesDepth = (pixelPtr == nullptr) ||
                                      pixelPtr->translation.writesDepth ||
                                      recDepth.ZEnable() || recDepth.ZWrite() || recDepth.StencilEnable() ||
                                      vk::pipeline::PipelineLibraries();
            (void)recUsesDepth;
            // Preserve want.depthFormat even when recUsesDepth is false so pipelines
            // recorded under keepOpenPassDepth are prewarmed with their exact key.
            key.depthFormat = want.depthFormat ? uint32_t(g.depthFormat) : 0u;
            key.topology = want.topology;
            key.colourMask = pixelPtr ? want.colourMask : 0u;
            key.samples = g.msaa ? std::max(want.samples, 1u) : uint32_t(VK_SAMPLE_COUNT_1_BIT);

            if (!seenKeys.insert(key).second) continue;

            Recorded adapted = want;
            adapted.depthFormat = key.depthFormat;
            adapted.samples = key.samples;
            g.recorded.push_back(adapted);

            if (g.pipelines.find(key) != g.pipelines.end()) continue;

            PrewarmTask task;
            task.key = key;
            task.adapted = adapted;
            task.vertexMod = vertex->second.module;
            task.pixelMod = pixelPtr ? pixelPtr->module : VK_NULL_HANDLE;
            task.vertexPtr = &vertex->second;
            task.pixelPtr = pixelPtr;
            tasks.push_back(task);
        }

        g.prewarmWanted = uint32_t(tasks.size());
        g_prewarmTotalAtom.store(g.prewarmWanted, std::memory_order_relaxed);
        g_prewarmDoneAtom.store(0, std::memory_order_relaxed);
        g_bootStageAtom.store(2, std::memory_order_relaxed);

        std::atomic<uint32_t> coldBuilds{ 0 };
        if (!tasks.empty())
        {
            if (vk::pipeline::PipelineLibraries())
            {
                uint32_t lastPct = 0;
                for (size_t i = 0; i < tasks.size(); ++i)
                {
                    if (EnsurePipeline(tasks[i].key, *tasks[i].vertexPtr, tasks[i].pixelPtr))
                        g.prewarmed++;
                    g_prewarmDoneAtom.store(uint32_t(i + 1), std::memory_order_relaxed);
                    const uint32_t pct = uint32_t(100ull * (i + 1) / tasks.size());
                    if (pct >= lastPct + 25) { LOGI("compiling shaders: %u%%", pct); lastPct = pct; }
                }
            }
            else
            {
                std::vector<VkPipeline> builtPipes(tasks.size(), VK_NULL_HANDLE);
                std::atomic<size_t> nextPipe{ 0 };
                std::atomic<uint32_t> doneCount{ 0 };
                std::atomic<uint32_t> nextPctMilestone{ 25 };
                std::atomic<uint32_t> nextPersistMilestone{ 350 };
                std::atomic<uint64_t> totalCompileUs{ 0 };

                auto pipeWorker = [&] {
                    platform::SetThreadName("PrewarmPSO");
                    platform::InteractiveThreadPriority();
                    for (;;)
                    {
                        const size_t idx = nextPipe.fetch_add(1, std::memory_order_relaxed);
                        if (idx >= tasks.size()) break;
                        const PrewarmTask& task = tasks[idx];
                        const auto t0 = std::chrono::steady_clock::now();
                        const VkPipeline built = BuildPipeline(task.key, task.vertexMod, task.pixelMod);
                        const uint64_t took = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t0).count());
                        builtPipes[idx] = built;
                        totalCompileUs.fetch_add(took, std::memory_order_relaxed);
                        if (took > 3000)
                        {
                            const uint32_t cb = coldBuilds.fetch_add(1, std::memory_order_relaxed) + 1;
                            uint32_t pm = nextPersistMilestone.load(std::memory_order_relaxed);
                            if (cb >= pm && nextPersistMilestone.compare_exchange_strong(pm, pm + 350))
                            {
                                vk::pipeline::Persist();
                            }
                        }
                        const uint32_t done = doneCount.fetch_add(1, std::memory_order_relaxed) + 1;
                        g_prewarmDoneAtom.store(done, std::memory_order_relaxed);
                        const uint32_t pct = uint32_t(100ull * done / tasks.size());
                        uint32_t mile = nextPctMilestone.load(std::memory_order_relaxed);
                        if (mile <= 100 && pct >= mile &&
                            nextPctMilestone.compare_exchange_strong(mile, mile + 25))
                        {
                            LOGI("compiling shaders: %u%% (%u/%u)", mile, done, uint32_t(tasks.size()));
                        }
                    }
                };
                const unsigned nThreads = std::min<unsigned>(workerCount, unsigned(tasks.size()));
                std::vector<platform::GuestThread> pool;
                pool.reserve(nThreads);
                for (unsigned t = 0; t < nThreads; ++t) pool.emplace_back(pipeWorker);
                for (auto& th : pool) th.join();

                const uint64_t sumUs = totalCompileUs.load(std::memory_order_relaxed);
                g.compileMicroseconds += sumUs;
                report::Add(report::kPipeline, sumUs);
                for (size_t i = 0; i < tasks.size(); ++i)
                {
                    const VkPipeline built = builtPipes[i];
                    if (built) g.prewarmed++;
                    else LOGW("renderer: pipeline for %016llX/%016llX rejected",
                              (unsigned long long)tasks[i].key.vertexShader,
                              (unsigned long long)tasks[i].key.pixelShader);
                    g.pipelines[tasks[i].key] = built;
                }
                InvalidatePipelineCache();
            }
        }

        g.prewarmMicroseconds = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count());
        LOGI("renderer: prewarmed %u of %u pipelines over %zu shaders in %llu us (cold=%u, threads=%u)",
             g.prewarmed, g.prewarmWanted, g.shaders.size(),
             (unsigned long long)g.prewarmMicroseconds,
             coldBuilds.load(std::memory_order_relaxed), workerCount);

        // Immediately persist VkPipelineCache if any cold pipelines were compiled or if the
        // pipeline cache file does not exist yet, so progress is never lost on app close.
        bool needPipePersist = coldBuilds.load(std::memory_order_relaxed) > 0;
        if (!needPipePersist)
        {
            if (const char* pPath = env::Text("MW2_PIPELINE_CACHE"))
            {
                std::error_code ec;
                if (!std::filesystem::exists(pPath, ec)) needPipePersist = true;
            }
        }
        if (needPipePersist)
            vk::pipeline::Persist();
        if (wanted.size() > g.recorded.size() + 16)
            WriteShaderCache();
    }
}

void vk::renderer::SaveCachesSoon()
{
    detail::g_saveAsked = true;
    detail::g_forceSave = true;
}

#endif  // MW2_HAVE_VULKAN
