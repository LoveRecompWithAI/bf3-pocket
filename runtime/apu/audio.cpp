// The audio render driver: the 5.333 ms mixer cadence and the host output.
//
// Pacing is by the wall clock, with the device as the arbiter: when SDL's queue
// runs low the callback is pumped early (the device clock is a touch faster
// than ours, or a burst of output is due), and when it grows past a limit the
// frames are dropped (the device has stalled, or there is none); the callback
// still runs at the nominal rate either way, because the title's sound state
// machines advance inside it and a silent run must still finish its sounds.
#include <ppc_recomp_shared.h>
#include "audio.h"
#include "../diagnostics.h"
#include "../env.h"
#include "../guest.h"
#include "../log.h"
#include "../crash.h"
#include "../kernel/kernel.h"

#ifdef MW2_USE_SDL
#include <SDL3/SDL.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include "../platform.h"

namespace
{
    using Clock = std::chrono::steady_clock;

    constexpr uint32_t kFrequency = 48000;
    constexpr uint32_t kInputChannels = 6;      // Xbox 360 XAudio2 planar 5.1 (FL, FR, FC, LFE, BL, BR)
    constexpr uint32_t kOutputChannels = 2;     // Clean ITU-R BS.775 stereo downmix + limiter for host DAC
    constexpr uint32_t kSamplesPerChannel = 256;
    constexpr uint32_t kOutFrameFloats = kOutputChannels * kSamplesPerChannel;
    constexpr uint32_t kOutFrameBytes = kOutFrameFloats * sizeof(float);
    constexpr auto     kFrameInterval = std::chrono::microseconds(5333);

    // Queue bounds on the host side, in frames of 5.333 ms (256 stereo samples).
    // Keep at least 8 frames (2048 samples = 42.6 ms, >= 2x CoreAudio's 512/1024-sample
    // pull quantum) queued so iOS CoreAudio never underruns mid-gunfire, and allow up to
    // 32 frames (~170 ms) before dropping during heavy level transitions.
    constexpr uint32_t kLowWaterFrames  = 8;
    constexpr uint32_t kHighWaterFrames = 32;

    constexpr uint32_t kMaxClients = 8;
    constexpr uint32_t kHandleTag = 0x41550000u;
    // Twice what a guest thread gets: the mixer's frames are deep, and an
    // overflow here lands in whichever allocation sits below the stack.
    constexpr uint32_t kStackSize = 1024u * 1024u;

    struct Client
    {
        bool inUse = false;
        uint32_t callback = 0;
        uint32_t context = 0;
        Clock::time_point next{};
    };

    std::mutex g_lock;
    std::condition_variable g_wake;
    Client g_clients[kMaxClients];
    platform::GuestThread g_worker;   // runs the voices' guest callbacks
    bool g_workerStarted = false;

    diag::Stat g_callbacks, g_frames, g_dropped, g_earlyPumps, g_limitedPeaks, g_nanSamples;
    std::atomic<bool> g_outputOpen{ false };
    float g_limiterGain = 1.0f;

#ifdef MW2_USE_SDL
    SDL_AudioStream* g_stream = nullptr;
    std::mutex g_streamLock;
#endif

    // MW2_NO_AUDIO=1: no playback device; the mixer and the decoder still run.
    bool OutputDisabled()
    {
        static const bool off = env::Flag("MW2_NO_AUDIO");
        return off;
    }

