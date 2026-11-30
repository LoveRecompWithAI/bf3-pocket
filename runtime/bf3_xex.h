#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

struct PPCContext;

namespace bf3
{
    struct LoadedModule
    {
        std::string name;
        uint32_t imageBase = 0;
        uint32_t imageSize = 0;
        uint32_t entryPoint = 0;
        uint32_t xexHeaderVa = 0;
        uint32_t xexHeaderSize = 0;
        uint32_t ldrEntryVa = 0;
        bool dllAttached = false;
    };

    // Loads BF.Main.xex and Engine.BuildInfo.xex (from XEX2 files or flat .img) into guest memory,
    // places their XEX2 headers & LDR_DATA_TABLE_ENTRY structs in guest memory,
    // populates IAT function thunks + all 13 kernel kVariable imports.
    bool LoadModules(const std::filesystem::path& gameRoot,
                     const std::filesystem::path& overrideMainXex = {},
                     const std::filesystem::path& overrideBuildInfoXex = {});

    const LoadedModule* LauncherModule();
    const LoadedModule* MainModule();
    const LoadedModule* BuildInfoModule();
    LoadedModule* FindModule(const std::string& guestNameOrPath);
    LoadedModule* FindModuleByHandle(uint32_t handleOrBase);

    // Runs Engine.BuildInfo's _DllMainCRTStartup(0x89000000, DLL_PROCESS_ATTACH, 0) once on demand.
    void EnsureModuleAttached(LoadedModule& mod, const PPCContext& caller);

    // Parses XEX2 optional headers at xexHeaderBase according to Xbox 360 RtlImageXexHeaderField rules.
    uint32_t RtlImageXexHeaderFieldImpl(uint32_t xexHeaderBase, uint32_t fieldKey);

    // Resolves XEX export by ordinal from a loaded module's XEX securityInfo->exportTable or PE export dir.
    uint32_t ResolveExportOrdinal(const LoadedModule& mod, uint32_t ordinal);
    void RegisterDynamicFunc(uint32_t guestAddr, void (*fn)(PPCContext&, uint8_t*));
}
