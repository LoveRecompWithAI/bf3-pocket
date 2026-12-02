// C++20, runtime/mp/mp_mode.cpp, Linux x86_64 & iOS ARM64
#include "mp_mode.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mp
{
    namespace
    {
        const char* Env(const char* name)
        {
            const char* v = std::getenv(name);
            return (v && *v) ? v : nullptr;
        }

        int EnvInt(const char* name, int fallback)
        {
            const char* v = Env(name);
            return v ? std::atoi(v) : fallback;
        }

        GameMode ParseMode(const char* s)
        {
            if (!s) return GameMode::TeamDeathmatch;
            std::string m(s);
            for (char& c : m) c = char(std::tolower(uint8_t(c)));
            if (m == "conquest" || m == "cq" || m == "1") return GameMode::Conquest;
            if (m == "sqdm" || m == "squaddeathmatch" || m == "2") return GameMode::SquadDeathmatch;
            if (m == "rush" || m == "3") return GameMode::Rush;
            return GameMode::TeamDeathmatch;
        }

        bool ValidLevelKey(const std::string& k)
        {
            if (k.empty() || k.size() > 24) return false;
            return std::all_of(k.begin(), k.end(), [](char c) { return std::isalnum(uint8_t(c)) || c == '_'; });
        }

        Session Load()
        {
            Session s;
            const char* on = Env("BF3_MP");
            if (!on || std::strcmp(on, "0") == 0) return s;
            s.level = Env("BF3_MP_LEVEL") ? Env("BF3_MP_LEVEL") : "MP_Subway";
            if (!ValidLevelKey(s.level))
            {
                std::fprintf(stderr, "[mp] invalid level key '%s', multiplayer disabled\n", s.level.c_str());
                return Session{};
            }
            s.mode = ParseMode(Env("BF3_MP_MODE"));
            if (const char* om = Env("BF3_ONLINE_MODE"))
            {
                if (std::strcmp(om, "host") == 0) s.onlineRole = OnlineRole::Host;
                else if (std::strcmp(om, "client") == 0) s.onlineRole = OnlineRole::Client;
            }
            s.bots = s.onlineRole == OnlineRole::Client ? 0 : std::clamp(EnvInt("BF3_MP_BOTS", 7), 0, kMaxBots);
            s.difficulty = std::clamp(EnvInt("BF3_MP_DIFFICULTY", 1), 0, 3);
            s.scoreLimit = std::max(0, EnvInt("BF3_MP_SCORE", 0));
            if (!s.scoreLimit) s.scoreLimit = DefaultScoreLimit(s.mode);
            if (const char* root = Env("BF3_MP_ROOT")) s.dataRoot = root;
            s.active = true;
            std::fprintf(stderr, "[mp] %s session: level=%s mode=%s bots=%d difficulty=%d score=%d data=%s\n",
                         s.onlineRole == OnlineRole::Host ? "online-host" : (s.onlineRole == OnlineRole::Client ? "online-client" : "offline"),
                         s.level.c_str(), DisplayName(s.mode), s.bots, s.difficulty, s.scoreLimit,
                         s.dataRoot.string().c_str());
            return s;
        }
    }

    const Session& Current()
    {
        static const Session s = Load();
        return s;
    }

    const char* LayerName(GameMode m)
    {
        switch (m)
        {
        case GameMode::Conquest:        return "ConquestSmall0";
        case GameMode::SquadDeathmatch: return "SquadDeathMatch0";
        case GameMode::Rush:            return "RushLarge0";
        default:                        return "TeamDeathMatch0";
        }
    }

    const char* DisplayName(GameMode m)
    {
        switch (m)
        {
        case GameMode::Conquest:        return "Conquest";
        case GameMode::SquadDeathmatch: return "Squad Deathmatch";
        case GameMode::Rush:            return "Rush";
        default:                        return "Team Deathmatch";
        }
    }

    int DefaultScoreLimit(GameMode m)
    {
        switch (m)
        {
        case GameMode::Conquest:        return 60;   // tickets a team may lose (engine starts at 350)
        case GameMode::Rush:            return 40;   // attacker tickets to lose
        case GameMode::SquadDeathmatch: return 50;
        default:                        return 75;   // kills to win, short offline rounds
        }
    }

    uint32_t ConfigHash()
    {
        const Session& s = Current();
        if (!s.active) return 0;
        uint32_t h = 2166136261u;
        auto mix = [&](uint32_t v) { h = (h ^ v) * 16777619u; };
        for (char c : s.level) mix(uint8_t(c));
        mix(uint32_t(s.mode));
        mix(uint32_t(s.onlineRole));
        mix(DirectBoot() ? 1u : 0u);
        mix(5u);   // startup patch set revision (5: hybrid damage arbitration — client-side for humans, server-side for bots via hook)
        for (const char* c = BackendName(); *c; ++c) mix(uint8_t(*c));
        if (const char* m = std::getenv("BF3_MP_PATCHMASK")) for (const char* c = m; *c; ++c) mix(uint8_t(*c));
        return h & 0x7FFFFu; // folded into the initfs cache key, keep it positive in an int
    }

    bool DirectBoot()
    {
        const char* v = std::getenv("BF3_MP_DIRECT");
        return v && *v == '1';
    }

    std::string CommandLineExtra()
    {
        const Session& s = Current();
        if (!s.active || !DirectBoot()) return {};
        return "-level Levels/" + s.level + "/" + s.level;
    }

    const char* BackendName()
    {
        const char* v = std::getenv("BF3_MP_BACKEND"); // diagnostics override: Backend_Local / Backend_Peer
        return (v && *v) ? v : "Backend_Lan";
    }

    void PatchStartupSettings(const PatchFn& applyPatch)
    {
        const Session& s = Current();
        if (!s.active) return;
        // Direct boot (experimental): start the MP level instead of the front end.
        if (DirectBoot())
            applyPatch("applySettings [=[\r\n\r\nGame.Level Levels/Frontend/Frontend",
                       "applySettings [=[\r\nGame.Level Levels/" + s.level + "/" + s.level);
        const char* maskEnv = std::getenv("BF3_MP_PATCHMASK"); // diagnostics: bisect boot patches
        const unsigned mask = maskEnv ? unsigned(std::strtoul(maskEnv, nullptr, 0)) : 0x1FFu;
        // GameMode is NOT set globally (Game.DefaultLayerInclusion would also apply to the front end
        // and stall it); it is injected into the MP level's LevelSetup by bf3::MaybeStartMultiplayer.
        if (mask & 2u && s.onlineRole != OnlineRole::Client)
        applyPatch("Server.forceStartMapOnLoad false", "Server.forceStartMapOnLoad true");
        // The engine's own dev "local MP" configuration (its boot script applies the same values when
        // run from the editor): LAN backend with fallback instead of the EA Blaze backend, no presence.
        if (mask & 8u)
        {
            std::string net = std::string("Online.Backend ") + BackendName() + "\r\nOnline.UseFallback true";
            if (s.onlineRole == OnlineRole::Host)        net += "\r\nOnline.IsServer true";
            else if (s.onlineRole == OnlineRole::Client) net += "\r\nOnline.IsServer false";
            applyPatch("Server.HavokVisualDebugger        false\r\nServer.ShowTriggerDebugText       false", net);
        }
        if (mask & 16u)
        applyPatch("\r\n\r\nClient.IsPresenceEnabled true\r\nServer.IsPresenceEnabled true",
                   "\r\nClient.IsPresenceEnabled false\r\nServer.IsPresenceEnabled false");
        // Dev auto-join: the local client asks for a team/kit itself instead of the online lobby.
        if (mask & 32u)
        {
            applyPatch("Client.Team                       0",
                       s.onlineRole == OnlineRole::Client ? "Client.Team 2" : "Client.Team 1");
            applyPatch("Client.Kit                        0", "Client.Kit 0");
        }
        // No "waiting for players" pre-round: the round starts with the local player alone.
        if (mask & 64u)
        applyPatch("Server.TimeoutTime                9999.0 // 5.0", "Game.DisablePreRound true");
        // Hybrid damage arbitration: keep SyncedGame.AllowClientSideDamageArbitration true (retail default)
        // so human players get zero-lag client-side hit registration (WYSIWYG on moving targets & over P2P),
        // while Hook_ServerSoldierDamage (0x833E7B48) enables server-side bullet damage for bots (no client).
        // Connection timeouts: the local client and the in-process server share one main loop, so one
        // long frame (first-time shader compile when a new soldier model appears, ~10 s on a cold cache)
        // made the server drop the local player (ServerConnectionExit -> front end).
        if (mask & (128u | 256u))
        {
            std::string out;
            out += "Server.DebrisClusterEnabled true\r\n"
                   "Server.WaterPhysicsEnabled true\r\n"
                   "Server.IsDesertingAllowed false\r\n"
                   "Server.IsStatsEnabled false\r\n"
                   "Server.IsNetworkStatsEnabled false\r\n"
                   "Server.IsAiEnabled true\r\n"
                   "Server.AILooksIntoCamera false\r\n"
                   "Server.IsDestructionEnabled true\r\n"
                   "Server.IsTreeDestructionEnabled true\r\n"
                   "Server.IsSoldierAnimationEnabled true\r\n"
                   "Server.IsSoldierDetailedCollisionEnabled true\r\n"
                   "Server.DisableCutscenes false";
            if (mask & 256u) out += "\r\nClient.IngameTimeOut 99999\r\nServer.IngameTimeOut 99999";
            if (s.onlineRole == OnlineRole::Host)
                out += "\r\nNetworkSettings.ServerPort 25200";
            else if (s.onlineRole == OnlineRole::Client)
                out += "\r\nClient.ServerIp 10.0.0.2\r\nNetworkSettings.ServerPort 25200";
            applyPatch("Server.DebrisClusterEnabled       true\r\n"
                       "Server.WaterPhysicsEnabled\t\t  true\r\n"
                       "Server.IsDesertingAllowed\t\t  false\r\n"
                       "Server.IsRenderDamageEvents       false\r\n"
                       "Server.IsStatsEnabled             false\r\n"
                       "Server.IsNetworkStatsEnabled      false\r\n"
                       "Server.IsAiEnabled                true\r\n"
                       "Server.AILooksIntoCamera \t\t  false\r\n"
                       "Server.IsDestructionEnabled       true\r\n"
                       "Server.IsTreeDestructionEnabled   true\r\n"
                       "Server.IsSoldierAnimationEnabled  true\r\n"
                       "Server.IsSoldierDetailedCollisionEnabled true\r\n"
                       "Server.DisableCutscenes           false", out);
        }
        // Offline skirmish: every kit/weapon is available without the online persistence service.
        if (mask & 4u)
        applyPatch("Persistence.AllUnlocksAlwaysUnlocked false", "Persistence.AllUnlocksAlwaysUnlocked true");
    }
}
