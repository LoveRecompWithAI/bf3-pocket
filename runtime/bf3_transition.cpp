// C++20, runtime/bf3_transition.cpp, Linux x86_64 & iOS ARM64
// Fixes the ARM64 weak-memory-order deadlock in Frostbite 2's ServerLoad <-> Client::allowLoad
// level transition handshake, instruments every step of Mission 1 -> Mission 2 into
// Documents/bf3_diagnostic.log, and runs a non-destructive stall watchdog.
#include "bf3_transition.h"
#include <ppc_recomp_shared.h>
#include "title.h"
#include "bf3_xex.h"
#include "guest.h"
#include "guest_memory.h"
#include "crash.h"
#include "platform.h"
#include "kernel/kernel.h"
#include "gpu/gpu.h"
#include "gpu/vulkan/pipeline.h"
#include "gpu/vulkan/renderer.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace
{
    constexpr uint32_t kVaLevelControlOnEvent = 0x834131A0u;
    constexpr uint32_t kVaServerOnMessage     = 0x833B1780u;
    constexpr uint32_t kVaServerPeerAllowLoad = 0x82FE44B0u;
    constexpr uint32_t kVaServerLoadThread    = 0x833B0F28u;
    constexpr uint32_t kVaClientLoadThread    = 0x831CA350u;
    constexpr uint32_t kVaMovieDecodeThread   = 0x8330E918u;
    constexpr uint32_t kVaHeapFree            = 0x838CF4D0u;

    PPCFunc* g_origLevelControlOnEvent = nullptr;
    PPCFunc* g_origServerOnMessage     = nullptr;
    PPCFunc* g_origServerPeerAllowLoad = nullptr;
    PPCFunc* g_origServerLoadThread    = nullptr;
    PPCFunc* g_origClientLoadThread    = nullptr;
    PPCFunc* g_origMovieDecodeThread   = nullptr;
    PPCFunc* g_origHeapFree            = nullptr;

    std::mutex g_transitionMutex;
    std::atomic<uint32_t> g_activeServerPtr{ 0 };
    std::atomic<bool>     g_inServerLoad{ false };
    std::atomic<bool>     g_inClientLoad{ false };
    std::atomic<bool>     g_movieActive{ false };

    bool IsValidGuestPtr(uint32_t va, uint32_t bytes = 4)
    {
        return va >= 0x10000u && uint64_t(va) + bytes <= 0x100000000ull && guest::Base() != nullptr;
    }

    const char* SafeGuestCString(uint32_t va, char* buf, size_t cap)
    {
        if (!cap) return "";
        buf[0] = '\0';
        if (!IsValidGuestPtr(va, 1)) return "(null)";
        const uint8_t* p = guest::Base() + va;
        size_t i = 0;
        for (; i + 1 < cap && uint64_t(va) + i < 0x100000000ull; ++i)
        {
            const uint8_t c = p[i];
            if (c == 0) break;
            if (c < 0x20 || c > 0x7E) { buf[0] = '\0'; return "(non-ascii)"; }
            buf[i] = char(c);
        }
        buf[i] = '\0';
        return buf;
    }

    const char* ReadServerLevelName(uint32_t serverLevel, char* buf, size_t cap)
    {
        if (!IsValidGuestPtr(serverLevel, 108)) return "(none)";
        const uint32_t strPtr = *GuestPtr<be32>(serverLevel + 104);
        return SafeGuestCString(strPtr, buf, cap);
    }

    PPCFunc* HookMainTableSlot(uint32_t va, PPCFunc* replacement)
    {
        if (va < BF3_MAIN_CODE_BASE || va >= BF3_MAIN_CODE_BASE + BF3_MAIN_CODE_SIZE)
            return nullptr;
        auto* slot = reinterpret_cast<PPCFunc**>(
            guest::Base() + BF3_MAIN_FUNC_TABLE + uint64_t(va - BF3_MAIN_CODE_BASE) * 2);
        PPCFunc* orig = *slot;
        if (orig && orig != replacement)
            *slot = replacement;
        return orig;
    }

    void ApplyServerAllowLoadLocked(uint32_t server, const char* source)
    {
        if (!IsValidGuestPtr(server, 160)) return;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const uint8_t allow = *GuestPtr<uint8_t>(server + 103);
        if (!allow) return;

        const uint32_t curLvl     = *GuestPtr<be32>(server + 112);
        const uint32_t loadingLvl = *GuestPtr<be32>(server + 120);

        if (IsValidGuestPtr(curLvl, 160) && *GuestPtr<uint8_t>(curLvl + 150) == 0)
        {
            *GuestPtr<uint8_t>(curLvl + 150) = 1;
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }

        if (IsValidGuestPtr(loadingLvl, 160) && *GuestPtr<uint8_t>(loadingLvl + 150) == 0)
        {
            *GuestPtr<uint8_t>(loadingLvl + 150) = 1;
            std::atomic_thread_fence(std::memory_order_seq_cst);
            std::fprintf(stderr,
                "[diag] transition: healed ServerLoad/allowLoad handshake via %s (server=%08X, loadingLevel=%08X, frame=%llu)\n",
                source, server, loadingLvl, (unsigned long long)gpu::FrameCount());
            std::fflush(stderr);
        }
    }

    void Hook_LevelControlOnEvent(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t entity = ctx.r3.u32;
        const uint32_t event  = ctx.r4.u32;
        uint32_t eventId = 0;
        if (IsValidGuestPtr(event, 8))
            eventId = *GuestPtr<be32>(event + 4);

        char targetBuf[128]{};
        const char* targetLevel = "(unknown)";
        uint8_t rollCredits = 0;
        if (IsValidGuestPtr(entity, 24))
        {
            const uint32_t data = *GuestPtr<be32>(entity + 20);
            if (IsValidGuestPtr(data, 104))
            {
                targetLevel = SafeGuestCString(*GuestPtr<be32>(data + 96), targetBuf, sizeof(targetBuf));
                rollCredits = *GuestPtr<uint8_t>(data + 100);
            }
        }

        std::fprintf(stderr,
            "[diag] transition: ServerLevelControlEntity::onEvent ENTER (entity=%08X, eventId=%08X, LevelToLoad=\"%s\", RollCredits=%u, frame=%llu)\n",
            entity, eventId, targetLevel, unsigned(rollCredits), (unsigned long long)gpu::FrameCount());
        std::fflush(stderr);

        if (g_origLevelControlOnEvent)
            g_origLevelControlOnEvent(ctx, base);

        std::fprintf(stderr,
            "[diag] transition: ServerLevelControlEntity::onEvent EXIT (entity=%08X, eventId=%08X, frame=%llu)\n",
            entity, eventId, (unsigned long long)gpu::FrameCount());
        std::fflush(stderr);
    }

    void Hook_ServerOnMessage(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t server = ctx.r3.u32;
        const uint32_t msg    = ctx.r4.u32;
        if (IsValidGuestPtr(server, 160))
            g_activeServerPtr.store(server, std::memory_order_release);

        if (IsValidGuestPtr(msg, 16) && IsValidGuestPtr(server, 160))
        {
            const uint32_t cat  = *GuestPtr<be32>(msg + 4);
            const uint32_t type = *GuestPtr<be32>(msg + 8);
            if (cat == 0xC6E40BA0u)
            {
                char curBuf[128]{}, nextBuf[128]{};
                const uint32_t curLvl = *GuestPtr<be32>(server + 112);
                const char* curName = ReadServerLevelName(curLvl, curBuf, sizeof(curBuf));
                if (type == 0xB395ADD6u)
                {
                    std::fprintf(stderr,
                        "[diag] transition: Server message UnloadLevel (server=%08X, currentLevel=%08X \"%s\", frame=%llu)\n",
                        server, curLvl, curName, (unsigned long long)gpu::FrameCount());
                    std::fflush(stderr);
                    vk::renderer::NotifyLevelTransition("unload");
                }
                else if (type == 0xAB12C7A3u)
                {
                    const uint32_t nextStr = IsValidGuestPtr(msg + 40, 4) ? uint32_t(*GuestPtr<be32>(msg + 40)) : 0u;
                    const char* nextName = SafeGuestCString(nextStr, nextBuf, sizeof(nextBuf));
                    std::fprintf(stderr,
                        "[diag] transition: Server message SetupLevel (server=%08X, next=\"%s\", frame=%llu)\n",
                        server, nextName,
                        (unsigned long long)gpu::FrameCount());
                    std::fflush(stderr);
                    if (nextName && nextName[0] && nextName[0] != '(')
                        kernel::PreloadLevelAssets(nextName);
                }
                else if (type == 0xF8419A0Eu)
                {
                    const uint32_t nextStr = IsValidGuestPtr(msg + 40, 4) ? uint32_t(*GuestPtr<be32>(msg + 40)) : 0u;
                    const char* nextName = SafeGuestCString(nextStr, nextBuf, sizeof(nextBuf));
                    std::fprintf(stderr,
                        "[diag] transition: Server message LoadLevel (server=%08X, current=\"%s\" -> target=\"%s\", flags=%u/%u/%u, frame=%llu)\n",
                        server, curName, nextName,
                        unsigned(*GuestPtr<uint8_t>(server + 61)),
                        unsigned(*GuestPtr<uint8_t>(server + 101)),
                        unsigned(*GuestPtr<uint8_t>(server + 103)),
                        (unsigned long long)gpu::FrameCount());
                    std::fflush(stderr);
                    if (nextName && nextName[0] && nextName[0] != '(')
                        kernel::PreloadLevelAssets(nextName);
                }
            }
        }

        if (g_origServerOnMessage)
            g_origServerOnMessage(ctx, base);

        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void Hook_ServerPeerAllowLoad(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t peer   = ctx.r3.u32;
        const uint32_t server = IsValidGuestPtr(peer, 36) ? uint32_t(*GuestPtr<be32>(peer + 32)) : 0u;

        {
            std::lock_guard lock(g_transitionMutex);
            if (IsValidGuestPtr(server, 160))
                g_activeServerPtr.store(server, std::memory_order_release);

            if (g_origServerPeerAllowLoad)
                g_origServerPeerAllowLoad(ctx, base);

            if (IsValidGuestPtr(server, 160))
            {
                *GuestPtr<uint8_t>(server + 103) = 1;
                ApplyServerAllowLoadLocked(server, "allowLoad");
            }
        }

        if (IsValidGuestPtr(server, 160))
        {
            std::fprintf(stderr,
                "[diag] transition: Client -> Server allowLoad (server=%08X, curLevel=%08X, loadingLevel=%08X, frame=%llu)\n",
                server,
                uint32_t(*GuestPtr<be32>(server + 112)),
                uint32_t(*GuestPtr<be32>(server + 120)),
                (unsigned long long)gpu::FrameCount());
            std::fflush(stderr);
        }
    }

    void Hook_ServerLoadThread(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t server = ctx.r3.u32;
        char levelBuf[128]{};
        const char* levelName = "(unknown)";
        uint8_t allowAtStart = 0;

        if (IsValidGuestPtr(server, 160))
        {
            g_activeServerPtr.store(server, std::memory_order_release);
            const uint32_t setupStr = *GuestPtr<be32>(server + 28);
            levelName = SafeGuestCString(setupStr, levelBuf, sizeof(levelBuf));
            allowAtStart = *GuestPtr<uint8_t>(server + 103);
        }

        g_inServerLoad.store(true, std::memory_order_release);
        platform::HighThreadPriority();
        if (levelName && levelName[0] && levelName[0] != '(')
            kernel::PreloadLevelAssets(levelName);
        const auto t0 = std::chrono::steady_clock::now();
        std::fprintf(stderr,
            "[diag] transition: ServerLoad START (server=%08X, target=\"%s\", allowLoad=%u, frame=%llu)\n",
            server, levelName, unsigned(allowAtStart), (unsigned long long)gpu::FrameCount());
        std::fflush(stderr);

        if (g_origServerLoadThread)
            g_origServerLoadThread(ctx, base);

        std::atomic_thread_fence(std::memory_order_seq_cst);
        g_inServerLoad.store(false, std::memory_order_release);
        platform::LowerThreadPriority();
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        uint32_t loadedLvl = 0;
        if (IsValidGuestPtr(server, 160))
        {
            loadedLvl = *GuestPtr<be32>(server + 120);
            if (!loadedLvl) loadedLvl = *GuestPtr<be32>(server + 112);
        }
        std::fprintf(stderr,
            "[diag] transition: ServerLoad DONE in %.2fs (server=%08X, loadedLevel=%08X, target=\"%s\", frame=%llu)\n",
            secs, server, loadedLvl, levelName, (unsigned long long)gpu::FrameCount());
        std::fflush(stderr);
    }

    void Hook_ClientLoadThread(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t client = ctx.r3.u32;
        g_inClientLoad.store(true, std::memory_order_release);
        platform::HighThreadPriority();
        const auto t0 = std::chrono::steady_clock::now();
        std::fprintf(stderr,
            "[diag] transition: ClientLoad START (client=%08X, frame=%llu)\n",
            client, (unsigned long long)gpu::FrameCount());
        std::fflush(stderr);

        if (g_origClientLoadThread)
            g_origClientLoadThread(ctx, base);

        std::atomic_thread_fence(std::memory_order_seq_cst);
        g_inClientLoad.store(false, std::memory_order_release);
        platform::LowerThreadPriority();
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr,
            "[diag] transition: ClientLoad DONE in %.2fs (client=%08X, frame=%llu)\n",
            secs, client, (unsigned long long)gpu::FrameCount());
        std::fflush(stderr);
    }

    void Hook_MovieDecodeThread(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t player = ctx.r3.u32;
        g_movieActive.store(true, std::memory_order_release);
        const auto t0 = std::chrono::steady_clock::now();
        std::fprintf(stderr,
            "[diag] transition: MoviePlayer2 Decode Thread START (player=%08X, frame=%llu)\n",
            player, (unsigned long long)gpu::FrameCount());
        std::fflush(stderr);

        if (g_origMovieDecodeThread)
            g_origMovieDecodeThread(ctx, base);

        std::atomic_thread_fence(std::memory_order_seq_cst);
        g_movieActive.store(false, std::memory_order_release);
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr,
            "[diag] transition: MoviePlayer2 Decode Thread DONE in %.2fs (player=%08X, frame=%llu)\n",
            secs, player, (unsigned long long)gpu::FrameCount());
        std::fflush(stderr);
    }

    void SanitizeFreeNeighbor(uint32_t adj)
    {
        if (!IsValidGuestPtr(adj, 16)) return;
        if ((*GuestPtr<uint8_t>(adj + 5) & 1u) != 0u) return;
        uint32_t fd = *GuestPtr<be32>(adj + 8);
        uint32_t bk = *GuestPtr<be32>(adj + 12);
        if (fd >= 0x10000u && bk >= 0x10000u) return;
        for (int spin = 0; spin < 64; ++spin)
        {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#endif
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if ((*GuestPtr<uint8_t>(adj + 5) & 1u) != 0u) return;
            fd = *GuestPtr<be32>(adj + 8);
            bk = *GuestPtr<be32>(adj + 12);
            if (fd >= 0x10000u && bk >= 0x10000u) return;
        }
        // Replace null neighbor links with `adj` itself so sub_838CD7F8's
        // `r8 != r9` check skips unlinking cleanly instead of faulting at 0x0.
        if (fd < 0x10000u) *GuestPtr<be32>(adj + 8) = adj;
        if (bk < 0x10000u) *GuestPtr<be32>(adj + 12) = adj;
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void Hook_HeapFree(PPCContext& ctx, uint8_t* base)
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const uint32_t ptr = ctx.r4.u32;
        if (ptr >= 0x10010u && IsValidGuestPtr(ptr - 16u, 16))
        {
            const uint32_t hdr = ptr - 16u;
            const uint32_t prevUnits = uint32_t(*GuestPtr<be16>(hdr + 2)) << 4;
            if (prevUnits > 0 && prevUnits < hdr)
                SanitizeFreeNeighbor(hdr - prevUnits);
            if ((*GuestPtr<uint8_t>(hdr + 5) & 0x10u) == 0u)
            {
                const uint32_t curUnits = uint32_t(*GuestPtr<be16>(hdr + 0)) << 4;
                if (curUnits > 0 && uint64_t(hdr) + curUnits + 16u <= 0x100000000ull)
                    SanitizeFreeNeighbor(hdr + curUnits);
            }
        }
        if (g_origHeapFree)
            g_origHeapFree(ctx, base);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void DumpServerState()
    {
        const uint32_t srv = g_activeServerPtr.load(std::memory_order_acquire);
        if (!IsValidGuestPtr(srv, 160))
        {
            std::fprintf(stderr, "[diag] WATCHDOG: activeServerPtr=%08X (not recorded yet)\n", srv);
            return;
        }
        char setupBuf[128]{}, curBuf[128]{}, loadBuf[128]{};
        const uint32_t setupStr   = *GuestPtr<be32>(srv + 28);
        const uint32_t curLvl     = *GuestPtr<be32>(srv + 112);
        const uint32_t loadingLvl = *GuestPtr<be32>(srv + 120);
        const uint8_t  curAllow   = IsValidGuestPtr(curLvl, 160) ? *GuestPtr<uint8_t>(curLvl + 150) : 0xFFu;
        const uint8_t  loadAllow  = IsValidGuestPtr(loadingLvl, 160) ? *GuestPtr<uint8_t>(loadingLvl + 150) : 0xFFu;

        std::fprintf(stderr,
            "[diag] WATCHDOG Server=%08X setup=\"%s\" f60=%u f61=%u f100=%u f101=%u f102=%u allowLoad(103)=%u "
            "curLvl=%08X(\"%s\",+150=%u) loadingLvl=%08X(\"%s\",+150=%u)\n",
            srv,
            SafeGuestCString(setupStr, setupBuf, sizeof(setupBuf)),
            unsigned(*GuestPtr<uint8_t>(srv + 60)),
            unsigned(*GuestPtr<uint8_t>(srv + 61)),
            unsigned(*GuestPtr<uint8_t>(srv + 100)),
            unsigned(*GuestPtr<uint8_t>(srv + 101)),
            unsigned(*GuestPtr<uint8_t>(srv + 102)),
            unsigned(*GuestPtr<uint8_t>(srv + 103)),
            curLvl, ReadServerLevelName(curLvl, curBuf, sizeof(curBuf)), unsigned(curAllow),
            loadingLvl, ReadServerLevelName(loadingLvl, loadBuf, sizeof(loadBuf)), unsigned(loadAllow));
        std::fflush(stderr);
    }
}

