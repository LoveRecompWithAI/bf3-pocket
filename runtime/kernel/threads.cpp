// Guest threads. Each gets a host thread, its own guest stack, its own KPCR
// block for r13, and its own PPCContext.
#include "import_trace.h"
#include <ppc_recomp_shared.h>
#include "kernel.h"
#include "objects.h"
#include "../guest.h"
#include "../log.h"
#include "../crash.h"
#include "../platform.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <algorithm>
#include <cstdio>
#include <mutex>
#include <unordered_map>

using namespace kernel;

namespace
{
    constexpr uint32_t kDefaultStackSize = 512u * 1024u;

    // The main thread is id 1 (main.cpp); the first thread the title creates is
    // XAudio2's mixer, and game code that runs from its voice callbacks must
    // not pass the title's "is this the main thread" checks.
    std::atomic<uint32_t> g_nextThreadId{ 2 };   // the main thread is 1
    thread_local uint32_t t_currentThreadId = 1;

    int PriorityClassForThreadName(const std::string& name)
    {
        // Promote Frostbite's audio DAC & mixer threads to Interactive so XMA/voice mixing
        // never starves behind parallel JobManager / physics / culling worker bursts.
        if (name == "RwAudioCore Dac" || name.find("Audio") != std::string::npos ||
            name.find("audio") != std::string::npos)
        {
            return 1; // Interactive (QOS_CLASS_USER_INTERACTIVE)
        }
        // On Apple A18 Pro (2 Performance cores + 4 Sawtooth Efficiency cores), keep
        // JobManager1..2 + Server/Client at USER_INITIATED and place JobManager3..5 + IO
        // workers on QOS_CLASS_UTILITY so they execute cleanly on the 4 fast E-cores
        // without preempting Main/GPURingConsumer on the 2 P-cores or overheating after 60s.
        if (name == "dvdIo" || name == "hddIo" || name == "retroThread" ||
            name == "realmemcard_xenon" ||
            name == "JobManager3" || name == "JobManager4" || name == "JobManager5")
        {
            return -1; // Utility / E-core pool
        }
        return 0; // High (USER_INITIATED) for JobManager1..2, Server/Client, etc.
    }

    struct ThreadExitSignal
    {
        uint32_t exitCode;
    };

    // Signalled once it has exited, which is what a wait on a thread waits for.
    struct GuestThread : Dispatcher
    {
        uint32_t threadId = 0;
        uint32_t xapiStartup = 0;
        uint32_t startAddress = 0;
        uint32_t startContext = 0;
        uint32_t stackBase = 0;
        uint32_t stackBytes = kDefaultStackSize;
        uint32_t pcr = 0;
        uint8_t processor = 0;
        bool exited = false;      // under the dispatcher lock
        Event resumeGate;         // signalled when the thread may run
        std::mutex metaLock;
        std::string pendingName;
        int pendingPriority = 0;  // -1 = Lower, 0 = High, +1 = Interactive
        bool metaApplied = false;

        void ApplyPendingMeta()
        {
            std::string nameCopy;
            int prio = 0;
            bool shouldApply = false;
            {
                std::lock_guard lk(metaLock);
                if (!pendingName.empty() && !metaApplied)
                {
                    nameCopy = pendingName;
                    prio = pendingPriority;
                    metaApplied = true;
                    shouldApply = true;
                }
            }
            if (shouldApply)
            {
                platform::SetThreadName(nameCopy.c_str());
                if (prio < 0)      platform::LowerThreadPriority();
                else if (prio > 0) platform::InteractiveThreadPriority();
                else               platform::HighThreadPriority();
            }
        }

        const char* TypeName() const override { return "thread"; }
        bool Signalled(uintptr_t) const override { return exited; }

        // The host thread holds the object for as long as it runs.
        static void Launch(const std::shared_ptr<GuestThread>& thread)
        {
            platform::GuestThread([thread] { thread->Body(); }).detach();
        }

        void Exit(uint32_t code = 0)
        {
            std::lock_guard held(DispatcherLock());
            if (guestHeader)
            {
                *GuestPtr<be32>(guestHeader + 320) = code;   // KTHREAD.ExitStatus (0x140)
                std::atomic_thread_fence(std::memory_order_release);
                *GuestPtr<be32>(guestHeader + 4)   = 1u;     // DISPATCHER_HEADER.SignalState
            }
            exited = true;
            Wake();
        }

