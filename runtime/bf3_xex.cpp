#include <ppc_recomp_shared.h>
#include "mp/mp_mode.h"
#include "bf3_xex.h"
#include "title.h"
#include "guest_memory.h"
#include "guest.h"
#include "log.h"
#include "kernel/kernel.h"

#include <aes.hpp>
#include <TinySHA1.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

// Provided by XenonUtils/lzx.cpp
int lzxDecompress(const void* lzxData, size_t lzxLength, void* dst, size_t dstLength,
                  uint32_t windowSize, void* windowData, size_t windowDataLength);

namespace bf3
{
    namespace
    {
        constexpr uint8_t kXex2RetailKey[16] = {
            0x20, 0xB1, 0x85, 0xA5, 0x9D, 0x28, 0xFD, 0xC3,
            0x40, 0x58, 0x3F, 0xBB, 0x08, 0x96, 0xBF, 0x91
        };
        constexpr uint8_t kBlankIv[16] = {};

        uint32_t ReadBe32(const uint8_t* p)
        {
            return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
        }
        uint16_t ReadBe16(const uint8_t* p)
        {
            return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
        }

        const uint8_t* FindOptHeader(const uint8_t* xex, size_t xexSize, uint32_t key, uint32_t* rawValOut = nullptr)
        {
            if (xexSize < 0x18 || std::memcmp(xex, "XEX2", 4) != 0) return nullptr;
            const uint32_t count = ReadBe32(xex + 0x14);
            if (0x18 + size_t(count) * 8 > xexSize) return nullptr;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint8_t* entry = xex + 0x18 + i * 8;
                const uint32_t k = ReadBe32(entry);
                const uint32_t v = ReadBe32(entry + 4);
                if (k == key)
                {
                    if (rawValOut) *rawValOut = v;
                    const uint32_t cls = k & 0xFFu;
                    if (cls == 0 || cls == 1) return entry + 4;
                    if (v < xexSize) return xex + v;
                    return nullptr;
                }
            }
            return nullptr;
        }

        bool ReadFileBytes(const std::filesystem::path& p, std::vector<uint8_t>& out)
        {
            std::ifstream in(p, std::ios::binary);
            if (!in) return false;
            in.seekg(0, std::ios::end);
            const auto sz = in.tellg();
            if (sz <= 0) return false;
            out.resize(size_t(sz));
            in.seekg(0, std::ios::beg);
            return bool(in.read(reinterpret_cast<char*>(out.data()), sz));
        }

