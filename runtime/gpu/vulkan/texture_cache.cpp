#include "texture_cache.h"
#include "gpu_flight_recorder.h"
#include "../../diagnostics.h"

#include "pipeline.h"
#include "recorder.h"
#include "texture_formats.h"
#include "../texture.h"
#include "../memory_watch.h"
#include "renderer.h"
#include "../../env.h"
#include "../../guest.h"
#include "../../image_move.h"
#include "../../kernel/physical.h"
#include "../../log.h"
#include "../../stutters.h"
#include "../../words_hash.h"

#ifndef MW2_HAVE_VULKAN
// No loader, so nothing here can be built. Every caller tolerates a cache that
// never comes up, because that is also what happens on a machine with no GPU.
bool     vk::textures::Initialise() { return false; }
void     vk::textures::Shutdown() {}
bool     vk::textures::Ready() { return false; }
uint64_t vk::textures::Upload(const gpu::TextureFetch&, const char** error)
{
    if (error) *error = "built without Vulkan";
    return kNone;
}
uint64_t vk::textures::UploadData(const gpu::TextureData&, uint32_t, const char** error)
{
    if (error) *error = "built without Vulkan";
    return kNone;
}
uint64_t vk::textures::Adopt(uint64_t, void*, const gpu::TextureFetch&) { return kNone; }
void vk::textures::ForgetSets() {}
void* vk::textures::DescriptorSet(const uint64_t*, const uint8_t*) { return nullptr; }
bool  vk::textures::Readback(uint64_t, std::vector<uint8_t>&, const char** error)
{
    if (error) *error = "built without Vulkan";
    return false;
}
uint64_t vk::textures::NoteDrawnInWorld(uint64_t id) { return id; }
void vk::textures::NewFrame() {}
void vk::textures::ReadStats(uint32_t& uploads, uint32_t& descriptorSets, uint64_t& refreshed)
{
    uploads = 0;
    descriptorSets = 0;
    refreshed = 0;
}
void vk::textures::ReadExtendedStats(uint32_t& liveMB, uint32_t& budgetMB, uint32_t& failures,
                                     uint32_t& evicted, uint32_t& fallbacks, uint32_t& processFootprintMB)
{
    liveMB = budgetMB = failures = evicted = fallbacks = processFootprintMB = 0;
}
uint64_t vk::textures::WriteGeneration() { return 0; }

void vk::textures::Report() {}
void vk::textures::BeforeCompletion() {}
void* vk::textures::EndSegment() { return nullptr; }
void* vk::textures::EndSubmission() { return nullptr; }
void vk::textures::SetTextureQuality(int) {}
int  vk::textures::GetTextureQuality() { return 2; }
void vk::textures::ForgetBorrowedViews() {}
void vk::textures::PurgeForLevelTransition() {}
uint32_t vk::textures::Version(uint64_t) { return 0; }
bool vk::textures::BoundInThisSegment(uint32_t, uint32_t) { return false; }
void vk::textures::TakeLateRestages(std::vector<uint64_t>& ids) { ids.clear(); }
uint64_t vk::textures::FrameNumber() { return 0; }
void vk::textures::MemoryWritten(uint32_t, uint32_t) {}
void vk::textures::BeginUploads(uint32_t) {}
#else

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <map>
#include <deque>
#include <string>
#include <unordered_map>

#include <vulkan/vulkan.h>
#include "util.h"
#include "image_memory.h"
#ifdef __APPLE__
#include <mach/mach.h>
#include <os/proc.h>
#else
#include <cstdio>
#include <unistd.h>
#endif

namespace
{
    uint32_t QueryProcessFootprintMB()
    {
#ifdef __APPLE__
        task_vm_info_data_t vmInfo{};
        mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vmInfo), &count) == KERN_SUCCESS)
            return uint32_t(vmInfo.phys_footprint >> 20);
        return 0;
#else
        std::FILE* f = std::fopen("/proc/self/statm", "r");
        if (!f) return 0;
        unsigned long totalPages = 0, rssPages = 0;
        const int read = std::fscanf(f, "%lu %lu", &totalPages, &rssPages);
        std::fclose(f);
        if (read < 2) return 0;
        const long pageSize = sysconf(_SC_PAGESIZE);
        return uint32_t((uint64_t(rssPages) * uint64_t(pageSize > 0 ? pageSize : 4096)) >> 20);
