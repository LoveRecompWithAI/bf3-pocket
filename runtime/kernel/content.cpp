// Saved games.
//
// The title's save system is two steps. Memcard_* asks XContentCreate to mount
// a content package as a lettered drive -- "save0:" -- and then opens
// "save0:\savegame.svg" with the ordinary file API and writes it like any other
// file. Reporting no device is what puts the save-device prompt in front of the
// player before every level.
//
// A package on the console is an STFS container, a signed archive with the save
// inside it. Nothing here writes that format: a package is a directory under
// `saves/`, and mounting it is just an entry in the file layer's device table.
// The title never looks inside the container -- it only asks XAM to mount one
// and then reads and writes files through the drive letter -- so a directory is
// enough for it to save, load and delete.
#include "import_trace.h"
#include <ppc_recomp_shared.h>
#include "title.h"
#include "kernel.h"
#include "objects.h"
#include "../guest.h"
#include "../log.h"
#include "../env.h"

#include <cstdlib>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

using namespace kernel;
namespace fs = std::filesystem;

namespace
{
    // XCONTENT_DATA, as the title builds it: the device it chose, what kind of
    // content this is, a display name for the dashboard and the name on disk.
    constexpr uint32_t kContentDeviceId   = 0;
    constexpr uint32_t kContentType       = 4;
    constexpr uint32_t kContentFileName   = 264;
    constexpr uint32_t kContentFileMax    = 42;

    // XCONTENTFLAG_*: the low nibble of the flags is a create disposition, the
    // same idea as NT's.
    constexpr uint32_t kCreateNew = 1, kCreateAlways = 2, kOpenExisting = 3,
                       kOpenAlways = 4, kTruncate = 5;

    std::string GuestString(uint32_t address, size_t limit)
    {
        if (!address) return {};
        const char* p = reinterpret_cast<const char*>(guest::Base() + address);
        size_t n = 0;
        while (n < limit && p[n]) n++;
        return std::string(p, n);
    }

    // The name goes on the host filesystem, so it may only be a name.
    std::string SafeName(const std::string& in)
    {
        std::string out;
        for (char c : in)
        {
            const bool ok = std::isalnum(uint8_t(c)) || c == '_' || c == '-' || c == '.';
            out += ok ? c : '_';
        }
        while (!out.empty() && out.front() == '.') out.erase(out.begin());
        return out;
    }


    // Memcard_InitializeSystem keeps the device each controller saved to in a
    // table of one word per controller, and everything else asks that table
    // first: a zero there means "nobody has chosen yet", which is the state the
    // save-device prompt exists to get out of. On the console the choice is
    // remembered in the player's profile, so it is made once ever; here the
    // table starts empty on every launch, so the prompt would come back on every
    // launch. There is only one device to choose, so choose it.
    // SaveRoot under gameRoot/.. or Documents/saves on iOS
}

const fs::path& kernel::SaveRoot()
{
    static fs::path root;
    if (root.empty())
    {
        if (const char* home = std::getenv("HOME"))
        {
#ifdef __APPLE__
            root = fs::path(home) / "Documents" / "saves";
#else
            root = fs::path("saves");
#endif
        }
        else
        {
            root = fs::path("saves");
        }
    }
    return root;
}

// Which storage devices exist. The title asks before it offers to save, and a
// "no" here is the save-device prompt.
PPC_FUNC(__imp__XamContentGetDeviceState)
{ BF3_TRACE_IMPORT("XamContentGetDeviceState");
    const uint32_t deviceId = ctx.r3.u32;
    const uint32_t overlapped = ctx.r4.u32;
    const uint32_t result = (deviceId == kSaveDeviceId) ? X_ERROR_SUCCESS
                                                        : X_ERROR_DEVICE_NOT_CONNECTED;
    CompleteOverlapped(overlapped, result);
    ctx.r3.u64 = overlapped ? X_ERROR_IO_PENDING : result;
}

// XDEVICE_DATA { id, type, totalBytes, freeBytes, friendlyName[28] }. The title
// compares the free space with the size it is about to write and refuses to
// save if it does not fit, so the numbers have to be real enough to pass.
PPC_FUNC(__imp__XamContentGetDeviceData)
{ BF3_TRACE_IMPORT("XamContentGetDeviceData");
    const uint32_t deviceId = ctx.r3.u32;
    if (deviceId != kSaveDeviceId) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; return; }

    if (auto* data = GuestPtr<be32>(ctx.r4.u32))
    {
        constexpr uint64_t kTotal = 16ull * 1024 * 1024 * 1024;
        constexpr uint64_t kFree  =  8ull * 1024 * 1024 * 1024;
        std::memset(data, 0, 80);
        data[0] = kSaveDeviceId;
        data[1] = 1;                                   // XCONTENTDEVICETYPE_HDD
        *GuestPtr<be64>(ctx.r4.u32 + 8)  = kTotal;
        *GuestPtr<be64>(ctx.r4.u32 + 16) = kFree;
        auto* name = GuestPtr<be16>(ctx.r4.u32 + 24);  // 28 wide characters
        const char* friendly = "Hard Drive";
        for (int i = 0; friendly[i] && i < 27; i++) name[i] = uint16_t(friendly[i]);
    }
    ctx.r3.u64 = X_ERROR_SUCCESS;
}

