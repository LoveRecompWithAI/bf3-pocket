// Objective-C, ios/Sources/BF3Launcher/onboarding.m, iOS 17+ ARM64 (UIKit + SDL3)
// First-launch legal attestation (9 languages), EU language picker (7 full EU languages),
// localized launcher strings, and in-launcher Settings overlay.
#import <UIKit/UIKit.h>
#include "bf3_ios.h"
#include "bf3_onboarding.h"

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <stdlib.h>

typedef struct {
    const char* code;
    const char* nativeName;
    BOOL        inGameSupported; // present with full text+voices in EU Xbox 360 disc
} BF3LangDef;

static const BF3LangDef kAllLangs[] = {
    { "en", "English",    YES },
    { "fr", "Français",   YES },
    { "de", "Deutsch",    YES },
    { "es", "Español",    YES },
    { "it", "Italiano",   YES },
    { "pl", "Polski",     YES },
    { "ru", "Русский",    YES },
    { "pt", "Português",  NO  }, // Attestation translation only (absent from EU disc Loc/)
    { "cs", "Čeština",    NO  }, // Attestation translation only (cs.sb has no voices / no Xbox XC_LANGUAGE id)
};
enum { kAllLangCount = sizeof(kAllLangs) / sizeof(kAllLangs[0]) };

BOOL BF3IsPersonalBuild(void) {
    id v = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"BF3PersonalBuild"];
    return [v respondsToSelector:@selector(boolValue)] && [v boolValue];
}

static NSString* DetectSystemGameLang(void) {
    NSString* pref = NSLocale.preferredLanguages.firstObject ?: @"en";
    NSString* prefix = pref.length >= 2 ? [[pref substringToIndex:2] lowercaseString] : @"en";
    for (int i = 0; i < kAllLangCount; ++i) {
        if (kAllLangs[i].inGameSupported && [prefix isEqualToString:@(kAllLangs[i].code)])
            return @(kAllLangs[i].code);
    }
    return @"en";
}

static NSString* DetectSystemAttestationLang(void) {
    NSString* pref = NSLocale.preferredLanguages.firstObject ?: @"en";
    NSString* prefix = pref.length >= 2 ? [[pref substringToIndex:2] lowercaseString] : @"en";
    for (int i = 0; i < kAllLangCount; ++i) {
        if ([prefix isEqualToString:@(kAllLangs[i].code)])
            return @(kAllLangs[i].code);
    }
    return @"en";
}

NSString* BF3CurrentLanguageCode(void) {
    NSString* saved = [NSUserDefaults.standardUserDefaults stringForKey:@"bf3_lang"];
    if (saved.length >= 2) {
        for (int i = 0; i < kAllLangCount; ++i) {
            if (kAllLangs[i].inGameSupported && [saved isEqualToString:@(kAllLangs[i].code)])
                return saved;
        }
    }
    return DetectSystemGameLang();
}

void BF3SetLanguageCode(NSString* code) {
    if (!code || code.length < 2) code = @"en";
    [NSUserDefaults.standardUserDefaults setObject:code forKey:@"bf3_lang"];
    [NSUserDefaults.standardUserDefaults setBool:YES forKey:@"bf3_lang_chosen"];
    [NSUserDefaults.standardUserDefaults synchronize];
    setenv("BF3_LANG", code.UTF8String, 1);
    bf3_set_language(code.UTF8String);
}

