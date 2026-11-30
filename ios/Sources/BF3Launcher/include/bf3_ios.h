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

#ifdef __cplusplus
}
#endif
