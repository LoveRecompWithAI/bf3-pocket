// File I/O. Guest paths look like "game:\\zone\\common.ff" or
// "\\Device\\Cdrom0\\...", and the console filesystem is case-insensitive, so
// paths are mapped onto the game root and resolved case-insensitively.
//
// The game root is the disc and is read-only. The one writable place is a
// mounted content package -- "save0:" and friends, put there by the content
// layer in content.cpp -- so a path whose device names a mount resolves under
// that mount instead, and may be created, written, truncated and deleted.
#include "import_trace.h"
#include <ppc_recomp_shared.h>
#include "../mp/mp_mode.h"
#include "kernel.h"
#include "objects.h"
#include "../guest.h"
#include "../env.h"
#include "../diagnostics.h"
#include "../log.h"
#include "../gpu/vulkan/renderer.h"
#include "../gpu/vulkan/gpu_flight_recorder.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>

#include <unistd.h>
#include <vector>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#endif
#ifdef __APPLE__
#include <os/proc.h>
#endif

using namespace kernel;
namespace fs = std::filesystem;

extern "C" int bf3_get_graphics_preset(void);
extern "C" int bf3_get_gfx_shadows(void);
extern "C" int bf3_get_gfx_postprocess(void);
extern "C" int bf3_get_gfx_particles(void);
extern "C" int bf3_get_gfx_viewdistance(void);
extern "C" int bf3_get_gfx_textures(void);

namespace
{
    // By the path's own characters: on Windows a narrow path is in the ANSI
    // code page, which cannot spell every folder a player may have.
    std::FILE* Open(const fs::path& path, const char* mode)
    {
#ifdef _WIN32
        const std::wstring wide(mode, mode + std::strlen(mode));
        return _wfopen(path.c_str(), wide.c_str());
#else
        return std::fopen(path.c_str(), mode);
#endif
    }

    // Positions past 2 GB: `long` is 32 bits on Windows.
    void Seek(std::FILE* f, int64_t offset)
    {
#ifdef _WIN32
        _fseeki64(f, offset, SEEK_SET);
#else
        fseeko(f, off_t(offset), SEEK_SET);
#endif
    }
    uint64_t Tell(std::FILE* f)
    {
#ifdef _WIN32
        return uint64_t(_ftelli64(f));
#else
        return uint64_t(ftello(f));
#endif
    }

    struct DirEntry
    {
        std::string name;
        uint64_t size = 0;
        bool isDirectory = false;
    };

    struct MappedAsset
    {
        const uint8_t* data = nullptr;
        size_t size = 0;
        std::string levelKey;
        std::atomic<bool> prewarmed{ false };

        ~MappedAsset()
        {
#ifndef _WIN32
            if (data && size)
                munmap(const_cast<uint8_t*>(data), size);
#endif
        }
    };

    struct FileObject : Object
    {
        std::FILE* handle = nullptr;
        std::shared_ptr<MappedAsset> mapped;
        std::atomic<uint64_t> pos{ 0 };
        fs::path path;
        uint64_t size = 0;
        bool isDirectory = false;
        bool writable = false;
        bool deleteOnClose = false;
        bool dirLoaded = false;
        size_t dirIndex = 0;
        std::string dirMask;
        std::vector<DirEntry> dirEntries;
        std::mutex lock;

        const char* TypeName() const override { return "file"; }
        ~FileObject() override
        {
            if (handle) std::fclose(handle);
            // NT has no delete call of its own: a caller marks the file and the
            // deletion happens when the last handle goes.
            if (deleteOnClose)
            {
                std::error_code ec;
                fs::remove_all(path, ec);
            }
        }
    };

    struct XAnsiString { be16 length; be16 maximumLength; be32 pointer; };
    struct XObjectAttributes { be32 rootDirectory; be32 namePointer; be32 attributes; };
    struct XIoStatusBlock { be32 status; be32 information; };

    std::string ReadObjectName(uint32_t objectAttributes)
    {
        auto* oa = GuestPtr<XObjectAttributes>(objectAttributes);
        if (!oa) return {};
        auto* s = GuestPtr<XAnsiString>(uint32_t(oa->namePointer));
        if (!s) return {};
        uint32_t ptr = s->pointer;
        uint16_t len = s->length;
        if (!ptr || !len) return {};
        return std::string(reinterpret_cast<const char*>(guest::Base() + ptr), len);
    }

    std::string Lower(std::string s)
    {
        for (char& c : s) c = char(std::tolower(uint8_t(c)));
        return s;
    }

    // Read-only disc directory cache so streaming assets on case-sensitive
    // filesystems (iOS APFS / Linux) never repeat directory_iterator scans.
    std::mutex g_dirCacheLock;
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> g_dirCache;

    // One path component at a time.
    bool ResolveInsensitive(const fs::path& root, const std::string& relative, fs::path& out,
                            bool cacheable = false)
    {
        fs::path current = root;
        std::string component;
        auto step = [&](const std::string& name) -> bool
        {
            if (name.empty() || name == ".") return true;
            if (cacheable)
            {
                const std::string dirKey = current.string();
                const std::string want = Lower(name);
                std::lock_guard hold(g_dirCacheLock);
                auto dIt = g_dirCache.find(dirKey);
                if (dIt == g_dirCache.end())
                {
                    std::unordered_map<std::string, std::string> entries;
                    std::error_code ec;
                    if (fs::is_directory(current, ec))
                    {
                        for (auto& e : fs::directory_iterator(current, ec))
                        {
                            std::string have = e.path().filename().string();
                            entries.emplace(Lower(have), std::move(have));
                        }
                    }
                    dIt = g_dirCache.emplace(dirKey, std::move(entries)).first;
                }
                auto fIt = dIt->second.find(want);
                if (fIt == dIt->second.end()) return false;
                current /= fIt->second;
                return true;
            }
            fs::path direct = current / name;
            std::error_code ec;
            if (fs::exists(direct, ec)) { current = direct; return true; }
            if (!fs::is_directory(current, ec)) return false;
            for (auto& e : fs::directory_iterator(current, ec))
            {
                std::string have = e.path().filename().string();
                if (have.size() != name.size()) continue;
                if (std::equal(have.begin(), have.end(), name.begin(),
                               [](char a, char b){ return std::tolower(uint8_t(a)) == std::tolower(uint8_t(b)); }))
                { current = e.path(); return true; }
            }
            return false;
        };

        for (char c : relative)
        {
            if (c == '\\' || c == '/') { if (!step(component)) return false; component.clear(); }
            else component += c;
        }
        if (!step(component)) return false;
        out = current;
        return true;
    }

    // Offline multiplayer: Disc 1 files (MpChunks, Levels/MP_*) live in a separate extracted
    // folder searched only for read-only disc paths the campaign root does not have.
    bool ResolveDiscOverlay(const std::string& relative, fs::path& out)
    {
        if (relative.empty() || !mp::Active()) return false;
        const fs::path& overlay = mp::Current().dataRoot;
        return !overlay.empty() && ResolveInsensitive(overlay, relative, out, true);
    }

    // "game:\\zone\\common.ff"        -> device "game",   path "zone\\common.ff"
    // "\\Device\\Cdrom0\\zone\\x.ff" -> device "cdrom0", path "zone\\x.ff"
    void SplitDevice(const std::string& guestPath, std::string& device, std::string& relative)
    {
        std::string p = guestPath;
        if (auto colon = p.find(':'); colon != std::string::npos)
        {
            device = Lower(p.substr(0, colon));
            p = p.substr(colon + 1);
        }
        else if (p.rfind("\\Device\\", 0) == 0 || p.rfind("\\device\\", 0) == 0)
        {
            size_t slash = p.find('\\', 8);
            device = Lower(p.substr(8, slash == std::string::npos ? slash : slash - 8));
            p = (slash == std::string::npos) ? std::string() : p.substr(slash + 1);
        }
        while (!p.empty() && (p.front() == '\\' || p.front() == '/')) p.erase(p.begin());
        relative = p;
    }

    // The mount table the content layer fills in. Everything not in it is the
    // disc, which is read-only.
    struct MountEntry
    {
        fs::path root;
        bool writable = false;
    };
    std::mutex g_mountLock;
    std::map<std::string, MountEntry> g_mounts;

    fs::path DeviceRoot(const std::string& device, bool& writable)
    {
        std::lock_guard g(g_mountLock);
        auto it = g_mounts.find(device);
        if (it == g_mounts.end()) { writable = false; return GameRoot(); }
        writable = it->second.writable;
        return it->second.root;
    }

    // Where a name that is not there yet would go. Only ever used under a mount,
    // so there is no case-insensitive match to make: this name is the one being
    // created.
    fs::path HostPath(const fs::path& root, const std::string& relative)
    {
        fs::path out = root;
        std::string component;
        for (char c : relative)
        {
            if (c == '\\' || c == '/') { if (!component.empty()) out /= component; component.clear(); }
            else component += c;
        }
        if (!component.empty()) out /= component;
        return out;
    }

