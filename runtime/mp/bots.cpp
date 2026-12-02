// C++20, runtime/mp/bots.cpp, Linux x86_64 & iOS ARM64
// Offline multiplayer bots. Engine entry points (BF.Main.xex, reversed for this port; how each was
// found is in MULTIPLAYER.md):
//   *(*(0x840C2C64)+48)              ServerPlayerManager
//   sub_833D9618(mgr, 0, &name, -1, 0) ServerPlayerManager::createPlayer (id -1 = next free)
//   sub_833CACD0(player, team)       ServerPlayer::setTeam (team id at player+804)
//   sub_833CA928(player)             ServerPlayer::enterLevel (needs +1132/+1133 set, +1134 clear)
//   sub_833DBCA0 / sub_833DBB28      apply NetworkPlayerSelectedUnlockAssets / ...Weapon message
//   *(0x840166E8)                    offset of the player's spawn/customization component
//   sub_83787070(comp, custom)       store soldier customization (handle at comp+20; 1st call refused)
//   sub_833CAD30(player, blueprint)  soldier blueprint (ref-counted pointer at player+1104, "MpSoldier")
//   sub_837886B8(comp)               spawn at the selected spawn point
//   sub_833E1990(controllable, idx)  apply the input frame at player+940 to the controlled entity
//   player+944 soldier, player+980 controllable; soldier+0x230 position, soldier+0x1C8 yaw (radians)
#include "bots.h"
#include "bot_brain.h"
#include "lua_host.h"
#include "match.h"
#include "mp_mode.h"

#include <ppc_recomp_shared.h>
#include "../guest.h"
#include "../guest_memory.h"
#include "../kernel/kernel.h"
#include "../gpu/gpu.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" float bf3_perf_fps();
extern "C" void bf3_touch_set_trigger(int triggerIndex, uint8_t value);
extern "C" void bf3_touch_set_button(uint16_t xinputMask, int down);

namespace mp::bots
{
    namespace
    {
        constexpr uint32_t kServerContextPtr   = 0x840C2C64u;
        constexpr uint32_t kComponentOffsetPtr = 0x840166E8u;
        constexpr uint32_t kOffTeam = 804, kOffSoldier = 944, kOffControllable = 980, kOffInput = 940;
        constexpr uint32_t kOffSpawnPoint = 1104, kOffCustomHandle = 20;
        constexpr uint32_t kOffSoldierPos = 0x230, kOffSoldierYaw = 0x1C8;
        constexpr uint64_t kRespawnFrames = 30 * 6;   // 6 s at 30 Hz

        // A real server input frame (EntryInputState) copied from the human player; each bot sends a
        // clone. float levels[EntryInputAction] at +0x10, frame delta time at +0x1E4.
        // +0x1EC authoritative aiming yaw (soldier yaw = -value, radians in [0, 2pi)), +0x1F0 pitch.
        constexpr uint32_t kInputSize = 0x200, kOffLevels = 0x10, kOffInputDt = 0x1E4, kOffAimYaw = 0x1EC, kOffAimPitch = 0x1F0;

        struct Bot
        {
            uint32_t player = 0, nameMem = 0, input = 0, lastSoldier = 0;
            int      team = 0;
            bool     everSpawned = false, hasUnlocks = false, hasWeapon = false;
            bool     claimed = false;   // Lua mode: handed to the scripts by PlayerManager:CreatePlayer
            bool     spawnPending = false;   // Lua mode: asked to spawn while the engine could not yet
            bool     pendingHasPos = false;
            float    pendingPos[3] = {};
            float    pendingYaw = 0.0f;
            uint64_t respawnAt = 0;
        };

        std::vector<Bot> g_bots;
        std::vector<brain::Actor> g_world;
        std::array<uint8_t, kInputSize> g_inputTemplate{};
        bool  g_haveTemplate = false, g_created = false, g_failed = false;
        float g_lastTickUs = 0.0f;
        uint64_t g_traceSaveAt = 0, g_statsAt = 0;
        double g_tickUsSum = 0; uint32_t g_tickCount = 0;

        constexpr std::array<const char*, 16> kNames = {
            "Vasquez", "Okafor", "Lindqvist", "Moreau", "Kowalski", "Tanaka", "Ibarra", "Novak",
            "Haddad", "Brennan", "Sokolov", "Achebe", "Ferreira", "Dubois", "Kaplan", "Mendez" };

        bool Valid(uint32_t va, uint32_t bytes = 4) { return va >= 0x10000u && uint64_t(va) + bytes <= 0x100000000ull; }
        float F(uint32_t va) { const uint32_t w = *GuestPtr<be32>(va); float f; std::memcpy(&f, &w, 4); return f; }
        void PutF(uint32_t va, float f) { uint32_t w; std::memcpy(&w, &f, 4); *GuestPtr<be32>(va) = w; }

        // A fresh guest stack frame below the caller's, so engine calls never clobber it.
        PPCContext Frame(PPCContext& ctx, uint32_t bytes = 512)
        {
            PPCContext c = ctx;
            c.r1.u32 = (ctx.r1.u32 - bytes) & ~0xFu;
            *GuestPtr<be32>(c.r1.u32) = ctx.r1.u32;
            return c;
        }

        uint32_t ComponentOf(uint32_t player) { return player + uint32_t(*GuestPtr<be32>(kComponentOffsetPtr)); }
        int TeamOf(uint32_t player) { return Valid(player, kOffTeam + 4) ? int(uint32_t(*GuestPtr<be32>(player + kOffTeam))) : 0; }

        void SetTeam(PPCContext& ctx, uint8_t* base, uint32_t player, int team)
        {
            PPCContext c = Frame(ctx);
            c.r3.u64 = player; c.r4.u64 = uint32_t(team);
            sub_833CACD0(c, base);
        }

        std::string TracePath()
        {
            const mp::Session& s = mp::Current();
            if (s.dataRoot.empty()) return {};
            std::error_code ec;
            const std::filesystem::path dir = s.dataRoot / "navs";
            std::filesystem::create_directories(dir, ec);
            return (dir / (s.level + ".nav")).string();
        }

        bool CreateAll(PPCContext& ctx, uint8_t* base, uint32_t human)
        {
            const uint32_t server = *GuestPtr<be32>(kServerContextPtr);
            if (!Valid(server, 64)) return false;
            const uint32_t manager = *GuestPtr<be32>(server + 48);
            if (!Valid(manager, 192)) return false;
            const int wanted = mp::Current().bots;
            int teamCount[3] = { 0, 0, 0 };
            const int humanTeam = TeamOf(human);
            if (humanTeam == 1 || humanTeam == 2) teamCount[humanTeam]++;
            for (int i = 0; i < wanted; ++i)
            {
                Bot b;
                b.nameMem = kernel::AllocateGuest(48, 16);
                if (!b.nameMem) break;
                std::snprintf(reinterpret_cast<char*>(base + b.nameMem + 8), 32, "%s", kNames[size_t(i) % kNames.size()]);
                *GuestPtr<be32>(b.nameMem) = b.nameMem + 8;          // String: pointer to its characters
                PPCContext c = Frame(ctx);
                c.r3.u64 = manager; c.r4.u64 = 0; c.r5.u64 = b.nameMem; c.r6.u64 = 0xFFFFFFFFu; c.r7.u64 = 0;
                sub_833D9618(c, base);
                b.player = c.r3.u32;
                if (!Valid(b.player, 1200))
                {
                    std::fprintf(stderr, "[bots] createPlayer failed for bot %d (server full?)\n", i);
                    kernel::FreeGuest(b.nameMem);
                    break;
                }
                b.team = teamCount[1] <= teamCount[2] ? 1 : 2;
                teamCount[b.team]++;
                SetTeam(ctx, base, b.player, b.team);
                // enterLevel: a connected player gets here when its client reports the level loaded
                // (+1132) and ready (+1133); it broadcasts ServerPlayerEnteredLevelMessage (pre-round count).
                *GuestPtr<uint8_t>(b.player + 1132) = 1;
                *GuestPtr<uint8_t>(b.player + 1133) = 1;
                *GuestPtr<uint8_t>(b.player + 1134) = 0;
                PPCContext e = Frame(ctx);
                e.r3.u64 = b.player;
                sub_833CA928(e, base);
                g_bots.push_back(b);
            }
            std::fprintf(stderr, "[bots] created %zu/%d bots (US %d, RU %d incl. player)\n",
                         g_bots.size(), wanted, teamCount[1], teamCount[2]);
            brain::Configure(mp::Current().difficulty);
            if (brain::LoadTraces(TracePath()))
                std::fprintf(stderr, "[bots] navigation traces loaded: %zu waypoints\n", brain::TraceNodeCount());
            // Optional waypoint paths supplied by the user: <data>/funbots/<level>_<layer>.map (the
            // layout of the fun-bots mod's map files). Not shipped; read only if the user placed it.
            {
                const mp::Session& s = mp::Current();
                const char* layers[] = { mp::LayerName(s.mode), "TeamDeathMatch0", "ConquestSmall0", "ConquestLarge0",
                                         "SquadDeathMatch0", "RushLarge0" };
                std::vector<std::filesystem::path> dirs;
                if (const char* d = std::getenv("BF3_MP_PATHS_DIR"); d && *d) dirs.emplace_back(d);   // iOS: Documents/funbots
                dirs.push_back(s.dataRoot / "funbots");
                bool done = false;
                for (const std::filesystem::path& dir : dirs)
                    for (const char* layer : layers)
                    {
                        if (done) break;
                        const std::filesystem::path file = dir / (s.level + "_" + layer + ".map");
                        std::error_code ec;
                        if (!std::filesystem::exists(file, ec)) continue;
                        const size_t added = brain::ImportWaypointPaths(file.string());
                        std::fprintf(stderr, "[bots] waypoint paths imported from %s: %zu points\n", file.string().c_str(), added);
                        done = added > 0;
                    }
                brain::SetObjectivePlay(s.mode == mp::GameMode::Conquest && brain::ObjectiveCount() > 0);
            }
            std::fflush(stderr);
            return !g_bots.empty();
        }

