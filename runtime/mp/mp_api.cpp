// C++20, runtime/mp/mp_api.cpp, iOS ARM64 & Linux x86_64
#include "mp_api.h"
#include "archive.h"
#include "mp_mode.h"
#include "match.h"
#include "xiso_stream.h"
#include "../online/p2p.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace mp
{
    std::atomic<bool> g_mainMenuRequested{ false };
}

namespace
{
    void SetError(char* out, int cap, const std::string& text)
    {
        if (out && cap > 0) std::snprintf(out, size_t(cap), "%s", text.c_str());
    }

    std::string ReadText(const fs::path& p)
    {
        std::string t;
        if (FILE* f = std::fopen(p.c_str(), "rb"))
        {
            char b[65536];
            for (size_t n; (n = std::fread(b, 1, sizeof(b), f)) > 0;) t.append(b, n);
            std::fclose(f);
        }
        return t;
    }

    bool WriteText(const fs::path& p, const std::string& t)
    {
        const fs::path tmp = p.string() + ".part";
        FILE* f = std::fopen(tmp.c_str(), "wb");
        if (!f) return false;
        const bool ok = std::fwrite(t.data(), 1, t.size(), f) == t.size();
        std::fclose(f);
        std::error_code ec;
        if (ok) fs::rename(tmp, p, ec);
        return ok && !ec;
    }

    bool Wanted(const std::string& path, const std::string& levelKey)
    {
        auto lower = [](std::string s) { for (char& c : s) c = char(std::tolower(uint8_t(c))); return s; };
        const std::string p = lower(path);
        return p.rfind("data/xenon/mpchunks.", 0) == 0 ||
               p.rfind("data/xenon/levels/" + lower(levelKey) + "/", 0) == 0;
    }

    bool IsComplete(const fs::path& p, uint64_t size)
    {
        std::error_code ec;
        return fs::is_regular_file(p, ec) && fs::file_size(p, ec) == size;
    }
}

extern "C" int bf3_mp_find_archive(const char* dir, char* outPath, int outCap)
{
    if (!dir) return 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec))
    {
        if (ec) break;
        if (it.depth() > 2) { it.disable_recursion_pending(); continue; }
        const fs::path& p = it->path();
        if (!it->is_regular_file(ec) || p.extension() != ".7z") continue;
        mp::archive::ImageInfo info;
        std::string err;
        if (mp::archive::FindIso(p.string(), info, err))
        {
            if (outPath && outCap > 0) std::snprintf(outPath, size_t(outCap), "%s", p.c_str());
            return 1;
        }
    }
    return 0;
}

extern "C" int bf3_mp_level_installed(const char* mpRoot, const char* levelKey)
{
    if (!mpRoot || !levelKey) return 0;
    const fs::path root(mpRoot);
    std::error_code ec;
    const fs::path lvl = root / "Data" / "Xenon" / "Levels" / levelKey;
    return fs::exists(root / "Data" / "Xenon" / "MpChunks.sb", ec) &&
           fs::exists(root / "Data" / "Xenon" / "MpChunks.toc", ec) &&
           fs::exists(lvl / (std::string(levelKey) + ".sb"), ec) &&
           fs::exists(lvl / (std::string(levelKey) + ".toc"), ec) ? 1 : 0;
}

