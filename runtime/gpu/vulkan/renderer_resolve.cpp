// Resolves: EDRAM copied out to a texture the title reads back, or the
// finished frame copied out for the window.
#include "renderer_state.h"
#include "gpu_flight_recorder.h"
#include "../../diagnostics.h"
#include "display_table.h"
#include "presenter.h"
#include "spirv.h"
#include "texture_cache.h"
#include "texture_formats.h"
#include "../memory_watch.h"
#include "../texture.h"
#include "../../guest.h"
#include "../../kernel/physical.h"
#include "../../log.h"
#ifdef __APPLE__
#include <os/proc.h>
#endif

#include <algorithm>
#include <cstdio>
#include <deque>
#include <map>
#include <tuple>
#include <unordered_set>

#ifdef MW2_HAVE_VULKAN

namespace vk::renderer::detail
{
    struct ResolvePoolKey
    {
        uint32_t address = 0;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 0;
        uint32_t height = 0;
        bool depth = false;
        bool operator<(const ResolvePoolKey& o) const
        {
            return std::tie(address, format, width, height, depth) <
                   std::tie(o.address, o.format, o.width, o.height, o.depth);
        }
    };
    static std::map<ResolvePoolKey, ResolveRing> s_resolvePool;
    static std::map<ResolvePoolKey, uint64_t> s_resolvePoolSerial;
    static uint64_t s_resolveSerial = 0;
    static std::unordered_map<uint32_t, uint64_t> s_lastResolveOrder;

    uint64_t ResolveSerial() { return s_resolveSerial; }
    void BumpResolveSerial() { ++s_resolveSerial; }

    struct CpuResolvedCopy
    {
        uint64_t serial = 0;
        uint32_t width = 0, height = 0;
        bool swapRB = false;
        std::vector<uint8_t> pixels;
    };
    struct StagedCpuReadback
    {
        uint32_t addr = 0;
        uint64_t resolveSerial = 0;
        uint64_t submitSerial = 0;
        uint32_t width = 0, height = 0;
        uint32_t scaledW = 0, scaledH = 0;
        uint32_t pitchAligned = 32;
        VkFormat vkFmt = VK_FORMAT_UNDEFINED;
        VkDeviceSize offset = 0, bytes = 0;
        uint8_t endian = 0;
        bool swapRB = false;
        bool writeGuestRam = false;
        void (*deferredCallback)(const uint8_t* pixels, uint32_t width, uint32_t height,
                                 bool swapRB, void* ctx) = nullptr;
        void* deferredCtx = nullptr;
    };
    static std::map<uint32_t, CpuResolvedCopy> s_cpuResolvedCache;
    static std::unordered_set<uint32_t> s_cpuReadbackWanted;
    static std::deque<StagedCpuReadback> s_stagedCpuReadbacks;
    static VkDeviceSize s_cpuReadbackCursor = 0;
    static VkBuffer s_cpuReadbackBuf = VK_NULL_HANDLE;
    static VkDeviceMemory s_cpuReadbackMem = VK_NULL_HANDLE;
    static uint8_t* s_cpuReadbackMapped = nullptr;
    static constexpr VkDeviceSize kCpuReadbackCapacity = 32u * 1024u * 1024u;

    // Deferred terrain-tile compressions (DeferPendingResolvedRgba8) run on the ring
    // thread when their readback completes. Several completing together cost an iPhone
    // frame 7 ms and more (RESOLVE-READBACK-WAIT): past a per-frame budget the rest wait,
    // in order, with their pixels copied out of the readback buffer, for the next calls.
    struct PendingDeferredCb
    {
        void (*callback)(const uint8_t*, uint32_t, uint32_t, bool, void*) = nullptr;
        void* ctx = nullptr;
        std::vector<uint8_t> pixels;
        uint32_t width = 0, height = 0;
        bool swapRB = false;
    };
    static std::deque<PendingDeferredCb> s_pendingDeferredCbs;
    static constexpr double kDeferredCbBudgetMs = 3.0;    // per frame
    static constexpr size_t kDeferredCbMaxBacklog = 48;   // beyond it, run regardless
    static uint64_t s_deferredCbFrame = UINT64_MAX;
    static double s_deferredCbSpentMs = 0.0;
    static uint64_t s_deferredCbQueuedTotal = 0;

    struct ActiveResolveSurface
    {
        uint32_t bytes = 0;
        uint32_t pitchAligned = 0;
        uint32_t heightAligned = 0;
        uint32_t texelBytes = 0;
        uint32_t bppLog2 = 0;
        VkFormat vkFmt = VK_FORMAT_UNDEFINED;
        bool depth = false;
        uint64_t frame = UINT64_MAX;
    };
    static std::map<uint32_t, ActiveResolveSurface> s_activeSurfaces;

    static std::mutex s_physInvLock;
    static std::atomic<bool> s_hasPendingPhysInv{ false };
    static std::vector<std::pair<uint32_t, uint32_t>> s_pendingPhysInv;

    void FlushPhysicalInvalidations()
    {
        if (!s_hasPendingPhysInv.load(std::memory_order_relaxed)) return;
        std::vector<std::pair<uint32_t, uint32_t>> ranges;
        {
            std::lock_guard hold(s_physInvLock);
            if (s_pendingPhysInv.empty())
            {
                s_hasPendingPhysInv.store(false, std::memory_order_relaxed);
                return;
            }
            ranges.swap(s_pendingPhysInv);
            s_hasPendingPhysInv.store(false, std::memory_order_relaxed);
        }
        auto overlaps = [&](uint32_t base, uint32_t span) {
            if (!span) span = 4096u;
            const uint64_t end = uint64_t(base) + span;
            for (const auto& [rBase, rSize] : ranges)
            {
                const uint64_t rEnd = uint64_t(rBase) + rSize;
                if (uint64_t(base) < rEnd && end > uint64_t(rBase)) return true;
            }
            return false;
        };
        bool erasedResolved = false;
        uint32_t erasedCount = 0;
        for (auto it = g.resolvedTo.begin(); it != g.resolvedTo.end(); )
        {
            const Resolved& r = it->second.copies[it->second.newest];
            const uint32_t span = r.watchBytes ? r.watchBytes
                                               : std::max(4096u, r.width * r.height * std::max(1u, r.texelBytes));
            if (overlaps(it->first, span))
            {
                LOGI("[diag] event-inv: retired resolved target addr=%08X (%ux%u) writtenFrame=%llu curFrame=%llu",
                     it->first, r.width, r.height,
                     (unsigned long long)r.writtenFrame, (unsigned long long)g.frames);
                it = g.resolvedTo.erase(it);
                erasedResolved = true;
                erasedCount++;
            }
            else ++it;
        }
        if (erasedResolved) ++s_resolveSerial;
        for (auto it = s_activeSurfaces.begin(); it != s_activeSurfaces.end(); )
        {
            if (overlaps(it->first, it->second.bytes)) it = s_activeSurfaces.erase(it);
            else ++it;
        }
        for (auto it = s_resolvePoolSerial.begin(); it != s_resolvePoolSerial.end(); )
        {
            const uint32_t span = std::max(4096u, it->first.width * it->first.height * 4u);
            if (overlaps(it->first.address, span)) it = s_resolvePoolSerial.erase(it);
            else ++it;
        }
        for (auto it = s_lastResolveOrder.begin(); it != s_lastResolveOrder.end(); )
        {
            if (overlaps(it->first, 4096u)) it = s_lastResolveOrder.erase(it);
            else ++it;
        }
        for (const auto& [rBase, rSize] : ranges)
        {
            if (g.frames > 0 && erasedCount > 0)
            {
                LOGI("[diag] event-phys-inv: range=%08X..%08X (%uKB) erasedResolved=%u frame=%llu",
                     rBase, rBase + rSize, rSize >> 10, erasedCount, (unsigned long long)g.frames);
            }
            vk::textures::MemoryWritten(rBase, rSize ? rSize : 4096u, false);
        }
    }

