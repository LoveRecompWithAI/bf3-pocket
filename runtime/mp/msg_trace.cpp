// C++20, runtime/mp/msg_trace.cpp, Linux x86_64 diagnostics only (BF3_IMPORT_TRACE builds)
// Frostbite message tracer. Messages carry {vtable, category, type} where category = H("Server"),
// type = H("ServerLoadGameMessage") with H(s) = fold(h = h*33 ^ c, 5381). Every dispatched message
// goes through MessageManager::dispatch (sub_83026CB8, r3 = manager, r4 = message); a strong
// definition here overrides the recompiled weak symbol and logs decoded names (BF3_TRACE_MSG=1).
#if defined(BF3_IMPORT_TRACE) && !defined(__APPLE__)
#include <cmath>
#include <ppc_recomp_shared.h>
#include "../guest.h"
#include "../guest_memory.h"
#include "../title.h"
#include "../gpu/gpu.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

extern "C" void __imp__sub_83026CB8(PPCContext& ctx, uint8_t* base);

namespace
{
    uint32_t Hash(const char* s, size_t n)
    {
        uint32_t h = 5381;
        for (size_t i = 0; i < n; ++i) h = (h * 33u) ^ uint8_t(s[i]);
        return h;
    }

    std::mutex g_lock;
    std::unordered_map<uint32_t, std::string> g_names;     // type/category hash -> name
    std::unordered_map<uint64_t, uint64_t>   g_counts;    // (cat<<32|type) -> count
    bool g_built = false;

    // Indexes every ASCII identifier in BF.Main's image that ends in "Message", plus its
    // CamelCase prefixes (categories are prefixes such as "Server", "ServerPlayer").
    void Build()
    {
        g_built = true;
        const uint8_t* img = guest::Base() + BF3_MAIN_IMAGE_BASE;
        const size_t size = 0x1500000; // BF.Main image span (21.9 MB flat image)
        size_t start = 0;
        for (size_t i = 0; i < size; ++i)
        {
            const uint8_t c = img[i];
            const bool ident = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
            if (ident) continue;
            const size_t len = i - start;
            if (c == 0 && len >= 8 && len < 96 && (std::memcmp(img + i - 7, "Message", 7) == 0 || (len > 11 && std::memcmp(img + i - 11, "MessageBase", 11) == 0)))
            {
                const char* s = reinterpret_cast<const char*>(img + start);
                g_names.emplace(Hash(s, len), std::string(s, len));
                for (size_t k = 1; k < len; ++k)
                    if (s[k] >= 'A' && s[k] <= 'Z') g_names.emplace(Hash(s, k), std::string(s, k));
            }
            start = i + 1;
        }
        std::fprintf(stderr, "[trace] msg: %zu names indexed\n", g_names.size());
    }

    const char* Name(uint32_t h, char* buf)
    {
        auto it = g_names.find(h);
        if (it != g_names.end()) return it->second.c_str();
        std::snprintf(buf, 16, "%08X", h);
        return buf;
    }
}

