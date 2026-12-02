// Critical sections, spinlocks and thread-local storage.
//
// A critical section is the console's RTL_CRITICAL_SECTION, kept in guest
// memory as the kernel keeps it -- a dispatcher header, then the lock count
// (-1 when free), the recursion count and the owning KTHREAD -- and taken with
// an atomic on the lock count, as Xenia does. Only a thread that finds it held
// sleeps, on the header as a synchronization event.
#include "import_trace.h"
#include <ppc_recomp_shared.h>
#include "kernel.h"
#include "objects.h"
#include "../guest.h"
#include "../log.h"

#include <atomic>
#include <mutex>
#include <thread>
#include <algorithm>
#include <vector>

using namespace kernel;

namespace
{
    constexpr uint32_t kLockCount = 16, kRecursionCount = 20, kOwningThread = 24;
    constexpr uint32_t kCurrentThreadOffset = 256;   // KPCR.CurrentThread

    uint32_t CurrentKThread(const PPCContext& ctx)
    {
        return *GuestPtr<be32>(ctx.r13.u32 + kCurrentThreadOffset);
    }

    // A big-endian guest word, changed atomically.
    std::atomic_ref<uint32_t> Word(uint32_t address)
    {
        return std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(guest::Base() + address));
    }

    // Adds and returns the new value, as InterlockedIncrement does.
    int32_t Add(uint32_t address, int32_t delta)
    {
        auto word = Word(address);
        uint32_t old = word.load();
        for (;;)
        {
            const int32_t value = int32_t(__builtin_bswap32(old)) + delta;
            if (word.compare_exchange_weak(old, __builtin_bswap32(uint32_t(value)))) return value;
        }
    }

    bool CompareExchange(uint32_t address, uint32_t expected, uint32_t desired)
    {
        uint32_t old = __builtin_bswap32(expected);
        return Word(address).compare_exchange_strong(old, __builtin_bswap32(desired));
    }

    void Initialise(uint32_t cs, uint32_t spinCount)
    {
        // A synchronization event, not signalled, its wait list empty.
        *GuestPtr<uint8_t>(cs) = 1;
        *GuestPtr<uint8_t>(cs + 1) = uint8_t(std::min<uint32_t>((spinCount + 255) / 256, 255));
        *GuestPtr<be32>(cs + 4) = 0;
        *GuestPtr<be32>(cs + 8) = cs + 8;
        *GuestPtr<be32>(cs + 12) = cs + 8;
        Word(cs + kLockCount).store(__builtin_bswap32(uint32_t(-1)), std::memory_order_relaxed);
        Word(cs + kRecursionCount).store(0, std::memory_order_relaxed);
        Word(cs + kOwningThread).store(0, std::memory_order_release);
    }

    std::shared_ptr<Event> EnsureCsEvent(uint32_t cs)
    {
        if (auto ev = ObjectAtAs<Event>(cs)) return ev;
        auto ev = std::make_shared<Event>();
        ev->manualReset = false;
        ev->signalled = false;
        InsertHandle(ev);
        AttachHeader(ev, cs, 1);
        return ev;
    }

    bool TakeIfOwned(uint32_t cs, uint32_t me)
    {
        if (__builtin_bswap32(Word(cs + kOwningThread).load(std::memory_order_acquire)) != me)
            return false;
        Add(cs + kLockCount, 1);
        const uint32_t rec = __builtin_bswap32(Word(cs + kRecursionCount).load(std::memory_order_relaxed)) + 1;
        Word(cs + kRecursionCount).store(__builtin_bswap32(rec), std::memory_order_relaxed);
        return true;
    }

    void Own(uint32_t cs, uint32_t me)
    {
        Word(cs + kRecursionCount).store(__builtin_bswap32(1u), std::memory_order_relaxed);
        Word(cs + kOwningThread).store(__builtin_bswap32(me), std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    // TLS slots. Allocation is process-wide, values are per-thread.
    // On Xbox 360, KeTlsFree(slot) zeroes that slot across EVERY live thread's TLS array.
    // Without invalidating other threads' cached values, Frostbite's per-arena small-block
    // allocator (sub_83024A90 / sub_83024D88) reads a freed previous-level cache pointer on
    // the main thread during Mission 1 -> Mission 2 transition and spins forever on its lock.
    constexpr size_t kMaxTlsSlots = 4096;
    std::mutex g_tlsLock;
    std::vector<bool> g_tlsUsed{ true };   // slot 0 reserved so uninitialized globals (0) never collide
    std::atomic<uint64_t> g_tlsGeneration[kMaxTlsSlots]{};

    struct LocalTlsEntry
    {
        uint32_t value = 0;
        uint64_t gen   = 0;
    };
    thread_local std::vector<LocalTlsEntry> t_tlsValues;
}

PPC_FUNC(__imp__RtlInitializeCriticalSection)
{ BF3_TRACE_IMPORT("RtlInitializeCriticalSection");
    Initialise(ctx.r3.u32, 0);
}

PPC_FUNC(__imp__RtlInitializeCriticalSectionAndSpinCount)
{ BF3_TRACE_IMPORT("RtlInitializeCriticalSectionAndSpinCount");
    Initialise(ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

namespace
{
    inline void CpuRelax() noexcept
    {
#if defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#elif defined(__x86_64__)
        __builtin_ia32_pause();
#endif
    }
}

PPC_FUNC(__imp__RtlEnterCriticalSection)
{ BF3_TRACE_IMPORT("RtlEnterCriticalSection");
    const uint32_t cs = ctx.r3.u32, me = CurrentKThread(ctx);
    if (TakeIfOwned(cs, me)) return;
    // Brief user-space spin even when guest spinCount == 0 avoids thousands of
    // kernel mutex/condvar context switches per frame on Frostbite job queues.
    const uint32_t guestSpin = *GuestPtr<uint8_t>(cs + 1) * 256u;
    const uint32_t totalSpin = guestSpin ? guestSpin : 96u;
    for (uint32_t spin = totalSpin; spin; spin--)
    {
        if (Word(cs + kLockCount).load(std::memory_order_relaxed) == __builtin_bswap32(uint32_t(-1)) &&
            CompareExchange(cs + kLockCount, uint32_t(-1), 0))
        {
            Own(cs, me);
            return;
        }
        CpuRelax();
    }
    // Counted in before sleeping, so the owner's leave knows to wake a waiter.
    if (Add(cs + kLockCount, 1) != 0)
    {
        auto event = EnsureCsEvent(cs);
        Dispatcher* object = event.get();
        Wait(&object, 1, false, nullptr);
    }
    Own(cs, me);
}

PPC_FUNC(__imp__RtlLeaveCriticalSection)
{ BF3_TRACE_IMPORT("RtlLeaveCriticalSection");
    const uint32_t cs = ctx.r3.u32;
    const uint32_t depth = __builtin_bswap32(Word(cs + kRecursionCount).load(std::memory_order_relaxed)) - 1;
    Word(cs + kRecursionCount).store(__builtin_bswap32(depth), std::memory_order_relaxed);
    if (depth) { Add(cs + kLockCount, -1); return; }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    Word(cs + kOwningThread).store(0, std::memory_order_release);
    if (Add(cs + kLockCount, -1) != -1)
        EnsureCsEvent(cs)->Set();
}

PPC_FUNC(__imp__RtlTryEnterCriticalSection)
{ BF3_TRACE_IMPORT("RtlTryEnterCriticalSection");
    const uint32_t cs = ctx.r3.u32, me = CurrentKThread(ctx);
    if (CompareExchange(cs + kLockCount, uint32_t(-1), 0)) { Own(cs, me); ctx.r3.u64 = 1; return; }
    ctx.r3.u64 = TakeIfOwned(cs, me) ? 1 : 0;
}

PPC_FUNC(__imp__KeTlsAlloc)
{ BF3_TRACE_IMPORT("KeTlsAlloc");
    std::lock_guard g(g_tlsLock);
    for (size_t i = 1; i < g_tlsUsed.size(); i++)
    {
        if (!g_tlsUsed[i])
        {
            g_tlsUsed[i] = true;
            if (i < kMaxTlsSlots)
                g_tlsGeneration[i].fetch_add(1, std::memory_order_release);
            ctx.r3.u64 = uint32_t(i);
            return;
        }
    }
    const size_t idx = g_tlsUsed.size();
    if (idx >= kMaxTlsSlots) { ctx.r3.u64 = 0xFFFFFFFFu; return; }
    g_tlsUsed.push_back(true);
    g_tlsGeneration[idx].fetch_add(1, std::memory_order_release);
    ctx.r3.u64 = uint32_t(idx);
}

PPC_FUNC(__imp__KeTlsFree)
{ BF3_TRACE_IMPORT("KeTlsFree");
    std::lock_guard g(g_tlsLock);
    const uint32_t i = ctx.r3.u32;
    if (i >= 1 && i < g_tlsUsed.size())
    {
        if (i < kMaxTlsSlots)
            g_tlsGeneration[i].fetch_add(1, std::memory_order_release);
        g_tlsUsed[i] = false;
        if (i < t_tlsValues.size())
            t_tlsValues[i] = {};
    }
    ctx.r3.u64 = 1;
}

// Host-side access to this thread's guest TLS slot (offline multiplayer runs server-realm engine
// code from the main loop and must present the server's per-thread context).
uint32_t kernel::TlsPeek(uint32_t i)
{
    if (i == 0 || i >= kMaxTlsSlots || i >= t_tlsValues.size()) return 0;
    if (t_tlsValues[i].gen != g_tlsGeneration[i].load(std::memory_order_acquire)) return 0;
    return uint32_t(t_tlsValues[i].value);
}

uint32_t kernel::TlsPoke(uint32_t i, uint32_t value)
{
    if (i == 0 || i >= kMaxTlsSlots) return 0;
    const uint32_t old = TlsPeek(i);
    if (i >= t_tlsValues.size()) t_tlsValues.resize(i + 1);
    t_tlsValues[i] = { value, g_tlsGeneration[i].load(std::memory_order_acquire) };
    return old;
}

PPC_FUNC(__imp__KeTlsGetValue)
{ BF3_TRACE_IMPORT("KeTlsGetValue");
    const uint32_t i = ctx.r3.u32;
    if (i == 0 || i >= kMaxTlsSlots || i >= t_tlsValues.size())
    {
        ctx.r3.u64 = 0;
        return;
    }
    const uint64_t gen = g_tlsGeneration[i].load(std::memory_order_acquire);
    if (t_tlsValues[i].gen != gen)
    {
        t_tlsValues[i] = { 0, gen };
        ctx.r3.u64 = 0;
        return;
    }
    ctx.r3.u64 = t_tlsValues[i].value;
}

PPC_FUNC(__imp__KeTlsSetValue)
{ BF3_TRACE_IMPORT("KeTlsSetValue");
    const uint32_t i = ctx.r3.u32;
    if (i == 0 || i >= kMaxTlsSlots)
    {
        ctx.r3.u64 = 0;
        return;
    }
    if (i >= t_tlsValues.size())
        t_tlsValues.resize(i + 1);
    const uint64_t gen = g_tlsGeneration[i].load(std::memory_order_acquire);
    t_tlsValues[i] = { ctx.r4.u32, gen };
    ctx.r3.u64 = 1;
}

// Critical regions and IRQL mean nothing under a host scheduler. A spinlock
// is a word in guest memory holding its owner's r13, as Xenia keeps it.
PPC_FUNC(__imp__KeEnterCriticalRegion) { BF3_TRACE_IMPORT("KeEnterCriticalRegion"); }
PPC_FUNC(__imp__KeLeaveCriticalRegion) { BF3_TRACE_IMPORT("KeLeaveCriticalRegion"); }
PPC_FUNC(__imp__KeRaiseIrqlToDpcLevel) { BF3_TRACE_IMPORT("KeRaiseIrqlToDpcLevel"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__KfLowerIrql)           { BF3_TRACE_IMPORT("KfLowerIrql"); }

namespace
{
    void AcquireSpinLock(uint32_t lock, uint32_t owner)
    {
        for (uint32_t spin = 0;; ++spin)
        {
            if (Word(lock).load(std::memory_order_relaxed) == 0 &&
                CompareExchange(lock, 0, owner))
                return;
            if ((spin & 63u) != 63u) CpuRelax();
            else std::this_thread::yield();
        }
    }
}

PPC_FUNC(__imp__KfAcquireSpinLock)
{ BF3_TRACE_IMPORT("KfAcquireSpinLock");
    AcquireSpinLock(ctx.r3.u32, ctx.r13.u32);
    ctx.r3.u64 = 0;   // the previous IRQL
}

PPC_FUNC(__imp__KfReleaseSpinLock)              { BF3_TRACE_IMPORT("KfReleaseSpinLock"); Word(ctx.r3.u32).store(0); }
PPC_FUNC(__imp__KeAcquireSpinLockAtRaisedIrql)  { BF3_TRACE_IMPORT("KeAcquireSpinLockAtRaisedIrql"); AcquireSpinLock(ctx.r3.u32, ctx.r13.u32); }
PPC_FUNC(__imp__KeReleaseSpinLockFromRaisedIrql){ BF3_TRACE_IMPORT("KeReleaseSpinLockFromRaisedIrql"); Word(ctx.r3.u32).store(0); }
PPC_FUNC(__imp__KeTryToAcquireSpinLockAtRaisedIrql)
{ BF3_TRACE_IMPORT("KeTryToAcquireSpinLockAtRaisedIrql");
    ctx.r3.u64 = CompareExchange(ctx.r3.u32, 0, ctx.r13.u32) ? 1 : 0;
}
