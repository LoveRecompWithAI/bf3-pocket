// Events, semaphores, mutants, timers and the waits on them: the kernel
// imports over objects.h's dispatcher.
#include "import_trace.h"
#include <ppc_recomp_shared.h>
#include "../pacing_trace.h"
#include "kernel.h"
#include "objects.h"
#include "../guest.h"
#include "../log.h"
#include "../crash.h"
#include "../diagnostics.h"
#include <atomic>
#include <cstdio>
#include <mutex>
#include <vector>

using namespace kernel;

namespace
{
    // Always enabled (including Release on iOS) so the stall watchdog can report
    // the exact kernel handle and guest return address of every blocked thread.
    struct WaitRecord
    {
        std::atomic<uint32_t> handle{ 0 };      // 0 when the thread is running
        std::atomic<uint32_t> caller{ 0 };      // guest return address
        std::atomic<bool>     timed{ false };
        const char* thread = nullptr;
    };

    std::mutex g_waitLock;
    std::vector<WaitRecord*> g_waitRecords;

    WaitRecord& MyWait()
    {
        static thread_local WaitRecord* mine = [] {
            auto* w = new WaitRecord();
            w->thread = crash::CurrentThreadName();
            std::lock_guard g(g_waitLock);
            g_waitRecords.push_back(w);
            return w;
        }();
        if (!mine->thread) mine->thread = crash::CurrentThreadName();
        return *mine;
    }

    struct Blocked
    {
        WaitRecord* w = nullptr;
        Blocked(uint32_t handle, uint32_t caller, bool timed, bool track = true)
        {
            if (!track) return;
            w = &MyWait();
            w->caller.store(caller, std::memory_order_relaxed);
            w->timed.store(timed, std::memory_order_relaxed);
            w->handle.store(handle, std::memory_order_release);
        }
        ~Blocked()
        {
            if (w) w->handle.store(0, std::memory_order_release);
        }
    };

    const int64_t* ReadTimeout(uint32_t addr, int64_t& storage)
    {
        if (!addr) return nullptr;
        storage = int64_t(uint64_t(*GuestPtr<be64>(addr)));
        return &storage;
    }

    // What a wait on something that is not a dispatcher object -- a file, a
    // notification listener -- finds: it is always signalled.
    struct AlwaysSignalled : Dispatcher
    {
        bool Signalled(uintptr_t) const override { return true; }
    };
    AlwaysSignalled g_always;

    // The objects a wait names, resolved and kept alive for its length.
    struct WaitList
    {
        std::vector<std::shared_ptr<Object>> keep;
        std::vector<Dispatcher*> objects;
        bool Add(std::shared_ptr<Object> object)
        {
            if (!object) return false;
            auto* dispatcher = dynamic_cast<Dispatcher*>(object.get());
            objects.push_back(dispatcher ? dispatcher : &g_always);
            keep.push_back(std::move(object));
            return true;
        }
    };

    // The largest wait NT allows: MAXIMUM_WAIT_OBJECTS.
    constexpr uint32_t kMaximumWaitObjects = 64;
}

