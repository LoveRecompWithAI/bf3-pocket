// Objective-C, ios/Sources/BF3Launcher/launcher.m, iOS 17+ ARM64 (UIKit + SDL3 + MoltenVK)
#import <UIKit/UIKit.h>
#import <GameController/GameController.h>
#import <QuartzCore/QuartzCore.h>
#include "bf3_ios.h"
#include "seed_shader_cache.h"
#include "bf3_mp_menu.h"
#include "bf3_onboarding.h"
#include "bf3_iso_import.h"

extern void bf3_set_flight_recorder(int enabled);

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static NSString* DocumentsDirectory(void) {
    return NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject ?: NSTemporaryDirectory();
}

static NSString* DiagnosticLogPath(void) {
    return [DocumentsDirectory() stringByAppendingPathComponent:@"bf3_diagnostic.log"];
}

static NSString* TraceLogPath(void) {
    return [DocumentsDirectory() stringByAppendingPathComponent:@"bf3_vulkan_metal_trace.log"];
}

static BOOL DirectoryHasBF3Files(NSString* dir) {
    NSFileManager* fm = [NSFileManager defaultManager];
    BOOL hasMain = [fm fileExistsAtPath:[dir stringByAppendingPathComponent:@"BF.Main.xex"]];
    BOOL hasToc  = [fm fileExistsAtPath:[dir stringByAppendingPathComponent:@"Data/layout.toc"]];
    return hasMain && hasToc;
}

static NSString* LocateGameDirectory(void) {
    // Personal build: bundled read-only game data inside the .app bundle (zero manual copy).
    NSString* bundled = [[NSBundle mainBundle].resourcePath stringByAppendingPathComponent:@"PersonalGameData"];
    if (bundled && DirectoryHasBF3Files(bundled)) return bundled;

    NSString* docs = DocumentsDirectory();
    if (DirectoryHasBF3Files(docs)) return docs;

    NSFileManager* fm = [NSFileManager defaultManager];
    NSArray<NSString*>* items = [fm contentsOfDirectoryAtPath:docs error:NULL];
    for (NSString* item in items) {
        if ([item hasPrefix:@"."]) continue;
        NSString* sub = [docs stringByAppendingPathComponent:item];
        BOOL isDir = NO;
        if ([fm fileExistsAtPath:sub isDirectory:&isDir] && isDir) {
            if (DirectoryHasBF3Files(sub)) return sub;
        }
    }
    return nil;
}

// ---- Live USB (usbmuxd:28333) + LAN Real-Time Debug & Telemetry Bridge ------

enum {
    kBF3UsbDebugPort  = 28333,
    kBF3MaxClients    = 4,
    kBF3RingCapacity  = 256 * 1024,
};

typedef struct {
    char   buf[kBF3RingCapacity];
    size_t head;
    size_t len;
} BF3LogRing;

static pthread_mutex_t g_usbLock = PTHREAD_MUTEX_INITIALIZER;
static int             g_clientFds[kBF3MaxClients] = { -1, -1, -1, -1 };
static volatile int    g_usbClientCount = 0;
static int             g_diagDiskFd = -1;
static int             g_diagPipeReadFd = -1;
static BF3LogRing      g_diagRing;
static BF3LogRing      g_traceRing;
static char            g_deviceBanner[256] = { 0 };

static void RingAppendLocked(BF3LogRing* r, const char* data, size_t n) {
    if (!data || n == 0) return;
    if (n >= kBF3RingCapacity) {
        data += (n - kBF3RingCapacity);
        n = kBF3RingCapacity;
        r->head = 0;
        r->len = 0;
    }
    if (r->len + n > kBF3RingCapacity) {
        size_t drop = (r->len + n) - kBF3RingCapacity;
        r->head = (r->head + drop) % kBF3RingCapacity;
        r->len -= drop;
    }
    size_t writePos = (r->head + r->len) % kBF3RingCapacity;
    size_t first = MIN(n, kBF3RingCapacity - writePos);
    memcpy(r->buf + writePos, data, first);
    if (n > first) {
        memcpy(r->buf, data + first, n - first);
    }
    r->len += n;
}

