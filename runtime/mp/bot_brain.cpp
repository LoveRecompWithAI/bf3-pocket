// C++20, runtime/mp/bot_brain.cpp, Linux x86_64 & iOS ARM64
// See bot_brain.h. Everything here is plain arithmetic on the world snapshot: a few microseconds per
// bot per tick (measured by mp::bots::LastTickMicroseconds()).
#include "bot_brain.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <queue>
#include <unordered_map>

namespace mp::brain
{
    namespace
    {
        constexpr float kPi = 3.14159265f;

        struct Tuning
        {
            int   reactionFrames;   // before a newly seen enemy is engaged
            float turnRate;         // max view rotation, radians per frame
            float aimError;         // standing aim error (radians), re-rolled every second
            float fireTolerance;    // fire when the aim error is below this
            int   burstFrames, burstPause;
            float viewDistance;     // metres
            float strafeWhileFiring;
            int   grenadeCooldown;  // frames between grenade throws (0 = never)
        };
        constexpr std::array<Tuning, 4> kTuning = { {
            { 26, 0.07f, 0.12f, 0.10f,  6, 20, 45.f, 0.0f, 0 },   // easy
            { 16, 0.11f, 0.07f, 0.08f,  8, 13, 60.f, 0.4f, 1500 },   // normal
            {  9, 0.16f, 0.035f, 0.06f, 10,  8, 75.f, 0.7f, 900 },  // hard
            {  5, 0.22f, 0.018f, 0.05f, 12,  5, 90.f, 0.9f, 600 },  // veteran
        } };
        int g_difficulty = 1;

        // ---- navigation traces: an undirected waypoint graph with a coarse spatial grid ----------
        struct Graph
        {
            std::vector<Vec3> nodes;
            std::vector<std::vector<uint32_t>> links;
            std::unordered_map<uint64_t, std::vector<uint32_t>> grid;   // 4 m cells
            static uint64_t Cell(const Vec3& p)
            {
                const int32_t cx = int32_t(std::floor(p.x / 4.f)), cz = int32_t(std::floor(p.z / 4.f));
                return (uint64_t(uint32_t(cx)) << 32) | uint32_t(cz);
            }
            int Near(const Vec3& p, float radius) const
            {
                int best = -1; float bd = radius * radius;
                const int32_t cx = int32_t(std::floor(p.x / 4.f)), cz = int32_t(std::floor(p.z / 4.f));
                const int r = int(std::ceil(radius / 4.f));
                for (int dx = -r; dx <= r; ++dx)
                    for (int dz = -r; dz <= r; ++dz)
                    {
                        auto it = grid.find((uint64_t(uint32_t(cx + dx)) << 32) | uint32_t(cz + dz));
                        if (it == grid.end()) continue;
                        for (uint32_t n : it->second)
                        {
                            const Vec3& q = nodes[n];
                            const float d = (q.x - p.x) * (q.x - p.x) + (q.z - p.z) * (q.z - p.z);
                            if (d < bd && std::fabs(q.y - p.y) < 3.f) { bd = d; best = int(n); }
                        }
                    }
                return best;
            }
            uint32_t Add(const Vec3& p)
            {
                nodes.push_back(p); links.emplace_back();
                const uint32_t n = uint32_t(nodes.size() - 1);
                grid[Cell(p)].push_back(n);
                return n;
            }
            void Link(uint32_t a, uint32_t b)
            {
                if (a == b) return;
                if (std::find(links[a].begin(), links[a].end(), b) == links[a].end()) links[a].push_back(b);
                if (std::find(links[b].begin(), links[b].end(), a) == links[b].end()) links[b].push_back(a);
            }
            void Clear() { nodes.clear(); links.clear(); grid.clear(); }
        };
        Graph g_graph;
        std::unordered_map<uint32_t, int> g_lastTraceNode;   // per actor
        std::unordered_map<uint32_t, Vec3> g_lastTracePos;
        constexpr size_t kMaxNodes = 8000;
        std::vector<uint8_t> g_imported;   // per node: 1 = from an imported path file (never saved)
        struct Objective { char name[8]; Vec3 pos; };
        std::vector<Objective> g_objectives;
        bool g_objectivePlay = false;