        // One pass over the used guest heaps, once per level (first bot spawn):
        //  - the other team's spawn target. The human's (component+20) is the US headquarters spawn
        //    entity; the level holds one per team plus others (flags in Conquest), each twice (server and
        //    client copies). Server copies share the human target's owner word (+0x10); the two
        //    headquarters' data objects (+0x14) are neighbours in the level data, so the RU one is the
        //    server-side instance whose data is the closest to the human's.
        //  - the mode's ticket counters (vtable 0x82E6CBA4, float tickets at +4; Conquest/Rush), read by
        //    the match rules so the end of match follows the engine's own HUD.
        constexpr uint32_t kTicketCounterVtable = 0x82E6CBA4u;
        uint32_t g_otherSpawn = 0;
        std::vector<std::pair<uint32_t, uint32_t>> g_spawnCandidates;   // (data gap, target), nearest first
        size_t g_spawnCandidate = 0;
        int g_ruDeathsOnCandidate = 0, g_ruKillsOnCandidate = 0;
        bool g_levelScanned = false;
        std::vector<uint32_t> g_ticketCounters;
        // The scan is spread over frames (a few MB per tick) so it never shows as a hitch.
        struct LevelScan
        {
            bool started = false;
            uint32_t humanTarget = 0, type = 0, ticketType = 0, owner = 0, humanData = 0, bestGap = ~0u;
            uint32_t ranges[3][2] = {}; int rangeCount = 0, range = 0; size_t word = 0;
            double ms = 0;
        } g_scan;
        constexpr size_t kScanWordsPerTick = (6u << 20) / 4;   // 6 MB of guest memory per tick

        void ScanLevel(uint8_t* base, uint32_t humanTarget)
        {
            if (g_levelScanned) return;
            LevelScan& sc = g_scan;
            if (!sc.started)
            {
                if (!Valid(humanTarget, 0x100)) return;
                sc = LevelScan{};
                sc.started = true;
                sc.humanTarget = humanTarget;
                sc.type = __builtin_bswap32(uint32_t(*GuestPtr<be32>(humanTarget)));
                sc.ticketType = __builtin_bswap32(kTicketCounterVtable);
                sc.owner = *GuestPtr<be32>(humanTarget + 0x10);
                sc.humanData = *GuestPtr<be32>(humanTarget + 0x14);
                sc.rangeCount = kernel::UsedGuestRanges(sc.ranges, 3);
            }
            const auto t0 = std::chrono::steady_clock::now();
            size_t budget = kScanWordsPerTick;
            while (budget && sc.range < sc.rangeCount)
            {
                const uint32_t start = sc.ranges[sc.range][0];
                const uint32_t* p = reinterpret_cast<const uint32_t*>(base + start);
                const size_t words = (size_t(sc.ranges[sc.range][1]) - start) / 4;
                const size_t end = std::min(words > 8 ? words - 8 : 0, sc.word + budget);
                budget -= end - sc.word;
                for (size_t k = sc.word; k < end; ++k)
                {
                    const uint32_t w = p[k];
                    if (w != sc.type && w != sc.ticketType) continue;
                    const uint32_t v = start + uint32_t(k * 4);
                    if (w == sc.ticketType)
                    {
                        const float t = F(v + 4);
                        if (t > 0.f && t < 100000.f && g_ticketCounters.size() < 4) g_ticketCounters.push_back(v);
                        continue;
                    }
                    if (v == sc.humanTarget || uint32_t(*GuestPtr<be32>(v + 0x10)) != sc.owner) continue;
                    const uint32_t data = *GuestPtr<be32>(v + 0x14);
                    if (data == sc.humanData || !Valid(data, 16)) continue;
                    const uint32_t gap = data > sc.humanData ? data - sc.humanData : sc.humanData - data;
                    if (gap < sc.bestGap) { sc.bestGap = gap; g_otherSpawn = v; }
                    if (g_spawnCandidates.size() < 32) g_spawnCandidates.push_back({ gap, v });
                }
                sc.word = end;
                if (end >= (words > 8 ? words - 8 : 0)) { ++sc.range; sc.word = 0; }
            }
            sc.ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (sc.range < sc.rangeCount) return;
            g_levelScanned = true;
            std::sort(g_spawnCandidates.begin(), g_spawnCandidates.end());
            g_spawnCandidate = 0;
            std::fprintf(stderr, "[bots] level scan %.0f ms (spread over frames): other team spawn target %08X (data gap %X), %zu ticket counters\n",
                         sc.ms, g_otherSpawn, sc.bestGap, g_ticketCounters.size());
        }

        uint32_t HumanSpawnTarget(uint32_t human)
        {
            if (!Valid(human, 1200)) return 0;
            const uint32_t handle = *GuestPtr<be32>(ComponentOf(human) + kOffCustomHandle);
            if (!Valid(handle, 4)) return 0;
            const uint32_t inner = *GuestPtr<be32>(handle);
            return Valid(inner, 8) ? inner - 4 : 0u;
        }

        // Frame-rate governor: the session asks for N bots, but only `g_activeCap` of them come back
        // after dying. Sustained frame drops (below 28.5 FPS for 10 s) lower the cap by 2; a long
        // healthy stretch (29.7+ FPS for 30 s) raises it by 1. Bots alternate teams (RU, US, RU...),
        // so trimming the highest indices keeps the teams balanced.
        size_t g_activeCap = 0;
        uint64_t g_govLowSince = 0, g_govGoodSince = 0, g_govStartAt = 0;
        void Govern(uint64_t now)
        {
            if (g_govStartAt == 0 || now < g_govStartAt || now % 30 != 0) return;
            float fps = bf3_perf_fps();
#if !defined(__APPLE__)
            static const float s_fakeFps = [] { const char* v = std::getenv("BF3_BOTS_FAKE_FPS"); return v ? float(std::atof(v)) : 0.f; }();
            if (s_fakeFps > 0.f) fps = s_fakeFps;   // diagnostics: exercise the governor
#endif
            if (fps <= 1.f) return;
            const size_t floorCap = std::min<size_t>(4, g_bots.size());
            if (fps < 28.5f)
            {
                g_govGoodSince = 0;
                if (!g_govLowSince) g_govLowSince = now;
                if (now >= g_govLowSince + 300 && g_activeCap > floorCap)
                {
                    g_activeCap = std::max(floorCap, g_activeCap >= 2 ? g_activeCap - 2 : 0);
                    g_govLowSince = 0;
                    std::fprintf(stderr, "[bots] %.1f FPS: active bots lowered to %zu\n", double(fps), g_activeCap);
                }
            }
            else
            {
                g_govLowSince = 0;
                if (fps >= 29.7f) { if (!g_govGoodSince) g_govGoodSince = now; }
                else g_govGoodSince = 0;
                if (g_govGoodSince && now >= g_govGoodSince + 900 && g_activeCap < g_bots.size())
                {
                    ++g_activeCap;
                    g_govGoodSince = 0;
                    std::fprintf(stderr, "[bots] %.1f FPS: active bots raised to %zu\n", double(fps), g_activeCap);
                }
            }
        }

        // Gives a bot the customization the human player deployed with and spawns it either at
        // `customPos` (the exact distributed LinearTransform chosen by fun-bots' BotSpawner) or at
        // the team's default spawn entity.
        bool Spawn(PPCContext& ctx, uint8_t* base, Bot& b, uint32_t human,
                   const float* customPos = nullptr, float customYaw = 0.0f)
        {
            const uint32_t handle = *GuestPtr<be32>(ComponentOf(human) + kOffCustomHandle);
            if (!Valid(handle, 4)) return false;
            const uint32_t inner = *GuestPtr<be32>(handle);
            if (!Valid(inner, 8)) return false;
            const uint32_t comp = ComponentOf(b.player);
            uint32_t target = inner - 4;
            if (b.team != TeamOf(human))
            {
                if (!g_levelScanned) return false;   // the other team's spawn is still being looked for
                if (g_otherSpawn) target = g_otherSpawn;
            }
            for (int k = 0; k < 2; ++k)   // the first store is refused by design (comp+106)
            {
                PPCContext c = Frame(ctx);
                c.r3.u64 = comp; c.r4.u64 = target;
                sub_83787070(c, base);
                if (c.r3.u8) break;
            }
            {
                PPCContext c = Frame(ctx);
                const uint32_t humanSpawn = *GuestPtr<be32>(human + kOffSpawnPoint);
                uint32_t point = humanSpawn;
                c.r3.u64 = b.player; c.r4.u64 = point;
                sub_833CAD30(c, base);
            }
            if (customPos)
            {
                // Exact Frostbite 2 SpawnAtTransform sequence (sub_83781A80 @ loc_83781E10):
                // creates the ServerSoldierEntity directly at fun-bots' chosen LinearTransform!
                const uint32_t blueprint = *GuestPtr<be32>(b.player + kOffSpawnPoint);
                if (Valid(blueprint, 16))
                {
                    PPCContext c = Frame(ctx, 1024);
                    const uint32_t tr = (c.r1.u32 + 256) & ~0xFu;
                    const float sy = std::sin(customYaw), cy = std::cos(customYaw);
                    // LinearTransform: right, up, forward, trans (64 bytes, 16-byte aligned)
                    PutF(tr + 0,  cy);  PutF(tr + 4,  0.f); PutF(tr + 8,  -sy); PutF(tr + 12, 0.f);
                    PutF(tr + 16, 0.f); PutF(tr + 20, 1.f); PutF(tr + 24, 0.f); PutF(tr + 28, 0.f);
                    PutF(tr + 32, sy);  PutF(tr + 36, 0.f); PutF(tr + 40, cy);  PutF(tr + 44, 0.f);
                    PutF(tr + 48, customPos[0]); PutF(tr + 52, customPos[1] + 0.15f);
                    PutF(tr + 56, customPos[2]); PutF(tr + 60, 1.0f);

                    c.r3.u64 = comp; c.r4.u64 = blueprint; c.r5.u64 = b.player; c.r6.u64 = tr;
                    sub_83780440(c, base);
                    const uint32_t soldier = c.r3.u32;
                    if (Valid(soldier, 0x300))
                    {
                        const uint32_t vt = *GuestPtr<be32>(soldier);
                        const uint32_t initFn = Valid(vt, 104) ? uint32_t(*GuestPtr<be32>(vt + 100)) : 0u;
                        if (initFn)
                        {
                            if (PPCFunc* fn = PPC_LOOKUP_FUNC(base, initFn))
                            {
                                PPCContext i = Frame(ctx);
                                i.r3.u64 = soldier; i.r4.u64 = 0; i.r5.u64 = 0; i.r6.u64 = 1;
                                fn(i, base);
                            }
                        }
                        { PPCContext a = Frame(ctx); a.r3.u64 = b.player; a.r4.u64 = soldier; sub_833D77E8(a, base); }
                        { PPCContext e = Frame(ctx); e.r3.u64 = b.player; e.r4.u64 = soldier; e.r5.u64 = 0; sub_833DAFB0(e, base); }
                        { PPCContext f = Frame(ctx); f.r3.u64 = soldier; sub_833CA228(f, base); }
                        static const bool s_diag = std::getenv("BF3_BOT_DIAG") != nullptr;
                        if (s_diag)
                        {
                            const float ax = F(soldier + kOffSoldierPos), ay = F(soldier + kOffSoldierPos + 4), az = F(soldier + kOffSoldierPos + 8);
                            std::fprintf(stderr, "[botspawn] %s (T%d) req=(%.1f,%.1f,%.1f) actual=(%.1f,%.1f,%.1f)\n",
                                         reinterpret_cast<const char*>(base + b.nameMem + 8), b.team,
                                         double(customPos[0]), double(customPos[1]), double(customPos[2]),
                                         double(ax), double(ay), double(az));
                        }
                        return Valid(uint32_t(*GuestPtr<be32>(b.player + kOffSoldier)), 4);
                    }
                }
            }
            PPCContext c = Frame(ctx);
            c.r3.u64 = comp;
            sub_837886B8(c, base);
            return Valid(uint32_t(*GuestPtr<be32>(b.player + kOffSoldier)), 4);
        }