static BOOL SendAllNoSigPipe(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    size_t rem = len;
    while (rem > 0) {
        ssize_t w = send(fd, p, rem, 0);
        if (w > 0) {
            p += w;
            rem -= (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            return NO;
        }
    }
    return YES;
}

static void SendFramedLinesToFd(int fd, const char* tag, const char* data, size_t len, BOOL* okOut) {
    size_t pos = 0;
    const size_t tagLen = strlen(tag);
    while (pos < len) {
        const char* nl = (const char*)memchr(data + pos, '\n', len - pos);
        size_t segLen = nl ? (size_t)(nl - (data + pos) + 1) : (len - pos);
        if (!SendAllNoSigPipe(fd, tag, tagLen) ||
            !SendAllNoSigPipe(fd, data + pos, segLen)) {
            if (okOut) *okOut = NO;
            return;
        }
        if (!nl && !SendAllNoSigPipe(fd, "\n", 1)) {
            if (okOut) *okOut = NO;
            return;
        }
        pos += segLen;
    }
}

static void ReplayRingToFdLocked(int fd, const char* tag, const BF3LogRing* r) {
    if (r->len == 0) return;
    char* snap = (char*)malloc(r->len);
    if (!snap) return;
    size_t first = MIN(r->len, kBF3RingCapacity - r->head);
    memcpy(snap, r->buf + r->head, first);
    if (r->len > first) {
        memcpy(snap + first, r->buf, r->len - first);
    }
    BOOL ok = YES;
    SendFramedLinesToFd(fd, tag, snap, r->len, &ok);
    free(snap);
}

static void BroadcastFramed(const char* tag, BF3LogRing* ring, const char* data, size_t len) {
    if (!data || len == 0) return;
    pthread_mutex_lock(&g_usbLock);
    if (ring) RingAppendLocked(ring, data, len);
    int active = 0;
    for (int i = 0; i < kBF3MaxClients; i++) {
        int cfd = g_clientFds[i];
        if (cfd < 0) continue;
        BOOL ok = YES;
        SendFramedLinesToFd(cfd, tag, data, len, &ok);
        if (!ok) {
            close(cfd);
            g_clientFds[i] = -1;
        } else {
            active++;
        }
    }
    g_usbClientCount = active;
    pthread_mutex_unlock(&g_usbLock);
}

static void OnLiveTraceLine(const char* line, unsigned long len) {
    BroadcastFramed("@@TRACE@@ ", &g_traceRing, line, (size_t)len);
}

static void* BF3DiagPipeThread(void* arg) {
    (void)arg;
    pthread_setname_np("BF3DiagPipe");
    char buf[4096];
    for (;;) {
        ssize_t n = read(g_diagPipeReadFd, buf, sizeof(buf));
        if (n > 0) {
            if (g_diagDiskFd >= 0) {
                ssize_t off = 0;
                while (off < n) {
                    ssize_t w = write(g_diagDiskFd, buf + off, (size_t)(n - off));
                    if (w > 0) off += w;
                    else if (w < 0 && errno == EINTR) continue;
                    else break;
                }
            }
            BroadcastFramed("@@DIAG@@ ", &g_diagRing, buf, (size_t)n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    return NULL;
}

static void HandleUsbCommand(int cfd, const char* rawLine) {
    while (*rawLine == ' ' || *rawLine == '\t' || *rawLine == '\r' || *rawLine == '\n') rawLine++;
    char cmd[128] = { 0 };
    strncpy(cmd, rawLine, sizeof(cmd) - 1);
    for (size_t i = 0; cmd[i]; i++) {
        if (cmd[i] == '\r' || cmd[i] == '\n') { cmd[i] = '\0'; break; }
    }
    if (cmd[0] == '\0') return;

    char reply[512];
    if (strcasecmp(cmd, "PING") == 0) {
        snprintf(reply, sizeof(reply), "@@SYS@@ PONG\n");
        SendAllNoSigPipe(cfd, reply, strlen(reply));
    } else if (strcasecmp(cmd, "STATUS") == 0 || strcasecmp(cmd, "STAT") == 0) {
        int stage = bf3_get_boot_stage();
        uint32_t pwDone = bf3_get_prewarm_done();
        uint32_t pwTotal = bf3_get_prewarm_total();
        float fps = bf3_perf_fps();
        float low1 = bf3_perf_1pct_low_fps();
        float ms = bf3_perf_frame_ms();
        float cpuMs = bf3_perf_cpu_ms();
        float gpuMs = bf3_perf_gpu_ms();
        int preset = bf3_get_graphics_preset();
        int targetFps = bf3_get_target_fps();
        NSProcessInfoThermalState therm = NSProcessInfo.processInfo.thermalState;
        const char* thermName = (therm == NSProcessInfoThermalStateNominal)  ? "Nominal"
                              : (therm == NSProcessInfoThermalStateFair)     ? "Fair"
                              : (therm == NSProcessInfoThermalStateSerious)  ? "Serious"
                              : (therm == NSProcessInfoThermalStateCritical) ? "Critical" : "Unknown";
        snprintf(reply, sizeof(reply),
                 "@@SYS@@ STATUS stage=%d prewarm=%u/%u fps=%.2f low1=%.2f frameMs=%.2f cpuMs=%.2f gpuMs=%.2f targetFps=%d preset=%d thermal=%s\n",
                 stage, pwDone, pwTotal, fps, low1, ms, cpuMs, gpuMs, targetFps, preset, thermName);
        SendAllNoSigPipe(cfd, reply, strlen(reply));
    } else if (strcasecmp(cmd, "DUMP") == 0 || strcasecmp(cmd, "FLUSH") == 0) {
        bf3_flush_full_diagnostics("usb_live_dump");
        fflush(NULL);
        snprintf(reply, sizeof(reply), "@@SYS@@ OK dumped full diagnostics\n");
        SendAllNoSigPipe(cfd, reply, strlen(reply));
    } else if (strcasecmp(cmd, "FLASH") == 0) {
        bf3_debug_trigger_flash("usb_live_mark");
        snprintf(reply, sizeof(reply), "@@SYS@@ OK flash marked\n");
        SendAllNoSigPipe(cfd, reply, strlen(reply));
    } else if (strncasecmp(cmd, "CAPTURE", 7) == 0) {
        int frames = 2;
        if (strlen(cmd) > 8) frames = MAX(1, atoi(cmd + 8));
        bf3_debug_trigger_capture(frames);
        snprintf(reply, sizeof(reply), "@@SYS@@ OK capture requested (%d world frames)\n", frames);
        SendAllNoSigPipe(cfd, reply, strlen(reply));
    } else if (strncasecmp(cmd, "PRESET ", 7) == 0) {
        int p = atoi(cmd + 7);
        if (p >= 0 && p <= 2) {
            bf3_set_graphics_preset(p);
            bf3_set_gfx_shadows(p);
            bf3_set_gfx_postprocess(p);
            bf3_set_gfx_particles(p);
            bf3_set_gfx_viewdistance(p);
            bf3_set_gfx_textures(p);
            dispatch_async(dispatch_get_main_queue(), ^{
                NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
                [d setInteger:p forKey:@"bf3_gfx_preset"];
                [d setInteger:p forKey:@"bf3_gfx_shadows"];
                [d setInteger:p forKey:@"bf3_gfx_post"];
                [d setInteger:p forKey:@"bf3_gfx_particles"];
                [d setInteger:p forKey:@"bf3_gfx_dist"];
                [d setInteger:p forKey:@"bf3_gfx_textures"];
                [d synchronize];
            });
            snprintf(reply, sizeof(reply), "@@SYS@@ OK preset=%d saved\n", p);
        } else {
            snprintf(reply, sizeof(reply), "@@SYS@@ ERR preset must be 0, 1, or 2\n");
        }
        SendAllNoSigPipe(cfd, reply, strlen(reply));
    } else if (strncasecmp(cmd, "FPS ", 4) == 0) {
        int target = atoi(cmd + 4);
        if (target >= 15 && target <= 120) {
            char val[16];
            snprintf(val, sizeof(val), "%d", target);
            setenv("MW2_TARGET_FPS", val, 1);
            bf3_set_target_fps(target);
            snprintf(reply, sizeof(reply), "@@SYS@@ OK target_fps=%d\n", target);
        } else {
            snprintf(reply, sizeof(reply), "@@SYS@@ ERR fps must be 15..120\n");
        }
        SendAllNoSigPipe(cfd, reply, strlen(reply));
    } else if (strncasecmp(cmd, "REC ", 4) == 0) {
        BOOL on = (strcasecmp(cmd + 4, "ON") == 0 || atoi(cmd + 4) != 0);
        setenv("BF3_FLIGHT_RECORDER", on ? "1" : "0", 1);
        bf3_set_flight_recorder(on ? 1 : 0);
        snprintf(reply, sizeof(reply), "@@SYS@@ OK flight_recorder=%d\n", on ? 1 : 0);
        SendAllNoSigPipe(cfd, reply, strlen(reply));
    } else if (strcasecmp(cmd, "HELP") == 0) {
        snprintf(reply, sizeof(reply),
                 "@@SYS@@ COMMANDS: PING | STATUS | DUMP | FLASH | CAPTURE [N] | PRESET <0|1|2> | FPS <30|60|120> | REC <ON|OFF>\n");
        SendAllNoSigPipe(cfd, reply, strlen(reply));
    } else {
        snprintf(reply, sizeof(reply), "@@SYS@@ ERR unknown command '%s' (send HELP)\n", cmd);
        SendAllNoSigPipe(cfd, reply, strlen(reply));
    }
}

static void* BF3UsbClientReaderThread(void* arg) {
    int cfd = (int)(intptr_t)arg;
    pthread_setname_np("BF3UsbClient");
    char accum[512];
    size_t used = 0;
    for (;;) {
        char ch;
        ssize_t n = recv(cfd, &ch, 1, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        if (ch == '\n') {
            accum[used] = '\0';
            HandleUsbCommand(cfd, accum);
            used = 0;
        } else if (used + 1 < sizeof(accum)) {
            accum[used++] = ch;
        }
    }
    pthread_mutex_lock(&g_usbLock);
    int active = 0;
    for (int i = 0; i < kBF3MaxClients; i++) {
        if (g_clientFds[i] == cfd) {
            close(cfd);
            g_clientFds[i] = -1;
        } else if (g_clientFds[i] >= 0) {
            active++;
        }
    }
    g_usbClientCount = active;
    pthread_mutex_unlock(&g_usbLock);
    return NULL;
}

static void* BF3UdpDiscoveryThread(void* arg) {
    (void)arg;
    pthread_setname_np("BF3UdpDiscover");
    int usock = socket(AF_INET, SOCK_DGRAM, 0);
    if (usock < 0) return NULL;
    int one = 1;
    setsockopt(usock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(kBF3UsbDebugPort);
    if (bind(usock, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(usock);
        return NULL;
    }
    char buf[128];
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peerLen = sizeof(peer);
        ssize_t n = recvfrom(usock, buf, sizeof(buf) - 1, 0, (struct sockaddr*)&peer, &peerLen);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            usleep(100000);
            continue;
        }
        buf[n] = '\0';
        if (strncmp(buf, "BF3_DISCOVER", 12) == 0) {
            char reply[256];
            snprintf(reply, sizeof(reply), "@@SYS@@ DISCOVER port=%d pid=%d %s\n",
                     kBF3UsbDebugPort, (int)getpid(), g_deviceBanner);
            sendto(usock, reply, strlen(reply), 0, (struct sockaddr*)&peer, peerLen);
        }
    }
    return NULL;
}

static void* BF3UsbDebugServerThread(void* arg) {
    (void)arg;
    pthread_setname_np("BF3UsbServer");
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return NULL;
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(srv, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(kBF3UsbDebugPort);
    if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(srv, 4) != 0) {
        close(srv);
        return NULL;
    }
    for (;;) {
        struct sockaddr_in cli;
        socklen_t cliLen = sizeof(cli);
        int cfd = accept(srv, (struct sockaddr*)&cli, &cliLen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            usleep(100000);
            continue;
        }
#ifdef SO_NOSIGPIPE
        setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        pthread_mutex_lock(&g_usbLock);
        int slot = -1;
        for (int i = 0; i < kBF3MaxClients; i++) {
            if (g_clientFds[i] < 0) { slot = i; break; }
        }
        if (slot < 0) {
            close(g_clientFds[0]);
            g_clientFds[0] = -1;
            slot = 0;
        }
        char hello[384];
        snprintf(hello, sizeof(hello),
                 "@@SYS@@ CONNECTED port=%d pid=%d %s\n",
                 kBF3UsbDebugPort, (int)getpid(), g_deviceBanner);
        if (SendAllNoSigPipe(cfd, hello, strlen(hello))) {
            ReplayRingToFdLocked(cfd, "@@DIAG@@ ", &g_diagRing);
            ReplayRingToFdLocked(cfd, "@@TRACE@@ ", &g_traceRing);
            g_clientFds[slot] = cfd;
            int active = 0;
            for (int i = 0; i < kBF3MaxClients; i++) if (g_clientFds[i] >= 0) active++;
            g_usbClientCount = active;
            pthread_mutex_unlock(&g_usbLock);

            pthread_t readerTid;
            if (pthread_create(&readerTid, NULL, BF3UsbClientReaderThread, (void*)(intptr_t)cfd) == 0) {
                pthread_detach(readerTid);
            }
        } else {
            pthread_mutex_unlock(&g_usbLock);
            close(cfd);
        }
    }
    return NULL;
}

static void SetupFileLogging(void) {
    static dispatch_once_t s_once;
    dispatch_once(&s_once, ^{
        signal(SIGPIPE, SIG_IGN);
        NSFileManager* fm = [NSFileManager defaultManager];
        NSString* docs = DocumentsDirectory();
        NSString* logPath = DiagnosticLogPath();
        NSString* prevPath = [docs stringByAppendingPathComponent:@"bf3_diagnostic.prev.log"];
        if ([fm fileExistsAtPath:logPath]) {
            [fm removeItemAtPath:prevPath error:NULL];
            [fm moveItemAtPath:logPath toPath:prevPath error:NULL];
        }
        NSString* tracePath = TraceLogPath();
        NSString* prevTracePath = [docs stringByAppendingPathComponent:@"bf3_vulkan_metal_trace.prev.log"];
        if ([fm fileExistsAtPath:tracePath]) {
            [fm removeItemAtPath:prevTracePath error:NULL];
            [fm moveItemAtPath:tracePath toPath:prevTracePath error:NULL];
        }
        setenv("BF3_FLIGHT_RECORDER", "0", 0);
        setenv("BF3_TRACE_LOG_PATH", tracePath.fileSystemRepresentation, 1);
        setenv("MW2_LOG_TIME", "1", 1);

        g_diagDiskFd = open(logPath.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        int pipeFds[2] = { -1, -1 };
        if (pipe(pipeFds) == 0) {
            g_diagPipeReadFd = pipeFds[0];
            dup2(pipeFds[1], STDOUT_FILENO);
            dup2(pipeFds[1], STDERR_FILENO);
            close(pipeFds[1]);
            setvbuf(stdout, NULL, _IOLBF, 0);
            setvbuf(stderr, NULL, _IONBF, 0);
            pthread_t pipeTid;
            if (pthread_create(&pipeTid, NULL, BF3DiagPipeThread, NULL) == 0) {
                pthread_detach(pipeTid);
            }
        } else if (g_diagDiskFd >= 0) {
            dup2(g_diagDiskFd, STDOUT_FILENO);
            dup2(g_diagDiskFd, STDERR_FILENO);
            setvbuf(stdout, NULL, _IOLBF, 0);
            setvbuf(stderr, NULL, _IONBF, 0);
        }

        bf3_set_live_trace_sink(OnLiveTraceLine);
        bf3_init_trace_log(tracePath.fileSystemRepresentation);

        struct utsname uts;
        memset(&uts, 0, sizeof(uts));
        uname(&uts);
        snprintf(g_deviceBanner, sizeof(g_deviceBanner), "device=%s ios=%s",
                 uts.machine[0] ? uts.machine : "arm64",
                 UIDevice.currentDevice.systemVersion.UTF8String);

        pthread_t usbSrvTid;
        if (pthread_create(&usbSrvTid, NULL, BF3UsbDebugServerThread, NULL) == 0) {
            pthread_detach(usbSrvTid);
        }
        pthread_t udpTid;
        if (pthread_create(&udpTid, NULL, BF3UdpDiscoveryThread, NULL) == 0) {
            pthread_detach(udpTid);
        }

        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        char ts[48];
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S %z", &tmv);
        NSInteger renderScale = [NSUserDefaults.standardUserDefaults integerForKey:@"bf3_render_scale"];
        if (renderScale != 50 && renderScale != 75 && renderScale != 100) renderScale = 100;
        fprintf(stderr, "=== BF3 iOS Diagnostic Log (%s) ===\n", ts);
        fprintf(stderr, "[ios] %s renderScale=%ld%% seedCacheV17=%zu bytes usbDebugPort=%d\n",
                g_deviceBanner,
                (long)renderScale,
                g_bf3SeedShaderCacheSize,
                kBF3UsbDebugPort);
    });
}

// ---- Virtual Xbox 360 Touch Gamepad (Direct Lock-Free XInput Feed) ----------

enum {
    XBTN_DPAD_UP    = 0x0001,
    XBTN_DPAD_DOWN  = 0x0002,
    XBTN_DPAD_LEFT  = 0x0004,
    XBTN_DPAD_RIGHT = 0x0008,
    XBTN_START      = 0x0010,
    XBTN_BACK       = 0x0020,
    XBTN_LTHUMB     = 0x0040,
    XBTN_RTHUMB     = 0x0080,
    XBTN_LB         = 0x0100,
    XBTN_RB         = 0x0200,
    XBTN_A          = 0x1000,
    XBTN_B          = 0x2000,
    XBTN_X          = 0x4000,
    XBTN_Y          = 0x8000,
};

static uint16_t MapSdlButtonToXInput(SDL_GamepadButton btn) {
    switch (btn) {
        case SDL_GAMEPAD_BUTTON_DPAD_UP:        return XBTN_DPAD_UP;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN:      return XBTN_DPAD_DOWN;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT:      return XBTN_DPAD_LEFT;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:     return XBTN_DPAD_RIGHT;
        case SDL_GAMEPAD_BUTTON_START:          return XBTN_START;
        case SDL_GAMEPAD_BUTTON_BACK:           return XBTN_BACK;
        case SDL_GAMEPAD_BUTTON_LEFT_STICK:     return XBTN_LTHUMB;
        case SDL_GAMEPAD_BUTTON_RIGHT_STICK:    return XBTN_RTHUMB;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:  return XBTN_LB;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return XBTN_RB;
        case SDL_GAMEPAD_BUTTON_SOUTH:          return XBTN_A;
        case SDL_GAMEPAD_BUTTON_EAST:           return XBTN_B;
        case SDL_GAMEPAD_BUTTON_WEST:           return XBTN_X;
        case SDL_GAMEPAD_BUTTON_NORTH:          return XBTN_Y;
        default:                                return 0;
    }
}

static void EnsureVirtualGamepad(void) {}

static int g_vbtnRefCount[32] = { 0 };
static int g_ltPressCount = 0;
static int g_rtPressCount = 0;
static BOOL g_adsToggleMode = YES;   // Default: BASCULER (Toggle ADS for sniper/comfort)
static BOOL g_adsToggledOn  = NO;
static float g_lookSensitivity = 1.0f; // 0.25 .. 2.50 (default 1.0)

static void UpdateTriggerOutputs(void) {
    int ltActive = (g_ltPressCount > 0 || g_adsToggledOn) ? 255 : 0;
    int rtActive = (g_rtPressCount > 0) ? 255 : 0;
    bf3_touch_set_trigger(0, (uint8_t)ltActive);
    bf3_touch_set_trigger(1, (uint8_t)rtActive);
}

static void SetVButton(SDL_GamepadButton btn, bool down) {
    if (btn < 0 || btn >= 32) return;
    uint16_t mask = MapSdlButtonToXInput(btn);
    if (!mask) return;
    int prev = g_vbtnRefCount[btn];
    int next = down ? (prev + 1) : MAX(0, prev - 1);
    g_vbtnRefCount[btn] = next;
    bf3_touch_set_button(mask, next > 0 ? 1 : 0);
}

static void ForceClearVButton(SDL_GamepadButton btn) {
    if (btn < 0 || btn >= 32) return;
    g_vbtnRefCount[btn] = 0;
    uint16_t mask = MapSdlButtonToXInput(btn);
    if (mask) bf3_touch_set_button(mask, 0);
}

static void SetVTriggerRef(int trigAxis, bool down) {
    if (trigAxis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
        g_ltPressCount = MAX(0, g_ltPressCount + (down ? 1 : -1));
        UpdateTriggerOutputs();
    } else if (trigAxis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
        g_rtPressCount = MAX(0, g_rtPressCount + (down ? 1 : -1));
        UpdateTriggerOutputs();
    }
}

static void SetVAxis(SDL_GamepadAxis axis, Sint16 val) {
    switch (axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:         bf3_touch_set_axis(0, val); break;
        case SDL_GAMEPAD_AXIS_LEFTY:         bf3_touch_set_axis(1, (int16_t)(-1 - val)); break;
        case SDL_GAMEPAD_AXIS_RIGHTX:        bf3_touch_set_axis(2, val); break;
        case SDL_GAMEPAD_AXIS_RIGHTY:        bf3_touch_set_axis(3, (int16_t)(-1 - val)); break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:  bf3_touch_set_trigger(0, val > 0 ? 255 : 0); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: bf3_touch_set_trigger(1, val > 0 ? 255 : 0); break;
        default: break;
    }
}

typedef void (^BF3ControlEditTapBlock)(UIView* controlView);
typedef void (^BF3ControlEditDragBlock)(UIView* controlView, CGPoint deltaInSuperview);

@interface BF3PadButton : UIControl
@property(nonatomic, copy)   NSString* controlId;
@property(nonatomic, copy)   NSString* displayName;
@property(nonatomic, assign) int sdlButton;
@property(nonatomic, assign) int sdlTriggerAxis;
@property(nonatomic, assign) int sdlTriggerAxis2;
@property(nonatomic, assign) BOOL isAdsToggleButton;
@property(nonatomic, assign) BOOL cancelsAutoSprint;
@property(nonatomic, assign) BOOL editMode;
@property(nonatomic, assign) BOOL editSelected;
@property(nonatomic, assign) BOOL userHidden;
@property(nonatomic, assign) CGFloat userScale;
@property(nonatomic, assign) CGFloat userOpacity;
@property(nonatomic, assign) CGPoint normCenter;
@property(nonatomic, assign) CGSize  baseSize;
@property(nonatomic, strong) UILabel* label;
@property(nonatomic, copy)   dispatch_block_t onPressAction;
@property(nonatomic, copy)   BF3ControlEditTapBlock onEditSelect;
@property(nonatomic, copy)   BF3ControlEditDragBlock onEditDrag;
@property(nonatomic, assign) SDL_GamepadAxis lookAxisX;
@property(nonatomic, assign) SDL_GamepadAxis lookAxisY;
- (void)applyVisualStyle;
@end

@implementation BF3PadButton {
    BOOL     _isDown;
    UIColor* _accentColor;
    UITouch* _activeTouch;
    CGPoint  _lastDragPt;
    CGPoint  _lastLookPt;
}

- (instancetype)initWithId:(NSString*)cid
                     title:(NSString*)title
                      name:(NSString*)name
                    button:(int)btn
                   trigger:(int)trig
                  trigger2:(int)trig2
                    accent:(UIColor*)accent {
    if ((self = [super initWithFrame:CGRectZero])) {
        _controlId = [cid copy];
        _displayName = [name ?: title copy];
        _sdlButton = btn;
        _sdlTriggerAxis = trig;
        _sdlTriggerAxis2 = trig2;
        _lookAxisX = SDL_GAMEPAD_AXIS_INVALID;
        _lookAxisY = SDL_GAMEPAD_AXIS_INVALID;
        _accentColor = accent ?: [UIColor colorWithWhite:1.0 alpha:0.28];
        _isDown = NO;
        _userHidden = NO;
        _userScale = 1.0;
        _userOpacity = 0.78;
        self.multipleTouchEnabled = YES;

        _label = [[UILabel alloc] init];
        _label.text = title;
        _label.textColor = [UIColor colorWithWhite:1.0 alpha:0.92];
        _label.font = [UIFont systemFontOfSize:12.5 weight:UIFontWeightHeavy];
        _label.numberOfLines = 2;
        _label.adjustsFontSizeToFitWidth = YES;
        _label.minimumScaleFactor = 0.65;
        _label.textAlignment = NSTextAlignmentCenter;
        [self addSubview:_label];
        [self applyVisualStyle];
    }
    return self;
}

- (void)layoutSubviews {
    [super layoutSubviews];
    _label.frame = CGRectInset(self.bounds, 3, 2);
    self.layer.cornerRadius = MIN(self.bounds.size.width, self.bounds.size.height) * 0.45;
}

- (void)applyVisualStyle {
    if (_editMode) {
        self.hidden = NO;
        self.alpha = _userHidden ? 0.28 : MAX(0.35, _userOpacity);
        self.backgroundColor = _userHidden
            ? [UIColor colorWithRed:0.35 green:0.08 blue:0.08 alpha:0.45]
            : [UIColor colorWithWhite:0.10 alpha:0.55];
        self.layer.borderWidth = _editSelected ? 2.4 : 1.3;
        self.layer.borderColor = _editSelected
            ? [UIColor colorWithRed:0.25 green:0.95 blue:0.55 alpha:1.0].CGColor
            : (_userHidden ? [UIColor colorWithRed:1.0 green:0.35 blue:0.35 alpha:0.85].CGColor
                           : _accentColor.CGColor);
        return;
    }
    self.hidden = _userHidden;
    BOOL activeHighlight = _isDown || (_isAdsToggleButton && g_adsToggledOn);
    self.alpha = activeHighlight ? MIN(1.0, _userOpacity + 0.22) : _userOpacity;
    if (_isAdsToggleButton && g_adsToggledOn) {
        self.backgroundColor = [UIColor colorWithRed:0.12 green:0.68 blue:0.88 alpha:0.78];
        _label.text = @"VISER\n● ON";
    } else {
        if (_isAdsToggleButton) _label.text = @"VISER";
        self.backgroundColor = _isDown
            ? [UIColor colorWithRed:0.95 green:0.48 blue:0.10 alpha:0.68]
            : [UIColor colorWithWhite:0.08 alpha:0.45];
    }
    self.layer.borderWidth = (_sdlTriggerAxis >= 0 && _sdlTriggerAxis2 >= 0) ? 1.8 : 1.2;
    self.layer.borderColor = (_isAdsToggleButton && g_adsToggledOn)
        ? [UIColor colorWithRed:0.55 green:0.95 blue:1.0 alpha:1.0].CGColor
        : _accentColor.CGColor;
}

- (void)setPressedState:(BOOL)down {
    if (_isDown == down) return;
    _isDown = down;
    EnsureVirtualGamepad();
    if (down && _cancelsAutoSprint && _onPressAction) {
        _onPressAction();
    }
    if (_isAdsToggleButton && g_adsToggleMode) {
        if (down) {
            g_adsToggledOn = !g_adsToggledOn;
            UpdateTriggerOutputs();
        }
        [self applyVisualStyle];
        return;
    }
    [self applyVisualStyle];
    if (_sdlButton >= 0) SetVButton((SDL_GamepadButton)_sdlButton, down);
    if (_sdlTriggerAxis >= 0) SetVTriggerRef(_sdlTriggerAxis, down);
    if (_sdlTriggerAxis2 >= 0) SetVTriggerRef(_sdlTriggerAxis2, down);
    if (!down && _lookAxisX != SDL_GAMEPAD_AXIS_INVALID && _lookAxisY != SDL_GAMEPAD_AXIS_INVALID) {
        SetVAxis(_lookAxisX, 0);
        SetVAxis(_lookAxisY, 0);
    }
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    (void)event;
    if (_activeTouch) return;
    _activeTouch = touches.anyObject;
    if (_editMode) {
        _lastDragPt = [_activeTouch locationInView:self.superview];
        if (_onEditSelect) _onEditSelect(self);
        return;
    }
    _lastLookPt = [_activeTouch locationInView:self.superview];
    [self setPressedState:YES];
}

- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    (void)event;
    if (![touches containsObject:_activeTouch]) return;
    if (_editMode) {
        CGPoint cur = [_activeTouch locationInView:self.superview];
        CGPoint delta = CGPointMake(cur.x - _lastDragPt.x, cur.y - _lastDragPt.y);
        _lastDragPt = cur;
        if (_onEditDrag) _onEditDrag(self, delta);
        return;
    }
    if (_isDown && _lookAxisX != SDL_GAMEPAD_AXIS_INVALID && _lookAxisY != SDL_GAMEPAD_AXIS_INVALID) {
        CGPoint cur = [_activeTouch locationInView:self.superview];
        CGFloat dx = (cur.x - _lastLookPt.x) * g_lookSensitivity;
        CGFloat dy = (cur.y - _lastLookPt.y) * g_lookSensitivity;
        const CGFloat maxR = 38.0;
        CGFloat dist = hypot(dx, dy);
        if (dist > maxR) {
            CGFloat excess = (dist - maxR) / MAX(0.25f, g_lookSensitivity);
            _lastLookPt.x += (dx / dist) * excess;
            _lastLookPt.y += (dy / dist) * excess;
            dx = (cur.x - _lastLookPt.x) * g_lookSensitivity;
            dy = (cur.y - _lastLookPt.y) * g_lookSensitivity;
            dist = maxR;
        }
        CGFloat norm = dist / maxR;
        const CGFloat dead = 0.04;
        if (norm <= dead) {
            SetVAxis(_lookAxisX, 0);
            SetVAxis(_lookAxisY, 0);
        } else {
            CGFloat remapped = 0.18 + 0.82 * ((norm - dead) / (1.0 - dead));
            if (remapped > 1.0) remapped = 1.0;
            Sint16 vx = (Sint16)MAX(-32767, MIN(32767, (int)((dx / dist) * remapped * 32767.0)));
            Sint16 vy = (Sint16)MAX(-32767, MIN(32767, (int)((dy / dist) * remapped * 32767.0)));
            SetVAxis(_lookAxisX, vx);
            SetVAxis(_lookAxisY, vy);
        }
    }
}

- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    (void)event;
    if (![touches containsObject:_activeTouch]) return;
    _activeTouch = nil;
    if (!_editMode) [self setPressedState:NO];
}

- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    (void)event;
    if (![touches containsObject:_activeTouch]) return;
    _activeTouch = nil;
    if (!_editMode) [self setPressedState:NO];
}
@end

@interface BF3StickZone : UIView
@property(nonatomic, copy)   NSString* controlId;
@property(nonatomic, copy)   NSString* displayName;
@property(nonatomic, assign) SDL_GamepadAxis axisX;
@property(nonatomic, assign) SDL_GamepadAxis axisY;
@property(nonatomic, assign) SDL_GamepadButton stickClick;
@property(nonatomic, assign) BOOL isLeftStick;
@property(nonatomic, assign) BOOL autoSprintLocked;
@property(nonatomic, assign) BOOL editMode;
@property(nonatomic, assign) BOOL editSelected;
@property(nonatomic, assign) BOOL userHidden;
@property(nonatomic, assign) CGFloat userScale;
@property(nonatomic, assign) CGFloat userOpacity;
@property(nonatomic, assign) CGPoint normCenter;
@property(nonatomic, assign) CGSize  baseSize;
@property(nonatomic, assign) CGPoint homeCenter;
@property(nonatomic, copy)   BF3ControlEditTapBlock onEditSelect;
@property(nonatomic, copy)   BF3ControlEditDragBlock onEditDrag;
- (void)cancelAutoSprint;
- (void)applyVisualStyle;
@end

@implementation BF3StickZone {
    UITouch* _activeTouch;
    CGPoint  _origin;
    CGPoint  _lastDragPt;
    UIView*  _ring;
    UIView*  _knob;
    UIView*  _sprintTrack;
    UILabel* _sprintLockBadge;
    BOOL     _sprintZoneVisible;
    BOOL     _sprintZoneHover;
    BOOL     _holdingSprintClick;
    NSTimeInterval _lastTapTime;
}

- (instancetype)initWithId:(NSString*)cid
                      name:(NSString*)name
                     axisX:(SDL_GamepadAxis)ax
                     axisY:(SDL_GamepadAxis)ay
                     click:(SDL_GamepadButton)click
               isLeftStick:(BOOL)isLeft {
    if ((self = [super initWithFrame:CGRectZero])) {
        _controlId = [cid copy];
        _displayName = [name copy];
        _axisX = ax;
        _axisY = ay;
        _stickClick = click;
        _isLeftStick = isLeft;
        _userHidden = NO;
        _userScale = 1.0;
        _userOpacity = 0.75;
        _homeCenter = CGPointZero;
        self.multipleTouchEnabled = YES;
        self.backgroundColor = UIColor.clearColor;
        self.clipsToBounds = NO;

        _ring = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 104, 104)];
        _ring.layer.cornerRadius = 52;
        _ring.layer.borderWidth = 1.6;
        _ring.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.26].CGColor;
        _ring.backgroundColor = [UIColor colorWithWhite:0.05 alpha:0.22];
        _ring.userInteractionEnabled = NO;
        [self addSubview:_ring];

        _knob = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 44, 44)];
        _knob.layer.cornerRadius = 22;
        _knob.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.42];
        _knob.userInteractionEnabled = NO;
        [self addSubview:_knob];

        if (_isLeftStick) {
            _sprintTrack = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 6, 48)];
            _sprintTrack.backgroundColor = [UIColor colorWithRed:1.0 green:0.62 blue:0.15 alpha:0.45];
            _sprintTrack.layer.cornerRadius = 3;
            _sprintTrack.userInteractionEnabled = NO;
            _sprintTrack.hidden = YES;
            [self addSubview:_sprintTrack];

            _sprintLockBadge = [[UILabel alloc] initWithFrame:CGRectMake(0, 0, 96, 32)];
            _sprintLockBadge.text = @"🔒 SPRINT";
            _sprintLockBadge.font = [UIFont systemFontOfSize:10.5 weight:UIFontWeightHeavy];
            _sprintLockBadge.textColor = UIColor.whiteColor;
            _sprintLockBadge.textAlignment = NSTextAlignmentCenter;
            _sprintLockBadge.backgroundColor = [UIColor colorWithWhite:0.08 alpha:0.82];
            _sprintLockBadge.layer.cornerRadius = 16;
            _sprintLockBadge.layer.masksToBounds = YES;
            _sprintLockBadge.layer.borderWidth = 1.5;
            _sprintLockBadge.layer.borderColor = [UIColor colorWithRed:1.0 green:0.62 blue:0.15 alpha:0.9].CGColor;
            _sprintLockBadge.userInteractionEnabled = NO;
            _sprintLockBadge.hidden = YES;
            [self addSubview:_sprintLockBadge];
        }
        [self applyVisualStyle];
    }
    return self;
}

