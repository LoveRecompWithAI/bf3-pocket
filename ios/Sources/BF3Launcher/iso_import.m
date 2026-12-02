// Objective-C, ios/Sources/BF3Launcher/iso_import.m, iOS 17+ ARM64 (UIKit + SDL3 + UniformTypeIdentifiers)
// Direct Xbox 360 ISO import UI with security-scoped streaming, automatic Disc 1/2 detection,
// EU verification, free-space check, ETA progress bar, cancel/resume, and manual-copy fallback.
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include "bf3_ios.h"
#include "bf3_iso_import.h"
#include "bf3_onboarding.h"

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static BOOL HasExtractedDisc2(NSString* dir) {
    NSFileManager* fm = [NSFileManager defaultManager];
    if ([fm fileExistsAtPath:[dir stringByAppendingPathComponent:@"BF.Main.xex"]] &&
        [fm fileExistsAtPath:[dir stringByAppendingPathComponent:@"Data/layout.toc"]])
        return YES;
    NSArray<NSString*>* items = [fm contentsOfDirectoryAtPath:dir error:NULL];
    for (NSString* item in items) {
        if ([item hasPrefix:@"."]) continue;
        NSString* sub = [dir stringByAppendingPathComponent:item];
        BOOL isDir = NO;
        if ([fm fileExistsAtPath:sub isDirectory:&isDir] && isDir &&
            [fm fileExistsAtPath:[sub stringByAppendingPathComponent:@"BF.Main.xex"]] &&
            [fm fileExistsAtPath:[sub stringByAppendingPathComponent:@"Data/layout.toc"]])
            return YES;
    }
    return NO;
}

static uint64_t AvailableDiskBytes(NSString* path) {
    NSURL* u = [NSURL fileURLWithPath:path];
    NSNumber* cap = nil;
    if ([u getResourceValue:&cap forKey:NSURLVolumeAvailableCapacityForImportantUsageKey error:NULL] && cap)
        return cap.unsignedLongLongValue;
    NSDictionary* attrs = [[NSFileManager defaultManager] attributesOfFileSystemForPath:path error:NULL];
    NSNumber* freeSz = attrs[NSFileSystemFreeSize];
    return freeSz ? freeSz.unsignedLongLongValue : 0;
}

static NSString* FormatGB(uint64_t bytes) {
    return [NSString stringWithFormat:@"%.1f Go", (double)bytes / (1024.0 * 1024.0 * 1024.0)];
}

static NSString* FormatETA(double seconds) {
    if (seconds <= 1.0 || seconds > 36000.0) return @"…";
    int s = (int)(seconds + 0.5);
    int m = s / 60; s %= 60;
    return m > 0 ? [NSString stringWithFormat:@"%d min %02d s", m, s]
                 : [NSString stringWithFormat:@"%d s", s];
}

// Shared extraction state between background thread and main SDL tick loop
static _Atomic int    g_xState = 0;       // 0 idle, 1 running, 2 done ok, 3 error/cancelled
static _Atomic double g_xFrac  = 0.0;
static volatile int   g_xCancel = 0;
static double         g_xStartTime = 0.0;
static char           g_xStage[160];
static char           g_xError[256];

typedef struct {
    double baseWeight;
    double spanWeight;
} ExtractSliceCtx;

static void ExtractProgressCb(double fraction, const char* stage, void* user) {
    ExtractSliceCtx* s = (ExtractSliceCtx*)user;
    double globalF = s ? (s->baseWeight + fraction * s->spanWeight) : fraction;
    if (globalF < 0.0) globalF = 0.0;
    if (globalF > 1.0) globalF = 1.0;
    atomic_store(&g_xFrac, globalF);
    if (stage) snprintf(g_xStage, sizeof(g_xStage), "%s", stage);
}

