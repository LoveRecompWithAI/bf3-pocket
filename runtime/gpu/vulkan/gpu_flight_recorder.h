// C++20, runtime/gpu/vulkan/gpu_flight_recorder.h, iOS ARM64 Vulkan + MoltenVK + Metal Flight Recorder
#pragma once

#include <cstdint>
#include <cstddef>

namespace bf3::ftrace
{
    void Init(const char* traceFilePath = nullptr);
    bool IsEnabled();
    void SetEnabled(bool enabled);
    void FlushAndReport(const char* reason);

    void AttachDevice(void* vkInstance, void* vkPhysicalDevice, void* vkDevice, void* vkQueue);
    void NoteValidationOrMvkMessage(int severity, const char* msg);

    void NotePresenterFrame(uint64_t serial, uint64_t fenceWaitUs, uint64_t acquireUs,
                            uint64_t submitUs, uint64_t presentUs,
                            int acquireRes, int presentRes, uint32_t queueDepth);

    void NotePm4PacketAfterSwap();
    void NoteMemExportVs(uint64_t vsHash, uint32_t count, uint64_t tookUs,
                         uint32_t dirtyPhysLo, uint32_t dirtyPhysHi);
    void NoteMemExportPs(uint64_t vsHash, uint64_t psHash, int32_t w, int32_t h,
                         uint32_t pixels, uint64_t tookUs,
                         uint32_t slot0Addr, uint32_t slot0Fmt, uint32_t slot0W, uint32_t slot0H,
                         int mode);
    void NoteWaitRegMemStall(bool isMem, uint32_t addr, uint32_t ref, uint32_t mask,
                             uint32_t curVal, uint64_t waitedUs, bool timedOut);

    void NotePassBegin(uint32_t colourTile, uint32_t depthTile, uint32_t w, uint32_t h,
                       uint32_t vkColorFmt, uint32_t samples, uint32_t mrtCount,
                       bool clearColor, bool clearDepth);
    void NotePassEnd(const char* reason);
    void NoteSegmentClosed(const char* reason, uint32_t physAddr, uint32_t bytes);

    void NoteDraw(uint64_t vsHash, uint64_t psHash, uint32_t colourTile, uint32_t colourFmt,
                  uint32_t depthTile, uint32_t prim, uint32_t indices,
                  uint32_t blend0, uint32_t depthCtrl, uint32_t colourMask, uint32_t arenaBytes);
    void NoteDrawSkipped(const char* reason, uint64_t vsHash, uint64_t psHash,
                         uint32_t colourTile, uint32_t colourFmt, uint32_t indices, uint32_t blend0);

    void NotePipelineCompile(uint64_t vsHash, uint64_t psHash, uint32_t colourFmt0,
                             uint32_t blend0, uint32_t samples,
                             bool async, bool rejected, uint64_t tookUs);
    void NoteFenceWait(const char* what, uint32_t slotIdx, uint64_t serial, uint64_t waitedUs);

    void NoteResolve(uint32_t destAddr, uint32_t srcTile, uint32_t w, uint32_t h,
                     uint32_t vkFmt, bool isDepth, bool clearAfter,
                     bool stagedReadback, bool overlapsSkipped, uint64_t tookUs);
    void NoteLightTileReadback(uint32_t baseAddr, uint32_t w, uint32_t h,
                               uint64_t curResolveSerial, uint64_t servedSerial,
                               bool seededZero, const uint8_t* pixels);

    void NoteTexUpload(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt,
                       uint32_t bytes, uint64_t readUs, uint64_t stageUs);
    void NoteTexRestage(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt,
                        uint32_t bytes, bool rotated, uint64_t framesSinceBound,
                        bool sameSegment, bool lateAtCompletion);
    void NoteTexBudgetSkip(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt,
                           uint32_t bytes, uint64_t frameSignNs);
    void NoteTexEmptyEvent(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt, bool refilled);
    void NoteTexInvalidation(uint32_t physAddr, uint32_t bytes, bool fromMemExport, uint32_t hitImages);
    void NoteDescriptorEvent(bool allocatedNewSet, bool allocatedNewPool, uint32_t retiredCount);

    void NoteInitfsConfig(int sh, int pp, int pt, int vd, int tx, const char* outCachePath);
    void NoteTexFail(const char* stage, uint32_t addr, uint32_t mipAddr, uint32_t w, uint32_t h,
                     uint32_t fmt, const uint32_t fetchWords[6], const char* reason);
    void NoteResolveMiss(uint32_t slot, uint32_t addr, uint32_t fetchW, uint32_t fetchH,
                         uint32_t fetchFmt, uint32_t resW, uint32_t resH,
                         uint32_t resBpp, bool resDepth);
    void NoteTerrainVtCompress(bool deferred, bool blockedBlack,
                               uint32_t slot0Addr, uint32_t rw, uint32_t rh,
                               uint32_t slot1Addr, uint32_t slot1Fmt,
                               uint32_t dstPhysLo, uint32_t dstPhysHi,
                               uint32_t minRgba, uint32_t maxRgba,
                               uint32_t nzPct, uint64_t tookUs);
    void NoteTerrainAtlasPatch(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt,
                               uint32_t dirtyTiles, uint32_t zeroNeutralTiles,
                               uint32_t patchBytes, bool atEndSegment);
    void NoteWorldPassBindings(const char* passKind, uint64_t vsHash, uint64_t psHash,
                               uint32_t colourTile, uint32_t mrtCount,
                               uint32_t texMask, uint32_t scaledMask,
                               const char* slotSummary);

    void NoteFileOpen(const char* guestPath, uint64_t tookUs, bool hitMapped);
    void NoteFileRead(const char* filename, int64_t offset, uint32_t bytes, uint64_t tookUs, bool fromMmap);
    void NoteGuestMemoryOp(const char* op, uint32_t addr, uint32_t bytes, uint64_t tookUs);

    void EndFrame(uint64_t frameNum, bool worldDrawn, double wallMs,
                  double gpuTotalMs, double gpuOffMs, double gpuWorldMs, double gpuPostMs,
                  uint32_t arenaUsedBytes, uint32_t arenaOverflows);
    void SampleHitchThreadsAndStack(char* outBuf, size_t outCap);
}

extern "C" void bf3_init_trace_log(const char* traceFilePath);
extern "C" void bf3_flush_full_diagnostics(const char* reason);
extern "C" void bf3_set_live_trace_sink(void (*cb)(const char* line, unsigned long len));
