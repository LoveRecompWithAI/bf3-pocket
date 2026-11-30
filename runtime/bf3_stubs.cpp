// BF3 replacements for MW2-specific hooks (console, menu, signin, image_move, player, d3d_hooks).
#include <ppc_recomp_shared.h>
#include "console.h"
#include "engine.h"
#include "field_of_view.h"
#include "image_move.h"
#include "player.h"
#include "signin.h"
#include "menu/menu.h"
#include "gpu/internal.h"
#include "kernel/kernel.h"

namespace console
{
    void RunNow(const char*) {}
    void Place(const char*) {}
    void Pump(PPCContext&, uint8_t*) {}
}

namespace engine
{
#if MW2_DIAGNOSTICS
    void ReportPredicateWaits() {}
#endif
}

namespace fov
{
    double Current() { return 70.0; }
    void Set(double) {}
}

namespace imagepool
{
    bool CopiesWaiting() { return false; }
    void AtDraw(uint32_t, uint64_t) {}
    void AtFrameEnd(uint64_t) {}
    void DescribeMovesAround(uint32_t, uint32_t, uint64_t, char* out, size_t bytes)
    {
        if (out && bytes) out[0] = '\0';
    }
    void Report() {}
}

namespace player
{
#if MW2_DIAGNOSTICS
    bool Wanted() { return false; }
    bool Locate(Where&) { return false; }
    bool Steer(short[4], Press& p) { p = Press::None; return false; }
    bool Walking() { return false; }
    void Record() {}
    void SawPad(uint16_t, uint8_t) {}
    bool Arrived() { return false; }
    double SecondsSinceProgress() { return 0.0; }
    void Report() {}
#endif
}

namespace signin
{
    Player First() { return Player{ true, 1ull, "Soldier" }; }
    Player At(uint32_t user)
    {
        if (user == 0) return First();
        return Player{ false, 0ull, "" };
    }
    uint32_t Mask() { return 1u; }
    void Ask() {}
    bool Input(uint32_t, uint16_t) { return false; }
    bool Picture(uint32_t, Image&) { return false; }
}

namespace menu
{
    bool Input(uint16_t, const int16_t[4]) { return false; }
    bool Open() { return false; }
    View Snapshot() { return View{}; }
    bool FrameCounter() { return true; }
    void ApplyAtStart(const std::filesystem::path&) {}
    void SetSettingsFile(const std::filesystem::path&) {}
}

void gpu::detail::ReportD3DHooks() {}

namespace kernel
{
    void UnlockStatsBeforeRead(const std::filesystem::path&) {}
    void SeedOfflineStats(const std::filesystem::path&, const std::string&) {}
    void MovePlayerData(uint64_t, uint64_t) {}
}
