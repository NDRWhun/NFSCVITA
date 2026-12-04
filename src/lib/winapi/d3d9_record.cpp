// Recorded frames: the game thread appends state changes, constant registers and draws to the frame's stream
// (d3d9_device.cpp); the render thread replays them into a mirror of the device state and resolves each draw
// (programs, fixed function, alpha test, blend factor, constants) before the frame is drawn.

#include <winapi/d3d9_internal.h>
#include <winapi/d3d9_envcache.h>
#if NFSC_RENDER_CHECK
#include <winapi/d3d9_native.h>
#endif
#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace win32 { namespace d3d9
{

static_assert(sizeof(DrawRecord) % 4 == 0, "DrawRecord is whole words");
static_assert(sizeof(FixedState) % 4 == 0, "FixedState is whole words");
static_assert(sizeof(NativeDrawRecord) % 4 == 0, "NativeDrawRecord is whole words");
static_assert(sizeof(NativeCheckRecord) % 4 == 0, "NativeCheckRecord is whole words");
static_assert(sizeof(CompactDrawRecord) % 4 == 0, "CompactDrawRecord is whole words");
static_assert(sizeof(CompactCheckRecord) % 4 == 0, "CompactCheckRecord is whole words");
static_assert(CompactStateWords < 0x8000, "compact state words fit the record's word indices");

namespace
{

enum : DWORD
{
    D3DRS_ZENABLE = 7, D3DRS_ZWRITEENABLE = 14, D3DRS_ALPHATESTENABLE = 15, D3DRS_SRCBLEND = 19,
    D3DRS_DESTBLEND = 20, D3DRS_CULLMODE = 22, D3DRS_ZFUNC = 23, D3DRS_ALPHAREF = 24, D3DRS_ALPHAFUNC = 25,
    D3DRS_ALPHABLENDENABLE = 27, D3DRS_FOGENABLE = 28, D3DRS_FOGCOLOR = 34, D3DRS_TEXTUREFACTOR = 60,
    D3DRS_LIGHTING = 137,
    D3DRS_COLORWRITEENABLE = 168, D3DRS_BLENDOP = 171, D3DRS_BLENDFACTOR = 193,

    D3DSAMP_ADDRESSU = 1, D3DSAMP_ADDRESSV = 2, D3DSAMP_MAGFILTER = 5, D3DSAMP_MINFILTER = 6, D3DSAMP_MIPFILTER = 7
};

const float s_identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

// Frame slots keep at most 3 frames in flight: beginFrame(n) returns once frame n - 3 is finished, so it has
// been resolved and the stream of n - 4 is free.
const uint32_t StreamCount = 4;
Stream s_streams[StreamCount];
std::atomic<uint32_t> s_resolved{0};

uint8_t address(DWORD mode)
{
    switch (mode)
    {
    case 2:  return render::AddressMirror;
    case 3:
    case 4:  return render::AddressClamp;
    case 5:  return render::AddressMirror;
    default: return render::AddressWrap;
    }
}

render::Sampler sampler(const DWORD* states)
{
    render::Sampler s = {};
    s.addressU = address(states[D3DSAMP_ADDRESSU]);
    s.addressV = address(states[D3DSAMP_ADDRESSV]);
    s.filter = uint8_t((states[D3DSAMP_MINFILTER] >= 2 ? 1 : 0) | (states[D3DSAMP_MAGFILTER] >= 2 ? 2 : 0));
    s.mip = uint8_t(states[D3DSAMP_MIPFILTER] >= 2 ? render::MipLinear
                  : states[D3DSAMP_MIPFILTER] == 1 ? render::MipPoint : render::MipNone);
    return s;
}

void color(DWORD argb, float out[4])
{
    out[0] = float((argb >> 16) & 255) / 255.0f;
    out[1] = float((argb >> 8) & 255) / 255.0f;
    out[2] = float(argb & 255) / 255.0f;
    out[3] = float(argb >> 24) / 255.0f;
}

// What the constants of a draw depend on; equal keys reuse the previous constants.
struct ConstantsKey
{
    uint32_t                        source;         // 0 fixed function, 1 effect programs
    uint32_t                        version;
    DWORD                           alphaFunc, alphaRef;
    DWORD                           stage0Flags;    // effect programs: stage 0 texture transform flags
    DWORD                           fogEnable, fogColor;    // effect programs with fog
    float                           blendFactor[4];
    const render::TextureStorage*   volume, *volume2;   // effect programs: the volume atlases sampled
    uint8_t                         vertexProgram, fragmentProgram, texComponents, alphaTest;
};

static_assert(sizeof(ConstantsKey) % 4 == 0, "ConstantsKey is whole words");

// uProj of an effect program for stage 0 texture transform flags: ps_1_x divides by the last coordinate the count
// names (w without a count).
void projection(DWORD flags, float out[4])
{
    out[0] = out[1] = out[3] = 0.0f;
    out[2] = 1.0f;
    if (!(flags & D3DTTFF_PROJECTED))
        return;
    const DWORD count = flags & 0xff;
    if (count == D3DTTFF_COUNT3)
    {
        out[0] = 1.0f;
        out[2] = 0.0f;
    }
    else if (count == 0 || count == D3DTTFF_COUNT4)
    {
        out[1] = 1.0f;
        out[2] = 0.0f;
    }
    else
    {
        D3D_LOG_ONCE("d3d9: projected texture coordinates with count %u not divided", count);
    }
}

// uVol of an effect program for a volume atlas: depth, 1 / depth, the half texel clamp of a slice's u.
void volumeConstants(const render::TextureStorage* atlas, float out[4])
{
    const float depth = atlas && atlas->desc.depth ? float(atlas->desc.depth) : 1.0f;
    const float width = atlas && atlas->desc.depth ? float(atlas->desc.width) / depth : 1.0f;
    out[0] = depth;
    out[1] = 1.0f / depth;
    out[2] = 0.5f / width;
    out[3] = 1.0f - 0.5f / width;
}

// What the alpha test elision found for an alpha-tested draw.
enum AlphaResult : uint8_t
{
    AlphaElided,            // discards nothing: drawn without the test
    AlphaProgram,           // a program pair whose alpha is not bounded here
    AlphaFunction,          // LESS, LESSEQUAL or NEVER
    AlphaTexture,           // no texture, or its smallest alpha is 0 or unknown
    AlphaVertex,            // vertex alpha 0 or unknown
    AlphaConstants,         // car diffuse alpha without a lower bound
    AlphaThreshold,         // the smallest alpha can fail the test
    AlphaResultCount
};

const char* const s_alphaNames[AlphaResultCount] = {
    "elided", "program", "function", "texture", "vertex", "constants", "threshold"
};

const uint32_t FrameVertexScan = 4096;      // most vertices of a frame-arena draw scanned for their alpha
const uint8_t BufferScans = 4;              // scans of one vertex buffer before its alpha counts as unknown

// Smallest vertex alpha a draw reads (the alpha byte of its colour element), 0 when unknown. Vertex buffers: the
// smallest over the whole buffer at the element's position, kept until the buffer is written in place again.
uint8_t vertexAlpha(uint8_t layout, const render::BufferStorage* storage, const render::DrawCall& draw)
{
    const render::VertexLayout& l = render::layout(layout);
    const render::VertexElement* color = nullptr;
    for (uint32_t i = 0; i < l.count; ++i)
    {
        if (l.elements[i].usage == render::UsageColor
            && (l.elements[i].type == render::TypeColor || l.elements[i].type == render::TypeUByte4N))
            color = &l.elements[i];
    }
    if (!color || !l.stride || !draw.vertices)
        return 0;
    const uint32_t stride = l.stride;
    render::BufferStorage* b = const_cast<render::BufferStorage*>(storage);
    if (!b)
    {
        if (draw.vertexCount > FrameVertexScan)
            return 0;
        const uint8_t* p = static_cast<const uint8_t*>(draw.vertices) + color->offset + 3;
        uint8_t lowest = 255;
        for (uint32_t i = 0; i < draw.vertexCount && lowest; ++i)
            lowest = p[size_t(i) * stride] < lowest ? p[size_t(i) * stride] : lowest;
        return lowest;
    }
    const ptrdiff_t start = static_cast<const uint8_t*>(draw.vertices) - static_cast<const uint8_t*>(b->data);
    if (start < 0 || uint32_t(start) >= b->size)
        return 0;
    const uint32_t offset = uint32_t(start + color->offset + 3) % stride;
    const uint32_t writes = b->writes.load(std::memory_order_acquire);
    if (b->alphaWrites == writes && b->alphaStride == stride && b->alphaOffset == offset)
        return b->alpha;
    if (b->alphaScans >= BufferScans)
        return 0;
    ++b->alphaScans;
    const uint8_t* data = static_cast<const uint8_t*>(b->data);
    uint8_t lowest = 255;
    for (uint32_t i = offset; i < b->size && lowest; i += stride)
        lowest = data[i] < lowest ? data[i] : lowest;
    b->alphaWrites = writes;
    b->alphaStride = uint16_t(stride);
    b->alphaOffset = uint16_t(offset);
    b->alpha = lowest;
    return lowest;
}

// Car vertex programs: vColor.a = saturate(min(litZ(s, s, powers.x), clamp.x) * clamp.z * range.w + min.w), litZ
// >= 0. Its lower bound from the registers min, range and clamp; false when it has none.
bool carDiffuseAlpha(const float* registers, uint32_t min, uint32_t range, uint32_t clamp, float* lowest)
{
    const float limit = registers[4 * clamp], scale = registers[4 * clamp + 2];
    const float base = registers[4 * min + 3], slope = registers[4 * range + 3];
    if (!std::isfinite(limit) || !std::isfinite(scale) || !std::isfinite(base) || !std::isfinite(slope))
        return false;
    // The power term lies between min(0, limit) and limit.
    const float a = std::min(0.0f, limit) * scale * slope, b = limit * scale * slope;
    const float low = base + std::min(a, b);
    *lowest = low < 0.0f ? 0.0f : low > 1.0f ? 1.0f : low;
    return true;
}

// The device state and constant registers compact records change, with the counters of their changes, the stage
// textures and the state words' values before a run's first change of them (restored at its end).
struct CompactMirror
{
    CompactMirror(FixedState* s, float* v, float* p, uint32_t* fixed, uint32_t* constant)
        :   state(s), vertex(v), pixel(p), fixedVersion(fixed), constantVersion(constant)
    {
    }

    FixedState*                     state;
    float*                          vertex;
    float*                          pixel;
    uint32_t*                       fixedVersion;       // any state word
    uint32_t*                       constantVersion;    // any register
    uint32_t                        vertexVersion = 1, pixelVersion = 1;
    const render::TextureStorage*   textures[render::MaxSamplers] = {};
    uint32_t                        undoBits[(CompactStateWords + 31) / 32] = {};
    uint16_t                        undoWords[CompactStateWords];
    DWORD                           undoValues[CompactStateWords];
    uint32_t                        undoCount = 0;

    // A record's tail: its textures, state words and registers; returns the end of the tail.
    const uint32_t* apply(const CompactDrawRecord& record, const uint32_t* tail);
    // The end of a run: its state words as before its first change.
    void undo();
};

const uint32_t* CompactMirror::apply(const CompactDrawRecord& r, const uint32_t* p)
{
    if (r.textures)
    {
        memcpy(textures, p, sizeof(textures));
        p += CompactTextureWords;
    }
    DWORD* words = reinterpret_cast<DWORD*>(state);
    for (uint32_t i = 0; i < r.states; ++i, p += 2)
    {
        const uint32_t word = p[0];
        if (word >= CompactStateWords)
            continue;
        const uint32_t bit = 1u << (word & 31);
        if (!(undoBits[word >> 5] & bit))
        {
            undoBits[word >> 5] |= bit;
            undoWords[undoCount] = uint16_t(word);
            undoValues[undoCount] = words[word];
            ++undoCount;
        }
        words[word] = p[1];
    }
    if (r.states)
        ++*fixedVersion;
    for (uint32_t i = 0; i < r.ranges; ++i)
    {
        const uint32_t header = *p++;
        const bool isPixel = (header >> 31) != 0;
        const uint32_t first = header >> 16 & 0x7fff, count = header & 0xffff;
        const uint32_t registers = isPixel ? Device::PixelFloatConstants : Device::VertexFloatConstants;
        if (first <= registers && count <= registers - first)
            copyRegisters((isPixel ? pixel : vertex) + 4 * first, p, count);
        p += 4 * count;
        ++*(isPixel ? &pixelVersion : &vertexVersion);
        ++*constantVersion;
    }
    return p;
}

void CompactMirror::undo()
{
    DWORD* words = reinterpret_cast<DWORD*>(state);
    for (uint32_t k = 0; k < undoCount; ++k)
    {
        words[undoWords[k]] = undoValues[k];
        undoBits[undoWords[k] >> 5] = 0;
    }
    if (undoCount)
        ++*fixedVersion;
    undoCount = 0;
}

// What a compact draw's effect state is made of besides the mirror's words (counted by fixedVersion).
struct CompactStateKey
{
    uint32_t                        fixedVersion;
    EffectDraw                      programs;
    uint8_t                         layout, primitive, pad[2];
    uint32_t                        bias;           // the bias register's x, when the vertex program has one
    const render::TextureStorage*   textures[render::MaxSamplers];
};

// A compact draw's effect state before the alpha test elision and the blend factor resolution.
struct CompactState
{
    render::DrawState               state;
    float                           test[2];
    const render::TextureStorage*   volume;
    const render::TextureStorage*   volume2;
};

// What a compact draw's vertex and fragment blocks are made of besides the programs' layouts.
struct CompactBlockKeys
{
    uint32_t    vertex[5];
    uint32_t    fragment[15];
};

// Render thread only.
class Resolver
{
public:
    void resolve(render::Frame& frame);

private:
    bool fillState(render::Frame& frame, const DrawRecord& record, render::DrawCall& draw);
    // Compact draws: the effect state (taken from the last when its key is the same), the keys of the blocks, and
    // the blocks.
    EffectSource compactSource(const CompactMirror& mirror, const CompactDrawRecord& record) const;
    static void compactKey(const EffectSource& source, CompactStateKey& key, uint32_t fixedVersion);
    static void blockKeys(const CompactMirror& mirror, const render::DrawState& state, const CompactState& built,
                          const BlendFactorDraw& factor, CompactBlockKeys& keys);
    static void compactBlocks(const EffectSource& source, const render::DrawState& state, const CompactState& built,
                              const BlendFactorDraw& factor, float* vc, float* fc);
    bool compactDraw(render::Frame& frame, const CompactDrawRecord& record);
    AlphaResult alphaTestResult(const render::BufferStorage* vertexStorage, const render::DrawCall& draw,
                                const float test[2], const float* vertexRegisters) const;
    // The alpha test elision and the blend factor resolution of an effect or fixed-function draw's state.
    BlendFactorDraw finish(render::DrawState& state, const float test[2], DWORD blendOp, DWORD blendFactor,
                           const render::BufferStorage* vertexStorage, const render::DrawCall& draw,
                           const float* vertexRegisters, bool count);
    void nativeDraw(render::Frame& frame, const NativeDrawRecord& record);
    // GPU transform draws: the view block slot in state.view becomes 1 + the frame's block (0 when the frame has
    // none: the draw is not drawn).
    void mapView(render::DrawState& state) const
    {
        if (state.view)
            state.view = state.view <= ViewSlots && m_viewIndex[state.view - 1] < render::MaxViews
                       ? uint8_t(m_viewIndex[state.view - 1] + 1) : 0;
    }
    uint32_t                        m_viewIndex[ViewSlots] = {};
    uint8_t                         m_viewSlot[render::MaxViews] = {};     // per frame block: its slot, 0xff none
#if NFSC_RENDER_CHECK
    struct CheckCounts
    {
        uint64_t draws = 0, state = 0, geometry = 0, vertex = 0, fragment = 0, missing = 0;
    };
    // A draw built from another path against the translated path's draw at index draw: the probe's state after the
    // render thread's completion, its geometry and constant blocks.
    void compareDraw(render::Frame& frame, uint32_t draw, const render::DrawCall& probe, const float* vc,
                     uint32_t vertexFloats, const float* fc, uint32_t fragmentFloats, CheckCounts& counts,
                     const char* what);
    void nativeCheck(render::Frame& frame, const NativeCheckRecord& record, const float* constants);
    // Shadow compact runs: start (mirror as the device's), draw (built anew, kept state and blocks compared where
    // the keys keep them), end (mirror after a production end against the translated path's).
    void compactCheckBegin();
    void compactCheck(render::Frame& frame, const CompactCheckRecord& record, const uint32_t* tail);
    void compactCheckEnd(const native::Pass* pass, bool valid);
    CheckCounts                     m_check, m_compactCounts;
    uint32_t                        m_checkReported = 0, m_checkFrames = 0;
    struct CompactCheckCounts
    {
        uint64_t stateKept = 0, stateKeptDiffer = 0, vertexKept = 0, vertexKeptDiffer = 0, fragmentKept = 0;
        uint64_t fragmentKeptDiffer = 0, ends = 0, endsDiffer = 0, abandoned = 0;
    };
    CompactCheckCounts              m_compactCheck;
    FixedState                      m_shadowState = {};
    float                           m_shadowVertex[Device::VertexFloatConstants * 4] = {};
    float                           m_shadowPixel[Device::PixelFloatConstants * 4] = {};
    uint32_t                        m_shadowFixed = 1, m_shadowConstant = 1;
    CompactMirror                   m_shadow{ &m_shadowState, m_shadowVertex, m_shadowPixel, &m_shadowFixed,
                                              &m_shadowConstant };
    bool                            m_shadowOpen = false;
    bool                            m_shadowKeyValid = false;
    CompactStateKey                 m_shadowKey;
    CompactState                    m_shadowBuilt;
    CompactBlockKeys                m_shadowBlockKeys;
    bool                            m_shadowBlocksValid = false;
    std::vector<float>              m_shadowVertexBlock, m_shadowFragmentBlock;
#endif

    FixedState                      m_state = {};
    float                           m_vertexRegisters[Device::VertexFloatConstants * 4] = {};
    float                           m_pixelRegisters[Device::PixelFloatConstants * 4] = {};
    uint32_t                        m_fixedVersion = 1, m_constantVersion = 1;
    CompactMirror                   m_main{ &m_state, m_vertexRegisters, m_pixelRegisters, &m_fixedVersion,
                                            &m_constantVersion };
    // The last compact draw's state and blocks with what they were made of (this frame).
    bool                            m_compactKeyValid = false;
    CompactStateKey                 m_compactKey;
    CompactState                    m_compactBuilt;
    bool                            m_vertexBlockValid = false, m_fragmentBlockValid = false;
    CompactBlockKeys                m_blockKeys;
    uint32_t                        m_compactVertex = render::NoConstants, m_compactFragment = render::NoConstants;
    const render::TextureStorage*   m_lastTexture = nullptr;    // stage 0 of the last fixed-function draw
    bool                            m_keyValid = false;
    ConstantsKey                    m_key = {};
    uint32_t                        m_vertexConstants = render::NoConstants;
    uint32_t                        m_fragmentConstants = render::NoConstants;
    uint32_t                        m_alphaFrames = 0;
    uint32_t                        m_alphaCounts[AlphaResultCount] = {};   // perf_log: alpha-tested draws
};

Resolver s_resolver;

// Whether the alpha test of a draw (discard when test[0] * alpha < test[1]) discards no fragment. The fragment
// programs' alpha: 1, the texel's, or the texel's times the vertex program's vColor.a (doubled and clamped for
// prelit); vColor.a is the vertex colour's alpha or the car programs' diffuse alpha.
AlphaResult Resolver::alphaTestResult(const render::BufferStorage* vertexStorage, const render::DrawCall& draw,
                                      const float test[2], const float* vertexRegisters) const
{
    const render::DrawState& state = draw.state;
    int sampler = 0;
    float scale = 1.0f;
    bool vertex = true;
    switch (state.fragmentProgram)
    {
    case render::FpUcap:
    case render::FpOpaque:
    case render::FpTextureOpaque:
    case render::FpRoad:
        // Alpha 1; a step of margin for the half-precision compares.
        return test[0] - test[1] >= 1.0f / 255.0f ? AlphaElided : AlphaThreshold;
    case render::FpTexture:
    case render::FpPassthru:
    case render::FpWorldNormalMap:
        vertex = false;
        break;
    case render::FpWorld:
    case render::FpModulate:
    case render::FpCar:
    case render::FpCarNormalMap:
        break;
    case render::FpCar1:
    case render::FpCarNormalMap1:
        sampler = 1;
        break;
    case render::FpPrelit:
        scale = 2.0f;
        break;
    default:
        return AlphaProgram;
    }
    float factor = 1.0f;
    AlphaResult unknown = AlphaVertex;
    if (vertex)
    {
        switch (render::vertexProgram(render::VertexProgram(state.vertexProgram)).cpuProgram)
        {
        case render::VpWorld:
        case render::VpWorldLow:
        case render::VpWorld1:
        case render::VpPrelit:
        case render::VpGlass:
        case render::VpGlass1:
        case render::VpGlassLow:
            factor = -1.0f;
            break;
        case render::VpCar:
        case render::VpCarNormalMap:
            if (!carDiffuseAlpha(vertexRegisters, 21, 22, 26, &factor))
                return AlphaConstants;
            unknown = AlphaConstants;
            break;
        case render::VpCarNormalMap1:
            if (!carDiffuseAlpha(vertexRegisters, 17, 18, 22, &factor))
                return AlphaConstants;
            unknown = AlphaConstants;
            break;
        default:
            return AlphaProgram;
        }
    }
    if (test[0] <= 0.0f)
        return AlphaFunction;
    if (!state.textures[sampler])
        return AlphaTexture;
    const uint8_t texel = render::minAlpha(*state.textures[sampler]);
    if (!texel)
        return AlphaTexture;
    if (factor < 0.0f)
    {
        const uint8_t a = vertexAlpha(state.layout, vertexStorage, draw);
        if (!a)
            return AlphaVertex;
        factor = float(a) / 255.0f;
    }
    else
    {
        // Rounded down to a multiple of 1/255.
        factor = float(int(factor * 255.0f)) / 255.0f;
        if (factor <= 0.0f)
            return unknown;
    }
    // Two steps below the lowest product for filtering and interpolation rounding.
    const float lowest = float(texel) / 255.0f * factor * scale - 2.0f / 255.0f;
    return test[0] * std::min(lowest, 1.0f) >= test[1] ? AlphaElided : AlphaThreshold;
}

// Whether a screen pass reads sampler 0 bilinearly from one level a whole multiple of the viewport's size.
bool wholeMultiple(const render::DrawState& state, const D3DVIEWPORT9& viewport)
{
    const render::TextureStorage* t = state.textures[0];
    const render::Sampler& s = state.samplers[0];
    if (!t || t->desc.cube || state.vertexProgram != render::VpScreen || s.filter != 3 || !viewport.Width
        || !viewport.Height || (t->desc.levels > 1 && s.mip != render::MipNone))
        return false;
    return texture::levelDim(t->desc.width, s.level) % viewport.Width == 0
        && texture::levelDim(t->desc.height, s.level) % viewport.Height == 0;
}

// The state fields every draw takes from the render states.
void commonState(const DWORD* rs, uint8_t layout, uint8_t primitive, render::DrawState& state)
{
    memset(&state, 0, sizeof(state));
    state.layout = layout;
    state.primitive = primitive;
    state.colorMask = uint8_t(rs[D3DRS_COLORWRITEENABLE] & 0xf);
    state.depthEnable = rs[D3DRS_ZENABLE] ? 1 : 0;
    state.depthWrite = rs[D3DRS_ZWRITEENABLE] ? 1 : 0;
    state.depthFunc = uint8_t(rs[D3DRS_ZFUNC]);
    state.cullMode = uint8_t(rs[D3DRS_CULLMODE]);
    if (rs[D3DRS_BLENDOP] != 1)
        D3D_LOG_ONCE("d3d9: blend operation %u approximated by ADD", rs[D3DRS_BLENDOP]);
}

// The blend and alpha test states before the elision and the blend factor resolution.
void blendState(const DWORD* rs, render::DrawState& state, float test[2])
{
    state.blendEnable = rs[D3DRS_ALPHABLENDENABLE] ? 1 : 0;
    state.srcBlend = uint8_t(rs[D3DRS_SRCBLEND]);
    state.dstBlend = uint8_t(rs[D3DRS_DESTBLEND]);
    test[0] = test[1] = 0.0f;
    state.alphaTest = rs[D3DRS_ALPHATESTENABLE] && alphaTest(rs[D3DRS_ALPHAFUNC], rs[D3DRS_ALPHAREF], test) ? 1 : 0;
}

// Whether an effect draw's programs read fog states.
bool effectFog(const render::DrawState& state)
{
    return render::fragmentProgram(render::FragmentProgram(state.fragmentProgram)).fogOffset
        || (render::vertexProgram(render::VertexProgram(state.vertexProgram)).flags & render::ProgramFog);
}

}

void effectState(const EffectSource& source, render::DrawState& state, float test[2],
                 const render::TextureStorage** volume, const render::TextureStorage** volume2)
{
    const FixedState& fs = *source.state;
    const DWORD* rs = fs.renderStates;
    commonState(rs, source.layout, source.primitive, state);
    *volume = *volume2 = nullptr;
    // Effect programs: the render states, stage textures, sampler states and constant registers the pass and the game
    // left on the device.
    const EffectDraw& effect = source.programs;
    state.vertexProgram = effect.vertexProgram;
    state.fragmentProgram = effect.fragmentProgram;
    // GPU transform: the program's GPU transform version with the view block slot (mapped to the frame's block by
    // the resolver).
    const DWORD gpu = rs[GpuTransformState];
    const uint8_t gpuProgram = render::vertexProgram(render::VertexProgram(effect.vertexProgram)).gpuProgram;
    if (gpu && gpu <= ViewSlots && gpuProgram)
    {
        state.vertexProgram = gpuProgram;
        state.view = uint8_t(gpu);
    }
    // The HUD line mesh from map-space points.
    if (rs[MapTransformState] == 1 && effect.vertexProgram == render::VpFeMask)
        state.vertexProgram = render::VpFeMaskMap;
    const render::FragmentProgramInfo& info = render::fragmentProgram(render::FragmentProgram(effect.fragmentProgram));
    for (uint32_t i = 0; i < info.samplers && i < render::MaxSamplers; ++i)
    {
        state.textures[i] = source.textures[i];
        state.samplers[i] = sampler(fs.samplerStates[i]);
        if (i == info.volumeSampler || i == info.volumeSampler2)
        {
            // The atlas is read in two clamped, filtered fetches per lookup.
            *(i == info.volumeSampler ? volume : volume2) = source.textures[i];
            state.samplers[i].addressU = state.samplers[i].addressV = render::AddressClamp;
            state.samplers[i].filter = 3;
            state.samplers[i].mip = render::MipNone;
        }
    }
    // A 4x4 mean whose taps fall on texel edges: the nine-tap programs.
    if ((state.fragmentProgram == render::FpDown4 || state.fragmentProgram == render::FpDownBloom)
        && wholeMultiple(state, fs.viewport))
        state.fragmentProgram = state.fragmentProgram == render::FpDown4 ? render::FpDown4Tent
                                                                         : render::FpDownBloomTent;
    const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(effect.vertexProgram));
    if (vinfo.biasRegister != render::NoBias && info.samplers)
    {
        // A constant texldb bias: the sampler's mip bias, in eighths.
        const float bias = source.vertexRegisters[4 * vinfo.biasRegister] * 8.0f;
        state.samplers[0].lodBias = int8_t(std::min(32.0f, std::max(-31.0f, bias + (bias < 0 ? -0.5f : 0.5f))));
    }
    if (rs[D3DRS_FOGENABLE] && !info.fogOffset && !(vinfo.flags & render::ProgramFog))
        D3D_LOG_ONCE("d3d9: fog with effect program %s is not emulated", info.name);
    blendState(rs, state, test);
}