#endif
    }

    uint32_t QueryAvailableMemoryMB()
    {
#ifdef __APPLE__
        const size_t avail = os_proc_available_memory();
        if (avail > 0) return uint32_t(avail >> 20);
        const uint32_t used = QueryProcessFootprintMB();
        return used < 4500u ? (4500u - used) : 0u;
#else
        return 4096u;
#endif
    }
    uint32_t g_safeProcessQuotaMB = 4200u;
    uint32_t g_totalProcessQuotaMB = 4900u;
    // MW2_FLASH_HUNT=1 (tools/flash_hunt.sh): every texture that reaches the
    // screen with nothing in it gets its line, not only the first few, so each
    // can be matched with a flash somebody saw.
    bool FlashHunt()
    {
        static const bool on = diag::Flag("MW2_FLASH_HUNT");
        return on;
    }

    struct Image
    {
        VkImage image = VK_NULL_HANDLE;
        vk::imagememory::Range memory;
        VkImageView view = VK_NULL_HANDLE;
        // Borrowed from the sampler cache; what an id that names no sampler
        // of its own is sampled with.
        VkSampler sampler = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 0, height = 0;
        uint32_t blocksWide = 0, blocksHigh = 0, bytesPerBlock = 0;
        uint32_t blockWidth = 1, blockHeight = 1;
        uint32_t swizzle = 0x688;             // XYZW, the identity
        VkDeviceSize bytes = 0;
        // Recorded, but a 1D texture is still made a 2D image one row tall: the
        // translator samples every 1D fetch as 2D at v = 0, because the title
        // also reads 2D textures along a line through 1D fetches, and a module
        // and view that disagree on the dimension are invalid either way round.
        bool oneDimensional = false;
        // Six for a cube map, which is a real cube: the shader turns the face and
        // two coordinates the title computed back into a direction, so the
        // hardware picks the level from a direction that does not jump at the
        // face edges. For a volume the same count is the depth, and the image is
        // a real 3D one -- an array bound where the module says 3D samples as
        // zero.
        uint32_t layers = 1;
        bool volume = false;
        // A title that rewrites a texture in place leaves its fetch constant
        // alone, so the cache key cannot see it. The signature can.
        uint64_t signature = 0;
        uint64_t checkedFrame = ~uint64_t(0);
        uint64_t completionCheckedFrame = ~uint64_t(0);
        size_t dirtyFromByte = 0;
        size_t dirtyToByte = ~size_t(0);
        bool dirtySubRangeOnly = false;
        // How many frames to leave before signing this one again. A texture
        // that has not moved in a while is watched less and less, because
        // signing every bound texture every frame cost ten seconds of a ninety
        // second run. One the guest has rewritten even once is watched every
        // frame from then on: the title rewrites its model-lighting table in
        // place whenever it hands out new patches.
        uint64_t signPeriod = 1;
        uint64_t queuedSegment = ~0ull;   // the segment it was last put on rewrittenThisSegment
        // When its memory is watched (gpu/memory_watch.h), the stamp it was read
        // under: while no page of it has been written since, it is unchanged
        // for certain and nothing need be signed. Zero when it is not watched.
        uint64_t watchStamp = 0;
        uint32_t staged = 0;   // times staged; the draw list's version of it
        uint32_t unchangedChecks = 0;
        uint64_t boundFrame = ~0ull;     // the last frame a draw bound it
        uint64_t boundSegment = ~0ull;   // the last segment a draw of which bound it
        bool rewritten = false;
        uint32_t address = 0, xenosFormat = 0;   // physical
        // The mip chain's memory, signed together with the base's; zero for a
        // texture with no chain.
        uint32_t mipAddress = 0;
        size_t mipBytes = 0;
        // Where each level is in the staged bytes. One level for anything
        // that did not come from a fetch constant with a chain.
        std::vector<gpu::TextureData::Level> levels;
        std::vector<uint64_t> tileGroupSigs;
        uint32_t fetchWords[6]{};
        // Every fetch constant that names this image: the same texture under
        // each sampler state it has been bound with.
        std::vector<std::array<uint32_t, 6>> names;
        std::array<uint32_t, 6> content{};   // its key in State::byContent
        uint32_t minLevel = 0;               // the lowest level it holds a picture for
        // Read from a block that looked never written, and when that was first
        // seen; read again at the end of its segment (EndSegment).
        bool fromAnEmptyBlock = false, countedDrawn = false;
        uint64_t emptySince = 0;
        size_t sourceBytes = 0;
        bool borrowed = false;                // the view belongs to someone else
        bool pinned = false;                  // never evicted: the magenta marker
        uint64_t lastBound = 0;               // the frame, for eviction
    };

    // Static world textures never change after upload: back off up to ~2.1s at 30 FPS.
    constexpr uint64_t kSignPeriodMax = 64;

    struct StagingBuffer
    {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint8_t* mapped = nullptr;
        VkDeviceSize size = 0;
    };

    // The uploads of one renderer slot, and the staging they read from: a
    // command buffer for each segment of the submission (EndSegment), each
    // submitted just ahead of its segment's draws. A submission's uploads are
    // sub-allocated from one buffer, grown for the next time round when they
    // overflow it; what overflows gets a buffer of its own until then.
    struct UploadSlot
    {
        VkCommandPool pool = VK_NULL_HANDLE;
        std::vector<VkCommandBuffer> commands;   // made as segments need them
        size_t segment = 0;                      // the one being recorded into
        bool recording = false;
        StagingBuffer staging;
        VkDeviceSize used = 0, wanted = 0;
        std::vector<StagingBuffer> overflow;
    };
    constexpr VkDeviceSize kStagingLeast = 16ull << 20, kStagingMost = 256ull << 20;

    struct State
    {
        VkDevice device = VK_NULL_HANDLE;
        VkPhysicalDevice physical = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        VkPhysicalDeviceMemoryProperties memory{};
        uint32_t maxDimension = 0;

        VkCommandPool commands = VK_NULL_HANDLE;
        VkCommandBuffer command = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        UploadSlot uploadSlots[vk::textures::kUploadSlots];
        UploadSlot* open = nullptr;   // uploads open between BeginUploads and EndSubmission
        uint64_t uploadsBatched = 0, uploadsAlone = 0, stagingOverflows = 0;
        // One pool fills up; a level binds far more distinct combinations of
        // textures than the menu, so pools are added as they are needed.
        std::vector<VkDescriptorPool> descriptors;

        uint64_t frame = 0;
        uint64_t refreshed = 0, resigned = 0, invalidatedByWrites = 0;
        uint64_t signNanos = 0;                       // spent signing, all textures
        uint64_t unchangedByWatch = 0;   // checks the write watch answered without signing

        // The two lists read again at the end of the segment (EndSegment):
        // textures uploaded from a block that looked empty, and textures the
        // guest has been seen to rewrite and a draw of the segment binds. Our
        // parse runs ahead of where the console's GPU would be, and that GPU
        // reads a texture when the draw executes, so a texture signed when a
        // draw binds it can still change before the draw would have run.
        std::vector<uint64_t> emptyThisSegment, rewrittenThisSegment;
        std::vector<uint64_t> lateRestages;   // see TakeLateRestages
        uint64_t segment = 0;                 // EndSegment calls so far
        uint64_t segmentsEnded = 0, segmentsWithUploads = 0;
        bool endingSubmission = false;   // inside EndSubmission
        uint64_t rereadRewritten = 0, changedAfterFirstBind = 0;
        // A texture re-read at a segment's end because its memory changed
        // after its draws were parsed, and then never bound again: the title
        // freed it and put something else there. Read before the command
        // processor reports those draws done, that is still the texture the
        // draws were made with; read after, it is whatever replaced it.
        struct LateRead { uint64_t id, frame; };
        std::vector<LateRead> lateReads;
        uint64_t lateReadsBoundAgain = 0, lateReadsOnLastUse = 0;
        uint64_t emptyDrawnInWorld = 0, refilledBeforeSubmit = 0, stillEmptyAtSubmit = 0;
        uint32_t placeholderFallbacks = 0;

        // MW2_MARK_EMPTY=1: the id of a flat magenta texture, bound in place of
        // anything uploaded from a block with nothing in it.
        uint64_t magenta = 0;
        uint64_t markedEmpty = 0;
        uint64_t linearisedRefused = 0;   // no sRGB form of the format to linearise with
        // Ids are one-based indices into this, so zero is never a texture.
        std::vector<Image> images;
        // A fetch constant names a texture and how it is sampled. byFetch has
        // the id for all six dwords, which is the image and the sampler;
        // byContent has the image for the dwords less the sampler's bits
        // (ContentOf), so a texture bound under several sampler states is
        // held once.
        std::unordered_map<std::array<uint32_t, 6>, uint64_t, WordsHash> byFetch;
        std::unordered_map<std::array<uint32_t, 6>, uint64_t, WordsHash> byContent;
        std::vector<uint64_t> freeIds;                // slots of g.images to use again
        std::vector<VkSampler> samplerList;           // an id's sampler, by its index less one
        std::map<uint64_t, uint32_t> samplerIndex;    // sampler key -> that index
        std::map<uint64_t, uint64_t> adopted;         // caller's key -> id
        std::map<uint64_t, VkSampler> samplers;
        // A set, the pool it came from and the frame it was last handed out
        // in: one nothing has bound for kUnusedFrames goes back to its pool.
        using SetKey = std::array<uint64_t, vk::textures::kSlots>;
        struct Set
        {
            VkDescriptorSet sets[vk::textures::kUploadSlots]{};
            uint32_t pools[vk::textures::kUploadSlots]{};
            uint64_t slotBoundEpoch[vk::textures::kUploadSlots]{};
            uint32_t slotSig[vk::textures::kUploadSlots]{};
            uint32_t dirtyGen = 1;
            bool multiSlot = false;
            uint64_t lastUsed = 0;
        };
        struct RetiredSet
        {
            VkDescriptorSet set = VK_NULL_HANDLE;
            uint32_t pool = 0;
            uint64_t lastUsed = 0;
        };
        std::unordered_map<SetKey, Set, WordsHash> sets;
        // Reverse index from image id -> descriptor set keys referencing it so
        // dynamic LUT rotations mark sets dirty in O(1) without reallocating sets.
        std::unordered_map<uint64_t, std::vector<SetKey>> setsByImage;
        // The last one DescriptorSet answered with, and its key: draws come in
        // runs with the same textures. Null whenever a set leaves the map.
        SetKey lastSetKey{};
        Set* lastSet = nullptr;
        // Sets dropped from the cache all at once, which commands not yet run
        // may still bind: freed when they are that old too.
        std::vector<RetiredSet> retiredSets;
        uint32_t allocPool = 0;   // the pool the last set came from
        uint32_t currentSlot = 0;
        uint64_t uploadEpoch = 1;
        // Images nothing names any more, waiting to be destroyed a few a frame.
        std::deque<Image> doomed;
        // Recycled pool of small single-mip 2D dynamic LUT images (<= 256 KB)
        // whose in-flight frames have completed, avoiding per-frame vkCreateImage
        // and vkDestroyImage churn when dynamic lighting/bone LUTs rotate.
        struct RecycledKey
        {
            VkFormat format = VK_FORMAT_UNDEFINED;
            uint32_t width = 0, height = 0;
            uint32_t swizzle = 0;
            auto operator<=>(const RecycledKey&) const = default;
        };
        struct RecycledEntry
        {
            VkImage image = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            vk::imagememory::Range memory{};
        };
        std::map<RecycledKey, std::vector<RecycledEntry>> recycledImages;
        uint32_t recycledImageCount = 0;
        Image fallback;
        Image fallbackCube, fallback3D;   // for slots declared as a cube map, a volume
        uint64_t kindMismatches = 0;

        uint32_t uploads = 0, failures = 0, descriptorSets = 0;
        uint64_t uploadedBytes = 0;
        uint64_t liveBytes = 0, budget = 0;   // what the uploaded images hold, and may
        uint64_t evicted = 0, evictedBytes = 0, evictionPasses = 0;
        uint64_t stale = 0, staleBytes = 0;   // released because their memory was rewritten
        uint64_t staleNotReally = 0;          // kept: a page was written, their bytes were not
        uint64_t shared = 0;                  // fetch constants answered by an image already held
        std::map<std::string, uint32_t> failureReasons;
        std::string lastError;
    };
    State g;

    const char* Explain(VkResult r)
    {
        switch (r)
        {
        case VK_SUCCESS: return "ok";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "out of host memory";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "out of device memory";
        case VK_ERROR_OUT_OF_POOL_MEMORY: return "descriptor pool full";
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return "format not supported";
        default: return "failed";
        }
    }

    bool Fail(const char* what, const char** error)
    {
        g.lastError = what;
        g.failures++;
        g.failureReasons[g.lastError]++;
        if (error) *error = g.lastError.c_str();
        return false;
    }

    // An upload outside a submission's segments, and a read-back: each records,
    // submits and waits on its own.
    VkCommandBuffer BeginCommands()
    {
        // After everything the frames before it have queued, as it was when
        // they were submitted where they were recorded.
        vk::record::Drain();
        vkResetCommandPool(g.device, g.commands, 0);
        VkCommandBufferBeginInfo begin{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(g.command, &begin) != VK_SUCCESS) return VK_NULL_HANDLE;
        return g.command;
    }

    bool EndCommands()
    {
        if (vkEndCommandBuffer(g.command) != VK_SUCCESS) return false;
        VkSubmitInfo submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &g.command;
        {
            std::lock_guard lock(vk::pipeline::QueueMutex());
            vkResetFences(g.device, 1, &g.fence);
            if (vk::pipeline::Failed(vkQueueSubmit(g.queue, 1, &submit, g.fence),
                                     "a texture upload"))
                return false;
        }
        return !vk::pipeline::Failed(vkWaitForFences(g.device, 1, &g.fence, VK_TRUE, UINT64_MAX),
                                     "a texture upload's fence");
    }

    bool MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags want,
                    VkBuffer& buffer, VkDeviceMemory& memory)
    {
        VkBufferCreateInfo info{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size = size;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(g.device, &info, nullptr, &buffer) != VK_SUCCESS) return false;

        VkMemoryRequirements needs{};
        vkGetBufferMemoryRequirements(g.device, buffer, &needs);
        const uint32_t type = vk::util::FindMemory(g.memory, needs.memoryTypeBits, want);
        if (type == UINT32_MAX) { vkDestroyBuffer(g.device, buffer, nullptr); buffer = VK_NULL_HANDLE; return false; }

        VkMemoryAllocateInfo allocate{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = type;
        if (vkAllocateMemory(g.device, &allocate, nullptr, &memory) != VK_SUCCESS)
        {
            vkDestroyBuffer(g.device, buffer, nullptr);
            buffer = VK_NULL_HANDLE;
            return false;
        }
        vkBindBufferMemory(g.device, buffer, memory, 0);
        return true;
    }

    bool MakeImage(Image& out, const char** error)
    {
        // Made by hand rather than read from a fetch constant: all of it is the
        // one level.
        if (out.levels.empty())
        {
            gpu::TextureData::Level only;
            only.width = out.width;
            only.height = out.height;
            only.depth = out.volume ? out.layers : 1;
            only.blocksWide = out.blocksWide;
            only.blocksHigh = out.blocksHigh;
            only.layers = out.layers;
            only.size = size_t(out.bytes);
            out.levels.push_back(only);
        }
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(g.physical, out.format, &properties);
        // A driver with no BC support would sample garbage rather than refuse.
        if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            return Fail("device cannot sample this format", error);

        if (!out.width || !out.height || !out.layers)
            return Fail("a texture with zero extent", error);
        const bool cube = !out.volume && out.layers == 6;
        if (cube && out.width != out.height) return Fail("a cube map that is not square", error);

        const uint32_t maxDim = std::max({ out.width, out.height, out.volume ? out.layers : 1u });
        uint32_t maxMips = 1;
        for (uint32_t d = maxDim; d > 1; d >>= 1) maxMips++;
        if (out.levels.size() > maxMips) out.levels.resize(maxMips);

        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        if (cube) info.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        // A 1D texture is a 2D image one row tall, which is how the translator
        // declares every 1D fetch -- see the note on oneDimensional.
        info.imageType = out.volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        info.format = out.format;
        info.extent = { out.width, out.height, out.volume ? out.layers : 1 };
        info.mipLevels = uint32_t(std::max<size_t>(out.levels.size(), 1));
        info.arrayLayers = out.volume ? 1 : out.layers;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        // TRANSFER_SRC only so an upload can be read back and compared; it costs
        // nothing and is the only way to prove the round trip.
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkResult r = vkCreateImage(g.device, &info, nullptr, &out.image);
        if (r != VK_SUCCESS) return Fail(Explain(r), error);

        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(g.device, out.image, &needs);
        const uint32_t type = vk::util::FindMemory(g.memory, needs.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX) return Fail("no device-local memory", error);

        out.memory = vk::imagememory::Allocate(g.device, needs, type);
        if (!out.memory) return Fail(Explain(VK_ERROR_OUT_OF_DEVICE_MEMORY), error);
        vkBindImageMemory(g.device, out.image, out.memory.memory, out.memory.offset);

        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = out.image;
        view.viewType = out.volume ? VK_IMAGE_VIEW_TYPE_3D
                      : cube       ? VK_IMAGE_VIEW_TYPE_CUBE
                                   : VK_IMAGE_VIEW_TYPE_2D;
        view.format = out.format;
        // The fetch constant's swizzle is not decoration: a font atlas whose glyphs
        // are in one channel is read through a swizzle that puts that channel where
        // the shader expects it, so without this the text samples as zero.
        //
        // Because the untiler undoes the fetch constant's own endianness, a guest
        // component lands in the host channel of the same index -- so once the
        // swizzle has been read through the host format's own (see UploadOne) it
        // maps straight onto Vulkan's.
        auto component = [](uint32_t selector) {
            switch (selector & 7)
            {
            case 0:  return VK_COMPONENT_SWIZZLE_R;
            case 1:  return VK_COMPONENT_SWIZZLE_G;
            case 2:  return VK_COMPONENT_SWIZZLE_B;
            case 3:  return VK_COMPONENT_SWIZZLE_A;
            case 4:  return VK_COMPONENT_SWIZZLE_ZERO;
            case 5:  return VK_COMPONENT_SWIZZLE_ONE;
            default: return VK_COMPONENT_SWIZZLE_IDENTITY;
            }
        };
        view.components = { component(out.swizzle >> 0), component(out.swizzle >> 3),
                            component(out.swizzle >> 6), component(out.swizzle >> 9) };
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0,
                                  out.volume ? 1u : out.layers };
        r = vkCreateImageView(g.device, &view, nullptr, &out.view);
        if (r != VK_SUCCESS) return Fail(Explain(r), error);
        return true;
    }

    void DestroyImage(Image& image)
    {
        if (image.borrowed) { image = Image{}; return; }
        if (image.view) vkDestroyImageView(g.device, image.view, nullptr);
        if (image.image) vkDestroyImage(g.device, image.image, nullptr);
        vk::imagememory::Free(g.device, image.memory);
        image = Image{};
    }

    bool TryTakeRecycledImage(Image& out)
    {
        if (out.volume || out.layers != 1 || out.levels.size() > 1 ||
            out.bytes == 0 || out.bytes > 256u * 1024u)
            return false;
        const State::RecycledKey key{ out.format, out.width, out.height, out.swizzle };
        auto it = g.recycledImages.find(key);
        if (it == g.recycledImages.end() || it->second.empty()) return false;
        const State::RecycledEntry rec = it->second.back();
        it->second.pop_back();
        if (g.recycledImageCount > 0) g.recycledImageCount--;
        if (out.levels.empty())
        {
            gpu::TextureData::Level only;
            only.width = out.width;
            only.height = out.height;
            only.depth = 1;
            only.blocksWide = out.blocksWide;
            only.blocksHigh = out.blocksHigh;
            only.layers = 1;
            only.size = size_t(out.bytes);
            out.levels.push_back(only);
        }
        out.image = rec.image;
        out.view = rec.view;
        out.memory = rec.memory;
        return true;
    }

    void ClearRecycledImages()
    {
        for (auto& [key, list] : g.recycledImages)
        {
            for (State::RecycledEntry& rec : list)
            {
                if (rec.view) vkDestroyImageView(g.device, rec.view, nullptr);
                if (rec.image) vkDestroyImage(g.device, rec.image, nullptr);
                vk::imagememory::Free(g.device, rec.memory);
            }
        }
        g.recycledImages.clear();
        g.recycledImageCount = 0;
    }

    // One region a level, from the bytes staged at `offset`. `bufferRowLength`
    // is in texels even for a block format, so it is the block count times the
    // block width, which is what the untiler produces.
    std::vector<VkBufferImageCopy> Regions(const Image& image, VkDeviceSize offset)
    {
        std::vector<VkBufferImageCopy> regions;
        for (uint32_t level = 0; level < image.levels.size(); level++)
        {
            const gpu::TextureData::Level& l = image.levels[level];
            VkBufferImageCopy region{};
            region.bufferOffset = offset + l.offset;
            region.bufferRowLength = l.blocksWide * image.blockWidth;
            region.bufferImageHeight = l.blocksHigh * image.blockHeight;
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0,
                                        image.volume ? 1u : image.layers };
            region.imageExtent = { l.width, l.height, image.volume ? l.depth : 1u };
            regions.push_back(region);
        }
        return regions;
    }

    bool MakeStaging(StagingBuffer& out, VkDeviceSize size)
    {
        if (!MakeBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        out.buffer, out.memory))
            return false;
        void* mapped = nullptr;
        if (vkMapMemory(g.device, out.memory, 0, size, 0, &mapped) != VK_SUCCESS)
        {
            vkDestroyBuffer(g.device, out.buffer, nullptr);
            vkFreeMemory(g.device, out.memory, nullptr);
            out = StagingBuffer{};
            return false;
        }
        out.mapped = static_cast<uint8_t*>(mapped);
        out.size = size;
        return true;
    }

    void FreeStaging(StagingBuffer& staging)
    {
        if (staging.buffer) vkDestroyBuffer(g.device, staging.buffer, nullptr);
        if (staging.memory) vkFreeMemory(g.device, staging.memory, nullptr);
        staging = StagingBuffer{};
    }

    // The copy and the barriers either side of it. The image's earlier
    // contents are not kept, but its earlier readers -- a submission still
    // running, or the draws of this one before it -- are waited for.
    void RecordCopy(VkCommandBuffer cmd, Image& image, VkBuffer source, VkDeviceSize offset)
    {
        constexpr VkPipelineStageFlags kShaders =
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        vk::util::Barrier(cmd, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                          kShaders, VK_PIPELINE_STAGE_TRANSFER_BIT);
        const std::vector<VkBufferImageCopy> regions = Regions(image, offset);
        vkCmdCopyBufferToImage(cmd, source, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               uint32_t(regions.size()), regions.data());
        vk::util::Barrier(cmd, image.image, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, kShaders);
    }

    void RecordPartialCopy(VkCommandBuffer cmd, Image& image, VkBuffer source, VkDeviceSize baseOffset,
                           const std::vector<gpu::DirtyTilePatch>& patches)
    {
        constexpr VkPipelineStageFlags kShaders =
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        vk::util::Barrier(cmd, image.image, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                          kShaders, VK_PIPELINE_STAGE_TRANSFER_BIT);
        std::vector<VkBufferImageCopy> regions;
        regions.reserve(patches.size());
        for (const gpu::DirtyTilePatch& p : patches)
        {
            VkBufferImageCopy region{};
            region.bufferOffset = baseOffset + p.offset;
            region.bufferRowLength = p.blocksWide * image.blockWidth;
            region.bufferImageHeight = p.blocksHigh * image.blockHeight;
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, p.level, 0, 1u };
            region.imageOffset = { int32_t(p.x), int32_t(p.y), 0 };
            region.imageExtent = { p.width, p.height, 1u };
            regions.push_back(region);
        }
        vkCmdCopyBufferToImage(cmd, source, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               uint32_t(regions.size()), regions.data());
        vk::util::Barrier(cmd, image.image, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, kShaders);
    }

    bool RecordPartialUpload(UploadSlot& slot, Image& image,
                             const std::vector<gpu::DirtyTilePatch>& patches,
                             const uint8_t* bytes, size_t size, const char** error)
    {
        if (!slot.recording)
        {
            if (slot.segment >= slot.commands.size())
            {
                VkCommandBufferAllocateInfo allocate{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
                allocate.commandPool = slot.pool;
                allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                allocate.commandBufferCount = 1;
                VkCommandBuffer made = VK_NULL_HANDLE;
                if (vkAllocateCommandBuffers(g.device, &allocate, &made) != VK_SUCCESS)
                    return Fail("no upload command buffer", error);
                slot.commands.push_back(made);
            }
            VkCommandBufferBeginInfo begin{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (vkBeginCommandBuffer(slot.commands[slot.segment], &begin) != VK_SUCCESS)
                return Fail("no upload command buffer", error);
            slot.recording = true;
        }
        const VkDeviceSize at = (slot.used + 15) & ~VkDeviceSize(15);
        slot.wanted = ((slot.wanted + 15) & ~VkDeviceSize(15)) + size;
        StagingBuffer* into = &slot.staging;
        VkDeviceSize offset = at;
        if (!slot.staging.buffer || at + size > slot.staging.size)
        {
            g.stagingOverflows++;
            slot.overflow.emplace_back();
            if (!MakeStaging(slot.overflow.back(), size))
            {
                slot.overflow.pop_back();
                return Fail("no staging buffer", error);
            }
            into = &slot.overflow.back();
            offset = 0;
        }
        else slot.used = at + size;
        std::memcpy(into->mapped + offset, bytes, size);
        RecordPartialCopy(slot.commands[slot.segment], image, into->buffer, offset, patches);
        g.uploadsBatched++;
        return true;
    }

    bool StagePatchesInto(Image& image, const std::vector<gpu::DirtyTilePatch>& patches,
                          const std::vector<uint8_t>& bytes, const char** error)
    {
        if (patches.empty() || bytes.empty()) return true;
        image.staged++;
        if (g.open) return RecordPartialUpload(*g.open, image, patches, bytes.data(), bytes.size(), error);

        StagingBuffer staging;
        if (!MakeStaging(staging, bytes.size())) return Fail("no staging buffer", error);
        std::memcpy(staging.mapped, bytes.data(), bytes.size());
        bool ok = false;
        if (VkCommandBuffer cmd = BeginCommands())
        {
            RecordPartialCopy(cmd, image, staging.buffer, 0, patches);
            ok = EndCommands();
        }
        FreeStaging(staging);
        g.uploadsAlone++;
        if (!ok) return Fail("upload submission failed", error);
        return true;
    }

    bool RecordUpload(UploadSlot& slot, Image& image, const uint8_t* bytes, size_t size,
                      const char** error)
    {
        if (!slot.recording)
        {
            // The pool is this thread's alone, so a segment's buffer is made
            // the first time a submission has that many.
            if (slot.segment >= slot.commands.size())
            {
                VkCommandBufferAllocateInfo allocate{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
                allocate.commandPool = slot.pool;
                allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                allocate.commandBufferCount = 1;
                VkCommandBuffer made = VK_NULL_HANDLE;
                if (vkAllocateCommandBuffers(g.device, &allocate, &made) != VK_SUCCESS)
                    return Fail("no upload command buffer", error);
                slot.commands.push_back(made);
            }
            VkCommandBufferBeginInfo begin{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (vkBeginCommandBuffer(slot.commands[slot.segment], &begin) != VK_SUCCESS)
                return Fail("no upload command buffer", error);
            slot.recording = true;
        }
        // Offsets a multiple of sixteen suit every block size uploaded.
        const VkDeviceSize at = (slot.used + 15) & ~VkDeviceSize(15);
        slot.wanted = ((slot.wanted + 15) & ~VkDeviceSize(15)) + size;
        StagingBuffer* into = &slot.staging;
        VkDeviceSize offset = at;
        if (!slot.staging.buffer || at + size > slot.staging.size)
        {
            g.stagingOverflows++;
            slot.overflow.emplace_back();
            if (!MakeStaging(slot.overflow.back(), size))
            {
                slot.overflow.pop_back();
                return Fail("no staging buffer", error);
            }
            into = &slot.overflow.back();
            offset = 0;
        }
        else slot.used = at + size;
        std::memcpy(into->mapped + offset, bytes, size);
        RecordCopy(slot.commands[slot.segment], image, into->buffer, offset);
        g.uploadsBatched++;
        return true;
    }

    bool StageInto(Image& image, const uint8_t* bytes, size_t size, const char** error)
    {
        image.staged++;
        if (g.open) return RecordUpload(*g.open, image, bytes, size, error);

        StagingBuffer staging;
        if (!MakeStaging(staging, size)) return Fail("no staging buffer", error);
        std::memcpy(staging.mapped, bytes, size);
        bool ok = false;
        if (VkCommandBuffer cmd = BeginCommands())
        {
            RecordCopy(cmd, image, staging.buffer, 0);
            ok = EndCommands();
        }
        FreeStaging(staging);
        g.uploadsAlone++;
        if (!ok) return Fail("upload submission failed", error);
        return true;
    }

    VkSamplerAddressMode AddressMode(gpu::TextureClamp clamp)
    {
        switch (clamp)
        {
        case gpu::TextureClamp::Repeat:               return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case gpu::TextureClamp::MirroredRepeat:       return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case gpu::TextureClamp::ClampToEdge:          return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case gpu::TextureClamp::MirrorClampToEdge:    return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
        // "Halfway" clamps at the edge texel's centre rather than its outer edge,
        // which Vulkan has no mode for. Clamping is the near miss.
        case gpu::TextureClamp::ClampToHalfway:       return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case gpu::TextureClamp::MirrorClampToHalfway: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
        case gpu::TextureClamp::ClampToBorder:        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case gpu::TextureClamp::MirrorClampToBorder:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        }
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }

    VkFilter FilterOf(gpu::TextureFilter filter)
    {
        return filter == gpu::TextureFilter::Point ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    }

    // One sampler per distinct state, keyed on the fetch constant's own bits
    // and the lowest level the texture may be sampled at.
    std::atomic<int>  g_texQualityLevel{ 2 }; // 0 = Low, 1 = Med, 2 = High
    std::atomic<bool> g_texQualityDirty{ false };

    VkSampler SamplerFor(uint64_t key)
    {
        const int texQual = g_texQualityLevel.load(std::memory_order_relaxed);
        const uint64_t cacheKey = (key & 0x0FFFFFFFFFFFFFFFull) | (uint64_t(texQual & 3) << 60);
        auto found = g.samplers.find(cacheKey);
        if (found != g.samplers.end()) return found->second;

        const bool isMipmapped = gpu::TextureFilter((key >> 4) & 3) != gpu::TextureFilter::BaseMap;

        VkSamplerCreateInfo info{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        info.magFilter = FilterOf(gpu::TextureFilter((key >> 0) & 3));
        info.minFilter = FilterOf(gpu::TextureFilter((key >> 2) & 3));
        info.mipmapMode = gpu::TextureFilter((key >> 4) & 3) == gpu::TextureFilter::Linear
                            ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = AddressMode(gpu::TextureClamp((key >> 6) & 7));
        info.addressModeV = AddressMode(gpu::TextureClamp((key >> 9) & 7));
        info.addressModeW = AddressMode(gpu::TextureClamp((key >> 12) & 7));
        // A cube's faces clamp at their edges, each filtered on its own as
        // Direct3D 9 filters them, where the device allows it.
        if ((key >> 24) & 1)
            info.addressModeU = info.addressModeV = info.addressModeW =
                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vk::pipeline::NonSeamlessCubes())
            info.flags |= VK_SAMPLER_CREATE_NON_SEAMLESS_CUBE_MAP_BIT_EXT;
        info.borderColor = ((key >> 15) & 3) == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                                  : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        info.minLod = float((key >> 17) & 15);
        info.maxLod = !isMipmapped ? info.minLod + 0.25f : VK_LOD_CLAMP_NONE;
        if (isMipmapped)
        {
            if (texQual == 0)
            {
                // Low keeps 100% native 1280x720 and all textures loaded, while
                // nearest mip selection + slight positive LOD bias halves deferred G-buffer fetch cost.
                info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                info.mipLodBias = 0.45f;
            }
            else if (texQual == 2)
            {
                info.mipLodBias = -0.35f;
            }
        }
        const uint32_t aniso = (key >> 21) & 7;
        if (texQual > 0 && vk::pipeline::MaxAnisotropy() > 1.0f &&
            (aniso >= 2 || (texQual == 2 && isMipmapped)))
        {
            const float maxAllowed = (texQual == 2) ? 8.0f : 2.0f;
            const float reqAniso = (aniso >= 2 && aniso <= 5) ? float(1u << (aniso - 1)) : maxAllowed;
            info.anisotropyEnable = VK_TRUE;
            info.maxAnisotropy = std::min({ reqAniso, maxAllowed, vk::pipeline::MaxAnisotropy() });
        }

        VkSampler sampler = VK_NULL_HANDLE;
        if (vkCreateSampler(g.device, &info, nullptr, &sampler) != VK_SUCCESS)
        {
            // Fallback for Portability/MoltenVK devices without mirror-clamp-to-edge
            // or arbitrary border colors: degrade exotic wrap modes to clamp-to-edge
            // instead of returning a null sampler that blanks the texture.
            auto degrade = [](VkSamplerAddressMode m) {
                return (m == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE ||
                        m == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER)
                           ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                           : m;
            };
            info.addressModeU = degrade(info.addressModeU);
            info.addressModeV = degrade(info.addressModeV);
            info.addressModeW = degrade(info.addressModeW);
            info.flags &= ~VkSamplerCreateFlags(VK_SAMPLER_CREATE_NON_SEAMLESS_CUBE_MAP_BIT_EXT);
            if (vkCreateSampler(g.device, &info, nullptr, &sampler) != VK_SUCCESS)
                return VK_NULL_HANDLE;
        }
        g.samplers[cacheKey] = sampler;
        return sampler;
    }

    // The sampler's place in an id, making it on first sight; zero when it
    // could not be made.
    uint32_t SamplerIndexFor(uint64_t key)
    {
        auto found = g.samplerIndex.find(key);
        if (found != g.samplerIndex.end()) return found->second;
        VkSampler sampler = SamplerFor(key);
        if (!sampler) return 0;
        g.samplerList.push_back(sampler);
        return g.samplerIndex[key] = uint32_t(g.samplerList.size());
    }

    // `minLevel` is the lowest level the image holds a picture for. Under
    // `BaseMap` it is the base whenever the base was read, whatever the fetch
    // constant's own lowest level.
    uint64_t SamplerKey(const gpu::TextureFetch& fetch, uint32_t minLevel)
    {
        if (fetch.MipFilter() == gpu::TextureFilter::BaseMap && minLevel &&
            fetch.MinMipLevel() == 0 && gpu::ExtentsOf(fetch).baseBytes)
            minLevel = 0;
        return (uint64_t(fetch.MagFilter()) << 0) | (uint64_t(fetch.MinFilter()) << 2) |
               (uint64_t(fetch.MipFilter()) << 4) | (uint64_t(fetch.ClampX()) << 6) |
               (uint64_t(fetch.ClampY()) << 9) | (uint64_t(fetch.ClampZ()) << 12) |
               (uint64_t(fetch.BorderColour()) << 15) | (uint64_t(minLevel & 15) << 17) |
               (uint64_t(fetch.Anisotropy()) << 21) |
               (uint64_t(fetch.Dimension() == gpu::TextureDimension::Cube) << 24);
    }

    // Set 1 declares thirty-two combined image samplers whatever the shader
    // samples, and a descriptor a shader never reads still has to be valid.
    // Use transparent zero for unbound/failed slots so particle, decal, and
    // temporal history shaders never sample opaque grey concrete when a slot
    // is unbound.
    bool MakeFallbackOf(Image& out, uint32_t layers, bool volume)
    {
        out.format = VK_FORMAT_R8G8B8A8_UNORM;
        out.width = out.height = volume ? 1 : 4;
        out.blocksWide = out.blocksHigh = out.width;
        out.bytesPerBlock = 4;
        out.layers = layers;
        out.volume = volume;
        out.bytes = size_t(out.width) * out.height * 4 * layers;
        if (!MakeImage(out, nullptr)) return false;
        std::vector<uint8_t> texels(out.bytes, 0);
        if (!StageInto(out, texels.data(), texels.size(), nullptr)) return false;
        out.sampler = SamplerFor(0);
        return out.sampler != VK_NULL_HANDLE;
    }

    bool MakeFallback()
    {
        return MakeFallbackOf(g.fallback, 1, false) &&
               MakeFallbackOf(g.fallbackCube, 6, false) &&
               MakeFallbackOf(g.fallback3D, 1, true);
    }

    // The kind a view was made as, in shader::Translation::textureKinds' terms.
    uint8_t KindOf(const Image& image)
    {
        return image.volume ? 2 : image.layers > 1 ? 1 : 0;
    }

    const Image& FallbackOf(uint8_t kind)
    {
        return kind == 2 ? g.fallback3D : kind == 1 ? g.fallbackCube : g.fallback;
    }

    // A slot of g.images, one-based: zero means nothing. A released image's
    // slot is used again; nothing still holds its id by then (Release).
    uint64_t NewSlot()
    {
        if (!g.freeIds.empty())
        {
            const uint64_t id = g.freeIds.back();
            g.freeIds.pop_back();
            return id;
        }
        g.images.emplace_back();
        return uint64_t(g.images.size());
    }

    // 2 GiB physical address space in 4 KB pages = 524288 bits = 8192 uint64_t words:
    // tracks pages backing at least one cached VkImage so MemExport writes to non-texture
    // buffers return in O(1) without scanning g.images.
    uint64_t s_cachedImagePages[8192]{};

    void MarkCachedImagePages(uint32_t physAddr, size_t size)
    {
        if (!physAddr || !size) return;
        const uint32_t firstPage = (physAddr >> 12) & 0x7FFFFu;
        const uint32_t lastPage  = ((physAddr + uint32_t(size) - 1u) >> 12) & 0x7FFFFu;
        for (uint32_t p = firstPage; p <= lastPage; ++p)
            s_cachedImagePages[p >> 6] |= (1ull << (p & 63u));
    }

    bool HasCachedImagePageOverlap(uint32_t physAddr, uint32_t size)
    {
        if (!size) return false;
        const uint32_t firstPage = (physAddr >> 12) & 0x7FFFFu;
        const uint32_t lastPage  = ((physAddr + size - 1u) >> 12) & 0x7FFFFu;
        for (uint32_t p = firstPage; p <= lastPage; ++p)
            if (s_cachedImagePages[p >> 6] & (1ull << (p & 63u))) return true;
        return false;
    }

    uint64_t Store(Image& image)
    {
        image.lastBound = g.frame;
        image.boundSegment = g.segment;
        g.uploads++;
        g.uploadedBytes += image.bytes;
        g.liveBytes += image.bytes;
        if (!image.borrowed)
        {
            MarkCachedImagePages(image.address, image.sourceBytes);
            MarkCachedImagePages(image.mipAddress, image.mipBytes);
        }
        const uint64_t id = NewSlot();
        g.images[size_t(id - 1)] = image;
        return id;
    }

    // An id is an image and, above bit 32, the sampler it is bound with: an
    // index into State::samplerList plus one, or zero for the image's own.
    constexpr uint64_t kImageBits = 0xFFFFFFFFull;
    constexpr uint32_t kSamplerShift = 32;

    Image* Find(uint64_t id)
    {
        id &= kImageBits;
        if (!id || id > g.images.size()) return nullptr;
        return &g.images[size_t(id - 1)];
    }

    VkSampler SamplerOf(uint64_t id, const Image& image)
    {
        const uint32_t index = uint32_t(id >> kSamplerShift) & 0x3FFFFFFFu;
        return index && index <= g.samplerList.size() ? g.samplerList[index - 1] : image.sampler;
    }

    // Every byte of the texture's memory, four lanes wide to keep the multiplies
    // off one dependency chain. A change to any single word is always seen, since
    // each step is a bijection of the lane's state; sampling instead missed the
    // model-lighting table's 4x4-texel patches.
    uint64_t SignatureOf(const uint8_t* base, size_t bytes)
    {
        constexpr uint64_t kPrime = 0x100000001B3ull;
        uint64_t lane[8] = {
            0xCBF29CE484222325ull, 0x84222325CBF29CE4ull,
            0x9E3779B97F4A7C15ull, 0x7F4A7C159E3779B9ull,
            0xD6E8FEB86659FD93ull, 0xA5A3564E27F8865Bull,
            0x517CC1B727220A95ull, 0x94D049BB133111EBull,
        };
        size_t at = 0;
        for (; at + 64 <= bytes; at += 64)
        {
            uint64_t w[8];
            std::memcpy(w, base + at, sizeof w);
            for (int i = 0; i < 8; i++) lane[i] = (lane[i] ^ w[i]) * kPrime;
        }
        for (; at + 8 <= bytes; at += 8)
        {
            uint64_t w;
            std::memcpy(&w, base + at, sizeof w);
            const size_t idx = (at >> 3) & 7u;
            lane[idx] = (lane[idx] ^ w) * kPrime;
        }
        for (; at < bytes; at++) lane[at & 7u] = (lane[at & 7u] ^ base[at]) * kPrime;
        uint64_t hash = uint64_t(bytes) * 0x9E3779B97F4A7C15ull;
        for (int i = 0; i < 8; i++) hash = (hash ^ lane[i]) * kPrime ^ (lane[i] >> 29);
        return hash;
    }

    uint64_t TimedSignatureOf(const uint8_t* base, size_t bytes)
    {
        if constexpr (!diag::kOn) return SignatureOf(base, bytes);
        const auto started = std::chrono::steady_clock::now();
        const uint64_t signature = SignatureOf(base, bytes);
        g.signNanos += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - started).count());
        return signature;
    }

    // `signature` and `sourceBytes` describe the guest memory the texture was
    // read from, for a texture that came from a fetch constant.
    uint64_t UploadOne(const gpu::TextureData& data, uint32_t xenosFormat, uint64_t samplerKey,
                       uint32_t swizzle, bool oneDimensional, const char** error,
                       uint64_t signature = 0, size_t sourceBytes = 0, bool linearise = false)
    {
        if (!g.device) { if (error) *error = "no device"; return vk::textures::kNone; }

        int format = vk::formats::VulkanFormatFor(xenosFormat);
        if (format == VK_FORMAT_UNDEFINED)
        {
            Fail("no Vulkan equivalent for the format", error);
            return vk::textures::kNone;
        }
        // The fetch constant asked for the stored value to be linearised. An
        // sRGB image does that in the sampler; the bytes uploaded are the same
        // ones either way, so only the format changes.
        if (linearise)
        {
            const int srgb = vk::formats::SrgbFormatFor(format);
            if (srgb != VK_FORMAT_UNDEFINED) format = srgb;
            else                             g.linearisedRefused++;
        }
        const gpu::TextureFormatInfo info = gpu::TextureFormatOf(xenosFormat);

        // A desynchronised command stream leaves fetch constants that decode to
        // plausible textures of impossible size. Creating one is undefined behaviour
        // rather than an error -- the driver here builds the image and returns
        // garbage -- so the size has to be checked.
        if (data.width > g.maxDimension || data.height > g.maxDimension)
        {
            Fail("larger than the device allows", error);
            return vk::textures::kNone;
        }

        Image image;
        image.oneDimensional = oneDimensional && data.height == 1;
        image.layers = data.layers;
        image.volume = data.volume;
        image.sourceBytes = sourceBytes;
        image.signature = signature;
        // What the fetch constant asks for is in guest channels, which are not
        // always the host ones: a guest format with fewer channels than the host
        // format carrying it repeats its last, rather than reading the constants
        // the host format supplies.
        image.swizzle =
            vk::formats::ComposeSwizzle(swizzle, vk::formats::HostSwizzleFor(xenosFormat));
        image.format = VkFormat(format);
        image.width = data.width;
        image.height = data.height;
        image.blocksWide = data.blocksWide;
        image.blocksHigh = data.blocksHigh;
        image.bytesPerBlock = data.bytesPerBlock;
        image.blockWidth = data.expanded ? 1 : info.blockWidth;
        image.blockHeight = data.expanded ? 1 : info.blockHeight;
        image.bytes = data.bytes.size();
        image.levels = data.levels;

        if (!MakeImage(image, error)) { DestroyImage(image); return vk::textures::kNone; }
        if (!StageInto(image, data.bytes.data(), data.bytes.size(), error))
        {
            DestroyImage(image);
            return vk::textures::kNone;
        }
        image.sampler = SamplerFor(samplerKey);
        if (!image.sampler)
        {
            DestroyImage(image);
            Fail("no sampler", error);
            return vk::textures::kNone;
        }
        return Store(image);
    }
}

namespace
{
    // A set per distinct combination of bound textures. The menu needs a couple of
    // hundred; a level needs thousands at once, so the answer is another pool
    // rather than a bigger one.
    constexpr uint32_t kSetsPerPool = 1024;

    bool AddDescriptorPool()
    {
        VkDescriptorPoolSize size{};
        size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        size.descriptorCount = kSetsPerPool * vk::textures::kSlots;
        VkDescriptorPoolCreateInfo info{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        // A set nothing binds any more is freed on its own (SweepSets).
        info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        info.maxSets = kSetsPerPool;
        info.poolSizeCount = 1;
        info.pPoolSizes = &size;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (vkCreateDescriptorPool(g.device, &info, nullptr, &pool) != VK_SUCCESS) return false;
        g.descriptors.push_back(pool);
        return true;
    }
}

bool vk::textures::Initialise()
{
    if (g.device) return true;
    if (!vk::pipeline::Ready() && !vk::pipeline::Initialise()) return false;

    g.device = static_cast<VkDevice>(vk::pipeline::Device());
    g.physical = static_cast<VkPhysicalDevice>(vk::pipeline::PhysicalDevice());
    g.queue = static_cast<VkQueue>(vk::pipeline::Queue());
    if (!g.device || !g.queue)
    {
        LOGW("textures: the pipeline device has no queue to upload on");
        g.device = VK_NULL_HANDLE;
        return false;
    }
    vkGetPhysicalDeviceMemoryProperties(g.physical, &g.memory);
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(g.physical, &properties);
    g.maxDimension = properties.limits.maxImageDimension2D;
    // Half the device's own memory, within reason, unless MW2_TEXTURE_BUDGET_MB
    // says otherwise.
    VkDeviceSize deviceLocal = 0;
    for (uint32_t i = 0; i < g.memory.memoryHeapCount; i++)
        if (g.memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            deviceLocal = std::max(deviceLocal, g.memory.memoryHeaps[i].size);
    const uint32_t initUsedMB = QueryProcessFootprintMB();
    const uint32_t initAvailMB = QueryAvailableMemoryMB();
    if (initAvailMB > 0)
    {
        g_totalProcessQuotaMB = std::max(2500u, initUsedMB + initAvailMB);
        // 15% safety margin below the iOS jetsam limit measured by os_proc_available_memory()
        g_safeProcessQuotaMB = (g_totalProcessQuotaMB * 85u) / 100u;
    }
    g.budget = env::Number("MW2_TEXTURE_BUDGET_MB") << 20;
    if (!g.budget)
    {
        const uint64_t dynamicTexMB = (initAvailMB > 600u)
            ? uint64_t((initAvailMB * 48u) / 100u)
            : 1400ull;
        g.budget = std::clamp<uint64_t>(dynamicTexMB << 20, 512ull << 20, 2200ull << 20);
    }
    LOGI("textures: iOS memory used=%uMB avail=%uMB totalQuota=%uMB safeQuota(85%%)=%uMB texBudget=%lluMB",
         initUsedMB, initAvailMB, g_totalProcessQuotaMB, g_safeProcessQuotaMB,
         (unsigned long long)(g.budget >> 20));

    VkCommandPoolCreateInfo pool{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pool.queueFamilyIndex = vk::pipeline::QueueFamily();
    if (vkCreateCommandPool(g.device, &pool, nullptr, &g.commands) != VK_SUCCESS)
    {
        LOGW("textures: no command pool");
        Shutdown();
        return false;
    }

    VkCommandBufferAllocateInfo allocate{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    allocate.commandPool = g.commands;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(g.device, &allocate, &g.command) != VK_SUCCESS)
    {
        LOGW("textures: no command buffer");
        Shutdown();
        return false;
    }

    VkFenceCreateInfo fence{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    if (vkCreateFence(g.device, &fence, nullptr, &g.fence) != VK_SUCCESS)
    {
        LOGW("textures: no fence");
        Shutdown();
        return false;
    }

    for (UploadSlot& slot : g.uploadSlots)
    {
        if (vkCreateCommandPool(g.device, &pool, nullptr, &slot.pool) != VK_SUCCESS)
        {
            LOGW("textures: no upload command buffers");
            Shutdown();
            return false;
        }
        MakeStaging(slot.staging, kStagingLeast);
    }

    if (!AddDescriptorPool())
    {
        LOGW("textures: no descriptor pool");
        Shutdown();
        return false;
    }

    if (!MakeFallback())
    {
        LOGW("textures: the placeholder image would not upload (%s)", g.lastError.c_str());
        Shutdown();
        return false;
    }

    // Pre-allocate fixed 64 MB device-local MTLHeap blocks at startup so texture uploads
    // sub-allocate from resident pools without per-frame driver allocations.
    if (g.fallback.memory.block != UINT32_MAX)
    {
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(g.device, g.fallback.image, &req);
        const uint32_t devType = vk::util::FindMemory(g.memory, req.memoryTypeBits,
                                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        const uint32_t warmBlocks = (initAvailMB >= 2200u) ? 10u : 6u;
        vk::imagememory::Prewarm(g.device, devType, warmBlocks);
    }

    LOGI("textures: uploading on %s", vk::pipeline::DeviceName());
    return true;
}

void vk::textures::Shutdown()
{
    if (!g.device) return;
    vkDeviceWaitIdle(g.device);
    ClearRecycledImages();
    for (Image& image : g.doomed) DestroyImage(image);
    g.doomed.clear();
    for (Image& image : g.images) DestroyImage(image);
    g.images.clear();
    std::memset(s_cachedImagePages, 0, sizeof s_cachedImagePages);
    g.freeIds.clear();
    g.byFetch.clear();
    g.byContent.clear();
    g.sets.clear();
    g.setsByImage.clear();
    g.lastSet = nullptr;
    g.retiredSets.clear();
    g.samplerList.clear();
    g.samplerIndex.clear();
    DestroyImage(g.fallback);
    DestroyImage(g.fallbackCube);
    DestroyImage(g.fallback3D);
    for (auto& [key, sampler] : g.samplers) vkDestroySampler(g.device, sampler, nullptr);
    g.samplers.clear();
    for (VkDescriptorPool pool : g.descriptors) vkDestroyDescriptorPool(g.device, pool, nullptr);
    g.descriptors.clear();
    vk::imagememory::Shutdown(g.device);
    g.open = nullptr;
    for (UploadSlot& slot : g.uploadSlots)
    {
        FreeStaging(slot.staging);
        for (StagingBuffer& extra : slot.overflow) FreeStaging(extra);
        if (slot.pool) vkDestroyCommandPool(g.device, slot.pool, nullptr);
        slot = UploadSlot{};
    }
    if (g.fence) vkDestroyFence(g.device, g.fence, nullptr);
    if (g.commands) vkDestroyCommandPool(g.device, g.commands, nullptr);
    g.fence = VK_NULL_HANDLE;
    g.commands = VK_NULL_HANDLE;
    g.command = VK_NULL_HANDLE;
    g.device = VK_NULL_HANDLE;
}

bool vk::textures::Ready() { return g.device != VK_NULL_HANDLE; }

namespace
{
    // The host address of a texture's first byte, from the physical address its
    // fetch constant holds.
    const uint8_t* HostAddress(uint32_t physicalAddress)
    {
        if (!physicalAddress) return nullptr;
        const uint32_t va = kernel::FromPhysical(physicalAddress);
        return va ? guest::Base() + va : nullptr;
    }

    // Both ranges a texture was read from, as one signature: a rewrite of the
    // chain changes what is sampled as surely as one of the base.
    uint64_t SignSource(uint32_t base, size_t baseBytes, uint32_t mips, size_t mipBytes,
                        bool timed = false)
    {
        auto sign = [&](const uint8_t* at, size_t bytes) {
            return timed ? TimedSignatureOf(at, bytes) : SignatureOf(at, bytes);
        };
        uint64_t signature = 0;
        if (const uint8_t* at = baseBytes ? HostAddress(base) : nullptr)
            signature = sign(at, baseBytes);
        if (const uint8_t* at = mipBytes ? HostAddress(mips) : nullptr)
            signature = (signature ^ sign(at, mipBytes)) * 0x100000001B3ull + 1;
        return signature;
    }

    uint64_t SignImage(const Image& image, bool timed = false)
    {
        return SignSource(image.address, image.sourceBytes, image.mipAddress, image.mipBytes,
                          timed);
    }

    // The write watch on a texture's memory, taken before the memory is read:
    // a write after this point shows, one before it is in what is read. Zero
    // when any of it cannot be watched -- outside the physical bank, or pages
    // the title keeps rewriting -- which leaves the texture to its signature.
    uint64_t TrackSource(uint32_t base, size_t baseBytes, uint32_t mips, size_t mipBytes)
    {
        if (!gpu::watch::Enabled() || (!baseBytes && !mipBytes)) return 0;
        uint64_t stamp = 0;
        for (const auto& [address, bytes] : { std::pair{ base, baseBytes }, std::pair{ mips, mipBytes } })
        {
            if (!bytes) continue;
            if (kernel::FromPhysical(address) != guest::kPhysicalBase + address) return 0;
            const uint64_t one = gpu::watch::Track(address, uint32_t(bytes),
                                                   vk::renderer::CompletedSubmission, g.frame);
            if (!one) return 0;
            stamp = std::max(stamp, one);
        }
        return stamp;
    }

    uint64_t TrackImage(const Image& image)
    {
        return TrackSource(image.address, image.sourceBytes, image.mipAddress, image.mipBytes);
    }

    bool Unchanged(const Image& image)
    {
        return image.watchStamp &&
               (!image.sourceBytes ||
                gpu::watch::Unwritten(image.address, uint32_t(image.sourceBytes), image.watchStamp)) &&
               (!image.mipBytes ||
                gpu::watch::Unwritten(image.mipAddress, uint32_t(image.mipBytes), image.watchStamp));
    }

    // How much of a block reads as never written, in percent. Counting zero
    // bytes does not do it: a dark texture is full of them and a compressed
    // block of black is entirely zero, quite correctly. Memory nothing has
    // written is zero in long unbroken stretches, so what is counted is spans of
    // sixty-four bytes that are zero all through.
    uint8_t EmptyPercent(const uint8_t* base, size_t bytes)
    {
        if (!base || bytes < 64) return 0;
        size_t empty = 0, spans = 0;
        for (size_t at = 0; at + 64 <= bytes; at += 64, spans++)
        {
            size_t i = 0;
            while (i < 64 && !base[at + i]) i++;
            if (i == 64) empty++;
        }
        return spans ? uint8_t(empty * 100 / spans) : 0;
    }

    // Whether what was just read into this image looks like a block nothing has
    // written. Measured on the decoded texture, not the padded source extent:
    // the padding of a small texture is legitimately untouched. An image that
    // becomes empty is queued to be read again at the end of its segment.
    void NoteEmptiness(Image& image, const gpu::TextureData& data)
    {
        if ((!image.address && !image.mipAddress) || data.bytes.empty()) return;
        if (data.placeholderFilled || data.usingLowMipFallback)
        {
            if (data.placeholderFilled) g.placeholderFallbacks++;
            if (!image.fromAnEmptyBlock && g.emptyThisSegment.size() < 64)
                g.emptyThisSegment.push_back(uint64_t(&image - g.images.data()) + 1);
            image.fromAnEmptyBlock = true;
            image.rewritten = true;
            image.signPeriod = 1;
            if (!image.emptySince) image.emptySince = g.frame ? g.frame : 1;
            return;
        }
        const uint8_t empty = EmptyPercent(data.bytes.data(), data.bytes.size());
        // Sparse float/lookup buffers (fmt 38/37/36/32) and <=64x64 RGBA8 virtual-terrain
        // indirection / model-lighting tables are valid as soon as ANY 64B span is non-zero.
        const uint8_t threshold = (image.xenosFormat == 38 || image.xenosFormat == 37 ||
                                   image.xenosFormat == 36 || image.xenosFormat == 32 ||
                                   image.height <= 32 ||
                                   (image.xenosFormat == 6 && image.width <= 64 && image.height <= 64)) ? 99 : 25;
        if (empty <= threshold) { image.fromAnEmptyBlock = false; return; }
        if (empty < 100 && threshold == 99) { image.fromAnEmptyBlock = false; return; }
        if (empty <= 60) return;
        if (!image.fromAnEmptyBlock && g.emptyThisSegment.size() < 64)
            g.emptyThisSegment.push_back(uint64_t(&image - g.images.data()) + 1);
        image.fromAnEmptyBlock = true;
        if (!image.emptySince) image.emptySince = g.frame ? g.frame : 1;
    }

    void RetireSetsForImage(uint64_t id);
    void MarkSetsDirtyForImage(uint64_t id);

    // The texture as its memory holds it now, through the fetch constant it
    // was uploaded from; staged into a fresh VkImage when already in use by
    // in-flight frames or earlier draws in the current frame so no in-flight
    // reader sees overwritten texels.
    bool Restage(Image& image, const gpu::TextureData& data, bool rotateImage = false)
    {
        if (!data.ok || data.bytes.size() != image.bytes) return false;
        if (rotateImage && image.image && !image.borrowed && image.staged > 0)
        {
            Image fresh = image;
            fresh.image = VK_NULL_HANDLE;
            fresh.view = VK_NULL_HANDLE;
            fresh.memory = {};
            if (TryTakeRecycledImage(fresh) || MakeImage(fresh, nullptr))
            {
                Image old{};
                old.image = image.image;
                old.view = image.view;
                old.memory = image.memory;
                old.format = image.format;
                old.width = image.width;
                old.height = image.height;
                old.layers = image.layers;
                old.volume = image.volume;
                old.swizzle = image.swizzle;
                old.bytes = image.bytes;
                if (image.levels.size() > 1) old.levels.resize(image.levels.size());
                old.lastBound = g.frame + vk::textures::kUploadSlots + 2;
                g.doomed.push_back(std::move(old));
                image.image = fresh.image;
                image.view = fresh.view;
                image.memory = fresh.memory;
                const uint64_t imgId = uint64_t(&image - g.images.data()) + 1;
                MarkSetsDirtyForImage(imgId);
            }
        }
        return StageInto(image, data.bytes.data(), data.bytes.size(), nullptr);
    }

    gpu::TextureData ReadAgain(const Image& image)
    {
        gpu::TextureFetch fetch;
        std::memcpy(fetch.d, image.fetchWords, sizeof fetch.d);
        return gpu::ReadTexture(fetch, HostAddress(image.address), HostAddress(image.mipAddress));
    }

    void UpdateImageMinLevelSampler(Image& image, uint32_t newMinLevel)
    {
        if (image.minLevel == newMinLevel) return;
        image.minLevel = newMinLevel;
        gpu::TextureFetch tf;
        std::memcpy(tf.d, image.fetchWords, sizeof tf.d);
        if (VkSampler s = SamplerFor(SamplerKey(tf, newMinLevel)))
            image.sampler = s;
        for (const auto& name : image.names)
        {
            auto it = g.byFetch.find(name);
            if (it == g.byFetch.end()) continue;
            gpu::TextureFetch ntf;
            std::memcpy(ntf.d, name.data(), sizeof ntf.d);
            const uint32_t sIdx = SamplerIndexFor(SamplerKey(ntf, newMinLevel));
            if (sIdx)
                it->second = (it->second & kImageBits) | (uint64_t(sIdx) << kSamplerShift);
        }
        const uint64_t imgId = uint64_t(&image - g.images.data()) + 1;
        MarkSetsDirtyForImage(imgId);
    }

    // The fetch constant is unchanged when only the bytes are, so the cache would
    // otherwise hand back the upload taken the first time the texture was bound.
    void RefreshIfChanged(uint64_t id)
    {
        Image* image = Find(id);
        if (!image || !image->image || image->borrowed ||
            (!image->sourceBytes && !image->mipBytes))
            return;
        // A rewritten one is read again at the end of every segment that binds
        // it, whatever happens here: the title can write it after this bind,
        // and a segment only ever sees what was read at its own end.
        const bool streamingPlane = (image->xenosFormat == 2 && image->sourceBytes == 640u * 360u);
        const auto queueForSegment = [&] {
            if (streamingPlane) return;
            if (image->queuedSegment == g.segment || g.rewrittenThisSegment.size() >= 256) return;
            image->queuedSegment = g.segment;
            g.rewrittenThisSegment.push_back(id);
        };
        const bool isDynamicFloatTable = ((image->xenosFormat == 38 || image->xenosFormat == 37 ||
                                           image->xenosFormat == 36 || image->xenosFormat == 32) && image->height <= 64) ||
                                         (image->xenosFormat == 6 && image->width <= 64 && image->height <= 64);
        if (image->rewritten && image->unchangedChecks < 4) queueForSegment();
        if (image->checkedFrame == g.frame) return;

        // Per-frame time budget (4.0 ms) for speculative re-signing of large static textures;
        // textures explicitly invalidated by MemoryWritten, already known-dynamic atlases,
        // or small dynamic LUTs always bypass the budget so updates never stall behind static scans.
        static uint64_t s_budgetFrame = UINT64_MAX;
        static uint64_t s_frameSignNs = 0;
        if (s_budgetFrame != g.frame)
        {
            s_budgetFrame = g.frame;
            s_frameSignNs = 0;
        }
        const bool explicitWrite = (image->checkedFrame == ~uint64_t(0));
        const bool hasFastTileDiff = !image->tileGroupSigs.empty();
        if (!explicitWrite && !hasFastTileDiff && !image->rewritten && !isDynamicFloatTable &&
            !image->fromAnEmptyBlock && image->sourceBytes > 32768u && s_frameSignNs > 4000000ull)
        {
            bf3::ftrace::NoteTexBudgetSkip(image->address, image->width, image->height,
                                           image->xenosFormat, uint32_t(image->bytes), s_frameSignNs);
            return;
        }

        if (!isDynamicFloatTable && Unchanged(*image))
        {
            image->checkedFrame = g.frame;
            g.unchangedByWatch++;
            return;
        }
        // Watched, and written since: due now, whatever the schedule says.
        if (!isDynamicFloatTable && !explicitWrite && !image->watchStamp &&
            g.frame - image->checkedFrame < image->signPeriod)
            return;
        image->checkedFrame = g.frame;
        g.resigned++;
        stutters::Timed timed(stutters::kRefreshedTextures);

        // Fast incremental 32x32 macro-tile diff & sub-region upload for large 2D atlases
        // (e.g. 8 MB 2048x4096 DXT5 virtual terrain, 4 MB 1024x2048/2048x2048 fmt=24 terrain
        // heightfields, & 4096x4096 DXT1 outdoor color/lightmap atlases):
        // avoids hashing, untiling, and staging all 4-8 MB when tiles stream in on PPC threads.
        if (hasFastTileDiff)
        {
            gpu::TextureFetch tf;
            std::memcpy(tf.d, image->fetchWords, sizeof tf.d);
            const uint8_t* basePtr = HostAddress(image->address);
            const uint8_t* mipPtr  = HostAddress(image->mipAddress);
            const bool useSubRange = image->dirtySubRangeOnly && !image->mipBytes &&
                                     ((g.frame & 15ull) != 0ull);
            const size_t scanFrom = useSubRange ? image->dirtyFromByte : 0u;
            const size_t scanTo   = useSubRange ? image->dirtyToByte : ~size_t(0);
            if (!image->queuedSegment || image->queuedSegment == ~0ull)
            {
                image->dirtySubRangeOnly = false;
                image->dirtyFromByte = ~size_t(0);
                image->dirtyToByte = 0u;
            }
            std::vector<gpu::DirtyTilePatch> patches;
            std::vector<uint8_t> patchBytes;
            bool anyChanged = false;
            if (gpu::UpdateDirtyTexture2D(tf, basePtr, mipPtr, image->tileGroupSigs,
                                          patches, patchBytes, anyChanged, scanFrom, scanTo))
            {
                image->watchStamp = TrackImage(*image);
                if (!anyChanged)
                {
                    image->unchangedChecks++;
                    const uint64_t maxAtlasPeriod = !image->mipBytes ? 2ull : 4ull;
                    if (image->unchangedChecks >= 8 && image->signPeriod < maxAtlasPeriod)
                        image->signPeriod *= 2;
                    return;
                }
                image->unchangedChecks = 0;
                image->rewritten = true;
                image->signPeriod = 1;
                if (image->sourceBytes >= 524288u)
                    image->fromAnEmptyBlock = false;
                queueForSegment();
                if (!StagePatchesInto(*image, patches, patchBytes, nullptr)) return;
                const bool sameSeg = (image->boundFrame == g.frame && image->boundSegment == g.segment);
                const uint64_t framesSinceBound = (image->boundFrame <= g.frame)
                                                      ? (g.frame - image->boundFrame)
                                                      : 999ull;
                bf3::ftrace::NoteTerrainAtlasPatch(image->address, image->width, image->height,
                                                   image->xenosFormat, uint32_t(patches.size()),
                                                   0u, uint32_t(patchBytes.size()), false);
                bf3::ftrace::NoteTexRestage(image->address, image->width, image->height,
                                            image->xenosFormat, uint32_t(patchBytes.size()),
                                            false, framesSinceBound, sameSeg, false);
                g.refreshed++;
                return;
            }
        }

        const auto signT0 = std::chrono::steady_clock::now();
        image->watchStamp = TrackImage(*image);
        const uint64_t now = SignImage(*image, true);
        if (!image->rewritten)
        {
            s_frameSignNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - signT0).count());
        }
        if (now == image->signature)
        {
            image->unchangedChecks++;
            const bool emptyReadyToBackOff = (!image->fromAnEmptyBlock && image->minLevel == 0) ||
                                             (image->emptySince && g.frame - image->emptySince >= 600);
            const bool dynamicSmallLut = isDynamicFloatTable || (image->height <= 4 || image->sourceBytes <= 32768);
            if (!dynamicSmallLut && emptyReadyToBackOff)
            {
                const uint64_t maxPeriod = (image->rewritten && image->unchangedChecks < 16)
                                               ? 8ull
                                               : kSignPeriodMax;
                if ((!image->rewritten || image->unchangedChecks >= 8) &&
                    image->signPeriod < maxPeriod)
                    image->signPeriod *= 2;
            }
            else if (dynamicSmallLut)
            {
                image->signPeriod = 1;
            }
            else
            {
                image->signPeriod = 4;
            }
            return;
        }
        image->unchangedChecks = 0;
        image->rewritten = true;
        image->signPeriod = 1;
        queueForSegment();

        const gpu::TextureData data = ReadAgain(*image);
        if (isDynamicFloatTable && image->staged > 0 && !image->fromAnEmptyBlock &&
            data.ok && !data.bytes.empty() && EmptyPercent(data.bytes.data(), data.bytes.size()) == 100)
        {
            // Keep the last valid lighting LUT across a transient zeroed frame instead of flashing black.
            image->signature = now;
            return;
        }
        // Rotate to a fresh VkImage when an earlier draw in the SAME segment already
        // sampled this image OR when a small dynamic lighting LUT (<= 256 KB, e.g.
        // 64x64 model-lighting tables or 256x32 float LUTs) is still referenced by
        // in-flight Metal command buffers across our frame slots.
        const bool sameSeg = (image->boundFrame == g.frame && image->boundSegment == g.segment);
        const uint64_t framesSinceBound = (image->boundFrame <= g.frame) ? (g.frame - image->boundFrame) : 999ull;
        const bool rotate = !image->fromAnEmptyBlock &&
                            (sameSeg || (image->bytes <= 256u * 1024u &&
                                         framesSinceBound <= vk::textures::kUploadSlots));
        if (!Restage(*image, data, rotate)) return;
        if (image->sourceBytes >= 131072u && !image->volume && image->layers == 1 &&
            !data.placeholderFilled && !data.usingLowMipFallback)
        {
            gpu::TextureFetch tf;
            std::memcpy(tf.d, image->fetchWords, sizeof tf.d);
            gpu::SeedDirtyTexture2D(tf, HostAddress(image->address),
                                    HostAddress(image->mipAddress), image->tileGroupSigs);
        }
        else if (data.placeholderFilled || data.usingLowMipFallback)
        {
            image->tileGroupSigs.clear();
        }
        bf3::ftrace::NoteTexRestage(image->address, image->width, image->height,
                                    image->xenosFormat, uint32_t(image->bytes),
                                    rotate, framesSinceBound, sameSeg, false);
        UpdateImageMinLevelSampler(*image, data.minLevel);
        image->signature = now;
        g.refreshed++;
        NoteEmptiness(*image, data);
    }
}

uint64_t vk::textures::FrameNumber() { return g.frame; }

namespace
{
    uint64_t s_texWriteGeneration = 1;
    // 2 GiB physical address space in 4 KB pages = 524288 bits = 8192 uint64_t words.
    uint64_t s_writtenPhysPages[8192]{};

    void MarkPhysPagesWritten(uint32_t physAddr, uint32_t size)
    {
        if (!size) return;
        const uint32_t firstPage = (physAddr >> 12) & 0x7FFFFu;
        const uint32_t lastPage  = ((physAddr + size - 1u) >> 12) & 0x7FFFFu;
        for (uint32_t p = firstPage; p <= lastPage; ++p)
            s_writtenPhysPages[p >> 6] |= (1ull << (p & 63u));
    }

    bool WasPhysRangeWritten(uint32_t physAddr, size_t size)
    {
        if (!physAddr || !size) return false;
        const uint32_t firstPage = (physAddr >> 12) & 0x7FFFFu;
        const uint32_t lastPage  = ((physAddr + uint32_t(size) - 1u) >> 12) & 0x7FFFFu;
        for (uint32_t p = firstPage; p <= lastPage; ++p)
            if (s_writtenPhysPages[p >> 6] & (1ull << (p & 63u))) return true;
        return false;
    }
}

uint64_t vk::textures::WriteGeneration() { return s_texWriteGeneration; }

void vk::textures::MemoryWritten(uint32_t physicalAddress, uint32_t size, bool markDynamicPages)
{
    if (markDynamicPages) MarkPhysPagesWritten(physicalAddress, size);
    if (!HasCachedImagePageOverlap(physicalAddress, size)) return;
    // Only walk g.images when the written pages actually overlap a cached texture,
    // and do NOT bump s_texWriteGeneration here: descriptor sets remain valid until
    // Refresh/Restage rotates a VkImageView (which calls RetireSets/RetireSetsForImage).
    auto overlaps = [&](uint32_t address, size_t bytes) {
        return bytes && address < physicalAddress + size && address + bytes > physicalAddress;
    };
    uint32_t hitImages = 0;
    for (Image& image : g.images)
    {
        if (!image.image || image.borrowed) continue;
        const bool hitBase = overlaps(image.address, image.sourceBytes);
        const bool hitMip  = overlaps(image.mipAddress, image.mipBytes);
        if (!hitBase && !hitMip)
            continue;
        if (hitBase && !hitMip && !image.mipBytes && !image.tileGroupSigs.empty())
        {
            const size_t rel0 = (physicalAddress > image.address)
                                    ? size_t(physicalAddress - image.address)
                                    : 0u;
            const size_t rel1 = std::min<size_t>(
                image.sourceBytes,
                size_t(uint64_t(physicalAddress) + size - image.address));
            if (!image.dirtySubRangeOnly)
            {
                image.dirtySubRangeOnly = true;
                image.dirtyFromByte = rel0;
                image.dirtyToByte = rel1;
            }
            else
            {
                image.dirtyFromByte = std::min(image.dirtyFromByte, rel0);
                image.dirtyToByte = std::max(image.dirtyToByte, rel1);
            }
        }
        else
        {
            image.dirtySubRangeOnly = false;
        }
        image.rewritten = true;
        image.checkedFrame = ~uint64_t(0);
        image.completionCheckedFrame = ~uint64_t(0);
        image.signPeriod = 1;
        image.unchangedChecks = 0;
        g.invalidatedByWrites++;
        hitImages++;
    }
    if (hitImages > 0)
        bf3::ftrace::NoteTexInvalidation(physicalAddress, size, markDynamicPages, hitImages);
}

namespace
{
    // How long an image or a set goes unbound before it may be let go: twenty
    // seconds of frames at 30 FPS, keeping preloaded nearby textures resident
    // in the fixed 2 GB pool on iPhone 16 Pro Max (8 GB RAM).
    constexpr uint64_t kUnusedFrames = 600;
    // Retired descriptor sets only need to outlive in-flight command buffers
    // (kUploadSlots = 4), never 20 seconds (600 frames).
    constexpr uint64_t kRetiredSetHoldFrames = vk::textures::kUploadSlots + 2;
    // The cache is looked over once in this many frames: the sets in one go at
    // the start of the round, the images a slice a frame.
    constexpr uint64_t kSweepFrames = 32;

    void FreeRetiredSet(const State::RetiredSet& entry)
    {
        if (entry.set)
            vkFreeDescriptorSets(g.device, g.descriptors[entry.pool], 1, &entry.set);
    }

    void FreeSetAllSlots(State::Set& entry)
    {
        for (uint32_t s = 0; s < vk::textures::kUploadSlots; s++)
        {
            if (entry.sets[s])
            {
                vkFreeDescriptorSets(g.device, g.descriptors[entry.pools[s]], 1, &entry.sets[s]);
                entry.sets[s] = VK_NULL_HANDLE;
            }
        }
    }

    void PushSetSlotsToRetired(const State::Set& entry)
    {
        for (uint32_t s = 0; s < vk::textures::kUploadSlots; s++)
            if (entry.sets[s])
                g.retiredSets.push_back({ entry.sets[s], entry.pools[s], g.frame });
    }

    // Every cached set at once, for a view that changed under an id. Commands
    // not yet run may still bind them, so they are freed with the unused.
    void RetireSets()
    {
        const uint32_t count = uint32_t(g.sets.size());
        for (const auto& [key, entry] : g.sets)
            PushSetSlotsToRetired(entry);
        g.sets.clear();
        g.setsByImage.clear();
        g.lastSet = nullptr;
        s_texWriteGeneration++;
        if (count > 0) bf3::ftrace::NoteDescriptorEvent(false, false, count);
    }

    void IndexSetByImages(const State::SetKey& key)
    {
        uint64_t seen[vk::textures::kSlots];
        uint32_t seenCount = 0;
        for (uint32_t i = 0; i < vk::textures::kSlots; i++)
        {
            const uint64_t imgId = key[i] & kImageBits;
            if (!imgId) continue;
            bool dup = false;
            for (uint32_t j = 0; j < seenCount; j++)
                if (seen[j] == imgId) { dup = true; break; }
            if (!dup)
            {
                seen[seenCount++] = imgId;
                g.setsByImage[imgId].push_back(key);
            }
        }
    }

    void MarkSetsDirtyForImage(uint64_t id)
    {
        const uint64_t targetId = id & kImageBits;
        if (!targetId) return;
        auto revIt = g.setsByImage.find(targetId);
        if (revIt == g.setsByImage.end()) return;
        bool touched = false;
        for (const State::SetKey& k : revIt->second)
        {
            auto it = g.sets.find(k);
            if (it == g.sets.end()) continue;
            State::Set& entry = it->second;
            if (!entry.multiSlot)
            {
                // Retire the shared single-slot handle safely once; subsequent frames
                // reuse dedicated per-upload-slot handles (sets[0..kUploadSlots-1])
                // synchronized by WaitForSlot() with zero allocations per frame.
                if (entry.sets[0])
                {
                    g.retiredSets.push_back({ entry.sets[0], entry.pools[0], g.frame });
                    entry.sets[0] = VK_NULL_HANDLE;
                    entry.slotSig[0] = 0;
                    entry.slotBoundEpoch[0] = 0;
                }
                entry.multiSlot = true;
            }
            entry.dirtyGen++;
            if (entry.dirtyGen == 0) entry.dirtyGen = 1;
            touched = true;
        }
        if (touched)
        {
            g.lastSet = nullptr;
            s_texWriteGeneration++;
        }
    }

    void RetireSetsForImage(uint64_t id)
    {
        const uint64_t targetId = id & kImageBits;
        if (!targetId) return;
        auto revIt = g.setsByImage.find(targetId);
        if (revIt == g.setsByImage.end()) return;
        std::vector<State::SetKey> keys = std::move(revIt->second);
        g.setsByImage.erase(revIt);
        uint32_t retired = 0;
        for (const State::SetKey& k : keys)
        {
            auto it = g.sets.find(k);
            if (it == g.sets.end()) continue;
            PushSetSlotsToRetired(it->second);
            g.sets.erase(it);
            retired++;
        }
        if (retired > 0)
        {
            g.lastSet = nullptr;
            s_texWriteGeneration++;
            bf3::ftrace::NoteDescriptorEvent(false, false, retired);
        }
    }

    void ReclaimRetiredSets()
    {
        if (g.retiredSets.empty()) return;
        size_t kept = 0;
        for (const State::RetiredSet& entry : g.retiredSets)
        {
            if (g.frame - entry.lastUsed < kRetiredSetHoldFrames) g.retiredSets[kept++] = entry;
            else FreeRetiredSet(entry);
        }
        g.retiredSets.resize(kept);
    }

    void SweepSets()
    {
        g.lastSet = nullptr;
        bool erasedAny = false;
        for (auto entry = g.sets.begin(); entry != g.sets.end();)
        {
            if (g.frame - entry->second.lastUsed < kUnusedFrames) { ++entry; continue; }
            FreeSetAllSlots(entry->second);
            entry = g.sets.erase(entry);
            erasedAny = true;
        }
        if (erasedAny)
        {
            g.setsByImage.clear();
            for (const auto& [key, entry] : g.sets)
            {
                (void)entry;
                IndexSetByImages(key);
            }
        }
        ReclaimRetiredSets();
    }

    // Whether an image can be let go: one of the cache's own, and unbound for
    // so long that the sweep of sets since has freed every set that held it
    // -- a set is used no later than the images in it are bound. Large world
    // textures (>= 256x256) keep a 3x longer retention window (~18 s) unless
    // memory pressure requires earlier eviction.
    bool Idle(const Image& image, bool memoryPressure = false)
    {
        if (!image.image || image.borrowed || image.pinned) return false;
        const bool isLargeWorldTex = (image.width >= 256 && image.height >= 256);
        const uint64_t holdFrames = (!memoryPressure && isLargeWorldTex)
                                        ? (kUnusedFrames * 3 + kSweepFrames)
                                        : (kUnusedFrames + kSweepFrames);
        return g.frame - image.lastBound >= holdFrames;
    }

    // The image stops existing for the cache now; its Vulkan objects are
    // destroyed over the next frames (DestroyDoomed) after any in-flight
    // frame slot or upload slot referencing it has completed.
    void Release(uint64_t id)
    {
        Image& image = g.images[size_t(id - 1)];
        if (image.width >= 256 && image.height >= 256)
        {
            LOGI("[diag] tex-evict: releasing %ux%u fmt=%u addr=%08X (%lluKB) lastBound=%llu curFrame=%llu liveMB=%llu",
                 image.width, image.height, image.xenosFormat, image.address,
                 (unsigned long long)(image.bytes >> 10), (unsigned long long)image.lastBound,
                 (unsigned long long)g.frame, (unsigned long long)(g.liveBytes >> 20));
        }
        for (const auto& name : image.names)
            if (auto entry = g.byFetch.find(name);
                entry != g.byFetch.end() && (entry->second & kImageBits) == id)
                g.byFetch.erase(entry);
        if (auto entry = g.byContent.find(image.content);
            entry != g.byContent.end() && entry->second == id)
            g.byContent.erase(entry);
        RetireSetsForImage(id);
        g.liveBytes -= image.bytes;
        image.lastBound = g.frame + vk::textures::kUploadSlots + 2;
        g.doomed.push_back(std::move(image));
        image = Image{};
        g.freeIds.push_back(id);
    }

    // A few a frame: destroying one is cheap now that its memory is a range of
    // a block, but a sweep can let thousands go at once.
    void DestroyDoomed()
    {
        constexpr auto kLongest = std::chrono::microseconds(500);
        constexpr uint32_t kMaxRecycledPool = 96u;
        const auto from = std::chrono::steady_clock::now();
        while (!g.doomed.empty())
        {
            if (g.doomed.front().lastBound > g.frame) break;
            Image& victim = g.doomed.front();
            if (!victim.borrowed && victim.image && victim.view &&
                !victim.volume && victim.layers == 1 && victim.levels.size() <= 1 &&
                victim.bytes > 0 && victim.bytes <= 256u * 1024u &&
                g.recycledImageCount < kMaxRecycledPool)
            {
                const State::RecycledKey key{
                    victim.format, victim.width, victim.height, victim.swizzle
                };
                g.recycledImages[key].push_back({ victim.image, victim.view, victim.memory });
                g.recycledImageCount++;
                victim = Image{};
            }
            else
            {
                DestroyImage(victim);
            }
            g.doomed.pop_front();
            if (std::chrono::steady_clock::now() - from >= kLongest) break;
        }
    }

    // The cache holds copies of guest memory, and the console holds none: when
    // the title puts another texture where one was, the old one is gone. So an
    // idle image whose memory has been written since it was read is released.
    // Bound again it would have to be read again anyway, and a level that
    // streams keeps reusing the same memory -- forty thousand such copies, two
    // gigabytes, in seven minutes of one. The write watch says which may have
    // been, and its signature whether it was; an image the watch cannot cover
    // is left to the budget.
    void SweepImages()
    {
        const uint64_t phase = g.frame % kSweepFrames;
        const size_t count = g.images.size();
        const size_t from = size_t(count * phase / kSweepFrames);
        const size_t to = size_t(count * (phase + 1) / kSweepFrames);
        for (size_t i = from; i < to; i++)
        {
            Image& image = g.images[i];
            if (!Idle(image) || !image.watchStamp || Unchanged(image)) continue;
            // The watch answers for whole pages, and a neighbour's write is
            // not this texture's: the bytes decide.
            const uint64_t stamp = TrackImage(image);
            if (SignImage(image) == image.signature)
            {
                image.watchStamp = stamp;
                g.staleNotReally++;
                continue;
            }
            g.stale++;
            g.staleBytes += image.bytes;
            Release(uint64_t(i + 1));
        }
    }

    // Past the budget (or when iOS available memory approaches the 15% safety margin),
    // release non-visible & distant small textures first while protecting ground,
    // barriers, and nearby/recently visible world textures.
    void Evict(bool highFootprint = false)
    {
        struct Candidate
        {
            uint32_t tier;       // 0 = distant/small non-visible, 1 = old non-visible large world
            uint64_t lastBound;
            uint64_t id;
            bool operator<(const Candidate& o) const
            {
                return tier != o.tier ? (tier < o.tier) : (lastBound < o.lastBound);
            }
        };
        std::vector<Candidate> oldest;
        for (size_t i = 0; i < g.images.size(); i++)
        {
            const Image& img = g.images[i];
            if (!img.image || img.borrowed || img.pinned) continue;
            // Never evict textures bound recently (visible / nearby objects, ground, barriers).
            if (g.frame - img.lastBound < 120u) continue;
            if (!Idle(img, highFootprint)) continue;
            const bool isLargeWorldOrGround = (img.width >= 256u && img.height >= 256u);
            const uint32_t tier = isLargeWorldOrGround ? 1u : 0u;
            oldest.push_back({ tier, img.lastBound, uint64_t(i + 1) });
        }
        if (oldest.empty()) return;
        std::sort(oldest.begin(), oldest.end());
        const uint64_t target = highFootprint
                                    ? std::min<uint64_t>((g.budget * 3) / 4, (g.liveBytes * 4) / 5)
                                    : (g.budget / 4 * 3);
        uint64_t count = 0, bytes = 0;
        for (const Candidate& cand : oldest)
        {
            if (g.liveBytes <= target) break;
            bytes += g.images[size_t(cand.id - 1)].bytes;
            count++;
            Release(cand.id);
        }
        g.evicted += count;
        g.evictedBytes += bytes;
        if (count > 0 && g.evictionPasses++ < 16)
            LOGI("textures: over the %llu MB budget (highFootprint=%d); evicted %llu (%llu MB)",
                 (unsigned long long)(g.budget >> 20), int(highFootprint),
                 (unsigned long long)count, (unsigned long long)(bytes >> 20));
    }
}

void vk::textures::NewFrame()
{
    // The frame ending is the one after the late reads of the frame before:
    // bound in it, or not.
    size_t kept = 0;
    for (const State::LateRead& read : g.lateReads)
    {
        if (read.frame == g.frame) { g.lateReads[kept++] = read; continue; }
        const Image* image = Find(read.id);
        if (image && image->lastBound > read.frame) { g.lateReadsBoundAgain++; continue; }
        g.lateReadsOnLastUse++;
        if (image && (g.lateReadsOnLastUse <= 24 || FlashHunt()))
            LOGW("textures:   re-read on its last use, %ux%u fmt %u at %08X, frame %llu: its"
                 " memory changed after its draws were parsed, and it is not bound again",
                 image->width, image->height, image->xenosFormat, image->address,
                 (unsigned long long)read.frame);
    }
    g.lateReads.resize(kept);
    g.frame++;
    if (!g.device) return;
    if (g_texQualityDirty.exchange(false, std::memory_order_acq_rel))
    {
        for (const auto& [key, idx] : g.samplerIndex)
        {
            VkSampler s = SamplerFor(key);
            if (s && idx > 0 && idx <= g.samplerList.size())
                g.samplerList[idx - 1] = s;
        }
        for (Image& img : g.images)
            if (img.image && !img.borrowed && (img.fetchWords[0] | img.fetchWords[1] | img.fetchWords[2] | img.fetchWords[3]))
            {
                gpu::TextureFetch tf;
                std::memcpy(tf.d, img.fetchWords, sizeof tf.d);
                if (VkSampler s = SamplerFor(SamplerKey(tf, img.minLevel)))
                    img.sampler = s;
            }
        RetireSets();
    }
    // Every half minute, what the cache holds and how much of it is in use.
    if constexpr (diag::kOn)
        if (g.frame % 1800 == 0)
        {
            uint64_t held = 0, recent = 0, recentBytes = 0;
            for (const Image& image : g.images)
            {
                if (!image.image || image.borrowed) continue;
                held++;
                if (g.frame - image.lastBound < kUnusedFrames) { recent++; recentBytes += image.bytes; }
            }
            const vk::imagememory::Totals memory = vk::imagememory::Held();
            LOGI("textures: %llu held (%llu MB), %llu of them bound in the last 600 frames (%llu MB);"
                 " %llu blocks of memory (%llu MB), %zu descriptor sets",
                 (unsigned long long)held, (unsigned long long)(g.liveBytes >> 20),
                 (unsigned long long)recent, (unsigned long long)(recentBytes >> 20),
                 (unsigned long long)memory.blocks, (unsigned long long)(memory.blockBytes >> 20),
                 g.sets.size());
        }
    ReclaimRetiredSets();
    if (g.frame % kSweepFrames == 0)
    {
        SweepSets();
        const uint32_t footprintMB = QueryProcessFootprintMB();
        const uint32_t availMB = QueryAvailableMemoryMB();
        const uint32_t minSafeAvailMB = (g_totalProcessQuotaMB * 15u) / 100u;
        const bool highFootprint = (footprintMB >= g_safeProcessQuotaMB) ||
                                   (availMB > 0 && availMB <= minSafeAvailMB);
        if (g.liveBytes > g.budget || highFootprint) Evict(highFootprint);
    }
    SweepImages();
    DestroyDoomed();
}

void vk::textures::BeginUploads(uint32_t index)
{
    if (!g.device || index >= kUploadSlots) return;
    g.currentSlot = index;
    g.uploadEpoch++;
    UploadSlot& slot = g.uploadSlots[index];
    // The GPU is done with everything the slot held.
    for (StagingBuffer& extra : slot.overflow) FreeStaging(extra);
    const bool overflowed = !slot.overflow.empty();
    slot.overflow.clear();
    if (overflowed || !slot.staging.buffer)
    {
        const VkDeviceSize size =
            std::clamp<VkDeviceSize>(std::max(slot.wanted, slot.staging.size * 2),
                                     kStagingLeast, kStagingMost);
        if (size != slot.staging.size)
        {
            FreeStaging(slot.staging);
            if (!MakeStaging(slot.staging, size)) slot.staging = StagingBuffer{};
        }
    }
    vkResetCommandPool(g.device, slot.pool, 0);
    slot.recording = false;
    slot.segment = 0;
    slot.used = slot.wanted = 0;
    g.open = &slot;
}

namespace
{
    // MW2_MARK_EMPTY=1: paint every world texture uploaded from a block with
    // nothing in it flat magenta, so what the counter counts can be seen. A
    // magenta flash is one the log explains; a black one is something else.
    bool MarkEmpty()
    {
        static const bool on = diag::Flag("MW2_MARK_EMPTY");
        return on;
    }

    uint64_t MagentaId()
    {
        if (g.magenta) return g.magenta;
        gpu::TextureData flat;
        flat.ok = true;
        flat.width = flat.height = 4;
        flat.blocksWide = flat.blocksHigh = 4;
        flat.bytesPerBlock = 4;
        flat.expanded = true;
        flat.bytes.resize(4 * 4 * 4);
        for (size_t at = 0; at + 4 <= flat.bytes.size(); at += 4)
        {
            flat.bytes[at + 0] = 0xFF;   // R
            flat.bytes[at + 1] = 0x00;   // G
            flat.bytes[at + 2] = 0xFF;   // B
            flat.bytes[at + 3] = 0xFF;   // A
        }
        const char* error = nullptr;
        // 0x688 is the identity swizzle, XYZW; 0 would read (R,R,R,R) -- white.
        g.magenta = UploadOne(flat, 6 /* 8_8_8_8 */, 0, 0x688, false, &error);
        if (Image* marker = Find(g.magenta)) marker->pinned = true;
        if (g.magenta == vk::textures::kNone)
            LOGW("textures: could not make the magenta marker: %s", error ? error : "?");
        return g.magenta;
    }
}

namespace
{
    // The fetch constant less what only the sampler reads: the clamps, the
    // filters and the anisotropy, and the border colour. Everything else says
    // which bytes the texture is or how the view shows them.
    std::array<uint32_t, 6> ContentOf(const gpu::TextureFetch& fetch)
    {
        std::array<uint32_t, 6> words{};
        for (uint32_t i = 0; i < 6; i++) words[i] = fetch.d[i];
        words[0] &= ~(0x1FFu << 10);   // ClampX, ClampY, ClampZ
        words[3] &= ~(0x1FFu << 19);   // MagFilter, MinFilter, MipFilter, Anisotropy
        words[5] &= ~0x3u;             // BorderColour
        return words;
    }
}

uint64_t vk::textures::Upload(const gpu::TextureFetch& fetch, const char** error)
{
    if (!g.device && !Initialise()) { if (error) *error = "no device"; return kNone; }

    std::array<uint32_t, 6> key{};
    for (uint32_t i = 0; i < 6; i++) key[i] = fetch.d[i];
    auto found = g.byFetch.find(key);
    if (found != g.byFetch.end())
    {
        RefreshIfChanged(found->second & kImageBits);
        if (Image* image = Find(found->second))
        {
            image->lastBound = g.frame;
            image->boundFrame = g.frame;
            image->boundSegment = g.segment;
        }
        return found->second;
    }

    // The same texture under another sampler state: the image is held already.
    const std::array<uint32_t, 6> content = ContentOf(fetch);
    if (auto held = g.byContent.find(content); held != g.byContent.end())
    {
        Image& image = g.images[size_t(held->second - 1)];
        const uint32_t sampler = SamplerIndexFor(SamplerKey(fetch, image.minLevel));
        if (!sampler) { Fail("no sampler", error); return kNone; }
        image.names.push_back(key);
        g.shared++;
        RefreshIfChanged(held->second);
        image.lastBound = g.frame;
        image.boundFrame = g.frame;
        image.boundSegment = g.segment;
        return g.byFetch[key] = held->second | (uint64_t(sampler) << kSamplerShift);
    }

    stutters::Timed timed(stutters::kNewTextures);
    // The base and the mip chain are two ranges with an address each.
    const gpu::TextureExtents extents = gpu::ExtentsOf(fetch);
    const uint8_t* base = HostAddress(extents.baseAddress);
    const uint8_t* mips = HostAddress(extents.mipAddress);
    // Watched before it is read, so a write after the read shows.
    const uint64_t watchStamp = TrackSource(extents.baseAddress, base ? extents.baseBytes : 0,
                                            extents.mipAddress, mips ? extents.mipBytes : 0);
    const auto readT0 = std::chrono::steady_clock::now();
    gpu::TextureData data = gpu::ReadTexture(fetch, base, mips);
    const uint64_t readUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - readT0).count());
    if (!data.ok)
    {
        LOGW("[diag] tex-fail: decode failed for %ux%u fmt=%u (%s) base=%08X mip=%08X: %s",
             fetch.Width(), fetch.Height(), fetch.Format(),
             gpu::TextureFormatName(fetch.Format()) ? gpu::TextureFormatName(fetch.Format()) : "?",
             extents.baseAddress, extents.mipAddress, data.error ? data.error : "unreadable");
        bf3::ftrace::NoteTexFail("DECODE", extents.baseAddress, extents.mipAddress,
                                 fetch.Width(), fetch.Height(), fetch.Format(),
                                 fetch.d, data.error ? data.error : "unreadable");
        Fail(data.error ? data.error : "unreadable", error);
        g.byFetch[key] = kNone;
        return kNone;
    }

    // Only the ranges actually read are watched.
    const size_t baseBytes = base ? extents.baseBytes : 0;
    const size_t mipBytes = mips && data.levels.size() > 1 ? extents.mipBytes : 0;
    const auto stageT0 = std::chrono::steady_clock::now();
    const uint64_t id =
        UploadOne(data, fetch.Format(), SamplerKey(fetch, data.minLevel), fetch.Swizzle(),
                  fetch.Dimension() == gpu::TextureDimension::D1, error,
                  SignSource(extents.baseAddress, baseBytes, extents.mipAddress, mipBytes),
                  baseBytes, fetch.Linearises());
    const uint64_t stageUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - stageT0).count());
    if (id != kNone)
    {
        bf3::ftrace::NoteTexUpload(extents.baseAddress, fetch.Width(), fetch.Height(),
                                   fetch.Format(), uint32_t(data.bytes.size()), readUs, stageUs);
    }
    if (id == kNone)
    {
        LOGW("[diag] tex-fail: Vulkan upload failed for %ux%u fmt=%u base=%08X (%zuKB): %s",
             fetch.Width(), fetch.Height(), fetch.Format(), extents.baseAddress,
             baseBytes >> 10, g.lastError.c_str());
        bf3::ftrace::NoteTexFail("VULKAN_UPLOAD", extents.baseAddress, extents.mipAddress,
                                 fetch.Width(), fetch.Height(), fetch.Format(),
                                 fetch.d, g.lastError.c_str());
    }
    uint64_t named = id;
    if (Image* uploaded = Find(id))
    {
        uploaded->minLevel = data.minLevel;
        uploaded->content = content;
        uploaded->names.push_back(key);
        g.byContent[content] = id;
        named |= uint64_t(SamplerIndexFor(SamplerKey(fetch, data.minLevel))) << kSamplerShift;
        uploaded->address = baseBytes ? extents.baseAddress : 0;
        uploaded->mipAddress = mipBytes ? extents.mipAddress : 0;
        uploaded->mipBytes = mipBytes;
        uploaded->xenosFormat = fetch.Format();
        uploaded->watchStamp = watchStamp;
        std::memcpy(uploaded->fetchWords, fetch.d, sizeof uploaded->fetchWords);
        if (baseBytes >= 131072u && !uploaded->volume && uploaded->layers == 1 &&
            !data.placeholderFilled && !data.usingLowMipFallback)
            gpu::SeedDirtyTexture2D(fetch, base, mips, uploaded->tileGroupSigs);
        if ((fetch.Format() == 38 || fetch.Format() == 37 || fetch.Format() == 36 ||
             (fetch.Format() == 32 && uploaded->height <= 64) ||
             (fetch.Format() == 6 && uploaded->width <= 64 && uploaded->height <= 64) ||
             (!mipBytes && uploaded->width >= 512 && uploaded->height >= 512 &&
              (fetch.Format() == 24 || fetch.Format() == 20 || fetch.Format() == 18 || fetch.Format() == 2))) ||
            WasPhysRangeWritten(uploaded->address, baseBytes) ||
            WasPhysRangeWritten(uploaded->mipAddress, mipBytes))
        {
            uploaded->rewritten = true;
            uploaded->signPeriod = 1;
        }
        NoteEmptiness(*uploaded, data);
    }
    // A failure is cached too: the same six dwords fail the same way, and a
    // texture bound every frame would otherwise fail thousands of times.
    g.byFetch[key] = named;
    return named;
}

