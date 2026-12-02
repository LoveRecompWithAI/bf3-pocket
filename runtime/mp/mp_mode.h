// C++20, runtime/mp/mp_mode.h, Linux x86_64 & iOS ARM64
// Offline local multiplayer session ("skirmish vs bots"). Configured once before boot through
// environment variables (the iOS launcher sets them from its menu; on Linux they come from the
// shell), so campaign boots are untouched when BF3_MP is not set.
//
//   BF3_MP=1                 enable the mode
//   BF3_MP_ROOT=<dir>        extracted Disc 1 data (overlay searched after the game root)
//   BF3_MP_LEVEL=MP_Subway   level key (Data/Xenon/Levels/<key>)
//   BF3_MP_MODE=tdm|conquest|sqdm|rush
//   BF3_MP_BOTS=<n>          bots in total (both teams), clamped to kMaxBots
//   BF3_MP_DIFFICULTY=0..3   easy / normal / hard / veteran
//   BF3_MP_SCORE=<n>         kills (TDM/SQDM) or tickets (Conquest/Rush); 0 = mode default
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace mp
{
    enum class GameMode : int { TeamDeathmatch = 0, Conquest = 1, SquadDeathmatch = 2, Rush = 3 };
    enum class OnlineRole : int { Offline = 0, Host = 1, Client = 2 };

    constexpr int kMaxBots = 15;   // + the local player = 16 soldiers, keeps the 30 FPS budget

    struct Session
    {
        bool        active = false;
        OnlineRole  onlineRole = OnlineRole::Offline;
        std::string level;          // "MP_Subway"
        GameMode    mode = GameMode::TeamDeathmatch;
        int         bots = 7;
        int         difficulty = 1;
        int         scoreLimit = 0;
        std::filesystem::path dataRoot;
    };

    // Reads the environment once; later calls return the cached session.
    const Session& Current();
    inline bool Active() { return Current().active; }

    // Frostbite sub-world inclusion value for the mode, e.g. "TeamDeathMatch0".
    const char* LayerName(GameMode mode);
    const char* DisplayName(GameMode mode);
    int DefaultScoreLimit(GameMode mode);

    // Changes whenever the session changes, so cached patched initfs copies are rebuilt.
    uint32_t ConfigHash();

    // BF3_MP_DIRECT=1: boot straight into the level ("-level"); default goes through the front end
    // and switches level once it is loaded (the proven campaign transition path).
    bool DirectBoot();
    // Online backend forced for offline sessions (Backend_Lan unless BF3_MP_BACKEND overrides it).
    const char* BackendName();

    // Extra guest command-line arguments ("-level Levels/X/X").
    std::string CommandLineExtra();

    // Set by bf3_mp_request_main_menu(); consumed on the main guest thread.
    extern std::atomic<bool> g_mainMenuRequested;

    // Same-length rewrites of the decrypted boot settings (see kernel/files.cpp).
    using PatchFn = std::function<void(const char* anchor, const std::string& replacement)>;
    void PatchStartupSettings(const PatchFn& applyPatch);
}
