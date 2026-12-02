// Objective-C, ios/Sources/BF3Launcher/mp_menu.m, iOS 17+ ARM64 (UIKit + SDL3)
// Launch menu for the offline multiplayer mode (skirmish against bots, no network).
#import <UIKit/UIKit.h>
#include "bf3_ios.h"
#include "bf3_mp_menu.h"
#include "bf3_online_menu.h"
#include "bf3_onboarding.h"

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>

#include <stdatomic.h>
#include <stdlib.h>

typedef struct { const char* key; const char* name; } BF3MapInfo;
static const BF3MapInfo kMaps[] = {
    { "MP_Subway", "Opération Métro" },
    { "MP_001",    "Grand Bazar" },
    { "MP_003",    "Autoroute de Téhéran" },
    { "MP_011",    "Traversée de la Seine" },
    { "MP_007",    "Frontière Caspienne" },
    { "MP_012",    "Opération Tempête de Feu" },
    { "MP_013",    "Pic de Damavand" },
    { "MP_017",    "Canaux de Noshahr" },
    { "MP_018",    "Île de Kharg" },
};
enum { kMapCount = sizeof(kMaps) / sizeof(kMaps[0]) };
static NSString* const kModeKeys[]  = { @"tdm", @"conquest", @"sqdm", @"rush" };
static NSString* const kModeNames[] = { @"Match à mort", @"Conquête", @"MàM escouade", @"Ruée (expérimental)" };
static NSString* const kDiffNames[] = { @"Facile", @"Normal", @"Difficile", @"Vétéran" };

NSString* BF3MultiplayerDataDirectory(void) {
    NSString* bundledMp = [[NSBundle mainBundle].resourcePath stringByAppendingPathComponent:@"PersonalMPData"];
    if (bundledMp && [[NSFileManager defaultManager] fileExistsAtPath:[bundledMp stringByAppendingPathComponent:@"Data/Xenon/MpChunks.sb"]]) {
        return bundledMp;
    }
    NSString* base = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject
                     ?: NSTemporaryDirectory();
    NSString* dir = [base stringByAppendingPathComponent:@"bf3_mp"];
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
    NSURL* url = [NSURL fileURLWithPath:dir isDirectory:YES];
    [url setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:NULL];
    return dir;
}

// Extraction progress shared with the worker thread.
static _Atomic int    g_installState = 0;      // 0 idle, 1 running, 2 done ok, 3 failed
static _Atomic double g_installFraction = 0.0;
static volatile int   g_installCancel = 0;
static char           g_installStage[96];
static char           g_installError[256];

static void InstallProgress(double fraction, const char* stage, void* user) {
    (void)user;
    atomic_store(&g_installFraction, fraction);
    if (stage) snprintf(g_installStage, sizeof(g_installStage), "%s", stage);
}

@interface BF3LaunchMenu : NSObject
@property(nonatomic) int result;            // 0 waiting, 1 campaign, 2 multiplayer
@property(nonatomic, strong) UIView* panel;
@property(nonatomic, strong) UIView* mpPanel;
@property(nonatomic, strong) UISegmentedControl* modeSeg;
@property(nonatomic, strong) UISegmentedControl* diffSeg;
@property(nonatomic, strong) UIStepper* botStepper;
@property(nonatomic, strong) UILabel* botLabel;
@property(nonatomic, strong) UILabel* status;
@property(nonatomic, strong) UIProgressView* progress;
@property(nonatomic, strong) UIButton* launchBtn;
@property(nonatomic, strong) NSMutableArray<UIButton*>* mapButtons;
@property(nonatomic) NSInteger mapIndex;
@property(nonatomic, copy) NSString* documents;
@property(nonatomic, strong) BF3OnlineController* onlineCtrl;
@property(nonatomic, strong) BF3SettingsOverlay* settingsCtrl;
@property(nonatomic) BOOL onlinePending;
@end

@implementation BF3LaunchMenu