    void OpenOutput()
    {
#ifdef MW2_USE_SDL
        if (OutputDisabled()) { LOGI("audio: output disabled (MW2_NO_AUDIO)"); return; }
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
        {
            LOGW("audio: SDL audio would not start (%s)", SDL_GetError());
            return;
        }
        SDL_AudioSpec spec{};
        spec.format = SDL_AUDIO_F32;
        spec.channels = int(kOutputChannels);
        spec.freq = int(kFrequency);
        std::lock_guard<std::mutex> guard(g_streamLock);
        g_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (!g_stream)
        {
            LOGW("audio: no playback device (%s); the driver is %s", SDL_GetError(), SDL_GetCurrentAudioDriver());
            return;
        }
        SDL_AudioSpec deviceSpec{};
        int deviceFrames = 0;
        SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(g_stream), &deviceSpec, &deviceFrames);
        SDL_ResumeAudioStreamDevice(g_stream);
        g_outputOpen = true;
        LOGI("audio: %s, device %d Hz %d ch, %d-sample buffers; downmixing 5.1 -> stereo float at 48 kHz with peak limiter",
             SDL_GetCurrentAudioDriver(), deviceSpec.freq, deviceSpec.channels, deviceFrames);
#else
        LOGI("audio: built without SDL; frames are discarded");
#endif
    }

    // Frames of 5.333 ms the host still holds, or 0 without a device.
    uint32_t QueuedFrames()
    {
#ifdef MW2_USE_SDL
        std::lock_guard<std::mutex> guard(g_streamLock);
        if (!g_stream) return 0;
        int bytes = SDL_GetAudioStreamQueued(g_stream);
        return bytes > 0 ? uint32_t(bytes) / kOutFrameBytes : 0;
#else
        return 0;
#endif
    }

    // The worker owns a guest stack and thread block: the callback is guest
    // code and reads its thread id out of r13 like any other.
    struct GuestCaller
    {
        uint32_t stackBase = 0, stackTop = 0, pcr = 0, paramBlock = 0;

        bool Prepare()
        {
            stackBase = kernel::AllocateGuest(kStackSize, 0x1000);
            paramBlock = kernel::AllocateGuest(64, 16);
            const uint32_t id = kernel::NewThreadId();
            pcr = kernel::CreateThreadBlock(id);
            if (!stackBase || !pcr || !paramBlock) return false;
            *GuestPtr<be32>(pcr + 0x70) = stackBase + kStackSize;
            *GuestPtr<be32>(pcr + 0x74) = stackBase;
            stackTop = (stackBase + kStackSize - 0x100) & ~0xFu;
            return true;
        }

        void Call(uint32_t address, uint32_t contextAddr)
        {
            PPCFunc* fn = kernel::GuestFunction(address);
            if (!fn)
            {
                static bool warned = false;
                if (!warned) { warned = true; LOGW("audio: no recompiled function at callback %08X", address); }
                return;
            }
            // Newer XDK XAudio2 callback (sub_83CBFA28) takes XAUDIO_RENDER_DRIVER_CALLBACK_PARAMS*
            // in r3 and loads pParams->context from +0 (`lwz r3, 0(r3)`).
            std::memset(guest::Base() + paramBlock, 0, 64);
            *GuestPtr<be32>(paramBlock + 0) = contextAddr;

            PPCContext ctx{};
            ctx.r1.u32 = stackTop;
            ctx.r13.u32 = pcr;
            ctx.r3.u32 = paramBlock;
            ctx.fpscr.loadFromHost();
            fn(ctx, guest::Base());
        }
    };

    void WorkerMain()
    {
        crash::RegisterThread("audio worker");
        platform::SetThreadName("BF3AudioMixer");
        platform::InteractiveThreadPriority();
        GuestCaller caller;
        if (!caller.Prepare()) { LOGE("audio: could not set up the worker's guest state"); return; }
        OpenOutput();

        for (;;)
        {
            uint32_t callback = 0, context = 0;
            {
                std::unique_lock<std::mutex> guard(g_lock);
                Client* pick = nullptr;
                for (auto& c : g_clients)
                    if (c.inUse && (!pick || c.next < pick->next)) pick = &c;
                if (!pick)
                {
                    g_wake.wait(guard);
                    continue;
                }
                const auto now = Clock::now();
                Clock::time_point due = pick->next;
                if (due > now)
                {
                    // Cap single wait slice to 3 ms when output buffer is low so sudden
                    // CoreAudio drains recover immediately without oversleeping.
                    const uint32_t qWait = g_outputOpen ? QueuedFrames() : kLowWaterFrames;
                    const auto wakeAt = (qWait < 4u)
                        ? std::min(due, now + std::chrono::microseconds(2500))
                        : due;
                    g_wake.wait_until(guard, wakeAt);
                    if (qWait >= 4u || Clock::now() < due)
                        continue;
                }

                const auto fireNow = Clock::now();
                const uint32_t queuedNow = g_outputOpen ? QueuedFrames() : 9u;
                // Smooth monotonic PLL around 5333 us (256 / 48000 s):
                // - Never burst at 400 us (which starved RwAudioCore Dac & XMA decode)
                // - Never push `pick->next` > 5.9 ms ahead of `fireNow` (which previously
                //   accumulated +42..142 ms sleeps, causing cutouts & command overflows).
                std::chrono::microseconds stepInterval(5333);
                if (g_outputOpen)
                {
                    if (queuedNow < 3u)       { stepInterval = std::chrono::microseconds(3900); g_earlyPumps++; }
                    else if (queuedNow < 6u)  { stepInterval = std::chrono::microseconds(4700); g_earlyPumps++; }
                    else if (queuedNow < 9u)  { stepInterval = std::chrono::microseconds(5150); }
                    else if (queuedNow <= 13u){ stepInterval = std::chrono::microseconds(5333); }
                    else if (queuedNow <= 17u){ stepInterval = std::chrono::microseconds(5550); }
                    else                      { stepInterval = std::chrono::microseconds(5900); }
                }

                Clock::time_point base = due;
                if (base + kFrameInterval < fireNow || base > fireNow)
                    base = fireNow;
                pick->next = base + stepInterval;
                callback = pick->callback;
                context = pick->context;
            }
            g_callbacks++;
            // The callback takes the context it registered: the title's own object.
            caller.Call(callback, context);
        }
    }

    void EnsureWorker()
    {
        if (g_workerStarted) return;
        g_workerStarted = true;
        g_worker = platform::GuestThread(WorkerMain);
        g_worker.detach();
    }
}

