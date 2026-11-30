#include "display_table.h"

#include "pipeline.h"
#include "spirv.h"
#include "../gpu.h"
#include "../../log.h"

#ifndef MW2_HAVE_VULKAN
bool vk::display::Initialise() { return false; }
void vk::display::Shutdown() {}
bool vk::display::Ready() { return false; }
void vk::display::Apply(void*, uint32_t, uint32_t, int) {}
void vk::display::Report() {}
#else

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>
#include <vulkan/vulkan.h>
#include "recorder.h"
#include "util.h"

extern "C" int bf3_get_gfx_aa();

namespace
{
    using spirv::Op;
    using spirv::Id;
    using spirv::StorageClass;
    using spirv::Decoration;

    constexpr uint32_t kImageFormatRgba8 = 4;
    constexpr uint32_t kExecutionModelGLCompute = 5;
    constexpr uint32_t kExecutionModeLocalSize = 17;
    constexpr uint32_t kGroup = 8;

    struct State
    {
        VkDevice device = VK_NULL_HANDLE;
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;

        // Post-process Anti-Aliasing (1 = FXAA, 2 = SMAA, 3 = TAA)
        VkDescriptorSetLayout aaSetLayout = VK_NULL_HANDLE;
        VkPipelineLayout aaLayout = VK_NULL_HANDLE;
        VkPipeline aaPipelines[3]{}; // [0]=FXAA, [1]=SMAA, [2]=TAA
        VkImage aaScratch = VK_NULL_HANDLE;
        VkDeviceMemory aaScratchMemory = VK_NULL_HANDLE;
        VkImageView aaScratchView = VK_NULL_HANDLE;
        VkImage aaHistory = VK_NULL_HANDLE;
        VkDeviceMemory aaHistoryMemory = VK_NULL_HANDLE;
        VkImageView aaHistoryView = VK_NULL_HANDLE;
        uint32_t aaWidth = 0, aaHeight = 0;
        bool aaHistoryReady = false;
        int lastAaMode = 0;
        std::vector<VkDescriptorSet> aaSets;

        // The table as a 256x1 image, so the shader reads it with one texel
        // fetch and no sampler.
        VkImage table = VK_NULL_HANDLE;
        VkDeviceMemory tableMemory = VK_NULL_HANDLE;
        VkImageView tableView = VK_NULL_HANDLE;
        // Filled from the command buffer (vkCmdUpdateBuffer), so a frame still
        // in flight never has its copy's source rewritten under it.
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;

        // One set per presented image, so a set is not rewritten while the
        // frame that uses it is still in flight.
        std::vector<VkDescriptorSet> sets;
        std::vector<VkImageView> views;
        std::vector<VkImage> forImage;
        uint32_t next = 0;

        uint32_t held[256]{};       // what the table image currently holds
        bool haveTable = false;
        bool isIdentity = false;
        uint64_t applied = 0, uploads = 0;
        bool failed = false;
    };
    State g;

    // c = imageLoad(frame, id.xy); each channel indexes the table; store back.
    std::vector<uint32_t> BuildShader()
    {
        spirv::Module m;
        m.RequireCapability(1);   // Shader

        Id voidType = m.Void();
        Id f32 = m.Float();
        Id f4 = m.Float4();
        Id u32 = m.Int(false);
        Id i32 = m.Int();
        Id i2 = m.Vector(i32, 2);
        Id u3 = m.Vector(u32, 3);

        Id imageType = m.StorageImage(f32, 1, kImageFormatRgba8);   // Dim 1 = 2D
        Id imagePointer = m.Pointer(StorageClass::UniformConstant, imageType);

        Id frame = m.Allocate();
        Id table = m.Allocate();
        for (auto [variable, binding] : { std::pair<Id, uint32_t>{ frame, 0 },
                                          std::pair<Id, uint32_t>{ table, 1 } })
        {
            spirv::Module::Emit(m.Declarations(), Op::Variable,
                                { imagePointer, variable, uint32_t(StorageClass::UniformConstant) });
            spirv::Module::Emit(m.Decorations(), Op::Decorate,
                                { variable, uint32_t(Decoration::DescriptorSet), 0 });
            spirv::Module::Emit(m.Decorations(), Op::Decorate,
                                { variable, uint32_t(Decoration::Binding), binding });
        }

        Id globalId = m.Allocate();
        Id globalPointer = m.Pointer(StorageClass::Input, u3);
        spirv::Module::Emit(m.Declarations(), Op::Variable,
                            { globalPointer, globalId, uint32_t(StorageClass::Input) });
        spirv::Module::Emit(m.Decorations(), Op::Decorate,
                            { globalId, uint32_t(Decoration::BuiltIn),
                              uint32_t(spirv::BuiltIn::GlobalInvocationId) });

        Id functionType = m.Allocate();
        spirv::Module::Emit(m.Declarations(), Op::TypeFunction, { functionType, voidType });
        Id entry = m.Allocate();

        m.EntryPoint(kExecutionModelGLCompute, entry, "main", { globalId, frame, table });
        spirv::Module::Emit(m.ExecutionModes(), Op::ExecutionMode,
                            { entry, kExecutionModeLocalSize, kGroup, kGroup, 1 });

        auto& code = m.Code();
        spirv::Module::Emit(code, Op::Function,
                            { voidType, entry, 0 /* None */, functionType });
        spirv::Module::Emit(code, Op::Label, { m.Allocate() });

        auto emit = [&](Op op, Id type, std::initializer_list<uint32_t> operands) {
            Id result = m.Allocate();
            std::vector<uint32_t> words{ type, result };
            for (uint32_t o : operands) words.push_back(o);
            code.push_back(spirv::Head(op, uint32_t(words.size() + 1)));
            code.insert(code.end(), words.begin(), words.end());
            return result;
        };

        Id id3 = emit(Op::Load, u3, { globalId });
        Id x = emit(Op::CompositeExtract, u32, { id3, 0 });
        Id y = emit(Op::CompositeExtract, u32, { id3, 1 });
        Id at = emit(Op::CompositeConstruct, i2,
                     { emit(Op::Bitcast, i32, { x }), emit(Op::Bitcast, i32, { y }) });

        Id frameImage = emit(Op::Load, imageType, { frame });
        Id tableImage = emit(Op::Load, imageType, { table });
        Id colour = emit(Op::ImageRead, f4, { frameImage, at });

        // Round rather than truncate: the value came from an eight-bit image, so
        // it lands exactly on an entry and floating point should not decide which.
        Id scale = m.ConstantF(255.0f);
        Id half = m.ConstantF(0.5f);
        Id zero = m.ConstantS(0);
        Id components[4]{};
        for (uint32_t c = 0; c < 3; c++)
        {
            Id value = emit(Op::CompositeExtract, f32, { colour, c });
            Id index = emit(Op::ConvertFToS, i32,
                            { emit(Op::FAdd, f32,
                                   { emit(Op::FMul, f32, { value, scale }), half }) });
            Id texel = emit(Op::ImageRead, f4, { tableImage,
                            emit(Op::CompositeConstruct, i2, { index, zero }) });
            components[c] = emit(Op::CompositeExtract, f32, { texel, c });
        }
        components[3] = emit(Op::CompositeExtract, f32, { colour, 3 });

        Id out = emit(Op::CompositeConstruct, f4,
                      { components[0], components[1], components[2], components[3] });
        spirv::Module::Emit(code, Op::ImageWrite, { frameImage, at, out });
        spirv::Module::Emit(code, Op::Return, {});
        spirv::Module::Emit(code, Op::FunctionEnd, {});
        return m.Finish();
    }