void bf3::InstallTransitionHooks()
{
    g_origLevelControlOnEvent = HookMainTableSlot(kVaLevelControlOnEvent, Hook_LevelControlOnEvent);
    g_origServerOnMessage     = HookMainTableSlot(kVaServerOnMessage,     Hook_ServerOnMessage);
    g_origServerPeerAllowLoad = HookMainTableSlot(kVaServerPeerAllowLoad, Hook_ServerPeerAllowLoad);
    g_origServerLoadThread    = HookMainTableSlot(kVaServerLoadThread,    Hook_ServerLoadThread);
    g_origClientLoadThread    = HookMainTableSlot(kVaClientLoadThread,    Hook_ClientLoadThread);
    g_origMovieDecodeThread   = HookMainTableSlot(kVaMovieDecodeThread,   Hook_MovieDecodeThread);
    g_origHeapFree            = HookMainTableSlot(kVaHeapFree,            Hook_HeapFree);

    std::fprintf(stderr,
        "[diag] transition: hooks installed (LevelCtrl=%p, ServerMsg=%p, AllowLoad=%p, ServerLoad=%p, ClientLoad=%p, Movie=%p)\n",
        (void*)g_origLevelControlOnEvent,
        (void*)g_origServerOnMessage,
        (void*)g_origServerPeerAllowLoad,
        (void*)g_origServerLoadThread,
        (void*)g_origClientLoadThread,
        (void*)g_origMovieDecodeThread);
    std::fflush(stderr);
}