static UIButton* MakeButton(NSString* title, CGFloat size, UIColor* bg) {
    UIButton* b = [UIButton buttonWithType:UIButtonTypeSystem];
    [b setTitle:title forState:UIControlStateNormal];
    [b setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    b.titleLabel.font = [UIFont systemFontOfSize:size weight:UIFontWeightHeavy];
    b.titleLabel.adjustsFontSizeToFitWidth = YES;
    b.backgroundColor = bg;
    b.layer.cornerRadius = 10;
    b.layer.borderWidth = 1.2;
    b.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.25].CGColor;
    return b;
}

static UILabel* MakeLabel(NSString* text, CGFloat size, UIFontWeight w) {
    UILabel* l = [[UILabel alloc] init];
    l.text = text;
    l.font = [UIFont systemFontOfSize:size weight:w];
    l.textColor = UIColor.whiteColor;
    l.adjustsFontSizeToFitWidth = YES;
    return l;
}

- (instancetype)initInView:(UIView*)root documents:(NSString*)docs {
    if ((self = [super init])) {
        _documents = [docs copy];
        NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
        _panel = [[UIView alloc] initWithFrame:root.bounds];
        _panel.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        _panel.backgroundColor = [UIColor colorWithRed:0.04 green:0.06 blue:0.09 alpha:1.0];
        [root addSubview:_panel];

        UILabel* title = MakeLabel(@"BATTLEFIELD 3", 34, UIFontWeightBlack);
        title.tag = 1;
        [_panel addSubview:title];
        UILabel* sub = MakeLabel(BF3Loc(@"choose_mode"), 12, UIFontWeightBold);
        sub.textColor = [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:1.0];
        sub.tag = 2;
        [_panel addSubview:sub];

        UIButton* campaign = MakeButton(BF3Loc(@"campaign"), 20, [UIColor colorWithRed:0.16 green:0.30 blue:0.52 alpha:0.95]);
        campaign.tag = 3;
        [campaign addTarget:self action:@selector(chooseCampaign) forControlEvents:UIControlEventTouchUpInside];
        [_panel addSubview:campaign];

        UIButton* onlineBtn = MakeButton(BF3Loc(@"online_p2p"), 17, [UIColor colorWithRed:0.12 green:0.46 blue:0.54 alpha:0.95]);
        onlineBtn.tag = 4;
        [onlineBtn addTarget:self action:@selector(openOnline) forControlEvents:UIControlEventTouchUpInside];
        [_panel addSubview:onlineBtn];

        UIButton* settingsBtn = MakeButton(BF3Loc(@"settings_btn"), 13, [UIColor colorWithWhite:0.20 alpha:0.95]);
        settingsBtn.tag = 5;
        [settingsBtn addTarget:self action:@selector(openSettings) forControlEvents:UIControlEventTouchUpInside];
        [_panel addSubview:settingsBtn];

        if (BF3IsPersonalBuild()) {
            UILabel* warn = MakeLabel(BF3Loc(@"personal_warn"), 10, UIFontWeightBlack);
            warn.textAlignment = NSTextAlignmentCenter;
            warn.backgroundColor = [UIColor colorWithRed:0.85 green:0.42 blue:0.05 alpha:0.95];
            warn.layer.cornerRadius = 6;
            warn.clipsToBounds = YES;
            warn.tag = 6;
            [_panel addSubview:warn];
        }

        // --- multiplayer column ---
        _mpPanel = [[UIView alloc] init];
        _mpPanel.backgroundColor = [UIColor colorWithRed:0.08 green:0.10 blue:0.14 alpha:1.0];
        _mpPanel.layer.cornerRadius = 14;
        _mpPanel.layer.borderWidth = 1.0;
        _mpPanel.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.18].CGColor;
        [_panel addSubview:_mpPanel];

        [_mpPanel addSubview:MakeLabel(BF3Loc(@"mp_local_hdr"), 13, UIFontWeightHeavy)];

        _mapButtons = [NSMutableArray array];
        NSString* savedMap = [d stringForKey:@"bf3_mp_level"] ?: @"MP_Subway";
        _mapIndex = 0;
        for (int i = 0; i < kMapCount; ++i) {
            if ([savedMap isEqualToString:@(kMaps[i].key)]) _mapIndex = i;
            UIButton* b = MakeButton(@(kMaps[i].name), 11, [UIColor colorWithWhite:0.18 alpha:1.0]);
            b.tag = 100 + i;
            [b addTarget:self action:@selector(pickMap:) forControlEvents:UIControlEventTouchUpInside];
            [_mapButtons addObject:b];
            [_mpPanel addSubview:b];
        }

        _modeSeg = [[UISegmentedControl alloc] initWithItems:@[kModeNames[0], kModeNames[1], kModeNames[2], kModeNames[3]]];
        _modeSeg.selectedSegmentIndex = MIN(MAX([d integerForKey:@"bf3_mp_mode"], 0), 3);
        _diffSeg = [[UISegmentedControl alloc] initWithItems:@[kDiffNames[0], kDiffNames[1], kDiffNames[2], kDiffNames[3]]];
        _diffSeg.selectedSegmentIndex = [d objectForKey:@"bf3_mp_difficulty"] ? MIN(MAX([d integerForKey:@"bf3_mp_difficulty"], 0), 3) : 1;
        for (UISegmentedControl* s in @[_modeSeg, _diffSeg]) {
            s.selectedSegmentTintColor = [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:1.0];
            [s setTitleTextAttributes:@{ NSForegroundColorAttributeName: UIColor.whiteColor,
                                         NSFontAttributeName: [UIFont systemFontOfSize:11 weight:UIFontWeightBold] }
                             forState:UIControlStateNormal];
            [_mpPanel addSubview:s];
        }
        _botStepper = [[UIStepper alloc] init];
        _botStepper.minimumValue = 0;
        _botStepper.maximumValue = 15;
        _botStepper.value = [d objectForKey:@"bf3_mp_bots"] ? [d integerForKey:@"bf3_mp_bots"] : 7;
        _botStepper.backgroundColor = [UIColor colorWithWhite:0.85 alpha:1.0];
        _botStepper.layer.cornerRadius = 8;
        [_botStepper addTarget:self action:@selector(botsChanged) forControlEvents:UIControlEventValueChanged];
        [_mpPanel addSubview:_botStepper];
        _botLabel = MakeLabel(@"", 13, UIFontWeightBold);
        [_mpPanel addSubview:_botLabel];

        _status = MakeLabel(@"", 11, UIFontWeightMedium);
        _status.numberOfLines = 3;
        _status.textColor = [UIColor colorWithWhite:0.85 alpha:1.0];
        [_mpPanel addSubview:_status];
        _progress = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
        _progress.progressTintColor = [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:1.0];
        _progress.hidden = YES;
        [_mpPanel addSubview:_progress];

        _launchBtn = MakeButton(BF3Loc(@"launch_match"), 16, [UIColor colorWithRed:0.16 green:0.58 blue:0.36 alpha:0.95]);
        [_launchBtn addTarget:self action:@selector(launchMultiplayer) forControlEvents:UIControlEventTouchUpInside];
        [_mpPanel addSubview:_launchBtn];

        [self botsChanged];
        [self refreshMaps];
    }
    return self;
}