    std::mutex g_missingLock;
    std::map<std::string, uint64_t> g_missing;
    std::map<std::string, bool> g_loggedAssets;

    std::mutex g_mappedLock;
    std::unordered_map<std::string, std::shared_ptr<MappedAsset>> g_mappedAssets;
    std::string g_activeMissionKey;

    uint32_t AvailableHostMemMB()
    {
#ifdef __APPLE__
        const size_t avail = os_proc_available_memory();
        return avail ? uint32_t(avail >> 20) : 2048u;
#else
        return 4096u;
#endif
    }

    std::string ExtractLevelKey(const std::string& lowPath)
    {
        std::string norm = lowPath;
        for (char& c : norm) if (c == '\\') c = '/';
        const size_t pos = norm.find("levels/");
        if (pos == std::string::npos) return {};
        const size_t start = pos + 7;
        const size_t slash = norm.find('/', start);
        const std::string key = (slash == std::string::npos)
                                    ? norm.substr(start)
                                    : norm.substr(start, slash - start);
        return key;
    }

    void TouchMappedPages(MappedAsset& asset, size_t maxTouchBytes)
    {
#ifndef _WIN32
        if (!asset.data || !asset.size || asset.prewarmed.exchange(true, std::memory_order_relaxed))
            return;
        posix_madvise(const_cast<uint8_t*>(asset.data), asset.size, POSIX_MADV_WILLNEED);
        const uint32_t availMB = AvailableHostMemMB();
        if (availMB < 1200u) return;
        const size_t limit = std::min(asset.size, maxTouchBytes);
        volatile uint32_t sink = 0;
        for (size_t off = 0; off < limit; off += 16384u)
        {
            if ((off & ((32ull << 20) - 1u)) == 0 && off > 0 && AvailableHostMemMB() < 1500u)
                break;
            sink += asset.data[off];
        }
        (void)sink;
#else
        (void)asset; (void)maxTouchBytes;
#endif
    }

    std::shared_ptr<MappedAsset> GetOrMapReadOnlyAsset(const fs::path& resolved,
                                                       const std::string& lowRelative,
                                                       bool eagerTouch = false)
    {
#ifdef _WIN32
        (void)resolved; (void)lowRelative; (void)eagerTouch;
        return nullptr;
#else
        const std::string key = resolved.string();
        std::shared_ptr<MappedAsset> existing;
        {
            std::lock_guard lk(g_mappedLock);
            auto it = g_mappedAssets.find(key);
            if (it != g_mappedAssets.end()) existing = it->second;
        }
        if (existing)
        {
            if (eagerTouch) TouchMappedPages(*existing, 768ull << 20);
            return existing;
        }

        const int fd = ::open(resolved.c_str(), O_RDONLY);
        if (fd < 0) return nullptr;
        struct stat st{};
        if (::fstat(fd, &st) != 0 || st.st_size < 4096)
        {
            ::close(fd);
            return nullptr;
        }
#ifdef __APPLE__
        (void)::fcntl(fd, F_NOCACHE, 0);
#endif
        const size_t sz = size_t(st.st_size);
        void* addr = ::mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, fd, 0);
        ::close(fd);
        if (addr == MAP_FAILED || !addr) return nullptr;

        auto asset = std::make_shared<MappedAsset>();
        asset->data = static_cast<const uint8_t*>(addr);
        asset->size = sz;
        asset->levelKey = ExtractLevelKey(lowRelative);
        // Keep active mission .sb/.toc pages resident in XNU page cache instead of
        // POSIX_MADV_SEQUENTIAL (which aggressively deactivates pages behind reads
        // and triggers mid-firefight APFS page-in stalls on iOS). On 8 GB devices
        // with ample clean page headroom, issue WILLNEED across full SuperBundles.
        const bool fullWillNeed = (sz <= (256ull << 20)) ||
                                  (sz <= (1200ull << 20) && AvailableHostMemMB() >= 1800u);
        posix_madvise(addr, sz, fullWillNeed ? POSIX_MADV_WILLNEED : POSIX_MADV_NORMAL);

