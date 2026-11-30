// Battlefield 3 (Xbox 360) runtime entry: loads Default.xex + BF.Main.xex + Engine.BuildInfo.xex,
// boots Default.xex (_xstart) which constructs ILauncherHost and invokes BF.Main ordinal 1.
#include <ppc_recomp_shared.h>
#include "title.h"
#include "bf3_xex.h"
#include "bf3_transition.h"
#include "guest_memory.h"
#include "guest.h"
#include "log.h"
#include "diagnostics.h"
#include "env.h"
#include "kernel/kernel.h"
#include "gpu/gpu.h"
#include "apu/audio.h"
#include "apu/xma.h"
#include "crash.h"
#include "platform.h"
#include "report.h"
#include "pacing_trace.h"
#include "stutters.h"
#include "gpu/vulkan/gpu_flight_recorder.h"

#ifdef __APPLE__
#include <TargetConditionals.h>
#include "gpu/vulkan/presenter.h"
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unistd.h>

extern PPCFuncMapping PPCLauncherFuncMappings[];
extern PPCFuncMapping PPCBuildInfoFuncMappings[];

namespace
{
    std::mutex g_dynFuncLock;
    std::atomic<size_t> g_dynFuncCount{ 0 };
    std::unordered_map<uint32_t, PPCFunc*> g_dynFuncs;
}

extern "C" PPCFunc* BF3LookupDynamic(unsigned int guestAddress)
{
    if (g_dynFuncCount.load(std::memory_order_relaxed) == 0)
        return nullptr;
    std::lock_guard g(g_dynFuncLock);
    auto it = g_dynFuncs.find(guestAddress);
    return it == g_dynFuncs.end() ? nullptr : it->second;
}

void bf3::RegisterDynamicFunc(uint32_t guestAddr, PPCFunc* fn)
{
    std::lock_guard g(g_dynFuncLock);
    g_dynFuncs[guestAddr] = fn;
    g_dynFuncCount.store(g_dynFuncs.size(), std::memory_order_release);
}

extern "C" void bf3_set_boot_stage(int stage);

namespace
{
    std::string g_status;   // last fatal message, surfaced by the iOS app

    void ReportAll()
    {
        report::Write();
        if constexpr (!diag::kOn) return;
        kernel::ReportUnimplemented();
        kernel::ReportMissingFiles();
        kernel::ReportMemory();
        gpu::Report();
        pacing::Write();
        apu::xma::Report();
        apu::audio::Report();
    }

    size_t BuildTable(const PPCFuncMapping* maps, uint32_t codeBase, uint32_t codeSize, uint32_t tableBase)
    {
        size_t n = 0;
        for (const PPCFuncMapping* m = maps; m->guest != 0 || m->host != nullptr; ++m)
        {
            if (!m->host) continue;
            const uint32_t g = uint32_t(m->guest);
            if (g < codeBase || g >= codeBase + codeSize) continue;
            *(PPCFunc**)(guest::Base() + tableBase + uint64_t(g - codeBase) * 2) = m->host;
            n++;
        }
        return n;
    }

    void StartDeadline()
    {
        const unsigned seconds = unsigned(diag::Number("BF3_RUN_SECONDS"));
        if (!seconds) return;
        LOGI("run deadline: exiting after %u seconds", seconds);
        std::thread([seconds] {
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            crash::RequestExit("the run deadline was reached");
        }).detach();
    }