    struct ResolvedCubeCopy
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageView gammaView = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t size = 0;
        uint32_t scaledSize = 0;
        uint32_t mipLevels = 1;
        uint64_t builtSerial = 0;
        bool swapRB = false;
    };
    struct ResolvedCubeRing
    {
        ResolvedCubeCopy copies[kFrameSlots];
        uint32_t newest = 0;
        uint64_t frame = UINT64_MAX;
    };
    static std::map<std::pair<uint32_t, uint32_t>, ResolvedCubeRing> s_cubePool;

    struct ResolvedReinterpretCopy
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImage srcUnscaled = VK_NULL_HANDLE;
        VkDeviceMemory srcUnscaledMemory = VK_NULL_HANDLE;
        uint32_t srcUnscaledW = 0, srcUnscaledH = 0;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        VkDescriptorSet sets[2]{};
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t halfBytes = 0;
        uint32_t stagingBytes = 0;
        uint32_t width = 0, height = 0;
        uint64_t builtSerial = 0;
    };
    struct ResolvedReinterpretRing
    {
        ResolvedReinterpretCopy copies[kFrameSlots];
        uint32_t newest = 0;
        uint64_t frame = UINT64_MAX;
    };
    static std::map<std::tuple<uint32_t, VkFormat, uint32_t, uint32_t>, ResolvedReinterpretRing> s_reinterpretPool;

    struct ReinterpretComputeState
    {
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        bool failed = false;
    };
    static ReinterpretComputeState s_reintCompute;

    struct ReinterpretPush
    {
        uint32_t mode;
        uint32_t isR8;
        uint32_t unitWidth;
        uint32_t height;
        uint32_t pitchAligned;
        uint32_t endian;
        uint32_t swapRB;
        uint32_t maxTiledDwords;
    };

    std::vector<uint32_t> BuildTileReinterpretShader()
    {
        using spirv::Op;
        using spirv::Id;
        using spirv::StorageClass;
        using spirv::Decoration;

        spirv::Module m;
        Id voidType = m.Void();
        Id boolType = m.Bool();
        Id u32 = m.Int(false);
        Id u3 = m.Vector(u32, 3);

        Id runtimeArr = m.RuntimeArrayOf(u32);
        spirv::Module::Emit(m.Decorations(), Op::Decorate,
                            { runtimeArr, uint32_t(Decoration::ArrayStride), 4 });

        auto declareStorageBuf = [&](uint32_t binding, bool readOnly) -> Id {
            Id block = m.Allocate();
            spirv::Module::Emit(m.Declarations(), Op::TypeStruct, { block, runtimeArr });
            spirv::Module::Emit(m.Decorations(), Op::Decorate,
                                { block, uint32_t(Decoration::BufferBlock) });
            spirv::Module::Emit(m.Decorations(), Op::MemberDecorate,
                                { block, 0, uint32_t(Decoration::Offset), 0 });
            if (readOnly)
                spirv::Module::Emit(m.Decorations(), Op::MemberDecorate,
                                    { block, 0, uint32_t(Decoration::NonWritable) });
            Id ptr = m.Pointer(StorageClass::Uniform, block);
            Id var = m.Allocate();
            spirv::Module::Emit(m.Declarations(), Op::Variable,
                                { ptr, var, uint32_t(StorageClass::Uniform) });
            spirv::Module::Emit(m.Decorations(), Op::Decorate,
                                { var, uint32_t(Decoration::DescriptorSet), 0 });
            spirv::Module::Emit(m.Decorations(), Op::Decorate,
                                { var, uint32_t(Decoration::Binding), binding });
            return var;
        };

        Id srcVar = declareStorageBuf(0, true);
        Id dstVar = declareStorageBuf(1, false);
        Id u32UniformPtr = m.Pointer(StorageClass::Uniform, u32);

        Id pushBlock = m.Allocate();
        spirv::Module::Emit(m.Declarations(), Op::TypeStruct,
                            { pushBlock, u32, u32, u32, u32, u32, u32, u32, u32 });
        spirv::Module::Emit(m.Decorations(), Op::Decorate,
                            { pushBlock, uint32_t(Decoration::Block) });
        for (uint32_t i = 0; i < 8; i++)
            spirv::Module::Emit(m.Decorations(), Op::MemberDecorate,
                                { pushBlock, i, uint32_t(Decoration::Offset), i * 4 });
        Id pushStructPtr = m.Pointer(StorageClass::PushConstant, pushBlock);
        Id pushVar = m.Allocate();
        spirv::Module::Emit(m.Declarations(), Op::Variable,
                            { pushStructPtr, pushVar, uint32_t(StorageClass::PushConstant) });
        Id u32PushPtr = m.Pointer(StorageClass::PushConstant, u32);

        Id globalId = m.Allocate();
        Id globalPtr = m.Pointer(StorageClass::Input, u3);
        spirv::Module::Emit(m.Declarations(), Op::Variable,
                            { globalPtr, globalId, uint32_t(StorageClass::Input) });
        spirv::Module::Emit(m.Decorations(), Op::Decorate,
                            { globalId, uint32_t(Decoration::BuiltIn),
                              uint32_t(spirv::BuiltIn::GlobalInvocationId) });

        Id fnType = m.Allocate();
        spirv::Module::Emit(m.Declarations(), Op::TypeFunction, { fnType, voidType });
        Id entry = m.Allocate();

        constexpr uint32_t kExecutionModelGLCompute = 5;
        constexpr uint32_t kExecutionModeLocalSize = 17;
        m.EntryPoint(kExecutionModelGLCompute, entry, "main", { globalId });
        spirv::Module::Emit(m.ExecutionModes(), Op::ExecutionMode,
                            { entry, kExecutionModeLocalSize, 8, 8, 1 });

        auto& code = m.Code();
        spirv::Module::Emit(code, Op::Function, { voidType, entry, 0, fnType });
        spirv::Module::Emit(code, Op::Label, { m.Allocate() });

        auto emit = [&](Op op, Id type, std::initializer_list<uint32_t> ops) -> Id {
            Id res = m.Allocate();
            code.push_back(spirv::Head(op, uint32_t(ops.size() + 3)));
            code.push_back(type);
            code.push_back(res);
            code.insert(code.end(), ops.begin(), ops.end());
            return res;
        };
        auto pushField = [&](uint32_t idx) -> Id {
            return emit(Op::Load, u32,
                        { emit(Op::AccessChain, u32PushPtr, { pushVar, m.ConstantU(idx) }) });
        };

        Id gid = emit(Op::Load, u3, { globalId });
        Id gx = emit(Op::CompositeExtract, u32, { gid, 0 });
        Id y = emit(Op::CompositeExtract, u32, { gid, 1 });

        Id mode = pushField(0);
        Id isR8 = pushField(1);
        Id unitWidth = pushField(2);
        Id height = pushField(3);
        Id pitchAligned = pushField(4);
        Id endian = pushField(5);
        Id swapRB = pushField(6);
        Id maxTiledDwords = pushField(7);

        Id oob = emit(Op::LogicalOr, boolType,
                      { emit(Op::UGreaterThanEqual, boolType, { gx, unitWidth }),
                        emit(Op::UGreaterThanEqual, boolType, { y, height }) });
        Id earlyExit = m.Allocate();
        Id bodyLabel = m.Allocate();
        Id mergeLabel = m.Allocate();
        spirv::Module::Emit(code, Op::SelectionMerge, { mergeLabel, 0 });
        spirv::Module::Emit(code, Op::BranchConditional, { oob, earlyExit, bodyLabel });
        spirv::Module::Emit(code, Op::Label, { earlyExit });
        spirv::Module::Emit(code, Op::Branch, { mergeLabel });
        spirv::Module::Emit(code, Op::Label, { bodyLabel });

        Id linearIdx = emit(Op::IAdd, u32, { emit(Op::IMul, u32, { y, unitWidth }), gx });
        Id isR8Bool = emit(Op::INotEqual, boolType, { isR8, m.ConstantU(0) });
        Id xBlock = emit(Op::Select, u32,
                         { isR8Bool, emit(Op::ShiftLeftLogical, u32, { gx, m.ConstantU(2) }), gx });
        Id bppLog2 = emit(Op::Select, u32, { isR8Bool, m.ConstantU(0), m.ConstantU(2) });

        // Exact Xenos 32x32 macro-tile TiledOffset2D(xBlock, y, pitchAligned, bppLog2)
        Id yShr5 = emit(Op::ShiftRightLogical, u32, { y, m.ConstantU(5) });
        Id pShr5 = emit(Op::ShiftRightLogical, u32, { pitchAligned, m.ConstantU(5) });
        Id xShr5 = emit(Op::ShiftRightLogical, u32, { xBlock, m.ConstantU(5) });
        Id outerBlocks = emit(Op::ShiftLeftLogical, u32,
                              { emit(Op::IAdd, u32, { emit(Op::IMul, u32, { yShr5, pShr5 }), xShr5 }),
                                m.ConstantU(6) });
        Id yInner = emit(Op::ShiftLeftLogical, u32,
                         { emit(Op::BitwiseAnd, u32,
                                { emit(Op::ShiftRightLogical, u32, { y, m.ConstantU(1) }),
                                  m.ConstantU(7) }),
                           m.ConstantU(3) });
        Id xInner = emit(Op::BitwiseAnd, u32, { xBlock, m.ConstantU(7) });
        Id innerBlocks = emit(Op::BitwiseOr, u32, { yInner, xInner });
        Id outerInner = emit(Op::ShiftLeftLogical, u32,
                             { emit(Op::BitwiseOr, u32, { outerBlocks, innerBlocks }), bppLog2 });

        Id bank = emit(Op::BitwiseAnd, u32,
                       { emit(Op::ShiftRightLogical, u32, { y, m.ConstantU(4) }), m.ConstantU(1) });
        Id pipeX = emit(Op::BitwiseAnd, u32,
                        { emit(Op::ShiftRightLogical, u32, { xBlock, m.ConstantU(3) }),
                          m.ConstantU(3) });
        Id pipeY = emit(Op::ShiftLeftLogical, u32,
                        { emit(Op::BitwiseAnd, u32,
                               { emit(Op::ShiftRightLogical, u32, { y, m.ConstantU(3) }),
                                 m.ConstantU(1) }),
                          m.ConstantU(1) });
        Id pipe = emit(Op::BitwiseXor, u32, { pipeX, pipeY });
        Id yLsb = emit(Op::BitwiseAnd, u32, { y, m.ConstantU(1) });

        Id t = emit(Op::BitwiseOr, u32,
                    { emit(Op::ShiftLeftLogical, u32, { yLsb, m.ConstantU(4) }),
                      emit(Op::ShiftLeftLogical, u32, { pipe, m.ConstantU(6) }) });
        t = emit(Op::BitwiseOr, u32,
                 { t, emit(Op::ShiftLeftLogical, u32, { bank, m.ConstantU(11) }) });
        t = emit(Op::BitwiseOr, u32,
                 { t, emit(Op::BitwiseAnd, u32, { outerInner, m.ConstantU(0xFu) }) });
        t = emit(Op::BitwiseOr, u32,
                 { t, emit(Op::ShiftLeftLogical, u32,
                           { emit(Op::BitwiseAnd, u32,
                                  { emit(Op::ShiftRightLogical, u32, { outerInner, m.ConstantU(4) }),
                                    m.ConstantU(1) }),
                             m.ConstantU(5) }) });
        t = emit(Op::BitwiseOr, u32,
                 { t, emit(Op::ShiftLeftLogical, u32,
                           { emit(Op::BitwiseAnd, u32,
                                  { emit(Op::ShiftRightLogical, u32, { outerInner, m.ConstantU(5) }),
                                    m.ConstantU(7) }),
                             m.ConstantU(8) }) });
        Id tiledByte = emit(Op::BitwiseOr, u32,
                            { t, emit(Op::ShiftLeftLogical, u32,
                                      { emit(Op::ShiftRightLogical, u32, { outerInner, m.ConstantU(8) }),
                                        m.ConstantU(12) }) });
        Id tiledRaw = emit(Op::ShiftRightLogical, u32, { tiledByte, m.ConstantU(2) });
        Id inBounds = emit(Op::ULessThan, boolType, { tiledRaw, maxTiledDwords });
        Id tiledIdx = emit(Op::Select, u32, { inBounds, tiledRaw, m.ConstantU(0) });

        Id toTiled = emit(Op::INotEqual, boolType, { mode, m.ConstantU(0) });
        Id readIdx = emit(Op::Select, u32, { toTiled, linearIdx, tiledIdx });
        Id writeIdx = emit(Op::Select, u32, { toTiled, tiledIdx, linearIdx });

        Id word = emit(Op::Load, u32,
                       { emit(Op::AccessChain, u32UniformPtr,
                              { srcVar, m.ConstantU(0), readIdx }) });

        auto applySwapRB = [&](Id v) -> Id {
            Id keepGA = emit(Op::BitwiseAnd, u32, { v, m.ConstantU(0xFF00FF00u) });
            Id rToB = emit(Op::ShiftLeftLogical, u32,
                           { emit(Op::BitwiseAnd, u32, { v, m.ConstantU(0xFFu) }),
                             m.ConstantU(16) });
            Id bToR = emit(Op::BitwiseAnd, u32,
                           { emit(Op::ShiftRightLogical, u32, { v, m.ConstantU(16) }),
                             m.ConstantU(0xFFu) });
            Id swapped = emit(Op::BitwiseOr, u32,
                              { keepGA, emit(Op::BitwiseOr, u32, { rToB, bToR }) });
            return emit(Op::Select, u32,
                        { emit(Op::INotEqual, boolType, { swapRB, m.ConstantU(0) }), swapped, v });
        };

        auto applyEndian = [&](Id v) -> Id {
            Id e1Lo = emit(Op::ShiftLeftLogical, u32,
                           { emit(Op::BitwiseAnd, u32, { v, m.ConstantU(0x00FF00FFu) }),
                             m.ConstantU(8) });
            Id e1Hi = emit(Op::BitwiseAnd, u32,
                           { emit(Op::ShiftRightLogical, u32, { v, m.ConstantU(8) }),
                             m.ConstantU(0x00FF00FFu) });
            Id e1 = emit(Op::BitwiseOr, u32, { e1Lo, e1Hi });

            Id b0 = emit(Op::ShiftLeftLogical, u32,
                         { emit(Op::BitwiseAnd, u32, { v, m.ConstantU(0xFFu) }), m.ConstantU(24) });
            Id b1 = emit(Op::ShiftLeftLogical, u32,
                         { emit(Op::BitwiseAnd, u32, { v, m.ConstantU(0xFF00u) }), m.ConstantU(8) });
            Id b2 = emit(Op::BitwiseAnd, u32,
                         { emit(Op::ShiftRightLogical, u32, { v, m.ConstantU(8) }),
                           m.ConstantU(0xFF00u) });
            Id b3 = emit(Op::ShiftRightLogical, u32, { v, m.ConstantU(24) });
            Id e2 = emit(Op::BitwiseOr, u32,
                         { emit(Op::BitwiseOr, u32, { b0, b1 }),
                           emit(Op::BitwiseOr, u32, { b2, b3 }) });

            Id e3 = emit(Op::BitwiseOr, u32,
                         { emit(Op::ShiftLeftLogical, u32, { v, m.ConstantU(16) }),
                           emit(Op::ShiftRightLogical, u32, { v, m.ConstantU(16) }) });

            Id sel = emit(Op::Select, u32,
                          { emit(Op::IEqual, boolType, { endian, m.ConstantU(3) }), e3, v });
            sel = emit(Op::Select, u32,
                       { emit(Op::IEqual, boolType, { endian, m.ConstantU(2) }), e2, sel });
            return emit(Op::Select, u32,
                        { emit(Op::IEqual, boolType, { endian, m.ConstantU(1) }), e1, sel });
        };

        Id outToTiled = applyEndian(applySwapRB(word));
        Id outFromTiled = applySwapRB(applyEndian(word));
        Id finalWord = emit(Op::Select, u32, { toTiled, outToTiled, outFromTiled });

        spirv::Module::Emit(code, Op::Store,
                            { emit(Op::AccessChain, u32UniformPtr,
                                   { dstVar, m.ConstantU(0), writeIdx }),
                              finalWord });
        spirv::Module::Emit(code, Op::Branch, { mergeLabel });
        spirv::Module::Emit(code, Op::Label, { mergeLabel });
        spirv::Module::Emit(code, Op::Return, {});
        spirv::Module::Emit(code, Op::FunctionEnd, {});
        return m.Finish();
    }

    bool EnsureReinterpretCompute()
    {
        if (s_reintCompute.pipeline) return true;
        if (s_reintCompute.failed || !g.device) return false;

        VkDescriptorSetLayoutBinding bindings[2]{};
        for (uint32_t i = 0; i < 2; i++)
        {
            bindings[i].binding = i;
            bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo setInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        setInfo.bindingCount = 2;
        setInfo.pBindings = bindings;
        if (vkCreateDescriptorSetLayout(g.device, &setInfo, nullptr, &s_reintCompute.setLayout) != VK_SUCCESS)
        { s_reintCompute.failed = true; return false; }

        VkPushConstantRange pushRange{};
        pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        pushRange.offset = 0;
        pushRange.size = sizeof(ReinterpretPush);

        VkPipelineLayoutCreateInfo layoutInfo{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &s_reintCompute.setLayout;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushRange;
        if (vkCreatePipelineLayout(g.device, &layoutInfo, nullptr, &s_reintCompute.layout) != VK_SUCCESS)
        { s_reintCompute.failed = true; return false; }

        const std::vector<uint32_t> words = BuildTileReinterpretShader();
        VkShaderModuleCreateInfo modInfo{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        modInfo.codeSize = words.size() * 4;
        modInfo.pCode = words.data();
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(g.device, &modInfo, nullptr, &mod) != VK_SUCCESS)
        {
            LOGW("renderer: driver refused tiled reinterpret compute shader");
            s_reintCompute.failed = true;
            return false;
        }

        VkComputePipelineCreateInfo pipeInfo{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        pipeInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipeInfo.stage.module = mod;
        pipeInfo.stage.pName = "main";
        pipeInfo.layout = s_reintCompute.layout;
        const VkResult r = vkCreateComputePipelines(g.device, VK_NULL_HANDLE, 1, &pipeInfo,
                                                    nullptr, &s_reintCompute.pipeline);
        vkDestroyShaderModule(g.device, mod, nullptr);
        if (r != VK_SUCCESS)
        {
            LOGW("renderer: failed to create tiled reinterpret compute pipeline");
            s_reintCompute.failed = true;
            return false;
        }

        VkDescriptorPoolSize poolSize{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256 };
        VkDescriptorPoolCreateInfo poolInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        poolInfo.maxSets = 128;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        if (vkCreateDescriptorPool(g.device, &poolInfo, nullptr, &s_reintCompute.pool) != VK_SUCCESS)
        { s_reintCompute.failed = true; return false; }

        return true;
    }

    struct ResolvedCropCopy
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageView gammaView = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 0, height = 0;
        uint64_t builtSerial = 0;
    };
    struct ResolvedCropRing
    {
        ResolvedCropCopy copies[kFrameSlots];
        uint32_t newest = 0;
        uint64_t frame = UINT64_MAX;
    };
    static std::map<std::tuple<uint32_t, VkFormat, uint32_t, uint32_t>, ResolvedCropRing> s_cropPool;

    struct SwizzledViewKey
    {
        VkImage image = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkImageViewType viewType = VK_IMAGE_VIEW_TYPE_2D;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        uint32_t mipLevels = 1;
        uint32_t layers = 1;
        uint32_t swizzle = 0;
        bool operator<(const SwizzledViewKey& o) const
        {
            return std::tie(image, format, viewType, aspect, mipLevels, layers, swizzle) <
                   std::tie(o.image, o.format, o.viewType, o.aspect, o.mipLevels, o.layers, o.swizzle);
        }
    };
    static std::map<SwizzledViewKey, VkImageView> s_swizzledViews;

    bool EnsureCpuReadbackBuffer()
    {
        if (s_cpuReadbackBuf) return true;
        VkBufferCreateInfo info{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size = kCpuReadbackCapacity;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(g.device, &info, nullptr, &s_cpuReadbackBuf) != VK_SUCCESS)
            return false;
        VkMemoryRequirements needs{};
        vkGetBufferMemoryRequirements(g.device, s_cpuReadbackBuf, &needs);
        const VkMemoryPropertyFlags visible =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = FindMemory(needs.memoryTypeBits, visible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (type == UINT32_MAX) type = FindMemory(needs.memoryTypeBits, visible);
        VkMemoryAllocateInfo alloc{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        alloc.allocationSize = needs.size;
        alloc.memoryTypeIndex = type;
        void* mapped = nullptr;
        if (type == UINT32_MAX ||
            vkAllocateMemory(g.device, &alloc, nullptr, &s_cpuReadbackMem) != VK_SUCCESS ||
            vkBindBufferMemory(g.device, s_cpuReadbackBuf, s_cpuReadbackMem, 0) != VK_SUCCESS ||
            vkMapMemory(g.device, s_cpuReadbackMem, 0, kCpuReadbackCapacity, 0, &mapped) != VK_SUCCESS)
        {
            if (s_cpuReadbackBuf) vkDestroyBuffer(g.device, s_cpuReadbackBuf, nullptr);
            if (s_cpuReadbackMem) vkFreeMemory(g.device, s_cpuReadbackMem, nullptr);
            s_cpuReadbackBuf = VK_NULL_HANDLE;
            s_cpuReadbackMem = VK_NULL_HANDLE;
            return false;
        }
        s_cpuReadbackMapped = static_cast<uint8_t*>(mapped);
        return true;
    }

    namespace
    {
        int32_t FixedPointBits(uint32_t format)
        {
            switch (format)
            {
            case 2: case 6: case 8: case 9: case 10: case 14: case 50: return 8;
            case 7: case 54:                                           return 10;
            case 16: case 17: case 55: case 56:                        return 11;
            case 24: case 25: case 26:                                 return 16;
            default:                                                   return 0;
            }
        }

        bool IsFloatHostFormat(VkFormat fmt)
        {
            switch (fmt)
            {
            case VK_FORMAT_R16_SFLOAT:
            case VK_FORMAT_R16G16_SFLOAT:
            case VK_FORMAT_R16G16B16A16_SFLOAT:
            case VK_FORMAT_R32_SFLOAT:
            case VK_FORMAT_R32G32_SFLOAT:
            case VK_FORMAT_R32G32B32A32_SFLOAT:
                return true;
            default:
                return false;
            }
        }
    }

    const Resolved* FindResolvedForFetch(const gpu::TextureFetch& tf, uint64_t* outOrder)
    {
        if (!tf.IsTexture() || !tf.BaseAddress()) return nullptr;
        const uint32_t addr = tf.BaseAddress();
        const auto fmtInfo = gpu::TextureFormatOf(tf.Format());
        if (fmtInfo.blockWidth != 1 || fmtInfo.blockHeight != 1) return nullptr;
        const uint32_t fetchBpp = std::max(1u, fmtInfo.bitsPerBlock / 8);

        if (auto it = g.resolvedTo.find(addr); it != g.resolvedTo.end())
        {
            const Resolved& cand = it->second.copies[it->second.newest];
            const bool reintMatch =
                (tf.Format() == 2 && cand.format == VK_FORMAT_R8G8B8A8_UNORM &&
                 cand.width * 4u == tf.Width() && tf.Height() <= cand.height + 32u) ||
                (tf.Format() == 6 && cand.format == VK_FORMAT_R8_UNORM &&
                 tf.Width() * 4u == cand.width && cand.height <= tf.Height() + 32u);
            const bool depthAtlasMatch =
                cand.depth && tf.Width() >= cand.width && tf.Height() >= cand.height;
            const bool dimMatch =
                tf.Dimension() == gpu::TextureDimension::Cube ||
                reintMatch ||
                depthAtlasMatch ||
                ResolveDimsCompatible(tf.Width(), tf.Height(), cand.width, cand.height);
            if (cand.view && dimMatch &&
                (tf.Dimension() == gpu::TextureDimension::Cube ||
                 !cand.texelBytes || cand.texelBytes == fetchBpp || reintMatch))
            {
                if (outOrder)
                {
                    auto oIt = s_lastResolveOrder.find(addr);
                    *outOrder = (oIt != s_lastResolveOrder.end() && oIt->second) ? oIt->second : 1;
                }
                return &cand;
            }
        }

        // Fallback when guest RAM aliases two different BPP or aspect resolve targets at one
        // base address (e.g. 0x15200000 used for 32bpp Albedo and 64bpp Scene HDR, or
        // 0x16B00000 shared between depth and half-res colour).
        const bool wantsDepth = (tf.Format() == 30 || tf.Format() == 44);
        const Resolved* best = nullptr;
        uint64_t bestSerial = 0;
        for (int pass = 0; pass < (wantsDepth ? 2 : 1) && !best; ++pass)
        {
            const bool allowDepth = (pass == 1);
            for (auto it = s_resolvePool.lower_bound({ addr, VK_FORMAT_UNDEFINED, 0, 0, false });
                 it != s_resolvePool.end() && it->first.address == addr; ++it)
            {
                if (it->second.frame == UINT64_MAX) continue;
                const Resolved& cand = it->second.copies[it->second.newest];
                if (!cand.view) continue;
                if (cand.depth != allowDepth) continue;
                if (cand.texelBytes && cand.texelBytes != fetchBpp) continue;
                const bool depthAtlasMatch =
                    cand.depth && tf.Width() >= cand.width && tf.Height() >= cand.height;
                if (tf.Dimension() != gpu::TextureDimension::Cube &&
                    !depthAtlasMatch &&
                    !ResolveDimsCompatible(tf.Width(), tf.Height(), cand.width, cand.height))
                    continue;
                const auto sIt = s_resolvePoolSerial.find(it->first);
                const uint64_t ser = (sIt != s_resolvePoolSerial.end()) ? sIt->second : 1;
                if (ser >= bestSerial)
                {
                    bestSerial = ser;
                    best = &cand;
                }
            }
        }
        if (best && outOrder) *outOrder = bestSerial ? bestSerial : 1;
        return best;
    }

    int32_t EffectiveResolveExpBias(const Resolved& res, const gpu::TextureFetch& tf)
    {
        if (res.depth) return 0;
        const auto fmtInfo = gpu::TextureFormatOf(tf.Format());
        const uint32_t fetchBpp = std::max(1u, fmtInfo.bitsPerBlock / 8);
        if (res.texelBytes && fetchBpp != res.texelBytes) return 0;
        if (fmtInfo.blockWidth != 1 || fmtInfo.blockHeight != 1) return 0;
        if (tf.Dimension() != gpu::TextureDimension::Cube &&
            !ResolveDimsCompatible(tf.Width(), tf.Height(), res.width, res.height))
            return 0;

        if (IsFloatHostFormat(res.format))
        {
            // Host SFLOAT stores unscaled linear EDRAM values (1.0x). Reconstruct
            // the net power-of-two scale Xenos applied between resolve packing
            // (copyExpBias + SurfaceNumberFormat) and texture fetch unpacking
            // (fraction vs integer num_format in tf.d[3] bit 0).
            int32_t eWrite = res.copyExpBias;
            if (const int32_t dstBits = FixedPointBits(res.copyDestFormat); dstBits > 0)
            {
                if (res.copyNumberFormat == 0) eWrite += dstBits;
                else if (res.copyNumberFormat == 1) eWrite += (dstBits - 1);
            }
            int32_t eRead = 0;
            if (const int32_t fetchBits = FixedPointBits(tf.Format()); fetchBits > 0)
            {
                if ((tf.d[3] & 1u) == 0)
                {
                    const bool isSigned = tf.Sign(0) == gpu::TextureSign::Signed;
                    eRead = isSigned ? -(fetchBits - 1) : -fetchBits;
                }
            }
            return eWrite + eRead;
        }

        return res.copyExpBias;
    }

    bool TryRestoreDepthFromColorAlias(const gpu::RegisterFile& r, uint32_t pixelTexMask,
                                       uint32_t colourTile, uint32_t depthTile,
                                       Target& depthTarget)
    {
        if (!pixelTexMask || std::abs(int32_t(colourTile) - int32_t(depthTile)) > 2)
            return false;
        for (uint32_t slot = 0; slot < vk::textures::kSlots; slot++)
        {
            if (!(pixelTexMask & (1u << slot))) continue;
            gpu::TextureFetch fetch;
            for (uint32_t i = 0; i < 6; i++)
                fetch.d[i] = r[gpu::kConstantBaseFetch + slot * 6 + i];
            if (!fetch.IsTexture() || fetch.Format() != 6 || !fetch.BaseAddress()) continue;
            auto it = g.resolvedTo.find(fetch.BaseAddress());
            if (it == g.resolvedTo.end()) continue;
            const Resolved& src = it->second.copies[it->second.newest];
            if (!src.image || !src.depth) continue;

            uint64_t ord = 1;
            if (auto oIt = s_lastResolveOrder.find(fetch.BaseAddress());
                oIt != s_lastResolveOrder.end() && oIt->second)
                ord = oIt->second;

            if (depthTarget.samples == VK_SAMPLE_COUNT_1_BIT &&
                depthTarget.format == src.format &&
                depthTarget.restoredSerial != ord)
            {
                const uint32_t copyW = std::min(src.width, depthTarget.width);
                const uint32_t copyH = std::min(src.height, depthTarget.height);
                if (copyW && copyH)
                {
                    depthTarget.pendingClearAspects = 0;
                    EndPass();
                    constexpr VkImageAspectFlags kBoth =
                        VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
                    RecordBarrier(src.image, kBoth,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                  kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    RecordBarrier(depthTarget.image, kBoth,
                                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  kDepthAccess, VK_ACCESS_TRANSFER_WRITE_BIT,
                                  kDepthStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    VkImageCopy copy{};
                    copy.srcSubresource = { kBoth, 0, 0, 1 };
                    copy.dstSubresource = { kBoth, 0, 0, 1 };
                    copy.extent = { ScaledDim(copyW), ScaledDim(copyH), 1 };
                    const VkImage srcImg = src.image;
                    const VkImage dstImg = depthTarget.image;
                    Record([=](VkCommandBuffer cmd) {
                        vkCmdCopyImage(cmd, srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                    });
                    RecordBarrier(src.image, kBoth,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages);
                    RecordBarrier(depthTarget.image, kBoth,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                  VK_ACCESS_TRANSFER_WRITE_BIT, kDepthAccess,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, kDepthStages);
                    depthTarget.restoredSerial = ord;
                    depthTarget.depthClearedIn = g.frames;
                }
            }
            return true;
        }
        return false;
    }

    void ForgetSwizzledViewsFor(VkImage image)
    {
        if (!image) return;
        for (auto it = s_swizzledViews.begin(); it != s_swizzledViews.end(); )
        {
            if (it->first.image == image)
            {
                if (it->second)
                {
                    State::RetiredResource ret{};
                    ret.view = it->second;
                    DeferDestroy(ret);
                }
                it = s_swizzledViews.erase(it);
            }
            else ++it;
        }
    }

    VkImageView FindSwizzledResolvedView(VkImage image, VkFormat format, VkImageViewType viewType,
                                         VkImageAspectFlags aspect, uint32_t mipLevels,
                                         uint32_t layers, const gpu::TextureFetch& fetch,
                                         bool swapRB)
    {
        if (!image || format == VK_FORMAT_UNDEFINED) return VK_NULL_HANDLE;
        uint32_t hostSwiz = vk::formats::HostSwizzleFor(fetch.Format());
        if (swapRB)
        {
            uint32_t swapped = 0;
            for (uint32_t i = 0; i < 4; i++)
            {
                uint32_t c = (hostSwiz >> (3 * i)) & 7u;
                if (c == 0) c = 2;
                else if (c == 2) c = 0;
                swapped |= c << (3 * i);
            }
            hostSwiz = swapped;
        }
        const uint32_t swiz = vk::formats::ComposeSwizzle(fetch.Swizzle(), hostSwiz);
        const SwizzledViewKey key{ image, format, viewType, aspect, mipLevels, layers, swiz };
        if (auto it = s_swizzledViews.find(key); it != s_swizzledViews.end()) return it->second;

        auto component = [](uint32_t selector) {
            switch (selector & 7u)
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
        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = image;
        view.viewType = viewType;
        view.format = format;
        view.components = { component(swiz >> 0), component(swiz >> 3),
                            component(swiz >> 6), component(swiz >> 9) };
        view.subresourceRange = { aspect, 0, mipLevels, 0, layers };
        VkImageView made = VK_NULL_HANDLE;
        if (vkCreateImageView(g.device, &view, nullptr, &made) != VK_SUCCESS) return VK_NULL_HANDLE;
        s_swizzledViews[key] = made;
        return made;
    }

    uint32_t Log2ExactOrZero(uint32_t v)
    {
        uint32_t n = 0;
        while ((1u << n) < v && n < 5) n++;
        return n;
    }

    // Resolves a sub-tile / strip / cascade address back to the parent surface's
    // base address and (col, row) texel coordinates using Xenos 32x32 macro-tile
    // addressing (supporting both vertical shadow cascades and Frostbite's
    // horizontal/quadrant 640x352 / 640x704 EDRAM tiled resolves).
    void CoalesceResolveSurface(uint32_t destination, const VkRect2D& rect,
                                const gpu::CopyDestPitch& destPitch,
                                const gpu::CopyDestInfo& destInfo, VkFormat vkFmt, bool isDepth,
                                uint32_t& outBase, uint32_t& outCol, uint32_t& outRow)
    {
        outBase = destination;
        outCol = 0;
        outRow = 0;
        const uint32_t pitch = destPitch.Pitch();
        if (!pitch || !destination) return;
        const auto fmtInfo = gpu::TextureFormatOf(destInfo.Format());
        const uint32_t blockW = std::max(1u, fmtInfo.blockWidth);
        const uint32_t blockH = std::max(1u, fmtInfo.blockHeight);
        const uint32_t texelBytes = std::max(1u, fmtInfo.bitsPerBlock / 8);
        const uint32_t bppLog2 = Log2ExactOrZero(texelBytes);
        const uint32_t pitchBlocks = ((pitch + blockW - 1) / blockW + 31u) & ~31u;
        const uint32_t surfH = destPitch.Height();
        // Horizontal sub-tile strips narrower than a single 32-texel Xenos macro-tile column
        // (e.g. Frostbite's 3x 8x880 outdoor light-tile resolves spaced by 32 KB in guest RAM)
        // are standalone resolve surfaces, not macro-tile offsets at col=0/32/64 of one 80x880 image.
        if (!isDepth && rect.offset.x == 0 && rect.extent.width > 0 &&
            rect.extent.width < 32u * blockW)
        {
            return;
        }
        const uint32_t heightBlocks =
            ((std::min(surfH ? surfH : 2048u, 8192u) + blockH - 1) / blockH + 31u) & ~31u;
        const uint32_t macroTileBytes = 1024u * texelBytes;
        const uint32_t pitchMacroTiles = pitchBlocks >> 5;

        for (auto it = s_activeSurfaces.rbegin(); it != s_activeSurfaces.rend(); ++it)
        {
            const uint32_t base = it->first;
            const auto& known = it->second;
            if (known.frame != g.frames || base >= destination) continue;
            const uint32_t delta = destination - base;
            if (delta >= known.bytes || known.pitchAligned != pitchBlocks ||
                known.texelBytes != texelBytes || known.vkFmt != vkFmt || known.depth != isDepth)
                continue;
            if (pitchMacroTiles && macroTileBytes && (delta % macroTileBytes) == 0)
            {
                const uint32_t macroIdx = delta / macroTileBytes;
                const uint32_t candColBlocks = (macroIdx % pitchMacroTiles) * 32u;
                const uint32_t candRowBlocks = (macroIdx / pitchMacroTiles) * 32u;
                const uint32_t candCol = candColBlocks * blockW;
                const uint32_t candRow = candRowBlocks * blockH;
                if (candCol + uint32_t(rect.offset.x) + rect.extent.width > pitch) continue;
                if (surfH && candRow + uint32_t(rect.offset.y) + rect.extent.height > surfH) continue;
                const int32_t checkOff = gpu::TiledOffset2D(int32_t(candColBlocks),
                                                            int32_t(candRowBlocks),
                                                            pitchBlocks, bppLog2);
                if (checkOff >= 0 && uint32_t(checkOff) == delta)
                {
                    outBase = base;
                    outCol = candCol;
                    outRow = candRow;
                    return;
                }
            }
        }

        const uint32_t newBytes = pitchBlocks * heightBlocks * texelBytes;
        for (auto it = s_activeSurfaces.begin(); it != s_activeSurfaces.end(); )
        {
            if (it->second.frame != g.frames)
                it = s_activeSurfaces.erase(it);
            else
                ++it;
        }
        s_activeSurfaces[destination] = {
            newBytes, pitchBlocks, heightBlocks, texelBytes, bppLog2, vkFmt, isDepth, g.frames
        };
    }

    void DestroyResolvePool()
    {
        for (auto& [key, view] : s_swizzledViews)
            if (view) vkDestroyImageView(g.device, view, nullptr);
        s_swizzledViews.clear();
        s_cpuResolvedCache.clear();
        s_cpuReadbackWanted.clear();
        s_stagedCpuReadbacks.clear();
        s_cpuReadbackCursor = 0;
        if (s_cpuReadbackBuf) vkDestroyBuffer(g.device, s_cpuReadbackBuf, nullptr);
        if (s_cpuReadbackMem) vkFreeMemory(g.device, s_cpuReadbackMem, nullptr);
        s_cpuReadbackBuf = VK_NULL_HANDLE;
        s_cpuReadbackMem = VK_NULL_HANDLE;
        s_cpuReadbackMapped = nullptr;
        for (auto& [key, ring] : s_resolvePool)
            for (Resolved& resolved : ring.copies)
            {
                if (resolved.view) vkDestroyImageView(g.device, resolved.view, nullptr);
                if (resolved.gammaView) vkDestroyImageView(g.device, resolved.gammaView, nullptr);
                if (resolved.image) vkDestroyImage(g.device, resolved.image, nullptr);
                if (resolved.memory) vkFreeMemory(g.device, resolved.memory, nullptr);
                resolved = Resolved{};
            }
        for (auto& [key, ring] : s_cubePool)
            for (ResolvedCubeCopy& cube : ring.copies)
            {
                if (cube.view) vkDestroyImageView(g.device, cube.view, nullptr);
                if (cube.gammaView) vkDestroyImageView(g.device, cube.gammaView, nullptr);
                if (cube.image) vkDestroyImage(g.device, cube.image, nullptr);
                if (cube.memory) vkFreeMemory(g.device, cube.memory, nullptr);
                cube = ResolvedCubeCopy{};
            }
        for (auto& [key, ring] : s_reinterpretPool)
            for (ResolvedReinterpretCopy& dst : ring.copies)
            {
                if (dst.sets[0] && s_reintCompute.pool)
                    vkFreeDescriptorSets(g.device, s_reintCompute.pool, 2, dst.sets);
                if (dst.view) vkDestroyImageView(g.device, dst.view, nullptr);
                if (dst.image) vkDestroyImage(g.device, dst.image, nullptr);
                if (dst.memory) vkFreeMemory(g.device, dst.memory, nullptr);
                if (dst.srcUnscaled) vkDestroyImage(g.device, dst.srcUnscaled, nullptr);
                if (dst.srcUnscaledMemory) vkFreeMemory(g.device, dst.srcUnscaledMemory, nullptr);
                if (dst.staging) vkDestroyBuffer(g.device, dst.staging, nullptr);
                if (dst.stagingMemory) vkFreeMemory(g.device, dst.stagingMemory, nullptr);
                dst = ResolvedReinterpretCopy{};
            }
        if (s_reintCompute.pool) vkDestroyDescriptorPool(g.device, s_reintCompute.pool, nullptr);
        if (s_reintCompute.pipeline) vkDestroyPipeline(g.device, s_reintCompute.pipeline, nullptr);
        if (s_reintCompute.layout) vkDestroyPipelineLayout(g.device, s_reintCompute.layout, nullptr);
        if (s_reintCompute.setLayout) vkDestroyDescriptorSetLayout(g.device, s_reintCompute.setLayout, nullptr);
        s_reintCompute = ReinterpretComputeState{};
        for (auto& [key, ring] : s_cropPool)
            for (ResolvedCropCopy& dst : ring.copies)
            {
                if (dst.view) vkDestroyImageView(g.device, dst.view, nullptr);
                if (dst.gammaView) vkDestroyImageView(g.device, dst.gammaView, nullptr);
                if (dst.image) vkDestroyImage(g.device, dst.image, nullptr);
                if (dst.memory) vkFreeMemory(g.device, dst.memory, nullptr);
                dst = ResolvedCropCopy{};
            }
        s_resolvePool.clear();
        s_resolvePoolSerial.clear();
        s_cubePool.clear();
        s_reinterpretPool.clear();
        s_cropPool.clear();
        s_lastResolveOrder.clear();
        s_activeSurfaces.clear();
    }

    void SweepIdleResolveRings()
    {
        if (!g.device) return;
#ifdef __APPLE__
        // Retain offscreen/shadow resolve rings (e.g. 512x512 spotlight depth targets) across
        // the entire mission when abundant unified memory is free; PurgeForLevelTransition()
        // releases all pools cleanly between missions without mid-gameplay reallocations or
        // descriptor-set cache invalidations.
        const size_t availBytes = os_proc_available_memory();
        if (availBytes == 0 || (availBytes >> 20) >= 900u) return;
#endif
        constexpr uint64_t kIdleResolveFrames = 3600;
        bool anyRetired = false;
        uint32_t retiredRings = 0;

        for (auto it = s_resolvePool.begin(); it != s_resolvePool.end(); )
        {
            ResolveRing& ring = it->second;
            if (ring.frame == UINT64_MAX || g.frames <= ring.frame + kIdleResolveFrames)
            {
                ++it;
                continue;
            }
            bool stillPublished = false;
            if (auto pubIt = g.resolvedTo.find(it->first.address); pubIt != g.resolvedTo.end())
            {
                for (const Resolved& pubCopy : pubIt->second.copies)
                    for (const Resolved& ringCopy : ring.copies)
                        if (ringCopy.image && pubCopy.image == ringCopy.image)
                            stillPublished = true;
            }
            if (stillPublished)
            {
                ++it;
                continue;
            }
            for (Resolved& resolved : ring.copies)
            {
                if (!resolved.image && !resolved.memory && !resolved.view) continue;
                if (resolved.image) ForgetSwizzledViewsFor(resolved.image);
                State::RetiredResource ret{};
                ret.view = resolved.view;
                ret.extraView = resolved.gammaView;
                ret.image = resolved.image;
                ret.memory = resolved.memory;
                DeferDestroy(ret);
                resolved = Resolved{};
                anyRetired = true;
            }
            s_resolvePoolSerial.erase(it->first);
            it = s_resolvePool.erase(it);
            retiredRings++;
        }

        for (auto it = s_cubePool.begin(); it != s_cubePool.end(); )
        {
            ResolvedCubeRing& ring = it->second;
            if (ring.frame == UINT64_MAX || g.frames <= ring.frame + kIdleResolveFrames ||
                g.resolvedTo.find(it->first.first) != g.resolvedTo.end())
            {
                ++it;
                continue;
            }
            for (ResolvedCubeCopy& cube : ring.copies)
            {
                if (!cube.image && !cube.memory && !cube.view) continue;
                if (cube.image) ForgetSwizzledViewsFor(cube.image);
                State::RetiredResource ret{};
                ret.view = cube.view;
                ret.extraView = cube.gammaView;
                ret.image = cube.image;
                ret.memory = cube.memory;
                DeferDestroy(ret);
                cube = ResolvedCubeCopy{};
                anyRetired = true;
            }
            it = s_cubePool.erase(it);
            retiredRings++;
        }

        for (auto it = s_reinterpretPool.begin(); it != s_reinterpretPool.end(); )
        {
            ResolvedReinterpretRing& ring = it->second;
            if (ring.frame == UINT64_MAX || g.frames <= ring.frame + kIdleResolveFrames ||
                g.resolvedTo.find(std::get<0>(it->first)) != g.resolvedTo.end())
            {
                ++it;
                continue;
            }
            for (ResolvedReinterpretCopy& dst : ring.copies)
            {
                if (!dst.image && !dst.staging && !dst.view) continue;
                if (dst.image) ForgetSwizzledViewsFor(dst.image);
                State::RetiredResource ret1{};
                ret1.view = dst.view;
                ret1.image = dst.image;
                ret1.memory = dst.memory;
                ret1.buffer = dst.staging;
                ret1.bufferMemory = dst.stagingMemory;
                ret1.descPool = s_reintCompute.pool;
                ret1.descSets[0] = dst.sets[0];
                ret1.descSets[1] = dst.sets[1];
                DeferDestroy(ret1);
                if (dst.srcUnscaled || dst.srcUnscaledMemory)
                {
                    State::RetiredResource ret2{};
                    ret2.image = dst.srcUnscaled;
                    ret2.memory = dst.srcUnscaledMemory;
                    DeferDestroy(ret2);
                }
                dst = ResolvedReinterpretCopy{};
                anyRetired = true;
            }
            it = s_reinterpretPool.erase(it);
            retiredRings++;
        }

        for (auto it = s_cropPool.begin(); it != s_cropPool.end(); )
        {
            ResolvedCropRing& ring = it->second;
            if (ring.frame == UINT64_MAX || g.frames <= ring.frame + kIdleResolveFrames ||
                g.resolvedTo.find(std::get<0>(it->first)) != g.resolvedTo.end())
            {
                ++it;
                continue;
            }
            for (ResolvedCropCopy& dst : ring.copies)
            {
                if (!dst.image && !dst.memory && !dst.view) continue;
                if (dst.image) ForgetSwizzledViewsFor(dst.image);
                State::RetiredResource ret{};
                ret.view = dst.view;
                ret.extraView = dst.gammaView;
                ret.image = dst.image;
                ret.memory = dst.memory;
                DeferDestroy(ret);
                dst = ResolvedCropCopy{};
                anyRetired = true;
            }
            it = s_cropPool.erase(it);
            retiredRings++;
        }

        if (anyRetired)
        {
            vk::textures::ForgetBorrowedViews();
            LOGI("[diag] resolve-gc: retired %u idle resolve/cube/crop/reinterpret rings at frame=%llu",
                 retiredRings, (unsigned long long)g.frames);
        }
    }

    bool MakeCubeResolveImage(ResolvedCubeCopy& into, uint32_t size, VkFormat format)
    {
        if (!size || format == VK_FORMAT_UNDEFINED) return false;
        const uint32_t scaledSize = std::max(1u, ScaledDim(size));
        uint32_t mips = 1;
        for (uint32_t s = scaledSize; s > 1; s >>= 1) mips++;
        if (into.image && into.size == size && into.scaledSize == scaledSize &&
            into.format == format && into.mipLevels == mips)
            return true;
        if (into.image)
        {
            vk::textures::ForgetSets();
            ForgetSwizzledViewsFor(into.image);
            State::RetiredResource ret{};
            ret.view = into.view;
            ret.extraView = into.gammaView;
            ret.image = into.image;
            ret.memory = into.memory;
            DeferDestroy(ret);
            into = ResolvedCubeCopy{};
        }

        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = { scaledSize, scaledSize, 1 };
        info.mipLevels = mips;
        info.arrayLayers = 6;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     VK_IMAGE_USAGE_SAMPLED_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        const VkFormat srgb = VkFormat(vk::formats::SrgbFormatFor(format));
        const VkFormat both[2] = { format, srgb };
        VkImageFormatListCreateInfo list{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
        list.viewFormatCount = 2;
        list.pViewFormats = both;
        if (srgb != VK_FORMAT_UNDEFINED)
        {
            info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            info.pNext = &list;
        }
        if (vkCreateImage(g.device, &info, nullptr, &into.image) != VK_SUCCESS) return false;

        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(g.device, into.image, &needs);
        const uint32_t type = FindMemory(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX) return false;
        VkMemoryAllocateInfo alloc{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        alloc.allocationSize = needs.size;
        alloc.memoryTypeIndex = type;
        if (vkAllocateMemory(g.device, &alloc, nullptr, &into.memory) != VK_SUCCESS) return false;
        vkBindImageMemory(g.device, into.image, into.memory, 0);

        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = into.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
        view.format = format;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, 6 };
        if (vkCreateImageView(g.device, &view, nullptr, &into.view) != VK_SUCCESS) return false;
        if (srgb != VK_FORMAT_UNDEFINED)
        {
            view.format = srgb;
            if (vkCreateImageView(g.device, &view, nullptr, &into.gammaView) != VK_SUCCESS)
                into.gammaView = VK_NULL_HANDLE;
        }
        into.format = format;
        into.size = size;
        into.scaledSize = scaledSize;
        into.mipLevels = mips;
        return true;
    }

    bool MakeReinterpretResolveImage(ResolvedReinterpretCopy& into, VkFormat dstFmt,
                                     uint32_t width, uint32_t height,
                                     uint32_t srcWidth, uint32_t srcHeight, uint32_t srcBpp)
    {
        if (!EnsureReinterpretCompute()) return false;
        const uint32_t dstBpp = (dstFmt == VK_FORMAT_R8_UNORM) ? 1u : 4u;
        const uint32_t srcSpan = ((srcWidth + 31u) & ~31u) * ((srcHeight + 31u) & ~31u) * srcBpp;
        const uint32_t dstSpan = ((width + 31u) & ~31u) * ((height + 31u) & ~31u) * dstBpp;
        const uint32_t halfBytes = (std::max({ srcSpan, dstSpan, 4096u }) + 4095u) & ~4095u;
        const uint32_t neededBytes = halfBytes * 2u;
        const bool needSrcUnscaled =
            (ScaledDim(srcWidth) != srcWidth || ScaledDim(srcHeight) != srcHeight);
        const VkFormat srcFmt = (srcBpp == 1u) ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
        if (into.image && into.format == dstFmt && into.width == width && into.height == height &&
            into.staging && into.halfBytes >= halfBytes && into.sets[0] && into.sets[1] &&
            (!needSrcUnscaled ||
             (into.srcUnscaled && into.srcUnscaledW == srcWidth && into.srcUnscaledH == srcHeight)))
            return true;
        if (into.image || into.staging)
        {
            vk::textures::ForgetSets();
            ForgetSwizzledViewsFor(into.image);
            State::RetiredResource ret1{};
            ret1.view = into.view;
            ret1.image = into.image;
            ret1.memory = into.memory;
            ret1.buffer = into.staging;
            ret1.bufferMemory = into.stagingMemory;
            ret1.descPool = s_reintCompute.pool;
            ret1.descSets[0] = into.sets[0];
            ret1.descSets[1] = into.sets[1];
            DeferDestroy(ret1);
            if (into.srcUnscaled || into.srcUnscaledMemory)
            {
                State::RetiredResource ret2{};
                ret2.image = into.srcUnscaled;
                ret2.memory = into.srcUnscaledMemory;
                DeferDestroy(ret2);
            }
            into = ResolvedReinterpretCopy{};
        }

        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = dstFmt;
        info.extent = { width, height, 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(g.device, &info, nullptr, &into.image) != VK_SUCCESS) return false;

        VkMemoryRequirements imgNeeds{};
        vkGetImageMemoryRequirements(g.device, into.image, &imgNeeds);
        const uint32_t imgType = FindMemory(imgNeeds.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (imgType == UINT32_MAX) return false;
        VkMemoryAllocateInfo imgAlloc{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        imgAlloc.allocationSize = imgNeeds.size;
        imgAlloc.memoryTypeIndex = imgType;
        if (vkAllocateMemory(g.device, &imgAlloc, nullptr, &into.memory) != VK_SUCCESS) return false;
        vkBindImageMemory(g.device, into.image, into.memory, 0);

        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = into.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = dstFmt;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        if (vkCreateImageView(g.device, &view, nullptr, &into.view) != VK_SUCCESS) return false;

        VkBufferCreateInfo buf{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        buf.size = neededBytes;
        buf.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        buf.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(g.device, &buf, nullptr, &into.staging) != VK_SUCCESS) return false;

        VkMemoryRequirements bufNeeds{};
        vkGetBufferMemoryRequirements(g.device, into.staging, &bufNeeds);
        const uint32_t bufType = FindMemory(bufNeeds.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (bufType == UINT32_MAX) return false;
        VkMemoryAllocateInfo bufAlloc{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        bufAlloc.allocationSize = bufNeeds.size;
        bufAlloc.memoryTypeIndex = bufType;
        if (vkAllocateMemory(g.device, &bufAlloc, nullptr, &into.stagingMemory) != VK_SUCCESS) return false;
        vkBindBufferMemory(g.device, into.staging, into.stagingMemory, 0);

        VkDescriptorSetLayout layouts[2] = { s_reintCompute.setLayout, s_reintCompute.setLayout };
        VkDescriptorSetAllocateInfo setAlloc{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        setAlloc.descriptorPool = s_reintCompute.pool;
        setAlloc.descriptorSetCount = 2;
        setAlloc.pSetLayouts = layouts;
        if (vkAllocateDescriptorSets(g.device, &setAlloc, into.sets) != VK_SUCCESS)
        {
            into.sets[0] = into.sets[1] = VK_NULL_HANDLE;
            return false;
        }

        const VkDescriptorBufferInfo linearInfo{ into.staging, 0, halfBytes };
        const VkDescriptorBufferInfo tiledInfo{ into.staging, halfBytes, halfBytes };
        VkWriteDescriptorSet writes[4]{};
        for (uint32_t i = 0; i < 4; i++)
        {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = into.sets[i >> 1];
            writes[i].dstBinding = i & 1u;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        }
        writes[0].pBufferInfo = &linearInfo;
        writes[1].pBufferInfo = &tiledInfo;
        writes[2].pBufferInfo = &tiledInfo;
        writes[3].pBufferInfo = &linearInfo;
        vkUpdateDescriptorSets(g.device, 4, writes, 0, nullptr);

        into.format = dstFmt;
        into.halfBytes = halfBytes;
        into.stagingBytes = neededBytes;
        into.width = width;
        into.height = height;
        if (needSrcUnscaled)
        {
            VkImageCreateInfo sInfo{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
            sInfo.imageType = VK_IMAGE_TYPE_2D;
            sInfo.format = srcFmt;
            sInfo.extent = { srcWidth, srcHeight, 1 };
            sInfo.mipLevels = 1;
            sInfo.arrayLayers = 1;
            sInfo.samples = VK_SAMPLE_COUNT_1_BIT;
            sInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
            sInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            sInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            sInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(g.device, &sInfo, nullptr, &into.srcUnscaled) != VK_SUCCESS)
                return false;
            VkMemoryRequirements sNeeds{};
            vkGetImageMemoryRequirements(g.device, into.srcUnscaled, &sNeeds);
            const uint32_t sType = FindMemory(sNeeds.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (sType == UINT32_MAX) return false;
            VkMemoryAllocateInfo sAlloc{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
            sAlloc.allocationSize = sNeeds.size;
            sAlloc.memoryTypeIndex = sType;
            if (vkAllocateMemory(g.device, &sAlloc, nullptr, &into.srcUnscaledMemory) != VK_SUCCESS)
                return false;
            vkBindImageMemory(g.device, into.srcUnscaled, into.srcUnscaledMemory, 0);
            into.srcUnscaledW = srcWidth;
            into.srcUnscaledH = srcHeight;
        }
        return true;
    }

    bool MakeCropResolveImage(ResolvedCropCopy& into, VkFormat fmt, uint32_t width, uint32_t height)
    {
        if (into.image && into.format == fmt && into.width == width && into.height == height)
            return true;
        if (into.image)
        {
            vk::textures::ForgetSets();
            ForgetSwizzledViewsFor(into.image);
            State::RetiredResource ret{};
            ret.view = into.view;
            ret.extraView = into.gammaView;
            ret.image = into.image;
            ret.memory = into.memory;
            DeferDestroy(ret);
            into = ResolvedCropCopy{};
        }

        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = fmt;
        info.extent = { ScaledDim(width), ScaledDim(height), 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        const VkFormat srgb = VkFormat(vk::formats::SrgbFormatFor(fmt));
        const VkFormat both[2] = { fmt, srgb };
        VkImageFormatListCreateInfo list{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
        list.viewFormatCount = 2;
        list.pViewFormats = both;
        if (srgb != VK_FORMAT_UNDEFINED)
        {
            info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            info.pNext = &list;
        }
        if (vkCreateImage(g.device, &info, nullptr, &into.image) != VK_SUCCESS) return false;

        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(g.device, into.image, &needs);
        const uint32_t type = FindMemory(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX) return false;
        VkMemoryAllocateInfo alloc{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        alloc.allocationSize = needs.size;
        alloc.memoryTypeIndex = type;
        if (vkAllocateMemory(g.device, &alloc, nullptr, &into.memory) != VK_SUCCESS) return false;
        vkBindImageMemory(g.device, into.image, into.memory, 0);

        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = into.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = fmt;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        if (vkCreateImageView(g.device, &view, nullptr, &into.view) != VK_SUCCESS) return false;
        if (srgb != VK_FORMAT_UNDEFINED)
        {
            view.format = srgb;
            if (vkCreateImageView(g.device, &view, nullptr, &into.gammaView) != VK_SUCCESS)
                into.gammaView = VK_NULL_HANDLE;
        }
        into.format = fmt;
        into.width = width;
        into.height = height;
        return true;
    }

    void PrepareResolvedTextures(const gpu::RegisterFile& r, uint32_t textureMask)
    {
        if (!textureMask) return;
        static uint64_t s_prepFrame = UINT64_MAX;
        static uint64_t s_prepFetchStamp = UINT64_MAX;
        static uint64_t s_prepResolveSer = UINT64_MAX;
        static uint32_t s_prepCoveredMask = 0;
        const uint64_t curFetchStamp = r.StampOf(gpu::kConstantBaseFetch, 32 * 6);
        if (s_prepFrame == g.frames && s_prepFetchStamp == curFetchStamp &&
            s_prepResolveSer == s_resolveSerial)
        {
            if ((textureMask & ~s_prepCoveredMask) == 0) return;
            s_prepCoveredMask |= textureMask;
        }
        else
        {
            s_prepFrame = g.frames;
            s_prepFetchStamp = curFetchStamp;
            s_prepResolveSer = s_resolveSerial;
            s_prepCoveredMask = textureMask;
        }
        for (uint32_t slot = 0; slot < vk::textures::kSlots; slot++)
        {
            if (!(textureMask & (1u << slot))) continue;
            gpu::TextureFetch fetch;
            for (uint32_t i = 0; i < 6; i++)
                fetch.d[i] = r[gpu::kConstantBaseFetch + slot * 6 + i];
            if (!fetch.IsTexture() || !fetch.BaseAddress()) continue;

            if (fetch.Dimension() == gpu::TextureDimension::Cube &&
                fetch.Width() == fetch.Height() && fetch.Width() >= 8)
            {
                const uint32_t N = fetch.Width();
                auto f0It = g.resolvedTo.find(fetch.BaseAddress());
                if (f0It == g.resolvedTo.end()) continue;
                const Resolved& face0 = f0It->second.copies[f0It->second.newest];
                if (!face0.image || face0.depth || face0.width != N || face0.height != N) continue;

                const uint32_t bpp = std::max(1u, face0.texelBytes ? face0.texelBytes : 4u);
                const uint32_t pitch0 = (N + 31u) & ~31u;
                const uint32_t stride0 = (pitch0 * pitch0 * bpp + 0xFFFu) & ~0xFFFu;
                uint64_t maxSerial = 0;
                VkImage faceImgs[6]{};
                for (uint32_t f = 0; f < 6; f++)
                {
                    const uint32_t addr = fetch.BaseAddress() + f * stride0;
                    auto it = g.resolvedTo.find(addr);
                    const Resolved* rf = (it != g.resolvedTo.end())
                                             ? &it->second.copies[it->second.newest]
                                             : &face0;
                    faceImgs[f] = (rf && rf->image && !rf->depth &&
                                   rf->width == N && rf->height == N)
                                      ? rf->image
                                      : face0.image;
                    if (auto oIt = s_lastResolveOrder.find(addr); oIt != s_lastResolveOrder.end())
                        maxSerial = std::max(maxSerial, oIt->second);
                }

                VkImage mip1Imgs[6]{};
                bool haveMip1Resolves = false;
                if (fetch.MipAddress() && (N >> 1) >= 32)
                {
                    const uint32_t n1 = N >> 1;
                    const uint32_t pitch1 = (n1 + 31u) & ~31u;
                    const uint32_t stride1 = (pitch1 * pitch1 * bpp + 0xFFFu) & ~0xFFFu;
                    haveMip1Resolves = true;
                    for (uint32_t f = 0; f < 6; f++)
                    {
                        const uint32_t addr1 = fetch.MipAddress() + f * stride1;
                        auto it1 = g.resolvedTo.find(addr1);
                        if (it1 == g.resolvedTo.end()) { haveMip1Resolves = false; break; }
                        const Resolved& rf1 = it1->second.copies[it1->second.newest];
                        if (!rf1.image || rf1.depth || rf1.writtenFrame != g.frames ||
                            rf1.width != n1 || rf1.height != n1)
                        {
                            haveMip1Resolves = false;
                            break;
                        }
                        mip1Imgs[f] = rf1.image;
                        if (auto oIt = s_lastResolveOrder.find(addr1); oIt != s_lastResolveOrder.end())
                            maxSerial = std::max(maxSerial, oIt->second);
                    }
                }
                if (!maxSerial) maxSerial = 1;

                ResolvedCubeRing& ring = s_cubePool[{ fetch.BaseAddress(), N }];
                if (ring.frame != g.frames)
                {
                    ring.frame = g.frames;
                    ring.newest = (ring.newest + 1) % kFrameSlots;
                }
                ResolvedCubeCopy& cube = ring.copies[ring.newest];
                if (cube.image && cube.builtSerial >= maxSerial) continue;
                if (!MakeCubeResolveImage(cube, N, face0.format)) continue;
                cube.swapRB = face0.swapRB;

                EndPass();
                const VkImage cubeImg = cube.image;
                const uint32_t mips = cube.mipLevels;
                const uint32_t scaledN = cube.scaledSize;
                Record([=](VkCommandBuffer cmd) {
                    VkImageMemoryBarrier toDst{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                    toDst.srcAccessMask = 0;
                    toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                    toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                    toDst.srcQueueFamilyIndex = toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    toDst.image = cubeImg;
                    toDst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, 6 };
                    vkCmdPipelineBarrier(cmd, kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         0, 0, nullptr, 0, nullptr, 1, &toDst);

                    auto blitFaces = [&](const VkImage (&srcs)[6], uint32_t mip, uint32_t srcLogicalDim) {
                        const int32_t srcSdim = int32_t(std::max(1u, ScaledDim(srcLogicalDim)));
                        const int32_t dstSdim = int32_t(std::max(1u, scaledN >> mip));
                        VkImageMemoryBarrier pre[6]{};
                        VkImageMemoryBarrier post[6]{};
                        uint32_t uniqueCount = 0;
                        VkImage uniqueImgs[6]{};
                        for (uint32_t f = 0; f < 6; f++)
                        {
                            bool seen = false;
                            for (uint32_t u = 0; u < uniqueCount; u++)
                                if (uniqueImgs[u] == srcs[f]) { seen = true; break; }
                            if (seen) continue;
                            uniqueImgs[uniqueCount] = srcs[f];
                            pre[uniqueCount].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                            pre[uniqueCount].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
                            pre[uniqueCount].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                            pre[uniqueCount].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                            pre[uniqueCount].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                            pre[uniqueCount].srcQueueFamilyIndex = pre[uniqueCount].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                            pre[uniqueCount].image = srcs[f];
                            pre[uniqueCount].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

                            post[uniqueCount] = pre[uniqueCount];
                            post[uniqueCount].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                            post[uniqueCount].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                            post[uniqueCount].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                            post[uniqueCount].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                            uniqueCount++;
                        }
                        if (uniqueCount)
                            vkCmdPipelineBarrier(cmd, kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                 0, 0, nullptr, 0, nullptr, uniqueCount, pre);
                        for (uint32_t f = 0; f < 6; f++)
                        {
                            VkImageBlit b{};
                            b.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                            b.srcOffsets[1] = { srcSdim, srcSdim, 1 };
                            b.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, f, 1 };
                            b.dstOffsets[1] = { dstSdim, dstSdim, 1 };
                            vkCmdBlitImage(cmd, srcs[f], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                           cubeImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                           1, &b, VK_FILTER_NEAREST);
                        }
                        if (uniqueCount)
                            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages,
                                                 0, 0, nullptr, 0, nullptr, uniqueCount, post);
                    };

                    blitFaces(faceImgs, 0, N);
                    for (uint32_t m = 1; m < mips; m++)
                    {
                        VkImageMemoryBarrier prevToSrc{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                        prevToSrc.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        prevToSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                        prevToSrc.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                        prevToSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                        prevToSrc.srcQueueFamilyIndex = prevToSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        prevToSrc.image = cubeImg;
                        prevToSrc.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, m - 1, 1, 0, 6 };
                        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             0, 0, nullptr, 0, nullptr, 1, &prevToSrc);

                        const uint32_t srcDim = std::max(1u, scaledN >> (m - 1));
                        const uint32_t dstDim = std::max(1u, scaledN >> m);
                        if (m == 1 && haveMip1Resolves)
                        {
                            blitFaces(mip1Imgs, 1, N >> 1);
                        }
                        else
                        {
                            for (uint32_t f = 0; f < 6; f++)
                            {
                                VkImageBlit b{};
                                b.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m - 1, f, 1 };
                                b.srcOffsets[1] = { int32_t(srcDim), int32_t(srcDim), 1 };
                                b.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, f, 1 };
                                b.dstOffsets[1] = { int32_t(dstDim), int32_t(dstDim), 1 };
                                vkCmdBlitImage(cmd, cubeImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                               cubeImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                               1, &b, VK_FILTER_LINEAR);
                            }
                        }
                    }

                    VkImageMemoryBarrier endBarriers[2]{};
                    uint32_t barCount = 0;
                    if (mips > 1)
                    {
                        endBarriers[barCount].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                        endBarriers[barCount].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                        endBarriers[barCount].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                        endBarriers[barCount].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                        endBarriers[barCount].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        endBarriers[barCount].srcQueueFamilyIndex = endBarriers[barCount].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        endBarriers[barCount].image = cubeImg;
                        endBarriers[barCount].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips - 1, 0, 6 };
                        barCount++;
                    }
                    endBarriers[barCount].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                    endBarriers[barCount].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    endBarriers[barCount].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                    endBarriers[barCount].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                    endBarriers[barCount].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    endBarriers[barCount].srcQueueFamilyIndex = endBarriers[barCount].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    endBarriers[barCount].image = cubeImg;
                    endBarriers[barCount].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, mips - 1, 1, 0, 6 };
                    barCount++;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages,
                                         0, 0, nullptr, 0, nullptr, barCount, endBarriers);
                });
                cube.builtSerial = maxSerial;
                continue;
            }

            if (fetch.Dimension() != gpu::TextureDimension::Cube &&
                fetch.Dimension() != gpu::TextureDimension::D3 &&
                fetch.Width() && fetch.Height())
            {
                uint64_t ord = 1;
                const Resolved* src = FindResolvedForFetch(fetch, &ord);
                const auto fmtInfo = gpu::TextureFormatOf(fetch.Format());
                const uint32_t fetchBpp = std::max(1u, fmtInfo.bitsPerBlock / 8);
                if (src && src->image && !src->depth &&
                    fmtInfo.blockWidth == 1 && fmtInfo.blockHeight == 1 &&
                    (!src->texelBytes || src->texelBytes == fetchBpp) &&
                    fetch.Width() <= src->width && fetch.Height() <= src->height &&
                    (fetch.Width() < src->width || fetch.Height() < src->height) &&
                    ResolveDimsCompatible(fetch.Width(), fetch.Height(), src->width, src->height))
                {
                    ResolvedCropRing& ring =
                        s_cropPool[{ fetch.BaseAddress(), src->format, fetch.Width(), fetch.Height() }];
                    if (ring.frame != g.frames)
                    {
                        ring.frame = g.frames;
                        ring.newest = (ring.newest + 1) % kFrameSlots;
                    }
                    ResolvedCropCopy& dst = ring.copies[ring.newest];
                    if (!dst.image || dst.builtSerial < ord)
                    {
                        if (MakeCropResolveImage(dst, src->format, fetch.Width(), fetch.Height()))
                        {
                            EndPass();
                            const VkImage srcImg = src->image;
                            const VkImage dstImg = dst.image;
                            const uint32_t cw = ScaledDim(fetch.Width());
                            const uint32_t ch = ScaledDim(fetch.Height());
                            Record([=](VkCommandBuffer cmd) {
                                Barrier(cmd, srcImg, VK_IMAGE_ASPECT_COLOR_BIT,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                        kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
                                Barrier(cmd, dstImg, VK_IMAGE_ASPECT_COLOR_BIT,
                                        VK_IMAGE_LAYOUT_UNDEFINED,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                        kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
                                VkImageCopy reg{};
                                reg.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                                reg.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                                reg.extent = { cw, ch, 1 };
                                vkCmdCopyImage(cmd, srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                               dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
                                Barrier(cmd, srcImg, VK_IMAGE_ASPECT_COLOR_BIT,
                                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                                        VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages);
                                Barrier(cmd, dstImg, VK_IMAGE_ASPECT_COLOR_BIT,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                        VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages);
                            });
                            dst.builtSerial = ord;
                        }
                    }
                    continue;
                }
            }

            if (fetch.Dimension() == gpu::TextureDimension::D2OrStacked &&
                (fetch.Format() == 2 || fetch.Format() == 6) &&
                fetch.Width() && fetch.Height())
            {
                auto srcIt = g.resolvedTo.find(fetch.BaseAddress());
                if (srcIt == g.resolvedTo.end()) continue;
                const Resolved& src = srcIt->second.copies[srcIt->second.newest];
                if (!src.image || src.depth) continue;

                const bool rgbaToR8 =
                    fetch.Format() == 2 && src.format == VK_FORMAT_R8G8B8A8_UNORM &&
                    src.width * 4u == fetch.Width() && (fetch.Width() & 3u) == 0 &&
                    fetch.Height() <= src.height + 32u;
                const bool r8ToRgba =
                    fetch.Format() == 6 && src.format == VK_FORMAT_R8_UNORM &&
                    fetch.Width() * 4u == src.width && (src.width & 3u) == 0 &&
                    src.height <= fetch.Height() + 32u;
                if (!rgbaToR8 && !r8ToRgba) continue;

                const VkFormat dstFmt = rgbaToR8 ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
                const uint32_t srcBpp = rgbaToR8 ? 4u : 1u;
                const uint32_t dstBpp = rgbaToR8 ? 1u : 4u;
                uint64_t ord = 1;
                if (auto oIt = s_lastResolveOrder.find(fetch.BaseAddress());
                    oIt != s_lastResolveOrder.end() && oIt->second)
                    ord = oIt->second;

                ResolvedReinterpretRing& ring =
                    s_reinterpretPool[{ fetch.BaseAddress(), dstFmt, fetch.Width(), fetch.Height() }];
                if (ring.frame != g.frames)
                {
                    ring.frame = g.frames;
                    ring.newest = (ring.newest + 1) % kFrameSlots;
                }
                ResolvedReinterpretCopy& dst = ring.copies[ring.newest];
                if (dst.image && dst.builtSerial >= ord) continue;
                if (!MakeReinterpretResolveImage(dst, dstFmt, fetch.Width(), fetch.Height(),
                                                 src.width, src.height, srcBpp))
                    continue;

                EndPass();
                const VkImage srcImg = src.image;
                const VkImage srcUnscaled = dst.srcUnscaled;
                const VkImage dstImg = dst.image;
                const VkBuffer stgBuf = dst.staging;
                const VkDescriptorSet setToTiled = dst.sets[0];
                const VkDescriptorSet setFromTiled = dst.sets[1];
                const VkPipeline csPipe = s_reintCompute.pipeline;
                const VkPipelineLayout csLayout = s_reintCompute.layout;
                const uint32_t srcW = src.width;
                const uint32_t srcH = src.height;
                const uint32_t srcScaledW = ScaledDim(srcW);
                const uint32_t srcScaledH = ScaledDim(srcH);
                const uint32_t dstW = fetch.Width();
                const uint32_t dstH = fetch.Height();
                const uint32_t halfBytes = dst.halfBytes;
                const uint32_t srcPitchAl = (srcW + 31u) & ~31u;
                const uint32_t dstPitchAl = ((fetch.Pitch() ? fetch.Pitch() : dstW) + 31u) & ~31u;
                const bool clearTiled = (dstW * dstH * dstBpp > srcW * srcH * srcBpp);

                const ReinterpretPush pushToTiled{
                    1u,
                    srcBpp == 1u ? 1u : 0u,
                    srcBpp == 1u ? (srcW / 4u) : srcW,
                    srcH,
                    srcPitchAl,
                    uint32_t(src.copyEndian & 3u),
                    (srcBpp == 4u && src.swapRB) ? 1u : 0u,
                    halfBytes / 4u
                };
                const ReinterpretPush pushFromTiled{
                    0u,
                    dstBpp == 1u ? 1u : 0u,
                    dstBpp == 1u ? (dstW / 4u) : dstW,
                    dstH,
                    dstPitchAl,
                    uint32_t(fetch.Endian()) & 3u,
                    0u,
                    halfBytes / 4u
                };

                Record([=](VkCommandBuffer cmd) {
                    Barrier(cmd, srcImg, VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                            kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    Barrier(cmd, dstImg, VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            0, VK_ACCESS_TRANSFER_WRITE_BIT,
                            kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT);

                    if (clearTiled)
                        vkCmdFillBuffer(cmd, stgBuf, halfBytes, halfBytes, 0);

                    VkImage copySrc = srcImg;
                    if (srcUnscaled)
                    {
                        Barrier(cmd, srcUnscaled, VK_IMAGE_ASPECT_COLOR_BIT,
                                VK_IMAGE_LAYOUT_UNDEFINED,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                        VkImageBlit sb{};
                        sb.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                        sb.srcOffsets[1] = { int32_t(srcScaledW), int32_t(srcScaledH), 1 };
                        sb.dstSubresource = sb.srcSubresource;
                        sb.dstOffsets[1] = { int32_t(srcW), int32_t(srcH), 1 };
                        vkCmdBlitImage(cmd, srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       srcUnscaled, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       1, &sb, VK_FILTER_NEAREST);
                        Barrier(cmd, srcUnscaled, VK_IMAGE_ASPECT_COLOR_BIT,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                        copySrc = srcUnscaled;
                    }

                    VkBufferImageCopy toBuf{};
                    toBuf.bufferOffset = 0;
                    toBuf.bufferRowLength = srcW;
                    toBuf.bufferImageHeight = srcH;
                    toBuf.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                    toBuf.imageExtent = { srcW, srcH, 1 };
                    vkCmdCopyImageToBuffer(cmd, copySrc, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                           stgBuf, 1, &toBuf);

                    VkMemoryBarrier toCs{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
                    toCs.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    toCs.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                         0, 1, &toCs, 0, nullptr, 0, nullptr);

                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, csPipe);
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, csLayout,
                                            0, 1, &setToTiled, 0, nullptr);
                    vkCmdPushConstants(cmd, csLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                                       0, sizeof pushToTiled, &pushToTiled);
                    vkCmdDispatch(cmd, (pushToTiled.unitWidth + 7u) / 8u,
                                  (pushToTiled.height + 7u) / 8u, 1u);

                    VkMemoryBarrier midCs{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
                    midCs.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                    midCs.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                         0, 1, &midCs, 0, nullptr, 0, nullptr);

                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, csLayout,
                                            0, 1, &setFromTiled, 0, nullptr);
                    vkCmdPushConstants(cmd, csLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                                       0, sizeof pushFromTiled, &pushFromTiled);
                    vkCmdDispatch(cmd, (pushFromTiled.unitWidth + 7u) / 8u,
                                  (pushFromTiled.height + 7u) / 8u, 1u);

                    VkMemoryBarrier fromCs{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
                    fromCs.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                    fromCs.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         0, 1, &fromCs, 0, nullptr, 0, nullptr);

                    VkBufferImageCopy toImg{};
                    toImg.bufferOffset = 0;
                    toImg.bufferRowLength = dstW;
                    toImg.bufferImageHeight = dstH;
                    toImg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                    toImg.imageExtent = { dstW, dstH, 1 };
                    vkCmdCopyBufferToImage(cmd, stgBuf, dstImg,
                                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &toImg);

                    Barrier(cmd, srcImg, VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages);
                    Barrier(cmd, dstImg, VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages);
                });
                g.bound.pushValid = false;
                g.bound.ndcValid = false;
                g.bound.scaledValid = false;
                g.bound.paramGenValid = false;
                g.bound.pointSpriteValid = false;
                g.bound.pointSizeValid = false;
                g.bound.pipeline = VK_NULL_HANDLE;
                g.bound.dynamicValid = false;
                g.bound.textureSet = VK_NULL_HANDLE;
                dst.builtSerial = ord;
            }
        }
    }

    VkImageView FindResolvedCubeView(uint32_t baseAddress, uint32_t size,
                                     const gpu::TextureFetch& fetch)
    {
        auto it = s_cubePool.find({ baseAddress, size });
        if (it == s_cubePool.end()) return VK_NULL_HANDLE;
        const ResolvedCubeCopy& cube = it->second.copies[it->second.newest];
        if (!cube.view || !cube.builtSerial) return VK_NULL_HANDLE;
        const VkFormat fmt = (fetch.Linearises() && cube.gammaView)
            ? VkFormat(vk::formats::SrgbFormatFor(cube.format))
            : cube.format;
        const VkImageView swiz = FindSwizzledResolvedView(
            cube.image, fmt, VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_ASPECT_COLOR_BIT,
            cube.mipLevels, 6, fetch, cube.swapRB);
        return swiz ? swiz : ((fetch.Linearises() && cube.gammaView) ? cube.gammaView : cube.view);
    }

    VkImageView FindResolvedReinterpretView(uint32_t baseAddress, VkFormat dstFmt,
                                            uint32_t width, uint32_t height,
                                            const gpu::TextureFetch& fetch)
    {
        auto it = s_reinterpretPool.find({ baseAddress, dstFmt, width, height });
        if (it == s_reinterpretPool.end()) return VK_NULL_HANDLE;
        const ResolvedReinterpretCopy& dst = it->second.copies[it->second.newest];
        if (!dst.view || !dst.builtSerial) return VK_NULL_HANDLE;
        if (auto oIt = s_lastResolveOrder.find(baseAddress);
            oIt != s_lastResolveOrder.end() && oIt->second != dst.builtSerial)
            return VK_NULL_HANDLE;
        const VkImageView swiz = FindSwizzledResolvedView(
            dst.image, dstFmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT,
            1, 1, fetch, false);
        return swiz ? swiz : dst.view;
    }

    VkImageView FindResolvedCropView(uint32_t baseAddress, VkFormat fmt,
                                     uint32_t width, uint32_t height,
                                     const gpu::TextureFetch& fetch, bool swapRB)
    {
        auto it = s_cropPool.find({ baseAddress, fmt, width, height });
        if (it == s_cropPool.end()) return VK_NULL_HANDLE;
        const ResolvedCropCopy& dst = it->second.copies[it->second.newest];
        if (!dst.view || !dst.builtSerial) return VK_NULL_HANDLE;
        uint64_t ord = 0;
        FindResolvedForFetch(fetch, &ord);
        if (ord && dst.builtSerial < ord) return VK_NULL_HANDLE;
        const bool linearise = fetch.Linearises() && dst.gammaView;
        const VkFormat viewFmt = linearise ? VkFormat(vk::formats::SrgbFormatFor(fmt)) : fmt;
        const VkImageView swiz = FindSwizzledResolvedView(
            dst.image, viewFmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT,
            1, 1, fetch, swapRB);
        return swiz ? swiz : (linearise ? dst.gammaView : dst.view);
    }

    // A resolve is a copy in the command stream and nothing more, so it does
    // not end the submission: a frame is submitted once, when it is presented.
    // Ending one at every resolve spent a frame slot on each -- six a frame --
    // so the three slots held half a frame between them, and the CPU waited for
    // the GPU to draw the world while the GPU waited for the CPU to record the
    // next one. Only a slot whose arena share is half used goes early, so the
    // rest of the frame has room.
    bool SubmitIfFilling()
    {
        return g.arenaUsed <= g.arenaSlotBytes / 2 || Submit();
    }

    // Pooled by (destination, format, dimensions, depth) so engines that alias
    // scratch EDRAM resolve addresses across multiple passes in a single frame
    // neither destroy in-flight VkImages nor stall on vkDeviceWaitIdle.
    Resolved& ResolveCopyForTyped(uint32_t destination, VkFormat format,
                                  uint32_t width, uint32_t height, bool depth,
                                  uint32_t& outNewest)
    {
        ResolveRing& ring = s_resolvePool[{ destination, format, width, height, depth }];
        if (ring.frame != g.frames)
        {
            ring.frame = g.frames;
            ring.newest = (ring.newest + 1) % kFrameSlots;
        }
        outNewest = ring.newest;
        return ring.copies[ring.newest];
    }

    void PublishResolvedView(uint32_t destination, const Resolved& into, uint32_t newestSlot)
    {
        ResolveRing& pub = g.resolvedTo[destination];
        pub.frame = g.frames;
        pub.newest = newestSlot;
        Resolved shallow = into;
        shallow.memory = VK_NULL_HANDLE;
        pub.copies[newestSlot] = shallow;
        const uint64_t ser = ++s_resolveSerial;
        s_lastResolveOrder[destination] = ser;
        s_resolvePoolSerial[{ destination, into.format, into.width, into.height, into.depth }] = ser;
    }

    void ForEachResolvedPoolImage(void (*fn)(uint32_t address, const Resolved& res, void* ctx), void* ctx)
    {
        for (const auto& [key, ring] : s_resolvePool)
        {
            if (ring.frame == UINT64_MAX) continue;
            const Resolved& res = ring.copies[ring.newest];
            if (res.image) fn(key.address, res, ctx);
        }
    }

    bool MakeResolveImage(Resolved& into, uint32_t width, uint32_t height,
                          VkFormat format, bool depth = false, bool exact = false)
    {
        // Grow only within a frame: the second shadow cascade lands inside the
        // surface the first one made, and must not throw the first away.
        //
        // But the first resolve of a frame into this copy (`exact`) sizes it to
        // the surface exactly. The fetch normalises its coordinates over the
        // image, so an image wider than the surface stretches what it holds.
        const bool fits = exact ? into.width == width && into.height == height
                                : into.width >= width && into.height >= height;
        if (into.image && fits && into.format == format && into.depth == depth)
            return true;
        if (!exact && into.image && into.format == format && into.depth == depth)
        {
            width = std::max(width, into.width);
            height = std::max(height, into.height);
        }
        // Rare -- a resolve destination that has to grow -- and both a submitted
        // slot and the buffer being recorded may still name the image being
        // replaced.
        if (into.image)
        {
            vk::textures::ForgetSets();
            ForgetSwizzledViewsFor(into.image);
            State::RetiredResource ret{};
            ret.view = into.view;
            ret.extraView = into.gammaView;
            ret.image = into.image;
            ret.memory = into.memory;
            DeferDestroy(ret);
        }
        into = Resolved{};
        g.resolveImagesMade++;

        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = { ScaledDim(width), ScaledDim(height), 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     VK_IMAGE_USAGE_SAMPLED_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        // Two views of one image, so the format has to be allowed to differ from
        // the one the image was made with. The list is what lets a driver keep
        // the compression it would otherwise give up for a mutable image.
        const VkFormat srgb = depth ? VK_FORMAT_UNDEFINED
                                    : VkFormat(vk::formats::SrgbFormatFor(format));
        const VkFormat both[2] = { format, srgb };
        VkImageFormatListCreateInfo list{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
        list.viewFormatCount = 2;
        list.pViewFormats = both;
        if (srgb != VK_FORMAT_UNDEFINED)
        {
            info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            info.pNext = &list;
        }
        if (vkCreateImage(g.device, &info, nullptr, &into.image) != VK_SUCCESS) return false;

        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(g.device, into.image, &needs);
        const uint32_t type = FindMemory(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX) return false;
        VkMemoryAllocateInfo allocate{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = type;
        if (vkAllocateMemory(g.device, &allocate, nullptr, &into.memory) != VK_SUCCESS) return false;
        vkBindImageMemory(g.device, into.image, into.memory, 0);

        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = into.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        // Depth only: a view carrying stencil as well cannot be sampled.
        view.subresourceRange = { VkImageAspectFlags(depth ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                           : VK_IMAGE_ASPECT_COLOR_BIT),
                                  0, 1, 0, 1 };
        if (vkCreateImageView(g.device, &view, nullptr, &into.view) != VK_SUCCESS) return false;
        if (srgb != VK_FORMAT_UNDEFINED)
        {
            view.format = srgb;
            if (vkCreateImageView(g.device, &view, nullptr, &into.gammaView) != VK_SUCCESS)
                into.gammaView = VK_NULL_HANDLE;
        }
        into.format = format;
        into.width = width;
        into.height = height;
        into.depth = depth;
        LOGI("renderer: %ux%u image for a %s resolve destination", ScaledDim(width),
             ScaledDim(height),
             depth ? "depth" : "colour");
        return true;
    }

    uint32_t HostFormatBytes(VkFormat fmt)
    {
        switch (fmt)
        {
        case VK_FORMAT_R8_UNORM:                 return 1;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_R16G16_SFLOAT:
        case VK_FORMAT_R32_SFLOAT:               return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_R32G32_SFLOAT:            return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT:      return 16;
        default:                                 return 0;
        }
    }

    double DeferredCbSpentThisFrame()
    {
        if (s_deferredCbFrame != g.frames) { s_deferredCbFrame = g.frames; s_deferredCbSpentMs = 0.0; }
        return s_deferredCbSpentMs;
    }

    void RunDeferredCb(void (*callback)(const uint8_t*, uint32_t, uint32_t, bool, void*),
                       const uint8_t* pixels, uint32_t w, uint32_t h, bool swapRB, void* ctx, uint32_t addr)
    {
        const auto tCb0 = std::chrono::steady_clock::now();
        callback(pixels, w, h, swapRB, ctx);
        const double cbMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - tCb0).count();
        DeferredCbSpentThisFrame();
        s_deferredCbSpentMs += cbMs;
        if (cbMs > 3.0)
            LOGW("[diag] DEFERRED-CB %.2fms addr=%08X %ux%u backlog=%zu",
                 cbMs, addr, w, h, s_pendingDeferredCbs.size());
    }

    // Runs queued compressions while this frame's budget lasts (all of them when the
    // backlog is long, so terrain never falls far behind, or when `all`: a terrain tile
    // is about to be compressed at once, and the older ones must land before it).
    void DrainDeferredCbs(bool all = false)
    {
        while (!s_pendingDeferredCbs.empty() &&
               (all || DeferredCbSpentThisFrame() < kDeferredCbBudgetMs ||
                s_pendingDeferredCbs.size() > kDeferredCbMaxBacklog))
        {
            PendingDeferredCb job = std::move(s_pendingDeferredCbs.front());
            s_pendingDeferredCbs.pop_front();
            RunDeferredCb(job.callback, job.pixels.data(), job.width, job.height, job.swapRB, job.ctx, 0);
        }
    }

    // A level is going: queued compressions belong to the old one, and are let go
    // (a null picture only frees the job).
    void DiscardDeferredCbs()
    {
        for (PendingDeferredCb& job : s_pendingDeferredCbs) job.callback(nullptr, 0, 0, false, job.ctx);
        s_pendingDeferredCbs.clear();
    }

    void HarvestCompletedCpuReadbacks()
    {
        DrainDeferredCbs();
        if (s_stagedCpuReadbacks.empty() || !s_cpuReadbackMapped) return;
        static uint64_t s_lastPollSubSerial = 0;
        if (s_stagedCpuReadbacks.front().submitSerial <= g.submissionSerial &&
            (s_lastPollSubSerial != g.submissionSerial || s_stagedCpuReadbacks.size() >= 8u))
        {
            s_lastPollSubSerial = g.submissionSerial;
            NoteCompleted();
        }
        const uint64_t done = CompletedSerial();
        while (!s_stagedCpuReadbacks.empty() && s_stagedCpuReadbacks.front().submitSerial <= done)
        {
            const StagedCpuReadback item = s_stagedCpuReadbacks.front();
            s_stagedCpuReadbacks.pop_front();
            if (!item.addr) continue;
            const uint8_t* srcBase = s_cpuReadbackMapped + item.offset;

            if (item.vkFmt == VK_FORMAT_R8G8B8A8_UNORM &&
                uint64_t(item.width) * item.height <= 128u * 1024u)
            {
                CpuResolvedCopy& dst = s_cpuResolvedCache[item.addr];
                if (dst.serial < item.resolveSerial || dst.pixels.empty() ||
                    dst.width != item.width || dst.height != item.height)
                {
                    dst.serial = item.resolveSerial;
                    dst.width = item.width;
                    dst.height = item.height;
                    dst.swapRB = item.swapRB;
                    dst.pixels.resize(size_t(item.width) * item.height * 4u);
                    if (item.scaledW == item.width && item.scaledH == item.height)
                    {
                        std::memcpy(dst.pixels.data(), srcBase, dst.pixels.size());
                    }
                    else
                    {
                        for (uint32_t y = 0; y < item.height; y++)
                        {
                            const uint32_t sy = std::min(item.scaledH - 1u, (y * item.scaledH) / std::max(1u, item.height));
                            for (uint32_t x = 0; x < item.width; x++)
                            {
                                const uint32_t sx = std::min(item.scaledW - 1u, (x * item.scaledW) / std::max(1u, item.width));
                                std::memcpy(&dst.pixels[(size_t(y) * item.width + x) * 4u],
                                            &srcBase[(size_t(sy) * item.scaledW + sx) * 4u], 4u);
                            }
                        }
                    }
                }
                if (item.deferredCallback)
                {
                    const uint8_t* cbPixels = (item.scaledW == item.width && item.scaledH == item.height)
                                                  ? srcBase
                                                  : dst.pixels.data();
                    if (s_pendingDeferredCbs.empty() && DeferredCbSpentThisFrame() < kDeferredCbBudgetMs)
                    {
                        RunDeferredCb(item.deferredCallback, cbPixels, item.width, item.height,
                                      item.swapRB, item.deferredCtx, item.addr);
                    }
                    else
                    {
                        // The readback buffer is reused: the job keeps its own copy.
                        PendingDeferredCb job;
                        job.callback = item.deferredCallback;
                        job.ctx = item.deferredCtx;
                        job.pixels.assign(cbPixels, cbPixels + size_t(item.width) * item.height * 4u);
                        job.width = item.width;
                        job.height = item.height;
                        job.swapRB = item.swapRB;
                        s_pendingDeferredCbs.push_back(std::move(job));
                        if ((++s_deferredCbQueuedTotal % 256) == 1)
                            LOGI("[diag] deferred terrain compressions over the %.1f ms frame budget:"
                                 " %llu queued so far (backlog %zu)", kDeferredCbBudgetMs,
                                 (unsigned long long)s_deferredCbQueuedTotal, s_pendingDeferredCbs.size());
                    }
                }
            }
            else if (item.deferredCallback)
            {
                item.deferredCallback(nullptr, 0, 0, false, item.deferredCtx);
            }

            if (item.writeGuestRam)
            {
                const uint32_t va = kernel::FromPhysical(item.addr);
                const uint32_t texelBytes = HostFormatBytes(item.vkFmt);
                uint32_t bppLog2 = 0;
                if (texelBytes == 2) bppLog2 = 1;
                else if (texelBytes == 4) bppLog2 = 2;
                else if (texelBytes == 8) bppLog2 = 3;
                else if (texelBytes == 16) bppLog2 = 4;
                const uint32_t heightAligned = (item.height + 31u) & ~31u;
                const uint32_t spanBytes = item.pitchAligned * heightAligned * texelBytes;
                if (va && texelBytes && spanBytes <= 512u * 1024u)
                {
                    gpu::watch::WillWrite(va, spanBytes);
                    uint8_t* guestDst = guest::Base() + va;
                    const bool isHalf = (item.vkFmt == VK_FORMAT_R16G16B16A16_SFLOAT ||
                                         item.vkFmt == VK_FORMAT_R16G16_SFLOAT);
                    const bool doSwapRB = (item.vkFmt == VK_FORMAT_R8G8B8A8_UNORM && item.swapRB);
                    for (uint32_t y = 0; y < item.height; y++)
                    {
                        const uint32_t sy = std::min(item.scaledH - 1u, (y * item.scaledH) / std::max(1u, item.height));
                        for (uint32_t x = 0; x < item.width; x++)
                        {
                            const uint32_t sx = std::min(item.scaledW - 1u, (x * item.scaledW) / std::max(1u, item.width));
                            uint8_t raw[16];
                            std::memcpy(raw,
                                        srcBase + (size_t(sy) * item.scaledW + sx) * texelBytes,
                                        texelBytes);
                            if (doSwapRB)
                                std::swap(raw[0], raw[2]);
                            if (isHalf)
                            {
                                for (uint32_t off = 0; off + 2 <= texelBytes; off += 2)
                                {
                                    uint16_t h;
                                    std::memcpy(&h, raw + off, 2);
                                    if ((h & 0x7C00u) == 0x7C00u)
                                        h = uint16_t((h & 0x8000u) | 0x7BFFu);
                                    std::memcpy(raw + off, &h, 2);
                                }
                            }
                            if (item.endian == 1)
                            {
                                for (uint32_t off = 0; off + 2 <= texelBytes; off += 2)
                                {
                                    uint16_t w;
                                    std::memcpy(&w, raw + off, 2);
                                    w = __builtin_bswap16(w);
                                    std::memcpy(raw + off, &w, 2);
                                }
                            }
                            else if (item.endian == 2)
                            {
                                for (uint32_t off = 0; off + 4 <= texelBytes; off += 4)
                                {
                                    uint32_t w;
                                    std::memcpy(&w, raw + off, 4);
                                    w = __builtin_bswap32(w);
                                    std::memcpy(raw + off, &w, 4);
                                }
                            }
                            else if (item.endian == 3)
                            {
                                for (uint32_t off = 0; off + 4 <= texelBytes; off += 4)
                                {
                                    uint32_t w;
                                    std::memcpy(&w, raw + off, 4);
                                    w = (w << 16) | (w >> 16);
                                    std::memcpy(raw + off, &w, 4);
                                }
                            }
                            else if (item.endian == 4)
                            {
                                for (uint32_t off = 0; off + 8 <= texelBytes; off += 8)
                                {
                                    uint64_t w;
                                    std::memcpy(&w, raw + off, 8);
                                    w = __builtin_bswap64(w);
                                    std::memcpy(raw + off, &w, 8);
                                }
                            }
                            else if (item.endian == 5 && texelBytes == 16)
                            {
                                std::reverse(raw, raw + 16);
                            }
                            const int32_t tiledOff = gpu::TiledOffset2D(
                                int32_t(x), int32_t(y), item.pitchAligned, bppLog2);
                            if (tiledOff >= 0 && uint32_t(tiledOff) + texelBytes <= spanBytes)
                                std::memcpy(guestDst + tiledOff, raw, texelBytes);
                        }
                    }
                    if (auto rIt = g.resolvedTo.find(item.addr);
                        rIt != g.resolvedTo.end() && gpu::watch::Enabled())
                    {
                        Resolved& pub = rIt->second.copies[rIt->second.newest];
                        if (pub.watchBytes)
                            pub.watchStamp = gpu::watch::Track(item.addr, pub.watchBytes,
                                                               CompletedSerial, g.frames);
                    }
                }
            }
        }
    }
}

using namespace vk::renderer::detail;

void vk::renderer::InvalidatePhysicalRange(uint32_t physical, uint32_t size)
{
    if (!size) return;
    std::lock_guard hold(s_physInvLock);
    s_pendingPhysInv.emplace_back(physical, size);
    s_hasPendingPhysInv.store(true, std::memory_order_release);
}

void vk::renderer::Resolve(const gpu::RegisterFile& r)
{
    Stopwatch watch(g.resolveNanoseconds);
    if (!g.device) return;
    const auto resolveT0 = std::chrono::steady_clock::now();
    FlushPhysicalInvalidations();
    const gpu::CopyControl control{ r[gpu::RB_COPY_CONTROL] };
    VkRect2D rect{};
    ScissorOf(r, rect);
    const uint32_t destination = r[gpu::RB_COPY_DEST_BASE] & ~0xFFFu;
    const gpu::SurfaceInfo surface{ r[gpu::RB_SURFACE_INFO] };
    constexpr uint32_t kColorInfoRegs[4] = {
        gpu::RB_COLOR_INFO, gpu::RB_COLOR1_INFO,
        gpu::RB_COLOR2_INFO, gpu::RB_COLOR3_INFO
    };
    const uint32_t srcIdx = std::min(control.SourceSelect(), 3u);
    const gpu::ColorInfo colour{ r[kColorInfoRegs[srcIdx]] };
    if (control.FromDepth())
    {
        const gpu::DepthInfo depthInfo{ r[gpu::RB_DEPTH_INFO] };
        const TargetKey depthKey = DepthKey(depthInfo.BaseTile(), uint32_t(g.depthFormat),
                                            surface.MsaaSamples());
        if (!g.recording && !BeginFrame()) { Skip("no command buffer"); return; }
        EndPass("resolve");
        Target* from = FindTarget(depthKey);
        if (!from)
        {
            const uint32_t needW = std::max(uint32_t(rect.offset.x) + rect.extent.width, 32u);
            const uint32_t needH = std::max(uint32_t(rect.offset.y) + rect.extent.height, 32u);
            from = EnsureTarget(depthKey, needW, needH, depthInfo.Format());
        }
        if (!from) { Skip("resolve of a depth surface never drawn into"); SubmitIfFilling(); return; }
        g.resolves++;

        const uint32_t srcX = uint32_t(rect.offset.x);
        const uint32_t srcY = uint32_t(rect.offset.y);
        uint32_t width = std::min(rect.extent.width, from->width > srcX ? from->width - srcX : 0u);
        uint32_t height = std::min(rect.extent.height, from->height > srcY ? from->height - srcY : 0u);

        const gpu::CopyDestPitch destPitch{ r[gpu::RB_COPY_DEST_PITCH] };
        const gpu::CopyDestInfo destInfo{ r[gpu::RB_COPY_DEST_INFO] };
        uint32_t surfaceBase = destination, col = 0, row = 0;
        CoalesceResolveSurface(destination, rect, destPitch, destInfo, from->format, true,
                               surfaceBase, col, row);

        const uint32_t destX = col + srcX;
        const uint32_t destY = row + srcY;

        // Sized for the whole surface, so all tiles / cascades have room.
        const uint32_t imageWidth = std::max(destX + width, std::min(destPitch.Pitch(), 4096u));
        const uint32_t imageHeight = std::max(destY + height,
                                              std::min(destPitch.Height(), 4096u));
        uint32_t newestSlot = 0;
        Resolved& into = ResolveCopyForTyped(surfaceBase, from->format, imageWidth, imageHeight,
                                             true, newestSlot);
        const bool firstThisFrame = into.writtenFrame != g.frames;
        if (!destination || !width || !height ||
            !MakeResolveImage(into, imageWidth, imageHeight, from->format, true, firstThisFrame))
        {
            Skip("depth resolve destination image");
            SubmitIfFilling();
            return;
        }
        width = std::min(width, into.width > destX ? into.width - destX : 0u);
        height = std::min(height, into.height > destY ? into.height - destY : 0u);
        const bool keep = into.writtenFrame == g.frames;
        into.writtenFrame = g.frames;
        into.texelBytes = std::max(1u, gpu::TextureFormatOf(destInfo.Format()).bitsPerBlock / 8);
        into.watchBytes = std::min(into.width * into.height * into.texelBytes, 64u * 1024u);
        into.watchStamp = (gpu::watch::Enabled() && surfaceBase && into.watchBytes)
                              ? gpu::watch::Track(surfaceBase, into.watchBytes, CompletedSerial,
                                                  g.frames)
                              : 0;
        PublishResolvedView(surfaceBase, into, newestSlot);

        constexpr VkImageAspectFlags kBoth =
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        VkImage fromImage = BeginReadingDepth(*from, rect.offset, width, height);
        if (!fromImage) { Skip("depth resolve of a multisampled surface"); SubmitIfFilling(); return; }
        RecordBarrier(into.image, kBoth,
                      keep ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      keep ? VK_ACCESS_SHADER_READ_BIT : 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                      kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT);

        VkImageCopy copy{};
        copy.srcSubresource = { kBoth, 0, 0, 1 };
        copy.dstSubresource = copy.srcSubresource;
        {
            const uint32_t srcMaxW = ScaledDim(from->width);
            const uint32_t srcMaxH = ScaledDim(from->height);
            const uint32_t dstMaxW = ScaledDim(into.width);
            const uint32_t dstMaxH = ScaledDim(into.height);
            const uint32_t sx0 = std::min(uint32_t(std::max<int32_t>(0, ScaledCoord(int32_t(srcX)))), srcMaxW);
            const uint32_t sy0 = std::min(uint32_t(std::max<int32_t>(0, ScaledCoord(int32_t(srcY)))), srcMaxH);
            const uint32_t dx0 = std::min(uint32_t(std::max<int32_t>(0, ScaledCoord(int32_t(destX)))), dstMaxW);
            const uint32_t dy0 = std::min(uint32_t(std::max<int32_t>(0, ScaledCoord(int32_t(destY)))), dstMaxH);
            const uint32_t cw = std::min({ ScaledDim(width), srcMaxW - sx0, dstMaxW - dx0 });
            const uint32_t ch = std::min({ ScaledDim(height), srcMaxH - sy0, dstMaxH - dy0 });
            copy.srcOffset = { int32_t(sx0), int32_t(sy0), 0 };
            copy.dstOffset = { int32_t(dx0), int32_t(dy0), 0 };
            copy.extent = { cw, ch, 1 };
        }
        const VkImage intoImage = into.image;
        if (copy.extent.width && copy.extent.height)
        {
            Record([=](VkCommandBuffer command) {
                vkCmdCopyImage(command, fromImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               intoImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            });
        }

        RecordBarrier(into.image, kBoth,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages);
        EndReadingDepth(*from);
        g.depthResolves++;
        ClearAfterResolve(r, control);
        const uint64_t tookUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - resolveT0).count());
        bf3::ftrace::NoteResolve(surfaceBase, depthInfo.BaseTile(), width, height,
                                 uint32_t(into.format), true,
                                 control.ClearsColor() || control.ClearsDepth(),
                                 false, false, tookUs);
        if (!SubmitIfFilling()) Skip("frame submission failed");
        return;
    }

    const TargetKey sourceKey{ colour.BaseTile(), surface.Pitch(),
                               uint32_t(ColourFormatFor(colour.Format())),
                               surface.MsaaSamples(), false };
    if (!g.recording && !BeginFrame()) { Skip("no command buffer"); return; }
    EndPass("resolve");
    Target* source = FindTarget(sourceKey);
    if (!source)
    {
        const uint32_t needW = std::max(uint32_t(rect.offset.x) + rect.extent.width, 32u);
        const uint32_t needH = std::max(uint32_t(rect.offset.y) + rect.extent.height, 32u);
        source = EnsureTarget(sourceKey, needW, needH, colour.Format());
    }
    if (!source) { Skip("resolve of a surface never drawn into"); SubmitIfFilling(); return; }

    g.resolves++;

    const gpu::CopyDestPitch destPitch{ r[gpu::RB_COPY_DEST_PITCH] };
    const gpu::CopyDestInfo destInfo{ r[gpu::RB_COPY_DEST_INFO] };
    const VkFormat dstVkFormat = (destInfo.Format() == 2 &&
                                  source->format == VK_FORMAT_R8G8B8A8_UNORM)
        ? VK_FORMAT_R8_UNORM
        : source->format;
    uint32_t surfaceBase = destination, col = 0, row = 0;
    CoalesceResolveSurface(destination, rect, destPitch, destInfo, dstVkFormat, false,
                           surfaceBase, col, row);

    const uint32_t srcX = uint32_t(rect.offset.x);
    const uint32_t srcY = uint32_t(rect.offset.y);
    const uint32_t destX = col + srcX;
    const uint32_t destY = row + srcY;
    const bool pitchIsTilePadOnly =
        col == 0 && row == 0 && srcX == 0 && srcY == 0 &&
        destPitch.Pitch() == ((rect.extent.width + 31u) & ~31u) &&
        (!destPitch.Height() || destPitch.Height() <= ((rect.extent.height + 31u) & ~31u));
    const uint32_t surfaceWidth = (!pitchIsTilePadOnly && destPitch.Pitch())
        ? std::max(destX + rect.extent.width, std::min(destPitch.Pitch(), 4096u))
        : destX + rect.extent.width;
    const uint32_t surfaceHeight = (!pitchIsTilePadOnly && destPitch.Height())
        ? std::max(destY + rect.extent.height, std::min(destPitch.Height(), 4096u))
        : destY + rect.extent.height;
    const auto room = [](uint32_t size, uint32_t at) { return size > at ? size - at : 0u; };
    const uint32_t width = std::min({ rect.extent.width, room(surfaceWidth, destX),
                                      room(source->width, srcX) });
    const uint32_t height = std::min({ rect.extent.height, room(surfaceHeight, destY),
                                       room(source->height, srcY) });
    uint32_t newestSlot = 0;
    Resolved& into = ResolveCopyForTyped(surfaceBase, dstVkFormat, surfaceWidth, surfaceHeight,
                                         false, newestSlot);
    const bool firstThisFrame = into.writtenFrame != g.frames;
    if (!destination || !width || !height ||
        !MakeResolveImage(into, surfaceWidth, surfaceHeight, dstVkFormat, false,
                          firstThisFrame))
    {
        Skip("resolve destination image");
        SubmitIfFilling();
        return;
    }
    const bool keep = into.writtenFrame == g.frames;
    into.writtenFrame = g.frames;
    into.from = sourceKey;
    into.texelBytes = std::max(1u, gpu::TextureFormatOf(destInfo.Format()).bitsPerBlock / 8);
    into.swapRB = destInfo.Swap();
    into.copyExpBias = int8_t(std::clamp(destInfo.ExpBias(), -31, 31));
    into.copyDestFormat = uint8_t(destInfo.Format());
    into.copyNumberFormat = uint8_t(destInfo.NumberFormat());
    into.copyEndian = uint8_t(destInfo.Endian());
    into.watchBytes = std::min(into.width * into.height * into.texelBytes, 64u * 1024u);
    into.watchStamp = (gpu::watch::Enabled() && surfaceBase && into.watchBytes)
                          ? gpu::watch::Track(surfaceBase, into.watchBytes, CompletedSerial,
                                              g.frames)
                          : 0;
    PublishResolvedView(surfaceBase, into, newestSlot);
    if (diag::kOn && TracePasses() && DiagnoseHere() && g.passFrames <= TracePasses())
    {
        LOGK("resolve: tile %u fmt %u (exp %d) %ux%u -> %08X (base %08X +%u,%u) %ux%u dstFmt %u num %u exp %d swap %d",
             colour.BaseTile(), colour.Format(), colour.ExpBias(), width, height,
             destination, surfaceBase, destX, destY, into.width, into.height,
             destInfo.Format(), destInfo.NumberFormat(), destInfo.ExpBias(), destInfo.Swap() ? 1 : 0);
    }
    VkImage sourceImage = BeginReadingColour(*source, { int32_t(srcX), int32_t(srcY) },
                                             width, height);
    if (!sourceImage) { Skip("resolve of a multisampled surface"); SubmitIfFilling(); return; }
    RecordBarrier(into.image, VK_IMAGE_ASPECT_COLOR_BIT,
                  keep ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  keep ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT) : 0,
                  VK_ACCESS_TRANSFER_WRITE_BIT,
                  keep ? (kShaderStages | VK_PIPELINE_STAGE_TRANSFER_BIT) : kShaderStages,
                  VK_PIPELINE_STAGE_TRANSFER_BIT);

    VkImageBlit copy{};
    copy.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    copy.dstSubresource = copy.srcSubresource;
    {
        const int32_t srcMaxW = int32_t(ScaledDim(source->width));
        const int32_t srcMaxH = int32_t(ScaledDim(source->height));
        const int32_t dstMaxW = int32_t(ScaledDim(into.width));
        const int32_t dstMaxH = int32_t(ScaledDim(into.height));
        copy.srcOffsets[0] = { std::clamp(ScaledCoord(int32_t(srcX)), 0, srcMaxW),
                               std::clamp(ScaledCoord(int32_t(srcY)), 0, srcMaxH), 0 };
        copy.srcOffsets[1] = { std::clamp(ScaledCoord(int32_t(srcX + width)), copy.srcOffsets[0].x, srcMaxW),
                               std::clamp(ScaledCoord(int32_t(srcY + height)), copy.srcOffsets[0].y, srcMaxH), 1 };
        copy.dstOffsets[0] = { std::clamp(ScaledCoord(int32_t(destX)), 0, dstMaxW),
                               std::clamp(ScaledCoord(int32_t(destY)), 0, dstMaxH), 0 };
        copy.dstOffsets[1] = { std::clamp(ScaledCoord(int32_t(destX + width)), copy.dstOffsets[0].x, dstMaxW),
                               std::clamp(ScaledCoord(int32_t(destY + height)), copy.dstOffsets[0].y, dstMaxH), 1 };
    }
    const VkImage intoImage = into.image;
    if (copy.srcOffsets[1].x > copy.srcOffsets[0].x && copy.srcOffsets[1].y > copy.srcOffsets[0].y &&
        copy.dstOffsets[1].x > copy.dstOffsets[0].x && copy.dstOffsets[1].y > copy.dstOffsets[0].y)
    {
        Record([=](VkCommandBuffer command) {
            vkCmdBlitImage(command, sourceImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           intoImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy,
                           VK_FILTER_LINEAR);
        });
    }

    RecordBarrier(into.image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages);
    EndReadingColour(*source);

    HarvestCompletedCpuReadbacks();
    const uint32_t hostBpp = HostFormatBytes(into.format);
    const bool isCompositedVtTile =
        (into.width == 256u && into.height == 256u &&
         into.format == VK_FORMAT_R8G8B8A8_UNORM);
    const bool wantCache = (into.format == VK_FORMAT_R8G8B8A8_UNORM &&
                            uint64_t(into.width) * into.height <= 128u * 1024u &&
                            (s_cpuReadbackWanted.count(surfaceBase) != 0 ||
                             isCompositedVtTile ||
                             (into.width <= 80u && into.height == 880u)));
    const bool wantGuestRam = ((IsFloatHostFormat(into.format) &&
                                hostBpp >= 4u &&
                                (uint64_t(into.width) * into.height <= 512u ||
                                 (into.width == 880u && into.height <= 32u))) ||
                               (into.format == VK_FORMAT_R8G8B8A8_UNORM &&
                                into.width <= 80u && into.height == 880u)) &&
                              kernel::FromPhysical(surfaceBase) != 0;
    bool stagedReadback = false;
    bool rbOverlapped = false;
    if ((wantCache || wantGuestRam) &&
        into.width && into.height &&
        EnsureCpuReadbackBuffer())
    {
        const uint32_t sw = ScaledDim(into.width);
        const uint32_t sh = ScaledDim(into.height);
        const VkDeviceSize need = VkDeviceSize(sw) * sh * hostBpp;
        if (need <= kCpuReadbackCapacity)
        {
            VkDeviceSize aligned = (s_cpuReadbackCursor + 15u) & ~VkDeviceSize(15u);
            if (aligned + need > kCpuReadbackCapacity) aligned = 0;
            bool overlapsInFlight = false;
            if (!s_stagedCpuReadbacks.empty())
            {
                const uint64_t done = CompletedSerial();
                for (const StagedCpuReadback& st : s_stagedCpuReadbacks)
                {
                    if (st.submitSerial > done &&
                        aligned < st.offset + st.bytes &&
                        st.offset < aligned + need)
                    {
                        overlapsInFlight = true;
                        break;
                    }
                }
            }
            rbOverlapped = overlapsInFlight;
            if (!overlapsInFlight)
            {
                stagedReadback = true;
                const VkBuffer dstBuf = s_cpuReadbackBuf;
                Record([=](VkCommandBuffer cmd) {
                    Barrier(cmd, intoImage, VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                            kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    VkBufferImageCopy region{};
                    region.bufferOffset = aligned;
                    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                    region.imageExtent = { sw, sh, 1 };
                    vkCmdCopyImageToBuffer(cmd, intoImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                           dstBuf, 1, &region);
                    Barrier(cmd, intoImage, VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages);
                    VkBufferMemoryBarrier toHost{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
                    toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                    toHost.srcQueueFamilyIndex = toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    toHost.buffer = dstBuf;
                    toHost.offset = aligned;
                    toHost.size = need;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_HOST_BIT,
                                         0, 0, nullptr, 1, &toHost, 0, nullptr);
                });
                uint64_t ord = 1;
                if (auto oIt = s_lastResolveOrder.find(surfaceBase); oIt != s_lastResolveOrder.end())
                    ord = oIt->second;
                const uint32_t pitchAl = ((destPitch.Pitch() ? destPitch.Pitch() : into.width) + 31u) & ~31u;
                s_stagedCpuReadbacks.push_back({
                    surfaceBase, ord, g.submissionSerial + 1,
                    into.width, into.height, sw, sh, pitchAl, into.format,
                    aligned, need, uint8_t(destInfo.Endian()), into.swapRB, wantGuestRam
                });
                s_cpuReadbackCursor = aligned + need;
            }
        }
    }

    ClearAfterResolve(r, control);
    const uint64_t tookUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - resolveT0).count());
    bf3::ftrace::NoteResolve(surfaceBase, colour.BaseTile(), width, height,
                             uint32_t(into.format), false,
                             control.ClearsColor() || control.ClearsDepth(),
                             stagedReadback, rbOverlapped, tookUs);
    if (!SubmitIfFilling()) Skip("frame submission failed");
}

bool vk::renderer::ReadResolvedRgba8(uint32_t baseAddress, uint32_t& outWidth, uint32_t& outHeight,
                                     bool& outSwapRB, const uint8_t*& outPixels)
{
    outPixels = nullptr;
    if (!g.device || !baseAddress) return false;
    FlushPhysicalInvalidations();
    auto found = g.resolvedTo.find(baseAddress);
    if (found == g.resolvedTo.end()) return false;
    const Resolved& target = found->second.copies[found->second.newest];
    if (!target.image || target.depth || target.format != VK_FORMAT_R8G8B8A8_UNORM) return false;
    if (!target.width || !target.height || uint64_t(target.width) * target.height > 128u * 1024u)
        return false;

    s_cpuReadbackWanted.insert(baseAddress);
    {
        const auto tH0 = std::chrono::steady_clock::now();
        HarvestCompletedCpuReadbacks();
        const double hMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tH0).count();
        if (hMs > 3.0) LOGW("[diag] HARVEST-IN-READ %.2fms base=%08X", hMs, baseAddress);
    }

    uint64_t curResolveSerial = 1;
    if (auto oIt = s_lastResolveOrder.find(baseAddress); oIt != s_lastResolveOrder.end() && oIt->second)
        curResolveSerial = oIt->second;
    const bool isTerrainTileSource = (target.width == 256u && target.height == 256u);

    // For every-frame lighting buffers (e.g. 64x880 / 80x880) serve the newest
    // completed copy asynchronously without stalling the GPU pipeline; for 256x256
    // virtual terrain source tiles (where 16 distinct tiles reuse the same scratch
    // resolve address in one frame before DXT5 compression), require the current
    // resolve serial.
    if (auto cIt = s_cpuResolvedCache.find(baseAddress); cIt != s_cpuResolvedCache.end())
    {
        if (!cIt->second.pixels.empty() &&
            cIt->second.height == target.height &&
            (!isTerrainTileSource ||
             (cIt->second.width == target.width && cIt->second.serial >= curResolveSerial)))
        {
            if (isTerrainTileSource) DrainDeferredCbs(true);
            outWidth = cIt->second.width;
            outHeight = cIt->second.height;
            outSwapRB = cIt->second.swapRB;
            outPixels = cIt->second.pixels.data();
            if (!isTerrainTileSource)
            {
                bf3::ftrace::NoteLightTileReadback(baseAddress, outWidth, outHeight,
                                                   curResolveSerial, cIt->second.serial,
                                                   false, outPixels);
            }
            return true;
        }
    }

    // For non-terrain every-frame lighting tables (64x880 / 80x880), never stall
    // mid-frame with Submit(true) on the very first frame before the staged
    // asynchronous readback has completed: seed a zeroed entry and let the
    // already-staged readback populate it at frame completion.
    if (!isTerrainTileSource)
    {
        CpuResolvedCopy& dst = s_cpuResolvedCache[baseAddress];
        dst.serial = 0;
        dst.width = target.width;
        dst.height = target.height;
        dst.swapRB = target.swapRB;
        dst.pixels.assign(size_t(target.width) * target.height * 4u, 0u);
        outWidth = dst.width;
        outHeight = dst.height;
        outSwapRB = dst.swapRB;
        outPixels = dst.pixels.data();
        bf3::ftrace::NoteLightTileReadback(baseAddress, outWidth, outHeight,
                                           curResolveSerial, 0, true, outPixels);
        return true;
    }

    // For 256x256 terrain tiles whose current resolve serial is already staged in
    // s_stagedCpuReadbacks, return false so the caller (ExecuteVertexMemExport)
    // defers the DXT5 compression job via DeferPendingResolvedRgba8 without
    // triggering a synchronous Submit(true) pipeline flush.
    for (auto it = s_stagedCpuReadbacks.rbegin(); it != s_stagedCpuReadbacks.rend(); ++it)
    {
        if (it->addr == baseAddress && it->resolveSerial >= curResolveSerial)
            return false;
    }

    if (!EnsureCpuReadbackBuffer()) return false;
    DrainDeferredCbs(true);
    if (!g.recording && !BeginFrame()) return false;
    EndPass();

    struct PendingCopy
    {
        uint32_t addr = 0;
        uint64_t serial = 0;
        VkImage image = VK_NULL_HANDLE;
        uint32_t width = 0, height = 0;
        uint32_t scaledW = 0, scaledH = 0;
        VkDeviceSize offset = 0, bytes = 0;
        bool swapRB = false;
    };
    std::vector<PendingCopy> batch;
    VkDeviceSize cursor = 0;
    for (const auto& [addr, ring] : g.resolvedTo)
    {
        const Resolved& cand = ring.copies[ring.newest];
        if (!cand.image || cand.depth || cand.format != VK_FORMAT_R8G8B8A8_UNORM) continue;
        if (addr != baseAddress && cand.writtenFrame != g.frames) continue;
        if (!cand.width || !cand.height || uint64_t(cand.width) * cand.height > 128u * 1024u)
            continue;
        s_cpuReadbackWanted.insert(addr);
        uint64_t ser = 1;
        if (auto oIt = s_lastResolveOrder.find(addr); oIt != s_lastResolveOrder.end() && oIt->second)
            ser = oIt->second;
        if (auto cIt = s_cpuResolvedCache.find(addr);
            cIt != s_cpuResolvedCache.end() && !cIt->second.pixels.empty() &&
            cIt->second.width == cand.width && cIt->second.height == cand.height &&
            cIt->second.serial >= ser)
            continue;
        const uint32_t sw = ScaledDim(cand.width);
        const uint32_t sh = ScaledDim(cand.height);
        const VkDeviceSize need = VkDeviceSize(sw) * sh * 4u;
        const VkDeviceSize aligned = (cursor + 15u) & ~VkDeviceSize(15u);
        if (aligned + need > kCpuReadbackCapacity) continue;
        batch.push_back({ addr, ser, cand.image, cand.width, cand.height, sw, sh, aligned, need, cand.swapRB });
        cursor = aligned + need;
    }
    if (batch.empty()) return false;

    s_stagedCpuReadbacks.clear();
    s_cpuReadbackCursor = 0;
    const VkBuffer dstBuf = s_cpuReadbackBuf;
    Record([=](VkCommandBuffer cmd) {
        for (const PendingCopy& item : batch)
        {
            Barrier(cmd, item.image, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy region{};
            region.bufferOffset = item.offset;
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.imageExtent = { item.scaledW, item.scaledH, 1 };
            vkCmdCopyImageToBuffer(cmd, item.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   dstBuf, 1, &region);
            Barrier(cmd, item.image, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages);
        }
        VkBufferMemoryBarrier toHost{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
        toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        toHost.srcQueueFamilyIndex = toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toHost.buffer = dstBuf;
        toHost.offset = 0;
        toHost.size = cursor;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 0, nullptr, 1, &toHost, 0, nullptr);
    });

    if (!Submit(true)) return false;

    for (const PendingCopy& item : batch)
    {
        CpuResolvedCopy& dst = s_cpuResolvedCache[item.addr];
        dst.serial = item.serial;
        dst.width = item.width;
        dst.height = item.height;
        dst.swapRB = item.swapRB;
        dst.pixels.resize(size_t(item.width) * item.height * 4u);
        const uint8_t* src = s_cpuReadbackMapped + item.offset;
        if (item.scaledW == item.width && item.scaledH == item.height)
        {
            std::memcpy(dst.pixels.data(), src, dst.pixels.size());
        }
        else
        {
            for (uint32_t y = 0; y < item.height; y++)
            {
                const uint32_t sy = std::min(item.scaledH - 1u, (y * item.scaledH) / std::max(1u, item.height));
                for (uint32_t x = 0; x < item.width; x++)
                {
                    const uint32_t sx = std::min(item.scaledW - 1u, (x * item.scaledW) / std::max(1u, item.width));
                    std::memcpy(&dst.pixels[(size_t(y) * item.width + x) * 4u],
                                &src[(size_t(sy) * item.scaledW + sx) * 4u], 4u);
                }
            }
        }
    }

    auto cIt = s_cpuResolvedCache.find(baseAddress);
    if (cIt == s_cpuResolvedCache.end() || cIt->second.pixels.empty()) return false;
    outWidth = cIt->second.width;
    outHeight = cIt->second.height;
    outSwapRB = cIt->second.swapRB;
    outPixels = cIt->second.pixels.data();
    return true;
}

bool vk::renderer::DeferPendingResolvedRgba8(
    uint32_t baseAddress, uint32_t& outWidth, uint32_t& outHeight, bool& outSwapRB,
    void (*callback)(const uint8_t* pixels, uint32_t width, uint32_t height, bool swapRB, void* ctx),
    void* ctx)
{
    if (!g.device || !baseAddress || !callback) return false;
    uint64_t curResolveSerial = 1;
    if (auto oIt = s_lastResolveOrder.find(baseAddress); oIt != s_lastResolveOrder.end() && oIt->second)
        curResolveSerial = oIt->second;
    for (auto it = s_stagedCpuReadbacks.rbegin(); it != s_stagedCpuReadbacks.rend(); ++it)
    {
        if (it->addr == baseAddress && it->resolveSerial >= curResolveSerial &&
            !it->deferredCallback)
        {
            outWidth = it->width;
            outHeight = it->height;
            outSwapRB = it->swapRB;
            it->deferredCallback = callback;
            it->deferredCtx = ctx;
            return true;
        }
    }
    return false;
}

// The frame is whatever the title swaps to: the front buffer the swap packet
// names, which a resolve filled like any other destination. Frostbite renders
// its 720p world & FrontEnd letterboxed at 1280x704 (8 rows down inside the
// 1280x720 front buffer, so RB_COPY_DEST_BASE lands at frontBase + offset),
// so if frontBase itself was not written this frame we check resolves inside
// the frontbuffer range (and any full-screen resolve written this frame).
namespace vk::renderer::detail { extern std::atomic<int> g_postTransitionHold; }

void vk::renderer::Swap(uint32_t frontBuffer)
{
    if (!g.device) return;
    HarvestCompletedCpuReadbacks();
    // Right after a mission purge every texture, VT tile and light table is empty
    // for a moment (black bands, stray pixels): keep the last good frame on screen.
    if (const int hold = g_postTransitionHold.load(std::memory_order_relaxed); hold > 0)
    {
        // Mission-start readiness check: the fixed hold is only a floor. On its last
        // frame, keep holding (bounded) until the texture upload stream has been quiet
        // for a while, so the first shown frame has its textures/VT, not black bands.
        static uint32_t s_lastUp = 0;
        static int s_quiet = 0, s_held = 0, s_extra = 0;
        uint32_t up = 0, ds = 0; uint64_t rf = 0;
        vk::textures::ReadStats(up, ds, rf);
        s_quiet = (up == s_lastUp) ? s_quiet + 1 : 0;
        s_lastUp = up;
        s_held++;
        constexpr int kQuietFrames = 20;   // ~0.7 s without a texture upload
        constexpr int kMaxExtra = 150;     // hard cap: 5 s at 30 FPS, never a hang
        if (hold == 1 && s_quiet < kQuietFrames && s_extra < kMaxExtra)
        {
            s_extra++;
            return;                        // keep the last good frame, keep the hold at 1
        }
        if (hold == 1)
        {
            uint32_t liveMB = 0, budgetMB = 0, fail = 0, evict = 0, fb = 0, memMB = 0;
            vk::textures::ReadExtendedStats(liveMB, budgetMB, fail, evict, fb, memMB);
            LOGI("[diag] mission-ready: held %d frames (+%d waiting on textures, quiet=%d) texLive=%uMB budget=%uMB failures=%u fallbacks=%u uploads=%u",
                 s_held, s_extra, s_quiet, liveMB, budgetMB, fail, fb, up);
            s_held = 0; s_extra = 0; s_quiet = 0;
        }
        g_postTransitionHold.fetch_sub(1, std::memory_order_relaxed);
        return;
    }
    const uint32_t frontBase = frontBuffer & ~0xFFFu;
    constexpr uint32_t kFrontSpan = 1280u * 720u * 4u;

    const Resolved* chosen = nullptr;
    uint64_t bestInFrontOrder = 0;
    const Resolved* bestInFront = nullptr;
    uint64_t bestFullOrder = 0;
    const Resolved* bestFull = nullptr;
    uint64_t bestRecentInFrontOrder = 0;
    const Resolved* bestRecentInFront = nullptr;

    for (const auto& [addr, ring] : g.resolvedTo)
    {
        const Resolved& cand = ring.copies[ring.newest];
        if (!cand.image || cand.depth) continue;
        const bool displayable = (cand.format == VK_FORMAT_R8G8B8A8_UNORM ||
                                  cand.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) &&
                                 cand.width >= 1280 && cand.height >= 700;
        if (!displayable) continue;
        const auto ordIt = s_lastResolveOrder.find(addr);
        const uint64_t ord = ordIt != s_lastResolveOrder.end() ? ordIt->second : 0;
        const bool inFrontRange = addr >= frontBase && (addr - frontBase) < kFrontSpan;
        if (inFrontRange && ord >= bestRecentInFrontOrder)
        {
            bestRecentInFrontOrder = ord;
            bestRecentInFront = &cand;
        }
        if (cand.writtenFrame != g.frames) continue;
        if (inFrontRange && ord >= bestInFrontOrder)
        {
            bestInFrontOrder = ord;
            bestInFront = &cand;
        }
        if (ord >= bestFullOrder)
        {
            bestFullOrder = ord;
            bestFull = &cand;
        }
    }

    if (bestInFront) chosen = bestInFront;
    else if (bestFull) chosen = bestFull;
    else if (bestRecentInFront) chosen = bestRecentInFront;

    if (!chosen) return;
    const Resolved frame = *chosen;
    if (!g.recording && !BeginFrame()) return;
    EndPass("swap");
    {
        State::Slot& curSlot = g.slots[g.slot];
        if (g.timestampPool && curSlot.tsBegun && !curSlot.tsPost)
        {
            const VkQueryPool tsPool = g.timestampPool;
            const uint32_t tsPostIdx = g.slot * State::kTimestampsPerSlot + 2;
            curSlot.tsPost = true;
            Record([=](VkCommandBuffer command) {
                vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, tsPool, tsPostIdx);
            });
        }
    }
    if (Target* source = FindTarget(frame.from)) source->presented++;

    // Copying the frame into an image of its own, rather than handing the
    // resolve's to the window thread, keeps the next frame from overwriting it.
    const uint32_t index = g.presentIndex;
    VkImage present = g.present[index];
    {
        const auto pw0 = std::chrono::steady_clock::now();
        vk::WaitUntilTaken(g.presentSerial[index]);
        g.presentWaitNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - pw0).count());
    }

    RecordBarrier(frame.image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                  kShaderStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
    // After the window's copy out of it, and the dumps' and the display
    // table's work on it, the last time round.
    RecordBarrier(present, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  0, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT);

    const int32_t dstY0 = 0;
    const int32_t dstY1 = int32_t(g.presentHeight);

    VkImageBlit blit{};
    blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    blit.srcOffsets[1] = Scaled(int32_t(frame.width), int32_t(frame.height), 1);
    blit.dstSubresource = blit.srcSubresource;
    blit.dstOffsets[0] = { 0, dstY0, 0 };
    blit.dstOffsets[1] = { int32_t(g.presentWidth), dstY1, 1 };
    const VkImage frameImage = frame.image;
    Record([=](VkCommandBuffer command) {
        vkCmdBlitImage(command, frameImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       present, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    });
    RecordBarrier(frame.image, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, kShaderStages);

    // What a television is handed has been through the display's colour table,
    // so what the window and the frame dumps show has to be too.
    vk::display::Apply(present, g.presentWidth, g.presentHeight,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    RecordBarrier(present, VK_IMAGE_ASPECT_COLOR_BIT,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    FinishFrame(present);
}

#else
void vk::renderer::InvalidatePhysicalRange(uint32_t, uint32_t) {}
bool vk::renderer::ReadResolvedRgba8(uint32_t, uint32_t&, uint32_t&, bool&, const uint8_t*&) { return false; }
bool vk::renderer::DeferPendingResolvedRgba8(uint32_t, uint32_t&, uint32_t&, bool&,
                                             void (*)(const uint8_t*, uint32_t, uint32_t, bool, void*),
                                             void*) { return false; }
#endif  // MW2_HAVE_VULKAN
