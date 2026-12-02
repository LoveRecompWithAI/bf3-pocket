// C++20, runtime/import_trace.h, Linux x86_64 diagnostics builds only
// Per-import call counters (BF3_IMPORT_TRACE is defined for the Linux build only; on iOS the
// macro compiles to nothing, so shipping builds run no extra code).
#pragma once
#if defined(BF3_IMPORT_TRACE)
#include <atomic>
#include <cstdint>
namespace bf3trace
{
    struct Counter
    {
        const char* name;
        std::atomic<uint64_t> hits{ 0 };
        uint64_t shown = 0;
        Counter* next = nullptr;
        explicit Counter(const char* n);
    };
    // Prints the imports called since the previous dump (count deltas), one line.
    void Dump(const char* tag);
}
#define BF3_TRACE_IMPORT(nm) do { static ::bf3trace::Counter s_bf3tc(nm); s_bf3tc.hits.fetch_add(1, std::memory_order_relaxed); } while (0)
#else
#define BF3_TRACE_IMPORT(nm) do {} while (0)
#endif