@interface BF3ImportController : NSObject <UIDocumentPickerDelegate>
@property(nonatomic, weak) UIViewController* hostVC;
@property(nonatomic, copy) NSString* docsDir;
@property(nonatomic, copy) NSString* mpDir;
@property(nonatomic, strong) UIView* panel;
@property(nonatomic, strong) UIView* card;
@property(nonatomic, strong) UILabel* titleLbl;
@property(nonatomic, strong) UILabel* subLbl;
@property(nonatomic, strong) UIView* disc1Card;
@property(nonatomic, strong) UILabel* disc1Lbl;
@property(nonatomic, strong) UIView* disc2Card;
@property(nonatomic, strong) UILabel* disc2Lbl;
@property(nonatomic, strong) UIButton* pickBtn;
@property(nonatomic, strong) UIButton* startBtn;
@property(nonatomic, strong) UIProgressView* progress;
@property(nonatomic, strong) UILabel* statusLbl;
@property(nonatomic, strong) UILabel* fallbackLbl;

@property(nonatomic, strong) NSURL* disc1URL;
@property(nonatomic, strong) NSURL* disc2URL;
@property(nonatomic) uint64_t disc1Bytes;
@property(nonatomic) uint64_t disc2Bytes;
@property(nonatomic) BOOL disc1Valid;
@property(nonatomic) BOOL disc2Valid;
@property(nonatomic) BOOL finished;
@property(nonatomic) BOOL cancelledExit;
@property(nonatomic) UIBackgroundTaskIdentifier bgTask;
@end

@implementation BF3ImportController

static UIButton* MakeImpBtn(NSString* title, CGFloat size, UIColor* bg) {
    UIButton* b = [UIButton buttonWithType:UIButtonTypeSystem];
    [b setTitle:title forState:UIControlStateNormal];
    [b setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    b.titleLabel.font = [UIFont systemFontOfSize:size weight:UIFontWeightHeavy];
    b.titleLabel.adjustsFontSizeToFitWidth = YES;
    b.backgroundColor = bg;
    b.layer.cornerRadius = 10;
    b.layer.borderWidth = 1.2;
    b.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.24].CGColor;
    return b;
}

static UILabel* MakeImpLbl(NSString* text, CGFloat size, UIFontWeight w, NSTextAlignment a) {
    UILabel* l = [[UILabel alloc] init];
    l.text = text;
    l.font = [UIFont systemFontOfSize:size weight:w];
    l.textColor = UIColor.whiteColor;
    l.textAlignment = a;
    l.adjustsFontSizeToFitWidth = YES;
    return l;
}