uint32_t kernel::MountContentPackage(uint32_t rootName, uint32_t contentData, uint32_t flags,
                                     uint32_t dispositionOut, uint32_t licenseOut, uint32_t overlapped)
{
    const std::string drive = GuestString(rootName, 32);
    const std::string file  = SafeName(GuestString(contentData + kContentFileName, kContentFileMax));
    if (drive.empty() || file.empty() || !contentData)
    {
        CompleteOverlapped(overlapped, X_ERROR_INVALID_PARAMETER);
        return X_ERROR_INVALID_PARAMETER;
    }

    const uint32_t type = *GuestPtr<be32>(contentData + kContentType);
    const uint32_t device = *GuestPtr<be32>(contentData + kContentDeviceId);
    const fs::path package = SaveRoot() / file;
    std::error_code ec;
    const uint32_t asked = flags & 0xF;
    if ((asked == kOpenExisting || asked == kOpenAlways) && file.rfind("mpdata_", 0) == 0 &&
        !fs::is_directory(package, ec))
        kernel::SeedOfflineStats(package, file);
    const bool existed = fs::is_directory(package, ec);

    // "Create always" and "truncate" both mean the package the title gets is a
    // new empty one. Keeping the old contents instead is not a smaller version
    // of that: the title saves by creating its file with CREATE_NEW, so a
    // leftover file from the last save collides and the save fails.
    const uint32_t disposition = flags & 0xF;
    const bool clear = disposition == kCreateAlways || disposition == kTruncate;

    uint32_t result = X_ERROR_SUCCESS;
    switch (disposition)
    {
    case kCreateNew:    if (existed) result = X_ERROR_ALREADY_EXISTS; break;
    case kOpenExisting:
    case kTruncate:     if (!existed) result = X_ERROR_PATH_NOT_FOUND; break;
    case kCreateAlways:
    case kOpenAlways:
    default:            break;
    }
    if (!result && clear && existed) fs::remove_all(package, ec);
    if (!result && !fs::create_directories(package, ec) && !fs::is_directory(package, ec))
        result = X_ERROR_PATH_NOT_FOUND;

    if (!result)
    {
        MountDevice(drive, package);
        if (!clear || disposition == kCreateAlways || disposition == kCreateNew || disposition == kOpenAlways)
        {
            const fs::path metaDir = SaveRoot() / ".meta";
            fs::create_directories(metaDir, ec);
            uint8_t meta[0x134]{};
            std::memcpy(meta, GuestPtr<uint8_t>(contentData), sizeof(meta));
            be32 normDev = kSaveDeviceId;
            std::memcpy(meta + kContentDeviceId, &normDev, sizeof(normDev));
            meta[kContentFileName + kContentFileMax - 1] = 0;
            std::ofstream(metaDir / file, std::ios::binary | std::ios::trunc)
                .write(reinterpret_cast<const char*>(meta), sizeof(meta));
        }
        LOGI("[diag] content: mounted %s: on %s (device %u, type %u, %s)", drive.c_str(),
             package.string().c_str(), device, type,
             !existed ? "new" : clear ? "emptied" : "existing");
    }
    else if (result == X_ERROR_PATH_NOT_FOUND && !existed)
        LOGK("content: there is no %s yet (%s: asked to open it)", package.string().c_str(), drive.c_str());
    else
    {
        LOGW("[diag] content: refused %s: on %s -- error %u", drive.c_str(),
             package.string().c_str(), result);
    }

    if (auto* d = GuestPtr<be32>(dispositionOut)) *d = existed ? 2u : 1u;
    if (auto* l = GuestPtr<be32>(licenseOut)) *l = 0;
    CompleteOverlapped(overlapped, result);
    return overlapped ? X_ERROR_IO_PENDING : result;
}

// Mount a package as a drive. The disposition in the low nibble of the flags
// says whether it may be created, and the caller is told which of the two
// happened so it knows whether there is a save in there to read.
PPC_FUNC(__imp__XamContentCreateEx)
{ BF3_TRACE_IMPORT("XamContentCreateEx");
    ctx.r3.u64 = kernel::MountContentPackage(
        ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, kernel::StackArgument(ctx, 8));
}

PPC_FUNC(__imp__XamContentClose)
{ BF3_TRACE_IMPORT("XamContentClose");
    const std::string drive = GuestString(ctx.r3.u32, 32);
    const uint32_t overlapped = ctx.r4.u32;
    if (!drive.empty()) UnmountDevice(drive);
    CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
    ctx.r3.u64 = overlapped ? X_ERROR_IO_PENDING : X_ERROR_SUCCESS;
}

PPC_FUNC(__imp__XamContentDelete)
{ BF3_TRACE_IMPORT("XamContentDelete");
    const uint32_t contentData = ctx.r4.u32;
    const uint32_t overlapped = ctx.r5.u32;
    const std::string file = SafeName(GuestString(contentData + kContentFileName, kContentFileMax));
    uint32_t result = X_ERROR_FILE_NOT_FOUND;
    if (!file.empty())
    {
        std::error_code ec;
        const fs::path package = SaveRoot() / file;
        if (fs::is_directory(package, ec))
        {
            fs::remove_all(package, ec);
            result = ec ? X_ERROR_PATH_NOT_FOUND : X_ERROR_SUCCESS;
            std::error_code mec;
            fs::remove(SaveRoot() / ".meta" / file, mec);
            if (!result) { LOGI("[diag] content: deleted %s", package.string().c_str()); }
        }
    }
    CompleteOverlapped(overlapped, result);
    ctx.r3.u64 = overlapped ? X_ERROR_IO_PENDING : result;
}
