// C++20, runtime/mp/archive.h, Linux x86_64 & iOS ARM64
// Minimal original 7z reader: locates the disc image inside the user's own BF3 Disc 1 .7z
// and streams its decoded bytes (LZMA2 or LZMA coder, single-coder folders).
#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace mp::archive
{
    using Sink = std::function<bool(const uint8_t* data, size_t size)>;
    // Return false to cancel. 'done'/'total' are decoded bytes of the image.
    using Progress = std::function<bool(uint64_t done, uint64_t total)>;

    struct ImageInfo
    {
        std::string name;
        uint64_t    size = 0;
    };

    // Reads the archive headers and returns the first *.iso member.
    bool FindIso(const std::string& archivePath, ImageInfo& info, std::string& error);

    // Decodes the first *.iso member from start to end into 'sink'.
    bool StreamFirstIso(const std::string& archivePath, const Sink& sink, const Progress& progress, std::string& error);
}