        bool DecryptAndDecompressXex(const std::vector<uint8_t>& xex,
                                     std::vector<uint8_t>& flatOut,
                                     uint32_t& baseOut,
                                     uint32_t& entryOut,
                                     uint32_t& headerSizeOut)
        {
            if (xex.size() < 0x20 || std::memcmp(xex.data(), "XEX2", 4) != 0) return false;
            const uint32_t headerSize = ReadBe32(xex.data() + 0x08);
            const uint32_t secOffset  = ReadBe32(xex.data() + 0x10);
            if (headerSize > xex.size() || secOffset + 0x180 > xex.size()) return false;
            headerSizeOut = headerSize;

            const uint8_t* sec = xex.data() + secOffset;
            const uint32_t imageSize = ReadBe32(sec + 0x04);
            baseOut = ReadBe32(sec + 0x110);

            uint32_t optBase = 0;
            if (const uint8_t* p = FindOptHeader(xex.data(), xex.size(), 0x00010201u, &optBase))
                baseOut = ReadBe32(p);
            entryOut = 0;
            if (const uint8_t* p = FindOptHeader(xex.data(), xex.size(), 0x00010100u))
                entryOut = ReadBe32(p);

            const uint8_t* fmt = FindOptHeader(xex.data(), xex.size(), 0x000003FFu);
            if (!fmt) return false;
            const uint32_t fmtSize = ReadBe32(fmt + 0);
            const uint16_t encType = ReadBe16(fmt + 4);
            const uint16_t cmpType = ReadBe16(fmt + 6);

            const size_t payloadLen = xex.size() - headerSize;
            std::vector<uint8_t> decrypted;
            const uint8_t* srcData = xex.data() + headerSize;
            if (encType == 1)
            {
                uint8_t sessionKey[16];
                std::memcpy(sessionKey, sec + 0x150, 16);
                AES_ctx ctx;
                AES_init_ctx_iv(&ctx, kXex2RetailKey, kBlankIv);
                AES_CBC_decrypt_buffer(&ctx, sessionKey, 16);

                decrypted.resize((payloadLen + 15) & ~size_t(15), 0);
                std::memcpy(decrypted.data(), srcData, payloadLen);
                AES_init_ctx_iv(&ctx, sessionKey, kBlankIv);
                AES_CBC_decrypt_buffer(&ctx, decrypted.data(), decrypted.size());
                srcData = decrypted.data();
            }

            flatOut.assign(imageSize, 0);
            if (cmpType == 0)
            {
                std::memcpy(flatOut.data(), srcData, std::min<size_t>(imageSize, payloadLen));
            }
            else if (cmpType == 1)
            {
                const uint32_t numBlocks = (fmtSize - 8) / 8;
                size_t sp = 0, dp = 0;
                for (uint32_t i = 0; i < numBlocks; ++i)
                {
                    const uint32_t dsz = ReadBe32(fmt + 8 + i * 8);
                    const uint32_t zsz = ReadBe32(fmt + 8 + i * 8 + 4);
                    if (sp + dsz > payloadLen || dp + dsz + zsz > flatOut.size())
                        flatOut.resize(dp + dsz + zsz, 0);
                    std::memcpy(flatOut.data() + dp, srcData + sp, dsz);
                    sp += dsz;
                    dp += dsz + zsz;
                }
            }
            else if (cmpType == 2)
            {
                const uint32_t windowSize = ReadBe32(fmt + 8);
                uint32_t blockSize = ReadBe32(fmt + 12);
                uint8_t expectedHash[20];
                std::memcpy(expectedHash, fmt + 16, 20);

                std::vector<uint8_t> lzxStream(payloadLen);
                const uint8_t* p = srcData;
                uint8_t* d = lzxStream.data();
                sha1::SHA1 s;

                while (blockSize != 0)
                {
                    if (size_t(p - srcData) + blockSize > payloadLen + 16) return false;
                    const uint8_t* pNext = p + blockSize;
                    uint8_t digest[20];
                    s.reset();
                    s.processBytes(p, blockSize);
                    s.finalize(digest);
                    if (std::memcmp(digest, expectedHash, 20) != 0)
                    {
                        LOGE("bf3_xex: SHA-1 mismatch in LZX block");
                        return false;
                    }
                    const uint32_t nextBlockSize = ReadBe32(p);
                    std::memcpy(expectedHash, p + 4, 20);
                    p += 24;

                    for (;;)
                    {
                        const size_t chunkSize = (size_t(p[0]) << 8) | size_t(p[1]);
                        p += 2;
                        if (!chunkSize) break;
                        std::memcpy(d, p, chunkSize);
                        p += chunkSize;
                        d += chunkSize;
                    }
                    p = pNext;
                    blockSize = nextBlockSize;
                }

                const int rc = lzxDecompress(lzxStream.data(), size_t(d - lzxStream.data()),
                                             flatOut.data(), imageSize, windowSize, nullptr, 0);
                if (rc != 0)
                {
                    LOGE("bf3_xex: lzxDecompress failed (%d)", rc);
                    return false;
                }
            }
            else
            {
                LOGE("bf3_xex: unsupported compression type %u", cmpType);
                return false;
            }
            return flatOut.size() >= 2 && flatOut[0] == 'M' && flatOut[1] == 'Z';
        }