    // mode: 1 = FXAA, 2 = SMAA (Morphological 7-tap span), 3 = TAA (Spatial + 3x3 Neighborhood-Clamped Temporal)
    std::vector<uint32_t> BuildAaShader(int mode, uint32_t width, uint32_t height)
    {
        spirv::Module m;
        m.RequireCapability(1);

        Id voidType = m.Void();
        Id boolType = m.Bool();
        Id b4 = m.Vector(boolType, 4);
        Id f32 = m.Float();
        Id f4 = m.Float4();
        Id u32 = m.Int(false);
        Id i32 = m.Int();
        Id i2 = m.Vector(i32, 2);
        Id u3 = m.Vector(u32, 3);

        Id imageType = m.StorageImage(f32, 1, kImageFormatRgba8);
        Id imagePointer = m.Pointer(StorageClass::UniformConstant, imageType);

        Id dstVar = m.Allocate();
        Id srcVar = m.Allocate();
        Id histVar = m.Allocate();
        for (auto [variable, binding] : { std::pair<Id, uint32_t>{ dstVar, 0 },
                                          std::pair<Id, uint32_t>{ srcVar, 1 },
                                          std::pair<Id, uint32_t>{ histVar, 2 } })
        {
            spirv::Module::Emit(m.Declarations(), Op::Variable,
                                { imagePointer, variable, uint32_t(StorageClass::UniformConstant) });
            spirv::Module::Emit(m.Decorations(), Op::Decorate,
                                { variable, uint32_t(Decoration::DescriptorSet), 0 });
            spirv::Module::Emit(m.Decorations(), Op::Decorate,
                                { variable, uint32_t(Decoration::Binding), binding });
        }

        Id globalId = m.Allocate();
        Id globalPointer = m.Pointer(StorageClass::Input, u3);
        spirv::Module::Emit(m.Declarations(), Op::Variable,
                            { globalPointer, globalId, uint32_t(StorageClass::Input) });
        spirv::Module::Emit(m.Decorations(), Op::Decorate,
                            { globalId, uint32_t(Decoration::BuiltIn),
                              uint32_t(spirv::BuiltIn::GlobalInvocationId) });

        Id functionType = m.Allocate();
        spirv::Module::Emit(m.Declarations(), Op::TypeFunction, { functionType, voidType });
        Id entry = m.Allocate();

        m.EntryPoint(kExecutionModelGLCompute, entry, "main", { globalId, dstVar, srcVar, histVar });
        spirv::Module::Emit(m.ExecutionModes(), Op::ExecutionMode,
                            { entry, kExecutionModeLocalSize, kGroup, kGroup, 1 });

        auto& code = m.Code();
        spirv::Module::Emit(code, Op::Function, { voidType, entry, 0, functionType });
        spirv::Module::Emit(code, Op::Label, { m.Allocate() });

        auto emit = [&](Op op, Id type, std::initializer_list<uint32_t> operands) {
            Id result = m.Allocate();
            std::vector<uint32_t> words{ type, result };
            for (uint32_t o : operands) words.push_back(o);
            code.push_back(spirv::Head(op, uint32_t(words.size() + 1)));
            code.insert(code.end(), words.begin(), words.end());
            return result;
        };
        const Id glsl = m.GlslSet();
        auto fmin = [&](Id t, Id a, Id b) { return emit(Op::ExtInst, t, { glsl, uint32_t(spirv::Glsl::FMin), a, b }); };
        auto fmax = [&](Id t, Id a, Id b) { return emit(Op::ExtInst, t, { glsl, uint32_t(spirv::Glsl::FMax), a, b }); };
        auto fclamp = [&](Id t, Id x, Id lo, Id hi) { return emit(Op::ExtInst, t, { glsl, uint32_t(spirv::Glsl::FClamp), x, lo, hi }); };
        auto fabs_ = [&](Id t, Id x) { return emit(Op::ExtInst, t, { glsl, uint32_t(spirv::Glsl::FAbs), x }); };
        auto sclamp = [&](Id x, Id lo, Id hi) { return emit(Op::ExtInst, i32, { glsl, uint32_t(spirv::Glsl::SClamp), x, lo, hi }); };

        const Id cZeroI = m.ConstantS(0);
        const Id cMaxX  = m.ConstantS(int32_t(width > 0 ? width - 1 : 1279));
        const Id cMaxY  = m.ConstantS(int32_t(height > 0 ? height - 1 : 719));
        const Id cOneI  = m.ConstantS(1);
        const Id cTwoI  = m.ConstantS(2);
        const Id cThreeI = m.ConstantS(3);

        Id id3 = emit(Op::Load, u3, { globalId });
        Id ixRaw = emit(Op::Bitcast, i32, { emit(Op::CompositeExtract, u32, { id3, 0 }) });
        Id iyRaw = emit(Op::Bitcast, i32, { emit(Op::CompositeExtract, u32, { id3, 1 }) });
        Id ix = sclamp(ixRaw, cZeroI, cMaxX);
        Id iy = sclamp(iyRaw, cZeroI, cMaxY);
        Id at = emit(Op::CompositeConstruct, i2, { ix, iy });

        Id dstImg  = emit(Op::Load, imageType, { dstVar });
        Id srcImg  = emit(Op::Load, imageType, { srcVar });
        Id histImg = emit(Op::Load, imageType, { histVar });

        auto readAt = [&](Id xCoord, Id yCoord) {
            Id p = emit(Op::CompositeConstruct, i2, { sclamp(xCoord, cZeroI, cMaxX), sclamp(yCoord, cZeroI, cMaxY) });
            return emit(Op::ImageRead, f4, { srcImg, p });
        };

        const Id cLumaR = m.ConstantF(0.299f);
        const Id cLumaG = m.ConstantF(0.587f);
        const Id cLumaB = m.ConstantF(0.114f);
        auto lumaOf = [&](Id rgba) {
            Id r = emit(Op::CompositeExtract, f32, { rgba, 0 });
            Id gC = emit(Op::CompositeExtract, f32, { rgba, 1 });
            Id b = emit(Op::CompositeExtract, f32, { rgba, 2 });
            Id rg = emit(Op::FAdd, f32, { emit(Op::FMul, f32, { r, cLumaR }), emit(Op::FMul, f32, { gC, cLumaG }) });
            return emit(Op::FAdd, f32, { rg, emit(Op::FMul, f32, { b, cLumaB }) });
        };

        Id xm1 = emit(Op::ISub, i32, { ix, cOneI });
        Id xp1 = emit(Op::IAdd, i32, { ix, cOneI });
        Id ym1 = emit(Op::ISub, i32, { iy, cOneI });
        Id yp1 = emit(Op::IAdd, i32, { iy, cOneI });

        Id cM  = emit(Op::ImageRead, f4, { srcImg, at });
        Id cN  = readAt(ix, ym1);
        Id cS  = readAt(ix, yp1);
        Id cW  = readAt(xm1, iy);
        Id cE  = readAt(xp1, iy);
        Id cNW = readAt(xm1, ym1);
        Id cNE = readAt(xp1, ym1);
        Id cSW = readAt(xm1, yp1);
        Id cSE = readAt(xp1, yp1);

        Id lM  = lumaOf(cM);
        Id lN  = lumaOf(cN);
        Id lS  = lumaOf(cS);
        Id lW  = lumaOf(cW);
        Id lE  = lumaOf(cE);
        Id lNW = lumaOf(cNW);
        Id lNE = lumaOf(cNE);
        Id lSW = lumaOf(cSW);
        Id lSE = lumaOf(cSE);

        Id lMin = fmin(f32, lM, fmin(f32, fmin(f32, lN, lS), fmin(f32, lW, lE)));
        Id lMax = fmax(f32, lM, fmax(f32, fmax(f32, lN, lS), fmax(f32, lW, lE)));
        Id lRange = emit(Op::FSub, f32, { lMax, lMin });

        const Id cTwoF = m.ConstantF(2.0f);
        const Id cHalfF = m.ConstantF(0.5f);
        const Id cQuarterF = m.ConstantF(0.25f);
        const Id cZeroF = m.ConstantF(0.0f);
        const Id cOneF = m.ConstantF(1.0f);

        // Edge orientation: edgeH vs edgeV
        auto secondDeriv = [&](Id a, Id mid, Id b) {
            Id sum = emit(Op::FAdd, f32, { a, b });
            Id twoMid = emit(Op::FMul, f32, { mid, cTwoF });
            return fabs_(f32, emit(Op::FSub, f32, { sum, twoMid }));
        };
        Id edgeH = emit(Op::FAdd, f32, {
            secondDeriv(lNW, lN, lNE),
            emit(Op::FAdd, f32, { emit(Op::FMul, f32, { secondDeriv(lW, lM, lE), cTwoF }),
                                  secondDeriv(lSW, lS, lSE) })
        });
        Id edgeV = emit(Op::FAdd, f32, {
            secondDeriv(lNW, lW, lSW),
            emit(Op::FAdd, f32, { emit(Op::FMul, f32, { secondDeriv(lN, lM, lS), cTwoF }),
                                  secondDeriv(lNE, lE, lSE) })
        });
        Id isHoriz = emit(Op::FOrdGreaterThanEqual, boolType, { edgeH, edgeV });
        Id isHoriz4 = emit(Op::CompositeConstruct, b4, { isHoriz, isHoriz, isHoriz, isHoriz });

        // Normal pair average (across edge) & tangent pair average (along edge)
        Id cNS = emit(Op::VectorTimesScalar, f4, { emit(Op::FAdd, f4, { cN, cS }), cHalfF });
        Id cWE = emit(Op::VectorTimesScalar, f4, { emit(Op::FAdd, f4, { cW, cE }), cHalfF });
        Id cNorm = emit(Op::Select, f4, { isHoriz4, cNS, cWE });
        Id cTang = emit(Op::Select, f4, { isHoriz4, cWE, cNS });

        // Pick stronger contrast normal neighbor for subpixel edge crossing
        Id dN = fabs_(f32, emit(Op::FSub, f32, { lN, lM }));
        Id dS = fabs_(f32, emit(Op::FSub, f32, { lS, lM }));
        Id dW = fabs_(f32, emit(Op::FSub, f32, { lW, lM }));
        Id dE = fabs_(f32, emit(Op::FSub, f32, { lE, lM }));
        Id pickN = emit(Op::FOrdGreaterThanEqual, boolType, { dN, dS });
        Id pickW = emit(Op::FOrdGreaterThanEqual, boolType, { dW, dE });
        Id cBestV = emit(Op::Select, f4, { emit(Op::CompositeConstruct, b4, { pickN, pickN, pickN, pickN }), cN, cS });
        Id cBestH = emit(Op::Select, f4, { emit(Op::CompositeConstruct, b4, { pickW, pickW, pickW, pickW }), cW, cE });
        Id cEdgeNeighbor = emit(Op::Select, f4, { isHoriz4, cBestV, cBestH });

        // Subpixel contrast factor
        Id sumCross = emit(Op::FAdd, f32, { emit(Op::FAdd, f32, { lN, lS }), emit(Op::FAdd, f32, { lW, lE }) });
        Id sumDiag  = emit(Op::FAdd, f32, { emit(Op::FAdd, f32, { lNW, lNE }), emit(Op::FAdd, f32, { lSW, lSE }) });
        Id lNeighborhood = emit(Op::FMul, f32, {
            emit(Op::FAdd, f32, { emit(Op::FMul, f32, { sumCross, cTwoF }), sumDiag }),
            m.ConstantF(1.0f / 12.0f)
        });
        Id subpixRatio = emit(Op::FDiv, f32, {
            fabs_(f32, emit(Op::FSub, f32, { lNeighborhood, lM })),
            fmax(f32, lRange, m.ConstantF(0.001f))
        });
        Id subpixC = fclamp(f32, subpixRatio, cZeroF, cOneF);

        // Edge threshold gate: zero weight below threshold so flat/interior areas stay 100% sharp
        Id thresh = fmax(f32, m.ConstantF(mode == 2 ? 0.024f : 0.0312f),
                         emit(Op::FMul, f32, { lMax, m.ConstantF(mode == 2 ? 0.085f : 0.115f) }));
        Id edgeStrength = fclamp(f32,
            emit(Op::FDiv, f32, { emit(Op::FSub, f32, { lRange, thresh }), fmax(f32, thresh, m.ConstantF(0.02f)) }),
            cZeroF, cOneF);

        auto mixF4 = [&](Id a, Id b, Id tScalar) {
            Id oneMinusT = emit(Op::FSub, f32, { cOneF, tScalar });
            return emit(Op::FAdd, f4, {
                emit(Op::VectorTimesScalar, f4, { a, oneMinusT }),
                emit(Op::VectorTimesScalar, f4, { b, tScalar })
            });
        };

        // Base FXAA directional + subpixel blend
        Id cDirMix = mixF4(cTang, cEdgeNeighbor, m.ConstantF(0.58f));
        Id fxaaWeight = emit(Op::FMul, f32, {
            edgeStrength,
            emit(Op::FAdd, f32, { m.ConstantF(0.38f), emit(Op::FMul, f32, { subpixC, m.ConstantF(0.32f) }) })
        });
        Id spatialOut = mixF4(cM, cDirMix, fxaaWeight);

        if (mode == 2)
        {
            // SMAA: 7-tap morphological span search at +-2 and +-3 along the detected edge tangent
            Id xm2 = emit(Op::ISub, i32, { ix, cTwoI });
            Id xp2 = emit(Op::IAdd, i32, { ix, cTwoI });
            Id ym2 = emit(Op::ISub, i32, { iy, cTwoI });
            Id yp2 = emit(Op::IAdd, i32, { iy, cTwoI });
            Id xm3 = emit(Op::ISub, i32, { ix, cThreeI });
            Id xp3 = emit(Op::IAdd, i32, { ix, cThreeI });
            Id ym3 = emit(Op::ISub, i32, { iy, cThreeI });
            Id yp3 = emit(Op::IAdd, i32, { iy, cThreeI });

            Id cW2 = readAt(xm2, iy), cE2 = readAt(xp2, iy);
            Id cN2 = readAt(ix, ym2), cS2 = readAt(ix, yp2);
            Id cW3 = readAt(xm3, iy), cE3 = readAt(xp3, iy);
            Id cN3 = readAt(ix, ym3), cS3 = readAt(ix, yp3);

            Id cTang2 = emit(Op::Select, f4, { isHoriz4,
                emit(Op::VectorTimesScalar, f4, { emit(Op::FAdd, f4, { cW2, cE2 }), cHalfF }),
                emit(Op::VectorTimesScalar, f4, { emit(Op::FAdd, f4, { cN2, cS2 }), cHalfF }) });
            Id cTang3 = emit(Op::Select, f4, { isHoriz4,
                emit(Op::VectorTimesScalar, f4, { emit(Op::FAdd, f4, { cW3, cE3 }), cHalfF }),
                emit(Op::VectorTimesScalar, f4, { emit(Op::FAdd, f4, { cN3, cS3 }), cHalfF }) });

            Id lTang2 = lumaOf(cTang2);
            Id spanCont = fclamp(f32,
                emit(Op::FSub, f32, { cOneF,
                    emit(Op::FDiv, f32, { fabs_(f32, emit(Op::FSub, f32, { lTang2, lM })),
                                          fmax(f32, lRange, m.ConstantF(0.02f)) }) }),
                cZeroF, cOneF);
            Id cLongSpan = mixF4(cTang2, cTang3, m.ConstantF(0.35f));
            Id cMorphTarget = mixF4(cEdgeNeighbor, cLongSpan, emit(Op::FMul, f32, { spanCont, m.ConstantF(0.45f) }));
            Id smaaWeight = emit(Op::FMul, f32, {
                edgeStrength,
                emit(Op::FAdd, f32, { m.ConstantF(0.45f), emit(Op::FMul, f32, { spanCont, m.ConstantF(0.30f) }) })
            });
            spatialOut = mixF4(cM, cMorphTarget, smaaWeight);
        }
        else if (mode == 3)
        {
            // TAA: 3x3 variance-rounded neighborhood clamp + velocity-delta motion rejection
            Id minCross4 = fmin(f4, cM, fmin(f4, fmin(f4, cN, cS), fmin(f4, cW, cE)));
            Id maxCross4 = fmax(f4, cM, fmax(f4, fmax(f4, cN, cS), fmax(f4, cW, cE)));
            Id minDiag4  = fmin(f4, fmin(f4, cNW, cNE), fmin(f4, cSW, cSE));
            Id maxDiag4  = fmax(f4, fmax(f4, cNW, cNE), fmax(f4, cSW, cSE));
            Id min3x3    = fmin(f4, minCross4, minDiag4);
            Id max3x3    = fmax(f4, maxCross4, maxDiag4);
            // Variance-rounded bounding box (0.5 * cross + 0.5 * 3x3) prevents corner box bloat
            Id boxMin = emit(Op::VectorTimesScalar, f4, { emit(Op::FAdd, f4, { minCross4, min3x3 }), cHalfF });
            Id boxMax = emit(Op::VectorTimesScalar, f4, { emit(Op::FAdd, f4, { maxCross4, max3x3 }), cHalfF });

            Id histRaw = emit(Op::ImageRead, f4, { histImg, at });
            Id histClamped = fclamp(f4, histRaw, boxMin, boxMax);

            Id lHist = lumaOf(histRaw);
            Id lDiff = fabs_(f32, emit(Op::FSub, f32, { lHist, lM }));
            Id motionKeep = fclamp(f32,
                emit(Op::FSub, f32, { cOneF, emit(Op::FMul, f32, { lDiff, m.ConstantF(5.5f) }) }),
                cZeroF, cOneF);
            Id taaAlpha = emit(Op::FMul, f32, { m.ConstantF(0.24f), motionKeep });
            spatialOut = mixF4(spatialOut, histClamped, taaAlpha);
            spirv::Module::Emit(code, Op::ImageWrite, { histImg, at, spatialOut });
        }

        // Preserve alpha = 1.0
        Id outRgbA = emit(Op::CompositeInsert, f4, { cOneF, spatialOut, 3 });
        spirv::Module::Emit(code, Op::ImageWrite, { dstImg, at, outRgbA });
        spirv::Module::Emit(code, Op::Return, {});
        spirv::Module::Emit(code, Op::FunctionEnd, {});
        return m.Finish();
    }

