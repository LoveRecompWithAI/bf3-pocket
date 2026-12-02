// C++20, xbox_kernel.cpp, Xbox 360 kernel/Xam/Vd implementations for BF3
#include "ppc/ppc_recomp_shared.h"
#include "guest_memory.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace {

std::mutex g_tls_mutex;
uint32_t g_next_tls_index = 1;
thread_local std::unordered_map<uint32_t, uint64_t> g_tls_values;

std::mutex g_handle_mutex;
uint32_t g_next_handle = 0x1000;
std::unordered_map<uint32_t, int> g_file_handles;

std::string resolve_guest_path(const char* guest_path) {
    if (!guest_path) return {};
    std::string p(guest_path);
    // Strip Xbox 360 prefixes like "game:\", "D:\", "\Device\..."
    auto pos = p.find(':');
    if (pos != std::string::npos) {
        p = p.substr(pos + 1);
    }
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    while (!p.empty() && p.front() == '/') {
        p.erase(p.begin());
    }
    std::string root = xenon::game_dir() ? xenon::game_dir() : ".";
    if (!root.empty() && root.back() != '/') root += '/';
    return root + p;
}

} // namespace

// Override key Xbox 360 kernel / Xam / Vd functions

// --- Memory ---
void __imp__NtAllocateVirtualMemory(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t base_addr_ptr = ctx.r3.u32;
    uint32_t size_ptr = ctx.r5.u32;
    uint32_t req_size = size_ptr ? xenon::guest_read_be32(size_ptr) : 0;
    uint32_t req_addr = base_addr_ptr ? xenon::guest_read_be32(base_addr_ptr) : 0;

    if (req_size == 0) {
        ctx.r3.u64 = 0xC000000D; // STATUS_INVALID_PARAMETER
        return;
    }

    uint32_t alloc_addr = req_addr;
    if (alloc_addr == 0) {
        alloc_addr = xenon::guest_alloc(req_size, 65536);
    } else {
        if (!xenon::guest_commit(alloc_addr, req_size)) {
            ctx.r3.u64 = 0xC0000017; // STATUS_NO_MEMORY
            return;
        }
    }

    if (alloc_addr == 0) {
        ctx.r3.u64 = 0xC0000017;
        return;
    }
    if (base_addr_ptr) xenon::guest_write_be32(base_addr_ptr, alloc_addr);
    if (size_ptr) xenon::guest_write_be32(size_ptr, req_size);
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

void __imp__NtFreeVirtualMemory(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void __imp__XamAlloc(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t size = ctx.r4.u32;
    uint32_t out_ptr = ctx.r5.u32;
    uint32_t addr = xenon::guest_alloc(size ? size : 4096, 4096);
    if (out_ptr) xenon::guest_write_be32(out_ptr, addr);
    ctx.r3.u64 = addr ? 0 : 0x8007000E;
}

void __imp__XamFree(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void __imp__MmAllocatePhysicalMemoryEx(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t size = ctx.r4.u32;
    uint32_t addr = xenon::guest_alloc(size ? size : 4096, 4096);
    ctx.r3.u64 = addr;
}

void __imp__MmFreePhysicalMemory(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void __imp__MmGetPhysicalAddress(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = ctx.r3.u32 & 0x1FFFFFFF;
}

// --- TLS ---
void __imp__KeTlsAlloc(PPCContext& ctx, uint8_t* /*base*/) {
    std::lock_guard<std::mutex> lock(g_tls_mutex);
    ctx.r3.u64 = g_next_tls_index++;
}

void __imp__KeTlsFree(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 1;
}

void __imp__KeTlsGetValue(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t idx = ctx.r3.u32;
    auto it = g_tls_values.find(idx);
    ctx.r3.u64 = (it != g_tls_values.end()) ? it->second : 0;
}

void __imp__KeTlsSetValue(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t idx = ctx.r3.u32;
    g_tls_values[idx] = ctx.r4.u64;
    ctx.r3.u64 = 1;
}

// --- Time & System ---
void __imp__KeQueryPerformanceFrequency(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 50000000ULL; // 50 MHz Xbox 360 timebase
}

void __imp__KeQuerySystemTime(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t out_ptr = ctx.r3.u32;
    auto now = std::chrono::system_clock::now().time_since_epoch();
    uint64_t ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() / 100 + 116444736000000000ULL;
    if (out_ptr) {
        xenon::guest_write_be32(out_ptr, uint32_t(ticks >> 32));
        xenon::guest_write_be32(out_ptr + 4, uint32_t(ticks & 0xFFFFFFFF));
    }
    ctx.r3.u64 = 0;
}

void __imp__KeDelayExecutionThread(PPCContext& ctx, uint8_t* /*base*/) {
    usleep(1000);
    ctx.r3.u64 = 0;
}

void __imp__KeGetCurrentProcessType(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 1; // PROC_TYPE_USER
}

// --- File I/O ---
void __imp__NtCreateFile(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t handle_ptr = ctx.r3.u32;
    uint32_t obj_attr_ptr = ctx.r5.u32;
    std::string host_path;
    if (obj_attr_ptr) {
        uint32_t name_str_ptr = xenon::guest_read_be32(obj_attr_ptr + 4);
        if (name_str_ptr) {
            uint32_t buf_ptr = xenon::guest_read_be32(name_str_ptr + 4);
            if (buf_ptr) {
                host_path = resolve_guest_path(static_cast<const char*>(xenon::guest_to_host(buf_ptr)));
            }
        }
    }
    int fd = host_path.empty() ? -1 : open(host_path.c_str(), O_RDONLY);
    if (fd < 0) {
        ctx.r3.u64 = 0xC0000034; // STATUS_OBJECT_NAME_NOT_FOUND
        return;
    }
    std::lock_guard<std::mutex> lock(g_handle_mutex);
    uint32_t h = g_next_handle++;
    g_file_handles[h] = fd;
    if (handle_ptr) xenon::guest_write_be32(handle_ptr, h);
    ctx.r3.u64 = 0;
}

void __imp__NtOpenFile(PPCContext& ctx, uint8_t* base) {
    __imp__NtCreateFile(ctx, base);
}

void __imp__NtReadFile(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t handle = ctx.r3.u32;
    uint32_t io_status_ptr = ctx.r7.u32;
    uint32_t buf_ptr = ctx.r8.u32;
    uint32_t length = ctx.r9.u32;

    int fd = -1;
    {
        std::lock_guard<std::mutex> lock(g_handle_mutex);
        auto it = g_file_handles.find(handle);
        if (it != g_file_handles.end()) fd = it->second;
    }
    if (fd < 0 || !buf_ptr) {
        ctx.r3.u64 = 0xC0000008; // STATUS_INVALID_HANDLE
        return;
    }
    ssize_t n = read(fd, xenon::guest_to_host(buf_ptr), length);
    if (n < 0) {
        ctx.r3.u64 = 0xC0000001;
        return;
    }
    if (io_status_ptr) {
        xenon::guest_write_be32(io_status_ptr, 0);
        xenon::guest_write_be32(io_status_ptr + 4, uint32_t(n));
    }
    ctx.r3.u64 = 0;
}

void __imp__NtClose(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t handle = ctx.r3.u32;
    std::lock_guard<std::mutex> lock(g_handle_mutex);
    auto it = g_file_handles.find(handle);
    if (it != g_file_handles.end()) {
        close(it->second);
        g_file_handles.erase(it);
    }
    ctx.r3.u64 = 0;
}

// --- Video / Display ---
void __imp__VdQueryVideoMode(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t mode_ptr = ctx.r3.u32;
    if (mode_ptr) {
        xenon::guest_write_be32(mode_ptr + 0, 1280); // DisplayWidth
        xenon::guest_write_be32(mode_ptr + 4, 720);  // DisplayHeight
        xenon::guest_write_be32(mode_ptr + 8, 0);    // IsInterlaced
        xenon::guest_write_be32(mode_ptr + 12, 1);   // IsWidescreen
        xenon::guest_write_be32(mode_ptr + 16, 1);   // IsHiDef
    }
    ctx.r3.u64 = 0;
}

void __imp__VdGetCurrentDisplayInformation(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

// --- Threads & Sync ---
struct GuestThreadArgs {
    uint32_t entry_addr;
    uint32_t param;
};

static void* guest_child_thread(void* raw) {
    auto* args = static_cast<GuestThreadArgs*>(raw);
    uint32_t entry = args->entry_addr;
    uint32_t param = args->param;
    delete args;

    PPCContext ctx{};
    uint32_t stack_top = xenon::guest_alloc(1024 * 1024, 4096) + 1024 * 1024;
    ctx.r1.u32 = stack_top;
    ctx.r3.u64 = param;

    for (auto* m = PPCFuncMappings; m->guest != 0; ++m) {
        if (m->guest == entry && m->host) {
            m->host(ctx, xenon::guest_base());
            break;
        }
    }
    return nullptr;
}

void __imp__ExCreateThread(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t handle_ptr = ctx.r3.u32;
    uint32_t start_addr = ctx.r6.u32;
    uint32_t start_param = ctx.r7.u32;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);

    auto* args = new GuestThreadArgs{start_addr, start_param};
    pthread_t th{};
    if (pthread_create(&th, &attr, guest_child_thread, args) == 0) {
        pthread_detach(th);
        if (handle_ptr) xenon::guest_write_be32(handle_ptr, 0x2000);
        ctx.r3.u64 = 0;
    } else {
        delete args;
        ctx.r3.u64 = 0xC0000001;
    }
    pthread_attr_destroy(&attr);
}

void __imp__NtCreateEvent(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t handle_ptr = ctx.r3.u32;
    if (handle_ptr) xenon::guest_write_be32(handle_ptr, 0x3000);
    ctx.r3.u64 = 0;
}

void __imp__NtSetEvent(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void __imp__NtClearEvent(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}

void __imp__NtWaitForSingleObjectEx(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0; // WAIT_OBJECT_0
}

void __imp__NtCreateSemaphore(PPCContext& ctx, uint8_t* /*base*/) {
    uint32_t handle_ptr = ctx.r3.u32;
    if (handle_ptr) xenon::guest_write_be32(handle_ptr, 0x4000);
    ctx.r3.u64 = 0;
}

void __imp__NtReleaseSemaphore(PPCContext& ctx, uint8_t* /*base*/) {
    ctx.r3.u64 = 0;
}
