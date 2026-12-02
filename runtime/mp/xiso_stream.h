// C++20, runtime/mp/xiso_stream.h, Linux x86_64 & iOS ARM64
// Single-pass streaming reader for Xbox 360 XDVDFS disc images (XGD1/2/3 partitions).
// Bytes are pushed in strictly increasing disc order (e.g. straight out of an LZMA2
// decoder), so the 8.7 GB ISO is never written to storage: only selected files are.
// Directory tables that appear *before* the directory referencing them are reported
// as "missed" and resolved by a further pass (the caller re-streams the image).
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

namespace mp::xiso
{
    struct Entry
    {
        std::string path;      // "Data/Xenon/Levels/MP_001/MP_001.sb" ('/' separated, no leading slash)
        uint64_t    offset = 0;// absolute byte offset in the image
        uint64_t    size = 0;
        bool        isDir = false;
    };

    // Return true to extract the file. Called once per file the first time it is discovered.
    using Selector = std::function<bool(const Entry&)>;
    // Receives file bytes in order; offset is relative to the start of the file.
    using Sink = std::function<bool(const Entry&, uint64_t offset, const uint8_t* data, size_t size)>;
    // Called when a selected file is complete (all bytes delivered).
    using Done = std::function<void(const Entry&)>;

    class StreamReader
    {
    public:
        StreamReader(Selector select, Sink sink, Done done);

        // Feed the next bytes of the image. Returns false on a fatal error (see Error()).
        bool Push(const uint8_t* data, size_t size);
        // Call after the whole image was pushed. True if every directory was parsed.
        bool Finish();

        // Directories and files discovered so far (directories included).
        const std::vector<Entry>& Entries() const { return m_entries; }
        // Selected files whose data started before it could be selected (need another pass).
        const std::vector<Entry>& MissedFiles() const { return m_missedFiles; }
        size_t MissedDirectories() const { return m_missedDirs; }
        uint64_t Position() const { return m_pos; }
        const std::string& Error() const { return m_error; }
        bool HeaderFound() const { return m_partition != UINT64_MAX; }
        // Nothing left to read in this pass (decoding can stop early).
        bool Idle() const { return HeaderFound() && m_pending.empty(); }

        // For multi-pass: pre-seed directory tables learned in a previous pass, so the
        // next pass can select files whose data appear before their directory record.
        // Directories not in 'parsedDirs' are re-scheduled for parsing.
        void Seed(const std::vector<Entry>& knownEntries, const std::vector<std::string>& parsedDirs, uint64_t partition);
        const std::vector<std::string>& ParsedDirectories() const { return m_parsedDirs; }
        uint64_t Partition() const { return m_partition; }

        // Text index of a (partially) walked image, so later passes start fully seeded.
        std::string SaveIndex() const;
        bool LoadIndex(const std::string& text);

    private:
        struct Pending
        {
            Entry    entry;
            bool     extract = false;
            uint64_t got = 0;
            std::vector<uint8_t> buffer; // directory tables only
        };

        void Schedule(const Entry& e, bool extract);
        bool Feed(Pending& p, uint64_t chunkPos, const uint8_t* data, size_t size);
        bool ParseDirectory(const Pending& p);
        void ProbeHeader(const uint8_t* data, size_t size);

        Selector m_select;
        Sink     m_sink;
        Done     m_done;
        uint64_t m_pos = 0;
        uint64_t m_partition = UINT64_MAX;
        std::vector<uint8_t> m_head;      // first bytes needed to locate the volume descriptor
        std::vector<Pending> m_pending;   // sorted by offset, descending (back = next)
        std::vector<Entry>   m_entries;
        std::vector<Entry>   m_missedFiles;
        std::vector<std::string> m_seenDirs;
        std::vector<std::string> m_parsedDirs;
        std::unordered_set<std::string> m_known;
        size_t   m_missedDirs = 0;
        std::string m_error;
    };
}