- (void)layout {
    const CGRect b = _panel.bounds;
    const UIEdgeInsets safe = _panel.safeAreaInsets;
    const CGFloat left = MAX(20, safe.left + 8), right = MAX(20, safe.right + 8);
    const CGFloat colW = MIN(220, (b.size.width - left - right) * 0.28);
    [_panel viewWithTag:1].frame = CGRectMake(left, 20, colW, 38);
    [_panel viewWithTag:2].frame = CGRectMake(left, 60, colW, 18);
    [_panel viewWithTag:3].frame = CGRectMake(left, 88, colW, 56);
    [_panel viewWithTag:4].frame = CGRectMake(left, 152, colW, 50);
    [_panel viewWithTag:5].frame = CGRectMake(left, 210, colW, 40);
    UIView* warn = [_panel viewWithTag:6];
    if (warn) warn.frame = CGRectMake(left, b.size.height - 34, colW, 22);
    [self.onlineCtrl layout];
    [self.settingsCtrl layout];

    const CGFloat x = left + colW + 16, w = b.size.width - x - right, h = b.size.height - 32;
    _mpPanel.frame = CGRectMake(x, 16, w, h);
    const CGFloat in = 12, iw = w - 2 * in;
    _mpPanel.subviews[0].frame = CGRectMake(in, 8, iw, 20);
    const CGFloat cellW = (iw - 2 * 6) / 3.0, cellH = MIN(34, (h - 210) / 3.0);
    for (NSInteger i = 0; i < (NSInteger)_mapButtons.count; ++i)
        _mapButtons[i].frame = CGRectMake(in + (i % 3) * (cellW + 6), 34 + (i / 3) * (cellH + 6), cellW, cellH);
    CGFloat y = 34 + 3 * (cellH + 6) + 4;
    _modeSeg.frame = CGRectMake(in, y, iw, 30); y += 36;
    _diffSeg.frame = CGRectMake(in, y, iw * 0.62, 30);
    _botStepper.frame = CGRectMake(in + iw * 0.62 + 10, y, 94, 30);
    _botLabel.frame = CGRectMake(in + iw * 0.62 + 110, y, iw * 0.38 - 110, 30); y += 38;
    _status.frame = CGRectMake(in, y, iw * 0.58, MAX(30, h - y - 8));
    _progress.frame = CGRectMake(in, h - 14, iw * 0.58, 4);
    _launchBtn.frame = CGRectMake(in + iw * 0.6, y, iw * 0.4, MIN(52, h - y - 10));
}