void effectConstants(const EffectSource& source, const render::DrawState& state, const float test[2],
                     const render::TextureStorage* volume, const render::TextureStorage* volume2, float* vc,
                     float* fc)
{
    const FixedState& fs = *source.state;
    const DWORD* rs = fs.renderStates;
    const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(state.vertexProgram));
    const render::FragmentProgramInfo& fragment =
        render::fragmentProgram(render::FragmentProgram(state.fragmentProgram));
    const bool fog = effectFog(state);
    const DWORD fogEnable = fog && rs[D3DRS_FOGENABLE] ? 1 : 0;
    const DWORD fogColor = fog ? rs[D3DRS_FOGCOLOR] : 0;
    if (vc)
    {
        memcpy(vc, source.vertexRegisters, 16 * vinfo.registers);
        if (vinfo.pixelRegisters)
            memcpy(vc + vinfo.pixelOffset, source.pixelRegisters, 16 * vinfo.pixelRegisters);
        if (vinfo.flags & render::ProgramFog)
        {
            color(fogColor, vc + vinfo.fogOffset);
            vc[vinfo.fogOffset + 3] = float(fogEnable);
        }
    }
    if (fc)
    {
        memset(fc, 0, fragment.constantFloats * sizeof(float));
        float* c = fc + 4;
        memcpy(c, source.pixelRegisters, 16 * fragment.registers);
        if (fragment.flags & render::ProgramClampConstants)
        {
            for (uint32_t i = 0; i < 4u * fragment.registers; ++i)
                c[i] = std::min(1.0f, std::max(-1.0f, c[i]));
        }
        if (fragment.projOffset)
            projection(fs.stageStates[0][D3DTSS_TEXTURETRANSFORMFLAGS], fc + fragment.projOffset);
        if (fragment.volumeOffset)
            volumeConstants(volume, fc + fragment.volumeOffset);
        if (fragment.volumeOffset2)
            volumeConstants(volume2, fc + fragment.volumeOffset2);
        if (fragment.fogOffset)
        {
            // Vertex fog after the program: the colour blends toward FOGCOLOR by 1 - the fog factor.
            color(fogColor, fc + fragment.fogOffset);
            fc[fragment.fogOffset + 3] = float(fogEnable);
        }
        if (fragment.constantFloats >= 2)
        {
            fc[0] = test[0];
            fc[1] = test[1];
        }
    }
}