namespace
{
    void RefreshRewritten(bool finalSegmentEnd)
    {
        std::vector<uint64_t> again;
        again.swap(g.rewrittenThisSegment);
        for (const uint64_t id : again)
        {
            Image* image = Find(id);
            if (!image || !image->image || image->borrowed ||
                (!image->sourceBytes && !image->mipBytes))
                continue;
            // Mid-frame PM4_EVENT_WRITE_SHD calls BeforeCompletion() ~13 times per frame
            // without closing the Vulkan segment (MW2_STRICT_SEGMENTS=0). Skip re-hashing
            // textures already verified this frame unless MemoryWritten explicitly marked
            // them dirty, while keeping them queued for the true EndSegment/EndSubmission pass.
            if (!finalSegmentEnd &&
                image->completionCheckedFrame == g.frame &&
                image->checkedFrame != ~uint64_t(0))
            {
                if (g.rewrittenThisSegment.size() < 256)
                    g.rewrittenThisSegment.push_back(id);
                continue;
            }
            image->queuedSegment = ~0ull;
            image->completionCheckedFrame = g.frame;
            const bool isDynamicFloatTable =
                ((image->xenosFormat == 38 || image->xenosFormat == 37 ||
                  image->xenosFormat == 36 || image->xenosFormat == 32) && image->height <= 64) ||
                (image->xenosFormat == 6 && image->width <= 64 && image->height <= 64);
            if (!isDynamicFloatTable && Unchanged(*image)) { g.unchangedByWatch++; continue; }
            g.rereadRewritten++;

            if (!image->tileGroupSigs.empty())
            {
                gpu::TextureFetch tf;
                std::memcpy(tf.d, image->fetchWords, sizeof tf.d);
                const uint8_t* basePtr = HostAddress(image->address);
                const uint8_t* mipPtr  = HostAddress(image->mipAddress);
                const bool useSubRange = image->dirtySubRangeOnly && !image->mipBytes;
                const size_t scanFrom = useSubRange ? image->dirtyFromByte : 0u;
                const size_t scanTo   = useSubRange ? image->dirtyToByte : ~size_t(0);
                image->dirtySubRangeOnly = false;
                image->dirtyFromByte = ~size_t(0);
                image->dirtyToByte = 0u;
                std::vector<gpu::DirtyTilePatch> patches;
                std::vector<uint8_t> patchBytes;
                bool anyChanged = false;
                if (gpu::UpdateDirtyTexture2D(tf, basePtr, mipPtr, image->tileGroupSigs,
                                              patches, patchBytes, anyChanged, scanFrom, scanTo))
                {
                    image->watchStamp = TrackImage(*image);
                    if (!anyChanged) continue;
                    if (!StagePatchesInto(*image, patches, patchBytes, nullptr)) continue;
                    if (image->sourceBytes >= 524288u)
                        image->fromAnEmptyBlock = false;
                    bf3::ftrace::NoteTerrainAtlasPatch(image->address, image->width, image->height,
                                                       image->xenosFormat, uint32_t(patches.size()),
                                                       0u, uint32_t(patchBytes.size()), true);
                    bf3::ftrace::NoteTexRestage(image->address, image->width, image->height,
                                                image->xenosFormat, uint32_t(patchBytes.size()),
                                                false, 0ull, true, true);
                    if constexpr (diag::kOn) g.lateRestages.push_back(id);
                    g.lateReads.push_back({ id, g.frame });
                    g.changedAfterFirstBind++;
                    continue;
                }
            }

            image->watchStamp = TrackImage(*image);
            const uint64_t now = SignImage(*image, true);
            if (now == image->signature) continue;
            // If this texture was already populated at full mip resolution when bound earlier
            // in the frame (not a placeholder or low-mip fallback), do NOT retroactively
            // overwrite its in-flight VkImage in-place at segment/frame end (which clobbers
            // earlier draws when the guest CPU frees or reuses a memory block after a mid-frame
            // fence). Instead, mark it dirty so the next draw that binds it refreshes and
            // rotates to a new VkImage via RefreshIfChanged.
            if (!image->fromAnEmptyBlock && image->minLevel == 0)
            {
                image->checkedFrame = ~uint64_t(0);
                image->signPeriod = 1;
                image->rewritten = true;
                continue;
            }
            const gpu::TextureData data = ReadAgain(*image);
            if (isDynamicFloatTable && image->staged > 0 && !image->fromAnEmptyBlock &&
                data.ok && !data.bytes.empty() && EmptyPercent(data.bytes.data(), data.bytes.size()) == 100)
            {
                image->signature = now;
                continue;
            }
            if (data.placeholderFilled ||
                (image->minLevel > 0 && data.usingLowMipFallback && data.minLevel >= image->minLevel))
            {
                image->signature = now;
                continue;
            }
            if (!Restage(*image, data, false)) continue;
            if (image->sourceBytes >= 131072u && !image->volume && image->layers == 1 &&
                !data.placeholderFilled && !data.usingLowMipFallback)
            {
                gpu::TextureFetch tf;
                std::memcpy(tf.d, image->fetchWords, sizeof tf.d);
                gpu::SeedDirtyTexture2D(tf, HostAddress(image->address),
                                        HostAddress(image->mipAddress), image->tileGroupSigs);
            }
            else if (data.placeholderFilled || data.usingLowMipFallback)
            {
                image->tileGroupSigs.clear();
            }
            bf3::ftrace::NoteTexRestage(image->address, image->width, image->height,
                                        image->xenosFormat, uint32_t(image->bytes),
                                        false, 0ull, true, true);
            UpdateImageMinLevelSampler(*image, data.minLevel);
            image->signature = now;
            NoteEmptiness(*image, data);
            if constexpr (diag::kOn) g.lateRestages.push_back(id);
            g.lateReads.push_back({ id, g.frame });
            g.changedAfterFirstBind++;
        }
    }