        void Body()
        {
            t_currentThreadId = threadId;
            ApplyPendingMeta();
            Dispatcher* gate = &resumeGate;
            Wait(&gate, 1, false, nullptr);
            ApplyPendingMeta();

            const bool viaShim = xapiStartup != 0;
            uint32_t entry = viaShim ? xapiStartup : startAddress;

            PPCFunc* fn = kernel::GuestFunction(entry);
            if (!fn)
            {
                LOGE("thread %u: no recompiled function at %08X", threadId, entry);
                Exit(uint32_t(-1));
                return;
            }

            PPCContext ctx{};
            std::memset(&ctx, 0, sizeof(ctx));
            ctx.r1.u32 = (stackBase + stackBytes - 0x100) & ~0xFu;
            ctx.r13.u32 = pcr;
            if (viaShim) { ctx.r3.u32 = startAddress; ctx.r4.u32 = startContext; }
            else         { ctx.r3.u32 = startContext; }
            ctx.fpscr.loadFromHost();

            char label[64];
            std::snprintf(label, sizeof label, "guest thread %u (routine %08X)", threadId, startAddress);
            crash::RegisterThread(label);

            uint32_t exitCode = 0;
            try
            {
                fn(ctx, guest::Base());
                exitCode = ctx.r3.u32;
                LOGK("thread %u returned (%u)", threadId, exitCode);
            }
            catch (const ThreadExitSignal& sig)
            {
                exitCode = sig.exitCode;
                LOGK("thread %u terminated with code %u", threadId, exitCode);
            }
            crash::UnregisterThread();
            Exit(exitCode);
        }
    };
    std::mutex g_threadMapLock;
    std::unordered_map<uint32_t, std::weak_ptr<GuestThread>> g_threadsById;
}

uint32_t kernel::NewThreadId() { return g_nextThreadId++; }
uint32_t kernel::CurrentThreadId() { return t_currentThreadId; }

void kernel::ConfigureGuestThreadNameAndPriority(int32_t targetTid, const std::string& name)
{
    if (name.empty()) return;
    const uint32_t selfTid = t_currentThreadId;
    const int prio = PriorityClassForThreadName(name);
    if (targetTid == -1 || uint32_t(targetTid) == selfTid)
    {
        // Never demote the main game/render thread (tid 1) off P-cores.
        if (selfTid == 1)
        {
            platform::InteractiveThreadPriority();
            return;
        }
        platform::SetThreadName(name.c_str());
        if (prio < 0)      platform::LowerThreadPriority();
        else if (prio > 0) platform::InteractiveThreadPriority();
        else               platform::HighThreadPriority();
        return;
    }

    std::shared_ptr<GuestThread> target;
    {
        std::lock_guard g(g_threadMapLock);
        auto it = g_threadsById.find(uint32_t(targetTid));
        if (it != g_threadsById.end()) target = it->second.lock();
    }
    if (target)
    {
        std::lock_guard lk(target->metaLock);
        target->pendingName = name;
        target->pendingPriority = prio;
        target->metaApplied = false;
    }
}

