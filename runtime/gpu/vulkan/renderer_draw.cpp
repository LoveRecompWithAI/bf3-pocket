// A draw: the render target and pass it goes into, its constants and
// textures, the fixed-function state, and the command itself.
#include "renderer_state.h"
#include "gpu_flight_recorder.h"
#include "../../diagnostics.h"
#include "texture_cache.h"
#include "texture_formats.h"
#include "../memory_watch.h"
#include "../texture.h"
#include "../../guest.h"
#include "../../kernel/physical.h"
#include "../../log.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_set>

#ifdef MW2_HAVE_VULKAN

extern "C" int  bf3_get_graphics_preset(void);
extern "C" int  bf3_get_gfx_shadows(void);
extern "C" int  bf3_get_gfx_postprocess(void);
extern "C" int  bf3_get_gfx_particles(void);
extern "C" int  bf3_get_gfx_viewdistance(void);
extern "C" void bf3_note_gfx_culled_draws(int count);

namespace vk::renderer::detail
{
    void ScissorOf(const gpu::RegisterFile& r, VkRect2D& scissor)
    {
        constexpr uint32_t kPaScWindowOffset = 0x2080;
        const uint32_t rawTl = r[gpu::PA_SC_WINDOW_SCISSOR_TL];
        const gpu::ScissorCorner topLeft{ rawTl };
        const gpu::ScissorCorner bottomRight{ r[gpu::PA_SC_WINDOW_SCISSOR_BR] };
        int32_t tlX = int32_t(topLeft.X());
        int32_t tlY = int32_t(topLeft.Y());
        int32_t brX = int32_t(bottomRight.X());
        int32_t brY = int32_t(bottomRight.Y());
        if ((rawTl & 0x80000000u) == 0)
        {
            const uint32_t winOff = r[kPaScWindowOffset];
            const int32_t offX = (int32_t(winOff << 17)) >> 17;
            const int32_t offY = (int32_t((winOff >> 16) << 17)) >> 17;
            tlX += offX;
            tlY += offY;
            brX += offX;
            brY += offY;
        }
        tlX = std::clamp(tlX, 0, 8192);
        tlY = std::clamp(tlY, 0, 8192);
        brX = std::clamp(brX, tlX, 8192);
        brY = std::clamp(brY, tlY, 8192);
        scissor.offset = { tlX, tlY };
        scissor.extent = { uint32_t(brX - tlX), uint32_t(brY - tlY) };
    }

    // The viewport is a scale and an offset rather than a rectangle, and
    // PA_CL_VTE_CNTL says which of the six terms apply at all.
    void ViewportOf(const gpu::RegisterFile& r, const VkRect2D& scissor,
                    bool pixelWritesDepth, VkViewport& viewport)
    {
        auto asFloat = [&](uint32_t index) { return std::bit_cast<float>(r[index]); };
        const gpu::ViewportControl control{ r[gpu::PA_CL_VTE_CNTL] };

        const float xScale = control.XScale() ? asFloat(gpu::PA_CL_VPORT_XSCALE) : 1.0f;
        const float yScale = control.YScale() ? asFloat(gpu::PA_CL_VPORT_XSCALE + 2) : 1.0f;
        const float xOffset = control.XOffset() ? asFloat(gpu::PA_CL_VPORT_XSCALE + 1) : 0.0f;
        const float yOffset = control.YOffset() ? asFloat(gpu::PA_CL_VPORT_XSCALE + 3) : 0.0f;
        float x = xOffset - xScale, y = yOffset - yScale;
        float w = 2.0f * xScale, h = 2.0f * yScale;
        // A viewport of no width is not a transform, it is an unset register.
        if (w == 0.0f || h == 0.0f)
        {
            x = float(scissor.offset.x);
            y = float(scissor.offset.y);
            w = float(scissor.extent.width);
            h = float(scissor.extent.height);
        }
        else if ((r[gpu::PA_SU_SC_MODE_CNTL] >> 16) & 1u)
        {
            // PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE shifts post-viewport
            // coordinates by PA_SC_WINDOW_OFFSET (e.g. (-640, -352) when rendering
            // Frostbite's 1280x704 G-Buffer across 640x704 / 640x352 EDRAM tiles).
            const uint32_t winOff = r[gpu::PA_SC_WINDOW_OFFSET];
            const int32_t offX = (int32_t(winOff << 17)) >> 17;
            const int32_t offY = (int32_t((winOff >> 16) << 17)) >> 17;
            x += float(offX);
            y += float(offY);
        }

        viewport.x = x;
        viewport.y = y;
        viewport.width = w;
        viewport.height = h;
        if (pixelWritesDepth)
        {
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;
        }
        else
        {
            const float zScale = control.ZScale() ? asFloat(gpu::PA_CL_VPORT_XSCALE + 4) : 1.0f;
            const float zOffset = control.ZOffset() ? asFloat(gpu::PA_CL_VPORT_XSCALE + 5) : 0.0f;
            const uint32_t clipCntl = r[gpu::PA_CL_CLIP_CNTL];
            const bool dxClip = (clipCntl == 0) || (((clipCntl >> 19) & 1u) != 0);
            const float hostOffsetZ = dxClip ? zOffset : (zOffset - zScale);
            const float hostScaleZ = dxClip ? zScale : (zScale * 2.0f);
            // Preserve reversed-Z (minDepth = 1.0, maxDepth = 0.0 when zOffset = 1, zScale = -1):
            // core Vulkan 1.0+ and Metal MTLViewport both support minDepth > maxDepth natively.
            viewport.minDepth = std::clamp(hostOffsetZ, 0.0f, 1.0f);
            viewport.maxDepth = std::clamp(hostOffsetZ + hostScaleZ, 0.0f, 1.0f);
        }
    }

    // Slots neither shader names are left empty: the layout declares all
    // thirty-two, but a shader cannot read what it did not declare.
    //
    // `scaled` gets a bit for each slot bound to a resolve's copy, whose image
    // is State::scale times the size the title gave it.
    VkDescriptorSet TextureSetFor(const gpu::RegisterFile& r, uint32_t mask, const uint8_t* kinds,
                                  uint32_t& scaled)
    {
        scaled = 0;
        Stopwatch watch(g.textureNanoseconds);
        uint64_t ids[vk::textures::kSlots]{};
        for (uint32_t slot = 0; slot < vk::textures::kSlots; slot++)
        {
            if (!(mask & (1u << slot))) continue;
            gpu::TextureFetch fetch;
            for (uint32_t i = 0; i < 6; i++)
                fetch.d[i] = r[gpu::kConstantBaseFetch + slot * 6 + i];
            if (!fetch.IsTexture() || (!fetch.BaseAddress() && !fetch.MipAddress())) continue;
            auto found = g.resolvedTo.find(fetch.BaseAddress());
            if (found != g.resolvedTo.end())
            {
                const Resolved& pub = found->second.copies[found->second.newest];
                // Keep resolved EDRAM targets intact across page-watch hits:
                // resolved targets share 64KB watch pages with adjacent guest
                // allocations during explosions/effects, and erasing g.resolvedTo
                // falls back to unpopulated zeroed guest RAM (turning terrain/lighting black).
                (void)pub;
            }
            const Resolved* newest = FindResolvedForFetch(fetch);
            if (newest && newest->view)
            {
                {
                    if (fetch.Dimension() == gpu::TextureDimension::Cube &&
                        fetch.Width() == fetch.Height())
                    {
                        if (VkImageView cubeView = FindResolvedCubeView(
                                fetch.BaseAddress(), fetch.Width(), fetch))
                        {
                            const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(cubeView));
                            ids[slot] = vk::textures::Adopt(key, cubeView, fetch);
                            if (ids[slot])
                            {
                                scaled |= 1u << slot;
                                if (g.drawRecord) NoteDrawTexture(slot, fetch, ids[slot], true);
                                continue;
                            }
                        }
                    }
                    const auto fmtInfo = gpu::TextureFormatOf(fetch.Format());
                    const uint32_t fetchBpp = std::max(1u, fmtInfo.bitsPerBlock / 8);
                    const bool depthAtlasOk =
                        newest->depth &&
                        fetch.Width() >= newest->width && fetch.Height() >= newest->height;
                    const bool dimOk =
                        fetch.Dimension() != gpu::TextureDimension::Cube &&
                        fetch.Dimension() != gpu::TextureDimension::D3 &&
                        fmtInfo.blockWidth == 1 && fmtInfo.blockHeight == 1 &&
                        (!newest->texelBytes || fetchBpp == newest->texelBytes) &&
                        (depthAtlasOk ||
                         ResolveDimsCompatible(fetch.Width(), fetch.Height(), newest->width, newest->height));
                    if (dimOk)
                    {
                        if (!newest->depth && fetch.Width() && fetch.Height() &&
                            (fetch.Width() < newest->width || fetch.Height() < newest->height))
                        {
                            if (VkImageView cropView = FindResolvedCropView(
                                    fetch.BaseAddress(), newest->format,
                                    fetch.Width(), fetch.Height(), fetch, newest->swapRB))
                            {
                                const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(cropView));
                                ids[slot] = vk::textures::Adopt(key, cropView, fetch);
                                if (ids[slot])
                                {
                                    scaled |= 1u << slot;
                                    if (g.drawRecord) NoteDrawTexture(slot, fetch, ids[slot], true);
                                    continue;
                                }
                            }
                        }
                        const bool linearise = !newest->depth && fetch.Linearises() && newest->gammaView;
                        const VkFormat viewFmt = linearise
                            ? VkFormat(vk::formats::SrgbFormatFor(newest->format))
                            : newest->format;
                        const VkImageView swizView = FindSwizzledResolvedView(
                            newest->image, viewFmt, VK_IMAGE_VIEW_TYPE_2D,
                            newest->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                            1, 1, fetch, !newest->depth && newest->swapRB);
                        const VkImageView targetView =
                            swizView ? swizView : (linearise ? newest->gammaView : newest->view);
                        const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(targetView));
                        ids[slot] = vk::textures::Adopt(key, targetView, fetch);
                        if (ids[slot])
                        {
                            scaled |= 1u << slot;
                            if (g.drawRecord) NoteDrawTexture(slot, fetch, ids[slot], true);
                            continue;
                        }
                    }
                    if (fetch.Dimension() == gpu::TextureDimension::D2OrStacked &&
                        (fetch.Format() == 2 || fetch.Format() == 6))
                    {
                        const VkFormat reintFmt = (fetch.Format() == 2)
                            ? VK_FORMAT_R8_UNORM
                            : VK_FORMAT_R8G8B8A8_UNORM;
                        if (VkImageView reintView = FindResolvedReinterpretView(
                                fetch.BaseAddress(), reintFmt, fetch.Width(), fetch.Height(), fetch))
                        {
                            const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(reintView));
                            ids[slot] = vk::textures::Adopt(key, reintView, fetch);
                            if (ids[slot])
                            {
                                if (g.drawRecord) NoteDrawTexture(slot, fetch, ids[slot], true);
                                continue;
                            }
                        }
                    }
                    if (!dimOk)
                    {
                        bf3::ftrace::NoteResolveMiss(
                            slot, fetch.BaseAddress(), fetch.Width(), fetch.Height(),
                            fetch.Format(), newest->width, newest->height,
                            newest->texelBytes, newest->depth);
                        if (diag::kOn && TracePasses() && DiagnoseHere() && g.passFrames <= TracePasses())
                        {
                            LOGK("resolve-miss: slot %u addr %08X fetch %ux%u fmt %u dim %u bpp %u vs resolved %ux%u bpp %u depth %d",
                                 slot, fetch.BaseAddress(), fetch.Width(), fetch.Height(),
                                 fetch.Format(), unsigned(fetch.Dimension()), fetchBpp,
                                 newest->width, newest->height, newest->texelBytes, newest->depth ? 1 : 0);
                        }
                    }
                }
            }
            ids[slot] = vk::textures::Upload(fetch, nullptr);
            // MW2_MARK_EMPTY: the world pass is the multisampled one; the
            // interface and the post chain are not. A texture read from an empty
            // block matters when a draw into the world binds it.
            if constexpr (diag::kOn)
                if (ids[slot] && g.currentSamples > 1)
                    ids[slot] = vk::textures::NoteDrawnInWorld(ids[slot]);
            if (g.drawRecord) NoteDrawTexture(slot, fetch, ids[slot], false);
        }
        return static_cast<VkDescriptorSet>(vk::textures::DescriptorSet(ids, kinds));
    }

    // A draw as the recorder thread makes it: the state that changed since the
    // last draw in the command buffer, and the draw. Which state changed is
    // decided here, on the consumer, against State::Bound.
    struct DrawOp
    {
        enum : uint32_t
        {
            kNdc = 1, kPipeline = 2, kViewport = 4, kScissor = 8, kDepthBias = 16,
            kStencil = 32, kConstants = 64, kTextures = 128, kAlphaTest = 256,
            kIndexBuffer = 512, kIndexed = 1024, kFaces = 2048, kDepthTests = 4096,
            kScaled = 8192, kParamGen = 16384, kPointSprite = 32768, kPointSize = 65536,
        };
        uint32_t set = 0;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkViewport viewport{};
        VkRect2D scissor{};
        float ndc[4]{};
        float depthBias[2]{};
        uint32_t stencil[2]{};
        uint32_t push[4]{};
        State::Bound::ParamGenPush paramGen{};
        uint32_t pointSpriteMask = 0;
        float pointSize[4]{};
        State::Bound::ScaledPush scaled{};
        VkCullModeFlags cullMode = 0;
        VkFrontFace frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        DepthTests depthTests{};
        VkDescriptorSet constantSet = VK_NULL_HANDLE, textureSet = VK_NULL_HANDLE;
        uint32_t dynamic[bindings::kConstantBlocks]{};
        VkBuffer indexBuffer = VK_NULL_HANDLE;
        VkIndexType indexType = VK_INDEX_TYPE_UINT16;
        uint32_t count = 0, firstIndex = 0;
        int32_t vertexOffset = 0;

        void operator()(VkCommandBuffer command) const
        {
            // The pixel stage's range runs over these bytes on its way to the
            // scaled slots, so a write of them names both stages.
            constexpr VkShaderStageFlags kBoth = VK_SHADER_STAGE_VERTEX_BIT |
                                                 VK_SHADER_STAGE_FRAGMENT_BIT;
            if (set & kNdc)
                vkCmdPushConstants(command, layout, kBoth,
                                   bindings::kVertexPushOffset, sizeof ndc, ndc);
            if (set & kScaled)
                vkCmdPushConstants(command, layout, kBoth,
                                   bindings::kScaledPushOffset, sizeof scaled, &scaled);
            if (set & kPipeline)
                vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            if (set & kViewport) vkCmdSetViewport(command, 0, 1, &viewport);
            if (set & kScissor) vkCmdSetScissor(command, 0, 1, &scissor);
            if (set & kDepthBias) vkCmdSetDepthBias(command, depthBias[0], 0.0f, depthBias[1]);
            if (set & kFaces)
            {
                dispatch.setCullMode(command, cullMode);
                dispatch.setFrontFace(command, frontFace);
            }
            if (set & kDepthTests)
            {
                const DepthTests& d = depthTests;
                dispatch.setDepthTestEnable(command, d.depthTest);
                dispatch.setDepthWriteEnable(command, d.depthWrite);
                dispatch.setDepthCompareOp(command, d.depthCompare);
                dispatch.setStencilTestEnable(command, d.stencilTest);
                dispatch.setStencilOp(command, VK_STENCIL_FACE_FRONT_BIT, d.front.failOp,
                                      d.front.passOp, d.front.depthFailOp, d.front.compareOp);
                dispatch.setStencilOp(command, VK_STENCIL_FACE_BACK_BIT, d.back.failOp,
                                      d.back.passOp, d.back.depthFailOp, d.back.compareOp);
            }
            if (set & kStencil)
            {
                const VkStencilFaceFlags faces[2] = { VK_STENCIL_FACE_FRONT_BIT,
                                                      VK_STENCIL_FACE_BACK_BIT };
                for (uint32_t i = 0; i < 2; i++)
                {
                    const gpu::StencilRefMask state{ stencil[i] };
                    vkCmdSetStencilCompareMask(command, faces[i], state.Mask());
                    vkCmdSetStencilWriteMask(command, faces[i], state.WriteMask());
                    vkCmdSetStencilReference(command, faces[i], state.Reference());
                }
            }
            if (set & kConstants)
                vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
                                        bindings::kConstantSet, 1, &constantSet,
                                        bindings::kConstantBlocks, dynamic);
            if (set & kTextures)
                vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
                                        bindings::kTextureSet, 1, &textureSet, 0, nullptr);
            if (set & kAlphaTest)
                vkCmdPushConstants(command, layout, kBoth,
                                   bindings::kPixelPushOffset, sizeof push, push);
            if (set & kParamGen)
                vkCmdPushConstants(command, layout, kBoth,
                                   bindings::kParamGenPushOffset, sizeof paramGen, &paramGen);
            if (set & kPointSprite)
                vkCmdPushConstants(command, layout, kBoth,
                                   bindings::kPointSpritePushOffset, sizeof pointSpriteMask, &pointSpriteMask);
            if (set & kPointSize)
                vkCmdPushConstants(command, layout, kBoth,
                                   bindings::kPointSizePushOffset, sizeof pointSize, pointSize);
            if (set & kIndexBuffer) vkCmdBindIndexBuffer(command, indexBuffer, 0, indexType);
            if (set & kIndexed) vkCmdDrawIndexed(command, count, 1, firstIndex, vertexOffset, 0);
            else vkCmdDraw(command, count, 1, uint32_t(std::max<int32_t>(0, vertexOffset)), 0);
        }
    };
}

