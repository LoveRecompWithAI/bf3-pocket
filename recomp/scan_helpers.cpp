#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include "memory_mapped_file.h"
#include "image.h"

static uint32_t read_be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

static void find_pattern(const uint8_t* data, size_t size, uint32_t base, const char* name, const std::vector<uint32_t>& pat) {
    for (size_t i = 0; i + pat.size() * 4 <= size; i += 4) {
        bool ok = true;
        for (size_t j = 0; j < pat.size(); ++j) {
            if (read_be32(data + i + j * 4) != pat[j]) { ok = false; break; }
        }
        if (ok) {
            printf("%s = 0x%08X\n", name, base + uint32_t(i));
            return;
        }
    }
    printf("%s = NOT_FOUND\n", name);
}

int main(int argc, char** argv) {
    if (argc < 2) return 1;
    MemoryMappedFile f;
    if (!f.open(argv[1])) { fprintf(stderr, "Failed to open %s\n", argv[1]); return 1; }
    auto img = Image::ParseImage(f.data(), f.size());
    const uint8_t* data = img.data.get();
    size_t size = img.size;
    uint32_t base = img.base;
    printf("Base: 0x%08X, Size: 0x%zX\n", base, size);

    // __savegprlr_14: std r14, -0x98(r1); std r15, -0x90(r1)
    find_pattern(data, size, base, "savegprlr_14_address", {0xF9C1FF68, 0xF9E1FF70});
    // __restgprlr_14: ld r14, -0x98(r1); ld r15, -0x90(r1)
    find_pattern(data, size, base, "restgprlr_14_address", {0xE9C1FF68, 0xE9E1FF70});
    // __savefpr_14: stfd f14, -0x90(r1) or (r12)
    find_pattern(data, size, base, "savefpr_14_address_r1", {0xD9C1FF70, 0xD9E1FF78});
    find_pattern(data, size, base, "savefpr_14_address_r12", {0xD9CCFF70, 0xD9ECFF78});
    // __restfpr_14: lfd f14, -0x90(r1) or (r12)
    find_pattern(data, size, base, "restfpr_14_address_r1", {0xC9C1FF70, 0xC9E1FF78});
    find_pattern(data, size, base, "restfpr_14_address_r12", {0xC9CCFF70, 0xC9ECFF78});
    // __savevmx_14: li r11, -0x120; stvx v14, r11, r12
    find_pattern(data, size, base, "savevmx_14_address", {0x3960FEE0, 0x7DCB61CE});
    // __restvmx_14: li r11, -0x120; lvx v14, r11, r12
    find_pattern(data, size, base, "restvmx_14_address", {0x3960FEE0, 0x7DCB60CE});
    // __savevmx_64: li r11, -0x400; stvx128 v64, r11, r12
    find_pattern(data, size, base, "savevmx_64_address", {0x3960FC00, 0x100B61CB});
    // __restvmx_64: li r11, -0x400; lvx128 v64, r11, r12
    find_pattern(data, size, base, "restvmx_64_address", {0x3960FC00, 0x100B60CB});
    return 0;
}