        {
            std::lock_guard lk(g_mappedLock);
            auto [it, inserted] = g_mappedAssets.emplace(key, asset);
            if (!inserted) asset = it->second;
        }
        if (eagerTouch)
            TouchMappedPages(*asset, 768ull << 20);
        return asset;
#endif
    }

    void SwitchAndPreloadMission(const std::string& newLevelKey)
    {
        if (newLevelKey.empty()) return;
        bool changed = false;
        std::string prevKey;
        std::vector<std::shared_ptr<MappedAsset>> evicted;
        {
            std::lock_guard lk(g_mappedLock);
            if (g_activeMissionKey != newLevelKey)
            {
                prevKey = g_activeMissionKey;
                g_activeMissionKey = newLevelKey;
                changed = true;
                for (auto it = g_mappedAssets.begin(); it != g_mappedAssets.end(); )
                {
                    const std::string& k = it->second->levelKey;
                    if (!k.empty() && k != newLevelKey)
                    {
                        evicted.push_back(it->second);
                        it = g_mappedAssets.erase(it);
                    }
                    else ++it;
                }
            }
        }
        if (!changed) return;

#ifndef _WIN32
        size_t releasedMB = 0;
        for (auto& old : evicted)
        {
            if (old && old->data && old->size)
            {
                posix_madvise(const_cast<uint8_t*>(old->data), old->size, POSIX_MADV_DONTNEED);
                releasedMB += old->size >> 20;
            }
        }
#else
        size_t releasedMB = 0;
#endif
        if (!prevKey.empty())
        {
            vk::renderer::NotifyLevelTransition(newLevelKey.c_str());
        }

        // Preload the entire target mission's SuperBundle (.sb + .toc) + shared Weapons/Globals/SpChunks
        // into clean OS RAM pages right before the mission begins so explosions, environments, and
        // scripted sequences never stall on disk I/O during gameplay.
        const auto t0 = std::chrono::steady_clock::now();
        const fs::path root = GameRoot();
        size_t warmedBytes = 0;
        uint32_t warmedFiles = 0;

        auto warmRel = [&](const std::string& rel, size_t maxTouch) {
            fs::path p;
            if (!ResolveInsensitive(root, rel, p, true) && !ResolveDiscOverlay(rel, p)) return;
            if (auto a = GetOrMapReadOnlyAsset(p, Lower(rel), false))
            {
                const bool wasWarmed = a->prewarmed.load(std::memory_order_relaxed);
                TouchMappedPages(*a, maxTouch);
                if (!wasWarmed && a->prewarmed.load(std::memory_order_relaxed))
                {
                    warmedBytes += std::min(a->size, maxTouch);
                    warmedFiles++;
                }
            }
        };

        warmRel("Data\\Xenon\\Globals.toc", 64ull << 20);
        warmRel("Data\\Xenon\\Globals.sb",  320ull << 20);
        warmRel("Data\\Xenon\\Weapons.toc", 64ull << 20);
        warmRel("Data\\Xenon\\Weapons.sb",  320ull << 20);
        warmRel("Data\\Xenon\\SpChunks.toc", 64ull << 20);
        // Warm up to 512 MB of shared SpChunks.sb + full POSIX_MADV_WILLNEED readahead
        // (guarded dynamically by AvailableHostMemMB() >= 1500 MB inside TouchMappedPages)
        warmRel("Data\\Xenon\\SpChunks.sb", 512ull << 20);

        fs::path levelDir;
        if (ResolveInsensitive(root, "Data\\Xenon\\Levels\\" + newLevelKey, levelDir, true))
        {
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(levelDir, ec))
            {
                if (!entry.is_regular_file(ec)) continue;
                const std::string fnLow = Lower(entry.path().filename().string());
                const bool isBundle = (fnLow.size() >= 3 && fnLow.compare(fnLow.size() - 3, 3, ".sb") == 0) ||
                                      (fnLow.size() >= 4 && fnLow.compare(fnLow.size() - 4, 4, ".toc") == 0);
                if (!isBundle) continue;
                const std::string rel = "Data\\Xenon\\Levels\\" + newLevelKey + "\\" + entry.path().filename().string();
                if (auto a = GetOrMapReadOnlyAsset(entry.path(), Lower(rel), false))
                {
                    TouchMappedPages(*a, 800ull << 20);
                    warmedBytes += std::min<size_t>(a->size, 800ull << 20);
                    warmedFiles++;
                }
            }
        }

        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        LOGI("[diag] mission-preload: level=\"%s\" (prev=\"%s\", unmapped=%zuMB) preloaded %u bundle files (%zu MB) into RAM in %.1f ms (avail=%u MB)",
             newLevelKey.c_str(), prevKey.c_str(), releasedMB,
             warmedFiles, warmedBytes >> 20, ms, AvailableHostMemMB());
    }

    void NoteMissing(const std::string& guestPath)
    {
        // An empty name means the open carried no ANSI_STRING at all, which is a
        // different bug from a genuinely absent file.
        const std::string key = guestPath.empty() ? "<no name in OBJECT_ATTRIBUTES>" : guestPath;
        std::lock_guard g(g_missingLock);
        auto [it, inserted] = g_missing.try_emplace(key, 0);
        it->second++;
        if (inserted) LOGW("[diag] missing: %s", key.c_str());
    }

    bool TraceFiles()
    {
        static const bool on = diag::Flag("MW2_TRACE_FILES");
        return on;
    }

    // NT create dispositions, and what the caller is told happened.
    constexpr uint32_t FILE_SUPERSEDE = 0, FILE_OPEN = 1, FILE_CREATE = 2,
                       FILE_OPEN_IF = 3, FILE_OVERWRITE = 4, FILE_OVERWRITE_IF = 5;
    constexpr uint32_t FILE_SUPERSEDED = 0, FILE_OPENED = 1, FILE_CREATED = 2,
                       FILE_OVERWRITTEN = 3;
    constexpr uint32_t FILE_DIRECTORY_FILE = 0x00000001;

    bool WantsToWrite(uint32_t desiredAccess)
    {
        constexpr uint32_t GENERIC_WRITE = 0x40000000, GENERIC_ALL = 0x10000000;
        constexpr uint32_t FILE_WRITE_DATA = 0x0002, FILE_APPEND_DATA = 0x0004;
        return (desiredAccess & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    }

    uint32_t OpenFileCommon(const std::string& guestPath, uint32_t desiredAccess,
                            uint32_t disposition, uint32_t options,
                            uint32_t& handleOut, uint32_t& information)
    {
        const auto openT0 = std::chrono::steady_clock::now();
        std::string device, relative;
        SplitDevice(guestPath, device, relative);
        bool writable = false;
        const fs::path root = DeviceRoot(device, writable);

        fs::path resolved;
        bool existed = !relative.empty() && ResolveInsensitive(root, relative, resolved, !writable);
        if (!existed && !writable) existed = ResolveDiscOverlay(relative, resolved);
        if (!writable && Lower(relative) == "data\\initfs_xenon")
        {
#if !defined(__APPLE__)
            if (const char* overrideInitfs = std::getenv("BF3_INITFS_PATH"); overrideInitfs && *overrideInitfs)
            {
                resolved = overrideInitfs;
                existed = fs::exists(resolved);
            }
#endif
            if (existed && !env::Flag("BF3_RAW_INITFS"))
            {
                static std::mutex s_initfsLock;
                static fs::path s_lastSrc;
                static uintmax_t s_lastSize = 0;
                static fs::file_time_type s_lastMtime{};
                static int s_lastPreset = -1;
                static fs::path s_patchedPath;

                std::lock_guard holdInitfs(s_initfsLock);
                std::error_code ec;
                const int shLvl = std::clamp(bf3_get_gfx_shadows(), 0, 2);
                const int ppLvl = std::clamp(bf3_get_gfx_postprocess(), 0, 2);
                const int ptLvl = std::clamp(bf3_get_gfx_particles(), 0, 2);
                const int vdLvl = std::clamp(bf3_get_gfx_viewdistance(), 0, 2);
                const int txLvl = std::clamp(bf3_get_gfx_textures(), 0, 2);
                const int curPreset = (shLvl | (ppLvl << 2) | (ptLvl << 4) | (vdLvl << 6) | (txLvl << 8)) ^
                                      int(mp::ConfigHash() << 10);
                const auto srcSize = fs::file_size(resolved, ec);
                const auto srcMtime = fs::last_write_time(resolved, ec);
                if (resolved != s_lastSrc || srcSize != s_lastSize || srcMtime != s_lastMtime ||
                    curPreset != s_lastPreset || s_patchedPath.empty() || !fs::exists(s_patchedPath, ec))
                {
                    if (std::FILE* inf = Open(resolved, "rb"))
                    {
                        std::vector<uint8_t> raw(srcSize);
                        if (raw.size() > 556 && std::fread(raw.data(), 1, raw.size(), inf) == raw.size())
                        {
                            uint8_t key[257];
                            for (size_t i = 0; i < 257; ++i) key[i] = uint8_t(raw[296 + i] ^ 0x7Bu);
                            const size_t bodyLen = raw.size() - 556;
                            std::string body(bodyLen, '\0');
                            for (size_t i = 0; i < bodyLen; ++i)
                                body[i] = char(raw[556 + i] ^ key[i % 257]);

                            auto applyPatch = [&](const char* from, const std::string& to) {
                                const size_t len = std::strlen(from);
                                if (to.size() > len)
                                {
                                    LOGW("[diag] initfs-cfg: patch '%s' (%zu) exceeds anchor (%zu)",
                                         to.c_str(), to.size(), len);
                                    return;
                                }
                                std::string padded = to;
                                if (padded.size() < len) padded.append(len - padded.size(), ' ');
                                size_t pos = 0;
                                size_t hits = 0;
                                while ((pos = body.find(from, pos)) != std::string::npos)
                                {
                                    std::memcpy(&body[pos], padded.data(), len);
                                    pos += len;
                                    ++hits;
                                }
                                if (hits == 0)
                                    LOGW("[diag] initfs-cfg: anchor not found for '%s'", from);
                            };

                            // Shadows (proven Xbox 360 shader-database-compatible settings)
                            // Note: retail Game.cfg has a typo `MaxSpotLightShadowmapCount 2`; the actual
                            // WorldRenderSettings RTTI field (+192) is `MaxSpotLightShadowCount`.
                            if (shLvl == 2)
                            {
                                applyPatch("WorldRender.ShadowmapResolution 608",          "WorldRender.ShadowmapResolution 512");
                                applyPatch("WorldRender.ShadowmapSliceCount 4",            "WorldRender.ShadowmapSliceCount 3");
                                applyPatch("WorldRender.ShadowmapViewDistance 100",        "WorldRender.ShadowmapViewDistance 85");
                                applyPatch("WorldRender.ShadowmapExtrusionLength 400",     "WorldRender.ShadowmapExtrusionLength 260");
                                applyPatch("WorldRender.MaxSpotLightShadowmapCount 2",     "WorldRender.MaxSpotLightShadowCount 1");
                                applyPatch("WorldRender.SpotLightShadowmapResolution 512", "WorldRender.SpotLightShadowmapResolution 512");
                            }
                            else if (shLvl == 1)
                            {
                                applyPatch("WorldRender.ShadowmapResolution 608",          "WorldRender.ShadowmapResolution 512");
                                applyPatch("WorldRender.ShadowmapSliceCount 4",            "WorldRender.ShadowmapSliceCount 3");
                                applyPatch("WorldRender.ShadowmapViewDistance 100",        "WorldRender.ShadowmapViewDistance 75");
                                applyPatch("WorldRender.ShadowmapExtrusionLength 400",     "WorldRender.ShadowmapExtrusionLength 220");
                                applyPatch("WorldRender.MaxSpotLightShadowmapCount 2",     "WorldRender.MaxSpotLightShadowCount 1");
                                applyPatch("WorldRender.SpotLightShadowmapResolution 512", "WorldRender.SpotLightShadowmapResolution 512");
                            }
                            else
                            {
                                applyPatch("WorldRender.ShadowmapResolution 608",          "WorldRender.ShadowmapResolution 256");
                                applyPatch("WorldRender.ShadowmapSliceCount 4",            "WorldRender.ShadowmapSliceCount 2");
                                applyPatch("WorldRender.ShadowmapSliceCount 3",            "WorldRender.ShadowmapSliceCount 2");
                                applyPatch("WorldRender.ShadowmapQuality 1",               "WorldRender.ShadowmapQuality 0");
                                applyPatch("WorldRender.SpotLightShadowmapEnable 1",       "WorldRender.SpotLightShadowmapEnable 0");
                                applyPatch("WorldRender.MaxSpotLightShadowmapCount 2",     "WorldRender.MaxSpotLightShadowCount 0");
                                applyPatch("WorldRender.SpotLightShadowmapResolution 512", "WorldRender.SpotLightShadowmapResolution 512");
                                applyPatch("WorldRender.ShadowmapViewDistance 100",        "WorldRender.ShadowmapViewDistance 45");
                                applyPatch("WorldRender.ShadowmapExtrusionLength 400",     "WorldRender.ShadowmapExtrusionLength 140");
                            }

                            // Post-process
                            if (ppLvl == 0)
                            {
                                applyPatch("WorldRender.FxaaEnable 1", "WorldRender.FxaaEnable 0");
                            }

                            // Full-resolution transparent/emitter/lens-flare pipeline & Night Shift light-tile safety:
                            // 1) Disable HalfResEnable, HalfResLensFlaresEnable, and QuadHalfResEnable so
                            //    640x352/160x88/80x44 offscreen buffers never produce giant 16x16 blocks.
                            // 2) Keep XenonLightTileMax*Count >= Max*LightCount (128/128/64 >= 96/96) and >= 32
                            //    (fastPs8d28 exports 8 texels = 32 lights): sub_83D2C8F0 writes visible light
                            //    vectors into 1D float textures without clamping to XenonLightTileMax*Count,
                            //    which previously overflowed 32x1/16x1 textures in night missions (SP_Sniper)
                            //    and corrupted 16x16 HDR light tiles into black squares.
                            // 3) Keep retail LightTileMinArea 0.03 (avoids 22 extra stencil/volume pass switches
                            //    on city lights) + LightAttenuationThresholdEnable + CPU/specular light-tile culling.
                            applyPatch("Client.VSyncEnable 1", "Client.VSyncEnable 0");
                            applyPatch("// Language can be set to override the language that is getting sent from the web",
                                       "WorldRender.HalfResEnable 0\r\nWorldRender.LightAttenuationThresholdEnable 1");
                            applyPatch("#Client.ScreenshotToFile          true",
                                       "WorldRender.HalfResLensFlaresEnable 0");
                            applyPatch("# Memory Budget Size is a pure cosmetical vars to help content creators manage the memory",
                                       "EmitterSystem.QuadHalfResEnable 0\r\nWorldRender.XenonLightTileMaxPointLightCount 128");
                            applyPatch("// Allow variable length ticks to be used for console MP",
                                       "WorldRender.XenonLightTileMaxSpotLightCount 128");
                            applyPatch("//Network.ServerConnectionDebugFilePrefix server",
                                       "WorldRender.XenonLightTileMaxLineLightCount 64");
                            applyPatch("// Protocol version for retail consoles are set in an if-statement further down. This entry remains to make it possible to change ProtocolVersion from the builds systems.",
                                       "WorldRender.MaxPointLightCount 96\r\nWorldRender.MaxSpotLightCount 96\r\nWorldRender.LightTileMinArea 0.03\r\nWorldRender.LightVolumeDepthTestEnable 1");
                            applyPatch("//Network.ClientConnectionDebugFilePrefix client",
                                       "WorldRender.LightOverdrawMaxLayerCount 6");
                            applyPatch("//Set the Near Plane to 0.06 to help fix the most major clipping issues on weapon animations. -akertz",
                                       "WorldRender.LightAttenuationThreshold 0.035\r\nWorldRender.XenonLightTileCpuPointLightCullingEnable 1");
                            applyPatch("#Don't turn this on, use the weapon data to control the FOV instead.",
                                       "WorldRender.XenonLightTileDownsampleSpecularCheckEnable 1");

                            // Audio voice budget & RwAudioCore CPU-load ceiling:
                            applyPatch("//Network.MaxClientFrameSize 2048",
                                       "Audio.MaxAudibleSoundCount 64");
                            applyPatch("// Debug difficulty index to data GameConfigurations/Game_Difficulty_Settings.dbx",
                                       "\r\nAudio.AudioCoreCpuLoadLimit 98\r\nAudio.AudioCoreCpuLoadRecovery 90");
                            applyPatch("Audio.MaxAudibleSoundCount 15",   "Audio.MaxAudibleSoundCount 64");
                            applyPatch("\tAudio.MaxAudibleSoundCount 8",  "Audio.MaxAudibleSoundCount 64");
                            applyPatch("Audio.AudioCoreCpuLoadLimit 50",  "Audio.AudioCoreCpuLoadLimit 98");
                            applyPatch("Audio.AudioCoreCpuLoadLimit 30",  "Audio.AudioCoreCpuLoadLimit 98");

                            // Particles & Decals: preserve blood decals & bullet impacts
                            if (ptLvl == 2)
                            {
                                applyPatch("Decal.RingBufferMaxVertexCount 15000",    "Decal.RingBufferMaxVertexCount 8192");
                                applyPatch("Decal.StaticBufferMaxVertexCount 1000000","Decal.StaticBufferMaxVertexCount 16384");
                            }
                            else if (ptLvl == 1)
                            {
                                applyPatch("Decal.RingBufferMaxVertexCount 15000",    "Decal.RingBufferMaxVertexCount 8192");
                                applyPatch("Decal.StaticBufferMaxVertexCount 1000000","Decal.StaticBufferMaxVertexCount 16384");
                            }
                            else if (ptLvl == 0)
                            {
                                applyPatch("Decal.RingBufferMaxVertexCount 15000",    "Decal.RingBufferMaxVertexCount 6144");
                                applyPatch("Decal.StaticBufferMaxVertexCount 1000000","Decal.StaticBufferMaxVertexCount 12288");
                                applyPatch("\tDecal.RingBufferMaxVertexCount 8192",   "Decal.RingBufferMaxVertexCount 6144");
                                applyPatch("\tDecal.StaticBufferMaxVertexCount 16384","Decal.StaticBufferMaxVertexCount 12288");
                            }

                            // Eliminate artificial DVD seek simulation penalties
                            applyPatch("Core.HttpDvdSimulation 1",   "Core.HttpDvdSimulation 0");
                            applyPatch("Core.HttpDvdSeekPenalty 200", "Core.HttpDvdSeekPenalty 0");

                            // Note: WorldRender.XenonOutdoorLightTilingEnable MUST remain 1 on retail Xbox 360:
                            // setting 0 skips allocating offset +540 in sub_83D29B90, which sub_83D287D0 and
                            // sub_83D2C8F0 dereference unconditionally (+0x38D0 SIGBUS).

                            // Terrain, Undergrowth (ferns/bushes/leaves), 3D Trees & Occlusion streaming:
                            applyPatch("TerrainStreaming.DataLoadJobCount 192", "TerrainStreaming.DataLoadJobCount 384");
                            applyPatch("//Flip Y-axis for non-pilots (Infantry and Land Vehicles)",
                                       "TerrainStreaming.ActiveFreeStreamingDataLoadJobCount 4");
                            applyPatch("# Should really be the new default value",
                                       "VisualTerrain.TextureRenderJobCount 4");
                            applyPatch("//Demo.TimeDemo demos/perf/demo0\r\n//Demo.PauseOnStartup true",
                                       "VisualTerrain.TextureRenderJobsLaunchedPerFrameCountMax 4");
                            applyPatch("//Demo.StartProfilingOnFrame 400\r\n//Demo.StopProfilingOnFrame 600",
                                       "VisualTerrain.Decal3dFarDrawDistanceScaleFactor 1.8");
                            applyPatch("// Internet simulation (only active in multiplayer)",
                                       "VisualTerrain.MaxNonVisibleTextureUpdateCount 4");
                            applyPatch("//Demo.LockToPlayerName JLORD1\r\n//Demo.ForcedDeltaTickCount 0",
                                       "VegetationSystem.DissolveEnable 0");
                            applyPatch("//Server.IngameTimeOut  99999\r\n//Server.LoadingTimeOut 99999",
                                       "VegetationSystem.SimulationMemKbClient 4096");
                            applyPatch("#SoldierRender.WeaponFovEnable\tfalse",
                                       "VegetationSystem.MaxPreSimsPerJob 4");
                            applyPatch("\tOcclusion.MaxTriangleCount 5000", "Occlusion.MaxTriangleCount 12000");
                            applyPatch("\t\t\t#temporary disable all free streaming on xbox until the hd install flow is finished, that way we can still create the hd superbundle and thus make sure to fit on disc",
                                       "VisualTerrain.MeshScatteringInvisibleCellFovFactor 1");

                            // Extended 1 GiB DevKit guest physical streaming pools:
                            // Keeps OnDemand foliage/fern DXT5 textures (spvalley_bushes_01_d, spvalley_trees_01_d),
                            // high-res mips, and 3D tree/rock/building LOD0 meshes resident simultaneously
                            // with ~185+ MB free guest physical headroom (zero MmAllocatePhysicalMemoryEx OOM).
                            applyPatch("\tMeshStreaming.MaxPendingLoadCount 2",    "MeshStreaming.MaxPendingLoadCount 16");
                            applyPatch("\tTextureStreaming.MaxPendingLoadCount 2", "TextureStreaming.MaxPendingLoadCount 16");
                            if (txLvl == 2)
                            {
                                applyPatch("TextureStreaming.PoolSize 200000",      "TextureStreaming.PoolSize 85000");
                                applyPatch("\tTextureStreaming.PoolSize 50000",     "TextureStreaming.PoolSize 85000");
                                applyPatch("\tVisualTerrain.TextureLevelOffset 2",  "VisualTerrain.TextureLevelOffset 1");
                                applyPatch("#Client.ServerIp                   10.20.102.99\r\n#Client.SecondaryServerIp          10.20.102.63",
                                           "VisualTerrain.MeshScatteringBuildChannelCount 8\r\nTexture.SkipMipmapCount 0");
                                applyPatch("//Game.DisablePreRound\t\ttrue",        "ShaderSystem.MaxAnisotropy 8");
                            }
                            else if (txLvl == 1)
                            {
                                applyPatch("TextureStreaming.PoolSize 200000",      "TextureStreaming.PoolSize 80000");
                                applyPatch("\tTextureStreaming.PoolSize 50000",     "TextureStreaming.PoolSize 80000");
                                applyPatch("\tVisualTerrain.TextureLevelOffset 2",  "VisualTerrain.TextureLevelOffset 1");
                                applyPatch("#Client.ServerIp                   10.20.102.99\r\n#Client.SecondaryServerIp          10.20.102.63",
                                           "VisualTerrain.MeshScatteringBuildChannelCount 8\r\nTexture.SkipMipmapCount 0");
                                applyPatch("//Game.DisablePreRound\t\ttrue",        "ShaderSystem.MaxAnisotropy 4");
                            }
                            else
                            {
                                applyPatch("TextureStreaming.PoolSize 200000",      "TextureStreaming.PoolSize 70000");
                                applyPatch("\tTextureStreaming.PoolSize 50000",     "TextureStreaming.PoolSize 70000");
                                applyPatch("\tVisualTerrain.TextureLevelOffset 2",  "VisualTerrain.TextureLevelOffset 1");
                                applyPatch("#Client.ServerIp                   10.20.102.99\r\n#Client.SecondaryServerIp          10.20.102.63",
                                           "VisualTerrain.MeshScatteringBuildChannelCount 4\r\nTexture.SkipMipmapCount 1");
                                applyPatch("//Game.DisablePreRound\t\ttrue",        "ShaderSystem.MaxAnisotropy 2");
                            }

                            if (vdLvl == 2)
                            {
                                applyPatch("\tMeshStreaming.PoolSize 40000",                 "MeshStreaming.PoolSize 72000");
                                applyPatch("\tVisualTerrain.LodScale 0.5",                   "VisualTerrain.LodScale 1.0");
                                applyPatch("Occlusion.NormalViewDistance 400",               "Occlusion.NormalViewDistance 500");
                                applyPatch("//Flip Y-axis for pilots (Air Vehicles)",        "VisualTerrain.PatchSlotCount 640");
                                applyPatch("#Physics.EnableClientWheelRaycasts true2",       "Render.EdgeModelViewDistance 220");
                                applyPatch("#WorldRender.SubSurfaceRolloffKeyLight 0.33",    "Mesh.GlobalLodScale 3.8");
                                applyPatch("#WorldRender.SubSurfaceRolloffLocalLight 1.0",   "Mesh.ShadowDistanceScale 2.0");
                                applyPatch("\tVegetationSystem.MaxActiveDistance 100",       "VegetationSystem.MaxActiveDistance 350");
                                applyPatch("#Game.DefaultLayerInclusion GameMode=ConquestLarge\r\n#Level.Start E3_Demo",
                                           "VisualTerrain.MeshScatteringBuildChannelsLaunchedPerFrameCountMax 4");
                                applyPatch("// TEMPORARY SETTINGS. NOT FOR RETAIL (but certainly for Alpha Trial)",
                                           "VisualTerrain.MeshScatteringDensityScaleFactor 1.6");
                                applyPatch("//Timeout values\r\n//Client.LoadingTimeOut 99999\r\n//Client.LoadedTimeOut  99999\r\n//Client.IngameTimeOut  99999",
                                           "VegetationSystem.UseShadowLodOffset 0\r\nVisualTerrain.MeshScatteringDistanceScaleFactor 2.0");
                                applyPatch("\t# saves 10 mb of memory on xenon",             "WorldRender.LightLodMinArea 0.025");
                                applyPatch("//Demo.PlaybackDemoFileName demos/perf/demo0",   "WorldRender.LightLodFadeArea 0.042");
                                applyPatch("//Demo.RecordDemoFileName demos/perf/demo0",     "WorldRender.CullScreenAreaScale 3.8");
                                applyPatch("GameAnimation.TemporalLoddingFirstDistance 10000",  "GameAnimation.TemporalLoddingFirstDistance 35");
                                applyPatch("GameAnimation.TemporalLoddingSecondDistance 10000", "GameAnimation.TemporalLoddingSecondDistance 55");
                                applyPatch("GameAnimation.TemporalLoddingThirdDistance 10000",  "GameAnimation.TemporalLoddingThirdDistance 85");
                                applyPatch("GameAnimation.TemporalLoddingFourthDistance 10000", "GameAnimation.TemporalLoddingFourthDistance 120");
                                applyPatch("GameAnimation.TemporalLoddingFifthDistance 10000",  "GameAnimation.TemporalLoddingFifthDistance 160");
                                applyPatch("GameAnimation.TemporalLoddingSixthDistance 10000",  "GameAnimation.TemporalLoddingSixthDistance 210");
                            }
                            else if (vdLvl == 1)
                            {
                                applyPatch("\tMeshStreaming.PoolSize 40000",                 "MeshStreaming.PoolSize 70000");
                                applyPatch("\tVisualTerrain.LodScale 0.5",                   "VisualTerrain.LodScale 1.0");
                                applyPatch("//Flip Y-axis for pilots (Air Vehicles)",        "VisualTerrain.PatchSlotCount 640");
                                applyPatch("#Physics.EnableClientWheelRaycasts true2",       "Render.EdgeModelViewDistance 200");
                                applyPatch("#WorldRender.SubSurfaceRolloffKeyLight 0.33",    "Mesh.GlobalLodScale 3.6");
                                applyPatch("#WorldRender.SubSurfaceRolloffLocalLight 1.0",   "Mesh.ShadowDistanceScale 1.8");
                                applyPatch("\tVegetationSystem.MaxActiveDistance 100",       "VegetationSystem.MaxActiveDistance 300");
                                applyPatch("#Game.DefaultLayerInclusion GameMode=ConquestLarge\r\n#Level.Start E3_Demo",
                                           "VisualTerrain.MeshScatteringBuildChannelsLaunchedPerFrameCountMax 4");
                                applyPatch("// TEMPORARY SETTINGS. NOT FOR RETAIL (but certainly for Alpha Trial)",
                                           "VisualTerrain.MeshScatteringDensityScaleFactor 1.5");
                                applyPatch("//Timeout values\r\n//Client.LoadingTimeOut 99999\r\n//Client.LoadedTimeOut  99999\r\n//Client.IngameTimeOut  99999",
                                           "VegetationSystem.UseShadowLodOffset 0\r\nVisualTerrain.MeshScatteringDistanceScaleFactor 1.8");
                                applyPatch("\t# saves 10 mb of memory on xenon",             "WorldRender.LightLodMinArea 0.032");
                                applyPatch("//Demo.PlaybackDemoFileName demos/perf/demo0",   "WorldRender.LightLodFadeArea 0.052");
                                applyPatch("//Demo.RecordDemoFileName demos/perf/demo0",     "WorldRender.CullScreenAreaScale 3.5");
                                applyPatch("GameAnimation.TemporalLoddingFirstDistance 10000",  "GameAnimation.TemporalLoddingFirstDistance 25");
                                applyPatch("GameAnimation.TemporalLoddingSecondDistance 10000", "GameAnimation.TemporalLoddingSecondDistance 42");
                                applyPatch("GameAnimation.TemporalLoddingThirdDistance 10000",  "GameAnimation.TemporalLoddingThirdDistance 65");
                                applyPatch("GameAnimation.TemporalLoddingFourthDistance 10000", "GameAnimation.TemporalLoddingFourthDistance 90");
                                applyPatch("GameAnimation.TemporalLoddingFifthDistance 10000",  "GameAnimation.TemporalLoddingFifthDistance 125");
                                applyPatch("GameAnimation.TemporalLoddingSixthDistance 10000",  "GameAnimation.TemporalLoddingSixthDistance 165");
                            }
                            else if (vdLvl == 0)
                            {
                                applyPatch("\tMeshStreaming.PoolSize 40000",                 "MeshStreaming.PoolSize 64000");
                                applyPatch("\tVisualTerrain.LodScale 0.5",                   "VisualTerrain.LodScale 0.85");
                                applyPatch("Occlusion.NormalViewDistance 400",               "Occlusion.NormalViewDistance 380");
                                applyPatch("//Flip Y-axis for pilots (Air Vehicles)",        "VisualTerrain.PatchSlotCount 512");
                                applyPatch("#Physics.EnableClientWheelRaycasts true2",       "Render.EdgeModelViewDistance 160");
                                applyPatch("#WorldRender.SubSurfaceRolloffKeyLight 0.33",    "Mesh.GlobalLodScale 2.8");
                                applyPatch("#WorldRender.SubSurfaceRolloffLocalLight 1.0",   "Mesh.ShadowDistanceScale 1.5");
                                applyPatch("\tVegetationSystem.MaxActiveDistance 100",       "VegetationSystem.MaxActiveDistance 220");
                                applyPatch("#Game.DefaultLayerInclusion GameMode=ConquestLarge\r\n#Level.Start E3_Demo",
                                           "VisualTerrain.MeshScatteringBuildChannelsLaunchedPerFrameCountMax 3");
                                applyPatch("// TEMPORARY SETTINGS. NOT FOR RETAIL (but certainly for Alpha Trial)",
                                           "VisualTerrain.MeshScatteringDensityScaleFactor 1.2");
                                applyPatch("//Timeout values\r\n//Client.LoadingTimeOut 99999\r\n//Client.LoadedTimeOut  99999\r\n//Client.IngameTimeOut  99999",
                                           "VegetationSystem.UseShadowLodOffset 0\r\nVisualTerrain.MeshScatteringDistanceScaleFactor 1.5");
                                applyPatch("\t# saves 10 mb of memory on xenon",             "WorldRender.LightLodMinArea 0.040");
                                applyPatch("//Demo.PlaybackDemoFileName demos/perf/demo0",   "WorldRender.LightLodFadeArea 0.065");
                                applyPatch("//Demo.RecordDemoFileName demos/perf/demo0",     "WorldRender.CullScreenAreaScale 3.0");
                                applyPatch("GameAnimation.TemporalLoddingFirstDistance 10000",  "GameAnimation.TemporalLoddingFirstDistance 18");
                                applyPatch("GameAnimation.TemporalLoddingSecondDistance 10000", "GameAnimation.TemporalLoddingSecondDistance 30");
                                applyPatch("GameAnimation.TemporalLoddingThirdDistance 10000",  "GameAnimation.TemporalLoddingThirdDistance 45");
                                applyPatch("GameAnimation.TemporalLoddingFourthDistance 10000", "GameAnimation.TemporalLoddingFourthDistance 65");
                                applyPatch("GameAnimation.TemporalLoddingFifthDistance 10000",  "GameAnimation.TemporalLoddingFifthDistance 90");
                                applyPatch("GameAnimation.TemporalLoddingSixthDistance 10000",  "GameAnimation.TemporalLoddingSixthDistance 120");
                            }

                            mp::PatchStartupSettings(applyPatch);

                            for (size_t i = 0; i < bodyLen; ++i)
                                raw[556 + i] = uint8_t(uint8_t(body[i]) ^ key[i % 257]);

                            const fs::path cacheDir = SaveRoot() / "cache";
                            fs::create_directories(cacheDir, ec);
                            const fs::path outPath = cacheDir / ("initfs_Xenon_v25_cfg" + std::to_string(curPreset));
                            if (std::FILE* outf = Open(outPath, "wb"))
                            {
                                std::fwrite(raw.data(), 1, raw.size(), outf);
                                std::fclose(outf);
                                s_lastSrc = resolved;
                                s_lastSize = srcSize;
                                s_lastMtime = srcMtime;
                                s_lastPreset = curPreset;
                                s_patchedPath = outPath;
                                LOGI("[diag] initfs-cfg: generated %s (sh=%d pp=%d pt=%d vd=%d tx=%d, v24 512MB-pools + foliage/3D-trees + VT-2jobs)",
                                     outPath.string().c_str(), shLvl, ppLvl, ptLvl, vdLvl, txLvl);
                                bf3::ftrace::NoteInitfsConfig(shLvl, ppLvl, ptLvl, vdLvl, txLvl, outPath.string().c_str());
                            }
                        }
                        std::fclose(inf);
                    }
                }
                if (!s_patchedPath.empty() && fs::exists(s_patchedPath, ec))
                    resolved = s_patchedPath;
            }
        }
        if (existed && !writable && relative.size() >= 4)
        {
            const char tail = char(std::tolower(uint8_t(relative.back())));
            if (tail == 'c' || tail == 'v' || tail == 'b')
            {
                const std::string low = Lower(relative);
                const bool isToc = low.size() >= 4 && low.compare(low.size() - 4, 4, ".toc") == 0;
                const bool isWmv = low.size() >= 4 && low.compare(low.size() - 4, 4, ".wmv") == 0;
                const bool isLevelSb = low.size() >= 3 && low.compare(low.size() - 3, 3, ".sb") == 0 &&
                                       low.find("levels\\") != std::string::npos;
                if (isToc || isWmv || isLevelSb)
                {
                    const bool isLevelOrMovie = isWmv || isLevelSb || low.find("levels\\") != std::string::npos;
                    {
                        std::lock_guard hold(g_missingLock);
                        if (isLevelOrMovie || g_loggedAssets.try_emplace(low, true).second)
                        {
                            LOGI("[diag] asset open: %s", relative.c_str());
                            std::fflush(stderr);
                        }
                    }
                    if ((isToc || isLevelSb) && low.find("levels\\") != std::string::npos)
                    {
                        const std::string lvlKey = ExtractLevelKey(low);
                        if (!lvlKey.empty())
                            SwitchAndPreloadMission(lvlKey);
                    }
                }
            }
        }
        if (!existed)
        {
            // A name that is not there is only an error until something is allowed
            // to make it: the disc cannot be written to, and a disposition that
            // only opens does not create.
            if (relative.empty() || !writable ||
                disposition == FILE_OPEN || disposition == FILE_OVERWRITE)
            {
                NoteMissing(guestPath);
                return X_STATUS_OBJECT_NAME_NOT_FOUND;
            }
            resolved = HostPath(root, relative);
        }
        else if (disposition == FILE_CREATE)
        {
            return X_STATUS_OBJECT_NAME_COLLISION;
        }

        auto f = std::make_shared<FileObject>();
        f->path = resolved;
        std::error_code ec;
        if ((options & FILE_DIRECTORY_FILE) || (existed && fs::is_directory(resolved, ec)))
        {
            if (!existed && !fs::create_directories(resolved, ec))
                return X_STATUS_OBJECT_NAME_NOT_FOUND;
            f->isDirectory = true;
            information = existed ? FILE_OPENED : FILE_CREATED;
        }
        else
        {
            // Truncating dispositions and a file that is not there yet both mean
            // starting from empty; anything else keeps what is on disk. Only ever
            // under a mount: the disc is read-only, and a disposition asking to
            // overwrite one of its files must not be taken at its word.
            const bool truncate = writable &&
                                  (!existed || disposition == FILE_SUPERSEDE ||
                                   disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF);
            f->writable = writable && (truncate || WantsToWrite(desiredAccess));
            if (!existed) fs::create_directories(resolved.parent_path(), ec);

            // A player's multiplayer stats (offline package mpdata_<xuid>),
            // opened to be read as he signs in.
            if (existed && !truncate && resolved.filename().string().rfind("mpdata", 0) == 0)
                kernel::UnlockStatsBeforeRead(resolved);
            if (!f->writable && !truncate && existed)
            {
                const std::string lowRel = Lower(relative);
                const bool eager = lowRel.find("levels\\") != std::string::npos;
                f->mapped = GetOrMapReadOnlyAsset(resolved, lowRel, eager);
            }
            if (f->mapped)
            {
                f->size = f->mapped->size;
            }
            else
            {
                const char* mode = truncate ? "w+b" : (f->writable ? "r+b" : "rb");
                f->handle = Open(resolved, mode);
                if (!f->handle) { NoteMissing(guestPath); return X_STATUS_OBJECT_NAME_NOT_FOUND; }
                f->size = truncate ? 0 : fs::file_size(resolved, ec);
            }
            information = !existed ? FILE_CREATED
                        : truncate ? (disposition == FILE_SUPERSEDE ? FILE_SUPERSEDED : FILE_OVERWRITTEN)
                                   : FILE_OPENED;
        }
        handleOut = InsertHandle(f);
        const uint64_t openUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - openT0).count());
        if (guestPath.find("Loc") != std::string::npos || guestPath.find("loc") != std::string::npos)
            std::fprintf(stderr, "[loc] guest open: %s (mapped=%d)\n", guestPath.c_str(), f->mapped != nullptr);
        bf3::ftrace::NoteFileOpen(guestPath.c_str(), openUs, f->mapped != nullptr);
        if (TraceFiles())
            LOGK("open %s -> %s (%s)", guestPath.c_str(), resolved.string().c_str(),
                 f->writable ? "writable" : "read-only");
        return X_STATUS_SUCCESS;
    }
}

