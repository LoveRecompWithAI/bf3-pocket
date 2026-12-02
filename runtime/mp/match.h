// C++20, runtime/mp/match.h, Linux x86_64 & iOS ARM64
// Offline match rules: team score, end of match and the return to the main menu. Deaths are observed
// by mp::bots from the world snapshot (a soldier disappearing = one point for the other team), so no
// engine hook is needed. Scores are atomics: the launcher's UI thread reads them for the score badge.
#pragma once

#include <cstddef>
#include <cstdint>

namespace mp::match
{
    // level loaded: 0 - 0. ticketMode (Conquest, Rush): the engine's ticket counters decide, fed by
    // SetTickets(); otherwise kills are counted up to scoreLimit.
    void Begin(int scoreLimit, bool ticketMode);
    void SetTickets(int us, int ru);
    bool TicketMode();
    void Reset();                       // level gone
    void OnDeath(int deadTeam);         // 1 US, 2 RU (kill modes only)
    // Once per main-loop tick. Returns true when it is time to leave the level (end screen elapsed).
    bool Tick(uint64_t frame);
    bool Over();
    int  Winner();                      // 0 while running
    int  Score(int team);
    int  Limit();
    // "US 12 - RU 9 (75)" / "VICTOIRE US 75 - 61": short UTF-8 status for the HUD badge.
    void Status(char* out, size_t size);
}
