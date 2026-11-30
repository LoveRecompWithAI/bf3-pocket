#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Xenos shader microcode -> SPIR-V.
//
// The title compiles nothing at runtime: it hands the GPU microcode its offline
// compiler produced. A Vulkan backend has to translate that while the title
// runs, so this lives in the runtime rather than in a tool.
//
// What comes out has a fixed interface, which is what lets one pipeline layout
// serve every shader: a vertex shader writes gl_Position and its interpolators
// to locations 0..15; a pixel shader reads those and writes colours to 0..3.
namespace shader
{
    enum class Type { Vertex, Pixel };

    enum class VertexDwordKind : uint8_t
    {
        Unknown = 0,
        Float32 = 1,
        Float16x2 = 2,
        Int16x2 = 3,
        Uint16x2 = 4,
        Int8x4 = 5,
        Uint8x4 = 6,
        Packed2101010S = 7,
        Packed2101010U = 8,
        Int32 = 9,
        Uint32 = 10,
    };

    struct Translation
    {
        bool ok = false;
        std::string error;                  // why not, when not
        std::vector<uint32_t> spirv;

        // What the pipeline has to bind for this shader to run.
        uint32_t interpolatorMask = 0;      // interpolators read or written
        uint32_t textureMask = 0;           // texture fetch constants sampled
        // What each sampled slot is declared as: 0 a 2D image, 1 a cube map,
        // 2 a 3D image. A view of another kind is invalid there.
        uint8_t textureKinds[32]{};
        uint32_t vertexFetchMask = 0;       // fetch constant groups read
        // A group of six dwords is either one texture constant or three vertex
        // ones, so the group mask alone names slots the program never reads --
        // whose bits read as a vertex fetch of some enormous buffer. Exact slot:
        // bit `group` of `vertexFetchSubs[sub]`.
        uint32_t vertexFetchSubs[3]{};
        // Subset of vertexFetchSubs whose full vfetch uses a computed register
        // (e.g. r0.x % 4 corner quad or r0.x / 4 particle instance) rather than
        // unmodified hardware vertex_index in r0.x.
        uint32_t vertexFetchComputedSubs[3]{};
        // A draw reads `index * stride + tail` dwords of what a fetch constant
        // points at, which is far less than the extent the constant declares.
        uint32_t vertexFetchStride[96]{}, vertexFetchTail[96]{};
        // Per-slot, per-dword vertex format encoding for exact DI_PT_RECTLIST
        // fourth-corner synthesis (covering float32, float16x2, int16x2, etc.).
        uint8_t vertexDwordKind[96][16]{};
        // The float constants the program actually reads: one past the highest
        // index, or nothing if it reads none. A shader that reads four of them
        // was still being handed a copy of all 256 -- 4 KB a draw, twelve
        // megabytes a frame on the training level. `addressed` means it indexes
        // them through a0 or aL, where the index is a run-time value and the
        // whole window has to go across.
        uint32_t constantsRead = 0;
        bool addressedConstants = false;
        uint32_t colourMask = 0;            // colour targets a pixel shader writes
        bool writesDepth = false;
        bool writesMemory = false;          // uses the memory export path
        uint32_t instructionCount = 0;
        // Exports the hardware has no output for, dropped rather than failed.
        uint32_t droppedExports = 0;
        // Writes to guest memory, dropped for want of anywhere to put them.
        uint32_t droppedMemoryExports = 0;
    };

    // `words` is the program in host byte order, `count` its length in dwords.
    // `scale` is how many times wider and taller than the title's the render
    // targets are; past 1 the shader takes bindings::kScaledPushOffset.
    // `alphaTest` emits the fixed-function RB_COLORCONTROL alpha-test OpKill block
    // only on draws that actually enable alpha testing, preserving hardware Early-Z / HSR
    // on all opaque draws.
    Translation Translate(Type type, const uint32_t* words, size_t count, uint32_t scale = 1,
                          bool alphaTest = false);

    std::string Describe(const Translation& result);
}
