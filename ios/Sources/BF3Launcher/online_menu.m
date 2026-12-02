// Objective-C, ios/Sources/BF3Launcher/online_menu.m, iOS 17+ ARM64
// Online P2P multiplayer menu ("Créer une partie" / "Rejoindre"), Bonjour LAN discovery
// (_bf3recomp._udp.), Cloudflare Worker lobby/signaling client, and WebSocket relay fallback.
#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include "bf3_ios.h"
#include "bf3_online_menu.h"

typedef struct { const char* key; const char* name; } BF3OnlineMap;
static const BF3OnlineMap kOMaps[] = {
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
enum { kOMapCount = sizeof(kOMaps) / sizeof(kOMaps[0]) };
static NSString* const kOModeKeys[]  = { @"tdm", @"conquest", @"sqdm", @"rush" };
static NSString* const kOModeNames[] = { @"Match à mort", @"Conquête", @"MàM escouade", @"Ruée" };

// Persistent background relay & host heartbeat state (lives through the match)
static NSURLSession*              g_onlineSession = nil;
static NSURLSessionWebSocketTask* g_relayTask = nil;
static NSNetService*              g_bonjourHost = nil;
static dispatch_source_t          g_heartbeatTimer = nil;
static NSString*                  g_activeRoomId = nil;
static NSString*                  g_activeHostSecret = nil;
static NSString*                  g_activeLobbyUrl = nil;

static void RelaySendThunk(const uint8_t* data, unsigned long len, void* user) {
    (void)user;
    NSURLSessionWebSocketTask* task = g_relayTask;
    if (!task || !data || len == 0) return;
    NSData* payload = [NSData dataWithBytes:data length:(NSUInteger)len];
    NSURLSessionWebSocketMessage* msg = [[NSURLSessionWebSocketMessage alloc] initWithData:payload];
    [task sendMessage:msg completionHandler:^(NSError* err) { (void)err; }];
}

static void RelayPumpRecv(NSURLSessionWebSocketTask* task) {
    if (!task || task != g_relayTask) return;
    [task receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* msg, NSError* err) {
        if (err || !msg) return;
        if (msg.type == NSURLSessionWebSocketMessageTypeData && msg.data.length > 0) {
            bf3_p2p_relay_on_recv((const uint8_t*)msg.data.bytes, (unsigned long)msg.data.length);
        }
        RelayPumpRecv(task);
    }];
}

static void StartWebSocketRelay(NSString* lobbyUrl, NSString* relayPath) {
    if (!lobbyUrl.length || !relayPath.length) return;
    NSString* wsBase = [lobbyUrl stringByReplacingOccurrencesOfString:@"https://" withString:@"wss://"];
    wsBase = [wsBase stringByReplacingOccurrencesOfString:@"http://" withString:@"ws://"];
    if ([wsBase hasSuffix:@"/"]) wsBase = [wsBase substringToIndex:wsBase.length - 1];
    NSURL* url = [NSURL URLWithString:[wsBase stringByAppendingString:relayPath]];
    if (!url) return;
    if (!g_onlineSession) g_onlineSession = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.ephemeralSessionConfiguration];
    if (g_relayTask) { [g_relayTask cancelWithCloseCode:NSURLSessionWebSocketCloseCodeNormalClosure reason:nil]; g_relayTask = nil; }
    g_relayTask = [g_onlineSession webSocketTaskWithURL:url];
    [g_relayTask resume];
    bf3_p2p_set_relay(RelaySendThunk, NULL);
    RelayPumpRecv(g_relayTask);
}

