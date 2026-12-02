// C11/C++20, runtime/mp/mp_api.h, iOS ARM64 & Linux x86_64
// C interface the iOS launcher uses for the offline multiplayer mode: on-demand installation of
// Disc 1 multiplayer data from the user's own .7z, and in-match requests.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Progress callback: fraction 0..1 of the current pass, short stage text. Any thread.
typedef void (*bf3_mp_progress_fn)(double fraction, const char* stage, void* user);

// Finds the first *.7z under 'dir' (depth 2) whose 7z header holds a disc image. 1 if found.
int bf3_mp_find_archive(const char* dir, char* outPath, int outCap);

// 1 if MpChunks and the level's superbundle are fully installed under 'mpRoot'.
int bf3_mp_level_installed(const char* mpRoot, const char* levelKey);

// Extracts Data/Xenon/MpChunks.* and Data/Xenon/Levels/<levelKey>/ from the archive into
// 'mpRoot' (decoded in one streaming pass once the disc index is cached; never writes the ISO).
// 'cancel' may be set to nonzero from another thread. Returns 1 on success.
int bf3_mp_install_level(const char* archivePath, const char* mpRoot, const char* levelKey,
                         bf3_mp_progress_fn progress, void* user, volatile int* cancel,
                         char* error, int errorCap);

// In-match: asks the main guest thread to leave the match and load the game's main menu.
void bf3_mp_request_main_menu(void);
// 1 while an offline multiplayer session is configured (BF3_MP=1).
int  bf3_mp_session_active(void);
// Match score line for the HUD ("US 12 - RU 9  (75)"); returns 0 when there is nothing to show.
int  bf3_mp_status(char* out, int cap);

#ifdef __cplusplus
}
#endif