- (CGPoint)effectiveHome {
    return (_homeCenter.x > 0.0 && _homeCenter.y > 0.0)
               ? _homeCenter
               : CGPointMake(self.bounds.size.width * 0.5, self.bounds.size.height * 0.5);
}

- (void)updateSprintWidgetsAtOrigin:(CGPoint)org {
    if (!_isLeftStick) return;
    CGFloat rScale = MAX(0.5, _userScale);
    CGPoint lockCenter = CGPointMake(org.x, org.y - 78.0 * rScale);
    _sprintLockBadge.center = lockCenter;
    _sprintTrack.frame = CGRectMake(org.x - 2.5, lockCenter.y + 14.0, 5.0, MAX(12.0, (org.y - 42.0 * rScale) - (lockCenter.y + 14.0)));
    if (_autoSprintLocked) {
        _sprintLockBadge.hidden = _editMode;
        _sprintTrack.hidden = _editMode;
        _sprintLockBadge.text = @"🔒 COURSE AUTO";
        _sprintLockBadge.backgroundColor = [UIColor colorWithRed:0.95 green:0.48 blue:0.10 alpha:0.92];
        _sprintLockBadge.layer.borderColor = [UIColor colorWithRed:1.0 green:0.85 blue:0.35 alpha:1.0].CGColor;
    } else if (_sprintZoneVisible && !_editMode) {
        _sprintLockBadge.hidden = NO;
        _sprintTrack.hidden = NO;
        _sprintLockBadge.text = _sprintZoneHover ? @"🔒 RELÂCHER" : @"🔒 SPRINT";
        _sprintLockBadge.backgroundColor = _sprintZoneHover
            ? [UIColor colorWithRed:0.18 green:0.75 blue:0.36 alpha:0.92]
            : [UIColor colorWithWhite:0.08 alpha:0.82];
        _sprintLockBadge.layer.borderColor = _sprintZoneHover
            ? [UIColor colorWithRed:0.45 green:1.0 blue:0.62 alpha:1.0].CGColor
            : [UIColor colorWithRed:1.0 green:0.62 blue:0.15 alpha:0.9].CGColor;
    } else {
        _sprintLockBadge.hidden = YES;
        _sprintTrack.hidden = YES;
    }
}

- (void)applyVisualStyle {
    CGFloat s = MAX(0.5, _userScale);
    CGFloat ringD = 104.0 * s;
    CGFloat knobD = 44.0 * s;
    CGPoint rc = _ring.center;
    CGPoint kc = _knob.center;
    _ring.bounds = CGRectMake(0, 0, ringD, ringD);
    _ring.layer.cornerRadius = ringD * 0.5;
    _knob.bounds = CGRectMake(0, 0, knobD, knobD);
    _knob.layer.cornerRadius = knobD * 0.5;
    _ring.center = rc;
    _knob.center = kc;

    if (_editMode) {
        self.hidden = NO;
        CGFloat a = _userHidden ? 0.28 : MAX(0.35, _userOpacity);
        _ring.alpha = a;
        _knob.alpha = a;
        self.backgroundColor = [UIColor colorWithWhite:0.12 alpha:0.22];
        self.layer.cornerRadius = 18;
        self.layer.borderWidth = _editSelected ? 2.4 : 1.2;
        self.layer.borderColor = _editSelected
            ? [UIColor colorWithRed:0.25 green:0.95 blue:0.55 alpha:1.0].CGColor
            : (_userHidden ? [UIColor colorWithRed:1.0 green:0.35 blue:0.35 alpha:0.85].CGColor
                           : [UIColor colorWithWhite:1.0 alpha:0.28].CGColor);
        [self updateSprintWidgetsAtOrigin:[self effectiveHome]];
        return;
    }
    self.hidden = _userHidden;
    self.backgroundColor = UIColor.clearColor;
    self.layer.borderWidth = 0;
    CGFloat baseA = (_activeTouch || _autoSprintLocked) ? MIN(1.0, _userOpacity + 0.22) : (_userOpacity * 0.65);
    _ring.alpha = baseA;
    _knob.alpha = baseA;
    [self updateSprintWidgetsAtOrigin:(_activeTouch || _autoSprintLocked) ? _origin : [self effectiveHome]];
}

- (void)layoutSubviews {
    [super layoutSubviews];
    if (!_activeTouch && !_autoSprintLocked) {
        CGPoint home = [self effectiveHome];
        _origin = home;
        _ring.center = home;
        _knob.center = home;
        [self updateSprintWidgetsAtOrigin:home];
    } else if (_autoSprintLocked) {
        CGPoint home = [self effectiveHome];
        _origin = home;
        _ring.center = home;
        _knob.center = CGPointMake(home.x, home.y - 40.0 * MAX(0.5, _userScale));
        [self updateSprintWidgetsAtOrigin:home];
    }
}

- (void)cancelAutoSprint {
    if (!_autoSprintLocked && !_holdingSprintClick) return;
    _autoSprintLocked = NO;
    _sprintZoneVisible = NO;
    _sprintZoneHover = NO;
    if (_holdingSprintClick) {
        _holdingSprintClick = NO;
        SetVButton(_stickClick, false);
    }
    if (!_activeTouch) {
        SetVAxis(_axisX, 0);
        SetVAxis(_axisY, 0);
    }
    [self applyVisualStyle];
    [self setNeedsLayout];
}

- (void)applyPoint:(CGPoint)pt {
    CGFloat sens = _isLeftStick ? 1.0 : MAX(0.25, MIN(2.50, (CGFloat)g_lookSensitivity));
    CGFloat dx = (pt.x - _origin.x) * sens;
    CGFloat dy = (pt.y - _origin.y) * sens;
    const CGFloat maxR = 40.0 * MAX(0.5, _userScale);
    CGFloat dist = hypot(dx, dy);

    if (_isLeftStick) {
        // CoD Mobile Auto-Sprint gesture: pushing full forward reveals the lock zone above the stick
        BOOL pushingUp = (dy < -maxR * 0.78 && fabs(dx) < fabs(dy) * 0.85);
        if (pushingUp || _sprintZoneVisible) {
            if (dy < -maxR * 0.55) {
                _sprintZoneVisible = YES;
            } else if (dy > -maxR * 0.30) {
                _sprintZoneVisible = NO;
                _sprintZoneHover = NO;
            }
        }
        if (_sprintZoneVisible) {
            CGPoint lockCenter = CGPointMake(_origin.x, _origin.y - 78.0 * MAX(0.5, _userScale));
            _sprintZoneHover = (hypot(pt.x - lockCenter.x, pt.y - lockCenter.y) <= 36.0);
        } else {
            _sprintZoneHover = NO;
        }
        [self updateSprintWidgetsAtOrigin:_origin];
    }

    if (dist > maxR) {
        // For the left stick while sliding up into the CoD Mobile sprint lock zone, keep _origin anchored
        if (!(_isLeftStick && _sprintZoneVisible && dy < 0)) {
            CGFloat excess = (dist - maxR) / sens;
            _origin.x += (dx / dist) * excess;
            _origin.y += (dy / dist) * excess;
            _ring.center = _origin;
            dx = (pt.x - _origin.x) * sens;
            dy = (pt.y - _origin.y) * sens;
        } else {
            dx = (dx / dist) * maxR;
            dy = (dy / dist) * maxR;
        }
        dist = maxR;
    }
    _knob.center = CGPointMake(_origin.x + dx / sens, _origin.y + dy / sens);

    CGFloat norm = dist / maxR;
    const CGFloat dead = 0.035;
    if (norm <= dead) {
        SetVAxis(_axisX, 0);
        SetVAxis(_axisY, 0);
        if (_isLeftStick && _holdingSprintClick && !_autoSprintLocked) {
            _holdingSprintClick = NO;
            SetVButton(_stickClick, false);
        }
        return;
    }
    CGFloat remapped = 0.18 + 0.82 * ((norm - dead) / (1.0 - dead));
    if (remapped > 1.0) remapped = 1.0;
    CGFloat ux = dx / dist;
    CGFloat uy = dy / dist;
    Sint16 vx = (Sint16)MAX(-32767, MIN(32767, (int)(ux * remapped * 32767.0)));
    Sint16 vy = (Sint16)MAX(-32767, MIN(32767, (int)(uy * remapped * 32767.0)));
    SetVAxis(_axisX, vx);
    SetVAxis(_axisY, vy);

    if (_isLeftStick) {
        BOOL wantSprintHold = (_sprintZoneVisible && uy < -0.75 && remapped >= 0.88);
        if (wantSprintHold && !_holdingSprintClick) {
            _holdingSprintClick = YES;
            SetVButton(_stickClick, true);
        } else if (!wantSprintHold && _holdingSprintClick && !_autoSprintLocked) {
            _holdingSprintClick = NO;
            SetVButton(_stickClick, false);
        }
    }
}

- (BOOL)pointInside:(CGPoint)point withEvent:(UIEvent*)event {
    if (_isLeftStick && _autoSprintLocked && !_sprintLockBadge.hidden) {
        CGRect lockHit = CGRectInset(_sprintLockBadge.frame, -12, -12);
        if (CGRectContainsPoint(lockHit, point)) return YES;
    }
    return [super pointInside:point withEvent:event];
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    (void)event;
    if (_activeTouch) return;
    _activeTouch = touches.anyObject;
    if (_editMode) {
        _lastDragPt = [_activeTouch locationInView:self.superview];
        if (_onEditSelect) _onEditSelect(self);
        return;
    }
    CGPoint pt = [_activeTouch locationInView:self];
    if (_isLeftStick && _autoSprintLocked) {
        // Tapping the auto-sprint lock indicator or touching the left stick cancels auto-sprint
        CGRect lockHit = CGRectInset(_sprintLockBadge.frame, -12, -12);
        [self cancelAutoSprint];
        if (CGRectContainsPoint(lockHit, pt)) {
            _activeTouch = nil;
            return;
        }
    }
    // CoD Mobile floating joystick: appears anywhere the thumb touches in the half-screen zone
    _origin = pt;
    _ring.center = _origin;
    _knob.center = _origin;
    [self applyVisualStyle];
    EnsureVirtualGamepad();
    [self applyPoint:pt];
}

- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    if (![touches containsObject:_activeTouch]) return;
    if (_editMode) {
        CGPoint cur = [_activeTouch locationInView:self.superview];
        CGPoint delta = CGPointMake(cur.x - _lastDragPt.x, cur.y - _lastDragPt.y);
        _lastDragPt = cur;
        if (_onEditDrag) _onEditDrag(self, delta);
        return;
    }
    NSArray<UITouch*>* coalesced = [event coalescedTouchesForTouch:_activeTouch];
    UITouch* latest = coalesced.lastObject ?: _activeTouch;
    [self applyPoint:[latest locationInView:self]];
}

