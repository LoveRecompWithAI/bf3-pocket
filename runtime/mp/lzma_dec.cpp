// C++20, runtime/mp/lzma_dec.cpp, Linux x86_64 & iOS ARM64
// Original LZMA/LZMA2 decoder. Structure follows the format description (range coder with
// 11-bit probabilities, 12-state machine, literal/match/rep decoding, LZMA2 chunk framing).
#include "lzma_dec.h"

#include <algorithm>
#include <cstring>
#include <memory>

namespace mp::lzma
{
    namespace
    {
        using Prob = uint16_t;
        constexpr unsigned kNumBitModelTotalBits = 11;
        constexpr unsigned kBitModelTotal = 1u << kNumBitModelTotalBits;
        constexpr unsigned kNumMoveBits = 5;
        constexpr unsigned kTopValue = 1u << 24;
        constexpr unsigned kNumStates = 12;
        constexpr unsigned kNumPosBitsMax = 4;
        constexpr unsigned kNumLenToPosStates = 4;
        constexpr unsigned kEndPosModelIndex = 14;
        constexpr unsigned kNumFullDistances = 1u << (kEndPosModelIndex >> 1);
        constexpr unsigned kNumAlignBits = 4;
        constexpr unsigned kMatchMinLen = 2;

        // Buffered input shared by every chunk of a stream.
        struct Input
        {
            const Reader& read;
            uint8_t buf[1 << 16];
            size_t pos = 0, len = 0;
            bool eof = false;
            explicit Input(const Reader& r) : read(r) {}
            bool Refill()
            {
                if (eof) return false;
                len = read(buf, sizeof(buf)); pos = 0;
                if (!len) { eof = true; return false; }
                return true;
            }
            inline bool Byte(uint8_t& b)
            {
                if (pos == len && !Refill()) return false;
                b = buf[pos++];
                return true;
            }
        };

        // Circular dictionary that flushes decoded bytes to the writer.
        struct Window
        {
            std::unique_ptr<uint8_t[]> buf;
            uint32_t size = 0, pos = 0, flushed = 0;
            uint64_t total = 0;
            bool full = false;
            const Writer* out = nullptr;
            bool failed = false;

            void Create(uint32_t dictSize, const Writer& w)
            {
                size = std::max<uint32_t>(dictSize, 1u << 16);
                buf.reset(new uint8_t[size]);
                out = &w;
            }
            void Reset() { full = false; Flush(); pos = 0; flushed = 0; }
            void Flush()
            {
                if (pos > flushed && !failed)
                    if (!(*out)(buf.get() + flushed, pos - flushed)) failed = true;
                flushed = pos;
            }
            inline void Put(uint8_t b)
            {
                buf[pos++] = b; total++;
                if (pos == size) { Flush(); pos = 0; flushed = 0; full = true; }
            }
            inline uint8_t Get(uint32_t dist) const // dist >= 1
            {
                return buf[dist <= pos ? pos - dist : size - dist + pos];
            }
            bool CheckDistance(uint32_t dist) const { return dist <= pos || full; }
            inline void CopyMatch(uint32_t dist, unsigned len)
            {
                uint32_t src = dist <= pos ? pos - dist : size - dist + pos;
                if (src + len <= size && pos + len < size && (src + len <= pos || src >= pos + len || dist >= len))
                {
                    // fast path: no wrap and either no overlap or overlap with dist >= len
                    std::memmove(buf.get() + pos, buf.get() + src, len);
                    pos += len; total += len;
                    return;
                }
                while (len--)
                {
                    Put(buf[src]);
                    if (++src == size) src = 0;
                }
            }
        };

        struct RangeDecoder
        {
            uint32_t range = 0, code = 0;
            Input* in = nullptr;
            bool corrupted = false;

