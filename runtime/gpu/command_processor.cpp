// The command processor: executes the PM4 stream the title's own D3D9 builds,
// the way the Xenos front end does -- registers, constants, shader loads,
// memory writes, waits, events and draws, in stream order.
#include <ppc_recomp_shared.h>
#include "internal.h"
#include "../pacing_trace.h"
#include "gpu.h"
#include "registers.h"
#include "../counter.h"
#include "../diagnostics.h"
#include "../guest.h"
#include "../image_move.h"
#include "../log.h"
#include "../platform.h"
#include "../kernel/kernel.h"
#include "memory_watch.h"
#include "texture.h"
#include "vulkan/renderer.h"
#include "vulkan/gpu_flight_recorder.h"
#include "vulkan/texture_cache.h"
#include "vulkan/xenos_ucode.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    using namespace gpu::detail;

    // Same command processor family as Adreno A2xx.
    enum : uint32_t
    {
        PM4_NOP                 = 0x10,
        PM4_INDIRECT_BUFFER     = 0x3F,
        PM4_INDIRECT_BUFFER_PFD = 0x37,
        PM4_WAIT_FOR_IDLE       = 0x26,
        PM4_WAIT_REG_MEM        = 0x3C,
        PM4_REG_RMW             = 0x21,
        PM4_REG_TO_MEM          = 0x3E,
        PM4_MEM_WRITE           = 0x3D,
        PM4_COND_WRITE          = 0x45,
        PM4_EVENT_WRITE         = 0x46,
        PM4_EVENT_WRITE_SHD     = 0x58,
        PM4_EVENT_WRITE_CFL     = 0x59,
        PM4_EVENT_WRITE_ZPD     = 0x5B,
        PM4_DRAW_INDX           = 0x22,
        PM4_DRAW_INDX_2         = 0x36,
        PM4_SET_CONSTANT        = 0x2D,
        PM4_SET_CONSTANT2       = 0x55,
        PM4_SET_SHADER_CONSTANTS = 0x56,
        PM4_IM_LOAD             = 0x27,
        PM4_IM_LOAD_IMMEDIATE   = 0x2B,
        PM4_INVALIDATE_STATE    = 0x3B,
        PM4_SET_BIN_MASK        = 0x50,
        PM4_SET_BIN_SELECT      = 0x51,
        PM4_CONTEXT_UPDATE      = 0x5E,
        PM4_INTERRUPT           = 0x54,
        PM4_ME_INIT             = 0x48,
        PM4_VIZ_QUERY           = 0x23,
        PM4_LOAD_ALU_CONSTANT   = 0x2F,
        PM4_EVENT_WRITE_EXT     = 0x5A,
        PM4_SET_BIN_MASK_LO     = 0x60,
        PM4_SET_BIN_MASK_HI     = 0x61,
        PM4_SET_BIN_SELECT_LO   = 0x62,
        PM4_SET_BIN_SELECT_HI   = 0x63,
        PM4_XE_SWAP             = 0x64,
    };

    const char* OpcodeName(uint32_t op)
    {
        switch (op)
        {
        case PM4_NOP:                 return "NOP";
        case PM4_INDIRECT_BUFFER:     return "INDIRECT_BUFFER";
        case PM4_INDIRECT_BUFFER_PFD: return "INDIRECT_BUFFER_PFD";
        case PM4_WAIT_FOR_IDLE:       return "WAIT_FOR_IDLE";
        case PM4_WAIT_REG_MEM:        return "WAIT_REG_MEM";
        case PM4_REG_RMW:             return "REG_RMW";
        case PM4_REG_TO_MEM:          return "REG_TO_MEM";
        case PM4_MEM_WRITE:           return "MEM_WRITE";
        case PM4_COND_WRITE:          return "COND_WRITE";
        case PM4_EVENT_WRITE:         return "EVENT_WRITE";
        case PM4_EVENT_WRITE_SHD:     return "EVENT_WRITE_SHD";
        case PM4_EVENT_WRITE_CFL:     return "EVENT_WRITE_CFL";
        case PM4_EVENT_WRITE_ZPD:     return "EVENT_WRITE_ZPD";
        case PM4_DRAW_INDX:           return "DRAW_INDX";
        case PM4_DRAW_INDX_2:         return "DRAW_INDX_2";
        case PM4_SET_CONSTANT:        return "SET_CONSTANT";
        case PM4_SET_CONSTANT2:       return "SET_CONSTANT2";
        case PM4_SET_SHADER_CONSTANTS: return "SET_SHADER_CONSTANTS";
        case PM4_IM_LOAD:             return "IM_LOAD";
        case PM4_IM_LOAD_IMMEDIATE:   return "IM_LOAD_IMMEDIATE";
        case PM4_INVALIDATE_STATE:    return "INVALIDATE_STATE";
        case PM4_SET_BIN_MASK:        return "SET_BIN_MASK";
        case PM4_SET_BIN_SELECT:      return "SET_BIN_SELECT";
        case PM4_CONTEXT_UPDATE:      return "CONTEXT_UPDATE";
        case PM4_INTERRUPT:           return "INTERRUPT";
        case PM4_ME_INIT:             return "ME_INIT";
        case PM4_VIZ_QUERY:           return "VIZ_QUERY";
        case PM4_LOAD_ALU_CONSTANT:   return "LOAD_ALU_CONSTANT";
        case PM4_EVENT_WRITE_EXT:     return "EVENT_WRITE_EXT";
        case PM4_SET_BIN_MASK_LO:     return "SET_BIN_MASK_LO";
        case PM4_SET_BIN_MASK_HI:     return "SET_BIN_MASK_HI";
        case PM4_SET_BIN_SELECT_LO:   return "SET_BIN_SELECT_LO";
        case PM4_SET_BIN_SELECT_HI:   return "SET_BIN_SELECT_HI";
        case PM4_XE_SWAP:             return "XE_SWAP";
        default:                      return nullptr;
        }
    }

    // The five constant windows SET_CONSTANT and LOAD_ALU_CONSTANT name by type.
    constexpr uint32_t kConstantWindows[5] = {
        gpu::kConstantBaseAlu,  gpu::kConstantBaseFetch, gpu::kConstantBaseBool,
        gpu::kConstantBaseLoop, gpu::kConstantBaseRegisters,
    };

    // Everything here is the GPU thread's; the statistics are read by the report.
    struct State
    {
        gpu::RegisterFile registers;

        // Predication: a type-3 packet with bit 0 set runs only when the bin
        // select and the bin mask share a bit.
        uint64_t binSelect = 0xFFFFFFFFull, binMask = 0xFFFFFFFFull;

        // The shaders the last IM_LOADs set: a draw uses whichever is loaded,
        // as it uses whatever registers are set.
        std::vector<uint32_t> shader[2];
        uint64_t shaderHash[2]{};
        std::unordered_set<uint64_t> shadersSeen;

        uint64_t swapsParsed = 0;         // PM4_XE_SWAP packets met
        // A frame's cost as the consumer sees it, swap to swap: its own CPU
        // time, and the wall clock. A frame over a vertical blank's worth
        // waits for the next one, so the spread says more than the average.
        static constexpr uint32_t kFrameBins = 7;
        uint64_t frameCpu[kFrameBins]{}, frameWall[kFrameBins]{};
        int64_t lastSwapCpu = 0, lastSwapWall = 0;
        // A WAIT_FOR_IDLE with no draw after it: the GPU has finished every draw
        // so far, so whatever the command processor writes or raises now tells
        // the title they are done (vk::renderer::BeforeCompletion).
        bool idleSinceDraw = false;
        uint64_t batchWork = 0;

        uint32_t unknownOpcodes = 0;
        diag::Stat packets, typeCount[4], opcodeCount[128], padding;
        diag::Stat buffers, buffersLostStep, implausibleBuffers, batchesAbandoned;
        diag::Stat shaderLoadsRefused, predicatedRun, predicatedSkipped, registerWritesOutOfRange;
        // WAIT_REG_MEM: seen, found not yet satisfied, time spent waiting, given up on.
        diag::Stat regMemWaits, regMemStalls, regMemWaitMicros, regMemTimeouts;
        uint64_t memExportVsNs = 0, memExportPsNs = 0;
        uint64_t memExportVsCalls = 0, memExportPsCalls = 0;
        uint64_t memExportVsVerts = 0, memExportPsPixels = 0;
        uint64_t lastMemExportPsHash = 0;
        uint64_t regMemWaitMicrosAll = 0, regMemStallsAll = 0, regMemTimeoutsAll = 0;
        uint64_t loadShaderNs = 0, loadShaderCalls = 0;
        uint64_t interruptNs = 0, beforeCompletionNs = 0;
        uint64_t drawCallNs = 0, resolveCallNs = 0, swapCallNs = 0;

        // The display's colour table: 256 entries of ten bits per channel, blue
        // in the low bits. The title rewrites the whole ramp as one sweep of
        // entry 0 to entry 255, so the sweep in progress is kept apart from the
        // last one that finished: a present that lands mid-sweep must not see
        // half of each.
        uint32_t displayLutPending[256]{};
        uint32_t displayLut[256]{};
        std::mutex displayLutLock;
        std::atomic<bool> displayLutReady{ false };
    };
    State g;

    // Bins in milliseconds: under 8, 12, 16.7, 20, 33.3, 50, and above.
    uint32_t FrameBin(double ms)
    {
        static constexpr double kEdges[] = { 8.0, 12.0, 16.7, 20.0, 33.3, 50.0 };
        uint32_t bin = 0;
        while (bin < 6 && ms >= kEdges[bin]) bin++;
        return bin;
    }

    void NoteFrameCost()
    {
        if constexpr (!diag::kOn) return;
        timespec cpu{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
        const int64_t cpuNow = int64_t(cpu.tv_sec) * 1000000000 + cpu.tv_nsec;
        const int64_t wallNow = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (g.lastSwapWall)
        {
            g.frameCpu[FrameBin(double(cpuNow - g.lastSwapCpu) / 1e6)]++;
            g.frameWall[FrameBin(double(wallNow - g.lastSwapWall) / 1e6)]++;
        }
        g.lastSwapCpu = cpuNow;
        g.lastSwapWall = wallNow;
    }

    // One pass over the ring must finish. A pair of dwords misread as an indirect
    // buffer sends the parse into unrelated memory where everything it finds can
    // be another indirect buffer, so a batch's work is bounded, far above a real
    // frame (~50k dwords).
    constexpr uint64_t kBatchWorkLimit = 8ull << 20;

    struct Source
    {
        uint32_t base = 0;
        uint32_t index = 0;
        uint32_t wrapMask = 0;      // 0 for a linear indirect buffer
        uint32_t remaining = 0;
        // Set when the buffer produced a packet that cannot be one: the rest of
        // it is not read, as Xenia's command processor ends a buffer there.
        bool lostStep = false;

        uint32_t Next()
        {
            const uint32_t i = wrapMask ? (index & wrapMask) : index;
            index++;
            if (remaining) remaining--;
            return *GuestPtr<be32>(base + i * 4);
        }
        void Skip(uint32_t n) { for (uint32_t i = 0; i < n && remaining; i++) Next(); }
        uint32_t AddressOf(uint32_t at) const
        {
            return base + (wrapMask ? (at & wrapMask) : at) * 4;
        }
    };

    void Execute(Source& s, int depth);

    // MW2_WATCH=<hex>[:bytes]: the command processor's own writes into the
    // watched range are reported here; the CPU's go through watchpoint.cpp.
    struct Watch { uint32_t lo = 0, hi = 0; };
    const Watch& Watched()
    {
        static const Watch w = [] {
            Watch v;
            const char* e = diag::Text("MW2_WATCH");
            if (!e) return v;
            char* end = nullptr;
            v.lo = uint32_t(std::strtoul(e, &end, 16));
            const uint32_t bytes = (end && *end == ':') ? uint32_t(std::strtoul(end + 1, nullptr, 0)) : 4;
            v.hi = v.lo + (bytes ? bytes : 4);
            return v;
        }();
        return w;
    }

    void WriteRegister(uint32_t index, uint32_t value)
    {
        if (!g.registers.InRange(index)) { g.registerWritesOutOfRange++; return; }
        g.registers.Write(index, value);

        // A scratch register whose bit is set in SCRATCH_UMSK is written back to
        // memory at SCRATCH_ADDR + 4n, as Xenia's command processor does. The
        // title writes one and then WAIT_REG_MEMs on that memory to know the GPU
        // has got this far.
        if (index >= kScratchReg0 && index <= kScratchReg0 + 7)
        {
            const uint32_t n = index - kScratchReg0;
            const uint32_t umsk = RegisterOrAperture(kScratchUmsk);
            if (umsk & (1u << n)) WritePhysical(RegisterOrAperture(kScratchAddr) + n * 4, value);
            return;
        }

        // The display's own colour lookup table, which the scanout hardware
        // applies to the front buffer. The title fills it by pointing
        // DC_LUT_RW_INDEX at an entry and writing DC_LUT_30_COLOR, which then
        // steps the index on by itself.
        if (index == gpu::DC_LUT_30_COLOR)
        {
            const uint32_t entry = g.registers[gpu::DC_LUT_RW_INDEX] & 0xFF;
            const uint32_t mask  = g.registers[gpu::DC_LUT_WRITE_EN_MASK] & 7;
            uint32_t& held = g.displayLutPending[entry];
            if (mask & 1) held = (held & ~0x000003FFu) | (value & 0x3FF);
            if (mask & 2) held = (held & ~0x000FFC00u) | (value & 0xFFC00);
            if (mask & 4) held = (held & ~0x3FF00000u) | (value & 0x3FF00000);
            g.registers.Write(gpu::DC_LUT_RW_INDEX, (entry + 1) & 0xFF);
            // Entry 255 ends the sweep: the ramp the title means is complete.
            if (entry == 0xFF)
            {
                std::lock_guard<std::mutex> guard(g.displayLutLock);
                std::memcpy(g.displayLut, g.displayLutPending, sizeof g.displayLut);
                g.displayLutReady.store(true, std::memory_order_release);
            }
        }
    }

    // The occlusion query. The command processor leaves eight counters in a
    // 32-byte record -- { total, z-fail, z-pass, stencil-fail } x two lanes the
    // title sums -- and they are little-endian, because D3D byte-swaps them when
    // it reads them back (`lwbrx`). A query owns a 64-byte slot: the end record
    // at its base and the begin record 32 bytes above, and the answer the title
    // computes is the end's z-pass count less the begin's.
    //
    // D3D marks the record it is waiting for by writing FFFFFEED into both
    // z-pass lanes, and D3DQuery::GetData reports "not finished yet" until they
    // change. The two events bracket the draws being counted, so they open and
    // close a real Vulkan occlusion query; the begin record is written as zero
    // at once, and the end record carries the whole count, written when the
    // GPU has finished counting -- as the console's GPU writes it.
    void WriteSampleCounts(uint32_t address, uint32_t count)
    {
        constexpr uint32_t kRecordBytes = 0x20;
        const uint32_t record = address & ~(kRecordBytes - 1);
        const uint32_t va = record ? kernel::FromPhysical(record) : 0;
        if (!va) return;
        // Little-endian, so the host's own word order is what the title wants.
        auto* w = GuestPtr<uint32_t>(va);
        w[0] = count; w[1] = 0;     // total, lanes A and B
        w[2] = 0;     w[3] = 0;     // z-fail
        w[4] = count; w[5] = 0;     // z-pass, which is the one the title reads
        w[6] = 0;     w[7] = 0;     // stencil-fail
    }

    // The title reads the count as a signed difference; saturate rather than
    // hand it a number that comes back negative.
    void WriteEndRecord(uint32_t address, uint64_t samples)
    {
        WriteSampleCounts(address, uint32_t(std::min<uint64_t>(samples, 0x7FFFFFFFu)));
    }

    void SampleCountEvent(uint32_t address)
    {
        // The begin record is the one with bit 5 of its address set.
        if (address & 0x20)
        {
            vk::renderer::BeginOcclusionQuery();
            WriteSampleCounts(address, 0);
            return;
        }
        uint64_t samples = 0;
        if (vk::renderer::EndOcclusionQuery(address, samples)) WriteEndRecord(address, samples);
    }

    // MW2_DUMP_SHADERS=<dir>: every distinct shader's microcode, big-endian as
    // the title holds it, for tools/xenos_shader.py and translate-shader.
    const char* ShaderDumpDirectory()
    {
        static const char* dir = diag::Text("MW2_DUMP_SHADERS");
        return dir;
    }

    // An IM_LOAD or IM_LOAD_IMMEDIATE: `type` 0 is the vertex shader, 1 the pixel.
    void LoadShaderInPlace(uint32_t type, const uint32_t* words, size_t count, uint64_t knownHash = 0)
    {
        if (!count) return;
        type &= 1;
        const uint64_t hash = knownHash ? knownHash : vk::renderer::ShaderHash(words, count);
        if (g.shaderHash[type] == hash && g.shader[type].size() == count) return;
        g.shaderHash[type] = hash;
        g.shader[type].assign(words, words + count);
        if constexpr (!diag::kOn) return;
        if (g.shadersSeen.insert(hash).second && ShaderDumpDirectory())
        {
            char path[512];
            std::snprintf(path, sizeof path, "%s/%s_%016llx.ucode", ShaderDumpDirectory(),
                          type ? "pixel" : "vertex", (unsigned long long)hash);
            if (std::FILE* f = std::fopen(path, "wb"))
            {
                for (size_t i = 0; i < count; i++)
                {
                    const uint32_t be = __builtin_bswap32(words[i]);
                    std::fwrite(&be, 4, 1, f);
                }
                std::fclose(f);
            }
        }
    }

    // MW2_TRACE_DRAWS=<n> describes n draw packets in full, after
    // MW2_TRACE_DRAWS_AFTER=<presents>: the opening burst is not representative.
    void TraceDraw(const gpu::DrawInitiator& draw, bool indexed, uint32_t dmaBase,
                   uint32_t dmaSize)
    {
        static const uint64_t limit = diag::Number("MW2_TRACE_DRAWS");
        static const uint64_t after = diag::Number("MW2_TRACE_DRAWS_AFTER");
        static uint64_t traced = 0;
        if (traced >= limit || gpu::FrameCount() < after) return;
        traced++;
        const char* name = gpu::PrimitiveName(draw.PrimitiveType());
        LOGK("draw: %-22s %5u indices, %s, surface %08X colour %08X depth %08X,"
             " program %08X, mode %08X",
             name ? name : "unknown primitive", draw.IndexCount(), indexed ? "indexed" : "auto",
             g.registers[gpu::RB_SURFACE_INFO], g.registers[gpu::RB_COLOR_INFO],
             g.registers[gpu::RB_DEPTH_INFO], g.registers[gpu::SQ_PROGRAM_CNTL],
             g.registers[gpu::RB_MODECONTROL]);
        if (indexed)
        {
            const uint32_t count = dmaSize & 0x3FFFFF;   // indices, not bytes
            LOGK("      indices from %08X, %u of them, %u-bit (%u bytes)",
                 dmaBase, count, draw.Index32() ? 32 : 16, count * (draw.Index32() ? 4 : 2));
        }
    }

    // Xenos vertex-shader `memexport` (`alloc memory export`, `eA` / `eM0..eM4`),
    // executed synchronously in stream order against guest physical memory so
    // GPU-kicked CPU jobs (Frostbite's `JobManager` deferred queue) and 1D/buffer
    // exports land before subsequent `WAIT_REG_MEM` / `INDIRECT_BUFFER_PFD` packets.
    bool HasVertexMemExport(uint64_t hash, const uint32_t* words, size_t count)
    {
        if (count < 6) return false;
        static std::unordered_map<uint64_t, bool> cache;
        if (auto it = cache.find(hash); it != cache.end()) return it->second;
        bool found = false;
        for (size_t i = 0; i + 3 <= count && i < 1536; i += 3)
        {
            xenos::ControlFlow a, b;
            xenos::UnpackControlFlow(words[i], words[i + 1], words[i + 2], a, b);
            for (const auto& cf : { a, b })
            {
                if (cf.Opcode() == xenos::ControlFlowOpcode::Alloc &&
                    cf.Allocation() == xenos::AllocType::Memory)
                    found = true;
                if (cf.IsEnd()) return cache[hash] = found;
            }
        }
        return cache[hash] = found;
    }

    float UnpackXboxFloat16(uint16_t h)
    {
        const uint32_t sign = uint32_t(h >> 15) << 31;
        const uint32_t exp  = (h >> 10) & 0x1Fu;
        const uint32_t mant = h & 0x3FFu;
        uint32_t bits = 0;
        if (exp == 0)
        {
            if (mant != 0)
            {
                float v = std::ldexp(float(mant), -24);
                bits = sign | std::bit_cast<uint32_t>(v);
            }
            else bits = sign;
        }
        else
        {
            bits = sign | ((exp + 112u) << 23) | (mant << 13);
        }
        return std::bit_cast<float>(bits);
    }

    uint16_t PackXboxFloat16(float f)
    {
        const uint32_t bits = std::bit_cast<uint32_t>(f);
        const uint16_t sign = uint16_t((bits >> 16) & 0x8000u);
        const int32_t exp   = int32_t((bits >> 23) & 0xFFu) - 127 + 15;
        uint32_t mant       = (bits >> 13) & 0x3FFu;
        if (exp <= 0)
        {
            if (exp < -10) return sign;
            mant = ((bits & 0x7FFFFFu) | 0x800000u) >> (14 - exp);
            return uint16_t(sign | mant);
        }
        if (exp > 31) return uint16_t(sign | 0x7FFFu);
        return uint16_t(sign | (uint32_t(exp) << 10) | mant);
    }

    uint32_t EndianSwapWord(uint32_t raw, uint32_t endian)
    {
        switch (endian & 3u)
        {
        case 1: return ((raw & 0x00FF00FFu) << 8) | ((raw >> 8) & 0x00FF00FFu);
        case 2: return __builtin_bswap32(raw);
        case 3: return (raw << 16) | (raw >> 16);
        default: return raw;
        }
    }

#include "fast_memexport_9b32.inc"

    struct MemExportWorkerPool
    {
        // Two helper workers (3 participants total: GPURingConsumer + 2 workers) at
        // HighThreadPriority (USER_INITIATED) using lock-free generation-tagged atomic
        // chunk stealing so GPURingConsumer never stalls on preempted worker threads.
        enum : uint32_t { kWorkers = 2u };
        using SliceTrampoline = void (*)(uint32_t sliceIdx, int32_t r0, int32_t r1, void* ctx);
        std::mutex mtx;
        std::condition_variable cvWork;
        std::condition_variable cvDone;
        SliceTrampoline batchFn = nullptr;
        void* batchCtx = nullptr;
        int32_t batchEnd = 0;
        int32_t batchChunk = 8;
        int32_t batchTotalRows = 0;
        uint32_t gen = 1u;
        std::atomic<uint64_t> cursorGen{ 0 };
        std::atomic<int32_t> completedRows{ 0 };
        bool stop = false;
        std::vector<platform::GuestThread> threads;

        void DrainChunks(uint32_t sIdx, uint32_t myGen, int32_t end, int32_t chunk,
                         int32_t totalRows, SliceTrampoline fn, void* ctx)
        {
            uint64_t cur = cursorGen.load(std::memory_order_acquire);
            while (uint32_t(cur >> 32) == myGen)
            {
                const int32_t r0 = int32_t(uint32_t(cur));
                if (r0 >= end) break;
                const int32_t r1 = std::min(end, r0 + chunk);
                const uint64_t nextVal = (uint64_t(myGen) << 32) | uint32_t(r1);
                if (cursorGen.compare_exchange_weak(cur, nextVal,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_acquire))
                {
                    fn(sIdx, r0, r1, ctx);
                    const int32_t doneNow =
                        completedRows.fetch_add(r1 - r0, std::memory_order_acq_rel) + (r1 - r0);
                    if (doneNow >= totalRows && sIdx != 0u)
                    {
                        std::lock_guard<std::mutex> lk(mtx);
                        cvDone.notify_all();
                    }
                }
            }
        }

        MemExportWorkerPool()
        {
            threads.reserve(kWorkers);
            for (uint32_t idx = 0; idx < kWorkers; ++idx)
            {
                threads.emplace_back([this, idx] {
                    // The ring consumer (interactive) waits on these mid-frame: at a lower
                    // class they were woken late, on efficiency cores, and the caller ended
                    // up doing ~95% of the rows itself (MEMEXP-BATCH on iPhone).
                    platform::InteractiveThreadPriority();
                    char name[16];
                    std::snprintf(name, sizeof name, "MemExpW%u", idx + 1u);
                    platform::SetThreadName(name);
                    uint32_t seenGen = 0u;
                    std::unique_lock<std::mutex> lk(mtx);
                    while (!stop)
                    {
                        cvWork.wait(lk, [&] {
                            return stop || (gen != seenGen && batchFn != nullptr);
                        });
                        if (stop) break;
                        seenGen = gen;
                        const uint32_t myGen = seenGen;
                        const SliceTrampoline fn = batchFn;
                        void* const ctx = batchCtx;
                        const int32_t end = batchEnd;
                        const int32_t chunk = batchChunk;
                        const int32_t tot = batchTotalRows;
                        lk.unlock();
                        if (fn && ctx)
                            DrainChunks(idx + 1u, myGen, end, chunk, tot, fn, ctx);
                        lk.lock();
                    }
                });
            }
        }

        ~MemExportWorkerPool()
        {
            {
                std::lock_guard<std::mutex> lk(mtx);
                stop = true;
                cursorGen.store(0, std::memory_order_release);
                batchFn = nullptr;
                batchCtx = nullptr;
            }
            cvWork.notify_all();
            for (auto& t : threads)
                if (t.joinable()) t.join();
        }

        template <typename F>
        void Run4Slices(int32_t row0, int32_t row1, F&& fn)
        {
            const int32_t totalRows = row1 - row0;
            if (totalRows < 12 || row0 < 0)
            {
                fn(0u, row0, row1);
                return;
            }
            const int32_t chunk = std::max<int32_t>(2, (totalRows + 31) / 32); // finer tail: a late/slow worker holds <=2 rows
            auto tramp = +[](uint32_t sIdx, int32_t r0, int32_t r1, void* raw) {
                (*static_cast<std::remove_reference_t<F>*>(raw))(sIdx, r0, r1);
            };
            uint32_t myGen = 0u;
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (++gen == 0u) gen = 1u;
                myGen = gen;
                batchEnd = row1;
                batchChunk = chunk;
                batchTotalRows = totalRows;
                batchFn = tramp;
                batchCtx = static_cast<void*>(&fn);
                completedRows.store(0, std::memory_order_relaxed);
                cursorGen.store((uint64_t(myGen) << 32) | uint32_t(row0), std::memory_order_release);
            }
            if (totalRows >= 24) cvWork.notify_all();
            else cvWork.notify_one();

            const auto tDrain0 = std::chrono::steady_clock::now();
            DrainChunks(0u, myGen, row1, chunk, totalRows, tramp, static_cast<void*>(&fn));
            const auto tDrain1 = std::chrono::steady_clock::now();
            const int32_t callerDone = completedRows.load(std::memory_order_acquire);

            if (completedRows.load(std::memory_order_acquire) < totalRows)
            {
                for (uint32_t sp = 0; sp < 512 && completedRows.load(std::memory_order_acquire) < totalRows; ++sp)
                {
#if defined(__aarch64__)
                    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
                    __builtin_ia32_pause();
#endif
                }
                if (completedRows.load(std::memory_order_acquire) < totalRows)
                {
                    std::unique_lock<std::mutex> lk(mtx);
                    cvDone.wait(lk, [this, totalRows] {
                        return completedRows.load(std::memory_order_acquire) >= totalRows;
                    });
                }
            }
            {
                // Telemetry only: split of a memexport batch between caller compute and join wait.
                const double drainMs = std::chrono::duration<double, std::milli>(tDrain1 - tDrain0).count();
                const double joinMs  = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tDrain1).count();
                if (drainMs + joinMs > 4.0)
                    LOGW("[diag] MEMEXP-BATCH rows=%d callerRows=%d callerCompute=%.2fms joinWait=%.2fms",
                         int(totalRows), int(callerDone), drainMs, joinMs);
            }
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (++gen == 0u) gen = 1u;
                cursorGen.store(0, std::memory_order_release);
                batchFn = nullptr;
                batchCtx = nullptr;
            }
        }
    };

    bool ExecuteVertexMemExport(const gpu::DrawInitiator& draw, bool indexed, uint32_t dmaBase)
    {
        const uint32_t* words = g.shader[0].data();
        const size_t wordCount = g.shader[0].size();
        const uint32_t* psWords = g.shader[1].data();
        const size_t psWordCount = g.shader[1].size();
        const gpu::EdramMode edramMode = gpu::EdramMode(g.registers[gpu::RB_MODECONTROL] & 0x7);
        const bool hasVsMemExport = HasVertexMemExport(g.shaderHash[0], words, wordCount);
        const bool hasPsMemExport = (edramMode != gpu::EdramMode::DepthOnly) &&
                                    HasVertexMemExport(g.shaderHash[1], psWords, psWordCount);
        if (!hasVsMemExport && !hasPsMemExport) return false;

        static std::unordered_map<uint64_t, std::vector<xenos::ControlFlow>> s_flowCache;
        auto getCachedFlow = [](uint64_t hash, const uint32_t* prog, size_t nWords)
            -> const std::vector<xenos::ControlFlow>& {
            auto it = s_flowCache.find(hash);
            if (it != s_flowCache.end()) return it->second;
            std::vector<xenos::ControlFlow> unpacked;
            unpacked.reserve(16);
            for (size_t i = 0; i + 3 <= nWords && unpacked.size() < 512; i += 3)
            {
                xenos::ControlFlow a, b;
                xenos::UnpackControlFlow(prog[i], prog[i + 1], prog[i + 2], a, b);
                unpacked.push_back(a);
                if (a.IsEnd()) break;
                unpacked.push_back(b);
                if (b.IsEnd()) break;
            }
            return s_flowCache.emplace(hash, std::move(unpacked)).first->second;
        };

        const uint32_t vsConstBase = (g.registers[gpu::SQ_VS_CONST] & 0x1FFu) * 4u;
        const uint32_t count = std::min<uint32_t>(draw.IndexCount(), 65536u);
        const int32_t vgtOffset = int32_t(g.registers[0x2102]);
        const uint32_t indexVa = indexed ? kernel::FromPhysical(dmaBase & ~3u) : 0;
        const std::vector<xenos::ControlFlow> emptyFlow;
        const auto& flow = (hasVsMemExport && (!indexed || indexVa))
                               ? getCachedFlow(g.shaderHash[0], words, wordCount)
                               : emptyFlow;

        struct MemExpSliceDirty
        {
            uint32_t physMin = UINT32_MAX, physMax = 0;
            uint32_t vaMin = UINT32_MAX, vaMax = 0;
            bool wrote = false;
            uint32_t cachedPhysPage = UINT32_MAX;
            uint32_t cachedVaPage = 0;
        };

        static MemExportWorkerPool s_memExpPool;

        uint32_t dirtyPhysMin = UINT32_MAX;
        uint32_t dirtyPhysMax = 0;
        uint32_t dirtyVaMin = UINT32_MAX;
        uint32_t dirtyVaMax = 0;
        bool wroteAnyExport = false;
        MemExpSliceDirty mainSliceDirty{};

        auto mergeSliceDirty = [&](const MemExpSliceDirty& sd) {
            if (!sd.wrote) return;
            if (sd.physMin < dirtyPhysMin) dirtyPhysMin = sd.physMin;
            if (sd.physMax > dirtyPhysMax) dirtyPhysMax = sd.physMax;
            if (sd.vaMin < dirtyVaMin) dirtyVaMin = sd.vaMin;
            if (sd.vaMax > dirtyVaMax) dirtyVaMax = sd.vaMax;
            wroteAnyExport = true;
        };

        auto commitExportSlice = [&](const float eA[4], const float eM[5][4],
                                     uint8_t eMMask, MemExpSliceDirty& sd) {
            if (!eMMask) return;
            const uint32_t eax = std::bit_cast<uint32_t>(eA[0]);
            const uint32_t eay = std::bit_cast<uint32_t>(eA[1]);
            const uint32_t eaz = std::bit_cast<uint32_t>(eA[2]);
            const uint32_t eaw = std::bit_cast<uint32_t>(eA[3]);
            if ((eax >> 30) != 1u ||
                (eay & 0xFF800000u) != 0x4B000000u ||
                (eaz & 0xFF800000u) != 0x4B000000u)
                return;
            const uint32_t basePhys = (eax & 0x3FFFFFFFu) << 2;
            if (!basePhys) return;
            const uint32_t elemIndex = eay & 0x7FFFFFu;
            const uint32_t maxElems  = ((eaw & 0xFF800000u) == 0x4B000000u)
                                     ? (eaw & 0x7FFFFFu)
                                     : 0x7FFFFFu;
            const uint32_t endian    = eaz & 0x7u;
            const uint32_t format    = (eaz >> 8) & 0x3Fu;
            const bool isSigned      = ((eaz >> 16) & 1u) != 0;
            const bool isInteger     = ((eaz >> 17) & 3u) == 1u;

            for (uint32_t m = 0; m < 5; m++)
            {
                if (!(eMMask & (1u << m))) continue;
                if (elemIndex + m >= maxElems) continue;
                const float* v = eM[m];
                uint32_t out[4]{};
                uint32_t dwords = 1;
                uint32_t subBytes = 0;
                auto packComp = [&](float c, uint32_t width) -> uint32_t {
                    if (isSigned)
                    {
                        const float hi = float((1u << (width - 1)) - 1u);
                        const float lo = -float(1u << (width - 1));
                        const float s  = isInteger ? std::round(std::clamp(c, lo, hi))
                                                   : std::round(std::clamp(c, -1.0f, 1.0f) * hi);
                        return uint32_t(int32_t(s)) & ((width == 32) ? 0xFFFFFFFFu : ((1u << width) - 1u));
                    }
                    const float hi = float((uint64_t(1) << width) - 1u);
                    const float u  = isInteger ? std::round(std::clamp(c, 0.0f, hi))
                                               : std::round(std::clamp(c, 0.0f, 1.0f) * hi);
                    return uint32_t(u) & ((width == 32) ? 0xFFFFFFFFu : ((1u << width) - 1u));
                };
                switch (format)
                {
                case 2:  // 8
                case 8:  // 8_A
                case 9:  // 8_B
                case 39: // 32_AS_8
                    out[0] = packComp(v[0], 8);
                    subBytes = 1;
                    break;
                case 3:  // 1_5_5_5
                    out[0] = packComp(v[0], 5) | (packComp(v[1], 5) << 5) |
                             (packComp(v[2], 5) << 10) | (packComp(v[3], 1) << 15);
                    subBytes = 2;
                    break;
                case 4:  // 5_6_5
                    out[0] = packComp(v[0], 5) | (packComp(v[1], 6) << 5) |
                             (packComp(v[2], 5) << 11);
                    subBytes = 2;
                    break;
                case 5:  // 6_5_5
                    out[0] = packComp(v[0], 6) | (packComp(v[1], 5) << 6) |
                             (packComp(v[2], 5) << 11);
                    subBytes = 2;
                    break;
                case 10: // 8_8
                case 40: // 32_AS_8_8
                    out[0] = packComp(v[0], 8) | (packComp(v[1], 8) << 8);
                    subBytes = 2;
                    break;
                case 15: // 4_4_4_4
                    out[0] = packComp(v[0], 4) | (packComp(v[1], 4) << 4) |
                             (packComp(v[2], 4) << 8) | (packComp(v[3], 4) << 12);
                    subBytes = 2;
                    break;
                case 24: // 16
                case 27: // 16_EXPAND
                    out[0] = packComp(v[0], 16);
                    subBytes = 2;
                    break;
                case 30: // 16_FLOAT
                    out[0] = uint32_t(PackXboxFloat16(v[0]));
                    subBytes = 2;
                    break;
                case 6:  // 8_8_8_8
                case 14:
                case 50:
                case 62:
                    out[0] = packComp(v[0], 8) | (packComp(v[1], 8) << 8) |
                             (packComp(v[2], 8) << 16) | (packComp(v[3], 8) << 24);
                    dwords = 1;
                    break;
                case 7:  // 2_10_10_10
                case 54:
                    out[0] = packComp(v[0], 10) | (packComp(v[1], 10) << 10) |
                             (packComp(v[2], 10) << 20) | (packComp(v[3], 2) << 30);
                    dwords = 1;
                    break;
                case 25: // 16_16
                    out[0] = packComp(v[0], 16) | (packComp(v[1], 16) << 16);
                    dwords = 1;
                    break;
                case 26: // 16_16_16_16
                    out[0] = packComp(v[0], 16) | (packComp(v[1], 16) << 16);
                    out[1] = packComp(v[2], 16) | (packComp(v[3], 16) << 16);
                    dwords = 2;
                    break;
                case 31: // 16_16_FLOAT
                    out[0] = uint32_t(PackXboxFloat16(v[0])) | (uint32_t(PackXboxFloat16(v[1])) << 16);
                    dwords = 1;
                    break;
                case 32: // 16_16_16_16_FLOAT
                    out[0] = uint32_t(PackXboxFloat16(v[0])) | (uint32_t(PackXboxFloat16(v[1])) << 16);
                    out[1] = uint32_t(PackXboxFloat16(v[2])) | (uint32_t(PackXboxFloat16(v[3])) << 16);
                    dwords = 2;
                    break;
                case 33: // 32
                    out[0] = packComp(v[0], 32);
                    dwords = 1;
                    break;
                case 34: // 32_32
                    out[0] = packComp(v[0], 32);
                    out[1] = packComp(v[1], 32);
                    dwords = 2;
                    break;
                case 35: // 32_32_32_32
                    for (uint32_t c = 0; c < 4; c++) out[c] = packComp(v[c], 32);
                    dwords = 4;
                    break;
                case 36: // 32_FLOAT
                    out[0] = std::bit_cast<uint32_t>(v[0]);
                    dwords = 1;
                    break;
                case 37: // 32_32_FLOAT
                    out[0] = std::bit_cast<uint32_t>(v[0]);
                    out[1] = std::bit_cast<uint32_t>(v[1]);
                    dwords = 2;
                    break;
                case 57: // 32_32_32_FLOAT
                    for (uint32_t c = 0; c < 3; c++) out[c] = std::bit_cast<uint32_t>(v[c]);
                    dwords = 3;
                    break;
                case 38: // 32_32_32_32_FLOAT
                default:
                    for (uint32_t c = 0; c < 4; c++) out[c] = std::bit_cast<uint32_t>(v[c]);
                    dwords = 4;
                    break;
                }
                const uint32_t byteCount = subBytes ? subBytes : (dwords * 4u);
                const uint32_t phys = basePhys + (elemIndex + m) * byteCount;
                const uint32_t alignedPhys = subBytes ? (phys & ~(subBytes - 1u)) : (phys & ~3u);
                const uint32_t pagePhys = alignedPhys & ~0xFFFu;
                if (pagePhys != sd.cachedPhysPage)
                {
                    sd.cachedPhysPage = pagePhys;
                    sd.cachedVaPage = kernel::FromPhysical(pagePhys);
                }
                const uint32_t va = sd.cachedVaPage ? (sd.cachedVaPage + (alignedPhys & 0xFFFu)) : 0u;
                if (!va) continue;
                if (subBytes == 1)
                {
                    *GuestPtr<uint8_t>(va) = uint8_t(out[0] & 0xFFu);
                }
                else if (subBytes == 2)
                {
                    const uint16_t hw = (endian == 1u || endian == 2u)
                                            ? __builtin_bswap16(uint16_t(out[0] & 0xFFFFu))
                                            : uint16_t(out[0] & 0xFFFFu);
                    *GuestPtr<uint16_t>(va) = hw;
                }
                else
                {
                    for (uint32_t w = 0; w < dwords; w++)
                        *GuestPtr<uint32_t>(va + w * 4u) = EndianSwapWord(out[w], endian);
                }
                if (alignedPhys < sd.physMin) sd.physMin = alignedPhys;
                if (alignedPhys + byteCount > sd.physMax) sd.physMax = alignedPhys + byteCount;
                if (va < sd.vaMin) sd.vaMin = va;
                if (va + byteCount > sd.vaMax) sd.vaMax = va + byteCount;
                sd.wrote = true;
            }
        };

        auto commitExport = [&](const float eA[4], const float eM[5][4], uint8_t eMMask) {
            commitExportSlice(eA, eM, eMMask, mainSliceDirty);
            mergeSliceDirty(mainSliceDirty);
        };

        struct CachedMemExportTex
        {
            uint32_t d[6]{};
            uint64_t contentSig = 0;
            uint32_t width = 0, height = 0, format = 0;
            gpu::TextureData raw;
            std::vector<uint8_t> rgba8;
            bool ok = false;
        };
        static CachedMemExportTex s_texCache[32]{};
        static uint32_t s_texCacheNext = 0;

        struct PreparedMemExportSlot
        {
            bool ready = false;
            bool valid = false;
            bool isResolvedRgba8 = false;
            bool resolvedSwapRB = false;
            bool directGuest = false;
            bool directTiled = false;
            uint32_t width = 0, height = 0, format = 0;
            uint32_t uvWidth = 0, uvHeight = 0;
            uint32_t swz = 0;
            uint32_t directPitchBlocks = 0;
            uint32_t directRowBytes = 0;
            uint32_t directBppLog2 = 0;
            size_t directExtent = 0;
            gpu::TextureEndian directEndian = gpu::TextureEndian::None;
            gpu::TextureClamp clampX = gpu::TextureClamp::ClampToEdge;
            gpu::TextureClamp clampY = gpu::TextureClamp::ClampToEdge;
            bool signBiased[4]{};
            bool intNum = false;
            float expScale = 1.0f;
            const uint8_t* resolvedBytes = nullptr;
            const uint8_t* directHost = nullptr;
            CachedMemExportTex* cached = nullptr;
        };
        PreparedMemExportSlot preparedSlots[32]{};

        auto memExpIntScale = [](uint32_t fmt, uint32_t chan) noexcept -> float {
            switch (fmt)
            {
            case 15u: return 15.0f;
            case 4u:  return (chan == 1u) ? 63.0f : 31.0f;
            case 3u:  return (chan == 3u) ? 1.0f : 31.0f;
            case 7u:
            case 54u: return (chan == 3u) ? 3.0f : 1023.0f;
            case 24u:
            case 25u:
            case 26u: return 65535.0f;
            case 2u:
            case 6u:
            case 8u:
            case 9u:
            case 10u:
            case 14u:
            case 50u: return 255.0f;
            default:  return 1.0f;
            }
        };

        auto prepareSlot = [&](uint32_t slot, bool allowDirectGuest = false) -> const PreparedMemExportSlot& {
            slot &= 31u;
            PreparedMemExportSlot& ps = preparedSlots[slot];
            if (ps.ready) return ps;
            ps.ready = true;
            gpu::TextureFetch tf;
            for (uint32_t i = 0; i < 6; i++)
                tf.d[i] = g.registers[gpu::kConstantBaseFetch + slot * 6u + i];
            if (!tf.IsTexture() || !tf.BaseAddress()) return ps;
            ps.clampX = tf.ClampX();
            ps.clampY = tf.ClampY();
            ps.swz = tf.Swizzle();
            for (uint32_t c = 0; c < 4; c++)
                ps.signBiased[c] = (tf.Sign(c) == gpu::TextureSign::Biased);
            ps.intNum = (tf.d[3] & 1u) != 0u;
            const int32_t expAdj = xenos::SignExtend((tf.d[3] >> 13) & 0x3Fu, 6);
            ps.expScale = expAdj ? std::ldexp(1.0f, expAdj) : 1.0f;

            uint32_t resolvedW = 0, resolvedH = 0;
            bool resolvedSwapRB = false;
            const uint8_t* resolvedBytes = nullptr;
            bool rdOk = false;
            if (tf.Format() == 6 && Rendering())
            {
                const auto tRd0 = std::chrono::steady_clock::now();
                rdOk = vk::renderer::ReadResolvedRgba8(tf.BaseAddress(), resolvedW, resolvedH,
                                                       resolvedSwapRB, resolvedBytes);
                // Telemetry only: a CPU read of a GPU resolve can stall on the GPU.
                const double rdMs = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - tRd0).count();
                if (rdMs > 3.0)
                    LOGW("[diag] RESOLVE-READBACK-WAIT %.2fms base=%08X %ux%u ok=%d",
                         rdMs, tf.BaseAddress(), resolvedW, resolvedH, int(rdOk));
            }
            if (rdOk && resolvedBytes && resolvedW && resolvedH)
            {
                ps.valid = true;
                ps.isResolvedRgba8 = true;
                ps.resolvedSwapRB = resolvedSwapRB;
                ps.width = resolvedW;
                ps.height = resolvedH;
                ps.uvWidth = std::max(1u, tf.Width());
                ps.uvHeight = std::max(1u, tf.Height());
                ps.format = 6u;
                ps.resolvedBytes = resolvedBytes;
                return ps;
            }

            const uint32_t baseVa = kernel::FromPhysical(tf.BaseAddress());
            if (!baseVa) return ps;
            const uint8_t* baseHost = GuestPtr<uint8_t>(baseVa);
            const auto fmtInfo = gpu::TextureFormatOf(tf.Format());

            // Zero-allocation direct guest-RAM sampling for base-level 1D/2D dynamic
            // lighting tables in fastPs8d28 (avoids malloc + untiling the whole surface
            // 50x/frame when only a small scissor rect of light tiles is sampled).
            const uint32_t fmt = tf.Format();
            const bool isDirectFmt = (fmt == 38u || fmt == 37u || fmt == 36u ||
                                      fmt == 32u || fmt == 26u || fmt == 6u);
            const bool baseOnly = !(tf.MipAddress() && tf.MinMipLevel() > 0 &&
                                    tf.BaseAddress() == tf.MipAddress());
            if (allowDirectGuest && isDirectFmt && baseOnly && fmtInfo.known &&
                (tf.Dimension() == gpu::TextureDimension::D1 ||
                 tf.Dimension() == gpu::TextureDimension::D2OrStacked))
            {
                const uint32_t bytesPerBlock = fmtInfo.bitsPerBlock / 8u;
                const uint32_t bppLog2 = (bytesPerBlock == 16u) ? 4u : (bytesPerBlock == 8u) ? 3u : 2u;
                const uint32_t w = std::max(1u, tf.Width());
                const uint32_t h = std::max(1u, tf.Height());
                const uint32_t pitchTexels = tf.Pitch() ? tf.Pitch() : w;
                const uint32_t pitchBlocks = (pitchTexels + 31u) & ~31u;
                const uint32_t rowBytes = pitchBlocks * bytesPerBlock;
                const uint32_t sliceRows = (tf.Dimension() == gpu::TextureDimension::D1)
                                               ? 1u
                                               : (tf.Tiled() ? ((h + 31u) & ~31u) : h);
                const size_t extent = size_t(rowBytes) * sliceRows;
                if (uint64_t(baseVa) + extent <= 0x100000000ull)
                {
                    ps.valid = true;
                    ps.directGuest = true;
                    ps.directTiled = tf.Tiled();
                    ps.width = w;
                    ps.height = h;
                    ps.format = fmt;
                    ps.directPitchBlocks = pitchBlocks;
                    ps.directRowBytes = rowBytes;
                    ps.directBppLog2 = bppLog2;
                    ps.directExtent = extent;
                    ps.directEndian = tf.Endian();
                    ps.directHost = baseHost;
                    return ps;
                }
            }
            const uint32_t wBlocks = std::max(1u, (std::max(1u, tf.Width()) + fmtInfo.blockWidth - 1u) / fmtInfo.blockWidth);
            const uint32_t hBlocks = std::max(1u, (std::max(1u, tf.Height()) + fmtInfo.blockHeight - 1u) / fmtInfo.blockHeight);
            const uint32_t approxBytes = std::max(4u, (wBlocks * hBlocks * std::max(8u, fmtInfo.bitsPerBlock)) / 8u);
            const uint32_t wordCount = std::max(1u, std::min(approxBytes, 4096u) / 4u);
            const uint32_t* words = reinterpret_cast<const uint32_t*>(baseHost);
            uint64_t contentSig = 0xCBF29CE484222325ull;
            for (uint32_t s = 0; s < 8u; s++)
            {
                const uint32_t idx = (s * (wordCount - 1u)) / 7u;
                contentSig = (contentSig ^ words[idx]) * 0x100000001B3ull;
            }

            CachedMemExportTex* found = nullptr;
            for (auto& entry : s_texCache)
                if (entry.ok && entry.contentSig == contentSig && std::memcmp(entry.d, tf.d, sizeof tf.d) == 0)
                { found = &entry; break; }
            if (!found)
            {
                CachedMemExportTex& slotEntry = s_texCache[s_texCacheNext++ & 31u];
                std::memcpy(slotEntry.d, tf.d, sizeof tf.d);
                slotEntry.contentSig = contentSig;
                slotEntry.width = std::max(1u, tf.Width());
                slotEntry.height = std::max(1u, tf.Height());
                slotEntry.format = tf.Format();
                const uint32_t mipVa = tf.MipAddress() ? kernel::FromPhysical(tf.MipAddress()) : 0;
                slotEntry.raw = gpu::ReadTexture(tf, baseHost, mipVa ? GuestPtr<uint8_t>(mipVa) : nullptr);
                slotEntry.rgba8.clear();
                slotEntry.ok = slotEntry.raw.ok && !slotEntry.raw.levels.empty() && !slotEntry.raw.bytes.empty();
                if (slotEntry.ok && slotEntry.format != 38 && slotEntry.format != 37 &&
                    slotEntry.format != 36 && slotEntry.format != 32 && slotEntry.format != 31 &&
                    slotEntry.format != 30 && slotEntry.format != 26 && slotEntry.format != 25 &&
                    slotEntry.format != 24 && slotEntry.format != 10 && slotEntry.format != 6 &&
                    slotEntry.format != 2)
                    gpu::DecodeToRgba(slotEntry.raw, slotEntry.format, slotEntry.rgba8, 0);
                found = &slotEntry;
            }
            if (!found->ok) return ps;
            ps.valid = true;
            ps.width = found->width;
            ps.height = found->height;
            ps.format = found->format;
            ps.cached = found;
            return ps;
        };

        auto sampleTextureSlot = [&](uint32_t slot, float u, float v, bool unnorm,
                                     int32_t offX, int32_t offY, float out[4]) {
            out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f;
            const PreparedMemExportSlot& ps = prepareSlot(slot);
            if (!ps.valid) return;
            auto wrapC = [](int32_t c, uint32_t dim, gpu::TextureClamp mode) -> uint32_t {
                if (dim <= 1) return 0;
                if (mode == gpu::TextureClamp::Repeat) { int32_t m = c % int32_t(dim); return uint32_t(m < 0 ? m + int32_t(dim) : m); }
                return uint32_t(std::clamp<int32_t>(c, 0, int32_t(dim) - 1));
            };
            float rawC[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
            bool rawUnscaledInt = false;
            if (ps.isResolvedRgba8)
            {
                constexpr float kRounding = 1.5f / 1024.0f;
                const uint32_t uvW = (ps.uvWidth >= ps.width && ps.uvHeight == ps.height)
                                         ? ps.uvWidth
                                         : ps.width;
                const uint32_t uvH = (ps.uvWidth >= ps.width && ps.uvHeight == ps.height)
                                         ? ps.uvHeight
                                         : ps.height;
                float fx = unnorm ? (u + float(offX) * 0.5f + kRounding)
                                  : (u * float(uvW) + float(offX) * 0.5f + kRounding);
                float fy = unnorm ? (v + float(offY) * 0.5f + kRounding)
                                  : (v * float(uvH) + float(offY) * 0.5f + kRounding);
                if (!std::isfinite(fx)) fx = 0.0f;
                if (!std::isfinite(fy)) fy = 0.0f;
                const uint32_t ix = wrapC(int32_t(std::floor(fx)), ps.width, ps.clampX);
                const uint32_t iy = wrapC(int32_t(std::floor(fy)), ps.height, ps.clampY);
                const uint8_t* p = ps.resolvedBytes + (size_t(iy) * ps.width + ix) * 4u;
                if (ps.intNum)
                {
                    rawUnscaledInt = true;
                    rawC[0] = float(p[ps.resolvedSwapRB ? 2 : 0]);
                    rawC[1] = float(p[1]);
                    rawC[2] = float(p[ps.resolvedSwapRB ? 0 : 2]);
                    rawC[3] = float(p[3]);
                }
                else
                {
                    rawC[0] = float(p[ps.resolvedSwapRB ? 2 : 0]) * (1.0f / 255.0f);
                    rawC[1] = float(p[1]) * (1.0f / 255.0f);
                    rawC[2] = float(p[ps.resolvedSwapRB ? 0 : 2]) * (1.0f / 255.0f);
                    rawC[3] = float(p[3]) * (1.0f / 255.0f);
                }
            }
            else
            {
                const CachedMemExportTex* found = ps.cached;
                const uint32_t w = ps.width, h = ps.height;
                float fx = unnorm ? (u + float(offX) * 0.5f) : (u * float(w) + float(offX) * 0.5f - 0.5f);
                float fy = unnorm ? (v + float(offY) * 0.5f) : (v * float(h) + float(offY) * 0.5f - 0.5f);
                if (!std::isfinite(fx)) fx = 0.0f;
                if (!std::isfinite(fy)) fy = 0.0f;
                const uint32_t ix = wrapC(int32_t(std::floor(fx + 0.5f)), w, ps.clampX);
                const uint32_t iy = wrapC(int32_t(std::floor(fy + 0.5f)), h, ps.clampY);
                const uint32_t rowPixels = std::max(w, found->raw.levels[0].blocksWide);
                const uint8_t* bytes = found->raw.bytes.data() + found->raw.levels[0].offset;
                const size_t avail = found->raw.bytes.size() - found->raw.levels[0].offset;
                const size_t texelIdx = size_t(iy) * rowPixels + ix;
                switch (ps.format)
                {
                case 38: if ((texelIdx + 1) * 16 <= avail) std::memcpy(rawC, bytes + texelIdx * 16, 16); break;
                case 37: if ((texelIdx + 1) * 8 <= avail) std::memcpy(rawC, bytes + texelIdx * 8, 8); break;
                case 36: if ((texelIdx + 1) * 4 <= avail) std::memcpy(rawC, bytes + texelIdx * 4, 4); break;
                case 32: if ((texelIdx + 1) * 8 <= avail) { uint16_t h4[4]; std::memcpy(h4, bytes + texelIdx * 8, 8); for (int c = 0; c < 4; c++) rawC[c] = UnpackXboxFloat16(h4[c]); } break;
                case 31: if ((texelIdx + 1) * 4 <= avail) { uint16_t h2[2]; std::memcpy(h2, bytes + texelIdx * 4, 4); rawC[0] = UnpackXboxFloat16(h2[0]); rawC[1] = UnpackXboxFloat16(h2[1]); } break;
                case 30: if ((texelIdx + 1) * 2 <= avail) { uint16_t h1; std::memcpy(&h1, bytes + texelIdx * 2, 2); rawC[0] = UnpackXboxFloat16(h1); } break;
                case 26: if ((texelIdx + 1) * 8 <= avail) { uint16_t u4[4]; std::memcpy(u4, bytes + texelIdx * 8, 8); rawUnscaledInt = ps.intNum; for (int c = 0; c < 4; c++) rawC[c] = ps.intNum ? float(u4[c]) : (float(u4[c]) * (1.0f / 65535.0f)); } break;
                case 25: if ((texelIdx + 1) * 4 <= avail) { uint16_t u2[2]; std::memcpy(u2, bytes + texelIdx * 4, 4); rawUnscaledInt = ps.intNum; rawC[0] = ps.intNum ? float(u2[0]) : (float(u2[0]) * (1.0f / 65535.0f)); rawC[1] = ps.intNum ? float(u2[1]) : (float(u2[1]) * (1.0f / 65535.0f)); } break;
                case 24: if ((texelIdx + 1) * 2 <= avail) { uint16_t u1; std::memcpy(&u1, bytes + texelIdx * 2, 2); rawUnscaledInt = ps.intNum; rawC[0] = ps.intNum ? float(u1) : (float(u1) * (1.0f / 65535.0f)); } break;
                case 10: if ((texelIdx + 1) * 2 <= avail) { const uint8_t* p = bytes + texelIdx * 2; rawUnscaledInt = ps.intNum; rawC[0] = ps.intNum ? float(p[0]) : (float(p[0]) * (1.0f / 255.0f)); rawC[1] = ps.intNum ? float(p[1]) : (float(p[1]) * (1.0f / 255.0f)); } break;
                case 6:  if ((texelIdx + 1) * 4 <= avail) { const uint8_t* p = bytes + texelIdx * 4; rawUnscaledInt = ps.intNum; for (int c = 0; c < 4; c++) rawC[c] = ps.intNum ? float(p[c]) : (float(p[c]) * (1.0f / 255.0f)); } break;
                case 2:  if (texelIdx + 1 <= avail) { rawUnscaledInt = ps.intNum; rawC[0] = ps.intNum ? float(bytes[texelIdx]) : (float(bytes[texelIdx]) * (1.0f / 255.0f)); } break;
                default: if (!found->rgba8.empty()) { const size_t rIdx = (size_t(iy) * w + ix) * 4; if (rIdx + 4 <= found->rgba8.size()) for (int c = 0; c < 4; c++) rawC[c] = float(found->rgba8[rIdx + c]) * (1.0f / 255.0f); } break;
                }
            }
            for (uint32_t c = 0; c < 4; c++)
            {
                const uint32_t s = (ps.swz >> (3 * c)) & 7u;
                float vComp = 0.0f;
                if (s < 4u)
                {
                    if (rawUnscaledInt)
                    {
                        vComp = ps.signBiased[s] ? (rawC[s] * 2.0f - memExpIntScale(ps.format, s)) : rawC[s];
                    }
                    else
                    {
                        vComp = rawC[s];
                        if (ps.signBiased[s]) vComp = vComp * 2.0f - 1.0f;
                        if (ps.intNum) vComp *= memExpIntScale(ps.format, s);
                    }
                }
                else
                {
                    vComp = (s == 5u) ? 1.0f : 0.0f;
                }
                out[c] = vComp * ps.expScale;
            }
        };

        auto runInvocation = [&](const std::vector<xenos::ControlFlow>& progFlow,
                                 const uint32_t* progWords, size_t progWordCount,
                                 uint32_t constBase, float (&r)[64][4],
                                 float* outPos = nullptr,
                                 float* outInterp0 = nullptr,
                                 MemExpSliceDirty* sliceOut = nullptr) {
            auto emitExport = [&](const float ea[4], const float em[5][4], uint8_t mask) {
                if (sliceOut) commitExportSlice(ea, em, mask, *sliceOut);
                else commitExport(ea, em, mask);
            };
            float eA[4]{};
            float eM[5][4]{};
            uint8_t eMMask = 0;
            bool haveEA = false;
            bool pred = false;
            int32_t a0 = 0, aL = 0;
            float prevScalar = 0.0f;
            uint32_t lastFetchPhysDwords = 0;
            uint32_t lastFetchEndian = 0;
            uint32_t loopIter[4]{}, loopIds[4]{}, loopDepth = 0;
            auto updateAL = [&](uint32_t lid, uint32_t iter) {
                const uint32_t lc = g.registers[gpu::kConstantBaseLoop + (lid & 31u)];
                aL = std::clamp<int32_t>(int32_t(iter) * int32_t(int8_t((lc >> 16) & 0xFFu)) + int32_t(int8_t((lc >> 8) & 0xFFu)), -256, 256);
            };

            const uint32_t* constWords = &g.registers.values[gpu::kConstantBaseAlu + constBase];
            uint32_t pc = 0, steps = 0;
            while (pc < progFlow.size() && steps++ < 4096)
            {
                const xenos::ControlFlow& cf = progFlow[pc];
                const auto op = cf.Opcode();
                if (op == xenos::ControlFlowOpcode::Alloc)
                {
                    if (cf.Allocation() == xenos::AllocType::Memory && haveEA && eMMask)
                    {
                        emitExport(eA, eM, eMMask);
                        eMMask = 0;
                        haveEA = false;
                    }
                    pc++;
                    continue;
                }
                if (op == xenos::ControlFlowOpcode::LoopStart)
                {
                    if (loopDepth < 4)
                    {
                        const uint32_t lid = cf.LoopId();
                        loopIds[loopDepth] = lid;
                        if (!cf.IsRepeat()) loopIter[loopDepth] = 0;
                        if (loopIter[loopDepth] >= (g.registers[gpu::kConstantBaseLoop + (lid & 31u)] & 0xFFu))
                        { pc = cf.Target(); continue; }
                        updateAL(lid, loopIter[loopDepth]);
                        loopDepth++;
                    }
                    pc++;
                    continue;
                }
                if (op == xenos::ControlFlowOpcode::LoopEnd)
                {
                    if (loopDepth > 0)
                    {
                        const uint32_t inner = loopDepth - 1, lid = loopIds[inner], nextIter = ++loopIter[inner];
                        bool more = nextIter < (g.registers[gpu::kConstantBaseLoop + (lid & 31u)] & 0xFFu);
                        if (more && cf.IsPredicatedBreak() && pred == cf.LoopCondition()) more = false;
                        if (more) { updateAL(lid, nextIter); pc = cf.Target(); continue; }
                        loopDepth = inner;
                    }
                    pc++;
                    continue;
                }
                if (op == xenos::ControlFlowOpcode::CondJmp)
                {
                    bool take = cf.IsUnconditional();
                    if (!take && cf.IsPredicatedJump()) take = (pred == cf.JumpCondition());
                    else if (!take)
                    {
                        const uint32_t b = cf.JumpBoolAddress();
                        const bool bit = ((g.registers[gpu::kConstantBaseBool + (b >> 5)] >> (b & 31)) & 1u) != 0;
                        take = (bit == cf.JumpCondition());
                    }
                    pc = take ? cf.Target() : (pc + 1);
                    continue;
                }
                if (!cf.IsExec())
                {
                    if (cf.IsEnd()) break;
                    pc++;
                    continue;
                }
                bool execRun = true;
                if (op == xenos::ControlFlowOpcode::CondExec || op == xenos::ControlFlowOpcode::CondExecEnd)
                {
                    const uint32_t b = cf.BoolAddress();
                    const bool bit = ((g.registers[gpu::kConstantBaseBool + (b >> 5)] >> (b & 31)) & 1u) != 0;
                    execRun = (bit == cf.PredicateCondition());
                }
                else if (op == xenos::ControlFlowOpcode::CondExecPred ||
                         op == xenos::ControlFlowOpcode::CondExecPredEnd ||
                         op == xenos::ControlFlowOpcode::CondExecPredClean ||
                         op == xenos::ControlFlowOpcode::CondExecPredCleanEnd)
                {
                    execRun = (pred == cf.PredicateCondition());
                }

                if (execRun)
                {
                    for (uint32_t n = 0; n < cf.Count(); n++)
                    {
                        const size_t at = size_t(cf.Address() + n) * 3;
                        if (at + 3 > progWordCount) break;
                        if (cf.IsFetch(n))
                        {
                            xenos::Fetch f{ progWords[at], progWords[at + 1], progWords[at + 2] };
                            if (f.IsPredicated() && pred != f.PredicateCondition()) continue;
                            if (f.Opcode() == xenos::FetchOpcode::TextureFetch)
                            {
                                const float* src = r[f.SourceRegister() & 63];
                                const uint32_t tswz = f.TextureSourceSwizzle();
                                float fetched[4]{};
                                sampleTextureSlot(f.ConstantIndex() & 31u, src[tswz & 3u],
                                                  f.Dimension() == xenos::FetchDimension::D1 ? 0.0f : src[(tswz >> 2) & 3u],
                                                  f.CoordinatesUnnormalised(), f.OffsetX(), f.OffsetY(), fetched);
                                float* dst = r[f.DestRegister() & 63];
                                float next[4]{ dst[0], dst[1], dst[2], dst[3] };
                                for (uint32_t c = 0; c < 4; c++)
                                {
                                    const uint32_t sel = f.DestComponent(c);
                                    if (sel < 4) next[c] = fetched[sel];
                                    else if (sel == 4) next[c] = 0.0f;
                                    else if (sel == 5) next[c] = 1.0f;
                                }
                                std::memcpy(dst, next, sizeof next);
                                continue;
                            }
                            if (f.Opcode() != xenos::FetchOpcode::VertexFetch || !f.MustBeOne()) continue;
                            if (!f.IsMiniFetch())
                            {
                                const uint32_t slot = f.VertexFetchSlot();
                                if (slot >= 96) continue;
                                const uint32_t group = slot / 3, sub = slot % 3;
                                const uint32_t e0 = g.registers[gpu::kConstantBaseFetch + group * 6 + sub * 2];
                                const uint32_t e1 = g.registers[gpu::kConstantBaseFetch + group * 6 + sub * 2 + 1];
                                lastFetchPhysDwords = e0 >> 2;
                                lastFetchEndian = e1 & 3u;
                                const uint32_t idx = uint32_t(r[f.SourceRegister() & 63][f.SourceComponent()]);
                                lastFetchPhysDwords += idx * f.Stride();
                            }
                            const uint32_t addrDwords = uint32_t(int32_t(lastFetchPhysDwords) + f.Offset());
                            auto readVtxWord = [&](uint32_t wOff) -> uint32_t {
                                const uint32_t va = kernel::FromPhysical((addrDwords + wOff) * 4u);
                                if (!va) return 0;
                                return EndianSwapWord(*GuestPtr<uint32_t>(va), lastFetchEndian);
                            };
                            float fetched[4]{};
                            uint32_t compCount = 4;
                            const bool sgn = f.SignedComponents();
                            const bool isInt = f.IntegerComponents();
                            auto unpack = [&](uint32_t w, uint32_t bitOff, uint32_t width) -> float {
                                uint32_t fld = (w >> bitOff) & ((width == 32) ? 0xFFFFFFFFu : ((1u << width) - 1u));
                                float val = 0.0f;
                                if (sgn)
                                {
                                    int32_t sv = (width < 32) ? xenos::SignExtend(fld, width) : int32_t(fld);
                                    val = float(sv);
                                    if (!isInt) val /= float((uint64_t(1) << (width - 1)) - 1u);
                                }
                                else
                                {
                                    val = float(fld);
                                    if (!isInt) val /= float((uint64_t(1) << width) - 1u);
                                }
                                return val;
                            };
                            bool readsMem = false;
                            for (uint32_t c = 0; c < 4; c++) if (f.DestComponent(c) < 4) readsMem = true;
                            if (readsMem)
                            {
                                switch (f.VertexFormat())
                                {
                                case 6: { uint32_t w = readVtxWord(0); for (int c=0;c<4;c++) fetched[c]=unpack(w,c*8,8); compCount=4; break; }
                                case 7: { uint32_t w = readVtxWord(0); fetched[0]=unpack(w,0,10); fetched[1]=unpack(w,10,10); fetched[2]=unpack(w,20,10); fetched[3]=unpack(w,30,2); compCount=4; break; }
                                case 25:{ uint32_t w = readVtxWord(0); fetched[0]=unpack(w,0,16); fetched[1]=unpack(w,16,16); compCount=2; break; }
                                case 26:{ uint32_t w0 = readVtxWord(0), w1 = readVtxWord(1); fetched[0]=unpack(w0,0,16); fetched[1]=unpack(w0,16,16); fetched[2]=unpack(w1,0,16); fetched[3]=unpack(w1,16,16); compCount=4; break; }
                                case 31:{ uint32_t w = readVtxWord(0); fetched[0]=UnpackXboxFloat16(uint16_t(w)); fetched[1]=UnpackXboxFloat16(uint16_t(w>>16)); compCount=2; break; }
                                case 32:{ uint32_t w0 = readVtxWord(0), w1 = readVtxWord(1); fetched[0]=UnpackXboxFloat16(uint16_t(w0)); fetched[1]=UnpackXboxFloat16(uint16_t(w0>>16)); fetched[2]=UnpackXboxFloat16(uint16_t(w1)); fetched[3]=UnpackXboxFloat16(uint16_t(w1>>16)); compCount=4; break; }
                                case 33:{ fetched[0]=unpack(readVtxWord(0),0,32); compCount=1; break; }
                                case 34:{ fetched[0]=unpack(readVtxWord(0),0,32); fetched[1]=unpack(readVtxWord(1),0,32); compCount=2; break; }
                                case 35:{ for (int c=0;c<4;c++) fetched[c]=unpack(readVtxWord(c),0,32); compCount=4; break; }
                                case 36:{ fetched[0]=std::bit_cast<float>(readVtxWord(0)); compCount=1; break; }
                                case 37:{ fetched[0]=std::bit_cast<float>(readVtxWord(0)); fetched[1]=std::bit_cast<float>(readVtxWord(1)); compCount=2; break; }
                                case 57:{ for (int c=0;c<3;c++) fetched[c]=std::bit_cast<float>(readVtxWord(c)); compCount=3; break; }
                                case 38:
                                default:{ for (int c=0;c<4;c++) fetched[c]=std::bit_cast<float>(readVtxWord(c)); compCount=4; break; }
                                }
                                if (const int32_t expAdj = f.ExponentAdjust())
                                {
                                    const float scale = std::ldexp(1.0f, expAdj);
                                    for (uint32_t c = 0; c < compCount; c++) fetched[c] *= scale;
                                }
                            }
                            float* dst = r[f.DestRegister() & 63];
                            float next[4]{ dst[0], dst[1], dst[2], dst[3] };
                            for (uint32_t c = 0; c < 4; c++)
                            {
                                const uint32_t sel = f.DestComponent(c);
                                if (sel < 4) next[c] = (sel < compCount) ? fetched[sel] : 0.0f;
                                else if (sel == 4) next[c] = 0.0f;
                                else if (sel == 5) next[c] = 1.0f;
                            }
                            std::memcpy(dst, next, sizeof next);
                            continue;
                        }

                        xenos::Alu a{ progWords[at], progWords[at + 1], progWords[at + 2] };
                        if (a.IsPredicated() && pred != a.PredicateCondition()) continue;

                        auto loadSrc = [&](uint32_t si, float out[4]) {
                            const uint32_t reg = a.SourceRegister(si);
                            float raw[4]{};
                            if (a.SourceIsTemp(si))
                            {
                                int32_t idx = int32_t(reg & 0x3Fu);
                                if (reg & 0x40u) idx = (idx + aL) & 0x3F;
                                for (int c = 0; c < 4; c++)
                                {
                                    float v = r[idx][c];
                                    if (reg & 0x80u) v = std::fabs(v);
                                    raw[c] = v;
                                }
                            }
                            else
                            {
                                int32_t idx = int32_t(reg);
                                if (a.SourceConstantIsAddressed(si))
                                    idx += a.ConstantAddressUsesA0() ? a0 : aL;
                                idx = int32_t(uint32_t(idx) % 256u);
                                for (int c = 0; c < 4; c++)
                                {
                                    float v = std::bit_cast<float>(constWords[uint32_t(idx) * 4u + c]);
                                    if (a.AbsoluteConstants()) v = std::fabs(v);
                                    raw[c] = v;
                                }
                            }
                            const uint32_t swz = a.SourceSwizzle(si);
                            const bool neg = a.SourceNegate(si);
                            for (int c = 0; c < 4; c++)
                            {
                                float v = raw[a.SwizzledComponent(swz, c)];
                                out[c] = neg ? -v : v;
                            }
                        };

                        float s1[4]{}, s2[4]{}, s3[4]{};
                        const uint32_t vops = xenos::VectorOperandCount(a.Vector());
                        if (vops >= 1) loadSrc(1, s1);
                        if (vops >= 2) loadSrc(2, s2);
                        if (vops >= 3 || a.ScalarWriteMask() || a.Scalar() != xenos::ScalarOpcode::RetainPrev) loadSrc(3, s3);

                        float vres[4]{};
                        switch (a.Vector())
                        {
                        case xenos::VectorOpcode::Add: for (int c=0;c<4;c++) vres[c] = s1[c] + s2[c]; break;
                        case xenos::VectorOpcode::Mul: for (int c=0;c<4;c++) vres[c] = s1[c] * s2[c]; break;
                        case xenos::VectorOpcode::Max: for (int c=0;c<4;c++) vres[c] = (s1[c] >= s2[c]) ? s1[c] : s2[c]; break;
                        case xenos::VectorOpcode::Min: for (int c=0;c<4;c++) vres[c] = (s1[c] < s2[c]) ? s1[c] : s2[c]; break;
                        case xenos::VectorOpcode::Seq: for (int c=0;c<4;c++) vres[c] = (s1[c] == s2[c]) ? 1.0f : 0.0f; break;
                        case xenos::VectorOpcode::Sgt: for (int c=0;c<4;c++) vres[c] = (s1[c] > s2[c]) ? 1.0f : 0.0f; break;
                        case xenos::VectorOpcode::Sge: for (int c=0;c<4;c++) vres[c] = (s1[c] >= s2[c]) ? 1.0f : 0.0f; break;
                        case xenos::VectorOpcode::Sne: for (int c=0;c<4;c++) vres[c] = (s1[c] != s2[c]) ? 1.0f : 0.0f; break;
                        case xenos::VectorOpcode::Frc: for (int c=0;c<4;c++) vres[c] = s1[c] - std::floor(s1[c]); break;
                        case xenos::VectorOpcode::Trunc: for (int c=0;c<4;c++) vres[c] = std::trunc(s1[c]); break;
                        case xenos::VectorOpcode::Floor: for (int c=0;c<4;c++) vres[c] = std::floor(s1[c]); break;
                        case xenos::VectorOpcode::Mad: for (int c=0;c<4;c++) vres[c] = s1[c] * s2[c] + s3[c]; break;
                        case xenos::VectorOpcode::CndEq: for (int c=0;c<4;c++) vres[c] = (s1[c] == 0.0f) ? s2[c] : s3[c]; break;
                        case xenos::VectorOpcode::CndGe: for (int c=0;c<4;c++) vres[c] = (s1[c] >= 0.0f) ? s2[c] : s3[c]; break;
                        case xenos::VectorOpcode::CndGt: for (int c=0;c<4;c++) vres[c] = (s1[c] > 0.0f) ? s2[c] : s3[c]; break;
                        case xenos::VectorOpcode::Dp4: { float d = s1[0]*s2[0]+s1[1]*s2[1]+s1[2]*s2[2]+s1[3]*s2[3]; for (int c=0;c<4;c++) vres[c]=d; break; }
                        case xenos::VectorOpcode::Dp3: { float d = s1[0]*s2[0]+s1[1]*s2[1]+s1[2]*s2[2]; for (int c=0;c<4;c++) vres[c]=d; break; }
                        case xenos::VectorOpcode::Dp2Add: { float d = s1[0]*s2[0]+s1[1]*s2[1]+s3[2]; for (int c=0;c<4;c++) vres[c]=d; break; }
                        case xenos::VectorOpcode::Max4: { float d = std::max(std::max(s1[0], s1[1]), std::max(s1[2], s1[3])); for (int c=0;c<4;c++) vres[c]=d; break; }
                        case xenos::VectorOpcode::MaxA: a0 = int32_t(std::floor(std::clamp(s1[3], -256.0f, 255.0f) + 0.5f)); for (int c=0;c<4;c++) vres[c] = (s1[c] >= s2[c]) ? s1[c] : s2[c]; break;
                        default: break;
                        }
                        if (a.VectorClamp()) for (int c=0;c<4;c++) vres[c] = std::clamp(vres[c], 0.0f, 1.0f);

                        const float sx = s3[3];
                        const float sy = s3[vops == 3 ? 2 : 0];
                        float sScalar = prevScalar;
                        bool wroteScalar = true;
                        switch (a.Scalar())
                        {
                        case xenos::ScalarOpcode::Adds: sScalar = sx + sy; break;
                        case xenos::ScalarOpcode::AddsPrev: sScalar = sx + prevScalar; break;
                        case xenos::ScalarOpcode::Muls: sScalar = sx * sy; break;
                        case xenos::ScalarOpcode::MulsPrev: sScalar = sx * prevScalar; break;
                        case xenos::ScalarOpcode::Maxs: sScalar = (sx >= sy) ? sx : sy; break;
                        case xenos::ScalarOpcode::Mins: sScalar = (sx < sy) ? sx : sy; break;
                        case xenos::ScalarOpcode::Seqs: sScalar = (sx == 0.0f) ? 1.0f : 0.0f; break;
                        case xenos::ScalarOpcode::Sgts: sScalar = (sx > 0.0f) ? 1.0f : 0.0f; break;
                        case xenos::ScalarOpcode::Sges: sScalar = (sx >= 0.0f) ? 1.0f : 0.0f; break;
                        case xenos::ScalarOpcode::Snes: sScalar = (sx != 0.0f) ? 1.0f : 0.0f; break;
                        case xenos::ScalarOpcode::Frcs: sScalar = sx - std::floor(sx); break;
                        case xenos::ScalarOpcode::Truncs: sScalar = std::trunc(sx); break;
                        case xenos::ScalarOpcode::Floors: sScalar = std::floor(sx); break;
                        case xenos::ScalarOpcode::Exp: sScalar = std::exp2(sx); break;
                        case xenos::ScalarOpcode::Logc:
                        case xenos::ScalarOpcode::Log: sScalar = (sx > 0.0f) ? std::log2(sx) : -INFINITY; break;
                        case xenos::ScalarOpcode::Rcpc:
                        case xenos::ScalarOpcode::Rcpf:
                        case xenos::ScalarOpcode::Rcp: sScalar = (sx != 0.0f) ? (1.0f / sx) : 0.0f; break;
                        case xenos::ScalarOpcode::Rsqc:
                        case xenos::ScalarOpcode::Rsqf:
                        case xenos::ScalarOpcode::Rsq: sScalar = (sx > 0.0f) ? (1.0f / std::sqrt(sx)) : 0.0f; break;
                        case xenos::ScalarOpcode::MaxAs: a0 = int32_t(std::floor(std::clamp(sx, -256.0f, 255.0f) + 0.5f)); sScalar = (sx >= sy) ? sx : sy; break;
                        case xenos::ScalarOpcode::MaxAsf: a0 = int32_t(std::floor(std::clamp(sx, -256.0f, 255.0f))); sScalar = (sx >= sy) ? sx : sy; break;
                        case xenos::ScalarOpcode::Subs: sScalar = sx - sy; break;
                        case xenos::ScalarOpcode::SubsPrev: sScalar = sx - prevScalar; break;
                        case xenos::ScalarOpcode::SetpEq: pred = (sx == 0.0f); sScalar = pred ? 0.0f : 1.0f; break;
                        case xenos::ScalarOpcode::SetpNe: pred = (sx != 0.0f); sScalar = pred ? 0.0f : 1.0f; break;
                        case xenos::ScalarOpcode::SetpGt: pred = (sx > 0.0f); sScalar = pred ? 0.0f : 1.0f; break;
                        case xenos::ScalarOpcode::SetpGe: pred = (sx >= 0.0f); sScalar = pred ? 0.0f : 1.0f; break;
                        case xenos::ScalarOpcode::SetpClr: pred = false; sScalar = 1.0f; break;
                        case xenos::ScalarOpcode::Sqrt: sScalar = (sx >= 0.0f) ? std::sqrt(sx) : 0.0f; break;
                        case xenos::ScalarOpcode::Sin: sScalar = std::sin(sx); break;
                        case xenos::ScalarOpcode::Cos: sScalar = std::cos(sx); break;
                        case xenos::ScalarOpcode::RetainPrev: wroteScalar = false; break;
                        default:
                            if (uint32_t(a.Scalar()) >= 42 && uint32_t(a.Scalar()) <= 47)
                            {
                                const uint32_t swz = a.SourceSwizzle(3);
                                float tv = r[a.ScalarConstantFormTemp() & 63][a.SwizzledComponent(swz, 0)];
                                int32_t cidx = int32_t(a.SourceRegister(3));
                                if (a.SourceConstantIsAddressed(3))
                                    cidx += a.ConstantAddressUsesA0() ? a0 : aL;
                                cidx = int32_t(uint32_t(cidx) % 256u);
                                float cv = std::bit_cast<float>(constWords[uint32_t(cidx) * 4u + a.SwizzledComponent(swz, 3)]);
                                if (a.AbsoluteConstants()) { tv = std::fabs(tv); cv = std::fabs(cv); }
                                if (a.SourceNegate(3)) { tv = -tv; cv = -cv; }
                                if (a.Scalar() == xenos::ScalarOpcode::Mulsc0 || a.Scalar() == xenos::ScalarOpcode::Mulsc1) sScalar = cv * tv;
                                else if (a.Scalar() == xenos::ScalarOpcode::Addsc0 || a.Scalar() == xenos::ScalarOpcode::Addsc1) sScalar = cv + tv;
                                else sScalar = cv - tv;
                            }
                            else wroteScalar = false;
                            break;
                        }
                        if (a.ScalarClamp()) sScalar = std::clamp(sScalar, 0.0f, 1.0f);
                        if (wroteScalar) prevScalar = sScalar;

                        if (!a.IsExport())
                        {
                            const uint32_t vmask = a.VectorWriteMask();
                            if (vmask)
                            {
                                const uint32_t vd = (a.VectorDest() + (a.VectorDestRelative() ? aL : 0)) & 63;
                                for (int c=0;c<4;c++) if (vmask & (1u << c)) r[vd][c] = vres[c];
                            }
                            const uint32_t smask = a.ScalarWriteMask();
                            if (smask)
                            {
                                const uint32_t sd = (a.ScalarDest() + (a.ScalarDestRelative() ? aL : 0)) & 63;
                                for (int c=0;c<4;c++) if (smask & (1u << c)) r[sd][c] = sScalar;
                            }
                        }
                        else
                        {
                            const uint32_t dest = a.VectorDest();
                            float* target = nullptr;
                            if (dest == xenos::kExportMemoryAddress)
                            {
                                if (haveEA && eMMask) { emitExport(eA, eM, eMMask); eMMask = 0; }
                                target = eA;
                                haveEA = true;
                            }
                            else if (dest >= xenos::kExportMemoryFirst && dest <= xenos::kExportMemoryLast)
                            {
                                const uint32_t mi = dest - xenos::kExportMemoryFirst;
                                target = eM[mi];
                                eMMask |= uint8_t(1u << mi);
                            }
                            else if (dest == xenos::kExportPosition && outPos)
                            {
                                target = outPos;
                            }
                            else if (dest == 0 && outInterp0)
                            {
                                target = outInterp0;
                            }
                            if (target)
                            {
                                const uint32_t vm = a.VectorResultMask();
                                const uint32_t sm = a.ScalarResultMask();
                                const uint32_t zm = a.ConstantZeroMask();
                                const uint32_t om = a.ConstantOneMask();
                                for (int c = 0; c < 4; c++)
                                {
                                    if (vm & (1u << c)) target[c] = vres[c];
                                    if (sm & (1u << c)) target[c] = sScalar;
                                    if (zm & (1u << c)) target[c] = 0.0f;
                                    if (om & (1u << c)) target[c] = 1.0f;
                                }
                            }
                        }
                    }
                }
                if (cf.IsEnd()) break;
                pc++;
            }
            if (haveEA && eMMask) emitExport(eA, eM, eMMask);
        };

        if (!flow.empty())
        {
            const auto t0 = std::chrono::steady_clock::now();
            g.memExportVsCalls++;
            g.memExportVsVerts += count;
            {
                static std::unordered_set<uint64_t> s_loggedVsMemExp;
                if (s_loggedVsMemExp.insert(g.shaderHash[0]).second)
                {
                    LOGI("[diag] memexport-vs: shader=%016llx words=%zu count=%u",
                         (unsigned long long)g.shaderHash[0], wordCount, count);
                    if (env::Flag("BF3_DUMP_MEMEXPORT_UCODE"))
                    {
                        std::string hex;
                        for (size_t i = 0; i < wordCount; i++)
                        {
                            char b[16];
                            std::snprintf(b, sizeof b, "%s%08x", i ? " " : "", words[i]);
                            hex += b;
                        }
                        LOGI("[diag] memexport-vs-ucode %016llx: %s",
                             (unsigned long long)g.shaderHash[0], hex.c_str());
                    }
                }
            }

            // Native bit-exact fast-path for BF3's heavy 64-byte/vertex stream export
            // shader 0x502650e5418baacc (81 words, up to 69,632 vertices/frame).
            if (!hasPsMemExport && g.shaderHash[0] == 0x502650e5418baaccULL && wordCount == 81)
            {
                const uint32_t e0 = g.registers[gpu::kConstantBaseFetch + 31u * 6u + 4u];
                const uint32_t e1 = g.registers[gpu::kConstantBaseFetch + 31u * 6u + 5u];
                const uint32_t basePhysDwords = e0 >> 2;
                const uint32_t fetchEndian = e1 & 3u;
                const uint32_t* constWords = &g.registers.values[gpu::kConstantBaseAlu + vsConstBase];
                float c0[4]{}, c255[4]{};
                for (int c = 0; c < 4; ++c)
                {
                    c0[c]   = std::bit_cast<float>(constWords[c]);
                    c255[c] = std::bit_cast<float>(constWords[255u * 4u + c]);
                }

                MemExpSliceDirty vsSlices[4]{};
                auto runFast5026Slice = [&](uint32_t sliceIdx, int32_t vStart, int32_t vEnd) {
                    MemExpSliceDirty& sd = vsSlices[sliceIdx];
                    uint32_t srcPhysPage = UINT32_MAX;
                    uint32_t srcVaPage = 0;
                    auto readSrcDword = [&](uint32_t physByte) -> uint32_t {
                        const uint32_t pg = physByte & ~0xFFFu;
                        if (pg != srcPhysPage)
                        {
                            srcPhysPage = pg;
                            srcVaPage = kernel::FromPhysical(pg);
                        }
                        if (!srcVaPage) return 0u;
                        return EndianSwapWord(*GuestPtr<uint32_t>(srcVaPage + (physByte & 0xFFFu)), fetchEndian);
                    };

                    for (int32_t vi = vStart; vi < vEnd; ++vi)
                    {
                        const uint32_t uvi = uint32_t(vi);
                        const uint32_t vtxIndex = indexed
                            ? uint32_t(int32_t(draw.Index32()
                                  ? uint32_t(*GuestPtr<be32>(indexVa + uvi * 4u))
                                  : uint32_t(*GuestPtr<be16>(indexVa + uvi * 2u))) + vgtOffset)
                            : uint32_t(vi + vgtOffset);
                        const float r0Init = float(vtxIndex);
                        const uint32_t vtxPhysBase = (basePhysDwords + uint32_t(r0Init) * 16u) * 4u;

                        float eM0[5][4]{}, eM1[5][4]{};
                        for (uint32_t k = 0; k < 4u; ++k)
                        {
                            const uint32_t w0 = readSrcDword(vtxPhysBase + k * 8u);
                            const uint32_t w1 = readSrcDword(vtxPhysBase + k * 8u + 4u);
                            eM0[k][0] = float(w0 >> 16);
                            eM0[k][1] = float(w0 & 0xFFFFu);
                            eM0[k][2] = float(w1 >> 16);
                            eM0[k][3] = float(w1 & 0xFFFFu);
                        }
                        for (uint32_t k = 0; k < 4u; ++k)
                        {
                            const uint32_t w0 = readSrcDword(vtxPhysBase + 32u + k * 8u);
                            const uint32_t w1 = readSrcDword(vtxPhysBase + 32u + k * 8u + 4u);
                            eM1[k][0] = float(w0 >> 16);
                            eM1[k][1] = float(w0 & 0xFFFFu);
                            eM1[k][2] = float(w1 >> 16);
                            eM1[k][3] = float(w1 & 0xFFFFu);
                        }

                        const float s0 = c255[3] * r0Init;
                        const float eA0[4] = {
                            s0 * c255[0] + c0[0],
                            s0 * c255[1] + c0[1],
                            s0 * c255[0] + c0[2],
                            s0 * c255[0] + c0[3],
                        };
                        commitExportSlice(eA0, eM0, 0x0Fu, sd);

                        const float s1 = c255[2] + s0;
                        const float eA1[4] = {
                            s1 * c255[0] + c0[0],
                            s1 * c255[1] + c0[1],
                            s1 * c255[0] + c0[2],
                            s1 * c255[0] + c0[3],
                        };
                        commitExportSlice(eA1, eM1, 0x0Fu, sd);
                    }
                };

                if (count >= 128u)
                    s_memExpPool.Run4Slices(0, int32_t(count), runFast5026Slice);
                else
                    runFast5026Slice(0u, 0, int32_t(count));

                for (const MemExpSliceDirty& sd : vsSlices) mergeSliceDirty(sd);
            }
            else
            {
                bool vsUsesTexFetch = false;
                if (count >= 256u)
                {
                    for (const xenos::ControlFlow& cf : flow)
                    {
                        if (!cf.IsExec()) continue;
                        for (uint32_t n = 0; n < cf.Count(); ++n)
                        {
                            if (!cf.IsFetch(n)) continue;
                            const size_t at = size_t(cf.Address() + n) * 3;
                            if (at + 3 <= wordCount)
                            {
                                xenos::Fetch f{ words[at], words[at + 1], words[at + 2] };
                                if (f.Opcode() == xenos::FetchOpcode::TextureFetch)
                                {
                                    vsUsesTexFetch = true;
                                    break;
                                }
                            }
                        }
                        if (vsUsesTexFetch) break;
                    }
                }
                if (count >= 256u && !vsUsesTexFetch)
                {
                    MemExpSliceDirty vsSlices[4]{};
                    s_memExpPool.Run4Slices(0, int32_t(count), [&](uint32_t sliceIdx, int32_t vStart, int32_t vEnd) {
                        MemExpSliceDirty& sd = vsSlices[sliceIdx];
                        for (int32_t vi = vStart; vi < vEnd; ++vi)
                        {
                            const uint32_t uvi = uint32_t(vi);
                            const uint32_t vtxIndex = indexed
                                ? uint32_t(int32_t(draw.Index32()
                                      ? uint32_t(*GuestPtr<be32>(indexVa + uvi * 4u))
                                      : uint32_t(*GuestPtr<be16>(indexVa + uvi * 2u))) + vgtOffset)
                                : uint32_t(vi + vgtOffset);
                            float r[64][4]{};
                            r[0][0] = float(vtxIndex);
                            runInvocation(flow, words, wordCount, vsConstBase, r, nullptr, nullptr, &sd);
                        }
                    });
                    for (const MemExpSliceDirty& sd : vsSlices) mergeSliceDirty(sd);
                }
                else
                {
                    for (uint32_t vi = 0; vi < count; vi++)
                    {
                        const uint32_t vtxIndex = indexed
                            ? uint32_t(int32_t(draw.Index32() ? uint32_t(*GuestPtr<be32>(indexVa + vi * 4u))
                                                              : uint32_t(*GuestPtr<be16>(indexVa + vi * 2u))) + vgtOffset)
                            : uint32_t(int32_t(vi) + vgtOffset);
                        float r[64][4]{};
                        r[0][0] = float(vtxIndex);
                        runInvocation(flow, words, wordCount, vsConstBase, r);
                    }
                }
            }
            const uint64_t vsNs = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0).count());
            g.memExportVsNs += vsNs;
            bf3::ftrace::NoteMemExportVs(g.shaderHash[0], count, vsNs / 1000u,
                                         dirtyPhysMin == UINT32_MAX ? 0u : dirtyPhysMin, dirtyPhysMax);
        }

        if (hasPsMemExport)
        {
            const auto tPs0 = std::chrono::steady_clock::now();
            const uint64_t prevPsPixels = g.memExportPsPixels;
            int32_t lastBoxW = 0, lastBoxH = 0;
            g.memExportPsCalls++;
            g.lastMemExportPsHash = g.shaderHash[1];
            const auto& psFlow = getCachedFlow(g.shaderHash[1], psWords, psWordCount);
            const auto& vsFlow = (!flow.empty())
                                     ? flow
                                     : ((wordCount >= 6 && (!indexed || indexVa))
                                            ? getCachedFlow(g.shaderHash[0], words, wordCount)
                                            : emptyFlow);
            if (!psFlow.empty())
            {
                const uint32_t rawTl = g.registers[gpu::PA_SC_WINDOW_SCISSOR_TL];
                const gpu::ScissorCorner tl{ rawTl }, br{ g.registers[gpu::PA_SC_WINDOW_SCISSOR_BR] };
                int32_t scX0 = int32_t(tl.X()), scY0 = int32_t(tl.Y());
                int32_t scX1 = int32_t(br.X()), scY1 = int32_t(br.Y());
                if ((rawTl & 0x80000000u) == 0)
                {
                    const uint32_t wo = g.registers[gpu::PA_SC_WINDOW_OFFSET];
                    const int32_t ox = (int32_t(wo << 17)) >> 17, oy = (int32_t((wo >> 16) << 17)) >> 17;
                    scX0 += ox; scY0 += oy; scX1 += ox; scY1 += oy;
                }
                scX0 = std::clamp(scX0, 0, 2048); scY0 = std::clamp(scY0, 0, 2048);
                scX1 = std::clamp(scX1, scX0, 2048); scY1 = std::clamp(scY1, scY0, 2048);

                const gpu::ViewportControl vc{ g.registers[gpu::PA_CL_VTE_CNTL] };
                const float xs = vc.XScale() ? std::bit_cast<float>(g.registers[gpu::PA_CL_VPORT_XSCALE]) : 1.0f;
                const float xo = vc.XOffset() ? std::bit_cast<float>(g.registers[gpu::PA_CL_VPORT_XSCALE + 1]) : 0.0f;
                const float ys = vc.YScale() ? std::bit_cast<float>(g.registers[gpu::PA_CL_VPORT_XSCALE + 2]) : 1.0f;
                const float yo = vc.YOffset() ? std::bit_cast<float>(g.registers[gpu::PA_CL_VPORT_XSCALE + 3]) : 0.0f;
                float vtxOffX = 0.0f, vtxOffY = 0.0f;
                if ((g.registers[gpu::PA_SU_SC_MODE_CNTL] >> 16) & 1u)
                {
                    const uint32_t wo = g.registers[gpu::PA_SC_WINDOW_OFFSET];
                    vtxOffX = float((int32_t(wo << 17)) >> 17);
                    vtxOffY = float((int32_t((wo >> 16) << 17)) >> 17);
                }

                const uint32_t psConstBase = (g.registers[gpu::SQ_PS_CONST] & 0x1FFu) * 4u;
                const bool paramGenEn = ((g.registers[gpu::SQ_PROGRAM_CNTL] >> 18) & 1u) != 0;
                const uint32_t paramGenReg = (g.registers[gpu::SQ_CONTEXT_MISC] >> 8) & 0xFFu;
                float vposOffX = 0.0f, vposOffY = 0.0f;
                if (((g.registers[gpu::PA_SU_SC_MODE_CNTL] >> 16) & 1u) &&
                    !((g.registers[gpu::SQ_CONTEXT_MISC] >> 2) & 1u))
                {
                    vposOffX = vtxOffX;
                    vposOffY = vtxOffY;
                }

                const bool fastPs8d28 = (g.shaderHash[1] == 0x8d28a666d2f0a3baULL && psWordCount == 114);
                const bool fastPs9b32 = (g.shaderHash[1] == 0x9b32e83bba21df3dULL && psWordCount == 756);
                float c0[4]{}, c1[4]{}, c251[4]{}, c252[4]{}, c253[4]{}, c254[4]{}, c255[4]{};
                float rcpC0x = 0.0f, rcpC0y = 0.0f;
                float r3x = 0.0f, r3y = 0.0f, r3z = 0.0f, r3w = 0.0f;
                float uOff_1z = 0.0f, uOff_1w = 0.0f, uOff_2x = 0.0f, uOff_2z = 0.0f;
                if (fastPs8d28 || fastPs9b32)
                {
                    auto rdC = [&](uint32_t idx, float dst[4]) {
                        for (uint32_t c = 0; c < 4; c++)
                            dst[c] = std::bit_cast<float>(g.registers[gpu::kConstantBaseAlu + psConstBase + idx * 4u + c]);
                    };
                    rdC(0, c0); rdC(1, c1); rdC(253, c253); rdC(254, c254); rdC(255, c255);
                    if (fastPs8d28)
                    {
                        rcpC0y = (c0[1] != 0.0f) ? (1.0f / c0[1]) : 0.0f;
                        rcpC0x = (c0[0] != 0.0f) ? (1.0f / c0[0]) : 0.0f;
                        r3x = rcpC0x * c253[0];
                        r3y = rcpC0y * c253[0];
                        r3z = rcpC0x * c253[1];
                        r3w = rcpC0x * c253[2];
                        uOff_1z = rcpC0x * c254[0];
                        uOff_1w = rcpC0x * c254[1];
                        uOff_2x = rcpC0x * c254[2];
                        uOff_2z = rcpC0x * c254[3];
                        prepareSlot(0, true);
                    }
                    else
                    {
                        rdC(251, c251);
                        rdC(252, c252);
                        prepareSlot(0);
                        prepareSlot(1);
                    }
                }

                if (!vsFlow.empty() && count >= 3 && count <= 96)
                {
                    const uint32_t step = (draw.PrimitiveType() == 0x0D) ? 4u : 3u;
                    for (uint32_t baseV = 0; baseV + step <= count; baseV += step)
                    {
                        float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
                        float vx[4]{}, vy[4]{}, vInterp[4][4]{};
                        bool valid = true;
                        for (uint32_t k = 0; k < step; k++)
                        {
                            const uint32_t vi = baseV + k;
                            const uint32_t vtxIndex = indexed
                                ? uint32_t(int32_t(draw.Index32() ? uint32_t(*GuestPtr<be32>(indexVa + vi * 4u))
                                                                  : uint32_t(*GuestPtr<be16>(indexVa + vi * 2u))) + vgtOffset)
                                : uint32_t(int32_t(vi) + vgtOffset);
                            float vr[64][4]{}, oPos[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
                            vr[0][0] = float(vtxIndex);
                            runInvocation(vsFlow, words, wordCount, vsConstBase, vr, oPos, vInterp[k]);
                            float sx = oPos[0], sy = oPos[1];
                            if (vc.XScale() || vc.YScale())
                            {
                                const float invW = (std::fabs(oPos[3]) > 1e-12f) ? (1.0f / oPos[3]) : 1.0f;
                                sx = (vc.XScale() ? (oPos[0] * invW * xs) : oPos[0]) + xo;
                                sy = (vc.YScale() ? (oPos[1] * invW * ys) : oPos[1]) + yo;
                            }
                            sx += vtxOffX;
                            sy += vtxOffY;
                            if (!std::isfinite(sx) || !std::isfinite(sy)) { valid = false; break; }
                            vx[k] = sx;
                            vy[k] = sy;
                            minX = std::min(minX, sx); maxX = std::max(maxX, sx);
                            minY = std::min(minY, sy); maxY = std::max(maxY, sy);
                        }
                        if (!valid) continue;
                        const int32_t x0 = std::max(int32_t(std::floor(minX + 0.01f)), scX0);
                        const int32_t y0 = std::max(int32_t(std::floor(minY + 0.01f)), scY0);
                        const int32_t x1 = std::min(int32_t(std::floor(maxX + 0.99f)), scX1);
                        const int32_t y1 = std::min(int32_t(std::floor(maxY + 0.99f)), scY1);
                        if (x1 <= x0 || y1 <= y0 || (x1 - x0) * (y1 - y0) > 65536) continue;
                        lastBoxW = x1 - x0;
                        lastBoxH = y1 - y0;
                        {
                            static std::unordered_set<uint64_t> s_loggedPsMemExp;
                            if (s_loggedPsMemExp.insert(g.shaderHash[1]).second)
                            {
                                LOGI("[diag] memexport-ps: shader=%016llx words=%zu fast=%d vs=%016llx box=%dx%d (%d px)",
                                     (unsigned long long)g.shaderHash[1], psWordCount, int(fastPs8d28 || fastPs9b32),
                                     (unsigned long long)g.shaderHash[0],
                                     int(x1 - x0), int(y1 - y0), int((x1 - x0) * (y1 - y0)));
                                if (env::Flag("BF3_DUMP_MEMEXPORT_UCODE"))
                                {
                                    std::string hex;
                                    for (size_t i = 0; i < psWordCount; i++)
                                    {
                                        char b[16];
                                        std::snprintf(b, sizeof b, "%s%08x", i ? " " : "", psWords[i]);
                                        hex += b;
                                    }
                                    LOGI("[diag] memexport-ps-ucode %016llx: %s",
                                         (unsigned long long)g.shaderHash[1], hex.c_str());
                                }
                            }
                        }
                        const float det = (vx[1] - vx[0]) * (vy[2] - vy[0]) -
                                          (vx[2] - vx[0]) * (vy[1] - vy[0]);
                        const float invDet = (std::fabs(det) > 1e-6f) ? (1.0f / det) : 0.0f;

                        using PsSliceDirty = MemExpSliceDirty;

                        // Parallelize 64x64 (4096 px) DXT5 terrain compression across 4 performance-core
                        // slices so MemExportPS spikes drop by ~3.5x with zero per-frame allocations.
                        if (fastPs9b32 && (y1 - y0) >= 16 && (x1 - x0) * (y1 - y0) >= 1024)
                        {
                            using SliceDirty = PsSliceDirty;

                            auto executePs9b32WithBytes = [&](const uint8_t* resBytes, uint32_t resW,
                                                              uint32_t resH, bool resSwapRB,
                                                              bool isDeferred) {
                                const auto tVt0 = std::chrono::steady_clock::now();
                                gpu::TextureFetch tf0Diag{}, tf1Diag{};
                                for (uint32_t i = 0; i < 6; i++)
                                {
                                    tf0Diag.d[i] = g.registers[gpu::kConstantBaseFetch + i];
                                    tf1Diag.d[i] = g.registers[gpu::kConstantBaseFetch + 6u + i];
                                }
                                uint32_t minRgba = 0xFFFFFFFFu, maxRgba = 0u, nzSamples = 0u, totSamples = 0u;
                                if (resBytes && resW && resH)
                                {
                                    bool ps0HasSignal = false;
                                    const size_t totalBytes = size_t(resW) * resH * 4u;
                                    for (size_t i = 0; i + 3 < totalBytes; i += 16)
                                    {
                                        const uint8_t rB = resBytes[i + (resSwapRB ? 2u : 0u)];
                                        const uint8_t gB = resBytes[i + 1u];
                                        const uint8_t bB = resBytes[i + (resSwapRB ? 0u : 2u)];
                                        const uint8_t aB = resBytes[i + 3u];
                                        totSamples++;
                                        if ((rB | gB | bB | aB) != 0u)
                                        {
                                            ps0HasSignal = true;
                                            nzSamples++;
                                        }
                                        minRgba = (std::min<uint32_t>(minRgba & 0xFFu, rB)) |
                                                  (std::min<uint32_t>((minRgba >> 8) & 0xFFu, gB) << 8) |
                                                  (std::min<uint32_t>((minRgba >> 16) & 0xFFu, bB) << 16) |
                                                  (std::min<uint32_t>((minRgba >> 24) & 0xFFu, aB) << 24);
                                        maxRgba = (std::max<uint32_t>(maxRgba & 0xFFu, rB)) |
                                                  (std::max<uint32_t>((maxRgba >> 8) & 0xFFu, gB) << 8) |
                                                  (std::max<uint32_t>((maxRgba >> 16) & 0xFFu, bB) << 16) |
                                                  (std::max<uint32_t>((maxRgba >> 24) & 0xFFu, aB) << 24);
                                    }
                                    if (!ps0HasSignal)
                                    {
                                        LOGI("[diag] terrain-vt: blocked all-zero 256x256->DXT5 export (deferred=%d slot0=%08X)",
                                             int(isDeferred), tf0Diag.BaseAddress());
                                        bf3::ftrace::NoteTerrainVtCompress(
                                            isDeferred, true, tf0Diag.BaseAddress(), resW, resH,
                                            tf1Diag.BaseAddress(), tf1Diag.Format(), 0u, 0u,
                                            minRgba, maxRgba, 0u, 0u);
                                        return;
                                    }
                                }

                                const PreparedMemExportSlot ps0Local = [&] {
                                    PreparedMemExportSlot s = preparedSlots[0];
                                    if (resBytes && resW && resH)
                                    {
                                        s.valid = true;
                                        s.isResolvedRgba8 = true;
                                        s.resolvedSwapRB = resSwapRB;
                                        s.width = resW;
                                        s.height = resH;
                                        s.resolvedBytes = resBytes;
                                    }
                                    return s;
                                }();

                                auto runRows9b32 = [&](int32_t rowStart, int32_t rowEnd, SliceDirty& sd) {
                                    uint32_t locPhysPage = UINT32_MAX, locVaPage = 0;
                                    auto commitLocal = [&](const float eA[4], const float eM[5][4], uint8_t eMMask) {
                                        if (!eMMask) return;
                                        const uint32_t eax = std::bit_cast<uint32_t>(eA[0]);
                                        const uint32_t eay = std::bit_cast<uint32_t>(eA[1]);
                                        const uint32_t eaz = std::bit_cast<uint32_t>(eA[2]);
                                        const uint32_t eaw = std::bit_cast<uint32_t>(eA[3]);
                                        if ((eax >> 30) != 1u ||
                                            (eay & 0xFF800000u) != 0x4B000000u ||
                                            (eaz & 0xFF800000u) != 0x4B000000u)
                                            return;
                                        const uint32_t basePhys = (eax & 0x3FFFFFFFu) << 2;
                                        if (!basePhys) return;
                                        const uint32_t elemIndex = eay & 0x7FFFFFu;
                                        const uint32_t maxElems  = ((eaw & 0xFF800000u) == 0x4B000000u)
                                                                 ? (eaw & 0x7FFFFFu)
                                                                 : 0x7FFFFFu;
                                        const uint32_t endian    = eaz & 0x7u;
                                        const uint32_t format    = (eaz >> 8) & 0x3Fu;
                                        const uint32_t dwords    = (format == 26 || format == 32 || format == 34 || format == 37) ? 2u : 4u;
                                        const uint32_t byteCount = dwords * 4u;
                                        for (uint32_t m = 0; m < 2; m++)
                                        {
                                            if (!(eMMask & (1u << m))) continue;
                                            if (elemIndex + m >= maxElems) continue;
                                            const float* v = eM[m];
                                            uint32_t out[4]{};
                                            if (format == 26)
                                            {
                                                auto p16 = [](float c) noexcept -> uint32_t {
                                                    const float u = std::round(std::clamp(c, 0.0f, 65535.0f));
                                                    return uint32_t(u) & 0xFFFFu;
                                                };
                                                out[0] = p16(v[0]) | (p16(v[1]) << 16);
                                                out[1] = p16(v[2]) | (p16(v[3]) << 16);
                                            }
                                            else
                                            {
                                                for (uint32_t w = 0; w < dwords; w++)
                                                    out[w] = std::bit_cast<uint32_t>(v[w]);
                                            }
                                            const uint32_t phys = basePhys + (elemIndex + m) * byteCount;
                                            const uint32_t alignedPhys = phys & ~3u;
                                            const uint32_t pagePhys = alignedPhys & ~0xFFFu;
                                            if (pagePhys != locPhysPage)
                                            {
                                                locPhysPage = pagePhys;
                                                locVaPage = kernel::FromPhysical(pagePhys);
                                            }
                                            const uint32_t va = locVaPage ? (locVaPage + (alignedPhys & 0xFFFu)) : 0u;
                                            if (!va) continue;
                                            for (uint32_t w = 0; w < dwords; w++)
                                                *GuestPtr<uint32_t>(va + w * 4u) = EndianSwapWord(out[w], endian);
                                            if (alignedPhys < sd.physMin) sd.physMin = alignedPhys;
                                            if (alignedPhys + byteCount > sd.physMax) sd.physMax = alignedPhys + byteCount;
                                            if (va < sd.vaMin) sd.vaMin = va;
                                            if (va + byteCount > sd.vaMax) sd.vaMax = va + byteCount;
                                            sd.wrote = true;
                                        }
                                    };
                                    auto fastFloorI = [](float x) noexcept -> int32_t {
                                        const int32_t i = int32_t(x);
                                        return i - (float(i) > x ? 1 : 0);
                                    };
                                    auto wrapFast = [](int32_t c, uint32_t dim, gpu::TextureClamp mode) noexcept -> uint32_t {
                                        if (dim <= 1) return 0;
                                        if (mode == gpu::TextureClamp::Repeat)
                                        {
                                            if ((dim & (dim - 1u)) == 0u) return uint32_t(c) & (dim - 1u);
                                            int32_t m = c % int32_t(dim);
                                            return uint32_t(m < 0 ? m + int32_t(dim) : m);
                                        }
                                        return uint32_t(std::clamp<int32_t>(c, 0, int32_t(dim) - 1));
                                    };
                                    auto sampleSlot1R = [&](float u, float v) -> float {
                                        const PreparedMemExportSlot& ps1 = preparedSlots[1];
                                        if (ps1.valid && !ps1.isResolvedRgba8 && ps1.cached)
                                        {
                                            const CachedMemExportTex* found = ps1.cached;
                                            const uint32_t w = ps1.width, h = ps1.height;
                                            float fx = u * float(w);
                                            float fy = v * float(h);
                                            if (!std::isfinite(fx)) fx = 0.0f;
                                            if (!std::isfinite(fy)) fy = 0.0f;
                                            const uint32_t ix = wrapFast(fastFloorI(fx), w, ps1.clampX);
                                            const uint32_t iy = wrapFast(fastFloorI(fy), h, ps1.clampY);
                                            const uint32_t rowPixels = std::max(w, found->raw.levels[0].blocksWide);
                                            const uint8_t* bytes = found->raw.bytes.data() + found->raw.levels[0].offset;
                                            const size_t avail = found->raw.bytes.size() - found->raw.levels[0].offset;
                                            const size_t texelIdx = size_t(iy) * rowPixels + ix;
                                            const uint32_t s0 = ps1.swz & 7u;
                                            if (s0 < 4u && ps1.format == 36 && (texelIdx + 1) * 4 <= avail)
                                            {
                                                float val = 0.0f;
                                                if (s0 == 0u) std::memcpy(&val, bytes + texelIdx * 4, 4);
                                                if (ps1.signBiased[s0]) val = val * 2.0f - 1.0f;
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 30 && (texelIdx + 1) * 2 <= avail)
                                            {
                                                uint16_t h1 = 0;
                                                std::memcpy(&h1, bytes + texelIdx * 2, 2);
                                                float val = (s0 == 0u) ? UnpackXboxFloat16(h1) : 0.0f;
                                                if (ps1.signBiased[s0]) val = val * 2.0f - 1.0f;
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 25 && (texelIdx + 1) * 4 <= avail)
                                            {
                                                uint16_t u2[2]{};
                                                std::memcpy(u2, bytes + texelIdx * 4, 4);
                                                if (s0 >= 2u) return 0.0f;
                                                float val = ps1.intNum
                                                    ? (ps1.signBiased[s0] ? (float(u2[s0]) * 2.0f - 65535.0f) : float(u2[s0]))
                                                    : (ps1.signBiased[s0] ? (float(u2[s0]) * (2.0f / 65535.0f) - 1.0f) : (float(u2[s0]) * (1.0f / 65535.0f)));
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 24 && (texelIdx + 1) * 2 <= avail)
                                            {
                                                uint16_t u1 = 0;
                                                std::memcpy(&u1, bytes + texelIdx * 2, 2);
                                                if (s0 != 0u) return 0.0f;
                                                float val = ps1.intNum
                                                    ? (ps1.signBiased[0] ? (float(u1) * 2.0f - 65535.0f) : float(u1))
                                                    : (ps1.signBiased[0] ? (float(u1) * (2.0f / 65535.0f) - 1.0f) : (float(u1) * (1.0f / 65535.0f)));
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 10 && (texelIdx + 1) * 2 <= avail)
                                            {
                                                if (s0 >= 2u) return 0.0f;
                                                const uint8_t b = bytes[texelIdx * 2 + s0];
                                                float val = ps1.intNum
                                                    ? (ps1.signBiased[s0] ? (float(b) * 2.0f - 255.0f) : float(b))
                                                    : (ps1.signBiased[s0] ? (float(b) * (2.0f / 255.0f) - 1.0f) : (float(b) * (1.0f / 255.0f)));
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 6 && (texelIdx + 1) * 4 <= avail)
                                            {
                                                const uint8_t b = bytes[texelIdx * 4 + s0];
                                                float val = ps1.intNum
                                                    ? (ps1.signBiased[s0] ? (float(b) * 2.0f - 255.0f) : float(b))
                                                    : (ps1.signBiased[s0] ? (float(b) * (2.0f / 255.0f) - 1.0f) : (float(b) * (1.0f / 255.0f)));
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 2 && texelIdx + 1 <= avail)
                                            {
                                                if (s0 != 0u) return 0.0f;
                                                const uint8_t b = bytes[texelIdx];
                                                float val = ps1.intNum
                                                    ? (ps1.signBiased[0] ? (float(b) * 2.0f - 255.0f) : float(b))
                                                    : (ps1.signBiased[0] ? (float(b) * (2.0f / 255.0f) - 1.0f) : (float(b) * (1.0f / 255.0f)));
                                                return val * ps1.expScale;
                                            }
                                        }
                                        float ft[4]{};
                                        sampleTextureSlot(1u, u, v, false, 0, 0, ft);
                                        return ft[0];
                                    };

                                    const PreparedMemExportSlot& ps0 = ps0Local;
                                    for (int32_t py = rowStart; py < rowEnd; py++)
                                    {
                                        const float cy = float(py) + 0.5f - vy[0];
                                        for (int32_t px = x0; px < x1; px++)
                                        {
                                            const float cx = float(px) + 0.5f - vx[0];
                                            const float w1 = (cx * (vy[2] - vy[0]) - (vx[2] - vx[0]) * cy) * invDet;
                                            const float w2 = ((vx[1] - vx[0]) * cy - cx * (vy[1] - vy[0])) * invDet;
                                            const float w0 = 1.0f - w1 - w2;
                                            float r0[4]{
                                                w0 * vInterp[0][0] + w1 * vInterp[1][0] + w2 * vInterp[2][0],
                                                w0 * vInterp[0][1] + w1 * vInterp[1][1] + w2 * vInterp[2][1],
                                                w0 * vInterp[0][2] + w1 * vInterp[1][2] + w2 * vInterp[2][2],
                                                w0 * vInterp[0][3] + w1 * vInterp[1][3] + w2 * vInterp[2][3],
                                            };
                                            if (paramGenEn && paramGenReg == 0u)
                                            {
                                                r0[0] = float(px) - vposOffX;
                                                r0[1] = float(py) - vposOffY;
                                            }
                                            float tap[4][4][4]{};
                                            if (ps0.valid && ps0.isResolvedRgba8)
                                            {
                                                constexpr float kRound = 1.5f / 1024.0f;
                                                constexpr float kInv255 = 1.0f / 255.0f;
                                                const float baseFx = r0[0] * float(ps0.width) + kRound;
                                                const float baseFy = r0[1] * float(ps0.height) + kRound;
                                                uint32_t ixLut[4], iyLut[4];
                                                static constexpr float kHalfOff[4] = { -1.5f, -0.5f, 0.5f, 1.5f };
                                                for (int i = 0; i < 4; i++)
                                                {
                                                    float fx = baseFx + kHalfOff[i];
                                                    float fy = baseFy + kHalfOff[i];
                                                    if (!std::isfinite(fx)) fx = 0.0f;
                                                    if (!std::isfinite(fy)) fy = 0.0f;
                                                    ixLut[i] = wrapFast(fastFloorI(fx), ps0.width, ps0.clampX);
                                                    iyLut[i] = wrapFast(fastFloorI(fy), ps0.height, ps0.clampY);
                                                }
                                                const uint32_t rIdx = ps0.resolvedSwapRB ? 2u : 0u;
                                                const uint32_t bIdx = ps0.resolvedSwapRB ? 0u : 2u;
                                                                const bool simpleRgba = (ps0.swz == ((0u) | (1u << 3) | (2u << 6) | (3u << 9))) &&
                                                                        !ps0.signBiased[0] && !ps0.signBiased[1] &&
                                                                        !ps0.signBiased[2] && !ps0.signBiased[3] &&
                                                                        !ps0.intNum && ps0.expScale == 1.0f;
                                                for (int yi = 0; yi < 4; yi++)
                                                {
                                                    const uint8_t* rowBytes = ps0.resolvedBytes + size_t(iyLut[yi]) * ps0.width * 4u;
                                                    for (int xi = 0; xi < 4; xi++)
                                                    {
                                                        const uint8_t* p = rowBytes + ixLut[xi] * 4u;
                                                        float* dst = tap[yi][xi];
                                                        if (simpleRgba)
                                                        {
                                                            dst[0] = float(p[rIdx]) * kInv255;
                                                            dst[1] = float(p[1])    * kInv255;
                                                            dst[2] = float(p[bIdx]) * kInv255;
                                                            dst[3] = float(p[3])    * kInv255;
                                                        }
                                                        else
                                                        {
                                                            const float rawC[4]{
                                                                float(p[rIdx]) * kInv255,
                                                                float(p[1])    * kInv255,
                                                                float(p[bIdx]) * kInv255,
                                                                float(p[3])    * kInv255,
                                                            };
                                                            for (uint32_t c = 0; c < 4; c++)
                                                            {
                                                                const uint32_t s = (ps0.swz >> (3 * c)) & 7u;
                                                                float vComp = (s < 4) ? rawC[s] : (s == 5 ? 1.0f : 0.0f);
                                                                if (s < 4u && ps0.signBiased[s]) vComp = vComp * 2.0f - 1.0f;
                                                                if (s < 4u && ps0.intNum) vComp *= 255.0f;
                                                                dst[c] = vComp * ps0.expScale;
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                            else
                                            {
                                                static constexpr int32_t kOff[4] = { -3, -1, 1, 3 };
                                                for (int yi = 0; yi < 4; yi++)
                                                    for (int xi = 0; xi < 4; xi++)
                                                        sampleTextureSlot(0u, r0[0], r0[1], false, kOff[xi], kOff[yi], tap[yi][xi]);
                                            }
                                            float eA[4]{}, eM[5][4]{};
                                            ExecuteFastPs9b32Pixel(
                                                r0[0], r0[1], r0[2], r0[3],
                                                c0, c1, c251, c252, c253, c254, c255,
                                                tap, sampleSlot1R, eA, eM);
                                            commitLocal(eA, eM, 0x03u);
                                        }
                                    }
                                };

                                SliceDirty sds[4]{};
                                s_memExpPool.Run4Slices(y0, y1, [&](uint32_t sIdx, int32_t r0, int32_t r1) {
                                    runRows9b32(r0, r1, sds[sIdx]);
                                });
                                if (isDeferred)
                                {
                                    uint32_t dPhysMin = UINT32_MAX, dPhysMax = 0;
                                    uint32_t dVaMin = UINT32_MAX, dVaMax = 0;
                                    for (const SliceDirty& sd : sds)
                                    {
                                        if (!sd.wrote) continue;
                                        dPhysMin = std::min(dPhysMin, sd.physMin);
                                        dPhysMax = std::max(dPhysMax, sd.physMax);
                                        dVaMin   = std::min(dVaMin, sd.vaMin);
                                        dVaMax   = std::max(dVaMax, sd.vaMax);
                                    }
                                    if (dPhysMax > dPhysMin)
                                    {
                                        if (gpu::watch::Enabled() && dVaMax > dVaMin)
                                            gpu::watch::WillWrite(dVaMin, dVaMax - dVaMin);
                                        std::atomic_thread_fence(std::memory_order_release);
                                        vk::textures::MemoryWritten(dPhysMin, dPhysMax - dPhysMin);
                                    }
                                }
                                else
                                {
                                    uint32_t sPhysMin = UINT32_MAX, sPhysMax = 0;
                                    for (const SliceDirty& sd : sds)
                                    {
                                        if (!sd.wrote) continue;
                                        dirtyPhysMin = std::min(dirtyPhysMin, sd.physMin);
                                        dirtyPhysMax = std::max(dirtyPhysMax, sd.physMax);
                                        dirtyVaMin   = std::min(dirtyVaMin, sd.vaMin);
                                        dirtyVaMax   = std::max(dirtyVaMax, sd.vaMax);
                                        sPhysMin     = std::min(sPhysMin, sd.physMin);
                                        sPhysMax     = std::max(sPhysMax, sd.physMax);
                                        wroteAnyExport = true;
                                    }
                                    const uint64_t vtUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::steady_clock::now() - tVt0).count());
                                    bf3::ftrace::NoteTerrainVtCompress(
                                        false, false, tf0Diag.BaseAddress(), resW, resH,
                                        tf1Diag.BaseAddress(), tf1Diag.Format(),
                                        sPhysMin == UINT32_MAX ? 0u : sPhysMin, sPhysMax,
                                        minRgba, maxRgba,
                                        totSamples ? (nzSamples * 100u) / totSamples : 100u, vtUs);
                                }
                            };

                            const PreparedMemExportSlot& ps0Check = preparedSlots[0];
                            if (!ps0Check.isResolvedRgba8 && Rendering())
                            {
                                gpu::TextureFetch tf0, tf1;
                                for (uint32_t i = 0; i < 6; i++)
                                {
                                    tf0.d[i] = g.registers[gpu::kConstantBaseFetch + i];
                                    tf1.d[i] = g.registers[gpu::kConstantBaseFetch + 6u + i];
                                }
                                if (tf0.IsTexture() && tf0.Format() == 6 && tf0.BaseAddress())
                                {
                                    struct DeferredPs9b32Ctx
                                    {
                                        std::function<void(const uint8_t*, uint32_t, uint32_t, bool)> fn;
                                    };
                                    const PreparedMemExportSlot capPs0 = preparedSlots[0];
                                    const PreparedMemExportSlot capPs1 = preparedSlots[1];
                                    const uint32_t capSlot0Addr = tf0.BaseAddress();
                                    const uint32_t capSlot1Addr = tf1.BaseAddress();
                                    const uint32_t capSlot1Fmt  = tf1.Format();
                                    // Own an immutable copy of slot 1's index LUT bytes so async callbacks
                                    // never race s_texCache ring eviction on the PM4 thread.
                                    std::vector<uint8_t> capSlot1Bytes;
                                    uint32_t capSlot1RowPixels = capPs1.width;
                                    if (capPs1.valid && !capPs1.isResolvedRgba8 && capPs1.cached &&
                                        !capPs1.cached->raw.levels.empty())
                                    {
                                        const auto& lv0 = capPs1.cached->raw.levels[0];
                                        capSlot1RowPixels = std::max(capPs1.width, lv0.blocksWide);
                                        if (lv0.offset < capPs1.cached->raw.bytes.size())
                                        {
                                            capSlot1Bytes.assign(
                                                capPs1.cached->raw.bytes.begin() + lv0.offset,
                                                capPs1.cached->raw.bytes.end());
                                        }
                                    }
                                    float capC0[4], capC1[4], capC251[4], capC252[4], capC253[4], capC254[4], capC255[4];
                                    float capVx[4], capVy[4], capVInterp[4][4];
                                    std::memcpy(capC0, c0, sizeof capC0);
                                    std::memcpy(capC1, c1, sizeof capC1);
                                    std::memcpy(capC251, c251, sizeof capC251);
                                    std::memcpy(capC252, c252, sizeof capC252);
                                    std::memcpy(capC253, c253, sizeof capC253);
                                    std::memcpy(capC254, c254, sizeof capC254);
                                    std::memcpy(capC255, c255, sizeof capC255);
                                    std::memcpy(capVx, vx, sizeof capVx);
                                    std::memcpy(capVy, vy, sizeof capVy);
                                    std::memcpy(capVInterp, vInterp, sizeof capVInterp);
                                    const int32_t capX0 = x0, capY0 = y0, capX1 = x1, capY1 = y1;
                                    const float capInvDet = invDet, capVposOffX = vposOffX, capVposOffY = vposOffY;
                                    const bool capParamGenEn = paramGenEn;
                                    const uint32_t capParamGenReg = paramGenReg;

                                    auto* ctx = new DeferredPs9b32Ctx{
                                        [=](const uint8_t* pixels, uint32_t rw, uint32_t rh, bool rSwap) {
                                            if (!pixels || !rw || !rh) return;
                                            const auto tDef0 = std::chrono::steady_clock::now();
                                            bool hasSig = false;
                                            uint32_t minRgba = 0xFFFFFFFFu, maxRgba = 0u, nzSamples = 0u, totSamples = 0u;
                                            const size_t tot = size_t(rw) * rh * 4u;
                                            for (size_t i = 0; i + 3 < tot; i += 16)
                                            {
                                                const uint8_t rB = pixels[i + (rSwap ? 2u : 0u)];
                                                const uint8_t gB = pixels[i + 1u];
                                                const uint8_t bB = pixels[i + (rSwap ? 0u : 2u)];
                                                const uint8_t aB = pixels[i + 3u];
                                                totSamples++;
                                                if ((rB | gB | bB | aB) != 0u)
                                                {
                                                    hasSig = true;
                                                    nzSamples++;
                                                }
                                                minRgba = (std::min<uint32_t>(minRgba & 0xFFu, rB)) |
                                                          (std::min<uint32_t>((minRgba >> 8) & 0xFFu, gB) << 8) |
                                                          (std::min<uint32_t>((minRgba >> 16) & 0xFFu, bB) << 16) |
                                                          (std::min<uint32_t>((minRgba >> 24) & 0xFFu, aB) << 24);
                                                maxRgba = (std::max<uint32_t>(maxRgba & 0xFFu, rB)) |
                                                          (std::max<uint32_t>((maxRgba >> 8) & 0xFFu, gB) << 8) |
                                                          (std::max<uint32_t>((maxRgba >> 16) & 0xFFu, bB) << 16) |
                                                          (std::max<uint32_t>((maxRgba >> 24) & 0xFFu, aB) << 24);
                                            }
                                            if (!hasSig)
                                            {
                                                bf3::ftrace::NoteTerrainVtCompress(
                                                    true, true, capSlot0Addr, rw, rh,
                                                    capSlot1Addr, capSlot1Fmt, 0u, 0u,
                                                    minRgba, maxRgba, 0u, 0u);
                                                return;
                                            }

                                            auto fastFloorI = [](float x) noexcept -> int32_t {
                                                const int32_t i = int32_t(x);
                                                return i - (float(i) > x ? 1 : 0);
                                            };
                                            auto wrapFast = [](int32_t c, uint32_t dim, gpu::TextureClamp mode) noexcept -> uint32_t {
                                                if (dim <= 1) return 0;
                                                if (mode == gpu::TextureClamp::Repeat)
                                                {
                                                    if ((dim & (dim - 1u)) == 0u) return uint32_t(c) & (dim - 1u);
                                                    int32_t m = c % int32_t(dim);
                                                    return uint32_t(m < 0 ? m + int32_t(dim) : m);
                                                }
                                                return uint32_t(std::clamp<int32_t>(c, 0, int32_t(dim) - 1));
                                            };
                                            auto runDefSlice = [&](int32_t rowStart, int32_t rowEnd, SliceDirty& sd) {
                                                uint32_t locPhysPage = UINT32_MAX, locVaPage = 0;
                                                auto commitLocal = [&](const float eA[4], const float eM[5][4], uint8_t eMMask) {
                                                    if (!eMMask) return;
                                                    const uint32_t eax = std::bit_cast<uint32_t>(eA[0]);
                                                    const uint32_t eay = std::bit_cast<uint32_t>(eA[1]);
                                                    const uint32_t eaz = std::bit_cast<uint32_t>(eA[2]);
                                                    const uint32_t eaw = std::bit_cast<uint32_t>(eA[3]);
                                                    if ((eax >> 30) != 1u ||
                                                        (eay & 0xFF800000u) != 0x4B000000u ||
                                                        (eaz & 0xFF800000u) != 0x4B000000u)
                                                        return;
                                                    const uint32_t basePhys = (eax & 0x3FFFFFFFu) << 2;
                                                    if (!basePhys) return;
                                                    const uint32_t elemIndex = eay & 0x7FFFFFu;
                                                    const uint32_t maxElems  = ((eaw & 0xFF800000u) == 0x4B000000u)
                                                                             ? (eaw & 0x7FFFFFu)
                                                                             : 0x7FFFFFu;
                                                    const uint32_t endian    = eaz & 0x7u;
                                                    const uint32_t format    = (eaz >> 8) & 0x3Fu;
                                                    const uint32_t dwords    = (format == 26 || format == 32 || format == 34 || format == 37) ? 2u : 4u;
                                                    const uint32_t byteCount = dwords * 4u;
                                                    for (uint32_t m = 0; m < 2; m++)
                                                    {
                                                        if (!(eMMask & (1u << m))) continue;
                                                        if (elemIndex + m >= maxElems) continue;
                                                        const float* v = eM[m];
                                                        uint32_t out[4]{};
                                                        if (format == 26)
                                                        {
                                                            auto p16 = [](float c) noexcept -> uint32_t {
                                                                const float u = std::round(std::clamp(c, 0.0f, 65535.0f));
                                                                return uint32_t(u) & 0xFFFFu;
                                                            };
                                                            out[0] = p16(v[0]) | (p16(v[1]) << 16);
                                                            out[1] = p16(v[2]) | (p16(v[3]) << 16);
                                                        }
                                                        else
                                                        {
                                                            for (uint32_t w = 0; w < dwords; w++)
                                                                out[w] = std::bit_cast<uint32_t>(v[w]);
                                                        }
                                                        const uint32_t phys = basePhys + (elemIndex + m) * byteCount;
                                                        const uint32_t alignedPhys = phys & ~3u;
                                                        const uint32_t pagePhys = alignedPhys & ~0xFFFu;
                                                        if (pagePhys != locPhysPage)
                                                        {
                                                            locPhysPage = pagePhys;
                                                            locVaPage = kernel::FromPhysical(pagePhys);
                                                        }
                                                        const uint32_t va = locVaPage ? (locVaPage + (alignedPhys & 0xFFFu)) : 0u;
                                                        if (!va) continue;
                                                        for (uint32_t w = 0; w < dwords; w++)
                                                            *GuestPtr<uint32_t>(va + w * 4u) = EndianSwapWord(out[w], endian);
                                                        if (alignedPhys < sd.physMin) sd.physMin = alignedPhys;
                                                        if (alignedPhys + byteCount > sd.physMax) sd.physMax = alignedPhys + byteCount;
                                                        if (va < sd.vaMin) sd.vaMin = va;
                                                        if (va + byteCount > sd.vaMax) sd.vaMax = va + byteCount;
                                                        sd.wrote = true;
                                                    }
                                                };
                                                auto sampleSlot1Def = [&](float u, float v) -> float {
                                                    if (capPs1.valid && !capSlot1Bytes.empty())
                                                    {
                                                        const uint32_t w = capPs1.width, h = capPs1.height;
                                                        float fx = u * float(w);
                                                        float fy = v * float(h);
                                                        if (!std::isfinite(fx)) fx = 0.0f;
                                                        if (!std::isfinite(fy)) fy = 0.0f;
                                                        const uint32_t ix = wrapFast(fastFloorI(fx), w, capPs1.clampX);
                                                        const uint32_t iy = wrapFast(fastFloorI(fy), h, capPs1.clampY);
                                                        const uint8_t* bytes = capSlot1Bytes.data();
                                                        const size_t avail = capSlot1Bytes.size();
                                                        const size_t texelIdx = size_t(iy) * capSlot1RowPixels + ix;
                                                        const uint32_t s0 = capPs1.swz & 7u;
                                                        if (s0 >= 4u)
                                                            return (s0 == 5u ? 1.0f : 0.0f) * capPs1.expScale;
                                                        if (capPs1.format == 36 && (texelIdx + 1) * 4 <= avail)
                                                        {
                                                            float val = 0.0f;
                                                            if (s0 == 0u) std::memcpy(&val, bytes + texelIdx * 4, 4);
                                                            if (capPs1.signBiased[s0]) val = val * 2.0f - 1.0f;
                                                            return val * capPs1.expScale;
                                                        }
                                                        if (capPs1.format == 30 && (texelIdx + 1) * 2 <= avail)
                                                        {
                                                            uint16_t h1 = 0;
                                                            std::memcpy(&h1, bytes + texelIdx * 2, 2);
                                                            float val = (s0 == 0u) ? UnpackXboxFloat16(h1) : 0.0f;
                                                            if (capPs1.signBiased[s0]) val = val * 2.0f - 1.0f;
                                                            return val * capPs1.expScale;
                                                        }
                                                        if (capPs1.format == 25 && (texelIdx + 1) * 4 <= avail)
                                                        {
                                                            uint16_t u2[2]{};
                                                            std::memcpy(u2, bytes + texelIdx * 4, 4);
                                                            if (s0 >= 2u) return 0.0f;
                                                            float val = capPs1.intNum
                                                                ? (capPs1.signBiased[s0] ? (float(u2[s0]) * 2.0f - 65535.0f) : float(u2[s0]))
                                                                : (capPs1.signBiased[s0] ? (float(u2[s0]) * (2.0f / 65535.0f) - 1.0f) : (float(u2[s0]) * (1.0f / 65535.0f)));
                                                            return val * capPs1.expScale;
                                                        }
                                                        if (capPs1.format == 24 && (texelIdx + 1) * 2 <= avail)
                                                        {
                                                            uint16_t u1 = 0;
                                                            std::memcpy(&u1, bytes + texelIdx * 2, 2);
                                                            if (s0 != 0u) return 0.0f;
                                                            float val = capPs1.intNum
                                                                ? (capPs1.signBiased[0] ? (float(u1) * 2.0f - 65535.0f) : float(u1))
                                                                : (capPs1.signBiased[0] ? (float(u1) * (2.0f / 65535.0f) - 1.0f) : (float(u1) * (1.0f / 65535.0f)));
                                                            return val * capPs1.expScale;
                                                        }
                                                        if (capPs1.format == 10 && (texelIdx + 1) * 2 <= avail)
                                                        {
                                                            if (s0 >= 2u) return 0.0f;
                                                            const uint8_t b = bytes[texelIdx * 2 + s0];
                                                            float val = capPs1.intNum
                                                                ? (capPs1.signBiased[s0] ? (float(b) * 2.0f - 255.0f) : float(b))
                                                                : (capPs1.signBiased[s0] ? (float(b) * (2.0f / 255.0f) - 1.0f) : (float(b) * (1.0f / 255.0f)));
                                                            return val * capPs1.expScale;
                                                        }
                                                        if (capPs1.format == 6 && (texelIdx + 1) * 4 <= avail)
                                                        {
                                                            const uint8_t b = bytes[texelIdx * 4 + s0];
                                                            float val = capPs1.intNum
                                                                ? (capPs1.signBiased[s0] ? (float(b) * 2.0f - 255.0f) : float(b))
                                                                : (capPs1.signBiased[s0] ? (float(b) * (2.0f / 255.0f) - 1.0f) : (float(b) * (1.0f / 255.0f)));
                                                            return val * capPs1.expScale;
                                                        }
                                                        if (capPs1.format == 2 && texelIdx + 1 <= avail)
                                                        {
                                                            if (s0 != 0u) return 0.0f;
                                                            const uint8_t b = bytes[texelIdx];
                                                            float val = capPs1.intNum
                                                                ? (capPs1.signBiased[0] ? (float(b) * 2.0f - 255.0f) : float(b))
                                                                : (capPs1.signBiased[0] ? (float(b) * (2.0f / 255.0f) - 1.0f) : (float(b) * (1.0f / 255.0f)));
                                                            return val * capPs1.expScale;
                                                        }
                                                    }
                                                    return 0.0f;
                                                };
                                                const uint32_t rIdx = rSwap ? 2u : 0u;
                                                const uint32_t bIdx = rSwap ? 0u : 2u;
                                                const bool simpleRgba = (capPs0.swz == ((0u) | (1u << 3) | (2u << 6) | (3u << 9))) &&
                                                                        !capPs0.signBiased[0] && !capPs0.signBiased[1] &&
                                                                        !capPs0.signBiased[2] && !capPs0.signBiased[3] &&
                                                                        !capPs0.intNum && capPs0.expScale == 1.0f;
                                                for (int32_t py = rowStart; py < rowEnd; py++)
                                                {
                                                    const float cy = float(py) + 0.5f - capVy[0];
                                                    for (int32_t px = capX0; px < capX1; px++)
                                                    {
                                                        const float cx = float(px) + 0.5f - capVx[0];
                                                        const float w1 = (cx * (capVy[2] - capVy[0]) - (capVx[2] - capVx[0]) * cy) * capInvDet;
                                                        const float w2 = ((capVx[1] - capVx[0]) * cy - cx * (capVy[1] - capVy[0])) * capInvDet;
                                                        const float w0 = 1.0f - w1 - w2;
                                                        float r0[4]{
                                                            w0 * capVInterp[0][0] + w1 * capVInterp[1][0] + w2 * capVInterp[2][0],
                                                            w0 * capVInterp[0][1] + w1 * capVInterp[1][1] + w2 * capVInterp[2][1],
                                                            w0 * capVInterp[0][2] + w1 * capVInterp[1][2] + w2 * capVInterp[2][2],
                                                            w0 * capVInterp[0][3] + w1 * capVInterp[1][3] + w2 * capVInterp[2][3],
                                                        };
                                                        if (capParamGenEn && capParamGenReg == 0u)
                                                        {
                                                            r0[0] = float(px) - capVposOffX;
                                                            r0[1] = float(py) - capVposOffY;
                                                        }
                                                        float tap[4][4][4]{};
                                                        constexpr float kRound = 1.5f / 1024.0f;
                                                        constexpr float kInv255 = 1.0f / 255.0f;
                                                        const float baseFx = r0[0] * float(rw) + kRound;
                                                        const float baseFy = r0[1] * float(rh) + kRound;
                                                        uint32_t ixLut[4], iyLut[4];
                                                        static constexpr float kHalfOff[4] = { -1.5f, -0.5f, 0.5f, 1.5f };
                                                        for (int i = 0; i < 4; i++)
                                                        {
                                                            float fx = baseFx + kHalfOff[i];
                                                            float fy = baseFy + kHalfOff[i];
                                                            if (!std::isfinite(fx)) fx = 0.0f;
                                                            if (!std::isfinite(fy)) fy = 0.0f;
                                                            ixLut[i] = wrapFast(fastFloorI(fx), rw, capPs0.clampX);
                                                            iyLut[i] = wrapFast(fastFloorI(fy), rh, capPs0.clampY);
                                                        }
                                                        for (int yi = 0; yi < 4; yi++)
                                                        {
                                                            const uint8_t* rowBytes = pixels + size_t(iyLut[yi]) * rw * 4u;
                                                            for (int xi = 0; xi < 4; xi++)
                                                            {
                                                                const uint8_t* p = rowBytes + ixLut[xi] * 4u;
                                                                float* dst = tap[yi][xi];
                                                                if (simpleRgba)
                                                                {
                                                                    dst[0] = float(p[rIdx]) * kInv255;
                                                                    dst[1] = float(p[1])    * kInv255;
                                                                    dst[2] = float(p[bIdx]) * kInv255;
                                                                    dst[3] = float(p[3])    * kInv255;
                                                                }
                                                                else
                                                                {
                                                                    const float rawC[4]{
                                                                        float(p[rIdx]) * kInv255,
                                                                        float(p[1])    * kInv255,
                                                                        float(p[bIdx]) * kInv255,
                                                                        float(p[3])    * kInv255,
                                                                    };
                                                                    for (uint32_t c = 0; c < 4; c++)
                                                                    {
                                                                        const uint32_t s = (capPs0.swz >> (3 * c)) & 7u;
                                                                        float vComp = (s < 4) ? rawC[s] : (s == 5 ? 1.0f : 0.0f);
                                                                        if (s < 4u && capPs0.signBiased[s]) vComp = vComp * 2.0f - 1.0f;
                                                                        if (s < 4u && capPs0.intNum) vComp *= 255.0f;
                                                                        dst[c] = vComp * capPs0.expScale;
                                                                    }
                                                                }
                                                            }
                                                        }
                                                        float eA[4]{}, eM[5][4]{};
                                                        ExecuteFastPs9b32Pixel(
                                                            r0[0], r0[1], r0[2], r0[3],
                                                            capC0, capC1, capC251, capC252, capC253, capC254, capC255,
                                                            tap, sampleSlot1Def, eA, eM);
                                                        commitLocal(eA, eM, 0x03u);
                                                    }
                                                }
                                            };
                                            SliceDirty sds[4]{};
                                            s_memExpPool.Run4Slices(capY0, capY1, [&](uint32_t sIdx, int32_t r0, int32_t r1) {
                                                runDefSlice(r0, r1, sds[sIdx]);
                                            });
                                            uint32_t dPhysMin = UINT32_MAX, dPhysMax = 0;
                                            uint32_t dVaMin = UINT32_MAX, dVaMax = 0;
                                            for (const SliceDirty& sd : sds)
                                            {
                                                if (!sd.wrote) continue;
                                                dPhysMin = std::min(dPhysMin, sd.physMin);
                                                dPhysMax = std::max(dPhysMax, sd.physMax);
                                                dVaMin   = std::min(dVaMin, sd.vaMin);
                                                dVaMax   = std::max(dVaMax, sd.vaMax);
                                            }
                                            if (dPhysMax > dPhysMin)
                                            {
                                                if (gpu::watch::Enabled() && dVaMax > dVaMin)
                                                    gpu::watch::WillWrite(dVaMin, dVaMax - dVaMin);
                                                std::atomic_thread_fence(std::memory_order_release);
                                                vk::textures::MemoryWritten(dPhysMin, dPhysMax - dPhysMin);
                                            }
                                            const uint64_t vtDefNs = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now() - tDef0).count());
                                            g.memExportPsNs += vtDefNs;
                                            bf3::ftrace::NoteTerrainVtCompress(
                                                true, false, capSlot0Addr, rw, rh,
                                                capSlot1Addr, capSlot1Fmt,
                                                dPhysMin == UINT32_MAX ? 0u : dPhysMin, dPhysMax,
                                                minRgba, maxRgba,
                                                totSamples ? (nzSamples * 100u) / totSamples : 100u,
                                                vtDefNs / 1000u);
                                        }
                                    };
                                    uint32_t defW = 0, defH = 0;
                                    bool defSwap = false;
                                    auto tramp = [](const uint8_t* p, uint32_t w, uint32_t h, bool sw, void* c) {
                                        auto* self = static_cast<DeferredPs9b32Ctx*>(c);
                                        self->fn(p, w, h, sw);
                                        delete self;
                                    };
                                    if (vk::renderer::DeferPendingResolvedRgba8(
                                            tf0.BaseAddress(), defW, defH, defSwap, tramp, ctx))
                                    {
                                        g.memExportPsPixels += uint64_t(x1 - x0) * uint64_t(y1 - y0);
                                        continue;
                                    }
                                    delete ctx;
                                }
                            }

                            executePs9b32WithBytes(ps0Check.resolvedBytes, ps0Check.width,
                                                   ps0Check.height, ps0Check.resolvedSwapRB, false);
                            g.memExportPsPixels += uint64_t(x1 - x0) * uint64_t(y1 - y0);
                            continue;
                        }
                        if (fastPs8d28)
                        {
                            auto fastFloorI = [](float x) noexcept -> int32_t {
                                const int32_t i = int32_t(x);
                                return i - (float(i) > x ? 1 : 0);
                            };
                            auto wrapFast = [](int32_t c, uint32_t dim, bool pow2, gpu::TextureClamp mode) noexcept -> uint32_t {
                                if (dim <= 1u) return 0u;
                                if (mode == gpu::TextureClamp::Repeat)
                                {
                                    if (pow2) return uint32_t(c) & (dim - 1u);
                                    const int32_t m = c % int32_t(dim);
                                    return uint32_t(m < 0 ? m + int32_t(dim) : m);
                                }
                                return uint32_t(std::clamp<int32_t>(c, 0, int32_t(dim) - 1));
                            };

                            const PreparedMemExportSlot& ps0 = preparedSlots[0];
                            const uint32_t w = ps0.width, h = ps0.height;
                            const float wF = float(w), hF = float(h);
                            float uvWF = (ps0.isResolvedRgba8 && ps0.uvWidth >= w && ps0.uvHeight == h)
                                             ? float(ps0.uvWidth)
                                             : wF;
                            if (ps0.isResolvedRgba8 && std::isfinite(c0[0]) && std::isfinite(c0[1]) &&
                                c0[0] >= uvWF && c0[0] <= 4096.0f &&
                                std::fabs(c0[1] - hF) <= 32.0f)
                            {
                                uvWF = c0[0];
                            }
                            const float uvHF = (ps0.isResolvedRgba8 && ps0.uvWidth >= w && ps0.uvHeight == h)
                                                   ? float(ps0.uvHeight)
                                                   : hF;
                            const bool pow2W = w > 1u && (w & (w - 1u)) == 0u;
                            const bool pow2H = h > 1u && (h & (h - 1u)) == 0u;
                            const uint32_t rIdx = ps0.resolvedSwapRB ? 2u : 0u;
                            const uint32_t bIdx = ps0.resolvedSwapRB ? 0u : 2u;
                            const bool simpleSwz = (ps0.swz == ((0u) | (1u << 3) | (2u << 6) | (3u << 9))) &&
                                                   !ps0.signBiased[0] && !ps0.signBiased[1] &&
                                                   !ps0.signBiased[2] && !ps0.signBiased[3] &&
                                                   !ps0.intNum && ps0.expScale == 1.0f;
                            const CachedMemExportTex* cached0 = (!ps0.isResolvedRgba8 && ps0.valid) ? ps0.cached : nullptr;
                            const uint32_t rowPixels0 = (cached0 && !cached0->raw.levels.empty())
                                                            ? std::max(w, cached0->raw.levels[0].blocksWide)
                                                            : w;
                            const uint8_t* rawBytes0 = (cached0 && !cached0->raw.levels.empty())
                                                           ? (cached0->raw.bytes.data() + cached0->raw.levels[0].offset)
                                                           : nullptr;
                            const size_t availBytes0 = (cached0 && !cached0->raw.levels.empty())
                                                           ? (cached0->raw.bytes.size() - cached0->raw.levels[0].offset)
                                                           : 0u;
                            const bool directCachedFmt = rawBytes0 &&
                                (ps0.format == 38u || ps0.format == 37u || ps0.format == 36u ||
                                 ps0.format == 32u || ps0.format == 26u || ps0.format == 6u);

                            constexpr float kRound = 1.5f / 1024.0f;
                            constexpr float kInv255 = 1.0f / 255.0f;
                            constexpr float kInv65535 = 1.0f / 65535.0f;
                            const float dvx10 = vx[1] - vx[0], dvy10 = vy[1] - vy[0];
                            const float dvx20 = vx[2] - vx[0], dvy20 = vy[2] - vy[0];

                            auto runRows8d28 = [&](int32_t rowStart, int32_t rowEnd, PsSliceDirty& sd) {
                                uint32_t locPhysPage = UINT32_MAX, locVaPage = 0;

                                auto fastCommit4Local = [&](const float eA[4], const float (&eM)[5][4]) {
                                    const uint32_t eax = std::bit_cast<uint32_t>(eA[0]);
                                    const uint32_t eay = std::bit_cast<uint32_t>(eA[1]);
                                    const uint32_t eaz = std::bit_cast<uint32_t>(eA[2]);
                                    const uint32_t eaw = std::bit_cast<uint32_t>(eA[3]);
                                    const uint32_t format = (eaz >> 8) & 0x3Fu;
                                    const bool isSigned = ((eaz >> 16) & 1u) != 0u;
                                    const bool isInteger = ((eaz >> 17) & 1u) != 0u;
                                    if ((format != 38u && format != 32u && format != 37u && format != 36u) ||
                                        isSigned || isInteger ||
                                        (eax >> 30) != 1u ||
                                        (eay & 0xFF800000u) != 0x4B000000u ||
                                        (eaz & 0xFF800000u) != 0x4B000000u)
                                    {
                                        commitExportSlice(eA, eM, 0x0Fu, sd);
                                        return;
                                    }
                                    const uint32_t basePhys = (eax & 0x3FFFFFFFu) << 2;
                                    if (!basePhys) return;
                                    const uint32_t elemIndex = eay & 0x7FFFFFu;
                                    const uint32_t maxElems  = ((eaw & 0xFF800000u) == 0x4B000000u)
                                                             ? (eaw & 0x7FFFFFu)
                                                             : 0x7FFFFFu;
                                    const uint32_t endian = eaz & 0x7u;
                                    const uint32_t dwords = (format == 38u) ? 4u : (format == 36u) ? 1u : 2u;
                                    const uint32_t byteCount = dwords * 4u;
                                    if (elemIndex + 4u > maxElems)
                                    {
                                        commitExportSlice(eA, eM, 0x0Fu, sd);
                                        return;
                                    }
                                    const uint32_t alignedPhys = (basePhys + elemIndex * byteCount) & ~3u;
                                    const uint32_t totalBytes = byteCount * 4u;
                                    if (((alignedPhys & 0xFFFu) + totalBytes) > 0x1000u)
                                    {
                                        commitExportSlice(eA, eM, 0x0Fu, sd);
                                        return;
                                    }
                                    const uint32_t pagePhys = alignedPhys & ~0xFFFu;
                                    if (pagePhys != locPhysPage)
                                    {
                                        locPhysPage = pagePhys;
                                        locVaPage = kernel::FromPhysical(pagePhys);
                                    }
                                    const uint32_t va = locVaPage ? (locVaPage + (alignedPhys & 0xFFFu)) : 0u;
                                    if (!va) return;
                                    uint32_t* dstWords = GuestPtr<uint32_t>(va);
                                    if (format == 38u)
                                    {
                                        for (uint32_t m = 0; m < 4u; m++)
                                        {
                                            const float* v = eM[m];
                                            dstWords[m * 4u + 0u] = EndianSwapWord(std::bit_cast<uint32_t>(v[0]), endian);
                                            dstWords[m * 4u + 1u] = EndianSwapWord(std::bit_cast<uint32_t>(v[1]), endian);
                                            dstWords[m * 4u + 2u] = EndianSwapWord(std::bit_cast<uint32_t>(v[2]), endian);
                                            dstWords[m * 4u + 3u] = EndianSwapWord(std::bit_cast<uint32_t>(v[3]), endian);
                                        }
                                    }
                                    else if (format == 32u)
                                    {
                                        for (uint32_t m = 0; m < 4u; m++)
                                        {
                                            const float* v = eM[m];
                                            const uint32_t w0 = uint32_t(PackXboxFloat16(v[0])) | (uint32_t(PackXboxFloat16(v[1])) << 16);
                                            const uint32_t w1 = uint32_t(PackXboxFloat16(v[2])) | (uint32_t(PackXboxFloat16(v[3])) << 16);
                                            dstWords[m * 2u + 0u] = EndianSwapWord(w0, endian);
                                            dstWords[m * 2u + 1u] = EndianSwapWord(w1, endian);
                                        }
                                    }
                                    else if (format == 37u)
                                    {
                                        for (uint32_t m = 0; m < 4u; m++)
                                        {
                                            const float* v = eM[m];
                                            dstWords[m * 2u + 0u] = EndianSwapWord(std::bit_cast<uint32_t>(v[0]), endian);
                                            dstWords[m * 2u + 1u] = EndianSwapWord(std::bit_cast<uint32_t>(v[1]), endian);
                                        }
                                    }
                                    else
                                    {
                                        for (uint32_t m = 0; m < 4u; m++)
                                            dstWords[m] = EndianSwapWord(std::bit_cast<uint32_t>(eM[m][0]), endian);
                                    }
                                    if (alignedPhys < sd.physMin) sd.physMin = alignedPhys;
                                    if (alignedPhys + totalBytes > sd.physMax) sd.physMax = alignedPhys + totalBytes;
                                    if (va < sd.vaMin) sd.vaMin = va;
                                    if (va + totalBytes > sd.vaMax) sd.vaMax = va + totalBytes;
                                    sd.wrote = true;
                                };

                                const bool fastScreenVpos = (paramGenEn && paramGenReg == 0u);
                                const bool finiteConsts =
                                    std::isfinite(r3x) && std::isfinite(r3y) &&
                                    std::isfinite(r3z) && std::isfinite(r3w) &&
                                    std::isfinite(rcpC0x) &&
                                    std::isfinite(uOff_1z) && std::isfinite(uOff_1w) &&
                                    std::isfinite(uOff_2x) && std::isfinite(uOff_2z) &&
                                    std::isfinite(wF) && std::isfinite(hF);

                                for (int32_t py = rowStart; py < rowEnd; py++)
                                {
                                    const float cy = float(py) + 0.5f - vy[0];
                                    const float rowR0y = fastScreenVpos ? (float(py) - vposOffY) : 0.0f;
                                    const float rowVCoord = r3y + rowR0y;
                                    uint32_t rowIyRgba = 0u, rowIyDirect = 0u;
                                    const uint8_t* rowBytesRgba = nullptr;
                                    size_t rowLinearOffDirect = 0u, rowBaseCached = 0u;
                                    float rowRz0 = 0.0f;
                                    if (fastScreenVpos)
                                    {
                                        float fyRgba = rowVCoord * uvHF + kRound;
                                        if (!std::isfinite(fyRgba)) fyRgba = 0.0f;
                                        rowIyRgba = wrapFast(fastFloorI(fyRgba), h, pow2H, ps0.clampY);
                                        if (ps0.valid && ps0.isResolvedRgba8)
                                            rowBytesRgba = ps0.resolvedBytes + size_t(rowIyRgba) * w * 4u;

                                        float fyDir = rowVCoord * hF;
                                        if (!std::isfinite(fyDir)) fyDir = 0.0f;
                                        rowIyDirect = wrapFast(fastFloorI(fyDir), h, pow2H, ps0.clampY);
                                        rowLinearOffDirect = size_t(rowIyDirect) * ps0.directRowBytes;
                                        rowBaseCached = size_t(rowIyDirect) * rowPixels0;
                                        rowRz0 = c0[2] * float(fastFloorI(rowVCoord * c0[1]));
                                    }

                                    for (int32_t px = x0; px < x1; px++)
                                    {
                                        float r0x, r0y;
                                        if (fastScreenVpos)
                                        {
                                            r0x = float(px) - vposOffX;
                                            r0y = rowR0y;
                                        }
                                        else
                                        {
                                            const float cx = float(px) + 0.5f - vx[0];
                                            const float w1 = (cx * dvy20 - dvx20 * cy) * invDet;
                                            const float w2 = (dvx10 * cy - cx * dvy10) * invDet;
                                            const float w0 = 1.0f - w1 - w2;
                                            r0x = w0 * vInterp[0][0] + w1 * vInterp[1][0] + w2 * vInterp[2][0];
                                            r0y = w0 * vInterp[0][1] + w1 * vInterp[1][1] + w2 * vInterp[2][1];
                                        }
                                        const float vCoord = fastScreenVpos ? rowVCoord : (r3y + r0y);
                                        const float r9x = r3x + r0x;
                                        const float r9z = r3z + r0x;
                                        const float r9w = r3w + r0x;
                                        const float r1x = r9x + rcpC0x;
                                        const float r1z = uOff_1z + r0x;
                                        const float r1w = uOff_1w + r0x;
                                        const float r2x = uOff_2x + r0x;
                                        const float r2z = uOff_2z + r0x;
                                        const bool allUFinite = finiteConsts && std::isfinite(r0x);

                                        float m0[5][4]{}, m1[5][4]{};
                                        if (ps0.valid && ps0.isResolvedRgba8)
                                        {
                                            const uint8_t* rowBytes = rowBytesRgba;
                                            if (!fastScreenVpos)
                                            {
                                                float fy = vCoord * uvHF + kRound;
                                                if (!std::isfinite(fy)) fy = 0.0f;
                                                const uint32_t iy = wrapFast(fastFloorI(fy), h, pow2H, ps0.clampY);
                                                rowBytes = ps0.resolvedBytes + size_t(iy) * w * 4u;
                                            }
                                            const float uCoords[8]{ r9x, r1x, r9z, r9w, r2x, r2z, r1w, r1z };
                                            for (uint32_t t = 0; t < 8u; t++)
                                            {
                                                float fx = uCoords[t] * uvWF + kRound;
                                                if (!allUFinite && !std::isfinite(fx)) fx = 0.0f;
                                                const uint32_t ix = wrapFast(fastFloorI(fx), w, pow2W, ps0.clampX);
                                                const uint8_t* p = rowBytes + ix * 4u;
                                                float* dst = (t < 4u) ? m0[t] : m1[t - 4u];
                                                if (simpleSwz)
                                                {
                                                    dst[0] = float(p[rIdx]) * kInv255;
                                                    dst[1] = float(p[1])    * kInv255;
                                                    dst[2] = float(p[bIdx]) * kInv255;
                                                    dst[3] = float(p[3])    * kInv255;
                                                }
                                                else
                                                {
                                                    const float rawC[4]{
                                                        float(p[rIdx]) * kInv255,
                                                        float(p[1])    * kInv255,
                                                        float(p[bIdx]) * kInv255,
                                                        float(p[3])    * kInv255,
                                                    };
                                                    for (uint32_t c = 0; c < 4u; c++)
                                                    {
                                                        const uint32_t s = (ps0.swz >> (3u * c)) & 7u;
                                                        float vComp = (s < 4u) ? rawC[s] : (s == 5u ? 1.0f : 0.0f);
                                                        if (s < 4u && ps0.signBiased[s]) vComp = vComp * 2.0f - 1.0f;
                                                        if (s < 4u && ps0.intNum) vComp *= memExpIntScale(ps0.format, s);
                                                        dst[c] = vComp * ps0.expScale;
                                                    }
                                                }
                                            }
                                        }
                                        else if (ps0.valid && ps0.directGuest && ps0.directHost)
                                        {
                                            auto swapTexWord = [](uint32_t word, gpu::TextureEndian end) noexcept -> uint32_t {
                                                switch (end)
                                                {
                                                case gpu::TextureEndian::k8in16:
                                                    return ((word & 0x00FF00FFu) << 8) | ((word >> 8) & 0x00FF00FFu);
                                                case gpu::TextureEndian::k8in32:
                                                    return __builtin_bswap32(word);
                                                case gpu::TextureEndian::k16in32:
                                                    return (word << 16) | (word >> 16);
                                                default:
                                                    return word;
                                                }
                                            };
                                            uint32_t iy = rowIyDirect;
                                            size_t linearRowOff = rowLinearOffDirect;
                                            if (!fastScreenVpos)
                                            {
                                                float fy = vCoord * hF;
                                                if (!std::isfinite(fy)) fy = 0.0f;
                                                iy = wrapFast(fastFloorI(fy), h, pow2H, ps0.clampY);
                                                linearRowOff = size_t(iy) * ps0.directRowBytes;
                                            }
                                            const uint32_t bpp = 1u << ps0.directBppLog2;
                                            const float uCoords[8]{ r9x, r1x, r9z, r9w, r2x, r2z, r1w, r1z };
                                            for (uint32_t t = 0; t < 8u; t++)
                                            {
                                                float fx = uCoords[t] * wF;
                                                if (!allUFinite && !std::isfinite(fx)) fx = 0.0f;
                                                const uint32_t ix = wrapFast(fastFloorI(fx), w, pow2W, ps0.clampX);
                                                const size_t byteOff = ps0.directTiled
                                                    ? size_t(uint32_t(gpu::TiledOffset2D(int32_t(ix), int32_t(iy),
                                                                                         ps0.directPitchBlocks,
                                                                                         ps0.directBppLog2)))
                                                    : (linearRowOff + (size_t(ix) << ps0.directBppLog2));
                                                float rawC[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
                                                if (byteOff + bpp <= ps0.directExtent)
                                                {
                                                    const uint8_t* src = ps0.directHost + byteOff;
                                                    switch (ps0.format)
                                                    {
                                                    case 38u:
                                                    {
                                                        uint32_t w4[4];
                                                        std::memcpy(w4, src, 16u);
                                                        for (int c = 0; c < 4; c++)
                                                            rawC[c] = std::bit_cast<float>(swapTexWord(w4[c], ps0.directEndian));
                                                        break;
                                                    }
                                                    case 37u:
                                                    {
                                                        uint32_t w2[2];
                                                        std::memcpy(w2, src, 8u);
                                                        rawC[0] = std::bit_cast<float>(swapTexWord(w2[0], ps0.directEndian));
                                                        rawC[1] = std::bit_cast<float>(swapTexWord(w2[1], ps0.directEndian));
                                                        break;
                                                    }
                                                    case 36u:
                                                    {
                                                        uint32_t w1;
                                                        std::memcpy(&w1, src, 4u);
                                                        rawC[0] = std::bit_cast<float>(swapTexWord(w1, ps0.directEndian));
                                                        break;
                                                    }
                                                    case 32u:
                                                    {
                                                        uint32_t w2[2];
                                                        std::memcpy(w2, src, 8u);
                                                        w2[0] = swapTexWord(w2[0], ps0.directEndian);
                                                        w2[1] = swapTexWord(w2[1], ps0.directEndian);
                                                        rawC[0] = UnpackXboxFloat16(uint16_t(w2[0] & 0xFFFFu));
                                                        rawC[1] = UnpackXboxFloat16(uint16_t(w2[0] >> 16));
                                                        rawC[2] = UnpackXboxFloat16(uint16_t(w2[1] & 0xFFFFu));
                                                        rawC[3] = UnpackXboxFloat16(uint16_t(w2[1] >> 16));
                                                        break;
                                                    }
                                                    case 26u:
                                                    {
                                                        uint32_t w2[2];
                                                        std::memcpy(w2, src, 8u);
                                                        w2[0] = swapTexWord(w2[0], ps0.directEndian);
                                                        w2[1] = swapTexWord(w2[1], ps0.directEndian);
                                                        rawC[0] = float(w2[0] & 0xFFFFu) * kInv65535;
                                                        rawC[1] = float(w2[0] >> 16) * kInv65535;
                                                        rawC[2] = float(w2[1] & 0xFFFFu) * kInv65535;
                                                        rawC[3] = float(w2[1] >> 16) * kInv65535;
                                                        break;
                                                    }
                                                    case 6u:
                                                    {
                                                        uint32_t w1;
                                                        std::memcpy(&w1, src, 4u);
                                                        w1 = swapTexWord(w1, ps0.directEndian);
                                                        rawC[0] = float(w1 & 0xFFu) * kInv255;
                                                        rawC[1] = float((w1 >> 8) & 0xFFu) * kInv255;
                                                        rawC[2] = float((w1 >> 16) & 0xFFu) * kInv255;
                                                        rawC[3] = float((w1 >> 24) & 0xFFu) * kInv255;
                                                        break;
                                                    }
                                                    default:
                                                        break;
                                                    }
                                                }
                                                float* dst = (t < 4u) ? m0[t] : m1[t - 4u];
                                                if (simpleSwz)
                                                {
                                                    std::memcpy(dst, rawC, 16u);
                                                }
                                                else
                                                {
                                                    for (uint32_t c = 0; c < 4u; c++)
                                                    {
                                                        const uint32_t s = (ps0.swz >> (3u * c)) & 7u;
                                                        float vComp = (s < 4u) ? rawC[s] : (s == 5u ? 1.0f : 0.0f);
                                                        if (s < 4u && ps0.signBiased[s]) vComp = vComp * 2.0f - 1.0f;
                                                        if (s < 4u && ps0.intNum) vComp *= memExpIntScale(ps0.format, s);
                                                        dst[c] = vComp * ps0.expScale;
                                                    }
                                                }
                                            }
                                        }
                                        else if (directCachedFmt)
                                        {
                                            size_t rowBase = rowBaseCached;
                                            if (!fastScreenVpos)
                                            {
                                                float fy = vCoord * hF;
                                                if (!std::isfinite(fy)) fy = 0.0f;
                                                const uint32_t iy = wrapFast(fastFloorI(fy), h, pow2H, ps0.clampY);
                                                rowBase = size_t(iy) * rowPixels0;
                                            }
                                            const float uCoords[8]{ r9x, r1x, r9z, r9w, r2x, r2z, r1w, r1z };
                                            for (uint32_t t = 0; t < 8u; t++)
                                            {
                                                float fx = uCoords[t] * wF;
                                                if (!allUFinite && !std::isfinite(fx)) fx = 0.0f;
                                                const uint32_t ix = wrapFast(fastFloorI(fx), w, pow2W, ps0.clampX);
                                                const size_t texelIdx = rowBase + ix;
                                                float rawC[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
                                                switch (ps0.format)
                                                {
                                                case 38u:
                                                    if ((texelIdx + 1u) * 16u <= availBytes0)
                                                        std::memcpy(rawC, rawBytes0 + texelIdx * 16u, 16u);
                                                    break;
                                                case 37u:
                                                    if ((texelIdx + 1u) * 8u <= availBytes0)
                                                        std::memcpy(rawC, rawBytes0 + texelIdx * 8u, 8u);
                                                    break;
                                                case 36u:
                                                    if ((texelIdx + 1u) * 4u <= availBytes0)
                                                        std::memcpy(rawC, rawBytes0 + texelIdx * 4u, 4u);
                                                    break;
                                                case 32u:
                                                    if ((texelIdx + 1u) * 8u <= availBytes0)
                                                    {
                                                        uint16_t h4[4];
                                                        std::memcpy(h4, rawBytes0 + texelIdx * 8u, 8u);
                                                        for (int c = 0; c < 4; c++) rawC[c] = UnpackXboxFloat16(h4[c]);
                                                    }
                                                    break;
                                                case 26u:
                                                    if ((texelIdx + 1u) * 8u <= availBytes0)
                                                    {
                                                        uint16_t u4[4];
                                                        std::memcpy(u4, rawBytes0 + texelIdx * 8u, 8u);
                                                        for (int c = 0; c < 4; c++) rawC[c] = float(u4[c]) * kInv65535;
                                                    }
                                                    break;
                                                case 6u:
                                                    if ((texelIdx + 1u) * 4u <= availBytes0)
                                                    {
                                                        const uint8_t* p = rawBytes0 + texelIdx * 4u;
                                                        for (int c = 0; c < 4; c++) rawC[c] = float(p[c]) * kInv255;
                                                    }
                                                    break;
                                                default:
                                                    break;
                                                }
                                                float* dst = (t < 4u) ? m0[t] : m1[t - 4u];
                                                if (simpleSwz)
                                                {
                                                    std::memcpy(dst, rawC, 16u);
                                                }
                                                else
                                                {
                                                    for (uint32_t c = 0; c < 4u; c++)
                                                    {
                                                        const uint32_t s = (ps0.swz >> (3u * c)) & 7u;
                                                        float vComp = (s < 4u) ? rawC[s] : (s == 5u ? 1.0f : 0.0f);
                                                        if (s < 4u && ps0.signBiased[s]) vComp = vComp * 2.0f - 1.0f;
                                                        if (s < 4u && ps0.intNum) vComp *= memExpIntScale(ps0.format, s);
                                                        dst[c] = vComp * ps0.expScale;
                                                    }
                                                }
                                            }
                                        }
                                        else
                                        {
                                            sampleTextureSlot(0, r9x, vCoord, false, 0, 0, m0[0]);
                                            sampleTextureSlot(0, r1x, vCoord, false, 0, 0, m0[1]);
                                            sampleTextureSlot(0, r9z, vCoord, false, 0, 0, m0[2]);
                                            sampleTextureSlot(0, r9w, vCoord, false, 0, 0, m0[3]);
                                            sampleTextureSlot(0, r2x, vCoord, false, 0, 0, m1[0]);
                                            sampleTextureSlot(0, r2z, vCoord, false, 0, 0, m1[1]);
                                            sampleTextureSlot(0, r1w, vCoord, false, 0, 0, m1[2]);
                                            sampleTextureSlot(0, r1z, vCoord, false, 0, 0, m1[3]);
                                        }

                                        const float rz0 = fastScreenVpos ? rowRz0 : (c0[2] * float(fastFloorI(vCoord * c0[1])));
                                        const float iy0 = float(fastFloorI(r9x * c0[0]));
                                        const float rw0 = rz0 + iy0;
                                        const float rx1 = (c253[3] + iy0) + rz0;

                                        const float eA0[4]{
                                            rw0 * c255[0] + c1[0],
                                            rw0 * c255[1] + c1[1],
                                            rw0 * c255[0] + c1[2],
                                            rw0 * c255[0] + c1[3],
                                        };
                                        fastCommit4Local(eA0, m0);

                                        const float eA1[4]{
                                            rx1 * c255[0] + c1[0],
                                            rx1 * c255[1] + c1[1],
                                            rx1 * c255[0] + c1[2],
                                            rx1 * c255[0] + c1[3],
                                        };
                                        fastCommit4Local(eA1, m1);
                                    }
                                }
                            };

                            PsSliceDirty sds[4]{};
                            if ((x1 - x0) * (y1 - y0) >= 1024 && (y1 - y0) >= 12)
                            {
                                s_memExpPool.Run4Slices(y0, y1, [&](uint32_t sIdx, int32_t r0, int32_t r1) {
                                    runRows8d28(r0, r1, sds[sIdx]);
                                });
                            }
                            else
                            {
                                runRows8d28(y0, y1, sds[0]);
                            }
                            for (const PsSliceDirty& sd : sds)
                            {
                                if (!sd.wrote) continue;
                                dirtyPhysMin = std::min(dirtyPhysMin, sd.physMin);
                                dirtyPhysMax = std::max(dirtyPhysMax, sd.physMax);
                                dirtyVaMin   = std::min(dirtyVaMin, sd.vaMin);
                                dirtyVaMax   = std::max(dirtyVaMax, sd.vaMax);
                                wroteAnyExport = true;
                            }
                            g.memExportPsPixels += uint64_t(x1 - x0) * uint64_t(y1 - y0);
                            continue;
                        }
                        for (int32_t py = y0; py < y1; py++)
                        {
                            const float cy = float(py) + 0.5f - vy[0];
                            for (int32_t px = x0; px < x1; px++)
                            {
                                const float cx = float(px) + 0.5f - vx[0];
                                const float w1 = (cx * (vy[2] - vy[0]) - (vx[2] - vx[0]) * cy) * invDet;
                                const float w2 = ((vx[1] - vx[0]) * cy - cx * (vy[1] - vy[0])) * invDet;
                                const float w0 = 1.0f - w1 - w2;
                                if (fastPs9b32)
                                {
                                    auto fastFloorI = [](float x) noexcept -> int32_t {
                                        const int32_t i = int32_t(x);
                                        return i - (float(i) > x ? 1 : 0);
                                    };
                                    auto wrapFast = [](int32_t c, uint32_t dim, gpu::TextureClamp mode) noexcept -> uint32_t {
                                        if (dim <= 1) return 0;
                                        if (mode == gpu::TextureClamp::Repeat)
                                        {
                                            if ((dim & (dim - 1u)) == 0u) return uint32_t(c) & (dim - 1u);
                                            int32_t m = c % int32_t(dim);
                                            return uint32_t(m < 0 ? m + int32_t(dim) : m);
                                        }
                                        return uint32_t(std::clamp<int32_t>(c, 0, int32_t(dim) - 1));
                                    };
                                    float r0[4]{
                                        w0 * vInterp[0][0] + w1 * vInterp[1][0] + w2 * vInterp[2][0],
                                        w0 * vInterp[0][1] + w1 * vInterp[1][1] + w2 * vInterp[2][1],
                                        w0 * vInterp[0][2] + w1 * vInterp[1][2] + w2 * vInterp[2][2],
                                        w0 * vInterp[0][3] + w1 * vInterp[1][3] + w2 * vInterp[2][3],
                                    };
                                    if (paramGenEn && paramGenReg == 0u)
                                    {
                                        r0[0] = float(px) - vposOffX;
                                        r0[1] = float(py) - vposOffY;
                                    }
                                    float tap[4][4][4]{};
                                    const PreparedMemExportSlot& ps0 = preparedSlots[0];
                                    if (ps0.valid && ps0.isResolvedRgba8)
                                    {
                                        constexpr float kRound = 1.5f / 1024.0f;
                                        constexpr float kInv255 = 1.0f / 255.0f;
                                        const float baseFx = r0[0] * float(ps0.width) + kRound;
                                        const float baseFy = r0[1] * float(ps0.height) + kRound;
                                        uint32_t ixLut[4], iyLut[4];
                                        static constexpr float kHalfOff[4] = { -1.5f, -0.5f, 0.5f, 1.5f };
                                        for (int i = 0; i < 4; i++)
                                        {
                                            float fx = baseFx + kHalfOff[i];
                                            float fy = baseFy + kHalfOff[i];
                                            if (!std::isfinite(fx)) fx = 0.0f;
                                            if (!std::isfinite(fy)) fy = 0.0f;
                                            ixLut[i] = wrapFast(fastFloorI(fx), ps0.width, ps0.clampX);
                                            iyLut[i] = wrapFast(fastFloorI(fy), ps0.height, ps0.clampY);
                                        }
                                        const uint32_t rIdx = ps0.resolvedSwapRB ? 2u : 0u;
                                        const uint32_t bIdx = ps0.resolvedSwapRB ? 0u : 2u;
                                        const bool simpleRgba = (ps0.swz == ((0u) | (1u << 3) | (2u << 6) | (3u << 9))) &&
                                                                !ps0.signBiased[0] && !ps0.signBiased[1] &&
                                                                !ps0.signBiased[2] && !ps0.signBiased[3] &&
                                                                ps0.expScale == 1.0f;
                                        for (int yi = 0; yi < 4; yi++)
                                        {
                                            const uint8_t* rowBytes = ps0.resolvedBytes + size_t(iyLut[yi]) * ps0.width * 4u;
                                            for (int xi = 0; xi < 4; xi++)
                                            {
                                                const uint8_t* p = rowBytes + ixLut[xi] * 4u;
                                                float* dst = tap[yi][xi];
                                                if (simpleRgba)
                                                {
                                                    dst[0] = float(p[rIdx]) * kInv255;
                                                    dst[1] = float(p[1])    * kInv255;
                                                    dst[2] = float(p[bIdx]) * kInv255;
                                                    dst[3] = float(p[3])    * kInv255;
                                                }
                                                else
                                                {
                                                    const float rawC[4]{
                                                        float(p[rIdx]) * kInv255,
                                                        float(p[1])    * kInv255,
                                                        float(p[bIdx]) * kInv255,
                                                        float(p[3])    * kInv255,
                                                    };
                                                    for (uint32_t c = 0; c < 4; c++)
                                                    {
                                                        const uint32_t s = (ps0.swz >> (3 * c)) & 7u;
                                                        float vComp = (s < 4) ? rawC[s] : (s == 5 ? 1.0f : 0.0f);
                                                        if (ps0.signBiased[std::min(s, 3u)]) vComp = vComp * 2.0f - 1.0f;
                                                        dst[c] = vComp * ps0.expScale;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    else
                                    {
                                        static constexpr int32_t kOff[4] = { -3, -1, 1, 3 };
                                        for (int yi = 0; yi < 4; yi++)
                                            for (int xi = 0; xi < 4; xi++)
                                                sampleTextureSlot(0u, r0[0], r0[1], false, kOff[xi], kOff[yi], tap[yi][xi]);
                                    }

                                    auto sampleSlot1R = [&](float u, float v) -> float {
                                        const PreparedMemExportSlot& ps1 = preparedSlots[1];
                                        if (ps1.valid && !ps1.isResolvedRgba8 && ps1.cached)
                                        {
                                            const CachedMemExportTex* found = ps1.cached;
                                            const uint32_t w = ps1.width, h = ps1.height;
                                            float fx = u * float(w);
                                            float fy = v * float(h);
                                            if (!std::isfinite(fx)) fx = 0.0f;
                                            if (!std::isfinite(fy)) fy = 0.0f;
                                            const uint32_t ix = wrapFast(fastFloorI(fx), w, ps1.clampX);
                                            const uint32_t iy = wrapFast(fastFloorI(fy), h, ps1.clampY);
                                            const uint32_t rowPixels = std::max(w, found->raw.levels[0].blocksWide);
                                            const uint8_t* bytes = found->raw.bytes.data() + found->raw.levels[0].offset;
                                            const size_t avail = found->raw.bytes.size() - found->raw.levels[0].offset;
                                            const size_t texelIdx = size_t(iy) * rowPixels + ix;
                                            const uint32_t s0 = ps1.swz & 7u;
                                            if (s0 < 4u && ps1.format == 36 && (texelIdx + 1) * 4 <= avail)
                                            {
                                                float val = 0.0f;
                                                if (s0 == 0u) std::memcpy(&val, bytes + texelIdx * 4, 4);
                                                if (ps1.signBiased[s0]) val = val * 2.0f - 1.0f;
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 30 && (texelIdx + 1) * 2 <= avail)
                                            {
                                                uint16_t h1 = 0;
                                                std::memcpy(&h1, bytes + texelIdx * 2, 2);
                                                float val = (s0 == 0u) ? UnpackXboxFloat16(h1) : 0.0f;
                                                if (ps1.signBiased[s0]) val = val * 2.0f - 1.0f;
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 25 && (texelIdx + 1) * 4 <= avail)
                                            {
                                                uint16_t u2[2]{};
                                                std::memcpy(u2, bytes + texelIdx * 4, 4);
                                                if (s0 >= 2u) return 0.0f;
                                                float val = ps1.intNum
                                                    ? (ps1.signBiased[s0] ? (float(u2[s0]) * 2.0f - 65535.0f) : float(u2[s0]))
                                                    : (ps1.signBiased[s0] ? (float(u2[s0]) * (2.0f / 65535.0f) - 1.0f) : (float(u2[s0]) * (1.0f / 65535.0f)));
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 24 && (texelIdx + 1) * 2 <= avail)
                                            {
                                                uint16_t u1 = 0;
                                                std::memcpy(&u1, bytes + texelIdx * 2, 2);
                                                if (s0 != 0u) return 0.0f;
                                                float val = ps1.intNum
                                                    ? (ps1.signBiased[0] ? (float(u1) * 2.0f - 65535.0f) : float(u1))
                                                    : (ps1.signBiased[0] ? (float(u1) * (2.0f / 65535.0f) - 1.0f) : (float(u1) * (1.0f / 65535.0f)));
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 10 && (texelIdx + 1) * 2 <= avail)
                                            {
                                                if (s0 >= 2u) return 0.0f;
                                                const uint8_t b = bytes[texelIdx * 2 + s0];
                                                float val = ps1.intNum
                                                    ? (ps1.signBiased[s0] ? (float(b) * 2.0f - 255.0f) : float(b))
                                                    : (ps1.signBiased[s0] ? (float(b) * (2.0f / 255.0f) - 1.0f) : (float(b) * (1.0f / 255.0f)));
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 6 && (texelIdx + 1) * 4 <= avail)
                                            {
                                                const uint8_t b = bytes[texelIdx * 4 + s0];
                                                float val = ps1.intNum
                                                    ? (ps1.signBiased[s0] ? (float(b) * 2.0f - 255.0f) : float(b))
                                                    : (ps1.signBiased[s0] ? (float(b) * (2.0f / 255.0f) - 1.0f) : (float(b) * (1.0f / 255.0f)));
                                                return val * ps1.expScale;
                                            }
                                            if (s0 < 4u && ps1.format == 2 && texelIdx + 1 <= avail)
                                            {
                                                if (s0 != 0u) return 0.0f;
                                                const uint8_t b = bytes[texelIdx];
                                                float val = ps1.intNum
                                                    ? (ps1.signBiased[0] ? (float(b) * 2.0f - 255.0f) : float(b))
                                                    : (ps1.signBiased[0] ? (float(b) * (2.0f / 255.0f) - 1.0f) : (float(b) * (1.0f / 255.0f)));
                                                return val * ps1.expScale;
                                            }
                                        }
                                        float ft[4]{};
                                        sampleTextureSlot(1u, u, v, false, 0, 0, ft);
                                        return ft[0];
                                    };

                                    float eA[4]{}, eM[5][4]{};
                                    ExecuteFastPs9b32Pixel(
                                        r0[0], r0[1], r0[2], r0[3],
                                        c0, c1, c251, c252, c253, c254, c255,
                                        tap, sampleSlot1R, eA, eM);
                                    commitExport(eA, eM, 0x03u);
                                }
                                else
                                {
                                    float r[64][4]{};
                                    for (int c = 0; c < 4; c++)
                                        r[0][c] = w0 * vInterp[0][c] + w1 * vInterp[1][c] + w2 * vInterp[2][c];
                                    if (paramGenEn && paramGenReg < 64u)
                                    {
                                        r[paramGenReg][0] = float(px) - vposOffX;
                                        r[paramGenReg][1] = float(py) - vposOffY;
                                    }
                                    runInvocation(psFlow, psWords, psWordCount, psConstBase, r);
                                }
                                g.memExportPsPixels++;
                            }
                        }
                    }
                }
            }
            const uint64_t psNs = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - tPs0).count());
            g.memExportPsNs += psNs;
            {
                gpu::TextureFetch tf0;
                for (uint32_t i = 0; i < 6; i++)
                    tf0.d[i] = g.registers[gpu::kConstantBaseFetch + i];
                const PreparedMemExportSlot& s0 = preparedSlots[0];
                const int psMode = s0.isResolvedRgba8 ? 0 : s0.directGuest ? 1 : s0.cached ? 2 : 3;
                bf3::ftrace::NoteMemExportPs(
                    g.shaderHash[0], g.shaderHash[1], lastBoxW, lastBoxH,
                    uint32_t(g.memExportPsPixels - prevPsPixels), psNs / 1000u,
                    tf0.BaseAddress(), tf0.Format(), tf0.Width(), tf0.Height(), psMode);
            }
        }

        if (wroteAnyExport)
        {
            if (gpu::watch::Enabled() && dirtyVaMax > dirtyVaMin)
                gpu::watch::WillWrite(dirtyVaMin, dirtyVaMax - dirtyVaMin);
            std::atomic_thread_fence(std::memory_order_release);
            if (dirtyPhysMax > dirtyPhysMin)
            {
                vk::renderer::BeforeStreamWrite(dirtyPhysMin, dirtyPhysMax - dirtyPhysMin);
                vk::textures::MemoryWritten(dirtyPhysMin, dirtyPhysMax - dirtyPhysMin);
            }
        }
        return true;
    }

    void ExecuteDraw(Source& s, uint32_t count)
    {
        if (count < 1) return;
        g.idleSinceDraw = false;
        const gpu::DrawInitiator draw{ s.Next() };
        WriteRegister(gpu::VGT_DRAW_INITIATOR, draw.value);

        // An auto-indexed draw has the shader compute its own indices.
        uint32_t dmaBase = 0, dmaSize = 0;
        const bool indexed = draw.SourceSelect() == 0;
        if (indexed && count >= 3)
        {
            dmaBase = s.Next();
            dmaSize = s.Next();
        }

        const uint32_t primitive = draw.PrimitiveType();
        const gpu::EdramMode mode = gpu::EdramMode(g.registers[gpu::RB_MODECONTROL] & 0x7);
        CensusDraw(g.registers, primitive, draw.IndexCount(), indexed, mode);
        if (imagepool::CopiesWaiting())
            imagepool::AtDraw(g.registers[gpu::kConstantBaseAlu], g.shaderHash[0]);
        if (DumpingTextures()) DumpBoundTextures(g.registers);

        const bool wasMemExport = (mode != gpu::EdramMode::Copy) &&
                                  ExecuteVertexMemExport(draw, indexed, dmaBase);
        const bool pureVsMemExport = wasMemExport &&
                                     (g.registers[gpu::RB_COLOR_MASK] & 0xFu) == 0u &&
                                     (g.registers[gpu::RB_DEPTHCONTROL] & 0x7u) == 0u;

        if (Rendering() && !pureVsMemExport)
        {
            const auto t0 = std::chrono::steady_clock::now();
            if (mode == gpu::EdramMode::Copy)
            {
                vk::renderer::Resolve(g.registers);
                g.resolveCallNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0).count());
            }
            else
            {
                vk::renderer::DrawCall call;
                call.primitive = primitive;
                call.indexCount = draw.IndexCount();
                call.indexed = indexed;
                call.index32 = draw.Index32();
                // Physical, as every address the GPU is handed is.
                call.indexAddress = indexed ? kernel::FromPhysical(dmaBase) : 0;
                call.vertexCode = g.shader[0].data();
                call.vertexWords = g.shader[0].size();
                call.vertexHash = g.shaderHash[0];
                call.pixelCode = g.shader[1].data();
                call.pixelWords = g.shader[1].size();
                call.pixelHash = g.shaderHash[1];
                vk::renderer::Draw(g.registers, call);
                g.drawCallNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0).count());
            }
        }
        TraceDraw(draw, indexed, dmaBase, dmaSize);
    }

    void ExecuteIndirect(uint32_t physicalAddress, uint32_t sizeDwords, int depth)
    {
        if (depth > 8 || !sizeDwords) return;
        // Ring-level indirect buffers are 32-byte aligned, while Frostbite's
        // sub-command-buffers chained via INDIRECT_BUFFER_PFD are dword-aligned.
        if ((physicalAddress & 0x3) || sizeDwords > (256u << 10))
        {
            g.implausibleBuffers++;
            return;
        }
        const uint32_t va = kernel::FromPhysical(physicalAddress);
        if (!va) return;

        Source ib{ va, 0, 0, sizeDwords };
        Execute(ib, depth + 1);
        g.buffers++;
        if (ib.lostStep) g.buffersLostStep++;
    }

    // WAIT_REG_MEM: the command processor stalls until a register or a dword of
    // memory matches. D3D's flip handshake is built on it -- wait for the
    // scratch write-back of the handler it names, raise the interrupt, wait for
    // the handler to clear the request. Waited for as Xenia waits, but not for
    // ever.
    void WaitRegMem(uint32_t info, uint32_t address, uint32_t reference, uint32_t mask)
    {
        constexpr uint32_t kCoherStatusHost = 0x0A31;
        const bool memory = (info & 0x10) != 0;
        const volatile uint32_t* word = nullptr;
        if (memory)
        {
            const uint32_t va = kernel::FromPhysical(address & ~3u);
            if (!va) return;
            word = reinterpret_cast<const volatile uint32_t*>(GuestPtr<uint8_t>(va));
        }
        else if (!g.registers.InRange(address)) return;
        const auto current = [&]() -> uint32_t {
            if (!memory)
            {
                // A coherency request is complete as soon as it is made: nothing
                // caches guest memory ahead of the GPU.
                if (address == kCoherStatusHost)
                    g.registers.Write(address, g.registers[address] & ~0x80000000u);
                return g.registers[address];
            }
            // The guest's bytes as a host dword, then the swap the address' low
            // two bits ask for, as Xenia's GpuSwap does.
            const uint32_t raw = *word;
            switch (address & 3)
            {
            case 1:  return ((raw & 0x00FF00FFu) << 8) | ((raw >> 8) & 0x00FF00FFu);
            case 2:  return __builtin_bswap32(raw);
            case 3:  return (raw << 16) | (raw >> 16);
            default: return raw;
            }
        };
        const auto matches = [&](uint32_t value) {
            value &= mask;
            switch (info & 7)
            {
            case 1:  return value <  reference;
            case 2:  return value <= reference;
            case 3:  return value == reference;
            case 4:  return value != reference;
            case 5:  return value >= reference;
            case 6:  return value >  reference;
            case 7:  return true;
            default: return false;
            }
        };
        g.regMemWaits++;
        if (matches(current())) return;
        if (memory)
        {
            DeliverOcclusionQueries();
            if (matches(current())) return;
        }
        for (uint32_t spin = 0; spin < 2048; spin++)
        {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
            __builtin_ia32_pause();
#elif defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#endif
            if (matches(current())) return;
        }
        g.regMemStalls++;
        g.regMemStallsAll++;

        const auto began = std::chrono::steady_clock::now();
        const auto waited = [&] { return std::chrono::steady_clock::now() - began; };
        bool matched = false;
        uint32_t polls = 0;
        while (Running())
        {
            DeliverOcclusionQueries();
            std::this_thread::sleep_for(std::chrono::microseconds(polls++ < 64 ? 12 : 30));
            if (matches(current())) { matched = true; break; }
            if (waited() > std::chrono::milliseconds(120)) break;
        }
        const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(waited()).count();
        g.regMemWaitMicros += uint64_t(micros);
        g.regMemWaitMicrosAll += uint64_t(micros);
        bf3::ftrace::NoteWaitRegMemStall(memory, address, reference, mask, current(), uint64_t(micros), !matched);
        if (matched) return;
        g.regMemTimeouts++;
        g.regMemTimeoutsAll++;
        static uint32_t told = 0;
        if (told++ < 8)
            LOGW("gpu: gave up after 500 ms waiting for %s %08X & %08X to compare"
                 " (function %u) with %08X; it holds %08X",
                 memory ? "memory" : "register", address, mask, info & 7, reference, current());
    }

    // A type-3 packet. `count` is its payload in dwords.
    void ExecuteType3(Source& s, uint32_t header, uint32_t count, int depth)
    {
        const uint32_t opcode = (header >> 8) & 0x7F;
        g.opcodeCount[opcode]++;

        if (!OpcodeName(opcode))
        {
            if (g.unknownOpcodes++ < 32)
                LOGW("pm4: unknown type-3 opcode 0x%02X, %u dwords (header %08X) at %08X (depth %d)",
                     opcode, count, header, s.AddressOf(s.index - 1), depth);
            s.Skip(count);
            return;
        }

        // A predicated packet (bit 0) runs only when the bin select and the bin
        // mask share a bit, and a predicated swap never does -- as Xenia has it.
        if (header & 1)
        {
            if (!(g.binSelect & g.binMask) || opcode == PM4_XE_SWAP)
            {
                g.predicatedSkipped++;
                s.Skip(count);
                return;
            }
            g.predicatedRun++;
        }

        // What a handler consumed is measured rather than declared: one that read
        // past its own packet would shift everything after it.
        const uint32_t before = s.remaining;
        switch (opcode)
        {
        case PM4_INDIRECT_BUFFER:
        case PM4_INDIRECT_BUFFER_PFD:
        {
            if (count < 2) break;
            const uint32_t address = s.Next();
            const uint32_t size    = s.Next() & 0xFFFFF;
            ExecuteIndirect(address, size, depth);
            break;
        }

        case PM4_MEM_WRITE:
        {
            // { address, value... } -- the address' low bits are flags.
            const uint32_t address = s.Next();
            for (uint32_t i = 1; i < count; i++)
                WritePhysical(address + (i - 1) * 4, s.Next());
            break;
        }

        case PM4_EVENT_WRITE_SHD:
        {
            // { initiator, address, value }. Bit 31 of the initiator asks for the
            // GPU's clock instead of the value, which is the timebase's, as
            // Xenia writes it; MW2 has not been seen to ask.
            if (count < 3) break;
            const uint32_t initiator = s.Next();
            const uint32_t address   = s.Next();
            const uint32_t value     = s.Next();
            // An end-of-pipe event: its write lands once the draws before it
            // have run -- which is how D3D's fence, the arena's progress
            // report, tells the title they are done.
            {
                const auto t0 = std::chrono::steady_clock::now();
                vk::renderer::BeforeCompletion();
                g.beforeCompletionNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0).count());
            }
            if (ArenaProgress(address, value)) break;
            WritePhysical(address, (initiator >> 31) ? uint32_t(PPC_QueryTimebase()) : value);
            break;
        }

        case PM4_EVENT_WRITE_CFL:
        {
            // { initiator, address, value }, end of pipe as EVENT_WRITE_SHD.
            if (count < 3) break;
            {
                const auto t0 = std::chrono::steady_clock::now();
                vk::renderer::BeforeCompletion();
                g.beforeCompletionNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0).count());
            }
            s.Next();
            const uint32_t address = s.Next();
            WritePhysical(address, s.Next());
            break;
        }

        case PM4_EVENT_WRITE_ZPD:
            // Unlike the other event writes this one carries only the event
            // initiator: the record's address is a register.
            if (count < 1) break;
            s.Next();
            SampleCountEvent(g.registers[gpu::RB_SAMPLE_COUNT_ADDR]);
            break;

        case PM4_XE_SWAP:
            // The swap packet VdSwap writes into the present segment: the end of
            // a frame as the command processor meets it.
            // Its dwords: a signature, the front buffer, its width and height.
            if (count >= 2)
            {
                s.Next();
                const uint32_t frontBuffer = s.Next();
                if (Rendering())
                {
                    const auto t0 = std::chrono::steady_clock::now();
                    vk::renderer::Swap(frontBuffer);
                    g.swapCallNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - t0).count());
                }
            }
            g.swapsParsed++;
            pacing::Note(pacing::kSwap);
            NoteFrameCost();
            CensusSwap();
            if (imagepool::CopiesWaiting()) imagepool::AtFrameEnd(g.swapsParsed);
            break;

        case PM4_SET_BIN_MASK_LO:
        case PM4_SET_BIN_MASK_HI:
        case PM4_SET_BIN_SELECT_LO:
        case PM4_SET_BIN_SELECT_HI:
        {
            // Half of the 64-bit bin mask or select that predicated packets are
            // tested against.
            if (count < 1) break;
            const uint64_t value = s.Next();
            uint64_t& target = (opcode == PM4_SET_BIN_MASK_LO || opcode == PM4_SET_BIN_MASK_HI)
                             ? g.binMask : g.binSelect;
            if (opcode == PM4_SET_BIN_MASK_LO || opcode == PM4_SET_BIN_SELECT_LO)
                target = (target & 0xFFFFFFFF00000000ull) | value;
            else
                target = (target & 0xFFFFFFFFull) | (value << 32);
            break;
        }

        case PM4_SET_BIN_MASK:
        case PM4_SET_BIN_SELECT:
        {
            // { high, low }
            if (count < 2) break;
            const uint64_t high = s.Next();
            const uint64_t low  = s.Next();
            (opcode == PM4_SET_BIN_MASK ? g.binMask : g.binSelect) = (high << 32) | low;
            break;
        }

        case PM4_IM_LOAD_IMMEDIATE:
        {
            // { type, start<<16 | size, microcode... }
            if (count < 2) break;
            const auto t0 = std::chrono::steady_clock::now();
            const uint32_t type      = s.Next();
            const uint32_t startSize = s.Next();
            const uint32_t immWords = count - 2;
            static std::vector<uint32_t> s_immScratch;
            s_immScratch.resize(immWords);
            for (uint32_t i = 2; i < count; i++) s_immScratch[i - 2] = s.Next();
            // The packet states its length twice, and a real one agrees with itself.
            if ((startSize & 0xFFFF) != immWords) { g.shaderLoadsRefused++; break; }
            const uint32_t slotType = type & 1u;
            if (immWords > 0 && g.shader[slotType].size() == immWords &&
                g.shader[slotType][0] == s_immScratch[0] &&
                g.shader[slotType][immWords - 1] == s_immScratch[immWords - 1] &&
                std::memcmp(g.shader[slotType].data(), s_immScratch.data(), size_t(immWords) * 4u) == 0)
            {
                g.loadShaderCalls++;
                g.loadShaderNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0).count());
                break;
            }
            LoadShaderInPlace(slotType, s_immScratch.data(), immWords);
            g.loadShaderCalls++;
            g.loadShaderNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0).count());
            break;
        }

        case PM4_IM_LOAD:
        {
            // { address|type, start<<16 | size }: the microcode is in memory; the
            // address' low two bits select vertex or pixel.
            if (count < 2) break;
            const auto t0 = std::chrono::steady_clock::now();
            const uint32_t addressType = s.Next();
            const uint32_t startSize   = s.Next();
            const uint32_t va = kernel::FromPhysical(addressType & ~3u);
            const uint32_t sizeDwords = startSize & 0xFFFF;
            if (!va || !sizeDwords || sizeDwords > (64u << 10)) break;
            const uint32_t slotType = addressType & 1u;

            struct CachedImLoad
            {
                uint32_t va = 0;
                uint32_t size = 0;
                uint32_t w0 = 0, wMid = 0, wLast = 0;
                uint64_t hash = 0;
            };
            static CachedImLoad s_imCache[512]{};
            const auto* beWords = GuestPtr<be32>(va);
            const uint32_t raw0 = *reinterpret_cast<const uint32_t*>(&beWords[0]);
            const uint32_t rawMid = *reinterpret_cast<const uint32_t*>(&beWords[sizeDwords >> 1]);
            const uint32_t rawLast = *reinterpret_cast<const uint32_t*>(&beWords[sizeDwords - 1]);
            CachedImLoad& ce = s_imCache[((va >> 5) ^ (sizeDwords * 131u)) & 511u];
            if (ce.va == va && ce.size == sizeDwords &&
                ce.w0 == raw0 && ce.wMid == rawMid && ce.wLast == rawLast && ce.hash != 0 &&
                g.shaderHash[slotType] == ce.hash && g.shader[slotType].size() == sizeDwords)
            {
                g.loadShaderCalls++;
                g.loadShaderNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0).count());
                break;
            }

            static std::vector<uint32_t> s_loadScratch;
            s_loadScratch.resize(sizeDwords);
            for (uint32_t i = 0; i < sizeDwords; i++) s_loadScratch[i] = beWords[i];
            const uint64_t hash = vk::renderer::ShaderHash(s_loadScratch.data(), sizeDwords);
            ce = { va, sizeDwords, raw0, rawMid, rawLast, hash };

            static const bool traced = diag::Flag("MW2_TRACE_SHADER_LOADS");
            static std::unordered_set<uint32_t> told;
            if (traced && told.size() < 2000 && told.insert(va).second)
            {
                LOGI("shader load: %s %u dwords at %08X, %016llX",
                     slotType ? "pixel" : "vertex", sizeDwords, va,
                     (unsigned long long)hash);
            }
            LoadShaderInPlace(slotType, s_loadScratch.data(), sizeDwords, hash);
            g.loadShaderCalls++;
            g.loadShaderNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0).count());
            break;
        }

        case PM4_WAIT_FOR_IDLE:
            // The command processor stops until the GPU has finished everything
            // before. Nothing here runs ahead of the parse to wait for.
            g.idleSinceDraw = true;
            break;

        case PM4_INTERRUPT:
        {
            // { cpu mask }: a command-processor interrupt, once per processor named.
            if (count < 1) break;
            if (g.idleSinceDraw)
            {
                const auto t0 = std::chrono::steady_clock::now();
                vk::renderer::BeforeCompletion();
                g.beforeCompletionNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0).count());
            }
            const auto ti = std::chrono::steady_clock::now();
            RaiseCommandProcessorInterrupt(s.Next());
            g.interruptNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - ti).count());
            break;
        }

        case PM4_SET_CONSTANT:
        {
            // { offset and type, values... }. The type names a constant window; the
            // offset is an index within it.
            if (count < 1) break;
            const uint32_t offsetType = s.Next();
            const uint32_t index = offsetType & 0x7FF;
            const uint32_t kind  = (offsetType >> 16) & 0xFF;
            if (kind >= 5) break;
            for (uint32_t i = 1; i < count; i++)
                WriteRegister(kConstantWindows[kind] + index + (i - 1), s.Next());
            break;
        }

        case PM4_LOAD_ALU_CONSTANT:
        {
            // { physical address, offset and type, size in dwords }: the same five
            // windows SET_CONSTANT names, filled from memory rather than from the
            // stream, as big-endian dwords.
            if (count < 3) break;
            const uint32_t address    = s.Next() & 0x3FFFFFFF;
            const uint32_t offsetType = s.Next();
            const uint32_t sizeDwords = s.Next() & 0xFFF;
            const uint32_t index = offsetType & 0x7FF;
            const uint32_t kind  = (offsetType >> 16) & 0xFF;
            const uint32_t va = kernel::FromPhysical(address);
            if (kind >= 5 || !va || !sizeDwords) break;
            for (uint32_t i = 0; i < sizeDwords; i++)
                WriteRegister(kConstantWindows[kind] + index + i, *GuestPtr<be32>(va + i * 4));
            break;
        }

        case PM4_SET_CONSTANT2:
        case PM4_SET_SHADER_CONSTANTS:
        {
            // The offset is already an absolute register.
            if (count < 1) break;
            const uint32_t index = s.Next() & 0xFFFF;
            for (uint32_t i = 1; i < count; i++) WriteRegister(index + (i - 1), s.Next());
            break;
        }

        case PM4_DRAW_INDX:
            // { viz query token, draw initiator, [dma base, dma size] }
            if (count < 2) break;
            s.Next();
            ExecuteDraw(s, count - 1);
            break;

        case PM4_DRAW_INDX_2:
            // The same without the viz query token: where MW2's draws come from.
            ExecuteDraw(s, count);
            break;

        case PM4_REG_TO_MEM:
        {
            // { register, address }: copy one register to memory.
            if (count < 2) break;
            const uint32_t reg = s.Next() & 0xFFFF;
            WritePhysical(s.Next(), g.registers[reg]);
            break;
        }

        case PM4_WAIT_REG_MEM:
        {
            // { info, address, reference, mask, poll interval }
            if (count < 5) break;
            const uint32_t info      = s.Next();
            const uint32_t address   = s.Next();
            const uint32_t reference = s.Next();
            const uint32_t mask      = s.Next();
            s.Next();
            WaitRegMem(info, address, reference, mask);
            break;
        }

        case PM4_COND_WRITE:
        {
            // { mode, poll address, reference, mask, write address, value }.
            // Nothing here can fail a poll, so the write is taken.
            if (count < 6) break;
            const uint32_t mode = s.Next();
            s.Skip(3);
            const uint32_t writeAddress = s.Next();
            const uint32_t value        = s.Next();
            if (!(mode & 0x100))    // memory, not register
                WritePhysical(writeAddress, value);
            break;
        }

        default:
            break;
        }
        const uint32_t used = before - s.remaining;
        if (used < count) s.Skip(count - used);
    }

    void Execute(Source& s, int depth)
    {
        while (s.remaining)
        {
            if (++g.batchWork > kBatchWorkLimit)
            {
                if (depth == 0) g.batchesAbandoned++;
                return;
            }
            const uint32_t header = s.Next();
            // A zero dword is filler, not a type-0 packet: reading it as one
            // swallows the dword after it.
            if (header == 0) { g.padding++; continue; }

            const uint32_t type = header >> 30;
            const uint32_t payload = (type == 1) ? 2
                                   : (type == 2) ? 0
                                   : ((header >> 16) & 0x3FFF) + 1;
            if (payload > s.remaining)
            {
                s.lostStep = true;
                static uint32_t shown = 0;
                if (shown++ < 8)
                    LOGW("pm4: a packet at %08X (header %08X) runs past the end of its buffer;"
                         " the rest of the buffer is not read", s.AddressOf(s.index - 1), header);
                return;
            }
            g.typeCount[type]++;
            g.packets++;

            switch (type)
            {
            case 0:
            {
                // A run of registers from a base index, or the same register
                // `count` times when ONE_REG_WRITE is set -- how a FIFO register
                // is fed.
                const uint32_t base = header & 0x7FFF;
                const bool one = (header & 0x8000) != 0;
                for (uint32_t i = 0; i < payload; i++)
                    WriteRegister(one ? base : base + i, s.Next());
                break;
            }
            case 1:
            {
                // Two register indices packed into the header.
                const uint32_t first  = header & 0x7FF;
                const uint32_t second = (header >> 11) & 0x7FF;
                WriteRegister(first, s.Next());
                WriteRegister(second, s.Next());
                break;
            }
            case 2:
                break;
            case 3:
                ExecuteType3(s, header, payload, depth);
                break;
            }
        }
    }
}