using namespace vk::renderer::detail;

void vk::renderer::Draw(const gpu::RegisterFile& r, const DrawCall& call)
{
    Stopwatch watch(g.drawNanoseconds);
    if (!g.device) return;
    FlushPhysicalInvalidations();
    // A flash hunt's record of this draw, open until it returns however it does.
    if constexpr (diag::kOn)
        g.drawRecord = BeginDrawRecord(r, call.vertexHash, call.pixelHash, call.primitive,
                                       call.indexCount, call.indexed ? call.indexAddress : 0);
    struct CloseRecord { ~CloseRecord() { g.drawRecord = nullptr; } } closeRecord;
    // Everything up to the indices: the shaders, the scissor, the render target
    // and the pass and framebuffer that go with it.
    const auto setupFrom = Timing() ? std::chrono::steady_clock::now()
                                    : std::chrono::steady_clock::time_point{};
    g.draws++;

    const VkPrimitiveTopology topology = TopologyFor(call.primitive);
    if (topology == VK_PRIMITIVE_TOPOLOGY_MAX_ENUM) { Skip("primitive type"); return; }

    // PA_CL_CLIP_CNTL.DX_RASTERIZATION_KILL (bit 22) disables rasterisation on Xenos
    // (used for vertex/memexport-only draws whose exports ExecuteVertexMemExport already ran).
    if ((r[gpu::PA_CL_CLIP_CNTL] & 0x00400000u) != 0u)
    {
        Skip("rasterization kill");
        return;
    }

    const gpu::EdramMode edramMode = gpu::EdramMode(r[gpu::RB_MODECONTROL] & 7);
    const bool depthOnly = (edramMode == gpu::EdramMode::DepthOnly);
    const gpu::ColorControl earlyColorCtrl{ r[gpu::RB_COLORCONTROL] };
    const bool alphaToMaskCutout =
        earlyColorCtrl.AlphaToMask() &&
        gpu::BlendControl{ r[gpu::RB_BLENDCONTROL0] }.IsPassThrough();
    const bool needAlphaTest =
        !depthOnly &&
        ((earlyColorCtrl.AlphaTest() && earlyColorCtrl.AlphaFunc() != 7u) ||
         alphaToMaskCutout);
    constexpr uint64_t kAlphaTestHashSalt = 0xA1FA7E57A1FA7E57ULL;
    const uint64_t effectivePixelHash = depthOnly
        ? 0ull
        : (needAlphaTest ? (call.pixelHash ^ kAlphaTestHashSalt) : call.pixelHash);

    const Shader* vertex = ShaderFor(shader::Type::Vertex, call.vertexHash,
                                     call.vertexCode, call.vertexWords);
    const Shader* pixel = depthOnly
        ? nullptr
        : ShaderFor(shader::Type::Pixel, effectivePixelHash,
                    call.pixelCode, call.pixelWords, needAlphaTest);
    if (!vertex || (!depthOnly && !pixel)) { Skip("shader not translated"); return; }
    static const shader::Translation kEmptyPixelTranslation{};
    const shader::Translation& pxTrans = pixel ? pixel->translation : kEmptyPixelTranslation;

    VkRect2D scissor{};
    ScissorOf(r, scissor);
    if (!scissor.extent.width || !scissor.extent.height) { Skip("empty scissor"); return; }

    const gpu::SurfaceInfo surface{ r[gpu::RB_SURFACE_INFO] };
    const gpu::ColorInfo colour{ r[gpu::RB_COLOR_INFO] };
#if !defined(__APPLE__)
    // diagnostics: BF3_TRACE_FINAL_FRAME=<renderer frame> lists every draw into colour tile 0 / format 0
    // (the final frame target) with its shader pair, for MW2_SKIP_SHADER bisection.
    {
        static const uint64_t s_traceFrame = diag::Number("BF3_TRACE_FINAL_FRAME");
        if (s_traceFrame && g.frames == s_traceFrame && colour.BaseTile() == 0 && colour.Format() == 0)
            LOGK("final-draw: vs %016llx ps %016llx prim %u count %u blend %08X mask %08X depth %08X",
                 (unsigned long long)call.vertexHash, (unsigned long long)call.pixelHash, unsigned(call.primitive),
                 unsigned(call.indexCount), r[gpu::RB_BLENDCONTROL0], r[gpu::RB_COLOR_MASK], r[gpu::RB_DEPTHCONTROL]);
    }
#endif
    const gpu::DepthInfo depthInfo{ r[gpu::RB_DEPTH_INFO] };
    const gpu::DepthControl depthState{ r[gpu::RB_DEPTHCONTROL] };
    const gpu::ViewportControl viewportControl{ r[gpu::PA_CL_VTE_CNTL] };
    if (!surface.Pitch()) { Skip("no surface pitch"); return; }

    // Live in-game Graphics Settings (0 = Low, 1 = Medium, 2 = High) for
    // Shadows, Post-Process, Particles, and View Distance, applied immediately.
    static uint64_t s_cullTrackFrame = 0;
    static int      s_culledThisFrame = 0;
    static uint32_t s_frameDrawIndex = 0;
    static uint32_t s_frameParticleDraws = 0;
    if (g.frames != s_cullTrackFrame)
    {
        bf3_note_gfx_culled_draws(s_culledThisFrame);
        s_cullTrackFrame = g.frames;
        s_culledThisFrame = 0;
        s_frameDrawIndex = 0;
        s_frameParticleDraws = 0;
    }
    const uint32_t curFrameDraw = ++s_frameDrawIndex;
    if (!g.guestCounting)
    {
        const int ppLvl = bf3_get_gfx_postprocess();
        const int ptLvl = bf3_get_gfx_particles();

        // Shadow cascades & view distance are configured directly in Frostbite 2's Game.cfg
        // (ShadowmapResolution, ShadowmapSliceCount, SpotLightShadowmapEnable, VisualTerrain.LodScale,
        // Occlusion.NormalViewDistance). Never drop opaque G-buffer meshes or shadow casters mid-pass,
        // which caused missing distant buildings/props and shadow flickering.

        // Post-traitement (Bloom / Blur / DOF offscreen quarter-res passes on Low preset only)
        if (ppLvl == 0 && !depthOnly && !depthState.ZEnable() && !depthState.ZWrite() &&
            call.indexCount <= 6u && scissor.extent.width <= 360u && scissor.extent.height <= 200u)
        {
            const gpu::ColorInfo col0{ r[gpu::RB_COLOR_INFO] };
            if (col0.BaseTile() > 0u && col0.Format() == 32u /* 16_16_16_16_FLOAT */)
            {
                s_culledThisFrame++;
                Skip("post-process bloom/blur LOD");
                return;
            }
        }
        // Particules & impacts: NEVER cull small quad bursts (indexCount 6..96 = blood droplets &
        // bullet splatters — dropping those left only 1px POINT_LIST sparks!). Only cap extreme
        // runaway emitter storms when total particle draws exceed the high per-frame safety pool.
        else if (call.primitive != 8 && !depthOnly &&
                 !depthState.ZWrite() && depthState.ZEnable() &&
                 !gpu::BlendControl{ r[gpu::RB_BLENDCONTROL0] }.IsPassThrough())
        {
            const uint32_t curPt = ++s_frameParticleDraws;
            const uint32_t maxPtPool = (ptLvl == 0) ? 600u : (ptLvl == 1) ? 950u : 1600u;
            if (curPt > maxPtPool && call.indexCount > 192u && call.indexCount <= 512u)
            {
                s_culledThisFrame++;
                Skip("particle storm safety cap");
                return;
            }
        }
    }

    // Titles clear EDRAM by drawing rectangles with the depth or stencil test
    // ALWAYS (or depth/stencil off for colour-only fast clears) and the viewport
    // transform off (see ClearAliasedDepth / ClearAliasedColour).
    const bool clearDepthOrStencil =
        (depthState.ZEnable() && depthState.ZWrite() && depthState.ZFunc() == 7) ||
        (depthState.StencilEnable() && depthState.StencilFunc() == 7);
    const bool clearColourOnly =
        edramMode == gpu::EdramMode::ColorDepth &&
        !depthState.ZEnable() && !depthState.StencilEnable() &&
        scissor.extent.width >= 4096 && scissor.extent.height >= 4096 &&
        gpu::BlendControl{ r[gpu::RB_BLENDCONTROL0] }.IsPassThrough() &&
        (r[gpu::RB_COLOR_MASK] & 0xFu) != 0 &&
        pxTrans.textureMask == 0 &&
        vertex->translation.vertexFetchMask != 0;
    const bool clearRectangles = call.primitive == 8 &&
                                 (clearDepthOrStencil || clearColourOnly) &&
                                 !viewportControl.XScale() && !viewportControl.YScale();

    // Extracts the clear depth value, clear colour, origin bounds, and covered
    // EDRAM tile spans (both depth and colour) from an EDRAM clear rectangle's
    // vertex stream.
    const auto extractClearRectInfo = [&](uint32_t depthFromTile,
                                          uint32_t colourFromTile,
                                          float& outClearDepth,
                                          uint32_t& outDepthToTile,
                                          uint32_t& outColourToTile,
                                          float (&outClearColour)[4],
                                          bool& outFullOriginClear)
    {
        outClearDepth = 0.0f;
        outDepthToTile = 2048u;
        outColourToTile = 2048u;
        outClearColour[0] = outClearColour[1] = outClearColour[2] = outClearColour[3] = 0.0f;
        outFullOriginClear = false;
        const shader::Translation& vs = vertex->translation;
        if (!vs.vertexFetchMask || call.indexed || call.indexCount < 3) return;

        auto swapDword = [](uint32_t raw, uint32_t endian) -> uint32_t {
            switch (endian & 3u)
            {
            case 1:  return ((raw & 0x00FF00FFu) << 8) | ((raw >> 8) & 0x00FF00FFu);
            case 2:  return __builtin_bswap32(raw);
            case 3:  return (raw << 16) | (raw >> 16);
            default: return raw;
            }
        };

        for (uint32_t slot = 0; slot < bindings::kFetchSlots; slot++)
        {
            if (slot < 32 && !(vs.vertexFetchMask & (1u << slot))) continue;
            const uint32_t stride = vs.vertexFetchStride[slot];
            if (stride < 3 || stride > 32) continue;
            if (vs.vertexDwordKind[slot][2] != uint8_t(shader::VertexDwordKind::Float32)) continue;
            const uint32_t d0 = r[gpu::kConstantBaseFetch + slot * 2];
            const uint32_t d1 = r[gpu::kConstantBaseFetch + slot * 2 + 1];
            if ((d0 & 3u) != 3u) continue;
            const uint32_t va = kernel::FromPhysical(d0 & ~3u);
            if (!va) continue;
            const uint32_t endian = d1 & 3u;
            const int32_t vtxOff = std::max<int32_t>(0, int32_t(r[0x2102]));
            const uint32_t vCount = std::min<uint32_t>(call.indexCount, 12u);

            typedef uint32_t Unaligned32 __attribute__((aligned(1), may_alias));
            const auto* base = reinterpret_cast<const Unaligned32*>(
                guest::Base() + va + uint32_t(vtxOff) * stride * 4u);

            const float z0 = std::bit_cast<float>(swapDword(base[2], endian));
            if (!std::isfinite(z0)) continue;

            float zClear = z0;
            if (viewportControl.ZScale() || viewportControl.ZOffset())
            {
                const float zScale = viewportControl.ZScale()
                                         ? std::bit_cast<float>(r[gpu::PA_CL_VPORT_XSCALE + 4])
                                         : 1.0f;
                const float zOffset = viewportControl.ZOffset()
                                          ? std::bit_cast<float>(r[gpu::PA_CL_VPORT_XSCALE + 5])
                                          : 0.0f;
                const uint32_t clipCntl = r[gpu::PA_CL_CLIP_CNTL];
                const bool dxClip = (clipCntl == 0) || (((clipCntl >> 19) & 1u) != 0);
                const float hostOffsetZ = dxClip ? zOffset : (zOffset - zScale);
                const float hostScaleZ = dxClip ? zScale : (zScale * 2.0f);
                zClear = hostOffsetZ + hostScaleZ * z0;
            }
            outClearDepth = std::clamp(zClear, 0.0f, 1.0f);

            if (stride >= 7)
            {
                const float expScale = std::ldexp(1.0f, colour.ExpBias());
                for (uint32_t c = 0; c < 4; c++)
                {
                    const float cv = std::bit_cast<float>(swapDword(base[3 + c], endian));
                    outClearColour[c] = std::isfinite(cv) ? (cv * expScale) : 0.0f;
                }
            }

            if (vs.vertexDwordKind[slot][0] == uint8_t(shader::VertexDwordKind::Float32))
            {
                float minX = 1e9f, minY = 1e9f, maxX = 0.0f, maxY = 0.0f;
                bool okXY = true;
                for (uint32_t v = 0; v < vCount; v++)
                {
                    const float vx = std::bit_cast<float>(swapDword(base[v * stride + 0], endian));
                    const float vy = std::bit_cast<float>(swapDword(base[v * stride + 1], endian));
                    if (!std::isfinite(vx) || !std::isfinite(vy)) { okXY = false; break; }
                    minX = std::min(minX, vx);
                    minY = std::min(minY, vy);
                    maxX = std::max(maxX, vx);
                    maxY = std::max(maxY, vy);
                }
                if (okXY && maxX > 0.0f && maxY > 0.0f && maxY < 4096.0f)
                {
                    outFullOriginClear =
                        minX <= 0.5f && minY <= 0.5f &&
                        scissor.offset.x == 0 && scissor.offset.y == 0 &&
                        maxX >= float(surface.Pitch()) * 0.5f;
                    const uint32_t msaa = surface.MsaaSamples();
                    const uint32_t sampX = (msaa >= 2) ? 2u : 1u;
                    const uint32_t sampY = (msaa >= 1) ? 2u : 1u;
                    const uint32_t heightTiles = (uint32_t(std::ceil(maxY)) * sampY + 15u) / 16u;

                    const uint32_t depthPitchTiles = (surface.Pitch() * sampX + 79u) / 80u;
                    const uint32_t depthSpan = std::max(1u, depthPitchTiles * heightTiles);
                    outDepthToTile = std::min(2048u, depthFromTile + depthSpan);

                    const uint32_t bppScale =
                        (colour.Format() == 5 || colour.Format() == 7 || colour.Format() == 15)
                            ? 2u : 1u;
                    const uint32_t colourPitchTiles =
                        (surface.Pitch() * sampX * bppScale + 79u) / 80u;
                    const uint32_t colourSpan = std::max(1u, colourPitchTiles * heightTiles);
                    outColourToTile = std::min(2048u, colourFromTile + colourSpan);
                }
            }
            return;
        }
    };

    // Answered before the targets are sized, because the rectangle's scissor is
    // left at its reset value -- 8192 square -- and because D3D9 clears HDR/float
    // EDRAM surfaces (fmt 6, 12, 14) through a 4x MSAA fmt 0 (8_8_8_8) alias
    // or a 2x-fillrate DepthOnly (mode 5) alias with BaseTile(colour) == BaseTile(depth).
    float clearRectDepth = 0.0f;
    uint32_t clearDepthToTile = 2048u;
    uint32_t clearColourToTile = 2048u;
    float clearColour[4]{};
    bool fullOriginClear = false;
    if (clearRectangles)
    {
        extractClearRectInfo(depthInfo.BaseTile(), colour.BaseTile(), clearRectDepth,
                             clearDepthToTile, clearColourToTile, clearColour, fullOriginClear);
    }

    if (clearRectangles && edramMode == gpu::EdramMode::DepthOnly)
    {
        if (!BeginFrame()) { Skip("no command buffer"); return; }
        ClearAliasedDepth(depthInfo.BaseTile(), clearDepthToTile, clearRectDepth,
                          depthState, r[gpu::RB_STENCILREFMASK]);
        const bool depthAliasedColourClear =
            fullOriginClear &&
            colour.BaseTile() == depthInfo.BaseTile() &&
            depthState.ZEnable() && depthState.ZWrite() && depthState.ZFunc() == 7 &&
            depthState.StencilEnable() && depthState.StencilFunc() == 7 &&
            (r[gpu::RB_COLOR_MASK] & 0xFu) == 0xFu;
        if (depthAliasedColourClear)
        {
            ClearAliasedColour(depthInfo.BaseTile(), clearDepthToTile,
                               clearColour, colour.Format());
        }
        Skip(depthAliasedColourClear ? "EDRAM depth-aliased colour+depth clear"
                                    : "EDRAM depth clear");
        return;
    }

    if (clearRectangles && edramMode == gpu::EdramMode::ColorDepth && fullOriginClear)
    {
        const gpu::BlendControl blend0{ r[gpu::RB_BLENDCONTROL0] };
        const bool maskAllowsColour =
            (r[gpu::RB_COLOR_MASK] & 0xFu) != 0 && (pxTrans.colourMask & 1u) != 0;
        const bool writesClearColour =
            maskAllowsColour && (r[gpu::RB_COLOR_MASK] & 0xFu) == 0xFu && blend0.IsPassThrough();
        const bool noOpAdditiveZero =
            maskAllowsColour &&
            blend0.ColorSource() == 1 && blend0.ColorDestination() == 1 && blend0.ColorOp() == 0 &&
            clearColour[0] == 0.0f && clearColour[1] == 0.0f && clearColour[2] == 0.0f;
        if (!maskAllowsColour || writesClearColour || noOpAdditiveZero)
        {
            if (!BeginFrame()) { Skip("no command buffer"); return; }
            if (clearDepthOrStencil)
            {
                ClearAliasedDepth(depthInfo.BaseTile(), clearDepthToTile, clearRectDepth,
                                  depthState, r[gpu::RB_STENCILREFMASK]);
            }
            if (writesClearColour)
            {
                ClearAliasedColour(colour.BaseTile(), clearColourToTile,
                                   clearColour, colour.Format());
            }
            Skip(writesClearColour ? "EDRAM colour+depth clear" : "EDRAM depth clear");
            return;
        }
    }

    uint32_t usePitch = surface.Pitch();
    uint32_t useSamples = surface.MsaaSamples();
    uint32_t matchedClearHeight = 0;
    if (clearRectangles)
    {
        // On Xenos, 4x MSAA (samples == 2) is a 2x2 grid (2x horizontal, 2x
        // vertical), not 4x1, so horizontal sample width doubles for 2x/4x.
        const auto sampleRow = [](uint32_t p, uint32_t s) { return p << (s ? 1u : 0u); };
        const uint32_t row = sampleRow(surface.Pitch(), surface.MsaaSamples());
        const uint32_t format = uint32_t(ColourFormatFor(colour.Format()));
        for (const auto& [key, target] : g.targets)
            if (!key.depth && key.baseTile == colour.BaseTile() && key.format == format &&
                key.samples <= useSamples && sampleRow(key.pitch, key.samples) == row)
            {
                if (key.samples < useSamples || target.height > matchedClearHeight)
                {
                    usePitch = key.pitch;
                    useSamples = key.samples;
                    matchedClearHeight = std::max(matchedClearHeight, target.height);
                }
            }
        if (scissor.extent.height >= 4096 && matchedClearHeight == 0)
        {
            if (BeginFrame())
                ClearAliasedDepth(depthInfo.BaseTile(), clearDepthToTile, clearRectDepth,
                                  depthState, r[gpu::RB_STENCILREFMASK]);
            Skip("EDRAM depth clear");
            return;
        }
    }

    constexpr uint32_t kColorInfoRegs[4] = {
        gpu::RB_COLOR_INFO, gpu::RB_COLOR1_INFO,
        gpu::RB_COLOR2_INFO, gpu::RB_COLOR3_INFO
    };
    constexpr uint32_t kBlendRegs[4] = {
        gpu::RB_BLENDCONTROL0, gpu::RB_BLENDCONTROL1,
        gpu::RB_BLENDCONTROL2, gpu::RB_BLENDCONTROL3
    };
    uint32_t activeMrtMask = 0;
    uint32_t colourCount = depthOnly ? 0u : 1u;
    if (edramMode == gpu::EdramMode::ColorDepth)
    {
        for (uint32_t i = 0; i < 4; i++)
            if ((pxTrans.colourMask & (1u << i)) &&
                ((r[gpu::RB_COLOR_MASK] >> (i * 4)) & 0xFu))
            {
                activeMrtMask |= 1u << i;
                colourCount = i + 1;
            }
    }

    const bool usesDepthStencil =
        depthOnly || pxTrans.writesDepth ||
        depthState.ZEnable() || depthState.ZWrite() || depthState.StencilEnable() ||
        vk::pipeline::PipelineLibraries();

    // Clamp stale full-height scissors (e.g. 80x720 left over from an earlier pass)
    // on tiny <= 64x64 colour-only micro-passes such as BF3's 42 dynamic 8x8/16x16
    // environment cube-map face renders so TBDR tile scissor/height matches the face.
    if (!depthOnly && !usesDepthStencil && !clearRectangles &&
        activeMrtMask == 1u &&
        viewportControl.XScale() && viewportControl.YScale() &&
        ((r[gpu::PA_CL_CLIP_CNTL] >> 16) & 1u) == 0u &&
        call.primitive != 1u && call.primitive != 2u &&
        call.primitive != 3u && call.primitive != 12u)
    {
        VkViewport vpCheck{};
        ViewportOf(r, scissor, false, vpCheck);
        const float vpMinX = std::min(vpCheck.x, vpCheck.x + vpCheck.width);
        const float vpMaxX = std::max(vpCheck.x, vpCheck.x + vpCheck.width);
        const float vpMinY = std::min(vpCheck.y, vpCheck.y + vpCheck.height);
        const float vpMaxY = std::max(vpCheck.y, vpCheck.y + vpCheck.height);
        if (std::isfinite(vpMinX) && std::isfinite(vpMaxX) &&
            std::isfinite(vpMinY) && std::isfinite(vpMaxY) &&
            vpMinX >= -0.5f && vpMinY >= -0.5f &&
            vpMaxX <= 64.0f && vpMaxY <= 64.0f &&
            vpMaxX > vpMinX && vpMaxY > vpMinY)
        {
            const float pixPad = ((r[gpu::PA_SU_VTX_CNTL] & 1u) == 0u) ? 1.0f : 0.0f;
            const int32_t clX0 = std::max<int32_t>(scissor.offset.x, int32_t(std::floor(std::max(0.0f, vpMinX))));
            const int32_t clY0 = std::max<int32_t>(scissor.offset.y, int32_t(std::floor(std::max(0.0f, vpMinY))));
            const int32_t scX1 = scissor.offset.x + int32_t(scissor.extent.width);
            const int32_t scY1 = scissor.offset.y + int32_t(scissor.extent.height);
            const int32_t clX1 = std::min<int32_t>(scX1, int32_t(std::ceil(vpMaxX + pixPad)));
            const int32_t clY1 = std::min<int32_t>(scY1, int32_t(std::ceil(vpMaxY + pixPad)));
            if (clX1 <= clX0 || clY1 <= clY0)
            {
                Skip("empty micro-viewport scissor");
                return;
            }
            scissor.offset.x = clX0;
            scissor.offset.y = clY0;
            scissor.extent.width = uint32_t(clX1 - clX0);
            scissor.extent.height = uint32_t(clY1 - clY0);
        }
    }

    // A surface has a pitch but no height: how tall it is only shows in the region
    // the draws cover. Clamped, because a scissor left at its reset value asks for
    // a target taller than any display.
    const uint32_t width = std::min(usePitch, 4096u);
    const uint32_t rawHeight = std::clamp(uint32_t(scissor.offset.y) + scissor.extent.height,
                                          32u, 4096u);
    const uint32_t height = (clearRectangles && scissor.extent.height >= 4096 && matchedClearHeight)
                                ? matchedClearHeight
                                : rawHeight;

    Target* colourTargets[4]{};
    if (!depthOnly)
    {
        colourTargets[0] = EnsureTarget({ colour.BaseTile(), usePitch,
                                          uint32_t(ColourFormatFor(colour.Format())),
                                          useSamples, false },
                                        width, height, colour.Format());
        if (!colourTargets[0]) return;
    }
    for (uint32_t i = 1; i < colourCount; i++)
    {
        if (!(activeMrtMask & (1u << i))) continue;
        const gpu::ColorInfo ci{ r[kColorInfoRegs[i]] };
        colourTargets[i] = EnsureTarget({ ci.BaseTile(), usePitch,
                                          uint32_t(ColourFormatFor(ci.Format())),
                                          useSamples, false },
                                        width, height, ci.Format());
        if (!colourTargets[i]) return;
    }

    const bool mayRestoreAliasedDepth =
        (edramMode == gpu::EdramMode::ColorDepth || edramMode == gpu::EdramMode::DepthOnly) &&
        pxTrans.textureMask != 0u &&
        std::abs(int32_t(colour.BaseTile()) - int32_t(depthInfo.BaseTile())) <= 2;

    // When a DepthOnly draw (e.g. BF3's 1-draw deferred stencil light volumes on dTile=1343
    // or G-buffer Z-only interleaves on dTile=1696) lands while a matching colour+depth pass
    // is ALREADY open in Apple Silicon TBDR tile memory and its viewport/scissor fit inside
    // the open pass, keep the colour MRTs attached with colourMask=0 so Metal never flushes
    // and reloads 13 MB of HDR + Depth/Stencil attachments 25 times per frame.
    bool keepOpenPassColoursForDepthOnly = false;
    if (depthOnly && !clearRectangles && g.passOpen && g.currentColourCount > 0 &&
        g.currentDepth != VK_NULL_HANDLE &&
        viewportControl.XScale() && viewportControl.YScale() &&
        scissor.offset.x >= 0 && scissor.offset.y >= 0 &&
        uint32_t(scissor.offset.x) + scissor.extent.width <= g.currentWidth &&
        uint32_t(scissor.offset.y) + scissor.extent.height <= g.currentHeight)
    {
        Target* openDepth = FindTarget(DepthKey(depthInfo.BaseTile(), uint32_t(g.depthFormat),
                                                useSamples));
        if (openDepth && openDepth->view == g.currentDepth && openDepth->pendingClearAspects == 0)
        {
            bool coloursOk = true;
            for (uint32_t i = 0; i < g.currentColourCount; i++)
            {
                Target* ct = g.currentColourTargets[i];
                if (g.currentColours[i] != VK_NULL_HANDLE &&
                    (!ct || ct->view != g.currentColours[i] || ct->pendingClearColor ||
                     ct->samples != openDepth->samples))
                {
                    coloursOk = false;
                    break;
                }
            }
            if (coloursOk)
            {
                keepOpenPassColoursForDepthOnly = true;
                colourCount = g.currentColourCount;
                for (uint32_t i = 0; i < colourCount; i++)
                    colourTargets[i] = g.currentColourTargets[i];
            }
        }
    }

    Target* colourTarget = colourTargets[0];
    bool allOpenColoursMatch =
        g.passOpen && colourTarget != nullptr && g.currentColourCount == colourCount;
    if (allOpenColoursMatch)
    {
        for (uint32_t i = 0; i < colourCount; i++)
        {
            const VkImageView wantView = colourTargets[i] ? colourTargets[i]->view : VK_NULL_HANDLE;
            if (g.currentColours[i] != wantView ||
                (colourTargets[i] && colourTargets[i]->pendingClearColor))
            {
                allOpenColoursMatch = false;
                break;
            }
        }
    }
    const bool mayKeepOpenPassDepth =
        !usesDepthStencil && allOpenColoursMatch && g.currentDepth != VK_NULL_HANDLE;
    // Also attach an already-resident depth/stencil target when opening a full-screen colour
    // pass (e.g. PASS 40 cTile=0 1280x720 HDR right after PASS 39 dTile=1343 DepthOnly) so
    // subsequent alternating stencil volume + light shading draws stay in one TBDR pass.
    Target* preboundDepthCandidate = nullptr;
    if (!usesDepthStencil && !depthOnly && colourTarget != nullptr && colourTarget->width >= 640 &&
        g.lastBoundDepthFrame == g.frames && g.lastBoundDepthTile == depthInfo.BaseTile())
    {
        Target* cand = FindTarget(DepthKey(depthInfo.BaseTile(), uint32_t(g.depthFormat), useSamples));
        if (cand && cand->pendingClearAspects == 0 && cand->samples == colourTarget->samples &&
            cand->width >= colourTarget->width && cand->height >= colourTarget->height)
        {
            bool fitsAllMrt = true;
            for (uint32_t i = 1; i < colourCount; i++)
                if (colourTargets[i] &&
                    (cand->width < colourTargets[i]->width || cand->height < colourTargets[i]->height))
                    fitsAllMrt = false;
            if (fitsAllMrt) preboundDepthCandidate = cand;
        }
    }

    Target* aliasDepthTarget = nullptr;
    if (usesDepthStencil || mayRestoreAliasedDepth || mayKeepOpenPassDepth)
    {
        aliasDepthTarget = EnsureTarget(DepthKey(depthInfo.BaseTile(), uint32_t(g.depthFormat),
                                                 useSamples),
                                        keepOpenPassColoursForDepthOnly ? g.currentWidth : width,
                                        keepOpenPassColoursForDepthOnly ? g.currentHeight : height,
                                        depthInfo.Format());
        if (!aliasDepthTarget) return;
    }
    else if (preboundDepthCandidate)
    {
        aliasDepthTarget = preboundDepthCandidate;
    }
    // Keep an already-bound depth/stencil target attached across colour-only draws
    // whenever it covers at least the open pass extent (e.g. 1280x880 dTile=1343 over
    // 1280x720 HDR cTile=0), avoiding costly TBDR tile store/reload pass splits on iOS.
    const bool keepOpenPassDepth =
        (mayKeepOpenPassDepth && aliasDepthTarget != nullptr &&
         g.currentDepth == aliasDepthTarget->view &&
         aliasDepthTarget->pendingClearAspects == 0 &&
         aliasDepthTarget->width >= colourTarget->width &&
         aliasDepthTarget->height >= colourTarget->height) ||
        (preboundDepthCandidate != nullptr && aliasDepthTarget == preboundDepthCandidate);
    Target* passDepthTarget = (usesDepthStencil || keepOpenPassDepth) ? aliasDepthTarget : nullptr;

    if (!BeginFrame()) { Skip("no command buffer"); return; }

    if (aliasDepthTarget &&
        (edramMode == gpu::EdramMode::ColorDepth || edramMode == gpu::EdramMode::DepthOnly) &&
        TryRestoreDepthFromColorAlias(r, pxTrans.textureMask,
                                      colour.BaseTile(), depthInfo.BaseTile(), *aliasDepthTarget))
    {
        Skip("EDRAM depth restore");
        return;
    }

    if (!g.guestCounting && !clearRectangles)
    {
        const bool writesColour = !depthOnly && activeMrtMask != 0u;
        const bool writesDepth = depthState.ZEnable() && depthState.ZWrite();
        const bool writesStencil = depthState.StencilEnable() &&
            (((r[gpu::RB_STENCILREFMASK] & 0xFF0000u) != 0u) ||
             (depthState.BackfaceEnable() && ((r[gpu::RB_STENCILREFMASK_BF] & 0xFF0000u) != 0u)));
        if (!writesColour && !writesDepth && !writesStencil &&
            (pxTrans.writesMemory || vertex->translation.writesMemory ||
             (call.primitive == 1 && r[gpu::RB_COLOR_MASK] == 0u && r[gpu::RB_DEPTHCONTROL] == 0u)))
        {
            Skip("memexport or dummy point draw");
            return;
        }
    }

    // All active targets must share the render pass sample count.
    if (passDepthTarget)
    {
        for (uint32_t i = 0; i < colourCount; i++)
            if (colourTargets[i] && colourTargets[i]->samples != passDepthTarget->samples)
            { Skip("sample counts differ"); return; }
    }
    else
    {
        for (uint32_t i = 1; i < colourCount; i++)
            if (colourTargets[i] && colourTarget && colourTargets[i]->samples != colourTarget->samples)
            { Skip("sample counts differ"); return; }
    }

    // Assemble any resolved cube maps or format-reinterpreted resolves outside
    // the render pass so TextureSetFor never needs a transfer inside rendering.
    PrepareResolvedTextures(r, vertex->translation.textureMask | pxTrans.textureMask);
    uint32_t passWidth = colourTarget
        ? (passDepthTarget ? std::min(colourTarget->width, passDepthTarget->width) : colourTarget->width)
        : passDepthTarget->width;
    uint32_t passHeight = colourTarget
        ? (passDepthTarget ? std::min(colourTarget->height, passDepthTarget->height) : colourTarget->height)
        : passDepthTarget->height;
    for (uint32_t i = 1; i < colourCount; i++)
        if (colourTargets[i])
        {
            passWidth = std::min(passWidth, colourTargets[i]->width);
            passHeight = std::min(passHeight, colourTargets[i]->height);
        }

    const VkImageView wantDepthView = passDepthTarget ? passDepthTarget->view : VK_NULL_HANDLE;
    bool passChanged = (!g.passOpen || g.currentColourCount != colourCount ||
                        g.currentDepth != wantDepthView ||
                        (passDepthTarget && passDepthTarget->pendingClearAspects != 0));
    if (!passChanged)
        for (uint32_t i = 0; i < colourCount; i++)
            if (g.currentColours[i] != (colourTargets[i] ? colourTargets[i]->view : VK_NULL_HANDLE) ||
                (colourTargets[i] && colourTargets[i]->pendingClearColor))
            { passChanged = true; break; }

    if (passChanged)
    {
        if (diag::kOn && TracePasses() && DiagnoseHere() && g.passFrames <= TracePasses())
            LOGK("pass: %ux%u colour at tile %u (x%u MRT c0..3=%08X/%08X/%08X/%08X), %ux drawn %ux, mask %08X, depth %08X, mode %u,"
                 " winOff %08X suMode %08X, scissor %d,%d %ux%u, after %llu draws; depth tile %u %ux, %llu draws,"
                 " cleared %s",
                 colourTarget ? colourTarget->width : passWidth, colourTarget ? colourTarget->height : passHeight,
                 colour.BaseTile(), colourCount,
                 r[gpu::RB_COLOR_INFO], r[gpu::RB_COLOR1_INFO], r[gpu::RB_COLOR2_INFO], r[gpu::RB_COLOR3_INFO],
                 1u << surface.MsaaSamples(),
                 unsigned(colourTarget ? colourTarget->samples : (passDepthTarget ? passDepthTarget->samples : 1u)),
                 r[gpu::RB_COLOR_MASK],
                 r[gpu::RB_DEPTHCONTROL], unsigned(edramMode),
                 r[gpu::PA_SC_WINDOW_OFFSET], r[gpu::PA_SU_SC_MODE_CNTL],
                 scissor.offset.x, scissor.offset.y, scissor.extent.width,
                 scissor.extent.height, (unsigned long long)g.drawsRecorded,
                 depthInfo.BaseTile(), unsigned(passDepthTarget ? passDepthTarget->samples : 0u),
                 (unsigned long long)(passDepthTarget ? passDepthTarget->draws : 0ull),
                 (passDepthTarget && passDepthTarget->depthClearedIn == g.frames) ? "this frame" : "not this frame");
        BeginRendering(colourTargets, colourCount, passDepthTarget, passWidth, passHeight);
    }

    if (Timing())
        g.setupNanoseconds += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - setupFrom).count());

    // Before the constants, because the highest index in the run is what says how
    // much of the vertex buffer the fetch constants have to bring across.
    constexpr uint32_t kVgtIndxOffset = 0x2102;
    const int32_t vertexOffset = int32_t(r[kVgtIndxOffset]);
    uint32_t indexOffset = 0;
    uint32_t lowestVertex = 0;
    uint32_t highestVertex = call.indexCount ? call.indexCount - 1 : 0;
    if (call.indexed)
    {
        if (!call.indexAddress || !call.indexCount) { Skip("indexed draw with no indices"); return; }
        Stopwatch indices(g.indexNanoseconds);
        indexOffset = WriteIndices(call.indexAddress, call.indexCount, call.index32,
                                   lowestVertex, highestVertex);
        if (indexOffset == UINT32_MAX)
        {
            bf3::ftrace::NoteDrawSkipped("frame arena full", call.vertexHash, effectivePixelHash,
                                         colour.BaseTile(), colour.Format(), call.indexCount, r[gpu::RB_BLENDCONTROL0]);
            Skip("frame arena full");
            return;
        }
        lowestVertex = uint32_t(std::max<int64_t>(0, int64_t(lowestVertex) + vertexOffset));
        highestVertex = uint32_t(std::max<int64_t>(0, int64_t(highestVertex) + vertexOffset));
    }
    else if (vertexOffset > 0)
    {
        lowestVertex = uint32_t(vertexOffset);
        highestVertex += uint32_t(vertexOffset);
    }

    // Three vertices a rectangle, and the fourth corner is written into the arena
    // beside them: without it a clear covers the triangle it names and the rest of
    // the surface keeps what earlier frames left there. Support both auto-indexed
    // and guest-indexed DI_PT_RECTLIST draws ( up to 16383 rectangles = 65532 uint16 indices ).
    const uint32_t rectangles =
        (call.primitive == 8 && call.indexCount >= 3) ? std::min(call.indexCount / 3u, 16383u) : 0u;
    if (call.primitive == 8 && !rectangles) { Skip("rectangle list with fewer than 3 vertices"); return; }
    const uint32_t quads = (call.primitive == 13) ? call.indexCount / 4 : 0;
    if (call.primitive == 13 && !quads) { Skip("quad list with fewer than 4 vertices"); return; }

    const uint32_t arenaBeforeDraw = g.arenaUsed;
    const ConstantOffsets constants =
        [&] { Stopwatch watch(g.constantsNanoseconds);
              return WriteConstants(r, vertex->translation, pxTrans,
                                    lowestVertex, highestVertex, rectangles,
                                    call.indexed ? call.indexAddress : 0u,
                                    call.index32, vertexOffset); }();
    if (!constants.ok)
    {
        bf3::ftrace::NoteDrawSkipped("frame arena full", call.vertexHash, effectivePixelHash,
                                     colour.BaseTile(), colour.Format(), call.indexCount, r[gpu::RB_BLENDCONTROL0]);
        Skip("frame arena full");
        return;
    }
    // From here to the first command recorded: the pipeline key, the texture
    // descriptor set and the viewport.
    const auto stateFrom = Timing() ? std::chrono::steady_clock::now()
                                    : std::chrono::steady_clock::time_point{};

    if (rectangles == 1)
    {
        static uint64_t s_rect1Epoch = UINT64_MAX;
        static uint32_t s_rect1Offset = UINT32_MAX;
        const uint64_t curEpoch = (g.frames << 20) ^ (g.submissionSerial << 4) ^ g.slot;
        if (s_rect1Epoch == curEpoch && s_rect1Offset != UINT32_MAX)
        {
            indexOffset = s_rect1Offset;
            g.arenaReused[kArenaIndices] += 12;
        }
        else
        {
            indexOffset = Allocate(12, kArenaIndices);
            if (indexOffset == UINT32_MAX) { Skip("frame arena full"); return; }
            static constexpr uint16_t kSix[6] = { 0, 1, 2, 0, 2, 3 };
            std::memcpy(g.arenaMapped + indexOffset, kSix, sizeof kSix);
            s_rect1Epoch = curEpoch;
            s_rect1Offset = indexOffset;
        }
    }
    else if (rectangles)
    {
        indexOffset = Allocate(rectangles * 6 * 2, kArenaIndices);
        if (indexOffset == UINT32_MAX) { Skip("frame arena full"); return; }
        uint16_t* list = reinterpret_cast<uint16_t*>(g.arenaMapped + indexOffset);
        for (uint32_t rect = 0; rect < rectangles; rect++)
        {
            const uint16_t a = uint16_t(rect * 3), b = uint16_t(rect * 3 + 1);
            const uint16_t c = uint16_t(rect * 3 + 2);
            const uint16_t d = uint16_t(rectangles * 3 + rect);   // the corner made here
            const uint16_t six[6] = { a, b, c, a, c, d };
            std::memcpy(list + rect * 6, six, sizeof six);
        }
    }
    else if (quads)
    {
        const bool wide = !rectangles && call.indexed && call.index32;
        indexOffset = Allocate(quads * 6 * (wide ? 4u : 2u), kArenaIndices);
        if (indexOffset == UINT32_MAX) { Skip("frame arena full"); return; }
        if (call.indexed && wide)
        {
            typedef uint32_t Unaligned32 __attribute__((aligned(1), may_alias));
            const auto* src = reinterpret_cast<const Unaligned32*>(guest::Base() + call.indexAddress);
            uint32_t* dst = reinterpret_cast<uint32_t*>(g.arenaMapped + indexOffset);
            for (uint32_t q = 0; q < quads; q++)
            {
                const uint32_t i0 = __builtin_bswap32(src[q * 4 + 0]);
                const uint32_t i1 = __builtin_bswap32(src[q * 4 + 1]);
                const uint32_t i2 = __builtin_bswap32(src[q * 4 + 2]);
                const uint32_t i3 = __builtin_bswap32(src[q * 4 + 3]);
                const uint32_t six[6] = { i0, i1, i2, i0, i2, i3 };
                std::memcpy(dst + q * 6, six, sizeof six);
            }
        }
        else if (call.indexed)
        {
            typedef uint16_t Unaligned16 __attribute__((aligned(1), may_alias));
            const auto* src = reinterpret_cast<const Unaligned16*>(guest::Base() + call.indexAddress);
            uint16_t* dst = reinterpret_cast<uint16_t*>(g.arenaMapped + indexOffset);
            for (uint32_t q = 0; q < quads; q++)
            {
                const uint16_t i0 = __builtin_bswap16(src[q * 4 + 0]);
                const uint16_t i1 = __builtin_bswap16(src[q * 4 + 1]);
                const uint16_t i2 = __builtin_bswap16(src[q * 4 + 2]);
                const uint16_t i3 = __builtin_bswap16(src[q * 4 + 3]);
                const uint16_t six[6] = { i0, i1, i2, i0, i2, i3 };
                std::memcpy(dst + q * 6, six, sizeof six);
            }
        }
        else
        {
            uint16_t* dst = reinterpret_cast<uint16_t*>(g.arenaMapped + indexOffset);
            for (uint32_t q = 0; q < quads; q++)
            {
                const uint16_t a = uint16_t(q * 4 + 0), b = uint16_t(q * 4 + 1);
                const uint16_t c = uint16_t(q * 4 + 2), d = uint16_t(q * 4 + 3);
                const uint16_t six[6] = { a, b, c, a, c, d };
                std::memcpy(dst + q * 6, six, sizeof six);
            }
        }
    }

    // MW2_TRACE_SHADER_VERTS=<hex> dumps what a draw actually hands the GPU: the
    // fetch constants after rewriting, the vertices they name, and the first
    // float constants. A sprite the title projects on the CPU carries its clip
    // positions in the vertex data itself, so "why is this quad a fifth of the
    // screen" is answered here, without a capture.
    const bool named = diag::kOn && TracedShaders().Names(call.vertexHash, call.pixelHash);
    if (named) g.vertsMatched++;
    if (named && DiagnoseHere() && g.vertsTraced < 64)
    {
        g.vertsTraced++;
        const auto viewportTerm = [&](uint32_t i) {
            return std::bit_cast<float>(r[gpu::PA_CL_VPORT_XSCALE + i]);
        };
        LOGK("verts: colour tile %u fmt %u bias %d %ux %ux%u, depth tile %u, mask %08X, mode %u,"
             " depthcontrol %08X stencilRef %08X blend0 %08X colorCtrl %08X vteCntl %08X winOff %08X suMode %08X,"
             " progCntl %08X ctxMisc %08X, %u rectangle(s), viewport scale/offset"
             " x %.1f/%.1f y %.1f/%.1f z %.4f/%.4f, scissor %d,%d %ux%u",
             colour.BaseTile(), colour.Format(), colour.ExpBias(), 1u << surface.MsaaSamples(),
             colourTarget ? colourTarget->width : passWidth,
             colourTarget ? colourTarget->height : passHeight, depthInfo.BaseTile(),
             r[gpu::RB_COLOR_MASK], unsigned(edramMode), r[gpu::RB_DEPTHCONTROL],
             r[gpu::RB_STENCILREFMASK], r[gpu::RB_BLENDCONTROL0], r[gpu::RB_COLORCONTROL],
             r[gpu::PA_CL_VTE_CNTL], r[gpu::PA_SC_WINDOW_OFFSET], r[gpu::PA_SU_SC_MODE_CNTL],
             r[gpu::SQ_PROGRAM_CNTL], r[gpu::SQ_CONTEXT_MISC],
             rectangles, viewportTerm(0), viewportTerm(1), viewportTerm(2), viewportTerm(3),
             viewportTerm(4), viewportTerm(5),
             scissor.offset.x, scissor.offset.y, scissor.extent.width, scissor.extent.height);
        for (uint32_t tslot = 0; tslot < vk::textures::kSlots; tslot++)
        {
            if (!((vertex->translation.textureMask | pxTrans.textureMask) & (1u << tslot)))
                continue;
            gpu::TextureFetch tf;
            for (uint32_t i = 0; i < 6; i++)
                tf.d[i] = r[gpu::kConstantBaseFetch + tslot * 6 + i];
            LOGK("verts:   tex t%-2u addr=%08X fmt=%u %ux%u swiz=%03X d0=%08X d1=%08X d2=%08X d3=%08X d4=%08X d5=%08X",
                 tslot, tf.BaseAddress(), tf.Format(), tf.Width(), tf.Height(),
                 tf.Swizzle(), tf.d[0], tf.d[1], tf.d[2], tf.d[3], tf.d[4], tf.d[5]);
        }
        if (g.vertsTraced == 1)
            LOGK("verts: the shader itself: %s",
                 shader::Describe(vertex->translation).c_str());
        LOGK("verts: %016llX/%016llX primitive %u, %u %sindices, vertices %u..%u",
             (unsigned long long)call.vertexHash, (unsigned long long)call.pixelHash,
             call.primitive, call.indexCount, call.indexed ? "" : "auto ",
             lowestVertex, highestVertex);
        const float* c = reinterpret_cast<const float*>(g.arenaMapped + constants.vertexFloats);
        for (uint32_t row = 0; row < 8; row++)
            LOGK("verts:   vc%-2u %9.4f %9.4f %9.4f %9.4f", row,
                 c[row * 4], c[row * 4 + 1], c[row * 4 + 2], c[row * 4 + 3]);
        const uint32_t psBase = std::min(gpu::ConstantWindow{ r[gpu::SQ_PS_CONST] }.Base(), 256u);
        const float* pc = reinterpret_cast<const float*>(&r.values[gpu::kConstantBaseAlu + psBase * 4]);
        for (uint32_t row = 0; row < 12; row++)
            LOGK("verts:   pc%-3u %9.4f %9.4f %9.4f %9.4f", row,
                 pc[row * 4], pc[row * 4 + 1], pc[row * 4 + 2], pc[row * 4 + 3]);
        for (uint32_t row = 249; row < 256; row++)
            LOGK("verts:   pc%-3u %9.4f %9.4f %9.4f %9.4f", row,
                 pc[row * 4], pc[row * 4 + 1], pc[row * 4 + 2], pc[row * 4 + 3]);
        const uint32_t* fetch = reinterpret_cast<const uint32_t*>(g.arenaMapped + constants.fetch);
        for (uint32_t slot = 0; slot < 96; slot++)
        {
            const uint32_t* entry = fetch + slot * 4;
            if ((entry[0] & 3) != 3 || !entry[1]) continue;
            const uint32_t stride = vertex->translation.vertexFetchStride[slot];
            LOGK("verts:   fetch slot %u: arena %08X, %u dwords declared, stride %u",
                 slot, entry[0] & ~3u, (entry[1] >> 2) & 0xFFFFFF, stride);
            if (!stride || stride > 32) continue;
            // Past highestVertex by the rectangle count: the fourth corner of
            // each rectangle is written after the vertices the title gave.
            const uint32_t traceFirst = rectangles ? 0u : lowestVertex;
            const uint32_t last = rectangles ? (rectangles * 4u - 1u) : (highestVertex + rectangles);
            for (uint32_t v = traceFirst; v <= last && v < traceFirst + (rectangles ? 64u : 8u); v++)
            {
                const uint32_t at = (entry[0] & ~3u) + v * stride * 4;
                if (at + stride * 4 > g.arenaBytes) break;
                // Hex as well as float: several of a vertex's dwords are packed
                // attributes, which read as floats are nonsense. The copy holds
                // the guest's big-endian bytes.
                const uint32_t* u = reinterpret_cast<const uint32_t*>(g.arenaMapped + at);
                char line[512];
                int n = std::snprintf(line, sizeof line, "verts:     v%-3u", v);
                for (uint32_t w = 0; w < stride && w < 8; w++)
                    n += std::snprintf(line + n, sizeof line - n, " %08X", u[w]);
                n += std::snprintf(line + n, sizeof line - n, "  |");
                for (uint32_t w = 0; w < stride && w < 4; w++)
                    n += std::snprintf(line + n, sizeof line - n, " %11.4f",
                                       std::bit_cast<float>(__builtin_bswap32(u[w])));
                LOGK("%s", line);
            }
        }
    }

    if constexpr (diag::kOn)
    {
        if (!OnlyShaders().hashes.empty() && !OnlyShaders().Names(call.vertexHash, call.pixelHash))
        { Skip("not the shader asked for"); return; }
        if (SkipShaders().Names(call.vertexHash, call.pixelHash))
        { Skip("the shader asked to be skipped"); return; }
    }

    PipelineKey key;
    key.vertexShader = call.vertexHash;
    key.pixelShader = effectivePixelHash;
    key.colourCount = colourCount;
    for (uint32_t i = 0; i < colourCount; i++)
    {
        key.colourFormats[i] = colourTargets[i] ? uint32_t(colourTargets[i]->format) : 0u;
        key.blendControls[i] = depthOnly ? 0u : r[kBlendRegs[i]];
    }
    key.depthFormat = passDepthTarget ? uint32_t(passDepthTarget->format) : 0u;
    key.topology = uint32_t(topology);
    static const bool noDepth = diag::Flag("MW2_NO_DEPTH_TEST");
    const uint32_t depthControl = noDepth ? 0 : r[gpu::RB_DEPTHCONTROL];
    const uint32_t modeCntl = r[gpu::PA_SU_SC_MODE_CNTL];
    key.colourMask = depthOnly ? 0u : r[gpu::RB_COLOR_MASK];
    key.samples = colourTarget ? colourTarget->samples : passDepthTarget->samples;
    bool newPipeline = false, later = false;
    VkPipeline built = [&] { Stopwatch watch(g.pipelineNanoseconds);
                             return EnsurePipeline(key, *vertex, pixel, &newPipeline, &later); }();
    if (newPipeline && ShaderCachePath())
    {
        Recorded rec{};
        rec.vertexShader = key.vertexShader;
        rec.pixelShader = key.pixelShader;
        rec.colourCount = key.colourCount;
        for (int i = 0; i < 4; i++)
        {
            rec.colourFormats[i] = key.colourFormats[i];
            rec.blendControls[i] = key.blendControls[i];
        }
        rec.depthFormat = key.depthFormat;
        rec.topology = key.topology;
        rec.depthControl = depthControl;
        rec.colourMask = key.colourMask;
        rec.modeCntl = modeCntl;
        rec.samples = key.samples;
        g.recorded.push_back(rec);
    }
    if (!built)
    {
        const char* why = later ? "pipeline compiling" : "pipeline rejected";
        bf3::ftrace::NoteDrawSkipped(why, call.vertexHash, effectivePixelHash,
                                     colour.BaseTile(), colour.Format(), call.indexCount, r[gpu::RB_BLENDCONTROL0]);
        Skip(why);
        return;
    }

    // What each slot is declared as, so a texture of another kind is not bound
    // there. The two stages share the set; where both sample a slot the pixel
    // shader's reading wins, and the title has not been seen to disagree.
    const uint32_t combinedTexMask = vertex->translation.textureMask | pxTrans.textureMask;
    uint32_t scaledSlots = 0;
    VkDescriptorSet textureSet = VK_NULL_HANDLE;
    if (combinedTexMask == 0)
    {
        if (!g.emptyTextureSet)
        {
            static const uint64_t kZeroIds[vk::textures::kSlots]{};
            static const uint8_t kZeroKinds[vk::textures::kSlots]{};
            g.emptyTextureSet = static_cast<VkDescriptorSet>(
                vk::textures::DescriptorSet(kZeroIds, kZeroKinds));
        }
        textureSet = g.emptyTextureSet;
    }
    else
    {
        struct CachedTexSet
        {
            uint64_t frame = UINT64_MAX;
            uint32_t segment = UINT32_MAX;
            uint64_t fetchStamp = 0;
            uint64_t resolveSer = 0;
            uint64_t texWriteGen = 0;
            uint32_t mask = 0;
            uint64_t vsHash = 0;
            uint64_t psHash = 0;
            VkDescriptorSet set = VK_NULL_HANDLE;
            uint32_t scaled = 0;
        };
        static CachedTexSet s_texSetCache[8]{};
        const bool canCache = !g.drawRecord && !(diag::kOn && g.currentSamples > 1);
        const uint64_t curFetchStamp = r.StampOf(gpu::kConstantBaseFetch, 32 * 6);
        const uint64_t curResSer = ResolveSerial();
        const uint64_t curWriteGen = vk::textures::WriteGeneration();
        CachedTexSet& slotCache = s_texSetCache[((call.vertexHash >> 3) ^ effectivePixelHash ^ combinedTexMask) & 7u];
        if (canCache &&
            slotCache.frame == g.frames &&
            slotCache.segment == g.segment &&
            slotCache.fetchStamp == curFetchStamp &&
            slotCache.resolveSer == curResSer &&
            slotCache.texWriteGen == curWriteGen &&
            slotCache.mask == combinedTexMask &&
            slotCache.vsHash == call.vertexHash &&
            slotCache.psHash == effectivePixelHash &&
            slotCache.set != VK_NULL_HANDLE)
        {
            textureSet = slotCache.set;
            scaledSlots = slotCache.scaled;
        }
        else
        {
            uint8_t kinds[vk::textures::kSlots];
            for (uint32_t s = 0; s < vk::textures::kSlots; s++)
                kinds[s] = (pxTrans.textureMask & (1u << s))
                               ? pxTrans.textureKinds[s]
                               : vertex->translation.textureKinds[s];
            textureSet = TextureSetFor(r, combinedTexMask, kinds, scaledSlots);
            if (canCache && textureSet)
            {
                slotCache = {
                    g.frames, g.segment, curFetchStamp, curResSer, curWriteGen,
                    combinedTexMask, call.vertexHash, effectivePixelHash,
                    textureSet, scaledSlots
                };
            }
        }
    }
    if (!textureSet) { Skip("no texture descriptor set"); return; }

    // Heavy Flight Recorder X-ray of G-Buffer Terrain & Outdoor Deferred Lighting texture bindings
    if (bf3::ftrace::IsEnabled() && combinedTexMask != 0 && !depthOnly && colourTarget && colourTarget->width >= 640)
    {
        const bool isGbufMrt = (colourCount >= 3);
        const bool isAdditiveLight = !depthState.ZWrite() && (((r[gpu::RB_BLENDCONTROL0] >> 8) & 0x1Fu) == 1u);
        if (isGbufMrt || isAdditiveLight)
        {
            static std::unordered_set<uint64_t> s_loggedWorldShaders;
            static uint64_t s_lastPeriodicFrame = 0;
            static uint32_t s_periodicDrawsThisFrame = 0;
            if (s_lastPeriodicFrame != g.frames)
            {
                s_lastPeriodicFrame = g.frames;
                s_periodicDrawsThisFrame = 0;
            }
            const uint64_t pairKey = (call.vertexHash ^ (effectivePixelHash * 0x9E3779B97F4A7C15ULL)) ^ uint64_t(colourCount);
            const bool firstSeen = s_loggedWorldShaders.size() < 256 && s_loggedWorldShaders.insert(pairKey).second;
            const bool periodic = (g.frames % 120 == 0) && (s_periodicDrawsThisFrame < 10);
            if (firstSeen || periodic)
            {
                if (periodic) s_periodicDrawsThisFrame++;
                char summary[1536];
                int pos = 0;
                for (uint32_t s = 0; s < vk::textures::kSlots && pos < int(sizeof(summary)) - 96; ++s)
                {
                    if (!(combinedTexMask & (1u << s))) continue;
                    gpu::TextureFetch tf;
                    for (uint32_t i = 0; i < 6; ++i)
                        tf.d[i] = r[gpu::kConstantBaseFetch + s * 6u + i];
                    const int32_t expAdj = int32_t(int32_t((tf.d[3] >> 13) & 0x3Fu) << 26) >> 26;
                    const bool isRes = (scaledSlots & (1u << s)) != 0u;
                    pos += std::snprintf(
                        summary + pos, sizeof(summary) - size_t(pos),
                        "%st%u=%08X(%ux%u,f%u,sw%03X,ex%+d,%s)",
                        pos ? " " : "", s, tf.BaseAddress(), tf.Width(), tf.Height(),
                        tf.Format(), tf.Swizzle(), expAdj, isRes ? "RES" : "RAM");
                }
                summary[pos] = '\0';
                bf3::ftrace::NoteWorldPassBindings(
                    isGbufMrt ? (firstSeen ? "GBUF-NEW" : "GBUF-SNAP")
                              : (firstSeen ? "LIGHT-NEW" : "LIGHT-SNAP"),
                    call.vertexHash, effectivePixelHash,
                    colour.BaseTile(), colourCount, combinedTexMask, scaledSlots, summary);
            }
        }
    }

    VkViewport viewport{};
    ViewportOf(r, scissor, pxTrans.writesDepth, viewport);
    scissor.extent.width = std::min(scissor.extent.width,
                                    g.currentWidth - uint32_t(scissor.offset.x));
    scissor.extent.height = std::min(scissor.extent.height,
                                     g.currentHeight - uint32_t(scissor.offset.y));

    State::Bound& bound = g.bound;
    DrawOp op;
    op.layout = static_cast<VkPipelineLayout>(vk::pipeline::Layout());

    // Window coordinates to clip space, which the translated vertex epilogue
    // applies from these four floats. The identity for every ordinary draw.
    //
    // When PA_CL_VTE_CNTL switches the X and Y scale terms off, the program has
    // emitted window coordinates itself and the hardware writes them through
    // unchanged. Vulkan clips against w first, so a vertex at window x = 960 with
    // w = 1 would be thrown out and the primitive with it -- which is how MW2's
    // EDRAM clears came to clear nothing.
    //
    // x is normalised by the pitch the *title* named rather than by the surface
    // this draw may have been redirected to, so the wide half of a clear pair --
    // half the pitch at twice the sample count -- still lands over the EDRAM it
    // names. y and the viewport share the target's height, which makes y an
    // identity.
    {
        float ndc[4] = { 1.0f, 1.0f, 0.0f, 0.0f };
        if (!viewportControl.XScale() && !viewportControl.YScale() &&
            g.currentWidth && g.currentHeight)
        {
            const float ySampleRatio =
                (clearRectangles && surface.MsaaSamples() >= 2 && useSamples == 0) ? 2.0f : 1.0f;
            ndc[0] = 2.0f / float(surface.Pitch());
            ndc[1] = (2.0f * ySampleRatio) / float(g.currentHeight);
            ndc[2] = -1.0f;
            ndc[3] = -1.0f;
            if (!clearRectangles && ((r[gpu::PA_SU_SC_MODE_CNTL] >> 16) & 1u))
            {
                const uint32_t winOff = r[gpu::PA_SC_WINDOW_OFFSET];
                const int32_t offX = (int32_t(winOff << 17)) >> 17;
                const int32_t offY = (int32_t((winOff >> 16) << 17)) >> 17;
                ndc[2] += float(offX) * ndc[0];
                ndc[3] += float(offY) * ndc[1];
            }
            viewport.x = 0.0f;
            viewport.y = 0.0f;
            viewport.width = float(g.currentWidth);
            viewport.height = float(g.currentHeight);
        }
        if (!bound.ndcValid || std::memcmp(bound.ndc, ndc, sizeof ndc))
        {
            op.set |= DrawOp::kNdc;
            std::memcpy(op.ndc, ndc, sizeof ndc);
            std::memcpy(bound.ndc, ndc, sizeof ndc);
            bound.ndcValid = true;
        }
    }

    // Xenos PA_SU_VTX_CNTL (0x2302) bit 0 is PIX_CENTER:
    //   0 = D3D9 integer pixel centers (shift post-viewport window coords by +0.5)
    //   1 = OpenGL / half-integer pixel centers (matches Vulkan's (0.5, 0.5) natively)
    if (!clearRectangles && (r[gpu::PA_SU_VTX_CNTL] & 1u) == 0u)
    {
        viewport.x += 0.5f;
        viewport.y += 0.5f;
    }

    if (Timing())
        g.stateNanoseconds += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - stateFrom).count());

    Stopwatch record(g.recordNanoseconds);
    if (bound.pipeline != built)
    {
        op.set |= DrawOp::kPipeline;
        op.pipeline = built;
        bound.pipeline = built;
        g.pipeBinds++;
    }

    // The title's pixels up to here, the images' from here.
    viewport.x *= g.scaleFloat;
    viewport.y *= g.scaleFloat;
    viewport.width *= g.scaleFloat;
    viewport.height *= g.scaleFloat;
    scissor = { Scaled(scissor.offset), Scaled(scissor.extent) };
    {
        const uint32_t maxW = g.currentScaledWidth ? g.currentScaledWidth : ScaledDim(g.currentWidth);
        const uint32_t maxH = g.currentScaledHeight ? g.currentScaledHeight : ScaledDim(g.currentHeight);
        const uint32_t sx = uint32_t(std::max<int32_t>(0, scissor.offset.x));
        const uint32_t sy = uint32_t(std::max<int32_t>(0, scissor.offset.y));
        scissor.offset.x = int32_t(std::min(sx, maxW));
        scissor.offset.y = int32_t(std::min(sy, maxH));
        scissor.extent.width = std::min(scissor.extent.width, maxW - uint32_t(scissor.offset.x));
        scissor.extent.height = std::min(scissor.extent.height, maxH - uint32_t(scissor.offset.y));
    }
    if (!scissor.extent.width || !scissor.extent.height) { Skip("empty scaled scissor"); return; }

    {
        const State::Bound::ScaledPush sp{
            (g.scaleNum != g.scaleDen) ? scaledSlots : 0u,
            g.invScale
        };
        if (!bound.scaledValid || bound.scaled.mask != sp.mask ||
            bound.scaled.invScale != sp.invScale)
        {
            op.set |= DrawOp::kScaled;
            op.scaled = sp;
            bound.scaled = sp;
            bound.scaledValid = true;
        }
    }

    if (!bound.viewportValid || std::memcmp(&bound.viewport, &viewport, sizeof viewport))
    {
        op.set |= DrawOp::kViewport;
        op.viewport = viewport;
        bound.viewport = viewport;
        bound.viewportValid = true;
    }

    if (!bound.scissorValid || std::memcmp(&bound.scissor, &scissor, sizeof scissor))
    {
        op.set |= DrawOp::kScissor;
        op.scissor = scissor;
        bound.scissor = scissor;
        bound.scissorValid = true;
    }

    // The guest's polygon offset is Direct3D 9's: an absolute depth offset.
    // Vulkan's constant factor counts steps of the smallest resolvable depth
    // difference instead, so the offset is converted as Xenia does it -- for a
    // float24 guest, in float24 steps (2^21 in the [0.5, 1) range) of 8
    // float32 steps each -- and the slope from 1/16 pixel units to pixels.
    {
        const gpu::ModeCntl mode{ modeCntl };
        // Triangles, fans, strips, quads and polygons; not points, lines or
        // rectangles.
        const bool polygonal = call.primitive < 16 && ((0xE0F0u >> call.primitive) & 1);
        uint32_t scaleBits = 0u, offsetBits = 0u, roundScale = 0u;
        if (polygonal)
        {
            if (mode.PolyOffsetFront() && !mode.CullFront())
            {
                scaleBits = r[gpu::PA_SU_POLY_OFFSET_FRONT_SCALE];
                offsetBits = r[gpu::PA_SU_POLY_OFFSET_FRONT_OFFSET];
                roundScale = 1u;
            }
            if (mode.PolyOffsetBack() && !mode.CullBack() && !scaleBits && !offsetBits)
            {
                scaleBits = r[gpu::PA_SU_POLY_OFFSET_BACK_SCALE];
                offsetBits = r[gpu::PA_SU_POLY_OFFSET_BACK_OFFSET];
                roundScale = 0u;
            }
        }
        else if (mode.PolyOffsetPara())
        {
            scaleBits = r[gpu::PA_SU_POLY_OFFSET_FRONT_SCALE];
            offsetBits = r[gpu::PA_SU_POLY_OFFSET_FRONT_OFFSET];
        }
        const uint32_t polyKey[4] = {
            scaleBits, offsetBits, roundScale, uint32_t(depthInfo.Format())
        };
        if (!bound.polyOffsetKeyValid || !bound.depthBiasValid ||
            std::memcmp(bound.polyOffsetKey, polyKey, sizeof polyKey) != 0)
        {
            std::memcpy(bound.polyOffsetKey, polyKey, sizeof polyKey);
            bound.polyOffsetKeyValid = true;
            float scale = std::bit_cast<float>(scaleBits);
            const float offset = std::bit_cast<float>(offsetBits);
            if (roundScale && scale != 0.0f)
            {
                const double order = std::pow(10.0, std::floor(std::log10(std::fabs(scale))));
                scale = float(std::round(scale / order) * order);
            }
            const float bias[2] = {
                offset * (depthInfo.Format() ? float(1u << 24) : float((1u << 24) - 1)),
                scale * (1.0f / 16.0f) * g.scaleFloat,
            };
            if (!bound.depthBiasValid || std::memcmp(bound.depthBias, bias, sizeof bias))
            {
                op.set |= DrawOp::kDepthBias;
                std::memcpy(op.depthBias, bias, sizeof bias);
                std::memcpy(bound.depthBias, bias, sizeof bias);
                bound.depthBiasValid = true;
            }
        }
    }

    // Culling and winding, and the depth and stencil tests: dynamic state, so
    // one pipeline serves every combination the title draws a pair of shaders
    // with, and a shader compiled on its own fits them all.
    if (!bound.facesValid || bound.modeCntl != modeCntl)
    {
        op.set |= DrawOp::kFaces;
        FacesFor(modeCntl, op.cullMode, op.frontFace);
        bound.modeCntl = modeCntl;
        bound.facesValid = true;
    }
    if (!bound.depthTestsValid || bound.depthControl != depthControl)
    {
        op.set |= DrawOp::kDepthTests;
        op.depthTests = DepthTestsFor(depthControl);
        bound.depthControl = depthControl;
        bound.depthTestsValid = true;
    }

    // The stencil reference and masks. Every pipeline declares them dynamic, so
    // they are set whether this draw tests stencil or not.
    {
        const uint32_t front = r[gpu::RB_STENCILREFMASK];
        const uint32_t stencil[2] = { front, depthState.BackfaceEnable()
                                                 ? r[gpu::RB_STENCILREFMASK_BF] : front };
        if (!bound.stencilValid || std::memcmp(bound.stencil, stencil, sizeof stencil))
        {
            op.set |= DrawOp::kStencil;
            std::memcpy(op.stencil, stencil, sizeof stencil);
            std::memcpy(bound.stencil, stencil, sizeof stencil);
            bound.stencilValid = true;
        }
    }

    // In binding order, which is the order the dynamic offsets are read in.
    const uint32_t dynamic[bindings::kConstantBlocks] = {
        constants.vertexFloats, constants.fetch, constants.booleans, constants.loops,
        constants.pixelFloats };
    if (!bound.dynamicValid || std::memcmp(bound.dynamic, dynamic, sizeof dynamic))
    {
        op.set |= DrawOp::kConstants;
        op.constantSet = g.constantSet;
        std::memcpy(op.dynamic, dynamic, sizeof dynamic);
        std::memcpy(bound.dynamic, dynamic, sizeof dynamic);
        bound.dynamicValid = true;
        g.constBinds++;
    }

    if (bound.textureSet != textureSet)
    {
        op.set |= DrawOp::kTextures;
        op.textureSet = textureSet;
        bound.textureSet = textureSet;
        g.texSetBinds++;
    }
    // Set 2 is bound once in BeginFrame; it is the same for every draw.

    // The alpha test. Vulkan has no fixed-function form, so the translated pixel
    // shader does the comparison and these are what it compares with; `always`
    // when the title has the test off, which the shader's mask makes free.
    //
    // Also `always` in depth-only mode, where the console does not run the pixel
    // shader at all (Xenia's reading too), so nothing it computes can discard.
    // The sun shadow casters depend on it: their technique has no pixel shader,
    // for which D3D9 loads nothing, and the draws run under whatever shader the
    // command stream loaded last.
    {
        const bool pixelShaderRuns = edramMode != gpu::EdramMode::DepthOnly;
        const gpu::ColorControl control{ r[gpu::RB_COLORCONTROL] };
        // Two to the power of the target's exponent bias, built by moving the
        // exponent of 1.0f rather than by calling powf on the draw path.
        const int32_t bias = std::clamp(colour.ExpBias(), -31, 31);
        const float scale = std::bit_cast<float>(uint32_t(0x3F800000) + (bias << 23));
        const uint32_t cfmt = colour.Format();
        uint32_t edramFlags = (cfmt == 1) ? 1u : 0u;
        if (cfmt == 3 || cfmt == 12) edramFlags |= 2u;       // 2_10_10_10_FLOAT: RGB [0, 31.875], A [0, 1]
        else if (cfmt == 4 || cfmt == 5) edramFlags |= 4u;   // 16_16(_16_16) EDRAM: [-32, 32]
        const bool explicitAlphaTest =
            pixelShaderRuns && control.AlphaTest() && control.AlphaFunc() != 7u;
        const bool a2mCutout =
            pixelShaderRuns && !explicitAlphaTest && control.AlphaToMask() &&
            gpu::BlendControl{ r[gpu::RB_BLENDCONTROL0] }.IsPassThrough();
        struct { uint32_t function; float reference; float scale; uint32_t gamma; } test{
            explicitAlphaTest ? control.AlphaFunc() : (a2mCutout ? 4u : 7u),
            explicitAlphaTest ? std::bit_cast<float>(r[gpu::RB_ALPHA_REF])
                              : (a2mCutout ? 0.30f : 0.0f),
            scale,
            edramFlags };
        static_assert(sizeof test == sizeof g.bound.push);
        if (!bound.pushValid || std::memcmp(bound.push, &test, sizeof test))
        {
            op.set |= DrawOp::kAlphaTest;
            std::memcpy(op.push, &test, sizeof test);
            std::memcpy(bound.push, &test, sizeof test);
            bound.pushValid = true;
        }

        const bool paramGenEn = pixelShaderRuns && (((r[gpu::SQ_PROGRAM_CNTL] >> 18) & 1u) != 0);
        const uint32_t paramGenReg = (r[gpu::SQ_CONTEXT_MISC] >> 8) & 0xFFu;
        const bool vtxWinOff = ((r[gpu::PA_SU_SC_MODE_CNTL] >> 16) & 1u) != 0;
        const bool scScreenXy = ((r[gpu::SQ_CONTEXT_MISC] >> 2) & 1u) != 0;
        float vposOffX = 0.0f, vposOffY = 0.0f;
        if (vtxWinOff && !scScreenXy)
        {
            const uint32_t winOff = r[gpu::PA_SC_WINDOW_OFFSET];
            vposOffX = float((int32_t(winOff << 17)) >> 17);
            vposOffY = float((int32_t((winOff >> 16) << 17)) >> 17);
        }
        const State::Bound::ParamGenPush pg{
            (paramGenEn && paramGenReg < 64u) ? int32_t(paramGenReg) : -1,
            vposOffX, vposOffY
        };
        if (!bound.paramGenValid || std::memcmp(&bound.paramGen, &pg, sizeof pg))
        {
            op.set |= DrawOp::kParamGen;
            op.paramGen = pg;
            bound.paramGen = pg;
            bound.paramGenValid = true;
        }

        const uint32_t spriteMask = (topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST)
            ? ((r[gpu::SQ_INTERPOLATOR_CNTL] >> 16) & 0xFFFFu)
            : 0u;
        if (!bound.pointSpriteValid || bound.pointSpriteMask != spriteMask)
        {
            op.set |= DrawOp::kPointSprite;
            op.pointSpriteMask = spriteMask;
            bound.pointSpriteMask = spriteMask;
            bound.pointSpriteValid = true;
        }

        const uint32_t rawPtSz = r[gpu::PA_SU_POINT_SIZE];
        const uint32_t rawPtMm = r[gpu::PA_SU_POINT_MINMAX];
        float defDiam = float((rawPtSz >> 16) & 0xFFFFu) * (1.0f / 8.0f);
        if (defDiam <= 0.0f) defDiam = float(rawPtSz & 0xFFFFu) * (1.0f / 8.0f);
        if (defDiam <= 0.0f) defDiam = 1.0f;
        float minDiam = float(rawPtMm & 0xFFFFu) * (1.0f / 8.0f);
        float maxDiam = float((rawPtMm >> 16) & 0xFFFFu) * (1.0f / 8.0f);
        if (maxDiam <= 0.0f) maxDiam = 8192.0f;
        if (maxDiam < minDiam) maxDiam = minDiam;
        const float ptPush[4] = {
            std::max(1.0f, std::clamp(defDiam, minDiam, maxDiam) * g.scaleFloat),
            minDiam,
            maxDiam,
            g.scaleFloat
        };
        if (!bound.pointSizeValid || std::memcmp(bound.pointSize, ptPush, sizeof ptPush))
        {
            op.set |= DrawOp::kPointSize;
            std::memcpy(op.pointSize, ptPush, sizeof ptPush);
            std::memcpy(bound.pointSize, ptPush, sizeof ptPush);
            bound.pointSizeValid = true;
        }
    }

    if (call.indexed || rectangles || quads)
    {
        // The whole arena is bound once per index size and each draw names
        // where its indices start: a new binding every draw made the driver
        // emit it again every draw. The arena allocator's alignment keeps
        // every offset a whole number of indices.
        const bool wide = !rectangles && call.indexed && call.index32;
        const int indexType = wide ? int(VK_INDEX_TYPE_UINT32) : int(VK_INDEX_TYPE_UINT16);
        if (bound.indexBuffer != g.arena || bound.indexOffset != 0 ||
            bound.indexType != indexType)
        {
            op.set |= DrawOp::kIndexBuffer;
            op.indexBuffer = g.arena;
            op.indexType = VkIndexType(indexType);
            bound.indexBuffer = g.arena;
            bound.indexOffset = 0;
            bound.indexType = indexType;
        }
        op.set |= DrawOp::kIndexed;
        op.count = rectangles ? rectangles * 6 : (quads ? quads * 6 : call.indexCount);
        op.firstIndex = indexOffset / (wide ? 4 : 2);
        op.vertexOffset = rectangles ? 0 : (call.indexed ? vertexOffset : std::max<int32_t>(0, vertexOffset));
    }
    else
    {
        op.count = call.indexCount;
        op.vertexOffset = std::max<int32_t>(0, vertexOffset);
    }
    Record(op);
    for (uint32_t i = 0; i < colourCount; i++)
    {
        if (!colourTargets[i]) continue;
        colourTargets[i]->draws++;
        if (edramMode == gpu::EdramMode::ColorDepth && ((key.colourMask >> (i * 4)) & 0xFu) &&
            !colourTargets[i]->colourDrawsThisFrame++)
            colourTargets[i]->framesWithColour++;
    }
    if (passDepthTarget)
    {
        passDepthTarget->draws++;
        if (clearRectangles && depthState.ZWrite() && depthState.ZFunc() == 7)
            passDepthTarget->depthClearedIn = g.frames;
    }
    g.drawsRecorded++;
    g.segmentDraws = true;
    bf3::ftrace::NoteDraw(call.vertexHash, effectivePixelHash,
                          colour.BaseTile(), colour.Format(), depthInfo.BaseTile(),
                          call.primitive, op.count,
                          r[gpu::RB_BLENDCONTROL0], depthControl, key.colourMask,
                          g.arenaUsed >= arenaBeforeDraw ? (g.arenaUsed - arenaBeforeDraw) : 0u);

    if constexpr (diag::kOn)
    {
        static const bool s_heavyCensusOn = env::Flag("BF3_HEAVY_CENSUS");
        struct HeavyBucket
        {
            uint64_t vs = 0, ps = 0;
            uint32_t prim = 0, cTile = 0, cFmt = 0, cMask = 0, dCtrl = 0, ptSz = 0, compMask = 0;
            uint32_t calls = 0;
            uint64_t indices = 0;
            uint64_t arenaBytes = 0;
        };
        static uint32_t s_heavyLogCount = 0;
        static double s_maxLoggedGpuMs = 0.0;
        if (s_heavyCensusOn && (s_heavyLogCount < 6 || g.lastGpuTotalMs > s_maxLoggedGpuMs + 8.0))
        {
            static uint64_t s_curFrame = UINT64_MAX;
            static uint32_t s_curDraws = 0;
            static uint32_t s_curParticles = 0;
            static uint64_t s_curArenaBytes = 0;
            static std::unordered_map<uint64_t, HeavyBucket> s_buckets;
            if (g.frames != s_curFrame)
            {
                if (s_curDraws >= 1600 && !s_buckets.empty() &&
                    (s_heavyLogCount < 2 || g.lastGpuTotalMs > 20.0))
                {
                    s_heavyLogCount++;
                    s_maxLoggedGpuMs = std::max(s_maxLoggedGpuMs, g.lastGpuTotalMs);
                    std::vector<HeavyBucket> sorted;
                    sorted.reserve(s_buckets.size());
                    for (const auto& [k, b] : s_buckets) sorted.push_back(b);
                    std::sort(sorted.begin(), sorted.end(), [](const HeavyBucket& a, const HeavyBucket& b) {
                        return (a.arenaBytes + uint64_t(a.calls) * 4096ull) >
                               (b.arenaBytes + uint64_t(b.calls) * 4096ull);
                    });
                    LOGI("[diag] heavy-frame-census [frame %llu, draws=%u, particles=%u, arena=%lluKB, gpu=%.2fms, buckets=%zu]:",
                         (unsigned long long)s_curFrame, s_curDraws, s_curParticles,
                         (unsigned long long)(s_curArenaBytes >> 10), g.lastGpuTotalMs, sorted.size());
                    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 10); i++)
                    {
                        const HeavyBucket& b = sorted[i];
                        LOGI("[diag]   #%zu: calls=%u prim=%u idx=%llu arena=%lluKB vs=%016llx ps=%016llx tile=%u fmt=%u mask=%04X dCtrl=%08X ptSz=%08X comp=%X",
                             i + 1, b.calls, b.prim, (unsigned long long)b.indices,
                             (unsigned long long)(b.arenaBytes >> 10),
                             (unsigned long long)b.vs, (unsigned long long)b.ps,
                             b.cTile, b.cFmt, b.cMask, b.dCtrl, b.ptSz, b.compMask);
                    }
                }
                s_curFrame = g.frames;
                s_curDraws = 0;
                s_curParticles = 0;
                s_curArenaBytes = 0;
                s_buckets.clear();
            }
            s_curDraws++;
            if (!depthOnly && !depthState.ZWrite() && depthState.ZEnable() &&
                !gpu::BlendControl{ r[gpu::RB_BLENDCONTROL0] }.IsPassThrough())
                s_curParticles++;
            const uint64_t bkey = call.vertexHash ^ (effectivePixelHash * 0x9E3779B97F4A7C15ull) ^
                                  (uint64_t(call.primitive) << 40) ^ (uint64_t(colour.BaseTile()) << 16) ^
                                  colour.Format();
            HeavyBucket& hb = s_buckets[bkey];
            if (!hb.calls)
            {
                hb.vs = call.vertexHash;
                hb.ps = effectivePixelHash;
                hb.prim = call.primitive;
                hb.cTile = colour.BaseTile();
                hb.cFmt = colour.Format();
                hb.cMask = key.colourMask;
                hb.dCtrl = depthControl;
                hb.ptSz = r[gpu::PA_SU_POINT_SIZE];
                hb.compMask = vertex->translation.vertexFetchComputedSubs[0] |
                              vertex->translation.vertexFetchComputedSubs[1] |
                              vertex->translation.vertexFetchComputedSubs[2];
            }
            hb.calls++;
            hb.indices += op.count;
            if (g.arenaUsed >= arenaBeforeDraw)
            {
                const uint64_t ab = g.arenaUsed - arenaBeforeDraw;
                hb.arenaBytes += ab;
                s_curArenaBytes += ab;
            }
        }
    }
}

#endif  // MW2_HAVE_VULKAN