// ---- Multilingual Attestation Texts (9 languages, identical legal formulation) ----------
static NSDictionary<NSString*, NSDictionary<NSString*, NSString*>*>* AttestationTable(void) {
    static NSDictionary* t = nil;
    if (!t) {
        t = @{
            @"en": @{
                @"title":  @"LEGAL NOTICE & ATTESTATION",
                @"body":   @"This application does not contain or provide the game.\n\n"
                           @"I attest that I legally own a copy of Battlefield 3 (Xbox 360 version) "
                           @"and that I am its legitimate user.",
                @"accept": @"I ACCEPT",
                @"quit":   @"QUIT",
                @"close":  @"CLOSE",
            },
            @"fr": @{
                @"title":  @"MENTION LÉGALE & ATTESTATION",
                @"body":   @"Cette application ne contient ni ne fournit le jeu.\n\n"
                           @"J'atteste que je possède légalement une copie de Battlefield 3 (version Xbox 360) "
                           @"et que j'en suis l'utilisateur légitime.",
                @"accept": @"J'ACCEPTE",
                @"quit":   @"QUITTER",
                @"close":  @"FERMER",
            },
            @"de": @{
                @"title":  @"RECHTLICHER HINWEIS & BESTÄTIGUNG",
                @"body":   @"Diese Anwendung enthält das Spiel nicht und stellt es nicht bereit.\n\n"
                           @"Ich bestätige, dass ich legal eine Kopie von Battlefield 3 (Xbox 360-Version) besitze "
                           @"und deren rechtmäßiger Nutzer bin.",
                @"accept": @"ICH AKZEPTIERE",
                @"quit":   @"BEENDEN",
                @"close":  @"SCHLIESSEN",
            },
            @"es": @{
                @"title":  @"AVISO LEGAL Y DECLARACIÓN",
                @"body":   @"Esta aplicación no contiene ni proporciona el juego.\n\n"
                           @"Declaro que poseo legalmente una copia de Battlefield 3 (versión Xbox 360) "
                           @"y que soy su usuario legítimo.",
                @"accept": @"ACEPTO",
                @"quit":   @"SALIR",
                @"close":  @"CERRAR",
            },
            @"it": @{
                @"title":  @"AVVISO LEGALE E ATTESTAZIONE",
                @"body":   @"Questa applicazione non contiene né fornisce il gioco.\n\n"
                           @"Attesto di possedere legalmente una copia di Battlefield 3 (versione Xbox 360) "
                           @"e di esserne l'utente legittimo.",
                @"accept": @"ACCETTO",
                @"quit":   @"ESCI",
                @"close":  @"CHIUDI",
            },
            @"pt": @{
                @"title":  @"AVISO LEGAL E DECLARAÇÃO",
                @"body":   @"Esta aplicação não contém nem fornece o jogo.\n\n"
                           @"Declaro que possuo legalmente uma cópia de Battlefield 3 (versão Xbox 360) "
                           @"e que sou o seu utilizador legítimo.",
                @"accept": @"ACEITO",
                @"quit":   @"SAIR",
                @"close":  @"FECHAR",
            },
            @"pl": @{
                @"title":  @"INFORMACJA PRAWNA I OŚWIADCZENIE",
                @"body":   @"Ta aplikacja nie zawiera ani nie udostępnia gry.\n\n"
                           @"Oświadczam, że legalnie posiadam kopię gry Battlefield 3 (wersja Xbox 360) "
                           @"i jestem jej uprawnionym użytkownikiem.",
                @"accept": @"AKCEPTUJĘ",
                @"quit":   @"WYJDŹ",
                @"close":  @"ZAMKNIJ",
            },
            @"ru": @{
                @"title":  @"ПРАВОВОЕ УВЕДОМЛЕНИЕ И ПОДТВЕРЖДЕНИЕ",
                @"body":   @"Данное приложение не содержит и не предоставляет игру.\n\n"
                           @"Я подтверждаю, что легально владею копией Battlefield 3 (версия для Xbox 360) "
                           @"и являюсь её законным пользователем.",
                @"accept": @"ПРИНИМАЮ",
                @"quit":   @"ВЫЙТИ",
                @"close":  @"ЗАКРЫТЬ",
            },
            @"cs": @{
                @"title":  @"PRÁVNÍ UPOZORNĚNÍ A PROHLÁŠENÍ",
                @"body":   @"Tato aplikace neobsahuje ani neposkytuje samotnou hru.\n\n"
                           @"Prohlašuji, že legálně vlastním kopii hry Battlefield 3 (verze pro Xbox 360) "
                           @"a jsem jejím oprávněným uživatelem.",
                @"accept": @"SOUHLASÍM",
                @"quit":   @"UKONČIT",
                @"close":  @"ZAVŘÍT",
            },
        };
    }
    return t;
}