- (instancetype)initWithHostVC:(UIViewController*)vc docs:(NSString*)docs mp:(NSString*)mp {
    if ((self = [super init])) {
        _hostVC = vc;
        _docsDir = [docs copy];
        _mpDir = [mp copy];
        _bgTask = UIBackgroundTaskInvalid;

        UIView* root = vc.view;
        _panel = [[UIView alloc] initWithFrame:root.bounds];
        _panel.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        _panel.backgroundColor = [UIColor colorWithRed:0.04 green:0.06 blue:0.09 alpha:1.0];
        [root addSubview:_panel];

        _card = [[UIView alloc] init];
        _card.backgroundColor = [UIColor colorWithRed:0.08 green:0.10 blue:0.15 alpha:1.0];
        _card.layer.cornerRadius = 16;
        _card.layer.borderWidth = 1.1;
        _card.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.20].CGColor;
        [_panel addSubview:_card];

        _titleLbl = MakeImpLbl(@"BATTLEFIELD 3 — IMPORT DES DISQUES", 22, UIFontWeightBlack, NSTextAlignmentCenter);
        [_card addSubview:_titleLbl];
        _subLbl = MakeImpLbl(@"Sélectionnez les fichiers ISO de vos propres disques Xbox 360 (version européenne). Lecture directe sans copie complète.", 12, UIFontWeightMedium, NSTextAlignmentCenter);
        _subLbl.numberOfLines = 2;
        _subLbl.textColor = [UIColor colorWithWhite:0.82 alpha:1.0];
        [_card addSubview:_subLbl];

        _disc2Card = [[UIView alloc] init];
        _disc2Card.layer.cornerRadius = 12;
        _disc2Card.layer.borderWidth = 1.5;
        [_card addSubview:_disc2Card];
        _disc2Lbl = MakeImpLbl(@"", 13, UIFontWeightBold, NSTextAlignmentCenter);
        _disc2Lbl.numberOfLines = 3;
        [_disc2Card addSubview:_disc2Lbl];

        _disc1Card = [[UIView alloc] init];
        _disc1Card.layer.cornerRadius = 12;
        _disc1Card.layer.borderWidth = 1.5;
        [_card addSubview:_disc1Card];
        _disc1Lbl = MakeImpLbl(@"", 13, UIFontWeightBold, NSTextAlignmentCenter);
        _disc1Lbl.numberOfLines = 3;
        [_disc1Card addSubview:_disc1Lbl];

        _pickBtn = MakeImpBtn(@"CHOISIR LES FICHIERS ISO (DISQUE 1 & 2)", 14, [UIColor colorWithRed:0.15 green:0.36 blue:0.62 alpha:0.95]);
        [_pickBtn addTarget:self action:@selector(openPicker) forControlEvents:UIControlEventTouchUpInside];
        [_card addSubview:_pickBtn];

        _startBtn = MakeImpBtn(@"EXTRAIRE ET LANCER", 15, [UIColor colorWithRed:0.14 green:0.58 blue:0.34 alpha:0.95]);
        [_startBtn addTarget:self action:@selector(startOrCancel) forControlEvents:UIControlEventTouchUpInside];
        [_card addSubview:_startBtn];

        _progress = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
        _progress.progressTintColor = [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:1.0];
        _progress.hidden = YES;
        [_card addSubview:_progress];

        _statusLbl = MakeImpLbl(@"", 12, UIFontWeightMedium, NSTextAlignmentCenter);
        _statusLbl.numberOfLines = 3;
        _statusLbl.textColor = [UIColor colorWithWhite:0.90 alpha:1.0];
        [_card addSubview:_statusLbl];

        _fallbackLbl = MakeImpLbl(@"Import manuel toujours pris en charge : copiez vos fichiers dans Fichiers ▸ Sur mon iPhone ▸ BF3App.", 10, UIFontWeightRegular, NSTextAlignmentCenter);
        _fallbackLbl.textColor = [UIColor colorWithWhite:0.58 alpha:1.0];
        [_card addSubview:_fallbackLbl];

        [self restoreSavedBookmarks];
        [self refreshUI];
    }
    return self;
}

- (void)restoreSavedBookmarks {
    NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
    for (NSString* key in @[@"bf3_iso_bookmark_d2", @"bf3_iso_bookmark_d1"]) {
        NSData* bm = [d dataForKey:key];
        if (!bm) continue;
        BOOL stale = NO;
        NSURL* u = [NSURL URLByResolvingBookmarkData:bm options:0 relativeToURL:nil bookmarkDataIsStale:&stale error:NULL];
        if (u) [self inspectURL:u saveBookmark:NO];
    }
}

- (void)saveBookmark:(NSURL*)url forDisc:(int)disc {
    NSData* bm = [url bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:NULL];
    if (bm) {
        NSString* key = (disc == 1) ? @"bf3_iso_bookmark_d1" : @"bf3_iso_bookmark_d2";
        [NSUserDefaults.standardUserDefaults setObject:bm forKey:key];
        [NSUserDefaults.standardUserDefaults synchronize];
    }
}

- (void)clearBookmarks {
    NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
    [d removeObjectForKey:@"bf3_iso_bookmark_d1"];
    [d removeObjectForKey:@"bf3_iso_bookmark_d2"];
    [d synchronize];
}

