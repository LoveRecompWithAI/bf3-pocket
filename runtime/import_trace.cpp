// C++20, runtime/import_trace.cpp, Linux x86_64 diagnostics builds only
#include "import_trace.h"
#if defined(BF3_IMPORT_TRACE)
#include <cstdio>
#include <string>
namespace bf3trace
{
    namespace { std::atomic<Counter*> g_head{ nullptr }; }
    Counter::Counter(const char* n) : name(n)
    {
        next = g_head.load(std::memory_order_relaxed);
        while (!g_head.compare_exchange_weak(next, this)) {}
    }
    void Dump(const char* tag)
    {
        std::string line = std::string("[trace] imports(") + tag + "):";
        char b[96];
        for (Counter* c = g_head.load(); c; c = c->next)
        {
            const uint64_t h = c->hits.load(std::memory_order_relaxed);
            if (h == c->shown) continue;
            std::snprintf(b, sizeof(b), " %s=%llu", c->name, (unsigned long long)(h - c->shown));
            line += b;
            c->shown = h;
        }
        std::fprintf(stderr, "%s\n", line.c_str());
        std::fflush(stderr);
    }
}
#endif