- (void)resetStick {
    BOOL lockIt = (_isLeftStick && _sprintZoneVisible && _sprintZoneHover && !_editMode);
    _activeTouch = nil;
    _sprintZoneVisible = NO;
    _sprintZoneHover = NO;
    if (lockIt) {
        _autoSprintLocked = YES;
        if (!_holdingSprintClick) {
            _holdingSprintClick = YES;
            SetVButton(_stickClick, true);
        }
        SetVAxis(_axisX, 0);
        SetVAxis(_axisY, -32767);
        [self applyVisualStyle];
        [self setNeedsLayout];
        return;
    }
    _autoSprintLocked = NO;
    SetVAxis(_axisX, 0);
    SetVAxis(_axisY, 0);
    if (_isLeftStick) {
        if (_holdingSprintClick) {
            _holdingSprintClick = NO;
            SetVButton(_stickClick, false);
        }
    } else {
        SetVButton(_stickClick, false);
    }
    [self applyVisualStyle];
    [self setNeedsLayout];
}

- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    (void)event;
    if ([touches containsObject:_activeTouch]) [self resetStick];
}

- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    (void)event;
    if ([touches containsObject:_activeTouch]) {
        _sprintZoneVisible = NO;
        _sprintZoneHover = NO;
        [self resetStick];
    }
}
@end

@interface BF3TouchOverlayView : UIView
- (void)refreshHardwareControllerState;
- (void)updatePerfStats;
@end

@implementation BF3TouchOverlayView {
    UIView* _controlsContainer;
    UIButton* _toggleButton;
    UIButton* _editLayoutButton;
    UIButton* _scaleButton;
    UIButton* _logButton;
    UILabel* _fpsBadge;
    UILabel* _mpScoreBadge;   // offline MP: "US 12 - RU 9  (75)", hidden outside MP
    UIView* _gfxMenuPanel;
    UIButton* _presetBtns[3];
    UIButton* _optBtns[5][3];
    UIButton* _aaBtns[4];
    UIButton* _adsModeBtns[2];
    UISlider* _sensSlider;
    UILabel*  _sensValLabel;
    UIButton* _fpsToggleBtn;
    UILabel* _gfxSummaryLabel;

    UIView*   _editorPanel;
    UILabel*  _editorTitleLabel;
    UIButton* _editorHideBtn;
    UISlider* _editorSizeSlider;
    UILabel*  _editorSizeValLabel;
    UISlider* _editorAlphaSlider;
    UILabel*  _editorAlphaValLabel;
    UIView*   _selectedControl;
    BOOL      _editMode;

    BF3StickZone* _leftStick;
    BF3StickZone* _rightStick;
    BF3PadButton *_btnA, *_btnB, *_btnX, *_btnY;
    BF3PadButton *_btnLB, *_btnLT, *_btnRB, *_btnRT;
    BF3PadButton *_btnAdsFire, *_btnFire, *_btnFireLeft, *_btnAds;
    BF3PadButton *_btnL3, *_btnR3;
    BF3PadButton *_btnStart, *_btnBack;
    BF3PadButton *_dUp, *_dDown, *_dLeft, *_dRight;
    NSArray<UIView*>* _allCustomizableControls;
    BOOL _manualOverride;
    BOOL _controlsVisible;
    BOOL _showFpsHud;
    BOOL _restartNeeded;
    int  _pendingPreset;
    int  _pendingOpts[5];
    int  _pendingAa;
    CGSize _lastLayoutSize;
}

- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        self.multipleTouchEnabled = YES;
        self.backgroundColor = UIColor.clearColor;

        _controlsContainer = [[UIView alloc] initWithFrame:self.bounds];
        _controlsContainer.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        _controlsContainer.multipleTouchEnabled = YES;
        [self addSubview:_controlsContainer];

        _leftStick = [[BF3StickZone alloc] initWithId:@"stick_left"
                                                 name:@"JOYSTICK GAUCHE (DÉPLACEMENT)"
                                                axisX:SDL_GAMEPAD_AXIS_LEFTX
                                                axisY:SDL_GAMEPAD_AXIS_LEFTY
                                                click:SDL_GAMEPAD_BUTTON_LEFT_STICK
                                          isLeftStick:YES];
        _rightStick = [[BF3StickZone alloc] initWithId:@"stick_right"
                                                  name:@"JOYSTICK DROIT (CAMÉRA)"
                                                 axisX:SDL_GAMEPAD_AXIS_RIGHTX
                                                 axisY:SDL_GAMEPAD_AXIS_RIGHTY
                                                 click:SDL_GAMEPAD_BUTTON_RIGHT_STICK
                                           isLeftStick:NO];
        [_controlsContainer addSubview:_leftStick];
        [_controlsContainer addSubview:_rightStick];

        UIColor* orange = [UIColor colorWithRed:1.0 green:0.55 blue:0.15 alpha:0.75];
        UIColor* redGold = [UIColor colorWithRed:1.0 green:0.32 blue:0.12 alpha:0.92];
        UIColor* cyanAcc = [UIColor colorWithRed:0.35 green:0.85 blue:1.0 alpha:0.65];

        _btnA = [[BF3PadButton alloc] initWithId:@"btn_a" title:@"SAUT\n(A)" name:@"SAUTER (A)" button:SDL_GAMEPAD_BUTTON_SOUTH trigger:-1 trigger2:-1 accent:orange];
        _btnB = [[BF3PadButton alloc] initWithId:@"btn_b" title:@"BAISSER\n(B)" name:@"S'ACCROUPIR / COUCHER (B)" button:SDL_GAMEPAD_BUTTON_EAST  trigger:-1 trigger2:-1 accent:nil];
        _btnX = [[BF3PadButton alloc] initWithId:@"btn_x" title:@"RECH\n(X)" name:@"RECHARGER / INTERAGIR (X)" button:SDL_GAMEPAD_BUTTON_WEST  trigger:-1 trigger2:-1 accent:nil];
        _btnY = [[BF3PadButton alloc] initWithId:@"btn_y" title:@"ARME\n(Y)" name:@"CHANGER D'ARME (Y)" button:SDL_GAMEPAD_BUTTON_NORTH trigger:-1 trigger2:-1 accent:nil];

        _btnLT = [[BF3PadButton alloc] initWithId:@"btn_lt" title:@"LT" name:@"GÂCHETTE LT" button:-1 trigger:SDL_GAMEPAD_AXIS_LEFT_TRIGGER trigger2:-1 accent:orange];
        _btnLB = [[BF3PadButton alloc] initWithId:@"btn_lb" title:@"GREN\n(LB)" name:@"GRENADE (LB)" button:SDL_GAMEPAD_BUTTON_LEFT_SHOULDER trigger:-1 trigger2:-1 accent:nil];
        _btnRT = [[BF3PadButton alloc] initWithId:@"btn_rt" title:@"RT" name:@"GÂCHETTE RT" button:-1 trigger:SDL_GAMEPAD_AXIS_RIGHT_TRIGGER trigger2:-1 accent:orange];
        _btnRB = [[BF3PadButton alloc] initWithId:@"btn_rb" title:@"SPOT\n(RB)" name:@"SPOT / ORDRE (RB)" button:SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER trigger:-1 trigger2:-1 accent:nil];

        _btnAdsFire = [[BF3PadButton alloc] initWithId:@"btn_ads_fire"
                                                 title:@"VISER\n+TIR"
                                                  name:@"VISER + TIRER (1 APPUI)"
                                                button:-1
                                               trigger:SDL_GAMEPAD_AXIS_LEFT_TRIGGER
                                              trigger2:SDL_GAMEPAD_AXIS_RIGHT_TRIGGER
                                                accent:redGold];
        _btnAdsFire.lookAxisX = SDL_GAMEPAD_AXIS_RIGHTX;
        _btnAdsFire.lookAxisY = SDL_GAMEPAD_AXIS_RIGHTY;

        _btnAds = [[BF3PadButton alloc] initWithId:@"btn_ads" title:@"VISER" name:@"VISER (BASCULER / MAINTENIR)" button:-1 trigger:SDL_GAMEPAD_AXIS_LEFT_TRIGGER trigger2:-1 accent:cyanAcc];
        _btnAds.isAdsToggleButton = YES;

        _btnFire = [[BF3PadButton alloc] initWithId:@"btn_fire" title:@"TIRER" name:@"GROS BOUTON TIRER (DROITE)" button:-1 trigger:SDL_GAMEPAD_AXIS_RIGHT_TRIGGER trigger2:-1 accent:orange];
        _btnFire.lookAxisX = SDL_GAMEPAD_AXIS_RIGHTX;
        _btnFire.lookAxisY = SDL_GAMEPAD_AXIS_RIGHTY;

        _btnFireLeft = [[BF3PadButton alloc] initWithId:@"btn_fire_left" title:@"TIRER" name:@"BOUTON TIRER (GAUCHE)" button:-1 trigger:SDL_GAMEPAD_AXIS_RIGHT_TRIGGER trigger2:-1 accent:orange];

        _btnL3 = [[BF3PadButton alloc] initWithId:@"btn_l3" title:@"SPRINT\n(L3)" name:@"SPRINT / CLIC STICK GAUCHE (L3)" button:SDL_GAMEPAD_BUTTON_LEFT_STICK trigger:-1 trigger2:-1 accent:nil];
        _btnR3 = [[BF3PadButton alloc] initWithId:@"btn_r3" title:@"MÊLÉE\n(R3)" name:@"MÊLÉE COUTEAU (R3)" button:SDL_GAMEPAD_BUTTON_RIGHT_STICK trigger:-1 trigger2:-1 accent:nil];

        _btnStart = [[BF3PadButton alloc] initWithId:@"btn_start" title:@"START" name:@"START (PAUSE)" button:SDL_GAMEPAD_BUTTON_START trigger:-1 trigger2:-1 accent:orange];
        _btnBack  = [[BF3PadButton alloc] initWithId:@"btn_back"  title:@"BACK"  name:@"BACK (OBJECTIFS)" button:SDL_GAMEPAD_BUTTON_BACK  trigger:-1 trigger2:-1 accent:nil];

        _dUp    = [[BF3PadButton alloc] initWithId:@"dpad_up"    title:@"▲" name:@"CROIX HAUT (LAMPE/LASER)" button:SDL_GAMEPAD_BUTTON_DPAD_UP    trigger:-1 trigger2:-1 accent:nil];
        _dDown  = [[BF3PadButton alloc] initWithId:@"dpad_down"  title:@"▼" name:@"CROIX BAS (CADENCE)" button:SDL_GAMEPAD_BUTTON_DPAD_DOWN  trigger:-1 trigger2:-1 accent:nil];
        _dLeft  = [[BF3PadButton alloc] initWithId:@"dpad_left"  title:@"◀" name:@"CROIX GAUCHE (GADGET 1)" button:SDL_GAMEPAD_BUTTON_DPAD_LEFT  trigger:-1 trigger2:-1 accent:nil];
        _dRight = [[BF3PadButton alloc] initWithId:@"dpad_right" title:@"▶" name:@"CROIX DROITE (GADGET 2)" button:SDL_GAMEPAD_BUTTON_DPAD_RIGHT trigger:-1 trigger2:-1 accent:nil];

        __weak typeof(self) weakSelf = self;
        dispatch_block_t cancelSprintBlock = ^{
            __strong typeof(weakSelf) strongSelf = weakSelf;
            if (strongSelf) [strongSelf->_leftStick cancelAutoSprint];
        };
        for (BF3PadButton* b in @[_btnAdsFire, _btnFire, _btnFireLeft, _btnAds, _btnLT, _btnRT]) {
            b.cancelsAutoSprint = YES;
            b.onPressAction = cancelSprintBlock;
        }

        NSArray<BF3PadButton*>* padButtons = @[
            _btnA, _btnB, _btnX, _btnY,
            _btnLT, _btnLB, _btnRT, _btnRB,
            _btnAdsFire, _btnAds, _btnFire, _btnFireLeft,
            _btnL3, _btnR3,
            _btnStart, _btnBack,
            _dUp, _dDown, _dLeft, _dRight
        ];
        for (BF3PadButton* b in padButtons) {
            [_controlsContainer addSubview:b];
        }

        NSMutableArray<UIView*>* all = [NSMutableArray arrayWithObjects:_leftStick, _rightStick, nil];
        [all addObjectsFromArray:padButtons];
        _allCustomizableControls = [all copy];

        BF3ControlEditTapBlock selectBlk = ^(UIView* ctrl) {
            __strong typeof(weakSelf) strongSelf = weakSelf;
            if (strongSelf) [strongSelf selectControlForEdit:ctrl];
        };
        BF3ControlEditDragBlock dragBlk = ^(UIView* ctrl, CGPoint delta) {
            __strong typeof(weakSelf) strongSelf = weakSelf;
            if (strongSelf) [strongSelf dragControlInEdit:ctrl delta:delta];
        };
        _leftStick.onEditSelect = selectBlk;
        _leftStick.onEditDrag = dragBlk;
        _rightStick.onEditSelect = selectBlk;
        _rightStick.onEditDrag = dragBlk;
        for (BF3PadButton* b in padButtons) {
            b.onEditSelect = selectBlk;
            b.onEditDrag = dragBlk;
        }

        _toggleButton = [UIButton buttonWithType:UIButtonTypeSystem];
        [_toggleButton setTitle:@"PAD" forState:UIControlStateNormal];
        [_toggleButton setTitleColor:[UIColor colorWithWhite:1.0 alpha:0.75] forState:UIControlStateNormal];
        _toggleButton.titleLabel.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
        _toggleButton.backgroundColor = [UIColor colorWithWhite:0.05 alpha:0.42];
        _toggleButton.layer.cornerRadius = 11;
        _toggleButton.layer.borderWidth = 1;
        _toggleButton.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.2].CGColor;
        [_toggleButton addTarget:self action:@selector(togglePad) forControlEvents:UIControlEventTouchDown];
        [self addSubview:_toggleButton];

        _editLayoutButton = [UIButton buttonWithType:UIButtonTypeSystem];
        [_editLayoutButton setTitle:@"CONTRÔLES" forState:UIControlStateNormal];
        [_editLayoutButton setTitleColor:[UIColor colorWithRed:0.35 green:0.95 blue:0.62 alpha:0.95] forState:UIControlStateNormal];
        _editLayoutButton.titleLabel.font = [UIFont systemFontOfSize:9.5 weight:UIFontWeightBold];
        _editLayoutButton.backgroundColor = [UIColor colorWithWhite:0.05 alpha:0.48];
        _editLayoutButton.layer.cornerRadius = 11;
        _editLayoutButton.layer.borderWidth = 1;
        _editLayoutButton.layer.borderColor = [UIColor colorWithRed:0.35 green:0.95 blue:0.62 alpha:0.38].CGColor;
        [_editLayoutButton addTarget:self action:@selector(toggleEditLayoutMode) forControlEvents:UIControlEventTouchDown];
        [self addSubview:_editLayoutButton];

        _fpsBadge = [[UILabel alloc] initWithFrame:CGRectZero];
        _fpsBadge.text = @"BOOT · INIT VULKAN";
        _fpsBadge.textColor = [UIColor colorWithRed:0.45 green:0.92 blue:1.00 alpha:0.96];
        _fpsBadge.font = [UIFont monospacedDigitSystemFontOfSize:10.5 weight:UIFontWeightBold];
        _fpsBadge.adjustsFontSizeToFitWidth = YES;
        _fpsBadge.minimumScaleFactor = 0.72;
        _fpsBadge.textAlignment = NSTextAlignmentCenter;
        _fpsBadge.backgroundColor = [UIColor colorWithWhite:0.04 alpha:0.58];
        _fpsBadge.layer.cornerRadius = 11;
        _fpsBadge.layer.masksToBounds = YES;
        _fpsBadge.layer.borderWidth = 1;
        _fpsBadge.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.18].CGColor;
        _fpsBadge.userInteractionEnabled = NO;
        _showFpsHud = YES;
        [NSUserDefaults.standardUserDefaults setBool:YES forKey:@"bf3_show_fps"];
        _fpsBadge.hidden = NO;
        [self addSubview:_fpsBadge];
        if (bf3_mp_session_active()) {
            _mpScoreBadge = [[UILabel alloc] initWithFrame:CGRectZero];
            _mpScoreBadge.textColor = UIColor.whiteColor;
            _mpScoreBadge.font = [UIFont monospacedDigitSystemFontOfSize:12 weight:UIFontWeightHeavy];
            _mpScoreBadge.textAlignment = NSTextAlignmentCenter;
            _mpScoreBadge.backgroundColor = [UIColor colorWithWhite:0.04 alpha:0.58];
            _mpScoreBadge.layer.cornerRadius = 11;
            _mpScoreBadge.layer.masksToBounds = YES;
            _mpScoreBadge.userInteractionEnabled = NO;
            _mpScoreBadge.hidden = YES;
            [self addSubview:_mpScoreBadge];
        }

        _scaleButton = [UIButton buttonWithType:UIButtonTypeSystem];
        [_scaleButton setTitle:@"GFX ▾" forState:UIControlStateNormal];
        [_scaleButton setTitleColor:[UIColor colorWithRed:0.45 green:0.88 blue:1.0 alpha:0.95] forState:UIControlStateNormal];
        _scaleButton.titleLabel.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
        _scaleButton.backgroundColor = [UIColor colorWithWhite:0.05 alpha:0.48];
        _scaleButton.layer.cornerRadius = 11;
        _scaleButton.layer.borderWidth = 1;
        _scaleButton.layer.borderColor = [UIColor colorWithRed:0.45 green:0.88 blue:1.0 alpha:0.35].CGColor;
        [_scaleButton addTarget:self action:@selector(toggleGfxMenu) forControlEvents:UIControlEventTouchDown];
        [self addSubview:_scaleButton];

        _logButton = [UIButton buttonWithType:UIButtonTypeSystem];
        [_logButton setTitle:@"LOG" forState:UIControlStateNormal];
        [_logButton setTitleColor:[UIColor colorWithRed:1.0 green:0.72 blue:0.28 alpha:0.90] forState:UIControlStateNormal];
        _logButton.titleLabel.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
        _logButton.backgroundColor = [UIColor colorWithWhite:0.05 alpha:0.42];
        _logButton.layer.cornerRadius = 11;
        _logButton.layer.borderWidth = 1;
        _logButton.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.22].CGColor;
        [_logButton addTarget:self action:@selector(exportDiagnosticLog) forControlEvents:UIControlEventTouchDown];
        [self addSubview:_logButton];

        [self loadPendingGfxSettingsFromDefaults];
        [self buildGfxMenuPanel];
        [self buildEditorPanel];
        [self refreshGfxMenuSelection];

        BOOL hasHW = GCController.controllers.count > 0;
        _controlsVisible = !hasHW;
        _controlsContainer.hidden = !_controlsVisible;
        if (_controlsVisible) EnsureVirtualGamepad();
    }
    return self;
}

