// C++20, runtime/mp/lua_host.h, Linux x86_64 & iOS ARM64
// Embedded Lua 5.4 (interpreter only) that runs the fun-bots scripts unmodified, on top of a Venice
// Unleashed API compatibility layer (see lua_vu_compat.cpp). Pure host code: no guest memory access.
// Engine access goes through the `Engine` table of callbacks, filled in by the game integration.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mp::lua
{
    struct Paths
    {
        std::string extRoot;      // fun-bots "ext" folder (contains Server/ Shared/ Client/)
        std::string dataRoot;     // writable folder for the settings database / extra files
        std::string levelName;    // e.g. "MP_Subway" (SharedUtils:GetLevelName)
        std::string gameMode;     // VU game mode / layer name, e.g. "TeamDeathMatch0", "ConquestSmall0"
        std::string mapRoot;      // fun-bots "mapfiles" folder (<level>_<gamemode>.map, ';'-separated rows)
        int bots = -1;            // total bots wanted (menu, 0..15); -1 keeps the mod's own default
        int difficulty = -1;      // 0 easy .. 3 veteran; -1 keeps the mod's own default
    };

    // One player as seen by the scripts this tick. yaw: the soldier's heading in the port's convention
    // (forward = (sin yaw, cos yaw) in x,z); the aiming value the engine takes is -yaw (see bots.cpp).
    struct PlayerSnapshot
    {
        uint32_t id = 0;
        std::string name;
        int  team = 0;          // 1 US, 2 RU (VU TeamId.Team1/Team2)
        bool human = false;
        bool alive = false;
        float x = 0, y = 0, z = 0, yaw = 0;
    };

    // Engine services the VU layer calls. Any callback may be empty (the call then does nothing).
    struct EngineApi
    {
        std::function<void(std::vector<PlayerSnapshot>&)> players;
        std::function<uint32_t(const std::string& name, int team)> create_bot;   // 0 = refused
        // Spawns bot at custom (x,y,z,yaw) when hasTransform is true, else at team HQ spawn.
        std::function<bool(uint32_t id, bool hasTransform, float x, float y, float z, float yaw)> spawn;
        // levels[i] = EntryInputAction i; aimYaw/aimPitch: raw authoritative aiming values
        std::function<void(uint32_t id, const float* levels, int count, float aimYaw, float aimPitch)> set_input;
        std::function<void(uint32_t id, int team)> set_team;
        std::function<void(uint32_t id)> kill;
        std::function<void(uint32_t id)> destroy_bot;
        std::function<int(int team)> tickets;                                     // -1 unknown
        // One raycast hit from the engine's Havok server raycast.
        struct RayHit
        {
            float px = 0, py = 0, pz = 0;
            float nx = 0, ny = 0, nz = 0;
            float fraction = 1.0f;
            uint32_t materialFlags = 0;   // MaterialContainerPair::flagsAndIndex (top byte = MaterialFlags)
            uint32_t rigidBody = 0;       // guest pointer to hit rigid body (0 if none)
        };
        // Collision/detailed raycast: up to maxHits (<= 5) hits nearest first.
        // Returns the hit count, -1 if unavailable.
        std::function<int(const float* from, const float* to, int maxHits,
                          uint32_t materialFlags, uint32_t rayCastFlags, bool detailed, RayHit* out)> raycast;
        struct SimEvent
        {
            uint8_t  kind = 0;   // 1 = damage (a=victimId, b=giverId), 2 = gunfire (a=shooterId)
            uint32_t a = 0;
            uint32_t b = 0;
        };
        std::function<void(std::vector<SimEvent>&)> poll_events;
    };
    void SetEngine(const EngineApi& api);   // before Init()

    bool Init(const Paths& paths);          // creates the state, installs the VU layer, loads Server/__init__
    void Shutdown();
    bool Running();
    // Dispatches a VU event by name to every subscriber, with numeric/string args.
    void Dispatch(const char* event);
    void LevelLoaded();                     // fires Level:Loaded (level/mode from Paths)
    void Tick(float deltaSeconds);          // Engine:Update then UpdateManager:Update
    const std::string& LastError();
    // Every VU API name the scripts touched that the layer does not implement yet ("Name:method").
    std::vector<std::string> Unresolved();
    // Diagnostic: runs a Lua chunk in the state (returns false and sets LastError on failure).
    bool Eval(const char* chunk);
}