        // Applies this frame's input levels the way the server applies a client's move: the bot's
        // input frame is attached at player+940 for the duration of sub_833E1990(controllable, entry).
        void ApplyInput(PPCContext& ctx, uint8_t* base, Bot& b, const float* levels, float aimYaw, float aimPitch)
        {
            if (!g_haveTemplate) return;
            if (!b.input)
            {
                b.input = kernel::AllocateGuest(kInputSize, 16);
                if (!b.input) return;
                std::memcpy(base + b.input, g_inputTemplate.data(), kInputSize);
            }
            for (int i = 0; i < brain::kActionCount; ++i) PutF(b.input + kOffLevels + uint32_t(i) * 4, levels[i]);
            PutF(b.input + kOffInputDt, 1.0f / 30.0f);
            float yawValue = std::fmod(-aimYaw, 6.2831853f);
            if (yawValue < 0) yawValue += 6.2831853f;
            PutF(b.input + kOffAimYaw, yawValue);
            PutF(b.input + kOffAimPitch, aimPitch);
            const uint32_t ctrl = *GuestPtr<be32>(b.player + kOffControllable);
            if (!Valid(ctrl, 0x200)) return;
            const uint32_t list = *GuestPtr<be32>(ctrl + 196), end = *GuestPtr<be32>(ctrl + 200);
            if (!Valid(list) || end < list) return;
            uint32_t idx = ~0u;
            for (uint32_t i = 0; i < (end - list) / 4 && i < 16; ++i)
            {
                const uint32_t entry = *GuestPtr<be32>(list + i * 4);
                if (Valid(entry, 84) && uint32_t(*GuestPtr<be32>(entry + 80)) == b.player) { idx = i; break; }
            }
            if (idx == ~0u) return;
            *GuestPtr<be32>(b.player + kOffInput) = b.input;
            PPCContext c = Frame(ctx);
            c.r3.u64 = ctrl; c.r4.u64 = idx;
            sub_833E1990(c, base);
            *GuestPtr<be32>(b.player + kOffInput) = 0u;
        }

        brain::Actor ActorOf(uint32_t player, bool human)
        {
            brain::Actor a;
            a.id = player; a.human = human; a.team = TeamOf(player);
            const uint32_t soldier = *GuestPtr<be32>(player + kOffSoldier);
            a.alive = Valid(soldier, 0x1300);
            if (a.alive)
            {
                a.pos = { F(soldier + kOffSoldierPos), F(soldier + kOffSoldierPos + 4), F(soldier + kOffSoldierPos + 8) };
                a.yaw = F(soldier + kOffSoldierYaw);
                a.alive = std::isfinite(a.pos.x) && std::isfinite(a.pos.z) && std::isfinite(a.yaw);
            }
            return a;
        }

        // ---- server collision raycast (found through ServerMultipleTargetPainterWeapon::performRaycasts,
        // sub_836B04E8): request built by sub_833A70C8 (+0 from, +16 to, +32 kind: 0 detailed / 1 collision,
        // +36 radius, +40 materialFlags, +44 rayCastFlags, +48 ignore list), cast by
        // sub_833AB140(*(0x840C2C68), ident, request, hits, maxHits) -> count.
        // A hit is 64 bytes: +0 position, +16 normal, +32 rigidBody, +36 material (flagsAndIndex at +8), +48 fraction.
        constexpr uint32_t kRayManagerPtr = 0x840C2C68u;
        constexpr uint32_t kRayIdent = 0x82E5E19Cu;   // "ServerMultipleTargetPainterWeapon::performRaycasts"
        constexpr uint32_t kRayFlagCheckDetail    = 0x01u;
        constexpr uint32_t kRayFlagDontCheckWater = 0x04u;
        constexpr uint32_t kRayFlagDontCheckRagdoll = 0x10u;
        constexpr uint32_t kRayFlagDontCheckCharacter = 0x20u;
        constexpr uint32_t kMatSeeThrough = 0x01000000u;
        constexpr uint32_t kMatClientDestructible = 0x02000000u;
        constexpr uint32_t kMatPenetrable = 0x08000000u;
        uint32_t g_rayFlagsOverride = 0u;
        uint64_t g_rayCount = 0; double g_rayUs = 0;

        int Raycast(PPCContext& ctx, uint8_t* base, const float from[3], const float to[3], int maxHits,
                    uint32_t materialFlags, uint32_t rayCastFlags, bool detailed, lua::EngineApi::RayHit* out)
        {
            const uint32_t mgr = *GuestPtr<be32>(kRayManagerPtr);
            if (!Valid(mgr, 2200) || maxHits <= 0) return -1;
            maxHits = std::min(maxHits, 5);
            if (g_rayFlagsOverride) rayCastFlags = g_rayFlagsOverride;
            if (rayCastFlags & kRayFlagCheckDetail) detailed = true;
            const auto t0 = std::chrono::steady_clock::now();
            PPCContext c = Frame(ctx, 1024);
            const uint32_t req = (c.r1.u32 + 256) & ~0xFu, hits = req + 128;
            {
                PPCContext k = c; k.r3.u64 = req;
                sub_833A70C8(k, base);
            }
            for (int i = 0; i < 3; ++i) { PutF(req + 4 * uint32_t(i), from[i]); PutF(req + 16 + 4 * uint32_t(i), to[i]); }
            PutF(req + 12, 0.f); PutF(req + 28, 0.f);
            *GuestPtr<be32>(req + 32) = 0u;   // kind 0: proven multi-hit collector (sub_83862FF8 + sub_833AA4C0)
            PutF(req + 36, 0.f);
            *GuestPtr<be32>(req + 40) = materialFlags;
            *GuestPtr<be32>(req + 44) = rayCastFlags;
            std::memset(base + hits, 0, 5 * 64);
            for (uint32_t h = 0; h < 5; ++h) { *GuestPtr<be32>(hits + h * 64 + 40) = 0xFFFFFFFFu; *GuestPtr<be32>(hits + h * 64 + 44) = 0xFFFFFFFFu; }
            c.r3.u64 = mgr; c.r4.u64 = kRayIdent; c.r5.u64 = req; c.r6.u64 = hits; c.r7.u64 = uint32_t(maxHits);
            sub_833AB140(c, base);
            int n = int(c.r3.s32);
            n = std::clamp(n, 0, maxHits);
            for (int h = 0; h < n; ++h)
            {
                const uint32_t r = hits + uint32_t(h) * 64;
                lua::EngineApi::RayHit& o = out[h];
                o.px = F(r); o.py = F(r + 4); o.pz = F(r + 8);
                o.nx = F(r + 16); o.ny = F(r + 20); o.nz = F(r + 24);
                o.rigidBody = *GuestPtr<be32>(r + 32);
                const uint32_t matPtr = *GuestPtr<be32>(r + 36);
                o.materialFlags = Valid(matPtr, 12) ? uint32_t(*GuestPtr<be32>(matPtr + 8)) : 0u;
                o.fraction = F(r + 48);
            }
            // nearest first (VU order)
            for (int a = 1; a < n; ++a)
                for (int b = a; b > 0 && out[b].fraction < out[b - 1].fraction; --b)
                    std::swap(out[b], out[b - 1]);
            g_rayUs += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
            ++g_rayCount;
            return n;
        }

        std::unordered_map<uint32_t, bool> g_wasAlive;   // per player, for death detection (scoring)
        uint64_t g_lastDeath[3] = {};

