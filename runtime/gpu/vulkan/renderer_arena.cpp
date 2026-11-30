// What a draw reads besides its textures -- constants, vertex data, indices --
// copied out of guest memory and the register file into the frame arena.
#include "renderer_state.h"
#include "../memory_watch.h"
#include "../../guest.h"
#include "../../kernel/physical.h"
#include "../../log.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <vector>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifdef MW2_HAVE_VULKAN

namespace vk::renderer::detail
{
    // A draw's constants, vertex data and indices are copied here and addressed by
    // offset, and it is reset when the frame is submitted.
    uint32_t Allocate(uint32_t bytes, ArenaKind kind)
    {
        const uint32_t aligned = (g.arenaUsed + g.uniformAlignment - 1) & ~(g.uniformAlignment - 1);
        if (aligned + bytes > g.arenaSlotBytes)
        {
            g.arenaOverflows++;
            static uint64_t s_lastOverflowLogFrame = UINT64_MAX;
            if (s_lastOverflowLogFrame != g.frames)
            {
                s_lastOverflowLogFrame = g.frames;
                LOGW("[diag] arena-overflow: slot=%u used=%uKB + req=%uKB > cap=%uKB (kind=%d, overflows=%llu, frame=%llu)",
                     g.slot, g.arenaUsed >> 10, bytes >> 10, g.arenaSlotBytes >> 10,
                     int(kind), (unsigned long long)g.arenaOverflows, (unsigned long long)g.frames);
            }
            return UINT32_MAX;
        }
        g.arenaUsed = aligned + bytes;
        g.arenaWritten[kind] += bytes;
        // Offsets are into the whole buffer -- they become descriptor offsets and
        // storage-buffer indices -- so the slot's base is carried in the answer.
        return g.arenaBase + aligned;
    }

    uint32_t CopyIntoArena(const void* bytes, uint32_t size, ArenaKind kind)
    {
        const uint32_t at = Allocate(size, kind);
        if (at == UINT32_MAX) return at;
        std::memcpy(g.arenaMapped + at, bytes, size);
        return at;
    }

    // The file holds 512 vec4 and a stage sees 256 from wherever its base says --
    // for a pixel shader usually 256, so uploading the low half twice would hand
    // it the vertex shader's constants.
    // `needed` is how many of the 256 the shader reads. The uniform block is
    // still declared as all 256 and the descriptor range is still 4 KB, so what
    // sits above the copy is whatever the arena held -- which the shader never
    // reads. That is why each slot keeps 4 KB of headroom.
    uint32_t WriteConstantWindow(const gpu::RegisterFile& r, uint32_t windowRegister,
                                 uint32_t slot, uint32_t needed)
    {
        const gpu::ConstantWindow window{ r[windowRegister] };
        const uint32_t base = std::min(window.Base(), 256u);
        const uint32_t first = gpu::kConstantBaseAlu + base * 4;

        State::Cached& cache = g.constantWindows[slot];
        // The cached copy covers `cache.count` of them; it serves this draw if
        // it reaches far enough and none of what it holds has been written
        // since. Stamping only the copied range, rather than all 256, means a
        // write to a constant nobody in this window reads does not throw it out.
        if (cache.valid && cache.base == base && cache.count >= needed &&
            cache.stamp == r.StampOf(first, cache.count * 4))
        {
            g.arenaReused[kArenaConstants] += needed * 16;
            return cache.at;
        }

        const uint32_t bytes = needed * 16;
        const uint32_t at = Allocate(bytes, kArenaConstants);
        if (at == UINT32_MAX) return at;
        std::memcpy(g.arenaMapped + at, &r.values[first], bytes);
        cache = { r.StampOf(first, needed * 4), base, at, true, needed };
        return at;
    }

    // What a program needs copied: one past the highest constant it names, or
    // the whole window when it indexes them with a run-time value.
    uint32_t ConstantsNeeded(const shader::Translation& program)
    {
        if (program.addressedConstants) return 256;
        return std::min(program.constantsRead, 256u);
    }

    float UnpackXboxHalf(uint16_t h)
    {
        const uint32_t sign = uint32_t(h & 0x8000u) << 16;
        const uint32_t exp = (h >> 10) & 0x1Fu;
        const uint32_t mant = h & 0x3FFu;
        if (exp == 0)
        {
            if (mant == 0) return std::bit_cast<float>(sign);
            const float f = std::ldexp(float(mant), -24);
            return (h & 0x8000u) ? -f : f;
        }
        // Xbox 360 extended-range float16 (s1e5m10, bias 15, no Inf/NaN at exp=31).
        const uint32_t bits = sign | ((exp + 112u) << 23) | (mant << 13);
        return std::bit_cast<float>(bits);
    }

    uint16_t PackXboxHalf(float v)
    {
        if (!std::isfinite(v)) return 0;
        const uint32_t bits = std::bit_cast<uint32_t>(v);
        const uint16_t sign = uint16_t((bits >> 16) & 0x8000u);
        const int32_t exp = int32_t((bits >> 23) & 0xFFu) - 127 + 15;
        uint32_t mant = (bits >> 13) & 0x3FFu;
        if (exp <= 0)
        {
            if (exp < -10) return sign;
            mant = (mant | 0x400u) >> (1 - exp);
            return uint16_t(sign | (mant & 0x3FFu));
        }
        if (exp >= 31) return uint16_t(sign | (31u << 10) | 0x3FFu);
        return uint16_t(sign | (uint32_t(exp) << 10) | mant);
    }

    uint32_t SwapVertexDword(uint32_t raw, uint32_t endian)
    {
        switch (endian & 3u)
        {
        case 1:  return ((raw & 0x00FF00FFu) << 8) | ((raw >> 8) & 0x00FF00FFu);
        case 2:  return __builtin_bswap32(raw);
        case 3:  return (raw << 16) | (raw >> 16);
        default: return raw;
        }
    }