namespace
{

BlendFactorDraw Resolver::finish(render::DrawState& state, const float test[2], DWORD blendOp, DWORD blendFactor,
                                 const render::BufferStorage* vertexStorage, const render::DrawCall& draw,
                                 const float* vertexRegisters, bool count)
{
    // A test that discards nothing: the program without it (the draw becomes opaque to the GPU).
    if (state.alphaTest)
    {
        const AlphaResult result = alphaTestResult(vertexStorage, draw, test, vertexRegisters);
        if (count)
            ++m_alphaCounts[result];
        if (result == AlphaElided)
            state.alphaTest = 0;
    }
    const render::FragmentProgramInfo& fragment =
        render::fragmentProgram(render::FragmentProgram(state.fragmentProgram));
    BlendFactorDraw factor = {};
    if (state.blendEnable)
    {
        factor = resolveBlendFactor(state.srcBlend, state.dstBlend, blendOp, blendFactor,
                                    fragment.blendFactor && !state.alphaTest, (state.colorMask & 8) != 0);
        state.srcBlend = uint8_t(factor.src);
        state.dstBlend = uint8_t(factor.dst);
        state.factorOutput = factor.output;
    }
    return factor;
}

bool Resolver::fillState(render::Frame& f, const DrawRecord& record, render::DrawCall& draw)
{
    render::DrawState& state = draw.state;
    const DWORD* rs = m_state.renderStates;
    const bool positionT = record.positionT != 0;
    const DWORD alphaRef = rs[D3DRS_ALPHAREF];
    uint32_t source = 0;
    uint32_t version = m_fixedVersion;
    FixedResult fixed = {};
    const EffectDraw& effect = record.effect;
    const render::TextureStorage* volume = nullptr;
    const render::TextureStorage* volume2 = nullptr;
    EffectSource effectSource;
    float test[2] = { 0.0f, 0.0f };

    if (effect.kind != NoEffect)
    {
        effectSource.state = &m_state;
        memcpy(effectSource.textures, record.textures, sizeof(effectSource.textures));
        effectSource.vertexRegisters = m_vertexRegisters;
        effectSource.pixelRegisters = m_pixelRegisters;
        effectSource.programs = effect;
        effectSource.layout = record.layout;
        effectSource.primitive = record.primitive;
        effectState(effectSource, state, test, &volume, &volume2);
        mapView(state);
        source = 1;
        version = m_constantVersion;
    }
    else
    {
        commonState(rs, record.layout, record.primitive, state);
        if (rs[D3DRS_LIGHTING] && !positionT)
            D3D_LOG_ONCE("d3d9: fixed-function lighting is not emulated (vertex colours used)");
        if (rs[D3DRS_FOGENABLE])
            D3D_LOG_ONCE("d3d9: fixed-function fog is not emulated");
        const DWORD* tss = m_state.stageStates[0];
        const render::TextureStorage* texture = record.textures[0];
        if (texture != m_lastTexture)
            version = ++m_fixedVersion;
        m_lastTexture = texture;
        if (texture && texture->desc.cube)
        {
            D3D_LOG_ONCE("d3d9: cube texture on fixed-function stage 0 ignored");
            texture = nullptr;
        }
        if (m_state.stageStates[1][D3DTSS_COLOROP] != D3DTOP_DISABLE)
            D3D_LOG_ONCE("d3d9: fixed-function stages after 0 are not emulated");
        FixedStage stage = { tss[D3DTSS_COLOROP], tss[D3DTSS_COLORARG1], tss[D3DTSS_COLORARG2], tss[D3DTSS_ALPHAOP],
                             tss[D3DTSS_ALPHAARG1], tss[D3DTSS_ALPHAARG2], tss[D3DTSS_TEXTURETRANSFORMFLAGS],
                             texture != nullptr };
        fixed = resolveFixed(stage);
        state.vertexProgram = positionT ? render::VpFixedScreen : render::VpFixed;
        state.fragmentProgram = fixed.fragmentProgram;
        if (fixed.fragmentProgram != render::FpFixedColor)
        {
            state.textures[0] = texture;
            state.samplers[0] = sampler(m_state.samplerStates[0]);
        }
        blendState(rs, state, test);
    }
    const BlendFactorDraw factor = finish(state, test, rs[D3DRS_BLENDOP], rs[D3DRS_BLENDFACTOR], record.vertexStorage,
                                          draw, m_vertexRegisters, true);
    const render::FragmentProgramInfo& fragment =
        render::fragmentProgram(render::FragmentProgram(state.fragmentProgram));

    ConstantsKey key;
    memset(&key, 0, sizeof(key));
    key.source = source;
    key.version = version;
    key.alphaFunc = rs[D3DRS_ALPHAFUNC];
    key.alphaRef = alphaRef;
    key.stage0Flags = source ? m_state.stageStates[0][D3DTSS_TEXTURETRANSFORMFLAGS] : 0;
    const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(state.vertexProgram));
    const bool fog = source && (fragment.fogOffset || (vinfo.flags & render::ProgramFog));
    key.fogEnable = fog && rs[D3DRS_FOGENABLE] ? 1 : 0;
    key.fogColor = fog ? rs[D3DRS_FOGCOLOR] : 0;
    key.volume = volume;
    key.volume2 = volume2;
    memcpy(key.blendFactor, factor.factor, sizeof(key.blendFactor));
    key.vertexProgram = state.vertexProgram;
    key.fragmentProgram = state.fragmentProgram;
    key.texComponents = uint8_t(record.texComponents | (positionT ? 0x80 : 0));
    key.alphaTest = state.alphaTest;
    if (m_keyValid && sameWords(&key, &m_key, sizeof(key) / 4))
    {
        draw.vertexConstants = m_vertexConstants;
        draw.fragmentConstants = m_fragmentConstants;
        return true;
    }