        // Ticket modes: feeds the engine's counters to the match rules. Which counter is whose is learnt
        // from the deaths: a counter that drops right after only one team lost a soldier is that team's
        // (address order until then; the level data lists US first).
        float g_ticketLast[4] = {};
        int g_ticketTeamOfFirst = 0;   // 0 unknown, else team of g_ticketCounters[0]
        bool g_ticketsInit = false;
        void UpdateTickets(uint64_t now)
        {
            if (!match::TicketMode() || !g_levelScanned) return;
            if (g_ticketCounters.size() != 2)   // not the two-team layout: fall back to counting kills
            {
                std::fprintf(stderr, "[bots] %zu ticket counters: kill count rules\n", g_ticketCounters.size());
                match::Begin(mp::Current().scoreLimit, false);
                return;
            }
            float v[2];
            for (int k = 0; k < 2; ++k) v[k] = F(g_ticketCounters[size_t(k)] + 4);
            if (!std::isfinite(v[0]) || !std::isfinite(v[1])) return;
            // (writing the server counters does not reach the client HUD, so they are only read)
            if (!g_ticketsInit) { g_ticketsInit = true; g_ticketLast[0] = v[0]; g_ticketLast[1] = v[1]; }
            for (int k = 0; k < 2 && !g_ticketTeamOfFirst; ++k)
            {
                if (v[k] >= g_ticketLast[k] || v[1 - k] < g_ticketLast[1 - k]) continue;
                const bool us = now < g_lastDeath[1] + 60, ru = now < g_lastDeath[2] + 60;
                if (us == ru) continue;
                const int team = us ? 1 : 2;
                g_ticketTeamOfFirst = k == 0 ? team : 3 - team;
                std::fprintf(stderr, "[bots] ticket counter %08X is %s\n", g_ticketCounters[size_t(k)], team == 1 ? "US" : "RU");
            }
            g_ticketLast[0] = v[0]; g_ticketLast[1] = v[1];
            const int first = g_ticketTeamOfFirst ? g_ticketTeamOfFirst : 1;
            const int a = int(std::ceil(v[0])), b = int(std::ceil(v[1]));
            if (first == 1) match::SetTickets(a, b); else match::SetTickets(b, a);
        }


        // ---- Lua mode: the fun-bots scripts (mp::lua) decide, this file stays the engine bridge --------------
        // Bots are created up front exactly as before (so the human's loadout messages reach all of them);
        // the scripts "create" them by claiming one from that pool.
        bool g_luaMode = false, g_luaStarted = false, g_luaFailed = false;
        PPCContext* g_ctxNow = nullptr; uint8_t* g_baseNow = nullptr; uint32_t g_humanNow = 0;
        double g_luaUsSum = 0; uint32_t g_luaTicks = 0; float g_luaUsMax = 0;
        uint32_t g_fireFrames = 0, g_moveFrames = 0, g_inputFrames = 0;   // diagnostics, reset with the stats line
        uint32_t g_auditFires = 0, g_auditClear = 0, g_auditBlocked = 0;  // BF3_MP_LOS_AUDIT=1
        uint32_t g_hTestTargetBot = 0;                                    // BF3_MP_SHOT_TEST=3/4/5
        std::mutex g_simEvLock;
        std::vector<lua::EngineApi::SimEvent> g_simEvents;
        std::unordered_map<uint32_t, uint64_t> g_lastFireEvFrame;

        void PushGunfireEvent(uint32_t shooterId)
        {
            if (!shooterId) return;
            const uint64_t now = gpu::FrameCount();
            std::lock_guard g(g_simEvLock);
            uint64_t& last = g_lastFireEvFrame[shooterId];
            if (now < last + 15) return; // throttle to 2 Hz per shooter
            last = now;
            if (g_simEvents.size() < 64) g_simEvents.push_back({ 2u, shooterId, 0u });
        }

        Bot* BotById(uint32_t id) { for (Bot& b : g_bots) if (b.player == id) return &b; return nullptr; }
        brain::Actor ActorOf(uint32_t player, bool human);

        std::string FunBotsRoot()
        {
            if (const char* d = std::getenv("BF3_FUNBOTS_DIR"); d && *d) return d;
            std::error_code ec;
            const std::filesystem::path inData = mp::Current().dataRoot / "fun-bots";
            if (std::filesystem::exists(inData / "ext" / "Server" / "__init__.lua", ec)) return inData.string();
            return "third_party/fun-bots";
        }

