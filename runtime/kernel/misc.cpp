// The clocks, delays and small queries the title makes of the kernel.
#include "import_trace.h"
#include <ppc_recomp_shared.h>
#include "../pacing_trace.h"
#include "kernel.h"
#include "../bf3_transition.h"
#include "../env.h"
#include "../guest.h"
#include "../log.h"
#include "../crash.h"
#include <bit>
namespace install { inline std::vector<uint8_t>& LaunchData(){ static std::vector<uint8_t> d; return d; } inline void SetNextTitle(const std::string&){} }

#include <vector>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace
{
    std::atomic<int> g_dynamicTargetFps{ 0 };

    float ActiveTargetFps()
    {
        int dyn = g_dynamicTargetFps.load(std::memory_order_relaxed);
        if (dyn >= 15 && dyn <= 120) return float(dyn);
        const int init = int(std::clamp<uint64_t>(env::Number("MW2_TARGET_FPS", 30), 15, 120));
        g_dynamicTargetFps.store(init, std::memory_order_relaxed);
        return float(init);
    }
}

extern "C" void bf3_set_target_fps(int fps)
{
    const int clamped = std::clamp(fps, 15, 120);
    g_dynamicTargetFps.store(clamped, std::memory_order_relaxed);
    LOGI("perf: target FPS updated to %d Hz", clamped);
}

extern "C" int bf3_get_target_fps(void)
{
    return int(ActiveTargetFps());
}

uint64_t kernel::SystemTime100ns()
{
    using namespace std::chrono;
    auto now = system_clock::now().time_since_epoch();
    return uint64_t(duration_cast<nanoseconds>(now).count() / 100) + 116444736000000000ull;
}

PPC_FUNC(__imp__KeGetCurrentProcessType) { BF3_TRACE_IMPORT("KeGetCurrentProcessType"); ctx.r3.u64 = 1; }   // title

PPC_FUNC(__imp__XexCheckExecutablePrivilege) { BF3_TRACE_IMPORT("XexCheckExecutablePrivilege"); ctx.r3.u64 = 0; }

PPC_FUNC(__imp__HalReturnToFirmware)
{ BF3_TRACE_IMPORT("HalReturnToFirmware");
    LOGI("HalReturnToFirmware(%u) -- guest asked to shut down", ctx.r3.u32);
    kernel::ReportUnimplemented();
    std::exit(0);
}

// The guest timebase, which every mftb in the recompiled code reads. It runs at
// the console's 50 MHz, not at the host's cycle counter: the title only
// sometimes asks KeQueryPerformanceFrequency, and MW2's server thread times its
// frames with a constant 1/50000 ms per tick -- on a faster counter the game ran
// at the frame rate instead of its own clock.
namespace
{
    constexpr uint64_t kTimebaseHz = 50000000;
    const auto g_timebaseStart = std::chrono::steady_clock::now();
}

uint64_t PPC_QueryTimebase()
{
    const auto elapsed = std::chrono::steady_clock::now() - g_timebaseStart;
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()) /
           (1000000000ull / kTimebaseHz);
}

PPC_FUNC(__imp__KeQueryPerformanceFrequency) { BF3_TRACE_IMPORT("KeQueryPerformanceFrequency"); ctx.r3.u64 = kTimebaseHz; }

PPC_FUNC(__imp__KeQuerySystemTime)
{ BF3_TRACE_IMPORT("KeQuerySystemTime");
    auto* out = GuestPtr<be64>(ctx.r3.u32);
    if (out) *out = kernel::SystemTime100ns();
}