extern "C" void sub_83026CB8(PPCContext& ctx, uint8_t* base)
{
    static const bool on = std::getenv("BF3_TRACE_MSG") != nullptr;
    static const bool shotTest = std::getenv("BF3_MP_SHOT_TEST") != nullptr;
    if (shotTest && ctx.r4.u32 >= 0x10000u)
    {
        const uint32_t msg = ctx.r4.u32;
        const uint32_t type = *GuestPtr<be32>(msg + 8);
        static const uint32_t kProjImpact   = Hash("ServerCollisionProjectileImpactMessage", 38);
        static const uint32_t kSoldierDmg   = Hash("ServerSoldierSoldierDamageMessage", 33);
        static const uint32_t kPlayerKilled = Hash("ServerPlayerKilledMessage", 25);
        static uint32_t s_impacts = 0, s_hits = 0, s_kills = 0;
        if (type == kProjImpact) ++s_impacts;
        else if (type == kSoldierDmg)
        {
            ++s_hits;
            if (s_hits <= 10 || s_hits % 25 == 0)
                std::fprintf(stderr, "[shottest] f%llu ServerSoldierSoldierDamage #%u (impacts=%u kills=%u)\n",
                             (unsigned long long)gpu::FrameCount(), s_hits, s_impacts, s_kills);
        }
        else if (type == kPlayerKilled)
        {
            ++s_kills;
            std::fprintf(stderr, "[shottest] f%llu ServerPlayerKilled #%u (hits=%u impacts=%u)\n",
                         (unsigned long long)gpu::FrameCount(), s_kills, s_hits, s_impacts);
        }
    }
    if (on)
    {
        const uint32_t msg = ctx.r4.u32;
        if (msg >= 0x10000u)
        {
            const uint32_t cat = *GuestPtr<be32>(msg + 4), type = *GuestPtr<be32>(msg + 8);
            std::lock_guard g(g_lock);
            if (!g_built) Build();
            static const uint32_t kLevelLoaded = Hash("ClientLevelLoadedMessage", 24);
            if (type == kLevelLoaded) g_counts.clear(); // new phase: show every message type again
            const uint64_t key = (uint64_t(cat) << 32) | type;
            const uint64_t n = ++g_counts[key];
            // first 3 occurrences of each message, then every 1000th
            if (n <= 3 || n % 1000 == 0)
            {
                char a[16], b[16];
                std::fprintf(stderr, "[msg] f%llu mgr=%08X %s/%s #%llu\n", (unsigned long long)gpu::FrameCount(),
                             ctx.r3.u32, Name(cat, a), Name(type, b), (unsigned long long)n);
            }
        }
    }
    {
        // BF3_TRACE_MSG_DUMP=<substring>: dump payload words (+ string previews) of matching messages
        static const char* s_dumpSel = std::getenv("BF3_TRACE_MSG_DUMP");
        if (s_dumpSel && ctx.r4.u32 >= 0x10000u)
        {
            const uint32_t m = ctx.r4.u32;
            auto it = g_names.find(uint32_t(*GuestPtr<be32>(m + 8)));
            if (it != g_names.end() && it->second.find(s_dumpSel) != std::string::npos)
            {
                std::string out = "[msgdump] " + it->second + ":";
                char b[96];
                for (int k = 3; k < 40; ++k)
                {
                    const uint32_t w = *GuestPtr<be32>(m + k * 4);
                    std::snprintf(b, sizeof(b), " +%X=%08X", k * 4, w); out += b;
                    { float f; std::memcpy(&f, &w, 4); const float a = std::fabs(f);
                      if (a > 0.01f && a < 20000.f) { std::snprintf(b, sizeof(b), "(%.2f)", double(f)); out += b; } }
                    if (w >= 0x30000000u && w < 0x9F000000u)
                    {
                        const uint8_t* q = base + w; int len = 0;
                        while (len < 48 && q[len] >= 0x20 && q[len] < 0x7F) ++len;
                        if (len >= 3 && q[len] == 0) { out += "\""; out.append(reinterpret_cast<const char*>(q), len); out += "\""; }
                    }
                }
                std::fprintf(stderr, "%s\n", out.c_str());
            }
        }
        // BF3_DUMP_PLAYER=1: ServerPlayer (conn+6432) small words + strings, from server-side Network messages
        static const bool s_dumpPlayer = std::getenv("BF3_DUMP_PLAYER") != nullptr;
        if (s_dumpPlayer && ctx.r4.u32 >= 0x10000u && uint32_t(*GuestPtr<be32>(ctx.r4.u32 + 4)) == 0xC67D277Bu)
        {
            static uint64_t s_last = 0;
            const uint32_t conn = *GuestPtr<be32>(ctx.r4.u32 + 40);
            const uint64_t f = gpu::FrameCount();
            if (conn >= 0x10000u && conn < 0xA0000000u && f >= s_last + 200)
            {
                s_last = f;
                const uint32_t pl = *GuestPtr<be32>(conn + 6432);
                std::string out;
                char b[96];
                std::snprintf(b, sizeof(b), "[player] f%llu conn=%08X player=%08X:", (unsigned long long)f, conn, pl); out = b;
                if (pl >= 0x10000u && pl < 0xA0000000u)
                    for (uint32_t o = 0; o < 0x400; o += 4)
                    {
                        const uint32_t w = *GuestPtr<be32>(pl + o);
                        if (w < 0x40u) { std::snprintf(b, sizeof(b), " %X=%u", o, w); out += b; }
                        else if (w >= 0x30000000u && w < 0x9F000000u)
                        {
                            const uint8_t* q = base + w; int len = 0;
                            while (len < 32 && q[len] >= 0x20 && q[len] < 0x7F) ++len;
                            if (len >= 3 && q[len] == 0) { out += " "; std::snprintf(b, sizeof(b), "%X=", o); out += b; out += "\""; out.append(reinterpret_cast<const char*>(q), len); out += "\""; }
                        }
                    }
                std::fprintf(stderr, "%s\n", out.c_str());
            }
        }
        static const uint32_t kFade = Hash("NetworkScreenFadeMessage", 24);
        const uint32_t msg = ctx.r4.u32;
        if (msg >= 0x10000u && uint32_t(*GuestPtr<be32>(msg + 8)) == kFade)
        {
            std::string words;
            char b[16];
            for (int k = 0; k < 16; ++k) { std::snprintf(b, sizeof(b), " %08X", uint32_t(*GuestPtr<be32>(msg + k * 4))); words += b; }
            std::fprintf(stderr, "[msg] NetworkScreenFadeMessage f%llu:%s\n", (unsigned long long)gpu::FrameCount(), words.c_str());
            if (std::getenv("BF3_SWALLOW_FADE")) { std::fprintf(stderr, "[msg] fade swallowed\n"); return; }
        }
    }
    __imp__sub_83026CB8(ctx, base);
}
#endif