void kernel::MountDevice(const std::string& name, const fs::path& root, bool writable)
{
    std::lock_guard g(g_mountLock);
    g_mounts[Lower(name)] = MountEntry{ root, writable };
}

void kernel::UnmountDevice(const std::string& name)
{
    std::lock_guard g(g_mountLock);
    g_mounts.erase(Lower(name));
}

void kernel::PreloadLevelAssets(const std::string& guestLevelName)
{
    const std::string key = ExtractLevelKey(Lower(guestLevelName));
    if (!key.empty())
        SwitchAndPreloadMission(key);
}

void kernel::ReportMissingFiles()
{
    if constexpr (!diag::kOn) return;
    std::lock_guard g(g_missingLock);
    if (g_missing.empty()) return;
    LOGI("files the guest asked for and did not get (%zu distinct):", g_missing.size());
    size_t n = 0;
    for (auto& [path, count] : g_missing)
    {
        LOGI("  %8llu  %s", (unsigned long long)count, path.c_str());
        if (++n >= 40) { LOGI("  ... and %zu more", g_missing.size() - n); break; }
    }
}

PPC_FUNC(__imp__NtCreateFile)
{ BF3_TRACE_IMPORT("NtCreateFile");
    auto* handleOut = GuestPtr<be32>(ctx.r3.u32);
    std::string name = ReadObjectName(ctx.r5.u32);
    auto* iosb = GuestPtr<XIoStatusBlock>(ctx.r6.u32);
    const uint32_t options = kernel::StackArgument(ctx, 8);   // CreateOptions

    uint32_t handle = 0, information = 0;
    uint32_t status = OpenFileCommon(name, ctx.r4.u32, ctx.r10.u32, options, handle, information);
    if (handleOut && status == X_STATUS_SUCCESS) *handleOut = handle;
    if (iosb) { iosb->status = status; iosb->information = (status == X_STATUS_SUCCESS) ? information : 0u; }
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__NtOpenFile)
{ BF3_TRACE_IMPORT("NtOpenFile");
    auto* handleOut = GuestPtr<be32>(ctx.r3.u32);
    std::string name = ReadObjectName(ctx.r5.u32);
    auto* iosb = GuestPtr<XIoStatusBlock>(ctx.r6.u32);

    uint32_t handle = 0, information = 0;
    uint32_t status = OpenFileCommon(name, ctx.r4.u32, FILE_OPEN, ctx.r8.u32, handle, information);
    if (handleOut && status == X_STATUS_SUCCESS) *handleOut = handle;
    if (iosb) { iosb->status = status; iosb->information = (status == X_STATUS_SUCCESS) ? information : 0u; }
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__NtReadFile)
{ BF3_TRACE_IMPORT("NtReadFile");
    auto file = std::dynamic_pointer_cast<FileObject>(LookupHandle(ctx.r3.u32));
    auto* iosb = GuestPtr<XIoStatusBlock>(ctx.r7.u32);
    uint32_t buffer = ctx.r8.u32;
    uint32_t length = ctx.r9.u32;
    uint32_t offsetPtr = ctx.r10.u32;

    if (!file || (!file->handle && !file->mapped) || !buffer)
    {
        if (iosb) { iosb->status = X_STATUS_INVALID_PARAMETER; iosb->information = 0; }
        ctx.r3.u64 = X_STATUS_INVALID_PARAMETER;
        return;
    }

    int64_t offset = offsetPtr ? int64_t(uint64_t(*GuestPtr<be64>(offsetPtr))) : -1;
    uint32_t eventHandle = ctx.r4.u32;
    uint32_t apcRoutine = ctx.r5.u32 & ~3u;
    if (eventHandle)
        if (auto ev = LookupHandleAs<Event>(eventHandle)) ev->Reset();

    // Deferred to APC-delivery time when the caller asked for a completion
    // routine, so the buffer is filled at the moment the title is waiting for it
    // rather than while it is still decompressing out of the other half of its
    // double buffer.
    auto transfer = [file, buffer, length, offset, iosb, eventHandle]
    {
        const auto readT0 = std::chrono::steady_clock::now();
        size_t got = 0;
        if (file->mapped)
        {
            uint64_t readOff = 0;
            if (offset >= 0)
            {
                readOff = uint64_t(offset);
                got = (readOff < file->size)
                          ? std::min<size_t>(length, size_t(file->size - readOff))
                          : 0u;
                file->pos.store(readOff + got, std::memory_order_relaxed);
            }
            else
            {
                std::lock_guard g(file->lock);
                readOff = file->pos.load(std::memory_order_relaxed);
                got = (readOff < file->size)
                          ? std::min<size_t>(length, size_t(file->size - readOff))
                          : 0u;
                file->pos.store(readOff + got, std::memory_order_relaxed);
            }
            if (got)
                std::memcpy(guest::Base() + buffer, file->mapped->data + readOff, got);
        }
        else
        {
            std::lock_guard g(file->lock);
            // C requires a positioning call between a write and a read on the same
            // update stream; seeking to where it already is counts as one.
            if (offset >= 0) Seek(file->handle, offset);
            else if (file->writable) std::fseek(file->handle, 0, SEEK_CUR);
            // Into a buffer of our own and copied across, not read straight into
            // guest memory: a page the GPU's shadow watches is read-only, and the
            // kernel fails a read into it where a copy faults and carries on.
            thread_local std::vector<uint8_t> bounce;
            if (bounce.size() < length) bounce.resize(length);
            got = std::fread(bounce.data(), 1, length, file->handle);
            std::memcpy(guest::Base() + buffer, bounce.data(), got);
        }
        const uint64_t readUs = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - readT0).count());
        bf3::ftrace::NoteFileRead(file->path.filename().string().c_str(),
                                  offset, uint32_t(got), readUs, file->mapped != nullptr);
        uint32_t status = (got == 0 && length != 0) ? X_STATUS_END_OF_FILE : X_STATUS_SUCCESS;
        if (iosb) { iosb->status = status; iosb->information = uint32_t(got); }
        if (eventHandle)
            if (auto ev = LookupHandleAs<Event>(eventHandle)) ev->Set();
        if (TraceFiles())
            LOGK("read %s: %u bytes at %lld -> %zu into %08X (%s)", file->path.filename().string().c_str(),
                 length, (long long)offset, got, buffer, status ? "eof" : "ok");
    };

    if (!apcRoutine)
    {
        transfer();
        ctx.r3.u64 = iosb ? uint32_t(iosb->status) : X_STATUS_SUCCESS;
        return;
    }

    // The outcome lands in the status block when the APC runs. Bit 0 of the
    // routine is NT's APC-mode flag.
    if (iosb) { iosb->status = X_STATUS_PENDING; iosb->information = 0; }
    kernel::QueueUserApc(apcRoutine, ctx.r6.u32, ctx.r7.u32, std::move(transfer));
    ctx.r3.u64 = X_STATUS_PENDING;
}