    bool ExtractVertexXY(const uint32_t* v, uint32_t stride, uint32_t endian,
                         const uint8_t (&kinds)[16], float& outX, float& outY)
    {
        using K = shader::VertexDwordKind;
        const K k0 = K(kinds[0]);
        const uint32_t w0 = SwapVertexDword(v[0], endian);
        switch (k0)
        {
        case K::Float32:
            if (stride < 2) return false;
            outX = std::bit_cast<float>(w0);
            outY = std::bit_cast<float>(SwapVertexDword(v[1], endian));
            return std::isfinite(outX) && std::isfinite(outY);
        case K::Float16x2:
            outX = UnpackXboxHalf(uint16_t(w0 & 0xFFFFu));
            outY = UnpackXboxHalf(uint16_t(w0 >> 16));
            return std::isfinite(outX) && std::isfinite(outY);
        case K::Int16x2:
            outX = float(int16_t(w0 & 0xFFFFu));
            outY = float(int16_t(w0 >> 16));
            return true;
        case K::Uint16x2:
            outX = float(uint16_t(w0 & 0xFFFFu));
            outY = float(uint16_t(w0 >> 16));
            return true;
        case K::Int8x4:
            outX = float(int8_t(w0 & 0xFFu));
            outY = float(int8_t((w0 >> 8) & 0xFFu));
            return true;
        case K::Uint8x4:
            outX = float(w0 & 0xFFu);
            outY = float((w0 >> 8) & 0xFFu);
            return true;
        case K::Packed2101010S:
        {
            auto s10 = [](uint32_t b) { return float(int32_t(b << 22) >> 22); };
            outX = s10(w0 & 0x3FFu);
            outY = s10((w0 >> 10) & 0x3FFu);
            return true;
        }
        case K::Packed2101010U:
            outX = float(w0 & 0x3FFu);
            outY = float((w0 >> 10) & 0x3FFu);
            return true;
        case K::Int32:
            if (stride < 2) return false;
            outX = float(int32_t(w0));
            outY = float(int32_t(SwapVertexDword(v[1], endian)));
            return true;
        case K::Uint32:
            if (stride < 2) return false;
            outX = float(w0);
            outY = float(SwapVertexDword(v[1], endian));
            return true;
        default:
            return false;
        }
    }

    // Determines which of v0, v1, v2 holds the 90-degree corner of a Xenos
    // DI_PT_RECTLIST rectangle (0, 1, or 2), respecting vertex fetch endianness
    // and integer/float16/float32 vertex formats.
    uint8_t DetectRectCorner(const uint32_t* vertices, uint32_t stride, uint32_t rect,
                             uint32_t endian, const uint8_t (&kinds)[16],
                             shader::VertexDwordKind& outFallbackKind)
    {
        outFallbackKind = shader::VertexDwordKind(kinds[0]);
        const uint32_t* v0 = vertices + (rect * 3 + 0) * stride;
        const uint32_t* v1 = vertices + (rect * 3 + 1) * stride;
        const uint32_t* v2 = vertices + (rect * 3 + 2) * stride;

        auto pickCorner = [](float x0, float y0, float x1, float y1, float x2, float y2,
                             uint8_t& corner, float& minDot, float& maxDot) -> bool {
            if (!std::isfinite(x0) || !std::isfinite(y0) ||
                !std::isfinite(x1) || !std::isfinite(y1) ||
                !std::isfinite(x2) || !std::isfinite(y2))
                return false;
            const float d0 = std::fabs((x1 - x0) * (x2 - x0) + (y1 - y0) * (y2 - y0));
            const float d1 = std::fabs((x0 - x1) * (x2 - x1) + (y0 - y1) * (y2 - y1));
            const float d2 = std::fabs((x0 - x2) * (x1 - x2) + (y0 - y2) * (y1 - y2));
            maxDot = std::max({ d0, d1, d2 });
            if (d1 <= d0 && d1 <= d2) { corner = 1; minDot = d1; }
            else if (d2 <= d0 && d2 <= d1) { corner = 2; minDot = d2; }
            else { corner = 0; minDot = d0; }
            return maxDot > 0.0f;
        };

        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f;
        if (kinds[0] != 0 &&
            ExtractVertexXY(v0, stride, endian, kinds, x0, y0) &&
            ExtractVertexXY(v1, stride, endian, kinds, x1, y1) &&
            ExtractVertexXY(v2, stride, endian, kinds, x2, y2))
        {
            uint8_t corner = 1;
            float minDot = 0.0f, maxDot = 0.0f;
            if (pickCorner(x0, y0, x1, y1, x2, y2, corner, minDot, maxDot) &&
                minDot <= 1e-2f * maxDot)
                return corner;
        }

        if (stride >= 2)
        {
            const float fx0 = std::bit_cast<float>(SwapVertexDword(v0[0], endian));
            const float fy0 = std::bit_cast<float>(SwapVertexDword(v0[1], endian));
            const float fx1 = std::bit_cast<float>(SwapVertexDword(v1[0], endian));
            const float fy1 = std::bit_cast<float>(SwapVertexDword(v1[1], endian));
            const float fx2 = std::bit_cast<float>(SwapVertexDword(v2[0], endian));
            const float fy2 = std::bit_cast<float>(SwapVertexDword(v2[1], endian));
            uint8_t corner = 1;
            float minDot = 0.0f, maxDot = 0.0f;
            if (pickCorner(fx0, fy0, fx1, fy1, fx2, fy2, corner, minDot, maxDot) &&
                maxDot < 1e12f && minDot <= 1e-2f * maxDot)
            {
                outFallbackKind = shader::VertexDwordKind::Float32;
                return corner;
            }
        }

        const uint32_t p0 = SwapVertexDword(v0[0], endian);
        const uint32_t p1 = SwapVertexDword(v1[0], endian);
        const uint32_t p2 = SwapVertexDword(v2[0], endian);
        uint8_t hCorner = 1;
        float hMin = 0.0f, hMax = 0.0f;
        if (pickCorner(UnpackXboxHalf(uint16_t(p0 & 0xFFFFu)), UnpackXboxHalf(uint16_t(p0 >> 16)),
                       UnpackXboxHalf(uint16_t(p1 & 0xFFFFu)), UnpackXboxHalf(uint16_t(p1 >> 16)),
                       UnpackXboxHalf(uint16_t(p2 & 0xFFFFu)), UnpackXboxHalf(uint16_t(p2 >> 16)),
                       hCorner, hMin, hMax) &&
            hMin <= 1e-2f * hMax)
        {
            outFallbackKind = shader::VertexDwordKind::Float16x2;
            return hCorner;
        }
        return 1;
    }