    void RefreshEmpty()
    {
        std::vector<uint64_t> again;
        again.swap(g.emptyThisSegment);
        for (const uint64_t id : again)
        {
            Image* image = Find(id);
            if (!image || !image->image || image->borrowed || !image->fromAnEmptyBlock) continue;
            image->watchStamp = TrackImage(*image);
            const gpu::TextureData data = ReadAgain(*image);
            const uint8_t emptyPct = (data.ok && !data.placeholderFilled)
                                         ? EmptyPercent(data.bytes.data(), data.bytes.size())
                                         : 100;
            const uint64_t newSig = data.ok ? SignImage(*image) : image->signature;
            const bool improvedFromLowMip =
                (image->minLevel == 0) ||
                (!data.usingLowMipFallback || data.minLevel < image->minLevel);
            if (data.ok && !data.placeholderFilled && improvedFromLowMip &&
                (emptyPct < 100 || newSig != image->signature))
            {
                if (!Restage(*image, data, false)) continue;
                if (image->sourceBytes >= 131072u && !image->volume && image->layers == 1 &&
                    !data.placeholderFilled && !data.usingLowMipFallback)
                {
                    gpu::TextureFetch tf;
                    std::memcpy(tf.d, image->fetchWords, sizeof tf.d);
                    gpu::SeedDirtyTexture2D(tf, HostAddress(image->address),
                                            HostAddress(image->mipAddress), image->tileGroupSigs);
                }
                else if (data.placeholderFilled || data.usingLowMipFallback)
                {
                    image->tileGroupSigs.clear();
                }
                UpdateImageMinLevelSampler(*image, data.minLevel);
                if constexpr (diag::kOn) g.lateRestages.push_back(id);
                image->signature = newSig;
                NoteEmptiness(*image, data);
                image->rewritten = true;
                image->signPeriod = 1;
                g.refilledBeforeSubmit++;
                bf3::ftrace::NoteTexEmptyEvent(image->address, image->width, image->height,
                                               image->xenosFormat, true);
                continue;
            }
            // Reaches the screen with nothing in it. tools/flash_hunt.sh matches
            // these lines with the flashes somebody saw.
            g.stillEmptyAtSubmit++;
            bf3::ftrace::NoteTexEmptyEvent(image->address, image->width, image->height,
                                           image->xenosFormat, false);
            if (g.stillEmptyAtSubmit <= 24 || FlashHunt())
            {
                char moves[1024];
                imagepool::DescribeMovesAround(image->address, uint32_t(image->sourceBytes), 16,
                                               moves, sizeof moves);
                LOGI("textures:   still empty at submit, %ux%u fmt %u at %08X (%uKB), frame %llu:"
                     " %s", image->width, image->height, image->xenosFormat, image->address,
                     uint32_t(image->sourceBytes / 1024), (unsigned long long)g.frame, moves);
            }
        }
    }
}