        // Kernel variable objects shared across loaded modules
        struct KernelVars
        {
            bool initialised = false;
            uint32_t exeModuleHandleVar = 0;   // holds be32(bfMain.ldrEntryVa)
            uint32_t threadObjType = 0;
            uint32_t eventObjType = 0;
            uint32_t debugMonitorData = 0;
            uint32_t certMonitorData = 0;
            uint32_t commandLine = 0;
            uint32_t krnlVersion = 0;
            uint32_t hardwareInfo = 0;
            uint32_t vdGlobalDevice = 0;
            uint32_t vdGlobalXamDevice = 0;
            uint32_t vdGpuClockInMHz = 0;
            uint32_t vdHsioLock = 0;
        };
        KernelVars g_kvars;
        LoadedModule g_launcherMod;
        LoadedModule g_splashMod;
        LoadedModule g_xamMod;
        LoadedModule g_mainMod;
        LoadedModule g_buildInfoMod;

        constexpr uint32_t kSplashOrdinal1StubVa = 0x82201000u;
        constexpr uint32_t kXamOrdinal625StubVa  = 0x82211000u;
        constexpr uint32_t kXamOrdinal633StubVa  = 0x82211010u;

        void SplashOrdinal1Stub(PPCContext& ctx, uint8_t*)
        {
            LOGI("BF.Splash.xex: ordinal 1 stub invoked (r3=%08X) -- advancing directly to BF.Main.xex", ctx.r3.u32);
            ctx.r3.u64 = 0;
        }

        // xam.xex ordinal 625: XamContentCreateInternal(rootName=r3, pCrossTitleData512=r4,
        // flags=r5, dispositionOut=r6, licenseOut=r7, cacheSize=r8, contentSize=r9, overlapped=r10)
        void XamOrdinal625Stub(PPCContext& ctx, uint8_t*)
        {
            ctx.r3.u64 = kernel::MountContentPackage(
                ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r10.u32);
        }