        float Dist2D(const Vec3& a, const Vec3& b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.z - b.z) * (a.z - b.z)); }
        float WrapPi(float a) { while (a > kPi) a -= 2 * kPi; while (a < -kPi) a += 2 * kPi; return a; }
        float YawTo(const Vec3& from, const Vec3& to) { return std::atan2(to.x - from.x, to.z - from.z); }   // forward = (sin yaw, cos yaw)

        // A* over the trace graph; returns node indices from start to goal (empty if unreachable).
        std::vector<uint32_t> Path(int start, int goal)
        {
            std::vector<uint32_t> out;
            if (start < 0 || goal < 0) return out;
            const size_t n = g_graph.nodes.size();
            std::vector<float> g(n, 1e30f);
            std::vector<int> from(n, -1);
            using Q = std::pair<float, uint32_t>;
            std::priority_queue<Q, std::vector<Q>, std::greater<Q>> open;
            g[size_t(start)] = 0; open.push({ 0, uint32_t(start) });
            int expanded = 0;
            while (!open.empty() && expanded++ < 4000)
            {
                const uint32_t cur = open.top().second; open.pop();
                if (int(cur) == goal) break;
                for (uint32_t nb : g_graph.links[cur])
                {
                    const float ng = g[cur] + Dist2D(g_graph.nodes[cur], g_graph.nodes[nb]);
                    if (ng < g[nb]) { g[nb] = ng; from[nb] = int(cur); open.push({ ng + Dist2D(g_graph.nodes[nb], g_graph.nodes[size_t(goal)]), nb }); }
                }
            }
            if (from[size_t(goal)] < 0 && goal != start) return out;
            for (int c = goal; c >= 0; c = from[size_t(c)]) { out.push_back(uint32_t(c)); if (c == start) break; }
            std::reverse(out.begin(), out.end());
            return out;
        }

        // ---- per-bot state --------------------------------------------------------------------------
        struct Mind
        {
            uint32_t rng = 0x9E3779B9u;
            uint32_t target = 0;
            uint64_t targetSeen = 0;
            float    aimNoise = 0; uint64_t noiseAt = 0;
            float    viewYaw = 0, viewPitch = 0; bool viewInit = false;
            int      burst = 0, pause = 0;
            float    strafe = 0; uint64_t strafeAt = 0;
            Vec3     progressPos; uint64_t progressAt = 0; int stuck = 0;
            uint64_t unstickUntil = 0; float unstickYaw = 0; float unstickStrafe = 0;
            std::vector<uint32_t> path; size_t pathStep = 0; uint64_t pathAt = 0; uint32_t pathGoalId = 0;
            uint32_t roamGoal = 0; uint64_t roamAt = 0;
            uint64_t reloadAt = 0;
            uint64_t grenadeAt = 0; int grenadeHold = 0;   // next allowed throw, frames left pressing the key
            // No line-of-sight test is available, so a fight that goes nowhere (target still alive after
            // several seconds of fire: a wall in between) marks that target "blocked" for a while; the
            // bot then moves toward it instead of shooting the wall.
            uint64_t engagedSince = 0; uint32_t blocked = 0; uint64_t blockedUntil = 0;
            // Real engine LOS cache (re-checked every 6 frames = 0.2 s, staggered per bot) + 3 s target memory.
            uint64_t losAt = 0; uint32_t losTarget = 0; bool losClear = false;
            Vec3 lastSeenPos; uint64_t lastSeenAt = 0;
            Vec3 home; float leash = 0;
            int objective = -1; uint64_t objectiveUntil = 0;   // assigned capture point and when to rethink
            float flank = 0;   // detour side (-1/+1) while a target is blocked
            // goal progress: no metre gained toward the goal for 10 s -> wander for a few seconds
            float goalBest = 1e9f; uint64_t goalBestAt = 0; uint32_t goalBestId = 0;
            uint64_t wanderUntil = 0; float wanderYaw = 0;
        };
        std::unordered_map<uint32_t, Mind> g_minds;
        std::function<bool(const Vec3&, const Vec3&, const Vec3&)> g_sightCheck;

        float Rand01(Mind& m) { m.rng ^= m.rng << 13; m.rng ^= m.rng >> 17; m.rng ^= m.rng << 5; return float(m.rng & 0xFFFFFF) / float(0x1000000); }
    }

    void Configure(int difficulty) { g_difficulty = std::clamp(difficulty, 0, 3); }
    void SetSightCheck(std::function<bool(const Vec3&, const Vec3&, const Vec3&)> fn) { g_sightCheck = std::move(fn); }

    void SetLeash(uint32_t id, const Vec3& home, float radius) { Mind& m = g_minds[id]; m.home = home; m.leash = radius; }

    void RecordTrace(const Actor& a, uint64_t)
    {
        if (!a.alive || g_graph.nodes.size() >= kMaxNodes) return;
        auto last = g_lastTracePos.find(a.id);
        if (last != g_lastTracePos.end())
        {
            const float step = Dist2D(last->second, a.pos);
            if (step < 3.5f) return;                                      // sample every ~4 m
            if (step > 9.f || std::fabs(last->second.y - a.pos.y) > 4.f)   // respawn / teleport / fall
            { g_lastTracePos[a.id] = a.pos; g_lastTraceNode.erase(a.id); return; }
        }
        g_lastTracePos[a.id] = a.pos;
        int node = g_graph.Near(a.pos, 2.5f);
        if (node < 0) node = int(g_graph.Add(a.pos));
        auto prev = g_lastTraceNode.find(a.id);
        if (prev != g_lastTraceNode.end()) g_graph.Link(uint32_t(prev->second), uint32_t(node));
        g_lastTraceNode[a.id] = node;
    }

    size_t TraceNodeCount() { return g_graph.nodes.size(); }

    size_t ObjectiveCount() { return g_objectives.size(); }
    void SetObjectivePlay(bool on) { g_objectivePlay = on; }

    size_t ImportWaypointPaths(const std::string& path)
    {
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return 0;
        const size_t before = g_graph.nodes.size();
        std::unordered_map<uint64_t, uint32_t> byKey;   // (path << 32 | point) -> node
        std::vector<std::pair<uint32_t, uint64_t>> pending;   // node -> linked (path, point)
        std::unordered_map<long, std::string> pathObjective;   // path -> capture point letter
        std::unordered_map<long, std::pair<Vec3, int>> pathSum;
        auto key = [](long a, long b) { return (uint64_t(uint32_t(a)) << 32) | uint32_t(b); };
        char line[4096];
        long lastPath = -1; int lastNode = -1;
        while (std::fgets(line, sizeof(line), f) && g_graph.nodes.size() < kMaxNodes)
        {
            long pathIdx = 0, pointIdx = 0; float x = 0, y = 0, z = 0;
            if (std::sscanf(line, "%ld;%ld;%f;%f;%f", &pathIdx, &pointIdx, &x, &y, &z) != 5) continue;   // header / junk
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) continue;
            const uint32_t n = g_graph.Add({ x, y, z });
            if (g_imported.size() < g_graph.nodes.size()) g_imported.resize(g_graph.nodes.size(), 0);
            g_imported[n] = 1;
            byKey[key(pathIdx, pointIdx)] = n;
            if (pathIdx == lastPath && lastNode >= 0 && Dist2D(g_graph.nodes[uint32_t(lastNode)], { x, y, z }) < 12.f)
                g_graph.Link(uint32_t(lastNode), n);
            lastPath = pathIdx; lastNode = int(n);
            { auto& acc = pathSum[pathIdx]; acc.first.x += x; acc.first.y += y; acc.first.z += z; ++acc.second; }
            // a path tagged with a single capture point name: "Objectives":["a"]
            if (const char* o = std::strstr(line, "\"Objectives\":[\""))
            {
                o += std::strlen("\"Objectives\":[\"");
                std::string name;
                while (*o && *o != '"' && name.size() < 4) name += char(std::tolower(uint8_t(*o++)));
                if (*o == '"' && !name.empty() && name.size() <= 2 && std::isalpha(uint8_t(name[0]))) pathObjective[pathIdx] = name;
            }
            // explicit links: every [a,b] pair after "Links"
            if (const char* l = std::strstr(line, "\"Links\""))
                for (const char* c = l; (c = std::strchr(c, '[')) != nullptr; )
                {
                    long a = 0, b = 0;
                    if (std::sscanf(c, "[%ld,%ld]", &a, &b) == 2) pending.push_back({ n, key(a, b) });
                    ++c;
                }
        }
        std::fclose(f);
        for (const auto& [n, k] : pending)
            if (auto it = byKey.find(k); it != byKey.end() && it->second < g_graph.nodes.size()) g_graph.Link(n, it->second);
        for (const auto& [p, name] : pathObjective)
        {
            const auto it = pathSum.find(p);
            if (it == pathSum.end() || it->second.second == 0) continue;
            const float k = 1.f / float(it->second.second);
            bool known = false;
            for (const Objective& o : g_objectives) known |= name == o.name;
            if (known) continue;
            Objective o{};
            std::snprintf(o.name, sizeof(o.name), "%s", name.c_str());
            o.pos = { it->second.first.x * k, it->second.first.y * k, it->second.first.z * k };
            g_objectives.push_back(o);
            std::fprintf(stderr, "[brain] objective %s at (%.0f, %.0f, %.0f)\n", o.name, o.pos.x, o.pos.y, o.pos.z);
        }
        // stitch imported paths to the recorded traces (same floor, within 3 m)
        for (uint32_t n = uint32_t(before); n < g_graph.nodes.size() && before > 0; ++n)
        {
            const Vec3& p = g_graph.nodes[n];
            int best = -1; float bd = 9.f;
            for (uint32_t m = 0; m < uint32_t(before); ++m)
            {
                const Vec3& q = g_graph.nodes[m];
                const float d = (q.x - p.x) * (q.x - p.x) + (q.z - p.z) * (q.z - p.z);
                if (d < bd && std::fabs(q.y - p.y) < 1.5f) { bd = d; best = int(m); }
            }
            if (best >= 0) g_graph.Link(n, uint32_t(best));
        }
        return g_graph.nodes.size() - before;
    }

    bool SaveTraces(const std::string& path)
    {
        // only the traces recorded in play; nodes imported from a path file are re-read at load
        const size_t total = g_graph.nodes.size();
        auto imported = [&](size_t i) { return i < g_imported.size() && g_imported[i]; };
        std::vector<int> remap(total, -1);
        uint32_t kept = 0;
        for (size_t i = 0; i < total; ++i) if (!imported(i)) remap[i] = int(kept++);
        FILE* f = std::fopen((path + ".part").c_str(), "wb");
        if (!f) return false;
        const uint32_t hdr[3] = { 0x4E334642u /* 'BF3N' */, 1u, kept };
        bool ok = std::fwrite(hdr, sizeof(hdr), 1, f) == 1;
        for (size_t i = 0; i < total; ++i) if (remap[i] >= 0) ok &= std::fwrite(&g_graph.nodes[i], sizeof(Vec3), 1, f) == 1;
        for (size_t i = 0; i < total; ++i)
        {
            if (remap[i] < 0) continue;
            std::vector<uint32_t> l;
            for (uint32_t b : g_graph.links[i]) if (remap[b] >= 0 && l.size() < 63) l.push_back(uint32_t(remap[b]));
            const uint32_t n = uint32_t(l.size());
            ok &= std::fwrite(&n, 4, 1, f) == 1;
            if (n) ok &= std::fwrite(l.data(), 4, n, f) == n;
        }
        std::fclose(f);
        return ok && std::rename((path + ".part").c_str(), path.c_str()) == 0;
    }

    bool LoadTraces(const std::string& path)
    {
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        uint32_t hdr[3];
        bool ok = std::fread(hdr, sizeof(hdr), 1, f) == 1 && hdr[0] == 0x4E334642u && hdr[1] == 1u && hdr[2] <= kMaxNodes;
        Graph g;
        for (uint32_t i = 0; ok && i < hdr[2]; ++i) { Vec3 p; ok = std::fread(&p, sizeof(p), 1, f) == 1; if (ok) g.Add(p); }
        for (uint32_t i = 0; ok && i < hdr[2]; ++i)
        {
            uint32_t n = 0; ok = std::fread(&n, 4, 1, f) == 1 && n < 64;
            std::vector<uint32_t> l(n);
            if (ok && n) ok = std::fread(l.data(), 4, n, f) == n;
            for (uint32_t b : l) if (ok && b < hdr[2]) g.Link(i, b);
        }
        std::fclose(f);
        if (ok) { g_graph = std::move(g); g_imported.assign(g_graph.nodes.size(), 0); }
        return ok;
    }

    void Think(const Actor& self, const std::vector<Actor>& world, uint64_t frame, float* L,
               float& aimYaw, float& aimPitch)
    {
        const Tuning& t = kTuning[size_t(g_difficulty)];
        Mind& m = g_minds[self.id];
        if (m.rng == 0x9E3779B9u) m.rng ^= self.id * 2654435761u;
        if (!m.viewInit) { m.viewYaw = self.yaw; m.viewPitch = 0; m.viewInit = true; }
        // Turns the view toward an absolute yaw/pitch at the difficulty's rotation speed.
        auto look = [&](float yaw, float pitch, float rate) {
            const float dy = WrapPi(yaw - m.viewYaw);
            m.viewYaw += std::clamp(dy, -rate, rate);
            m.viewPitch += std::clamp(pitch - m.viewPitch, -rate, rate);
            m.viewPitch = std::clamp(m.viewPitch, -1.2f, 1.2f);
        };
        auto publish = [&]() { aimYaw = m.viewYaw; aimPitch = m.viewPitch; };

        // ---- perception: nearest living enemy within view distance and field of view ------------
        // Same floor only (the vertical gap allowed grows slowly with distance for slopes and stairs):
        // multi-level maps (metro stations) otherwise put enemies "in sight" through a ceiling.
        const Actor* best = nullptr; float bestD = t.viewDistance;
        const Actor* nearestAny = nullptr; float nearestAnyCost = 1e9f;
        for (const Actor& a : world)
        {
            if (!a.alive || a.team == self.team || a.id == self.id) continue;
            const float d = Dist2D(self.pos, a.pos);
            const float dy = std::fabs(a.pos.y - self.pos.y);
            const bool sameFloor = dy < 1.8f + d * 0.05f;
            // movement goal: nearest by path-ish cost; an enemy straight above/below is no goal
            const float cost = d + 3.f * dy;
            if ((sameFloor || d > 6.f) && cost < nearestAnyCost) { nearestAnyCost = cost; nearestAny = &a; }
            if (a.id == m.blocked && frame < m.blockedUntil) continue;
            if (d > bestD || !sameFloor) continue;
            const float off = std::fabs(WrapPi(YawTo(self.pos, a.pos) - self.yaw));
            const bool engaged = m.target == a.id;
            if (!engaged && off > 1.25f && d > 8.f) continue;   // ~70 degrees each side, or very close
            if (g_sightCheck)
            {
                bool visible = (m.losTarget == a.id && frame < m.losAt + 6) ? m.losClear : false;
                if (m.losTarget != a.id || frame >= m.losAt + 6)
                {
                    const Vec3 eye = { self.pos.x, self.pos.y + 1.6f, self.pos.z };
                    const Vec3 torso = { a.pos.x, a.pos.y + 1.1f, a.pos.z };
                    const Vec3 head = { a.pos.x, a.pos.y + 1.65f, a.pos.z };
                    visible = g_sightCheck(eye, torso, head);
                    if (engaged || visible) { m.losTarget = a.id; m.losAt = frame; m.losClear = visible; }
                }
                if (!visible) continue;
            }
            bestD = d; best = &a;
        }
        if (best) { m.lastSeenPos = best->pos; m.lastSeenAt = frame; }
        if (!best) m.target = 0;
        else if (best->id != m.target) { m.target = best->id; m.targetSeen = frame; m.engagedSince = 0; }

        if (frame >= m.noiseAt) { m.aimNoise = (Rand01(m) * 2 - 1) * t.aimError; m.noiseAt = frame + 30; }

        // ---- combat ----------------------------------------------------------------------------------
        if (best && frame >= m.targetSeen + uint64_t(t.reactionFrames))
        {
            if (!m.engagedSince) m.engagedSince = frame;
            if (frame > m.engagedSince + 150)   // 5 s of fire and the target still stands: blocked
            {
                m.blocked = best->id; m.blockedUntil = frame + 300; m.target = 0; m.engagedSince = 0;
                m.flank = Rand01(m) < 0.5f ? -1.f : 1.f;
                m.pathAt = 0;
            }
        }
        if (best && m.target && frame >= m.targetSeen + uint64_t(t.reactionFrames))
        {
            // chest height: target feet +1.2 m, own eyes +1.6 m
            const float pitch = std::atan2((best->pos.y + 1.2f) - (self.pos.y + 1.6f), std::max(bestD, 2.5f));
            look(YawTo(self.pos, best->pos) + m.aimNoise, pitch, t.turnRate);
            publish();
            const float err = WrapPi(YawTo(self.pos, best->pos) - m.viewYaw);
            if (std::fabs(err) < t.fireTolerance + 0.35f / std::max(bestD, 1.f))
            {
                if (m.pause > 0) --m.pause;
                else { L[kFire] = 1.f; if (++m.burst >= t.burstFrames) { m.burst = 0; m.pause = t.burstPause; } }
            }
            if (frame >= m.strafeAt)
            {
                m.strafe = Rand01(m) < t.strafeWhileFiring ? (Rand01(m) < 0.5f ? -0.7f : 0.7f) : 0.f;
                m.strafeAt = frame + 20 + uint64_t(Rand01(m) * 40);
            }
            // grenade at mid range after the cooldown (lob pitch is uncalibrated); melee when touching
            if (m.grenadeHold > 0) { L[kThrowGrenade] = 1.f; --m.grenadeHold; aimPitch = std::min(aimPitch + 0.30f, 1.2f); }
            else if (t.grenadeCooldown && frame >= m.grenadeAt && bestD > 12.f && bestD < 32.f && Rand01(m) < 0.02f)
            { m.grenadeHold = 3; m.grenadeAt = frame + uint64_t(t.grenadeCooldown); }
            if (bestD < 1.6f) L[kMelee] = 1.f;
            L[kStrafe] = m.strafe;
            L[kThrottle] = bestD > 25.f ? 0.6f : (bestD < 2.f ? -0.6f : 0.f);   // close in on far targets, back off when touching
            if (m.leash > 0 && L[kThrottle] > 0 && Dist2D(self.pos, m.home) > m.leash * 0.8f) L[kThrottle] = 0;
            m.reloadAt = frame + 90;
            m.progressAt = frame; m.progressPos = self.pos;   // not stuck while fighting
            return;
        }
        if (best && m.target) { look(YawTo(self.pos, best->pos), 0.f, t.turnRate * 0.5f); publish(); return; } // reacting

        // ---- movement: toward the nearest enemy, along traces when the graph knows the way ------------
        Vec3 goal = self.pos;
        uint32_t goalId = 0;
        const bool playObjective = g_objectivePlay && !g_objectives.empty() && (!nearestAny || nearestAnyCost > 45.f);
        if (playObjective)
        {
            if (m.objective < 0 || frame >= m.objectiveUntil || size_t(m.objective) >= g_objectives.size())
            {
                m.objective = int(Rand01(m) * float(g_objectives.size())) % int(g_objectives.size());
                m.objectiveUntil = frame + 30 * (40 + uint64_t(Rand01(m) * 40));   // 40-80 s per objective
            }
            const Objective& o = g_objectives[size_t(m.objective)];
            goal = o.pos; goalId = 0x10000000u | uint32_t(m.objective);
            if (Dist2D(self.pos, o.pos) < 6.f && std::fabs(self.pos.y - o.pos.y) < 3.f)   // on the point: hold it
            {
                if (frame % 90 == 0) m.wanderYaw = YawTo(self.pos, nearestAny ? nearestAny->pos : o.pos) + (Rand01(m) - 0.5f) * 2.f;
                look(m.wanderYaw, 0.f, 0.06f);
                publish();
                return;
            }
        }
        else if (nearestAny)
        {
            goal = nearestAny->pos; goalId = nearestAny->id;
            if (nearestAny->id == m.blocked && frame < m.blockedUntil)
            {
                // go around the obstacle: a point beside the target, off the direct line
                const float dx = goal.x - self.pos.x, dz = goal.z - self.pos.z;
                const float len = std::max(std::sqrt(dx * dx + dz * dz), 1.f);
                const float side = std::min(15.f, len * 0.7f) * m.flank;
                goal = { self.pos.x + dx * 0.6f - dz / len * side, goal.y, self.pos.z + dz * 0.6f + dx / len * side };
                goalId = 0x20000000u | uint32_t(m.flank > 0);
            }
        }
        else if (!g_graph.nodes.empty())
        {
            if (frame >= m.roamAt || m.roamGoal >= g_graph.nodes.size())
            { m.roamGoal = uint32_t(Rand01(m) * float(g_graph.nodes.size())) % uint32_t(g_graph.nodes.size()); m.roamAt = frame + 600; }
            goal = g_graph.nodes[m.roamGoal]; goalId = 0x80000000u | m.roamGoal;
        }

        if (m.leash > 0)   // stay inside the leash: aim for the point of the circle nearest the goal
        {
            const float gd = Dist2D(m.home, goal);
            const float r = m.leash * 0.8f;
            if (gd > r)
            {
                const float k = r / gd;
                goal = { m.home.x + (goal.x - m.home.x) * k, goal.y, m.home.z + (goal.z - m.home.z) * k };
                goalId = 0x40000000u;
                if (Dist2D(self.pos, goal) < 4.f)   // at the edge: hold, watch the threat direction
                {
                    look(YawTo(self.pos, nearestAny ? nearestAny->pos : goal), 0.f, 0.08f);
                    publish();
                    return;
                }
            }
        }
        Vec3 steer = goal;
        if (g_graph.nodes.size() > 4)
        {
            if (frame >= m.pathAt || goalId != m.pathGoalId)
            {
                m.path = Path(g_graph.Near(self.pos, 12.f), g_graph.Near(goal, 20.f));
                m.pathStep = 0; m.pathAt = frame + 60; m.pathGoalId = goalId;
            }
            while (m.pathStep < m.path.size() && Dist2D(self.pos, g_graph.nodes[m.path[m.pathStep]]) < 2.5f) ++m.pathStep;
            if (m.pathStep < m.path.size()) steer = g_graph.nodes[m.path[m.pathStep]];
        }

        // no progress toward the goal for 10 s (wall, ledge, other floor): explore a random heading
        {
            const float gd = Dist2D(self.pos, goal) + 3.f * std::fabs(goal.y - self.pos.y);
            // the trace graph knows no way there (goal on another floor or in another component): give up
            // sooner and explore longer; whatever is discovered is recorded and saved with the map
            const bool noKnownWay = m.path.empty() && std::fabs(goal.y - self.pos.y) > 2.5f;
            if (goalId != m.goalBestId) { m.goalBestId = goalId; m.goalBest = gd; m.goalBestAt = frame; }
            else if (gd < m.goalBest - 2.f) { m.goalBest = gd; m.goalBestAt = frame; }
            else if (frame > m.goalBestAt + (noKnownWay ? 150u : 300u) && frame >= m.wanderUntil)
            {
                m.wanderUntil = frame + (noKnownWay ? 150 + uint64_t(Rand01(m) * 300) : 150 + uint64_t(Rand01(m) * 150));
                m.wanderYaw = YawTo(self.pos, goal) + (Rand01(m) < 0.5f ? -1.f : 1.f) * (0.9f + Rand01(m) * 1.4f);
                m.goalBestAt = m.wanderUntil; m.goalBest = 1e9f;
            }
        }
        if (frame < m.wanderUntil && (m.leash <= 0 || Dist2D(self.pos, m.home) < m.leash * 0.8f))
        {
            look(m.wanderYaw, 0.f, 0.12f);
            publish();
            L[kThrottle] = 1.f;
            L[kSprint] = 1.f;
            if (frame >= m.progressAt + 30)
            {
                if (Dist2D(self.pos, m.progressPos) < 0.8f) m.wanderYaw += (Rand01(m) < 0.5f ? -1.f : 1.f) * 1.2f;   // hit a wall: turn
                m.progressPos = self.pos; m.progressAt = frame;
            }
            if (frame % 45 == 0 && Rand01(m) < 0.3f) L[kJump] = 1.f;
            return;
        }

        // stuck detection: no progress for a second while pushing forward -> jump, sidestep, turn away
        if (frame >= m.progressAt + 30)
        {
            const bool moved = Dist2D(self.pos, m.progressPos) > 0.8f;
            m.stuck = moved ? 0 : m.stuck + 1;
            m.progressPos = self.pos; m.progressAt = frame;
            if (m.stuck >= 2)
            {
                m.unstickUntil = frame + 25;
                m.unstickYaw = (Rand01(m) < 0.5f ? -1.f : 1.f) * (0.8f + Rand01(m) * 1.2f);
                m.unstickStrafe = Rand01(m) < 0.5f ? -1.f : 1.f;
                m.stuck = 0;
                if (m.pathStep + 1 < m.path.size()) ++m.pathStep;   // give up on this waypoint
            }
        }
        if (frame < m.unstickUntil)
        {
            L[kThrottle] = 0.6f; L[kStrafe] = m.unstickStrafe;
            look(m.viewYaw + m.unstickYaw * 0.06f, 0.f, 0.12f);
            publish();
            if (frame + 20 > m.unstickUntil) L[kJump] = 1.f;
            return;
        }

        look(YawTo(self.pos, steer), 0.f, 0.12f);
        publish();
        const float err = WrapPi(YawTo(self.pos, steer) - m.viewYaw);
        const float dist = Dist2D(self.pos, steer);
        L[kThrottle] = std::fabs(err) < 1.0f ? 1.f : 0.25f;
        if (dist > 20.f && std::fabs(err) < 0.4f) L[kSprint] = 1.f;
        if (frame >= m.reloadAt && frame < m.reloadAt + 3) L[kReload] = 1.f;
    }

    void Forget(uint32_t id)
    {
        g_minds.erase(id);
        g_lastTraceNode.erase(id);
        g_lastTracePos.erase(id);
    }

    void ForgetAll()
    {
        // level gone: its graph (already saved by the caller), imports and objectives too
        g_graph = Graph{};
        g_imported.clear();
        g_objectives.clear();
        g_objectivePlay = false;
        g_minds.clear();
        g_lastTraceNode.clear();
        g_lastTracePos.clear();
    }
}