uint32_t vk::textures::Version(uint64_t id)
{
    const Image* image = Find(id);
    return image && !image->borrowed ? image->staged : 0;
}

void vk::textures::TakeLateRestages(std::vector<uint64_t>& ids)
{
    ids.swap(g.lateRestages);
    g.lateRestages.clear();
}

bool vk::textures::BoundInThisSegment(uint32_t physical, uint32_t size)
{
    if (!HasCachedImagePageOverlap(physical, size)) return false;
    auto overlaps = [&](uint32_t address, size_t bytes) {
        return bytes && address < physical + size && address + bytes > physical;
    };
    for (const Image& image : g.images)
        if (image.image && !image.borrowed &&
            image.boundFrame == g.frame && image.boundSegment == g.segment &&
            (overlaps(image.address, image.sourceBytes) ||
             overlaps(image.mipAddress, image.mipBytes)))
            return true;
    return false;
}

void vk::textures::BeforeCompletion()
{
    if (!g.device) return;
    if (g.rewrittenThisSegment.empty() && g.emptyThisSegment.empty()) return;
    stutters::Timed timed(stutters::kRefreshedTextures);
    RefreshRewritten(false);
    RefreshEmpty();
}

void vk::textures::SetTextureQuality(int level)
{
    const int clamped = std::clamp(level, 0, 2);
    const int prev = g_texQualityLevel.exchange(clamped, std::memory_order_acq_rel);
    if (prev != clamped)
        g_texQualityDirty.store(true, std::memory_order_release);
}

