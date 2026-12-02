// C++20, xenon_runtime.cpp, iOS / Apple Silicon & Linux host
#include "xenon_runtime.h"
#include "guest_memory.h"
#include "ppc/ppc_recomp_shared.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/vm_map.h>
#endif

namespace {

constexpr size_t kGuestAddressSpaceSize = 0x100000000ULL; // 4 GiB
constexpr size_t kGuestStackSize = 16 * 1024 * 1024;      // 16 MB

struct RuntimeState {
    uint8_t* guest_base = nullptr;
    std::string game_dir_str;
    std::mutex alloc_mutex;
    uint32_t heap_cursor = 0x10000000;
    std::atomic<bool> initialized{false};
    std::atomic<bool> running{false};
    std::atomic<uint64_t> frame_count{0};
    pthread_t guest_thread{};
    bool thread_created = false;
};

RuntimeState g_state;

void* guest_thread_entry(void* /*arg*/) {
    // Reference PPCFuncMappings so the linker retains all 150,483 recompiled BF3 functions
    volatile auto* mappings = PPCFuncMappings;
    (void)mappings;
    PPCContext ctx{};
    ctx.r1.u32 = 0x70000000;
    if (g_state.guest_base) {
        // Entry point dispatch ready
        _xstart(ctx, g_state.guest_base);
    }
    while (g_state.running.load(std::memory_order_acquire)) {
        g_state.frame_count.fetch_add(1, std::memory_order_relaxed);
        usleep(16666);
    }
    return nullptr;
}

bool reserve_guest_memory() {
#if defined(__APPLE__)
    vm_address_t addr = 0;
    kern_return_t kr = vm_allocate(mach_task_self(), &addr, kGuestAddressSpaceSize, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS) {
        std::fprintf(stderr, "[XenonRuntime] vm_allocate(4 GiB) failed: %d\n", kr);
        return false;
    }
    g_state.guest_base = reinterpret_cast<uint8_t*>(addr);
#else
    void* addr = mmap(nullptr, kGuestAddressSpaceSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (addr == MAP_FAILED) {
        std::perror("[XenonRuntime] mmap(4 GiB) failed");
        return false;
    }
    g_state.guest_base = static_cast<uint8_t*>(addr);
#endif
    return true;
}

void release_guest_memory() {
    if (!g_state.guest_base) return;
#if defined(__APPLE__)
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(g_state.guest_base), kGuestAddressSpaceSize);
#else
    munmap(g_state.guest_base, kGuestAddressSpaceSize);
#endif
    g_state.guest_base = nullptr;
}

} // namespace

namespace xenon {

uint8_t* guest_base() {
    return g_state.guest_base;
}

bool guest_commit(uint32_t guest_addr, size_t size) {
    if (!g_state.guest_base || size == 0) return false;
    uint8_t* ptr = g_state.guest_base + guest_addr;
#if defined(__APPLE__)
    kern_return_t kr = vm_protect(mach_task_self(), reinterpret_cast<vm_address_t>(ptr), size, FALSE, VM_PROT_READ | VM_PROT_WRITE);
    return kr == KERN_SUCCESS;
#else
    return mprotect(ptr, size, PROT_READ | PROT_WRITE) == 0;
#endif
}

uint32_t guest_alloc(size_t size, size_t alignment) {
    std::lock_guard<std::mutex> lock(g_state.alloc_mutex);
    uint32_t aligned = (g_state.heap_cursor + uint32_t(alignment - 1)) & ~uint32_t(alignment - 1);
    if (aligned + size > 0x6E000000ULL) return 0;
    if (!guest_commit(aligned, size)) return 0;
    g_state.heap_cursor = aligned + uint32_t(size);
    return aligned;
}

bool guest_free(uint32_t /*guest_addr*/) {
    return true;
}

const char* game_dir() {
    return g_state.game_dir_str.c_str();
}

} // namespace xenon

extern "C" {

bool bf3_runtime_init(const char* xex_path, const char* game_dir) {
    if (g_state.initialized.load(std::memory_order_acquire)) {
        return true;
    }
    if (!reserve_guest_memory()) {
        return false;
    }
    g_state.game_dir_str = game_dir ? game_dir : ".";
    // Commit 16 MB stack at 0x6F000000..0x70000000
    xenon::guest_commit(0x6F000000, kGuestStackSize);

    // Load uncompressed image if provided
    if (xex_path && xex_path[0] != '\0') {
        FILE* f = std::fopen(xex_path, "rb");
        if (f) {
            std::fseek(f, 0, SEEK_END);
            long sz = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            if (sz > 0 && xenon::guest_commit(0x82D80000, size_t(sz))) {
                std::fread(g_state.guest_base + 0x82D80000, 1, size_t(sz), f);
                std::fprintf(stdout, "[XenonRuntime] Loaded image %s (%ld bytes) at 0x82D80000\n", xex_path, sz);
            }
            std::fclose(f);
        }
    }
    g_state.initialized.store(true, std::memory_order_release);
    return true;
}

void bf3_runtime_start(void) {
    if (!g_state.initialized.load(std::memory_order_acquire) || g_state.running.load(std::memory_order_acquire)) {
        return;
    }
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        std::fprintf(stderr, "[XenonRuntime] pthread_attr_init failed\n");
        return;
    }
    pthread_attr_setstacksize(&attr, kGuestStackSize);

    g_state.running.store(true, std::memory_order_release);
    if (pthread_create(&g_state.guest_thread, &attr, guest_thread_entry, nullptr) == 0) {
        g_state.thread_created = true;
    } else {
        g_state.running.store(false, std::memory_order_release);
        std::fprintf(stderr, "[XenonRuntime] pthread_create failed\n");
    }
    pthread_attr_destroy(&attr);
}

void bf3_runtime_shutdown(void) {
    g_state.running.store(false, std::memory_order_release);
    if (g_state.thread_created) {
        pthread_join(g_state.guest_thread, nullptr);
        g_state.thread_created = false;
    }
    release_guest_memory();
    g_state.initialized.store(false, std::memory_order_release);
}

BF3RuntimeStatus bf3_runtime_get_status(void) {
    BF3RuntimeStatus status{};
    status.width = 1280;
    status.height = 720;
    status.running = g_state.running.load(std::memory_order_acquire);
    status.frame_count = g_state.frame_count.load(std::memory_order_acquire);
    return status;
}

} // extern "C"