        // xam.xex ordinal 633: XamContentCreateEnumeratorInternal(xuid=r3, deviceId=r4,
        // contentType=r5, flags=r6, handleOut=r7)
        void XamOrdinal633Stub(PPCContext& ctx, uint8_t*)
        {
            ctx.r3.u64 = kernel::CreateCrossTitleContentEnumerator(
                ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
        }

        void EnsureKernelVars()
        {
            if (g_kvars.initialised) return;
            g_kvars.initialised = true;

            g_kvars.exeModuleHandleVar = kernel::AllocateGuest(16, 16);
            g_kvars.threadObjType      = kernel::AllocateGuest(32, 16);
            g_kvars.eventObjType       = kernel::AllocateGuest(32, 16);
            g_kvars.debugMonitorData   = kernel::AllocateGuest(16, 16);
            g_kvars.certMonitorData    = kernel::AllocateGuest(16, 16);
            g_kvars.commandLine        = kernel::AllocateGuest(512, 16);
            g_kvars.krnlVersion        = kernel::AllocateGuest(16, 16);
            g_kvars.hardwareInfo       = kernel::AllocateGuest(32, 16);
            g_kvars.vdGlobalDevice     = kernel::AllocateGuest(16, 16);
            g_kvars.vdGlobalXamDevice  = kernel::AllocateGuest(16, 16);
            g_kvars.vdGpuClockInMHz    = kernel::AllocateGuest(16, 16);
            g_kvars.vdHsioLock         = kernel::AllocateGuest(64, 16);

            // Command line: Frostbite 2 reads ExLoadedCommandLine via GetCommandLineA
            std::string cmd = "\"Default.xex\" -super layout.toc";
            if (const std::string mpArgs = mp::CommandLineExtra(); !mpArgs.empty())
            {
                cmd += ' ';
                cmd += mpArgs;
            }
            if (const char* extra = std::getenv("BF3_CMDLINE_EXTRA"); extra && *extra)
            {
                cmd += ' ';
                cmd += extra;
            }
            const size_t cmdBytes = std::min<size_t>(cmd.size(), 510);
            std::memcpy(guest::Base() + g_kvars.commandLine, cmd.data(), cmdBytes);
            guest::Base()[g_kvars.commandLine + cmdBytes] = 0;

            // XboxKrnlVersion: { Major=2, Minor=0, Build=20764, Qfe=0x8000 }
            auto* ver = GuestPtr<be16>(g_kvars.krnlVersion);
            ver[0] = 2;
            ver[1] = 0;
            ver[2] = 20764;
            ver[3] = 0x8000;

            // XboxHardwareInfo: { Flags=0x20, NumberOfProcessors=6, PCIBridgeRevisionID=0, ... }
            *GuestPtr<be32>(g_kvars.hardwareInfo + 0) = 0x00000020u;
            *GuestPtr<uint8_t>(g_kvars.hardwareInfo + 4) = 6;   // 6 hardware threads on Xenon!
            *GuestPtr<be16>(g_kvars.hardwareInfo + 12) = 0x4E4Eu;

            // VdGpuClockInMHz: 500 MHz Xenos GPU clock
            *GuestPtr<be32>(g_kvars.vdGpuClockInMHz) = 500u;

            // Initialize VdHSIOCalibrationLock as a valid unlocked RTL_CRITICAL_SECTION (LockCount = -1 + backing Event)
            {
                PPCContext csCtx{};
                csCtx.r3.u32 = g_kvars.vdHsioLock;
                __imp__RtlInitializeCriticalSection(csCtx, guest::Base());
            }
        }

        uint32_t ResolveKernelVariableOrdinal(uint32_t ordinal)
        {
            EnsureKernelVars();
            switch (ordinal)
            {
            case 0x193: return g_kvars.exeModuleHandleVar;              // XexExecutableModuleHandle
            case 0x01B: return g_kvars.threadObjType;                   // ExThreadObjectType
            case 0x00E: return g_kvars.eventObjType;                    // ExEventObjectType
            case 0x059: return g_kvars.debugMonitorData;                // KeDebugMonitorData
            case 0x266: return g_kvars.certMonitorData;                 // KeCertMonitorData
            case 0x0AD: return kernel::TimeStampBundleAddress();        // KeTimeStampBundle
            case 0x1AE: return g_kvars.commandLine;                     // ExLoadedCommandLine
            case 0x158: return g_kvars.krnlVersion;                     // XboxKrnlVersion
            case 0x156: return g_kvars.hardwareInfo;                    // XboxHardwareInfo
            case 0x1BE: return g_kvars.vdGlobalDevice;                  // VdGlobalDevice
            case 0x1BF: return g_kvars.vdGlobalXamDevice;               // VdGlobalXamDevice
            case 0x1C0: return g_kvars.vdGpuClockInMHz;                 // VdGpuClockInMHz
            case 0x1C1: return g_kvars.vdHsioLock;                      // VdHSIOCalibrationLock
            default:
                LOGW("bf3_xex: unknown kernel data import ordinal 0x%X, allocating zero block", ordinal);
                return kernel::AllocateGuest(64, 16);
            }
        }

        // Patches all XEX2 import records (both paired IAT+thunk functions and kVariable slots)
        // in guest memory for a loaded module.
        void PatchModuleImports(const LoadedModule& mod, const uint8_t* xex, size_t xexSize)
        {
            const uint8_t* imp = FindOptHeader(xex, xexSize, 0x000103FFu);
            if (!imp) return;

            const uint32_t strTableSize = ReadBe32(imp + 4);
            const uint32_t numLibs      = ReadBe32(imp + 8);
            const uint8_t* libPtr = imp + 12 + strTableSize;

            size_t patchedFuncs = 0, patchedVars = 0;
            for (uint32_t li = 0; li < numLibs; ++li)
            {
                const uint32_t libSize   = ReadBe32(libPtr + 0);
                const uint16_t numRecs   = ReadBe16(libPtr + 38);
                const uint8_t* recsBytes = libPtr + 40;

                uint32_t i = 0;
                while (i < numRecs)
                {
                    const uint32_t rva0 = ReadBe32(recsBytes + i * 4);
                    const uint32_t raw0 = *GuestPtr<be32>(rva0);
                    const uint32_t ord0 = raw0 & 0xFFFFu;

                    // Check if next record is a type==1 function thunk (or already nop-patched 0x60000000)
                    bool pairedThunk = false;
                    uint32_t thunkVa = 0;
                    if (i + 1 < numRecs)
                    {
                        const uint32_t rva1 = ReadBe32(recsBytes + (i + 1) * 4);
                        const uint32_t raw1 = *GuestPtr<be32>(rva1);
                        if (((raw1 >> 24) & 0xFFu) == 1u || raw1 == 0x60000000u)
                        {
                            pairedThunk = true;
                            thunkVa = rva1;
                        }
                    }

                    if (pairedThunk)
                    {
                        // Write { nop, nop, nop, blr } into thunk and point IAT slot at thunkVa!
                        auto* thunk = GuestPtr<be32>(thunkVa);
                        thunk[0] = 0x60000000u;
                        thunk[1] = 0x60000000u;
                        thunk[2] = 0x60000000u;
                        thunk[3] = 0x4E800020u;
                        *GuestPtr<be32>(rva0) = thunkVa;
                        patchedFuncs++;
                        i += 2;
                    }
                    else if (((raw0 >> 24) & 0xFFu) == 1u || raw0 == 0x60000000u)
                    {
                        auto* thunk = GuestPtr<be32>(rva0);
                        thunk[0] = 0x60000000u;
                        thunk[1] = 0x60000000u;
                        thunk[2] = 0x60000000u;
                        thunk[3] = 0x4E800020u;
                        patchedFuncs++;
                        i += 1;
                    }
                    else
                    {
                        // kVariable import record
                        const uint32_t targetVa = ResolveKernelVariableOrdinal(ord0);
                        *GuestPtr<be32>(rva0) = targetVa;
                        patchedVars++;
                        i += 1;
                    }
                }
                libPtr += libSize;
            }
            LOGI("bf3_xex: %s imports resolved (%zu function IAT+thunks, %zu kernel variables)",
                 mod.name.c_str(), patchedFuncs, patchedVars);
        }

        uint32_t CreateLdrEntry(const LoadedModule& mod)
        {
            constexpr uint32_t kLdrSize = 0x100;
            const uint32_t ldr = kernel::AllocateGuest(kLdrSize, 16);
            if (!ldr) return 0;
            std::memset(guest::Base() + ldr, 0, kLdrSize);

            // Populate Xbox 360 LDR_DATA_TABLE_ENTRY fields:
            // +0x18: ImageBase, +0x1C: EntryPoint, +0x20: SizeOfImage,
            // +0x50: LoadedImageBase, +0x58: XexHeaderBase
            *GuestPtr<be32>(ldr + 0x00) = ldr;
            *GuestPtr<be32>(ldr + 0x04) = ldr;
            *GuestPtr<be32>(ldr + 0x18) = mod.imageBase;
            *GuestPtr<be32>(ldr + 0x1C) = mod.entryPoint;
            *GuestPtr<be32>(ldr + 0x20) = mod.imageSize;
            *GuestPtr<be32>(ldr + 0x4C) = 1;   // LoadCount
            *GuestPtr<be32>(ldr + 0x50) = mod.imageBase;
            *GuestPtr<be32>(ldr + 0x58) = mod.xexHeaderVa;

            // Store wide DLL name at ldr + 0x80 and point FullDllName (+0x24) / BaseDllName (+0x2C) to it
            const uint32_t nameVa = ldr + 0x80;
            const size_t n = std::min<size_t>(mod.name.size(), 30);
            for (size_t i = 0; i < n; ++i)
                *GuestPtr<be16>(nameVa + uint32_t(i * 2)) = uint16_t(uint8_t(mod.name[i]));
            *GuestPtr<be16>(ldr + 0x24) = uint16_t(n * 2);
            *GuestPtr<be16>(ldr + 0x26) = uint16_t((n + 1) * 2);
            *GuestPtr<be32>(ldr + 0x28) = nameVa;
            *GuestPtr<be16>(ldr + 0x2C) = uint16_t(n * 2);
            *GuestPtr<be16>(ldr + 0x2E) = uint16_t((n + 1) * 2);
            *GuestPtr<be32>(ldr + 0x30) = nameVa;
            return ldr;
        }

        bool LoadSingleXex(const std::filesystem::path& xexPath,
                           const char* modName,
                           uint32_t expectedBase,
                           uint32_t maxSize,
                           LoadedModule& outMod)
        {
            std::vector<uint8_t> xexBytes;
            if (!ReadFileBytes(xexPath, xexBytes))
            {
                LOGE("bf3_xex: could not read %s", xexPath.string().c_str());
                return false;
            }
            std::vector<uint8_t> flat;
            uint32_t base = 0, entry = 0, hdrSize = 0;
            if (!DecryptAndDecompressXex(xexBytes, flat, base, entry, hdrSize))
            {
                LOGE("bf3_xex: failed to decrypt/decompress %s", xexPath.string().c_str());
                return false;
            }
            if (base != expectedBase)
            {
                LOGW("bf3_xex: %s base %08X != expected %08X", modName, base, expectedBase);
            }
            const size_t copySz = std::min<size_t>(flat.size(), maxSize);
            std::memcpy(guest::Base() + expectedBase, flat.data(), copySz);

            outMod.name = modName;
            outMod.imageBase = expectedBase;
            outMod.imageSize = uint32_t(copySz);
            outMod.entryPoint = entry;
            outMod.xexHeaderSize = hdrSize;
            outMod.xexHeaderVa = kernel::AllocateGuest((hdrSize + 0xFFu) & ~0xFFu, 0x100);
            if (outMod.xexHeaderVa)
                std::memcpy(guest::Base() + outMod.xexHeaderVa, xexBytes.data(), hdrSize);
            outMod.ldrEntryVa = CreateLdrEntry(outMod);

            PatchModuleImports(outMod, xexBytes.data(), xexBytes.size());
            LOGI("bf3_xex: loaded %s (%zu KB) at %08X, entry %08X, xexHdr %08X, ldr %08X",
                 modName, copySz / 1024, expectedBase, entry, outMod.xexHeaderVa, outMod.ldrEntryVa);
            return true;
        }

        std::string LowerBaseName(std::string s)
        {
            if (const auto pos = s.find_last_of("\\/:"); pos != std::string::npos)
                s.erase(0, pos + 1);
            for (char& c : s) c = char(std::tolower(uint8_t(c)));
            return s;
        }
    }

