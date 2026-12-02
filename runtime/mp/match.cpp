// C++20, runtime/mp/match.cpp, Linux x86_64 & iOS ARM64
// See match.h.
#include "match.h"

#include <atomic>
#include <cstdio>

namespace mp::match
{
    namespace
    {
        constexpr uint64_t kEndScreenFrames = 10 * 30;   // results stay up 10 s before the main menu
        std::atomic<int> g_score[3]{ 0, 0, 0 };
        std::atomic<int> g_limit{ 0 };
        std::atomic<int> g_winner{ 0 };
        std::atomic<bool> g_running{ false };
        uint64_t g_overAt = 0;
        bool g_overSeen = false;
        std::atomic<bool> g_tickets{ false };
        std::atomic<int> g_ticketEnd{ 0 };   // ticket modes: a team at or below this loses
    }

    void Begin(int scoreLimit, bool ticketMode)
    {
        g_tickets = ticketMode;
        g_score[1] = 0; g_score[2] = 0; g_ticketEnd = -1;
        g_limit = scoreLimit > 0 ? scoreLimit : 75;
        g_winner = 0;
        g_overSeen = false; g_overAt = 0;
        g_running = true;
        std::fprintf(stderr, ticketMode ? "[match] begin: the first team to lose %d tickets loses\n" : "[match] begin: first team to %d\n", g_limit.load());
    }

    void Reset() { g_running = false; g_winner = 0; g_overSeen = false; }

    void OnDeath(int deadTeam)
    {
        if (!g_running || g_winner || g_tickets || (deadTeam != 1 && deadTeam != 2)) return;
        const int scorer = 3 - deadTeam;
        const int s = ++g_score[scorer];
        std::fprintf(stderr, "[match] US %d - RU %d\n", g_score[1].load(), g_score[2].load());
        if (s >= g_limit) { g_winner = scorer; std::fprintf(stderr, "[match] %s wins\n", scorer == 1 ? "US" : "RU"); }
    }

    void SetTickets(int us, int ru)
    {
        if (!g_running || !g_tickets || g_winner) return;
        if (g_ticketEnd < 0)   // first reading: the engine's starting tickets (e.g. 350 in Conquest)
        {
            const int start = us > ru ? us : ru;
            g_ticketEnd = g_limit < start ? start - g_limit : 0;
            std::fprintf(stderr, "[match] %d tickets, the round ends at %d\n", start, g_ticketEnd.load());
        }
        if (us != g_score[1] || ru != g_score[2]) std::fprintf(stderr, "[match] tickets US %d - RU %d\n", us, ru);
        g_score[1] = us; g_score[2] = ru;
        if (us <= g_ticketEnd || ru <= g_ticketEnd)
        {
            g_winner = us > ru ? 1 : 2;
            std::fprintf(stderr, "[match] %s wins\n", g_winner == 1 ? "US" : "RU");
        }
    }

    bool TicketMode() { return g_tickets; }

    bool Tick(uint64_t frame)
    {
        if (!g_running || !g_winner) return false;
        if (!g_overSeen) { g_overSeen = true; g_overAt = frame; }
        if (frame < g_overAt + kEndScreenFrames) return false;
        g_running = false;
        return true;
    }

    bool Over() { return g_winner != 0; }
    int  Winner() { return g_winner; }
    int  Score(int team) { return team == 1 || team == 2 ? g_score[team].load() : 0; }
    int  Limit() { return g_limit; }

    void Status(char* out, size_t size)
    {
        if (!out || !size) return;
        if (!g_running && !g_winner) { out[0] = 0; return; }
        const int us = g_score[1], ru = g_score[2], w = g_winner;
        if (w) std::snprintf(out, size, "%s GAGNE  US %d - RU %d", w == 1 ? "US" : "RU", us, ru);
        else if (g_tickets) std::snprintf(out, size, "TICKETS  US %d - RU %d  (fin a %d)", us, ru, g_ticketEnd.load() < 0 ? 0 : g_ticketEnd.load());
        else   std::snprintf(out, size, "US %d - RU %d  (%d)", us, ru, g_limit.load());
    }
}
