// C++20, runtime/bf3_transition.cpp, Linux x86_64 & iOS ARM64
// Fixes the ARM64 weak-memory-order deadlock in Frostbite 2's ServerLoad <-> Client::allowLoad
// level transition handshake, instruments every step of Mission 1 -> Mission 2 into
// Documents/bf3_diagnostic.log, and runs a non-destructive stall watchdog.
#include "bf3_transition.h"
#include "mp/mp_mode.h"
#include "online/p2p.h"
#include "mp/bots.h"
#include "import_trace.h"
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

#include <algorithm>
#include <atomic>
#include <cctype>
#include <string>
#include <utility>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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
    // Server unlock manager onMessage (ServerUnlockSystem / ServerPlayer / Stat / VeniceNetwork ...).
    // this+22116 = ServerUnlockSystemType: 0 All, 1 None, 2 FromStats (EA Blaze persistence), 3 FromList.
    constexpr uint32_t kVaUnlockManagerOnMessage = 0x83786D80u;
    // ServerPlayer network handler (NetworkPlayerSelectedUnlockAssets/Weapon, Suicide, camera...).
    constexpr uint32_t kVaServerPlayerNetOnMessage = 0x833DC470u;
    // Server: apply a player's input frame to the entity it controls (input = *(player+940) during the call).
    constexpr uint32_t kVaApplyEntryInput = 0x833E1990u;
    // Server: ServerSoldierEntity::onDamage (vtable); gates server-side bullet damage on AllowClientSideDamageArbitration.
    constexpr uint32_t kVaServerSoldierDamage = 0x833E7B48u;


    PPCFunc* g_origLevelControlOnEvent = nullptr;
    PPCFunc* g_origServerOnMessage     = nullptr;
    PPCFunc* g_origServerPeerAllowLoad = nullptr;
    PPCFunc* g_origServerLoadThread    = nullptr;
    PPCFunc* g_origClientLoadThread    = nullptr;
    PPCFunc* g_origMovieDecodeThread   = nullptr;
    PPCFunc* g_origHeapFree            = nullptr;
    PPCFunc* g_origUnlockManagerOnMessage = nullptr;
    PPCFunc* g_origServerPlayerNetOnMessage = nullptr;
    PPCFunc* g_origApplyEntryInput = nullptr;
    PPCFunc* g_origServerSoldierDamage = nullptr;

    std::mutex g_transitionMutex;
    std::atomic<uint32_t> g_activeServerPtr{ 0 };
    std::atomic<bool>     g_inServerLoad{ false };
    std::atomic<bool>     g_inClientLoad{ false };
    std::atomic<bool>     g_movieActive{ false };
    std::atomic<uint32_t> g_clientPtr{ 0 };

    // diagnostics (BF3_DUMP_CLIENT=1): small-integer words of the Client object, to locate its state
    void DumpClientState(const char* tag)
    {
        const uint32_t c = g_clientPtr.load(std::memory_order_acquire);
        if (!c || c < 0x10000u) return;
        std::string line = std::string("[diag] client(") + tag + "):";
        char b[32];
        for (uint32_t o = 0; o < 0x600; o += 4)
        {
            const uint32_t w = *GuestPtr<be32>(c + o);
            if (w < 0x20u) { std::snprintf(b, sizeof(b), " %X=%u", o, w); line += b; }
        }
        std::fprintf(stderr, "%s\n", line.c_str());
        std::fflush(stderr);
    }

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
        if (std::getenv("BF3_TRACE_MSG"))
        {
            static std::mutex s_lrLock;
            static std::vector<uint32_t> s_lrs;
            std::lock_guard g(s_lrLock);
            const uint32_t lr = uint32_t(ctx.lr);
            if (std::find(s_lrs.begin(), s_lrs.end(), lr) == s_lrs.end())
            {
                s_lrs.push_back(lr);
                std::fprintf(stderr, "[trace] Server::onMessage caller lr=%08X msg=%08X vt=%08X cat=%08X type=%08X\n", lr, msg,
                             IsValidGuestPtr(msg, 16) ? uint32_t(*GuestPtr<be32>(msg)) : 0u,
                             IsValidGuestPtr(msg, 16) ? uint32_t(*GuestPtr<be32>(msg + 4)) : 0u,
                             IsValidGuestPtr(msg, 16) ? uint32_t(*GuestPtr<be32>(msg + 8)) : 0u);
            }
        }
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

    std::atomic<bool> g_mpLeftMatch{ false };   // main menu requested / reached: no bots until a new MP level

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
            // The engine itself ended the round (its own limit) and starts loading another level while our match
            // is running: the bots' world is about to be torn down. Go back to the main menu cleanly.
            if (mp::Active() && !g_mpLeftMatch.load(std::memory_order_acquire) && bf3::MultiplayerLevelLoaded() &&
                uint32_t(*GuestPtr<be32>(server + 112)) != 0u && uint32_t(*GuestPtr<be32>(server + 120)) == 0u)
            {
                std::fprintf(stderr, "[mp] the engine ended the round: back to the main menu\n");
                mp::g_mainMenuRequested.store(true, std::memory_order_release);
            }
        }
    }

    // diagnostics (BF3_DUMP_LEVELSETUP=1 or test transitions): LevelSetup words + one level of pointees
    void DumpLevelSetup(uint32_t setup, const char* tag)
    {
        if (!IsValidGuestPtr(setup, 96)) return;
        uint8_t* base = guest::Base();
        for (uint32_t o = 0; o < 96; o += 4)
        {
            const uint32_t w = *GuestPtr<be32>(setup + o);
            char line[256]; int n = std::snprintf(line, sizeof(line), "[diag] levelsetup(%s) +%02X = %08X", tag, o, w);
            if (IsValidGuestPtr(w, 32) && n > 0)
            {
                n += std::snprintf(line + n, sizeof(line) - n, " ->");
                for (int k = -2; k < 6; ++k)
                    n += std::snprintf(line + n, sizeof(line) - n, " %08X", uint32_t(*GuestPtr<be32>(w + k * 4)));
                n += std::snprintf(line + n, sizeof(line) - n, " '");
                for (int k = 0; k < 28; ++k) { const uint8_t c = base[w + k]; line[n++] = (c >= 0x20 && c < 0x7F) ? char(c) : '.'; }
                line[n++] = '\''; line[n] = 0;
            }
            std::fprintf(stderr, "%s\n", line);
        }
        const uint32_t opts = *GuestPtr<be32>(setup + 4);
        const uint32_t count = IsValidGuestPtr(opts, 8) ? uint32_t(*GuestPtr<be32>(opts - 4)) : 0u;
        for (uint32_t i = 0; i < count && i < 8; ++i)
        {
            char c0[64], c1[64];
            std::fprintf(stderr, "[diag] levelsetup(%s) inclusion[%u] = \"%s\" / \"%s\"\n", tag, i,
                         SafeGuestCString(*GuestPtr<be32>(opts + i * 8), c0, sizeof(c0)),
                         SafeGuestCString(*GuestPtr<be32>(opts + i * 8 + 4), c1, sizeof(c1)));
        }
        std::fflush(stderr);
    }

    // Offline multiplayer: retail servers set the unlock system "FromStats" and apply a player's
    // kits/weapons only once the EA persistence service answers, which never happens offline, so the
    // spawn screen waits forever (elements drawn transparent + busy icon). Force "All" before the
    // manager handles anything, so ServerPlayerCreateMessage applies every unlock (sub_8377C0A8).
    // Human ServerPlayer of this machine (the only one before bots exist), seen in ServerPlayer
    // messages (msg+40, byte +800 == 0 marks a human). Used to give it a team offline.
    std::atomic<uint32_t> g_localServerPlayer{ 0 };

    std::atomic<uint32_t> g_serverThreadId{ 0 };
    std::atomic<uint32_t> g_serverRealm{ 0 };     // guest TLS value current during server updates
    constexpr uint32_t kRealmTlsIndexPtr = 0x840E0E50u;

    void NoteServerContext()
    {
        const uint32_t idx = *GuestPtr<be32>(kRealmTlsIndexPtr);
        const uint32_t realm = kernel::TlsPeek(idx);
        if (realm) g_serverRealm.store(realm, std::memory_order_relaxed);
        g_serverThreadId.store(kernel::CurrentThreadId(), std::memory_order_relaxed);
    }

    // Bots run on the main game thread (which also runs the in-process server) from the per-frame
    // pacing hook, with the server's per-thread context (guest TLS) presented to the engine.
    void TickBotsWithServerContext(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t realm = g_serverRealm.load(std::memory_order_relaxed);
        if (!realm) return;
        const uint32_t idx = *GuestPtr<be32>(kRealmTlsIndexPtr);
        const uint32_t previous = kernel::TlsPoke(idx, realm);
        mp::bots::Tick(ctx, base, g_localServerPlayer.load(std::memory_order_acquire));
        kernel::TlsPoke(idx, previous);
    }

    // Hybrid damage arbitration: human players use Frostbite 2's native client-side hit detection
    // (zero interpolation lag on moving targets, WYSIWYG), while bots (server-only players with no
    // client) clear bit 0x08 on DamageInfo+88 so the server applies their projectile hits directly.
    void Hook_ServerSoldierDamage(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t victimSoldier = ctx.r3.u32;
        const uint32_t info = ctx.r4.u32;
        const uint32_t giver = ctx.r5.u32;
        bool cleared = false;
        uint8_t saved = 0;
        uint32_t giverPtr = 0;
        if (IsValidGuestPtr(info, 96) && IsValidGuestPtr(giver, 24))
        {
            for (uint32_t off = 0; off <= 16; off += 4)
            {
                const uint32_t p = *GuestPtr<be32>(giver + off);
                if (p) { giverPtr = p; break; }
            }
            uint8_t* flags = GuestPtr<uint8_t>(info + 88);
            const bool isSrvProj = (*flags & 0x08u) != 0;
            bool isBot = false;
            for (uint32_t off = 0; off <= 16 && !isBot; off += 4)
            {
                const uint32_t p = *GuestPtr<be32>(giver + off);
                if (p && mp::bots::IsBotPointer(p)) isBot = true;
            }
            // Hybrid damage arbitration with zero lost human bullets:
            // - Bots have no client, so server projectiles (bit 0x08) must always count.
            // - Human in offline local MP (0 ms ping): if the client hit-reg already applied
            //   damage to this victim within 2 frames, ignore the duplicate server hit;
            //   otherwise clear bit 0x08 so server-side hits on moving/newly-spawned bots
            //   NEVER get silently dropped!
            static uint64_t s_lastClientHitFrame = 0;
            static uint32_t s_lastClientHitVictim = 0;
            const uint64_t nowF = gpu::FrameCount();
            if (!isBot && !isSrvProj)
            {
                s_lastClientHitFrame = nowF;
                s_lastClientHitVictim = victimSoldier;
            }
            if (isSrvProj)
            {
                const bool dupOfClient = !isBot && (victimSoldier == s_lastClientHitVictim) && (nowF <= s_lastClientHitFrame + 2);
                const bool acceptHumanSrv = !isBot && mp::Active() && mp::Current().onlineRole == mp::OnlineRole::Offline && !dupOfClient;
                if (isBot || acceptHumanSrv)
                {
                    saved = *flags;
                    *flags = uint8_t(saved & ~0x08u);
                    cleared = true;
                }
            }
        }
        if (g_origServerSoldierDamage) g_origServerSoldierDamage(ctx, base);
        if (cleared) *GuestPtr<uint8_t>(info + 88) = saved;
#if !defined(__APPLE__)
        static const bool s_shotDiag = std::getenv("BF3_MP_SHOT_TEST") != nullptr;
        if (s_shotDiag && IsValidGuestPtr(info, 96))
        {
            const uint8_t fl = *GuestPtr<uint8_t>(info + 88);
            const bool srvBit = (fl & 0x08u) != 0;
            const bool giverIsBot = giverPtr && mp::bots::IsBotPointer(giverPtr);
            static uint32_t s_hCli = 0, s_hSrvDrop = 0, s_bSrv = 0;
            if (!giverIsBot)
            {
                if (srvBit && !cleared) ++s_hSrvDrop;
                else ++s_hCli;
            }
            else ++s_bSrv;
            if ((s_hCli + s_hSrvDrop) > 0 && ((s_hCli + s_hSrvDrop) <= 15 || (s_hCli + s_hSrvDrop) % 25 == 0))
                std::fprintf(stderr, "[dmgdiag] f%llu giver=%s flags=0x%02X srvBit=%d cleared=%d | humanCli=%u humanSrvDropped=%u botSrv=%u\n",
                             (unsigned long long)gpu::FrameCount(), giverIsBot ? "BOT" : "HUMAN",
                             unsigned(fl), srvBit ? 1 : 0, cleared ? 1 : 0, s_hCli, s_hSrvDrop, s_bSrv);
        }
#endif
        if (mp::Active() && victimSoldier) mp::bots::NotifyDamage(victimSoldier, giverPtr);
    }

    void Hook_ApplyEntryInput(PPCContext& ctx, uint8_t* base)
    {
        mp::bots::ObserveEntryInput(ctx, base);
        if (g_origApplyEntryInput) g_origApplyEntryInput(ctx, base);
    }

    void Hook_ServerPlayerNetOnMessage(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t msg = ctx.r4.u32;
        uint32_t type = 0;
        if (IsValidGuestPtr(msg, 48) && uint32_t(*GuestPtr<be32>(msg + 4)) == 0xC67D277Bu /* Network */)
            type = *GuestPtr<be32>(msg + 8);
        PPCContext saved = ctx;
        NoteServerContext();
        if (g_origServerPlayerNetOnMessage) g_origServerPlayerNetOnMessage(ctx, base);
        if (type == 0xF7531939u /* NetworkPlayerSelectedUnlockAssetsMessage */ || type == 0x0D246688u /* ...WeaponMessage */)
            mp::bots::ReplaySelection(saved, base, msg, type == 0x0D246688u);
    }

    void Hook_UnlockManagerOnMessage(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t self = ctx.r3.u32;
        if (mp::Active()) NoteServerContext();
        const uint32_t msg = ctx.r4.u32;
        if (mp::Active() && IsValidGuestPtr(msg, 48) && uint32_t(*GuestPtr<be32>(msg + 4)) == 0xF3C93DD3u /* ServerPlayer */)
        {
            const uint32_t pl = *GuestPtr<be32>(msg + 40);
            if (IsValidGuestPtr(pl, 1024) && *GuestPtr<uint8_t>(pl + 800) == 0 && !mp::bots::IsBotPlayer(pl) &&
                uint32_t(*GuestPtr<be32>(msg + 8)) != 0xE0BFD57Au /* ServerPlayerDestroyMessage */)
            {
                uint32_t curLocal = g_localServerPlayer.load(std::memory_order_acquire);
                if (!curLocal)
                {
                    g_localServerPlayer.store(pl, std::memory_order_release);
                }
                else if (pl != curLocal && mp::Current().onlineRole == mp::OnlineRole::Host &&
                         uint32_t(*GuestPtr<be32>(pl + 804)) == 0u)
                {
                    // Remote human client joined our P2P host: assign team 2 so they can deploy immediately.
                    PPCContext c = ctx;
                    c.r1.u32 = (ctx.r1.u32 - 256) & ~0xFu;
                    *GuestPtr<be32>(c.r1.u32) = ctx.r1.u32;
                    c.r3.u64 = pl; c.r4.u64 = 2u;
                    sub_833CACD0(c, base);
                    std::fprintf(stderr, "[p2p] remote player %08X -> team 2\n", pl);
                }
            }
        }
        if (mp::Active() && IsValidGuestPtr(self, 22124))
        {
            const uint32_t type = *GuestPtr<be32>(self + 22116);
            if (type != 0u)
            {
                *GuestPtr<be32>(self + 22116) = 0u;
                static std::atomic<bool> s_logged{ false };
                if (!s_logged.exchange(true))
                {
                    std::fprintf(stderr, "[mp] unlock system %u -> All (manager=%08X)\n", type, self);
                    std::fflush(stderr);
                }
            }
        }
        if (g_origUnlockManagerOnMessage) g_origUnlockManagerOnMessage(ctx, base);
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
            if (std::getenv("BF3_DUMP_LEVELSETUP")) DumpLevelSetup(server + 28, "serverload");
            bf3::NoteServerLoadTarget(levelName);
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
        bf3::NoteServerLoadDone();
        std::fprintf(stderr,
            "[diag] transition: ServerLoad DONE in %.2fs (server=%08X, loadedLevel=%08X, target=\"%s\", frame=%llu)\n",
            secs, server, loadedLvl, levelName, (unsigned long long)gpu::FrameCount());
        std::fflush(stderr);
    }

    void Hook_ClientLoadThread(PPCContext& ctx, uint8_t* base)
    {
        const uint32_t client = ctx.r3.u32;
        g_clientPtr.store(client, std::memory_order_release);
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
        bf3::NoteClientLoadDone();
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
    if (mp::Active())
        g_origUnlockManagerOnMessage = HookMainTableSlot(kVaUnlockManagerOnMessage, Hook_UnlockManagerOnMessage);
    if (mp::Active())
        g_origServerPlayerNetOnMessage = HookMainTableSlot(kVaServerPlayerNetOnMessage, Hook_ServerPlayerNetOnMessage);
    if (mp::Active())
        g_origApplyEntryInput = HookMainTableSlot(kVaApplyEntryInput, Hook_ApplyEntryInput);
    if (mp::Active())
        g_origServerSoldierDamage = HookMainTableSlot(kVaServerSoldierDamage, Hook_ServerSoldierDamage);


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

namespace
{
    // Copies the live LevelSetup (Server+28), renames it, optionally adds one inclusion option
    // (e.g. GameMode=TeamDeathMatch0), and posts ServerLevelLoadMessage, exactly like a campaign
    // mission change. The temporary inclusion array lives in runtime-owned guest memory and is
    // swapped back to the original before the temporary setup is destroyed, so the guest heap
    // never frees memory it does not own (the message holds its own deep copy).
    bool PostLevelLoad(PPCContext& ctx, uint8_t* base, const char* target, const char* criterion, const char* value)
    {
        const uint32_t srv = g_activeServerPtr.load(std::memory_order_acquire);
        if (!IsValidGuestPtr(srv, 160))
        {
            std::fprintf(stderr, "[diag] level-load: active server invalid (%08X)\n", srv);
            std::fflush(stderr);
            return false;
        }
        const uint32_t scratchGuest = kernel::AllocateGuest(1024, 16);
        if (!scratchGuest) return false;
        const uint32_t setupAddr = scratchGuest;           // LevelSetup copy (< 96 bytes)
        const uint32_t critSetup = scratchGuest + 128;     // donor setups: their engine-built name
        const uint32_t valSetup  = scratchGuest + 256;     //   Strings become the option strings
        const uint32_t optArray  = scratchGuest + 392;     // [-8]=0, [-4]=count, then {criterion, value}
        const uint32_t nameAddr  = scratchGuest + 512;     // target name (<= 127 chars)
        const uint32_t critAddr  = scratchGuest + 640;
        const uint32_t valAddr   = scratchGuest + 768;
        auto putString = [&](uint32_t at, const char* text) {
            const size_t n = std::min<size_t>(std::strlen(text), 120);
            std::memcpy(base + at, text, n);
            base[at + n] = 0;
            return uint32_t(n);
        };
        const uint32_t nameLen = putString(nameAddr, target);

        std::fprintf(stderr, "[diag] level-load: posting ServerLevelLoadMessage -> \"%s\" (%s=%s, server=%08X, frame=%llu)\n",
                     target, criterion ? criterion : "-", value ? value : "-", srv, (unsigned long long)gpu::FrameCount());
        std::fflush(stderr);

        PPCContext callCtx = ctx;
        callCtx.r1.u32 = (ctx.r1.u32 - 256) & ~0xFu;
        *GuestPtr<be32>(callCtx.r1.u32) = ctx.r1.u32;
        auto copySetup = [&](uint32_t dst) { callCtx.r3.u64 = dst; callCtx.r4.u64 = srv + 28; sub_831CD5C0(callCtx, base); };
        auto setName = [&](uint32_t dst, uint32_t str, uint32_t len) {
            callCtx.r3.u64 = dst; callCtx.r4.u64 = str; callCtx.r5.u64 = len; sub_82FFB378(callCtx, base); };
        auto destroySetup = [&](uint32_t dst) { callCtx.r3.u64 = dst; sub_82FE6DF8(callCtx, base); };

        copySetup(setupAddr);
        setName(setupAddr, nameAddr, nameLen);

        const uint32_t savedOptions = *GuestPtr<be32>(setupAddr + 4);
        const bool withOption = criterion && value;
        if (withOption)
        {
            copySetup(critSetup);
            copySetup(valSetup);
            setName(critSetup, critAddr, putString(critAddr, criterion));
            setName(valSetup, valAddr, putString(valAddr, value));
            *GuestPtr<be32>(optArray - 8) = 0u;
            *GuestPtr<be32>(optArray - 4) = 1u;
            // borrowed: the donors keep ownership; the posted message deep-copies the options
            *GuestPtr<be32>(optArray + 0) = uint32_t(*GuestPtr<be32>(critSetup));
            *GuestPtr<be32>(optArray + 4) = uint32_t(*GuestPtr<be32>(valSetup));
            *GuestPtr<be32>(setupAddr + 4) = optArray;
        }

        callCtx.r3.u64 = setupAddr;           // post ServerLevelLoadMessage(setup, 1, 0)
        callCtx.r4.u64 = 1;
        callCtx.r5.u64 = 0;
        sub_833AE630(callCtx, base);

        *GuestPtr<be32>(setupAddr + 4) = savedOptions;
        destroySetup(setupAddr);
        if (withOption) { destroySetup(critSetup); destroySetup(valSetup); }

        kernel::FreeGuest(scratchGuest);
        return true;
    }

    std::atomic<uint64_t> g_lastClientLoadDoneFrame{ 0 };
    std::atomic<bool>     g_lastServerTargetIsFrontend{ false };
    std::atomic<bool>     g_lastServerTargetIsMp{ false };
}

void bf3::NoteServerLoadTarget(const char* levelName)
{
    if (!levelName) return;
    std::string low(levelName);
    for (char& c : low) c = char(std::tolower(uint8_t(c)));
    g_lastServerTargetIsFrontend.store(low.find("frontend") != std::string::npos, std::memory_order_release);
    g_lastServerTargetIsMp.store(low.find("levels/mp_") != std::string::npos || low.find("levels/coop_") != std::string::npos,
                                 std::memory_order_release);
}

namespace { std::atomic<bool> g_mpServerLevelReady{ false }; }

void bf3::NoteServerLoadDone()
{
    if (g_lastServerTargetIsMp.load(std::memory_order_acquire))
        g_mpServerLevelReady.store(true, std::memory_order_release);
}

namespace { std::atomic<uint64_t> g_mpClientLoadDoneFrame{ 0 }; }

void bf3::NoteClientLoadDone()
{
    g_lastClientLoadDoneFrame.store(gpu::FrameCount(), std::memory_order_release);
    if (g_lastServerTargetIsMp.load(std::memory_order_acquire) ||
        mp::Current().onlineRole == mp::OnlineRole::Client)
        g_mpClientLoadDoneFrame.store(gpu::FrameCount(), std::memory_order_release);
}

bool bf3::MultiplayerLevelLoaded()
{
    if (mp::Current().onlineRole == mp::OnlineRole::Client)
        return g_mpClientLoadDoneFrame.load() != 0;
    return g_lastServerTargetIsMp.load(std::memory_order_acquire) && g_mpClientLoadDoneFrame.load() != 0;
}

extern "C" void bf3_touch_set_button(uint16_t xinputMask, int down);
extern "C" void bf3_touch_set_axis(int axisIndex, int16_t value);
extern "C" void bf3_touch_set_trigger(int triggerIndex, uint8_t value);



namespace
{
    // Offline MP start sequence on top of the normal boot:
    //   front end loaded -> START pressed once (the "press start" sign-in screen)
    //   -> main menu settles -> ServerLevelLoadMessage(MP level, GameMode=...).
    enum class MpPhase { WaitFrontend, HoldStart, WaitMenu, Fired };
    MpPhase  g_mpPhase = MpPhase::WaitFrontend;   // main guest thread only
    uint64_t g_mpPhaseFrame = 0;
    constexpr uint16_t kXInputStart = 0x0010;

    uint64_t EnvFrames(const char* name, uint64_t fallback)
    {
        const char* v = std::getenv(name);
        return (v && *v) ? std::strtoull(v, nullptr, 10) : fallback;
    }
}

namespace
{
    // diagnostics: BF3_MP_TEST_PRESS="<frame>:<xinput mask>[,...]" presses a pad button for 6 frames
    // at absolute frame numbers (Linux test runs drive menus with it).
    void RunTestPresses(uint64_t now)
    {
        static std::vector<std::pair<uint64_t, uint16_t>> s_list = [] {
            std::vector<std::pair<uint64_t, uint16_t>> v;
            if (const char* e = std::getenv("BF3_MP_TEST_PRESS"))
                for (const char* p = e; *p;)
                {
                    char* end = nullptr;
                    const uint64_t f = std::strtoull(p, &end, 10);
                    if (!end || *end != ':') break;
                    const uint16_t m = uint16_t(std::strtoul(end + 1, &end, 0));
                    v.emplace_back(f, m);
                    p = (*end == ',') ? end + 1 : end;
                }
            return v;
        }();
        // BF3_MP_TEST_STICK="<from>:<to>": left stick forward + right trigger between two frames
        static const std::pair<uint64_t, uint64_t> s_stick = [] {
            std::pair<uint64_t, uint64_t> r{ 0, 0 };
            if (const char* e = std::getenv("BF3_MP_TEST_STICK")) { char* end = nullptr; r.first = std::strtoull(e, &end, 10); if (end && *end == ':') r.second = std::strtoull(end + 1, nullptr, 10); }
            return r;
        }();
        if (s_stick.second)
        {
            const bool on = now >= s_stick.first && now < s_stick.second;
            static const int s_stickY = [] { const char* v = std::getenv("BF3_MP_TEST_STICK_Y"); return v ? std::atoi(v) : 32767; }();
            bf3_touch_set_axis(1, on ? int16_t(s_stickY) : 0);
            static const int s_rx = [] { const char* v = std::getenv("BF3_MP_TEST_STICK_RX"); return v ? std::atoi(v) : 20000; }();
            static const int s_ry = [] { const char* v = std::getenv("BF3_MP_TEST_STICK_RY"); return v ? std::atoi(v) : 0; }();
            bf3_touch_set_axis(2, on ? int16_t(s_rx) : 0);   // also turn (right stick X): orientation changes even when blocked
            bf3_touch_set_axis(3, on ? int16_t(s_ry) : 0);
            bf3_touch_set_trigger(1, on ? 255 : 0);
        }
        static uint16_t s_held = 0;
        static uint64_t s_heldAt = 0;
        if (s_held && now >= s_heldAt + 6) { bf3_touch_set_button(s_held, 0); s_held = 0; }
        for (auto& [f, m] : s_list)
            if (m && !s_held && now >= f)
            {
                bf3_touch_set_button(m, 1); s_held = m; s_heldAt = now;
                std::fprintf(stderr, "[mp] test press %04X at frame %llu\n", m, (unsigned long long)now);
                m = 0;
                break;
            }
    }
}

namespace
{
    // Offline multiplayer: the retail spawn screen (Scaleform) waits for EA persistence data and
    // never becomes usable offline. Run the client's own deploy routine instead -- the code the
    // spawn screen's "Deploy" button ends in: sub_837E0C90(any, kitIndex, 0) selects the team
    // (Client.Team) if needed, sends NetworkPlayerSelectedUnlockAssetsMessage with the team's kit
    // and NetworkSpawnOnSelectedMessage to the in-process server. Its `this` is unused (the client
    // context comes from the global at 0x840B65D0). The server refuses the very first
    // customization by design (ServerPlayer comp+106), so it is retried until a soldier exists.
    constexpr uint32_t kClientContextPtr = 0x840B65D0u;
    std::atomic<bool> g_localSoldierSpawned{ false };
    uint64_t g_deployNextFrame = 0;
    int      g_deployAttempts = 0;

    uint32_t LocalClientPlayer(PPCContext& ctx, uint8_t* base)
    {
        PPCContext c = ctx;
        c.r1.u32 = (ctx.r1.u32 - 256) & ~0xFu;
        *GuestPtr<be32>(c.r1.u32) = ctx.r1.u32;
        sub_836DD130(c, base);
        return c.r3.u32;
    }

    void MaybeDeployLocalPlayer(PPCContext& ctx, uint8_t* base)
    {
        if (!bf3::MultiplayerLevelLoaded()) return;
        const uint64_t now = gpu::FrameCount();
        const uint64_t loaded = g_mpClientLoadDoneFrame.load(std::memory_order_acquire);
        if (now < loaded + 150 || now < g_deployNextFrame || g_deployAttempts >= 4) return;
        const uint32_t clientContext = *GuestPtr<be32>(kClientContextPtr);
        if (!IsValidGuestPtr(clientContext, 64)) return;
        const uint32_t player = LocalClientPlayer(ctx, base);
        if (g_localSoldierSpawned.load(std::memory_order_acquire)) return;
        g_deployAttempts++;
        g_deployNextFrame = now + 150;
        // Retail MP servers take the team from Blaze matchmaking and ignore NetworkSelectTeamMessage;
        // assign it here with ServerPlayer::setTeam (sub_833CACD0: player, team; old team at +804).
        const uint32_t serverPlayer = g_localServerPlayer.load(std::memory_order_acquire);
        if (IsValidGuestPtr(serverPlayer, 1024) && uint32_t(*GuestPtr<be32>(serverPlayer + 804)) == 0u)
        {
            PPCContext t = ctx;
            t.r1.u32 = (ctx.r1.u32 - 512) & ~0xFu;
            *GuestPtr<be32>(t.r1.u32) = ctx.r1.u32;
            t.r3.u64 = serverPlayer;
            t.r4.u64 = 1;   // team 1 (US); bots fill both teams
            sub_833CACD0(t, base);
            std::fprintf(stderr, "[mp] server player %08X -> team %u\n", serverPlayer, uint32_t(*GuestPtr<be32>(serverPlayer + 804)));
        }
        // The player deploys from the (now working) spawn screen like in the retail game. Calling the
        // client deploy routine directly makes the client restart as an online MP client (EA Online
        // connection lost) -- kept only as an opt-in experiment (BF3_MP_AUTODEPLOY=1).
        static const bool s_autoDeploy = std::getenv("BF3_MP_AUTODEPLOY") != nullptr;
        if (!s_autoDeploy) { g_deployAttempts = 99; return; }
        static const int s_kit = [] { const char* k = std::getenv("BF3_MP_KIT"); return k ? std::atoi(k) : 0; }();
        PPCContext c = ctx;
        c.r1.u32 = (ctx.r1.u32 - 512) & ~0xFu;
        *GuestPtr<be32>(c.r1.u32) = ctx.r1.u32;
        c.r3.u64 = clientContext;
        c.r4.u64 = uint32_t(s_kit);
        c.r5.u64 = 0;
        sub_837E0C90(c, base);
        std::fprintf(stderr, "[mp] deploy attempt %d: kit=%d player=%08X team=%u -> %u (frame=%llu)\n",
                     g_deployAttempts, s_kit, player,
                     IsValidGuestPtr(player, 1024) ? uint32_t(*GuestPtr<be32>(player + 804)) : 0u,
                     c.r3.u32, (unsigned long long)now);
        std::fflush(stderr);
    }
}

#if !defined(__APPLE__)
void bf3::PumpTestPresses()
{
    if (std::getenv("BF3_MP_TEST_PRESS")) RunTestPresses(gpu::FrameCount());
}

// On Linux, if a heavy map runs < 30 FPS on integrated GPU, GameTime::sleep (sub_83838CF0) skips
// KeDelayExecutionThread. Hook the weak symbol so MaybeStartMultiplayer still runs at the exact
// same safe point at the end of the main loop (once-per-frame guard in bots::Tick avoids double tick).
PPC_FUNC(sub_83838CF0)
{
    __imp__sub_83838CF0(ctx, base);
    if (mp::Active()) bf3::MaybeStartMultiplayer(ctx, base);
}
#endif

void bf3::MaybeStartMultiplayer(PPCContext& ctx, uint8_t* base)
{
#if !defined(__APPLE__)
    static const bool s_testPresses = std::getenv("BF3_MP_TEST_PRESS") != nullptr;
    if (s_testPresses && !mp::Active()) RunTestPresses(gpu::FrameCount()); // diagnostics outside MP too
#endif
    if (!mp::Active() || mp::DirectBoot()) return;
    RunTestPresses(gpu::FrameCount());
#if defined(BF3_IMPORT_TRACE)
    if (std::getenv("BF3_TRACE_IMPORTS"))
    {
        static uint64_t s_lastT = 0;
        const uint64_t f = gpu::FrameCount();
        if (f >= s_lastT + 150) { s_lastT = f; char t[32]; std::snprintf(t, sizeof(t), "f%llu", (unsigned long long)f); bf3trace::Dump(t); }
    }
#endif
    if (std::getenv("BF3_DUMP_CLIENT"))
    {
        static uint64_t s_last = 0;
        const uint64_t f = gpu::FrameCount();
        if (f >= s_last + 150) { s_last = f; char t[32]; std::snprintf(t, sizeof(t), "f%llu", (unsigned long long)f); DumpClientState(t); }
    }
    if (mp::Current().onlineRole == mp::OnlineRole::Client && bf3_p2p_state() == 4)
        mp::g_mainMenuRequested.store(true, std::memory_order_release);
    if (mp::g_mainMenuRequested.exchange(false, std::memory_order_acq_rel))
    {
        g_mpPhase = MpPhase::Fired; // never re-enter the MP level automatically
        g_mpLeftMatch.store(true, std::memory_order_release);
        mp::bots::Reset();
        PostLevelLoad(ctx, base, "Levels/Frontend/Frontend", nullptr, nullptr);
        return;
    }
    g_mpServerLevelReady.store(false, std::memory_order_relaxed);
    if (g_mpPhase == MpPhase::Fired)
    {
        MaybeDeployLocalPlayer(ctx, base);
        if (mp::Current().onlineRole != mp::OnlineRole::Client &&
            !g_mpLeftMatch.load(std::memory_order_acquire) && bf3::MultiplayerLevelLoaded())
            TickBotsWithServerContext(ctx, base);
        return;
    }
    if (mp::Current().onlineRole == mp::OnlineRole::Client)
    {
        // Online client connects directly to Client.ServerIp (10.0.0.2:25200) over the P2P tunnel;
        // do not start a local server or post ServerLevelLoadMessage.
        g_mpPhase = MpPhase::Fired;
        return;
    }
    static const uint64_t s_startDelay = EnvFrames("BF3_MP_START_DELAY", 600); // frames after front-end load
    static const uint64_t s_fireDelay  = EnvFrames("BF3_MP_FIRE_DELAY", 240);  // frames after START
    const uint64_t now = gpu::FrameCount();
    switch (g_mpPhase)
    {
    case MpPhase::WaitFrontend:
    {
        const uint64_t done = g_lastClientLoadDoneFrame.load(std::memory_order_acquire);
        if (!done || !g_lastServerTargetIsFrontend.load(std::memory_order_acquire)) return;
        if (now < done + s_startDelay) return;
        bf3_touch_set_button(kXInputStart, 1);
        g_mpPhase = MpPhase::HoldStart; g_mpPhaseFrame = now;
        std::fprintf(stderr, "[mp] front end ready: pressing START (frame=%llu)\n", (unsigned long long)now);
        return;
    }
    case MpPhase::HoldStart:
        if (now < g_mpPhaseFrame + 6) return;
        bf3_touch_set_button(kXInputStart, 0);
        g_mpPhase = MpPhase::WaitMenu; g_mpPhaseFrame = now;
        return;
    case MpPhase::WaitMenu:
    {
        if (now < g_mpPhaseFrame + s_fireDelay) return;
        g_mpPhase = MpPhase::Fired;
        const mp::Session& s = mp::Current();
        const std::string target = "Levels/" + s.level + "/" + s.level;
        const bool coop = s.level.rfind("COOP_", 0) == 0;   // co-op maps carry no GameMode layer
        PostLevelLoad(ctx, base, target.c_str(), coop ? nullptr : "GameMode", coop ? nullptr : mp::LayerName(s.mode));
        return;
    }
    default: return;
    }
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
    if (IsValidGuestPtr(srv, 160)) DumpLevelSetup(srv + 28, "test-transition");
    PostLevelLoad(ctx, base, target, std::getenv("BF3_TEST_TRANSITION_CRITERION"), std::getenv("BF3_TEST_TRANSITION_VALUE"));
}
#endif