static void StartHostHeartbeat(NSString* lobbyUrl, NSString* roomId, NSString* hostSecret) {
    if (g_heartbeatTimer) { dispatch_source_cancel(g_heartbeatTimer); g_heartbeatTimer = nil; }
    g_activeLobbyUrl = [lobbyUrl copy];
    g_activeRoomId = [roomId copy];
    g_activeHostSecret = [hostSecret copy];
    if (!lobbyUrl.length || !roomId.length || !hostSecret.length) return;
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    g_heartbeatTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
    dispatch_source_set_timer(g_heartbeatTimer, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), 5 * NSEC_PER_SEC, 1 * NSEC_PER_SEC);
    dispatch_source_set_event_handler(g_heartbeatTimer, ^{
        NSString* base = [g_activeLobbyUrl hasSuffix:@"/"] ? [g_activeLobbyUrl substringToIndex:g_activeLobbyUrl.length - 1] : g_activeLobbyUrl;
        NSURL* url = [NSURL URLWithString:[NSString stringWithFormat:@"%@/api/rooms/%@/heartbeat", base, g_activeRoomId]];
        if (!url) return;
        NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:url];
        req.HTTPMethod = @"POST";
        [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
        NSDictionary* body = @{ @"hostSecret": g_activeHostSecret, @"players": @(bf3_p2p_state() >= 2 ? 2 : 1) };
        req.HTTPBody = [NSJSONSerialization dataWithJSONObject:body options:0 error:nil];
        if (!g_onlineSession) g_onlineSession = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.ephemeralSessionConfiguration];
        [[g_onlineSession dataTaskWithRequest:req completionHandler:^(NSData* data, NSURLResponse* resp, NSError* err) {
            (void)resp;
            if (err || !data) return;
            NSDictionary* j = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
            NSArray* peers = [j isKindOfClass:NSDictionary.class] ? j[@"peers"] : nil;
            if ([peers isKindOfClass:NSArray.class]) {
                for (NSDictionary* p in peers) {
                    NSString* loc = [p[@"clientLocal"] isKindOfClass:NSString.class] ? p[@"clientLocal"] : @"";
                    NSString* pub = [p[@"clientPublic"] isKindOfClass:NSString.class] ? p[@"clientPublic"] : @"";
                    bf3_p2p_add_peer_endpoints(loc.UTF8String, pub.UTF8String);
                }
            }
        }] resume];
    });
    dispatch_resume(g_heartbeatTimer);
}

static NSString* MapDisplayName(NSString* key) {
    for (int i = 0; i < kOMapCount; ++i)
        if ([key isEqualToString:@(kOMaps[i].key)]) return @(kOMaps[i].name);
    return key ?: @"MP_Subway";
}

@interface BF3OnlineController () <NSNetServiceBrowserDelegate, NSNetServiceDelegate, UITableViewDataSource, UITableViewDelegate>
@property(nonatomic, strong) UIView* overlay;
@property(nonatomic, strong) UISegmentedControl* tabSeg;
@property(nonatomic, strong) UIView* createView;
@property(nonatomic, strong) UIView* joinView;
@property(nonatomic, strong) UITextField* roomNameField;
@property(nonatomic, strong) UISegmentedControl* mapSeg;
@property(nonatomic, strong) UISegmentedControl* modeSeg;
@property(nonatomic, strong) UISwitch* privateSwitch;
@property(nonatomic, strong) UIStepper* botStepper;
@property(nonatomic, strong) UILabel* botLabel;
@property(nonatomic, strong) UIButton* createBtn;
@property(nonatomic, strong) UITextField* codeField;
@property(nonatomic, strong) UIButton* joinCodeBtn;
@property(nonatomic, strong) UIButton* refreshBtn;
@property(nonatomic, strong) UITableView* table;
@property(nonatomic, strong) UILabel* statusLabel;
@property(nonatomic, strong) UIButton* lobbyUrlBtn;
@property(nonatomic, strong) UIButton* closeBtn;
@property(nonatomic, copy)   NSString* documents;
@property(nonatomic, copy)   void (^onLaunch)(NSString*, NSString*, int);
@property(nonatomic, copy)   void (^onClose)(void);
@property(nonatomic, strong) NSMutableArray<NSDictionary*>* onlineRooms;
@property(nonatomic, strong) NSMutableArray<NSDictionary*>* lanRooms;
@property(nonatomic, strong) NSNetServiceBrowser* bonjourBrowser;
@property(nonatomic, strong) NSMutableArray<NSNetService*>* resolvingServices;
@end

@implementation BF3OnlineController