    // Cyclically rotates (v0, v1, v2) in-place so the 90-degree corner sits at
    // slot 1 while preserving triangle winding {0, 1, 2}, then computes the
    // fourth corner d = slot0 + slot2 - slot1 for {0, 1, 2, 0, 2, d}.
    void RotateAndBuildFourthCorner(uint32_t* vertices, uint32_t stride, uint32_t rect,
                                    uint32_t at, uint8_t rightCorner, uint32_t endian,
                                    const uint8_t (&kinds)[16],
                                    shader::VertexDwordKind fallbackKind)
    {
        uint32_t* s0 = vertices + (rect * 3 + 0) * stride;
        uint32_t* s1 = vertices + (rect * 3 + 1) * stride;
        uint32_t* s2 = vertices + (rect * 3 + 2) * stride;
        if (rightCorner == 2)
        {
            // (v0, v1, v2) -> (v1, v2, v0): even permutation, v2 lands at slot 1.
            for (uint32_t d = 0; d < stride; d++)
            {
                const uint32_t t0 = s0[d];
                s0[d] = s1[d];
                s1[d] = s2[d];
                s2[d] = t0;
            }
        }
        else if (rightCorner == 0)
        {
            // (v0, v1, v2) -> (v2, v0, v1): even permutation, v0 lands at slot 1.
            for (uint32_t d = 0; d < stride; d++)
            {
                const uint32_t t2 = s2[d];
                s2[d] = s1[d];
                s1[d] = s0[d];
                s0[d] = t2;
            }
        }

        using K = shader::VertexDwordKind;
        uint32_t* out = vertices + at * stride;
        for (uint32_t d = 0; d < stride; d++)
        {
            const uint32_t a = SwapVertexDword(s0[d], endian);
            const uint32_t b = SwapVertexDword(s1[d], endian);
            const uint32_t c = SwapVertexDword(s2[d], endian);
            uint32_t value = a;
            if (a == b && b == c)
            {
                value = a;
            }
            else
            {
                K kd = (d < 16 && kinds[d] != 0) ? K(kinds[d]) : fallbackKind;
                if (kd == K::Unknown)
                {
                    const bool finiteF = std::isfinite(std::bit_cast<float>(a)) &&
                                         std::isfinite(std::bit_cast<float>(b)) &&
                                         std::isfinite(std::bit_cast<float>(c));
                    kd = finiteF ? K::Float32 : K::Float16x2;
                }
                switch (kd)
                {
                case K::Int16x2:
                {
                    const int32_t lo = std::clamp<int32_t>(
                        int32_t(int16_t(a & 0xFFFFu)) + int32_t(int16_t(c & 0xFFFFu)) -
                        int32_t(int16_t(b & 0xFFFFu)), -32768, 32767);
                    const int32_t hi = std::clamp<int32_t>(
                        int32_t(int16_t(a >> 16)) + int32_t(int16_t(c >> 16)) -
                        int32_t(int16_t(b >> 16)), -32768, 32767);
                    value = (uint32_t(uint16_t(int16_t(hi))) << 16) | uint16_t(int16_t(lo));
                    break;
                }
                case K::Uint16x2:
                {
                    const int32_t lo = std::clamp<int32_t>(
                        int32_t(a & 0xFFFFu) + int32_t(c & 0xFFFFu) - int32_t(b & 0xFFFFu),
                        0, 65535);
                    const int32_t hi = std::clamp<int32_t>(
                        int32_t(a >> 16) + int32_t(c >> 16) - int32_t(b >> 16),
                        0, 65535);
                    value = (uint32_t(hi) << 16) | uint32_t(lo);
                    break;
                }
                case K::Int8x4:
                {
                    uint32_t packed = 0;
                    for (uint32_t i = 0; i < 4; i++)
                    {
                        const int32_t v = std::clamp<int32_t>(
                            int32_t(int8_t((a >> (i * 8)) & 0xFFu)) +
                            int32_t(int8_t((c >> (i * 8)) & 0xFFu)) -
                            int32_t(int8_t((b >> (i * 8)) & 0xFFu)), -128, 127);
                        packed |= uint32_t(uint8_t(int8_t(v))) << (i * 8);
                    }
                    value = packed;
                    break;
                }
                case K::Uint8x4:
                {
                    uint32_t packed = 0;
                    for (uint32_t i = 0; i < 4; i++)
                    {
                        const int32_t v = std::clamp<int32_t>(
                            int32_t((a >> (i * 8)) & 0xFFu) +
                            int32_t((c >> (i * 8)) & 0xFFu) -
                            int32_t((b >> (i * 8)) & 0xFFu), 0, 255);
                        packed |= uint32_t(v) << (i * 8);
                    }
                    value = packed;
                    break;
                }
                case K::Packed2101010S:
                {
                    auto s10 = [](uint32_t x) { return int32_t(x << 22) >> 22; };
                    auto s2 = [](uint32_t x) { return int32_t(x << 30) >> 30; };
                    const uint32_t x = uint32_t(std::clamp(s10(a) + s10(c) - s10(b), -512, 511)) & 0x3FFu;
                    const uint32_t y = uint32_t(std::clamp(s10(a >> 10) + s10(c >> 10) - s10(b >> 10), -512, 511)) & 0x3FFu;
                    const uint32_t z = uint32_t(std::clamp(s10(a >> 20) + s10(c >> 20) - s10(b >> 20), -512, 511)) & 0x3FFu;
                    const uint32_t w = uint32_t(std::clamp(s2(a >> 30) + s2(c >> 30) - s2(b >> 30), -2, 1)) & 0x3u;
                    value = x | (y << 10) | (z << 20) | (w << 30);
                    break;
                }
                case K::Packed2101010U:
                {
                    auto u10 = [](uint32_t x) { return int32_t(x & 0x3FFu); };
                    auto u2 = [](uint32_t x) { return int32_t(x & 0x3u); };
                    const uint32_t x = uint32_t(std::clamp(u10(a) + u10(c) - u10(b), 0, 1023));
                    const uint32_t y = uint32_t(std::clamp(u10(a >> 10) + u10(c >> 10) - u10(b >> 10), 0, 1023));
                    const uint32_t z = uint32_t(std::clamp(u10(a >> 20) + u10(c >> 20) - u10(b >> 20), 0, 1023));
                    const uint32_t w = uint32_t(std::clamp(u2(a >> 30) + u2(c >> 30) - u2(b >> 30), 0, 3));
                    value = x | (y << 10) | (z << 20) | (w << 30);
                    break;
                }
                case K::Int32:
                    value = uint32_t(int32_t(int64_t(int32_t(a)) + int64_t(int32_t(c)) - int64_t(int32_t(b))));
                    break;
                case K::Uint32:
                    value = uint32_t(std::clamp<int64_t>(int64_t(a) + int64_t(c) - int64_t(b), 0, UINT32_MAX));
                    break;
                case K::Float16x2:
                {
                    const float lo = UnpackXboxHalf(uint16_t(a & 0xFFFFu)) +
                                     UnpackXboxHalf(uint16_t(c & 0xFFFFu)) -
                                     UnpackXboxHalf(uint16_t(b & 0xFFFFu));
                    const float hi = UnpackXboxHalf(uint16_t(a >> 16)) +
                                     UnpackXboxHalf(uint16_t(c >> 16)) -
                                     UnpackXboxHalf(uint16_t(b >> 16));
                    value = (uint32_t(PackXboxHalf(hi)) << 16) | uint32_t(PackXboxHalf(lo));
                    break;
                }
                case K::Float32:
                default:
                    value = std::bit_cast<uint32_t>(std::bit_cast<float>(a) +
                                                    std::bit_cast<float>(c) -
                                                    std::bit_cast<float>(b));
                    break;
                }
            }
            out[d] = SwapVertexDword(value, endian);
        }
    }