PPC_FUNC(__imp__KeDelayExecutionThread)
{ BF3_TRACE_IMPORT("KeDelayExecutionThread");
    bf3::HealServerTransition();
    // Lock Frostbite 2's Xbox 360 client render frame limiter to fixed 30.0 Hz
    // when called from GameTime::sleep (sub_83838CF0 <- sub_8383A7F8),
    // matching GameTimeSettings+32 (30.0 Hz server simulation tick rate)
    // so physics, AI, animations, and audio run with regular console frame pacing.
    {
        const float s_targetFps = ActiveTargetFps();
        if (uint32_t(ctx.lr) == 0x838DB594u)
        {
            uint32_t sp = ctx.r1.u32;
            for (int depth = 0; depth < 6 && sp >= 0x10000u && sp < 0xF0000000u; depth++)
            {
                const uint32_t nextSp = *GuestPtr<be32>(sp);
                if (nextSp <= sp || nextSp - sp > 0x10000u) break;
                const uint32_t savedLr = *GuestPtr<be32>(nextSp - 8);
                if (savedLr == 0x8383A8B8u || savedLr == 0x8383AB0Cu ||
                    savedLr == 0x8383AB54u || savedLr == 0x8383AB78u ||
                    savedLr == 0x8383ABA0u)
                {
                    const uint32_t gameTime = *GuestPtr<be32>(nextSp - 12);
                    const uint32_t settings = *GuestPtr<be32>(nextSp - 28);
                    if (gameTime >= 0x10000u && settings >= 0x10000u &&
                        uint32_t(*GuestPtr<be32>(gameTime + 44)) == settings)
                    {
                        const float curVarFps = std::bit_cast<float>(uint32_t(*GuestPtr<be32>(settings + 36)));
                        if (curVarFps != s_targetFps)
                        {
                            *GuestPtr<be32>(settings + 36) = std::bit_cast<uint32_t>(s_targetFps);
                            static bool s_loggedUnlock = false;
                            if (!s_loggedUnlock)
                            {
                                s_loggedUnlock = true;
                                LOGI("perf: locked Frostbite GameTime.MaxVariableFps -> %.1f (sim 30 Hz preserved)", s_targetFps);
                            }
                        }

                        // 0x8383AB54 is Xbox 360 Mode 4's extra post-sleep that waits out the
                        // rest of the 33.33 ms simulation tick after 0x8383AB0C already paced
                        // the render frame.
                        // The offline MP tick (bots) runs inside this sleep: its cost is taken out of
                        // the remaining sleep below instead of lengthening the frame.
                        const auto mpStart = std::chrono::steady_clock::now();
                        bf3::MaybeStartMultiplayer(ctx, base);
                        const double mpSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - mpStart).count();
#if !defined(__APPLE__)
                        bf3::MaybeTriggerTestTransition(ctx, base);
#endif
                        if (savedLr == 0x8383AB54u && s_targetFps > 30.5f)
                        {
                            ctx.f30.f64 = 0.0;
                            ctx.r3.u64 = X_STATUS_SUCCESS;
                            return;
                        }

                        const double targetDt = 1.0 / double(s_targetFps);
                        if (ctx.f30.f64 > targetDt)
                            ctx.f30.f64 = targetDt;

                        const double elapsed = std::bit_cast<double>(uint64_t(*GuestPtr<be64>(gameTime + 80)));
                        const double remSec = ctx.f30.f64 - elapsed - mpSec;
                        if (remSec > 0.0001 && remSec < 0.100)
                        {
                            const auto deadline = std::chrono::steady_clock::now() +
                                std::chrono::nanoseconds(int64_t(remSec * 1e9));
                            if (remSec > 0.0016)
                            {
                                std::this_thread::sleep_for(
                                    std::chrono::nanoseconds(int64_t((remSec - 0.0013) * 1e9)));
                            }
                            while (std::chrono::steady_clock::now() < deadline)
                            {
                                std::this_thread::yield();
                            }
                        }
                        ctx.r3.u64 = X_STATUS_SUCCESS;
                        return;
                    }
                    break;
                }
                sp = nextSp;
            }
        }
    }

    // (processorMode, alertable, intervalPtr) -- 100ns, negative = relative
    if (ctx.r4.u32 && kernel::DeliverUserApcs(ctx)) { ctx.r3.u64 = X_STATUS_USER_APC; return; }
    auto* interval = GuestPtr<be64>(ctx.r5.u32);
    if (interval)
    {
        const int64_t v = int64_t(uint64_t(*interval));
        // The most negative value is "infinite", and negating it is undefined, so it
        // is handled before the arithmetic rather than after.
        if (v == INT64_MIN)
        {
            LOGW("KeDelayExecutionThread: an infinite wait; the caller expects an APC or an alert");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        else if (v < 0)
        {
            const int64_t ns = -v * 100;
            if (ns > 1000000000ll)
                LOGW("KeDelayExecutionThread: sleeping %.1f seconds", double(ns) / 1e9);
            const bool traced = pacing::On();
            if (traced) { pacing::Note(pacing::kSleep, uint32_t(ctx.lr)); pacing::NoteCallers(ctx.r1.u32); }
            std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
            if (traced) pacing::Note(pacing::kKernelWaitEnd);
        }
        else
        {
            std::this_thread::yield();
        }
    }
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

// The campaign and the multiplayer are two executables, and the title goes
// from one to the other by asking the loader for it. What it wants the other
// to know -- which menu to open, who was signed in -- it leaves as launch
// data first, and reads back at its own start (runtime/install/).
// (buffer, size)
PPC_FUNC(__imp__XamLoaderGetLaunchData)
{ BF3_TRACE_IMPORT("XamLoaderGetLaunchData");
    const auto& data = install::LaunchData();
    if (data.empty()) { ctx.r3.u64 = X_ERROR_NOT_FOUND; return; }
    std::memcpy(GuestPtr<uint8_t>(ctx.r3.u32), data.data(), std::min<size_t>(data.size(), ctx.r4.u32));
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
// (data, size)
PPC_FUNC(__imp__XamLoaderSetLaunchData)
{ BF3_TRACE_IMPORT("XamLoaderSetLaunchData");
    const auto* data = GuestPtr<const uint8_t>(ctx.r3.u32);
    install::LaunchData().assign(data, data + ctx.r4.u32);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}

namespace
{
    // Neither call returns on the console: the title is gone when it would.
    [[noreturn]] void EndTitle(const char* why)
    {
        crash::RequestExit(why);
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}
// (path, flags). No path is the way back to the dashboard.
PPC_FUNC(__imp__XamLoaderLaunchTitle)
{ BF3_TRACE_IMPORT("XamLoaderLaunchTitle");
    if (const char* path = GuestPtr<const char>(ctx.r3.u32))
    {
        std::string name = path;
        if (const size_t slash = name.find_last_of("\\/:"); slash != std::string::npos) name.erase(0, slash + 1);
        for (char& c : name) c = char(std::tolower(uint8_t(c)));
        LOGI("XamLoaderLaunchTitle: %s (flags %X)", path, ctx.r4.u32);
        install::SetNextTitle(name);
        EndTitle("the title started its other executable");
    }
    EndTitle("the title left for the dashboard");
}
PPC_FUNC(__imp__XamLoaderTerminateTitle) { BF3_TRACE_IMPORT("XamLoaderTerminateTitle"); EndTitle("the title ended itself"); }

// Below every version the multiplayer tests for. What a newer one turns on is
// XSessionMigrateHost and XSessionModifySkill, which only its Live parties use
// -- a system-link game has no party, and ends when its host leaves -- and a
// look into xam.xex for newer entry points, which it falls back from anyway.
PPC_FUNC(__imp__XamGetSystemVersion)    { BF3_TRACE_IMPORT("XamGetSystemVersion"); ctx.r3.u64 = 0; }

// No system module is there to load or look into. The title's own wrappers
// take "not found" as the answer to fall back from; a success that wrote no
// handle sent them into whatever the stack held.
namespace
{
    constexpr uint32_t X_STATUS_DLL_NOT_FOUND = 0xC0000135;
    constexpr uint32_t X_STATUS_ENTRYPOINT_NOT_FOUND = 0xC0000139;
}
// (name, handleOut)
// (module, ordinal, addressOut)
// (name, flags, minimumVersion, handleOut)
namespace
{
    std::atomic<uint32_t> g_xboxLang{ 0 };

    uint32_t ParseLangCode(const char* code)
    {
        if (!code || !*code) return 1; // English
        if (std::strncmp(code, "fr", 2) == 0) return 4;  // XC_LANGUAGE_FRENCH
        if (std::strncmp(code, "de", 2) == 0) return 3;  // XC_LANGUAGE_GERMAN
        if (std::strncmp(code, "es", 2) == 0) return 5;  // XC_LANGUAGE_SPANISH
        if (std::strncmp(code, "it", 2) == 0) return 6;  // XC_LANGUAGE_ITALIAN
        if (std::strncmp(code, "pl", 2) == 0) return 11; // XC_LANGUAGE_POLISH
        if (std::strncmp(code, "ru", 2) == 0) return 12; // XC_LANGUAGE_RUSSIAN
        if (std::strncmp(code, "pt", 2) == 0) return 9;  // XC_LANGUAGE_PORTUGUESE
        if (std::strncmp(code, "ja", 2) == 0) return 2;  // XC_LANGUAGE_JAPANESE
        return 1; // XC_LANGUAGE_ENGLISH
    }
}

extern "C" void bf3_set_language(const char* langCode)
{
    const uint32_t id = ParseLangCode(langCode);
    g_xboxLang.store(id, std::memory_order_release);
    std::fprintf(stderr, "[kernel] language set: '%s' -> XC_LANGUAGE=%u (region=0x%04X)\n",
                 langCode ? langCode : "en", id, kernel::GameRegion());
}

uint32_t kernel::LanguageId()
{
    uint32_t v = g_xboxLang.load(std::memory_order_acquire);
    if (v == 0)
    {
        v = ParseLangCode(std::getenv("BF3_LANG"));
        g_xboxLang.store(v, std::memory_order_release);
    }
    return v;
}

uint32_t kernel::GameRegion()
{
    static const uint32_t s_region = []() -> uint32_t {
        if (const char* r = std::getenv("BF3_REGION"); r && *r)
            return uint32_t(std::strtoul(r, nullptr, 0));
        return 0x02FFu; // PAL Europe (default for European disc)
    }();
    return s_region;
}

PPC_FUNC(__imp__XexUnloadImage)         { BF3_TRACE_IMPORT("XexUnloadImage"); ctx.r3.u64 = X_STATUS_SUCCESS; }
PPC_FUNC(__imp__XGetAVPack)             { BF3_TRACE_IMPORT("XGetAVPack"); ctx.r3.u64 = 0x010000; }   // HDMI
PPC_FUNC(__imp__XGetLanguage)           { BF3_TRACE_IMPORT("XGetLanguage"); ctx.r3.u64 = kernel::LanguageId(); }
PPC_FUNC(__imp__KeLockL2)               { BF3_TRACE_IMPORT("KeLockL2"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__KeUnlockL2)             { BF3_TRACE_IMPORT("KeUnlockL2"); }
PPC_FUNC(__imp__KiApcNormalRoutineNop)  { BF3_TRACE_IMPORT("KiApcNormalRoutineNop"); ctx.r3.u64 = 0; }

PPC_FUNC(__imp__DbgPrint)
{ BF3_TRACE_IMPORT("DbgPrint");
    // Guest varargs are awkward and the format string alone is the useful part.
    std::string fmt = GuestAnsi(ctx.r3.u32);
    if (!fmt.empty() && fmt.back() == '\n') fmt.pop_back();
    LOGK("DbgPrint: %s", fmt.c_str());
}

// NTSTATUS -> Win32 error. Called on every failed operation, so only the codes
// the runtime actually returns matter.
PPC_FUNC(__imp__RtlNtStatusToDosError)
{ BF3_TRACE_IMPORT("RtlNtStatusToDosError");
    uint32_t status = ctx.r3.u32;
    switch (status)
    {
    case X_STATUS_SUCCESS:                 ctx.r3.u64 = 0;    return;  // ERROR_SUCCESS
    case X_STATUS_OBJECT_NAME_NOT_FOUND:
    case X_STATUS_NO_SUCH_FILE:            ctx.r3.u64 = 2;    return;  // ERROR_FILE_NOT_FOUND
    case X_STATUS_END_OF_FILE:             ctx.r3.u64 = 38;   return;  // ERROR_HANDLE_EOF
    case X_STATUS_INVALID_PARAMETER:       ctx.r3.u64 = 87;   return;  // ERROR_INVALID_PARAMETER
    case X_STATUS_NO_MEMORY:               ctx.r3.u64 = 8;    return;  // ERROR_NOT_ENOUGH_MEMORY
    case X_STATUS_TIMEOUT:                 ctx.r3.u64 = 1460; return;  // ERROR_TIMEOUT
    default:                               ctx.r3.u64 = 317;  return;  // ERROR_MR_MID_NOT_FOUND
    }
}

// Without this every OBJECT_ATTRIBUTES the title builds carries an empty name,
// so no file can ever be opened.
PPC_FUNC(__imp__RtlInitAnsiString)
{ BF3_TRACE_IMPORT("RtlInitAnsiString");
    struct XAnsiString { be16 length; be16 maximumLength; be32 pointer; };
    auto* dest = GuestPtr<XAnsiString>(ctx.r3.u32);
    if (!dest) return;

    uint32_t source = ctx.r4.u32;
    if (!source)
    {
        dest->length = 0;
        dest->maximumLength = 0;
        dest->pointer = 0;
        return;
    }

    size_t length = std::strlen(reinterpret_cast<const char*>(guest::Base() + source));
    dest->length = uint16_t(length);
    dest->maximumLength = uint16_t(length + 1);
    dest->pointer = source;
}

// The kernel's code page is Latin-1 as far as the title's text goes: each byte
// is one UTF-16 unit. Both take byte counts and write back how many bytes they
// produced. The title builds Live storage file names with the first.
//
// (unicodeOut, maxBytesOut, bytesOut, multiByte, bytesIn)
PPC_FUNC(__imp__RtlMultiByteToUnicodeN)
{ BF3_TRACE_IMPORT("RtlMultiByteToUnicodeN");
    auto* out = GuestPtr<be16>(ctx.r3.u32);
    const auto* in = GuestPtr<const uint8_t>(ctx.r6.u32);
    const uint32_t count = (out && in) ? std::min(ctx.r4.u32 / 2, ctx.r7.u32) : 0;
    for (uint32_t i = 0; i < count; i++) out[i] = in[i];
    if (auto* written = GuestPtr<be32>(ctx.r5.u32)) *written = count * 2;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

// (multiByteOut, maxBytesOut, bytesOut, unicode, bytesIn)
PPC_FUNC(__imp__RtlUnicodeToMultiByteN)
{ BF3_TRACE_IMPORT("RtlUnicodeToMultiByteN");
    auto* out = GuestPtr<uint8_t>(ctx.r3.u32);
    const auto* in = GuestPtr<const be16>(ctx.r6.u32);
    const uint32_t count = (out && in) ? std::min(ctx.r4.u32, ctx.r7.u32 / 2) : 0;
    for (uint32_t i = 0; i < count; i++)
    {
        const uint16_t c = in[i];
        out[i] = c < 0x100 ? uint8_t(c) : uint8_t('?');
    }
    if (auto* written = GuestPtr<be32>(ctx.r5.u32)) *written = count;
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__RtlFillMemoryUlong)
{ BF3_TRACE_IMPORT("RtlFillMemoryUlong");
    uint32_t length = ctx.r4.u32 & ~3u;
    auto* dest = GuestPtr<be32>(ctx.r3.u32);
    if (!dest) return;
    for (uint32_t i = 0; i < length / 4; i++) dest[i] = ctx.r5.u32;
}

PPC_FUNC(__imp__RtlCompareMemoryUlong)
{ BF3_TRACE_IMPORT("RtlCompareMemoryUlong");
    uint32_t length = ctx.r4.u32 & ~3u;
    auto* src = GuestPtr<be32>(ctx.r3.u32);
    uint32_t matched = 0;
    if (src)
        while (matched < length && uint32_t(src[matched / 4]) == ctx.r5.u32) matched += 4;
    ctx.r3.u64 = matched;
}