        bool StartLua()
        {
            const std::string root = FunBotsRoot();
            std::error_code ec;
            if (!std::filesystem::exists(std::filesystem::path(root) / "ext" / "Server" / "__init__.lua", ec))
            {
                std::fprintf(stderr, "[funbots] scripts not found in %s: falling back to the built-in bots\n", root.c_str());
                return false;
            }
            const mp::Session& sess = mp::Current();
            lua::EngineApi api;
            api.players = [](std::vector<lua::PlayerSnapshot>& out) {
                auto add = [&](uint32_t id, const char* name, bool human) {
                    const brain::Actor a = ActorOf(id, human);
                    lua::PlayerSnapshot p;
                    p.id = id; p.name = name; p.team = a.team; p.human = human; p.alive = a.alive;
                    p.x = a.pos.x; p.y = a.pos.y; p.z = a.pos.z; p.yaw = a.yaw;
                    out.push_back(std::move(p));
                };
                if (Valid(g_humanNow, 1200) && TeamOf(g_humanNow)) add(g_humanNow, "Player", true);
                for (const Bot& b : g_bots)
                    if (b.claimed) add(b.player, reinterpret_cast<const char*>(g_baseNow + b.nameMem + 8), false);
            };
            api.create_bot = [](const std::string& name, int team) -> uint32_t {
                std::fprintf(stderr, "[funbots] CreatePlayer(%s, team %d): pool %zu\n", name.c_str(), team, g_bots.size());
                for (Bot& b : g_bots)
                {
                    if (b.claimed) continue;
                    b.claimed = true;
                    if (team == 1 || team == 2)
                    {
                        if (b.team != team) SetTeam(*g_ctxNow, g_baseNow, b.player, team);
                        b.team = team;
                    }
                    std::snprintf(reinterpret_cast<char*>(g_baseNow + b.nameMem + 8), 32, "%s", name.c_str());
                    return b.player;
                }
                return 0;   // pool exhausted
            };
            api.spawn = [](uint32_t id, bool hasTr, float x, float y, float z, float yaw) {
                Bot* b = BotById(id);
                const uint32_t human = g_humanNow;
                const bool humanKit = Valid(human, 1200) && Valid(uint32_t(*GuestPtr<be32>(ComponentOf(human) + kOffCustomHandle)), 4);
                if (b && (!humanKit || !b->hasUnlocks))
                {
                    b->spawnPending = true;   // retried every tick (LuaPendingSpawns)
                    b->pendingHasPos = hasTr;
                    if (hasTr) { b->pendingPos[0] = x; b->pendingPos[1] = y; b->pendingPos[2] = z; b->pendingYaw = yaw; }
                }
                if (!b || !humanKit || !b->hasUnlocks)
                {
                    static uint32_t s_refusals = 0;
                    if (s_refusals++ % 30 == 0)
                        std::fprintf(stderr, "[funbots] spawn %08X deferred (bot %d, human kit %d, unlocks %d)\n", id, b != nullptr, humanKit, b && b->hasUnlocks);
                    return false;
                }
                const float pos[3] = { x, y, z };
                const bool ok = Spawn(*g_ctxNow, g_baseNow, *b, human, hasTr ? pos : nullptr, yaw);
                if (!b->everSpawned || !ok) std::fprintf(stderr, "[funbots] spawn %s (team %d): %s\n", reinterpret_cast<const char*>(g_baseNow + b->nameMem + 8), b->team, ok ? "ok" : "refused");
                b->everSpawned |= ok;
                return ok;
            };
            api.set_input = [](uint32_t id, const float* levels, int n, float aimYaw, float aimPitch) {
                Bot* b = BotById(id);
                if (!b) return;
                float l[brain::kActionCount] = {};
                for (int i = 0; i < n && i < brain::kActionCount; ++i) l[i] = levels[i];
#if !defined(__APPLE__)
                static const int s_shotTestMode = [] { const char* e = std::getenv("BF3_MP_SHOT_TEST"); return e ? std::atoi(e) : 0; }();
                if (s_shotTestMode == 1 || s_shotTestMode == 2)
                {
                    // Find a clear-LOS shooter/target bot pair (or human) to measure exact 1-frame tap hit registration.
                    static uint32_t s_shooterId = 0, s_targetId = 0;
                    static uint64_t s_nextShotFrame = 0, s_reloadUntil = 0;
                    static uint32_t s_shots = 0, s_mag = 0, s_shooterShots = 0;
                    static uint64_t s_settledAt = 0;
                    const uint64_t f = gpu::FrameCount();
                    const brain::Actor me = ActorOf(b->player, false);
                    auto aliveById = [&](uint32_t pid) -> brain::Actor {
                        for (const Bot& ob : g_bots) if (ob.player == pid) return ActorOf(ob.player, false);
                        return brain::Actor{};
                    };
                    if (s_shooterId && !aliveById(s_shooterId).alive) { s_shooterId = 0; s_shooterShots = 0; }
                    if (s_targetId && !aliveById(s_targetId).alive) { s_targetId = 0; }
                    if (s_shooterShots >= 90) { s_shooterId = 0; s_targetId = 0; s_shooterShots = 0; s_mag = 0; }   // rotate before reserve ammo runs dry
                    if (me.alive && (!s_shooterId || !s_targetId))
                    {
                        const uint32_t passMat = kMatSeeThrough | kMatPenetrable | kMatClientDestructible;
                        const uint32_t sightFlags = kRayFlagDontCheckWater | kRayFlagDontCheckRagdoll | kRayFlagDontCheckCharacter;
                        const float e1[3] = { me.pos.x, me.pos.y + 1.6f, me.pos.z };
                        for (const Bot& ob : g_bots)
                        {
                            if (!ob.claimed || ob.player == b->player) continue;
                            const brain::Actor o = ActorOf(ob.player, false);
                            if (!o.alive || o.team == me.team) continue;
                            const float d = std::hypot(o.pos.x - me.pos.x, o.pos.z - me.pos.z);
                            if (d < 2.0f || d > 22.0f || std::fabs(o.pos.y - me.pos.y) > 2.5f) continue;
                            const float e2[3] = { o.pos.x, o.pos.y + 1.15f, o.pos.z };
                            lua::EngineApi::RayHit hits[5];
                            const int hn = Raycast(*g_ctxNow, g_baseNow, e1, e2, 5, passMat, sightFlags, false, hits);
                            const bool clear = (hn <= 0) || (hn < 5 && (hits[hn - 1].materialFlags & passMat) != 0);
                            if (clear) { s_shooterId = b->player; s_targetId = ob.player; s_settledAt = f + 15; break; }
                        }
                    }
                    // Silence all other bots so msg_trace counts ONLY our controlled test shots!
                    l[brain::kFire] = 0.0f; l[brain::kMelee] = 0.0f; l[brain::kThrowGrenade] = 0.0f;
                    if (b->player == s_targetId)
                    {
                        std::memset(l, 0, sizeof(l));
                        if (s_shotTestMode == 2) l[brain::kStrafe] = ((f / 45) & 1) ? 0.7f : -0.7f;
                        aimPitch = 0.0f;
                    }
                    else if (b->player == s_shooterId && me.alive)
                    {
                        const brain::Actor tgt = aliveById(s_targetId);
                        if (tgt.alive)
                        {
                            std::memset(l, 0, sizeof(l));
                            const float dx = tgt.pos.x - me.pos.x;
                            const float dy = (tgt.pos.y + 1.15f) - (me.pos.y + 1.6f);
                            const float dz = tgt.pos.z - me.pos.z;
                            const float d = std::hypot(dx, dz);
                            const float yaw = std::atan2(dx, dz);
                            aimYaw = -yaw;
                            aimPitch = std::atan2(dy, std::max(0.5f, d));
                            l[11] = 1.0f;   // EIAZoom (ADS)
                            if (f < s_reloadUntil)
                            {
                                if (f + 85 > s_reloadUntil) l[brain::kReload] = 1.0f;
                            }
                            else if (f >= s_settledAt && f >= s_nextShotFrame)
                            {
                                l[brain::kFire] = 1.0f;
                                ++s_shots; ++s_mag; ++s_shooterShots;
                                s_nextShotFrame = f + 6;
                                if (s_shots <= 10 || s_shots % 25 == 0)
                                    std::fprintf(stderr, "[shottest] f%llu shot #%u dist=%.1f m (mode=%d)\n",
                                                 (unsigned long long)f, s_shots, double(d), s_shotTestMode);
                                if (s_mag >= 25) { s_mag = 0; s_reloadUntil = f + 90; }
                            }
                        }
                    }
                }
                else if (s_shotTestMode >= 3 && b->player == g_hTestTargetBot)
                {
                    std::memset(l, 0, sizeof(l));
                    if (s_shotTestMode == 4) l[brain::kStrafe] = ((gpu::FrameCount() / 45) & 1) ? 0.65f : -0.65f;
                    aimPitch = 0.0f;
                }
#endif
                ++g_inputFrames; g_fireFrames += l[brain::kFire] > 0.5f; g_moveFrames += std::fabs(l[brain::kThrottle]) > 0.1f;
                if (l[brain::kFire] > 0.5f) PushGunfireEvent(b->player);
#if !defined(__APPLE__)
                static const bool s_losAudit = std::getenv("BF3_MP_LOS_AUDIT") != nullptr;
                if (s_losAudit && l[brain::kFire] > 0.5f)
                {
                    // Verify that at least one enemy has a clear eye -> torso/head ray from this firing bot.
                    const brain::Actor me = ActorOf(b->player, false);
                    if (me.alive)
                    {
                        const uint32_t passMat = kMatSeeThrough | kMatPenetrable | kMatClientDestructible;
                        const uint32_t sightFlags = kRayFlagDontCheckWater | kRayFlagDontCheckRagdoll | kRayFlagDontCheckCharacter;
                        const float from[3] = { me.pos.x, me.pos.y + 1.6f, me.pos.z };
                        auto rayClear = [&](float tx, float ty, float tz) {
                            const float to[3] = { tx, ty, tz };
                            lua::EngineApi::RayHit hits[5];
                            const int hn = Raycast(*g_ctxNow, g_baseNow, from, to, 5, passMat, sightFlags, false, hits);
                            if (hn <= 0) return true;
                            if (hn >= 5) return false;
                            return (hits[hn - 1].materialFlags & passMat) != 0;
                        };
                        bool anyVisible = false;
                        auto checkActor = [&](const brain::Actor& o) {
                            if (anyVisible || !o.alive || o.team == me.team) return;
                            const float dx = o.pos.x - me.pos.x, dy = o.pos.y - me.pos.y, dz = o.pos.z - me.pos.z;
                            if (dx * dx + dy * dy + dz * dz > 160.f * 160.f) return;
                            if (rayClear(o.pos.x, o.pos.y + 1.1f, o.pos.z) || rayClear(o.pos.x, o.pos.y + 1.65f, o.pos.z))
                                anyVisible = true;
                        };
                        if (Valid(g_humanNow, 1200)) checkActor(ActorOf(g_humanNow, true));
                        for (const Bot& ob : g_bots) if (ob.claimed && ob.player != b->player) checkActor(ActorOf(ob.player, false));
                        ++g_auditFires;
                        if (anyVisible) ++g_auditClear; else ++g_auditBlocked;
                    }
                }
                else if (s_shotTestMode >= 3 && b->player == g_hTestTargetBot)
                {
                    std::memset(l, 0, sizeof(l));
                    if (s_shotTestMode == 4) l[brain::kStrafe] = ((gpu::FrameCount() / 45) & 1) ? 0.65f : -0.65f;
                    aimPitch = 0.0f;
                }
#endif
                // the scripts use the engine's raw aiming value (= -soldier yaw), ApplyInput takes the soldier yaw
                ApplyInput(*g_ctxNow, g_baseNow, *b, l, -aimYaw, aimPitch);
            };
            api.set_team = [](uint32_t id, int team) {
                Bot* b = BotById(id);
                if (b && (team == 1 || team == 2) && b->team != team) { SetTeam(*g_ctxNow, g_baseNow, b->player, team); b->team = team; }
            };
            api.kill = [](uint32_t id) {
                Bot* b = BotById(id);
                if (!b || !Valid(b->player, 1200)) return;
                const uint32_t soldier = *GuestPtr<be32>(b->player + kOffSoldier);
                if (!Valid(soldier, 256)) return;
                const uint32_t mgr = *GuestPtr<be32>(0x840A9C30u);
                if (!Valid(mgr, 16)) return;
                PPCContext c = Frame(*g_ctxNow);
                c.r3.u64 = mgr; c.r4.u64 = soldier; c.r5.u64 = 0u;
                sub_83084A58(c, g_baseNow);
            };
            api.destroy_bot = [](uint32_t) { /* bots live for the whole level */ };
            api.tickets = [](int) { return -1; };
            api.raycast = [](const float* from, const float* to, int maxHits, uint32_t matFlags, uint32_t rayFlags, bool detailed, lua::EngineApi::RayHit* out) {
                return Raycast(*g_ctxNow, g_baseNow, from, to, maxHits, matFlags, rayFlags, detailed, out);
            };
            api.poll_events = [](std::vector<lua::EngineApi::SimEvent>& out) {
                std::lock_guard g(g_simEvLock);
                out.swap(g_simEvents);
                g_simEvents.clear();
            };
            if (const char* f = std::getenv("BF3_MP_RAYFLAGS"); f && *f) g_rayFlagsOverride = uint32_t(std::strtoul(f, nullptr, 0));
            lua::SetEngine(api);
            lua::Paths paths;
            paths.extRoot = root + "/ext";
            paths.dataRoot = sess.dataRoot.string();
            paths.levelName = sess.level;
            paths.gameMode = mp::LayerName(sess.mode);
            paths.mapRoot = root + "/mapfiles";
            paths.bots = sess.bots;
            paths.difficulty = sess.difficulty;
            const bool ok = lua::Init(paths);
            std::fprintf(stderr, "[funbots] scripts %s (%s, %s, %d bots, difficulty %d)\n", ok ? "started" : "FAILED",
                         paths.levelName.c_str(), paths.gameMode.c_str(), sess.bots, sess.difficulty);
            return ok;
        }

        // Spawns the scripts asked for while the human had no kit yet (the engine copies the human's).
        void LuaPendingSpawns(PPCContext& ctx, uint8_t* base, uint32_t human)
        {
            const bool humanKit = Valid(human, 1200) && Valid(uint32_t(*GuestPtr<be32>(ComponentOf(human) + kOffCustomHandle)), 4);
            for (Bot& b : g_bots)
            {
                if (!b.spawnPending) continue;
                if (Valid(uint32_t(*GuestPtr<be32>(b.player + kOffSoldier)), 4)) { b.spawnPending = false; continue; }
                if (!humanKit || !b.hasUnlocks) continue;
                if (b.team != TeamOf(human) && !g_levelScanned) continue;
                const bool ok = Spawn(ctx, base, b, human, b.pendingHasPos ? b.pendingPos : nullptr, b.pendingYaw);
                b.everSpawned |= ok;
                b.spawnPending = !ok;
                if (ok) b.pendingHasPos = false;
                std::fprintf(stderr, "[funbots] deferred spawn %s (team %d): %s\n", reinterpret_cast<const char*>(base + b.nameMem + 8), b.team, ok ? "ok" : "refused");
            }
        }

        // Death detection for the match rules (same as BuildWorld, without the built-in AI bookkeeping).
        void LuaWatchDeaths(uint32_t human, uint64_t now)
        {
            g_world.clear();
            if (Valid(human, 1200)) g_world.push_back(ActorOf(human, true));
            for (const Bot& b : g_bots) g_world.push_back(ActorOf(b.player, false));
            for (const brain::Actor& a : g_world)
            {
                bool& was = g_wasAlive[a.id];
                if (was && !a.alive)
                {
                    match::OnDeath(a.team);
                    if (a.team == 1 || a.team == 2) g_lastDeath[a.team] = now;
                }
                was = a.alive;
            }
        }