            bool Init(Input& i)
            {
                in = &i; range = 0xFFFFFFFFu; code = 0; corrupted = false;
                uint8_t b;
                if (!in->Byte(b)) return false;
                if (b != 0) corrupted = true;
                for (int k = 0; k < 4; ++k) { if (!in->Byte(b)) return false; code = (code << 8) | b; }
                return code != range;
            }
            inline void Normalize()
            {
                if (range < kTopValue)
                {
                    uint8_t b = 0;
                    if (!in->Byte(b)) corrupted = true;
                    range <<= 8; code = (code << 8) | b;
                }
            }
            inline unsigned Bit(Prob* p)
            {
                const uint32_t v = *p;
                const uint32_t bound = (range >> kNumBitModelTotalBits) * v;
                unsigned sym;
                if (code < bound) { *p = Prob(v + ((kBitModelTotal - v) >> kNumMoveBits)); range = bound; sym = 0; }
                else { *p = Prob(v - (v >> kNumMoveBits)); code -= bound; range -= bound; sym = 1; }
                Normalize();
                return sym;
            }
            uint32_t Direct(unsigned numBits)
            {
                uint32_t res = 0;
                do
                {
                    range >>= 1; code -= range;
                    const uint32_t t = 0u - (code >> 31);
                    code += range & t;
                    if (code == range) corrupted = true;
                    Normalize();
                    res = (res << 1) + (t + 1);
                } while (--numBits);
                return res;
            }
            inline unsigned Tree(Prob* probs, unsigned numBits)
            {
                unsigned m = 1;
                for (unsigned i = 0; i < numBits; ++i) m = (m << 1) + Bit(probs + m);
                return m - (1u << numBits);
            }
            inline unsigned ReverseTree(Prob* probs, unsigned numBits)
            {
                unsigned m = 1, sym = 0;
                for (unsigned i = 0; i < numBits; ++i) { const unsigned b = Bit(probs + m); m = (m << 1) + b; sym |= b << i; }
                return sym;
            }
        };

        struct LenDecoder
        {
            Prob choice, choice2, low[1 << kNumPosBitsMax][8], mid[1 << kNumPosBitsMax][8], high[256];
            void Init()
            {
                choice = choice2 = kBitModelTotal / 2;
                std::fill(&low[0][0], &low[0][0] + sizeof(low) / sizeof(Prob), Prob(kBitModelTotal / 2));
                std::fill(&mid[0][0], &mid[0][0] + sizeof(mid) / sizeof(Prob), Prob(kBitModelTotal / 2));
                std::fill(high, high + 256, Prob(kBitModelTotal / 2));
            }
            inline unsigned Decode(RangeDecoder& rc, unsigned posState)
            {
                if (!rc.Bit(&choice)) return rc.Tree(low[posState], 3);
                if (!rc.Bit(&choice2)) return 8 + rc.Tree(mid[posState], 3);
                return 16 + rc.Tree(high, 8);
            }
        };

        struct Decoder
        {
            unsigned lc = 0, lp = 0, pb = 0;
            std::vector<Prob> lit;
            Prob posSlot[kNumLenToPosStates][1 << 6];
            Prob posDecoders[1 + kNumFullDistances - kEndPosModelIndex];
            Prob align[1 << kNumAlignBits];
            Prob isMatch[kNumStates << kNumPosBitsMax], isRep[kNumStates], isRepG0[kNumStates],
                 isRepG1[kNumStates], isRepG2[kNumStates], isRep0Long[kNumStates << kNumPosBitsMax];
            LenDecoder lenDec, repLenDec;
            unsigned state = 0;
            uint32_t rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
            unsigned pendingLen = 0; // match bytes left over across an LZMA2 chunk boundary