- (void)botsChanged {
    const int n = (int)_botStepper.value;
    _botLabel.text = [NSString stringWithFormat:@"%d bot%s", n, n > 1 ? "s" : ""];
}

- (void)refreshMaps {
    NSString* root = BF3MultiplayerDataDirectory();
    for (NSInteger i = 0; i < (NSInteger)_mapButtons.count; ++i) {
        const BOOL sel = i == _mapIndex;
        const BOOL have = bf3_mp_level_installed(root.fileSystemRepresentation, kMaps[i].key);
        UIButton* b = _mapButtons[i];
        b.backgroundColor = sel ? [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:0.95]
                                : [UIColor colorWithWhite:have ? 0.24 : 0.14 alpha:1.0];
        [b setTitle:[NSString stringWithFormat:@"%s%s", kMaps[i].name, have ? " ✓" : ""] forState:UIControlStateNormal];
    }
    if (atomic_load(&g_installState) != 1) {
        const BOOL have = bf3_mp_level_installed(root.fileSystemRepresentation, kMaps[_mapIndex].key);
        NSString* fbInit = [self.documents stringByAppendingPathComponent:@"fun-bots/ext/Server/__init__.lua"];
        NSString* bundledFbInit = [[NSBundle mainBundle].resourcePath stringByAppendingPathComponent:@"PersonalFunBots/ext/Server/__init__.lua"];
        const BOOL haveFb = [NSFileManager.defaultManager fileExistsAtPath:fbInit] ||
                            (bundledFbInit && [NSFileManager.defaultManager fileExistsAtPath:bundledFbInit]);
        _status.text = have ? (haveFb ? @"Carte installée · fun-bots ✓ · 100 % local (aucun réseau)."
                                      : @"Carte installée · bots intégrés (copiez fun-bots dans Fichiers ▸ BF3App ▸ fun-bots pour le mod complet).")
                            : @"Carte non installée : elle sera extraite de votre archive .7z du Disque 1 "
                              @"(Fichiers ▸ Sur mon iPhone ▸ BF3App) au lancement (~1 à 3 min).";
    }
}

- (void)pickMap:(UIButton*)sender {
    if (atomic_load(&g_installState) == 1) return;
    _mapIndex = sender.tag - 100;
    [self refreshMaps];
}

- (void)chooseCampaign {
    if (atomic_load(&g_installState) == 1) return;
    unsetenv("BF3_ONLINE_MODE");
    [NSUserDefaults.standardUserDefaults setInteger:1 forKey:@"bf3_last_launch"];
    self.result = 1;
}