void bf3::HealServerTransition()
{
    const uint32_t srv = g_activeServerPtr.load(std::memory_order_relaxed);
    if (!srv || !IsValidGuestPtr(srv, 160)) return;

    std::atomic_thread_fence(std::memory_order_acquire);
    if (*GuestPtr<uint8_t>(srv + 103) == 0) return;

    const uint32_t loadingLvl = *GuestPtr<be32>(srv + 120);
    const uint32_t curLvl     = *GuestPtr<be32>(srv + 112);
    const bool needLoading = IsValidGuestPtr(loadingLvl, 160) && *GuestPtr<uint8_t>(loadingLvl + 150) == 0;
    const bool needCur     = IsValidGuestPtr(curLvl, 160)     && *GuestPtr<uint8_t>(curLvl + 150) == 0;
    if (!needLoading && !needCur) return;

    std::lock_guard lock(g_transitionMutex);
    ApplyServerAllowLoadLocked(srv, "yield-heal");
}

void bf3::StartTransitionWatchdog()
{
    static std::atomic<bool> started{ false };
    if (started.exchange(true)) return;

    std::thread([] {
        uint64_t lastFrame = gpu::FrameCount();
        unsigned stalledSeconds = 0;
        for (;;)
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            bf3::HealServerTransition();

#if defined(MW2_HAVE_VULKAN)
            if (vk::pipeline::SubmissionSuspended())
            {
                lastFrame = gpu::FrameCount();
                stalledSeconds = 0;
                continue;
            }
#endif
            const uint64_t nowFrame = gpu::FrameCount();
            if (nowFrame != lastFrame)
            {
                if (stalledSeconds >= 6)
                {
                    std::fprintf(stderr,
                        "[diag] WATCHDOG: rendering resumed at frame=%llu after %us stall\n",
                        (unsigned long long)nowFrame, stalledSeconds);
                    std::fflush(stderr);
                }
                lastFrame = nowFrame;
                stalledSeconds = 0;
                continue;
            }

            if (nowFrame < 30) continue;
            stalledSeconds++;

            if (stalledSeconds == 6 || stalledSeconds == 18)
            {
                std::fprintf(stderr,
                    "\n[diag] ==== WATCHDOG: frame counter stalled at %llu for %us (ServerLoad=%d, ClientLoad=%d, Movie=%d) ====\n",
                    (unsigned long long)nowFrame,
                    stalledSeconds,
                    int(g_inServerLoad.load(std::memory_order_relaxed)),
                    int(g_inClientLoad.load(std::memory_order_relaxed)),
                    int(g_movieActive.load(std::memory_order_relaxed)));
                DumpServerState();
                kernel::ReportMemory();
                kernel::ReportWaits();
                crash::DumpAllThreads("stall watchdog");
                std::fprintf(stderr, "[diag] ==== END WATCHDOG DUMP ====\n");
                std::fflush(stderr);
            }
        }
    }).detach();
}