    uint64_t VertexRange(uint32_t lowest, uint32_t highest)
    {
        return (uint64_t(lowest) << 32) | highest;
    }

    ConstantOffsets WriteConstants(const gpu::RegisterFile& r,
                                   const shader::Translation& program,
                                   const shader::Translation& pixelProgram,
                                   uint32_t lowestVertex, uint32_t highestVertex,
                                   uint32_t rectangles,
                                   uint32_t rectIndexAddress,
                                   bool rectIndex32,
                                   int32_t rectVertexOffset)
    {
        const uint32_t (&subs)[3] = program.vertexFetchSubs;
        ConstantOffsets out{ 0, 0, 0, 0, 0, false };

        out.vertexFloats = WriteConstantWindow(r, gpu::SQ_VS_CONST, 0,
                                               ConstantsNeeded(program));
        if (out.vertexFloats == UINT32_MAX) return out;
        out.pixelFloats = WriteConstantWindow(r, gpu::SQ_PS_CONST, 1,
                                              ConstantsNeeded(pixelProgram));
        if (out.pixelFloats == UINT32_MAX) return out;
        if (g.drawRecord)
            NoteConstantWindows(r, ConstantsNeeded(program), ConstantsNeeded(pixelProgram));

        // The assembled block depends on the fetch registers and on which groups
        // the shader reads, and the vertex copies it points at stay where they are
        // for the rest of the frame -- so an unchanged pair is the same block.
        const uint64_t fetchStamp = r.StampOf(gpu::kConstantBaseFetch, 32 * 6);
        const uint32_t texMask = program.textureMask | pixelProgram.textureMask;
        auto isFloatHostFormat = [](VkFormat fmt) {
            switch (fmt)
            {
            case VK_FORMAT_R16_SFLOAT:
            case VK_FORMAT_R16G16_SFLOAT:
            case VK_FORMAT_R16G16B16A16_SFLOAT:
            case VK_FORMAT_R32_SFLOAT:
            case VK_FORMAT_R32G32_SFLOAT:
            case VK_FORMAT_R32G32B32A32_SFLOAT:
                return true;
            default:
                return false;
            }
        };
        uint64_t resolveBiasStamp = 0;
        if (texMask)
        {
            static uint64_t s_biasFrame = UINT64_MAX;
            static uint64_t s_biasFetchStamp = UINT64_MAX;
            static uint64_t s_biasResSer = UINT64_MAX;
            static uint32_t s_biasMask = 0;
            static uint64_t s_biasValue = 0;
            const uint64_t curResSer = ResolveSerial();
            if (s_biasFrame == g.frames && s_biasFetchStamp == fetchStamp &&
                s_biasResSer == curResSer && s_biasMask == texMask)
            {
                resolveBiasStamp = s_biasValue;
            }
            else
            {
                for (uint32_t s = 0; s < 32; s++)
                {
                    if (!(texMask & (1u << s))) continue;
                    gpu::TextureFetch tf;
                    for (uint32_t i = 0; i < 6; i++) tf.d[i] = r[gpu::kConstantBaseFetch + s * 6 + i];
                    if (!tf.IsTexture() || !tf.BaseAddress()) continue;
                    const Resolved* res = FindResolvedForFetch(tf);
                    if (res && res->view)
                    {
                        const int32_t netBias = EffectiveResolveExpBias(*res, tf);
                        const bool clearIntBit = (tf.d[3] & 1u) != 0 && isFloatHostFormat(res->format);
                        if (netBias != 0 || clearIntBit)
                            resolveBiasStamp ^= (uint64_t(uint8_t(int8_t(netBias))) << ((s & 7u) * 8u)) ^
                                                (uint64_t(clearIntBit ? 0x55u : 0u) << ((s & 7u) * 8u)) ^
                                                (uint64_t(s + 1u) * 0x9E3779B97F4A7C15ull);
                    }
                }
                s_biasFrame = g.frames;
                s_biasFetchStamp = fetchStamp;
                s_biasResSer = curResSer;
                s_biasMask = texMask;
                s_biasValue = resolveBiasStamp;
            }
        }
        const uint64_t boolStamp = r.StampOf(gpu::kConstantBaseBool, 8);
        if (g.booleans.valid && g.booleans.stamp == boolStamp)
        {
            g.arenaReused[kArenaConstants] += 8 * 4;
            out.booleans = g.booleans.at;
        }
        else
        {
            out.booleans = CopyIntoArena(&r.values[gpu::kConstantBaseBool], 8 * 4, kArenaConstants);
            if (out.booleans == UINT32_MAX) return out;
            g.booleans = { boolStamp, 0, out.booleans, true };
        }

        const uint64_t loopStamp = r.StampOf(gpu::kConstantBaseLoop, 32);
        if (g.loops.valid && g.loops.stamp == loopStamp)
        {
            g.arenaReused[kArenaConstants] += 32 * 4;
            out.loops = g.loops.at;
        }
        else
        {
            out.loops = CopyIntoArena(&r.values[gpu::kConstantBaseLoop], 32 * 4, kArenaConstants);
            if (out.loops == UINT32_MAX) return out;
            g.loops = { loopStamp, 0, out.loops, true };
        }

        // Only reuse the rewritten fetch block across draws when the shader reads
        // zero vertex fetch buffers ((subs[0]|subs[1]|subs[2]) == 0): Frostbite
        // reuses dynamic vertex ring buffers (particles, UI, skinned meshes) at the
        // same guest physical address + [lowestVertex, highestVertex] range within
        // one frame without changing the fetch constant registers.
        const bool hasVertexFetches = (subs[0] | subs[1] | subs[2]) != 0;
        const bool fetchCached = !rectangles && !hasVertexFetches && !resolveBiasStamp &&
                                 g.fetchBlock.valid && g.fetchBlock.stamp == fetchStamp &&
                                 std::equal(subs, subs + 3, g.fetchSubs);

        // The fetch window is 32 groups of six dwords; the shader sees 96
        // constants of two dwords each, padded to a vec4.
        if (fetchCached)
        {
            if (g.drawRecord) NoteVertexWindow(nullptr, 0);
            g.arenaReused[kArenaConstants] += 96 * 16;
            out.fetch = g.fetchBlock.at;
            out.ok = true;
            return out;
        }
        out.fetch = Allocate(96 * 16, kArenaConstants);
        if (out.fetch == UINT32_MAX) return out;
        // Assembled here and copied across once: the arena is write-combined
        // memory, and the rewriting below reads back what it has just written.
        alignas(64) uint32_t fetch[96 * 4];
        {
            static uint64_t s_tmplFrame = UINT64_MAX;
            static uint64_t s_tmplStamp = UINT64_MAX;
            static uint64_t s_tmplResSer = UINT64_MAX;
            static uint32_t s_tmplMask = 0;
            alignas(64) static uint32_t s_tmplWords[96 * 4]{};
            const uint64_t curResSer = ResolveSerial();
            if (s_tmplFrame == g.frames && s_tmplStamp == fetchStamp &&
                s_tmplResSer == curResSer && s_tmplMask == texMask)
            {
                std::memcpy(fetch, s_tmplWords, sizeof fetch);
            }
            else
            {
                std::memset(fetch, 0, sizeof fetch);
                for (uint32_t group = 0; group < 32; group++)
                {
                    const uint32_t* source = &r.values[gpu::kConstantBaseFetch + group * 6];
                    for (uint32_t sub = 0; sub < 3; sub++)
                    {
                        uint32_t* entry = fetch + (group * 3 + sub) * 4;
                        entry[0] = source[sub * 2];
                        entry[1] = source[sub * 2 + 1];
                    }
                    if ((texMask & (1u << group)) && (source[0] & 3u) == 2u)
                    {
                        gpu::TextureFetch tf;
                        for (uint32_t i = 0; i < 6; i++) tf.d[i] = source[i];
                        if (tf.BaseAddress())
                        {
                            if (const Resolved* res = FindResolvedForFetch(tf); res && res->view)
                            {
                                const int32_t netBias = EffectiveResolveExpBias(*res, tf);
                                const bool clearIntBit = (tf.d[3] & 1u) != 0 && isFloatHostFormat(res->format);
                                if (netBias != 0 || clearIntBit)
                                {
                                    uint32_t& d3 = fetch[(group * 3 + 1) * 4 + 1];
                                    if (clearIntBit) d3 &= ~1u;
                                    if (netBias != 0)
                                    {
                                        const int32_t cur = int32_t(d3 << 13) >> 26;
                                        const int32_t adj = std::clamp<int32_t>(cur + netBias, -32, 31);
                                        d3 = (d3 & ~0x0007E000u) | ((uint32_t(adj) & 0x3Fu) << 13);
                                    }
                                }
                            }
                        }
                    }
                }
                std::memcpy(s_tmplWords, fetch, sizeof fetch);
                s_tmplFrame = g.frames;
                s_tmplStamp = fetchStamp;
                s_tmplResSer = curResSer;
                s_tmplMask = texMask;
            }
        }

        // A vertex fetch constant holds a physical address. Rather than making all of
        // guest memory addressable by the GPU, the data each fetch names is copied
        // into the frame arena and the address rewritten to point at the copy -- so
        // the shader's arithmetic is untouched and only what a draw reads crosses.
        // What has been copied for this draw, so two of its fetch slots naming one
        // buffer copy it once. It does not outlive the draw: see below.
        constexpr uint32_t kFetchSlots = 32 * 3;
        struct Made { uint32_t address, base, first, dwords; };
        Made made[kFetchSlots];          // every entry is written before it is read
        uint32_t madeCount = 0;
        static std::vector<uint8_t> rectCorners;
        bool rectCornersChosen = false;
        if (rectangles) rectCorners.assign(rectangles, 1);
        for (uint32_t group = 0; group < 32; group++)
        {
            for (uint32_t sub = 0; sub < 3; sub++)
            {
                if (!(subs[sub] & (1u << group))) continue;
                uint32_t* entry = fetch + (group * 3 + sub) * 4;
                const uint32_t type = entry[0] & 3;
                if (type != 3) continue;                       // not a vertex fetch
                const uint32_t declared = (entry[1] >> 2) & 0xFFFFFF;
                if (!declared) { entry[0] = 0; continue; }
                const uint32_t va = kernel::FromPhysical(entry[0] & ~3u);
                if (!va) { entry[0] = 0; continue; }
                if (g.drawRecord) NoteVertexBuffer(entry[0] & ~3u);

                // The window the program reaches, not the extent the constant spans:
                // a model near the end of a shared vertex heap is indexed from the
                // heap's base, so the prefix below it is as large as the buffer.
                const uint32_t slot = group * 3 + sub;
                const uint32_t stride = program.vertexFetchStride[slot];

                if (rectangles && stride)
                {
                    const uint32_t given = rectangles * 3;
                    const uint32_t total = given + rectangles;
                    const uint32_t at = Allocate(total * stride * 4, kArenaVertices);
                    if (at == UINT32_MAX) return out;
                    // The fourth corners are worked out from the other three, so
                    // the vertices are put together here and not in the arena,
                    // which is not memory to read back from.
                    const size_t totalDwords = size_t(total) * stride;
                    uint32_t stackCorners[64]{};
                    static std::vector<uint32_t> corners;
                    uint32_t* vertices = stackCorners;
                    if (totalDwords > 64)
                    {
                        corners.assign(totalDwords, 0);
                        vertices = corners.data();
                    }
                    if (rectIndexAddress)
                    {
                        typedef uint32_t Unaligned32 __attribute__((aligned(1), may_alias));
                        typedef uint16_t Unaligned16 __attribute__((aligned(1), may_alias));
                        const uint8_t* idxBase = guest::Base() + rectIndexAddress;
                        const uint8_t* vtxBase = guest::Base() + va;
                        for (uint32_t v = 0; v < given; v++)
                        {
                            const uint32_t rawIdx = rectIndex32
                                ? __builtin_bswap32(reinterpret_cast<const Unaligned32*>(idxBase)[v])
                                : uint32_t(__builtin_bswap16(reinterpret_cast<const Unaligned16*>(idxBase)[v]));
                            const int64_t signedVtx = int64_t(rawIdx) + int64_t(rectVertexOffset);
                            if (signedVtx < 0) continue;
                            const uint64_t vtxDword = uint64_t(signedVtx) * stride;
                            if (vtxDword + stride <= declared)
                            {
                                std::memcpy(vertices + size_t(v) * stride,
                                            vtxBase + vtxDword * 4u,
                                            stride * 4u);
                            }
                        }
                        if (g.drawRecord)
                        {
                            const uint32_t startDword = uint32_t(std::min<uint64_t>(
                                uint64_t(lowestVertex) * stride, declared));
                            const uint32_t span = uint32_t(std::min<uint64_t>(
                                uint64_t(highestVertex - lowestVertex + 1u) * stride,
                                declared - startDword));
                            NoteVertexWindow(vtxBase + startDword * 4u, span * 4u);
                        }
                    }
                    else
                    {
                        const uint32_t startDword = uint32_t(std::min<uint64_t>(
                            uint64_t(lowestVertex) * stride, declared));
                        const uint32_t have = std::min(given * stride, declared - startDword);
                        if (have) std::memcpy(vertices, guest::Base() + va + startDword * 4, have * 4);
                        if (g.drawRecord) NoteVertexWindow(guest::Base() + va + startDword * 4, have * 4);
                    }
                    const uint32_t endian = entry[1] & 3u;
                    for (uint32_t rect = 0; rect < rectangles; rect++)
                    {
                        shader::VertexDwordKind fallbackKind = shader::VertexDwordKind::Unknown;
                        const uint8_t detected = DetectRectCorner(
                            vertices, stride, rect, endian, program.vertexDwordKind[slot],
                            fallbackKind);
                        if (!rectCornersChosen) rectCorners[rect] = detected;
                        RotateAndBuildFourthCorner(vertices, stride, rect, given + rect,
                                                   rectCorners[rect], endian,
                                                   program.vertexDwordKind[slot], fallbackKind);
                    }
                    rectCornersChosen = true;
                    std::memcpy(g.arenaMapped + at, vertices, totalDwords * 4);
                    entry[0] = at | type;
                    continue;
                }

                const bool computedIndex =
                    (program.vertexFetchComputedSubs[sub] & (1u << group)) != 0;
                const uint64_t from = computedIndex ? 0ull : (uint64_t(lowestVertex) * stride);
                const uint64_t to = computedIndex
                    ? uint64_t(declared)
                    : (uint64_t(highestVertex) * stride + program.vertexFetchTail[slot]);
                // The copy stops at the end of the buffer the fetch constant
                // declares; a window that starts past it has nothing to copy.
                if (from >= declared) { entry[0] = 0; continue; }
                uint32_t first = uint32_t(from);
                const uint32_t last = uint32_t(std::min<uint64_t>(to, declared));
                if (last <= first) { entry[0] = 0; continue; }
                uint32_t words = last - first;
                if (g.drawRecord) NoteVertexWindow(guest::Base() + va + first * 4, words * 4);

                // Pages the title has not written since the shadow copied them
                // are read there, at the guest's own address, and not copied.
                const uint32_t physical = entry[0] & ~3u;
                if (g.shadowBase && va == guest::kPhysicalBase + physical &&
                    gpu::watch::Serve(physical + first * 4, words * 4, g.submissionSerial + 1,
                                      CompletedSerial, g.frames))
                {
                    g.arenaReused[kArenaVertices] += words * 4;
                    entry[0] = (g.shadowBase + physical) | type;
                    continue;
                }

                // Ensure `at >= first * 4` so `(at - first * 4) >> 2` never wraps
                // across the 30-bit dword-offset field in `entry[0]`.
                const uint32_t nextAligned =
                    g.arenaBase + ((g.arenaUsed + g.uniformAlignment - 1) & ~(g.uniformAlignment - 1));
                if (first * 4 > nextAligned)
                {
                    if (last <= (1u << 20))
                    {
                        first = 0;
                        words = last;
                    }
                    else
                    {
                        if (Allocate(first * 4 - nextAligned, kArenaVertices) == UINT32_MAX)
                            return out;
                    }
                }

                // One copy serves the other fetch slots of THIS draw that name
                // the same buffer, and no draw after it. Nothing stamps a write
                // to guest memory the way the register file stamps its own, so a
                // copy made earlier in the frame cannot be told apart from one
                // the title has overwritten since -- and it does overwrite, into
                // a ring of dynamic geometry it reuses within the frame. Serving
                // that stale copy draws one mesh through another's indices,
                // which is a triangle stretched across the screen. Measured:
                // holding the copies for a whole frame saved 3 MB of the 12 MB
                // copied per frame here, and cost correctness for it.
                Made* found = nullptr;
                for (uint32_t i = 0; i < madeCount; i++)
                    if (made[i].address == (entry[0] & ~3u)) { found = &made[i]; break; }
                const bool covered = found && found->dwords && found->first <= first &&
                                     found->first + found->dwords >= last;
                if (covered)
                {
                    g.arenaReused[kArenaVertices] += words * 4;
                    entry[0] = found->base | type;
                    continue;
                }

                const uint32_t physAddr = entry[0] & ~3u;
                const uint32_t reqStart = physAddr + first * 4u;
                const uint32_t reqEnd   = physAddr + last * 4u;
                const uint8_t* srcPtr = guest::Base() + va + first * 4;
                const size_t byteCount = size_t(words) * 4u;

                // Per-submission physical vertex range deduplication cache:
                // Frostbite binds sub-meshes inside shared 1-2 MB physical vertex heaps by
                // offsetting `physAddr = heapBase + subMeshOffset` with `declared = (heapEnd - physAddr) / 4`.
                // Matching by physical range `[physStart, physEnd)` and pre-aligning large
                // computed-index uploads to 1 MB physical boundaries uploads each shared heap
                // once per submission instead of 350+ times per frame.
                struct UploadedPhysRange
                {
                    uint64_t epoch;
                    uint32_t physStart;
                    uint32_t physEnd;
                    uint32_t arenaAt;
                };
                static constexpr uint32_t kUploadedRangeCap = 64;
                static UploadedPhysRange s_uploadedRanges[kUploadedRangeCap]{};
                static uint32_t s_uploadedRangeCursor = 0;
                const uint64_t curVertEpoch = (g.frames << 20) ^ (g.submissionSerial << 4) ^ g.slot;

                if (!g.drawRecord && byteCount <= (2u << 20))
                {
                    for (uint32_t i = 0; i < kUploadedRangeCap; ++i)
                    {
                        const UploadedPhysRange& r = s_uploadedRanges[i];
                        if (r.epoch == curVertEpoch &&
                            r.physStart <= reqStart &&
                            reqEnd <= r.physEnd)
                        {
                            const uint32_t subAt = r.arenaAt + (reqStart - r.physStart);
                            if (subAt >= first * 4u && subAt + byteCount <= g.arenaBytes)
                            {
                                const uint8_t* arenaPtr = g.arenaMapped + subAt;
                                bool match = false;
                                if (byteCount <= 65536u)
                                {
                                    // Full byte-for-byte verification for <= 64 KB windows so mid-frame
                                    // CPU ring writes (decals, debris, particles, dynamic meshes) are
                                    // never missed inside a page.
                                    match = (std::memcmp(arenaPtr, srcPtr, byteCount) == 0);
                                }
                                else if (computedIndex)
                                {
                                    // Dense 512-byte stride verification across large shared static mesh
                                    // heaps (> 64 KB, computedIndex=true).
                                    match = (std::memcmp(arenaPtr, srcPtr, 64u) == 0) &&
                                            (std::memcmp(arenaPtr + byteCount - 64u, srcPtr + byteCount - 64u, 64u) == 0);
                                    for (size_t off = 512u; match && off + 64u < byteCount; off += 512u)
                                    {
                                        if (std::memcmp(arenaPtr + off, srcPtr + off, 64u) != 0)
                                            match = false;
                                    }
                                }
                                if (match)
                                {
                                    const uint32_t baseField = subAt - first * 4u;
                                    g.arenaReused[kArenaVertices] += uint32_t(byteCount);
                                    if (!found && madeCount < kFetchSlots) found = &made[madeCount++];
                                    if (found) *found = { physAddr, baseField, first, words };
                                    entry[0] = baseField | type;
                                    goto next_vertex_slot;
                                }
                            }
                        }
                    }
                }

                {
                    const uint32_t uploadAt = CopyIntoArena(srcPtr, uint32_t(byteCount), kArenaVertices);
                    if (uploadAt == UINT32_MAX) return out;

                    const uint32_t baseField = uploadAt - first * 4u;
                    if (!found && madeCount < kFetchSlots) found = &made[madeCount++];
                    if (found) *found = { physAddr, baseField, first, words };
                    if (!g.drawRecord && byteCount <= (2u << 20) &&
                        (byteCount <= 65536u || computedIndex))
                    {
                        uint32_t slotIdx = UINT32_MAX;
                        for (uint32_t i = 0; i < kUploadedRangeCap; ++i)
                        {
                            if (s_uploadedRanges[i].epoch != curVertEpoch ||
                                (s_uploadedRanges[i].physStart == reqStart &&
                                 s_uploadedRanges[i].physEnd == reqEnd))
                            {
                                slotIdx = i;
                                break;
                            }
                        }
                        if (slotIdx == UINT32_MAX)
                            slotIdx = (s_uploadedRangeCursor++) & (kUploadedRangeCap - 1u);
                        s_uploadedRanges[slotIdx] = { curVertEpoch, reqStart, reqEnd, uploadAt };
                    }
                    entry[0] = baseField | type;
                }
            next_vertex_slot:;
            }
        }

        std::memcpy(g.arenaMapped + out.fetch, fetch, sizeof fetch);
        if (!rectangles && !hasVertexFetches && !resolveBiasStamp)
        {
            g.fetchBlock = { fetchStamp, 0, out.fetch, true };
            std::copy(subs, subs + 3, g.fetchSubs);
        }
        else
        {
            g.fetchBlock.valid = false;
        }
        out.ok = true;
        return out;
    }