int vk::textures::GetTextureQuality()
{
    return g_texQualityLevel.load(std::memory_order_relaxed);
}

void* vk::textures::EndSegment()
{
    const bool last = g.endingSubmission;
    {
        stutters::Timed timed(stutters::kRefreshedTextures);
        RefreshRewritten(true);
        RefreshEmpty();
    }
    g.segment++;
    g.segmentsEnded++;
    UploadSlot* slot = g.open;
    if (last) g.open = nullptr;
    // A segment that uploaded nothing leaves its buffer to the next.
    if (!slot || !slot->recording) return nullptr;
    slot->recording = false;
    const VkCommandBuffer uploads = slot->commands[slot->segment++];
    g.segmentsWithUploads++;
    if (vkEndCommandBuffer(uploads) != VK_SUCCESS) return nullptr;
    return uploads;
}

void* vk::textures::EndSubmission()
{
    g.endingSubmission = true;
    void* uploads = EndSegment();
    g.endingSubmission = false;
    return uploads;
}

uint64_t vk::textures::NoteDrawnInWorld(uint64_t id)
{
    Image* image = Find(id);
    if (!image || !image->fromAnEmptyBlock) return id;
    if (!image->countedDrawn)
    {
        image->countedDrawn = true;
        g.emptyDrawnInWorld++;
    }
    // Only while the texture is young. Some world textures are legitimately
    // empty -- a mask, an unused lighting slot -- and are bound every frame
    // forever, which would paint the screen and hide what is being looked for.
    constexpr uint64_t kMarkFor = 60;
    const bool young = image->emptySince && g.frame - image->emptySince < kMarkFor;
    if (!MarkEmpty() || !young) return id;
    const uint64_t magenta = MagentaId();
    if (magenta == kNone) return id;
    g.markedEmpty++;
    return magenta;
}

