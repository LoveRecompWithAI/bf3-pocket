#pragma once
#import <UIKit/UIKit.h>

// Presents the interactive ISO / manual import screen when game data is not yet present.
// Supports selecting Disc 1 & Disc 2 Xbox 360 .iso (or .7z) files via UIDocumentPickerViewController
// with security-scoped direct streaming (zero full ISO copy), auto-detection, EU verification,
// free-space check, global progress + ETA, cancel/resume, and manual Files-app fallback.
// Returns the ready game directory path, or nil if the user quit.
NSString* BF3RunImportUI(NSString* documentsDir, NSString* mpDir);