    const uint32_t vertexFloats = vinfo.constantFloats;
    const uint32_t fragmentFloats = fragment.constantFloats;
    float* vc = nullptr;
    float* fc = nullptr;
    draw.vertexConstants = draw.fragmentConstants = render::NoConstants;
    if (vertexFloats && !(vc = render::allocateConstants(f, vertexFloats, &draw.vertexConstants)))
        return false;
    if (fragmentFloats && !(fc = render::allocateConstants(f, fragmentFloats, &draw.fragmentConstants)))
        return false;

    if (effect.kind != NoEffect)
    {
        effectConstants(effectSource, state, test, volume, volume2, vc, fc);
    }
    else
    {
        render::FixedVertexConstants& v = *reinterpret_cast<render::FixedVertexConstants*>(vc);
        float wv[16];
        multiply(m_state.transforms[TransformWorld].m, m_state.transforms[TransformView].m, wv);
        multiply(wv, m_state.transforms[TransformProjection].m, v.wvp);
        // Window coordinates of the viewport to clip space.
        const D3DVIEWPORT9& vp = m_state.viewport;
        const float w = float(vp.Width ? vp.Width : 1), h = float(vp.Height ? vp.Height : 1);
        v.screen[0] = 2.0f / w;
        v.screen[1] = -2.0f / h;
        v.screen[2] = -1.0f - 2.0f * float(vp.X) / w;
        v.screen[3] = 1.0f + 2.0f * float(vp.Y) / h;
        const DWORD flags = m_state.stageStates[0][D3DTSS_TEXTURETRANSFORMFLAGS];
        memcpy(v.texMatrix, (flags & 0xff) ? m_state.transforms[TransformTexture0].m : s_identity, sizeof(v.texMatrix));
        if ((flags & D3DTTFF_PROJECTED) && (flags & 0xff) == D3DTTFF_COUNT4)
        {
            // Divided by the fourth coordinate: move it to the third, which the program divides by.
            for (int row = 0; row < 4; ++row)
                v.texMatrix[row * 4 + 2] = v.texMatrix[row * 4 + 3];
        }
        texturePad(record.texComponents, v.texPad);
        memcpy(v.diffuseMask, fixed.diffuseMask, sizeof(v.diffuseMask));
        memcpy(v.factorMask, fixed.factorMask, sizeof(v.factorMask));
        color(rs[D3DRS_TEXTUREFACTOR], v.factor);
        render::FixedFragmentConstants& p = *reinterpret_cast<render::FixedFragmentConstants*>(fc);
        memset(&p, 0, sizeof(p));
        memcpy(p.textureMask, fixed.textureMask, sizeof(p.textureMask));
        memcpy(p.scale, fixed.scale, sizeof(p.scale));
        memcpy(p.addMask, fixed.addMask, sizeof(p.addMask));
    }
    if (fc && fragmentFloats >= 2)
    {
        fc[0] = test[0];
        fc[1] = test[1];
    }
    if (fc && state.factorOutput)
        memcpy(fc + fragment.blendFactor, factor.factor, sizeof(factor.factor));
    m_key = key;
    m_keyValid = true;
    m_vertexConstants = draw.vertexConstants;
    m_fragmentConstants = draw.fragmentConstants;
    return true;
}