extern "C" int bf3_mp_install_level(const char* archivePath, const char* mpRoot, const char* levelKey,
                                    bf3_mp_progress_fn progress, void* user, volatile int* cancel,
                                    char* error, int errorCap)
{
    if (!archivePath || !mpRoot || !levelKey) { SetError(error, errorCap, "missing argument"); return 0; }
    const fs::path root(mpRoot);
    std::error_code ec;
    fs::create_directories(root, ec);
    const fs::path indexPath = root / "disc1.xisoindex";

    for (int pass = 1; pass <= 3; ++pass)
    {
        FILE* cur = nullptr;
        std::string curPath;
        std::vector<mp::xiso::Entry> completed;
        bool writeFailed = false;
        auto reader = std::make_unique<mp::xiso::StreamReader>(
            [&](const mp::xiso::Entry& e) {
                // already installed files are skipped (a previous map shares MpChunks)
                return Wanted(e.path, levelKey) && !IsComplete(root / e.path, e.size);
            },
            [&](const mp::xiso::Entry& e, uint64_t off, const uint8_t* d, size_t n) {
                if (off == 0 || curPath != e.path)
                {
                    if (cur) std::fclose(cur);
                    const fs::path dst = root / (e.path + ".part");
                    std::error_code mk;
                    fs::create_directories(dst.parent_path(), mk);
                    cur = std::fopen(dst.c_str(), off == 0 ? "wb" : "ab");
                    curPath = e.path;
                    if (!cur) { writeFailed = true; return false; }
                }
                if (std::fwrite(d, 1, n, cur) != n) { writeFailed = true; return false; }
                return true;
            },
            [&](const mp::xiso::Entry& e) {
                if (cur) { std::fclose(cur); cur = nullptr; curPath.clear(); }
                std::error_code mv;
                fs::rename(root / (e.path + ".part"), root / e.path, mv);
                if (!mv) completed.push_back(e);
                else writeFailed = true;
            });
        const std::string idx = ReadText(indexPath);
        const bool seeded = !idx.empty() && reader->LoadIndex(idx);
        if (seeded && reader->Idle() && bf3_mp_level_installed(mpRoot, levelKey)) return 1;

        char stage[96];
        if (!seeded) std::snprintf(stage, sizeof(stage), "Analyse du disque (passe %d)", pass);
        else std::snprintf(stage, sizeof(stage), "Extraction de %s", levelKey);

        bool early = false;
        std::string err;
        const bool ok = mp::archive::StreamFirstIso(archivePath,
            [&](const uint8_t* d, size_t n) {
                if (!reader->Push(d, n)) return false;
                if (reader->Idle()) { early = true; return false; }
                return true;
            },
            [&](uint64_t done, uint64_t total) {
                if (cancel && *cancel) return false;
                if (progress) progress(total ? double(done) / double(total) : 0.0, stage, user);
                return true;
            }, err);
        if (cur) std::fclose(cur);
        if (cancel && *cancel) { SetError(error, errorCap, "annulé"); return 0; }
        if (writeFailed) { SetError(error, errorCap, "écriture impossible (espace de stockage insuffisant ?)"); return 0; }
        if (!ok && !early) { SetError(error, errorCap, err.empty() ? reader->Error() : err); return 0; }
        reader->Finish();
        WriteText(indexPath, reader->SaveIndex());
        if (bf3_mp_level_installed(mpRoot, levelKey)) return 1;
        if (reader->MissedDirectories() == 0 && reader->MissedFiles().empty() && seeded)
        {
            SetError(error, errorCap, std::string("la carte ") + levelKey + " est absente de cette archive");
            return 0;
        }
    }
    SetError(error, errorCap, "extraction incomplète");
    return 0;
}

extern "C" void bf3_mp_request_main_menu(void)
{
    mp::g_mainMenuRequested.store(true, std::memory_order_release);
}

extern "C" int bf3_mp_session_active(void)
{
    return mp::Active() ? 1 : 0;
}

extern "C" int bf3_mp_status(char* out, int cap)
{
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!mp::Active()) return 0;
    mp::match::Status(out, size_t(cap));
    const int p2p = bf3_p2p_state();
    if (p2p > 0)
    {
        const size_t len = std::strlen(out);
        if (len + 24 < size_t(cap))
        {
            const int ping = bf3_p2p_ping_ms();
            const char* sep = len ? "  ·  " : "";
            if (p2p == 1)      std::snprintf(out + len, size_t(cap) - len, "%sP2P…", sep);
            else if (p2p == 2) std::snprintf(out + len, size_t(cap) - len, ping >= 0 ? "%sP2P %d ms" : "%sP2P", sep, ping);
            else if (p2p == 3) std::snprintf(out + len, size_t(cap) - len, ping >= 0 ? "%sRelais %d ms" : "%sRelais", sep, ping);
            else if (p2p == 4) std::snprintf(out + len, size_t(cap) - len, "%sDéconnecté", sep);
        }
    }
    return out[0] ? 1 : 0;
}