void gpu::detail::DeliverOcclusionQueries()
{
    vk::renderer::CollectOcclusionQueries(WriteEndRecord);
}

void gpu::detail::FillCommandPerf(gpu::PerfSnapshot& out)
{
    out.drawCallNs         = g.drawCallNs;
    out.resolveCallNs      = g.resolveCallNs;
    out.swapCallNs         = g.swapCallNs;
    out.memExportVsNs      = g.memExportVsNs;
    out.memExportVsCalls   = g.memExportVsCalls;
    out.memExportVsVerts   = g.memExportVsVerts;
    out.memExportPsNs      = g.memExportPsNs;
    out.memExportPsCalls   = g.memExportPsCalls;
    out.memExportPsPixels  = g.memExportPsPixels;
    out.lastMemExportPsHash = g.lastMemExportPsHash;
    out.regMemWaitUs       = g.regMemWaitMicrosAll;
    out.regMemStalls       = g.regMemStallsAll;
    out.regMemTimeouts     = g.regMemTimeoutsAll;
    out.interruptNs        = g.interruptNs;
    out.beforeCompletionNs = g.beforeCompletionNs;
}

void gpu::detail::ExecuteRing(uint32_t base, uint32_t readIndex, uint32_t mask, uint32_t dwords)
{
    if (dwords > 0) bf3::ftrace::NotePm4PacketAfterSwap();
    g.batchWork = 0;
    Source s{ base, readIndex, mask, dwords };
    Execute(s, 0);
}