uint32_t apu::audio::RegisterClient(uint32_t callback, uint32_t callbackContext)
{
    std::lock_guard<std::mutex> guard(g_lock);
    for (uint32_t i = 0; i < kMaxClients; i++)
    {
        Client& c = g_clients[i];
        if (c.inUse) continue;
        c.callback = callback;
        c.context = callbackContext;
        // Start pumping right after registration returns so early sound banks & UI cues
        // never back up in RwAudioCore's command buffer.
        c.next = Clock::now() + std::chrono::milliseconds(5);
        c.inUse = true;
        EnsureWorker();
        g_wake.notify_all();
        LOGK("audio: client %u registered, callback %08X context %08X", i, callback, callbackContext);
        return kHandleTag | i;
    }
    LOGW("audio: no free client slot");
    return 0;
}

void apu::audio::UnregisterClient(uint32_t handle)
{
    const uint32_t i = handle & 0xFFFF;
    if ((handle & 0xFFFF0000u) != kHandleTag || i >= kMaxClients) return;
    std::lock_guard<std::mutex> guard(g_lock);
    Client& c = g_clients[i];
    if (!c.inUse) return;
    c = Client{};
    LOGK("audio: client %u unregistered", i);
}

void apu::audio::SubmitFrame(uint32_t handle, uint32_t samplesGuestAddress)
{
    const uint32_t i = handle & 0xFFFF;
    if ((handle & 0xFFFF0000u) != kHandleTag || i >= kMaxClients || !samplesGuestAddress) return;
    g_frames++;
#ifdef MW2_USE_SDL
    std::lock_guard<std::mutex> guard(g_streamLock);
    if (!g_stream) return;
    const SDL_AudioDeviceID devId = SDL_GetAudioStreamDevice(g_stream);
    if (devId && SDL_AudioDevicePaused(devId))
        SDL_ResumeAudioStreamDevice(g_stream);

    const int queued = SDL_GetAudioStreamQueued(g_stream);
    if (queued > int(28u * kOutFrameBytes)) { g_dropped++; return; }

    // Six planes of 256 big-endian floats (FL, FR, FC, LFE, BL, BR) -> sanitized
    // ITU-R BS.775 stereo downmix with zero-overshoot 256-sample lookahead envelope
    // limiter and smooth C1 ceiling so combat HDR peaks never saturate or pump.
    const uint32_t* in = reinterpret_cast<const uint32_t*>(guest::Base() + samplesGuestAddress);
    auto readPlane = [&](uint32_t ch, uint32_t s) -> float {
        uint32_t bits;
        std::memcpy(&bits, &in[ch * kSamplesPerChannel + s], 4);
        bits = __builtin_bswap32(bits);
        float v;
        std::memcpy(&v, &bits, 4);
        if (!std::isfinite(v) || std::fabs(v) > 64.0f)
        {
            g_nanSamples++;
            return 0.0f;
        }
        return v;
    };
    auto softCeiling = [](float x) -> float {
        const float ax = std::fabs(x);
        if (ax <= 0.88f) return x;
        const float excess = ax - 0.88f;
        const float shaped = 0.88f + 0.11f * (excess / (0.11f + excess));
        return std::copysign(shaped, x);
    };

    constexpr float kCenterMix   = 0.70710678f;
    constexpr float kSurroundMix = 0.70710678f;
    constexpr float kLfeMix      = 0.30f;
    constexpr float kHeadroom2Ch = 0.82f;
    constexpr float kHeadroom6Ch = 0.70f;
    constexpr float kKnee        = 0.86f;

    alignas(16) float rawLR[kOutFrameFloats];
    bool hasSurroundEnergy = false;
    for (uint32_t s = 0; s < kSamplesPerChannel; s++)
    {
        const float fc  = readPlane(2, s);
        const float lfe = readPlane(3, s);
        const float bl  = readPlane(4, s);
        const float br  = readPlane(5, s);
        if ((std::fabs(fc) + std::fabs(lfe) + std::fabs(bl) + std::fabs(br)) > 1e-4f)
        {
            hasSurroundEnergy = true;
            break;
        }
    }

    const float headroom = hasSurroundEnergy ? kHeadroom6Ch : kHeadroom2Ch;
    float framePeak = 0.0f;
    for (uint32_t s = 0; s < kSamplesPerChannel; s++)
    {
        const float fl  = readPlane(0, s);
        const float fr  = readPlane(1, s);
        float l = fl;
        float r = fr;
        if (hasSurroundEnergy)
        {
            const float fc  = readPlane(2, s);
            const float lfe = readPlane(3, s);
            const float bl  = readPlane(4, s);
            const float br  = readPlane(5, s);
            const float mono = kCenterMix * fc + kLfeMix * lfe;
            l += mono + kSurroundMix * bl;
            r += mono + kSurroundMix * br;
        }
        l *= headroom;
        r *= headroom;
        rawLR[s * 2 + 0] = l;
        rawLR[s * 2 + 1] = r;
        framePeak = std::max(framePeak, std::max(std::fabs(l), std::fabs(r)));
    }

    // Lookahead target gain over the 5.33 ms frame eliminates first-sample transient
    // crunch while fast ~22 ms release prevents post-explosion ducking/pumping.
    const float desiredGain = (framePeak > kKnee) ? std::max(0.38f, kKnee / framePeak) : 1.0f;
    alignas(16) float out[kOutFrameFloats];
    float gain = g_limiterGain;
    const bool limitedThisFrame = (desiredGain < 0.995f);
    const float stepRate = (desiredGain < gain) ? 0.045f : 0.0032f;
    for (uint32_t s = 0; s < kSamplesPerChannel; s++)
    {
        gain += stepRate * (desiredGain - gain);
        out[s * 2 + 0] = softCeiling(rawLR[s * 2 + 0] * gain);
        out[s * 2 + 1] = softCeiling(rawLR[s * 2 + 1] * gain);
    }
    g_limiterGain = std::clamp(gain, 0.38f, 1.0f);
    if (limitedThisFrame) g_limitedPeaks++;

    if (!SDL_PutAudioStreamData(g_stream, out, int(kOutFrameBytes)))
    {
        static bool warned = false;
        if (!warned) { warned = true; LOGW("audio: put failed (%s)", SDL_GetError()); }
    }
#endif
}

void apu::audio::Report()
{
    if (!g_callbacks) return;
    LOGI("audio: %llu callbacks, %llu frames submitted, %llu dropped, %llu early pumps, %llu limited frames, %llu non-finite samples; queued=%u frames, gain=%.2f, output %s",
         (unsigned long long)g_callbacks.load(), (unsigned long long)g_frames.load(),
         (unsigned long long)g_dropped.load(), (unsigned long long)g_earlyPumps.load(),
         (unsigned long long)g_limitedPeaks.load(), (unsigned long long)g_nanSamples.load(),
         QueuedFrames(), g_limiterGain,
         g_outputOpen ? "open" : "closed");
}
