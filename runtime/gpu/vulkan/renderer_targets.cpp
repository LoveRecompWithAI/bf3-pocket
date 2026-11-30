// EDRAM surfaces as Vulkan images: making them, reading them back, the
// rendering instances they are drawn in, and clearing them.
#include "renderer_state.h"
#include "gpu_flight_recorder.h"
#include "../../log.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#ifdef MW2_HAVE_VULKAN

namespace vk::renderer::detail
{
    bool MakeImage(Target& target, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                   bool applyScale)
    {
        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = target.format;
        info.extent = { applyScale ? ScaledDim(target.width) : target.width,
                        applyScale ? ScaledDim(target.height) : target.height, 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = target.samples;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(g.device, &info, nullptr, &target.image) != VK_SUCCESS) return false;

        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(g.device, target.image, &needs);
        const uint32_t type = FindMemory(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX) return false;
        VkMemoryAllocateInfo allocate{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = type;
        if (vkAllocateMemory(g.device, &allocate, nullptr, &target.memory) != VK_SUCCESS) return false;
        vkBindImageMemory(g.device, target.image, target.memory, 0);

        if (aspect)
        {
            VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            view.image = target.image;
            view.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view.format = target.format;
            view.subresourceRange = { aspect, 0, 1, 0, 1 };
            if (vkCreateImageView(g.device, &view, nullptr, &target.view) != VK_SUCCESS) return false;
        }
        return true;
    }

    VkFormat ColourFormatFor(uint32_t format)
    {
        switch (format)
        {
        case 0: case 1: case 10: return VK_FORMAT_R8G8B8A8_UNORM;   // 8_8_8_8 and gamma
        case 2:  return VK_FORMAT_A2B10G10R10_UNORM_PACK32;         // 2_10_10_10 UNORM
        case 3:  case 12: return VK_FORMAT_R16G16B16A16_SFLOAT;     // 2_10_10_10_FLOAT (_AS_16_16_16_16) HDR
        case 4:  return VK_FORMAT_R16G16_SFLOAT;                    // Xenos k_16_16 EDRAM [-32, +32]
        case 5:  return VK_FORMAT_R16G16B16A16_SFLOAT;              // Xenos k_16_16_16_16 EDRAM [-32, +32]
        case 6:  return VK_FORMAT_R16G16_SFLOAT;
        case 7:  return VK_FORMAT_R16G16B16A16_SFLOAT;
        case 14: return VK_FORMAT_R32_SFLOAT;
        case 15: return VK_FORMAT_R32G32_SFLOAT;
        default: return VK_FORMAT_UNDEFINED;
        }
    }

    // EDRAM has one depth buffer, not one per way of describing it. A pass that
    // writes depth at 1040 wide without multisampling and a pass that tests it at
    // 1040 wide with two samples are the same tiles on the hardware; keeping an
    // image per (pitch, samples) gives the second pass a buffer the first never
    // wrote, and MW2 draws its whole world in the second pass. So the pitch is
    // not part of a depth target's key.
    //
    // With the surfaces drawn multisampled the sample count stays in the key:
    // a depth image has one sample count, and the colour target it is bound
    // beside has to share it. MW2 tests and writes its world depth at 2x in
    // both passes, so nothing is split by that.
    TargetKey DepthKey(uint32_t baseTile, uint32_t format, uint32_t samples)
    {
        return { baseTile, 0, format, g.msaa ? samples : 0, true };
    }

    // The console's 1x, 2x and 4x, as the device can draw them. A count the
    // device lacks is rounded up to the next one it has; 1x is the last resort.
    //
    // MW2_MSAA=<n> draws every surface the title multisamples at n instead --
    // 8 on most devices -- for seeing that it works: at the console's own 2x,
    // upscaled from 1024x600 to the window with a linear blit, the difference is
    // slight. A count past what the device offers is rounded down to what it has.
    VkSampleCountFlagBits HostSamples(uint32_t guestSamples)
    {
        if (!g.msaa) return VK_SAMPLE_COUNT_1_BIT;
        static const uint32_t forced = uint32_t(env::Number("MW2_MSAA"));
        if (forced > 1 && guestSamples)
        {
            for (uint32_t bit = 64; bit > 1; bit >>= 1)
                if (bit <= forced && (g.sampleCounts & bit)) return VkSampleCountFlagBits(bit);
        }
        for (uint32_t bit = 1u << (guestSamples & 3); bit <= 64; bit <<= 1)
            if (g.sampleCounts & bit) return VkSampleCountFlagBits(bit);
        return VK_SAMPLE_COUNT_1_BIT;
    }

    // Besides the clears a resolve asks for (ClearAfterResolve), MW2 clears
    // EDRAM by drawing:
    // it points the surface at a base with a pitch and height that span the rest
    // of the memory and draws rectangles over all of it with the depth test
    // ALWAYS and depth writes on. The rectangles are in EDRAM's own coordinates
    // -- the viewport transform is switched off for them -- and they come in
    // pairs, because a tile is 80 samples wide and a surface is not a whole
    // number of tiles: one rectangle covers the columns that divide evenly, a
    // second, describing the same memory at a different pitch and sample count,
    // covers the column left over. Together they name one span of tiles from the
    // surface's base upwards, which is where every depth buffer the frame is
    // about to draw against lives.
    //
    // Here each (base, pitch, samples) is an image of its own, so a rectangle
    // covers whatever part of one image its own coordinates happen to fall in
    // and nothing else. So the idiom is recognised and answered with clears of
    // the images it names, and the rectangles themselves are not drawn. It is not
    // a model of EDRAM, but it is what this particular idiom means.

    void ClearAliasedDepth(uint32_t fromTile, uint32_t toTile, float clearDepth,
                           const gpu::DepthControl& depthState, uint32_t stencilRefMask)
    {
        VkImageAspectFlags clearAspect = 0;
        if (depthState.ZEnable() && depthState.ZWrite() && depthState.ZFunc() == 7)
            clearAspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (depthState.StencilEnable() && depthState.StencilFunc() == 7)
            clearAspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (!clearAspect) return;

        const float clampedZ = std::clamp(clearDepth, 0.0f, 1.0f);
        const uint32_t stencilVal =
            (depthState.StencilZPass() == 2)
                ? gpu::StencilRefMask{ stencilRefMask }.Reference()
                : 0u;
        constexpr VkImageAspectFlags kBoth =
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;

        for (auto& [key, target] : g.targets)
        {
            if (!target.depth || key.baseTile < fromTile || key.baseTile >= toTile) continue;
            const bool depthMatches = !(clearAspect & VK_IMAGE_ASPECT_DEPTH_BIT) ||
                                      target.lastClearDepth == clampedZ;
            if (target.clearedAtDraw == g.drawsRecorded &&
                (target.clearedAspects & clearAspect) == clearAspect &&
                depthMatches)
                continue;
            // In-pass TBDR tile clear: when an open colour+depth render pass (e.g. BF3's
            // 1280x720 HDR deferred lighting pass paired with dTile=1343) clears stencil or
            // depth on its own bound depth target, clear directly inside tile SRAM via
            // vkCmdClearAttachments instead of ending the pass and spilling 13 MB to DRAM.
            if (g.passOpen && g.currentColourCount > 0 && g.currentDepth == target.view &&
                target.pendingClearAspects == 0 &&
                g.currentScaledWidth > 0 && g.currentScaledHeight > 0 &&
                (clearAspect == VK_IMAGE_ASPECT_STENCIL_BIT ||
                 (ScaledDim(target.width) == g.currentScaledWidth &&
                  ScaledDim(target.height) == g.currentScaledHeight)))
            {
                VkClearAttachment clearAtt{};
                clearAtt.aspectMask = clearAspect;
                clearAtt.clearValue.depthStencil = { clampedZ, stencilVal };
                VkClearRect clearRect{};
                clearRect.rect = { { 0, 0 }, { g.currentScaledWidth, g.currentScaledHeight } };
                clearRect.baseArrayLayer = 0;
                clearRect.layerCount = 1;
                Record([=](VkCommandBuffer command) {
                    vkCmdClearAttachments(command, 1, &clearAtt, 1, &clearRect);
                });
                target.clearedAspects = (target.clearedAtDraw == g.drawsRecorded)
                                            ? (target.clearedAspects | uint32_t(clearAspect))
                                            : uint32_t(clearAspect);
                target.clearedAtDraw = g.drawsRecorded;
                if (clearAspect & VK_IMAGE_ASPECT_DEPTH_BIT)
                {
                    target.lastClearDepth = clampedZ;
                    target.depthClearedIn = g.frames;
                    target.restoredSerial = 0;
                }
                continue;
            }
            if (g.passOpen && g.currentDepth == target.view) EndPass();
            target.pendingClearAspects |= uint32_t(clearAspect);
            if (clearAspect & VK_IMAGE_ASPECT_DEPTH_BIT)
                target.pendingDepthStencilValue.depth = clampedZ;
            if (clearAspect & VK_IMAGE_ASPECT_STENCIL_BIT)
                target.pendingDepthStencilValue.stencil = stencilVal;
            target.clearedAspects = (target.clearedAtDraw == g.drawsRecorded)
                                        ? (target.clearedAspects | uint32_t(clearAspect))
                                        : uint32_t(clearAspect);
            target.clearedAtDraw = g.drawsRecorded;
            if (clearAspect & VK_IMAGE_ASPECT_DEPTH_BIT)
            {
                target.lastClearDepth = clampedZ;
                target.depthClearedIn = g.frames;
                target.restoredSerial = 0;
            }
        }
    }

    namespace
    {
        float UnpackEdramFloat7e3(uint32_t v10)
        {
            const uint32_t exp = (v10 >> 7) & 0x7u;
            const uint32_t mant = v10 & 0x7Fu;
            return exp ? std::ldexp(float(0x80u | mant), int(exp) - 10)
                       : std::ldexp(float(mant), -9);
        }

        float UnpackEdramFloat16(uint16_t h)
        {
            const uint32_t sign = uint32_t(h >> 15) << 31;
            const uint32_t exp  = (h >> 10) & 0x1Fu;
            const uint32_t mant = h & 0x3FFu;
            uint32_t bits = sign;
            if (exp == 0)
            {
                if (mant != 0)
                {
                    const float mag = std::ldexp(float(mant), -24);
                    return sign ? -mag : mag;
                }
            }
            else
            {
                bits |= ((exp + 112u) << 23) | (mant << 13);
            }
            return std::bit_cast<float>(bits);
        }

        uint32_t PackEdramSample32(const float (&rgba)[4], uint32_t fmt)
        {
            auto unorm = [](float v, uint32_t bits) -> uint32_t {
                const float hi = float((1u << bits) - 1u);
                return uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * hi));
            };
            switch (fmt)
            {
            case 2:
                return unorm(rgba[0], 10) | (unorm(rgba[1], 10) << 10) |
                       (unorm(rgba[2], 10) << 20) | (unorm(rgba[3], 2) << 30);
            case 14:
                return std::bit_cast<uint32_t>(rgba[0]);
            case 0:
            case 1:
            case 10:
            default:
                return unorm(rgba[0], 8) | (unorm(rgba[1], 8) << 8) |
                       (unorm(rgba[2], 8) << 16) | (unorm(rgba[3], 8) << 24);
            }
        }