static UIButton* OBtn(NSString* title, CGFloat sz, UIColor* bg) {
    UIButton* b = [UIButton buttonWithType:UIButtonTypeSystem];
    [b setTitle:title forState:UIControlStateNormal];
    [b setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    b.titleLabel.font = [UIFont systemFontOfSize:sz weight:UIFontWeightHeavy];
    b.titleLabel.adjustsFontSizeToFitWidth = YES;
    b.backgroundColor = bg;
    b.layer.cornerRadius = 9;
    return b;
}

static UILabel* OLbl(NSString* text, CGFloat sz, UIFontWeight w) {
    UILabel* l = [[UILabel alloc] init];
    l.text = text;
    l.font = [UIFont systemFontOfSize:sz weight:w];
    l.textColor = UIColor.whiteColor;
    l.adjustsFontSizeToFitWidth = YES;
    return l;
}

- (NSString*)lobbyUrl {
    NSString* saved = [NSUserDefaults.standardUserDefaults stringForKey:@"bf3_online_lobby_url"];
    if (saved.length > 0) return saved;
    const char* env = getenv("BF3_ONLINE_LOBBY_URL");
    return (env && *env) ? @(env) : @"";
}

- (instancetype)initInView:(UIView*)hostView
                 documents:(NSString*)docs
                  onLaunch:(void (^)(NSString*, NSString*, int))onLaunch
                   onClose:(void (^)(void))onClose {
    if ((self = [super init])) {
        _documents = [docs copy];
        _onLaunch = [onLaunch copy];
        _onClose = [onClose copy];
        _onlineRooms = [NSMutableArray array];
        _lanRooms = [NSMutableArray array];
        _resolvingServices = [NSMutableArray array];

        _overlay = [[UIView alloc] initWithFrame:hostView.bounds];
        _overlay.backgroundColor = [UIColor colorWithRed:0.05 green:0.07 blue:0.11 alpha:0.98];
        [hostView addSubview:_overlay];

        _tabSeg = [[UISegmentedControl alloc] initWithItems:@[@"REJOINDRE", @"CRÉER UNE PARTIE"]];
        _tabSeg.selectedSegmentIndex = 0;
        _tabSeg.selectedSegmentTintColor = [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:1.0];
        [_tabSeg setTitleTextAttributes:@{ NSForegroundColorAttributeName: UIColor.whiteColor, NSFontAttributeName: [UIFont systemFontOfSize:12 weight:UIFontWeightBold] } forState:UIControlStateNormal];
        [_tabSeg addTarget:self action:@selector(tabChanged) forControlEvents:UIControlEventValueChanged];
        [_overlay addSubview:_tabSeg];

        _lobbyUrlBtn = OBtn(@"SERVEUR LOBBY", 11, [UIColor colorWithWhite:0.22 alpha:1.0]);
        [_lobbyUrlBtn addTarget:self action:@selector(editLobbyUrl) forControlEvents:UIControlEventTouchUpInside];
        [_overlay addSubview:_lobbyUrlBtn];

        _closeBtn = OBtn(@"FERMER", 11, [UIColor colorWithRed:0.55 green:0.18 blue:0.18 alpha:1.0]);
        [_closeBtn addTarget:self action:@selector(closeTapped) forControlEvents:UIControlEventTouchUpInside];
        [_overlay addSubview:_closeBtn];

        _statusLabel = OLbl(@"Prêt — sélectionnez une partie publique/LAN ou entrez un code privé.", 11, UIFontWeightMedium);
        _statusLabel.textColor = [UIColor colorWithWhite:0.85 alpha:1.0];
        _statusLabel.numberOfLines = 2;
        [_overlay addSubview:_statusLabel];

        // --- JOIN TAB ---
        _joinView = [[UIView alloc] init];
        [_overlay addSubview:_joinView];

        _codeField = [[UITextField alloc] init];
        _codeField.placeholder = @"Code privé (ex: A7K9P2)";
        _codeField.backgroundColor = [UIColor colorWithWhite:0.16 alpha:1.0];
        _codeField.textColor = UIColor.whiteColor;
        _codeField.layer.cornerRadius = 8;
        _codeField.autocapitalizationType = UITextAutocapitalizationTypeAllCharacters;
        _codeField.leftView = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 8, 1)];
        _codeField.leftViewMode = UITextFieldViewModeAlways;
        [_joinView addSubview:_codeField];

        _joinCodeBtn = OBtn(@"REJOINDRE CODE", 12, [UIColor colorWithRed:0.16 green:0.52 blue:0.34 alpha:1.0]);
        [_joinCodeBtn addTarget:self action:@selector(joinByCodeTapped) forControlEvents:UIControlEventTouchUpInside];
        [_joinView addSubview:_joinCodeBtn];

        _refreshBtn = OBtn(@"ACTUALISER", 12, [UIColor colorWithRed:0.18 green:0.34 blue:0.58 alpha:1.0]);
        [_refreshBtn addTarget:self action:@selector(refreshRooms) forControlEvents:UIControlEventTouchUpInside];
        [_joinView addSubview:_refreshBtn];

        _table = [[UITableView alloc] initWithFrame:CGRectZero style:UITableViewStylePlain];
        _table.backgroundColor = [UIColor colorWithWhite:0.09 alpha:1.0];
        _table.layer.cornerRadius = 10;
        _table.dataSource = self;
        _table.delegate = self;
        _table.rowHeight = 44;
        [_joinView addSubview:_table];

        // --- CREATE TAB ---
        _createView = [[UIView alloc] init];
        _createView.hidden = YES;
        [_overlay addSubview:_createView];

        _roomNameField = [[UITextField alloc] init];
        _roomNameField.text = [NSString stringWithFormat:@"Partie de %@", UIDevice.currentDevice.name ?: @"Joueur"];
        _roomNameField.backgroundColor = [UIColor colorWithWhite:0.16 alpha:1.0];
        _roomNameField.textColor = UIColor.whiteColor;
        _roomNameField.layer.cornerRadius = 8;
        _roomNameField.leftView = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 8, 1)];
        _roomNameField.leftViewMode = UITextFieldViewModeAlways;
        [_createView addSubview:_roomNameField];

        NSMutableArray* mapTitles = [NSMutableArray array];
        for (int i = 0; i < 5; ++i) [mapTitles addObject:@(kOMaps[i].name)];
        _mapSeg = [[UISegmentedControl alloc] initWithItems:mapTitles];
        _mapSeg.selectedSegmentIndex = 0;
        _mapSeg.selectedSegmentTintColor = [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:1.0];
        [_mapSeg setTitleTextAttributes:@{ NSForegroundColorAttributeName: UIColor.whiteColor, NSFontAttributeName: [UIFont systemFontOfSize:10 weight:UIFontWeightBold] } forState:UIControlStateNormal];
        [_createView addSubview:_mapSeg];

        _modeSeg = [[UISegmentedControl alloc] initWithItems:@[kOModeNames[0], kOModeNames[1], kOModeNames[2], kOModeNames[3]]];
        _modeSeg.selectedSegmentIndex = 0;
        _modeSeg.selectedSegmentTintColor = [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:1.0];
        [_modeSeg setTitleTextAttributes:@{ NSForegroundColorAttributeName: UIColor.whiteColor, NSFontAttributeName: [UIFont systemFontOfSize:11 weight:UIFontWeightBold] } forState:UIControlStateNormal];
        [_createView addSubview:_modeSeg];

        UILabel* privLbl = OLbl(@"Partie privée (code à 6 caractères) :", 13, UIFontWeightBold);
        privLbl.tag = 50;
        [_createView addSubview:privLbl];
        _privateSwitch = [[UISwitch alloc] init];
        _privateSwitch.onTintColor = [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:1.0];
        [_createView addSubview:_privateSwitch];

        _botStepper = [[UIStepper alloc] init];
        _botStepper.minimumValue = 0;
        _botStepper.maximumValue = 14;
        _botStepper.value = 0; // 1v1 pure by default, extensible with bots
        _botStepper.backgroundColor = [UIColor colorWithWhite:0.85 alpha:1.0];
        _botStepper.layer.cornerRadius = 8;
        [_botStepper addTarget:self action:@selector(botsChanged) forControlEvents:UIControlEventValueChanged];
        [_createView addSubview:_botStepper];
        _botLabel = OLbl(@"0 bot (1v1 pur)", 12, UIFontWeightBold);
        [_createView addSubview:_botLabel];

        _createBtn = OBtn(@"CRÉER & LANCER LA PARTIE", 15, [UIColor colorWithRed:0.16 green:0.58 blue:0.36 alpha:1.0]);
        [_createBtn addTarget:self action:@selector(createRoomTapped) forControlEvents:UIControlEventTouchUpInside];
        [_createView addSubview:_createBtn];

        // Start Bonjour LAN browsing immediately
        _bonjourBrowser = [[NSNetServiceBrowser alloc] init];
        _bonjourBrowser.delegate = self;
        [_bonjourBrowser searchForServicesOfType:@"_bf3recomp._udp." inDomain:@"local."];

        [self layout];
        [self refreshRooms];
    }
    return self;
}