// ---- Localized Launcher UI Strings (7 full EU game languages) ---------------------------
NSString* BF3Loc(NSString* key) {
    static NSDictionary<NSString*, NSDictionary<NSString*, NSString*>*>* ui = nil;
    if (!ui) {
        ui = @{
            @"en": @{
                @"choose_mode":    @"CHOOSE A MODE",
                @"campaign":       @"CAMPAIGN",
                @"online_p2p":     @"ONLINE (P2P)",
                @"settings_btn":   @"LANGUAGE / SETTINGS",
                @"mp_local_hdr":   @"LOCAL MULTIPLAYER — VS BOTS (OFFLINE)",
                @"launch_match":   @"START MATCH",
                @"cancel":         @"CANCEL",
                @"lang_title":     @"SELECT LANGUAGE",
                @"lang_sub":       @"Applies to launcher menus and in-game text, subtitles & voices (European disc).",
                @"lang_continue":  @"CONTINUE",
                @"settings_hdr":   @"SETTINGS & LANGUAGE",
                @"restart_hint":   @"Language saved — restart the game to apply if already running.",
                @"review_attest":  @"REVIEW LEGAL ATTESTATION",
                @"close":          @"CLOSE",
                @"personal_warn":  @"PERSONAL BUILD — DO NOT DISTRIBUTE",
            },
            @"fr": @{
                @"choose_mode":    @"CHOISISSEZ UN MODE",
                @"campaign":       @"CAMPAGNE",
                @"online_p2p":     @"EN LIGNE (P2P)",
                @"settings_btn":   @"LANGUE / RÉGLAGES",
                @"mp_local_hdr":   @"MULTIJOUEUR LOCAL — CONTRE DES BOTS (HORS LIGNE)",
                @"launch_match":   @"LANCER LA PARTIE",
                @"cancel":         @"ANNULER",
                @"lang_title":     @"CHOIX DE LA LANGUE",
                @"lang_sub":       @"S'applique au launcher et au jeu (textes, sous-titres et voix — version européenne).",
                @"lang_continue":  @"CONTINUER",
                @"settings_hdr":   @"RÉGLAGES & LANGUE",
                @"restart_hint":   @"Langue enregistrée — redémarrez le jeu pour appliquer.",
                @"review_attest":  @"REVOIR L'ATTESTATION LÉGALE",
                @"close":          @"FERMER",
                @"personal_warn":  @"BUILD PERSONNEL — NE PAS DISTRIBUER",
            },
            @"de": @{
                @"choose_mode":    @"MODUS WÄHLEN",
                @"campaign":       @"KAMPAGNE",
                @"online_p2p":     @"ONLINE (P2P)",
                @"settings_btn":   @"SPRACHE / OPTIONEN",
                @"mp_local_hdr":   @"LOKALER MEHRSPIELER — GEGEN BOTS (OFFLINE)",
                @"launch_match":   @"SPIEL STARTEN",
                @"cancel":         @"ABBRECHEN",
                @"lang_title":     @"SPRACHE WÄHLEN",
                @"lang_sub":       @"Gilt für Launcher und Spiel (Text, Untertitel & Sprache — EU-Version).",
                @"lang_continue":  @"WEITER",
                @"settings_hdr":   @"OPTIONEN & SPRACHE",
                @"restart_hint":   @"Sprache gespeichert — Spiel neu starten zum Anwenden.",
                @"review_attest":  @"RECHTLICHE BESTÄTIGUNG ANZEIGEN",
                @"close":          @"SCHLIESSEN",
                @"personal_warn":  @"PERSÖNLICHER BUILD — NICHT WEITERGEBEN",
            },
            @"es": @{
                @"choose_mode":    @"ELIGE UN MODO",
                @"campaign":       @"CAMPAÑA",
                @"online_p2p":     @"EN LÍNEA (P2P)",
                @"settings_btn":   @"IDIOMA / AJUSTES",
                @"mp_local_hdr":   @"MULTIJUGADOR LOCAL — CONTRA BOTS (SIN CONEXIÓN)",
                @"launch_match":   @"INICIAR PARTIDA",
                @"cancel":         @"CANCELAR",
                @"lang_title":     @"SELECCIONAR IDIOMA",
                @"lang_sub":       @"Se aplica al lanzador y al juego (textos, subtítulos y voces — versión europea).",
                @"lang_continue":  @"CONTINUAR",
                @"settings_hdr":   @"AJUSTES E IDIOMA",
                @"restart_hint":   @"Idioma guardado — reinicia el juego para aplicar.",
                @"review_attest":  @"VER DECLARACIÓN LEGAL",
                @"close":          @"CERRAR",
                @"personal_warn":  @"COMPILACIÓN PERSONAL — NO DISTRIBUIR",
            },
            @"it": @{
                @"choose_mode":    @"SCEGLI UNA MODALITÀ",
                @"campaign":       @"CAMPAGNA",
                @"online_p2p":     @"ONLINE (P2P)",
                @"settings_btn":   @"LINGUA / IMPOSTAZIONI",
                @"mp_local_hdr":   @"MULTIGIOCATORE LOCALE — CONTRO BOT (OFFLINE)",
                @"launch_match":   @"AVVIA PARTITA",
                @"cancel":         @"ANNULLA",
                @"lang_title":     @"SELEZIONA LINGUA",
                @"lang_sub":       @"Si applica al launcher e al gioco (testi, sottotitoli e voci — versione europea).",
                @"lang_continue":  @"CONTINUA",
                @"settings_hdr":   @"IMPOSTAZIONI E LINGUA",
                @"restart_hint":   @"Lingua salvata — riavvia il gioco per applicare.",
                @"review_attest":  @"RIVEDI ATTESTAZIONE LEGALE",
                @"close":          @"CHIUDI",
                @"personal_warn":  @"BUILD PERSONALE — NON DISTRIBUIRE",
            },
            @"pl": @{
                @"choose_mode":    @"WYBIERZ TRYB",
                @"campaign":       @"KAMPANIA",
                @"online_p2p":     @"ONLINE (P2P)",
                @"settings_btn":   @"JĘZYK / USTAWIENIA",
                @"mp_local_hdr":   @"GRA LOKALNA — Z BOTAMI (OFFLINE)",
                @"launch_match":   @"URUCHOM MECZ",
                @"cancel":         @"ANULUJ",
                @"lang_title":     @"WYBIERZ JĘZYK",
                @"lang_sub":       @"Dotyczy launchera i gry (tekst, napisy i głosy — wersja europejska).",
                @"lang_continue":  @"DALEJ",
                @"settings_hdr":   @"USTAWIENIA I JĘZYK",
                @"restart_hint":   @"Zapisano język — uruchom ponownie grę, aby zastosować.",
                @"review_attest":  @"POKAŻ OŚWIADCZENIE PRAWNE",
                @"close":          @"ZAMKNIJ",
                @"personal_warn":  @"WERSJA PRYWATNA — NIE ROZPOWSZECHNIAĆ",
            },
            @"ru": @{
                @"choose_mode":    @"ВЫБЕРИТЕ РЕЖИМ",
                @"campaign":       @"КАМПАНИЯ",
                @"online_p2p":     @"ОНЛАЙН (P2P)",
                @"settings_btn":   @"ЯЗЫК / НАСТРОЙКИ",
                @"mp_local_hdr":   @"ЛОКАЛЬНАЯ ИГРА — ПРОТИВ БОТОВ (ОФЛАЙН)",
                @"launch_match":   @"НАЧАТЬ МАТЧ",
                @"cancel":         @"ОТМЕНА",
                @"lang_title":     @"ВЫБОР ЯЗЫКА",
                @"lang_sub":       @"Применяется к лаунчеру и игре (текст, субтитры и озвучка — европейская версия).",
                @"lang_continue":  @"ПРОДОЛЖИТЬ",
                @"settings_hdr":   @"НАСТРОЙКИ И ЯЗЫК",
                @"restart_hint":   @"Язык сохранён — перезапустите игру для применения.",
                @"review_attest":  @"ПРОСМОТРЕТЬ ПРАВОВОЕ УВЕДОМЛЕНИЕ",
                @"close":          @"ЗАКРЫТЬ",
                @"personal_warn":  @"ЛИЧНАЯ СБОРКА — НЕ РАСПРОСТРАНЯТЬ",
            },
        };
    }
    NSString* lang = BF3CurrentLanguageCode();
    return ui[lang][key] ?: ui[@"en"][key] ?: key;
}