PPC_FUNC(__imp__NtWriteFile)
{ BF3_TRACE_IMPORT("NtWriteFile");
    auto file = std::dynamic_pointer_cast<FileObject>(LookupHandle(ctx.r3.u32));
    auto* iosb = GuestPtr<XIoStatusBlock>(ctx.r7.u32);
    uint32_t buffer = ctx.r8.u32;
    uint32_t length = ctx.r9.u32;
    uint32_t offsetPtr = ctx.r10.u32;

    // A write to anything but a mounted package is a write to the disc -- the
    // title's own logs go there. Accept and discard those, as before.
    if (!file || !file->handle || !file->writable || !buffer)
    {
        if (iosb) { iosb->status = X_STATUS_SUCCESS; iosb->information = length; }
        ctx.r3.u64 = X_STATUS_SUCCESS;
        return;
    }

    std::lock_guard g(file->lock);
    const int64_t offset = offsetPtr ? int64_t(uint64_t(*GuestPtr<be64>(offsetPtr))) : -1;
    if (offset >= 0) Seek(file->handle, offset);
    else std::fseek(file->handle, 0, SEEK_CUR);          // the same rule, the other way round
    const size_t put = std::fwrite(guest::Base() + buffer, 1, length, file->handle);
    std::fflush(file->handle);
    const uint64_t end = Tell(file->handle);
    if (end > file->size) file->size = end;

    const uint32_t status = (put == length) ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
    if (iosb) { iosb->status = status; iosb->information = uint32_t(put); }
    if (TraceFiles())
        LOGK("write %s: %u bytes at %lld -> %zu", file->path.filename().string().c_str(),
             length, (long long)offset, put);
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__NtQueryInformationFile)
{ BF3_TRACE_IMPORT("NtQueryInformationFile");
    auto file = std::dynamic_pointer_cast<FileObject>(LookupHandle(ctx.r3.u32));
    auto* iosb = GuestPtr<XIoStatusBlock>(ctx.r4.u32);
    uint32_t buffer = ctx.r5.u32;
    uint32_t infoClass = ctx.r7.u32;

    if (!file) { ctx.r3.u64 = X_STATUS_INVALID_PARAMETER; return; }

    constexpr uint32_t FileStandardInformation = 5;
    constexpr uint32_t FilePositionInformation = 14;
    constexpr uint32_t FileNetworkOpenInformation = 34;

    if (infoClass == FileStandardInformation && buffer)
    {
        auto* p = GuestPtr<be64>(buffer);
        p[0] = file->size;   // AllocationSize
        p[1] = file->size;   // EndOfFile
        auto* extra = GuestPtr<be32>(buffer + 16);
        extra[0] = 1;                                  // NumberOfLinks
        extra[1] = file->isDirectory ? 0x01000000u : 0;// DeletePending / Directory
    }
    else if (infoClass == FilePositionInformation && buffer)
    {
        std::lock_guard g(file->lock);
        *GuestPtr<be64>(buffer) = file->mapped ? file->pos.load(std::memory_order_relaxed)
                                               : (file->handle ? Tell(file->handle) : 0ull);
    }
    else if (infoClass == FileNetworkOpenInformation && buffer)
    {
        auto* p = GuestPtr<be64>(buffer);
        for (int i = 0; i < 4; i++) p[i] = 0;   // timestamps
        p[4] = file->size;                      // AllocationSize
        p[5] = file->size;                      // EndOfFile
    }

    if (iosb) { iosb->status = X_STATUS_SUCCESS; iosb->information = 0; }
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtQueryFullAttributesFile)
{ BF3_TRACE_IMPORT("NtQueryFullAttributesFile");
    std::string name = ReadObjectName(ctx.r3.u32);
    std::string device, relative;
    SplitDevice(name, device, relative);
    bool writable = false;
    const fs::path root = DeviceRoot(device, writable);
    fs::path resolved;
    if (relative.empty() || (!ResolveInsensitive(root, relative, resolved) &&
                             (writable || !ResolveDiscOverlay(relative, resolved))))
    {
        NoteMissing(name);
        ctx.r3.u64 = X_STATUS_OBJECT_NAME_NOT_FOUND;
        return;
    }
    std::error_code ec;
    bool dir = fs::is_directory(resolved, ec);
    uint64_t size = dir ? 0 : fs::file_size(resolved, ec);
    if (auto* p = GuestPtr<be64>(ctx.r4.u32))
    {
        for (int i = 0; i < 4; i++) p[i] = 0;
        p[4] = size;
        p[5] = size;
        *GuestPtr<be32>(ctx.r4.u32 + 48) = dir ? 0x10u : 0x80u;  // DIRECTORY / NORMAL
    }
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtSetInformationFile)
{ BF3_TRACE_IMPORT("NtSetInformationFile");
    auto file = std::dynamic_pointer_cast<FileObject>(LookupHandle(ctx.r3.u32));
    auto* iosb = GuestPtr<XIoStatusBlock>(ctx.r4.u32);
    uint32_t buffer = ctx.r5.u32;
    uint32_t infoClass = ctx.r7.u32;

    constexpr uint32_t FileDispositionInformation = 13;
    constexpr uint32_t FilePositionInformation = 14;
    constexpr uint32_t FileEndOfFileInformation = 20;

    if (file && buffer)
    {
        std::lock_guard g(file->lock);
        if (infoClass == FilePositionInformation && (file->handle || file->mapped))
        {
            const uint64_t newPos = uint64_t(*GuestPtr<be64>(buffer));
            file->pos.store(newPos, std::memory_order_relaxed);
            if (file->handle) Seek(file->handle, int64_t(newPos));
        }
        else if (infoClass == FileEndOfFileInformation && file->handle && file->writable)
        {
            const uint64_t end = *GuestPtr<be64>(buffer);
            std::fflush(file->handle);
            if (ftruncate(fileno(file->handle), off_t(end)) == 0) file->size = end;
        }
        else if (infoClass == FileDispositionInformation)
        {
            // A single byte: non-zero means delete when the last handle closes.
            file->deleteOnClose = file->writable && *GuestPtr<uint8_t>(buffer) != 0;
        }
    }

    if (iosb) { iosb->status = X_STATUS_SUCCESS; iosb->information = 0; }
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtFlushBuffersFile)
{ BF3_TRACE_IMPORT("NtFlushBuffersFile");
    if (auto file = std::dynamic_pointer_cast<FileObject>(LookupHandle(ctx.r3.u32)))
    {
        std::lock_guard g(file->lock);
        if (file->handle) std::fflush(file->handle);
    }
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtQueryVolumeInformationFile)
{ BF3_TRACE_IMPORT("NtQueryVolumeInformationFile");
    ctx.r3.u64 = X_STATUS_SUCCESS;
}

