// C++20, runtime/mp/lzma_dec.h, Linux x86_64 & iOS ARM64
// Original streaming LZMA / LZMA2 decoder (written for bf3-recomp from the public LZMA
// format description; no third-party code). Output goes through a callback in order.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace mp::lzma
{
    // Pulls compressed input. Return number of bytes written to dst (0 = end of input).
    using Reader = std::function<size_t(uint8_t* dst, size_t cap)>;
    // Receives decoded bytes. Return false to abort.
    using Writer = std::function<bool(const uint8_t* data, size_t size)>;

    // Decodes an LZMA2 stream ('props' = the single 7z/xz LZMA2 property byte).
    bool DecodeLzma2(uint8_t props, const Reader& in, const Writer& out, uint64_t expectedSize);
    // Decodes a raw LZMA stream with 5-byte 7z properties and a known unpacked size.
    bool DecodeLzma(const uint8_t props[5], const Reader& in, const Writer& out, uint64_t unpackedSize);
}