- (void)openSettings {
    if (atomic_load(&g_installState) == 1 || self.settingsCtrl) return;
    __weak typeof(self) weakSelf = self;
    self.settingsCtrl = [[BF3SettingsOverlay alloc] initInView:_panel
        onLanguageChanged:^(NSString* newLang) {
            (void)newLang;
            BF3LaunchMenu* s = weakSelf;
            if (!s) return;
            ((UILabel*)[s.panel viewWithTag:2]).text = BF3Loc(@"choose_mode");
            [(UIButton*)[s.panel viewWithTag:3] setTitle:BF3Loc(@"campaign") forState:UIControlStateNormal];
            [(UIButton*)[s.panel viewWithTag:4] setTitle:BF3Loc(@"online_p2p") forState:UIControlStateNormal];
            [(UIButton*)[s.panel viewWithTag:5] setTitle:BF3Loc(@"settings_btn") forState:UIControlStateNormal];
            UILabel* warn = (UILabel*)[s.panel viewWithTag:6];
            if (warn) warn.text = BF3Loc(@"personal_warn");
            ((UILabel*)s.mpPanel.subviews[0]).text = BF3Loc(@"mp_local_hdr");
            [s.launchBtn setTitle:BF3Loc(@"launch_match") forState:UIControlStateNormal];
        }
        onClose:^{
            weakSelf.settingsCtrl = nil;
        }];
    [self.settingsCtrl layout];
}

- (void)openOnline {
    if (atomic_load(&g_installState) == 1 || self.onlineCtrl) return;
    __weak typeof(self) weakSelf = self;
    self.onlineCtrl = [[BF3OnlineController alloc] initInView:_panel documents:_documents
        onLaunch:^(NSString* levelKey, NSString* modeKey, int bots) {
            BF3LaunchMenu* s = weakSelf;
            if (!s) return;
            s.onlineCtrl = nil;
            s.onlinePending = YES;
            for (int i = 0; i < kMapCount; ++i)
                if ([levelKey isEqualToString:@(kMaps[i].key)]) { s.mapIndex = i; break; }
            for (int i = 0; i < 4; ++i)
                if ([modeKey isEqualToString:kModeKeys[i]]) { s.modeSeg.selectedSegmentIndex = i; break; }
            s.botStepper.value = MAX(0, MIN(15, bots));
            [s botsChanged];
            [s refreshMaps];
            [s launchMultiplayer];
        }
        onClose:^{
            weakSelf.onlineCtrl = nil;
        }];
    [self.onlineCtrl layout];
}

- (void)launchMultiplayer {
    if (atomic_load(&g_installState) == 1) { g_installCancel = 1; return; } // second tap cancels
    if (!self.onlinePending) unsetenv("BF3_ONLINE_MODE");
    NSString* root = BF3MultiplayerDataDirectory();
    const char* key = kMaps[_mapIndex].key;
    if (bf3_mp_level_installed(root.fileSystemRepresentation, key)) { [self startSession]; return; }

    char archive[1024];
    if (!bf3_mp_find_archive(self.documents.fileSystemRepresentation, archive, sizeof(archive))) {
        _status.text = @"Archive introuvable : copiez le .7z du Disque 1 (Multiplayer-Co-Op) de votre jeu "
                       @"dans Fichiers ▸ Sur mon iPhone ▸ BF3App, puis réessayez.";
        return;
    }
    NSString* archivePath = @(archive);
    NSString* levelKey = @(key);
    g_installCancel = 0;
    atomic_store(&g_installFraction, 0.0);
    atomic_store(&g_installState, 1);
    g_installStage[0] = 0;
    [_launchBtn setTitle:@"ANNULER" forState:UIControlStateNormal];
    _progress.hidden = NO;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        const int ok = bf3_mp_install_level(archivePath.fileSystemRepresentation, root.fileSystemRepresentation,
                                            levelKey.UTF8String, InstallProgress, NULL, &g_installCancel,
                                            g_installError, sizeof(g_installError));
        atomic_store(&g_installState, ok ? 2 : 3);
    });
}

// Called from the SDL pump loop on the main thread.
- (void)tick {
    const int st = atomic_load(&g_installState);
    if (st == 1) {
        const double f = atomic_load(&g_installFraction);
        _progress.progress = (float)f;
        _status.text = [NSString stringWithFormat:@"%s… %.0f %%\nDécompression locale de l'archive (rien n'est téléchargé).",
                        g_installStage[0] ? g_installStage : "Préparation", f * 100.0];
    } else if (st == 2) {
        atomic_store(&g_installState, 0);
        _progress.hidden = YES;
        [_launchBtn setTitle:@"LANCER LA PARTIE" forState:UIControlStateNormal];
        [self refreshMaps];
        [self startSession];
    } else if (st == 3) {
        atomic_store(&g_installState, 0);
        _progress.hidden = YES;
        [_launchBtn setTitle:@"LANCER LA PARTIE" forState:UIControlStateNormal];
        _status.text = [NSString stringWithFormat:@"Échec de l'extraction : %s", g_installError];
        [self refreshMaps];
    }
}