- (void)togglePad {
    if (_editMode) [self toggleEditLayoutMode];
    _manualOverride = YES;
    _controlsVisible = !_controlsVisible;
    _controlsContainer.hidden = !_controlsVisible;
    if (_controlsVisible) EnsureVirtualGamepad();
}

- (void)buildGfxMenuPanel {
    _gfxMenuPanel = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 320, 360)];
    _gfxMenuPanel.backgroundColor = [UIColor colorWithRed:0.05 green:0.07 blue:0.10 alpha:0.94];
    _gfxMenuPanel.layer.cornerRadius = 14;
    _gfxMenuPanel.layer.borderWidth = 1.2;
    _gfxMenuPanel.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.22].CGColor;
    _gfxMenuPanel.hidden = YES;
    [self addSubview:_gfxMenuPanel];

    UILabel* hdr = [[UILabel alloc] initWithFrame:CGRectMake(14, 10, 218, 16)];
    hdr.text = @"RÉGLAGES GRAPHIQUES & TACTILES";
    hdr.font = [UIFont systemFontOfSize:10.5 weight:UIFontWeightHeavy];
    hdr.textColor = [UIColor colorWithRed:1.0 green:0.58 blue:0.16 alpha:1.0];
    [_gfxMenuPanel addSubview:hdr];

    _fpsToggleBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    _fpsToggleBtn.frame = CGRectMake(234, 8, 74, 22);
    _fpsToggleBtn.titleLabel.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
    _fpsToggleBtn.layer.cornerRadius = 8;
    _fpsToggleBtn.layer.borderWidth = 1;
    [_fpsToggleBtn addTarget:self action:@selector(toggleFpsHud) forControlEvents:UIControlEventTouchDown];
    [_gfxMenuPanel addSubview:_fpsToggleBtn];

    NSArray<NSString*>* pTitles = @[@"LOW", @"MEDIUM", @"HIGH"];
    for (int i = 0; i < 3; i++) {
        UIButton* b = [UIButton buttonWithType:UIButtonTypeSystem];
        b.frame = CGRectMake(14 + i * 99, 32, 94, 24);
        b.tag = i;
        [b setTitle:pTitles[i] forState:UIControlStateNormal];
        b.titleLabel.font = [UIFont systemFontOfSize:11 weight:UIFontWeightBold];
        b.layer.cornerRadius = 8;
        b.layer.borderWidth = 1.2;
        [b addTarget:self action:@selector(selectPresetButton:) forControlEvents:UIControlEventTouchDown];
        [_gfxMenuPanel addSubview:b];
        _presetBtns[i] = b;
    }

    NSArray<NSString*>* rowNames = @[@"OMBRES", @"POST-FX", @"PARTICULES", @"DISTANCE", @"TEXTURES"];
    NSArray<NSString*>* lvlNames = @[@"LOW", @"MED", @"HIGH"];
    for (int r = 0; r < 5; r++) {
        CGFloat y = 60.0 + r * 24.0;
        UILabel* lbl = [[UILabel alloc] initWithFrame:CGRectMake(14, y, 90, 20)];
        lbl.text = rowNames[r];
        lbl.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
        lbl.textColor = [UIColor colorWithWhite:0.78 alpha:1.0];
        [_gfxMenuPanel addSubview:lbl];

        for (int c = 0; c < 3; c++) {
            UIButton* b = [UIButton buttonWithType:UIButtonTypeSystem];
            b.frame = CGRectMake(106 + c * 68, y, 64, 20);
            b.tag = (r << 4) | c;
            [b setTitle:lvlNames[c] forState:UIControlStateNormal];
            b.titleLabel.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
            b.layer.cornerRadius = 6;
            b.layer.borderWidth = 1;
            [b addTarget:self action:@selector(selectOptionButton:) forControlEvents:UIControlEventTouchDown];
            [_gfxMenuPanel addSubview:b];
            _optBtns[r][c] = b;
        }
    }

    // Anti-Aliasing row (applied live in real-time without restart): OFF, FXAA, SMAA, TAA
    UILabel* aaLbl = [[UILabel alloc] initWithFrame:CGRectMake(14, 182, 90, 20)];
    aaLbl.text = @"ANTI-ALIAS";
    aaLbl.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
    aaLbl.textColor = [UIColor colorWithWhite:0.78 alpha:1.0];
    [_gfxMenuPanel addSubview:aaLbl];

    NSArray<NSString*>* aaNames = @[@"OFF", @"FXAA", @"SMAA", @"TAA"];
    for (int a = 0; a < 4; a++) {
        UIButton* b = [UIButton buttonWithType:UIButtonTypeSystem];
        b.frame = CGRectMake(106 + a * 51, 182, 48, 20);
        b.tag = a;
        [b setTitle:aaNames[a] forState:UIControlStateNormal];
        b.titleLabel.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
        b.layer.cornerRadius = 6;
        b.layer.borderWidth = 1;
        [b addTarget:self action:@selector(selectAaButton:) forControlEvents:UIControlEventTouchDown];
        [_gfxMenuPanel addSubview:b];
        _aaBtns[a] = b;
    }

    // ADS Mode row: BASCULER (Toggle, default) vs MAINTENIR (Hold)
    UILabel* adsLbl = [[UILabel alloc] initWithFrame:CGRectMake(14, 208, 90, 20)];
    adsLbl.text = @"MODE VISER";
    adsLbl.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
    adsLbl.textColor = [UIColor colorWithWhite:0.78 alpha:1.0];
    [_gfxMenuPanel addSubview:adsLbl];

    NSArray<NSString*>* adsModes = @[@"BASCULER", @"MAINTENIR"];
    for (int m = 0; m < 2; m++) {
        UIButton* b = [UIButton buttonWithType:UIButtonTypeSystem];
        b.frame = CGRectMake(106 + m * 102, 208, 98, 20);
        b.tag = m;
        [b setTitle:adsModes[m] forState:UIControlStateNormal];
        b.titleLabel.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
        b.layer.cornerRadius = 6;
        b.layer.borderWidth = 1;
        [b addTarget:self action:@selector(selectAdsModeButton:) forControlEvents:UIControlEventTouchDown];
        [_gfxMenuPanel addSubview:b];
        _adsModeBtns[m] = b;
    }

    // Look Sensitivity Slider (25% .. 250%)
    UILabel* sensLbl = [[UILabel alloc] initWithFrame:CGRectMake(14, 234, 90, 22)];
    sensLbl.text = @"SENSIBILITÉ";
    sensLbl.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
    sensLbl.textColor = [UIColor colorWithWhite:0.78 alpha:1.0];
    [_gfxMenuPanel addSubview:sensLbl];

    _sensSlider = [[UISlider alloc] initWithFrame:CGRectMake(106, 232, 154, 26)];
    _sensSlider.minimumValue = 0.25f;
    _sensSlider.maximumValue = 2.50f;
    _sensSlider.value = g_lookSensitivity;
    [_sensSlider addTarget:self action:@selector(lookSensitivityChanged:) forControlEvents:UIControlEventValueChanged];
    [_gfxMenuPanel addSubview:_sensSlider];

    _sensValLabel = [[UILabel alloc] initWithFrame:CGRectMake(262, 234, 44, 22)];
    _sensValLabel.text = [NSString stringWithFormat:@"%.0f%%", g_lookSensitivity * 100.0f];
    _sensValLabel.font = [UIFont monospacedDigitSystemFontOfSize:10 weight:UIFontWeightBold];
    _sensValLabel.textColor = UIColor.whiteColor;
    _sensValLabel.textAlignment = NSTextAlignmentRight;
    [_gfxMenuPanel addSubview:_sensValLabel];

    UIButton* editCtrlBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    editCtrlBtn.frame = CGRectMake(14, 264, 292, 26);
    [editCtrlBtn setTitle:@"🎮 MODIFIER LES CONTRÔLES TACTILES" forState:UIControlStateNormal];
    [editCtrlBtn setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    editCtrlBtn.titleLabel.font = [UIFont systemFontOfSize:10.5 weight:UIFontWeightHeavy];
    editCtrlBtn.backgroundColor = [UIColor colorWithRed:0.16 green:0.58 blue:0.36 alpha:0.88];
    editCtrlBtn.layer.cornerRadius = 8;
    editCtrlBtn.layer.borderWidth = 1.2;
    editCtrlBtn.layer.borderColor = [UIColor colorWithRed:0.45 green:0.95 blue:0.65 alpha:1.0].CGColor;
    [editCtrlBtn addTarget:self action:@selector(openEditorFromGfxMenu) forControlEvents:UIControlEventTouchUpInside];
    [_gfxMenuPanel addSubview:editCtrlBtn];

    if (bf3_mp_session_active()) {
        CGRect pf = _gfxMenuPanel.frame;
        pf.size.height += 38;
        _gfxMenuPanel.frame = pf;
        UIButton* quitBtn = [UIButton buttonWithType:UIButtonTypeSystem];
        quitBtn.frame = CGRectMake(14, 356, 292, 28);
        [quitBtn setTitle:@"QUITTER LA PARTIE (MENU PRINCIPAL)" forState:UIControlStateNormal];
        [quitBtn setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
        quitBtn.titleLabel.font = [UIFont systemFontOfSize:10.5 weight:UIFontWeightHeavy];
        quitBtn.backgroundColor = [UIColor colorWithRed:0.62 green:0.16 blue:0.14 alpha:0.9];
        quitBtn.layer.cornerRadius = 8;
        [quitBtn addTarget:self action:@selector(quitMultiplayerMatch) forControlEvents:UIControlEventTouchUpInside];
        [_gfxMenuPanel addSubview:quitBtn];
    }

    _gfxSummaryLabel = [[UILabel alloc] initWithFrame:CGRectMake(14, 294, 292, 58)];
    _gfxSummaryLabel.numberOfLines = 4;
    _gfxSummaryLabel.font = [UIFont monospacedSystemFontOfSize:9.0 weight:UIFontWeightMedium];
    _gfxSummaryLabel.textColor = [UIColor colorWithWhite:0.88 alpha:0.95];
    [_gfxMenuPanel addSubview:_gfxSummaryLabel];
}

- (void)quitMultiplayerMatch {
    _gfxMenuPanel.hidden = YES;
    bf3_mp_request_main_menu();
}

- (void)openEditorFromGfxMenu {
    _gfxMenuPanel.hidden = YES;
    if (!_editMode) [self toggleEditLayoutMode];
}

- (void)buildEditorPanel {
    _editorPanel = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 360, 128)];
    _editorPanel.backgroundColor = [UIColor colorWithRed:0.05 green:0.08 blue:0.12 alpha:0.94];
    _editorPanel.layer.cornerRadius = 14;
    _editorPanel.layer.borderWidth = 1.4;
    _editorPanel.layer.borderColor = [UIColor colorWithRed:0.30 green:0.92 blue:0.58 alpha:0.85].CGColor;
    _editorPanel.hidden = YES;
    [self addSubview:_editorPanel];

    _editorTitleLabel = [[UILabel alloc] initWithFrame:CGRectMake(12, 8, 232, 18)];
    _editorTitleLabel.text = @"TOUCHER UN CONTRÔLE POUR L'ÉDITER";
    _editorTitleLabel.font = [UIFont systemFontOfSize:10.5 weight:UIFontWeightHeavy];
    _editorTitleLabel.textColor = [UIColor colorWithRed:0.35 green:0.96 blue:0.62 alpha:1.0];
    [_editorPanel addSubview:_editorTitleLabel];

    _editorHideBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    _editorHideBtn.frame = CGRectMake(250, 6, 98, 24);
    _editorHideBtn.titleLabel.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
    _editorHideBtn.layer.cornerRadius = 7;
    _editorHideBtn.layer.borderWidth = 1;
    [_editorHideBtn addTarget:self action:@selector(toggleSelectedControlHidden) forControlEvents:UIControlEventTouchUpInside];
    [_editorPanel addSubview:_editorHideBtn];

    UILabel* szLbl = [[UILabel alloc] initWithFrame:CGRectMake(12, 36, 56, 22)];
    szLbl.text = @"TAILLE";
    szLbl.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
    szLbl.textColor = [UIColor colorWithWhite:0.85 alpha:1.0];
    [_editorPanel addSubview:szLbl];

    _editorSizeSlider = [[UISlider alloc] initWithFrame:CGRectMake(72, 34, 224, 26)];
    _editorSizeSlider.minimumValue = 0.50f;
    _editorSizeSlider.maximumValue = 1.85f;
    _editorSizeSlider.value = 1.0f;
    [_editorSizeSlider addTarget:self action:@selector(editorSizeChanged:) forControlEvents:UIControlEventValueChanged];
    [_editorPanel addSubview:_editorSizeSlider];

    _editorSizeValLabel = [[UILabel alloc] initWithFrame:CGRectMake(302, 36, 48, 22)];
    _editorSizeValLabel.text = @"100%";
    _editorSizeValLabel.font = [UIFont monospacedDigitSystemFontOfSize:10.5 weight:UIFontWeightBold];
    _editorSizeValLabel.textColor = UIColor.whiteColor;
    _editorSizeValLabel.textAlignment = NSTextAlignmentRight;
    [_editorPanel addSubview:_editorSizeValLabel];

    UILabel* opLbl = [[UILabel alloc] initWithFrame:CGRectMake(12, 64, 56, 22)];
    opLbl.text = @"OPACITÉ";
    opLbl.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
    opLbl.textColor = [UIColor colorWithWhite:0.85 alpha:1.0];
    [_editorPanel addSubview:opLbl];

    _editorAlphaSlider = [[UISlider alloc] initWithFrame:CGRectMake(72, 62, 224, 26)];
    _editorAlphaSlider.minimumValue = 0.15f;
    _editorAlphaSlider.maximumValue = 1.00f;
    _editorAlphaSlider.value = 0.78f;
    [_editorAlphaSlider addTarget:self action:@selector(editorAlphaChanged:) forControlEvents:UIControlEventValueChanged];
    [_editorPanel addSubview:_editorAlphaSlider];

    _editorAlphaValLabel = [[UILabel alloc] initWithFrame:CGRectMake(302, 64, 48, 22)];
    _editorAlphaValLabel.text = @"78%";
    _editorAlphaValLabel.font = [UIFont monospacedDigitSystemFontOfSize:10.5 weight:UIFontWeightBold];
    _editorAlphaValLabel.textColor = UIColor.whiteColor;
    _editorAlphaValLabel.textAlignment = NSTextAlignmentRight;
    [_editorPanel addSubview:_editorAlphaValLabel];

    UIButton* resetBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    resetBtn.frame = CGRectMake(12, 94, 158, 26);
    [resetBtn setTitle:@"↺ RÉINITIALISER" forState:UIControlStateNormal];
    [resetBtn setTitleColor:[UIColor colorWithRed:1.0 green:0.65 blue:0.25 alpha:1.0] forState:UIControlStateNormal];
    resetBtn.titleLabel.font = [UIFont systemFontOfSize:10.5 weight:UIFontWeightHeavy];
    resetBtn.backgroundColor = [UIColor colorWithWhite:0.14 alpha:0.85];
    resetBtn.layer.cornerRadius = 8;
    resetBtn.layer.borderWidth = 1;
    resetBtn.layer.borderColor = [UIColor colorWithRed:1.0 green:0.65 blue:0.25 alpha:0.55].CGColor;
    [resetBtn addTarget:self action:@selector(resetTouchControlsLayout) forControlEvents:UIControlEventTouchUpInside];
    [_editorPanel addSubview:resetBtn];

    UIButton* doneBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    doneBtn.frame = CGRectMake(182, 94, 166, 26);
    [doneBtn setTitle:@"✓ TERMINER & SAUVER" forState:UIControlStateNormal];
    [doneBtn setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    doneBtn.titleLabel.font = [UIFont systemFontOfSize:10.5 weight:UIFontWeightHeavy];
    doneBtn.backgroundColor = [UIColor colorWithRed:0.16 green:0.62 blue:0.38 alpha:0.92];
    doneBtn.layer.cornerRadius = 8;
    doneBtn.layer.borderWidth = 1;
    doneBtn.layer.borderColor = [UIColor colorWithRed:0.45 green:0.95 blue:0.65 alpha:0.9].CGColor;
    [doneBtn addTarget:self action:@selector(toggleEditLayoutMode) forControlEvents:UIControlEventTouchUpInside];
    [_editorPanel addSubview:doneBtn];
}