uint32_t gpu::detail::RegisterOrAperture(uint32_t index)
{
    if (const uint32_t v = g.registers[index]) return v;
    return *GuestPtr<be32>(kRegisterAperture + index * 4);
}

bool gpu::detail::Rendering()
{
    static const bool on = !diag::Text("MW2_RENDER") || diag::Flag("MW2_RENDER");
    return on;
}

void gpu::detail::WritePhysical(uint32_t physicalAddress, uint32_t value)
{
    const uint32_t va = kernel::FromPhysical(physicalAddress & ~3u);
    if (!va) return;
    // The title reads this as soon as it lands. Without a wait for idle, the
    // command processor writes as it meets the packet, ahead of the draws
    // before it, and the title can conclude nothing about them from it.
    if (g.idleSinceDraw) vk::renderer::BeforeCompletion();
    if constexpr (diag::kOn)
        if (const Watch& w = Watched(); va >= w.lo && va < w.hi)
            LOGK("watch: command processor writes %08X = %08X (physical %08X, was %08X)",
             va, value, physicalAddress, uint32_t(*GuestPtr<be32>(va)));
    *GuestPtr<be32>(va) = value;
}

bool gpu::DisplayColourTable(uint32_t out[256])
{
    // Only a ramp the title finished writing. Before the first one is complete
    // the frame is presented untouched.
    if (!g.displayLutReady.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> guard(g.displayLutLock);
    std::memcpy(out, g.displayLut, sizeof g.displayLut);
    return true;
}

void gpu::detail::ReportCommandProcessor()
{
    if constexpr (!diag::kOn) return;
    LOGI("gpu: %llu packets; %llu of %llu indirect buffers lost step, %llu refused as"
         " implausible, %llu ring batches abandoned; %llu padding dwords, %llu unknown opcodes",
         (unsigned long long)g.packets.load(), (unsigned long long)g.buffersLostStep.load(),
         (unsigned long long)g.buffers.load(), (unsigned long long)g.implausibleBuffers.load(),
         (unsigned long long)g.batchesAbandoned.load(), (unsigned long long)g.padding.load(),
         (unsigned long long)g.unknownOpcodes);
    LOGI("gpu: %zu distinct shaders loaded, %llu loads refused as inconsistent",
         g.shadersSeen.size(), (unsigned long long)g.shaderLoadsRefused.load());
    LOGI("gpu: predicated packets: %llu run, %llu skipped", (unsigned long long)g.predicatedRun.load(),
         (unsigned long long)g.predicatedSkipped.load());
    if (g.registerWritesOutOfRange)
        LOGI("gpu: %llu register writes out of range",
             (unsigned long long)g.registerWritesOutOfRange.load());
    if (g.regMemWaits)
        LOGI("gpu: %llu WAIT_REG_MEM packets, %llu found unsatisfied (%.1f ms waited in all),"
             " %llu given up on after 500 ms",
             (unsigned long long)g.regMemWaits.load(), (unsigned long long)g.regMemStalls.load(),
             double(g.regMemWaitMicros.load()) / 1000.0, (unsigned long long)g.regMemTimeouts.load());
    LOGI("gpu: %llu swap packets", (unsigned long long)g.swapsParsed);
    const auto bins = [](const uint64_t* n) {
        char line[160];
        std::snprintf(line, sizeof line,
                      "<8 ms %llu, 8-12 %llu, 12-16.7 %llu, 16.7-20 %llu, 20-33 %llu, 33-50 %llu,"
                      " 50+ %llu", (unsigned long long)n[0], (unsigned long long)n[1],
                      (unsigned long long)n[2], (unsigned long long)n[3], (unsigned long long)n[4],
                      (unsigned long long)n[5], (unsigned long long)n[6]);
        return std::string(line);
    };
    LOGI("gpu: frames by the consumer's CPU time, swap to swap: %s", bins(g.frameCpu).c_str());
    LOGI("gpu: frames by wall time, swap to swap: %s", bins(g.frameWall).c_str());
    LOGI("gpu: consumer breakdown: Draw=%llu ms, Resolve=%llu ms, Swap=%llu ms, BeforeCompletion=%llu ms,"
         " Interrupt=%llu ms, LoadShader=%llu ms (%llu calls), MemExportVS=%llu ms (%llu calls, %llu verts),"
         " MemExportPS=%llu ms (%llu calls, %llu px)",
         (unsigned long long)(g.drawCallNs / 1000000),
         (unsigned long long)(g.resolveCallNs / 1000000),
         (unsigned long long)(g.swapCallNs / 1000000),
         (unsigned long long)(g.beforeCompletionNs / 1000000),
         (unsigned long long)(g.interruptNs / 1000000),
         (unsigned long long)(g.loadShaderNs / 1000000), (unsigned long long)g.loadShaderCalls,
         (unsigned long long)(g.memExportVsNs / 1000000), (unsigned long long)g.memExportVsCalls,
         (unsigned long long)g.memExportVsVerts,
         (unsigned long long)(g.memExportPsNs / 1000000), (unsigned long long)g.memExportPsCalls,
         (unsigned long long)g.memExportPsPixels);
    for (uint32_t t = 0; t < 4; t++)
        if (g.typeCount[t]) LOGI("  type %u: %llu", t, (unsigned long long)g.typeCount[t].load());
    for (uint32_t op = 0; op < 128; op++)
        if (const uint64_t n = g.opcodeCount[op].load())
        {
            const char* name = OpcodeName(op);
            LOGI("  0x%02X %-22s %llu", op, name ? name : "(unknown)", (unsigned long long)n);
        }
}
