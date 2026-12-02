#pragma once

#include <cstdint>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t width;
    uint32_t height;
    bool running;
    uint64_t frame_count;
} BF3RuntimeStatus;

/// Initializes the 4 GiB guest memory space and Xbox 360 runtime.
bool bf3_runtime_init(const char* xex_path, const char* game_dir);

/// Starts the guest execution on a dedicated 16 MB stack thread.
void bf3_runtime_start(void);

/// Signals the guest runtime to stop and waits for cleanup.
void bf3_runtime_shutdown(void);

/// Returns current runtime status for the Metal presenter.
BF3RuntimeStatus bf3_runtime_get_status(void);

/// Returns a pointer to the 1280x720 BGRA8 host framebuffer (or nullptr if not ready).
const uint8_t* bf3_gpu_get_framebuffer(uint32_t* out_width, uint32_t* out_height);

#ifdef __cplusplus
}
#endif
