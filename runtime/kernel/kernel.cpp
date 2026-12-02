#include "kernel.h"
#include "../title.h"
#include "../guest.h"
#include "../gpu/memory_watch.h"
#include "../diagnostics.h"
#include "../log.h"
#include <cstdio>
#include <map>
#include <mutex>
#include <vector>
#include <chrono>
#include <atomic>
#include <algorithm>
#include <cstring>

namespace
{
    std::filesystem::path g_gameRoot;

    struct Heap
    {
        const char* name;
        const uint32_t baseAddr;
        const uint32_t end;
        std::atomic<uint32_t> top;
        std::mutex lock;
        std::map<uint32_t, uint32_t> live, free;
        uint64_t allocations = 0, reused = 0, liveBytes = 0;

        Heap(const char* heapName, uint32_t base, uint32_t limit)
            : name(heapName), baseAddr(base), end(limit), top(base) {}

        uint32_t Alloc(uint32_t size, uint32_t align)
        {
            if (!size) return 0;
            if (align < 16) align = 16;
            std::lock_guard held(lock);
            allocations++;
            for (auto it = free.begin(); it != free.end(); ++it)
            {
                const uint32_t start = it->first, length = it->second;
                const uint32_t at = (start + align - 1) & ~(align - 1);
                if (uint64_t(at) + size > uint64_t(start) + length) continue;
                free.erase(it);
                if (at > start) free[start] = at - start;
                if (at + size < start + length) free[at + size] = start + length - (at + size);
                if (at >= guest::kPhysicalBase)
                    gpu::watch::WillWrite(at, size);
                std::memset(guest::Base() + at, 0, size);
                reused++;
                return Took(at, size);
            }
            const uint32_t from = top.load(std::memory_order_relaxed);
            const uint32_t at = (from + align - 1) & ~(align - 1);
            if (uint64_t(at) + size > end) return 0;
            if (at > from) free[from] = at - from;
            top.store(at + size, std::memory_order_release);
            return Took(at, size);
        }

        uint32_t Took(uint32_t at, uint32_t size)
        {
            live[at] = size;
            liveBytes += size;
            return at;
        }

        uint32_t Free(uint32_t address)
        {
            std::lock_guard held(lock);
            auto it = live.find(address);
            if (it == live.end()) return 0;
            uint32_t start = address, length = it->second;
            const uint32_t freedBytes = length;
            liveBytes -= length;
            live.erase(it);
            if (auto after = free.find(start + length); after != free.end())
            {
                length += after->second;
                free.erase(after);
            }
            if (auto before = free.lower_bound(start); before != free.begin())
                if (--before; before->first + before->second == start)
                {
                    start = before->first;
                    length += before->second;
                    free.erase(before);
                }
            free[start] = length;
            return freedBytes;
        }

        uint32_t HighWater() const { return top.load(std::memory_order_acquire); }

        void Report()
        {
            std::lock_guard held(lock);
            uint64_t freeBytes = 0;
            for (const auto& [at, size] : free) freeBytes += size;
            std::fprintf(stderr,
                "[diag] memory: %s heap %llu MB in use, %llu MB free below high water %08X; %llu allocations (%llu reused)\n",
                name, (unsigned long long)(liveBytes >> 20), (unsigned long long)(freeBytes >> 20),
                HighWater(), (unsigned long long)allocations, (unsigned long long)reused);
        }
    };

    // High virtual heap (0x89200000..0xA0000000, 366 MB) + low virtual heap (0x10000000..0x7EC00000, 1772 MB)
    Heap g_highHeap{ "high-virtual", guest::kHeapBase, guest::kHeapEnd };
    Heap g_lowHeap { "low-virtual",  guest::kLowHeapBase, guest::kLowHeapEnd };
    Heap g_phys    { "physical",     guest::kPhysicalBase, guest::kPhysicalEnd };

    struct TlsTemplate { uint32_t address = 0, size = 0; };
    TlsTemplate g_tlsTemplate;

    std::mutex g_unimplLock;
    std::map<std::string, uint64_t> g_unimpl;

    struct TimeStampBundle
    {
        be64 interruptTime;
        be64 systemTime;
        be32 tickCount;
        be32 padding;
    };

    uint32_t g_timeStampBundle = 0;
    std::chrono::steady_clock::time_point g_bootTime;

    void ReadTlsDirectory()
    {
        const uint8_t* image = guest::Base() + BF3_MAIN_IMAGE_BASE;
        if (image[0] != 'M' || image[1] != 'Z') return;
        uint32_t peOffset = 0;
        std::memcpy(&peOffset, image + 0x3C, 4);
        if (peOffset + 0x100 > BF3_MAIN_IMAGE_SIZE) return;

        uint16_t optionalMagic = 0;
        std::memcpy(&optionalMagic, image + peOffset + 24, 2);
        const uint32_t directories = peOffset + 24 + (optionalMagic == 0x10B ? 96 : 112);

        uint32_t tlsRva = 0, tlsSize = 0;
        std::memcpy(&tlsRva, image + directories + 9 * 8, 4);
        std::memcpy(&tlsSize, image + directories + 9 * 8 + 4, 4);
        if (!tlsRva || tlsSize < 24 || tlsRva + 24 > BF3_MAIN_IMAGE_SIZE) return;

        const be32* entry = reinterpret_cast<const be32*>(image + tlsRva);
        uint32_t rawStart = entry[0], rawEnd = entry[1], zeroFill = entry[4];
        if (rawEnd < rawStart) return;

        g_tlsTemplate.address = rawStart;
        g_tlsTemplate.size = (rawEnd - rawStart) + zeroFill;
        LOGI("TLS template: raw=%08X..%08X total=%u bytes", rawStart, rawEnd, g_tlsTemplate.size);
    }
}