    bool LoadModules(const std::filesystem::path& gameRoot,
                     const std::filesystem::path& overrideMainXex,
                     const std::filesystem::path& overrideBuildInfoXex)
    {
        EnsureKernelVars();

        std::filesystem::path launcherPath = gameRoot / "Default.xex";
        if (!std::filesystem::exists(launcherPath))
            launcherPath = gameRoot / "default.xex";

        std::filesystem::path mainPath = overrideMainXex.empty()
            ? (gameRoot / "BF.Main.xex") : overrideMainXex;
        std::filesystem::path biPath = overrideBuildInfoXex.empty()
            ? (gameRoot / "Engine.BuildInfo.xex") : overrideBuildInfoXex;

        if (std::filesystem::exists(launcherPath))
        {
            if (LoadSingleXex(launcherPath, "Default.xex", BF3_LAUNCHER_BASE, BF3_LAUNCHER_SIZE, g_launcherMod))
                g_launcherMod.dllAttached = true;
            else
                LOGW("bf3_xex: Default.xex failed to load; falling back to direct BF.Main boot");
        }

        // Synthetic BF.Splash.xex module so Default.xex advances cleanly to BF.Main.xex
        g_splashMod.name = "BF.Splash.xex";
        g_splashMod.imageBase = 0x82200000u;
        g_splashMod.imageSize = 0x00010000u;
        g_splashMod.entryPoint = 0;
        g_splashMod.dllAttached = true;
        g_splashMod.ldrEntryVa = CreateLdrEntry(g_splashMod);
        RegisterDynamicFunc(kSplashOrdinal1StubVa, SplashOrdinal1Stub);

        // Synthetic xam.xex module for XDK Cross-Title XContent dynamic exports (ordinals 625, 633)
        g_xamMod.name = "xam.xex";
        g_xamMod.imageBase = 0x82210000u;
        g_xamMod.imageSize = 0x00010000u;
        g_xamMod.entryPoint = 0;
        g_xamMod.dllAttached = true;
        g_xamMod.ldrEntryVa = CreateLdrEntry(g_xamMod);
        RegisterDynamicFunc(kXamOrdinal625StubVa, XamOrdinal625Stub);
        RegisterDynamicFunc(kXamOrdinal633StubVa, XamOrdinal633Stub);

        if (!LoadSingleXex(mainPath, "BF.Main.xex", BF3_MAIN_IMAGE_BASE, BF3_MAIN_IMAGE_SIZE, g_mainMod))
            return false;

        // Publish Default.xex's LDR_DATA_TABLE_ENTRY into *XexExecutableModuleHandle (or BF.Main's if absent)
        *GuestPtr<be32>(g_kvars.exeModuleHandleVar) =
            g_launcherMod.ldrEntryVa ? g_launcherMod.ldrEntryVa : g_mainMod.ldrEntryVa;

        if (std::filesystem::exists(biPath))
        {
            if (!LoadSingleXex(biPath, "Engine.BuildInfo.xex", BF3_BUILDINFO_BASE, BF3_BUILDINFO_SIZE, g_buildInfoMod))
                LOGW("bf3_xex: Engine.BuildInfo.xex failed to load; continuing without it");
        }
        else
        {
            LOGW("bf3_xex: %s not found; Engine.BuildInfo will not be available", biPath.string().c_str());
        }
        return true;
    }

