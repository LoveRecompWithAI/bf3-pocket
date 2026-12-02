#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int bf3_ios_run(const char* gameRoot, const char* xexDir);
const char* bf3_last_status(void);
int bf3_ios_entry(int argc, char** argv);

void bf3_touch_set_button(uint16_t xinputMask, int down);
void bf3_touch_set_trigger(int triggerIndex, uint8_t value);
void bf3_touch_set_axis(int axisIndex, int16_t value);

float bf3_perf_fps(void);
float bf3_perf_1pct_low_fps(void);
float bf3_perf_frame_ms(void);
float bf3_perf_world_fps(void);
float bf3_perf_cpu_ms(void);
float bf3_perf_gpu_ms(void);

// 0 = Low, 1 = Medium, 2 = High (default)
void bf3_set_graphics_preset(int preset);
int  bf3_get_graphics_preset(void);
void bf3_set_render_scale(int pct);
int  bf3_get_render_scale(void);

void bf3_set_gfx_shadows(int level);
int  bf3_get_gfx_shadows(void);
void bf3_set_gfx_postprocess(int level);
int  bf3_get_gfx_postprocess(void);
void bf3_set_gfx_particles(int level);
int  bf3_get_gfx_particles(void);
void bf3_set_gfx_viewdistance(int level);
int  bf3_get_gfx_viewdistance(void);
void bf3_set_gfx_textures(int level);
int  bf3_get_gfx_textures(void);
// Anti-Aliasing: 0 = Off, 1 = FXAA (default), 2 = SMAA, 3 = TAA
void bf3_set_gfx_aa(int mode);
int  bf3_get_gfx_aa(void);
int  bf3_get_gfx_culled_draws(void);

void bf3_init_trace_log(const char* traceFilePath);
void bf3_flush_full_diagnostics(const char* reason);
void bf3_set_live_trace_sink(void (*cb)(const char* line, unsigned long len));

// Boot & shader prewarm telemetry (0=idle, 1=xex_load, 2=shader_prewarm, 3=frostbite_boot, 4=running)
void bf3_set_boot_stage(int stage);
int  bf3_get_boot_stage(void);
uint32_t bf3_get_prewarm_done(void);
uint32_t bf3_get_prewarm_total(void);

// Live USB/TCP debug triggers
void bf3_debug_trigger_flash(const char* tag);
void bf3_debug_trigger_capture(int frames);
void bf3_set_target_fps(int fps);
int  bf3_get_target_fps(void);
// Console language emulation ("en", "fr", "de", "es", "it", "pl", "ru")
void bf3_set_language(const char* langCode);

// Offline multiplayer vs bots (runtime/mp/mp_api.h)
typedef void (*bf3_mp_progress_fn)(double fraction, const char* stage, void* user);
int  bf3_mp_find_archive(const char* dir, char* outPath, int outCap);
int  bf3_mp_level_installed(const char* mpRoot, const char* levelKey);
int  bf3_mp_install_level(const char* archivePath, const char* mpRoot, const char* levelKey,
                          bf3_mp_progress_fn progress, void* user, volatile int* cancel,
                          char* error, int errorCap);
void bf3_mp_request_main_menu(void);
int  bf3_mp_session_active(void);
// Match score line for the HUD ("US 12 - RU 9  (75)"); returns 0 when there is nothing to show.
int  bf3_mp_status(char* out, int cap);

// Direct Xbox 360 ISO/GDF inspector & resumable extractor (runtime/mp/xiso_import.h)
enum {
    BF3_XISO_OK               = 0,
    BF3_XISO_ERR_OPEN         = -1,
    BF3_XISO_ERR_NOT_XISO     = -2,
    BF3_XISO_ERR_WRONG_TITLE  = -3,
    BF3_XISO_ERR_WRONG_REGION = -4,
    BF3_XISO_ERR_CORRUPT      = -5,
    BF3_XISO_ERR_UNKNOWN_DISC = -6,
};
typedef struct {
    int      status;
    int      discNumber;
    uint32_t titleId;
    uint32_t mediaId;
    uint32_t regionMask;
    int      isEuropean;
    uint64_t totalExtractBytes;
    int      fileCount;
    char     error[256];
} bf3_xiso_info;
int bf3_xiso_inspect(const char* isoPath, bf3_xiso_info* out);
int bf3_xiso_extract(const char* isoPath, int expectedDisc, const char* dstRoot,
                     bf3_mp_progress_fn progress, void* user, volatile int* cancel,
                     char* error, int errorCap);
int bf3_xiso_delete_extracted(const char* gameRoot, const char* mpRoot);

// Online P2P tunnel (runtime/online/p2p.h)
int  bf3_p2p_probe_stun(int preferredPort, char* localOut, int localCap, char* publicOut, int publicCap);
void bf3_p2p_add_peer_endpoints(const char* localEp, const char* publicEp);
typedef void (*bf3_p2p_relay_send_fn)(const uint8_t* data, unsigned long len, void* user);
void bf3_p2p_set_relay(bf3_p2p_relay_send_fn sendFn, void* user);
void bf3_p2p_relay_on_recv(const uint8_t* data, unsigned long len);
int  bf3_p2p_state(void);
int  bf3_p2p_ping_ms(void);

#ifdef __cplusplus
}
#endif
