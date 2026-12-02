#pragma once
#import <UIKit/UIKit.h>

// Current version of the legal attestation text. Bumping this re-prompts users on launch.
#define BF3_ATTESTATION_VERSION 1

// Returns YES if this IPA was built with the personal-build flag (Info.plist BF3PersonalBuild=YES).
BOOL BF3IsPersonalBuild(void);

// Returns the active language code ("en", "fr", "de", "es", "it", "pl", "ru").
// Auto-detects the iPhone's language if supported, otherwise falls back to "en".
NSString* BF3CurrentLanguageCode(void);

// Persists the language code and forwards it to the Xbox 360 kernel emulation (bf3_set_language).
void BF3SetLanguageCode(NSString* code);

// Localized UI string for the launcher menus in BF3CurrentLanguageCode().
NSString* BF3Loc(NSString* key);

// Runs the first-launch onboarding flow (Attestation -> Language selector) before anything else.
// Returns YES only if the user accepted the attestation; exits/returns NO otherwise.
BOOL BF3RunOnboarding(void);

// Presents the Settings overlay (language picker + "restart to apply" notice + review attestation)
// inside `hostView`. Calls `onLanguageChanged` when the user picks a new language.
@interface BF3SettingsOverlay : NSObject
- (instancetype)initInView:(UIView*)hostView
         onLanguageChanged:(void (^)(NSString* newLang))onLanguageChanged
                   onClose:(void (^)(void))onClose;
- (void)layout;
- (void)dismiss;
@end
