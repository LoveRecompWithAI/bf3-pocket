// C++20, runtime/gpu/vulkan/gpu_flight_recorder.cpp, iOS ARM64 Vulkan + MoltenVK + Metal Flight Recorder
#include "gpu_flight_recorder.h"
#include "renderer.h"
#include "texture_cache.h"
#include "../gpu.h"
#include "../../log.h"
#include "../../env.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef MW2_HAVE_VULKAN
#include <vulkan/vulkan.h>
#endif

#ifdef __APPLE__
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <unistd.h>
#include <mach/mach.h>
#include <os/proc.h>
#include <os/signpost.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <MoltenVK/mvk_private_api.h>

extern "C" id MTLCreateSystemDefaultDevice(void);
#endif

namespace
{
    using Clock = std::chrono::steady_clock;

    const auto g_bootTime = Clock::now();

    double ElapsedSec()
    {
        return std::chrono::duration<double>(Clock::now() - g_bootTime).count();
    }

    uint64_t NowNs()
    {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now() - g_bootTime).count());
    }

    bool g_enabled = false;
    std::atomic<void (*)(const char*, unsigned long)> g_liveTraceSink{ nullptr };

    struct TraceFile
    {
        std::mutex lock;
        std::FILE* fp = nullptr;
        std::string path;
        bool initialised = false;

        char ioBuf[65536];

        void OpenIfNeeded(const char* explicitPath = nullptr)
        {
            std::lock_guard g(lock);
            if (initialised && fp) return;
            initialised = true;
            const char* p = explicitPath ? explicitPath : std::getenv("BF3_TRACE_LOG_PATH");
            if (!p || !*p) return;
            path = p;
            fp = std::fopen(path.c_str(), "w");
            if (fp)
            {
                std::setvbuf(fp, ioBuf, _IOFBF, sizeof(ioBuf));
                std::fprintf(fp,
                    "=== BF3 FULL VULKAN + MOLTENVK + METAL + LIGHTING + IO FLIGHT RECORDER ===\n"
                    "Columns in [F]: frame, wallMs, guestGapMs(PPC before 1st PM4), pm4Ms, gpuMs(off/world/post), "
                    "draws(opaque/light/shadow/trans/skip), passes(splits), resolves(rbLag/nz%%), "
                    "memExp(vsCalls/vsUs, psCalls/psPx/psUs), tex(up/restage/inFlightOW/bgtSkip/empty), "
                    "pipes(sync/async/skipDraws), mvk(encMs/subMs/gpuExecMs/drawWaitMs/pipeComp/vramMB), "
                    "ios(footMB/availMB/pageins/faults/csw), io(reads/readKB/maxReadUs)\n\n");
                std::fflush(fp);
            }
        }

        void Write(bool alsoStderr, const char* fmt, ...) __attribute__((format(printf, 3, 4)))
        {
            if (!initialised && g_enabled) OpenIfNeeded(nullptr);
            char buf[4096];
            va_list ap;
            va_start(ap, fmt);
            int n = std::vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
            va_end(ap);
            if (n < 0) return;
            if (size_t(n) >= sizeof(buf) - 2) n = int(sizeof(buf) - 3);

            const double t = ElapsedSec();
            char formatted[4160];
            int fLen = std::snprintf(formatted, sizeof(formatted), "[%9.3f] %s\n", t, buf);
            if (fLen < 0) return;
            if (size_t(fLen) >= sizeof(formatted)) fLen = int(sizeof(formatted) - 1);
            {
                std::lock_guard g(lock);
                if (fp)
                {
                    std::fwrite(formatted, 1, size_t(fLen), fp);
                }
            }
            if (alsoStderr)
            {
                std::fwrite(formatted, 1, size_t(fLen), stderr);
            }
            if (auto sink = g_liveTraceSink.load(std::memory_order_relaxed))
            {
                sink(formatted, static_cast<unsigned long>(fLen));
            }
        }

        void Flush()
        {
            std::lock_guard g(lock);
            if (fp)
            {
                std::fflush(fp);
#ifdef __APPLE__
                ::fsync(::fileno(fp));
#endif
            }
            std::fflush(stderr);
            std::fflush(stdout);
        }
    };

    TraceFile g_log;

    // ---- Device / MoltenVK / Metal handles -------------------------------------
#ifdef MW2_HAVE_VULKAN
    VkDevice g_vkDevice = VK_NULL_HANDLE;
#endif
#ifdef __APPLE__
    PFN_vkGetPerformanceStatisticsMVK g_pfnGetPerfMVK = nullptr;
    PFN_vkGetMoltenVKConfigurationMVK g_pfnGetCfgMVK = nullptr;
    id g_mtlDevice = nil;
    SEL g_selCurrentAlloc = nullptr;
    SEL g_selRecMaxWorkingSet = nullptr;

    struct MvkSnap
    {
        bool valid = false;
        MVKPerformanceStatistics s{};
        uint64_t mtlAllocBytes = 0;
        uint64_t mtlMaxWorkingBytes = 0;
    };
    MvkSnap g_prevMvk{};

    MvkSnap SampleMvk()
    {
        MvkSnap out{};
        if (g_vkDevice && g_pfnGetPerfMVK)
        {
            size_t sz = sizeof(out.s);
            if (g_pfnGetPerfMVK(g_vkDevice, &out.s, &sz) == VK_SUCCESS || sz > 0)
                out.valid = true;
        }
        if (g_mtlDevice && g_selCurrentAlloc)
        {
            auto fn = reinterpret_cast<unsigned long (*)(id, SEL)>(objc_msgSend);
            out.mtlAllocBytes = uint64_t(fn(g_mtlDevice, g_selCurrentAlloc));
            if (g_selRecMaxWorkingSet)
                out.mtlMaxWorkingBytes = uint64_t(fn(g_mtlDevice, g_selRecMaxWorkingSet));
        }
        return out;
    }

    struct DarwinTaskSnap
    {
        uint64_t footprintBytes = 0;
        uint64_t availBytes = 0;
        uint32_t faults = 0;
        uint32_t pageins = 0;
        uint32_t cowFaults = 0;
        uint32_t messagesSent = 0;
        uint32_t messagesRecv = 0;
        uint32_t csw = 0;
    };
    DarwinTaskSnap g_prevTask{};
    bool g_hasPrevTask = false;

    DarwinTaskSnap SampleDarwinTask()
    {
        DarwinTaskSnap s{};
        task_vm_info_data_t vmInfo{};
        mach_msg_type_number_t vmCount = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO,
                      reinterpret_cast<task_info_t>(&vmInfo), &vmCount) == KERN_SUCCESS)
        {
            s.footprintBytes = vmInfo.phys_footprint;
        }
        s.availBytes = os_proc_available_memory();

        task_events_info_data_t ev{};
        mach_msg_type_number_t evCount = TASK_EVENTS_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_EVENTS_INFO,
                      reinterpret_cast<task_info_t>(&ev), &evCount) == KERN_SUCCESS)
        {
            s.faults = uint32_t(ev.faults);
            s.pageins = uint32_t(ev.pageins);
            s.cowFaults = uint32_t(ev.cow_faults);
            s.messagesSent = uint32_t(ev.messages_sent);
            s.messagesRecv = uint32_t(ev.messages_received);
            s.csw = uint32_t(ev.csw);
        }
        return s;
    }

    os_log_t GetSignpostLog()
    {
        static os_log_t s_log = os_log_create("io.bf3recomp.ios", "PointsOfInterest");
        return s_log;
    }

    const char* QueryIosThermalStateName()
    {
        static Class s_procCls = objc_getClass("NSProcessInfo");
        static SEL s_selProc = sel_registerName("processInfo");
        static SEL s_selTherm = sel_registerName("thermalState");
        if (!s_procCls || !s_selProc || !s_selTherm) return "Unknown";
        auto fnObj = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend);
        auto fnInt = reinterpret_cast<long (*)(id, SEL)>(objc_msgSend);
        id proc = fnObj(reinterpret_cast<id>(s_procCls), s_selProc);
        if (!proc) return "Unknown";
        const long st = fnInt(proc, s_selTherm);
        switch (st)
        {
        case 0: return "Nominal";
        case 1: return "Fair";
        case 2: return "Serious";
        case 3: return "Critical";
        default: return "Unknown";
        }
    }