PPC_FUNC(__imp__NtReadFileScatter) { BF3_TRACE_IMPORT("NtReadFileScatter"); ctx.r3.u64 = X_STATUS_NOT_IMPLEMENTED; }

namespace
{
    bool WildcardMatchCI(const char* pat, const char* str)
    {
        while (*pat)
        {
            if (*pat == '*')
            {
                while (*pat == '*') ++pat;
                if (!*pat) return true;
                while (*str)
                {
                    if (WildcardMatchCI(pat, str)) return true;
                    ++str;
                }
                return false;
            }
            if (!*str) return false;
            if (*pat != '?' && std::tolower(uint8_t(*pat)) != std::tolower(uint8_t(*str)))
                return false;
            ++pat;
            ++str;
        }
        return *str == '\0';
    }
}

PPC_FUNC(__imp__NtQueryDirectoryFile)
{ BF3_TRACE_IMPORT("NtQueryDirectoryFile");
    auto file = std::dynamic_pointer_cast<FileObject>(LookupHandle(ctx.r3.u32));
    const uint32_t eventHandle = ctx.r4.u32;
    auto* iosb = GuestPtr<XIoStatusBlock>(ctx.r7.u32);
    const uint32_t infoAddr = ctx.r8.u32;
    const uint32_t infoLen = ctx.r9.u32;
    const uint32_t maskStrAddr = ctx.r10.u32;
    const bool restartScan = (kernel::StackArgument(ctx, 8) & 0xFF) != 0;

    constexpr uint32_t kStatusNoSuchFile = 0xC000000Fu;
    constexpr uint32_t kStatusNoMoreFiles = 0x80000006u;
    constexpr uint32_t kStatusBufferOverflow = 0x80000005u;

    if (!file || !file->isDirectory || !infoAddr || infoLen < 68)
    {
        if (iosb) { iosb->status = X_STATUS_INVALID_PARAMETER; iosb->information = 0; }
        ctx.r3.u64 = X_STATUS_INVALID_PARAMETER;
        return;
    }

    std::lock_guard g(file->lock);
    bool firstQuery = !file->dirLoaded || restartScan;
    if (maskStrAddr)
    {
        if (auto* s = GuestPtr<XAnsiString>(maskStrAddr))
        {
            uint32_t ptr = s->pointer;
            uint16_t len = s->length;
            if (ptr && len)
                file->dirMask.assign(reinterpret_cast<const char*>(guest::Base() + ptr), len);
            else
                file->dirMask.clear();
        }
    }

    if (!file->dirLoaded || restartScan)
    {
        file->dirEntries.clear();
        file->dirIndex = 0;
        file->dirLoaded = true;
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(file->path, ec))
        {
            std::string fname = entry.path().filename().string();
            if (fname.empty() || fname == "." || fname == "..") continue;
            bool isDir = entry.is_directory(ec);
            uint64_t fsize = isDir ? 0 : entry.file_size(ec);
            file->dirEntries.push_back(DirEntry{ std::move(fname), fsize, isDir });
        }
        std::sort(file->dirEntries.begin(), file->dirEntries.end(),
                  [](const DirEntry& a, const DirEntry& b) { return a.name < b.name; });
    }

    const DirEntry* matched = nullptr;
    while (file->dirIndex < file->dirEntries.size())
    {
        const DirEntry& cand = file->dirEntries[file->dirIndex++];
        if (file->dirMask.empty() || file->dirMask == "*" || file->dirMask == "*.*" ||
            WildcardMatchCI(file->dirMask.c_str(), cand.name.c_str()))
        {
            matched = &cand;
            break;
        }
    }

    if (!matched)
    {
        const uint32_t st = firstQuery ? kStatusNoSuchFile : kStatusNoMoreFiles;
        if (iosb) { iosb->status = st; iosb->information = 0; }
        if (eventHandle)
            if (auto ev = LookupHandleAs<Event>(eventHandle)) ev->Set();
        ctx.r3.u64 = st;
        return;
    }

    const uint32_t maxNameBytes = infoLen - 64;
    const uint32_t nameLen = std::min<uint32_t>(uint32_t(matched->name.size()), maxNameBytes);
    auto* out = GuestPtr<uint8_t>(infoAddr);
    std::memset(out, 0, 64);
    *reinterpret_cast<be32*>(out + 0) = 0;   // NextEntryOffset
    *reinterpret_cast<be32*>(out + 4) = uint32_t(file->dirIndex);
    *reinterpret_cast<be64*>(out + 40) = matched->size;                         // EndOfFile
    *reinterpret_cast<be64*>(out + 48) = (matched->size + 4095ull) & ~4095ull;  // AllocationSize
    *reinterpret_cast<be32*>(out + 56) = matched->isDirectory ? 0x10u : 0x80u;  // FileAttributes
    *reinterpret_cast<be32*>(out + 60) = nameLen;                               // FileNameLength
    std::memcpy(out + 64, matched->name.data(), nameLen);

    const uint32_t st = (nameLen < matched->name.size()) ? kStatusBufferOverflow : X_STATUS_SUCCESS;
    const uint32_t written = 64 + nameLen;
    if (iosb) { iosb->status = st; iosb->information = written; }
    if (eventHandle)
        if (auto ev = LookupHandleAs<Event>(eventHandle)) ev->Set();
    if (TraceFiles())
        LOGK("readdir %s -> %s (%s)", file->path.string().c_str(), matched->name.c_str(),
             matched->isDirectory ? "dir" : "file");
    ctx.r3.u64 = st;
}
