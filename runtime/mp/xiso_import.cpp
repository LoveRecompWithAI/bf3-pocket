// C++20, runtime/mp/xiso_import.cpp, Linux x86_64 & iOS ARM64
// Direct random-access Xbox 360 XDVDFS/GDF reader & resumable extractor.
#include "xiso_import.h"
#include "archive.h"
#include "xiso_stream.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    constexpr uint64_t kSector = 2048;
    constexpr uint64_t kVolumeDescriptor = 0x10000;
    constexpr uint64_t kPartitions[] = { 0x0ull, 0x2080000ull, 0xFD90000ull, 0x18300000ull };
    constexpr char     kMagic[] = "MICROSOFT*XBOX*MEDIA";
    constexpr size_t   kMagicLen = 20;
    constexpr uint32_t kBF3TitleId = 0x45410950u;

    uint32_t Le32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
    uint16_t Le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
    uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]); }

    std::string Lower(std::string s)
    {
        for (char& c : s) c = char(std::tolower(uint8_t(c)));
        return s;
    }

    void SetStr(char* out, size_t cap, const std::string& msg)
    {
        if (out && cap > 0) std::snprintf(out, cap, "%s", msg.c_str());
    }

    bool ReadAt(FILE* f, uint64_t offset, void* dst, size_t n)
    {
        if (fseeko(f, off_t(offset), SEEK_SET) != 0) return false;
        return std::fread(dst, 1, n, f) == n;
    }

    struct XisoEntry
    {
        std::string path;
        uint64_t    offset = 0;
        uint64_t    size = 0;
        bool        isDir = false;
    };

    struct XisoImage
    {
        FILE*    f = nullptr;
        uint64_t fileSize = 0;
        uint64_t partition = UINT64_MAX;
        std::vector<XisoEntry> entries;

        ~XisoImage() { if (f) std::fclose(f); }

        bool OpenAndScan(const char* path, std::string& err)
        {
            f = std::fopen(path, "rb");
            if (!f) { err = "Impossible d'ouvrir le fichier ISO"; return false; }
            if (fseeko(f, 0, SEEK_END) != 0) { err = "Impossible de lire la taille du fichier"; return false; }
            const off_t end = ftello(f);
            if (end < 0) { err = "Taille de fichier invalide"; return false; }
            fileSize = uint64_t(end);

            uint8_t vd[28]{};
            uint32_t rootSector = 0, rootSize = 0;
            for (uint64_t part : kPartitions)
            {
                const uint64_t at = part + kVolumeDescriptor;
                if (at + sizeof(vd) > fileSize) continue;
                if (!ReadAt(f, at, vd, sizeof(vd))) continue;
                if (std::memcmp(vd, kMagic, kMagicLen) == 0)
                {
                    partition = part;
                    rootSector = Le32(vd + 20);
                    rootSize = Le32(vd + 24);
                    break;
                }
            }
            if (partition == UINT64_MAX)
            {
                err = "Format ISO Xbox 360 (XDVDFS/GDF) non reconnu";
                return false;
            }
            if (rootSize == 0 || rootSize > 32u * 1024u * 1024u)
            {
                err = "Table racine XDVDFS invalide ou corrompue";
                return false;
            }

            // Iterative BFS over all XDVDFS directories
            struct DirWork { std::string prefix; uint64_t offset; uint32_t size; };
            std::vector<DirWork> queue;
            queue.push_back({ "", partition + uint64_t(rootSector) * kSector, rootSize });

            while (!queue.empty())
            {
                DirWork cur = std::move(queue.back());
                queue.pop_back();
                if (cur.offset + cur.size > fileSize)
                {
                    err = "Image ISO tronquée ou corrompue";
                    return false;
                }
                std::vector<uint8_t> buf(cur.size);
                if (!ReadAt(f, cur.offset, buf.data(), buf.size()))
                {
                    err = "Erreur de lecture dans la table des fichiers ISO";
                    return false;
                }
                std::vector<uint32_t> stack{ 0 };
                std::vector<uint8_t> visited(buf.size() / 4 + 1, 0);
                while (!stack.empty())
                {
                    const uint32_t off = stack.back();
                    stack.pop_back();
                    if (off + 14 > buf.size() || visited[off / 4]) continue;
                    visited[off / 4] = 1;
                    const uint8_t* d = buf.data() + off;
                    const uint16_t left = Le16(d), right = Le16(d + 2);
                    if (left == 0xFFFF && right == 0xFFFF && Le32(d + 4) == 0xFFFFFFFFu) continue;
                    const uint32_t sector = Le32(d + 4), size = Le32(d + 8);
                    const uint8_t attr = d[12], nameLen = d[13];
                    if (off + 14 + nameLen > buf.size()) continue;

                    if (left != 0 && left != 0xFFFF) stack.push_back(uint32_t(left) * 4);
                    if (right != 0 && right != 0xFFFF) stack.push_back(uint32_t(right) * 4);

                    XisoEntry e;
                    e.path = cur.prefix.empty() ? std::string() : cur.prefix + "/";
                    e.path.append(reinterpret_cast<const char*>(d + 14), nameLen);
                    e.offset = partition + uint64_t(sector) * kSector;
                    e.size = size;
                    e.isDir = (attr & 0x10) != 0;
                    entries.push_back(e);
                    if (e.isDir && e.size > 0 && e.size <= 32u * 1024u * 1024u)
                        queue.push_back({ e.path, e.offset, uint32_t(e.size) });
                }
            }
            return true;
        }

        const XisoEntry* Find(const std::string& lowerPath) const
        {
            for (const auto& e : entries)
                if (!e.isDir && Lower(e.path) == lowerPath) return &e;
            return nullptr;
        }
    };

    struct XexMeta
    {
        bool     ok = false;
        uint32_t titleId = 0;
        uint32_t mediaId = 0;
        uint32_t regionMask = 0;
        int      discNum = 0;
        int      discCount = 0;
    };

    XexMeta ParseXexHeader(FILE* f, const XisoEntry& xex)
    {
        XexMeta m;
        const size_t cap = size_t(std::min<uint64_t>(xex.size, 65536));
        if (cap < 64) return m;
        std::vector<uint8_t> d(cap);
        if (!ReadAt(f, xex.offset, d.data(), cap)) return m;
        if (std::memcmp(d.data(), "XEX2", 4) != 0) return m;
        const uint32_t secOff = Be32(d.data() + 16);
        const uint32_t optCnt = Be32(d.data() + 20);
        if (optCnt > 128 || 24 + size_t(optCnt) * 8 > cap) return m;
        for (uint32_t i = 0; i < optCnt; ++i)
        {
            const uint32_t key = Be32(d.data() + 24 + i * 8);
            const uint32_t val = Be32(d.data() + 28 + i * 8);
            if (key == 0x00040006u && size_t(val) + 20 <= cap) // XEX_HEADER_EXECUTION_INFO
            {
                m.mediaId   = Be32(d.data() + val + 0);
                m.titleId   = Be32(d.data() + val + 12);
                m.discNum   = d[val + 18];
                m.discCount = d[val + 19];
                m.ok = true;
            }
        }
        if (size_t(secOff) + 0x17C <= cap)
            m.regionMask = Be32(d.data() + secOff + 0x178);
        return m;
    }

    bool WantedForDisc(const std::string& path, int discNumber)
    {
        const std::string p = Lower(path);
        if (p.rfind("$systemupdate", 0) == 0) return false;
        if (discNumber == 2)
        {
            // Campaign / base disc: root XEXs + entire Data/ tree
            if (p == "default.xex" || p == "bf.main.xex" || p == "bf.splash.xex" || p == "engine.buildinfo.xex")
                return true;
            if (p.rfind("data/", 0) == 0) return true;
            return false;
        }
        if (discNumber == 1)
        {
            // Multiplayer / Co-Op disc: MpChunks + all MP_* levels (and COOP_* if needed)
            if (p.rfind("data/xenon/mpchunks.", 0) == 0) return true;
            if (p.rfind("data/xenon/levels/mp_", 0) == 0) return true;
            return false;
        }
        return false;
    }

    bool IsFileComplete(const fs::path& p, uint64_t size)
    {
        std::error_code ec;
        return fs::is_regular_file(p, ec) && fs::file_size(p, ec) == size;
    }
}