- (void)startSession {
    NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
    const NSInteger mode = _modeSeg.selectedSegmentIndex, diff = _diffSeg.selectedSegmentIndex;
    const int bots = (int)_botStepper.value;
    [d setObject:@(kMaps[_mapIndex].key) forKey:@"bf3_mp_level"];
    [d setInteger:mode forKey:@"bf3_mp_mode"];
    [d setInteger:diff forKey:@"bf3_mp_difficulty"];
    [d setInteger:bots forKey:@"bf3_mp_bots"];
    [d setInteger:2 forKey:@"bf3_last_launch"];
    setenv("BF3_MP", "1", 1);
    setenv("BF3_MP_ROOT", BF3MultiplayerDataDirectory().fileSystemRepresentation, 1);
    // Optional bot waypoint path files the user dropped in Files > BF3 > funbots (never bundled).
    NSString* pathsDir = [self.documents stringByAppendingPathComponent:@"funbots"];
    [NSFileManager.defaultManager createDirectoryAtPath:pathsDir withIntermediateDirectories:YES attributes:nil error:nil];
    setenv("BF3_MP_PATHS_DIR", pathsDir.fileSystemRepresentation, 1);
    // fun-bots scripts: personal bundle first (if present), else user-supplied Documents/fun-bots.
    NSString* bundledFb = [[NSBundle mainBundle].resourcePath stringByAppendingPathComponent:@"PersonalFunBots"];
    NSString* fbDir = [self.documents stringByAppendingPathComponent:@"fun-bots"];
    if (bundledFb && [NSFileManager.defaultManager fileExistsAtPath:[bundledFb stringByAppendingPathComponent:@"ext/Server/__init__.lua"]]) {
        fbDir = bundledFb;
    } else {
        [NSFileManager.defaultManager createDirectoryAtPath:fbDir withIntermediateDirectories:YES attributes:nil error:nil];
    }
    setenv("BF3_FUNBOTS_DIR", fbDir.fileSystemRepresentation, 1);
    setenv("BF3_MP_LEVEL", kMaps[_mapIndex].key, 1);
    setenv("BF3_MP_MODE", kModeKeys[MAX(0, MIN(3, mode))].UTF8String, 1);
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", bots);  setenv("BF3_MP_BOTS", buf, 1);
    snprintf(buf, sizeof(buf), "%d", (int)diff); setenv("BF3_MP_DIFFICULTY", buf, 1);
    self.result = 2;
}
@end

BOOL BF3RunLaunchMenu(NSString* documentsDir) {
    unsetenv("BF3_MP");
    unsetenv("BF3_ONLINE_MODE");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) return YES; // no UI: plain campaign boot
    SDL_Window* window = SDL_CreateWindow("Battlefield 3", 0, 0, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    UIWindow* uiWindow = window ? (__bridge UIWindow*)SDL_GetPointerProperty(
                                      SDL_GetWindowProperties(window), SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL)
                                : nil;
    UIView* root = uiWindow.rootViewController.view;
    if (!root) {
        if (window) SDL_DestroyWindow(window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
        return YES;
    }
    BF3LaunchMenu* menu = [[BF3LaunchMenu alloc] initInView:root documents:documentsDir];
    BOOL keepRunning = YES;
    while (menu.result == 0) {
        [menu layout];
        [menu tick];
        SDL_Event ev;
        while (SDL_WaitEventTimeout(&ev, 50)) {
            if (ev.type == SDL_EVENT_QUIT) { keepRunning = NO; menu.result = -1; break; }
        }
    }
    g_installCancel = 1;
    [menu.panel removeFromSuperview];
    SDL_DestroyWindow(window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    return keepRunning;
}