    // Byte-swapped into the arena, and the lowest and highest vertex named on
    // the way through. A list of nothing but restarts comes out lowest above
    // highest, which WriteIndices turns into vertex 0. Written
    // without a branch -- the restart index counts as
    // zero toward the highest, and as the largest value it can never be the
    // lowest -- so the loop vectorises; cloned for AVX2, picked at run time.
    // Nothing is read back from `out`, which is write-combined memory.
    template <typename T>
    __attribute__((always_inline)) inline
    void SwapIndices(const uint8_t* source, T* out, uint32_t count, T& lowest, T& highest)
    {
        typedef T Unaligned __attribute__((aligned(1), may_alias));
        const Unaligned* in = reinterpret_cast<const Unaligned*>(source);
        constexpr T restart = T(~T(0));
        T low = restart, high = 0;
        for (uint32_t i = 0; i < count; i++)
        {
            T value;
            if constexpr (sizeof(T) == 2) value = T(__builtin_bswap16(in[i]));
            else                          value = T(__builtin_bswap32(in[i]));
            out[i] = value;
            low = value < low ? value : low;
            const T counted = value == restart ? T(0) : value;
            high = counted > high ? counted : high;
        }
        lowest = low;
        highest = high;
    }

    // An AVX2 copy beside the baseline one on x86; arm64's NEON is always there.
#if defined(__x86_64__)
#define MW2_INDEX_CLONES __attribute__((target_clones("avx2", "default")))
#else
#define MW2_INDEX_CLONES
#endif