static UIButton* MakeBtn(NSString* title, CGFloat size, UIColor* bg) {
    UIButton* b = [UIButton buttonWithType:UIButtonTypeSystem];
    [b setTitle:title forState:UIControlStateNormal];
    [b setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
    b.titleLabel.font = [UIFont systemFontOfSize:size weight:UIFontWeightHeavy];
    b.titleLabel.adjustsFontSizeToFitWidth = YES;
    b.backgroundColor = bg;
    b.layer.cornerRadius = 10;
    b.layer.borderWidth = 1.1;
    b.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.25].CGColor;
    return b;
}

static UILabel* MakeLbl(NSString* text, CGFloat size, UIFontWeight w, NSTextAlignment align) {
    UILabel* l = [[UILabel alloc] init];
    l.text = text;
    l.font = [UIFont systemFontOfSize:size weight:w];
    l.textColor = UIColor.whiteColor;
    l.textAlignment = align;
    l.adjustsFontSizeToFitWidth = YES;
    return l;
}

// ---- First-launch Attestation + Language Wizard -----------------------------------------
@interface BF3OnboardingUI : NSObject
@property(nonatomic) int step;            // 0 = attestation, 1 = language picker, 2 = done OK, -1 = quit
@property(nonatomic, copy) NSString* attLang;
@property(nonatomic, copy) NSString* gameLang;
@property(nonatomic, strong) UIView* panel;
@property(nonatomic, strong) UIView* card;
@property(nonatomic, strong) UILabel* warnBanner;
@property(nonatomic, strong) UILabel* titleLbl;
@property(nonatomic, strong) UILabel* bodyLbl;
@property(nonatomic, strong) NSMutableArray<UIButton*>* langBtns;
@property(nonatomic, strong) UIButton* acceptBtn;
@property(nonatomic, strong) UIButton* quitBtn;
@property(nonatomic) BOOL needLangStep;
@end