extern "C" int bf3_xiso_inspect(const char* isoPath, bf3_xiso_info* out)
{
    if (!out) return BF3_XISO_ERR_OPEN;
    std::memset(out, 0, sizeof(*out));
    if (!isoPath || !*isoPath)
    {
        out->status = BF3_XISO_ERR_OPEN;
        SetStr(out->error, sizeof(out->error), "Chemin ISO vide");
        return out->status;
    }

    // Check if it is a .7z archive (supported for Disc 1 MP via existing archive.cpp)
    const std::string lp = Lower(isoPath);
    if (lp.size() > 3 && lp.substr(lp.size() - 3) == ".7z")
    {
        mp::archive::ImageInfo info;
        std::string err;
        if (!mp::archive::FindIso(isoPath, info, err))
        {
            out->status = BF3_XISO_ERR_NOT_XISO;
            SetStr(out->error, sizeof(out->error), err.empty() ? "Archive .7z sans ISO Xbox 360 valide" : err);
            return out->status;
        }
        out->status = BF3_XISO_OK;
        out->discNumber = 1;
        out->titleId = kBF3TitleId;
        out->isEuropean = 1;
        out->totalExtractBytes = 3200ull * 1024ull * 1024ull;
        return out->status;
    }

    XisoImage img;
    std::string err;
    if (!img.OpenAndScan(isoPath, err))
    {
        out->status = (img.f == nullptr) ? BF3_XISO_ERR_OPEN : BF3_XISO_ERR_NOT_XISO;
        SetStr(out->error, sizeof(out->error), err);
        return out->status;
    }

    // Parse XEX2 Execution Info from Default.xex (or BF.Main.xex)
    XexMeta meta;
    if (const XisoEntry* def = img.Find("default.xex")) meta = ParseXexHeader(img.f, *def);
    if (!meta.ok)
        if (const XisoEntry* mainXex = img.Find("bf.main.xex")) meta = ParseXexHeader(img.f, *mainXex);

    if (meta.ok)
    {
        out->titleId = meta.titleId;
        out->mediaId = meta.mediaId;
        out->regionMask = meta.regionMask;
        if (meta.titleId != kBF3TitleId)
        {
            out->status = BF3_XISO_ERR_WRONG_TITLE;
            SetStr(out->error, sizeof(out->error), "Cette image ISO n'est pas Battlefield 3 (Xbox 360).");
            return out->status;
        }
    }

    // Detect Disc 1 vs Disc 2 from both XEX discNum and filesystem structure
    const bool hasMpChunks  = img.Find("data/xenon/mpchunks.sb") != nullptr && img.Find("data/xenon/mpchunks.toc") != nullptr;
    const bool hasSpChunks  = img.Find("data/xenon/spchunks.sb") != nullptr;
    const bool hasMainXex   = img.Find("bf.main.xex") != nullptr;
    const bool hasLayoutToc = img.Find("data/layout.toc") != nullptr;
    const bool hasInitfs    = img.Find("data/initfs_xenon") != nullptr;

    int disc = 0;
    if (hasSpChunks && hasMainXex && hasLayoutToc && hasInitfs) disc = 2;
    else if (hasMpChunks) disc = 1;
    else if (meta.ok && (meta.discNum == 1 || meta.discNum == 2)) disc = meta.discNum;

    if (disc == 0)
    {
        out->status = BF3_XISO_ERR_UNKNOWN_DISC;
        SetStr(out->error, sizeof(out->error), "Image ISO incomplète ou non reconnue comme Disque 1 ou Disque 2 de Battlefield 3.");
        return out->status;
    }

    // Verify European multi-language version
    bool euOk = true;
    if (disc == 2)
    {
        const bool hasEuLoc = img.Find("data/xenon/loc/en.sb") &&
                              img.Find("data/xenon/loc/fr.sb") &&
                              img.Find("data/xenon/loc/de.sb") &&
                              img.Find("data/xenon/loc/es.sb") &&
                              img.Find("data/xenon/loc/it.sb");
        if (!hasEuLoc) euOk = false;
    }
    if (meta.ok && meta.regionMask != 0 && (meta.regionMask & 0x00FF0000u) == 0 && (meta.regionMask & 0x000000FFu) == 0)
    {
        // Region mask excludes PAL/Region-free
        euOk = false;
    }
    if (!euOk)
    {
        out->status = BF3_XISO_ERR_WRONG_REGION;
        out->discNumber = disc;
        SetStr(out->error, sizeof(out->error), "Version non prise en charge : veuillez fournir les ISO de vos propres disques de la version européenne.");
        return out->status;
    }

    // Verify completeness: every required file must fit inside the ISO
    uint64_t totalBytes = 0;
    int fileCount = 0;
    for (const auto& e : img.entries)
    {
        if (e.isDir || !WantedForDisc(e.path, disc)) continue;
        if (e.offset + e.size > img.fileSize)
        {
            out->status = BF3_XISO_ERR_CORRUPT;
            out->discNumber = disc;
            SetStr(out->error, sizeof(out->error), "Fichier ISO tronqué ou corrompu (" + e.path + ").");
            return out->status;
        }
        totalBytes += e.size;
        fileCount++;
    }
    if (fileCount == 0 || (disc == 2 && (!hasMainXex || !hasLayoutToc)) || (disc == 1 && !hasMpChunks))
    {
        out->status = BF3_XISO_ERR_CORRUPT;
        out->discNumber = disc;
        SetStr(out->error, sizeof(out->error), "Données essentielles manquantes dans cette image ISO.");
        return out->status;
    }

    out->status = BF3_XISO_OK;
    out->discNumber = disc;
    out->isEuropean = 1;
    out->totalExtractBytes = totalBytes;
    out->fileCount = fileCount;
    return BF3_XISO_OK;
}

