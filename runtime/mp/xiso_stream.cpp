// C++20, runtime/mp/xiso_stream.cpp, Linux x86_64 & iOS ARM64
// Streaming XDVDFS reader. Layout reference: XDVDFS volume descriptor at partition+0x10000
// ("MICROSOFT*XBOX*MEDIA", root sector u32le, root size u32le); directory tables are
// binary trees of {u16 left, u16 right (dword offsets), u32 sector, u32 size, u8 attr,
// u8 nameLen, name}, 4-byte aligned, 0xFFFF = no child. Sector size 2048.
#include "xiso_stream.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace mp::xiso
{
    namespace
    {
        constexpr uint64_t kSector = 2048;
        constexpr uint64_t kVolumeDescriptor = 0x10000;
        constexpr uint64_t kPartitions[] = { 0x0ull, 0x2080000ull, 0xFD90000ull, 0x18300000ull };
        constexpr char kMagic[] = "MICROSOFT*XBOX*MEDIA";
        constexpr size_t kMagicLen = 20;

        uint32_t Le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
        uint16_t Le16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
    }

    StreamReader::StreamReader(Selector select, Sink sink, Done done)
        : m_select(std::move(select)), m_sink(std::move(sink)), m_done(std::move(done))
    {
        m_head.assign(std::size(kPartitions) * 28, 0);
    }

    void StreamReader::Seed(const std::vector<Entry>& known, const std::vector<std::string>& parsed, uint64_t partition)
    {
        m_partition = partition;
        for (const Entry& e : known)
        {
            if (!m_known.insert(e.path).second) continue;
            m_entries.push_back(e);
            if (e.isDir)
            {
                m_seenDirs.push_back(e.path);
                if (std::find(parsed.begin(), parsed.end(), e.path) == parsed.end()) Schedule(e, false);
                else m_parsedDirs.push_back(e.path);
            }
            else if (m_select && m_select(e)) Schedule(e, true);
        }
    }

    void StreamReader::Schedule(const Entry& e, bool extract)
    {
        Pending p;
        p.entry = e;
        p.extract = extract;
        if (e.offset < m_pos)
        {
            if (e.isDir) m_missedDirs++;
            else if (extract) m_missedFiles.push_back(e);
            return;
        }
        if (!e.isDir && e.size == 0)
        {
            if (extract && m_done) m_done(e);
            return;
        }
        // Keep m_pending sorted by descending offset so back() is the next item in disc order.
        auto it = std::lower_bound(m_pending.begin(), m_pending.end(), e.offset,
            [](const Pending& a, uint64_t off) { return a.entry.offset > off; });
        m_pending.insert(it, std::move(p));
    }

    void StreamReader::ProbeHeader(const uint8_t* data, size_t size)
    {
        if (m_partition != UINT64_MAX) return;
        for (size_t i = 0; i < std::size(kPartitions); ++i)
        {
            const uint64_t at = kPartitions[i] + kVolumeDescriptor;
            uint8_t* dst = m_head.data() + i * 28;
            // copy the overlap of [at, at+28) with [m_pos, m_pos+size)
            const uint64_t lo = std::max(at, m_pos), hi = std::min(at + 28, m_pos + size);
            if (lo >= hi) continue;
            std::memcpy(dst + (lo - at), data + (lo - m_pos), size_t(hi - lo));
            if (hi != at + 28) continue;
            if (std::memcmp(dst, kMagic, kMagicLen) != 0) continue;
            m_partition = kPartitions[i];
            Entry root;
            root.path = "";
            root.isDir = true;
            root.offset = m_partition + uint64_t(Le32(dst + 20)) * kSector;
            root.size = Le32(dst + 24);
            Schedule(root, false);
            return;
        }
    }

    bool StreamReader::ParseDirectory(const Pending& p)
    {
        const std::vector<uint8_t>& t = p.buffer;
        m_parsedDirs.push_back(p.entry.path);
        if (t.empty()) return true;
        std::vector<uint32_t> stack{ 0 };
        std::vector<uint8_t> visited(t.size() / 4 + 1, 0);
        while (!stack.empty())
        {
            const uint32_t off = stack.back(); stack.pop_back();
            if (off + 14 > t.size() || visited[off / 4]) continue;
            visited[off / 4] = 1;
            const uint8_t* d = t.data() + off;
            const uint16_t left = Le16(d), right = Le16(d + 2);
            if (left == 0xFFFF && right == 0xFFFF && Le32(d + 4) == 0xFFFFFFFFu) continue; // padding
            const uint32_t sector = Le32(d + 4), size = Le32(d + 8);
            const uint8_t attr = d[12], nameLen = d[13];
            if (off + 14 + nameLen > t.size()) continue;
            Entry e;
            e.path = p.entry.path.empty() ? std::string() : p.entry.path + "/";
            e.path.append(reinterpret_cast<const char*>(d + 14), nameLen);
            e.offset = m_partition + uint64_t(sector) * kSector;
            e.size = size;
            e.isDir = (attr & 0x10) != 0;
            if (left != 0 && left != 0xFFFF) stack.push_back(uint32_t(left) * 4);
            if (right != 0 && right != 0xFFFF) stack.push_back(uint32_t(right) * 4);
            if (!m_known.insert(e.path).second) continue; // seeded from a previous pass
            m_entries.push_back(e);
            if (e.isDir)
            {
                m_seenDirs.push_back(e.path);
                Schedule(e, false);
            }
            else
            {
                bool already = false;
                for (const Pending& q : m_pending) if (q.entry.path == e.path) { already = true; break; }
                if (!already && m_select && m_select(e)) Schedule(e, true);
            }
        }
        return true;
    }

    bool StreamReader::Feed(Pending& p, uint64_t chunkPos, const uint8_t* data, size_t size)
    {
        const uint64_t lo = std::max(p.entry.offset + p.got, chunkPos);
        const uint64_t hi = std::min(p.entry.offset + p.entry.size, chunkPos + size);
        if (lo >= hi) return true;
        const uint8_t* src = data + (lo - chunkPos);
        const size_t n = size_t(hi - lo);
        if (p.entry.isDir) p.buffer.insert(p.buffer.end(), src, src + n);
        else if (p.extract && m_sink && !m_sink(p.entry, p.got, src, n)) { m_error = "write failed: " + p.entry.path; return false; }
        p.got += n;
        return true;
    }

    bool StreamReader::Push(const uint8_t* data, size_t size)
    {
        ProbeHeader(data, size);
        const uint64_t end = m_pos + size;
        // Items are processed in disc order; a parsed directory may schedule children that
        // start inside this same chunk, so loop until the next item begins past the chunk.
        while (!m_pending.empty() && m_pending.back().entry.offset < end)
        {
            Pending& p = m_pending.back();
            if (!Feed(p, m_pos, data, size)) return false;
            if (p.got < p.entry.size) break; // continues in the next chunk
            Pending finished = std::move(p);
            m_pending.pop_back();
            if (finished.entry.isDir) ParseDirectory(finished);
            else if (finished.extract && m_done) m_done(finished.entry);
        }
        m_pos = end;
        return true;
    }

    std::string StreamReader::SaveIndex() const
    {
        std::string out = "xiso-index 1 " + std::to_string(m_partition) + "\n";
        for (const Entry& e : m_entries)
            out += std::string(e.isDir ? "d " : "f ") + std::to_string(e.offset) + " " + std::to_string(e.size) + " " + e.path + "\n";
        for (const std::string& d : m_parsedDirs) out += "p " + d + "\n";
        return out;
    }

    bool StreamReader::LoadIndex(const std::string& text)
    {
        std::vector<Entry> entries;
        std::vector<std::string> parsed;
        uint64_t partition = UINT64_MAX;
        size_t i = 0;
        while (i < text.size())
        {
            size_t nl = text.find('\n', i);
            if (nl == std::string::npos) nl = text.size();
            const std::string line = text.substr(i, nl - i);
            i = nl + 1;
            if (line.rfind("xiso-index 1 ", 0) == 0) { partition = std::strtoull(line.c_str() + 13, nullptr, 10); continue; }
            if (line.size() < 2) continue;
            if (line[0] == 'p') { parsed.push_back(line.substr(2)); continue; }
            if (line[0] != 'd' && line[0] != 'f') continue;
            char* end = nullptr;
            Entry e;
            e.isDir = line[0] == 'd';
            e.offset = std::strtoull(line.c_str() + 2, &end, 10);
            e.size = std::strtoull(end, &end, 10);
            if (!end || *end != ' ') continue;
            e.path = end + 1;
            entries.push_back(std::move(e));
        }
        if (partition == UINT64_MAX || entries.empty()) return false;
        // the root directory itself is never listed as an entry; it was parsed if anything is known
        parsed.push_back("");
        Seed(entries, parsed, partition);
        return true;
    }

    bool StreamReader::Finish()
    {
        if (m_partition == UINT64_MAX && m_entries.empty()) { m_error = "no XDVDFS volume descriptor found"; return false; }
        for (const Pending& p : m_pending)
        {
            if (p.entry.isDir) m_missedDirs++;
            else if (p.extract) m_missedFiles.push_back(p.entry);
        }
        m_pending.clear();
        return m_missedDirs == 0;
    }
}