#endif

    // ---- Per-frame Lock-Free / Low-Overhead Accumulators ------------------------

    struct PassRec
    {
        uint32_t cTile = 0, dTile = 0, w = 0, h = 0, fmt = 0, samples = 1, mrt = 1;
        bool clrC = false, clrD = false;
        uint32_t draws = 0;
        const char* endReason = "open";
    };

    struct ResolveRec
    {
        uint32_t addr = 0, tile = 0, w = 0, h = 0, fmt = 0;
        bool depth = false, clr = false, rb = false, ovfSkip = false;
        uint64_t us = 0;
    };

    struct LightTileRbRec
    {
        uint32_t addr = 0, w = 0, h = 0;
        uint64_t curSer = 0, servedSer = 0;
        bool seededZero = false;
        uint32_t nonZeroPct = 0;
        uint32_t hash = 0;
    };

    struct PipeRec
    {
        uint64_t vs = 0, ps = 0;
        uint32_t fmt0 = 0, blend0 = 0, samples = 1;
        bool async = false, rejected = false;
        uint64_t us = 0;
    };

    struct TexEventRec
    {
        uint32_t addr = 0, w = 0, h = 0, fmt = 0, bytes = 0;
        uint64_t extra = 0;
        uint8_t kind = 0; // 1=upload, 2=restage, 3=inFlightOverwrite, 4=budgetSkip, 5=emptyStill, 6=emptyRefilled
        bool rotated = false;
    };

    struct ShaderDrawBucket
    {
        uint64_t vs = 0, ps = 0;
        uint32_t cTile = 0, cFmt = 0, blend0 = 0;
        uint32_t calls = 0;
        uint64_t indices = 0;
        uint32_t arenaBytes = 0;
    };

    struct FrameLedger
    {
        uint64_t swapEndNs = 0;
        uint64_t firstPm4Ns = 0;

        // Presenter metrics (updated asynchronously from main/presenter thread)
        std::atomic<uint64_t> presLastSerial{ 0 };
        std::atomic<uint64_t> presFenceUs{ 0 };
        std::atomic<uint64_t> presAcquireUs{ 0 };
        std::atomic<uint64_t> presSubmitUs{ 0 };
        std::atomic<uint64_t> presPresentUs{ 0 };
        std::atomic<uint32_t> presQueueDepth{ 0 };
        std::atomic<uint32_t> presSuboptimalCount{ 0 };

        // Cross-thread I/O & memory counters
        std::atomic<uint32_t> ioOpenCount{ 0 };
        std::atomic<uint64_t> ioOpenUs{ 0 };
        std::atomic<uint32_t> ioReadCount{ 0 };
        std::atomic<uint64_t> ioReadBytes{ 0 };
        std::atomic<uint64_t> ioReadUs{ 0 };
        std::atomic<uint64_t> ioMaxReadUs{ 0 };
        std::mutex slowIoLock;
        char slowestIoFile[128]{};
        int64_t slowestIoOffset = 0;
        uint32_t slowestIoBytes = 0;

        std::atomic<uint32_t> memVirtOps{ 0 };
        std::atomic<uint64_t> memVirtBytes{ 0 };
        std::atomic<uint32_t> memPhysAllocOps{ 0 };
        std::atomic<uint64_t> memPhysAllocBytes{ 0 };
        std::atomic<uint32_t> memPhysFreeOps{ 0 };
        std::atomic<uint64_t> memPhysFreeBytes{ 0 };

        // Render-thread per-frame state
        PassRec passes[64]{};
        uint32_t passCount = 0;
        uint32_t segSplitStreamWrite = 0;
        uint32_t segSplitCompletion = 0;

        ResolveRec resolves[64]{};
        uint32_t resolveCount = 0;
        uint32_t rbOverlapsSkipped = 0;

        LightTileRbRec lightRbs[16]{};
        uint32_t lightRbCount = 0;

        PipeRec pipes[32]{};
        uint32_t pipeRecCount = 0;
        uint32_t syncPipesBuilt = 0;
        uint64_t syncPipeUs = 0;
        uint32_t asyncPipesBuilt = 0;
        uint64_t asyncPipeUs = 0;

        TexEventRec texEvents[48]{};
        uint32_t texEventCount = 0;
        uint32_t texUploads = 0;
        uint64_t texUploadBytes = 0;
        uint64_t texReadUs = 0;
        uint64_t texStageUs = 0;
        uint32_t texRestages = 0;
        uint32_t texRotations = 0;
        uint32_t texInFlightOverwrites = 0;
        uint32_t texBudgetSkips = 0;
        uint32_t texEmptyStill = 0;
        uint32_t texEmptyRefilled = 0;
        uint32_t texMemExpInvalidations = 0;
        uint32_t texPhysInvalidations = 0;
        uint32_t descNewSets = 0;
        uint32_t descNewPools = 0;
        uint32_t descRetired = 0;

        uint32_t drawsTotal = 0;
        uint32_t drawsShadowDepth = 0;
        uint32_t drawsOpaqueGbuf = 0;
        uint32_t drawsAdditiveLight = 0;
        uint32_t drawsAlphaBlend = 0;
        uint32_t drawsSkippedTotal = 0;
        uint32_t drawsSkippedAsyncPipe = 0;
        uint32_t drawsSkippedArenaFull = 0;

        ShaderDrawBucket topShaders[24]{};
        uint32_t topShaderCount = 0;

        uint32_t vsExpCalls = 0;
        uint32_t vsExpVerts = 0;
        uint64_t vsExpUs = 0;
        uint64_t lastVsExpHash = 0;

        uint32_t psExpCalls = 0;
        uint32_t psExpPixels = 0;
        uint64_t psExpUs = 0;
        uint32_t psExpModeCounts[4]{}; // resolved, directGuest, cached, slow

        uint32_t wrmStalls = 0;
        uint64_t wrmUs = 0;
        uint32_t wrmLastAddr = 0;

        uint32_t fenceWaitCount = 0;
        uint64_t fenceWaitUs = 0;
        const char* slowestFenceReason = "";
        uint64_t slowestFenceUs = 0;

        // Previous frame light metrics for flicker delta detection
        uint32_t prevAdditiveLightDraws = 0;
        uint32_t prevLightTileNzPct = 0;
        uint32_t prevTotalDraws = 0;

        // Terrain VT & outdoor lighting diagnostics (atomic for async readback callbacks)
        std::atomic<uint32_t> vtCompSync{ 0 };
        std::atomic<uint32_t> vtCompDef{ 0 };
        std::atomic<uint32_t> vtCompBlocked{ 0 };
        std::atomic<uint32_t> vtAtlasPatches{ 0 };
        std::atomic<uint64_t> vtAtlasPatchBytes{ 0 };
        std::atomic<uint32_t> resolveMisses{ 0 };
        std::atomic<uint32_t> texFails{ 0 };

        void ResetForNextFrame(uint64_t nowNs)
        {
            swapEndNs = nowNs;
            firstPm4Ns = 0;

            vtCompSync.store(0, std::memory_order_relaxed);
            vtCompDef.store(0, std::memory_order_relaxed);
            vtCompBlocked.store(0, std::memory_order_relaxed);
            vtAtlasPatches.store(0, std::memory_order_relaxed);
            vtAtlasPatchBytes.store(0, std::memory_order_relaxed);
            resolveMisses.store(0, std::memory_order_relaxed);
            texFails.store(0, std::memory_order_relaxed);

            ioOpenCount.store(0, std::memory_order_relaxed);
            ioOpenUs.store(0, std::memory_order_relaxed);
            ioReadCount.store(0, std::memory_order_relaxed);
            ioReadBytes.store(0, std::memory_order_relaxed);
            ioReadUs.store(0, std::memory_order_relaxed);
            ioMaxReadUs.store(0, std::memory_order_relaxed);
            {
                std::lock_guard lk(slowIoLock);
                slowestIoFile[0] = '\0';
                slowestIoOffset = 0;
                slowestIoBytes = 0;
            }
            memVirtOps.store(0, std::memory_order_relaxed);
            memVirtBytes.store(0, std::memory_order_relaxed);
            memPhysAllocOps.store(0, std::memory_order_relaxed);
            memPhysAllocBytes.store(0, std::memory_order_relaxed);
            memPhysFreeOps.store(0, std::memory_order_relaxed);
            memPhysFreeBytes.store(0, std::memory_order_relaxed);

            passCount = 0;
            segSplitStreamWrite = 0;
            segSplitCompletion = 0;
            resolveCount = 0;
            rbOverlapsSkipped = 0;
            lightRbCount = 0;
            pipeRecCount = 0;
            syncPipesBuilt = 0;
            syncPipeUs = 0;
            asyncPipesBuilt = 0;
            asyncPipeUs = 0;

            texEventCount = 0;
            texUploads = 0;
            texUploadBytes = 0;
            texReadUs = 0;
            texStageUs = 0;
            texRestages = 0;
            texRotations = 0;
            texInFlightOverwrites = 0;
            texBudgetSkips = 0;
            texEmptyStill = 0;
            texEmptyRefilled = 0;
            texMemExpInvalidations = 0;
            texPhysInvalidations = 0;
            descNewSets = 0;
            descNewPools = 0;
            descRetired = 0;

            drawsTotal = 0;
            drawsShadowDepth = 0;
            drawsOpaqueGbuf = 0;
            drawsAdditiveLight = 0;
            drawsAlphaBlend = 0;
            drawsSkippedTotal = 0;
            drawsSkippedAsyncPipe = 0;
            drawsSkippedArenaFull = 0;
            topShaderCount = 0;

            vsExpCalls = 0;
            vsExpVerts = 0;
            vsExpUs = 0;
            lastVsExpHash = 0;
            psExpCalls = 0;
            psExpPixels = 0;
            psExpUs = 0;
            std::memset(psExpModeCounts, 0, sizeof(psExpModeCounts));

            wrmStalls = 0;
            wrmUs = 0;
            wrmLastAddr = 0;

            fenceWaitCount = 0;
            fenceWaitUs = 0;
            slowestFenceReason = "";
            slowestFenceUs = 0;
        }
    };

    FrameLedger g_f;
    std::mutex g_pipeAsyncLock;
}

void bf3::ftrace::Init(const char* traceFilePath)
{
    g_enabled = env::Flag("BF3_FLIGHT_RECORDER");
    if (!g_enabled) return;
    g_log.OpenIfNeeded(traceFilePath);
    g_f.swapEndNs = NowNs();
}