    MW2_INDEX_CLONES
    void SwapIndices16(const uint8_t* source, uint16_t* out, uint32_t count, uint16_t& lowest,
                       uint16_t& highest)
    {
#if defined(__aarch64__)
        uint32_t i = 0;
        uint16_t low = 0xFFFFu, high = 0u;
        if (count >= 16u)
        {
            const uint16x8_t vRestart = vdupq_n_u16(0xFFFFu);
            uint16x8_t vLow0 = vRestart, vLow1 = vRestart;
            uint16x8_t vHigh0 = vdupq_n_u16(0u), vHigh1 = vdupq_n_u16(0u);
            for (; i + 16u <= count; i += 16u)
            {
                const uint16x8_t v0 = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(source + i * 2u)));
                const uint16x8_t v1 = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(source + i * 2u + 16u)));
                vst1q_u16(out + i, v0);
                vst1q_u16(out + i + 8u, v1);
                vLow0 = vminq_u16(vLow0, v0);
                vLow1 = vminq_u16(vLow1, v1);
                vHigh0 = vmaxq_u16(vHigh0, vbicq_u16(v0, vceqq_u16(v0, vRestart)));
                vHigh1 = vmaxq_u16(vHigh1, vbicq_u16(v1, vceqq_u16(v1, vRestart)));
            }
            low = vminvq_u16(vminq_u16(vLow0, vLow1));
            high = vmaxvq_u16(vmaxq_u16(vHigh0, vHigh1));
        }
        typedef uint16_t Unaligned16 __attribute__((aligned(1), may_alias));
        const Unaligned16* in = reinterpret_cast<const Unaligned16*>(source);
        for (; i < count; i++)
        {
            const uint16_t value = __builtin_bswap16(in[i]);
            out[i] = value;
            low = value < low ? value : low;
            const uint16_t counted = value == 0xFFFFu ? 0u : value;
            high = counted > high ? counted : high;
        }
        lowest = low;
        highest = high;
