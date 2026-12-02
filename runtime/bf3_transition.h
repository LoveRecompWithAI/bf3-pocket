// C++20, runtime/bf3_transition.h, Linux x86_64 & iOS ARM64
// Frostbite 2 level/movie transition synchronization, instrumentation, and stall watchdog.
#pragma once

struct PPCContext;

namespace bf3
{
    // Installs function-table hooks on BF.Main.xex transition entry points
    // (ServerLevelControlEntity, Server::onMessage, ServerPeer::allowLoad,
    // ServerLoad, ClientLoad, MoviePlayer2 Decode Thread).
    void InstallTransitionHooks();

    // Heals the lock-free Dekker anti-pattern race between Client::allowLoad
    // (Server+103) and ServerLoad (Server+120 -> ServerLevel+150) on ARM64's
    // weakly-ordered memory model. Safe and near-zero-cost from any thread.
    void HealServerTransition();

    // Starts a lightweight 1 Hz stall watchdog that dumps Server transition
    // state, heap usage, kernel waits, and all guest thread stacks to stderr
    // (Documents/bf3_diagnostic.log on iOS) if frame submission stalls.
    void StartTransitionWatchdog();

    // Offline multiplayer: once the front end is loaded, posts the level load for the configured
    // MP map with its GameMode inclusion (runs on the main guest thread, every frame, cheap).
    void MaybeStartMultiplayer(::PPCContext& ctx, unsigned char* base);
    bool MultiplayerLevelLoaded();
    void NoteServerLoadTarget(const char* levelName);
    void NoteClientLoadDone();
    void NoteServerLoadDone();

#if !defined(__APPLE__)
    // Linux-only automated test hook (BF3_TEST_TRANSITION_FRAME=<frame>) to fire
    // Frostbite's ServerLevelLoadMessage ("Levels/SP_Earthquake/SP_Earthquake")
    // from the main guest thread during live SP_New_York gameplay.
    void MaybeTriggerTestTransition(::PPCContext& ctx, unsigned char* base);
    // Linux-only: drives BF3_MP_TEST_PRESS from XamInputGetState even when deploy screen < 30 FPS.
    void PumpTestPresses();
#endif
}