@implementation BF3OnboardingUI

- (instancetype)initInView:(UIView*)root needAttest:(BOOL)needAttest needLang:(BOOL)needLang {
    if ((self = [super init])) {
        _needLangStep = needLang;
        _step = needAttest ? 0 : (needLang ? 1 : 2);
        _attLang = DetectSystemAttestationLang();
        _gameLang = BF3CurrentLanguageCode();

        _panel = [[UIView alloc] initWithFrame:root.bounds];
        _panel.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        _panel.backgroundColor = [UIColor colorWithRed:0.03 green:0.05 blue:0.08 alpha:1.0];
        [root addSubview:_panel];

        _card = [[UIView alloc] init];
        _card.backgroundColor = [UIColor colorWithRed:0.08 green:0.10 blue:0.15 alpha:1.0];
        _card.layer.cornerRadius = 16;
        _card.layer.borderWidth = 1.2;
        _card.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.20].CGColor;
        [_panel addSubview:_card];

        if (BF3IsPersonalBuild()) {
            _warnBanner = MakeLbl(BF3Loc(@"personal_warn"), 12, UIFontWeightBlack, NSTextAlignmentCenter);
            _warnBanner.backgroundColor = [UIColor colorWithRed:0.85 green:0.42 blue:0.05 alpha:0.95];
            _warnBanner.layer.cornerRadius = 6;
            _warnBanner.clipsToBounds = YES;
            [_card addSubview:_warnBanner];
        }

        _titleLbl = MakeLbl(@"", 20, UIFontWeightBlack, NSTextAlignmentCenter);
        _titleLbl.textColor = [UIColor colorWithRed:1.0 green:0.55 blue:0.14 alpha:1.0];
        [_card addSubview:_titleLbl];

        _bodyLbl = MakeLbl(@"", 14, UIFontWeightMedium, NSTextAlignmentCenter);
        _bodyLbl.numberOfLines = 0;
        _bodyLbl.textColor = [UIColor colorWithWhite:0.92 alpha:1.0];
        [_card addSubview:_bodyLbl];

        _langBtns = [NSMutableArray array];
        for (int i = 0; i < kAllLangCount; ++i) {
            UIButton* b = MakeBtn(@(kAllLangs[i].nativeName), 12, [UIColor colorWithWhite:0.18 alpha:1.0]);
            b.tag = 500 + i;
            [b addTarget:self action:@selector(pickLang:) forControlEvents:UIControlEventTouchUpInside];
            [_langBtns addObject:b];
            [_card addSubview:b];
        }

        _acceptBtn = MakeBtn(@"", 15, [UIColor colorWithRed:0.14 green:0.58 blue:0.34 alpha:0.95]);
        [_acceptBtn addTarget:self action:@selector(onAccept) forControlEvents:UIControlEventTouchUpInside];
        [_card addSubview:_acceptBtn];

        _quitBtn = MakeBtn(@"", 15, [UIColor colorWithRed:0.62 green:0.16 blue:0.16 alpha:0.95]);
        [_quitBtn addTarget:self action:@selector(onQuit) forControlEvents:UIControlEventTouchUpInside];
        [_card addSubview:_quitBtn];

        [self refresh];
    }
    return self;
}

- (void)refresh {
    if (_step == 0) {
        NSDictionary* t = AttestationTable()[_attLang] ?: AttestationTable()[@"en"];
        _titleLbl.text = t[@"title"];
        _bodyLbl.text  = t[@"body"];
        [_acceptBtn setTitle:t[@"accept"] forState:UIControlStateNormal];
        [_quitBtn setTitle:t[@"quit"] forState:UIControlStateNormal];
        _quitBtn.hidden = NO;
        for (int i = 0; i < kAllLangCount; ++i) {
            _langBtns[i].hidden = NO;
            BOOL sel = [_attLang isEqualToString:@(kAllLangs[i].code)];
            _langBtns[i].backgroundColor = sel ? [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:0.95]
                                               : [UIColor colorWithWhite:0.18 alpha:1.0];
        }
    } else if (_step == 1) {
        BF3SetLanguageCode(_gameLang);
        _titleLbl.text = BF3Loc(@"lang_title");
        _bodyLbl.text  = BF3Loc(@"lang_sub");
        [_acceptBtn setTitle:BF3Loc(@"lang_continue") forState:UIControlStateNormal];
        _quitBtn.hidden = YES;
        for (int i = 0; i < kAllLangCount; ++i) {
            BOOL ok = kAllLangs[i].inGameSupported;
            _langBtns[i].hidden = !ok;
            if (ok) {
                BOOL sel = [_gameLang isEqualToString:@(kAllLangs[i].code)];
                _langBtns[i].backgroundColor = sel ? [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:0.95]
                                                   : [UIColor colorWithWhite:0.18 alpha:1.0];
            }
        }
    }
    if (_warnBanner) _warnBanner.text = BF3Loc(@"personal_warn");
}

