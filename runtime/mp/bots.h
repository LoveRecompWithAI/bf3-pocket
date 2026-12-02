// C++20, runtime/mp/bots.h, Linux x86_64 & iOS ARM64
// Offline multiplayer bots: server-side players without a connection, created, teamed and
// (re)spawned through the engine's own ServerPlayerManager / ServerPlayer / spawn functions,
// then driven by mp::brain (bot_brain.h). Runs on the main guest thread only.
#pragma once

#include <cstdint>

struct PPCContext;

namespace mp::bots
{
    // Called every main-loop iteration while an MP level is loaded. humanServerPlayer is the local
    // player's ServerPlayer (0 until known).
    void Tick(PPCContext& ctx, uint8_t* base, uint32_t humanServerPlayer);

    // The human's loadout messages (NetworkPlayerSelectedUnlockAssetsMessage / ...WeaponMessage),
    // already applied to the human by the engine: applied to every bot too (same message object).
    void ReplaySelection(PPCContext& ctx, uint8_t* base, uint32_t message, bool weapon);

    // Hooked ServerPlayer input application (sub_833E1990: controllable r3, entry index r4): learns the
    // layout of a real input frame from the human player.
    void ObserveEntryInput(PPCContext& ctx, uint8_t* base);

    // True if this ServerPlayer is one of the bots (so it is never taken for the local human).
    bool IsBotPlayer(uint32_t serverPlayer);
    // True if addr (or *addr, e.g. WeakPtr<ServerPlayer> token) points inside a bot's ServerPlayer.
    bool IsBotPointer(uint32_t addr);
    // Records a soldier damage event (from Hook_ServerSoldierDamage) for tactical bot awareness.
    void NotifyDamage(uint32_t victimSoldier, uint32_t giverTokenPtr);
    // True while Tick() is running (prevents re-entrant ticks from ApplyInput -> Hook_ApplyEntryInput).
    bool IsInTick();

    // Level is going away (return to menu / new level): forget the engine pointers.
    void Reset();

    // Live bot count and CPU cost of the last Tick (microseconds), for the HUD/diagnostics.
    int  Count();
    float LastTickMicroseconds();
}