        VkClearColorValue DecodeEdramClearForTarget(const float (&rgba)[4],
                                                    uint32_t clearGuestFmt,
                                                    uint32_t targetGuestFmt)
        {
            VkClearColorValue out{};
            auto canonFmt = [](uint32_t f) { return f == 3u ? 12u : f; };
            if (canonFmt(clearGuestFmt) == canonFmt(targetGuestFmt))
            {
                for (int i = 0; i < 4; i++) out.float32[i] = rgba[i];
                return out;
            }
            if (rgba[0] == 0.0f && rgba[1] == 0.0f && rgba[2] == 0.0f && rgba[3] == 0.0f)
                return out;

            const uint32_t w = PackEdramSample32(rgba, clearGuestFmt);
            switch (targetGuestFmt)
            {
            case 0:
            case 1:
            case 10:
                out.float32[0] = float(w & 0xFFu) / 255.0f;
                out.float32[1] = float((w >> 8) & 0xFFu) / 255.0f;
                out.float32[2] = float((w >> 16) & 0xFFu) / 255.0f;
                out.float32[3] = float((w >> 24) & 0xFFu) / 255.0f;
                break;
            case 2:
                out.float32[0] = float(w & 0x3FFu) / 1023.0f;
                out.float32[1] = float((w >> 10) & 0x3FFu) / 1023.0f;
                out.float32[2] = float((w >> 20) & 0x3FFu) / 1023.0f;
                out.float32[3] = float((w >> 30) & 0x3u) / 3.0f;
                break;
            case 3:
            case 12:
                out.float32[0] = UnpackEdramFloat7e3(w & 0x3FFu);
                out.float32[1] = UnpackEdramFloat7e3((w >> 10) & 0x3FFu);
                out.float32[2] = UnpackEdramFloat7e3((w >> 20) & 0x3FFu);
                out.float32[3] = float((w >> 30) & 0x3u) / 3.0f;
                break;
            case 4:
            case 5:
            {
                const float c0 = std::clamp(float(int16_t(w & 0xFFFFu)) * (32.0f / 32767.0f), -32.0f, 32.0f);
                const float c1 = std::clamp(float(int16_t(w >> 16)) * (32.0f / 32767.0f), -32.0f, 32.0f);
                out.float32[0] = c0;
                out.float32[1] = c1;
                out.float32[2] = (targetGuestFmt == 5) ? c0 : 0.0f;
                out.float32[3] = (targetGuestFmt == 5) ? c1 : 1.0f;
                break;
            }
            case 6:
            case 7:
            {
                const float f0 = UnpackEdramFloat16(uint16_t(w & 0xFFFFu));
                const float f1 = UnpackEdramFloat16(uint16_t(w >> 16));
                out.float32[0] = f0;
                out.float32[1] = f1;
                out.float32[2] = (targetGuestFmt == 7) ? f0 : 0.0f;
                out.float32[3] = (targetGuestFmt == 7) ? f1 : 1.0f;
                break;
            }
            case 14:
            case 15:
            {
                const float f = std::bit_cast<float>(w);
                const float safe = std::isfinite(f) ? f : 0.0f;
                out.float32[0] = safe;
                out.float32[1] = (targetGuestFmt == 15) ? safe : 0.0f;
                break;
            }
            default:
                for (int i = 0; i < 4; i++) out.float32[i] = rgba[i];
                break;
            }
            return out;
        }
    }

    void ClearAliasedColour(uint32_t fromTile, uint32_t toTile, const float (&rgba)[4],
                            uint32_t clearGuestFormat)
    {
        for (auto& [key, target] : g.targets)
        {
            if (target.depth || key.baseTile < fromTile || key.baseTile >= toTile) continue;
            const VkClearColorValue value =
                DecodeEdramClearForTarget(rgba, clearGuestFormat, target.guestFormat);
            if (target.colourClearedAtDraw == g.drawsRecorded &&
                std::memcmp(target.lastClearColour, value.float32, sizeof(value.float32)) == 0)
                continue;
            if (g.passOpen)
            {
                for (uint32_t i = 0; i < g.currentColourCount; i++)
                    if (g.currentColours[i] == target.view) { EndPass(); break; }
            }
            target.pendingClearColor = true;
            target.pendingColorValue = value;
            target.singleReady = false;
            target.colourClearedAtDraw = g.drawsRecorded;
            std::memcpy(target.lastClearColour, value.float32, sizeof(value.float32));
        }
    }

    void FlushPendingClear(Target& target)
    {
        if (!target.pendingClearColor && !target.pendingClearAspects) return;
        EndPass("clear");
        if (!target.depth && target.pendingClearColor)
        {
            target.pendingClearColor = false;
            const VkClearColorValue value = target.pendingColorValue;
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            const VkImage image = target.image;
            RecordBarrier(image, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                          kColourStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
            Record([=](VkCommandBuffer command) {
                vkCmdClearColorImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                     &value, 1, &range);
            });
            RecordBarrier(image, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, kColourAccess,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, kColourStages);
            g.needAttachmentBarrier = false;
        }
        if (target.depth && target.pendingClearAspects)
        {
            const VkImageAspectFlags clearAspect = VkImageAspectFlags(target.pendingClearAspects);
            target.pendingClearAspects = 0;
            const VkClearDepthStencilValue value = target.pendingDepthStencilValue;
            constexpr VkImageAspectFlags kBoth =
                VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            const VkImageSubresourceRange range{ clearAspect, 0, 1, 0, 1 };
            const VkImage image = target.image;
            RecordBarrier(image, kBoth,
                          VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                          kDepthStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
            Record([=](VkCommandBuffer command) {
                vkCmdClearDepthStencilImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                            &value, 1, &range);
            });
            RecordBarrier(image, kBoth,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, kDepthAccess,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, kDepthStages);
            g.needAttachmentBarrier = false;
        }
    }

    namespace
    {
        struct TargetL1Entry
        {
            TargetKey key{};
            Target* target = nullptr;
            uint32_t gen = 0;
        };
        constexpr uint32_t kTargetL1Size = 32u;
        TargetL1Entry s_targetL1[kTargetL1Size]{};
        uint32_t s_targetL1Gen = 1u;

        inline uint32_t HashTargetKey(const TargetKey& k) noexcept
        {
            uint32_t h = k.baseTile * 2654435761u;
            h ^= k.pitch * 2246822519u;
            h ^= k.format * 3266489917u;
            h ^= (uint32_t(k.samples) << 8) ^ uint32_t(k.depth ? 0x9E37u : 0u);
            return (h ^ (h >> 11)) & (kTargetL1Size - 1u);
        }

        inline bool SameTargetKey(const TargetKey& a, const TargetKey& b) noexcept
        {
            return a.baseTile == b.baseTile && a.pitch == b.pitch &&
                   a.format == b.format && a.samples == b.samples && a.depth == b.depth;
        }
    }

    void InvalidateTargetCache()
    {
        if (++s_targetL1Gen == 0u)
        {
            std::memset(s_targetL1, 0, sizeof s_targetL1);
            s_targetL1Gen = 1u;
        }
    }

    Target* FindTarget(const TargetKey& key)
    {
        TargetL1Entry& l1 = s_targetL1[HashTargetKey(key)];
        if (l1.gen == s_targetL1Gen && SameTargetKey(l1.key, key))
            return l1.target;
        auto found = g.targets.find(key);
        Target* ptr = (found == g.targets.end()) ? nullptr : &found->second;
        l1.key = key;
        l1.target = ptr;
        l1.gen = s_targetL1Gen;
        return ptr;
    }

    void DestroySingle(Target& target)
    {
        if (target.singleView) vkDestroyImageView(g.device, target.singleView, nullptr);
        if (target.singleImage) vkDestroyImage(g.device, target.singleImage, nullptr);
        if (target.singleMemory) vkFreeMemory(g.device, target.singleMemory, nullptr);
        target.singleView = VK_NULL_HANDLE;
        target.singleImage = VK_NULL_HANDLE;
        target.singleMemory = VK_NULL_HANDLE;
        target.singleReady = false;
    }

    void DestroyTarget(Target& target)
    {
        if (target.view) vkDestroyImageView(g.device, target.view, nullptr);
        if (target.image) vkDestroyImage(g.device, target.image, nullptr);
        if (target.memory) vkFreeMemory(g.device, target.memory, nullptr);
        DestroySingle(target);
    }

    // The single-sampled twin of a multisampled target, made on first use. A
    // colour twin is a transfer destination the resolve fills; a depth twin is
    // an attachment, because a depth resolve only happens inside a render pass.
    bool EnsureSingle(Target& target)
    {
        if (target.singleImage) return true;
        Target one = target;
        one.samples = VK_SAMPLE_COUNT_1_BIT;
        one.image = VK_NULL_HANDLE;
        one.memory = VK_NULL_HANDLE;
        one.view = VK_NULL_HANDLE;
        const VkImageUsageFlags usage = target.depth
            ? (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
            : (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        // A view only for the depth twin, which is bound as an attachment; a
        // transfer-only image may not have one.
        const VkImageAspectFlags aspect = target.depth
            ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
            : 0;
        if (!MakeImage(one, usage, aspect))
        {
            if (one.view) vkDestroyImageView(g.device, one.view, nullptr);
            if (one.image) vkDestroyImage(g.device, one.image, nullptr);
            if (one.memory) vkFreeMemory(g.device, one.memory, nullptr);
            return false;
        }
        target.singleImage = one.image;
        target.singleMemory = one.memory;
        target.singleView = one.view;
        target.singleReady = false;
        return true;
    }

    // What a copy or blit out of a colour target reads, in TRANSFER_SRC. For a
    // single-sampled target that is the target itself; for a multisampled one
    // the rectangle is resolved into the twin first. Outside any render pass.
    VkImage BeginReadingColour(Target& target, VkOffset2D at, uint32_t width, uint32_t height)
    {
        FlushPendingClear(target);
        if (target.samples == VK_SAMPLE_COUNT_1_BIT)
        {
            RecordBarrier(target.image, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                          kColourStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
            return target.image;
        }
        if (!EnsureSingle(target)) return VK_NULL_HANDLE;
        RecordBarrier(target.image, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                      kColourStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
        // From UNDEFINED: only the rectangle is read afterwards. After the
        // copies out of the twin's last contents.
        RecordBarrier(target.singleImage, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      0, VK_ACCESS_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageResolve region{};
        region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.dstSubresource = region.srcSubresource;
        {
            const uint32_t maxW = ScaledDim(target.width);
            const uint32_t maxH = ScaledDim(target.height);
            const uint32_t rx = std::min(uint32_t(std::max<int32_t>(0, ScaledCoord(at.x))), maxW);
            const uint32_t ry = std::min(uint32_t(std::max<int32_t>(0, ScaledCoord(at.y))), maxH);
            region.srcOffset = { int32_t(rx), int32_t(ry), 0 };
            region.dstOffset = region.srcOffset;
            region.extent = { std::min(ScaledDim(width), maxW - rx),
                              std::min(ScaledDim(height), maxH - ry), 1 };
        }
        const VkImage from = target.image, into = target.singleImage;
        if (region.extent.width && region.extent.height)
        {
            Record([=](VkCommandBuffer command) {
                vkCmdResolveImage(command, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  into, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            });
        }
        RecordBarrier(target.singleImage, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        RecordBarrier(target.image, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      VK_ACCESS_TRANSFER_READ_BIT, kColourAccess,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, kColourStages);
        target.singleReady = true;
        return target.singleImage;
    }

    void EndReadingColour(Target& target)
    {
        if (target.samples != VK_SAMPLE_COUNT_1_BIT) return;   // never left the attachment layout
        RecordBarrier(target.image, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      VK_ACCESS_TRANSFER_READ_BIT, kColourAccess,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, kColourStages);
    }

    // The same for a depth target, whose resolve is a render pass over the
    // rectangle with nothing drawn in it.
    VkImage BeginReadingDepth(Target& target, VkOffset2D at, uint32_t width, uint32_t height)
    {
        FlushPendingClear(target);
        constexpr VkImageAspectFlags kBoth = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        if (target.samples == VK_SAMPLE_COUNT_1_BIT)
        {
            RecordBarrier(target.image, kBoth,
                          VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                          kDepthStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
            return target.image;
        }
        if (!EnsureSingle(target)) return VK_NULL_HANDLE;
        // A rendering instance with nothing drawn in it, which loads the
        // multisampled depth and resolves it into the twin: a transfer cannot.
        // The first sample, as the console's own depth resolve takes one
        // sample rather than an average -- an averaged depth is a surface
        // nothing was drawn at. The target stays an attachment throughout, and
        // the twin comes out in TRANSFER_SRC, ready to be copied from.
        const VkImageView view = target.view, twinView = target.singleView;
        const VkImage twin = target.singleImage;
        const uint32_t maxW = ScaledDim(target.width);
        const uint32_t maxH = ScaledDim(target.height);
        const uint32_t ax = std::min(uint32_t(std::max<int32_t>(0, ScaledCoord(at.x))), maxW);
        const uint32_t ay = std::min(uint32_t(std::max<int32_t>(0, ScaledCoord(at.y))), maxH);
        const VkRect2D area{
            { int32_t(ax), int32_t(ay) },
            { std::min(ScaledDim(width), maxW - ax), std::min(ScaledDim(height), maxH - ay) }
        };
        Record([=](VkCommandBuffer command) {
            constexpr VkImageAspectFlags kBoth = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            // The draws before it wrote the depth; the copies before it read the twin.
            VkMemoryBarrier written{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
            written.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            written.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            VkImageMemoryBarrier into{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            into.srcAccessMask = 0;
            into.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            into.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            into.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            into.srcQueueFamilyIndex = into.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            into.image = twin;
            into.subresourceRange = { kBoth, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(command, kDepthStages | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 kDepthStages | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 0, 1, &written, 0, nullptr, 1, &into);

            VkRenderingAttachmentInfoKHR depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
            depth.imageView = view;
            depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            depth.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            depth.resolveImageView = twinView;
            depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfoKHR info{ VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
            info.renderArea = area;
            info.layerCount = 1;
            info.pDepthAttachment = &depth;
            info.pStencilAttachment = &depth;
            dispatch.beginRendering(command, &info);
            dispatch.endRendering(command);

            // A resolve writes at the colour output stage whatever it
            // resolves; the copy after it reads the twin.
            VkImageMemoryBarrier out = into;
            out.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            out.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            out.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            out.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            vkCmdPipelineBarrier(command,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | kDepthStages,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &out);
        });
        target.singleReady = true;
        return target.singleImage;
    }

    void EndReadingDepth(Target& target)
    {
        if (target.samples != VK_SAMPLE_COUNT_1_BIT) return;
        RecordBarrier(target.image, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                      VK_ACCESS_TRANSFER_READ_BIT, kDepthAccess,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, kDepthStages);
    }

    Target* EnsureTarget(const TargetKey& key, uint32_t width, uint32_t height,
                         uint32_t guestFormat)
    {
        if (width >= 1200 || key.pitch >= 1200)
        {
            width = std::max(width, 1280u);
            height = std::max(height, 720u);
        }

        TargetL1Entry& l1 = s_targetL1[HashTargetKey(key)];
        if (l1.gen == s_targetL1Gen && l1.target && SameTargetKey(l1.key, key) &&
            l1.target->width >= width && l1.target->height >= height)
            return l1.target;

        auto found = g.targets.find(key);
        if (found != g.targets.end() &&
            found->second.width >= width && found->second.height >= height)
        {
            l1.key = key;
            l1.target = &found->second;
            l1.gen = s_targetL1Gen;
            return &found->second;
        }

        VkImage preserveOldImage = VK_NULL_HANDLE;
        uint32_t preserveOldW = 0, preserveOldH = 0;
        bool preservePendingClearCol = false;
        VkClearColorValue preserveColVal{};
        uint32_t preservePendingClearAsp = 0;
        VkClearDepthStencilValue preserveDsVal{};

        if (found != g.targets.end())
        {
            EndPass();
            Target& old = found->second;
            preserveOldW = old.width;
            preserveOldH = old.height;
            preservePendingClearCol = old.pendingClearColor;
            preserveColVal = old.pendingColorValue;
            preservePendingClearAsp = old.pendingClearAspects;
            preserveDsVal = old.pendingDepthStencilValue;
            if (!key.depth && old.image && old.draws > 0 &&
                old.samples == VK_SAMPLE_COUNT_1_BIT)
                preserveOldImage = old.image;
            width = std::max(width, old.width);
            height = std::max(height, old.height);
            LOGI("[diag] targets: growing %s target at EDRAM tile %u from %ux%u to %ux%u (preserving=%d)",
                 key.depth ? "depth" : "colour", key.baseTile,
                 preserveOldW, preserveOldH, width, height, int(preserveOldImage != VK_NULL_HANDLE));
            if (old.view || old.image || old.memory)
            {
                State::RetiredResource r1{};
                r1.view = old.view;
                r1.image = old.image;
                r1.memory = old.memory;
                DeferDestroy(r1);
            }
            if (old.singleView || old.singleImage || old.singleMemory)
            {
                State::RetiredResource r2{};
                r2.view = old.singleView;
                r2.image = old.singleImage;
                r2.memory = old.singleMemory;
                DeferDestroy(r2);
            }
            g.targets.erase(found);
            InvalidateTargetCache();
        }

        Target target;
        target.depth = key.depth;
        target.baseTile = key.baseTile;
        target.width = width;
        target.height = height;
        target.format = VkFormat(key.format);
        target.guestFormat = guestFormat;
        target.samples = HostSamples(key.samples);
        if (target.format == VK_FORMAT_UNDEFINED) { Skip("render target format"); return nullptr; }

        // TRANSFER_DST because targets are cleared with transfer commands --
        // on a new target, after a resolve, and for the EDRAM clear idiom. An
        // image created without it is laid out on the assumption nothing will
        // ever write it that way.
        const VkImageUsageFlags usage = key.depth
            ? (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT)
            : (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        const VkImageAspectFlags aspect = key.depth
            ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
            : VK_IMAGE_ASPECT_COLOR_BIT;
        if (!MakeImage(target, usage, aspect)) { Skip("render target allocation"); return nullptr; }

        LOGI("renderer: %s target %ux%u at EDRAM tile %u (%s), %ux for the title's %ux",
             key.depth ? "depth" : "colour", ScaledDim(target.width), ScaledDim(target.height),
             key.baseTile,
             key.depth ? gpu::DepthTargetFormatName(guestFormat)
                       : (gpu::ColorTargetFormatName(guestFormat) ?: "unknown"),
             unsigned(target.samples), 1u << key.samples);
        Target& stored = g.targets.emplace(key, target).first->second;
        InvalidateTargetCache();
        TargetL1Entry& storedL1 = s_targetL1[HashTargetKey(key)];
        storedL1.key = key;
        storedL1.target = &stored;
        storedL1.gen = s_targetL1Gen;
        g.targetsCreated++;
        ClearNewTarget(stored);
        if (preserveOldImage && preserveOldW && preserveOldH)
        {
            const VkImage dstImg = stored.image;
            const uint32_t copyW = ScaledDim(preserveOldW);
            const uint32_t copyH = ScaledDim(preserveOldH);
            const VkImageLayout attLayout = key.depth
                ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            const VkAccessFlags attAccess = key.depth ? kDepthAccess : kColourAccess;
            const VkPipelineStageFlags attStages = key.depth ? kDepthStages : kColourStages;
            Record([=](VkCommandBuffer command) {
                vk::util::Barrier(command, preserveOldImage, aspect, attLayout,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, attAccess,
                                  VK_ACCESS_TRANSFER_READ_BIT, attStages,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT);
                vk::util::Barrier(command, dstImg, aspect, attLayout,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, attAccess,
                                  VK_ACCESS_TRANSFER_WRITE_BIT, attStages,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkImageCopy region{};
                region.srcSubresource = { aspect, 0, 0, 1 };
                region.dstSubresource = { aspect, 0, 0, 1 };
                region.extent = { copyW, copyH, 1 };
                vkCmdCopyImage(command, preserveOldImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                vk::util::Barrier(command, dstImg, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  attLayout, VK_ACCESS_TRANSFER_WRITE_BIT, attAccess,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, attStages);
            });
        }
        if (preservePendingClearCol)
        {
            stored.pendingClearColor = true;
            stored.pendingColorValue = preserveColVal;
        }
        if (preservePendingClearAsp)
        {
            stored.pendingClearAspects = preservePendingClearAsp;
            stored.pendingDepthStencilValue = preserveDsVal;
        }
        return &stored;
    }

    void BeginRendering(Target* const (&colours)[4], uint32_t colourCount,
                        Target* depth, uint32_t width, uint32_t height)
    {
        EndPass("pass-switch");
        const uint32_t count = std::min(colourCount, 4u);
        uint32_t maxAttW = depth ? ScaledDim(depth->width) : UINT32_MAX;
        uint32_t maxAttH = depth ? ScaledDim(depth->height) : UINT32_MAX;
        for (uint32_t i = 0; i < count; i++)
        {
            if (colours[i])
            {
                maxAttW = std::min(maxAttW, ScaledDim(colours[i]->width));
                maxAttH = std::min(maxAttH, ScaledDim(colours[i]->height));
            }
        }
        if (maxAttW == UINT32_MAX) maxAttW = ScaledDim(width);
        if (maxAttH == UINT32_MAX) maxAttH = ScaledDim(height);
        VkExtent2D area = Scaled(VkExtent2D{ width, height });
        area.width = std::min(area.width, maxAttW);
        area.height = std::min(area.height, maxAttH);

        // If any bound target has a pending clear and matches maxAttW x maxAttH,
        // expand renderArea to maxAttW x maxAttH (guest scissor still clips draws!)
        // so VK_ATTACHMENT_LOAD_OP_CLEAR clears the entire tile surface in TBDR SRAM.
        // Only flush via transfer clear when an oversized target shares a smaller MRT pass.
        bool anyPendingClear = (depth && depth->pendingClearAspects != 0);
        for (uint32_t i = 0; i < count; i++)
            if (colours[i] && colours[i]->pendingClearColor) anyPendingClear = true;
        if (anyPendingClear)
        {
            area = { maxAttW, maxAttH };
            if (depth && depth->pendingClearAspects &&
                (ScaledDim(depth->width) > area.width || ScaledDim(depth->height) > area.height))
                FlushPendingClear(*depth);
            for (uint32_t i = 0; i < count; i++)
                if (colours[i] && colours[i]->pendingClearColor &&
                    (ScaledDim(colours[i]->width) > area.width || ScaledDim(colours[i]->height) > area.height))
                    FlushPendingClear(*colours[i]);
        }

        g.renderPasses++;
        State::Slot& curSlot = g.slots[g.slot];
        const VkQueryPool tsWorldPool =
            (g.timestampPool && curSlot.tsBegun && !curSlot.tsWorld && count > 0 && height >= 700)
                ? g.timestampPool
                : VK_NULL_HANDLE;
        const uint32_t tsWorldIdx = g.slot * State::kTimestampsPerSlot + 1;
        if (tsWorldPool) curSlot.tsWorld = true;

        VkImageView colourViews[4]{};
        bool clearCol[4]{};
        VkClearColorValue clearColVal[4]{};
        for (uint32_t i = 0; i < count; i++)
        {
            colourViews[i] = colours[i] ? colours[i]->view : VK_NULL_HANDLE;
            if (colours[i] && colours[i]->pendingClearColor)
            {
                clearCol[i] = true;
                clearColVal[i] = colours[i]->pendingColorValue;
                colours[i]->pendingClearColor = false;
            }
        }
        const VkImageView depthView = depth ? depth->view : VK_NULL_HANDLE;
        const uint32_t clearDepthAsp = depth ? depth->pendingClearAspects : 0u;
        const VkClearDepthStencilValue clearDsVal =
            depth ? depth->pendingDepthStencilValue : VkClearDepthStencilValue{};
        if (depth) depth->pendingClearAspects = 0;
        const bool emitBarrier = g.needAttachmentBarrier;
        g.needAttachmentBarrier = false;

        Record([=](VkCommandBuffer command) {
            if (tsWorldPool)
                vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, tsWorldPool, tsWorldIdx);
            if (emitBarrier)
            {
                VkMemoryBarrier before{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
                before.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                       VK_ACCESS_TRANSFER_WRITE_BIT;
                before.dstAccessMask = kColourAccess | kDepthAccess;
                vkCmdPipelineBarrier(command,
                                     kColourStages | kDepthStages | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     kColourStages | kDepthStages, 0, 1, &before, 0, nullptr, 0,
                                     nullptr);
            }
            VkRenderingAttachmentInfoKHR colourAttachments[4]{};
            for (uint32_t i = 0; i < count; i++)
            {
                colourAttachments[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
                colourAttachments[i].imageView = colourViews[i];
                colourAttachments[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                colourAttachments[i].loadOp = clearCol[i] ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                                          : VK_ATTACHMENT_LOAD_OP_LOAD;
                colourAttachments[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                if (clearCol[i]) colourAttachments[i].clearValue.color = clearColVal[i];
            }
            VkRenderingAttachmentInfoKHR depthAttachment{
                VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
            VkRenderingAttachmentInfoKHR stencilAttachment{
                VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR };
            if (depthView != VK_NULL_HANDLE)
            {
                depthAttachment.imageView = depthView;
                depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                depthAttachment.loadOp = (clearDepthAsp & VK_IMAGE_ASPECT_DEPTH_BIT)
                                             ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                             : VK_ATTACHMENT_LOAD_OP_LOAD;
                depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                depthAttachment.clearValue.depthStencil = clearDsVal;

                stencilAttachment = depthAttachment;
                stencilAttachment.loadOp = (clearDepthAsp & VK_IMAGE_ASPECT_STENCIL_BIT)
                                               ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                               : VK_ATTACHMENT_LOAD_OP_LOAD;
            }

            VkRenderingInfoKHR info{ VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
            info.renderArea.extent = area;
            info.layerCount = 1;
            info.colorAttachmentCount = count;
            info.pColorAttachments = count ? colourAttachments : nullptr;
            info.pDepthAttachment = (depthView != VK_NULL_HANDLE) ? &depthAttachment : nullptr;
            info.pStencilAttachment = (depthView != VK_NULL_HANDLE) ? &stencilAttachment : nullptr;
            dispatch.beginRendering(command, &info);
        });
        OpenGuestQuery();
        g.passOpen = true;
        g.currentColourCount = count;
        for (uint32_t i = 0; i < 4; i++)
        {
            g.currentColours[i] = i < count ? colourViews[i] : VK_NULL_HANDLE;
            g.currentColourTargets[i] = i < count ? colours[i] : nullptr;
        }
        g.currentDepth = depthView;
        g.currentDepthTarget = depth;
        if (depth)
        {
            depth->lastBoundFrame = g.frames;
            g.lastBoundDepthTile = depth->baseTile;
            g.lastBoundDepthFrame = g.frames;
        }
        g.currentSamples = uint32_t((count && colours[0])
                                        ? colours[0]->samples
                                        : (depth ? depth->samples : VK_SAMPLE_COUNT_1_BIT));
        g.currentWidth = width;
        g.currentHeight = height;
        g.currentScaledWidth = area.width;
        g.currentScaledHeight = area.height;
        bf3::ftrace::NotePassBegin(
            (count && colours[0]) ? colours[0]->baseTile : 0u,
            depth ? depth->baseTile : 0u,
            area.width,
            area.height,
            (count && colours[0]) ? uint32_t(colours[0]->format) : 0u,
            g.currentSamples,
            count,
            count > 0 && clearCol[0],
            clearDepthAsp != 0);
    }

    // The Xenos clears the EDRAM surface as part of the resolve that reads it
    // (bits 8 and 9 of RB_COPY_CONTROL). Deferred into the next render pass as
    // VK_ATTACHMENT_LOAD_OP_CLEAR (free in tile SRAM on Apple Silicon TBDR).
    void ClearAfterResolve(const gpu::RegisterFile& r, const gpu::CopyControl& control)
    {
        if (!control.ClearsColor() && !control.ClearsDepth()) return;

        if (control.ClearsColor())
        {
            constexpr uint32_t kColorInfoRegs[4] = {
                gpu::RB_COLOR_INFO, gpu::RB_COLOR1_INFO,
                gpu::RB_COLOR2_INFO, gpu::RB_COLOR3_INFO
            };
            const uint32_t srcIdx = std::min(control.SourceSelect(), 3u);
            const gpu::SurfaceInfo surface{ r[gpu::RB_SURFACE_INFO] };
            const gpu::ColorInfo colour{ r[kColorInfoRegs[srcIdx]] };
            if (Target* target = FindTarget({ colour.BaseTile(), surface.Pitch(),
                                              uint32_t(ColourFormatFor(colour.Format())),
                                              surface.MsaaSamples(), false }))
            {
                const uint32_t packed = r[gpu::RB_COLOR_CLEAR];
                VkClearColorValue value{};
                value.float32[0] = ((packed >> 16) & 0xFF) / 255.0f;
                value.float32[1] = ((packed >>  8) & 0xFF) / 255.0f;
                value.float32[2] = ((packed >>  0) & 0xFF) / 255.0f;
                value.float32[3] = ((packed >> 24) & 0xFF) / 255.0f;
                target->pendingClearColor = true;
                target->pendingColorValue = value;
                target->singleReady = false;
            }
        }

        if (control.ClearsDepth())
        {
            const gpu::SurfaceInfo surface{ r[gpu::RB_SURFACE_INFO] };
            const gpu::DepthInfo depthInfo{ r[gpu::RB_DEPTH_INFO] };
            if (Target* target = FindTarget(DepthKey(depthInfo.BaseTile(), uint32_t(g.depthFormat),
                                                     surface.MsaaSamples())))
            {
                const uint32_t packed = r[gpu::RB_DEPTH_CLEAR];
                target->pendingClearAspects =
                    VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
                target->pendingDepthStencilValue = {
                    float(packed >> 8) / float(0xFFFFFF),
                    uint32_t(packed & 0xFF)
                };
            }
        }
    }

    // One-shot, on the set-up command buffer: a new target leaves UNDEFINED
    // and is cleared before any frame's render pass loads it.
    void ClearNewTarget(Target& target)
    {
        const VkImageAspectFlags aspect = target.depth
            ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
            : VK_IMAGE_ASPECT_COLOR_BIT;
        if (g.recording || BeginFrame())
        {
            EndPass();
            const VkImage img = target.image;
            const bool isDepth = target.depth;
            Record([=](VkCommandBuffer cmd) {
                Barrier(cmd, img, aspect, VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkImageSubresourceRange range{ aspect, 0, 1, 0, 1 };
                if (isDepth)
                {
                    VkClearDepthStencilValue value{ 0.0f, 0 };
                    vkCmdClearDepthStencilImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                &value, 1, &range);
                }
                else
                {
                    VkClearColorValue value{};
                    vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                         &value, 1, &range);
                }
                Barrier(cmd, img, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        isDepth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT,
                        isDepth ? kDepthAccess : kColourAccess,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, isDepth ? kDepthStages : kColourStages);
            });
            return;
        }

        VkCommandBufferBeginInfo begin{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VkCommandBuffer cmd = g.setup;
        if (vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) return;

        Barrier(cmd, target.image, aspect, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageSubresourceRange range{ aspect, 0, 1, 0, 1 };
        if (target.depth)
        {
            // Zero, not one: a level tests GEQUAL, and RB_DEPTH_CLEAR is zero.
            VkClearDepthStencilValue value{ 0.0f, 0 };
            vkCmdClearDepthStencilImage(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        &value, 1, &range);
        }
        else
        {
            VkClearColorValue value{};
            vkCmdClearColorImage(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 &value, 1, &range);
        }
        Barrier(cmd, target.image, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                target.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                             : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT,
                target.depth ? kDepthAccess : kColourAccess,
                VK_PIPELINE_STAGE_TRANSFER_BIT, target.depth ? kDepthStages : kColourStages);
        vkEndCommandBuffer(cmd);

        VkSubmitInfo submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        std::lock_guard lock(vk::pipeline::QueueMutex());
        vkResetFences(g.device, 1, &g.setupFence);
        vkQueueSubmit(g.queue, 1, &submit, g.setupFence);
        vk::pipeline::Failed(vkWaitForFences(g.device, 1, &g.setupFence, VK_TRUE, UINT64_MAX),
                             "the set-up fence");
    }
}

#endif  // MW2_HAVE_VULKAN
