// BF3-specific kernel surface: XEX module loader calls, pools, semaphores, printf family, misc.
#include "import_trace.h"
#include <ppc_recomp_shared.h>
#include "kernel.h"
#include "../platform.h"
#include "objects.h"
#include "../bf3_xex.h"
#include "../bf3_transition.h"
#include "../title.h"
#include "../guest.h"
#include "../log.h"
#include "../crash.h"
#ifndef _WIN32
#include <execinfo.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

using namespace kernel;

namespace
{
    constexpr uint32_t X_STATUS_DLL_NOT_FOUND = 0xC0000135;
    constexpr uint32_t X_STATUS_ENTRYPOINT_NOT_FOUND = 0xC0000139;

    std::string Ansi(uint32_t p)
    {
        if (!p) return {};
        return std::string(reinterpret_cast<const char*>(guest::Base() + p));
    }

    // Guest varargs source: either registers + stack (sprintf) or a va_list array (vsnprintf).
    struct ArgReader
    {
        const PPCContext* ctx = nullptr;
        uint32_t nextGpr = 0;        // index into r3..r10
        uint32_t nextFpr = 0;        // f1..f13
        uint32_t stackSlot = 0;      // beyond r10
        uint32_t vaList = 0;         // when non-zero, args come from here (8-byte slots)

        uint64_t Int()
        {
            if (vaList) { uint64_t v = *GuestPtr<be64>(vaList); vaList += 8; return v; }
            if (nextGpr < 8)
            {
                const PPCRegister* regs[8] = { &ctx->r3,&ctx->r4,&ctx->r5,&ctx->r6,&ctx->r7,&ctx->r8,&ctx->r9,&ctx->r10 };
                return regs[nextGpr++]->u64;
            }
            uint64_t v = *GuestPtr<be64>(ctx->r1.u32 + 0x54 + stackSlot * 8);
            stackSlot++;
            return v;
        }
        double Dbl()
        {
            if (vaList)
            {
                uint64_t raw = *GuestPtr<be64>(vaList); vaList += 8;
                double d; std::memcpy(&d, &raw, 8); return d;
            }
            return 0.0;
        }
    };

