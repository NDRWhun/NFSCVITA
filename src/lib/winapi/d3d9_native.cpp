// Native renderer runs of effect passes (d3d9_native.h): the pass tables applied to a mirror of the device state and
// constant registers, draws built with the resolver's effect state and constant functions and recorded finished.

#include <winapi/d3d9_native.h>
#include <platform/config.h>
#include <platform/layers.h>
#include <platform/log.h>
#include <algorithm>
#include <cstring>

namespace win32 { namespace d3d9 { namespace native {

namespace
{

enum : uint8_t
{
    TypeBool = 1, TypeInt = 2, TypeFloat = 3
};

enum : DWORD
{
    D3DRS_FOGENABLE = 28, D3DRS_FOGCOLOR = 34, D3DRS_BLENDOP = 171, D3DRS_BLENDFACTOR = 193
};

// A parameter value as a float, as the effect layer converts it.
float slotFloat(const uint8_t* p, uint8_t type)
{
    if (type == TypeFloat)
    {
        float f;
        memcpy(&f, p, 4);
        return f;
    }
    int32_t i;
    memcpy(&i, p, 4);
    return type == TypeBool ? (i ? 1.0f : 0.0f) : float(i);
}

uint32_t floatBits(float f)
{
    uint32_t bits;
    memcpy(&bits, &f, 4);
    return bits;
}

bool textureKind(const Object* object)
{
    return object->kind() == KindTexture || object->kind() == KindCubeTexture || object->kind() == KindVolumeTexture;
}

enum : uint32_t
{
    StageWords = offsetof(FixedState, stageStates) / 4,
    SamplerWords = offsetof(FixedState, samplerStates) / 4
};

// Runs take only the device state words and registers written since the last run, unless native_sync=0.
bool deltaSync()
{
    static const bool s_delta = pf::Config::getBool("native_sync", true);
    return s_delta;
}

// Production runs write a draw's new constant blocks into the frame directly, unless native_blocks=0.
bool directBlocks()
{
    static const bool s_direct = pf::Config::getBool("native_blocks", true);
    return s_direct;
}

// A run's draw takes the previous draw's effect state when nothing it is made of changed, unless native_reuse=0.
bool stateReuse()
{
    static const bool s_reuse = pf::Config::getBool("native_reuse", true);
    return s_reuse;
}

// A run end's state writes, made on the device.
struct DeviceWrites
{
    Device*             device;
    WinApplication*     app;
    x86::CPU&           cpu;

    void render(DWORD state, DWORD value) { device->SetRenderState(app, cpu, state, value); }
    void stage(DWORD stage, DWORD type, DWORD value) { device->SetTextureStageState(app, cpu, stage, type, value); }
    void sampler(DWORD sampler, DWORD type, DWORD value) { device->SetSamplerState(app, cpu, sampler, type, value); }
    void texture(DWORD sampler, Object* texture) { device->SetTexture(app, cpu, sampler, texture); }
};

#if NFSC_RENDER_CHECK
// A run end's state writes, listed.
struct ListedWrites
{
    std::vector<uintptr_t> calls;

