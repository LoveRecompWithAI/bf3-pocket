#pragma once
#include <cstdint>
#include <cstddef>

// Battlefield 3 Guest Address Space Layout (4 GiB reservation):
//   0x10000000 .. 0x7EC00000   low virtual heap           (1772 MB, spillover)
//   0x7FC80000 .. 0x7FD00000   Xenos GPU register window
//   0x7FEA0000 .. 0x7FEB0000   XMA register window
//   0x82D80000 .. 0x84260000   BF.Main.xex image          (20.9 MB)
//   0x84260000 .. 0x862AD488   BF.Main function table     (32.3 MB)
//   0x89000000 .. 0x89100000   Engine.BuildInfo.xex image (1.0 MB)
//   0x89100000 .. 0x8911FBDC   Engine.BuildInfo func tbl  (0.12 MB)
//   0x89200000 .. 0xA0000000   high virtual heap          (366 MB, primary)
//   0xA0000000 .. 0xC0000000   physical RAM               (512 MB)
//   0xC0000000 .. 0xE0000000   physical RAM 2nd aperture  (512 MB, aliased)
namespace guest
{
    inline constexpr uint32_t kLowHeapBase   = 0x10000000u;
    inline constexpr uint32_t kLowHeapEnd    = 0x7EC00000u;
    inline constexpr uint32_t kHeapBase      = 0x89200000u;
    inline constexpr uint32_t kHeapEnd       = 0xA0000000u;
    inline constexpr uint32_t kPhysicalBase  = 0xA0000000u;
    inline constexpr uint32_t kPhysicalEnd   = 0xC0000000u;
    inline constexpr uint32_t kApertureBase  = 0xC0000000u;

    uint8_t* Initialise();
    uint8_t* Base();
    const char* LastError();

    bool Commit(uint32_t address, uint32_t size);
    bool CommitOnTouch(const void* hostAddress);

    inline void* Translate(uint32_t address) { return Base() + address; }
}