// A native draw: its state with the alpha test elision and the blend factor resolution.
void Resolver::nativeDraw(render::Frame& f, const NativeDrawRecord& r)
{
    render::DrawCall& d = f.draws[r.draw];
    d.state = r.state;
    mapView(d.state);
    const float* vc = d.vertexConstants != render::NoConstants ? f.constants + d.vertexConstants : m_vertexRegisters;
    const BlendFactorDraw factor = finish(d.state, r.test, r.blendOp, r.blendFactor, r.vertexStorage, d, vc, true);
    if (d.state.factorOutput && d.fragmentConstants != render::NoConstants)
        memcpy(f.constants + d.fragmentConstants
                   + render::fragmentProgram(render::FragmentProgram(d.state.fragmentProgram)).blendFactor,
               factor.factor, sizeof(factor.factor));
}

EffectSource Resolver::compactSource(const CompactMirror& m, const CompactDrawRecord& r) const
{
    EffectSource source;
    source.state = m.state;
    memcpy(source.textures, m.textures, sizeof(source.textures));
    source.vertexRegisters = m.vertex;
    source.pixelRegisters = m.pixel;
    source.programs = r.programs;
    source.layout = r.layout;
    source.primitive = r.primitive;
    return source;
}

void Resolver::compactKey(const EffectSource& source, CompactStateKey& key, uint32_t fixedVersion)
{
    memset(&key, 0, sizeof(key));
    key.fixedVersion = fixedVersion;
    key.programs = source.programs;
    key.layout = source.layout;
    key.primitive = source.primitive;
    const uint8_t bias = render::vertexProgram(render::VertexProgram(source.programs.vertexProgram)).biasRegister;
    if (bias != render::NoBias)
        memcpy(&key.bias, source.vertexRegisters + 4 * bias, 4);
    memcpy(key.textures, source.textures, sizeof(key.textures));
}

void Resolver::blockKeys(const CompactMirror& m, const render::DrawState& state, const CompactState& built,
                         const BlendFactorDraw& factor, CompactBlockKeys& keys)
{
    const DWORD* rs = m.state->renderStates;
    const render::VertexProgramInfo& vinfo = render::vertexProgram(render::VertexProgram(state.vertexProgram));
    const render::FragmentProgramInfo& fragment =
        render::fragmentProgram(render::FragmentProgram(state.fragmentProgram));
    const bool fog = effectFog(state);
    const DWORD fogEnable = fog && rs[D3DRS_FOGENABLE] ? 1 : 0;
    const DWORD fogColor = fog ? rs[D3DRS_FOGCOLOR] : 0;
    const bool vertexFog = (vinfo.flags & render::ProgramFog) != 0;
    memset(&keys, 0, sizeof(keys));
    keys.vertex[0] = m.vertexVersion;
    keys.vertex[1] = vinfo.pixelRegisters ? m.pixelVersion : 0;
    keys.vertex[2] = state.vertexProgram;
    keys.vertex[3] = vertexFog ? fogEnable : 0;
    keys.vertex[4] = vertexFog ? fogColor : 0;
    keys.fragment[0] = m.pixelVersion;
    keys.fragment[1] = state.fragmentProgram;
    memcpy(&keys.fragment[2], built.test, 8);
    keys.fragment[4] = fragment.projOffset ? m.state->stageStates[0][D3DTSS_TEXTURETRANSFORMFLAGS] : 0;
    const uintptr_t volume = fragment.volumeOffset ? uintptr_t(built.volume) : 0;
    const uintptr_t volume2 = fragment.volumeOffset2 ? uintptr_t(built.volume2) : 0;
    keys.fragment[5] = uint32_t(volume);
    keys.fragment[6] = uint32_t(uint64_t(volume) >> 32);
    keys.fragment[7] = uint32_t(volume2);
    keys.fragment[8] = uint32_t(uint64_t(volume2) >> 32);
    keys.fragment[9] = (fragment.fogOffset ? fogEnable : 0) | uint32_t(state.factorOutput) << 8;
    keys.fragment[10] = fragment.fogOffset ? fogColor : 0;
    if (state.factorOutput)
        memcpy(&keys.fragment[11], factor.factor, sizeof(factor.factor));
}