    bool MakeStorageImage2D(uint32_t width, uint32_t height, VkImage& outImg,
                            VkDeviceMemory& outMem, VkImageView& outView)
    {
        VkPhysicalDeviceMemoryProperties memory{};
        vkGetPhysicalDeviceMemoryProperties(
            static_cast<VkPhysicalDevice>(vk::pipeline::PhysicalDevice()), &memory);
        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R8G8B8A8_UNORM;
        info.extent = { width, height, 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(g.device, &info, nullptr, &outImg) != VK_SUCCESS) return false;

        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(g.device, outImg, &needs);
        VkMemoryAllocateInfo allocate{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = vk::util::FindMemory(memory, needs.memoryTypeBits,
                                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (allocate.memoryTypeIndex == UINT32_MAX) return false;
        if (vkAllocateMemory(g.device, &allocate, nullptr, &outMem) != VK_SUCCESS) return false;
        vkBindImageMemory(g.device, outImg, outMem, 0);

        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = outImg;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = VK_FORMAT_R8G8B8A8_UNORM;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        return vkCreateImageView(g.device, &view, nullptr, &outView) == VK_SUCCESS;
    }

    bool EnsureAaResources(uint32_t width, uint32_t height)
    {
        if (g.aaPipelines[0] && g.aaScratchView && g.aaHistoryView &&
            g.aaWidth == width && g.aaHeight == height)
            return true;
        if (!g.device || !width || !height) return false;

        if (!g.aaSetLayout)
        {
            VkDescriptorSetLayoutBinding bindings[3]{};
            for (uint32_t i = 0; i < 3; i++)
            {
                bindings[i].binding = i;
                bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                bindings[i].descriptorCount = 1;
                bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            VkDescriptorSetLayoutCreateInfo setInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            setInfo.bindingCount = 3;
            setInfo.pBindings = bindings;
            if (vkCreateDescriptorSetLayout(g.device, &setInfo, nullptr, &g.aaSetLayout) != VK_SUCCESS)
                return false;

            VkPipelineLayoutCreateInfo layoutInfo{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
            layoutInfo.setLayoutCount = 1;
            layoutInfo.pSetLayouts = &g.aaSetLayout;
            if (vkCreatePipelineLayout(g.device, &layoutInfo, nullptr, &g.aaLayout) != VK_SUCCESS)
                return false;
        }

        for (int m = 0; m < 3; m++)
        {
            if (g.aaPipelines[m]) continue;
            const std::vector<uint32_t> words = BuildAaShader(m + 1, width, height);
            VkShaderModuleCreateInfo moduleInfo{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
            moduleInfo.codeSize = words.size() * 4;
            moduleInfo.pCode = words.data();
            VkShaderModule module = VK_NULL_HANDLE;
            if (vkCreateShaderModule(g.device, &moduleInfo, nullptr, &module) != VK_SUCCESS)
                return false;
            VkComputePipelineCreateInfo pipelineInfo{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
            pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            pipelineInfo.stage.module = module;
            pipelineInfo.stage.pName = "main";
            pipelineInfo.layout = g.aaLayout;
            VkResult r = vkCreateComputePipelines(g.device, VK_NULL_HANDLE, 1, &pipelineInfo,
                                                  nullptr, &g.aaPipelines[m]);
            vkDestroyShaderModule(g.device, module, nullptr);
            if (r != VK_SUCCESS) return false;
        }

        if (!g.aaScratchView && !MakeStorageImage2D(width, height, g.aaScratch, g.aaScratchMemory, g.aaScratchView))
            return false;
        if (!g.aaHistoryView && !MakeStorageImage2D(width, height, g.aaHistory, g.aaHistoryMemory, g.aaHistoryView))
            return false;

        g.aaWidth = width;
        g.aaHeight = height;
        g.aaHistoryReady = false;
        return true;
    }

    void ApplyAa(VkImage image, uint32_t width, uint32_t height, VkImageLayout from)
    {
        const int aaMode = std::clamp(bf3_get_gfx_aa(), 0, 3);
        if (aaMode <= 0)
        {
            g.lastAaMode = 0;
            return;
        }
        if (!EnsureAaResources(width, height)) return;
        if (g.lastAaMode != aaMode)
        {
            if (aaMode == 3) g.aaHistoryReady = false;
            g.lastAaMode = aaMode;
        }

        uint32_t slot = UINT32_MAX;
        for (uint32_t i = 0; i < g.forImage.size(); i++)
            if (g.forImage[i] == image) { slot = i; break; }
        if (slot == UINT32_MAX || slot >= g.views.size()) return;

        while (g.aaSets.size() <= slot)
        {
            VkDescriptorSetAllocateInfo allocate{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            allocate.descriptorPool = g.pool;
            allocate.descriptorSetCount = 1;
            allocate.pSetLayouts = &g.aaSetLayout;
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (vkAllocateDescriptorSets(g.device, &allocate, &set) != VK_SUCCESS) return;

            const uint32_t sIdx = uint32_t(g.aaSets.size());
            VkDescriptorImageInfo imgs[3]{};
            imgs[0].imageView = g.views[sIdx];
            imgs[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            imgs[1].imageView = g.aaScratchView;
            imgs[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            imgs[2].imageView = g.aaHistoryView;
            imgs[2].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            VkWriteDescriptorSet writes[3]{};
            for (uint32_t b = 0; b < 3; b++)
            {
                writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[b].dstSet = set;
                writes[b].dstBinding = b;
                writes[b].descriptorCount = 1;
                writes[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                writes[b].pImageInfo = &imgs[b];
            }
            vkUpdateDescriptorSets(g.device, 3, writes, 0, nullptr);
            g.aaSets.push_back(set);
        }

        const VkPipeline aaPipe = g.aaPipelines[aaMode - 1];
        const VkPipelineLayout aaPipeLayout = g.aaLayout;
        const VkDescriptorSet aaSet = g.aaSets[slot];
        const VkImage scratchImg = g.aaScratch;
        const VkImage historyImg = g.aaHistory;
        const bool seedHistory = (aaMode == 3 && !g.aaHistoryReady);
        if (aaMode == 3) g.aaHistoryReady = true;

        vk::record::Command([=](VkCommandBuffer command) {
            vk::util::Barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT,
                              from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                              VK_ACCESS_TRANSFER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT);
            vk::util::Barrier(command, scratchImg, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              0, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImageCopy copy{};
            copy.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            copy.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            copy.extent = { width, height, 1 };
            vkCmdCopyImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           scratchImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

            if (seedHistory)
            {
                vk::util::Barrier(command, historyImg, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                vkCmdCopyImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               historyImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                vk::util::Barrier(command, historyImg, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                  VK_ACCESS_TRANSFER_WRITE_BIT,
                                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            }

            vk::util::Barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                              VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            vk::util::Barrier(command, scratchImg, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

            vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, aaPipe);
            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, aaPipeLayout,
                                    0, 1, &aaSet, 0, nullptr);
            vkCmdDispatch(command, (width + kGroup - 1) / kGroup, (height + kGroup - 1) / kGroup, 1);

            vk::util::Barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_GENERAL, from,
                              VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        });
    }

    bool MakeTable()
    {
        VkPhysicalDeviceMemoryProperties memory{};
        vkGetPhysicalDeviceMemoryProperties(
            static_cast<VkPhysicalDevice>(vk::pipeline::PhysicalDevice()), &memory);
        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R8G8B8A8_UNORM;
        info.extent = { 256, 1, 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(g.device, &info, nullptr, &g.table) != VK_SUCCESS) return false;

        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(g.device, g.table, &needs);
        VkMemoryAllocateInfo allocate{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = vk::util::FindMemory(memory, needs.memoryTypeBits,
                                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (allocate.memoryTypeIndex == UINT32_MAX) return false;
        if (vkAllocateMemory(g.device, &allocate, nullptr, &g.tableMemory) != VK_SUCCESS) return false;
        vkBindImageMemory(g.device, g.table, g.tableMemory, 0);

        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = g.table;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = VK_FORMAT_R8G8B8A8_UNORM;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        if (vkCreateImageView(g.device, &view, nullptr, &g.tableView) != VK_SUCCESS) return false;

        VkBufferCreateInfo buffer{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        buffer.size = 256 * 4;
        buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(g.device, &buffer, nullptr, &g.staging) != VK_SUCCESS) return false;
        vkGetBufferMemoryRequirements(g.device, g.staging, &needs);
        allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = vk::util::FindMemory(memory, needs.memoryTypeBits,
                                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (allocate.memoryTypeIndex == UINT32_MAX) return false;
        if (vkAllocateMemory(g.device, &allocate, nullptr, &g.stagingMemory) != VK_SUCCESS) return false;
        return vkBindBufferMemory(g.device, g.staging, g.stagingMemory, 0) == VK_SUCCESS;
    }
}

bool vk::display::Initialise()
{
    if (g.pipeline) return true;
    if (g.failed) return false;
    g.device = static_cast<VkDevice>(vk::pipeline::Device());
    if (!g.device) { g.failed = true; return false; }

    VkDescriptorSetLayoutBinding bindings[2]{};
    for (uint32_t i = 0; i < 2; i++)
    {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo setInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    setInfo.bindingCount = 2;
    setInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(g.device, &setInfo, nullptr, &g.setLayout) != VK_SUCCESS)
    { g.failed = true; return false; }

    VkPipelineLayoutCreateInfo layoutInfo{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &g.setLayout;
    if (vkCreatePipelineLayout(g.device, &layoutInfo, nullptr, &g.layout) != VK_SUCCESS)
    { g.failed = true; return false; }

    const std::vector<uint32_t> words = BuildShader();
    VkShaderModuleCreateInfo moduleInfo{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    moduleInfo.codeSize = words.size() * 4;
    moduleInfo.pCode = words.data();
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(g.device, &moduleInfo, nullptr, &module) != VK_SUCCESS)
    { LOGW("display: the driver refused the colour table shader"); g.failed = true; return false; }

    VkComputePipelineCreateInfo pipelineInfo{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipelineInfo.stage.module = module;
    pipelineInfo.stage.pName = "main";
    pipelineInfo.layout = g.layout;
    VkResult r = vkCreateComputePipelines(g.device, VK_NULL_HANDLE, 1, &pipelineInfo,
                                          nullptr, &g.pipeline);
    vkDestroyShaderModule(g.device, module, nullptr);
    if (r != VK_SUCCESS) { LOGW("display: no colour table pipeline"); g.failed = true; return false; }

    VkDescriptorPoolSize size{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64 };
    VkDescriptorPoolCreateInfo poolInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    poolInfo.maxSets = 24;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &size;
    if (vkCreateDescriptorPool(g.device, &poolInfo, nullptr, &g.pool) != VK_SUCCESS)
    { g.failed = true; return false; }

    if (!MakeTable()) { LOGW("display: no colour table image"); g.failed = true; return false; }
    LOGI("display: the title's colour table will be applied to the presented frame");
    return true;
}

bool vk::display::Ready() { return g.pipeline != VK_NULL_HANDLE && !g.failed; }

void vk::display::Apply(void* imageHandle, uint32_t width, uint32_t height, int layout)
{
    if (!Ready() && !Initialise()) return;
    VkImage image = static_cast<VkImage>(imageHandle);

    // Ensure per-present-image view and descriptor slot exist for both colour table and AA
    uint32_t slot = UINT32_MAX;
    for (uint32_t i = 0; i < g.forImage.size(); i++)
        if (g.forImage[i] == image) { slot = i; break; }
    if (slot == UINT32_MAX)
    {
        if (g.forImage.size() >= 8) return;
        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = VK_FORMAT_R8G8B8A8_UNORM;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageView made = VK_NULL_HANDLE;
        if (vkCreateImageView(g.device, &view, nullptr, &made) != VK_SUCCESS) return;

        VkDescriptorSetAllocateInfo allocate{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        allocate.descriptorPool = g.pool;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &g.setLayout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(g.device, &allocate, &set) != VK_SUCCESS)
        { vkDestroyImageView(g.device, made, nullptr); return; }

        VkDescriptorImageInfo images[2]{};
        images[0].imageView = made;
        images[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        images[1].imageView = g.tableView;
        images[1].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet writes[2]{};
        for (uint32_t i = 0; i < 2; i++)
        {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &images[i];
        }
        vkUpdateDescriptorSets(g.device, 2, writes, 0, nullptr);
        slot = uint32_t(g.forImage.size());
        g.forImage.push_back(image);
        g.views.push_back(made);
        g.sets.push_back(set);
    }

    const VkImageLayout from = VkImageLayout(layout);
    uint32_t wanted[256];
    if (gpu::DisplayColourTable(wanted))
    {
        if (!g.haveTable || std::memcmp(wanted, g.held, sizeof wanted) != 0)
        {
            std::array<uint8_t, 256 * 4> bytes;
            bool identity = true;
            for (uint32_t i = 0; i < 256; i++)
            {
                const uint32_t entry = wanted[i];
                auto eight = [](uint32_t ten) { return uint8_t((ten * 255 + 511) / 1023); };
                const uint8_t r8 = eight((entry >> 20) & 0x3FF);
                const uint8_t g8 = eight((entry >> 10) & 0x3FF);
                const uint8_t b8 = eight(entry & 0x3FF);
                bytes[i * 4 + 0] = r8;
                bytes[i * 4 + 1] = g8;
                bytes[i * 4 + 2] = b8;
                bytes[i * 4 + 3] = 255;
                if (r8 != i || g8 != i || b8 != i) identity = false;
            }
            g.isIdentity = identity;
            if (!identity)
            {
                const VkBuffer staging = g.staging;
                const VkImage table = g.table;
                const VkImageLayout was = g.haveTable ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
                vk::record::Command([=](VkCommandBuffer command) {
                    VkMemoryBarrier before{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
                    before.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    vkCmdPipelineBarrier(command,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, nullptr, 0, nullptr);
                    vkCmdUpdateBuffer(command, staging, 0, bytes.size(), bytes.data());
                    VkMemoryBarrier written{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
                    written.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    written.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &written, 0, nullptr, 0, nullptr);
                    vk::util::Barrier(command, table, VK_IMAGE_ASPECT_COLOR_BIT, was,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    VkBufferImageCopy copy{};
                    copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                    copy.imageExtent = { 256, 1, 1 };
                    vkCmdCopyBufferToImage(command, staging, table,
                                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                    vk::util::Barrier(command, table, VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                      VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                });
                g.uploads++;
            }
            std::memcpy(g.held, wanted, sizeof wanted);
            g.haveTable = true;
        }

        if (!g.isIdentity)
        {
            const VkPipeline pipeline = g.pipeline;
            const VkPipelineLayout pipelineLayout = g.layout;
            const VkDescriptorSet set = g.sets[slot];
            vk::record::Command([=](VkCommandBuffer command) {
                vk::util::Barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT,
                                  from, VK_IMAGE_LAYOUT_GENERAL,
                                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
                vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1,
                                        &set, 0, nullptr);
                vkCmdDispatch(command, (width + kGroup - 1) / kGroup, (height + kGroup - 1) / kGroup, 1);
                vk::util::Barrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_GENERAL, from,
                                  VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            });
            g.applied++;
        }
    }

    ApplyAa(image, width, height, from);
}

void vk::display::Shutdown()
{
    if (!g.device) return;
    for (VkImageView view : g.views) vkDestroyImageView(g.device, view, nullptr);
    g.views.clear();
    g.sets.clear();
    g.aaSets.clear();
    g.forImage.clear();
    if (g.aaScratchView) vkDestroyImageView(g.device, g.aaScratchView, nullptr);
    if (g.aaScratch) vkDestroyImage(g.device, g.aaScratch, nullptr);
    if (g.aaScratchMemory) vkFreeMemory(g.device, g.aaScratchMemory, nullptr);
    if (g.aaHistoryView) vkDestroyImageView(g.device, g.aaHistoryView, nullptr);
    if (g.aaHistory) vkDestroyImage(g.device, g.aaHistory, nullptr);
    if (g.aaHistoryMemory) vkFreeMemory(g.device, g.aaHistoryMemory, nullptr);
    for (VkPipeline p : g.aaPipelines) if (p) vkDestroyPipeline(g.device, p, nullptr);
    if (g.aaLayout) vkDestroyPipelineLayout(g.device, g.aaLayout, nullptr);
    if (g.aaSetLayout) vkDestroyDescriptorSetLayout(g.device, g.aaSetLayout, nullptr);
    if (g.pool) vkDestroyDescriptorPool(g.device, g.pool, nullptr);
    if (g.tableView) vkDestroyImageView(g.device, g.tableView, nullptr);
    if (g.table) vkDestroyImage(g.device, g.table, nullptr);
    if (g.tableMemory) vkFreeMemory(g.device, g.tableMemory, nullptr);
    if (g.staging) vkDestroyBuffer(g.device, g.staging, nullptr);
    if (g.stagingMemory) vkFreeMemory(g.device, g.stagingMemory, nullptr);
    if (g.pipeline) vkDestroyPipeline(g.device, g.pipeline, nullptr);
    if (g.layout) vkDestroyPipelineLayout(g.device, g.layout, nullptr);
    if (g.setLayout) vkDestroyDescriptorSetLayout(g.device, g.setLayout, nullptr);
    const uint64_t applied = g.applied, uploads = g.uploads;
    g = State{};
    g.applied = applied;
    g.uploads = uploads;
}

void vk::display::Report()
{
    if (!g.applied && !g.uploads) return;
    LOGI("display: the title's colour table applied to %llu frames (%llu table changes)",
         (unsigned long long)g.applied, (unsigned long long)g.uploads);
}

#endif