- (void)refreshUI {
    // Disc 2 card (Campaign / Base — required)
    if (_disc2Valid) {
        _disc2Card.backgroundColor = [UIColor colorWithRed:0.08 green:0.32 blue:0.18 alpha:0.95];
        _disc2Card.layer.borderColor = [UIColor colorWithRed:0.25 green:0.85 blue:0.45 alpha:1.0].CGColor;
        _disc2Lbl.text = [NSString stringWithFormat:@"DISQUE 2 (CAMPAGNE) ✓\n%@\n%@ à extraire (EU)",
                          _disc2URL.lastPathComponent ?: @"ISO", FormatGB(_disc2Bytes)];
    } else {
        _disc2Card.backgroundColor = [UIColor colorWithWhite:0.14 alpha:1.0];
        _disc2Card.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.20].CGColor;
        _disc2Lbl.text = @"DISQUE 2 (CAMPAGNE)\nRequis — Non sélectionné";
    }

    // Disc 1 card (Multiplayer / Co-Op — optional but recommended)
    if (_disc1Valid) {
        _disc1Card.backgroundColor = [UIColor colorWithRed:0.08 green:0.32 blue:0.18 alpha:0.95];
        _disc1Card.layer.borderColor = [UIColor colorWithRed:0.25 green:0.85 blue:0.45 alpha:1.0].CGColor;
        _disc1Lbl.text = [NSString stringWithFormat:@"DISQUE 1 (MULTIJOUEUR) ✓\n%@\n%@ à extraire (EU)",
                          _disc1URL.lastPathComponent ?: @"ISO", FormatGB(_disc1Bytes)];
    } else {
        _disc1Card.backgroundColor = [UIColor colorWithWhite:0.14 alpha:1.0];
        _disc1Card.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.20].CGColor;
        _disc1Lbl.text = @"DISQUE 1 (MULTIJOUEUR)\nOptionnel — Non sélectionné";
    }

    const int st = atomic_load(&g_xState);
    _pickBtn.enabled = (st != 1);
    _pickBtn.alpha = (st != 1) ? 1.0 : 0.45;
    _startBtn.enabled = (st == 1) || _disc2Valid;
    _startBtn.alpha = _startBtn.enabled ? 1.0 : 0.40;
    if (st == 1) {
        [_startBtn setTitle:@"ANNULER (REPRISE POSSIBLE)" forState:UIControlStateNormal];
        _startBtn.backgroundColor = [UIColor colorWithRed:0.65 green:0.18 blue:0.18 alpha:0.95];
    } else {
        [_startBtn setTitle:(st == 3 ? @"REPRENDRE L'EXTRACTION" : @"EXTRAIRE ET LANCER") forState:UIControlStateNormal];
        _startBtn.backgroundColor = [UIColor colorWithRed:0.14 green:0.58 blue:0.34 alpha:0.95];
    }
}

- (void)openPicker {
    if (atomic_load(&g_xState) == 1) return;
    NSArray<UTType*>* types = @[UTTypeItem, UTTypeData];
    UIDocumentPickerViewController* picker = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:types asCopy:NO];
    picker.allowsMultipleSelection = YES;
    picker.delegate = self;
    [_hostVC presentViewController:picker animated:YES completion:nil];
}

- (void)inspectURL:(NSURL*)url saveBookmark:(BOOL)save {
    BOOL accessed = [url startAccessingSecurityScopedResource];
    bf3_xiso_info info = {0};
    const int rc = bf3_xiso_inspect(url.path.fileSystemRepresentation, &info);
    if (accessed) [url stopAccessingSecurityScopedResource];

    if (rc == BF3_XISO_OK) {
        if (info.discNumber == 2) {
            _disc2URL = url;
            _disc2Bytes = info.totalExtractBytes;
            _disc2Valid = YES;
            if (save) [self saveBookmark:url forDisc:2];
            _statusLbl.textColor = [UIColor colorWithRed:0.45 green:0.92 blue:0.58 alpha:1.0];
            _statusLbl.text = _disc1Valid
                ? @"Disques 1 et 2 reconnus (version européenne). Prêt pour l'extraction."
                : @"Disque 2 reconnu (EU). Vous pouvez aussi ajouter le Disque 1 (multijoueur) ou lancer l'extraction.";
        } else if (info.discNumber == 1) {
            _disc1URL = url;
            _disc1Bytes = info.totalExtractBytes;
            _disc1Valid = YES;
            if (save) [self saveBookmark:url forDisc:1];
            _statusLbl.textColor = [UIColor colorWithRed:0.45 green:0.92 blue:0.58 alpha:1.0];
            _statusLbl.text = _disc2Valid
                ? @"Disques 1 et 2 reconnus (version européenne). Prêt pour l'extraction."
                : @"Disque 1 reconnu (EU). Disque 2 manquant : sélectionnez l'ISO de votre Disque 2.";
        }
    } else {
        _statusLbl.textColor = [UIColor colorWithRed:1.0 green:0.45 blue:0.40 alpha:1.0];
        NSString* msg = info.error[0] ? @(info.error) : @"Fichier non reconnu.";
        _statusLbl.text = [NSString stringWithFormat:@"%@ : %@\nFournissez les ISO de vos propres disques Battlefield 3 (Xbox 360, version européenne).",
                           url.lastPathComponent ?: @"Fichier", msg];
    }
    [self refreshUI];
}