- (void)layout {
    CGRect b = _overlay.bounds;
    UIEdgeInsets s = _overlay.safeAreaInsets;
    CGFloat l = MAX(18, s.left + 8), r = MAX(18, s.right + 8), w = b.size.width - l - r;
    _tabSeg.frame = CGRectMake(l, 14, w - 210, 32);
    _lobbyUrlBtn.frame = CGRectMake(l + w - 202, 14, 118, 32);
    _closeBtn.frame = CGRectMake(l + w - 78, 14, 78, 32);
    _statusLabel.frame = CGRectMake(l, b.size.height - 34, w, 28);

    CGRect body = CGRectMake(l, 54, w, b.size.height - 94);
    _joinView.frame = body;
    _createView.frame = body;

    // Join layout
    _codeField.frame = CGRectMake(0, 0, body.size.width * 0.45, 34);
    _joinCodeBtn.frame = CGRectMake(body.size.width * 0.45 + 8, 0, body.size.width * 0.30 - 8, 34);
    _refreshBtn.frame = CGRectMake(body.size.width * 0.75 + 8, 0, body.size.width * 0.25 - 8, 34);
    _table.frame = CGRectMake(0, 42, body.size.width, MAX(80, body.size.height - 42));

    // Create layout
    CGFloat y = 0;
    _roomNameField.frame = CGRectMake(0, y, body.size.width, 34); y += 42;
    _mapSeg.frame = CGRectMake(0, y, body.size.width, 32); y += 40;
    _modeSeg.frame = CGRectMake(0, y, body.size.width, 32); y += 40;
    [_createView viewWithTag:50].frame = CGRectMake(0, y, 240, 31);
    _privateSwitch.frame = CGRectMake(248, y, 51, 31);
    _botStepper.frame = CGRectMake(320, y, 94, 31);
    _botLabel.frame = CGRectMake(422, y, MAX(120, body.size.width - 422), 31); y += 42;
    _createBtn.frame = CGRectMake(0, y, body.size.width, 46);
}