uint64_t vk::textures::UploadData(const gpu::TextureData& data, uint32_t xenosFormat,
                                  const char** error)
{
    if (!g.device && !Initialise()) { if (error) *error = "no device"; return kNone; }
    return UploadOne(data, xenosFormat, 0, 0x688, false, error);
}

uint64_t vk::textures::Adopt(uint64_t key, void* view, const gpu::TextureFetch& fetch)
{
    if (!g.device && !Initialise()) return kNone;
    // A resolve's copy is one level, whatever the fetch constant says.
    const uint32_t sampler = SamplerIndexFor(SamplerKey(fetch, 0));
    if (!sampler || !view) return kNone;

    auto found = g.adopted.find(key);
    const uint64_t id = found != g.adopted.end() ? found->second : NewSlot();
    if (found == g.adopted.end()) g.adopted[key] = id;
    Image& image = g.images[size_t(id - 1)];
    // The sets cache is keyed on ids, so an id whose view changed updates only
    // the descriptor sets referencing this id rather than wiping the whole cache.
    if (image.view != static_cast<VkImageView>(view) && image.view) MarkSetsDirtyForImage(id);
    image.borrowed = true;
    image.view = static_cast<VkImageView>(view);
    image.layers = (fetch.Dimension() == gpu::TextureDimension::Cube) ? 6u : 1u;
    image.volume = (fetch.Dimension() == gpu::TextureDimension::D3);
    return id | (uint64_t(sampler) << kSamplerShift);
}

