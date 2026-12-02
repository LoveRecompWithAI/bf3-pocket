#pragma once

#include <cstdint>
#include <cstddef>

namespace xenon {

/// Returns the base pointer of the 4 GiB guest address space.
uint8_t* guest_base();

/// Commits (makes RW) a range in guest memory.
bool guest_commit(uint32_t guest_addr, size_t size);

/// Allocates virtual memory from the guest heap (0x10000000..0x60000000).
uint32_t guest_alloc(size_t size, size_t alignment = 4096);

/// Frees virtual memory (no-op for bump allocator, returns true).
bool guest_free(uint32_t guest_addr);

/// Translates a guest 32-bit address to a host pointer.
inline void* guest_to_host(uint32_t guest_addr) {
    return guest_base() + guest_addr;
}

/// Writes a big-endian 32-bit value to guest memory.
inline void guest_write_be32(uint32_t guest_addr, uint32_t val) {
    uint8_t* p = guest_base() + guest_addr;
    p[0] = (val >> 24) & 0xFF;
    p[1] = (val >> 16) & 0xFF;
    p[2] = (val >> 8) & 0xFF;
    p[3] = val & 0xFF;
}

/// Reads a big-endian 32-bit value from guest memory.
inline uint32_t guest_read_be32(uint32_t guest_addr) {
    const uint8_t* p = guest_base() + guest_addr;
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

/// Returns the game root directory path on the host.
const char* game_dir();

} // namespace xenon