    const LoadedModule* LauncherModule() { return g_launcherMod.imageBase ? &g_launcherMod : nullptr; }
    const LoadedModule* MainModule() { return g_mainMod.imageBase ? &g_mainMod : nullptr; }
    const LoadedModule* BuildInfoModule() { return g_buildInfoMod.imageBase ? &g_buildInfoMod : nullptr; }

    LoadedModule* FindModule(const std::string& guestNameOrPath)
    {
        const std::string b = LowerBaseName(guestNameOrPath);
        if (b.empty() || b == "default.xex")
            return g_launcherMod.imageBase ? &g_launcherMod : (g_mainMod.imageBase ? &g_mainMod : nullptr);
        if (b == "bf.splash.xex" || b == "bf.splash.dll" || b == "bf.splash")
            return g_splashMod.ldrEntryVa ? &g_splashMod : nullptr;
        if (b == "xam.xex" || b == "xam.dll" || b == "xam")
            return g_xamMod.ldrEntryVa ? &g_xamMod : nullptr;
        if (b == "bf.main.xex" || b == "bf.main.dll" || b == "bf.main")
            return g_mainMod.imageBase ? &g_mainMod : nullptr;
        if (b == "engine.buildinfo.xex" || b == "engine.buildinfo.dll" || b == "engine.buildinfo")
            return g_buildInfoMod.imageBase ? &g_buildInfoMod : nullptr;
        return nullptr;
    }