- (NSString*)controlIdOf:(UIView*)v {
    if ([v isKindOfClass:[BF3PadButton class]]) return ((BF3PadButton*)v).controlId;
    if ([v isKindOfClass:[BF3StickZone class]]) return ((BF3StickZone*)v).controlId;
    return @"";
}

- (NSString*)displayNameOf:(UIView*)v {
    if ([v isKindOfClass:[BF3PadButton class]]) return ((BF3PadButton*)v).displayName;
    if ([v isKindOfClass:[BF3StickZone class]]) return ((BF3StickZone*)v).displayName;
    return @"CONTRÔLE";
}

- (void)applyControlGeometry:(UIView*)v inSize:(CGSize)sz {
    if (sz.width <= 1.0 || sz.height <= 1.0) return;
    CGPoint nc;
    CGSize baseSz;
    CGFloat sc = 1.0;
    if ([v isKindOfClass:[BF3PadButton class]]) {
        BF3PadButton* b = (BF3PadButton*)v;
        nc = b.normCenter;
        baseSz = b.baseSize;
        sc = MAX(0.5, MIN(1.85, b.userScale));
        CGFloat bw = baseSz.width * sc;
        CGFloat bh = baseSz.height * sc;
        CGFloat cx = MIN(MAX(bw * 0.5, nc.x * sz.width), sz.width - bw * 0.5);
        CGFloat cy = MIN(MAX(bh * 0.5, nc.y * sz.height), sz.height - bh * 0.5);
        b.frame = CGRectMake(cx - bw * 0.5, cy - bh * 0.5, bw, bh);
        [b applyVisualStyle];
    } else if ([v isKindOfClass:[BF3StickZone class]]) {
        BF3StickZone* s = (BF3StickZone*)v;
        nc = s.normCenter;
        baseSz = s.baseSize;
        sc = MAX(0.5, MIN(1.85, s.userScale));
        CGFloat cx = MIN(MAX(56.0, nc.x * sz.width), sz.width - 56.0);
        CGFloat cy = MIN(MAX(56.0, nc.y * sz.height), sz.height - 56.0);
        if (_editMode) {
            CGFloat bw = baseSz.width;
            CGFloat bh = baseSz.height;
            s.frame = CGRectMake(cx - bw * 0.5, cy - bh * 0.5, bw, bh);
            s.homeCenter = CGPointMake(bw * 0.5, bh * 0.5);
        } else if (s.isLeftStick) {
            // Entire LEFT half of the screen is the floating movement joystick zone
            s.frame = CGRectMake(0.0, 0.0, sz.width * 0.5, sz.height);
            s.homeCenter = CGPointMake(MIN(cx, sz.width * 0.5 - 48.0), cy);
        } else {
            // Entire RIGHT half of the screen is the camera look zone
            s.frame = CGRectMake(sz.width * 0.5, 0.0, sz.width * 0.5, sz.height);
            s.homeCenter = CGPointMake(MAX(48.0, cx - sz.width * 0.5), cy);
        }
        [s applyVisualStyle];
        [s setNeedsLayout];
    }
}

- (void)assignDefaultTouchLayoutForSize:(CGSize)sz {
    if (sz.width <= 1.0 || sz.height <= 1.0) return;
    const UIEdgeInsets safe = self.safeAreaInsets;
    const CGFloat left = MAX(safe.left, 22.0);
    const CGFloat right = sz.width - MAX(safe.right, 22.0);
    const CGFloat top = MAX(safe.top, 12.0);
    const CGFloat bottom = sz.height - MAX(safe.bottom, 12.0);
    const CGFloat w = sz.width;
    const CGFloat h = sz.height;

    void (^setBtn)(BF3PadButton*, CGFloat, CGFloat, CGFloat, CGFloat, CGFloat, BOOL) =
        ^(BF3PadButton* b, CGFloat cx, CGFloat cy, CGFloat bw, CGFloat bh, CGFloat op, BOOL hid) {
        b.baseSize = CGSizeMake(bw, bh);
        b.normCenter = CGPointMake(cx / w, cy / h);
        b.userScale = 1.0;
        b.userOpacity = op;
        b.userHidden = hid;
    };

    // Left half floating movement joystick & Right half camera look zone
    _leftStick.baseSize = CGSizeMake(156.0, 156.0);
    _leftStick.normCenter = CGPointMake((left + 76.0) / w, (bottom - 86.0) / h);
    _leftStick.userScale = 1.0;
    _leftStick.userOpacity = 0.78;
    _leftStick.userHidden = NO;

    _rightStick.baseSize = CGSizeMake(156.0, 156.0);
    _rightStick.normCenter = CGPointMake((right - 186.0) / w, (bottom - 86.0) / h);
    _rightStick.userScale = 1.0;
    _rightStick.userOpacity = 0.45;
    _rightStick.userHidden = NO;

    // Top Triggers & Bumpers (Grenade LB / Spot RB)
    setBtn(_btnLT, left + 36.0,        top + 26.0, 62.0, 34.0, 0.76, NO);
    setBtn(_btnLB, left + 106.0,       top + 26.0, 64.0, 36.0, 0.80, NO);
    setBtn(_btnRT, right - 36.0,       top + 26.0, 62.0, 34.0, 0.76, NO);
    setBtn(_btnRB, right - 106.0,      top + 26.0, 64.0, 36.0, 0.80, NO);

    // CoD Mobile Firing & Aiming layout:
    // - Big TIRER under right thumb + second TIRER on the left
    // - VISER on the right (Toggle/Hold)
    // - Priority 1 combined VISER + TIRER button
    const CGFloat abxyCx = right - 74.0;
    const CGFloat abxyCy = bottom - 72.0;
    setBtn(_btnFire,     abxyCx - 92.0,  abxyCy - 12.0,  72.0, 72.0, 0.90, NO);
    setBtn(_btnAdsFire,  abxyCx - 86.0,  abxyCy - 90.0,  66.0, 66.0, 0.92, NO);
    setBtn(_btnAds,      right - 40.0,   top + 84.0,     62.0, 48.0, 0.88, NO);
    setBtn(_btnFireLeft, left + 46.0,    bottom - 196.0, 60.0, 60.0, 0.86, NO);

    // Action Buttons: Sauter (A), S'accroupir/Coucher (B), Recharger/Interagir (X), Changer d'arme (Y)
    const CGFloat bs = 46.0;
    setBtn(_btnA, abxyCx,        abxyCy + 44.0, bs, bs, 0.82, NO);
    setBtn(_btnB, abxyCx + 48.0, abxyCy,        bs, bs, 0.82, NO);
    setBtn(_btnX, abxyCx - 42.0, abxyCy + 42.0, bs, bs, 0.82, NO);
    setBtn(_btnY, abxyCx,        abxyCy - 44.0, bs, bs, 0.82, NO);

    // Small D-Pad
    const CGFloat dCx = left + 206.0;
    const CGFloat dCy = bottom - 52.0;
    const CGFloat ds = 30.0;
    setBtn(_dUp,    dCx,        dCy - 26.0, ds, ds, 0.74, NO);
    setBtn(_dDown,  dCx,        dCy + 26.0, ds, ds, 0.74, NO);
    setBtn(_dLeft,  dCx - 26.0, dCy,        ds, ds, 0.74, NO);
    setBtn(_dRight, dCx + 26.0, dCy,        ds, ds, 0.74, NO);

    // Melee (R3), Sprint (L3) & small Start / Back
    setBtn(_btnL3,    left + 132.0,    bottom - 160.0, 46.0, 36.0, 0.76, NO);
    setBtn(_btnR3,    right - 112.0,   top + 84.0,     52.0, 40.0, 0.80, NO);
    setBtn(_btnBack,  w * 0.5 - 48.0,  top + 46.0,     56.0, 24.0, 0.72, NO);
    setBtn(_btnStart, w * 0.5 + 48.0,  top + 46.0,     58.0, 24.0, 0.72, NO);
}

- (void)loadTouchLayoutFromDefaultsForSize:(CGSize)sz {
    [self assignDefaultTouchLayoutForSize:sz];
    NSDictionary* saved = [NSUserDefaults.standardUserDefaults dictionaryForKey:@"bf3_touch_layout_v1"];
    if (![saved isKindOfClass:[NSDictionary class]]) return;
    for (UIView* v in _allCustomizableControls) {
        NSString* cid = [self controlIdOf:v];
        NSDictionary* entry = saved[cid];
        if (![entry isKindOfClass:[NSDictionary class]]) continue;
        CGFloat nx = [entry[@"nx"] doubleValue];
        CGFloat ny = [entry[@"ny"] doubleValue];
        CGFloat sc = [entry[@"scale"] doubleValue];
        CGFloat op = [entry[@"opacity"] doubleValue];
        BOOL hid   = [entry[@"hidden"] boolValue];
        if (nx > 0.01 && nx < 0.99 && ny > 0.01 && ny < 0.99) {
            if ([v isKindOfClass:[BF3PadButton class]]) {
                BF3PadButton* b = (BF3PadButton*)v;
                b.normCenter = CGPointMake(nx, ny);
                b.userScale = MAX(0.5, MIN(1.85, sc > 0.1 ? sc : 1.0));
                b.userOpacity = MAX(0.15, MIN(1.0, op > 0.05 ? op : 0.78));
                b.userHidden = hid;
            } else if ([v isKindOfClass:[BF3StickZone class]]) {
                BF3StickZone* s = (BF3StickZone*)v;
                s.normCenter = CGPointMake(nx, ny);
                s.userScale = MAX(0.5, MIN(1.85, sc > 0.1 ? sc : 1.0));
                s.userOpacity = MAX(0.15, MIN(1.0, op > 0.05 ? op : 0.75));
                s.userHidden = hid;
            }
        }
    }
}

- (void)saveTouchLayoutToDefaults {
    NSMutableDictionary* dict = [NSMutableDictionary dictionaryWithCapacity:_allCustomizableControls.count];
    for (UIView* v in _allCustomizableControls) {
        NSString* cid = [self controlIdOf:v];
        if (cid.length == 0) continue;
        if ([v isKindOfClass:[BF3PadButton class]]) {
            BF3PadButton* b = (BF3PadButton*)v;
            dict[cid] = @{
                @"nx": @(b.normCenter.x),
                @"ny": @(b.normCenter.y),
                @"scale": @(b.userScale),
                @"opacity": @(b.userOpacity),
                @"hidden": @(b.userHidden)
            };
        } else if ([v isKindOfClass:[BF3StickZone class]]) {
            BF3StickZone* s = (BF3StickZone*)v;
            dict[cid] = @{
                @"nx": @(s.normCenter.x),
                @"ny": @(s.normCenter.y),
                @"scale": @(s.userScale),
                @"opacity": @(s.userOpacity),
                @"hidden": @(s.userHidden)
            };
        }
    }
    [NSUserDefaults.standardUserDefaults setObject:dict forKey:@"bf3_touch_layout_v1"];
    [NSUserDefaults.standardUserDefaults synchronize];
}

- (void)toggleEditLayoutMode {
    _editMode = !_editMode;
    if (_editMode) {
        _gfxMenuPanel.hidden = YES;
        _manualOverride = YES;
        _controlsVisible = YES;
        _controlsContainer.hidden = NO;
        [_leftStick cancelAutoSprint];
    } else {
        [self saveTouchLayoutToDefaults];
    }
    _editorPanel.hidden = !_editMode;
    [_editLayoutButton setTitle:(_editMode ? @"✓ OK" : @"CONTRÔLES") forState:UIControlStateNormal];
    _editLayoutButton.backgroundColor = _editMode
        ? [UIColor colorWithRed:0.16 green:0.62 blue:0.38 alpha:0.90]
        : [UIColor colorWithWhite:0.05 alpha:0.48];
    for (UIView* v in _allCustomizableControls) {
        if ([v isKindOfClass:[BF3PadButton class]]) {
            ((BF3PadButton*)v).editMode = _editMode;
        } else if ([v isKindOfClass:[BF3StickZone class]]) {
            ((BF3StickZone*)v).editMode = _editMode;
        }
        [self applyControlGeometry:v inSize:self.bounds.size];
    }
    if (_editMode && !_selectedControl) {
        [self selectControlForEdit:_btnAdsFire];
    } else {
        [self refreshEditorInspector];
    }
}

- (void)selectControlForEdit:(UIView*)ctrl {
    _selectedControl = ctrl;
    for (UIView* v in _allCustomizableControls) {
        BOOL sel = (v == ctrl);
        if ([v isKindOfClass:[BF3PadButton class]]) {
            ((BF3PadButton*)v).editSelected = sel;
            [((BF3PadButton*)v) applyVisualStyle];
        } else if ([v isKindOfClass:[BF3StickZone class]]) {
            ((BF3StickZone*)v).editSelected = sel;
            [((BF3StickZone*)v) applyVisualStyle];
        }
    }
    [self refreshEditorInspector];
}

- (void)dragControlInEdit:(UIView*)ctrl delta:(CGPoint)delta {
    const CGSize sz = self.bounds.size;
    if (sz.width <= 1.0 || sz.height <= 1.0) return;
    CGPoint c = CGPointMake(ctrl.center.x + delta.x, ctrl.center.y + delta.y);
    c.x = MIN(MAX(22.0, c.x), sz.width - 22.0);
    c.y = MIN(MAX(22.0, c.y), sz.height - 22.0);
    CGPoint nc = CGPointMake(c.x / sz.width, c.y / sz.height);
    if ([ctrl isKindOfClass:[BF3PadButton class]]) {
        ((BF3PadButton*)ctrl).normCenter = nc;
    } else if ([ctrl isKindOfClass:[BF3StickZone class]]) {
        ((BF3StickZone*)ctrl).normCenter = nc;
    }
    [self applyControlGeometry:ctrl inSize:sz];
    [self saveTouchLayoutToDefaults];
}

- (void)refreshEditorInspector {
    if (!_selectedControl) return;
    _editorTitleLabel.text = [self displayNameOf:_selectedControl];
    CGFloat sc = 1.0, op = 0.78;
    BOOL hid = NO;
    if ([_selectedControl isKindOfClass:[BF3PadButton class]]) {
        BF3PadButton* b = (BF3PadButton*)_selectedControl;
        sc = b.userScale;
        op = b.userOpacity;
        hid = b.userHidden;
    } else if ([_selectedControl isKindOfClass:[BF3StickZone class]]) {
        BF3StickZone* s = (BF3StickZone*)_selectedControl;
        sc = s.userScale;
        op = s.userOpacity;
        hid = s.userHidden;
    }
    _editorSizeSlider.value = (float)sc;
    _editorSizeValLabel.text = [NSString stringWithFormat:@"%.0f%%", sc * 100.0];
    _editorAlphaSlider.value = (float)op;
    _editorAlphaValLabel.text = [NSString stringWithFormat:@"%.0f%%", op * 100.0];
    [_editorHideBtn setTitle:(hid ? @"👁 AFFICHER" : @"🚫 MASQUER") forState:UIControlStateNormal];
    _editorHideBtn.backgroundColor = hid
        ? [UIColor colorWithRed:0.65 green:0.18 blue:0.18 alpha:0.88]
        : [UIColor colorWithWhite:0.18 alpha:0.85];
    [_editorHideBtn setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    _editorHideBtn.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.28].CGColor;
}