void Resolver::compactBlocks(const EffectSource& source, const render::DrawState& state, const CompactState& built,
                             const BlendFactorDraw& factor, float* vc, float* fc)
{
    effectConstants(source, state, built.test, built.volume, built.volume2, vc, fc);
    const render::FragmentProgramInfo& fragment =
        render::fragmentProgram(render::FragmentProgram(state.fragmentProgram));
    if (fc && fragment.constantFloats >= 2)
    {
        fc[0] = built.test[0];
        fc[1] = built.test[1];
    }
    if (fc && state.factorOutput)
        memcpy(fc + fragment.blendFactor, factor.factor, sizeof(factor.factor));
}

// A compact draw: the state as the effect path resolves it, the blocks rebuilt only when what they are made of
// changed (each on its own). False when the constant arena is full.
bool Resolver::compactDraw(render::Frame& f, const CompactDrawRecord& r)
{
    render::DrawCall& d = f.draws[r.draw];
    const EffectSource source = compactSource(m_main, r);
    CompactStateKey key;
    compactKey(source, key, m_fixedVersion);
    if (!m_compactKeyValid || memcmp(&key, &m_compactKey, sizeof(key)) != 0)
    {
        effectState(source, m_compactBuilt.state, m_compactBuilt.test, &m_compactBuilt.volume,
                    &m_compactBuilt.volume2);
        m_compactKey = key;
        m_compactKeyValid = true;
    }
    d.state = m_compactBuilt.state;
    mapView(d.state);
    const DWORD* rs = m_state.renderStates;
    const BlendFactorDraw factor = finish(d.state, m_compactBuilt.test, rs[D3DRS_BLENDOP], rs[D3DRS_BLENDFACTOR],
                                          r.vertexStorage, d, m_vertexRegisters, true);
    CompactBlockKeys keys;
    blockKeys(m_main, d.state, m_compactBuilt, factor, keys);
    const uint32_t vertexFloats = render::vertexProgram(render::VertexProgram(d.state.vertexProgram)).constantFloats;
    const uint32_t fragmentFloats =
        render::fragmentProgram(render::FragmentProgram(d.state.fragmentProgram)).constantFloats;
    const bool vertexKept = m_vertexBlockValid && memcmp(keys.vertex, m_blockKeys.vertex, sizeof(keys.vertex)) == 0;
    const bool fragmentKept =
        m_fragmentBlockValid && memcmp(keys.fragment, m_blockKeys.fragment, sizeof(keys.fragment)) == 0;
    float* vc = nullptr;
    float* fc = nullptr;
    if (!vertexKept)
    {
        m_vertexBlockValid = false;
        m_compactVertex = render::NoConstants;
        if (vertexFloats && !(vc = render::allocateConstants(f, vertexFloats, &m_compactVertex)))
            return false;
        memcpy(m_blockKeys.vertex, keys.vertex, sizeof(keys.vertex));
        m_vertexBlockValid = true;
    }
    if (!fragmentKept)
    {
        m_fragmentBlockValid = false;
        m_compactFragment = render::NoConstants;
        if (fragmentFloats && !(fc = render::allocateConstants(f, fragmentFloats, &m_compactFragment)))
            return false;
        memcpy(m_blockKeys.fragment, keys.fragment, sizeof(keys.fragment));
        m_fragmentBlockValid = true;
    }
    if (vc || fc)
        compactBlocks(source, d.state, m_compactBuilt, factor, vc, fc);
    d.vertexConstants = m_compactVertex;
    d.fragmentConstants = m_compactFragment;
    return true;
}

#if NFSC_RENDER_CHECK
struct StateField
{
    const char* name;
    uint16_t    offset, size;
};

#define STATE_FIELD(member) { #member, uint16_t(offsetof(render::DrawState, member)), \
                              uint16_t(sizeof(render::DrawState::member)) }

const StateField s_stateFields[] = {
    STATE_FIELD(textures), STATE_FIELD(samplers), STATE_FIELD(vertexProgram), STATE_FIELD(fragmentProgram),
    STATE_FIELD(layout), STATE_FIELD(primitive), STATE_FIELD(blendEnable), STATE_FIELD(srcBlend),
    STATE_FIELD(dstBlend), STATE_FIELD(colorMask), STATE_FIELD(alphaTest), STATE_FIELD(depthEnable),
    STATE_FIELD(depthWrite), STATE_FIELD(depthFunc), STATE_FIELD(cullMode), STATE_FIELD(factorOutput),
    STATE_FIELD(view),
};

// Index of the first float that differs in bits, or count.
uint32_t firstDifference(const float* a, const float* b, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
    {
        if (memcmp(a + i, b + i, 4) != 0)
            return i;
    }
    return count;
}

void Resolver::compareDraw(render::Frame& f, uint32_t draw, const render::DrawCall& probe, const float* vc,
                           uint32_t probeVertex, const float* fc, uint32_t probeFragment, CheckCounts& counts,
                           const char* what)
{
    ++counts.draws;
    const bool report = m_checkReported < 32;
    if (draw >= f.drawCount)
    {
        ++counts.missing;
        if (report)
        {
            ++m_checkReported;
            pf::logInfo("render check: frame %u %s draw for index %u: no translated draw", f.index, what, draw);
        }
        return;
    }
    const render::DrawCall& d = f.draws[draw];
    bool differs = false;
    if (memcmp(&probe.state, &d.state, sizeof(d.state)) != 0)
    {
        ++counts.state;
        differs = true;
        for (const StateField& field : s_stateFields)
        {
            const uint8_t* a = reinterpret_cast<const uint8_t*>(&probe.state) + field.offset;
            const uint8_t* b = reinterpret_cast<const uint8_t*>(&d.state) + field.offset;
            for (uint32_t i = 0; report && i < field.size; ++i)
            {
                if (a[i] != b[i])
                {
                    pf::logInfo("render check: frame %u draw %u: %s state %s byte %u: 0x%02x translated 0x%02x",
                                f.index, draw, what, field.name, i, a[i], b[i]);
                    break;
                }
            }
        }
    }
    if (probe.vertices != d.vertices || probe.indices != d.indices || probe.count != d.count
        || probe.vertexCount != d.vertexCount)
    {
        ++counts.geometry;
        differs = true;
        if (report)
            pf::logInfo("render check: frame %u draw %u: %s geometry %p %p %u %u translated %p %p %u %u", f.index,
                        draw, what, probe.vertices, static_cast<const void*>(probe.indices), probe.count,
                        probe.vertexCount, d.vertices, static_cast<const void*>(d.indices), d.count, d.vertexCount);
    }
    const uint32_t vertexFloats = render::vertexProgram(render::VertexProgram(d.state.vertexProgram)).constantFloats;
    const uint32_t fragmentFloats =
        render::fragmentProgram(render::FragmentProgram(d.state.fragmentProgram)).constantFloats;
    const float* tv = d.vertexConstants != render::NoConstants ? f.constants + d.vertexConstants : nullptr;
    const float* tf = d.fragmentConstants != render::NoConstants ? f.constants + d.fragmentConstants : nullptr;
    const uint32_t vi = probeVertex != vertexFloats || (vertexFloats && !tv) ? 0
                      : firstDifference(vc, tv, vertexFloats);
    if (vi < vertexFloats || probeVertex != vertexFloats)
    {
        ++counts.vertex;
        differs = true;
        if (report)
            pf::logInfo("render check: frame %u draw %u: %s vertex constants (%u floats, translated %u) float %u: "
                        "0x%08x translated 0x%08x", f.index, draw, what, probeVertex, vertexFloats, vi,
                        vi < probeVertex ? reinterpret_cast<const uint32_t*>(vc)[vi] : 0,
                        tv && vi < vertexFloats ? reinterpret_cast<const uint32_t*>(tv)[vi] : 0);
    }
    const uint32_t fi = probeFragment != fragmentFloats || (fragmentFloats && !tf) ? 0
                      : firstDifference(fc, tf, fragmentFloats);
    if (fi < fragmentFloats || probeFragment != fragmentFloats)
    {
        ++counts.fragment;
        differs = true;
        if (report)
            pf::logInfo("render check: frame %u draw %u: %s fragment constants (%u floats, translated %u) float %u: "
                        "0x%08x translated 0x%08x", f.index, draw, what, probeFragment, fragmentFloats, fi,
                        fi < probeFragment ? reinterpret_cast<const uint32_t*>(fc)[fi] : 0,
                        tf && fi < fragmentFloats ? reinterpret_cast<const uint32_t*>(tf)[fi] : 0);
    }
    if (differs && report)
        ++m_checkReported;
}

