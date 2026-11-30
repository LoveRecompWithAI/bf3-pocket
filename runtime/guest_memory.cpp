#include "guest_memory.h"
#include "title.h"
#include "log.h"
#include <ppc_config.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#elif defined(__APPLE__)
#  include <sys/mman.h>
#  include <unistd.h>
#  include <mach/mach.h>
#  include <mach/vm_map.h>
#else
#  include <sys/mman.h>
#  include <unistd.h>
#  include <sys/syscall.h>
#endif

namespace
{
    uint8_t* g_base = nullptr;
    constexpr uint64_t kSpace = 0x100000000ull;
    std::string g_lastError;
}

uint8_t* guest::Base() { return g_base; }
const char* guest::LastError() { return g_lastError.c_str(); }

bool guest::Commit(uint32_t address, uint32_t size)
{
    (void)address; (void)size;
    return true;
}

bool guest::CommitOnTouch(const void* address)
{
    (void)address;
    return false;
}

namespace
{
#if defined(__APPLE__)
    bool ReserveSpace()
    {
        g_base = (uint8_t*)mmap(nullptr, kSpace, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (g_base == MAP_FAILED)
        {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "mmap(4 GiB) failed (errno=%d: %s). Sign IPA with extended-virtual-addressing entitlement.",
                          errno, std::strerror(errno));
            g_lastError = buf;
            g_base = nullptr;
        }
        return g_base != nullptr;
    }

    bool MapPhysicalAperture()
    {
        memory_object_size_t size = memory_object_size_t(guest::kPhysicalEnd - guest::kPhysicalBase);
        mach_port_t bank = MACH_PORT_NULL;
        kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, 0,
                                                     MAP_MEM_NAMED_CREATE | VM_PROT_READ | VM_PROT_WRITE,
                                                     &bank, MACH_PORT_NULL);
        if (kr != KERN_SUCCESS)
        {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "mach_make_memory_entry_64 failed (%d)", kr);
            g_lastError = buf;
            LOGE("%s", buf);
            return false;
        }
        bool ok = true;
        for (uint32_t window : { guest::kPhysicalBase, guest::kApertureBase })
        {
            vm_address_t at = vm_address_t(g_base + window);
            kr = vm_map(mach_task_self(), &at, vm_size_t(size), 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                        bank, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
                        VM_INHERIT_NONE);
            if (kr != KERN_SUCCESS || at != vm_address_t(g_base + window))
            {
                char buf[128];
                std::snprintf(buf, sizeof(buf), "vm_map at %08X failed (%d)", window, kr);
                g_lastError = buf;
                LOGE("%s", buf);
                ok = false;
                break;
            }
        }
        mach_port_deallocate(mach_task_self(), bank);
        return ok;
    }
#else
    bool ReserveSpace()
    {
        g_base = (uint8_t*)mmap(nullptr, kSpace, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (g_base == MAP_FAILED)
        {
            g_lastError = std::string("mmap(4 GiB) failed: ") + std::strerror(errno);
            g_base = nullptr;
        }
        return g_base != nullptr;
    }

    bool MapPhysicalAperture()
    {
        const size_t size = size_t(guest::kPhysicalEnd - guest::kPhysicalBase);
        const int fd = int(syscall(SYS_memfd_create, "bf3-physical", 0));
        if (fd < 0) { g_lastError = "memfd_create failed"; LOGE("memfd_create failed"); return false; }
        bool ok = ftruncate(fd, off_t(size)) == 0;
        for (uint32_t window : { guest::kPhysicalBase, guest::kApertureBase })
        {
            if (!ok) break;
            ok = mmap(g_base + window, size, PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_FIXED | MAP_NORESERVE, fd, 0) != MAP_FAILED;
        }
        close(fd);
        if (!ok) g_lastError = "mmap physical aperture failed";
        return ok;
    }
#endif
}

uint8_t* guest::Initialise()
{
    if (g_base) return g_base;
    if (!ReserveSpace())
    {
        LOGE("could not reserve %llu bytes of address space: %s",
             (unsigned long long)kSpace, g_lastError.c_str());
        return nullptr;
    }
    if (!MapPhysicalAperture())
    {
        LOGE("could not alias physical aperture at %08X: %s", kApertureBase, g_lastError.c_str());
        return nullptr;
    }
    // Guard page 0 (0x00000000..0x00010000) so null dereferences fault at the exact instruction.
    mprotect(g_base, 0x10000, PROT_NONE);

    LOGI("guest space at host %p", (void*)g_base);
    LOGI("  BF.Main    %08X..%08X  (%.1f MB)", BF3_MAIN_IMAGE_BASE, BF3_MAIN_IMAGE_BASE + BF3_MAIN_IMAGE_SIZE, BF3_MAIN_IMAGE_SIZE / 1048576.0);
    LOGI("  BF.Main fn %08X..%08X  (%.1f MB)", BF3_MAIN_FUNC_TABLE, BF3_MAIN_FUNC_TABLE + BF3_MAIN_CODE_SIZE * 2, (BF3_MAIN_CODE_SIZE * 2) / 1048576.0);
    LOGI("  BuildInfo  %08X..%08X  (%.1f MB)", BF3_BUILDINFO_BASE, BF3_BUILDINFO_BASE + BF3_BUILDINFO_SIZE, BF3_BUILDINFO_SIZE / 1048576.0);
    LOGI("  high heap  %08X..%08X  (%.1f MB)", kHeapBase, kHeapEnd, (kHeapEnd - kHeapBase) / 1048576.0);
    LOGI("  low heap   %08X..%08X  (%.1f MB)", kLowHeapBase, kLowHeapEnd, (kLowHeapEnd - kLowHeapBase) / 1048576.0);
    LOGI("  physical   %08X..%08X  (%.1f MB, aliased at %08X)", kPhysicalBase, kPhysicalEnd, (kPhysicalEnd - kPhysicalBase) / 1048576.0, kApertureBase);
    return g_base;
}