    LoadedModule* FindModuleByHandle(uint32_t handleOrBase)
    {
        if (!handleOrBase)
            return g_launcherMod.imageBase ? &g_launcherMod : (g_mainMod.imageBase ? &g_mainMod : nullptr);
        if (g_launcherMod.imageBase &&
            (handleOrBase == g_launcherMod.ldrEntryVa || handleOrBase == g_launcherMod.imageBase))
            return &g_launcherMod;
        if (g_splashMod.ldrEntryVa &&
            (handleOrBase == g_splashMod.ldrEntryVa || handleOrBase == g_splashMod.imageBase))
            return &g_splashMod;
        if (g_xamMod.ldrEntryVa &&
            (handleOrBase == g_xamMod.ldrEntryVa || handleOrBase == g_xamMod.imageBase))
            return &g_xamMod;
        if (handleOrBase == g_mainMod.ldrEntryVa || handleOrBase == g_mainMod.imageBase)
            return &g_mainMod;
        if (g_buildInfoMod.imageBase &&
            (handleOrBase == g_buildInfoMod.ldrEntryVa || handleOrBase == g_buildInfoMod.imageBase))
            return &g_buildInfoMod;
        return nullptr;
    }

    void EnsureModuleAttached(LoadedModule& mod, const PPCContext& caller)
    {
        if (mod.dllAttached || !mod.entryPoint) return;
        mod.dllAttached = true;
        LOGI("bf3_xex: running DllMain(DLL_PROCESS_ATTACH) for %s at %08X", mod.name.c_str(), mod.entryPoint);
        kernel::CallGuest(caller, mod.entryPoint, mod.imageBase, 1 /* DLL_PROCESS_ATTACH */, 0);
    }