void kernel::Initialise(const std::filesystem::path& gameRoot)
{
    ReadTlsDirectory();
    InstallTimeStampBundle();
    g_gameRoot = gameRoot;
    // Mount common Xbox 360 virtual devices onto gameRoot (read-only) and writable cache/save folders
    MountDevice("d", gameRoot, false);
    MountDevice("game", gameRoot, false);
    MountDevice("dvd", gameRoot, false);
    std::error_code ec;
    const auto cacheDir = SaveRoot() / "cache";
    std::filesystem::create_directories(cacheDir, ec);
    MountDevice("cache", cacheDir, true);
    MountDevice("cache0", cacheDir, true);
    MountDevice("hdd", SaveRoot(), true);
    LOGI("game root: %s%s", gameRoot.string().c_str(),
         std::filesystem::exists(gameRoot) ? "" : "  (does not exist)");
}

const std::filesystem::path& kernel::GameRoot() { return g_gameRoot; }

uint32_t kernel::AllocateGuest(uint32_t size, uint32_t alignment)
{
    // Large allocations (>= 8 MB) go directly to the 1.7 GB low heap so the 366 MB high heap
    // never runs out of room for kernel pools, stacks, KPCRs, and small virtual objects.
    if (size >= (8u << 20))
    {
        if (uint32_t p = g_lowHeap.Alloc(size, alignment)) return p;
    }
    if (uint32_t p = g_highHeap.Alloc(size, alignment)) return p;
    return g_lowHeap.Alloc(size, alignment);
}

uint32_t kernel::AllocatePhysical(uint32_t size, uint32_t alignment) { return g_phys.Alloc(size, alignment); }

uint32_t kernel::FreeGuest(uint32_t address)
{
    if (address >= guest::kHeapBase && address < guest::kHeapEnd) return g_highHeap.Free(address);
    if (address >= guest::kLowHeapBase && address < guest::kLowHeapEnd) return g_lowHeap.Free(address);
    return 0;
}

uint32_t kernel::FreePhysical(uint32_t address) { return g_phys.Free(address); }

void kernel::ReportMemory()
{
    if constexpr (!diag::kOn) return;
    g_highHeap.Report();
    g_lowHeap.Report();
    g_phys.Report();
}

void kernel::InstallTimeStampBundle()
{
    if (g_timeStampBundle) return;
    g_timeStampBundle = AllocateGuest(sizeof(TimeStampBundle), 16);
    if (!g_timeStampBundle) { LOGE("could not allocate time stamp bundle"); return; }
    std::memset(guest::Base() + g_timeStampBundle, 0, sizeof(TimeStampBundle));
    g_bootTime = std::chrono::steady_clock::now();
    UpdateTimeStampBundle();
}

uint32_t kernel::TimeStampBundleAddress()
{
    InstallTimeStampBundle();
    return g_timeStampBundle;
}

void kernel::InstallDebugMonitorData() {}

void kernel::UpdateTimeStampBundle()
{
    if (!g_timeStampBundle) return;
    auto* bundle = GuestPtr<TimeStampBundle>(g_timeStampBundle);
    const auto elapsed = std::chrono::steady_clock::now() - g_bootTime;
    const uint64_t hundredNanoseconds =
        uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / 100);
    bundle->interruptTime = hundredNanoseconds;
    bundle->systemTime = SystemTime100ns();
    bundle->tickCount = uint32_t(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
}

uint32_t kernel::PhysicalHighWater() { return g_phys.HighWater(); }

int kernel::UsedGuestRanges(uint32_t (*out)[2], int max)
{
    const Heap* heaps[3] = { &g_lowHeap, &g_highHeap, &g_phys };
    int n = 0;
    for (const Heap* h : heaps)
        if (n < max && h->HighWater() > h->baseAddr) { out[n][0] = h->baseAddr; out[n][1] = h->HighWater(); ++n; }
    return n;
}

uint32_t kernel::ToPhysical(uint32_t va)
{
    return (va & 0x1FFFFFFFu) + ((((va >> 20) + 0x200u) & 0x1000u));
}

uint32_t kernel::FromPhysical(uint32_t phys)
{
    uint32_t arena = guest::kPhysicalBase + phys;
    if (phys < (g_phys.HighWater() - guest::kPhysicalBase)) return arena;
    uint32_t cached = 0x80000000u + phys;
    if (cached >= 0x82000000u && cached < guest::kHeapEnd) return cached;
    return 0;
}