- (void)pickLang:(UIButton*)sender {
    int idx = (int)(sender.tag - 500);
    if (idx < 0 || idx >= kAllLangCount) return;
    if (_step == 0) {
        _attLang = @(kAllLangs[idx].code);
        if (kAllLangs[idx].inGameSupported) _gameLang = _attLang;
    } else {
        if (kAllLangs[idx].inGameSupported) _gameLang = @(kAllLangs[idx].code);
    }
    [self refresh];
}

- (void)onAccept {
    if (_step == 0) {
        NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
        [d setInteger:BF3_ATTESTATION_VERSION forKey:@"bf3_attestation_version"];
        [d synchronize];
        _step = _needLangStep ? 1 : 2;
        if (_step == 1) [self refresh];
    } else if (_step == 1) {
        BF3SetLanguageCode(_gameLang);
        _step = 2;
    }
}

- (void)onQuit {
    _step = -1;
}

- (void)layout {
    const CGRect b = _panel.bounds;
    const CGFloat cw = MIN(660, b.size.width - 40);
    const CGFloat ch = MIN(360, b.size.height - 24);
    _card.frame = CGRectMake((b.size.width - cw) * 0.5, (b.size.height - ch) * 0.5, cw, ch);

    const CGFloat pad = 18, iw = cw - 2 * pad;
    CGFloat y = 14;
    if (_warnBanner) {
        _warnBanner.frame = CGRectMake(pad, y, iw, 22);
        y += 28;
    }
    _titleLbl.frame = CGRectMake(pad, y, iw, 28); y += 34;

    // Language pills grid
    int visCount = (_step == 0) ? kAllLangCount : 7;
    int cols = (_step == 0) ? 5 : 4;
    int rows = (visCount + cols - 1) / cols;
    const CGFloat bw = (iw - (cols - 1) * 6) / cols;
    const CGFloat bh = 30;
    int vi = 0;
    for (int i = 0; i < kAllLangCount; ++i) {
        if (_langBtns[i].hidden) continue;
        int r = vi / cols, c = vi % cols;
        _langBtns[i].frame = CGRectMake(pad + c * (bw + 6), y + r * (bh + 6), bw, bh);
        vi++;
    }
    y += rows * (bh + 6) + 8;

    const CGFloat btnY = ch - 56;
    _bodyLbl.frame = CGRectMake(pad, y, iw, MAX(48, btnY - y - 10));

    if (_quitBtn.hidden) {
        _acceptBtn.frame = CGRectMake(pad + iw * 0.25, btnY, iw * 0.5, 44);
    } else {
        _quitBtn.frame   = CGRectMake(pad, btnY, iw * 0.44, 44);
        _acceptBtn.frame = CGRectMake(pad + iw * 0.50, btnY, iw * 0.50, 44);
    }
}
@end