- (void)tabChanged {
    BOOL isCreate = (_tabSeg.selectedSegmentIndex == 1);
    _joinView.hidden = isCreate;
    _createView.hidden = !isCreate;
}

- (void)botsChanged {
    int n = (int)_botStepper.value;
    _botLabel.text = n == 0 ? @"0 bot (1v1 pur)" : [NSString stringWithFormat:@"%d bot%s en complément", n, n > 1 ? "s" : ""];
}

- (void)dismiss {
    [_bonjourBrowser stop];
    [_overlay removeFromSuperview];
}

- (void)closeTapped {
    [self dismiss];
    if (_onClose) _onClose();
}

- (void)editLobbyUrl {
    UIAlertController* ac = [UIAlertController alertControllerWithTitle:@"Serveur de lobby P2P"
                                                                message:@"URL de votre Cloudflare Worker (laissez vide pour LAN Bonjour uniquement)."
                                                         preferredStyle:UIAlertControllerStyleAlert];
    [ac addTextFieldWithConfigurationHandler:^(UITextField* tf) {
        tf.placeholder = @"https://bf3-recomp-lobby.xxx.workers.dev";
        tf.text = [self lobbyUrl];
        tf.keyboardType = UIKeyboardTypeURL;
    }];
    [ac addAction:[UIAlertAction actionWithTitle:@"Annuler" style:UIAlertActionStyleCancel handler:nil]];
    [ac addAction:[UIAlertAction actionWithTitle:@"Enregistrer" style:UIAlertActionStyleDefault handler:^(UIAlertAction* a) {
        (void)a;
        NSString* v = [ac.textFields.firstObject.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        [NSUserDefaults.standardUserDefaults setObject:v forKey:@"bf3_online_lobby_url"];
        [self refreshRooms];
    }]];
    UIViewController* vc = _overlay.window.rootViewController;
    [vc presentViewController:ac animated:YES completion:nil];
}

- (void)refreshRooms {
    NSString* base = [self lobbyUrl];
    if (base.length == 0) {
        _statusLabel.text = [NSString stringWithFormat:@"Mode LAN Bonjour (%lu partie(s) locale(s)). Configurez 'SERVEUR LOBBY' pour Internet.", (unsigned long)_lanRooms.count];
        [_table reloadData];
        return;
    }
    if ([base hasSuffix:@"/"]) base = [base substringToIndex:base.length - 1];
    NSURL* url = [NSURL URLWithString:[base stringByAppendingString:@"/api/rooms"]];
    if (!url) return;
    _statusLabel.text = @"Actualisation des parties publiques…";
    if (!g_onlineSession) g_onlineSession = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.ephemeralSessionConfiguration];
    [[g_onlineSession dataTaskWithURL:url completionHandler:^(NSData* data, NSURLResponse* resp, NSError* err) {
        (void)resp;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (err || !data) {
                self.statusLabel.text = [NSString stringWithFormat:@"Lobby injoignable (%@). Parties LAN Bonjour : %lu.", err.localizedDescription ?: @"erreur", (unsigned long)self.lanRooms.count];
                [self.table reloadData];
                return;
            }
            NSDictionary* j = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
            NSArray* list = [j isKindOfClass:NSDictionary.class] ? j[@"rooms"] : nil;
            [self.onlineRooms removeAllObjects];
            if ([list isKindOfClass:NSArray.class]) [self.onlineRooms addObjectsFromArray:list];
            self.statusLabel.text = [NSString stringWithFormat:@"%lu partie(s) publique(s) · %lu partie(s) LAN.",
                                     (unsigned long)self.onlineRooms.count, (unsigned long)self.lanRooms.count];
            [self.table reloadData];
        });
    }] resume];
}

