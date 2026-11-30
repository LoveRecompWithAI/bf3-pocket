#pragma once
// Battlefield 3 (Xbox 360, Disc 2 Single-Player Campaign, Title ID 0x45410950)
// Module addresses and entry points.

#define MW2_TITLE_NAME          "Battlefield 3"
#define BF3_TITLE_ID            0x45410950u

// Default.xex (BF.Launcher_Xenon_Retail)
#define BF3_LAUNCHER_BASE       0x82000000u
#define BF3_LAUNCHER_SIZE       0x000C0000u
#define BF3_LAUNCHER_CODE_BASE  0x82010000u
#define BF3_LAUNCHER_CODE_SIZE  0x0000C650u
#define BF3_LAUNCHER_FUNC_TBL   0x82100000u
#define BF3_LAUNCHER_ENTRY      0x82017B98u   // _xstart

// BF.Main.xex (BF.Main.dll)
#define BF3_MAIN_IMAGE_BASE     0x82D80000u
#define BF3_MAIN_IMAGE_SIZE     0x014E0000u
#define BF3_MAIN_CODE_BASE      0x82FC0000u
#define BF3_MAIN_CODE_SIZE      0x01026A44u
#define BF3_MAIN_FUNC_TABLE     0x84260000u
#define BF3_MAIN_ENTRY          0x838B6040u   // _DllMainCRTStartup(hModule, DLL_PROCESS_ATTACH, 0)
#define BF3_MAIN_ORDINAL_1      0x82FEA050u   // Export Ordinal 1: main Frostbite 2 entry

// Engine.BuildInfo.xex (Engine.BuildInfo.dll)
#define BF3_BUILDINFO_BASE      0x89000000u
#define BF3_BUILDINFO_SIZE      0x00100000u
#define BF3_BUILDINFO_CODE_BASE 0x89010000u
#define BF3_BUILDINFO_CODE_SIZE 0x0000FDEEu
#define BF3_BUILDINFO_FUNC_TBL  0x89100000u
#define BF3_BUILDINFO_ENTRY     0x89010E90u   // _DllMainCRTStartup
#define BF3_BUILDINFO_ORDINAL_1 0x89010CD0u   // Export Ordinal 1: GetBuildInfo()