BOOL BF3RunOnboarding(void) {
    NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
    const NSInteger acceptedVer = [d integerForKey:@"bf3_attestation_version"];
    const BOOL needAttest = (acceptedVer < BF3_ATTESTATION_VERSION);
    const BOOL needLang   = ![d boolForKey:@"bf3_lang_chosen"];

    // Always propagate the active language to the Xbox 360 kernel emulation right away.
    NSString* lang = BF3CurrentLanguageCode();
    setenv("BF3_LANG", lang.UTF8String, 1);
    bf3_set_language(lang.UTF8String);

    if (!needAttest && !needLang) return YES;

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) return !needAttest;
    SDL_Window* window = SDL_CreateWindow("Battlefield 3", 0, 0, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    UIWindow* uiWindow = window ? (__bridge UIWindow*)SDL_GetPointerProperty(
                                      SDL_GetWindowProperties(window), SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL)
                                : nil;
    UIView* root = uiWindow.rootViewController.view;
    if (!root) {
        if (window) SDL_DestroyWindow(window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
        return !needAttest;
    }

    BF3OnboardingUI* ui = [[BF3OnboardingUI alloc] initInView:root needAttest:needAttest needLang:needLang];
    while (ui.step == 0 || ui.step == 1) {
        [ui layout];
        SDL_Event ev;
        while (SDL_WaitEventTimeout(&ev, 50)) {
            if (ev.type == SDL_EVENT_QUIT) { ui.step = -1; break; }
        }
    }
    const BOOL ok = (ui.step == 2);
    [ui.panel removeFromSuperview];
    SDL_DestroyWindow(window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    if (!ok) exit(0);
    return YES;
}

// ---- In-Launcher Settings Overlay (change language anytime + review attestation) --------
@interface BF3SettingsOverlay ()
@property(nonatomic, strong) UIView* backdrop;
@property(nonatomic, strong) UIView* card;
@property(nonatomic, strong) UILabel* header;
@property(nonatomic, strong) UILabel* hint;
@property(nonatomic, strong) UILabel* attestBox;
@property(nonatomic, strong) NSMutableArray<UIButton*>* langBtns;
@property(nonatomic, strong) UIButton* attestBtn;
@property(nonatomic, strong) UIButton* deleteBtn;
@property(nonatomic, strong) UIButton* closeBtn;
@property(nonatomic) BOOL showingAttest;
@property(nonatomic) BOOL deleteArmed;
@property(nonatomic, copy) void (^onLangChanged)(NSString*);
@property(nonatomic, copy) void (^onClose)(void);
@end

@implementation BF3SettingsOverlay
- (instancetype)initInView:(UIView*)hostView
         onLanguageChanged:(void (^)(NSString*))onLanguageChanged
                   onClose:(void (^)(void))onClose {
    if ((self = [super init])) {
        _onLangChanged = [onLanguageChanged copy];
        _onClose = [onClose copy];
        _backdrop = [[UIView alloc] initWithFrame:hostView.bounds];
        _backdrop.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.78];
        [hostView addSubview:_backdrop];

        _card = [[UIView alloc] init];
        _card.backgroundColor = [UIColor colorWithRed:0.08 green:0.10 blue:0.15 alpha:1.0];
        _card.layer.cornerRadius = 14;
        _card.layer.borderWidth = 1.2;
        _card.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.22].CGColor;
        [_backdrop addSubview:_card];

        _header = MakeLbl(BF3Loc(@"settings_hdr"), 18, UIFontWeightBlack, NSTextAlignmentCenter);
        _header.textColor = [UIColor colorWithRed:1.0 green:0.55 blue:0.14 alpha:1.0];
        [_card addSubview:_header];

        _langBtns = [NSMutableArray array];
        for (int i = 0; i < kAllLangCount; ++i) {
            if (!kAllLangs[i].inGameSupported) continue;
            UIButton* b = MakeBtn(@(kAllLangs[i].nativeName), 13, [UIColor colorWithWhite:0.18 alpha:1.0]);
            b.tag = 700 + i;
            [b addTarget:self action:@selector(pick:) forControlEvents:UIControlEventTouchUpInside];
            [_langBtns addObject:b];
            [_card addSubview:b];
        }

        _hint = MakeLbl(BF3Loc(@"lang_sub"), 12, UIFontWeightMedium, NSTextAlignmentCenter);
        _hint.numberOfLines = 2;
        _hint.textColor = [UIColor colorWithWhite:0.84 alpha:1.0];
        [_card addSubview:_hint];

        _attestBox = MakeLbl(@"", 12, UIFontWeightMedium, NSTextAlignmentCenter);
        _attestBox.numberOfLines = 0;
        _attestBox.hidden = YES;
        _attestBox.textColor = [UIColor colorWithWhite:0.90 alpha:1.0];
        [_card addSubview:_attestBox];

        _attestBtn = MakeBtn(BF3Loc(@"review_attest"), 12, [UIColor colorWithRed:0.20 green:0.28 blue:0.42 alpha:0.95]);
        [_attestBtn addTarget:self action:@selector(toggleAttest) forControlEvents:UIControlEventTouchUpInside];
        [_card addSubview:_attestBtn];

        if (!BF3IsPersonalBuild()) {
            _deleteBtn = MakeBtn(@"SUPPRIMER LES DONNÉES EXTRAITES", 11, [UIColor colorWithRed:0.55 green:0.16 blue:0.16 alpha:0.95]);
            [_deleteBtn addTarget:self action:@selector(onDeleteData) forControlEvents:UIControlEventTouchUpInside];
            [_card addSubview:_deleteBtn];
        }

        _closeBtn = MakeBtn(BF3Loc(@"close"), 14, [UIColor colorWithRed:0.16 green:0.56 blue:0.36 alpha:0.95]);
        [_closeBtn addTarget:self action:@selector(dismiss) forControlEvents:UIControlEventTouchUpInside];
        [_card addSubview:_closeBtn];

        [self refresh];
    }
    return self;
}