#else
        SwapIndices(source, out, count, lowest, highest);
#endif
    }

    MW2_INDEX_CLONES
    void SwapIndices32(const uint8_t* source, uint32_t* out, uint32_t count, uint32_t& lowest,
                       uint32_t& highest)
    {
#if defined(__aarch64__)
        uint32_t i = 0;
        uint32_t low = 0xFFFFFFFFu, high = 0u;
        if (count >= 8u)
        {
            const uint32x4_t vRestart = vdupq_n_u32(0xFFFFFFFFu);
            uint32x4_t vLow0 = vRestart, vLow1 = vRestart;
            uint32x4_t vHigh0 = vdupq_n_u32(0u), vHigh1 = vdupq_n_u32(0u);
            for (; i + 8u <= count; i += 8u)
            {
                const uint32x4_t v0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(source + i * 4u)));
                const uint32x4_t v1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(source + i * 4u + 16u)));
                vst1q_u32(out + i, v0);
                vst1q_u32(out + i + 4u, v1);
                vLow0 = vminq_u32(vLow0, v0);
                vLow1 = vminq_u32(vLow1, v1);
                vHigh0 = vmaxq_u32(vHigh0, vbicq_u32(v0, vceqq_u32(v0, vRestart)));
                vHigh1 = vmaxq_u32(vHigh1, vbicq_u32(v1, vceqq_u32(v1, vRestart)));
            }
            low = vminvq_u32(vminq_u32(vLow0, vLow1));
            high = vmaxvq_u32(vmaxq_u32(vHigh0, vHigh1));
        }
        typedef uint32_t Unaligned32 __attribute__((aligned(1), may_alias));
        const Unaligned32* in = reinterpret_cast<const Unaligned32*>(source);
        for (; i < count; i++)
        {
            const uint32_t value = __builtin_bswap32(in[i]);
            out[i] = value;
            low = value < low ? value : low;
            const uint32_t counted = value == 0xFFFFFFFFu ? 0u : value;
            high = counted > high ? counted : high;
        }
        lowest = low;
        highest = high;