            bool SetProps(unsigned d)
            {
                if (d >= 9 * 5 * 5) return false;
                lc = d % 9; d /= 9; lp = d % 5; pb = d / 5;
                return true;
            }
            void Reset()
            {
                lit.assign(size_t(0x300) << (lc + lp), Prob(kBitModelTotal / 2));
                auto fill = [](Prob* p, size_t n) { std::fill(p, p + n, Prob(kBitModelTotal / 2)); };
                fill(&posSlot[0][0], sizeof(posSlot) / sizeof(Prob));
                fill(posDecoders, std::size(posDecoders));
                fill(align, std::size(align));
                fill(isMatch, std::size(isMatch)); fill(isRep, kNumStates); fill(isRepG0, kNumStates);
                fill(isRepG1, kNumStates); fill(isRepG2, kNumStates); fill(isRep0Long, std::size(isRep0Long));
                lenDec.Init(); repLenDec.Init();
                state = 0; rep0 = rep1 = rep2 = rep3 = 0; pendingLen = 0;
            }

            // Decodes until 'limit' bytes were produced into the window (total position).
            // Returns false on corrupt data.
            bool Decode(RangeDecoder& rc, Window& w, uint64_t limit)
            {
                const uint32_t pbMask = (1u << pb) - 1, lpMask = (1u << lp) - 1;
                while (pendingLen && w.total < limit) { w.Put(w.Get(rep0 + 1)); --pendingLen; }
                while (w.total < limit)
                {
                    if (rc.corrupted || w.failed) return false;
                    const unsigned posState = unsigned(w.total) & pbMask;
                    const unsigned state2 = (state << kNumPosBitsMax) + posState;
                    if (!rc.Bit(&isMatch[state2]))
                    {
                        const unsigned prev = (w.pos || w.full) ? w.Get(1) : 0;
                        Prob* probs = lit.data() + 0x300u * (((unsigned(w.total) & lpMask) << lc) + (prev >> (8 - lc)));
                        unsigned sym = 1;
                        if (state >= 7)
                        {
                            unsigned matchByte = w.Get(rep0 + 1);
                            do
                            {
                                const unsigned mb = (matchByte >> 7) & 1; matchByte <<= 1;
                                const unsigned b = rc.Bit(&probs[((1 + mb) << 8) + sym]);
                                sym = (sym << 1) | b;
                                if (mb != b) break;
                            } while (sym < 0x100);
                        }
                        while (sym < 0x100) sym = (sym << 1) | rc.Bit(&probs[sym]);
                        w.Put(uint8_t(sym - 0x100));
                        state = state < 4 ? 0 : (state < 10 ? state - 3 : state - 6);
                        continue;
                    }
                    unsigned len;
                    if (rc.Bit(&isRep[state]))
                    {
                        if (!w.pos && !w.full) return false;
                        if (!rc.Bit(&isRepG0[state]))
                        {
                            if (!rc.Bit(&isRep0Long[state2]))
                            {
                                state = state < 7 ? 9 : 11;
                                w.Put(w.Get(rep0 + 1));
                                continue;
                            }
                        }
                        else
                        {
                            uint32_t dist;
                            if (!rc.Bit(&isRepG1[state])) dist = rep1;
                            else
                            {
                                if (!rc.Bit(&isRepG2[state])) dist = rep2;
                                else { dist = rep3; rep3 = rep2; }
                                rep2 = rep1;
                            }
                            rep1 = rep0; rep0 = dist;
                        }
                        len = repLenDec.Decode(rc, posState);
                        state = state < 7 ? 8 : 11;
                    }
                    else
                    {
                        rep3 = rep2; rep2 = rep1; rep1 = rep0;
                        len = lenDec.Decode(rc, posState);
                        state = state < 7 ? 7 : 10;
                        const unsigned lenState = std::min(len, kNumLenToPosStates - 1);
                        const unsigned slot = rc.Tree(posSlot[lenState], 6);
                        if (slot < 4) rep0 = slot;
                        else
                        {
                            const unsigned numDirect = (slot >> 1) - 1;
                            uint32_t dist = (2 | (slot & 1)) << numDirect;
                            if (slot < kEndPosModelIndex) dist += rc.ReverseTree(posDecoders + dist - slot, numDirect);
                            else
                            {
                                dist += rc.Direct(numDirect - kNumAlignBits) << kNumAlignBits;
                                dist += rc.ReverseTree(align, kNumAlignBits);
                            }
                            rep0 = dist;
                        }
                        if (rep0 == 0xFFFFFFFFu) return w.total == limit; // end marker
                        if (rep0 >= w.size || !w.CheckDistance(rep0 + 1)) return false;
                    }
                    len += kMatchMinLen;
                    const uint64_t room = limit - w.total;
                    if (len > room) { pendingLen = unsigned(len - room); len = unsigned(room); }
                    w.CopyMatch(rep0 + 1, len);
                }
                return !rc.corrupted && !w.failed;
            }
        };