    uint32_t RtlImageXexHeaderFieldImpl(uint32_t xexHeaderBase, uint32_t fieldKey)
    {
        if (!xexHeaderBase) return 0;
        const uint8_t* hdr = guest::Base() + xexHeaderBase;
        if (std::memcmp(hdr, "XEX2", 4) != 0) return 0;
        const uint32_t count = ReadBe32(hdr + 0x14);
        if (count > 256) return 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t entryOff = 0x18 + i * 8;
            const uint32_t k = ReadBe32(hdr + entryOff);
            const uint32_t v = ReadBe32(hdr + entryOff + 4);
            if (k == fieldKey)
            {
                const uint32_t sizeClass = k & 0xFFu;
                if (sizeClass == 0) return v;
                if (sizeClass == 1) return v;
                return xexHeaderBase + v;
            }
        }
        return 0;
    }

    uint32_t ResolveExportOrdinal(const LoadedModule& mod, uint32_t ordinal)
    {
        if (&mod == &g_splashMod)
            return ordinal == 1 ? kSplashOrdinal1StubVa : 0;
        if (&mod == &g_xamMod)
        {
            if (ordinal == 625) return kXamOrdinal625StubVa;
            if (ordinal == 633) return kXamOrdinal633StubVa;
            return 0;
        }
        if (!mod.xexHeaderVa || !mod.imageBase) return 0;
        const uint8_t* hdr = guest::Base() + mod.xexHeaderVa;
        const uint32_t secOff = ReadBe32(hdr + 0x10);
        if (secOff + 0x168 > mod.xexHeaderSize) return 0;
        const uint32_t expTableVa = ReadBe32(hdr + secOff + 0x160);
        if (expTableVa >= mod.imageBase && expTableVa + 0x30 <= mod.imageBase + mod.imageSize)
        {
            const uint8_t* et = guest::Base() + expTableVa;
            const uint32_t imgBaseShift = ReadBe32(et + 0x20);
            const uint32_t count        = ReadBe32(et + 0x24);
            const uint32_t baseOrd      = ReadBe32(et + 0x28);
            if (ordinal >= baseOrd && ordinal - baseOrd < count)
            {
                const uint32_t idx = ordinal - baseOrd;
                const uint32_t off = ReadBe32(et + 0x2C + idx * 4);
                return off ? (off + (imgBaseShift << 16)) : 0;
            }
        }
        return 0;
    }
}