- (void)createRoomTapped {
    NSString* levelKey = @(kOMaps[MAX(0, MIN(4, _mapSeg.selectedSegmentIndex))].key);
    NSString* modeKey  = kOModeKeys[MAX(0, MIN(3, _modeSeg.selectedSegmentIndex))];
    int bots = (int)_botStepper.value;
    BOOL isPrivate = _privateSwitch.isOn;
    NSString* roomName = _roomNameField.text.length ? _roomNameField.text : @"Partie BF3";

    char localEp[64] = {}, pubEp[64] = {};
    int bindPort = bf3_p2p_probe_stun(0, localEp, sizeof(localEp), pubEp, sizeof(pubEp));
    if (bindPort <= 0) { _statusLabel.text = @"Impossible d'ouvrir un socket UDP local."; return; }
    NSString* locStr = @(localEp);
    NSString* pubStr = @(pubEp);

    NSString* base = [self lobbyUrl];
    if (base.length == 0) {
        // Pure LAN Bonjour host (no lobby server needed)
        NSString* token = [NSString stringWithFormat:@"%08x", arc4random()];
        [self publishBonjourName:roomName map:levelKey mode:modeKey port:bindPort token:token isPrivate:isPrivate];
        [self launchAsHostWithLevel:levelKey mode:modeKey bots:bots bindPort:bindPort token:token relayPath:nil];
        return;
    }

    if ([base hasSuffix:@"/"]) base = [base substringToIndex:base.length - 1];
    NSURL* url = [NSURL URLWithString:[base stringByAppendingString:@"/api/rooms"]];
    NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = @"POST";
    [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
    NSDictionary* payload = @{
        @"name": roomName, @"map": levelKey, @"mode": modeKey, @"bots": @(bots),
        @"maxPlayers": @(2), @"isPrivate": @(isPrivate),
        @"hostLocal": locStr, @"hostPublic": pubStr
    };
    req.HTTPBody = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
    _statusLabel.text = @"Création de la partie en ligne…";
    if (!g_onlineSession) g_onlineSession = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.ephemeralSessionConfiguration];
    [[g_onlineSession dataTaskWithRequest:req completionHandler:^(NSData* data, NSURLResponse* resp, NSError* err) {
        (void)resp;
        dispatch_async(dispatch_get_main_queue(), ^{
            NSDictionary* j = (!err && data) ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
            NSString* roomId = [j isKindOfClass:NSDictionary.class] ? j[@"roomId"] : nil;
            NSString* secret = [j isKindOfClass:NSDictionary.class] ? j[@"hostSecret"] : nil;
            NSString* token  = [j isKindOfClass:NSDictionary.class] ? j[@"peerToken"] : nil;
            NSString* code   = [j isKindOfClass:NSDictionary.class] && [j[@"privateCode"] isKindOfClass:NSString.class] ? j[@"privateCode"] : nil;
            NSString* relay  = [j isKindOfClass:NSDictionary.class] ? j[@"relayPath"] : nil;
            if (!roomId || !token) {
                self.statusLabel.text = @"Échec de création sur le lobby (vérifiez l'URL).";
                return;
            }
            if (!isPrivate) [self publishBonjourName:roomName map:levelKey mode:modeKey port:bindPort token:token isPrivate:NO];
            StartHostHeartbeat(base, roomId, secret);
            if (code.length > 0) {
                UIPasteboard.generalPasteboard.string = code;
                UIAlertController* ac = [UIAlertController alertControllerWithTitle:@"Partie privée créée"
                                                                            message:[NSString stringWithFormat:@"Code à partager : %@\n(copié dans le presse-papiers)", code]
                                                                     preferredStyle:UIAlertControllerStyleAlert];
                [ac addAction:[UIAlertAction actionWithTitle:@"Lancer" style:UIAlertActionStyleDefault handler:^(UIAlertAction* a) {
                    (void)a;
                    [self launchAsHostWithLevel:levelKey mode:modeKey bots:bots bindPort:bindPort token:token relayPath:relay];
                }]];
                [self.overlay.window.rootViewController presentViewController:ac animated:YES completion:nil];
            } else {
                [self launchAsHostWithLevel:levelKey mode:modeKey bots:bots bindPort:bindPort token:token relayPath:relay];
            }
        });
    }] resume];
}

- (void)publishBonjourName:(NSString*)name map:(NSString*)map mode:(NSString*)mode port:(int)port token:(NSString*)token isPrivate:(BOOL)priv {
    if (priv) return;
    if (g_bonjourHost) { [g_bonjourHost stop]; g_bonjourHost = nil; }
    g_bonjourHost = [[NSNetService alloc] initWithDomain:@"local." type:@"_bf3recomp._udp." name:name port:port];
    NSDictionary* txt = @{
        @"map": [map dataUsingEncoding:NSUTF8StringEncoding],
        @"mode": [mode dataUsingEncoding:NSUTF8StringEncoding],
        @"tok": [token dataUsingEncoding:NSUTF8StringEncoding],
    };
    [g_bonjourHost setTXTRecordData:[NSNetService dataFromTXTRecordDictionary:txt]];
    [g_bonjourHost publish];
}

