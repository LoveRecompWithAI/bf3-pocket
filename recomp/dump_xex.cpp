#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include "memory_mapped_file.h"
#include "image.h"
#include "xex.h"

static uint32_t read_be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
static uint32_t read_le32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
static uint16_t read_le16(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

static void find_pattern(const uint8_t* data, size_t size, uint32_t base, const char* name, const std::vector<uint32_t>& pat) {
    for (size_t i = 0; i + pat.size() * 4 <= size; i += 4) {
        bool ok = true;
        for (size_t j = 0; j < pat.size(); ++j) {
            if (read_be32(data + i + j * 4) != pat[j]) { ok = false; break; }
        }
        if (ok) {
            printf("  %s = 0x%08X\n", name, base + uint32_t(i));
            return;
        }
    }
    printf("  %s = 0x0\n", name);
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: dump_xex <in.xex> <out.img>\n");
        return 1;
    }
    MemoryMappedFile f;
    if (!f.open(argv[1])) {
        fprintf(stderr, "Failed to open %s\n", argv[1]);
        return 1;
    }
    auto img = Image::ParseImage(f.data(), f.size());
    if (!img.data) {
        fprintf(stderr, "ParseImage failed for %s\n", argv[1]);
        return 1;
    }
    printf("=== %s ===\n", argv[1]);
    printf("Base: 0x%08zX, Size: 0x%X, Entry: 0x%08zX\n", img.base, img.size, img.entry_point);
    for (const auto& sec : img.sections) {
        printf("  Section %-10s base=0x%08zX size=0x%08X flags=0x%X\n",
               sec.name.c_str(), sec.base, sec.size, sec.flags);
    }

    const uint8_t* raw = img.data.get();
    // Check XEX security info export table
    const auto* xexHdr = reinterpret_cast<const Xex2Header*>(f.data());
    const auto* secInfo = reinterpret_cast<const Xex2SecurityInfo*>(f.data() + xexHdr->securityOffset.get());
    uint32_t expTableVa = secInfo->exportTable.get();
    printf("  XEX exportTable VA = 0x%08X\n", expTableVa);
    if (expTableVa >= img.base && expTableVa + 0x30 <= img.base + img.size) {
        const uint8_t* et = raw + (expTableVa - img.base);
        uint32_t mod0 = read_be32(et + 0);
        uint32_t mod1 = read_be32(et + 4);
        uint32_t mod2 = read_be32(et + 8);
        uint32_t imagebaseaddr = read_be32(et + 0x18);
        uint32_t count = read_be32(et + 0x1C);
        uint32_t baseOrd = read_be32(et + 0x20);
        printf("  XEX Export Table: magic=(%08X,%08X,%08X) imgBaseShift=0x%08X count=%u baseOrd=%u\n",
               mod0, mod1, mod2, imagebaseaddr, count, baseOrd);
        for (uint32_t i = 0; i < count && i < 64; ++i) {
            uint32_t off = read_be32(et + 0x24 + i * 4);
            uint32_t va = off ? (off + (imagebaseaddr << 16)) : 0;
            printf("    Ordinal %u -> off=0x%08X va=0x%08X\n", baseOrd + i, off, va);
        }
    }

    // Check XEX optional header EXPORTS_BY_NAME (0x00E10402) or PE Export Directory
    if (raw[0] == 'M' && raw[1] == 'Z') {
        uint32_t lfanew = read_le32(raw + 0x3C);
        if (lfanew + 0x90 < img.size && memcmp(raw + lfanew, "PE\0\0", 4) == 0) {
            uint16_t optSz = read_le16(raw + lfanew + 20);
            uint16_t magic = read_le16(raw + lfanew + 24);
            uint32_t ddOff = (magic == 0x20B) ? (lfanew + 24 + 112) : (lfanew + 24 + 96);
            uint32_t expRva = read_le32(raw + ddOff);
            uint32_t expSz  = read_le32(raw + ddOff + 4);
            printf("  PE magic=0x%X optSz=0x%X Export RVA=0x%08X Size=0x%08X\n", magic, optSz, expRva, expSz);
            if (expRva > 0 && expRva + 40 <= img.size) {
                const uint8_t* ed = raw + expRva;
                uint32_t ordBase   = read_le32(ed + 16);
                uint32_t numFuncs  = read_le32(ed + 20);
                uint32_t numNames  = read_le32(ed + 24);
                uint32_t addrFuncs = read_le32(ed + 28);
                uint32_t addrNames = read_le32(ed + 32);
                uint32_t addrOrds  = read_le32(ed + 36);
                printf("  PE Exports: funcs=%u names=%u ordBase=%u\n", numFuncs, numNames, ordBase);
                if (numNames < 4096 && numFuncs < 4096 && addrNames + numNames * 4 <= img.size && addrOrds + numNames * 2 <= img.size && addrFuncs + numFuncs * 4 <= img.size) {
                    for (uint32_t i = 0; i < numNames && i < 64; ++i) {
                        uint32_t nameRva = read_le32(raw + addrNames + i * 4);
                        uint16_t ordIdx  = read_le16(raw + addrOrds + i * 2);
                        uint32_t fnRva   = (ordIdx < numFuncs) ? read_le32(raw + addrFuncs + ordIdx * 4) : 0;
                        const char* nm = (nameRva < img.size) ? (const char*)(raw + nameRva) : "?";
                        printf("    [%u] ord=%u %s -> 0x%08zX\n", i, ordBase + ordIdx, nm, img.base + fnRva);
                    }
                }
            }
        }
    }

    find_pattern(raw, img.size, img.base, "savegprlr_14_address", {0xF9C1FF68, 0xF9E1FF70});
    find_pattern(raw, img.size, img.base, "restgprlr_14_address", {0xE9C1FF68, 0xE9E1FF70});
    find_pattern(raw, img.size, img.base, "savefpr_14_address_r1", {0xD9C1FF70, 0xD9E1FF78});
    find_pattern(raw, img.size, img.base, "savefpr_14_address_r12", {0xD9CCFF70, 0xD9ECFF78});
    find_pattern(raw, img.size, img.base, "restfpr_14_address_r1", {0xC9C1FF70, 0xC9E1FF78});
    find_pattern(raw, img.size, img.base, "restfpr_14_address_r12", {0xC9CCFF70, 0xC9ECFF78});
    find_pattern(raw, img.size, img.base, "savevmx_14_address", {0x3960FEE0, 0x7DCB61CE});
    find_pattern(raw, img.size, img.base, "restvmx_14_address", {0x3960FEE0, 0x7DCB60CE});
    find_pattern(raw, img.size, img.base, "savevmx_64_address", {0x3960FC00, 0x100B61CB});
    find_pattern(raw, img.size, img.base, "restvmx_64_address", {0x3960FC00, 0x100B60CB});

    FILE* out = fopen(argv[2], "wb");
    if (!out) { perror("fopen out"); return 1; }
    fwrite(raw, 1, img.size, out);
    fclose(out);
    return 0;
}