- (void)toggleSelectedControlHidden {
    if (!_selectedControl) return;
    if ([_selectedControl isKindOfClass:[BF3PadButton class]]) {
        BF3PadButton* b = (BF3PadButton*)_selectedControl;
        b.userHidden = !b.userHidden;
        [b applyVisualStyle];
    } else if ([_selectedControl isKindOfClass:[BF3StickZone class]]) {
        BF3StickZone* s = (BF3StickZone*)_selectedControl;
        s.userHidden = !s.userHidden;
        [s applyVisualStyle];
    }
    [self refreshEditorInspector];
    [self saveTouchLayoutToDefaults];
}

- (void)editorSizeChanged:(UISlider*)sender {
    if (!_selectedControl) return;
    CGFloat sc = MAX(0.50, MIN(1.85, sender.value));
    if ([_selectedControl isKindOfClass:[BF3PadButton class]]) {
        ((BF3PadButton*)_selectedControl).userScale = sc;
    } else if ([_selectedControl isKindOfClass:[BF3StickZone class]]) {
        ((BF3StickZone*)_selectedControl).userScale = sc;
    }
    [self applyControlGeometry:_selectedControl inSize:self.bounds.size];
    _editorSizeValLabel.text = [NSString stringWithFormat:@"%.0f%%", sc * 100.0];
    [self saveTouchLayoutToDefaults];
}

- (void)editorAlphaChanged:(UISlider*)sender {
    if (!_selectedControl) return;
    CGFloat op = MAX(0.15, MIN(1.00, sender.value));
    if ([_selectedControl isKindOfClass:[BF3PadButton class]]) {
        ((BF3PadButton*)_selectedControl).userOpacity = op;
        [((BF3PadButton*)_selectedControl) applyVisualStyle];
    } else if ([_selectedControl isKindOfClass:[BF3StickZone class]]) {
        ((BF3StickZone*)_selectedControl).userOpacity = op;
        [((BF3StickZone*)_selectedControl) applyVisualStyle];
    }
    _editorAlphaValLabel.text = [NSString stringWithFormat:@"%.0f%%", op * 100.0];
    [self saveTouchLayoutToDefaults];
}

- (void)resetTouchControlsLayout {
    [NSUserDefaults.standardUserDefaults removeObjectForKey:@"bf3_touch_layout_v1"];
    [self assignDefaultTouchLayoutForSize:self.bounds.size];
    for (UIView* v in _allCustomizableControls) {
        [self applyControlGeometry:v inSize:self.bounds.size];
    }
    [self saveTouchLayoutToDefaults];
    [self refreshEditorInspector];
}

- (void)toggleGfxMenu {
    if (_editMode) [self toggleEditLayoutMode];
    _gfxMenuPanel.hidden = !_gfxMenuPanel.hidden;
    if (!_gfxMenuPanel.hidden) [self refreshGfxMenuSelection];
}

- (void)toggleFpsHud {
    _showFpsHud = !_showFpsHud;
    _fpsBadge.hidden = !_showFpsHud;
    [NSUserDefaults.standardUserDefaults setBool:_showFpsHud forKey:@"bf3_show_fps"];
    [self refreshGfxMenuSelection];
}

- (void)loadPendingGfxSettingsFromDefaults {
    NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
    _pendingPreset  = ([d objectForKey:@"bf3_gfx_preset"]   != nil) ? (int)[d integerForKey:@"bf3_gfx_preset"]   : bf3_get_graphics_preset();
    _pendingOpts[0] = ([d objectForKey:@"bf3_gfx_shadows"]  != nil) ? (int)[d integerForKey:@"bf3_gfx_shadows"]  : bf3_get_gfx_shadows();
    _pendingOpts[1] = ([d objectForKey:@"bf3_gfx_post"]     != nil) ? (int)[d integerForKey:@"bf3_gfx_post"]     : bf3_get_gfx_postprocess();
    _pendingOpts[2] = ([d objectForKey:@"bf3_gfx_particles"]!= nil) ? (int)[d integerForKey:@"bf3_gfx_particles"]: bf3_get_gfx_particles();
    _pendingOpts[3] = ([d objectForKey:@"bf3_gfx_dist"]     != nil) ? (int)[d integerForKey:@"bf3_gfx_dist"]     : bf3_get_gfx_viewdistance();
    _pendingOpts[4] = ([d objectForKey:@"bf3_gfx_textures"] != nil) ? (int)[d integerForKey:@"bf3_gfx_textures"] : bf3_get_gfx_textures();
    _pendingAa      = ([d objectForKey:@"bf3_gfx_aa"]       != nil) ? (int)[d integerForKey:@"bf3_gfx_aa"]       : bf3_get_gfx_aa();
    if (_pendingAa < 0 || _pendingAa > 3) _pendingAa = 1;
    g_adsToggleMode = ([d objectForKey:@"bf3_ads_toggle"]   != nil) ? [d boolForKey:@"bf3_ads_toggle"]           : YES;
    g_lookSensitivity = ([d objectForKey:@"bf3_look_sens"]  != nil) ? [d floatForKey:@"bf3_look_sens"]           : 1.0f;
    if (g_lookSensitivity < 0.25f || g_lookSensitivity > 2.50f) g_lookSensitivity = 1.0f;
    for (int i = 0; i < 5; i++) {
        if (_pendingOpts[i] < 0) _pendingOpts[i] = 0;
        if (_pendingOpts[i] > 2) _pendingOpts[i] = 2;
    }
    _restartNeeded = NO;
}

- (void)saveGfxSettingsToDefaults {
    NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
    [d setInteger:_pendingPreset    forKey:@"bf3_gfx_preset"];
    [d setInteger:_pendingOpts[0]   forKey:@"bf3_gfx_shadows"];
    [d setInteger:_pendingOpts[1]   forKey:@"bf3_gfx_post"];
    [d setInteger:_pendingOpts[2]   forKey:@"bf3_gfx_particles"];
    [d setInteger:_pendingOpts[3]   forKey:@"bf3_gfx_dist"];
    [d setInteger:_pendingOpts[4]   forKey:@"bf3_gfx_textures"];
    [d setInteger:_pendingAa        forKey:@"bf3_gfx_aa"];
    [d setBool:g_adsToggleMode      forKey:@"bf3_ads_toggle"];
    [d setFloat:g_lookSensitivity   forKey:@"bf3_look_sens"];
    [d setInteger:100               forKey:@"bf3_render_scale"];
    [d synchronize];
}

- (void)selectAdsModeButton:(UIButton*)sender {
    BOOL wantToggle = (sender.tag == 0);
    g_adsToggleMode = wantToggle;
    if (!g_adsToggleMode && g_adsToggledOn) {
        g_adsToggledOn = NO;
        UpdateTriggerOutputs();
    }
    [_btnAds applyVisualStyle];
    [self saveGfxSettingsToDefaults];
    [self refreshGfxMenuSelection];
}

- (void)lookSensitivityChanged:(UISlider*)sender {
    g_lookSensitivity = MAX(0.25f, MIN(2.50f, sender.value));
    _sensValLabel.text = [NSString stringWithFormat:@"%.0f%%", g_lookSensitivity * 100.0f];
    [self saveGfxSettingsToDefaults];
}

- (void)selectAaButton:(UIButton*)sender {
    const int aa = (int)sender.tag;
    if (aa < 0 || aa > 3) return;
    _pendingAa = aa;
    bf3_set_gfx_aa(aa);
    [self saveGfxSettingsToDefaults];
    [self refreshGfxMenuSelection];
}

- (void)selectPresetButton:(UIButton*)sender {
    const int p = (int)sender.tag;
    if (p < 0 || p > 2) return;
    _pendingPreset = p;
    for (int i = 0; i < 5; i++) _pendingOpts[i] = p;
    _restartNeeded = YES;
    [self saveGfxSettingsToDefaults];
    [self refreshGfxMenuSelection];
}

- (void)selectOptionButton:(UIButton*)sender {
    const int row = ((int)sender.tag >> 4) & 0xF;
    const int val = ((int)sender.tag) & 0xF;
    if (row >= 0 && row < 5 && val >= 0 && val <= 2) {
        _pendingOpts[row] = val;
        const bool allSame = (_pendingOpts[0] == _pendingOpts[1] &&
                              _pendingOpts[1] == _pendingOpts[2] &&
                              _pendingOpts[2] == _pendingOpts[3] &&
                              _pendingOpts[3] == _pendingOpts[4]);
        _pendingPreset = allSame ? _pendingOpts[0] : _pendingOpts[0];
        _restartNeeded = YES;
    }
    [self saveGfxSettingsToDefaults];
    [self refreshGfxMenuSelection];
}