- (void)launchAsHostWithLevel:(NSString*)level mode:(NSString*)mode bots:(int)bots bindPort:(int)port token:(NSString*)token relayPath:(NSString*)relay {
    setenv("BF3_ONLINE_MODE", "host", 1);
    setenv("BF3_ONLINE_TOKEN", token.UTF8String, 1);
    char pbuf[16]; snprintf(pbuf, sizeof(pbuf), "%d", port);
    setenv("BF3_ONLINE_BIND_PORT", pbuf, 1);
    unsetenv("BF3_ONLINE_PEER_LOCAL");
    unsetenv("BF3_ONLINE_PEER_PUBLIC");
    if (relay.length) StartWebSocketRelay([self lobbyUrl], relay);
    [self dismiss];
    if (_onLaunch) _onLaunch(level, mode, bots);
}

- (void)joinByCodeTapped {
    NSString* code = [_codeField.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].uppercaseString;
    if (code.length < 4) { _statusLabel.text = @"Entrez un code privé valide (6 caractères)."; return; }
    [self joinOnlineRoomId:nil privateCode:code];
}

- (void)joinOnlineRoomId:(NSString*)roomId privateCode:(NSString*)code {
    NSString* base = [self lobbyUrl];
    if (!base.length) { _statusLabel.text = @"Configurez d'abord l'URL du serveur de lobby."; return; }
    if ([base hasSuffix:@"/"]) base = [base substringToIndex:base.length - 1];
    char localEp[64] = {}, pubEp[64] = {};
    int bindPort = bf3_p2p_probe_stun(0, localEp, sizeof(localEp), pubEp, sizeof(pubEp));
    if (bindPort <= 0) { _statusLabel.text = @"Impossible d'ouvrir un socket UDP local."; return; }

    NSString* endpoint = code ? [base stringByAppendingString:@"/api/rooms/join-code"]
                              : [NSString stringWithFormat:@"%@/api/rooms/%@/join", base, roomId];
    NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:endpoint]];
    req.HTTPMethod = @"POST";
    [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
    NSMutableDictionary* body = [@{ @"clientLocal": @(localEp), @"clientPublic": @(pubEp) } mutableCopy];
    if (code) body[@"code"] = code;
    req.HTTPBody = [NSJSONSerialization dataWithJSONObject:body options:0 error:nil];
    _statusLabel.text = @"Connexion à la partie…";
    if (!g_onlineSession) g_onlineSession = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.ephemeralSessionConfiguration];
    [[g_onlineSession dataTaskWithRequest:req completionHandler:^(NSData* data, NSURLResponse* resp, NSError* err) {
        (void)resp;
        dispatch_async(dispatch_get_main_queue(), ^{
            NSDictionary* j = (!err && data) ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
            NSString* token = [j isKindOfClass:NSDictionary.class] ? j[@"peerToken"] : nil;
            NSString* map   = [j isKindOfClass:NSDictionary.class] ? j[@"map"] : nil;
            NSString* mode  = [j isKindOfClass:NSDictionary.class] ? j[@"mode"] : nil;
            NSString* hLoc  = [j isKindOfClass:NSDictionary.class] && [j[@"hostLocal"] isKindOfClass:NSString.class] ? j[@"hostLocal"] : @"";
            NSString* hPub  = [j isKindOfClass:NSDictionary.class] && [j[@"hostPublic"] isKindOfClass:NSString.class] ? j[@"hostPublic"] : @"";
            NSString* relay = [j isKindOfClass:NSDictionary.class] ? j[@"relayPath"] : nil;
            if (!token || !map || !mode) {
                self.statusLabel.text = @"Partie introuvable, pleine ou code invalide.";
                return;
            }
            setenv("BF3_ONLINE_MODE", "client", 1);
            setenv("BF3_ONLINE_TOKEN", token.UTF8String, 1);
            char pbuf[16]; snprintf(pbuf, sizeof(pbuf), "%d", bindPort);
            setenv("BF3_ONLINE_BIND_PORT", pbuf, 1);
            setenv("BF3_ONLINE_PEER_LOCAL", hLoc.UTF8String, 1);
            setenv("BF3_ONLINE_PEER_PUBLIC", hPub.UTF8String, 1);
            if (relay.length) StartWebSocketRelay(base, relay);
            [self dismiss];
            if (self.onLaunch) self.onLaunch(map, mode, 0);
        });
    }] resume];
}

// --- UITableView (combined LAN + Online public list; ZERO IP addresses shown) ---
- (NSInteger)tableView:(UITableView*)tv numberOfRowsInSection:(NSInteger)sec {
    (void)tv; (void)sec;
    return (NSInteger)(_lanRooms.count + _onlineRooms.count);
}