    void add(uintptr_t kind, uintptr_t a, uintptr_t b, uintptr_t value)
    {
        calls.insert(calls.end(), { kind, a, b, value });
    }
    void render(DWORD state, DWORD value) { add(0, state, 0, value); }
    void stage(DWORD stage, DWORD type, DWORD value) { add(1, stage, type, value); }
    void sampler(DWORD sampler, DWORD type, DWORD value) { add(2, sampler, type, value); }
    void texture(DWORD sampler, Object* texture) { add(3, sampler, 0, uintptr_t(texture)); }
};
#endif

}

DWORD Run::value(const PassState& s) const
{
    if (s.source == SourceLiteral)
        return s.value;
    DWORD raw;
    memcpy(&raw, s.slot, 4);
    if (s.source == SourceRaw)
        return raw;
    const float f = slotFloat(s.slot, s.slotType);
    if (s.valueType == TypeFloat)
        return floatBits(f);
    return s.valueType == TypeBool ? (f != 0.0f ? 1 : 0) : DWORD(int32_t(f));
}

void Run::applyState(const PassState& s)
{
    const DWORD v = value(s);
    switch (s.target)
    {
    case TargetRender:
        if (s.type < MaxRenderStates && m_state.renderStates[s.type] != v)
        {
            m_state.renderStates[s.type] = v;
            touch(s.type);
        }
        break;
    case TargetStage:
        if (s.index < MaxStages && s.type < D3DTSS_COUNT && m_state.stageStates[s.index][s.type] != v)
        {
            m_state.stageStates[s.index][s.type] = v;
            touch(StageWords + s.index * D3DTSS_COUNT + s.type);
        }
        break;
    case TargetSampler:
        if (s.index < MaxSamplerStages && s.type < MaxSamplerStates && m_state.samplerStates[s.index][s.type] != v)
        {
            m_state.samplerStates[s.index][s.type] = v;
            touch(SamplerWords + s.index * MaxSamplerStates + s.type);
        }
        break;
    default:
    {
        if (s.index >= MaxSamplerStages)
            break;
        Object* object = v ? lookup(v) : nullptr;
        if (!object || textureKind(object))
            m_state.textures[s.index] = object;
        break;
    }
    }
}

bool Run::held(const PassConstant& c) const
{
    const uint64_t* stamps = (c.pixel ? m_pixelStamps : m_vertexStamps) + c.first;
    for (uint32_t i = 0; i < c.count; ++i)
    {
        if (stamps[i] != c.stamp)
            return false;
    }
    return true;
}

void Run::checkHeld() const
{
    for (const PassConstant& c : m_pass->constants)
    {
        if (!c.stamp || c.written != *c.version || !held(c))
            continue;
        float scratch[4 * 256];
        const float* values = nativeRegisters(c, scratch);
        const float* bank = (c.pixel ? m_pixel : m_vertex) + 4 * c.first;
        sameChecked(sameWords(bank, values, 4 * c.count), true, c.pixel, c.first, c.count);
    }
}

// As the effect layer's upload: skipped while the parameter is unchanged and the registers still hold it.
void Run::upload(PassConstant& c)
{
    if (c.stamp && c.written == *c.version && held(c))
        return;
    c.written = *c.version;
    pf::layers::count(pf::layers::CountRunUploads);
    const uint32_t registers = c.pixel ? Device::PixelFloatConstants : Device::VertexFloatConstants;
    if (c.first > registers || c.count > registers - c.first)
    {
        c.stamp = 0;
        return;
    }
    float scratch[4 * 256];
    c.stamp = store(c, nativeRegisters(c, scratch));
}

uint64_t Run::store(const PassConstant& c, const float* values)
{
    float* bank = c.pixel ? m_pixel : m_vertex;
    uint64_t* stamps = (c.pixel ? m_pixelStamps : m_vertexStamps) + c.first;
    const uint64_t stamp = ++m_stamp;
    for (uint32_t i = 0; i < c.count; ++i)
        stamps[i] = stamp;
    // The next compact draw sends the registers from the first to the last whose bits change.
    float* const at = bank + 4 * c.first;
    uint32_t changedBegin = 0, changedEnd = c.count;
    while (changedBegin < changedEnd && sameWords(at + 4 * changedBegin, values + 4 * changedBegin, 4))
        ++changedBegin;
    while (changedEnd > changedBegin && sameWords(at + 4 * (changedEnd - 1), values + 4 * (changedEnd - 1), 4))
        --changedEnd;
    copyRegisters(at, values, c.count);
    const auto widen = [](uint32_t* dirty, uint32_t first, uint32_t end) {
        if (dirty[0] == dirty[1])
        {
            dirty[0] = first;
            dirty[1] = end;
        }
        else
        {
            dirty[0] = std::min(dirty[0], first);
            dirty[1] = std::max(dirty[1], end);
        }
    };
    widen(m_dirty[c.pixel ? 1 : 0], c.first, uint32_t(c.first + c.count));
    if (changedBegin < changedEnd)
        widen(m_drawDirty[c.pixel ? 1 : 0], c.first + changedBegin, c.first + changedEnd);
    ++m_generation;
    return stamp;
}

bool Run::setDirect(const void* owner, x86::reg32 handle, const float* values, bool matrix)
{
    if (!m_direct || !m_passBegun || owner != m_pass->owner)
        return false;
    const std::vector<DirectParam>& list = m_pass->direct;
    for (uint32_t i = 0; i < list.size(); ++i)
    {
        const DirectParam& d = list[i];
        if (d.handle != handle)
            continue;
        if ((d.kind == DirectVector) == matrix)
            return false;
        memcpy(m_pendingValues[i], values, matrix ? 64 : 16);
        m_pendingMask |= 1u << i;
        m_uncommitted |= 1u << i;
        return true;
    }
    return false;
}

// The registers of the direct parameters set since the last commit, as the upload takes them from the storage
// their setters would have written.
void Run::commitDirect()
{
    for (uint32_t bits = m_uncommitted; bits; bits &= bits - 1)
    {
        const uint32_t i = uint32_t(__builtin_ctz(bits));
        const DirectParam& d = m_pass->direct[i];
        float stored[16], transposed[16];
        if (d.kind == DirectColumns)
            transposeWords(stored, m_pendingValues[i]);
        else
            memcpy(stored, m_pendingValues[i], sizeof(stored));
        for (uint8_t t = 0; t < d.targets; ++t)
        {
            PassConstant& c = m_pass->constants[d.constant[t]];
            const uint32_t registers = c.pixel ? Device::PixelFloatConstants : Device::VertexFloatConstants;
            if (c.first > registers || c.count > registers - c.first)
                continue;
            if (d.transpose[t])
                transposeWords(transposed, stored);
            store(c, d.transpose[t] ? transposed : stored);
            c.stamp = 0;
        }
    }
    m_uncommitted = 0;
}

// The banks from the device's registers when the device wrote any since they were last in step: with delta only
// the registers it wrote, which then hold no upload of the run.
void Run::syncRegisters(bool delta)
{
    const uint32_t writes = m_device->constantWrites();
    if (m_synced && writes == m_constantSeen)
        return;
    if (delta && m_synced && writes - m_constantSeen <= Device::WriteLogSize)
    {
        for (uint32_t n = m_constantSeen; n != writes; ++n)
        {
            const Device::Written& w = m_device->constantWritten(n);
            const uint32_t first = w.first & 0x7fff;
            if (w.first & 0x8000)
            {
                copyRegisters(m_pixel + 4 * first, m_device->pixelConstantsF() + 4 * first, w.count);
                memset(m_pixelStamps + first, 0, sizeof(m_pixelStamps[0]) * w.count);
            }
            else
            {
                copyRegisters(m_vertex + 4 * first, m_device->vertexConstantsF() + 4 * first, w.count);
                memset(m_vertexStamps + first, 0, sizeof(m_vertexStamps[0]) * w.count);
            }
        }
    }
    else
    {
        memcpy(m_vertex, m_device->vertexConstantsF(), sizeof(m_vertex));
        memcpy(m_pixel, m_device->pixelConstantsF(), sizeof(m_pixel));
        memset(m_vertexStamps, 0, sizeof(m_vertexStamps));
        memset(m_pixelStamps, 0, sizeof(m_pixelStamps));
    }
    memset(m_dirty, 0, sizeof(m_dirty));
    m_synced = true;
    m_constantSeen = writes;
    ++m_generation;
}

// The mirror's fixed state from the device's: with delta only the words the device logged since and the words the
// last run wrote, else all of it.
void Run::syncState(bool delta)
{
    const uint32_t writes = m_device->stateWrites();
    DWORD* to = reinterpret_cast<DWORD*>(static_cast<FixedState*>(&m_state));
    const DWORD* from = reinterpret_cast<const DWORD*>(&m_device->fixedState());
    if (delta && writes - m_stateSeen <= Device::WriteLogSize)
    {
        for (uint32_t n = m_stateSeen; n != writes; ++n)
        {
            const Device::Written& w = m_device->stateWritten(n);
            memcpy(to + w.first, from + w.first, 4 * w.count);
        }
        for (uint32_t i = 0; i < sizeof(m_touched) / 4; ++i)
        {
            for (uint32_t bits = m_touched[i]; bits; bits &= bits - 1)
            {
                const uint32_t word = 32 * i + uint32_t(__builtin_ctz(bits));
                to[word] = from[word];
            }
        }
    }
    else
    {
        memcpy(to, from, sizeof(FixedState));
    }
    memset(m_touched, 0, sizeof(m_touched));
    m_stateSeen = writes;
}

void Run::begin(Device* device, Pass* pass, bool direct, bool compactCheck)
{
    const bool delta = deltaSync() && device == m_seen;
    if (device != m_device)
        m_synced = false;
    m_device = device;
    m_pass = pass;
    m_direct = direct && !pass->direct.empty();
    m_passBegun = false;
    m_pendingMask = m_uncommitted = 0;
    syncState(delta);
    ++m_stateChanges;
    m_seen = device;
    for (uint32_t i = 0; i < MaxSamplerStages; ++i)
        m_state.textures[i] = device->stageTexture(i);
    if (m_mode == Shadow)
        m_before = m_state;
    syncRegisters(delta);
    resetCompact();
    m_texturesSent = false;
    m_compactOpen = false;
#if NFSC_RENDER_CHECK
    m_compactCheck = m_mode == Shadow && compactCheck && device->compactCheckBegin();
    m_keptCompact.clear();
    ++m_syncs;
    if (memcmp(static_cast<const FixedState*>(&m_state), &device->fixedState(), sizeof(FixedState)) != 0
        || memcmp(m_vertex, device->vertexConstantsF(), sizeof(m_vertex)) != 0
        || memcmp(m_pixel, device->pixelConstantsF(), sizeof(m_pixel)) != 0)
    {
        if (m_syncsDiffer++ < 8)
            pf::logInfo("render check: native run start %llu: state or registers differ from the device's",
                        static_cast<unsigned long long>(m_syncs));
    }
#else
    RC_USE(compactCheck);
#endif
    m_kept.clear();
    m_keptFloats.clear();
}

void Run::beginPass()
{
    for (const PassOp& op : m_pass->apply)
    {
        if (op.kind == OpConstant)
            upload(m_pass->constants[op.index]);
        else
            applyState(m_pass->states[op.index]);
    }
    m_applied = changes();
    m_passBegun = true;
}

void Run::renderState(DWORD state, DWORD value)
{
    if (state < MaxRenderStates && m_state.renderStates[state] != value)
    {
        m_state.renderStates[state] = value;
        touch(state);
    }
}

void Run::samplerState(DWORD sampler, DWORD type, DWORD value)
{
    if (sampler < MaxSamplerStages && type < MaxSamplerStates && m_state.samplerStates[sampler][type] != value)
    {
        m_state.samplerStates[sampler][type] = value;
        touch(SamplerWords + sampler * MaxSamplerStates + type);
    }
}

void Run::commit()
{
    pf::layers::count(pf::layers::CountRunCommits);
    if (m_uncommitted)
        commitDirect();
    const uint32_t now = changes();
    if (m_applied == now)
        return;
    pf::layers::count(pf::layers::CountRunScans);
    pf::layers::count(pf::layers::CountRunOps, uint32_t(m_pass->commits.size()));
    const uint32_t since = m_applied;
    for (const PassOp& op : m_pass->commits)
    {
        if (*op.version <= since)
            continue;
        if (op.kind == OpConstant)
        {
            if (!m_direct || !m_pass->directConstant[op.index])
                upload(m_pass->constants[op.index]);
        }
        else
            applyState(m_pass->states[op.index]);
    }
    m_applied = now;
}

// The draw's state and constant blocks from the mirror and the banks; the blocks are rebuilt only when what they
// are made of changed.
bool Run::build(DWORD type, UINT vertices, UINT startIndex, UINT count, NativeGeometry& geometry, NativeDraw& draw,
                BlockInputs& blocks)
{
    if (!m_device->nativeGeometry(type, vertices, startIndex, count, geometry))
        return false;
    EffectSource source;
    source.state = &m_state;
    for (uint32_t i = 0; i < render::MaxSamplers; ++i)
        m_textures[i] = source.textures[i] = storageOf(m_state.textures[i]);
    source.vertexRegisters = m_vertex;
    source.pixelRegisters = m_pixel;
    source.programs = m_pass->programs;
    source.layout = geometry.layout;
    source.primitive = geometry.primitive;
    const render::TextureStorage* volume;
    const render::TextureStorage* volume2;
    // What effectState reads: the mirror (through its write count), the textures, programs, geometry and bias.
    StateKey inputs;
    memset(&inputs, 0, sizeof(inputs));
    inputs.changes = m_stateChanges;
    inputs.programs = source.programs;
    inputs.layout = source.layout;
    inputs.primitive = source.primitive;
    const uint8_t bias = render::vertexProgram(render::VertexProgram(source.programs.vertexProgram)).biasRegister;
    inputs.bias = bias != render::NoBias ? floatBits(m_vertex[4 * bias]) : 0;
    memcpy(inputs.textures, source.textures, sizeof(inputs.textures));
    if (stateReuse() && m_stateValid && memcmp(&inputs, &m_stateKey, sizeof(inputs)) == 0)
    {
        draw.state = m_lastState;
        draw.test[0] = m_lastTest[0];
        draw.test[1] = m_lastTest[1];
        volume = m_lastVolume;
        volume2 = m_lastVolume2;
    }
    else
    {
        effectState(source, draw.state, draw.test, &volume, &volume2);
        memcpy(&m_stateKey, &inputs, sizeof(inputs));
        m_stateValid = true;
        m_lastState = draw.state;
        m_lastTest[0] = draw.test[0];
        m_lastTest[1] = draw.test[1];
        m_lastVolume = volume;
        m_lastVolume2 = volume2;
    }
    const DWORD* rs = m_state.renderStates;
    draw.blendOp = rs[D3DRS_BLENDOP];
    draw.blendFactor = rs[D3DRS_BLENDFACTOR];
    draw.vertexFloats = render::vertexProgram(render::VertexProgram(draw.state.vertexProgram)).constantFloats;
    draw.fragmentFloats = render::fragmentProgram(render::FragmentProgram(draw.state.fragmentProgram)).constantFloats;
    const uint64_t v1 = uintptr_t(volume), v2 = uintptr_t(volume2);
    const uint32_t key[12] = { m_generation,
                               uint32_t(draw.state.vertexProgram) | uint32_t(draw.state.fragmentProgram) << 8,
                               rs[D3DRS_FOGENABLE], rs[D3DRS_FOGCOLOR],
                               m_state.stageStates[0][D3DTSS_TEXTURETRANSFORMFLAGS], floatBits(draw.test[0]),
                               floatBits(draw.test[1]), uint32_t(v1), uint32_t(v1 >> 32), uint32_t(v2),
                               uint32_t(v2 >> 32), 0 };
    const bool same = m_blockValid && memcmp(key, m_blockKey, sizeof(key)) == 0;
    draw.reuse = same && m_mode == Emit && m_device->nativeConstantsKept();
    blocks.source = source;
    blocks.state = &draw.state;
    blocks.test = draw.test;
    blocks.volume = volume;
    blocks.volume2 = volume2;
    if (!same)
    {
        // Production runs write new blocks straight into the frame (Device::nativeDraw).
        if (m_mode != Emit || !directBlocks())
            writeBlocks(&blocks, draw.vertexFloats ? m_vertexBlock : nullptr,
                        draw.fragmentFloats ? m_fragmentBlock : nullptr);
        memcpy(m_blockKey, key, sizeof(key));
        m_blockValid = true;
    }
    draw.vertexConstants = m_vertexBlock;
    draw.fragmentConstants = m_fragmentBlock;
    return true;
}

void Run::writeBlocks(const void* context, float* vertex, float* fragment)
{
    const BlockInputs& b = *static_cast<const BlockInputs*>(context);
    effectConstants(b.source, *b.state, b.test, b.volume, b.volume2, vertex, fragment);
}

bool Run::compactTextures(const render::TextureStorage** textures)
{
    for (uint32_t i = 0; i < render::MaxSamplers; ++i)
        textures[i] = storageOf(m_state.textures[i]);
    if (m_texturesSent && memcmp(textures, m_sentTextures, sizeof(m_sentTextures)) == 0)
        return false;
    memcpy(m_sentTextures, textures, sizeof(m_sentTextures));
    m_texturesSent = true;
    return true;
}

uint32_t Run::tailWords(uint16_t* ranges) const
{
    uint32_t words = 2 * m_drawWordCount;
    *ranges = 0;
    for (int pixel = 0; pixel < 2; ++pixel)
    {
        const uint32_t* dirty = m_drawDirty[pixel];
        if (dirty[0] == dirty[1])
            continue;
        words += 1 + 4 * (dirty[1] - dirty[0]);
        ++*ranges;
    }
    return words;
}

void Run::writeTail(uint32_t* out)
{
    const DWORD* words = reinterpret_cast<const DWORD*>(static_cast<const FixedState*>(&m_state));
    for (uint32_t i = 0; i < m_drawWordCount; ++i, out += 2)
    {
        out[0] = m_drawWords[i];
        out[1] = words[m_drawWords[i]];
    }
    for (int pixel = 0; pixel < 2; ++pixel)
    {
        const uint32_t* dirty = m_drawDirty[pixel];
        if (dirty[0] == dirty[1])
            continue;
        const uint32_t count = dirty[1] - dirty[0];
        out[0] = (pixel ? 0x80000000u : 0u) | dirty[0] << 16 | count;
        copyRegisters(out + 1, (pixel ? m_pixel : m_vertex) + 4 * dirty[0], count);
        out += 1 + 4 * count;
    }
    resetCompact();
}

void Run::resetCompact()
{
    for (uint32_t i = 0; i < m_drawWordCount; ++i)
        m_drawTouched[m_drawWords[i] >> 5] = 0;
    m_drawWordCount = 0;
    memset(m_drawDirty, 0, sizeof(m_drawDirty));
}

void Run::flushCompact(WinApplication* app, x86::CPU& cpu)
{
    uint16_t ranges;
    const uint32_t words = tailWords(&ranges);
    if (!words)
        return;
    NativeGeometry none;
    memset(&none, 0, sizeof(none));
    uint32_t* out = m_device->compactDraw(app, cpu, none, m_pass->programs, nullptr, uint16_t(m_drawWordCount),
                                          ranges, words, false);
    writeTail(out);
}

bool Run::drawIndexed(WinApplication* app, x86::CPU& cpu, DWORD type, UINT vertices, UINT startIndex, UINT count)
{
    if (sameCheck())
        checkHeld();
    if (m_mode == Compact)
    {
        NativeGeometry geometry;
        if (!m_device->nativeGeometry(type, vertices, startIndex, count, geometry))
            return false;
        const render::TextureStorage* textures[render::MaxSamplers];
        const bool sent = compactTextures(textures);
        uint16_t ranges;
        const uint32_t words = tailWords(&ranges);
        uint32_t* out = m_device->compactDraw(app, cpu, geometry, m_pass->programs, sent ? textures : nullptr,
                                              uint16_t(m_drawWordCount), ranges, words, !m_compactOpen);
        m_compactOpen = true;
        writeTail(out);
        pf::layers::count(pf::layers::CountCompactDraws);
        return true;
    }
    NativeGeometry geometry;
    NativeDraw draw;
    BlockInputs blocks;
    if (!build(type, vertices, startIndex, count, geometry, draw, blocks))
        return false;
    if (m_mode == Emit)
    {
        pf::layers::count(pf::layers::CountNativeDraws);
        if (directBlocks())
            m_device->nativeDraw(app, cpu, geometry, m_textures, draw, writeBlocks, &blocks);
        else
            m_device->nativeDraw(app, cpu, geometry, m_textures, draw);
        return true;
    }
    Kept kept;
    kept.geometry = geometry;
    kept.draw = draw;
    kept.vertex = uint32_t(m_keptFloats.size());
    m_keptFloats.insert(m_keptFloats.end(), draw.vertexConstants, draw.vertexConstants + draw.vertexFloats);
    kept.fragment = uint32_t(m_keptFloats.size());
    m_keptFloats.insert(m_keptFloats.end(), draw.fragmentConstants, draw.fragmentConstants + draw.fragmentFloats);
    kept.compact = kept.compactWords = 0;
    kept.states = kept.ranges = 0;
    kept.textures = false;
#if NFSC_RENDER_CHECK
    if (m_compactCheck)
    {
        const render::TextureStorage* textures[render::MaxSamplers];
        kept.textures = compactTextures(textures);
        kept.states = uint16_t(m_drawWordCount);
        const uint32_t words = tailWords(&kept.ranges);
        kept.compact = uint32_t(m_keptCompact.size());
        kept.compactWords = (kept.textures ? CompactTextureWords : 0) + words;
        m_keptCompact.resize(m_keptCompact.size() + kept.compactWords);
        uint32_t* out = m_keptCompact.data() + kept.compact;
        if (kept.textures)
        {
            memcpy(out, textures, sizeof(textures));
            out += CompactTextureWords;
        }
        writeTail(out);
    }
#endif
    m_kept.push_back(kept);
    return true;
}

// The state words the device logged since the run started join the touched ones; false when the log lost some.
bool Run::touchLogged()
{
    const uint32_t writes = m_device->stateWrites();
    if (writes - m_stateSeen > Device::WriteLogSize)
        return false;
    for (uint32_t n = m_stateSeen; n != writes; ++n)
    {
        const Device::Written& w = m_device->stateWritten(n);
        for (uint32_t word = w.first; word < uint32_t(w.first + w.count) && word < StateWords; ++word)
            touch(word);
    }
    return true;
}

void Run::end(WinApplication* app, x86::CPU& cpu)
{
    if (m_compactOpen)
    {
        // The render thread's mirror as the run's, then its state words as before the run; the device writes
        // below bring both up to date.
        flushCompact(app, cpu);
        m_device->compactEnd();
        m_compactOpen = false;
    }
    // The direct parameters get their last values, as their setters would have stored them.
    for (uint32_t bits = m_pendingMask; bits; bits &= bits - 1)
    {
        const uint32_t i = uint32_t(__builtin_ctz(bits));
        setParameter(m_pass->owner, m_pass->direct[i].handle, m_pendingValues[i],
                     m_pass->direct[i].kind != DirectVector);
    }
    // Values set after the last commit reach the parameters only, as they would through the effect.
    m_pendingMask = m_uncommitted = 0;
    DeviceWrites writes{ m_device, app, cpu };
    // Every word that is not touched still equals the device's.
    if (deltaSync() && touchLogged())
    {
        endTouched(writes);
    }
    else
    {
        endAll(writes);
        m_seen = nullptr;
    }
    for (int pixel = 0; pixel < 2; ++pixel)
    {
        uint32_t* dirty = m_dirty[pixel];
        if (dirty[0] != dirty[1])
            m_device->setConstants(pixel != 0, dirty[0], (pixel ? m_pixel : m_vertex) + 4 * dirty[0],
                                   dirty[1] - dirty[0]);
        dirty[0] = dirty[1] = 0;
    }
    m_constantSeen = m_device->constantWrites();
}

// End's state writes for the touched words, in the order endAll makes them.
template< typename S >
void Run::endTouched(S& writes)
{
    const FixedState& fs = m_device->fixedState();
    // Calls f for the touched words in [from, to), in order.
    const auto each = [this](uint32_t from, uint32_t to, auto f) {
        for (uint32_t word = from; word < to;)
        {
            const uint32_t bits = m_touched[word >> 5] >> (word & 31);
            if (!bits)
            {
                word = (word | 31) + 1;
                continue;
            }
            word += uint32_t(__builtin_ctz(bits));
            if (word >= to)
                break;
            f(word);
            ++word;
        }
    };
    each(0, StageWords, [&](uint32_t s) {
        if (!m_pass->savedRender[s] && m_state.renderStates[s] != fs.renderStates[s])
            writes.render(s, m_state.renderStates[s]);
    });
    each(StageWords, SamplerWords, [&](uint32_t word) {
        const uint32_t stage = (word - StageWords) / D3DTSS_COUNT, t = (word - StageWords) % D3DTSS_COUNT;
        if (!m_pass->savedStage[stage][t] && m_state.stageStates[stage][t] != fs.stageStates[stage][t])
            writes.stage(stage, t, m_state.stageStates[stage][t]);
    });
    for (DWORD sampler = 0; sampler < MaxSamplerStages; ++sampler)
    {
        const uint32_t first = SamplerWords + sampler * MaxSamplerStates;
        each(first, first + MaxSamplerStates, [&](uint32_t word) {
            const uint32_t t = word - first;
            if (!m_pass->savedSampler[sampler][t] && m_state.samplerStates[sampler][t] != fs.samplerStates[sampler][t])
                writes.sampler(sampler, t, m_state.samplerStates[sampler][t]);
        });
        if (!m_pass->savedTexture[sampler] && m_state.textures[sampler] != m_device->stageTexture(sampler))
            writes.texture(sampler, m_state.textures[sampler]);
    }
}

// End's state writes: every state the technique does not save that differs from the device's.
template< typename S >
void Run::endAll(S& writes)
{
    const FixedState& fs = m_device->fixedState();
    for (DWORD s = 0; s < MaxRenderStates; ++s)
    {
        if (!m_pass->savedRender[s] && m_state.renderStates[s] != fs.renderStates[s])
            writes.render(s, m_state.renderStates[s]);
    }
    for (DWORD stage = 0; stage < MaxStages; ++stage)
        for (DWORD t = 0; t < D3DTSS_COUNT; ++t)
        {
            if (!m_pass->savedStage[stage][t] && m_state.stageStates[stage][t] != fs.stageStates[stage][t])
                writes.stage(stage, t, m_state.stageStates[stage][t]);
        }
    for (DWORD sampler = 0; sampler < MaxSamplerStages; ++sampler)
    {
        for (DWORD t = 0; t < MaxSamplerStates; ++t)
        {
            if (!m_pass->savedSampler[sampler][t] && m_state.samplerStates[sampler][t] != fs.samplerStates[sampler][t])
                writes.sampler(sampler, t, m_state.samplerStates[sampler][t]);
        }
        if (!m_pass->savedTexture[sampler] && m_state.textures[sampler] != m_device->stageTexture(sampler))
            writes.texture(sampler, m_state.textures[sampler]);
    }
}

#if NFSC_RENDER_CHECK
bool Run::drawsFor(uint32_t serial)
{
    const uint32_t made = m_device->drawSerial() - serial;
    const bool matched = made == m_kept.size();
    if (matched)
    {
        const uint32_t last = m_device->lastDrawIndex();
        for (uint32_t k = 0; k < made; ++k)
        {
            const Kept& kept = m_kept[k];
            NativeDraw draw = kept.draw;
            draw.vertexConstants = m_keptFloats.data() + kept.vertex;
            draw.fragmentConstants = m_keptFloats.data() + kept.fragment;
            const uint32_t index = last - (made - 1 - k);
            if (!m_compactCheck)
            {
                m_device->recordNativeCheck(index, kept.geometry, draw);
                continue;
            }
            const uint32_t* words = m_keptCompact.data() + kept.compact;
            const uint32_t textureWords = kept.textures ? CompactTextureWords : 0;
            const render::TextureStorage* const* textures =
                kept.textures ? reinterpret_cast<const render::TextureStorage* const*>(words) : nullptr;
            uint32_t* out = m_device->compactCheck(index, kept.geometry, m_pass->programs, textures, kept.states,
                                                   kept.ranges, kept.compactWords - textureWords);
            if (out)
                memcpy(out, words + textureWords, 4 * (kept.compactWords - textureWords));
        }
    }
    else if (m_compactCheck)
    {
        m_compactCheck = false;
        m_device->compactCheckEnd(m_pass, false);
    }
    m_kept.clear();
    m_keptFloats.clear();
    m_keptCompact.clear();
    return matched;
}

void Run::compactCheckEnd(bool valid)
{
    if (!m_compactCheck)
        return;
    m_compactCheck = false;
    uint16_t ranges;
    const uint32_t words = tailWords(&ranges);
    if (valid && words)
    {
        NativeGeometry none;
        memset(&none, 0, sizeof(none));
        if (uint32_t* out = m_device->compactCheck(NoDraw, none, m_pass->programs, nullptr,
                                                   uint16_t(m_drawWordCount), ranges, words))
            writeTail(out);
    }
    m_device->compactCheckEnd(m_pass, valid);
}

uint32_t Run::checkEnd(bool report)
{
    const FixedState& fs = m_device->fixedState();
    uint32_t differ = 0;
    auto mismatch = [&differ, report](const char* what, uint32_t index, uint32_t type, uintptr_t expected,
                                      uintptr_t actual) {
        if (report && differ < 4)
            pf::logInfo("render check: effect end: %s %u %u native 0x%08x translated 0x%08x", what, index, type,
                        uint32_t(expected), uint32_t(actual));
        ++differ;
    };
    // A production end's writes from the touched words against the writes from every word, on this device state.
    if (touchLogged())
    {
        ListedWrites all, touched;
        endAll(all);
        endTouched(touched);
        if (all.calls != touched.calls)
            mismatch("end writes", uint32_t(all.calls.size() / 4), uint32_t(touched.calls.size() / 4), 0, 0);
    }
    for (uint32_t s = 0; s < MaxRenderStates; ++s)
    {
        const DWORD expected = m_pass->savedRender[s] ? m_before.renderStates[s] : m_state.renderStates[s];
        if (expected != fs.renderStates[s])
            mismatch("render state", s, 0, expected, fs.renderStates[s]);
    }
    for (uint32_t stage = 0; stage < MaxStages; ++stage)
        for (uint32_t t = 0; t < D3DTSS_COUNT; ++t)
        {
            const DWORD expected = m_pass->savedStage[stage][t] ? m_before.stageStates[stage][t]
                                                                 : m_state.stageStates[stage][t];
            if (expected != fs.stageStates[stage][t])
                mismatch("stage state", stage, t, expected, fs.stageStates[stage][t]);
        }
    for (uint32_t sampler = 0; sampler < MaxSamplerStages; ++sampler)
    {
        for (uint32_t t = 0; t < MaxSamplerStates; ++t)
        {
            const DWORD expected = m_pass->savedSampler[sampler][t] ? m_before.samplerStates[sampler][t]
                                                                     : m_state.samplerStates[sampler][t];
            if (expected != fs.samplerStates[sampler][t])
                mismatch("sampler state", sampler, t, expected, fs.samplerStates[sampler][t]);
        }
        const Object* expected = m_pass->savedTexture[sampler] ? m_before.textures[sampler] : m_state.textures[sampler];
        if (expected != m_device->stageTexture(sampler))
            mismatch("texture", sampler, 0, uintptr_t(expected), uintptr_t(m_device->stageTexture(sampler)));
    }
    // The direct parameters' last values, as their setters store them, against what the translated setters stored.
    for (uint32_t bits = m_pendingMask; bits; bits &= bits - 1)
    {
        const uint32_t i = uint32_t(__builtin_ctz(bits));
        const DirectParam& d = m_pass->direct[i];
        float stored[16];
        if (d.kind == DirectColumns)
            transposeWords(stored, m_pendingValues[i]);
        else
            memcpy(stored, m_pendingValues[i], sizeof(stored));
        const uint32_t words = d.kind == DirectVector ? 4 : 16;
        if (!sameWords(stored, d.storage, words))
            mismatch("direct parameter", i, d.handle, floatBits(stored[0]), 0);
    }
    m_pendingMask = m_uncommitted = 0;
    // A register that differs, all four components of both.
    auto registerMismatch = [&differ, report](const char* what, uint32_t index, const float* native,
                                              const float* translated) {
        if (report && differ < 4)
            pf::logInfo("render check: effect end: %s %u native %08x %08x %08x %08x translated %08x %08x %08x %08x",
                        what, index, floatBits(native[0]), floatBits(native[1]), floatBits(native[2]),
                        floatBits(native[3]), floatBits(translated[0]), floatBits(translated[1]),
                        floatBits(translated[2]), floatBits(translated[3]));
        ++differ;
    };
    const float* vertex = m_device->vertexConstantsF();
    const float* pixel = m_device->pixelConstantsF();
    for (uint32_t r = 0; r < Device::VertexFloatConstants; ++r)
    {
        if (!sameWords(m_vertex + 4 * r, vertex + 4 * r, 4))
            registerMismatch("vertex register", r, m_vertex + 4 * r, vertex + 4 * r);
    }
    for (uint32_t r = 0; r < Device::PixelFloatConstants; ++r)
    {
        if (!sameWords(m_pixel + 4 * r, pixel + 4 * r, 4))
            registerMismatch("pixel register", r, m_pixel + 4 * r, pixel + 4 * r);
    }
    return differ;
}
#endif

}}}
