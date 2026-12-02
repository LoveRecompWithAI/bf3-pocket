#pragma once
#import <UIKit/UIKit.h>

// Presents the Online P2P overlay ("Créer une partie" / "Rejoindre" + Bonjour LAN discovery)
// inside `hostView`. When the user creates or joins a match, sets BF3_MP / BF3_ONLINE_* env vars
// and invokes `onLaunch(levelKey, modeKey, bots)`.
@interface BF3OnlineController : NSObject
- (instancetype)initInView:(UIView*)hostView
                 documents:(NSString*)docs
                  onLaunch:(void (^)(NSString* levelKey, NSString* modeKey, int bots))onLaunch
                   onClose:(void (^)(void))onClose;
- (void)layout;
- (void)dismiss;
@end