extern "C" int bf3_xiso_extract(const char* isoPath, int expectedDisc, const char* dstRoot,
                                bf3_mp_progress_fn progress, void* user, volatile int* cancel,
                                char* error, int errorCap)
{
    if (!isoPath || !dstRoot || (expectedDisc != 1 && expectedDisc != 2))
    {
        SetStr(error, size_t(errorCap), "Paramètre d'extraction invalide");
        return 0;
    }

    // Inspect first to verify disc & integrity
    bf3_xiso_info info{};
    if (bf3_xiso_inspect(isoPath, &info) != BF3_XISO_OK)
    {
        SetStr(error, size_t(errorCap), info.error[0] ? info.error : "ISO invalide");
        return 0;
    }
    if (info.discNumber != expectedDisc)
    {
        SetStr(error, size_t(errorCap), expectedDisc == 1
            ? "Ce fichier correspond au Disque 2, pas au Disque 1."
            : "Ce fichier correspond au Disque 1, pas au Disque 2.");
        return 0;
    }

    XisoImage img;
    std::string err;
    if (!img.OpenAndScan(isoPath, err))
    {
        SetStr(error, size_t(errorCap), err);
        return 0;
    }

    std::vector<const XisoEntry*> todo;
    uint64_t totalBytes = 0;
    for (const auto& e : img.entries)
    {
        if (e.isDir || !WantedForDisc(e.path, expectedDisc)) continue;
        todo.push_back(&e);
        totalBytes += e.size;
    }
    // Sort by disc offset for sequential I/O throughput
    std::sort(todo.begin(), todo.end(), [](const XisoEntry* a, const XisoEntry* b) { return a->offset < b->offset; });

    const fs::path root(dstRoot);
    std::error_code ec;
    fs::create_directories(root, ec);

    std::vector<uint8_t> buf(1024 * 1024); // 1 MB streaming buffer
    uint64_t doneBytes = 0;

    for (const XisoEntry* e : todo)
    {
        if (cancel && *cancel) { SetStr(error, size_t(errorCap), "Extraction annulée (reprise possible)"); return 0; }
        const fs::path dst = root / e->path;
        if (IsFileComplete(dst, e->size))
        {
            doneBytes += e->size;
            if (progress) progress(totalBytes ? double(doneBytes) / double(totalBytes) : 1.0, e->path.c_str(), user);
            continue;
        }

        fs::create_directories(dst.parent_path(), ec);
        const fs::path part = dst.string() + ".part";
        FILE* out = std::fopen(part.c_str(), "wb");
        if (!out)
        {
            SetStr(error, size_t(errorCap), "Impossible d'écrire " + e->path + " (espace libre insuffisant ?)");
            return 0;
        }

        uint64_t rem = e->size;
        uint64_t pos = e->offset;
        while (rem > 0)
        {
            if (cancel && *cancel)
            {
                std::fclose(out);
                SetStr(error, size_t(errorCap), "Extraction annulée (reprise possible)");
                return 0;
            }
            const size_t chunk = size_t(std::min<uint64_t>(rem, buf.size()));
            if (!ReadAt(img.f, pos, buf.data(), chunk))
            {
                std::fclose(out);
                SetStr(error, size_t(errorCap), "Erreur de lecture dans l'ISO sur " + e->path);
                return 0;
            }
            if (std::fwrite(buf.data(), 1, chunk, out) != chunk)
            {
                std::fclose(out);
                SetStr(error, size_t(errorCap), "Écriture impossible (espace de stockage insuffisant ?)");
                return 0;
            }
            pos += chunk;
            rem -= chunk;
            doneBytes += chunk;
            if (progress) progress(totalBytes ? double(doneBytes) / double(totalBytes) : 1.0, e->path.c_str(), user);
        }
        std::fclose(out);
        fs::rename(part, dst, ec);
        if (ec)
        {
            SetStr(error, size_t(errorCap), "Erreur de finalisation sur " + e->path);
            return 0;
        }
    }

    if (progress) progress(1.0, "Terminé", user);
    return 1;
}

extern "C" int bf3_xiso_delete_extracted(const char* gameRoot, const char* mpRoot)
{
    std::error_code ec;
    if (gameRoot && *gameRoot)
    {
        const fs::path g(gameRoot);
        for (const char* f : { "Default.xex", "BF.Main.xex", "BF.Splash.xex", "Engine.BuildInfo.xex" })
            fs::remove(g / f, ec);
        fs::remove_all(g / "Data", ec);
    }
    if (mpRoot && *mpRoot)
    {
        const fs::path m(mpRoot);
        fs::remove_all(m / "Data", ec);
        fs::remove(m / "disc1.xisoindex", ec);
    }
    return 1;
}