// The native draw against the translated path's draw at the same index.
void Resolver::nativeCheck(render::Frame& f, const NativeCheckRecord& r, const float* constants)
{
    render::DrawCall probe = {};
    if (r.native.draw < f.drawCount)
        probe = f.draws[r.native.draw];
    probe.state = r.native.state;
    probe.vertices = r.vertices;
    probe.indices = r.indices;
    probe.count = r.count;
    probe.vertexCount = r.vertexCount;
    const float* vc = constants;
    const float* fc = constants + r.vertexFloats;
    finish(probe.state, r.native.test, r.native.blendOp, r.native.blendFactor, r.native.vertexStorage, probe,
           r.vertexFloats ? vc : m_vertexRegisters, false);
    compareDraw(f, r.native.draw, probe, vc, r.vertexFloats, fc, r.fragmentFloats, m_check, "native");
}

void Resolver::compactCheckBegin()
{
    m_shadowState = m_state;
    memcpy(m_shadowVertex, m_vertexRegisters, sizeof(m_shadowVertex));
    memcpy(m_shadowPixel, m_pixelRegisters, sizeof(m_shadowPixel));
    memset(m_shadow.textures, 0, sizeof(m_shadow.textures));
    memset(m_shadow.undoBits, 0, sizeof(m_shadow.undoBits));
    m_shadow.undoCount = 0;
    ++m_shadowFixed;
    ++m_shadowConstant;
    ++m_shadow.vertexVersion;
    ++m_shadow.pixelVersion;
    m_shadowOpen = true;
}

// A shadow's compact draw built as a production one would be, compared with the translated draw; where the keys
// say the last state or blocks are kept, the kept ones are compared with the new ones.
void Resolver::compactCheck(render::Frame& f, const CompactCheckRecord& r, const uint32_t* tail)
{
    m_shadow.apply(r.compact, tail);
    if (!m_shadowOpen || r.compact.draw == NoDraw)
        return;
    const EffectSource source = compactSource(m_shadow, r.compact);
    CompactStateKey key;
    compactKey(source, key, m_shadowFixed);
    CompactState built;
    effectState(source, built.state, built.test, &built.volume, &built.volume2);
    if (m_shadowKeyValid && memcmp(&key, &m_shadowKey, sizeof(key)) == 0)
    {
        ++m_compactCheck.stateKept;
        if (memcmp(&built.state, &m_shadowBuilt.state, sizeof(built.state)) != 0
            || memcmp(built.test, m_shadowBuilt.test, sizeof(built.test)) != 0 || built.volume != m_shadowBuilt.volume
            || built.volume2 != m_shadowBuilt.volume2)
            ++m_compactCheck.stateKeptDiffer;
    }
    m_shadowKey = key;
    m_shadowKeyValid = true;
    m_shadowBuilt = built;
    render::DrawCall probe = {};
    if (r.compact.draw < f.drawCount)
        probe = f.draws[r.compact.draw];
    probe.state = built.state;
    probe.vertices = r.vertices;
    probe.indices = r.indices;
    probe.count = r.count;
    probe.vertexCount = r.vertexCount;
    const DWORD* rs = m_shadowState.renderStates;
    const BlendFactorDraw factor = finish(probe.state, built.test, rs[D3DRS_BLENDOP], rs[D3DRS_BLENDFACTOR],
                                          r.compact.vertexStorage, probe, m_shadowVertex, false);
    const uint32_t vertexFloats =
        render::vertexProgram(render::VertexProgram(probe.state.vertexProgram)).constantFloats;
    const uint32_t fragmentFloats =
        render::fragmentProgram(render::FragmentProgram(probe.state.fragmentProgram)).constantFloats;
    std::vector<float> vc(vertexFloats), fc(fragmentFloats);
    compactBlocks(source, probe.state, built, factor, vertexFloats ? vc.data() : nullptr,
                  fragmentFloats ? fc.data() : nullptr);
    CompactBlockKeys keys;
    blockKeys(m_shadow, probe.state, built, factor, keys);
    if (m_shadowBlocksValid && memcmp(keys.vertex, m_shadowBlockKeys.vertex, sizeof(keys.vertex)) == 0)
    {
        ++m_compactCheck.vertexKept;
        if (vc != m_shadowVertexBlock)
            ++m_compactCheck.vertexKeptDiffer;
    }
    if (m_shadowBlocksValid && memcmp(keys.fragment, m_shadowBlockKeys.fragment, sizeof(keys.fragment)) == 0)
    {
        ++m_compactCheck.fragmentKept;
        if (fc != m_shadowFragmentBlock)
            ++m_compactCheck.fragmentKeptDiffer;
    }
    m_shadowBlockKeys = keys;
    m_shadowBlocksValid = true;
    m_shadowVertexBlock = vc;
    m_shadowFragmentBlock = fc;
    compareDraw(f, r.compact.draw, probe, vc.data(), vertexFloats, fc.data(), fragmentFloats, m_compactCounts,
                "compact");
}