        void BuildWorld(uint32_t human, uint64_t now)
        {
            g_world.clear();
            if (Valid(human, 1200)) g_world.push_back(ActorOf(human, true));
            for (const Bot& b : g_bots) g_world.push_back(ActorOf(b.player, false));
            for (const brain::Actor& a : g_world)
            {
                brain::RecordTrace(a, now);
                bool& was = g_wasAlive[a.id];
                if (was && !a.alive)   // a soldier went away: the other team scores (kill modes)
                {
                    match::OnDeath(a.team);
                    if (a.team == 1 || a.team == 2) g_lastDeath[a.team] = now;
                    if (a.team == 2) ++g_ruDeathsOnCandidate; else if (a.team == 1) ++g_ruKillsOnCandidate;
                    // RU keeps dying while nobody on the US side ever does: that spawn is not theirs
                    // (out of bounds / wrong stage). Try the next candidate.
                    if (g_ruDeathsOnCandidate >= 6 && g_ruKillsOnCandidate == 0 && g_spawnCandidate + 1 < g_spawnCandidates.size())
                    {
                        g_otherSpawn = g_spawnCandidates[++g_spawnCandidate].second;
                        g_ruDeathsOnCandidate = 0;
                        std::fprintf(stderr, "[bots] RU spawn looks wrong, trying candidate %zu: %08X\n", g_spawnCandidate, g_otherSpawn);
                    }
                }
                was = a.alive;
            }
            if (now >= g_traceSaveAt)
            {
                if (g_traceSaveAt) brain::SaveTraces(TracePath());
                g_traceSaveAt = now + 30 * 60;   // every minute
            }
        }
        bool g_inTick = false;
        uint64_t g_lastTickFrame = 0;
    }

    bool IsInTick() { return g_inTick; }