void bf3::ftrace::AttachDevice(void* vkInstance, void* vkPhysicalDevice, void* vkDevice, void* vkQueue)
{
    (void)vkInstance; (void)vkQueue;
#ifdef MW2_HAVE_VULKAN
    g_vkDevice = static_cast<VkDevice>(vkDevice);
#endif
#ifdef __APPLE__
    g_pfnGetPerfMVK = reinterpret_cast<PFN_vkGetPerformanceStatisticsMVK>(
        dlsym(RTLD_DEFAULT, "vkGetPerformanceStatisticsMVK"));
    g_pfnGetCfgMVK = reinterpret_cast<PFN_vkGetMoltenVKConfigurationMVK>(
        dlsym(RTLD_DEFAULT, "vkGetMoltenVKConfigurationMVK"));
    g_mtlDevice = MTLCreateSystemDefaultDevice();
    g_selCurrentAlloc = sel_registerName("currentAllocatedSize");
    g_selRecMaxWorkingSet = sel_registerName("recommendedMaxWorkingSetSize");
#endif
    if (!g_enabled) return;
    g_log.OpenIfNeeded(nullptr);
#ifdef MW2_HAVE_VULKAN
    VkPhysicalDevice phys = static_cast<VkPhysicalDevice>(vkPhysicalDevice);
    if (phys)
    {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(phys, &props);
        VkPhysicalDeviceMemoryProperties mem{};
        vkGetPhysicalDeviceMemoryProperties(phys, &mem);
        g_log.Write(true,
            "[VK-INIT] device=\"%s\" api=%u.%u.%u driver=%u vendor=0x%X maxPush=%u maxSamplerAniso=%.1f heaps=%u",
            props.deviceName,
            VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion),
            props.driverVersion, props.vendorID,
            props.limits.maxPushConstantsSize, props.limits.maxSamplerAnisotropy,
            mem.memoryHeapCount);
        for (uint32_t i = 0; i < mem.memoryHeapCount; ++i)
        {
            g_log.Write(true, "[VK-INIT]   heap[%u]: %llu MB flags=0x%X",
                        i, (unsigned long long)(mem.memoryHeaps[i].size >> 20), mem.memoryHeaps[i].flags);
        }
    }
#endif

#ifdef __APPLE__
    if (g_pfnGetCfgMVK)
    {
        MVKConfiguration cfg{};
        size_t cfgSz = sizeof(cfg);
        g_pfnGetCfgMVK(VK_NULL_HANDLE, &cfg, &cfgSz);
        g_log.Write(true,
            "[MVK-CFG] mvkVer=%s syncSubmits=%d prefill=%d maxCmdBufs=%u perfTrack=%d fastMath=%d "
            "semStyle=%d cmdPool=%d mtlHeap=%d argBufs=%d shaderComp=%d maxConcComp=%d resumeLost=%d",
            MVK_VERSION_STRING,
            int(cfg.synchronousQueueSubmits), int(cfg.prefillMetalCommandBuffers),
            cfg.maxActiveMetalCommandBuffersPerQueue, int(cfg.performanceTracking),
            int(cfg.fastMathEnabled), int(cfg.semaphoreSupportStyle),
            int(cfg.useCommandPooling), int(cfg.useMTLHeap),
            int(cfg.useMetalArgumentBuffers), int(cfg.shaderSourceCompressionAlgorithm),
            int(cfg.shouldMaximizeConcurrentCompilation), int(cfg.resumeLostDevice));
    }
    else
    {
        g_log.Write(true, "[MVK-CFG] vkGetMoltenVKConfigurationMVK symbol not resolved via dlsym");
    }
    g_prevMvk = SampleMvk();
    g_prevTask = SampleDarwinTask();
    g_hasPrevTask = true;
    g_log.Write(true,
        "[METAL-INIT] perfApi=%s mtlAlloc=%lluMB maxWorkingSet=%lluMB footprint=%lluMB avail=%lluMB",
        g_pfnGetPerfMVK ? "ACTIVE" : "UNAVAILABLE",
        (unsigned long long)(g_prevMvk.mtlAllocBytes >> 20),
        (unsigned long long)(g_prevMvk.mtlMaxWorkingBytes >> 20),
        (unsigned long long)(g_prevTask.footprintBytes >> 20),
        (unsigned long long)(g_prevTask.availBytes >> 20));
#endif
    g_log.Flush();
}

void bf3::ftrace::NoteValidationOrMvkMessage(int severity, const char* msg)
{
    if (!g_enabled || !msg) return;
    g_log.Write(true, "[VK-MSG sev=%d] %s", severity, msg);
}

void bf3::ftrace::NotePresenterFrame(uint64_t serial, uint64_t fenceWaitUs, uint64_t acquireUs,
                                     uint64_t submitUs, uint64_t presentUs,
                                     int acquireRes, int presentRes, uint32_t queueDepth)
{
    if (!g_enabled) return;
    g_f.presLastSerial.store(serial, std::memory_order_relaxed);
    g_f.presFenceUs.store(fenceWaitUs, std::memory_order_relaxed);
    g_f.presAcquireUs.store(acquireUs, std::memory_order_relaxed);
    g_f.presSubmitUs.store(submitUs, std::memory_order_relaxed);
    g_f.presPresentUs.store(presentUs, std::memory_order_relaxed);
    g_f.presQueueDepth.store(queueDepth, std::memory_order_relaxed);
    if (acquireRes != 0 || presentRes != 0)
    {
        g_f.presSuboptimalCount.fetch_add(1, std::memory_order_relaxed);
        g_log.Write(true, "[PRESENTER-WARN] serial=%llu acqRes=%d presRes=%d acqUs=%llu presUs=%llu",
                    (unsigned long long)serial, acquireRes, presentRes,
                    (unsigned long long)acquireUs, (unsigned long long)presentUs);
    }
    else if (acquireUs > 20000 || presentUs > 15000 || fenceWaitUs > 20000)
    {
        g_log.Write(false, "[PRESENTER-SLOW] serial=%llu fenceUs=%llu acqUs=%llu subUs=%llu presUs=%llu q=%u",
                    (unsigned long long)serial, (unsigned long long)fenceWaitUs,
                    (unsigned long long)acquireUs, (unsigned long long)submitUs,
                    (unsigned long long)presentUs, queueDepth);
    }
}

void bf3::ftrace::NotePm4PacketAfterSwap()
{
    if (!g_enabled) return;
    if (g_f.firstPm4Ns == 0)
        g_f.firstPm4Ns = NowNs();
}

void bf3::ftrace::NoteMemExportVs(uint64_t vsHash, uint32_t count, uint64_t tookUs,
                                  uint32_t dirtyPhysLo, uint32_t dirtyPhysHi)
{
    if (!g_enabled) return;
    g_f.vsExpCalls++;
    g_f.vsExpVerts += count;
    g_f.vsExpUs += tookUs;
    g_f.lastVsExpHash = vsHash;
    if (tookUs >= 1500)
    {
        g_log.Write(false, "[MEMEXP-VS-SLOW] vs=%016llx verts=%u us=%llu phys=%08X..%08X",
                    (unsigned long long)vsHash, count, (unsigned long long)tookUs,
                    dirtyPhysLo, dirtyPhysHi);
    }
}

void bf3::ftrace::NoteMemExportPs(uint64_t vsHash, uint64_t psHash, int32_t w, int32_t h,
                                  uint32_t pixels, uint64_t tookUs,
                                  uint32_t slot0Addr, uint32_t slot0Fmt, uint32_t slot0W, uint32_t slot0H,
                                  int mode)
{
    if (!g_enabled) return;
    g_f.psExpCalls++;
    g_f.psExpPixels += pixels;
    g_f.psExpUs += tookUs;
    if (mode >= 0 && mode < 4) g_f.psExpModeCounts[mode]++;
    if (tookUs >= 1500 || mode == 3)
    {
        g_log.Write(false,
            "[MEMEXP-PS-DETAIL] ps=%016llx vs=%016llx box=%dx%d(%upx) us=%llu mode=%d slot0=%08X(fmt=%u,%ux%u)",
            (unsigned long long)psHash, (unsigned long long)vsHash, w, h, pixels,
            (unsigned long long)tookUs, mode, slot0Addr, slot0Fmt, slot0W, slot0H);
    }
}

void bf3::ftrace::NoteWaitRegMemStall(bool isMem, uint32_t addr, uint32_t ref, uint32_t mask,
                                      uint32_t curVal, uint64_t waitedUs, bool timedOut)
{
    if (!g_enabled) return;
    g_f.wrmStalls++;
    g_f.wrmUs += waitedUs;
    g_f.wrmLastAddr = addr;
    if (waitedUs >= 1000 || timedOut)
    {
        g_log.Write(timedOut,
            "[WRM-STALL] %s addr=%08X ref=%08X mask=%08X cur=%08X us=%llu timeout=%d",
            isMem ? "MEM" : "REG", addr, ref, mask, curVal,
            (unsigned long long)waitedUs, int(timedOut));
    }
}

void bf3::ftrace::NotePassBegin(uint32_t colourTile, uint32_t depthTile, uint32_t w, uint32_t h,
                                uint32_t vkColorFmt, uint32_t samples, uint32_t mrtCount,
                                bool clearColor, bool clearDepth)
{
    if (!g_enabled) return;
    if (g_f.passCount < 64)
    {
        g_f.passes[g_f.passCount] = {
            colourTile, depthTile, w, h, vkColorFmt, samples, mrtCount,
            clearColor, clearDepth, 0u, "open"
        };
    }
    g_f.passCount++;
}

void bf3::ftrace::NotePassEnd(const char* reason)
{
    if (!g_enabled) return;
    if (g_f.passCount > 0)
    {
        const uint32_t idx = std::min<uint32_t>(g_f.passCount - 1u, 63u);
        g_f.passes[idx].endReason = reason ? reason : "end";
    }
}

void bf3::ftrace::NoteSegmentClosed(const char* reason, uint32_t physAddr, uint32_t bytes)
{
    if (!g_enabled) return;
    if (reason && std::strcmp(reason, "streamWrite") == 0)
    {
        g_f.segSplitStreamWrite++;
        g_log.Write(false, "[SEG-SPLIT] BeforeStreamWrite phys=%08X len=%uKB passCount=%u",
                    physAddr, bytes >> 10, g_f.passCount);
    }
    else
    {
        g_f.segSplitCompletion++;
    }
}