- (void)documentPicker:(UIDocumentPickerViewController*)controller didPickDocumentsAtURLs:(NSArray<NSURL*>*)urls {
    (void)controller;
    for (NSURL* u in urls) {
        [self inspectURL:u saveBookmark:YES];
    }
}

- (void)startOrCancel {
    if (atomic_load(&g_xState) == 1) {
        g_xCancel = 1;
        return;
    }
    if (!_disc2Valid || !_disc2URL) {
        _statusLbl.textColor = [UIColor colorWithRed:1.0 green:0.45 blue:0.40 alpha:1.0];
        _statusLbl.text = @"Disque 2 manquant : sélectionnez l'ISO de votre Disque 2 (Campagne) pour continuer.";
        return;
    }

    // Free space check (required bytes + 512 MB safety headroom)
    const uint64_t needBytes = _disc2Bytes + (_disc1Valid ? _disc1Bytes : 0) + (512ull * 1024ull * 1024ull);
    const uint64_t availBytes = AvailableDiskBytes(_docsDir);
    if (availBytes > 0 && availBytes < needBytes) {
        _statusLbl.textColor = [UIColor colorWithRed:1.0 green:0.45 blue:0.40 alpha:1.0];
        _statusLbl.text = [NSString stringWithFormat:@"Espace libre insuffisant : %@ disponibles, %@ requis. Libérez de l'espace sur votre iPhone puis réessayez.",
                           FormatGB(availBytes), FormatGB(needBytes)];
        return;
    }

    g_xCancel = 0;
    atomic_store(&g_xFrac, 0.0);
    atomic_store(&g_xState, 1);
    g_xStartTime = CFAbsoluteTimeGetCurrent();
    g_xStage[0] = 0;
    g_xError[0] = 0;
    _progress.hidden = NO;
    _progress.progress = 0.0f;
    [self refreshUI];

    NSURL* d2 = _disc2URL;
    NSURL* d1 = _disc1Valid ? _disc1URL : nil;
    uint64_t b2 = _disc2Bytes, b1 = _disc1Valid ? _disc1Bytes : 0;
    NSString* docs = _docsDir;
    NSString* mp = _mpDir;

    _bgTask = [[UIApplication sharedApplication] beginBackgroundTaskWithName:@"BF3ISOExtract" expirationHandler:^{
        g_xCancel = 1; // cleanly pause; resumable on next open
    }];

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        const double total = (double)(b2 + b1 > 0 ? b2 + b1 : 1);
        BOOL acc2 = [d2 startAccessingSecurityScopedResource];
        ExtractSliceCtx s2 = { 0.0, (double)b2 / total };
        int ok = bf3_xiso_extract(d2.path.fileSystemRepresentation, 2, docs.fileSystemRepresentation,
                                  ExtractProgressCb, &s2, &g_xCancel, g_xError, sizeof(g_xError));
        if (acc2) [d2 stopAccessingSecurityScopedResource];

        if (ok && d1 && !g_xCancel) {
            BOOL acc1 = [d1 startAccessingSecurityScopedResource];
            ExtractSliceCtx s1 = { (double)b2 / total, (double)b1 / total };
            ok = bf3_xiso_extract(d1.path.fileSystemRepresentation, 1, mp.fileSystemRepresentation,
                                  ExtractProgressCb, &s1, &g_xCancel, g_xError, sizeof(g_xError));
            if (acc1) [d1 stopAccessingSecurityScopedResource];
        }

        atomic_store(&g_xState, ok ? 2 : 3);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self.bgTask != UIBackgroundTaskInvalid) {
                [[UIApplication sharedApplication] endBackgroundTask:self.bgTask];
                self.bgTask = UIBackgroundTaskInvalid;
            }
        });
    });
}

