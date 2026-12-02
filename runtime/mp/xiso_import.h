// C++20, runtime/mp/xiso_import.h, Linux x86_64 & iOS ARM64
// Direct random-access Xbox 360 XISO/GDF (XGD1/2/3/extracted) inspector and resumable extractor.
// Reads directly from the user's .iso file (via security-scoped URL on iOS) without ever copying
// the full 8.7 GB ISO into app storage.
#pragma once

#include "mp_api.h"
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    BF3_XISO_OK                   = 0,
    BF3_XISO_ERR_OPEN             = -1,
    BF3_XISO_ERR_NOT_XISO         = -2,
    BF3_XISO_ERR_WRONG_TITLE      = -3,
    BF3_XISO_ERR_WRONG_REGION     = -4,
    BF3_XISO_ERR_CORRUPT          = -5,
    BF3_XISO_ERR_UNKNOWN_DISC     = -6,
};

typedef struct {
    int      status;              // BF3_XISO_OK (0) or negative error code
    int      discNumber;          // 1 (Multiplayer/Co-Op) or 2 (Campaign/Base), 0 if unknown
    uint32_t titleId;             // Expected 0x45410950 (Battlefield 3)
    uint32_t mediaId;
    uint32_t regionMask;          // XEX2 security region mask
    int      isEuropean;          // 1 if EU multi-language version verified
    uint64_t totalExtractBytes;   // Exact bytes needed to extract from this disc
    int      fileCount;           // Number of files that will be extracted
    char     error[256];          // Human-readable diagnostic
} bf3_xiso_info;

// Inspects an Xbox 360 .iso (or .7z containing one) in-place in < 10 ms (for .iso).
// Identifies Disc 1 vs Disc 2, TitleID, MediaID, European region, and completeness.
int bf3_xiso_inspect(const char* isoPath, bf3_xiso_info* out);

// Extracts only the required game files directly from `isoPath` into `dstRoot`.
// Resumable: already-complete files (matching exact size) are skipped; in-progress files
// write to `.part` and atomically rename on completion.
// expectedDisc: 1 (extracts MP data into mpRoot) or 2 (extracts Campaign/Base into gameRoot).
// Returns 1 on success, 0 on cancel or error.
int bf3_xiso_extract(const char* isoPath, int expectedDisc, const char* dstRoot,
                     bf3_mp_progress_fn progress, void* user, volatile int* cancel,
                     char* error, int errorCap);

// Removes extracted game and MP files while keeping saves/logs intact. Returns 1 on success.
int bf3_xiso_delete_extracted(const char* gameRoot, const char* mpRoot);

#ifdef __cplusplus
}
#endif
