// C++20, runtime/mp/bot_brain.h, Linux x86_64 & iOS ARM64
// Bot decision making for the offline multiplayer mode: perception from a per-tick world snapshot,
// target selection and aiming, trace-based navigation, difficulty levels. Original implementation for
// this port; the behaviour design (bots following recorded traces/waypoints, tunable difficulty) is
// inspired by the ideas of the fun-bots mod (github.com/Joe91/fun-bots). No code or data from it is used.
// Pure C++: no guest memory access, so it can be unit-tested on the host.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mp::brain
{
    struct Vec3 { float x = 0, y = 0, z = 0; };

    struct Actor
    {
        uint32_t id = 0;        // ServerPlayer address (stable while the player exists)
        int      team = 0;      // 1 US, 2 RU
        bool     alive = false;
        bool     human = false;
        Vec3     pos;           // soldier world position (feet)
        float    yaw = 0;       // radians; walking forward moves along (x, z) = (sin yaw, cos yaw)
    };

    // EntryInputAction indices used by the bots (engine enum order).
    enum Action : int
    {
        kThrottle = 0, kStrafe = 1, kYaw = 4, kPitch = 5, kFire = 7, kJump = 12, kChangePose = 13,
        kReload = 15, kMelee = 30, kThrowGrenade = 31, kSprint = 32, kActionCount = 68
        // Indices derived from the engine's EIA name table (strings are stored in reverse enum order in
        // the main image: EIAThrottle=0 ... EIAFire=7, EIAJump=12, EIAReload=15, EIASprint=32 all match
        // the values measured on the human player's input array); kMelee/kThrowGrenade follow from the
        // same ordering and are not yet confirmed by an in-game press.
    };

    void Configure(int difficulty);                       // 0 easy .. 3 veteran
    // Optional engine line-of-sight callback: returns true if fromEye can see toTorso or toHead.
    void SetSightCheck(std::function<bool(const Vec3& fromEye, const Vec3& toTorso, const Vec3& toHead)> fn);
    // Decides one bot's input for this tick. `world` holds every player (bots and the human).
    // levels: EntryInputAction levels; aimYaw/aimPitch: absolute view angles (radians, soldier yaw
    // convention) the bot should look at this frame.
    void Think(const Actor& self, const std::vector<Actor>& world, uint64_t frame, float* levels,
               float& aimYaw, float& aimPitch);
    // Keeps a bot within `radius` metres of `home` for this life (Rush defenders: leaving the combat
    // area kills a soldier after a few seconds). radius 0 removes the leash.
    void SetLeash(uint32_t id, const Vec3& home, float radius);
    void Forget(uint32_t id);                             // bot died: drop its per-life state
    void ForgetAll();

    // Navigation traces (waypoint graph). Recorded from every moving soldier, persisted per map.
    void RecordTrace(const Actor& a, uint64_t frame);
    bool LoadTraces(const std::string& path);
    bool SaveTraces(const std::string& path);
    size_t TraceNodeCount();
    // Imports a user-supplied waypoint path file (the semicolon-separated text layout used by the
    // fun-bots mod's per-map files: path;point;x;y;z;input;json with optional "Links":[[path,point],..]).
    // Nothing of that project ships with this port: the reader only understands the layout, the file
    // comes from the user's own data folder. Points become graph nodes, consecutive points of a path
    // and explicit links become edges, and every imported node is joined to recorded traces nearby.
    // Returns the number of nodes added (0 if the file is missing or unreadable).
    size_t ImportWaypointPaths(const std::string& path);
    // Objectives found in imported path files (paths tagged with a capture point letter, e.g. "a"):
    // approximate capture point positions. With objective play on (Conquest), bots with no enemy
    // close by head for an assigned objective and hold it for a while.
    size_t ObjectiveCount();
    void SetObjectivePlay(bool on);
}