void bf3::ftrace::NoteDraw(uint64_t vsHash, uint64_t psHash, uint32_t colourTile, uint32_t colourFmt,
                           uint32_t depthTile, uint32_t prim, uint32_t indices,
                           uint32_t blend0, uint32_t depthCtrl, uint32_t colourMask, uint32_t arenaBytes)
{
    if (!g_enabled) return;
    (void)depthTile; (void)prim;
    g_f.drawsTotal++;
    if (g_f.passCount > 0)
        g_f.passes[std::min<uint32_t>(g_f.passCount - 1u, 63u)].draws++;

    const bool depthOnly = (colourMask == 0u);
    const bool zWrite = ((depthCtrl >> 2) & 1u) != 0u;
    // Xenos BlendControl: src=bits[0..4], op=bits[5..7], dst=bits[8..12]; pass-through is src=1(ONE), op=0(ADD), dst=0(ZERO)
    const uint32_t srcFactor = blend0 & 0x1Fu;
    const uint32_t dstFactor = (blend0 >> 8) & 0x1Fu;
    const bool isPassThrough = (srcFactor == 1u && dstFactor == 0u && ((blend0 >> 5) & 7u) == 0u);
    const bool isAdditive = !depthOnly && !zWrite && (dstFactor == 1u /* ONE */);

    if (depthOnly) g_f.drawsShadowDepth++;
    else if (isAdditive) g_f.drawsAdditiveLight++;
    else if (isPassThrough) g_f.drawsOpaqueGbuf++;
    else g_f.drawsAlphaBlend++;

    // Track heaviest/lighting shader pairs per frame (zero heap alloc)
    for (uint32_t i = 0; i < g_f.topShaderCount; ++i)
    {
        ShaderDrawBucket& b = g_f.topShaders[i];
        if (b.vs == vsHash && b.ps == psHash && b.cTile == colourTile)
        {
            b.calls++;
            b.indices += indices;
            b.arenaBytes += arenaBytes;
            return;
        }
    }
    if (g_f.topShaderCount < 24)
    {
        g_f.topShaders[g_f.topShaderCount++] = {
            vsHash, psHash, colourTile, colourFmt, blend0, 1u, indices, arenaBytes
        };
    }
}

void bf3::ftrace::NoteDrawSkipped(const char* reason, uint64_t vsHash, uint64_t psHash,
                                  uint32_t colourTile, uint32_t colourFmt, uint32_t indices, uint32_t blend0)
{
    if (!g_enabled) return;
    g_f.drawsSkippedTotal++;
    if (!reason) return;
    if (std::strcmp(reason, "pipeline compiling") == 0)
    {
        g_f.drawsSkippedAsyncPipe++;
        g_log.Write(true,
            "[FLICKER-ASYNC-SKIP] Draw skipped waiting for Metal pipeline! vs=%016llx ps=%016llx tile=%u fmt=%u idx=%u blend=%08X",
            (unsigned long long)vsHash, (unsigned long long)psHash,
            colourTile, colourFmt, indices, blend0);
    }
    else if (std::strcmp(reason, "frame arena full") == 0)
    {
        g_f.drawsSkippedArenaFull++;
        g_log.Write(true, "[ARENA-FULL-SKIP] vs=%016llx ps=%016llx idx=%u",
                    (unsigned long long)vsHash, (unsigned long long)psHash, indices);
    }
}

void bf3::ftrace::NotePipelineCompile(uint64_t vsHash, uint64_t psHash, uint32_t colourFmt0,
                                      uint32_t blend0, uint32_t samples,
                                      bool async, bool rejected, uint64_t tookUs)
{
    if (!g_enabled) return;
    std::lock_guard lk(g_pipeAsyncLock);
    if (async)
    {
        g_f.asyncPipesBuilt++;
        g_f.asyncPipeUs += tookUs;
    }
    else
    {
        g_f.syncPipesBuilt++;
        g_f.syncPipeUs += tookUs;
    }
    if (g_f.pipeRecCount < 32)
    {
        g_f.pipes[g_f.pipeRecCount++] = {
            vsHash, psHash, colourFmt0, blend0, samples, async, rejected, tookUs
        };
    }
    g_log.Write(tookUs >= 5000 || rejected || !async,
        "[PIPE-%s%s] vs=%016llx ps=%016llx fmt0=%u blend0=%08X samp=%u took=%.2fms",
        async ? "ASYNC" : "SYNC", rejected ? "-REJECTED" : "",
        (unsigned long long)vsHash, (unsigned long long)psHash,
        colourFmt0, blend0, samples, double(tookUs) / 1000.0);
}

void bf3::ftrace::NoteFenceWait(const char* what, uint32_t slotIdx, uint64_t serial, uint64_t waitedUs)
{
    if (!g_enabled) return;
    g_f.fenceWaitCount++;
    g_f.fenceWaitUs += waitedUs;
    if (waitedUs > g_f.slowestFenceUs)
    {
        g_f.slowestFenceUs = waitedUs;
        g_f.slowestFenceReason = what ? what : "?";
    }
    if (waitedUs >= 2000)
    {
        g_log.Write(false, "[GPU-FENCE-WAIT] slot=%u serial=%llu waited=%.2fms reason=\"%s\"",
                    slotIdx, (unsigned long long)serial, double(waitedUs) / 1000.0,
                    what ? what : "?");
    }
}

void bf3::ftrace::NoteResolve(uint32_t destAddr, uint32_t srcTile, uint32_t w, uint32_t h,
                              uint32_t vkFmt, bool isDepth, bool clearAfter,
                              bool stagedReadback, bool overlapsSkipped, uint64_t tookUs)
{
    if (!g_enabled) return;
    if (overlapsSkipped)
    {
        g_f.rbOverlapsSkipped++;
        g_log.Write(true,
            "[FLICKER-RB-DROPPED] CPU readback buffer overlap! Skipped staging %ux%u resolve at %08X!",
            w, h, destAddr);
    }
    if (g_f.resolveCount < 64)
    {
        g_f.resolves[g_f.resolveCount] = {
            destAddr, srcTile, w, h, vkFmt, isDepth, clearAfter, stagedReadback, overlapsSkipped, tookUs
        };
    }
    g_f.resolveCount++;
}

void bf3::ftrace::NoteLightTileReadback(uint32_t baseAddr, uint32_t w, uint32_t h,
                                        uint64_t curResolveSerial, uint64_t servedSerial,
                                        bool seededZero, const uint8_t* pixels)
{
    if (!g_enabled) return;
    uint32_t nzPct = 0;
    uint32_t hval = 2166136261u;
    if (pixels && w && h)
    {
        const size_t totalBytes = size_t(w) * h * 4u;
        const size_t step = std::max<size_t>(16u, (totalBytes / 256u) & ~size_t(3u));
        uint32_t samples = 0, nz = 0;
        for (size_t off = 0; off + 4 <= totalBytes; off += step)
        {
            uint32_t word;
            std::memcpy(&word, pixels + off, 4);
            samples++;
            if (word != 0) nz++;
            hval = (hval ^ word) * 16777619u;
        }
        nzPct = samples ? (nz * 100u) / samples : 0u;
    }
    if (g_f.lightRbCount < 16)
    {
        g_f.lightRbs[g_f.lightRbCount++] = {
            baseAddr, w, h, curResolveSerial, servedSerial, seededZero, nzPct, hval
        };
    }
}

void bf3::ftrace::NoteTexUpload(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt,
                                uint32_t bytes, uint64_t readUs, uint64_t stageUs)
{
    if (!g_enabled) return;
    g_f.texUploads++;
    g_f.texUploadBytes += bytes;
    g_f.texReadUs += readUs;
    g_f.texStageUs += stageUs;
    if ((readUs + stageUs >= 800 || bytes >= 512 * 1024) && g_f.texEventCount < 48)
    {
        g_f.texEvents[g_f.texEventCount++] = { addr, w, h, fmt, bytes, readUs + stageUs, 1, false };
    }
}

void bf3::ftrace::NoteTexRestage(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt,
                                 uint32_t bytes, bool rotated, uint64_t framesSinceBound,
                                 bool sameSegment, bool lateAtCompletion)
{
    if (!g_enabled) return;
    (void)sameSegment; (void)lateAtCompletion;
    g_f.texRestages++;
    if (rotated) g_f.texRotations++;
    const bool inFlight = !rotated && framesSinceBound <= 3;
    if (inFlight) g_f.texInFlightOverwrites++;
    if (g_f.texEventCount < 48)
    {
        g_f.texEvents[g_f.texEventCount++] = {
            addr, w, h, fmt, bytes, framesSinceBound, uint8_t(inFlight ? 3 : 2), rotated
        };
    }
}

void bf3::ftrace::NoteTexBudgetSkip(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt,
                                    uint32_t bytes, uint64_t frameSignNs)
{
    if (!g_enabled) return;
    g_f.texBudgetSkips++;
    if (g_f.texEventCount < 48)
    {
        g_f.texEvents[g_f.texEventCount++] = {
            addr, w, h, fmt, bytes, frameSignNs / 1000, 4, false
        };
    }
}

void bf3::ftrace::NoteTexEmptyEvent(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt, bool refilled)
{
    if (!g_enabled) return;
    if (refilled) g_f.texEmptyRefilled++;
    else g_f.texEmptyStill++;
    if (g_f.texEventCount < 48)
    {
        g_f.texEvents[g_f.texEventCount++] = {
            addr, w, h, fmt, 0u, 0u, uint8_t(refilled ? 6 : 5), false
        };
    }
}