PPC_FUNC(__imp__ExCreateThread)
{ BF3_TRACE_IMPORT("ExCreateThread");
    auto* handleOut  = GuestPtr<be32>(ctx.r3.u32);
    uint32_t stackSize = ctx.r4.u32 ? ctx.r4.u32 : kDefaultStackSize;
    auto* threadIdOut = GuestPtr<be32>(ctx.r5.u32);
    uint32_t xapiStartup  = ctx.r6.u32;
    uint32_t startAddress = ctx.r7.u32;
    uint32_t startContext = ctx.r8.u32;
    uint32_t creationFlags = ctx.r9.u32;

    if (!kernel::GuestFunction(startAddress))
    {
        LOGW("ExCreateThread: start address %08X has no recompiled guest function", startAddress);
        ctx.r3.u64 = X_STATUS_INVALID_PARAMETER;
        return;
    }

    auto t = std::make_shared<GuestThread>();
    t->threadId = g_nextThreadId++;
    t->xapiStartup = xapiStartup;
    t->startAddress = startAddress;
    t->startContext = startContext;
    t->stackBytes = std::max(stackSize, kDefaultStackSize);
    t->stackBase = kernel::AllocateGuest(t->stackBytes, 0x1000);

    t->pcr = kernel::CreateThreadBlock(t->threadId);
    if (!t->stackBase || !t->pcr) { ctx.r3.u64 = X_STATUS_NO_MEMORY; return; }
    *GuestPtr<be32>(t->pcr + 0x70) = t->stackBase + t->stackBytes;
    *GuestPtr<be32>(t->pcr + 0x74) = t->stackBase;

    if (const uint32_t mask = creationFlags >> 24)
    {
        t->processor = uint8_t(__builtin_ctz(mask));
        *GuestPtr<uint8_t>(t->pcr + 268) = t->processor;   // KPCR.CurrentProcessorNumber
    }

    uint32_t handle = InsertHandle(t);
    if (handleOut) *handleOut = handle;
    if (threadIdOut) *threadIdOut = t->threadId;
    constexpr uint32_t kCurrentThreadOffset = 256;   // KPCR.CurrentThread
    constexpr uint8_t kThreadObject = 6;
    AttachHeader(t, *GuestPtr<be32>(t->pcr + kCurrentThreadOffset), kThreadObject);
    {
        std::lock_guard g(g_threadMapLock);
        g_threadsById[t->threadId] = t;
    }

    GuestThread::Launch(t);
    constexpr uint32_t kCreateSuspended = 1;
    if (!(creationFlags & kCreateSuspended)) t->resumeGate.Set();

    LOGK("ExCreateThread -> id %u handle %08X at %08X, %u KB stack at %08X, processor %u"
         " (flags %08X), r13 %08X%s",
         t->threadId, handle, startAddress, stackSize / 1024, t->stackBase, t->processor,
         creationFlags, t->pcr,
         (creationFlags & kCreateSuspended) ? " (suspended)" : "");
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtResumeThread)
{ BF3_TRACE_IMPORT("NtResumeThread");
    auto t = LookupHandleAs<GuestThread>(ctx.r3.u32);
    if (auto* previous = GuestPtr<be32>(ctx.r4.u32)) *previous = 1;
    if (t) t->resumeGate.Set();
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

// Takes the thread object (its KTHREAD) rather than a handle. XAudio2 creates
// its mixing thread suspended and starts it this way.
PPC_FUNC(__imp__KeResumeThread)
{ BF3_TRACE_IMPORT("KeResumeThread");
    auto t = ObjectAtAs<GuestThread>(ctx.r3.u32);
    if (t) t->resumeGate.Set();
    else LOGW("KeResumeThread: %08X is not a guest thread", ctx.r3.u32);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NtSuspendThread)
{ BF3_TRACE_IMPORT("NtSuspendThread");
    // Suspending a running host thread safely is not possible here; report
    // success so the title's bookkeeping stays consistent.
    if (auto* previous = GuestPtr<be32>(ctx.r4.u32)) *previous = 0;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__ExTerminateThread)
{ BF3_TRACE_IMPORT("ExTerminateThread");
    const uint32_t code = ctx.r3.u32;
    LOGK("ExTerminateThread(%u)", code);
    throw ThreadExitSignal{ code };
}

// XSetThreadProcessor reaches the kernel as a one-bit affinity mask over the
// console's six hardware threads. The number behind it is not bookkeeping:
// IW4 reads the processor out of its own KPCR (a byte at r13+268) and
// dispatches on it. The renderer's command-buffer jobs are only ever accepted
// on processors 1 and 2, so with every thread reporting 0 they are refused for
// ever and the first frame of a level never finishes.
PPC_FUNC(__imp__KeSetAffinityThread)
{ BF3_TRACE_IMPORT("KeSetAffinityThread");
    constexpr uint32_t kProcessorOffset = 268;   // KPCR.CurrentProcessorNumber
    const uint32_t affinity = ctx.r4.u32;
    auto t = ObjectAtAs<GuestThread>(ctx.r3.u32);
    if (t && affinity)
    {
        t->processor = uint8_t(__builtin_ctz(affinity));
        *GuestPtr<uint8_t>(t->pcr + kProcessorOffset) = t->processor;
    }
    else if (affinity)
        LOGW("KeSetAffinityThread: %08X is not a guest thread", ctx.r3.u32);
    ctx.r3.u64 = affinity;
}
PPC_FUNC(__imp__KeSetBasePriorityThread)  { BF3_TRACE_IMPORT("KeSetBasePriorityThread"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__ExRegisterTitleTerminateNotification) { BF3_TRACE_IMPORT("ExRegisterTitleTerminateNotification"); ctx.r3.u64 = 0; }

PPC_FUNC(__imp__ObLookupThreadByThreadId)
{ BF3_TRACE_IMPORT("ObLookupThreadByThreadId");
    const uint32_t tid = ctx.r3.u32;
    auto* out = GuestPtr<be32>(ctx.r4.u32);
    std::shared_ptr<GuestThread> t;
    {
        std::lock_guard g(g_threadMapLock);
        auto it = g_threadsById.find(tid);
        if (it != g_threadsById.end()) t = it->second.lock();
    }
    if (t)
    {
        if (out) *out = HeaderOf(t);
        ctx.r3.u64 = X_STATUS_SUCCESS;
        return;
    }
    if (tid == 1 && ctx.r13.u32)
    {
        if (out) *out = uint32_t(*GuestPtr<be32>(ctx.r13.u32 + 256));
        ctx.r3.u64 = X_STATUS_SUCCESS;
        return;
    }
    if (out) *out = 0;
    ctx.r3.u64 = X_STATUS_INVALID_PARAMETER;
}

PPC_FUNC(__imp__ObOpenObjectByPointer)
{ BF3_TRACE_IMPORT("ObOpenObjectByPointer");
    auto obj = ObjectAt(ctx.r3.u32);
    auto* out = GuestPtr<be32>(ctx.r6.u32);
    if (obj)
    {
        const uint32_t h = obj->handle ? obj->handle : InsertHandle(obj);
        if (out) *out = h;
        ctx.r3.u64 = X_STATUS_SUCCESS;
        return;
    }
    if (out) *out = 0x00010000u;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}