    int GuestMain(const std::filesystem::path& gameRoot, const std::filesystem::path& xexDir)
    {
        bf3_set_boot_stage(1);
        platform::Initialise();
        crash::Install();
        LOGI("--- Battlefield 3 recompilation runtime ---");
        LOGI("game root %s, xex dir %s", gameRoot.string().c_str(), xexDir.string().c_str());

        if (!guest::Initialise()) { g_status = std::string("memory: ") + guest::LastError(); LOGE("%s", g_status.c_str()); return 1; }
        crash::RegisterThread("main thread");
        platform::SetThreadName("BF3Main");
        platform::InteractiveThreadPriority();

        const size_t l = BuildTable(PPCLauncherFuncMappings, BF3_LAUNCHER_CODE_BASE, BF3_LAUNCHER_CODE_SIZE, BF3_LAUNCHER_FUNC_TBL);
        const size_t a = BuildTable(PPCFuncMappings, BF3_MAIN_CODE_BASE, BF3_MAIN_CODE_SIZE, BF3_MAIN_FUNC_TABLE);
        const size_t b = BuildTable(PPCBuildInfoFuncMappings, BF3_BUILDINFO_CODE_BASE, BF3_BUILDINFO_CODE_SIZE, BF3_BUILDINFO_FUNC_TBL);
        LOGI("function tables: Default %zu, BF.Main %zu, Engine.BuildInfo %zu", l, a, b);
        bf3::InstallTransitionHooks();

        kernel::Initialise(gameRoot);
        if (!bf3::LoadModules(xexDir)) { g_status = "could not load BF.Main.xex"; LOGE("%s", g_status.c_str()); return 1; }
        kernel::Initialise(gameRoot);

        if (!std::filesystem::exists(gameRoot / "Data" / "layout.toc"))
            LOGW("Data/layout.toc not found under %s -- the game will not boot", gameRoot.string().c_str());

        gpu::Initialise();
        apu::xma::Initialise();
        bf3::StartTransitionWatchdog();

        constexpr uint32_t kStackSize = 4u << 20;
        const uint32_t stackBase = kernel::AllocateGuest(kStackSize, 0x1000);
        const uint32_t pcr = kernel::CreateThreadBlock(1);
        if (!stackBase || !pcr) { LOGE("could not allocate the main guest thread"); return 1; }
        *GuestPtr<be32>(pcr + 0x70) = stackBase + kStackSize;   // KPCR.StackBase
        *GuestPtr<be32>(pcr + 0x74) = stackBase;                // KPCR.StackLimit

        PPCContext ctx{};
        std::memset(&ctx, 0, sizeof(ctx));
        ctx.r1.u32 = (stackBase + kStackSize - 0x100) & ~0xFu;
        ctx.r13.u32 = pcr;
        ctx.fpscr.loadFromHost();

        StartDeadline();
        bf3_set_boot_stage(3);

        if (bf3::LauncherModule())
        {
            PPCFunc* launcherStart = kernel::GuestFunction(BF3_LAUNCHER_ENTRY);
            if (!launcherStart) { LOGE("no recompiled function at Default.xex entry %08X", BF3_LAUNCHER_ENTRY); return 1; }
            LOGI("entering Default.xex _xstart at %08X", BF3_LAUNCHER_ENTRY);
            launcherStart(ctx, guest::Base());
            LOGI("Default.xex returned, r3 = %08X", ctx.r3.u32);
        }
        else
        {
            bf3::LoadedModule* mainMod = bf3::FindModule("BF.Main.xex");
            mainMod->dllAttached = true;
            PPCFunc* start = kernel::GuestFunction(BF3_MAIN_ENTRY);
            if (!start) { LOGE("no recompiled function at entry %08X", BF3_MAIN_ENTRY); return 1; }
            LOGI("DllMain(%08X, DLL_PROCESS_ATTACH, 0) via %08X", BF3_MAIN_IMAGE_BASE, BF3_MAIN_ENTRY);
            ctx.r3.u32 = BF3_MAIN_IMAGE_BASE; ctx.r4.u32 = 1; ctx.r5.u32 = 0;
            start(ctx, guest::Base());
            LOGI("DllMain returned %u", ctx.r3.u32);

            PPCFunc* gameMain = kernel::GuestFunction(BF3_MAIN_ORDINAL_1);
            if (!gameMain) { LOGE("no recompiled function at ordinal 1 (%08X)", BF3_MAIN_ORDINAL_1); return 1; }
            LOGI("entering game main at %08X", BF3_MAIN_ORDINAL_1);
            ctx.r1.u32 = (stackBase + kStackSize - 0x100) & ~0xFu;
            ctx.r3.u32 = 0; ctx.r4.u32 = 0; ctx.r5.u32 = 0;
            gameMain(ctx, guest::Base());
            LOGI("game main returned, r3 = %08X", ctx.r3.u32);
        }

        gpu::Shutdown();
        ReportAll();
        return 0;
    }
}

void crash::OnFault()
{
    bf3::ftrace::FlushAndReport("crash_on_fault");
    ReportAll();
}

void crash::RequestExit(const char* why)
{
    static std::atomic<bool> asked{ false };
    if (asked.exchange(true)) return;
    std::thread([why] {
        LOGI("--------------------------------------------------");
        LOGI("exiting: %s", why);
        bf3::ftrace::FlushAndReport(why ? why : "request_exit");
        gpu::Shutdown();
        ReportAll();
        std::fflush(nullptr);
        _exit(0);
    }).detach();
}

extern "C" const char* bf3_last_status() { return g_status.c_str(); }

static int Run(const std::filesystem::path& root, const std::filesystem::path& xex)
{
#ifdef __APPLE__
    platform::GuestThread([root, xex] {
        const int code = GuestMain(root, xex);
        std::fflush(nullptr);
        _exit(code);
    }).detach();
    vk::RunMainThread();
#else
    int code = 0;
    platform::GuestThread t([&] { code = GuestMain(root, xex); });
    t.join();
    return code;
#endif
}

#if defined(__APPLE__) && TARGET_OS_IOS
extern "C" int bf3_ios_run(const char* gameRoot, const char* xexDir)
{
    return Run(gameRoot, xexDir);
}
#else
int main(int argc, char** argv)
{
    const std::filesystem::path root = argc > 1 ? argv[1] : "xex/disc2";
    const std::filesystem::path xex = argc > 2 ? argv[2] : root;
    return Run(root, xex);
}
#endif
