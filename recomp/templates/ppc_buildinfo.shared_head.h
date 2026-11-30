#pragma once
#include "ppc_config.h"
#include <cstdint>
struct PPCContext;
extern "C" void MW2ReportBadIndirectCall(unsigned int guestAddress);
extern "C" void (*BF3LookupDynamic(unsigned int guestAddress))(PPCContext&, uint8_t*);
static inline void (*BF3LookupGuestFunc(uint8_t* base, uint32_t x))(PPCContext&, uint8_t*) {
    using Fn = void (*)(PPCContext&, uint8_t*);
    if (x - 0x82FC0000u < 0x01026A44u) [[likely]]
        return *(Fn*)(base + 0x84260000ull + uint64_t(x - 0x82FC0000u) * 2);
    if (x - 0x89010000u < 0x0000FDEEu)
        return *(Fn*)(base + 0x89100000ull + uint64_t(x - 0x89010000u) * 2);
    if (x - 0x82010000u < 0x0000C650u)
        return *(Fn*)(base + 0x82100000ull + uint64_t(x - 0x82010000u) * 2);
    return BF3LookupDynamic(x);
}
#define PPC_CALL_INDIRECT_FUNC(x) \
    do { \
        auto mw2_target = BF3LookupGuestFunc(base, (uint32_t)(x)); \
        if (mw2_target) [[likely]] mw2_target(ctx, base); \
        else MW2ReportBadIndirectCall((unsigned int)(x)); \
    } while (0)
#include "ppc_context.h"
extern "C" {
}