#else
        SwapIndices(source, out, count, lowest, highest);
#endif
    }

    // Indices are big-endian in guest memory and the hardware reads them that
    // way; Vulkan does not. `lowest` and `highest` bound the window of the vertex
    // buffer the draw can reach.
    uint32_t WriteIndices(uint32_t address, uint32_t count, bool wide,
                          uint32_t& lowest, uint32_t& highest)
    {
        // Copied afresh for every draw. One call is one draw, so a cache here
        // could only ever serve a later draw from an earlier draw's bytes, and
        // an index buffer the title rewrites within the frame -- its dynamic
        // geometry does -- would then be drawn twice from the first version.
        const uint32_t bytes = count * (wide ? 4 : 2);
        const uint32_t at = Allocate(bytes, kArenaIndices);
        if (at == UINT32_MAX) return at;
        const uint8_t* source = guest::Base() + address;
        if (g.drawRecord) NoteIndices(source, bytes);
        if (wide)
        {
            SwapIndices32(source, reinterpret_cast<uint32_t*>(g.arenaMapped + at), count,
                          lowest, highest);
        }
        else
        {
            uint16_t low, high;
            SwapIndices16(source, reinterpret_cast<uint16_t*>(g.arenaMapped + at), count,
                          low, high);
            lowest = low;
            highest = high;
        }
        if (lowest > highest) lowest = highest;
        return at;
    }
}

#endif  // MW2_HAVE_VULKAN