void vk::textures::ForgetSets() { RetireSets(); }

void vk::textures::ForgetBorrowedViews()
{
    if (!g.device) return;
    if (!g.adopted.empty())
    {
        for (const auto& [key, id] : g.adopted)
        {
            if (id && id <= g.images.size())
            {
                g.images[size_t(id - 1)] = Image{};
                g.freeIds.push_back(id);
            }
        }
        g.adopted.clear();
    }
    RetireSets();
}

void vk::textures::PurgeForLevelTransition()
{
    if (!g.device) return;
    const uint64_t beforeMB = g.liveBytes >> 20;
    uint32_t purgedCount = 0;

    // Called only after vkDeviceWaitIdle: release previous mission textures while
    // retaining all pre-allocated 64 MB MTLHeap blocks for zero-alloc reuse in the next mission.
    for (size_t i = 0; i < g.images.size(); i++)
    {
        const Image& img = g.images[i];
        if (!img.image || img.borrowed || img.pinned) continue;
        if (g.frame > img.lastBound + 2u)
        {
            Release(uint64_t(i + 1));
            purgedCount++;
        }
    }
    while (!g.doomed.empty())
    {
        DestroyImage(g.doomed.front());
        g.doomed.pop_front();
    }
    ClearRecycledImages();
    for (const State::RetiredSet& entry : g.retiredSets)
        FreeRetiredSet(entry);
    g.retiredSets.clear();

    std::memset(s_cachedImagePages, 0, sizeof s_cachedImagePages);
    for (const Image& img : g.images)
    {
        if (!img.image || img.borrowed) continue;
        MarkCachedImagePages(img.address, img.sourceBytes);
        MarkCachedImagePages(img.mipAddress, img.mipBytes);
    }

    const uint32_t availMB = QueryAvailableMemoryMB();
    if (g.fallback.image && availMB >= 1100u)
    {
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(g.device, g.fallback.image, &req);
        const uint32_t devType = vk::util::FindMemory(g.memory, req.memoryTypeBits,
                                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        const uint32_t wantBlocks = (availMB >= 2200u) ? 12u : 8u;
        vk::imagememory::Prewarm(g.device, devType, wantBlocks);
    }
    const vk::imagememory::Totals held = vk::imagememory::Held();
    LOGI("[diag] tex-transition-purge: freed %u textures (%llu MB -> %llu MB), prewarmed %llu MTLHeap blocks (%llu MB), avail=%u MB",
         purgedCount, (unsigned long long)beforeMB, (unsigned long long)(g.liveBytes >> 20),
         (unsigned long long)held.blocks, (unsigned long long)(held.blockBytes >> 20), availMB);
}

namespace
{
    bool AllocateRawDescriptorSet(VkDescriptorSetLayout layout, VkDescriptorSet& set, uint32_t& outPool)
    {
        VkDescriptorSetAllocateInfo allocate{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &layout;
        set = VK_NULL_HANDLE;
        VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
        const uint32_t pools = uint32_t(g.descriptors.size());
        for (uint32_t n = 0; n < pools && r != VK_SUCCESS; n++)
        {
            const uint32_t pool = (g.allocPool + n) % pools;
            allocate.descriptorPool = g.descriptors[pool];
            r = vkAllocateDescriptorSets(g.device, &allocate, &set);
            if (r == VK_SUCCESS) g.allocPool = pool;
            else if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) break;
        }
        bool addedPool = false;
        if (r == VK_ERROR_OUT_OF_POOL_MEMORY || r == VK_ERROR_FRAGMENTED_POOL)
        {
            if (!AddDescriptorPool()) { Fail("no descriptor pool", nullptr); return false; }
            addedPool = true;
            g.allocPool = uint32_t(g.descriptors.size()) - 1;
            allocate.descriptorPool = g.descriptors.back();
            r = vkAllocateDescriptorSets(g.device, &allocate, &set);
        }
        if (r != VK_SUCCESS)
        {
            Fail(Explain(r), nullptr);
            return false;
        }
        outPool = g.allocPool;
        bf3::ftrace::NoteDescriptorEvent(true, addedPool, 0);
        g.descriptorSets++;
        return true;
    }

    void WriteFullDescriptorSet(VkDescriptorSet set, const uint64_t ids[vk::textures::kSlots],
                                const uint8_t* kinds)
    {
        VkDescriptorImageInfo images[vk::textures::kSlots]{};
        VkWriteDescriptorSet writes[vk::textures::kSlots]{};
        for (uint32_t i = 0; i < vk::textures::kSlots; i++)
        {
            const uint8_t want = kinds ? kinds[i] : 0;
            const Image* image = Find(ids[i]);
            if (image && !image->view) image = nullptr;   // released
            if (image && KindOf(*image) != want) { image = nullptr; g.kindMismatches++; }
            if (!image) image = &FallbackOf(want);
            images[i].imageView = image->view;
            images[i].sampler = SamplerOf(ids[i], *image);
            images[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &images[i];
        }
        vkUpdateDescriptorSets(g.device, vk::textures::kSlots, writes, 0, nullptr);
    }
}

void* vk::textures::DescriptorSet(const uint64_t ids[kSlots], const uint8_t* kinds)
{
    if (!g.device) return nullptr;

    // The declared kind is part of the key: the same textures bound for a
    // program that reads a slot as a volume need a different set.
    std::array<uint64_t, kSlots> key{};
    for (uint32_t i = 0; i < kSlots; i++)
        key[i] = ids[i] | (uint64_t(kinds ? kinds[i] : 0) << 62);
    const uint32_t sl = g.currentSlot % kUploadSlots;
    if (g.lastSet && key == g.lastSetKey)
    {
        if (!g.lastSet->multiSlot)
        {
            g.lastSet->lastUsed = g.frame;
            g.lastSet->slotBoundEpoch[0] = g.uploadEpoch;
            return g.lastSet->sets[0];
        }
        if (g.lastSet->sets[sl] && g.lastSet->slotSig[sl] == g.lastSet->dirtyGen)
        {
            g.lastSet->lastUsed = g.frame;
            g.lastSet->slotBoundEpoch[sl] = g.uploadEpoch;
            return g.lastSet->sets[sl];
        }
    }

    VkDescriptorSetLayout layout =
        static_cast<VkDescriptorSetLayout>(vk::pipeline::SetLayout(1));
    if (!layout) return nullptr;

    auto found = g.sets.find(key);
    if (found != g.sets.end())
    {
        State::Set& entry = found->second;
        entry.lastUsed = g.frame;
        if (!entry.multiSlot)
        {
            entry.slotBoundEpoch[0] = g.uploadEpoch;
            g.lastSetKey = key;
            g.lastSet = &entry;
            return entry.sets[0];
        }
        if (entry.sets[sl] && entry.slotSig[sl] == entry.dirtyGen)
        {
            entry.slotBoundEpoch[sl] = g.uploadEpoch;
            g.lastSetKey = key;
            g.lastSet = &entry;
            return entry.sets[sl];
        }
        // Only retire if an earlier draw in the SAME open submission already bound sets[sl].
        if (entry.sets[sl] && entry.slotBoundEpoch[sl] == g.uploadEpoch)
        {
            g.retiredSets.push_back({ entry.sets[sl], entry.pools[sl], g.frame });
            entry.sets[sl] = VK_NULL_HANDLE;
        }
        if (!entry.sets[sl] && !AllocateRawDescriptorSet(layout, entry.sets[sl], entry.pools[sl]))
            return nullptr;
        WriteFullDescriptorSet(entry.sets[sl], ids, kinds);
        entry.slotSig[sl] = entry.dirtyGen;
        entry.slotBoundEpoch[sl] = g.uploadEpoch;
        g.lastSetKey = key;
        g.lastSet = &entry;
        return entry.sets[sl];
    }

    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t pool = 0;
    if (!AllocateRawDescriptorSet(layout, set, pool)) return nullptr;
    WriteFullDescriptorSet(set, ids, kinds);

    State::Set created{};
    created.sets[0] = set;
    created.pools[0] = pool;
    created.slotSig[0] = 1;
    created.slotBoundEpoch[0] = g.uploadEpoch;
    created.dirtyGen = 1;
    created.multiSlot = false;
    created.lastUsed = g.frame;
    auto [it, _] = g.sets.emplace(key, created);
    IndexSetByImages(key);
    g.lastSetKey = key;
    g.lastSet = &it->second;
    return set;
}

bool vk::textures::Readback(uint64_t id, std::vector<uint8_t>& bytes, const char** error)
{
    Image* image = Find(id);
    if (!image) return Fail("no such texture", error);
    // An adopted entry only borrows a view; there is no image here to copy from.
    if (!image->image) return Fail("the texture is borrowed", error);

    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (!MakeBuffer(image->bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                    buffer, memory))
        return Fail("no readback buffer", error);

    bool ok = false;
    if (VkCommandBuffer cmd = BeginCommands())
    {
        vk::util::Barrier(cmd, image->image, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT);
        const std::vector<VkBufferImageCopy> regions = Regions(*image, 0);
        vkCmdCopyImageToBuffer(cmd, image->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               buffer, uint32_t(regions.size()), regions.data());
        vk::util::Barrier(cmd, image->image, VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                          VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        ok = EndCommands();
    }

    if (ok)
    {
        void* mapped = nullptr;
        ok = vkMapMemory(g.device, memory, 0, image->bytes, 0, &mapped) == VK_SUCCESS;
        if (ok)
        {
            bytes.resize(size_t(image->bytes));
            std::memcpy(bytes.data(), mapped, bytes.size());
            vkUnmapMemory(g.device, memory);
        }
    }
    vkDestroyBuffer(g.device, buffer, nullptr);
    vkFreeMemory(g.device, memory, nullptr);
    if (!ok) return Fail("readback failed", error);
    return true;
}

void vk::textures::ReadStats(uint32_t& uploads, uint32_t& descriptorSets, uint64_t& refreshed)
{
    uploads = g.uploads;
    descriptorSets = g.descriptorSets;
    refreshed = g.refreshed;
}

void vk::textures::ReadExtendedStats(uint32_t& liveMB, uint32_t& budgetMB, uint32_t& failures,
                                     uint32_t& evicted, uint32_t& fallbacks, uint32_t& processFootprintMB)
{
    liveMB = uint32_t(g.liveBytes >> 20);
    budgetMB = uint32_t(g.budget >> 20);
    failures = g.failures;
    evicted = uint32_t(g.evicted);
    fallbacks = g.placeholderFallbacks;
    processFootprintMB = QueryProcessFootprintMB();
}

void vk::textures::Report()
{
    if constexpr (!diag::kOn) return;
    if (!g.uploads && !g.failures) return;
    LOGI("textures: %u uploaded (%llu KB), %u failed, %u descriptor sets, %llu bound as"
         " a fallback because the shader declares another kind",
         g.uploads, (unsigned long long)(g.uploadedBytes / 1024), g.failures,
         g.descriptorSets, (unsigned long long)g.kindMismatches);
    for (const auto& [reason, count] : g.failureReasons)
        LOGI("textures:   %6u  %s", count, reason.c_str());
    if (g.linearisedRefused)
        LOGI("textures: %llu asked to be linearised in a format with no sRGB form",
             (unsigned long long)g.linearisedRefused);
    if (g.uploadsBatched || g.uploadsAlone)
        LOGI("textures: %llu uploads went ahead of the submission that needed them, %llu were"
             " submitted on their own; %llu overflowed their slot's staging",
             (unsigned long long)g.uploadsBatched, (unsigned long long)g.uploadsAlone,
             (unsigned long long)g.stagingOverflows);
    if (g.resigned)
        LOGI("textures: %llu signings (%.1f ms in all), %llu re-staged because the guest had"
             " rewritten them, %llu signed early because the image pool copied onto them",
             (unsigned long long)g.resigned, g.signNanos / 1e6, (unsigned long long)g.refreshed,
             (unsigned long long)g.invalidatedByWrites);
    if (g.unchangedByWatch)
        LOGI("textures: %llu checks answered by the write watch, nothing signed",
             (unsigned long long)g.unchangedByWatch);
    if (g.rereadRewritten)
        LOGI("textures: rewritten textures signed again at a segment's end %llu times; %llu had"
             " changed since the frame's first bind and were re-staged",
             (unsigned long long)g.rereadRewritten, (unsigned long long)g.changedAfterFirstBind);
    LOGI("textures: of those, %llu bound again the frame after, %llu on their last use (the"
         " title had freed them: a frame drawn with whatever replaced them)",
         (unsigned long long)g.lateReadsBoundAgain, (unsigned long long)g.lateReadsOnLastUse);
    LOGI("textures: %llu segments ended, %llu of them with uploads of their own",
         (unsigned long long)g.segmentsEnded, (unsigned long long)g.segmentsWithUploads);
    if (g.emptyDrawnInWorld || g.refilledBeforeSubmit || g.stillEmptyAtSubmit)
        LOGI("textures: %llu world textures drawn from a block that looked empty; read again"
             " at their segment's end, %llu were put right and %llu reached the screen empty",
             (unsigned long long)g.emptyDrawnInWorld, (unsigned long long)g.refilledBeforeSubmit,
             (unsigned long long)g.stillEmptyAtSubmit);
    LOGI("textures: %llu MB held at the end, against a budget of %llu MB; %llu evicted"
         " (%llu MB) in %llu passes", (unsigned long long)(g.liveBytes >> 20),
         (unsigned long long)(g.budget >> 20), (unsigned long long)g.evicted,
         (unsigned long long)(g.evictedBytes >> 20), (unsigned long long)g.evictionPasses);
    LOGI("textures: %llu released (%llu MB) once idle because their memory had been rewritten;"
         " %llu kept, a page of theirs written and their bytes not; %llu fetch constants were"
         " another sampler state of an image already held",
         (unsigned long long)g.stale, (unsigned long long)(g.staleBytes >> 20),
         (unsigned long long)g.staleNotReally, (unsigned long long)g.shared);
    if (g.markedEmpty)
        LOGI("textures: %llu binds painted magenta (MW2_MARK_EMPTY)",
             (unsigned long long)g.markedEmpty);
}

#endif  // MW2_HAVE_VULKAN