uint32_t kernel::CreateThreadBlock(uint32_t threadId)
{
    constexpr uint32_t kPcrSize     = 0x8000;
    constexpr uint32_t kPcrBias     = 0x4000;
    constexpr uint32_t kThreadSize  = 0x1000;
    constexpr uint32_t kTlsSize     = 0x1000;
    constexpr uint32_t kTlsPointerOffset    = 0;     // KPCR.TlsData
    constexpr uint32_t kPcrSelfOffset       = 0x2C;  // KPCR.Self / PrcbData
    constexpr uint32_t kCurrentThreadOffset = 256;   // KPCR.CurrentThread (0x100)
    constexpr uint32_t kStackBaseOffset     = 0x70;  // KPCR.StackBase
    constexpr uint32_t kStackLimitOffset    = 0x74;  // KPCR.StackLimit
    constexpr uint32_t kThreadIdOffset      = 332;   // KTHREAD.ThreadId (0x14C)

    const uint32_t allocTls = std::max<uint32_t>(kTlsSize, (g_tlsTemplate.size + 0xFFFu) & ~0xFFFu);
    const uint32_t total = kPcrSize + kThreadSize + allocTls + 0x100;
    uint32_t block = AllocateGuest(total, 0x1000);
    if (!block) return 0;
    std::memset(guest::Base() + block, 0, total);

    uint32_t pcr     = block + kPcrBias;
    uint32_t kthread = block + kPcrSize;
    // Note: Xbox 360 static TLS slots can be indexed negatively from TlsData OR positively!
    // Leave 0x80 bytes of dynamic TLS slot table before static TLS template, or place static template at tls.
    uint32_t tls     = block + kPcrSize + kThreadSize + 0x80;

    if (g_tlsTemplate.address && g_tlsTemplate.size && g_tlsTemplate.size <= allocTls)
        std::memcpy(guest::Base() + tls, guest::Base() + g_tlsTemplate.address, g_tlsTemplate.size);

    *GuestPtr<be32>(pcr + kTlsPointerOffset)    = tls;
    *GuestPtr<be32>(pcr + kPcrSelfOffset)       = pcr;
    *GuestPtr<be32>(pcr + kCurrentThreadOffset) = kthread;
    *GuestPtr<be32>(kthread + kThreadIdOffset)  = threadId;
    (void)kStackBaseOffset; (void)kStackLimitOffset;
    return pcr;
}

void kernel::Unimplemented(const char* name)
{
    std::lock_guard g(g_unimplLock);
    auto [it, inserted] = g_unimpl.try_emplace(name, 0);
    it->second++;
    if (inserted) LOGW("unimplemented: %s", name);
}

void kernel::ReportUnimplemented()
{
    if constexpr (!diag::kOn) return;
    std::lock_guard g(g_unimplLock);
    if (g_unimpl.empty()) { LOGI("no unimplemented imports were reached"); return; }
    std::vector<std::pair<std::string, uint64_t>> v(g_unimpl.begin(), g_unimpl.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b){ return a.second > b.second; });
    LOGI("unimplemented imports actually reached (%zu distinct):", v.size());
    for (auto& [name, count] : v) LOGI("  %8llu  %s", (unsigned long long)count, name.c_str());
}

PPCFunc* kernel::GuestFunction(uint32_t address)
{
    return BF3LookupGuestFunc(guest::Base(), address);
}

void kernel::CallGuest(const PPCContext& caller, uint32_t address,
                       uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
    PPCFunc* fn = GuestFunction(address);
    if (!fn) { LOGW("CallGuest: no recompiled function at %08X", address); return; }

    PPCContext ctx{};
    std::memset(&ctx, 0, sizeof(ctx));
    ctx.r1.u32  = (caller.r1.u32 - 0x400) & ~0xFu;
    ctx.r13.u32 = caller.r13.u32;
    ctx.r3.u32  = a0;
    ctx.r4.u32  = a1;
    ctx.r5.u32  = a2;
    ctx.r6.u32  = a3;
    ctx.fpscr.loadFromHost();
    fn(ctx, guest::Base());
}

namespace
{
    struct PendingApc
    {
        uint32_t routine, context, ioStatusBlock;
        std::function<void()> work;
    };
    thread_local std::vector<PendingApc> t_apcs;
}

void kernel::QueueUserApc(uint32_t routine, uint32_t context, uint32_t ioStatusBlock,
                          std::function<void()> work)
{
    if (!routine) { if (work) work(); return; }
    t_apcs.push_back({ routine, context, ioStatusBlock, std::move(work) });
}

bool kernel::DeliverUserApcs(const PPCContext& caller)
{
    if (t_apcs.empty()) return false;
    std::vector<PendingApc> batch;
    batch.swap(t_apcs);
    for (const auto& a : batch)
    {
        if (a.work) a.work();
        CallGuest(caller, a.routine, a.context, a.ioStatusBlock, 0);
    }
    return true;
}