- (void)tick {
    const int st = atomic_load(&g_xState);
    if (st == 1) {
        const double f = atomic_load(&g_xFrac);
        _progress.progress = (float)f;
        const double elapsed = CFAbsoluteTimeGetCurrent() - g_xStartTime;
        const double eta = (f > 0.01) ? (elapsed * (1.0 - f) / f) : 0.0;
        _statusLbl.textColor = [UIColor colorWithWhite:0.92 alpha:1.0];
        _statusLbl.text = [NSString stringWithFormat:@"Extraction %.0f %% · Temps restant estimé : %@\n%s",
                           f * 100.0, FormatETA(eta), g_xStage[0] ? g_xStage : "Lecture de l'ISO…"];
    } else if (st == 2) {
        atomic_store(&g_xState, 0);
        [self clearBookmarks];
        _finished = YES;
    } else if (st == 3) {
        atomic_store(&g_xState, 0);
        _progress.hidden = YES;
        _statusLbl.textColor = [UIColor colorWithRed:1.0 green:0.55 blue:0.35 alpha:1.0];
        _statusLbl.text = [NSString stringWithFormat:@"%s", g_xError[0] ? g_xError : "Extraction interrompue (vous pouvez reprendre)."];
        [self refreshUI];
    }
}

- (void)layout {
    const CGRect b = _panel.bounds;
    const CGFloat cw = MIN(680, b.size.width - 32);
    const CGFloat ch = MIN(355, b.size.height - 20);
    _card.frame = CGRectMake((b.size.width - cw) * 0.5, (b.size.height - ch) * 0.5, cw, ch);

    const CGFloat pad = 16, iw = cw - 2 * pad;
    _titleLbl.frame = CGRectMake(pad, 12, iw, 28);
    _subLbl.frame   = CGRectMake(pad, 42, iw, 34);

    const CGFloat halfW = (iw - 12) * 0.5;
    _disc2Card.frame = CGRectMake(pad, 84, halfW, 82);
    _disc2Lbl.frame  = CGRectInset(_disc2Card.bounds, 8, 6);
    _disc1Card.frame = CGRectMake(pad + halfW + 12, 84, halfW, 82);
    _disc1Lbl.frame  = CGRectInset(_disc1Card.bounds, 8, 6);

    _pickBtn.frame  = CGRectMake(pad, 178, iw * 0.56, 44);
    _startBtn.frame = CGRectMake(pad + iw * 0.58, 178, iw * 0.42, 44);
    _progress.frame = CGRectMake(pad, 232, iw, 6);
    _statusLbl.frame = CGRectMake(pad, 244, iw, 64);
    _fallbackLbl.frame = CGRectMake(pad, ch - 26, iw, 20);
}
@end

NSString* BF3RunImportUI(NSString* documentsDir, NSString* mpDir) {
    if (HasExtractedDisc2(documentsDir)) return documentsDir;

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) return nil;
    SDL_Window* window = SDL_CreateWindow("Battlefield 3", 0, 0,
                                          SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    UIWindow* uiWindow = window ? (__bridge UIWindow*)SDL_GetPointerProperty(
                                      SDL_GetWindowProperties(window),
                                      SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL)
                                : nil;
    UIViewController* vc = uiWindow.rootViewController;
    if (!vc || !vc.view) {
        if (window) SDL_DestroyWindow(window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
        return nil;
    }

    BF3ImportController* ctrl = [[BF3ImportController alloc] initWithHostVC:vc docs:documentsDir mp:mpDir];
    Uint64 lastManualCheck = 0;
    while (!ctrl.finished && !ctrl.cancelledExit) {
        [ctrl layout];
        [ctrl tick];
        SDL_Event ev;
        while (SDL_WaitEventTimeout(&ev, 60)) {
            if (ev.type == SDL_EVENT_QUIT) { ctrl.cancelledExit = YES; break; }
        }
        // Manual-copy fallback check every 1s (only when not actively extracting)
        if (atomic_load(&g_xState) == 0) {
            Uint64 now = SDL_GetTicks();
            if (now - lastManualCheck >= 1000) {
                lastManualCheck = now;
                if (HasExtractedDisc2(documentsDir)) { ctrl.finished = YES; break; }
            }
        }
    }

    g_xCancel = 1;
    BOOL ok = ctrl.finished;
    [ctrl.panel removeFromSuperview];
    SDL_DestroyWindow(window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    return ok ? documentsDir : nil;
}