- (UITableViewCell*)tableView:(UITableView*)tv cellForRowAtIndexPath:(NSIndexPath*)ip {
    UITableViewCell* cell = [tv dequeueReusableCellWithIdentifier:@"r"]
        ?: [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"r"];
    cell.backgroundColor = [UIColor colorWithWhite:0.13 alpha:1.0];
    cell.textLabel.textColor = UIColor.whiteColor;
    cell.textLabel.font = [UIFont systemFontOfSize:13 weight:UIFontWeightBold];
    cell.detailTextLabel.textColor = [UIColor colorWithWhite:0.75 alpha:1.0];
    cell.detailTextLabel.font = [UIFont systemFontOfSize:11 weight:UIFontWeightRegular];

    BOOL isLan = ip.row < (NSInteger)_lanRooms.count;
    NSDictionary* r = isLan ? _lanRooms[ip.row] : _onlineRooms[ip.row - _lanRooms.count];
    NSString* tag = isLan ? @"[LAN] " : @"[En ligne] ";
    cell.textLabel.text = [tag stringByAppendingString:(r[@"name"] ?: @"Partie BF3")];
    cell.detailTextLabel.text = [NSString stringWithFormat:@"%@ · %@ · %@/%@ joueurs",
                                 MapDisplayName(r[@"map"]), r[@"mode"] ?: @"tdm",
                                 r[@"players"] ?: @1, r[@"maxPlayers"] ?: @2];
    return cell;
}

- (void)tableView:(UITableView*)tv didSelectRowAtIndexPath:(NSIndexPath*)ip {
    [tv deselectRowAtIndexPath:ip animated:YES];
    BOOL isLan = ip.row < (NSInteger)_lanRooms.count;
    if (isLan) {
        NSDictionary* r = _lanRooms[ip.row];
        NSString* ep = r[@"endpoint"];
        NSString* token = r[@"token"] ?: @"bf300001";
        NSString* map = r[@"map"] ?: @"MP_Subway";
        NSString* mode = r[@"mode"] ?: @"tdm";
        setenv("BF3_ONLINE_MODE", "client", 1);
        setenv("BF3_ONLINE_TOKEN", token.UTF8String, 1);
        setenv("BF3_ONLINE_BIND_PORT", "0", 1);
        setenv("BF3_ONLINE_PEER_LOCAL", ep.UTF8String, 1);
        unsetenv("BF3_ONLINE_PEER_PUBLIC");
        [self dismiss];
        if (_onLaunch) _onLaunch(map, mode, 0);
    } else {
        NSDictionary* r = _onlineRooms[ip.row - _lanRooms.count];
        [self joinOnlineRoomId:r[@"id"] privateCode:nil];
    }
}

// --- NSNetServiceBrowser (Bonjour LAN discovery) ---
- (void)netServiceBrowser:(NSNetServiceBrowser*)b didFindService:(NSNetService*)svc moreComing:(BOOL)more {
    (void)b; (void)more;
    svc.delegate = self;
    [_resolvingServices addObject:svc];
    [svc resolveWithTimeout:5.0];
}

- (void)netServiceDidResolveAddress:(NSNetService*)sender {
    NSData* txtData = sender.TXTRecordData;
    NSDictionary* txt = txtData ? [NSNetService dictionaryFromTXTRecordData:txtData] : @{};
    NSString* map  = txt[@"map"]  ? [[NSString alloc] initWithData:txt[@"map"]  encoding:NSUTF8StringEncoding] : @"MP_Subway";
    NSString* mode = txt[@"mode"] ? [[NSString alloc] initWithData:txt[@"mode"] encoding:NSUTF8StringEncoding] : @"tdm";
    NSString* tok  = txt[@"tok"]  ? [[NSString alloc] initWithData:txt[@"tok"]  encoding:NSUTF8StringEncoding] : @"bf300001";
    NSString* ipStr = nil;
    for (NSData* addrData in sender.addresses) {
        const struct sockaddr* sa = (const struct sockaddr*)addrData.bytes;
        if (sa && sa->sa_family == AF_INET) {
            char buf[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &((const struct sockaddr_in*)sa)->sin_addr, buf, sizeof(buf));
            ipStr = [NSString stringWithFormat:@"%s:%ld", buf, (long)sender.port];
            break;
        }
    }
    if (!ipStr) return;
    NSDictionary* entry = @{ @"name": sender.name ?: @"LAN", @"map": map, @"mode": mode,
                             @"token": tok, @"endpoint": ipStr, @"players": @1, @"maxPlayers": @2 };
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.lanRooms addObject:entry];
        [self.table reloadData];
    });
}
@end