void bf3::ftrace::NoteTexInvalidation(uint32_t physAddr, uint32_t bytes, bool fromMemExport, uint32_t hitImages)
{
    if (!g_enabled) return;
    (void)physAddr; (void)bytes;
    if (fromMemExport) g_f.texMemExpInvalidations += hitImages;
    else g_f.texPhysInvalidations += hitImages;
}

void bf3::ftrace::NoteDescriptorEvent(bool allocatedNewSet, bool allocatedNewPool, uint32_t retiredCount)
{
    if (!g_enabled) return;
    if (allocatedNewSet) g_f.descNewSets++;
    if (allocatedNewPool) g_f.descNewPools++;
    g_f.descRetired += retiredCount;
}

void bf3::ftrace::NoteInitfsConfig(int sh, int pp, int pt, int vd, int tx, const char* outCachePath)
{
    if (!g_enabled) return;
    g_log.Write(true,
        "[INITFS-CFG] sh=%d pp=%d pt=%d vd=%d tx=%d VisualTerrain.TextureLevelOffset=2 DataLoadJobCount=384 cache=\"%s\"",
        sh, pp, pt, vd, tx, outCachePath ? outCachePath : "?");
}

void bf3::ftrace::NoteTexFail(const char* stage, uint32_t addr, uint32_t mipAddr, uint32_t w, uint32_t h,
                              uint32_t fmt, const uint32_t fetchWords[6], const char* reason)
{
    if (!g_enabled) return;
    g_f.texFails.fetch_add(1, std::memory_order_relaxed);
    const uint32_t d0 = fetchWords ? fetchWords[0] : 0u;
    const uint32_t d1 = fetchWords ? fetchWords[1] : 0u;
    const uint32_t d2 = fetchWords ? fetchWords[2] : 0u;
    const uint32_t d3 = fetchWords ? fetchWords[3] : 0u;
    const uint32_t d4 = fetchWords ? fetchWords[4] : 0u;
    const uint32_t d5 = fetchWords ? fetchWords[5] : 0u;
    g_log.Write(true,
        "[TEX-FAIL-%s] base=%08X mip=%08X %ux%u fmt=%u d=[%08X %08X %08X %08X %08X %08X] reason=\"%s\"",
        stage ? stage : "?", addr, mipAddr, w, h, fmt,
        d0, d1, d2, d3, d4, d5, reason ? reason : "?");
}

void bf3::ftrace::NoteResolveMiss(uint32_t slot, uint32_t addr, uint32_t fetchW, uint32_t fetchH,
                                  uint32_t fetchFmt, uint32_t resW, uint32_t resH,
                                  uint32_t resBpp, bool resDepth)
{
    if (!g_enabled) return;
    const uint32_t cnt = g_f.resolveMisses.fetch_add(1, std::memory_order_relaxed);
    if (cnt < 16)
    {
        g_log.Write(true,
            "[RESOLVE-MISS] slot=t%u addr=%08X fetch=%ux%u(fmt=%u) vs resolved=%ux%u(bpp=%u,depth=%d)",
            slot, addr, fetchW, fetchH, fetchFmt, resW, resH, resBpp, int(resDepth));
    }
}

void bf3::ftrace::NoteTerrainVtCompress(bool deferred, bool blockedBlack,
                                        uint32_t slot0Addr, uint32_t rw, uint32_t rh,
                                        uint32_t slot1Addr, uint32_t slot1Fmt,
                                        uint32_t dstPhysLo, uint32_t dstPhysHi,
                                        uint32_t minRgba, uint32_t maxRgba,
                                        uint32_t nzPct, uint64_t tookUs)
{
    if (!g_enabled) return;
    if (blockedBlack) g_f.vtCompBlocked.fetch_add(1, std::memory_order_relaxed);
    else if (deferred) g_f.vtCompDef.fetch_add(1, std::memory_order_relaxed);
    else g_f.vtCompSync.fetch_add(1, std::memory_order_relaxed);

    g_log.Write(blockedBlack,
        "[VT-COMPRESS] mode=%s%s src0=%08X(%ux%u) lut1=%08X(f%u) dst=%08X..%08X(%uKB) "
        "minRGBA=(%u,%u,%u,%u) maxRGBA=(%u,%u,%u,%u) nz=%u%% us=%llu",
        deferred ? "DEFERRED" : "SYNC",
        blockedBlack ? "-BLOCKED-ZERO" : "",
        slot0Addr, rw, rh, slot1Addr, slot1Fmt,
        dstPhysLo, dstPhysHi, dstPhysHi > dstPhysLo ? ((dstPhysHi - dstPhysLo) >> 10) : 0u,
        minRgba & 0xFFu, (minRgba >> 8) & 0xFFu, (minRgba >> 16) & 0xFFu, (minRgba >> 24) & 0xFFu,
        maxRgba & 0xFFu, (maxRgba >> 8) & 0xFFu, (maxRgba >> 16) & 0xFFu, (maxRgba >> 24) & 0xFFu,
        nzPct, (unsigned long long)tookUs);
}

void bf3::ftrace::NoteTerrainAtlasPatch(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt,
                                        uint32_t dirtyTiles, uint32_t zeroNeutralTiles,
                                        uint32_t patchBytes, bool atEndSegment)
{
    if (!g_enabled) return;
    g_f.vtAtlasPatches.fetch_add(dirtyTiles, std::memory_order_relaxed);
    g_f.vtAtlasPatchBytes.fetch_add(patchBytes, std::memory_order_relaxed);
    g_log.Write(false,
        "[VT-ATLAS-PATCH] addr=%08X %ux%u fmt=%u dirtyTiles=%u neutralTiles=%u patchKB=%u when=%s",
        addr, w, h, fmt, dirtyTiles, zeroNeutralTiles, patchBytes >> 10,
        atEndSegment ? "EndSegment" : "Bind");
}

void bf3::ftrace::NoteWorldPassBindings(const char* passKind, uint64_t vsHash, uint64_t psHash,
                                        uint32_t colourTile, uint32_t mrtCount,
                                        uint32_t texMask, uint32_t scaledMask,
                                        const char* slotSummary)
{
    if (!g_enabled) return;
    g_log.Write(false,
        "[WORLD-BINDINGS %s] vs=%016llx ps=%016llx tile=%u mrt=%u mask=%08X resMask=%08X | %s",
        passKind ? passKind : "?",
        (unsigned long long)vsHash, (unsigned long long)psHash,
        colourTile, mrtCount, texMask, scaledMask,
        slotSummary ? slotSummary : "");
}

void bf3::ftrace::NoteFileOpen(const char* guestPath, uint64_t tookUs, bool hitMapped)
{
    if (!g_enabled) return;
    g_f.ioOpenCount.fetch_add(1, std::memory_order_relaxed);
    g_f.ioOpenUs.fetch_add(tookUs, std::memory_order_relaxed);
    if (tookUs >= 1500)
    {
        g_log.Write(false, "[IO-OPEN-SLOW] us=%llu mapped=%d path=\"%s\"",
                    (unsigned long long)tookUs, int(hitMapped), guestPath ? guestPath : "?");
    }
}

void bf3::ftrace::NoteFileRead(const char* filename, int64_t offset, uint32_t bytes, uint64_t tookUs, bool fromMmap)
{
    if (!g_enabled) return;
    g_f.ioReadCount.fetch_add(1, std::memory_order_relaxed);
    g_f.ioReadBytes.fetch_add(bytes, std::memory_order_relaxed);
    g_f.ioReadUs.fetch_add(tookUs, std::memory_order_relaxed);

    uint64_t prevMax = g_f.ioMaxReadUs.load(std::memory_order_relaxed);
    while (tookUs > prevMax && !g_f.ioMaxReadUs.compare_exchange_weak(prevMax, tookUs, std::memory_order_relaxed)) {}
    if (tookUs >= prevMax && filename)
    {
        std::lock_guard lk(g_f.slowIoLock);
        std::snprintf(g_f.slowestIoFile, sizeof(g_f.slowestIoFile), "%s", filename);
        g_f.slowestIoOffset = offset;
        g_f.slowestIoBytes = bytes;
    }
    if (tookUs >= 1500)
    {
        g_log.Write(tookUs >= 5000,
            "[IO-READ-STALL] file=\"%s\" off=%lld len=%uKB us=%llu mmap=%d",
            filename ? filename : "?", (long long)offset, bytes >> 10,
            (unsigned long long)tookUs, int(fromMmap));
    }
}