#if !defined(__APPLE__)
void bf3::MaybeTriggerTestTransition(PPCContext& ctx, uint8_t* base)
{
    static const uint64_t s_triggerFrame = []() -> uint64_t {
        const char* s = std::getenv("BF3_TEST_TRANSITION_FRAME");
        return (s && *s) ? std::strtoull(s, nullptr, 10) : 0ull;
    }();
    if (!s_triggerFrame) return;

    static std::atomic<bool> s_fired{ false };
    if (gpu::FrameCount() < s_triggerFrame || s_fired.exchange(true)) return;

    const char* target = std::getenv("BF3_TEST_TRANSITION_LEVEL");
    if (!target || !*target) target = "Levels/SP_Earthquake/SP_Earthquake";

    const uint32_t srv = g_activeServerPtr.load(std::memory_order_acquire);
    if (!IsValidGuestPtr(srv, 160))
    {
        std::fprintf(stderr, "[diag] test-transition: active server invalid (%08X)\n", srv);
        std::fflush(stderr);
        return;
    }

    const uint32_t scratchGuest = kernel::AllocateGuest(256, 16);
    if (!scratchGuest) return;
    const uint32_t setupAddr = scratchGuest;
    const uint32_t nameAddr  = scratchGuest + 96;
    const size_t   nameLen   = std::strlen(target);
    std::memcpy(base + nameAddr, target, nameLen + 1);

    std::fprintf(stderr,
        "[diag] test-transition: firing ServerLevelLoadMessage -> \"%s\" (server=%08X, frame=%llu)\n",
        target, srv, (unsigned long long)gpu::FrameCount());
    std::fflush(stderr);

    PPCContext callCtx = ctx;
    callCtx.r1.u32 = (ctx.r1.u32 - 256) & ~0xFu;
    *GuestPtr<be32>(callCtx.r1.u32) = ctx.r1.u32;

    // Copy Server+28 (m_levelSetup), replace level name, post ServerLevelLoadMessage, destroy temporary
    callCtx.r3.u64 = setupAddr;
    callCtx.r4.u64 = srv + 28;
    sub_831CD5C0(callCtx, base);

    callCtx.r3.u64 = setupAddr;
    callCtx.r4.u64 = nameAddr;
    callCtx.r5.u64 = uint32_t(nameLen);
    sub_82FFB378(callCtx, base);

    callCtx.r3.u64 = setupAddr;
    callCtx.r4.u64 = 1;
    callCtx.r5.u64 = 0;
    sub_833AE630(callCtx, base);

    callCtx.r3.u64 = setupAddr;
    sub_82FE6DF8(callCtx, base);

    kernel::FreeGuest(scratchGuest);
}
#endif