    void Tick(PPCContext& ctx, uint8_t* base, uint32_t human)
    {
        if (g_failed || g_inTick || !mp::Active() || mp::Current().bots <= 0) return;
        const uint64_t frameNow = gpu::FrameCount();
        if (frameNow == g_lastTickFrame) return;
        g_lastTickFrame = frameNow;
        struct Guard { bool& f; Guard(bool& x) : f(x) { f = true; } ~Guard() { f = false; } } guard(g_inTick);
        const auto t0 = std::chrono::steady_clock::now();
        if (!g_created)
        {
            if (!Valid(human, 1200) || TeamOf(human) == 0) return;   // wait for the player's team
            g_created = true;
            if (!CreateAll(ctx, base, human)) { g_failed = true; return; }
            { const char* e = std::getenv("BF3_MP_LUA"); g_luaMode = !(e && *e == '0'); }   // fun-bots scripts by default; BF3_MP_LUA=0 = built-in bots
            const mp::GameMode mode = mp::Current().mode;
            match::Begin(mp::Current().scoreLimit, mode == mp::GameMode::Conquest || mode == mp::GameMode::Rush);
            g_activeCap = g_bots.size();
            g_govStartAt = gpu::FrameCount() + 30 * 20;   // let spawning/streaming settle first
        }
        const uint64_t now = gpu::FrameCount();
        if (!g_levelScanned) ScanLevel(base, HumanSpawnTarget(human));
        Govern(now);
        UpdateTickets(now);
        if (match::Tick(now)) { mp::g_mainMenuRequested.store(true, std::memory_order_release); return; }
        const bool over = match::Over();
        const bool humanHasKit = Valid(human, 1200) && Valid(uint32_t(*GuestPtr<be32>(ComponentOf(human) + kOffCustomHandle)), 4);
        if (g_luaMode && !g_luaFailed)
        {
            if (!g_luaStarted && humanHasKit)
            {
                g_ctxNow = &ctx; g_baseNow = base; g_humanNow = human;
                g_luaStarted = true;
                if (!StartLua()) { g_luaFailed = true; g_luaMode = false; }
            }
            if (g_luaStarted && lua::Running())
            {
                g_ctxNow = &ctx; g_baseNow = base; g_humanNow = human;
                if (!over)
                {
                    LuaPendingSpawns(ctx, base, human);
#if !defined(__APPLE__)
                    static const bool s_targetTest = std::getenv("BF3_BOT_TARGET_TEST") != nullptr;
                    if (s_targetTest && g_levelScanned)
                    {
                        static uint64_t s_nextPlaceF = 0;
                        if (now >= s_nextPlaceF)
                        {
                            const brain::Actor h = ActorOf(human, true);
                            if (h.alive)
                            {
                                const float ang = h.yaw;
                                const float tx = h.pos.x + std::sin(ang) * 7.0f, tz = h.pos.z + std::cos(ang) * 7.0f;
                                const float gFrom[3] = { tx, h.pos.y + 3.0f, tz }, gTo[3] = { tx, h.pos.y - 4.0f, tz };
                                lua::EngineApi::RayHit gh[5];
                                const int gn = Raycast(ctx, base, gFrom, gTo, 5, 0u,
                                                       kRayFlagDontCheckWater | kRayFlagDontCheckRagdoll | kRayFlagDontCheckCharacter, false, gh);
                                if (gn > 0)
                                {
                                    const float sp[3] = { gh[0].px, gh[0].py, gh[0].pz };
                                    for (Bot& ob : g_bots)
                                    {
                                        if (!ob.claimed || ob.team == h.team || !ob.hasUnlocks) continue;
                                        const uint32_t oldS = *GuestPtr<be32>(ob.player + kOffSoldier);
                                        if (Valid(oldS, 256))
                                        {
                                            const uint32_t mgr = *GuestPtr<be32>(0x840A9C30u);
                                            if (Valid(mgr, 16)) { PPCContext kc = Frame(ctx); kc.r3.u64 = mgr; kc.r4.u64 = oldS; kc.r5.u64 = 0u; sub_83084A58(kc, base); }
                                        }
                                        if (Spawn(ctx, base, ob, human, sp, ang + 3.14159f))
                                        {
                                            std::fprintf(stderr, "[targettest] f%llu placed enemy bot %s 7.0m in front of HUMAN (facing human)\n",
                                                         (unsigned long long)now, reinterpret_cast<const char*>(base + ob.nameMem + 8));
                                            s_nextPlaceF = now + 300; // every 10 s
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
#endif
                    const auto l0 = std::chrono::steady_clock::now();
                    lua::Tick(1.0f / 30.0f);
                    const float us = std::chrono::duration<float, std::micro>(std::chrono::steady_clock::now() - l0).count();
                    g_luaUsSum += us; ++g_luaTicks; g_luaUsMax = std::max(g_luaUsMax, us);
                }
                LuaWatchDeaths(human, now);
                g_lastTickUs = std::chrono::duration<float, std::micro>(std::chrono::steady_clock::now() - t0).count();
                if (now >= g_statsAt)
                {
                    int alive = 0; for (const Bot& b : g_bots) alive += Valid(uint32_t(*GuestPtr<be32>(b.player + kOffSoldier)), 4);
                    if (g_statsAt && g_luaTicks)
                        std::fprintf(stderr, "[funbots] %d/%zu bots alive, Lua tick %.0f us avg, %.0f us max, %llu rays (%.0f us avg)\n", alive, g_bots.size(),
                                     g_luaUsSum / g_luaTicks, double(g_luaUsMax), (unsigned long long)g_rayCount, g_rayCount ? g_rayUs / double(g_rayCount) : 0.0);
                    if (g_auditFires)
                        std::fprintf(stderr, "[losaudit] fires=%u clear=%u blocked=%u (%.1f%% clear)\n",
                                     g_auditFires, g_auditClear, g_auditBlocked, 100.0 * double(g_auditClear) / double(g_auditFires));
                    if (std::getenv("BF3_MP_RAYTEST") && Valid(human, 1200))
                    {   // diagnostic: ground below the human, and the human's eye to every live bot's eye
                        const brain::Actor h = ActorOf(human, true);
                        if (h.alive)
                        {
                            lua::EngineApi::RayHit out[5];
                            const uint32_t passMat = kMatSeeThrough | kMatPenetrable | kMatClientDestructible;
                            const uint32_t sightFlags = kRayFlagDontCheckWater | kRayFlagDontCheckRagdoll | kRayFlagDontCheckCharacter;
                            const float a[3] = { h.pos.x, h.pos.y + 1.0f, h.pos.z }, g[3] = { h.pos.x, h.pos.y - 5.0f, h.pos.z };
                            int n = Raycast(ctx, base, a, g, 5, 0u, sightFlags, false, out);
                            std::fprintf(stderr, "[raytest] human (%.1f %.1f %.1f) ground: %d hit(s)%s", double(h.pos.x), double(h.pos.y), double(h.pos.z), n, n > 0 ? "" : "\n");
                            if (n > 0) std::fprintf(stderr, " first y=%.2f frac=%.3f n=(%.2f %.2f %.2f) mat=%08X rb=%08X\n",
                                                    double(out[0].py), double(out[0].fraction), double(out[0].nx), double(out[0].ny), double(out[0].nz), out[0].materialFlags, out[0].rigidBody);
                            for (const Bot& b : g_bots)
                            {
                                const brain::Actor o = ActorOf(b.player, false);
                                if (!o.alive) continue;
                                const float e1[3] = { h.pos.x, h.pos.y + 1.6f, h.pos.z }, e2[3] = { o.pos.x, o.pos.y + 1.6f, o.pos.z };
                                n = Raycast(ctx, base, e1, e2, 5, passMat, sightFlags, false, out);
                                const float d = std::sqrt((o.pos.x - h.pos.x) * (o.pos.x - h.pos.x) + (o.pos.y - h.pos.y) * (o.pos.y - h.pos.y) + (o.pos.z - h.pos.z) * (o.pos.z - h.pos.z));
                                std::fprintf(stderr, "[raytest]   to bot team %d at %.1f m: %d hit(s)", o.team, double(d), n);
                                for (int k = 0; k < n; ++k) std::fprintf(stderr, " [%.3f @%.1f m mat=%08X rb=%08X]", double(out[k].fraction), double(out[k].fraction * d), out[k].materialFlags, out[k].rigidBody);
                                std::fprintf(stderr, "\n");
                            }
                        }
                    }
                    g_statsAt = now + 300; g_luaUsSum = 0; g_luaTicks = 0; g_luaUsMax = 0; g_rayCount = 0; g_rayUs = 0;
                    if (std::getenv("BF3_BOTS_DEBUG"))
                    {
                        std::fprintf(stderr, "[funbots] inputs %u (moving %u, firing %u)\n", g_inputFrames, g_moveFrames, g_fireFrames);
                        { const brain::Actor h = ActorOf(human, true); std::fprintf(stderr, "[funbots]   HUMAN team %d alive %d at (%.0f %.0f %.0f) other-spawn %08X\n", h.team, h.alive, double(h.pos.x), double(h.pos.y), double(h.pos.z), g_otherSpawn); }
                        for (const Bot& b : g_bots) { const brain::Actor a = ActorOf(b.player, false); if (a.alive) std::fprintf(stderr, "[funbots]   bot team %d (b.team %d) at (%.0f %.0f %.0f)\n", a.team, b.team, double(a.pos.x), double(a.pos.y), double(a.pos.z)); }
                    }
                    g_inputFrames = g_moveFrames = g_fireFrames = 0;
                }
                return;
            }
        }
        g_ctxNow = &ctx; g_baseNow = base; g_humanNow = human;
        brain::SetSightCheck([](const brain::Vec3& eye, const brain::Vec3& torso, const brain::Vec3& head) -> bool {
            const uint32_t passMat = kMatSeeThrough | kMatPenetrable | kMatClientDestructible;
            const uint32_t sightFlags = kRayFlagDontCheckWater | kRayFlagDontCheckRagdoll | kRayFlagDontCheckCharacter;
            const float f[3] = { eye.x, eye.y, eye.z };
            auto clear = [&](const brain::Vec3& p) {
                const float t[3] = { p.x, p.y, p.z };
                lua::EngineApi::RayHit hits[5];
                const int n = Raycast(*g_ctxNow, g_baseNow, f, t, 5, passMat, sightFlags, false, hits);
                if (n <= 0) return true;
                if (n >= 5) return false;
                return (hits[n - 1].materialFlags & passMat) != 0;
            };
            return clear(torso) || clear(head);
        });
        BuildWorld(human, now);
        int alive = 0;
        for (Bot& b : g_bots)
        {
            const uint32_t soldier = *GuestPtr<be32>(b.player + kOffSoldier);
            if (soldier)
            {
                ++alive;
                if (!b.lastSoldier && b.team == 2 && mp::Current().mode == mp::GameMode::Rush)   // new life of a defender
                    for (const brain::Actor& a : g_world)
                        if (a.id == b.player && a.alive) brain::SetLeash(b.player, a.pos, 45.f);
                b.lastSoldier = soldier;
                float levels[brain::kActionCount] = {};
                float aimYaw = 0, aimPitch = 0;
                bool thought = false;
                for (const brain::Actor& self : g_world)
                    if (self.id == b.player)
                    {
                        aimYaw = self.yaw; thought = true;
                        if (!over) brain::Think(self, g_world, now, levels, aimYaw, aimPitch);   // match over: stand still
                        break;
                    }
                if (thought) ApplyInput(ctx, base, b, levels, aimYaw, aimPitch);
                static const bool s_debug = std::getenv("BF3_BOTS_DEBUG") != nullptr;
                if (s_debug && &b == &g_bots[0] && now % 30 == 0)
                {
                    const brain::Actor* me = nullptr; const brain::Actor* foe = nullptr; float fd = 1e9f;
                    for (const brain::Actor& a : g_world) { if (a.id == b.player) me = &a; }
                    if (me) for (const brain::Actor& a : g_world)
                        if (a.alive && a.team != me->team) { const float d = std::hypot(a.pos.x - me->pos.x, a.pos.z - me->pos.z); if (d < fd) { fd = d; foe = &a; } }
                    if (me) std::fprintf(stderr, "[botdbg] f%llu team%d pos(%.1f,%.1f,%.1f) yaw %.2f | nearest foe %s d=%.1f yawTo=%.2f | thr %.2f str %.2f yawIn %.2f fire %.0f\n",
                                         (unsigned long long)now, me->team, me->pos.x, me->pos.y, me->pos.z, me->yaw,
                                         foe ? (foe->human ? "HUMAN" : "bot") : "-", fd,
                                         foe ? std::atan2(foe->pos.x - me->pos.x, foe->pos.z - me->pos.z) : 0.f,
                                         levels[0], levels[1], levels[4], levels[7]);
                }
                continue;
            }
            if (b.lastSoldier) { b.lastSoldier = 0; b.respawnAt = now + kRespawnFrames; brain::Forget(b.player); }
            if (over || !humanHasKit || !b.hasUnlocks || now < b.respawnAt) continue;
            if (size_t(&b - g_bots.data()) >= g_activeCap) continue;   // benched by the frame-rate governor
            const bool ok = Spawn(ctx, base, b, human);
            if (!b.everSpawned)
                std::fprintf(stderr, "[bots] spawn %s (team %d): %s\n",
                             reinterpret_cast<const char*>(base + b.nameMem + 8), b.team, ok ? "ok" : "refused");
            b.everSpawned |= ok;
            if (!ok) b.respawnAt = now + (g_levelScanned ? 60 : 10);
        }
        g_lastTickUs = std::chrono::duration<float, std::micro>(std::chrono::steady_clock::now() - t0).count();
        g_tickUsSum += g_lastTickUs; ++g_tickCount;
        if (now >= g_statsAt)   // CPU cost of the bots, every 10 s
        {
            if (g_statsAt && g_tickCount)
                std::fprintf(stderr, "[bots] %d/%zu alive (cap %zu), bot tick %.1f us avg (%.1f last), %zu waypoints\n",
                             alive, g_bots.size(), g_activeCap, g_tickUsSum / g_tickCount, g_lastTickUs, brain::TraceNodeCount());
            static const bool s_teamDebug = std::getenv("BF3_BOTS_DEBUG") != nullptr;
            if (s_teamDebug)
            {
                float cx[3] = {}, cy[3] = {}, cz[3] = {}; int cn[3] = {}; float minD = 1e9f, minDy = 0;
                for (const brain::Actor& a : g_world)
                {
                    if (!a.alive || a.team < 1 || a.team > 2) continue;
                    cx[a.team] += a.pos.x; cy[a.team] += a.pos.y; cz[a.team] += a.pos.z; ++cn[a.team];
                    for (const brain::Actor& o : g_world)
                        if (o.alive && o.team != a.team && o.team >= 1 && o.team <= 2)
                        {
                            const float d = std::hypot(o.pos.x - a.pos.x, o.pos.z - a.pos.z);
                            if (d < minD) { minD = d; minDy = o.pos.y - a.pos.y; }
                        }
                }
                for (int t = 1; t <= 2; ++t) if (cn[t]) { cx[t] /= cn[t]; cy[t] /= cn[t]; cz[t] /= cn[t]; }
                std::fprintf(stderr, "[teams] US %d at (%.0f,%.0f,%.0f)  RU %d at (%.0f,%.0f,%.0f)  closest enemies %.1f m (dy %.1f)\n",
                             cn[1], cx[1], cy[1], cz[1], cn[2], cx[2], cy[2], cz[2], minD, minDy);
            }
            g_statsAt = now + 300; g_tickUsSum = 0; g_tickCount = 0;
        }
    }

    void ReplaySelection(PPCContext& ctx, uint8_t* base, uint32_t message, bool weapon)
    {
        for (Bot& b : g_bots)
        {
            PPCContext c = Frame(ctx);
            c.r3.u64 = b.player; c.r4.u64 = message;
            if (weapon) { sub_833DBB28(c, base); b.hasWeapon = true; }
            else        { sub_833DBCA0(c, base); b.hasUnlocks = true; }
        }
    }

    void ObserveEntryInput(PPCContext& ctx, uint8_t* base)
    {
        static const bool s_debug = std::getenv("BF3_BOTS_DEBUG") != nullptr;
        if (s_debug)
        {
            static uint32_t s_n = 0;
            const uint32_t c = ctx.r3.u32, i = ctx.r4.u32;
            if (++s_n % 60 == 0 && Valid(c, 0x200))
            {
                const uint32_t l = *GuestPtr<be32>(c + 196);
                const uint32_t e = Valid(l + i * 4) ? uint32_t(*GuestPtr<be32>(l + i * 4)) : 0u;
                const uint32_t p = Valid(e, 84) ? uint32_t(*GuestPtr<be32>(e + 80)) : 0u;
                const uint32_t in = Valid(p, 944) ? uint32_t(*GuestPtr<be32>(p + kOffInput)) : 0u;
                bool isBot = false; for (const Bot& b : g_bots) isBot |= b.player == p;
                if (!isBot && Valid(in, kInputSize))
                    std::fprintf(stderr, "[humaninput] yaw %.3f pitch %.3f thr %.2f fire %.2f yawIn %.2f pitchIn %.2f\n",
                                 F(in + kOffAimYaw), F(in + kOffAimPitch), F(in + kOffLevels), F(in + kOffLevels + 28), F(in + kOffLevels + 16), F(in + kOffLevels + 20));
            }
        }
        if (g_haveTemplate)
        {
            // Detect human gunfire for bot hearing awareness.
            const uint32_t ctrl = ctx.r3.u32, idx = ctx.r4.u32;
            if (Valid(ctrl, 0x200))
            {
                const uint32_t list = *GuestPtr<be32>(ctrl + 196), end = *GuestPtr<be32>(ctrl + 200);
                if (Valid(list) && end >= list && idx < (end - list) / 4)
                {
                    const uint32_t entry = *GuestPtr<be32>(list + idx * 4);
                    const uint32_t player = Valid(entry, 84) ? uint32_t(*GuestPtr<be32>(entry + 80)) : 0u;
                    if (player && player == g_humanNow)
                    {
                        const uint32_t in = Valid(player, 944) ? uint32_t(*GuestPtr<be32>(player + kOffInput)) : 0u;
                        if (Valid(in, kInputSize))
                        {
#if !defined(__APPLE__)
                            // BF3_MP_SHOT_TEST=3 (human vs stationary bot), 4 (human vs moving bot), 5 (human long-range/auto)
                            static const int s_hTest = [] { const char* e = std::getenv("BF3_MP_SHOT_TEST"); return e ? std::atoi(e) : 0; }();
                            if (s_hTest >= 3 && g_luaStarted)
                            {
                                static uint32_t s_targetBot = 0;
                                static uint64_t s_nextFireF = 0, s_reloadUntil = 0, s_settledAt = 0;
                                static uint32_t s_taps = 0, s_srvFire = 0, s_mag = 0;
                                const uint64_t f = gpu::FrameCount();
                                const brain::Actor h = ActorOf(player, true);
                                if (h.alive)
                                {
                                    // Find or reposition a clear-LOS enemy bot in front of the human.
                                    brain::Actor tgt{};
                                    for (const Bot& ob : g_bots)
                                        if (ob.player == s_targetBot) { tgt = ActorOf(ob.player, false); break; }
                                    const float wantDist = (s_hTest == 5) ? 24.0f : 7.0f;
                                    if (!tgt.alive || std::hypot(tgt.pos.x - h.pos.x, tgt.pos.z - h.pos.z) > wantDist + 8.0f)
                                    {
                                        // Find a 100% clear-LOS ground point around the human!
                                        const float angles[8] = { 0.f, 0.5f, -0.5f, 1.0f, -1.0f, 1.8f, -1.8f, 3.14f };
                                        for (float aOff : angles)
                                        {
                                            const float ang = h.yaw + aOff;
                                            const float tx = h.pos.x + std::sin(ang) * wantDist, tz = h.pos.z + std::cos(ang) * wantDist;
                                            const float gFrom[3] = { tx, h.pos.y + 3.0f, tz }, gTo[3] = { tx, h.pos.y - 4.0f, tz };
                                            lua::EngineApi::RayHit gh[5];
                                            const int gn = Raycast(ctx, base, gFrom, gTo, 5, 0u,
                                                                   kRayFlagDontCheckWater | kRayFlagDontCheckRagdoll | kRayFlagDontCheckCharacter, false, gh);
                                            if (gn <= 0) continue;
                                            const float e1[3] = { h.pos.x, h.pos.y + 1.6f, h.pos.z };
                                            const float e2[3] = { gh[0].px, gh[0].py + 1.15f, gh[0].pz };
                                            const uint32_t passMat = kMatSeeThrough | kMatPenetrable | kMatClientDestructible;
                                            const int ln = Raycast(ctx, base, e1, e2, 5, passMat,
                                                                   kRayFlagDontCheckWater | kRayFlagDontCheckRagdoll | kRayFlagDontCheckCharacter, false, gh);
                                            const bool clear = (ln <= 0) || (ln < 5 && (gh[ln - 1].materialFlags & passMat) != 0);
                                            if (!clear) continue;
                                            const float sp[3] = { e2[0], e2[1] - 1.15f, e2[2] };
                                            for (Bot& ob : g_bots)
                                            {
                                                if (ob.team == h.team || !ob.hasUnlocks) continue;
                                                const uint32_t oldS = *GuestPtr<be32>(ob.player + kOffSoldier);
                                                if (Valid(oldS, 256))
                                                {
                                                    const uint32_t mgr = *GuestPtr<be32>(0x840A9C30u);
                                                    if (Valid(mgr, 16)) { PPCContext kc = Frame(ctx); kc.r3.u64 = mgr; kc.r4.u64 = oldS; kc.r5.u64 = 0u; sub_83084A58(kc, base); }
                                                }
                                                if (Spawn(ctx, base, ob, player, sp, ang + 3.14159f))
                                                {
                                                    s_targetBot = ob.player;
                                                    g_hTestTargetBot = ob.player;
                                                    s_settledAt = f + 15;
                                                    tgt = ActorOf(ob.player, false);
                                                    std::fprintf(stderr, "[humantest] f%llu placed clear-LOS target bot %08X at %.1f m (aOff=%.1f mode=%d)\n",
                                                                 (unsigned long long)f, s_targetBot, double(wantDist), double(aOff), s_hTest);
                                                    break;
                                                }
                                            }
                                            if (s_targetBot) break;
                                        }
                                    }
                                    if (tgt.alive)
                                    {
                                        const float dx = tgt.pos.x - h.pos.x;
                                        const float dy = (tgt.pos.y + 1.15f) - (h.pos.y + 1.6f);
                                        const float dz = tgt.pos.z - h.pos.z;
                                        const float d = std::hypot(dx, dz);
                                        float yawVal = std::fmod(-std::atan2(dx, dz), 6.2831853f);
                                        if (yawVal < 0.0f) yawVal += 6.2831853f;
                                        PutF(in + kOffAimYaw, yawVal);
                                        PutF(in + kOffAimPitch, std::atan2(dy, std::max(0.5f, d)));
                                        PutF(in + kOffLevels + 11u * 4u, 1.0f); // ADS
                                        if (f < s_reloadUntil)
                                        {
                                            bf3_touch_set_trigger(1, 0);
                                            if (f + 85 > s_reloadUntil) PutF(in + kOffLevels + uint32_t(brain::kReload) * 4u, 1.0f);
                                        }
                                        else if (f >= s_settledAt && f >= s_nextFireF)
                                        {
                                            // Simulate a SHORT 1-frame touch tap via real bf3_touch_set_trigger!
                                            bf3_touch_set_trigger(1, 255);
                                            bf3_touch_set_trigger(1, 0); // immediate release (< 33 ms tap!)
                                            ++s_taps; ++s_mag;
                                            s_nextFireF = f + 6;
                                            if (s_taps <= 10 || s_taps % 25 == 0)
                                                std::fprintf(stderr, "[humantest] f%llu touchTap #%u (srvFireSeen=%u) dist=%.1f m\n",
                                                             (unsigned long long)f, s_taps, s_srvFire, double(d));
                                            if (s_mag >= 25) { s_mag = 0; s_reloadUntil = f + 90; }
                                        }
                                        if (F(in + kOffLevels + uint32_t(brain::kFire) * 4u) > 0.5f) ++s_srvFire;
                                    }
                                }
                            }
#endif
                            if (F(in + kOffLevels + uint32_t(brain::kFire) * 4) > 0.5f)
                                PushGunfireEvent(player);
                        }
                    }
                }
            }
            return;
        }
        const uint32_t ctrl = ctx.r3.u32, idx = ctx.r4.u32;
        if (!Valid(ctrl, 0x200)) return;
        const uint32_t list = *GuestPtr<be32>(ctrl + 196), end = *GuestPtr<be32>(ctrl + 200);
        if (!Valid(list) || end < list || idx >= (end - list) / 4) return;
        const uint32_t entry = *GuestPtr<be32>(list + idx * 4);
        const uint32_t player = Valid(entry, 84) ? uint32_t(*GuestPtr<be32>(entry + 80)) : 0u;
        const uint32_t input = Valid(player, 944) ? uint32_t(*GuestPtr<be32>(player + kOffInput)) : 0u;
        if (!Valid(input, kInputSize)) return;
        for (const Bot& b : g_bots) if (b.player == player) return;
        std::memcpy(g_inputTemplate.data(), base + input, kInputSize);
        std::memset(g_inputTemplate.data() + kOffLevels, 0, brain::kActionCount * 4);
        g_haveTemplate = true;
        std::fprintf(stderr, "[bots] input frame template captured\n");
    }

    bool IsBotPlayer(uint32_t p)
    {
        for (const Bot& b : g_bots) if (b.player == p) return true;
        return false;
    }

    bool IsBotPointer(uint32_t p)
    {
        if (!Valid(p, 4)) return false;
        auto inBot = [](uint32_t a) {
            for (const Bot& b : g_bots)
                if (a >= b.player && a < b.player + 0x1000u) return true;
            return false;
        };
        if (inBot(p)) return true;
        const uint32_t q = *GuestPtr<be32>(p);
        return Valid(q, 4) && inBot(q);
    }

    void NotifyDamage(uint32_t victimSoldier, uint32_t giverTokenPtr)
    {
        if (!victimSoldier || !g_luaStarted) return;
        uint32_t victimId = 0;
        if (Valid(g_humanNow, 1200) && uint32_t(*GuestPtr<be32>(g_humanNow + kOffSoldier)) == victimSoldier)
            victimId = g_humanNow;
        else
            for (const Bot& b : g_bots)
                if (Valid(b.player, 1200) && uint32_t(*GuestPtr<be32>(b.player + kOffSoldier)) == victimSoldier) { victimId = b.player; break; }
        if (!victimId) return;
        uint32_t giverId = 0;
        auto matchPlayer = [&](uint32_t a) -> uint32_t {
            if (!Valid(a, 4)) return 0;
            if (g_humanNow && a >= g_humanNow && a < g_humanNow + 0x1000u) return g_humanNow;
            for (const Bot& b : g_bots) if (a >= b.player && a < b.player + 0x1000u) return b.player;
            return 0;
        };
        if (Valid(giverTokenPtr, 4))
        {
            giverId = matchPlayer(giverTokenPtr);
            if (!giverId) giverId = matchPlayer(*GuestPtr<be32>(giverTokenPtr));
        }
        std::lock_guard g(g_simEvLock);
        if (g_simEvents.size() < 64) g_simEvents.push_back({ 1u, victimId, giverId });
    }

    void Reset()
    {
        if (g_created) brain::SaveTraces(TracePath());
        if (g_luaStarted) lua::Shutdown();
        g_luaMode = g_luaStarted = g_luaFailed = false;
        g_bots.clear();
        g_world.clear();
        g_created = false;
        g_failed = false;
        g_traceSaveAt = 0;
        g_otherSpawn = 0; g_levelScanned = false; g_ticketCounters.clear(); g_scan = LevelScan{};
        g_activeCap = 0; g_govLowSince = g_govGoodSince = g_govStartAt = 0;
        g_spawnCandidates.clear(); g_spawnCandidate = 0; g_ruDeathsOnCandidate = g_ruKillsOnCandidate = 0;
        g_wasAlive.clear();
        { std::lock_guard g(g_simEvLock); g_simEvents.clear(); g_lastFireEvFrame.clear(); }
        g_lastTickFrame = 0;
        g_auditFires = g_auditClear = g_auditBlocked = 0;
        match::Reset();
        brain::ForgetAll();
    }

    int Count() { return int(g_bots.size()); }
    float LastTickMicroseconds() { return g_lastTickUs; }
}