// The shadow mirror as a production run's end leaves it (state words the technique saves undone, the others as the
// run left them, the registers as written) against the translated path's.
void Resolver::compactCheckEnd(const native::Pass* pass, bool valid)
{
    if (!m_shadowOpen)
        return;
    m_shadowOpen = false;
    if (!valid || !pass)
    {
        ++m_compactCheck.abandoned;
        return;
    }
    ++m_compactCheck.ends;
    DWORD* words = reinterpret_cast<DWORD*>(&m_shadowState);
    for (uint32_t k = 0; k < m_shadow.undoCount; ++k)
    {
        const uint32_t word = m_shadow.undoWords[k];
        bool saved;
        if (word < 256)
            saved = pass->savedRender[word] != 0;
        else if (word < 256 + MaxStages * D3DTSS_COUNT)
            saved = pass->savedStage[(word - 256) / D3DTSS_COUNT][(word - 256) % D3DTSS_COUNT] != 0;
        else
            saved = pass->savedSampler[(word - 256 - MaxStages * D3DTSS_COUNT) / MaxSamplerStates]
                                      [(word - 256 - MaxStages * D3DTSS_COUNT) % MaxSamplerStates] != 0;
        if (saved)
            words[word] = m_shadow.undoValues[k];
    }
    m_shadow.undoCount = 0;
    memset(m_shadow.undoBits, 0, sizeof(m_shadow.undoBits));
    const DWORD* main = reinterpret_cast<const DWORD*>(&m_state);
    uint32_t differ = 0, first = CompactStateWords;
    for (uint32_t w = 0; w < CompactStateWords; ++w)
    {
        if (words[w] == main[w])
            continue;
        if (!differ)
            first = w;
        ++differ;
    }
    // The first register of each bank that differs (the bank's size when none).
    const auto firstRegister = [](const float* a, const float* b, uint32_t registers) {
        uint32_t r = 0;
        while (r < registers && sameWords(a + 4 * r, b + 4 * r, 4))
            ++r;
        return r;
    };
    const uint32_t vr = firstRegister(m_shadowVertex, m_vertexRegisters, Device::VertexFloatConstants);
    const uint32_t pr = firstRegister(m_shadowPixel, m_pixelRegisters, Device::PixelFloatConstants);
    const bool vertexDiffer = vr < Device::VertexFloatConstants, pixelDiffer = pr < Device::PixelFloatConstants;
    if (!differ && !vertexDiffer && !pixelDiffer)
        return;
    ++m_compactCheck.endsDiffer;
    if (m_checkReported >= 32)
        return;
    ++m_checkReported;
    pf::logInfo("render check: compact end: %u state words differ (first %u: 0x%08x translated 0x%08x)", differ, first,
                first < CompactStateWords ? words[first] : 0, first < CompactStateWords ? main[first] : 0);
    for (int pixel = 0; pixel < 2; ++pixel)
    {
        const uint32_t r = pixel ? pr : vr;
        if (r == (pixel ? Device::PixelFloatConstants : Device::VertexFloatConstants))
            continue;
        uint32_t a[4], b[4];
        memcpy(a, (pixel ? m_shadowPixel : m_shadowVertex) + 4 * r, sizeof(a));
        memcpy(b, (pixel ? m_pixelRegisters : m_vertexRegisters) + 4 * r, sizeof(b));
        pf::logInfo("render check: compact end: %s register %u: %08x %08x %08x %08x translated %08x %08x %08x %08x",
                    pixel ? "pixel" : "vertex", r, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
    }
}
#endif

void Resolver::resolve(render::Frame& f)
{
    m_keyValid = false;
    m_compactKeyValid = false;
    m_vertexBlockValid = m_fragmentBlockValid = false;
    for (uint32_t& index : m_viewIndex)
        index = render::MaxViews;
    memset(m_viewSlot, 0xff, sizeof(m_viewSlot));
    bool full = false;
    const uint32_t* w = f.commands;
    const uint32_t* end = w + f.commandCount;
    while (w < end)
    {
        const uint32_t header = *w++;
        const uint32_t a = (header >> 8) & 0xff, b = header >> 16;
        switch (Command(header & 0xff))
        {
        case CmdRenderState:
            m_state.renderStates[header >> 8 & 0xff] = *w++;
            ++m_fixedVersion;
            break;
        case CmdStageState:
            m_state.stageStates[a & 7][b < 33 ? b : 0] = *w++;
            ++m_fixedVersion;
            break;
        case CmdSamplerState:
            m_state.samplerStates[a & 15][b < 14 ? b : 0] = *w++;
            ++m_fixedVersion;
            break;
        case CmdTransform:
            memcpy(&m_state.transforms[a < TransformCount ? a : 0], w, sizeof(D3DMATRIX));
            w += 16;
            ++m_fixedVersion;
            break;
        case CmdViewport:
            memcpy(&m_state.viewport, w, sizeof(D3DVIEWPORT9));
            w += sizeof(D3DVIEWPORT9) / 4;
            ++m_fixedVersion;
            break;
        case CmdFixedState:
            memcpy(&m_state, w, sizeof(FixedState));
            w += sizeof(FixedState) / 4;
            ++m_fixedVersion;
            break;
        case CmdConstants:
        {
            const uint32_t count = w[0];
            float* bank = (a & 1) ? m_pixelRegisters : m_vertexRegisters;
            const uint32_t registers = (a & 1) ? Device::PixelFloatConstants : Device::VertexFloatConstants;
            if (b <= registers && count <= registers - b)
                memcpy(bank + 4 * b, w + 1, 16 * count);
            w += 1 + 4 * count;
            ++m_constantVersion;
            ++*((a & 1) ? &m_main.pixelVersion : &m_main.vertexVersion);
            break;
        }
        case CmdDraw:
        {
            DrawRecord r;
            memcpy(&r, w, sizeof(r));
            w += sizeof(r) / 4;
            render::DrawCall& d = f.draws[r.draw];
            if (!full && !fillState(f, r, d))
            {
                pf::logError("d3d9: frame %u: constant arena full, draws dropped", f.index);
                full = true;
            }
            if (full)
            {
                memset(&d.state, 0, sizeof(d.state));
                d.count = 0;
            }
            break;
        }
        case CmdNativeDraw:
        {
            NativeDrawRecord r;
            memcpy(&r, w, sizeof(r));
            w += sizeof(r) / 4;
            nativeDraw(f, r);
            break;
        }
        case CmdNativeCheck:
        {
            NativeCheckRecord r;
            memcpy(&r, w, sizeof(r));
            w += sizeof(r) / 4;
#if NFSC_RENDER_CHECK
            nativeCheck(f, r, reinterpret_cast<const float*>(w));
#endif
            w += r.vertexFloats + r.fragmentFloats;
            break;
        }
        case CmdCompactBegin:
#if NFSC_RENDER_CHECK
            if (a & CompactCheck)
                compactCheckBegin();
#endif
            break;
        case CmdCompactDraw:
        {
            if (a & CompactCheck)
            {
                CompactCheckRecord r;
                memcpy(&r, w, sizeof(r));
                w += sizeof(r) / 4;
#if NFSC_RENDER_CHECK
                compactCheck(f, r, w);
#endif
                w += (r.compact.textures ? CompactTextureWords : 0) + 2 * r.compact.states;
                for (uint32_t i = 0; i < r.compact.ranges; ++i)
                    w += 1 + 4 * (*w & 0xffff);
                break;
            }
            CompactDrawRecord r;
            memcpy(&r, w, sizeof(r));
            w = m_main.apply(r, w + sizeof(r) / 4);
            if (r.draw == NoDraw)
                break;
            if (!full && !compactDraw(f, r))
            {
                pf::logError("d3d9: frame %u: constant arena full, draws dropped", f.index);
                full = true;
            }
            if (full)
            {
                memset(&f.draws[r.draw].state, 0, sizeof(render::DrawState));
                f.draws[r.draw].count = 0;
            }
            break;
        }
        case CmdCompactEnd:
            if (a & CompactCheck)
            {
#if NFSC_RENDER_CHECK
                const native::Pass* pass;
                memcpy(&pass, w, sizeof(pass));
                compactCheckEnd(pass, (a & CompactValid) != 0);
#endif
                w += sizeof(void*) / 4;
                break;
            }
            m_main.undo();
            break;
        case CmdView:
        {
            uint32_t offset = 0;
            float* block = f.viewCount < render::MaxViews
                         ? render::allocateConstants(f, render::ViewRegisters * 4, &offset) : nullptr;
            if (a < ViewSlots)
                m_viewIndex[a] = block ? f.viewCount : render::MaxViews;
            if (block)
            {
                memcpy(block, w, render::ViewRegisters * 16);
                m_viewSlot[f.viewCount] = uint8_t(a < ViewSlots ? a : 0xff);
                f.views[f.viewCount++] = offset;
            }
            w += render::ViewRegisters * 4;
            break;
        }
        case CmdEnvCapture:
            w = envcache::capture(f, w, m_viewSlot);
            break;
        default:
            pf::fatal("d3d9: frame %u: bad command 0x%08x", f.index, header);
        }
    }
#if NFSC_RENDER_CHECK
    if (++m_checkFrames % 600 == 0)
        pf::logInfo("render check: native draws: %llu compared, state %llu, geometry %llu, vertex constants %llu, "
                    "fragment constants %llu differ, %llu without a translated draw",
                    static_cast<unsigned long long>(m_check.draws), static_cast<unsigned long long>(m_check.state),
                    static_cast<unsigned long long>(m_check.geometry), static_cast<unsigned long long>(m_check.vertex),
                    static_cast<unsigned long long>(m_check.fragment),
                    static_cast<unsigned long long>(m_check.missing));
    if (m_checkFrames % 600 == 0)
    {
        auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        const CheckCounts& c = m_compactCounts;
        const CompactCheckCounts& k = m_compactCheck;
        pf::logInfo("render check: compact draws: %llu compared, state %llu, geometry %llu, vertex constants %llu, "
                    "fragment constants %llu differ, %llu without a translated draw; kept: state %llu (%llu differ), "
                    "vertex blocks %llu (%llu differ), fragment blocks %llu (%llu differ); ends %llu checked, %llu "
                    "differ, %llu runs not followed", u(c.draws), u(c.state), u(c.geometry), u(c.vertex),
                    u(c.fragment), u(c.missing), u(k.stateKept), u(k.stateKeptDiffer), u(k.vertexKept),
                    u(k.vertexKeptDiffer), u(k.fragmentKept), u(k.fragmentKeptDiffer), u(k.ends), u(k.endsDiffer),
                    u(k.abandoned));
    }
#endif
    if (pf::perf::enabled() && ++m_alphaFrames == 300)
    {
        char line[256];
        int length = snprintf(line, sizeof(line), "perf: alpha-tested draws per frame:");
        for (uint32_t i = 0; i < AlphaResultCount && length > 0 && length < int(sizeof(line)); ++i)
            length += snprintf(line + length, sizeof(line) - length, " %s %.1f", s_alphaNames[i],
                               double(m_alphaCounts[i]) / m_alphaFrames);
        const pf::LogDefer deferred;
        pf::logInfo("%s", line);
        m_alphaFrames = 0;
        memset(m_alphaCounts, 0, sizeof(m_alphaCounts));
    }
    s_resolved.store(f.index, std::memory_order_release);
}

}

void Stream::grow(uint32_t words)
{
    // A quarter more at a time, in 64 KB steps: the streams of the frames in flight stay near the largest frame.
    uint32_t capacity = this->capacity ? this->capacity : 64 * 1024;
    while (capacity < size + words)
        capacity += capacity / 4;
    capacity = (capacity + 0x3fffu) & ~0x3fffu;
    uint32_t* grown = static_cast<uint32_t*>(realloc(data, capacity * 4));
    if (!grown)
        pf::fatal("d3d9: out of memory for a %u KB frame recording", capacity / 256);
    data = grown;
    this->capacity = capacity;
}

Stream& frameStream(uint32_t frameIndex)
{
    if (frameIndex > StreamCount && s_resolved.load(std::memory_order_acquire) < frameIndex - StreamCount)
        pf::fatal("d3d9: frame %u begun before frame %u was resolved", frameIndex, frameIndex - StreamCount);
    Stream& s = s_streams[frameIndex % StreamCount];
    s.size = 0;
    return s;
}

void resolveFrame(render::Frame& frame)
{
    s_resolver.resolve(frame);
}

}}