- (void)refreshGfxMenuSelection {
    const int sh = _pendingOpts[0];
    const int pp = _pendingOpts[1];
    const int pt = _pendingOpts[2];
    const int vd = _pendingOpts[3];
    const int tx = _pendingOpts[4];
    const int uniformPreset = (sh == pp && pp == pt && pt == vd && tx == sh) ? sh : -1;
    NSArray<NSString*>* names = @[@"LOW", @"MED", @"HIGH"];
    NSString* badgeTitle = (uniformPreset >= 0 && uniformPreset <= 2)
                         ? [NSString stringWithFormat:@"%@ 100%%", names[uniformPreset]]
                         : @"CUSTOM 100%";
    [_scaleButton setTitle:badgeTitle forState:UIControlStateNormal];

    [_fpsToggleBtn setTitle:(_showFpsHud ? @"FPS: ON" : @"FPS: OFF") forState:UIControlStateNormal];
    _fpsToggleBtn.backgroundColor = _showFpsHud
        ? [UIColor colorWithRed:0.14 green:0.55 blue:0.28 alpha:0.75]
        : [UIColor colorWithWhite:0.15 alpha:0.65];
    [_fpsToggleBtn setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    _fpsToggleBtn.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.25].CGColor;

    for (int i = 0; i < 3; i++) {
        BOOL sel = (i == uniformPreset);
        _presetBtns[i].backgroundColor = sel
            ? [UIColor colorWithRed:0.95 green:0.48 blue:0.10 alpha:0.85]
            : [UIColor colorWithWhite:0.14 alpha:0.75];
        [_presetBtns[i] setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
        _presetBtns[i].layer.borderColor = sel
            ? [UIColor colorWithRed:1.0 green:0.78 blue:0.35 alpha:1.0].CGColor
            : [UIColor colorWithWhite:1.0 alpha:0.18].CGColor;
    }

    const int vals[5] = { sh, pp, pt, vd, tx };
    for (int r = 0; r < 5; r++) {
        for (int c = 0; c < 3; c++) {
            BOOL sel = (vals[r] == c);
            _optBtns[r][c].backgroundColor = sel
                ? [UIColor colorWithRed:0.18 green:0.62 blue:0.92 alpha:0.85]
                : [UIColor colorWithWhite:0.14 alpha:0.75];
            [_optBtns[r][c] setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
            _optBtns[r][c].layer.borderColor = sel
                ? [UIColor colorWithRed:0.55 green:0.88 blue:1.0 alpha:1.0].CGColor
                : [UIColor colorWithWhite:1.0 alpha:0.18].CGColor;
        }
    }

    for (int a = 0; a < 4; a++) {
        BOOL sel = (_pendingAa == a);
        _aaBtns[a].backgroundColor = sel
            ? [UIColor colorWithRed:0.18 green:0.62 blue:0.92 alpha:0.85]
            : [UIColor colorWithWhite:0.14 alpha:0.75];
        [_aaBtns[a] setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
        _aaBtns[a].layer.borderColor = sel
            ? [UIColor colorWithRed:0.55 green:0.88 blue:1.0 alpha:1.0].CGColor
            : [UIColor colorWithWhite:1.0 alpha:0.18].CGColor;
    }

    for (int m = 0; m < 2; m++) {
        BOOL sel = ((m == 0) == g_adsToggleMode);
        _adsModeBtns[m].backgroundColor = sel
            ? [UIColor colorWithRed:0.18 green:0.62 blue:0.92 alpha:0.85]
            : [UIColor colorWithWhite:0.14 alpha:0.75];
        [_adsModeBtns[m] setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
        _adsModeBtns[m].layer.borderColor = sel
            ? [UIColor colorWithRed:0.55 green:0.88 blue:1.0 alpha:1.0].CGColor
            : [UIColor colorWithWhite:1.0 alpha:0.18].CGColor;
    }
    _sensSlider.value = g_lookSensitivity;
    _sensValLabel.text = [NSString stringWithFormat:@"%.0f%%", g_lookSensitivity * 100.0f];

    NSArray<NSString*>* aaNames = @[@"OFF", @"FXAA", @"SMAA", @"TAA"];
    NSString* aaTag = (_pendingAa >= 0 && _pendingAa <= 3) ? aaNames[_pendingAa] : @"FXAA";
    NSString* adsTag = g_adsToggleMode ? @"BASCULER" : @"MAINTENIR";
    if (_restartNeeded) {
        _gfxSummaryLabel.textColor = [UIColor colorWithRed:1.0 green:0.74 blue:0.22 alpha:1.0];
        _gfxSummaryLabel.text = [NSString stringWithFormat:
            @"⚠️ Redémarre le jeu pour appliquer le preset\n"
            @"• AA : %@ · Visée : %@ · Sens : %.0f%% (actifs en direct)\n"
            @"• 21:9 Plein Écran · 30 FPS Stable (1280x720)",
            aaTag, adsTag, g_lookSensitivity * 100.0f];
    } else {
        const int culled = bf3_get_gfx_culled_draws();
        _gfxSummaryLabel.textColor = [UIColor colorWithWhite:0.88 alpha:0.95];
        _gfxSummaryLabel.text = [NSString stringWithFormat:
            @"• 21:9 Plein Écran · 30 FPS Stable (1280x720)\n"
            @"• AA : %@ · Visée : %@ · Sensibilité : %.0f%%\n"
            @"• Préréglage actif (-%d draws/frame) · 100%% Natif",
            aaTag, adsTag, g_lookSensitivity * 100.0f, culled];
    }
}

- (void)exportDiagnosticLog {
    bf3_flush_full_diagnostics("export_log_button");
    fflush(NULL);
    NSMutableArray<NSURL*>* items = [NSMutableArray array];
    NSString* logPath = DiagnosticLogPath();
    NSString* tracePath = TraceLogPath();
    if ([[NSFileManager defaultManager] fileExistsAtPath:logPath]) {
        [items addObject:[NSURL fileURLWithPath:logPath]];
    }
    if ([[NSFileManager defaultManager] fileExistsAtPath:tracePath]) {
        [items addObject:[NSURL fileURLWithPath:tracePath]];
    }
    if (items.count == 0) return;
    UIViewController* presenter = self.window.rootViewController;
    while (presenter.presentedViewController) presenter = presenter.presentedViewController;
    if (!presenter) return;
    UIActivityViewController* shareVC = [[UIActivityViewController alloc] initWithActivityItems:items
                                                                          applicationActivities:nil];
    if (shareVC.popoverPresentationController) {
        shareVC.popoverPresentationController.sourceView = _logButton;
        shareVC.popoverPresentationController.sourceRect = _logButton.bounds;
    }
    [presenter presentViewController:shareVC animated:YES completion:nil];
}

- (void)refreshHardwareControllerState {
    if (_manualOverride || _editMode) return;
    BOOL hasHW = GCController.controllers.count > 0;
    BOOL shouldShow = !hasHW;
    if (shouldShow != _controlsVisible) {
        _controlsVisible = shouldShow;
        _controlsContainer.hidden = !_controlsVisible;
    }
}

- (void)updatePerfStats {
    if (_mpScoreBadge) {
        char line[96];
        const BOOL show = bf3_mp_status(line, (int)sizeof(line)) != 0;
        _mpScoreBadge.hidden = !show;
        if (show) _mpScoreBadge.text = [NSString stringWithUTF8String:line];
    }
    const float fps = bf3_perf_fps();
    const float low1 = bf3_perf_1pct_low_fps();
    const float ms = bf3_perf_frame_ms();
    const float cpuMs = bf3_perf_cpu_ms();
    const float gpuMs = bf3_perf_gpu_ms();
    NSString* usbTag = (g_usbClientCount > 0) ? @" · USB" : @"";
    if (fps <= 0.01f) {
        const int stage = bf3_get_boot_stage();
        const uint32_t pwDone = bf3_get_prewarm_done();
        const uint32_t pwTotal = bf3_get_prewarm_total();
        if (stage == 2 && pwTotal > 0) {
            const uint32_t pct = (uint32_t)((100ULL * pwDone) / pwTotal);
            _fpsBadge.text = [NSString stringWithFormat:@"SHADERS %u%% (%u/%u)%@",
                              pct, pwDone, pwTotal, usbTag];
        } else if (stage == 1) {
            _fpsBadge.text = [NSString stringWithFormat:@"BOOT · CHARGEMENT XEX%@", usbTag];
        } else if (stage >= 3) {
            _fpsBadge.text = [NSString stringWithFormat:@"BOOT · INIT FROSTBITE%@", usbTag];
        } else {
            _fpsBadge.text = [NSString stringWithFormat:@"BOOT · INIT VULKAN%@", usbTag];
        }
        _fpsBadge.textColor = [UIColor colorWithRed:0.45 green:0.92 blue:1.00 alpha:0.96];
        return;
    }
    const float showLow = (low1 > 0.01f) ? low1 : fps;
    if (gpuMs > 0.01f) {
        _fpsBadge.text = [NSString stringWithFormat:@"%4.1f FPS · 1%%L %4.1f · C:%.0f G:%.0f%@",
                          fps, showLow, cpuMs, gpuMs, usbTag];
    } else {
        _fpsBadge.text = [NSString stringWithFormat:@"%4.1f FPS · 1%%L %4.1f · %4.1fms%@",
                          fps, showLow, ms, usbTag];
    }
    if (fps >= 28.0f && showLow >= 24.5f) {
        _fpsBadge.textColor = [UIColor colorWithRed:0.28 green:0.96 blue:0.46 alpha:0.96];
    } else if (fps >= 24.0f) {
        _fpsBadge.textColor = [UIColor colorWithRed:0.45 green:0.92 blue:1.00 alpha:0.96];
    } else {
        _fpsBadge.textColor = [UIColor colorWithRed:1.00 green:0.52 blue:0.24 alpha:0.96];
    }
}

- (UIView*)hitTest:(CGPoint)point withEvent:(UIEvent*)event {
    UIView* hit = [super hitTest:point withEvent:event];
    return (hit == self || hit == _controlsContainer) ? nil : hit;
}

- (void)layoutSubviews {
    [super layoutSubviews];
    const CGFloat w = self.bounds.size.width;
    const CGFloat h = self.bounds.size.height;
    const UIEdgeInsets safe = self.safeAreaInsets;
    const CGFloat top = MAX(safe.top, 12.0);

    _toggleButton.frame     = CGRectMake(w * 0.5 - 230, top, 42, 22);
    _editLayoutButton.frame = CGRectMake(w * 0.5 - 184, top, 66, 22);
    _fpsBadge.frame         = CGRectMake(w * 0.5 - 114, top, 198, 22);
    _mpScoreBadge.frame     = CGRectMake(w * 0.5 - 100, top + 26, 200, 22);
    _scaleButton.frame      = CGRectMake(w * 0.5 + 88,  top, 80, 22);
    _logButton.frame        = CGRectMake(w * 0.5 + 172, top, 40, 22);
    _gfxMenuPanel.frame     = CGRectMake(w * 0.5 - 160, top + 26, 320, bf3_mp_session_active() ? 398 : 360);
    _editorPanel.frame      = CGRectMake(w * 0.5 - 180, top + 26, 360, 128);

    if (w > 1.0 && h > 1.0 && (fabs(w - _lastLayoutSize.width) > 1.0 || fabs(h - _lastLayoutSize.height) > 1.0)) {
        _lastLayoutSize = CGSizeMake(w, h);
        [self loadTouchLayoutFromDefaultsForSize:_lastLayoutSize];
        for (UIView* v in _allCustomizableControls) {
            [self applyControlGeometry:v inSize:_lastLayoutSize];
        }
    }
}
@end

@implementation UIViewController (BF3FastTouch)
- (UIRectEdge)preferredScreenEdgesDeferringSystemGestures {
    return UIRectEdgeAll;
}
- (BOOL)prefersHomeIndicatorAutoHidden {
    return YES;
}
@end

static __weak BF3TouchOverlayView* g_attachedOverlay = nil;
static uint32_t g_overlayTick = 0;

static void AttachTouchOverlayIfNeeded(void) {
    if (g_attachedOverlay && g_attachedOverlay.superview) {
        g_overlayTick++;
        if ((g_overlayTick & 3u) == 0u) {
            [g_attachedOverlay refreshHardwareControllerState];
        }
        [g_attachedOverlay updatePerfStats];
        return;
    }

    UIWindow* targetWindow = nil;
    for (UIScene* scene in UIApplication.sharedApplication.connectedScenes) {
        if (![scene isKindOfClass:[UIWindowScene class]]) continue;
        UIWindowScene* ws = (UIWindowScene*)scene;
        for (UIWindow* win in ws.windows) {
            if (!win.hidden && win.rootViewController.view) {
                targetWindow = win;
                break;
            }
        }
        if (targetWindow) break;
    }
    if (!targetWindow) return;

    for (UIGestureRecognizer* gr in targetWindow.gestureRecognizers) {
        gr.delaysTouchesBegan = NO;
        gr.cancelsTouchesInView = NO;
    }
    UIView* root = targetWindow.rootViewController.view;
    for (UIGestureRecognizer* gr in root.gestureRecognizers) {
        gr.delaysTouchesBegan = NO;
        gr.cancelsTouchesInView = NO;
    }
    [g_attachedOverlay removeFromSuperview];
    [targetWindow.rootViewController setNeedsUpdateOfScreenEdgesDeferringSystemGestures];
    [targetWindow.rootViewController setNeedsUpdateOfHomeIndicatorAutoHidden];
    BF3TouchOverlayView* overlay = [[BF3TouchOverlayView alloc] initWithFrame:root.bounds];
    overlay.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [root addSubview:overlay];
    g_attachedOverlay = overlay;
    [overlay refreshHardwareControllerState];
    [overlay updatePerfStats];
}

// ---- Missing-Files Setup Screen (shown only until Disc 2 files are copied) ---

static NSString* WaitForGameFilesUI(void) {
    NSString* found = LocateGameDirectory();
    if (found) return found;
    if (!BF3RunImportUI(DocumentsDirectory(), BF3MultiplayerDataDirectory())) return nil;
    return LocateGameDirectory();
}

#if 0 // Legacy manual-only wait screen kept as reference; BF3RunImportUI handles both ISO & manual copy.
static NSString* WaitForGameFilesUI_Legacy(void) {
    NSString* found = LocateGameDirectory();
    if (found) return found;

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) return nil;
    SDL_Window* window = SDL_CreateWindow("Battlefield 3", 0, 0,
                                          SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    UIWindow* uiWindow = window ? (__bridge UIWindow*)SDL_GetPointerProperty(
                                      SDL_GetWindowProperties(window),
                                      SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL)
                                : nil;
    UIView* root = uiWindow.rootViewController.view;
    if (!root) {
        if (window) SDL_DestroyWindow(window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
        return nil;
    }

    UIView* panel = [[UIView alloc] initWithFrame:root.bounds];
    panel.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    panel.backgroundColor = [UIColor colorWithRed:0.04 green:0.06 blue:0.09 alpha:1.0];

    UILabel* title = [[UILabel alloc] init];
    title.text = @"BATTLEFIELD 3";
    title.font = [UIFont systemFontOfSize:38 weight:UIFontWeightBlack];
    title.textColor = UIColor.whiteColor;
    title.textAlignment = NSTextAlignmentCenter;

    UILabel* sub = [[UILabel alloc] init];
    sub.text = @"RECOMPILATION STATIQUE ARM64 — INSTALLATION DES DONNÉES";
    sub.font = [UIFont systemFontOfSize:13 weight:UIFontWeightBold];
    title.adjustsFontSizeToFitWidth = YES;
    sub.textColor = [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:1.0];
    sub.textAlignment = NSTextAlignmentCenter;

    UILabel* body = [[UILabel alloc] init];
    body.numberOfLines = 0;
    body.textAlignment = NSTextAlignmentCenter;
    body.font = [UIFont monospacedSystemFontOfSize:13 weight:UIFontWeightRegular];
    body.textColor = [UIColor colorWithWhite:0.86 alpha:1.0];
    body.text = @"Copiez le contenu du Disque 2 Xbox 360 (Campagne Solo) dans :\n\n"
                @"Fichiers ▸ Sur mon iPhone ▸ BF3App\n\n"
                @"Fichiers requis à la racine (ou dans un sous-dossier disc2/) :\n"
                @"• Default.xex   • BF.Main.xex   • Engine.BuildInfo.xex\n"
                @"• Data/layout.toc + Data/initfs_Xenon + Data/Xenon/...\n\n"
                @"Détection automatique en cours...";

    for (UIView* v in @[title, sub, body]) [panel addSubview:v];
    [root addSubview:panel];

    Uint64 lastCheck = 0;
    while (!found) {
        const CGRect b = panel.bounds;
        title.frame = CGRectMake(20, b.size.height * 0.16, b.size.width - 40, 46);
        sub.frame   = CGRectMake(20, b.size.height * 0.16 + 48, b.size.width - 40, 22);
        body.frame  = CGRectMake(40, b.size.height * 0.34, b.size.width - 80, b.size.height * 0.52);

        SDL_Event ev;
        while (SDL_WaitEventTimeout(&ev, 100)) {
            if (ev.type == SDL_EVENT_QUIT) return nil;
        }
        Uint64 now = SDL_GetTicks();
        if (now - lastCheck >= 1000) {
            lastCheck = now;
            found = LocateGameDirectory();
        }
    }

    [panel removeFromSuperview];
    SDL_DestroyWindow(window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    return found;
}
#endif

static int BF3LauncherMain(int argc, char* argv[]) {
    (void)argc; (void)argv;
    SetupFileLogging();
    UIApplication.sharedApplication.idleTimerDisabled = YES;

    if (!BF3RunOnboarding()) return 1;

    NSString* gameDir = WaitForGameFilesUI();
    if (!gameDir) return 1;
    if (!BF3RunLaunchMenu(DocumentsDirectory())) return 1;
    // Re-apply language in case the user changed it in the launch menu settings.
    NSString* activeLang = BF3CurrentLanguageCode();
    setenv("BF3_LANG", activeLang.UTF8String, 1);
    bf3_set_language(activeLang.UTF8String);

    fprintf(stderr, "[ios] Launching BF3 from %s\n", gameDir.UTF8String);

    [[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationDidEnterBackgroundNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification* _Nonnull note) {
        (void)note;
        bf3_flush_full_diagnostics("did_enter_background");
    }];
    [[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationWillTerminateNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification* _Nonnull note) {
        (void)note;
        bf3_flush_full_diagnostics("will_terminate");
    }];

    NSTimer* overlayTimer = [NSTimer timerWithTimeInterval:0.25
                                                   repeats:YES
                                                     block:^(NSTimer* _Nonnull timer) {
        (void)timer;
        AttachTouchOverlayIfNeeded();
    }];
    overlayTimer.tolerance = 0.05;
    [[NSRunLoop mainRunLoop] addTimer:overlayTimer forMode:NSRunLoopCommonModes];

    const char* path = gameDir.fileSystemRepresentation;
    return bf3_ios_run(path, path);
}

static void ConfigureCachesAndMoltenVK(void) {
    SetupFileLogging();
    SDL_SetHint(SDL_HINT_IOS_HIDE_HOME_INDICATOR, "2");
    setenv("BF3_FLIGHT_RECORDER", "0", 0);
    setenv("MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS", "0", 1);
    setenv("MVK_CONFIG_PERFORMANCE_TRACKING", "0", 0);
    setenv("MVK_CONFIG_LOG_LEVEL", "1", 1);
    setenv("MVK_CONFIG_FAST_MATH_ENABLED", "0", 1);
    setenv("MVK_CONFIG_SHOULD_MAXIMIZE_CONCURRENT_COMPILATION", "1", 0);
    setenv("MVK_CONFIG_RESUME_LOST_DEVICE", "1", 0);
    setenv("MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS", "0", 0);
    setenv("MVK_CONFIG_USE_COMMAND_POOLING", "1", 0);
    setenv("MVK_CONFIG_USE_MTLHEAP", "1", 1);
    setenv("MVK_CONFIG_SHADER_COMPRESSION_ALGORITHM", "3", 0);
    setenv("MW2_ASYNC_PIPELINES", "1", 1);
    setenv("MW2_NO_MSAA", "1", 0);
    setenv("MW2_FULLSCREEN", "1", 1);
    setenv("MW2_FILL", "stretch", 1);
    setenv("MW2_VBLANK_HZ", "120", 1);
    setenv("MW2_TARGET_FPS", "30", 1);
    bf3_set_target_fps(30);

    NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
    if (![d boolForKey:@"bf3_30fps_preset_v7"]) {
        [d setBool:YES forKey:@"bf3_30fps_preset_v7"];
        [d setInteger:1   forKey:@"bf3_gfx_preset"];
        [d setInteger:1   forKey:@"bf3_gfx_shadows"];
        [d setInteger:1   forKey:@"bf3_gfx_post"];
        [d setInteger:1   forKey:@"bf3_gfx_particles"];
        [d setInteger:1   forKey:@"bf3_gfx_dist"];
        [d setInteger:1   forKey:@"bf3_gfx_textures"];
        [d setInteger:100 forKey:@"bf3_render_scale"];
        [d setBool:YES    forKey:@"bf3_show_fps"];
    }
    NSInteger savedPreset = ([d objectForKey:@"bf3_gfx_preset"] != nil) ? [d integerForKey:@"bf3_gfx_preset"] : 1;
    if (savedPreset < 0 || savedPreset > 2) savedPreset = 1;
    bf3_set_graphics_preset((int)savedPreset);

    if ([d objectForKey:@"bf3_gfx_shadows"] != nil)   bf3_set_gfx_shadows((int)[d integerForKey:@"bf3_gfx_shadows"]);
    if ([d objectForKey:@"bf3_gfx_post"] != nil)      bf3_set_gfx_postprocess((int)[d integerForKey:@"bf3_gfx_post"]);
    if ([d objectForKey:@"bf3_gfx_particles"] != nil) bf3_set_gfx_particles((int)[d integerForKey:@"bf3_gfx_particles"]);
    if ([d objectForKey:@"bf3_gfx_dist"] != nil)      bf3_set_gfx_viewdistance((int)[d integerForKey:@"bf3_gfx_dist"]);
    if ([d objectForKey:@"bf3_gfx_textures"] != nil)  bf3_set_gfx_textures((int)[d integerForKey:@"bf3_gfx_textures"]);
    NSInteger savedAa = ([d objectForKey:@"bf3_gfx_aa"] != nil) ? [d integerForKey:@"bf3_gfx_aa"] : 1;
    if (savedAa < 0 || savedAa > 3) savedAa = 1;
    [d setInteger:savedAa forKey:@"bf3_gfx_aa"];
    bf3_set_gfx_aa((int)savedAa);

    [d setInteger:100 forKey:@"bf3_render_scale"];
    bf3_set_render_scale(100);
    setenv("MW2_RENDER_SCALE", "100", 1);

    NSString* docs = DocumentsDirectory();
    NSString* shaderCache = [docs stringByAppendingPathComponent:@"bf3_shaders_v17.cache"];
    NSString* pipelineCache = [docs stringByAppendingPathComponent:@"bf3_pipelines_v17.cache"];

    if (g_bf3SeedShaderCacheSize >= 16) {
        NSFileManager* fm = [NSFileManager defaultManager];
        BOOL needsSeed = ![fm fileExistsAtPath:shaderCache];
        if (!needsSeed) {
            uint32_t seedHeader[4] = { 0, 0, 0, 0 };
            memcpy(seedHeader, g_bf3SeedShaderCache, 16);
            NSFileHandle* fh = [NSFileHandle fileHandleForReadingAtPath:shaderCache];
            NSData* head = fh ? [fh readDataOfLength:16] : nil;
            [fh closeFile];
            uint32_t header[4] = { 0, 0, 0, 0 };
            if (head.length == 16) memcpy(header, head.bytes, 16);
            if (head.length < 16 ||
                header[0] != 0x32574D53u ||
                header[1] != 17u ||
                header[2] < seedHeader[2]) {
                needsSeed = YES;
            }
        }
        if (needsSeed) {
            NSData* seed = [NSData dataWithBytesNoCopy:(void*)g_bf3SeedShaderCache
                                                length:g_bf3SeedShaderCacheSize
                                          freeWhenDone:NO];
            [seed writeToFile:shaderCache atomically:YES];
        }
    }

    setenv("MW2_SHADER_CACHE", shaderCache.fileSystemRepresentation, 1);
    setenv("MW2_PIPELINE_CACHE", pipelineCache.fileSystemRepresentation, 1);
}

int bf3_ios_entry(int argc, char** argv) {
    ConfigureCachesAndMoltenVK();
    return SDL_RunApp(argc, argv, BF3LauncherMain, NULL);
}