- (void)refresh {
    NSString* cur = BF3CurrentLanguageCode();
    _header.text = BF3Loc(@"settings_hdr");
    [_attestBtn setTitle:BF3Loc(@"review_attest") forState:UIControlStateNormal];
    [_closeBtn setTitle:BF3Loc(@"close") forState:UIControlStateNormal];
    for (UIButton* b in _langBtns) {
        int idx = (int)(b.tag - 700);
        BOOL sel = [cur isEqualToString:@(kAllLangs[idx].code)];
        b.backgroundColor = sel ? [UIColor colorWithRed:1.0 green:0.52 blue:0.12 alpha:0.95]
                                : [UIColor colorWithWhite:0.18 alpha:1.0];
    }
    NSDictionary* t = AttestationTable()[cur] ?: AttestationTable()[@"en"];
    _attestBox.text = [NSString stringWithFormat:@"%@\n\n%@", t[@"title"], t[@"body"]];
}

- (void)pick:(UIButton*)sender {
    int idx = (int)(sender.tag - 700);
    if (idx < 0 || idx >= kAllLangCount) return;
    NSString* code = @(kAllLangs[idx].code);
    BF3SetLanguageCode(code);
    _hint.text = BF3Loc(@"restart_hint");
    _hint.textColor = [UIColor colorWithRed:0.45 green:0.92 blue:0.58 alpha:1.0];
    [self refresh];
    if (_onLangChanged) _onLangChanged(code);
}

- (void)onDeleteData {
    if (!_deleteArmed) {
        _deleteArmed = YES;
        [_deleteBtn setTitle:@"CONFIRMER LA SUPPRESSION ?" forState:UIControlStateNormal];
        _hint.text = @"Appuyez à nouveau pour supprimer les fichiers extraits (vos sauvegardes sont conservées).";
        _hint.textColor = [UIColor colorWithRed:1.0 green:0.45 blue:0.35 alpha:1.0];
        return;
    }
    NSString* docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject ?: @"";
    NSString* appSup = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject ?: @"";
    NSString* mpDir = [appSup stringByAppendingPathComponent:@"bf3_mp"];
    bf3_xiso_delete_extracted(docs.fileSystemRepresentation, mpDir.fileSystemRepresentation);
    NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
    [d removeObjectForKey:@"bf3_iso_bookmark_d1"];
    [d removeObjectForKey:@"bf3_iso_bookmark_d2"];
    [d synchronize];
    _deleteArmed = NO;
    [_deleteBtn setTitle:@"DONNÉES SUPPRIMÉES ✓" forState:UIControlStateNormal];
    _deleteBtn.enabled = NO;
    _hint.text = @"Données extraites supprimées. Redémarrez l'app pour réimporter vos ISO.";
    _hint.textColor = [UIColor colorWithRed:0.45 green:0.92 blue:0.58 alpha:1.0];
}

- (void)toggleAttest {
    _showingAttest = !_showingAttest;
    _attestBox.hidden = !_showingAttest;
    _hint.hidden = _showingAttest;
    for (UIButton* b in _langBtns) b.hidden = _showingAttest;
}

- (void)layout {
    if (!_backdrop.superview) return;
    _backdrop.frame = _backdrop.superview.bounds;
    const CGRect b = _backdrop.bounds;
    const CGFloat cw = MIN(560, b.size.width - 40), ch = MIN(320, b.size.height - 28);
    _card.frame = CGRectMake((b.size.width - cw) * 0.5, (b.size.height - ch) * 0.5, cw, ch);
    const CGFloat pad = 16, iw = cw - 2 * pad;
    _header.frame = CGRectMake(pad, 14, iw, 26);

    const CGFloat bw = (iw - 3 * 6) / 4.0, bh = 34;
    for (NSUInteger i = 0; i < _langBtns.count; ++i) {
        _langBtns[i].frame = CGRectMake(pad + (i % 4) * (bw + 6), 52 + (i / 4) * (bh + 6), bw, bh);
    }
    _hint.frame = CGRectMake(pad, 134, iw, 42);
    _attestBox.frame = CGRectMake(pad, 52, iw, ch - 146);
    if (_deleteBtn) {
        _deleteBtn.frame = CGRectMake(pad, ch - 94, iw, 32);
    }
    _attestBtn.frame = CGRectMake(pad, ch - 52, iw * 0.56, 38);
    _closeBtn.frame  = CGRectMake(pad + iw * 0.60, ch - 52, iw * 0.40, 38);
}

- (void)dismiss {
    [_backdrop removeFromSuperview];
    if (_onClose) { void (^cb)(void) = _onClose; _onClose = nil; cb(); }
}
@end
