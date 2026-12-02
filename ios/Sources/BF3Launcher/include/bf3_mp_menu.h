// Objective-C, ios/Sources/BF3Launcher/include/bf3_mp_menu.h, iOS 17+ ARM64
#pragma once
#import <Foundation/Foundation.h>

// Pre-boot launcher menu: "Campagne" or "Multijoueur local (bots)". For multiplayer it installs the
// chosen map from the user's Disc 1 .7z on demand and exports the BF3_MP_* session variables the
// runtime reads at boot. Returns NO if the app should not boot (window closed).
BOOL BF3RunLaunchMenu(NSString* documentsDir);

// Application Support folder holding extracted multiplayer data (excluded from iCloud backup).
NSString* BF3MultiplayerDataDirectory(void);
