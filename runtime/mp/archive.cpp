// C++20, runtime/mp/archive.cpp, Linux x86_64 & iOS ARM64
// Original 7z container parser (signature header -> [encoded] header -> streams/folders/files),
// restricted to what a single-file disc dump needs: Copy / LZMA / LZMA2 single-coder folders.
#include "archive.h"
#include "lzma_dec.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace mp::archive
{
    namespace
    {
        enum : uint8_t
        {
            kEnd = 0x00, kHeader = 0x01, kArchiveProperties = 0x02, kAdditionalStreamsInfo = 0x03,
            kMainStreamsInfo = 0x04, kFilesInfo = 0x05, kPackInfo = 0x06, kUnPackInfo = 0x07,
            kSubStreamsInfo = 0x08, kSize = 0x09, kCRC = 0x0A, kFolder = 0x0B, kCodersUnPackSize = 0x0C,
            kNumUnPackStream = 0x0D, kEmptyStream = 0x0E, kName = 0x11, kEncodedHeader = 0x17, kDummy = 0x19,
        };

        struct Coder { std::vector<uint8_t> id, props; uint64_t numIn = 1, numOut = 1; };
        struct Folder { std::vector<Coder> coders; uint64_t unpackSize = 0; uint64_t numSubstreams = 1; };
        struct Streams
        {
            uint64_t packPos = 0;
            std::vector<uint64_t> packSizes;
            std::vector<Folder> folders;
            std::vector<uint64_t> substreamSizes;
        };

        struct Buf
        {
            const uint8_t* p; size_t n, i = 0; bool bad = false;
            Buf(const uint8_t* d, size_t s) : p(d), n(s) {}
            uint8_t Byte() { if (i >= n) { bad = true; return 0; } return p[i++]; }
            uint64_t Number()
            {
                const uint8_t first = Byte();
                uint8_t mask = 0x80; uint64_t v = 0;
                for (int k = 0; k < 8; ++k)
                {
                    if (!(first & mask)) { v |= uint64_t(first & (mask - 1)) << (8 * k); return v; }
                    v |= uint64_t(Byte()) << (8 * k);
                    mask >>= 1;
                }
                return v;
            }
            void Skip(uint64_t k) { if (k > n - i) { bad = true; i = n; } else i += size_t(k); }
            std::vector<bool> Bits(size_t count)
            {
                std::vector<bool> v(count); uint8_t b = 0, m = 0;
                for (size_t k = 0; k < count; ++k) { if (!m) { b = Byte(); m = 0x80; } v[k] = (b & m) != 0; m >>= 1; }
                return v;
            }
            void Digests(size_t count)
            {
                const uint8_t all = Byte();
                size_t defined = count;
                if (!all) { defined = 0; for (bool b : Bits(count)) defined += b; }
                Skip(defined * 4);
            }
        };

        bool ParseFolder(Buf& b, Folder& f)
        {
            const uint64_t numCoders = b.Number();
            if (numCoders == 0 || numCoders > 4) return false;
            uint64_t totalIn = 0, totalOut = 0;
            for (uint64_t c = 0; c < numCoders; ++c)
            {
                Coder cd;
                const uint8_t flags = b.Byte();
                const unsigned idSize = flags & 0x0F;
                for (unsigned k = 0; k < idSize; ++k) cd.id.push_back(b.Byte());
                if (flags & 0x10) { cd.numIn = b.Number(); cd.numOut = b.Number(); }
                if (flags & 0x20) { const uint64_t ps = b.Number(); for (uint64_t k = 0; k < ps; ++k) cd.props.push_back(b.Byte()); }
                if (flags & 0x80) return false;
                totalIn += cd.numIn; totalOut += cd.numOut;
                f.coders.push_back(std::move(cd));
            }
            const uint64_t bindPairs = totalOut - 1;
            for (uint64_t k = 0; k < bindPairs; ++k) { b.Number(); b.Number(); }
            const uint64_t packed = totalIn - bindPairs;
            if (packed > 1) for (uint64_t k = 0; k < packed; ++k) b.Number();
            return !b.bad;
        }

        bool ParseStreams(Buf& b, Streams& s)
        {
            for (;;)
            {
                const uint8_t id = b.Byte();
                if (b.bad) return false;
                if (id == kEnd) break;
                if (id == kPackInfo)
                {
                    s.packPos = b.Number();
                    const uint64_t n = b.Number();
                    for (uint8_t t; (t = b.Byte()) != kEnd && !b.bad;)
                    {
                        if (t == kSize) for (uint64_t k = 0; k < n; ++k) s.packSizes.push_back(b.Number());
                        else if (t == kCRC) b.Digests(size_t(n));
                        else return false;
                    }
                }
                else if (id == kUnPackInfo)
                {
                    if (b.Byte() != kFolder) return false;
                    const uint64_t n = b.Number();
                    if (b.Byte() != 0) return false; // external
                    s.folders.resize(size_t(n));
                    for (Folder& f : s.folders) if (!ParseFolder(b, f)) return false;
                    if (b.Byte() != kCodersUnPackSize) return false;
                    for (Folder& f : s.folders)
                    {
                        uint64_t outs = 0; for (const Coder& c : f.coders) outs += c.numOut;
                        for (uint64_t k = 0; k < outs; ++k) { const uint64_t v = b.Number(); if (k + 1 == outs) f.unpackSize = v; }
                        if (outs > 1) f.unpackSize = 0; // multi-coder chains are not supported
                    }
                    for (uint8_t t; (t = b.Byte()) != kEnd && !b.bad;)
                    {
                        if (t == kCRC) b.Digests(s.folders.size());
                        else return false;
                    }
                }
                else if (id == kSubStreamsInfo)
                {
                    uint8_t t = b.Byte();
                    if (t == kNumUnPackStream) { for (Folder& f : s.folders) f.numSubstreams = b.Number(); t = b.Byte(); }
                    for (const Folder& f : s.folders)
                    {
                        if (!f.numSubstreams) continue;
                        uint64_t sum = 0;
                        if (t == kSize) for (uint64_t k = 1; k < f.numSubstreams; ++k) { const uint64_t v = b.Number(); s.substreamSizes.push_back(v); sum += v; }
                        else if (f.numSubstreams > 1) return false;
                        s.substreamSizes.push_back(f.unpackSize - sum);
                    }
                    if (t == kSize) t = b.Byte();
                    while (t != kEnd && !b.bad)
                    {
                        if (t == kCRC)
                        {
                            size_t n = 0; for (const Folder& f : s.folders) n += f.numSubstreams;
                            b.Digests(n);
                        }
                        else return false;
                        t = b.Byte();
                    }
                }
                else return false;
            }
            if (s.substreamSizes.empty())
                for (const Folder& f : s.folders) s.substreamSizes.push_back(f.unpackSize);
            return !b.bad;
        }

        struct File
        {
            FILE* f = nullptr;
            ~File() { if (f) std::fclose(f); }
        };

        bool Seek(FILE* f, uint64_t off) { return fseeko(f, off_t(off), SEEK_SET) == 0; }

        // Decodes folder 'fi' of 's' (pack data at 'packOffset') to 'sink'.
        bool DecodeFolder(FILE* f, const Folder& folder, uint64_t packOffset, uint64_t packSize,
                          const Sink& sink, const Progress& progress, std::string& err)
        {
            if (folder.coders.size() != 1) { err = "unsupported 7z coder chain"; return false; }
            if (!Seek(f, packOffset)) { err = "seek failed"; return false; }
            uint64_t left = packSize;
            lzma::Reader reader = [&](uint8_t* dst, size_t cap) -> size_t {
                const size_t want = size_t(std::min<uint64_t>(cap, left));
                if (!want) return 0;
                const size_t got = std::fread(dst, 1, want, f);
                left -= got;
                return got;
            };
            uint64_t done = 0;
            bool cancelled = false;
            lzma::Writer writer = [&](const uint8_t* d, size_t n) {
                if (!sink(d, n)) return false;
                done += n;
                if (progress && !progress(done, folder.unpackSize)) { cancelled = true; return false; }
                return true;
            };
            const Coder& c = folder.coders[0];
            bool ok = false;
            if (c.id == std::vector<uint8_t>{ 0x21 } && c.props.size() == 1)
                ok = lzma::DecodeLzma2(c.props[0], reader, writer, folder.unpackSize);
            else if (c.id == std::vector<uint8_t>{ 0x03, 0x01, 0x01 } && c.props.size() == 5)
                ok = lzma::DecodeLzma(c.props.data(), reader, writer, folder.unpackSize);
            else if (c.id == std::vector<uint8_t>{ 0x00 })
            {
                std::vector<uint8_t> buf(1 << 20);
                ok = true;
                for (size_t n; ok && (n = reader(buf.data(), buf.size())) > 0;) ok = writer(buf.data(), n);
                ok = ok && done == folder.unpackSize;
            }
            else { err = "unsupported 7z codec"; return false; }
            if (!ok && err.empty()) err = cancelled ? "cancelled" : "corrupt or truncated archive data";
            return ok;
        }

        struct Parsed
        {
            Streams streams;
            std::vector<std::string> names;
            std::vector<bool> emptyStream;
        };

        bool ReadHeaders(FILE* f, Parsed& out, std::string& err)
        {
            uint8_t sig[32];
            if (std::fread(sig, 1, 32, f) != 32 || std::memcmp(sig, "7z\xBC\xAF\x27\x1C", 6) != 0) { err = "not a 7z archive"; return false; }
            auto le64 = [](const uint8_t* p) { uint64_t v = 0; for (int k = 7; k >= 0; --k) v = (v << 8) | p[k]; return v; };
            const uint64_t nextOff = le64(sig + 12), nextSize = le64(sig + 20);
            if (nextSize == 0 || nextSize > (64u << 20)) { err = "bad 7z header size"; return false; }
            std::vector<uint8_t> hdr(static_cast<size_t>(nextSize));
            if (!Seek(f, 32 + nextOff) || std::fread(hdr.data(), 1, hdr.size(), f) != hdr.size()) { err = "truncated 7z header"; return false; }

            for (int guard = 0; guard < 4 && !hdr.empty() && hdr[0] == kEncodedHeader; ++guard)
            {
                Buf b(hdr.data() + 1, hdr.size() - 1);
                Streams s;
                if (!ParseStreams(b, s) || s.folders.size() != 1 || s.packSizes.empty()) { err = "bad encoded 7z header"; return false; }
                std::vector<uint8_t> dec;
                Sink sink = [&](const uint8_t* d, size_t n) { dec.insert(dec.end(), d, d + n); return true; };
                if (!DecodeFolder(f, s.folders[0], 32 + s.packPos, s.packSizes[0], sink, nullptr, err)) return false;
                hdr.swap(dec);
            }
            Buf b(hdr.data(), hdr.size());
            if (b.Byte() != kHeader) { err = "unexpected 7z header type"; return false; }
            for (uint8_t id; (id = b.Byte()) != kEnd && !b.bad;)
            {
                if (id == kArchiveProperties) { for (uint8_t t; (t = b.Byte()) != kEnd && !b.bad;) b.Skip(b.Number()); }
                else if (id == kAdditionalStreamsInfo) { Streams tmp; if (!ParseStreams(b, tmp)) break; }
                else if (id == kMainStreamsInfo) { if (!ParseStreams(b, out.streams)) { err = "bad 7z streams info"; return false; } }
                else if (id == kFilesInfo)
                {
                    const size_t numFiles = size_t(b.Number());
                    out.names.resize(numFiles);
                    out.emptyStream.assign(numFiles, false);
                    for (uint8_t t; (t = b.Byte()) != kEnd && !b.bad;)
                    {
                        const uint64_t size = b.Number();
                        const size_t start = b.i;
                        if (t == kEmptyStream) out.emptyStream = b.Bits(numFiles);
                        else if (t == kName && b.Byte() == 0)
                        {
                            for (std::string& name : out.names)
                                for (;;)
                                {
                                    const uint16_t ch = uint16_t(b.Byte() | (b.Byte() << 8));
                                    if (!ch || b.bad) break;
                                    if (ch < 0x80) name.push_back(char(ch));
                                    else if (ch < 0x800) { name.push_back(char(0xC0 | (ch >> 6))); name.push_back(char(0x80 | (ch & 0x3F))); }
                                    else { name.push_back(char(0xE0 | (ch >> 12))); name.push_back(char(0x80 | ((ch >> 6) & 0x3F))); name.push_back(char(0x80 | (ch & 0x3F))); }
                                }
                        }
                        b.i = start; b.Skip(size);
                    }
                }
                else { err = "unexpected 7z header property"; return false; }
            }
            if (b.bad) { err = "truncated 7z header"; return false; }
            return true;
        }

        // Maps the first *.iso entry to its folder; fails if it shares a folder with other files.
        bool LocateIso(const Parsed& p, size_t& folderIndex, ImageInfo& info, std::string& err)
        {
            size_t stream = 0;
            for (size_t fi = 0; fi < p.names.size(); ++fi)
            {
                if (p.emptyStream[fi]) continue;
                const std::string& n = p.names[fi];
                const bool iso = n.size() > 4 && (n.compare(n.size() - 4, 4, ".iso") == 0 || n.compare(n.size() - 4, 4, ".ISO") == 0);
                if (iso)
                {
                    size_t acc = 0;
                    for (size_t k = 0; k < p.streams.folders.size(); ++k)
                    {
                        const Folder& f = p.streams.folders[k];
                        if (stream < acc + f.numSubstreams)
                        {
                            if (f.numSubstreams != 1 || stream != acc) { err = "the disc image is packed in a solid block with other files (re-pack it with 7z -ms=off)"; return false; }
                            folderIndex = k; info.name = n; info.size = f.unpackSize;
                            return true;
                        }
                        acc += size_t(f.numSubstreams);
                    }
                }
                ++stream;
            }
            err = "no .iso file inside the archive";
            return false;
        }
    }

    bool FindIso(const std::string& path, ImageInfo& info, std::string& err)
    {
        File f; f.f = std::fopen(path.c_str(), "rb");
        if (!f.f) { err = "cannot open " + path; return false; }
        Parsed p; size_t folder = 0;
        return ReadHeaders(f.f, p, err) && LocateIso(p, folder, info, err);
    }

    bool StreamFirstIso(const std::string& path, const Sink& sink, const Progress& progress, std::string& err)
    {
        File f; f.f = std::fopen(path.c_str(), "rb");
        if (!f.f) { err = "cannot open " + path; return false; }
        Parsed p; size_t folder = 0; ImageInfo info;
        if (!ReadHeaders(f.f, p, err) || !LocateIso(p, folder, info, err)) return false;
        uint64_t off = 32 + p.streams.packPos;
        for (size_t k = 0; k < folder; ++k) off += p.streams.packSizes[k]; // one pack stream per folder
        return DecodeFolder(f.f, p.streams.folders[folder], off, p.streams.packSizes[folder], sink, progress, err);
    }
}