PPC_FUNC(__imp__NtCreateEvent)
{ BF3_TRACE_IMPORT("NtCreateEvent");
    // (Handle*, ObjectAttributes, EventType, InitialState): type 0 is a
    // notification event (manual reset), 1 a synchronization event.
    auto event = std::make_shared<Event>();
    event->manualReset = ctx.r5.u32 == 0;
    event->signalled = ctx.r6.u32 != 0;
    const uint32_t handle = InsertHandle(event);
    if (auto* out = GuestPtr<be32>(ctx.r3.u32)) *out = handle;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtSetEvent)
{ BF3_TRACE_IMPORT("NtSetEvent");
    Object* raw = LookupHandleFast(ctx.r3.u32);
    if (!raw || (raw->kind != Object::Kind::Event && raw->kind != Object::Kind::Timer))
    {
        ctx.r3.u64 = X_STATUS_INVALID_HANDLE;
        return;
    }
    const bool was = static_cast<Event*>(raw)->Set();
    if (auto* previous = GuestPtr<be32>(ctx.r4.u32)) *previous = was ? 1u : 0u;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtClearEvent)
{ BF3_TRACE_IMPORT("NtClearEvent");
    Object* raw = LookupHandleFast(ctx.r3.u32);
    if (!raw || (raw->kind != Object::Kind::Event && raw->kind != Object::Kind::Timer))
    {
        ctx.r3.u64 = X_STATUS_INVALID_HANDLE;
        return;
    }
    static_cast<Event*>(raw)->Reset();
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtCreateMutant)
{ BF3_TRACE_IMPORT("NtCreateMutant");
    // (Handle*, ObjectAttributes, InitialOwner)
    auto mutant = std::make_shared<Mutant>();
    if (ctx.r5.u32) { mutant->owner = CurrentThread(); mutant->depth = 1; }
    const uint32_t handle = InsertHandle(mutant);
    if (auto* out = GuestPtr<be32>(ctx.r3.u32)) *out = handle;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtReleaseMutant)
{ BF3_TRACE_IMPORT("NtReleaseMutant");
    // (Handle, PreviousCount*): the count is NT's signal state, one when free
    // and one less for every acquisition outstanding.
    auto mutant = LookupHandleAs<Mutant>(ctx.r3.u32);
    if (!mutant) { ctx.r3.u64 = X_STATUS_INVALID_HANDLE; return; }
    const int32_t depth = mutant->Release();
    if (auto* previous = GuestPtr<be32>(ctx.r4.u32)) *previous = uint32_t(1 - depth);
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtCreateTimer)
{ BF3_TRACE_IMPORT("NtCreateTimer");
    // (Handle*, ObjectAttributes, TimerType): 0 notification, 1 synchronization.
    auto timer = std::make_shared<Timer>();
    timer->manualReset = ctx.r5.u32 == 0;
    const uint32_t handle = InsertHandle(timer);
    if (auto* out = GuestPtr<be32>(ctx.r3.u32)) *out = handle;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

namespace { std::atomic<uint32_t> g_timerRoutinesDropped{ 0 }; }

PPC_FUNC(__imp__NtSetTimerEx)
{ BF3_TRACE_IMPORT("NtSetTimerEx");
    // (Handle, DueTime*, ApcRoutine, ApcMode, ApcContext, Resume, PeriodMs, 0)
    auto timer = LookupHandleAs<Timer>(ctx.r3.u32);
    if (!timer) { ctx.r3.u64 = X_STATUS_INVALID_HANDLE; return; }
    if (!ctx.r4.u32) { ctx.r3.u64 = X_STATUS_INVALID_PARAMETER; return; }
    // A completion routine would be queued to the thread that set the timer.
    // Nothing in either title passes one; say so if that changes.
    if (ctx.r5.u32 && g_timerRoutinesDropped++ == 0)
        LOGW("NtSetTimerEx: timer %08X has a completion routine %08X, which is not called",
             ctx.r3.u32, ctx.r5.u32);
    SetTimer(timer, int64_t(uint64_t(*GuestPtr<be64>(ctx.r4.u32))), ctx.r9.u32);
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtCancelTimer)
{ BF3_TRACE_IMPORT("NtCancelTimer");
    // (Handle, CurrentState*)
    auto timer = LookupHandleAs<Timer>(ctx.r3.u32);
    if (!timer) { ctx.r3.u64 = X_STATUS_INVALID_HANDLE; return; }
    const bool was = CancelTimer(timer);
    if (auto* state = GuestPtr<be32>(ctx.r4.u32)) *state = was ? 1u : 0u;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtWaitForSingleObjectEx)
{ BF3_TRACE_IMPORT("NtWaitForSingleObjectEx");
    // (Handle, WaitMode, Alertable, Timeout*)
    if (ctx.r5.u32 && kernel::DeliverUserApcs(ctx)) { ctx.r3.u64 = X_STATUS_USER_APC; return; }
    Object* raw = LookupHandleFast(ctx.r3.u32);
    if (!raw) { ctx.r3.u64 = X_STATUS_INVALID_HANDLE; return; }
    int64_t storage;
    const int64_t* timeout = ReadTimeout(ctx.r6.u32, storage);

    if (raw->kind == Object::Kind::Event || raw->kind == Object::Kind::Timer)
    {
        auto* ev = static_cast<Event*>(raw);
        if (timeout && *timeout == 0 && !ev->signalled.load(std::memory_order_acquire))
        {
            // Frostbite JobManager idle workers (sub_8346F550 -> sub_838D1500, lr 0x838D1538)
            // register m_wakeEvent on all job queues before polling with timeout=0. Turning
            // repeated unsignalled 0-timeout polls into a 400 us interruptible wait lets
            // NtSetEvent wake workers in <3 us while eliminating 400% idle CPU spin.
            if (uint32_t(ctx.lr) == 0x838D1538u)
            {
                storage = -4000; // 400 us relative (100ns units)
                timeout = &storage;
            }
            else
            {
                ctx.r3.u64 = X_STATUS_TIMEOUT;
                return;
            }
        }
        Dispatcher* disp = ev;
        const bool isMicroPoll = timeout && *timeout < 0 && *timeout >= -10000;
        Blocked blocked(ctx.r3.u32, uint32_t(ctx.lr), timeout != nullptr, !isMicroPoll);
        ctx.r3.u64 = Wait(&disp, 1, false, timeout);
        return;
    }

    Dispatcher* disp = (raw->kind == Object::Kind::Semaphore) ? static_cast<Dispatcher*>(static_cast<Semaphore*>(raw))
                     : (raw->kind == Object::Kind::Mutant)    ? static_cast<Dispatcher*>(static_cast<Mutant*>(raw))
                     : dynamic_cast<Dispatcher*>(raw);
    if (!disp) disp = &g_always;
    Blocked blocked(ctx.r3.u32, uint32_t(ctx.lr), timeout != nullptr);
    if (pacing::On()) { pacing::Note(pacing::kKernelWait, uint32_t(ctx.lr)); pacing::NoteCallers(ctx.r1.u32); }
    ctx.r3.u64 = Wait(&disp, 1, false, timeout);
    if (pacing::On()) pacing::Note(pacing::kKernelWaitEnd);
}

PPC_FUNC(__imp__NtSignalAndWaitForSingleObjectEx)
{ BF3_TRACE_IMPORT("NtSignalAndWaitForSingleObjectEx");
    // (SignalHandle, WaitHandle, Alertable, WaitMode, Timeout*)
    auto sigObj = LookupHandle(ctx.r3.u32);
    if (auto ev = std::dynamic_pointer_cast<Event>(sigObj)) ev->Set();
    else if (auto sem = std::dynamic_pointer_cast<Semaphore>(sigObj)) sem->Release(1);
    else if (auto mut = std::dynamic_pointer_cast<Mutant>(sigObj)) mut->Release();
    else { ctx.r3.u64 = X_STATUS_INVALID_HANDLE; return; }

    if (ctx.r5.u32 && kernel::DeliverUserApcs(ctx)) { ctx.r3.u64 = X_STATUS_USER_APC; return; }
    WaitList list;
    if (!list.Add(LookupHandle(ctx.r4.u32))) { ctx.r3.u64 = X_STATUS_INVALID_HANDLE; return; }
    int64_t storage;
    const int64_t* timeout = ReadTimeout(ctx.r7.u32, storage);
    Blocked blocked(ctx.r4.u32, uint32_t(ctx.lr), timeout != nullptr);
    ctx.r3.u64 = Wait(list.objects.data(), 1, false, timeout);
}

// Only useful once something has stopped, so the watchdog and the fault
// handler are the callers.
void kernel::ReportWaits()
{
    std::lock_guard g(g_waitLock);
    bool any = false;
    for (const WaitRecord* w : g_waitRecords)
    {
        const uint32_t handle = w->handle.load(std::memory_order_acquire);
        if (!handle) continue;
        if (!any) std::fprintf(stderr, "\n[diag] ---- threads blocked in a wait ----\n");
        any = true;
        std::fprintf(stderr, "[diag] %-40s waiting on handle %08X%s, called from %08X\n",
                     w->thread ? w->thread : "(unnamed)", handle,
                     w->timed.load(std::memory_order_relaxed) ? " (with a timeout)" : " (forever)",
                     w->caller.load(std::memory_order_relaxed));
    }
    if (any) std::fprintf(stderr, "[diag] --------------------------------\n");
    std::fflush(stderr);
}

PPC_FUNC(__imp__NtWaitForMultipleObjectsEx)
{ BF3_TRACE_IMPORT("NtWaitForMultipleObjectsEx");
    // (Count, Handles*, WaitType, WaitMode, Alertable, Timeout*). WaitType 0
    // waits for all of them, 1 for any. A loader thread waits here for "work
    // or shutdown", so this is an APC delivery point as the single wait is.
    const uint32_t count = ctx.r3.u32;
    auto* handles = GuestPtr<be32>(ctx.r4.u32);
    if (ctx.r7.u32 && kernel::DeliverUserApcs(ctx)) { ctx.r3.u64 = X_STATUS_USER_APC; return; }
    if (!handles || !count || count > kMaximumWaitObjects)
    { ctx.r3.u64 = X_STATUS_INVALID_PARAMETER; return; }
    WaitList list;
    for (uint32_t i = 0; i < count; i++)
        if (!list.Add(LookupHandle(handles[i]))) { ctx.r3.u64 = X_STATUS_INVALID_HANDLE; return; }
    int64_t storage;
    const int64_t* timeout = ReadTimeout(ctx.r8.u32, storage);
    Blocked blocked(handles[0], uint32_t(ctx.lr), timeout != nullptr);
    if (pacing::On()) { pacing::Note(pacing::kKernelWait, uint32_t(ctx.lr)); pacing::NoteCallers(ctx.r1.u32); }
    ctx.r3.u64 = Wait(list.objects.data(), count, ctx.r5.u32 == 0, timeout);
    if (pacing::On()) pacing::Note(pacing::kKernelWaitEnd);
}

PPC_FUNC(__imp__KeSetEvent)
{ BF3_TRACE_IMPORT("KeSetEvent");
    // (Event, Increment, Wait): returns the previous state.
    auto event = ObjectAtAs<Event>(ctx.r3.u32);
    ctx.r3.u64 = event && event->Set() ? 1 : 0;
}

PPC_FUNC(__imp__KeResetEvent)
{ BF3_TRACE_IMPORT("KeResetEvent");
    auto event = ObjectAtAs<Event>(ctx.r3.u32);
    ctx.r3.u64 = event && event->Reset() ? 1 : 0;
}

PPC_FUNC(__imp__KeWaitForSingleObject)
{ BF3_TRACE_IMPORT("KeWaitForSingleObject");
    // (Object, WaitReason, WaitMode, Alertable, Timeout*)
    if (ctx.r6.u32 && kernel::DeliverUserApcs(ctx)) { ctx.r3.u64 = X_STATUS_USER_APC; return; }
    WaitList list;
    if (!list.Add(ObjectAt(ctx.r3.u32))) { ctx.r3.u64 = X_STATUS_INVALID_PARAMETER; return; }
    int64_t storage;
    const int64_t* timeout = ReadTimeout(ctx.r7.u32, storage);
    Blocked blocked(ctx.r3.u32, uint32_t(ctx.lr), timeout != nullptr);
    if (pacing::On()) { pacing::Note(pacing::kKernelWait, uint32_t(ctx.lr)); pacing::NoteCallers(ctx.r1.u32); }
    ctx.r3.u64 = Wait(list.objects.data(), 1, false, timeout);
    if (pacing::On()) pacing::Note(pacing::kKernelWaitEnd);
}

// KeWaitForMultipleObjects(Count, Object[], WaitType, WaitReason, WaitMode,
//                          Alertable, Timeout*, WaitBlockArray)
// XAudio2's mixer hands its work to a thread of its own and waits here for
// either "done" or "stop", so the wait type and the index returned both matter.
PPC_FUNC(__imp__KeWaitForMultipleObjects)
{ BF3_TRACE_IMPORT("KeWaitForMultipleObjects");
    const uint32_t count = ctx.r3.u32;
    auto* objects = GuestPtr<be32>(ctx.r4.u32);
    if (ctx.r8.u32 && kernel::DeliverUserApcs(ctx)) { ctx.r3.u64 = X_STATUS_USER_APC; return; }
    if (!objects || !count || count > kMaximumWaitObjects)
    { ctx.r3.u64 = X_STATUS_INVALID_PARAMETER; return; }
    WaitList list;
    for (uint32_t i = 0; i < count; i++)
        if (!list.Add(ObjectAt(objects[i]))) { ctx.r3.u64 = X_STATUS_INVALID_PARAMETER; return; }
    int64_t storage;
    const int64_t* timeout = ReadTimeout(ctx.r9.u32, storage);
    Blocked blocked(objects[0], uint32_t(ctx.lr), timeout != nullptr);
    if (pacing::On()) { pacing::Note(pacing::kKernelWait, uint32_t(ctx.lr)); pacing::NoteCallers(ctx.r1.u32); }
    ctx.r3.u64 = Wait(list.objects.data(), count, ctx.r5.u32 == 0, timeout);
    if (pacing::On()) pacing::Note(pacing::kKernelWaitEnd);
}

PPC_FUNC(__imp__KeInitializeSemaphore)
{ BF3_TRACE_IMPORT("KeInitializeSemaphore");
    // (Semaphore, Count, Limit), written into the header as the kernel does;
    // the wait list pointing at itself makes it a new object.
    const uint32_t address = ctx.r3.u32;
    *GuestPtr<uint8_t>(address) = 5;
    *GuestPtr<be32>(address + 4) = ctx.r4.u32;
    *GuestPtr<be32>(address + 8) = address + 8;
    *GuestPtr<be32>(address + 12) = address + 8;
    *GuestPtr<be32>(address + 16) = ctx.r5.u32;
    ObjectAt(address);
}

PPC_FUNC(__imp__KeReleaseSemaphore)
{ BF3_TRACE_IMPORT("KeReleaseSemaphore");
    // (Semaphore, Increment, Adjustment, Wait): returns the previous count.
    auto semaphore = ObjectAtAs<Semaphore>(ctx.r3.u32);
    ctx.r3.u64 = semaphore ? uint32_t(semaphore->Release(int32_t(ctx.r5.u32))) : 0u;
}

PPC_FUNC(__imp__NtClose)
{ BF3_TRACE_IMPORT("NtClose");
    ctx.r3.u64 = CloseHandle(ctx.r3.u32) ? X_STATUS_SUCCESS : X_STATUS_INVALID_HANDLE;
}

namespace
{
    struct MainThreadObject : Dispatcher
    {
        const char* TypeName() const override { return "thread"; }
        bool Signalled(uintptr_t) const override { return false; }
    };

    std::shared_ptr<Object> ResolveCurrentThreadObject(const PPCContext& ctx)
    {
        if (!ctx.r13.u32) return std::make_shared<MainThreadObject>();
        const uint32_t kthread = *GuestPtr<be32>(ctx.r13.u32 + 256);
        if (!kthread) return std::make_shared<MainThreadObject>();
        if (auto existing = ObjectAt(kthread)) return existing;
        auto obj = std::make_shared<MainThreadObject>();
        AttachHeader(obj, kthread, 6);
        return obj;
    }
}

PPC_FUNC(__imp__NtDuplicateObject)
{ BF3_TRACE_IMPORT("NtDuplicateObject");
    const uint32_t srcHandle = ctx.r3.u32;
    std::shared_ptr<Object> object;
    if (srcHandle == 0xFFFFFFFEu || srcHandle == 0xFFFFFFFFu)
        object = ResolveCurrentThreadObject(ctx);
    else
        object = LookupHandle(srcHandle);
    auto* out = GuestPtr<be32>(ctx.r4.u32);
    if (!object) { ctx.r3.u64 = X_STATUS_INVALID_HANDLE; return; }
    const uint32_t dup = InsertHandle(object);
    if (out) *out = dup;
    // Note: DUPLICATE_CLOSE_SOURCE = 1 in options (r5) closes real handles, never pseudo-handles.
    if ((ctx.r5.u32 & 1u) && srcHandle < 0xFFFFFFFEu)
        CloseHandle(srcHandle);
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__ObReferenceObjectByHandle)
{ BF3_TRACE_IMPORT("ObReferenceObjectByHandle");
    // (Handle, ObjectType, Object*): the object's dispatcher header, which the
    // Ke* calls take. The title references each thread it creates this way to
    // set its priority and start it.
    auto* out = GuestPtr<be32>(ctx.r5.u32);
    uint32_t header = 0;
    if (ctx.r3.u32 == 0xFFFFFFFEu || ctx.r3.u32 == 0xFFFFFFFFu)
    {
        ResolveCurrentThreadObject(ctx);
        header = *GuestPtr<be32>(ctx.r13.u32 + 256);   // KPCR.CurrentThread
    }
    else
        header = HeaderOf(LookupHandle(ctx.r3.u32));
    if (out) *out = header;
    ctx.r3.u64 = header ? X_STATUS_SUCCESS : X_STATUS_INVALID_HANDLE;
}

PPC_FUNC(__imp__ObDereferenceObject) { BF3_TRACE_IMPORT("ObDereferenceObject"); ctx.r3.u64 = X_STATUS_SUCCESS; }
PPC_FUNC(__imp__ObCreateSymbolicLink) { BF3_TRACE_IMPORT("ObCreateSymbolicLink"); ctx.r3.u64 = X_STATUS_SUCCESS; }
PPC_FUNC(__imp__ObDeleteSymbolicLink) { BF3_TRACE_IMPORT("ObDeleteSymbolicLink"); ctx.r3.u64 = X_STATUS_SUCCESS; }