        uint32_t Lzma2DictSize(uint8_t p)
        {
            if (p > 40) return 0;
            if (p == 40) return 0xFFFFFFFFu;
            return (2u | (p & 1u)) << (p / 2 + 11);
        }
    }

    bool DecodeLzma2(uint8_t props, const Reader& reader, const Writer& out, uint64_t expectedSize)
    {
        const uint32_t dict = Lzma2DictSize(props);
        if (!dict) return false;
        auto in = std::make_unique<Input>(reader);
        auto dec = std::make_unique<Decoder>();
        Window w;
        w.Create(std::min<uint32_t>(dict, 1u << 30), out);
        RangeDecoder rc;
        bool haveProps = false;
        for (;;)
        {
            uint8_t control;
            if (!in->Byte(control)) return false;
            if (control == 0) break;
            uint8_t b1, b2;
            if (control == 1 || control == 2)
            {
                if (control == 1) w.Reset();
                if (!in->Byte(b1) || !in->Byte(b2)) return false;
                uint32_t n = ((uint32_t(b1) << 8) | b2) + 1;
                while (n--) { uint8_t c; if (!in->Byte(c)) return false; w.Put(c); }
                continue;
            }
            if (control < 0x80) return false;
            uint8_t b3, b4;
            if (!in->Byte(b1) || !in->Byte(b2) || !in->Byte(b3) || !in->Byte(b4)) return false;
            const uint32_t unpacked = ((uint32_t(control & 0x1F) << 16) | (uint32_t(b1) << 8) | b2) + 1;
            const unsigned mode = (control >> 5) & 3;
            if (mode == 3) w.Reset();
            if (mode >= 2)
            {
                uint8_t p; if (!in->Byte(p)) return false;
                if (!dec->SetProps(p) || dec->lc + dec->lp > 4) return false;
                haveProps = true;
            }
            if (!haveProps) return false;
            if (mode >= 1) dec->Reset();
            if (!rc.Init(*in)) return false;
            if (!dec->Decode(rc, w, w.total + unpacked)) return false;
            if (dec->pendingLen) return false;
        }
        w.Flush();
        return !w.failed && (expectedSize == UINT64_MAX || w.total == expectedSize);
    }

    bool DecodeLzma(const uint8_t props[5], const Reader& reader, const Writer& out, uint64_t unpackedSize)
    {
        auto in = std::make_unique<Input>(reader);
        auto dec = std::make_unique<Decoder>();
        if (!dec->SetProps(props[0])) return false;
        uint32_t dict = uint32_t(props[1]) | uint32_t(props[2]) << 8 | uint32_t(props[3]) << 16 | uint32_t(props[4]) << 24;
        dict = std::max<uint32_t>(dict, 4096);
        Window w;
        w.Create(std::min<uint32_t>(dict, 1u << 30), out);
        dec->Reset();
        RangeDecoder rc;
        if (!rc.Init(*in)) return false;
        const bool ok = dec->Decode(rc, w, unpackedSize);
        w.Flush();
        return ok && !w.failed && w.total == unpackedSize;
    }
}