    // Formats a guest printf string. `fmtAddr` format; integers via reader (32-bit ints are r-regs low word).
    std::string FormatGuest(uint32_t fmtAddr, ArgReader& a, const PPCContext& ctx)
    {
        std::string out;
        const char* f = reinterpret_cast<const char*>(guest::Base() + fmtAddr);
        int fprIdx = 1;
        auto nextDouble = [&]() -> double {
            if (a.vaList) return a.Dbl();
            const double* regs[13] = { nullptr,&ctx.f1.f64,&ctx.f2.f64,&ctx.f3.f64,&ctx.f4.f64,&ctx.f5.f64,&ctx.f6.f64,
                                       &ctx.f7.f64,&ctx.f8.f64,&ctx.f9.f64,&ctx.f10.f64,&ctx.f11.f64,&ctx.f12.f64 };
            return fprIdx < 13 ? *regs[fprIdx++] : 0.0;
        };
        for (; *f; ++f)
        {
            if (*f != '%') { out += *f; continue; }
            std::string spec = "%";
            ++f;
            while (*f && std::strchr("-+ #0123456789.*", *f))
            {
                if (*f == '*') spec += std::to_string(int32_t(a.Int()));
                else spec += *f;
                ++f;
            }
            bool isLong = false, isLL = false;
            while (*f == 'l' || *f == 'h' || *f == 'z' || *f == 't' || *f == 'I')
            {
                if (*f == 'l') { if (isLong) isLL = true; isLong = true; }
                if (*f == 'I' && f[1] == '6' && f[2] == '4') { isLL = true; f += 2; }
                ++f;
            }
            char buf[512];
            switch (*f)
            {
            case '%': out += '%'; break;
            case 'd': case 'i':
                if (isLL) { spec += "lld"; std::snprintf(buf, sizeof buf, spec.c_str(), (long long)int64_t(a.Int())); }
                else { spec += "d"; std::snprintf(buf, sizeof buf, spec.c_str(), int32_t(a.Int())); }
                out += buf; break;
            case 'u': case 'x': case 'X': case 'o':
                if (isLL) { spec += "ll"; spec += *f; std::snprintf(buf, sizeof buf, spec.c_str(), (unsigned long long)a.Int()); }
                else { spec += *f; std::snprintf(buf, sizeof buf, spec.c_str(), uint32_t(a.Int())); }
                out += buf; break;
            case 'p': std::snprintf(buf, sizeof buf, "%08X", uint32_t(a.Int())); out += buf; break;
            case 'c': out += char(a.Int()); break;
            case 's':
            {
                uint32_t p = uint32_t(a.Int());
                spec += "s";
                std::string s = p ? Ansi(p) : "(null)";
                std::snprintf(buf, sizeof buf, spec.c_str(), s.c_str());
                out += buf; break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
                spec += *f; std::snprintf(buf, sizeof buf, spec.c_str(), nextDouble()); out += buf; break;
            default: out += spec; if (*f) out += *f; break;
            }
            if (!*f) break;
        }
        return out;
    }

    uint32_t WriteBounded(uint32_t dest, uint32_t cap, const std::string& s)
    {
        if (!dest) return uint32_t(s.size());
        uint32_t n = std::min<uint32_t>(uint32_t(s.size()), cap ? cap - 1 : 0);
        std::memcpy(guest::Base() + dest, s.data(), n);
        if (cap) guest::Base()[dest + n] = 0;
        return uint32_t(s.size());
    }
}

// ---- XEX modules -----------------------------------------------------------------
// (name, handleOut)
PPC_FUNC(__imp__XexGetModuleHandle)
{ BF3_TRACE_IMPORT("XexGetModuleHandle");
    bf3::LoadedModule* m = bf3::FindModule(Ansi(ctx.r3.u32));
    if (m && ctx.r4.u32) { *GuestPtr<be32>(ctx.r4.u32) = m->ldrEntryVa; ctx.r3.u64 = 0; return; }
    if (ctx.r4.u32) *GuestPtr<be32>(ctx.r4.u32) = 0;
    ctx.r3.u64 = X_STATUS_DLL_NOT_FOUND;
}

// (name, flags, minVersion, handleOut)
PPC_FUNC(__imp__XexLoadImage)
{ BF3_TRACE_IMPORT("XexLoadImage");
    const std::string name = Ansi(ctx.r3.u32);
    bf3::LoadedModule* m = bf3::FindModule(name);
    if (m)
    {
        LOGI("XexLoadImage(%s) -> %08X", name.c_str(), m->ldrEntryVa);
        bf3::EnsureModuleAttached(*m, ctx);
        if (ctx.r6.u32) *GuestPtr<be32>(ctx.r6.u32) = m->ldrEntryVa;
        ctx.r3.u64 = 0;
        return;
    }
    LOGW("XexLoadImage(%s): module not available", name.c_str());
    if (ctx.r6.u32) *GuestPtr<be32>(ctx.r6.u32) = 0;
    ctx.r3.u64 = X_STATUS_DLL_NOT_FOUND;
}

// (handle, ordinal, addressOut)
PPC_FUNC(__imp__XexGetProcedureAddress)
{ BF3_TRACE_IMPORT("XexGetProcedureAddress");
    bf3::LoadedModule* m = bf3::FindModuleByHandle(ctx.r3.u32);
    uint32_t addr = 0;
    if (m && ctx.r4.u32 <= 0xFFFF) addr = bf3::ResolveExportOrdinal(*m, ctx.r4.u32);
    if (ctx.r5.u32) *GuestPtr<be32>(ctx.r5.u32) = addr;
    LOGI("XexGetProcedureAddress(%08X, %u) -> %08X", ctx.r3.u32, ctx.r4.u32, addr);
    ctx.r3.u64 = addr ? 0 : X_STATUS_ENTRYPOINT_NOT_FOUND;
}

// (headerBase or ldr entry, key)
PPC_FUNC(__imp__RtlImageXexHeaderField)
{ BF3_TRACE_IMPORT("RtlImageXexHeaderField");
    uint32_t hdr = ctx.r3.u32;
    if (hdr && std::memcmp(guest::Base() + hdr, "XEX2", 4) != 0)
        hdr = *GuestPtr<be32>(hdr + 0x58);   // LDR_DATA_TABLE_ENTRY.XexHeaderBase
    ctx.r3.u64 = bf3::RtlImageXexHeaderFieldImpl(hdr, ctx.r4.u32);
}

// ---- pools -----------------------------------------------------------------------
PPC_FUNC(__imp__ExAllocatePool)            { BF3_TRACE_IMPORT("ExAllocatePool"); ctx.r3.u64 = kernel::AllocateGuest(std::max<uint32_t>(ctx.r3.u32, 16), 16); }
PPC_FUNC(__imp__ExAllocatePoolTypeWithTag) { BF3_TRACE_IMPORT("ExAllocatePoolTypeWithTag"); ctx.r3.u64 = kernel::AllocateGuest(std::max<uint32_t>(ctx.r3.u32, 16), 16); }
PPC_FUNC(__imp__ExFreePool)                { BF3_TRACE_IMPORT("ExFreePool"); kernel::FreeGuest(ctx.r3.u32); }

// ---- semaphores ------------------------------------------------------------------
// (handleOut, objectAttributes, initialCount, maximumCount)
PPC_FUNC(__imp__NtCreateSemaphore)
{ BF3_TRACE_IMPORT("NtCreateSemaphore");
    auto sem = std::make_shared<Semaphore>();
    sem->count = int32_t(ctx.r5.u32);
    sem->limit = int32_t(ctx.r6.u32);
    const uint32_t h = InsertHandle(sem);
    if (auto* out = GuestPtr<be32>(ctx.r3.u32)) *out = h;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

// (handle, releaseCount, previousCountOut)
PPC_FUNC(__imp__NtReleaseSemaphore)
{ BF3_TRACE_IMPORT("NtReleaseSemaphore");
    auto sem = LookupHandleAs<Semaphore>(ctx.r3.u32);
    if (!sem) { ctx.r3.u64 = X_STATUS_INVALID_HANDLE; return; }
    const int32_t prev = sem->Release(int32_t(ctx.r4.u32));
    if (auto* out = GuestPtr<be32>(ctx.r5.u32)) *out = uint32_t(prev);
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtYieldExecution)
{ BF3_TRACE_IMPORT("NtYieldExecution");
    bf3::HealServerTransition();
    using Clock = std::chrono::steady_clock;
    static thread_local int64_t t_lastNs = 0;
    static thread_local uint32_t t_streak = 0;
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now().time_since_epoch()).count();
    if (nowNs - t_lastNs < 80'000)
        t_streak++;
    else
        t_streak = 1;
    t_lastNs = nowNs;

    if (t_streak <= 16)
    {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
        for (int i = 0; i < 4; i++) __builtin_ia32_pause();
#elif defined(__aarch64__)
        for (int i = 0; i < 4; i++) __asm__ volatile("yield" ::: "memory");
#else
        std::this_thread::yield();
#endif
    }
    else if (t_streak <= 48)
    {
        std::this_thread::yield();
    }
    else
    {
        std::this_thread::sleep_for(std::chrono::microseconds(40));
    }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__KeQueryBasePriorityThread) { BF3_TRACE_IMPORT("KeQueryBasePriorityThread"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__KeSetCurrentProcessType)   { BF3_TRACE_IMPORT("KeSetCurrentProcessType"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__KeSetDisableBoostThread)   { BF3_TRACE_IMPORT("KeSetDisableBoostThread"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__ObReferenceObject)         { BF3_TRACE_IMPORT("ObReferenceObject"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__ObIsTitleObject)           { BF3_TRACE_IMPORT("ObIsTitleObject"); ctx.r3.u64 = 1; }

PPC_FUNC(__imp__KeBugCheck)
{ BF3_TRACE_IMPORT("KeBugCheck");
    LOGE("KeBugCheck(%08X) lr=%08X", ctx.r3.u32, uint32_t(ctx.lr));
#ifndef _WIN32
    void* bt[48];
    int n = backtrace(bt, 48);
    backtrace_symbols_fd(bt, n, 2);
#endif
    crash::RequestExit("KeBugCheck");
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}
PPC_FUNC(__imp__KeBugCheckEx)
{ BF3_TRACE_IMPORT("KeBugCheckEx");
    LOGE("KeBugCheckEx(%08X, %08X, %08X, %08X, %08X) lr=%08X", ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, uint32_t(ctx.lr));
    crash::RequestExit("KeBugCheckEx");
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}

// ---- Rtl -------------------------------------------------------------------------
PPC_FUNC(__imp__RtlCompareMemory)
{ BF3_TRACE_IMPORT("RtlCompareMemory");
    const uint8_t* a = GuestPtr<uint8_t>(ctx.r3.u32);
    const uint8_t* b = GuestPtr<uint8_t>(ctx.r4.u32);
    uint32_t n = 0;
    while (n < ctx.r5.u32 && a[n] == b[n]) n++;
    ctx.r3.u64 = n;
}

PPC_FUNC(__imp__RtlUpcaseUnicodeChar)
{ BF3_TRACE_IMPORT("RtlUpcaseUnicodeChar");
    uint32_t c = ctx.r3.u32 & 0xFFFF;
    ctx.r3.u64 = (c >= 'a' && c <= 'z') ? c - 32 : c;
}

// (destUnicodeString, sourceAnsi)  -- UNICODE_STRING { u16 len, u16 max, u32 buf }
PPC_FUNC(__imp__RtlInitUnicodeString)
{ BF3_TRACE_IMPORT("RtlInitUnicodeString");
    auto* dest = GuestPtr<be16>(ctx.r3.u32);
    if (!dest) return;
    uint32_t src = ctx.r4.u32;
    uint16_t len = 0;
    if (src) { const be16* p = GuestPtr<be16>(src); while (uint16_t(p[len])) len++; }
    dest[0] = uint16_t(len * 2);
    dest[1] = uint16_t(src ? (len + 1) * 2 : 0);
    *GuestPtr<be32>(ctx.r3.u32 + 4) = src;
}

// (destAnsi, sourceUnicode, allocate)
PPC_FUNC(__imp__RtlUnicodeStringToAnsiString)
{ BF3_TRACE_IMPORT("RtlUnicodeStringToAnsiString");
    const uint32_t src = ctx.r4.u32;
    const uint16_t bytes = *GuestPtr<be16>(src);
    const uint32_t buf = *GuestPtr<be32>(src + 4);
    const uint32_t n = bytes / 2;
    uint32_t out = ctx.r5.u32 ? kernel::AllocateGuest(n + 1, 16) : uint32_t(*GuestPtr<be32>(ctx.r3.u32 + 4));
    if (!out) { ctx.r3.u64 = X_STATUS_NO_MEMORY; return; }
    for (uint32_t i = 0; i < n; i++)
    {
        uint16_t c = *GuestPtr<be16>(buf + i * 2);
        guest::Base()[out + i] = c < 0x100 ? uint8_t(c) : '?';
    }
    guest::Base()[out + n] = 0;
    *GuestPtr<be16>(ctx.r3.u32) = uint16_t(n);
    *GuestPtr<be16>(ctx.r3.u32 + 2) = uint16_t(n + 1);
    *GuestPtr<be32>(ctx.r3.u32 + 4) = out;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__RtlFreeAnsiString)
{ BF3_TRACE_IMPORT("RtlFreeAnsiString");
    if (uint32_t p = *GuestPtr<be32>(ctx.r3.u32 + 4)) kernel::FreeGuest(p);
}

// (a, b, length, ignoreCase)  -- ANSI compare
PPC_FUNC(__imp__RtlCompareStringN)
{ BF3_TRACE_IMPORT("RtlCompareStringN");
    const uint8_t* a = GuestPtr<uint8_t>(ctx.r3.u32);
    const uint8_t* b = GuestPtr<uint8_t>(ctx.r4.u32);
    int r = 0;
    for (uint32_t i = 0; i < ctx.r5.u32 && !r; i++)
    {
        int x = a[i], y = b[i];
        if (ctx.r6.u32) { x = std::tolower(x); y = std::tolower(y); }
        r = x - y;
    }
    ctx.r3.u64 = uint32_t(r < 0 ? -1 : r > 0 ? 1 : 0);
}

PPC_FUNC(__imp__RtlRaiseException)
{ BF3_TRACE_IMPORT("RtlRaiseException");
    const uint32_t rec = ctx.r3.u32;
    const uint32_t code = rec ? uint32_t(*GuestPtr<be32>(rec)) : 0;
    if (code == 0x406D1388u)
    {
        // MS_VC_EXCEPTION: SetThreadName(dwType=0x1000, szName, dwThreadID, dwFlags)
        const uint32_t namePtr = *GuestPtr<be32>(rec + 0x18);
        const int32_t targetTid = int32_t(uint32_t(*GuestPtr<be32>(rec + 0x1C)));
        const std::string tname = Ansi(namePtr);
        LOGI("SetThreadName: \"%s\" (tid=%d, caller=%u)", tname.c_str(), targetTid, kernel::CurrentThreadId());
        if (!tname.empty())
            kernel::ConfigureGuestThreadNameAndPriority(targetTid, tname);
        ctx.r3.u64 = 0;
        return;
    }
    LOGE("RtlRaiseException(%08X, code=%08X) lr=%08X", rec, code, uint32_t(ctx.lr));
    ctx.r3.u64 = 0;
}
PPC_FUNC(__imp__RtlUnwind)            { BF3_TRACE_IMPORT("RtlUnwind"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp____C_specific_handler) { BF3_TRACE_IMPORT("__C_specific_handler"); ctx.r3.u64 = 1; /* ExceptionContinueSearch */ }
PPC_FUNC(__imp__RtlCaptureContext)    { BF3_TRACE_IMPORT("RtlCaptureContext"); std::memset(GuestPtr<uint8_t>(ctx.r3.u32), 0, 0x2D0); }

// (TIME_FIELDS*, LARGE_INTEGER*)
PPC_FUNC(__imp__RtlTimeToTimeFields)
{ BF3_TRACE_IMPORT("RtlTimeToTimeFields");
    uint64_t t = *GuestPtr<be64>(ctx.r3.u32);
    uint64_t secs = t / 10000000ull - 11644473600ull;
    time_t tt = time_t(secs);
    struct tm tmv{};
    gmtime_r(&tt, &tmv);
    auto* f = GuestPtr<be16>(ctx.r4.u32);
    f[0] = uint16_t(tmv.tm_year + 1900); f[1] = uint16_t(tmv.tm_mon + 1); f[2] = uint16_t(tmv.tm_mday);
    f[3] = uint16_t(tmv.tm_hour); f[4] = uint16_t(tmv.tm_min); f[5] = uint16_t(tmv.tm_sec);
    f[6] = uint16_t((t / 10000ull) % 1000); f[7] = uint16_t(tmv.tm_wday);
}
PPC_FUNC(__imp__RtlTimeFieldsToTime)
{ BF3_TRACE_IMPORT("RtlTimeFieldsToTime");
    const auto* f = GuestPtr<be16>(ctx.r3.u32);
    struct tm tmv{};
    tmv.tm_year = int(uint16_t(f[0])) - 1900; tmv.tm_mon = int(uint16_t(f[1])) - 1; tmv.tm_mday = int(uint16_t(f[2]));
    tmv.tm_hour = int(uint16_t(f[3])); tmv.tm_min = int(uint16_t(f[4])); tmv.tm_sec = int(uint16_t(f[5]));
    const uint64_t secs = uint64_t(timegm(&tmv)) + 11644473600ull;
    *GuestPtr<be64>(ctx.r4.u32) = secs * 10000000ull + uint64_t(uint16_t(f[6])) * 10000ull;
    ctx.r3.u64 = 1;
}

// ---- printf family ---------------------------------------------------------------
PPC_FUNC(__imp__sprintf)
{ BF3_TRACE_IMPORT("sprintf");
    ArgReader a; a.ctx = &ctx; a.nextGpr = 2;
    const std::string s = FormatGuest(ctx.r4.u32, a, ctx);
    ctx.r3.u64 = WriteBounded(ctx.r3.u32, 0x7FFFFFFF, s);
}
// (buf, count, fmt, ...)
PPC_FUNC(__imp___snprintf)
{ BF3_TRACE_IMPORT("_snprintf");
    ArgReader a; a.ctx = &ctx; a.nextGpr = 3;
    const std::string s = FormatGuest(ctx.r5.u32, a, ctx);
    ctx.r3.u64 = WriteBounded(ctx.r3.u32, ctx.r4.u32, s);
}
// (buf, count, fmt, va_list)
PPC_FUNC(__imp___vsnprintf)
{ BF3_TRACE_IMPORT("_vsnprintf");
    ArgReader a; a.ctx = &ctx; a.vaList = ctx.r6.u32;
    const std::string s = FormatGuest(ctx.r5.u32, a, ctx);
    ctx.r3.u64 = WriteBounded(ctx.r3.u32, ctx.r4.u32, s);
}

// ---- memory/IO oddments ----------------------------------------------------------
PPC_FUNC(__imp__MmMapIoSpace)
{ BF3_TRACE_IMPORT("MmMapIoSpace");
    const uint32_t phys = ctx.r4.u32;
    ctx.r3.u64 = (phys < 0x20000000u) ? (guest::kPhysicalBase + phys) : phys;
}
PPC_FUNC(__imp__XGetGameRegion)     { BF3_TRACE_IMPORT("XGetGameRegion"); ctx.r3.u64 = kernel::GameRegion(); }
PPC_FUNC(__imp__XamGetExecutionId)
{ BF3_TRACE_IMPORT("XamGetExecutionId");
    static uint32_t s_execIdVa = 0;
    if (!s_execIdVa)
    {
        s_execIdVa = kernel::AllocateGuest(32, 16);
        if (s_execIdVa)
        {
            std::memset(guest::Base() + s_execIdVa, 0, 32);
            *GuestPtr<be32>(s_execIdVa + 0)  = 0;               // MediaID
            *GuestPtr<be32>(s_execIdVa + 4)  = 0x00020000u;     // Version
            *GuestPtr<be32>(s_execIdVa + 8)  = 0x00020000u;     // BaseVersion
            *GuestPtr<be32>(s_execIdVa + 12) = BF3_TITLE_ID;    // TitleID (0x45410950)
            *GuestPtr<uint8_t>(s_execIdVa + 18) = 2;            // DiscNum
            *GuestPtr<uint8_t>(s_execIdVa + 19) = 2;            // DiscsInSet
        }
    }
    if (!ctx.r3.u32 || !s_execIdVa) { ctx.r3.u64 = 0x80070057u; return; }
    *GuestPtr<be32>(ctx.r3.u32) = s_execIdVa;
    ctx.r3.u64 = 0;
}
PPC_FUNC(__imp__XAudioGetSpeakerConfig)
{ BF3_TRACE_IMPORT("XAudioGetSpeakerConfig");
    if (auto* p = GuestPtr<be32>(ctx.r3.u32)) *p = 0x00000002u;   // XAUDIOSPEAKERCONFIG_ANALOG_STEREO
    ctx.r3.u64 = 0;
}