void bf3::ftrace::NoteGuestMemoryOp(const char* op, uint32_t addr, uint32_t bytes, uint64_t tookUs)
{
    if (!g_enabled || !op) return;
    if (op[0] == 'V')
    {
        g_f.memVirtOps.fetch_add(1, std::memory_order_relaxed);
        g_f.memVirtBytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    else if (op[0] == 'P' && op[4] == 'A')
    {
        g_f.memPhysAllocOps.fetch_add(1, std::memory_order_relaxed);
        g_f.memPhysAllocBytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    else
    {
        g_f.memPhysFreeOps.fetch_add(1, std::memory_order_relaxed);
        g_f.memPhysFreeBytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    if (tookUs >= 500 || bytes >= (1u << 20))
    {
        g_log.Write(false, "[GUEST-MEM] %s addr=%08X size=%uKB us=%llu",
                    op, addr, bytes >> 10, (unsigned long long)tookUs);
    }
}

void bf3::ftrace::EndFrame(uint64_t frameNum, bool worldDrawn, double wallMs,
                           double gpuTotalMs, double gpuOffMs, double gpuWorldMs, double gpuPostMs,
                           uint32_t arenaUsedBytes, uint32_t arenaOverflows)
{
    if (!g_enabled) return;
    const uint64_t nowNs = NowNs();
    const double guestGapMs = (g_f.firstPm4Ns > g_f.swapEndNs)
                                  ? double(g_f.firstPm4Ns - g_f.swapEndNs) / 1e6
                                  : 0.0;
    const double pm4Ms = (g_f.firstPm4Ns > 0 && nowNs > g_f.firstPm4Ns)
                             ? double(nowNs - g_f.firstPm4Ns) / 1e6
                             : wallMs;

    uint32_t maxRbLag = 0;
    uint32_t avgLightNzPct = 0;
    uint32_t seededZeroCount = 0;
    if (g_f.lightRbCount > 0)
    {
        uint64_t sumNz = 0;
        for (uint32_t i = 0; i < g_f.lightRbCount; ++i)
        {
            const auto& r = g_f.lightRbs[i];
            const uint32_t lag = (r.curSer > r.servedSer) ? uint32_t(r.curSer - r.servedSer) : 0u;
            if (lag > maxRbLag) maxRbLag = lag;
            if (r.seededZero) seededZeroCount++;
            sumNz += r.nonZeroPct;
        }
        avgLightNzPct = uint32_t(sumNz / g_f.lightRbCount);
    }

#ifdef __APPLE__
    const MvkSnap curMvk = SampleMvk();
    const DarwinTaskSnap curTask = SampleDarwinTask();

    uint32_t dSpirv = 0, dMslComp = 0, dPipeComp = 0, dEncCnt = 0, dSubCnt = 0;
    double mslLatestMs = 0.0, pipeLatestMs = 0.0, encLatestMs = 0.0, subLatestMs = 0.0;
    double gpuExecLatestMs = 0.0, drawWaitLatestMs = 0.0;
    uint32_t mvkVramMB = uint32_t(curMvk.mtlAllocBytes >> 20);
    if (curMvk.valid)
    {
        dSpirv    = curMvk.s.shaderCompilation.spirvToMSL.count - g_prevMvk.s.shaderCompilation.spirvToMSL.count;
        dMslComp  = curMvk.s.shaderCompilation.mslCompile.count - g_prevMvk.s.shaderCompilation.mslCompile.count;
        dPipeComp = curMvk.s.shaderCompilation.pipelineCompile.count - g_prevMvk.s.shaderCompilation.pipelineCompile.count;
        dEncCnt   = curMvk.s.queue.commandBufferEncoding.count - g_prevMvk.s.queue.commandBufferEncoding.count;
        dSubCnt   = curMvk.s.queue.submitCommandBuffers.count - g_prevMvk.s.queue.submitCommandBuffers.count;

        mslLatestMs      = dMslComp  ? curMvk.s.shaderCompilation.mslCompile.latest : 0.0;
        pipeLatestMs     = dPipeComp ? curMvk.s.shaderCompilation.pipelineCompile.latest : 0.0;
        encLatestMs      = curMvk.s.queue.commandBufferEncoding.latest;
        subLatestMs      = curMvk.s.queue.submitCommandBuffers.latest;
        gpuExecLatestMs  = curMvk.s.queue.mtlCommandBufferExecution.latest;
        drawWaitLatestMs = curMvk.s.queue.retrieveCAMetalDrawable.latest;
        if (!mvkVramMB && curMvk.s.device.gpuMemoryAllocated.latest > 0.0)
            mvkVramMB = uint32_t(curMvk.s.device.gpuMemoryAllocated.latest / 1024.0);
    }
    g_prevMvk = curMvk;

    const uint32_t footMB = uint32_t(curTask.footprintBytes >> 20);
    const uint32_t availMB = uint32_t(curTask.availBytes >> 20);
    const uint32_t dPageins = g_hasPrevTask ? (curTask.pageins - g_prevTask.pageins) : 0u;
    const uint32_t dFaults  = g_hasPrevTask ? (curTask.faults - g_prevTask.faults) : 0u;
    const uint32_t dCsw     = g_hasPrevTask ? (curTask.csw - g_prevTask.csw) : 0u;
    const uint32_t dIpc     = g_hasPrevTask ? (curTask.messagesSent - g_prevTask.messagesSent) : 0u;
    g_prevTask = curTask;
    g_hasPrevTask = true;
    if (os_log_t spLog = GetSignpostLog())
    {
        os_signpost_event_emit(spLog, OS_SIGNPOST_ID_EXCLUSIVE, "BF3Frame",
                               "f=%llu wall=%.2fms gpu=%.2fms arena=%uKB ovf=%u",
                               (unsigned long long)frameNum, wallMs, gpuTotalMs,
                               arenaUsedBytes >> 10, arenaOverflows);
    }
#else
    const uint32_t dSpirv = 0, dMslComp = 0, dPipeComp = 0, dEncCnt = 0, dSubCnt = 0;
    const double mslLatestMs = 0.0, pipeLatestMs = 0.0, encLatestMs = 0.0, subLatestMs = 0.0;
    const double gpuExecLatestMs = 0.0, drawWaitLatestMs = 0.0;
    const uint32_t mvkVramMB = 0, footMB = 0, availMB = 0, dPageins = 0, dFaults = 0, dCsw = 0, dIpc = 0;
#endif

    const uint32_t ioReads = g_f.ioReadCount.load(std::memory_order_relaxed);
    const uint64_t ioReadBytes = g_f.ioReadBytes.load(std::memory_order_relaxed);
    const uint64_t ioReadUs = g_f.ioReadUs.load(std::memory_order_relaxed);
    const uint64_t ioMaxReadUs = g_f.ioMaxReadUs.load(std::memory_order_relaxed);
    const uint32_t ioOpens = g_f.ioOpenCount.load(std::memory_order_relaxed);
    const uint32_t physAllocs = g_f.memPhysAllocOps.load(std::memory_order_relaxed);
    const uint32_t physFrees  = g_f.memPhysFreeOps.load(std::memory_order_relaxed);

    uint32_t syncPipes = 0, asyncPipes = 0;
    uint64_t syncPipeUs = 0, asyncPipeUs = 0;
    {
        std::lock_guard lk(g_pipeAsyncLock);
        syncPipes = g_f.syncPipesBuilt;
        asyncPipes = g_f.asyncPipesBuilt;
        syncPipeUs = g_f.syncPipeUs;
        asyncPipeUs = g_f.asyncPipeUs;
    }

    const uint32_t vtSync = g_f.vtCompSync.load(std::memory_order_relaxed);
    const uint32_t vtDef  = g_f.vtCompDef.load(std::memory_order_relaxed);
    const uint32_t vtBlk  = g_f.vtCompBlocked.load(std::memory_order_relaxed);
    const uint32_t vtPtch = g_f.vtAtlasPatches.load(std::memory_order_relaxed);
    const uint64_t vtPKB  = g_f.vtAtlasPatchBytes.load(std::memory_order_relaxed) >> 10;
    const uint32_t resMis = g_f.resolveMisses.load(std::memory_order_relaxed);
    const uint32_t txFail = g_f.texFails.load(std::memory_order_relaxed);

    // Always write 1-line complete frame record to bf3_vulkan_metal_trace.log for every world frame (or slow menu frame)
    if (worldDrawn || wallMs > 30.0 || (frameNum % 30 == 0))
    {
        g_log.Write(false,
            "[F %5llu%s] wall=%6.2fms(ppcGap=%5.2f pm4=%5.2f fence=%4.2f) gpu=%5.2f(%.1f/%.1f/%.1f) | "
            "draws=%4u(opq=%u lgt=%u shd=%u alp=%u skp=%u[async=%u]) pass=%2u(split=%u) res=%2u(rbLag=%u nz=%u%% miss=%u) | "
            "memExp(vs=%u/%lluus ps=%u/%upx/%lluus vt=%u+%u[blk=%u] ptch=%u/%lluKB) | "
            "tex(up=%u/%lluKB restg=%u rot=%u owInFl=%u bgtSkp=%u emp=%u/%u fail=%u dSet=+%u/-%u) | "
            "pipe(sync=%u/%.1fms async=%u/%.1fms mvkComp=+%u[%.1fms] msl=+%u[%.1fms]) | "
            "mvk(enc=%.2fms[%u] sub=%.2fms[%u] mtlGpu=%.2fms drawW=%.2fms presAcq=%.2fms vram=%uMB) | "
            "ios(foot=%uMB avail=%uMB pgin=+%u flt=+%u csw=+%u ipc=+%u) | "
            "io(opn=%u rd=%u/%lluKB/%lluus max=%lluus pMem=+%u/-%u) arena=%uKB",
            (unsigned long long)frameNum, worldDrawn ? "" : " UI",
            wallMs, guestGapMs, pm4Ms, double(g_f.fenceWaitUs) / 1000.0,
            gpuTotalMs, gpuOffMs, gpuWorldMs, gpuPostMs,
            g_f.drawsTotal, g_f.drawsOpaqueGbuf, g_f.drawsAdditiveLight,
            g_f.drawsShadowDepth, g_f.drawsAlphaBlend,
            g_f.drawsSkippedTotal, g_f.drawsSkippedAsyncPipe,
            g_f.passCount, g_f.segSplitStreamWrite,
            g_f.resolveCount, maxRbLag, avgLightNzPct, resMis,
            g_f.vsExpCalls, (unsigned long long)g_f.vsExpUs,
            g_f.psExpCalls, g_f.psExpPixels, (unsigned long long)g_f.psExpUs,
            vtSync, vtDef, vtBlk, vtPtch, (unsigned long long)vtPKB,
            g_f.texUploads, (unsigned long long)(g_f.texUploadBytes >> 10),
            g_f.texRestages, g_f.texRotations, g_f.texInFlightOverwrites,
            g_f.texBudgetSkips, g_f.texEmptyStill, g_f.texEmptyRefilled, txFail,
            g_f.descNewSets, g_f.descRetired,
            syncPipes, double(syncPipeUs) / 1000.0,
            asyncPipes, double(asyncPipeUs) / 1000.0,
            dPipeComp, pipeLatestMs, dMslComp, mslLatestMs,
            encLatestMs, dEncCnt, subLatestMs, dSubCnt,
            gpuExecLatestMs, drawWaitLatestMs,
            double(g_f.presAcquireUs.load(std::memory_order_relaxed)) / 1000.0,
            mvkVramMB,
            footMB, availMB, dPageins, dFaults, dCsw, dIpc,
            ioOpens, ioReads, (unsigned long long)(ioReadBytes >> 10),
            (unsigned long long)ioReadUs, (unsigned long long)ioMaxReadUs,
            physAllocs, physFrees,
            arenaUsedBytes >> 10);
    }

    // Detect Stutter OR Light-Flicker / Terrain Anomaly during active world play
    const int32_t lightDelta = int32_t(g_f.drawsAdditiveLight) - int32_t(g_f.prevAdditiveLightDraws);
    const int32_t nzDelta    = int32_t(avgLightNzPct) - int32_t(g_f.prevLightTileNzPct);
    const bool isStutter = worldDrawn && frameNum > 90 &&
                           (wallMs > 28.0 || gpuTotalMs > 24.0 || drawWaitLatestMs > 20.0);
    const bool isLightFlickerSuspect = worldDrawn && frameNum > 90 &&
        (g_f.drawsSkippedAsyncPipe > 0 ||
         g_f.rbOverlapsSkipped > 0 ||
         seededZeroCount > 0 ||
         g_f.texEmptyStill > 0 ||
         g_f.texBudgetSkips > 0 ||
         resMis > 0 ||
         txFail > 0 ||
         vtBlk > 0 ||
         (g_f.prevAdditiveLightDraws >= 8 && std::abs(lightDelta) * 3 >= int32_t(g_f.prevAdditiveLightDraws)) ||
         (g_f.lightRbCount > 0 && std::abs(nzDelta) >= 12));

    static uint64_t s_lastFullPassDumpFrame = 0;
    const bool allowFullPassDump = (frameNum >= s_lastFullPassDumpFrame + 12) ||
                                   wallMs > 45.0 || isLightFlickerSuspect || arenaOverflows > 0;

    if ((isStutter || isLightFlickerSuspect || arenaOverflows > 0) && allowFullPassDump)
    {
        s_lastFullPassDumpFrame = frameNum;
        const char* tag = (isStutter && isLightFlickerSuspect) ? "STUTTER+FLICKER"
                        : isStutter                            ? "STUTTER-AUTOPSY"
                                                               : "LIGHT-FLICKER-AUTOPSY";

        // Identify primary bottleneck automatically in plain text
        const char* culprit = "MIXED";
        if (syncPipeUs >= 4000 || dPipeComp > 0 || dMslComp > 0) culprit = "METAL_PIPELINE_SHADER_COMPILE";
        else if (dPageins > 0 && (ioReadUs >= 2000 || guestGapMs >= 20.0)) culprit = "IOS_MMAP_APFS_PAGEIN_IO";
        else if (guestGapMs >= 24.0) culprit = "XBOX360_PPC_CPU_SIM_OR_CULL_BEFORE_RING";
        else if (g_f.fenceWaitUs >= 6000 || gpuTotalMs >= 25.0 || gpuExecLatestMs >= 25.0) culprit = "METAL_GPU_EXECUTION_SATURATION";
        else if (drawWaitLatestMs >= 16.0 || g_f.presAcquireUs.load(std::memory_order_relaxed) >= 16000) culprit = "CAMETALLAYER_DRAWABLE_VSYNC_WAIT";
        else if (g_f.psExpUs + g_f.vsExpUs >= 5000) culprit = "CPU_MEMEXPORT_LIGHT_OR_TERRAIN";
        else if (g_f.texReadUs + g_f.texStageUs >= 5000) culprit = "VULKAN_TEXTURE_UNTILE_UPLOAD";
        else if (g_f.wrmUs >= 4000) culprit = "PM4_WAIT_REG_MEM_SYNC";
        else if (isLightFlickerSuspect && !isStutter) culprit = "LIGHTING_STATE_OR_TILE_DELTA";

        g_log.Write(true,
            ">>> [%s f=%llu culprit=%s] wall=%.2fms (ppcGap=%.2fms pm4=%.2fms fence=%.2fms[%s]) "
            "gpu=%.2fms(mtlExec=%.2fms off=%.2f world=%.2f post=%.2f) | "
            "lgtDraws=%u(prev=%u,d=%+d) asyncPipeSkip=%u owInFlight=%u bgtSkip=%u rbLag=%u lgtTileNz=%u%%(prev=%u%%) | "
            "mvk(pipeComp=+%u[%.2fms] msl=+%u[%.2fms] spirv=+%u enc=%.2fms sub=%.2fms drawW=%.2fms vram=%uMB) | "
            "ios(foot=%uMB avail=%uMB pageins=+%u faults=+%u csw=+%u) | "
            "io(reads=%u %lluKB %lluus max=%lluus file=\"%s\"@%lld)",
            tag, (unsigned long long)frameNum, culprit,
            wallMs, guestGapMs, pm4Ms, double(g_f.fenceWaitUs) / 1000.0, g_f.slowestFenceReason,
            gpuTotalMs, gpuExecLatestMs, gpuOffMs, gpuWorldMs, gpuPostMs,
            g_f.drawsAdditiveLight, g_f.prevAdditiveLightDraws, lightDelta,
            g_f.drawsSkippedAsyncPipe, g_f.texInFlightOverwrites, g_f.texBudgetSkips,
            maxRbLag, avgLightNzPct, g_f.prevLightTileNzPct,
            dPipeComp, pipeLatestMs, dMslComp, mslLatestMs, dSpirv,
            encLatestMs, subLatestMs, drawWaitLatestMs, mvkVramMB,
            footMB, availMB, dPageins, dFaults, dCsw,
            ioReads, (unsigned long long)(ioReadBytes >> 10),
            (unsigned long long)ioReadUs, (unsigned long long)ioMaxReadUs,
            g_f.slowestIoFile, (long long)g_f.slowestIoOffset);
        if (isStutter)
        {
            char hitchSample[512]{};
            bf3::ftrace::SampleHitchThreadsAndStack(hitchSample, sizeof(hitchSample));
            g_log.Write(true, "    [THREAD-STACK-SAMPLE] %s", hitchSample);
#ifdef __APPLE__
            if (os_log_t spLog = GetSignpostLog())
            {
                os_signpost_event_emit(spLog, OS_SIGNPOST_ID_EXCLUSIVE, "BF3Hitch",
                                       "f=%llu wall=%.2fms culprit=%s %s",
                                       (unsigned long long)frameNum, wallMs, culprit, hitchSample);
            }
#endif
        }

        // 1) Dump render passes in detail into trace file
        const uint32_t nP = std::min<uint32_t>(g_f.passCount, 64u);
        for (uint32_t i = 0; i < nP; ++i)
        {
            const PassRec& p = g_f.passes[i];
            g_log.Write(false,
                "    [PASS %2u/%2u] cTile=%4u dTile=%4u %4ux%-4u fmt=%3u samp=%u mrt=%u clr=%d/%d draws=%4u end=%s",
                i + 1, g_f.passCount, p.cTile, p.dTile, p.w, p.h, p.fmt, p.samples, p.mrt,
                int(p.clrC), int(p.clrD), p.draws, p.endReason);
        }

        // 2) Dump light-tile readbacks & EDRAM resolves
        for (uint32_t i = 0; i < g_f.lightRbCount; ++i)
        {
            const LightTileRbRec& lr = g_f.lightRbs[i];
            g_log.Write(true,
                "    [LIGHT-TILE-RB %u] addr=%08X %ux%u curSer=%llu servedSer=%llu(lag=%lld) zeroSeed=%d nonZero=%u%% hash=%08X",
                i, lr.addr, lr.w, lr.h,
                (unsigned long long)lr.curSer, (unsigned long long)lr.servedSer,
                (long long)(lr.curSer - lr.servedSer), int(lr.seededZero), lr.nonZeroPct, lr.hash);
        }
        const uint32_t nR = std::min<uint32_t>(g_f.resolveCount, 64u);
        for (uint32_t i = 0; i < nR; ++i)
        {
            const ResolveRec& r = g_f.resolves[i];
            if (r.rb || r.ovfSkip || r.us >= 200 || r.h == 880)
            {
                g_log.Write(false,
                    "    [RESOLVE %2u] dst=%08X tile=%4u %4ux%-4u fmt=%3u depth=%d clr=%d cpuRb=%d ovfSkip=%d us=%llu",
                    i, r.addr, r.tile, r.w, r.h, r.fmt, int(r.depth), int(r.clr),
                    int(r.rb), int(r.ovfSkip), (unsigned long long)r.us);
            }
        }

        // 3) Dump dynamic texture restages / in-flight overwrites / budget skips
        for (uint32_t i = 0; i < g_f.texEventCount; ++i)
        {
            const TexEventRec& te = g_f.texEvents[i];
            const char* kname = te.kind == 1 ? "UPLOAD"
                              : te.kind == 2 ? "RESTAGE"
                              : te.kind == 3 ? "INFLIGHT_OVERWRITE"
                              : te.kind == 4 ? "SIGN_BUDGET_SKIP"
                              : te.kind == 5 ? "EMPTY_AT_SUBMIT"
                                             : "EMPTY_REFILLED";
            g_log.Write(te.kind >= 3,
                "    [TEX-%s] addr=%08X %ux%u fmt=%u %uKB rot=%d extra=%llu",
                kname, te.addr, te.w, te.h, te.fmt, te.bytes >> 10,
                int(te.rotated), (unsigned long long)te.extra);
        }

        // 4) Dump top shaders & any compiled pipelines in this frame
        {
            std::lock_guard lk(g_pipeAsyncLock);
            for (uint32_t i = 0; i < g_f.pipeRecCount; ++i)
            {
                const PipeRec& pr = g_f.pipes[i];
                g_log.Write(true,
                    "    [PIPE-BUILT] %s vs=%016llx ps=%016llx fmt0=%u blend=%08X samp=%u %.2fms%s",
                    pr.async ? "ASYNC" : "SYNC",
                    (unsigned long long)pr.vs, (unsigned long long)pr.ps,
                    pr.fmt0, pr.blend0, pr.samples, double(pr.us) / 1000.0,
                    pr.rejected ? " REJECTED" : "");
            }
        }
        for (uint32_t i = 0; i < std::min<uint32_t>(g_f.topShaderCount, 12u); ++i)
        {
            const ShaderDrawBucket& sb = g_f.topShaders[i];
            if (sb.calls >= 4 || sb.arenaBytes >= 32768)
            {
                g_log.Write(false,
                    "    [SHADER-BUCKET] calls=%3u idx=%6llu arena=%4uKB tile=%u fmt=%u blend=%08X vs=%016llx ps=%016llx",
                    sb.calls, (unsigned long long)sb.indices, sb.arenaBytes >> 10,
                    sb.cTile, sb.cFmt, sb.blend0,
                    (unsigned long long)sb.vs, (unsigned long long)sb.ps);
            }
        }
    }

    if (worldDrawn)
    {
        g_f.prevAdditiveLightDraws = g_f.drawsAdditiveLight;
        g_f.prevLightTileNzPct = avgLightNzPct;
        g_f.prevTotalDraws = g_f.drawsTotal;
    }

    if (frameNum % 300 == 0)
    {
        std::lock_guard g(g_log.lock);
        if (g_log.fp) std::fflush(g_log.fp);
    }

    g_f.ResetForNextFrame(NowNs());
}

void bf3::ftrace::SampleHitchThreadsAndStack(char* outBuf, size_t outCap)
{
    if (!outBuf || outCap == 0) return;
    outBuf[0] = '\0';
#ifdef __APPLE__
    const char* therm = QueryIosThermalStateName();
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t threadCount = 0;
    size_t pos = 0;
    auto appendFmt = [&](const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (pos + 1 >= outCap) return;
        va_list ap;
        va_start(ap, fmt);
        int n = std::vsnprintf(outBuf + pos, outCap - pos, fmt, ap);
        va_end(ap);
        if (n > 0) pos = std::min(outCap - 1, pos + size_t(n));
    };

    appendFmt("therm=%s threads=[", therm);
    if (task_threads(mach_task_self(), &threads, &threadCount) == KERN_SUCCESS && threads)
    {
        struct ThEntry
        {
            char name[32];
            int state;
            int cpuPct;
            uint64_t userMs;
        };
        ThEntry top[8]{};
        uint32_t topCount = 0;

        for (mach_msg_type_number_t i = 0; i < threadCount; ++i)
        {
            thread_extended_info_data_t ext{};
            mach_msg_type_number_t extCnt = THREAD_EXTENDED_INFO_COUNT;
            if (thread_info(threads[i], THREAD_EXTENDED_INFO,
                            reinterpret_cast<thread_info_t>(&ext), &extCnt) == KERN_SUCCESS)
            {
                const int pct = (ext.pth_cpu_usage * 100) / TH_USAGE_SCALE;
                const bool important = (pct >= 2) ||
                    std::strstr(ext.pth_name, "GPU") != nullptr ||
                    std::strstr(ext.pth_name, "Vulkan") != nullptr ||
                    std::strstr(ext.pth_name, "Main") != nullptr ||
                    i == 0;
                if (important && topCount < 8)
                {
                    ThEntry& e = top[topCount++];
                    std::snprintf(e.name, sizeof(e.name), "%s",
                                  ext.pth_name[0] ? ext.pth_name : (i == 0 ? "MainThread" : "Worker"));
                    e.state = ext.pth_run_state;
                    e.cpuPct = pct;
                    e.userMs = ext.pth_user_time / 1000000ull;
                }
            }
            mach_port_deallocate(mach_task_self(), threads[i]);
        }
        vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                      threadCount * sizeof(thread_t));

        for (uint32_t i = 0; i < topCount; ++i)
        {
            const char* st = (top[i].state == TH_STATE_RUNNING) ? "RUN"
                           : (top[i].state == TH_STATE_WAITING) ? "WAIT"
                           : (top[i].state == TH_STATE_UNINTERRUPTIBLE) ? "UNINT" : "IDLE";
            appendFmt("%s%s:%s(%d%%)", i ? " " : "", top[i].name, st, top[i].cpuPct);
        }
    }
    appendFmt("] bt=[");
    void* callstack[8]{};
    const int frames = backtrace(callstack, 8);
    Dl_info dli{};
    for (int i = 1; i < frames && i < 6; ++i)
    {
        if (dladdr(callstack[i], &dli) && dli.dli_sname)
        {
            appendFmt("%s%s+0x%lx", (i > 1) ? "<-" : "", dli.dli_sname,
                      (unsigned long)((uintptr_t)callstack[i] - (uintptr_t)dli.dli_saddr));
        }
        else
        {
            appendFmt("%s%p", (i > 1) ? "<-" : "", callstack[i]);
        }
    }
    appendFmt("]");
#else
    std::snprintf(outBuf, outCap, "therm=N/A");
#endif
}

bool bf3::ftrace::IsEnabled()
{
    return g_enabled;
}

void bf3::ftrace::SetEnabled(bool enabled)
{
    g_enabled = enabled;
    if (enabled) g_log.OpenIfNeeded(nullptr);
}

extern "C" void bf3_set_flight_recorder(int enabled)
{
    bf3::ftrace::SetEnabled(enabled != 0);
}

void bf3::ftrace::FlushAndReport(const char* reason)
{
    g_log.Write(true, "=== FLUSH & FULL DIAGNOSTIC SNAPSHOT (reason: %s) ===", reason ? reason : "manual");
#ifdef __APPLE__
    const MvkSnap curMvk = SampleMvk();
    const DarwinTaskSnap curTask = SampleDarwinTask();
    if (curMvk.valid)
    {
        const auto& sc = curMvk.s.shaderCompilation;
        const auto& qu = curMvk.s.queue;
        g_log.Write(true,
            "[MVK-TOTALS] spirvToMSL=%u(avg=%.2fms,max=%.2fms) mslCompile=%u(avg=%.2fms,max=%.2fms) "
            "libCache=%u(max=%.2fms) pipeCompile=%u(avg=%.2fms,max=%.2fms)",
            sc.spirvToMSL.count, sc.spirvToMSL.average, sc.spirvToMSL.maximum,
            sc.mslCompile.count, sc.mslCompile.average, sc.mslCompile.maximum,
            sc.shaderLibraryFromCache.count, sc.shaderLibraryFromCache.maximum,
            sc.pipelineCompile.count, sc.pipelineCompile.average, sc.pipelineCompile.maximum);
        g_log.Write(true,
            "[MVK-QUEUE-TOTALS] enc=%u(avg=%.2fms,max=%.2fms) sub=%u(avg=%.2fms,max=%.2fms) "
            "mtlGpuExec=%u(avg=%.2fms,max=%.2fms) drawableWait=%u(avg=%.2fms,max=%.2fms) "
            "present=%u(max=%.2fms) frameInt(avg=%.2fms,max=%.2fms)",
            qu.commandBufferEncoding.count, qu.commandBufferEncoding.average, qu.commandBufferEncoding.maximum,
            qu.submitCommandBuffers.count, qu.submitCommandBuffers.average, qu.submitCommandBuffers.maximum,
            qu.mtlCommandBufferExecution.count, qu.mtlCommandBufferExecution.average, qu.mtlCommandBufferExecution.maximum,
            qu.retrieveCAMetalDrawable.count, qu.retrieveCAMetalDrawable.average, qu.retrieveCAMetalDrawable.maximum,
            qu.presentSwapchains.count, qu.presentSwapchains.maximum,
            qu.frameInterval.average, qu.frameInterval.maximum);
    }
    g_log.Write(true,
        "[IOS-TASK-TOTALS] mtlAlloc=%lluMB footprint=%lluMB avail=%lluMB pageins=%u faults=%u cow=%u csw=%u ipc=%u",
        (unsigned long long)(curMvk.mtlAllocBytes >> 20),
        (unsigned long long)(curTask.footprintBytes >> 20),
        (unsigned long long)(curTask.availBytes >> 20),
        curTask.pageins, curTask.faults, curTask.cowFaults, curTask.csw, curTask.messagesSent);
#endif
    vk::renderer::Report();
    gpu::Report();
    g_log.Flush();
}

extern "C" void bf3_init_trace_log(const char* traceFilePath)
{
    bf3::ftrace::Init(traceFilePath);
}

extern "C" void bf3_flush_full_diagnostics(const char* reason)
{
    bf3::ftrace::FlushAndReport(reason);
}

extern "C" void bf3_set_live_trace_sink(void (*cb)(const char* line, unsigned long len))
{
    g_liveTraceSink.store(cb, std::memory_order_release);
}
