// The HUD line mesh renderer's draw (0x742df0, method, 9 stack arguments, ret 0x24) natively: its vertex fill runs
// without the per-vertex guest calls; every other guest call keeps the translated code's stack frame, arguments and
// order. shadow_fatline plans the fill natively, runs the translated body and compares the vertices. The fill is left
// to the GPU: the strips' map-space points go once into a static vertex buffer, and the FE mask pass draws them as one
// triangle list with its map-space vertex program, which forms the screen position, the mask texture coordinate and
// the colour per vertex from the screen and map matrices and the colour pairs as constants.

#include "hudports.h"

#include <platform/config.h>
#include <platform/log.h>
#include <platform/render.h>
#include <winapi/d3d9_direct.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace nfsc
{

// Translated body of the overridden function and the guest functions the port calls.
void sub_742df0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_713920(win32::WinApplication* app, x86::CPU& cpu);
void sub_713aa0(win32::WinApplication* app, x86::CPU& cpu);
void sub_71e4e0(win32::WinApplication* app, x86::CPU& cpu);

namespace hud
{

namespace
{

const x86::reg32 VertexBuffer = 0x00b43044;
const x86::reg32 Device = 0x00ab0abc;
const x86::reg32 CurrentEffect = 0x00ab0ba4;
const x86::reg32 EffectState = 0x00b42fd8;
const x86::reg32 MaxVertices = 5000;
const x86::reg32 VertexSize = 0x20;
const x86::reg32 ScaleX = 0x3b4ccccd;   // 1/320
const x86::reg32 ScaleY = 0x3b888889;   // 1/240
const x86::reg32 One = 0x3f800000;
const unsigned MaxReports = 16;

int s_shadow = -1;
unsigned s_calls = 0, s_compared = 0, s_differ = 0, s_reports = 0;
std::vector<uint32_t> s_plan;

bool shadowOn()
{
    if (s_shadow < 0)
        s_shadow = pf::Config::devBool("shadow_fatline", false) ? 1 : 0;
    return s_shadow != 0;
}

// What the vertex fill reads: the strips [data, end) (a header word of 24 per-vertex colour bits and a count byte,
// then x, y per vertex), the colour pairs, the screen and map matrices, the map origin and scale.
struct FillInputs
{
    x86::reg32 data, end, colors, screen, map, origin, scale;
};

FillInputs fillInputs(x86::reg32 object, x86::reg32 entry)
{
    FillInputs in;
    in.data = rc::ld32(entry + 4);
    in.end = in.data + rc::ld32(entry + 8);
    in.colors = rc::ld32(entry + 0x10);
    in.map = rc::ld32(entry + 0x1c);
    in.origin = rc::ld32(entry + 0x20);
    in.scale = rc::ld32(entry + 0x24);
    in.screen = object + 0x10;
    return in;
}

struct Matrix
{
    float m0, m1, m4, m5, m8, m9, m12, m13;

    explicit Matrix(x86::reg32 m)
        :   m0(rc::ldf32(m)), m1(rc::ldf32(m + 4)), m4(rc::ldf32(m + 0x10)), m5(rc::ldf32(m + 0x14))
        ,   m8(rc::ldf32(m + 0x20)), m9(rc::ldf32(m + 0x24)), m12(rc::ldf32(m + 0x30)), m13(rc::ldf32(m + 0x34))
    {
    }

    // D3DXVec3Transform of (x, y, 1): its first two components in its single precision order.
    void apply(float x, float y, float& rx, float& ry) const
    {
        const float z = 1.0f;
        rx = x * m0 + y * m4 + z * m8 + m12;
        ry = x * m1 + y * m5 + z * m9 + m13;
    }
};

// Writes the vertices to guest memory from the locked pointer.
struct GuestOut
{
    x86::reg32 at;

    void vertex(const uint32_t (&v)[8])
    {
        for (int k = 0; k < 8; ++k)
            rc::st32(at + 4 * x86::reg32(k), v[k]);
        at += VertexSize;
    }
};

// Appends the vertices to a host plan.
struct PlanOut
{
    std::vector<uint32_t>& words;

    void vertex(const uint32_t (&v)[8])
    {
        words.insert(words.end(), v, v + 8);
    }
};

uint32_t bits(float value)
{
    return __builtin_bit_cast(uint32_t, value);
}

// The fill loop (0x742e40-0x742f9d): strips until the next one would pass 5000 vertices; returns the strips filled
// and their vertex total.
template< typename Out >
x86::reg32 fill(const FillInputs& in, Out& out, x86::reg32& total)
{
    const Matrix map(in.map);
    const Matrix screen(in.screen);
    const x86::Float originX = x86::Float(rc::ldf32(in.origin));
    const x86::Float originY = x86::Float(rc::ldf32(in.origin + 4));
    const x86::Float scaleU = x86::Float(rc::ldf32(in.scale));
    const x86::Float scaleV = x86::Float(rc::ldf32(in.scale + 4));
    const uint32_t odd[3] = { rc::ld32(in.colors + 0x10), rc::ld32(in.colors), rc::ld32(in.colors + 4) };
    const uint32_t even[3] = { rc::ld32(in.colors + 0x14), rc::ld32(in.colors + 8), rc::ld32(in.colors + 0xc) };
    x86::reg32 data = in.data;
    x86::reg32 strips = 0;
    total = 0;
    while (data < in.end)
    {
        const x86::reg32 header = data;
        const x86::reg32 count = rc::ld8(header + 3);
        x86::reg32 colorBits = rc::ld32(header) & 0xffffffu;
        data += 4;
        if (total + count > MaxVertices)
            break;
        for (x86::reg32 k = 0; k < count; ++k)
        {
            const float x = rc::ldf32(data);
            const float y = rc::ldf32(data + 4);
            float u, v, sx, sy;
            map.apply(x, y, u, v);
            screen.apply(x, y, sx, sy);
            x86::Float px = x86::Float(sx);
            px *= x86::Float(rc::f32(ScaleX));
            px -= x86::Float(rc::f32(One));
            x86::Float py = x86::Float(sy);
            py *= x86::Float(rc::f32(ScaleY));
            py -= x86::Float(rc::f32(One));
            py = -py;
            x86::Float tu = x86::Float(u);
            tu -= originX;
            tu *= scaleU;
            x86::Float tv = x86::Float(v);
            tv -= originY;
            tv *= scaleV;
            const uint32_t* const c = (colorBits & 1) ? odd : even;
            const uint32_t vertex[8] = { bits(float(px)), bits(float(py)), One, c[0], c[1], c[2],
                                         bits(float(tu)), bits(float(tv)) };
            out.vertex(vertex);
            colorBits >>= 1;
            data += 8;
        }
        total += rc::ld8(header + 3);
        ++strips;
    }
    return strips;
}

// A guest call with the return address below the pushed arguments; false when the thread is to stop.
struct Frame
{
    win32::WinApplication* app;
    x86::CPU& cpu;
    x86::reg32 esp;
    x86::reg32 fpuCount;

    void push(x86::reg32 value)
    {
        esp -= 4;
        rc::st32(esp, value);
    }

    bool finish(x86::reg32 site)
    {
        if (cpu.terminate)
            return false;
        esp = cpu.esp;
        RC_FPU_CALL(cpu, fpuCount, site);
        return true;
    }

    // A method of the object's table (COM, stdcall: the object is the first argument, pushed last); the call stores
    // its return address as the translated code does.
    bool method(x86::reg32 object, x86::reg32 offset, x86::reg32 site, x86::reg32 returnAddress)
    {
        push(object);
        const x86::reg32 table = rc::ld32(object);
        const x86::reg32 target = rc::ld32(table + offset);
        push(returnAddress);
        cpu.ip = target;
        cpu.eax = object;
        cpu.ecx = table;
        cpu.edx = table;
        cpu.esp = esp;
        cpu.fpu.count = fpuCount;
        app->dynamic_call(target, cpu);
        return finish(site);
    }

    // A direct call: its return address slot is left unwritten, as in the translated code.
    bool call(void (*function)(win32::WinApplication*, x86::CPU&), x86::reg32 object)
    {
        esp -= 4;
        cpu.ecx = object;
        cpu.esp = esp;
        cpu.fpu.count = fpuCount;
        function(app, cpu);
        if (cpu.terminate)
            return false;
        esp = cpu.esp;
        return true;
    }
};

// IDirect3DVertexBuffer9::Lock(0, 0, &cursor, D3DLOCK_DISCARD), the fill and Unlock, leaving the frame's cursor,
// total and strip slots as the translated code does; false when the thread is to stop.
bool lockFill(Frame& f, const FillInputs& in, x86::reg32 object)
{
    f.push(0x2000);
    const x86::reg32 cursorSlot = f.esp + 0x18;
    f.push(cursorSlot);
    f.push(0);
    f.push(0);
    rc::st32(f.esp + 0x34, object);
    if (!f.method(rc::ld32(VertexBuffer), 0x2c, 0x742e16, 0x742e19))
        return false;
    const x86::reg32 base = f.esp;
    GuestOut out{ rc::ld32(cursorSlot) };
    x86::reg32 total = 0;
    const x86::reg32 strips = fill(in, out, total);
    rc::st32(cursorSlot, out.at);
    rc::st32(base + 0x18, total);
    rc::st32(base + 0x1c, strips);
    return f.method(rc::ld32(VertexBuffer), 0x30, 0x742fab, 0x742fae);
}

// ---- GPU fill ------------------------------------------------------------------------------------------------------

namespace d3d9 = win32::d3d9;
using win32::UINT;

const x86::reg32 MaxStripBytes = 0x40000;   // larger strip data keeps the CPU fill
const uint32_t MapVertexSize = 12;          // x, y, colour selector
const unsigned MapMeshes = 8;
const unsigned RetryCalls = 600;            // a mesh whose draw state did not fit is tried again after these calls

// The map-space program draws the strips as one triangle list (the same triangles in the same order). The render
// check build keeps the CPU fill.
bool mapOn()
{
#if NFSC_RENDER_CHECK
    return false;
#else
    return true;
#endif
}

// A strip list drawn from map-space points: its bytes when the buffers were made, the static vertex buffer (x, y,
// colour selector per vertex) and index buffer (the fans as one triangle list) of the strips the fill takes.
struct MapMesh
{
    x86::reg32              data = 0;
    std::vector<uint8_t>    bytes;
    d3d9::Buffer*           vertices = nullptr;
    d3d9::Buffer*           indices = nullptr;
    x86::reg32              total = 0, strips = 0, triangles = 0;
    uint32_t                used = 0;       // call of the last use
    uint32_t                cpuUntil = 0;   // the CPU fill until this call
};

MapMesh s_meshes[MapMeshes];
d3d9::Device* s_meshDevice = nullptr;
d3d9::VertexDeclaration* s_mapDeclaration = nullptr;
uint32_t s_gpuCalls = 0, s_mapped = 0, s_builds = 0, s_fallbacks = 0;

void releaseBuffer(d3d9::Buffer*& buffer)
{
    if (buffer)
        buffer->release();
    buffer = nullptr;
}

// A buffer of at least size bytes (a new one when the current is smaller).
bool ensureBuffer(d3d9::Device* device, d3d9::Buffer*& buffer, d3d9::Kind kind, UINT size)
{
    if (buffer && buffer->size() >= size)
        return true;
    releaseBuffer(buffer);
    buffer = new d3d9::Buffer(device, kind, size, 0, 1, kind == d3d9::KindIndexBuffer ? d3d9::D3DFMT_INDEX16 : 0);
    if (buffer->valid())
        return true;
    releaseBuffer(buffer);
    return false;
}

// Writes bytes into a buffer through its lock.
bool writeBuffer(win32::WinApplication* app, x86::CPU& cpu, d3d9::Buffer* buffer, const void* data, UINT size)
{
    x86::reg32 at = 0;
    if (buffer->Lock(app, cpu, 0, size, &at, d3d9::D3DLOCK_DISCARD) != d3d9::D3D_OK)
        return false;
    memcpy(rc::host(at), data, size);
    buffer->Unlock(app, cpu);
    return true;
}

// The mesh's buffers from the strips the fill takes (until the next would pass 5000 vertices): per vertex x, y and
// the colour selector the fill reads from the header bits, per strip of n vertices its n - 2 fan triangles.
bool buildMesh(win32::WinApplication* app, x86::CPU& cpu, d3d9::Device* device, MapMesh& m, const FillInputs& in)
{
    std::vector<float> vertices;
    std::vector<uint16_t> indices;
    x86::reg32 data = in.data, total = 0, strips = 0;
    while (data < in.end)
    {
        const x86::reg32 count = rc::ld8(data + 3);
        x86::reg32 colorBits = rc::ld32(data) & 0xffffffu;
        data += 4;
        if (total + count > MaxVertices)
            break;
        for (x86::reg32 k = 0; k < count; ++k)
        {
            vertices.push_back(rc::ldf32(data));
            vertices.push_back(rc::ldf32(data + 4));
            vertices.push_back((colorBits & 1) ? 1.0f : 0.0f);
            colorBits >>= 1;
            data += 8;
        }
        for (x86::reg32 k = 1; k + 1 < count; ++k)
        {
            indices.push_back(uint16_t(total));
            indices.push_back(uint16_t(total + k));
            indices.push_back(uint16_t(total + k + 1));
        }
        total += count;
        ++strips;
    }
    m.total = total;
    m.strips = strips;
    m.triangles = x86::reg32(indices.size() / 3);
    ++s_builds;
    if (total && (!ensureBuffer(device, m.vertices, d3d9::KindVertexBuffer, total * MapVertexSize)
                  || !writeBuffer(app, cpu, m.vertices, vertices.data(), total * MapVertexSize)))
        return false;
    if (!indices.empty() && (!ensureBuffer(device, m.indices, d3d9::KindIndexBuffer, UINT(indices.size() * 2))
                             || !writeBuffer(app, cpu, m.indices, indices.data(), UINT(indices.size() * 2))))
        return false;
    return true;
}

// The mesh of the call's strips, made or remade when its bytes changed; null for the CPU fill.
MapMesh* mapMesh(win32::WinApplication* app, x86::CPU& cpu, const FillInputs& in)
{
    if (!mapOn())
        return nullptr;
    ++s_gpuCalls;
    d3d9::Device* device = win32::d3d9::direct::device(rc::ld32(Device));
    if (!device || device->captureTurnOff() || in.end < in.data || in.end - in.data > MaxStripBytes)
        return nullptr;
    if (device != s_meshDevice)
    {
        for (MapMesh& m : s_meshes)
        {
            releaseBuffer(m.vertices);
            releaseBuffer(m.indices);
            m = MapMesh();
        }
        if (s_mapDeclaration)
            s_mapDeclaration->release();
        // POSITION, FLOAT3 at 0.
        const d3d9::D3DVERTEXELEMENT9 position = { 0, 0, 2, 0, 0, 0 };
        s_mapDeclaration = new d3d9::VertexDeclaration(device, &position, 1, 0);
        s_meshDevice = device;
    }
    MapMesh* m = nullptr;
    for (MapMesh& candidate : s_meshes)
    {
        if (candidate.data == in.data && candidate.used)
            m = &candidate;
    }
    if (!m)
    {
        m = &s_meshes[0];
        for (MapMesh& candidate : s_meshes)
        {
            if (candidate.used < m->used)
                m = &candidate;
        }
        m->data = in.data;
        m->bytes.clear();
        m->cpuUntil = 0;
    }
    m->used = s_gpuCalls;
    if (s_gpuCalls < m->cpuUntil)
        return nullptr;
    const size_t size = in.end - in.data;
    if (m->bytes.size() != size || memcmp(m->bytes.data(), rc::host(in.data), size) != 0)
    {
        m->bytes.assign(rc::host(in.data), rc::host(in.data) + size);
        if (!buildMesh(app, cpu, device, *m, in))
        {
            m->bytes.clear();
            return nullptr;
        }
    }
    return m;
}

// Whether the draws of the call can take the map-space program: the FE mask pass, the guest buffer at stride 32
// with the vertex layout the fill writes (position x, y, 1; colour; first and second texture coordinates).
bool mapDrawable(d3d9::Device* device)
{
    if (!device)
        return false;
    const d3d9::EffectPass* pass = device->effectPass();
    if (!pass || !pass->drawable || pass->programs.kind == d3d9::NoEffect
        || pass->programs.vertexProgram != pf::render::VpFeMask)
        return false;
    UINT offset = 0, stride = 0;
    const d3d9::Buffer* stream = device->streamSource(&offset, &stride);
    d3d9::VertexDeclaration* declaration = device->vertexDeclaration();
    if (!declaration || !stream || stream != d3d9::lookup(rc::ld32(VertexBuffer)) || offset || stride != VertexSize)
        return false;
    const pf::render::VertexLayout& layout = pf::render::layout(declaration->layout(VertexSize));
    if (layout.positionT)
        return false;
    bool position = false, color = false, tex0 = false, tex1 = false;
    for (uint32_t i = 0; i < layout.count; ++i)
    {
        const pf::render::VertexElement& e = layout.elements[i];
        position |= e.usage == pf::render::UsagePosition && e.type == pf::render::TypeFloat3 && e.offset == 0;
        color |= e.usage == pf::render::UsageColor && e.offset == 12
              && (e.type == pf::render::TypeColor || e.type == pf::render::TypeUByte4N);
        tex0 |= e.usage == pf::render::UsageTex0 && e.type == pf::render::TypeFloat2 && e.offset == 16;
        tex1 |= e.usage == pf::render::UsageTex1 && e.type == pf::render::TypeFloat2 && e.offset == 24;
    }
    return position && color && tex0 && tex1;
}

// The bytes of a D3DCOLOR as the vertex input reads them (memory order, normalised).
void colorInput(uint32_t color, float* out)
{
    for (int i = 0; i < 4; ++i)
        out[i] = float(double((color >> (8 * i)) & 0xffu) / 255.0);
}

// The map-space program's registers c4-c10 (shaders/femaskmap_v.cg) from the fill's inputs: the screen position
// px = (x m0 + y m4 + m8 + m12) / 320 - 1, py = 1 - (x m1 + y m5 + m9 + m13) / 240 and the mask coordinate
// ((x n0 + y n4 + n8 + n12) - origin) * scale, as planes in (x, y, 1); the colour pairs.
void mapConstants(const FillInputs& in, float* c)
{
    const Matrix screen(in.screen);
    const Matrix map(in.map);
    const double sx = double(rc::f32(ScaleX)), sy = double(rc::f32(ScaleY));
    const double ox = double(rc::ldf32(in.origin)), oy = double(rc::ldf32(in.origin + 4));
    const double su = double(rc::ldf32(in.scale)), sv = double(rc::ldf32(in.scale + 4));
    const double rows[4][3] = {
        { double(screen.m0) * sx, double(screen.m4) * sx, (double(screen.m8) + double(screen.m12)) * sx - 1.0 },
        { -double(screen.m1) * sy, -double(screen.m5) * sy, 1.0 - (double(screen.m9) + double(screen.m13)) * sy },
        { double(map.m0) * su, double(map.m4) * su, (double(map.m8) + double(map.m12) - ox) * su },
        { double(map.m1) * sv, double(map.m5) * sv, (double(map.m9) + double(map.m13) - oy) * sv } };
    for (int r = 0; r < 4; ++r)
    {
        c[4 * r + 0] = float(rows[r][0]);
        c[4 * r + 1] = float(rows[r][1]);
        c[4 * r + 2] = float(rows[r][2]);
        c[4 * r + 3] = 0.0f;
    }
    colorInput(rc::ld32(in.colors + 0x10), c + 16);
    c[20] = rc::ldf32(in.colors);
    c[21] = rc::ldf32(in.colors + 4);
    c[22] = rc::ldf32(in.colors + 8);
    c[23] = rc::ldf32(in.colors + 0xc);
    colorInput(rc::ld32(in.colors + 0x14), c + 24);
}

// The call's draws from the mesh with the map-space program: the stream, declaration and index buffer the game set
// are put back after them.
void mapDraws(win32::WinApplication* app, x86::CPU& cpu, d3d9::Device* device, const MapMesh& m,
              const FillInputs& in)
{
    float c[28];
    mapConstants(in, c);
    UINT offset = 0, stride = 0;
    d3d9::Buffer* stream = device->streamSource(&offset, &stride);
    d3d9::VertexDeclaration* declaration = device->vertexDeclaration();
    stream->addRef();
    declaration->addRef();
    device->SetVertexDeclaration(app, cpu, s_mapDeclaration);
    device->SetStreamSource(app, cpu, 0, m.vertices, 0, MapVertexSize);
    device->SetRenderState(app, cpu, d3d9::MapTransformState, 1);
    device->setConstants(false, 4, c, 7);
    if (m.triangles)
    {
        d3d9::Buffer* indices = device->indexBuffer();
        if (indices)
            indices->addRef();
        device->SetIndices(app, cpu, m.indices);
        // D3DPT_TRIANGLELIST
        device->DrawIndexedPrimitive(app, cpu, 4, 0, 0, m.total, 0, m.triangles);
        device->SetIndices(app, cpu, indices);
        if (indices)
            indices->release();
    }
    device->SetRenderState(app, cpu, d3d9::MapTransformState, 0);
    device->SetStreamSource(app, cpu, 0, stream, offset, stride);
    device->SetVertexDeclaration(app, cpu, declaration);
    stream->release();
    declaration->release();
    ++s_mapped;
}

}

void fatLineNative(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 entry = cpu.esp;
    const x86::reg32 object = cpu.ecx;
    const x86::reg32 savedEbx = cpu.ebx, savedEsi = cpu.esi, savedEdi = cpu.edi, savedEbp = cpu.ebp;
    const x86::reg32 ebp = entry - 4;
    rc::st32(ebp, savedEbp);
    Frame f{ app, cpu, (ebp & ~0xfu) - 0x44, cpu.fpu.count };
    f.push(savedEbx);
    f.push(savedEsi);
    f.push(savedEdi);
    cpu.ebp = ebp;
    cpu.ebx = savedEbx;
    cpu.esi = savedEsi;
    cpu.edi = 0;
    const x86::reg32 base = f.esp;
    const FillInputs in = fillInputs(object, entry);
    // The mesh of the strips; its draws need no fill (the frame's total and strip slots as the fill
    // leaves them).
    MapMesh* mesh = mapMesh(app, cpu, in);
    if (mesh)
    {
        rc::st32(base + 0x18, mesh->total);
        rc::st32(base + 0x1c, mesh->strips);
        rc::st32(base + 0x24, object);
    }
    else if (!lockFill(f, in, object))
        return;
    // SetStreamSource(0, buffer, 0, 32).
    f.push(VertexSize);
    f.push(0);
    f.push(rc::ld32(VertexBuffer));
    f.push(0);
    if (!f.method(rc::ld32(Device), 0x190, 0x742fc3, 0x742fc9))
        return;
    const x86::reg32 effect = rc::ld32(CurrentEffect);
    rc::st32(f.esp + 0x2c, effect);
    cpu.esi = effect;
    if (effect && !f.call(&sub_713920, effect))
        return;
    // The effect state's texture parameters 0x26 and 0x3d.
    f.push(rc::ld32(rc::ld32(rc::ld32(entry + 0x14)) + 0x10));
    f.push(0x26);
    if (!f.call(&sub_713aa0, rc::ld32(EffectState)))
        return;
    const x86::reg32 second = rc::ld32(entry + 0x18);
    f.push(second ? rc::ld32(rc::ld32(second) + 0x10) : 0);
    f.push(0x3d);
    if (!f.call(&sub_713aa0, rc::ld32(EffectState)))
        return;
    f.push(0);
    if (!f.call(&sub_71e4e0, rc::ld32(EffectState)))
        return;
    x86::reg32 header = in.data;
    x86::reg32 first = 0;
    x86::reg32 drawEsi = effect;
    bool mapped = false;
    if (mesh)
    {
        d3d9::Device* device = d3d9::direct::device(rc::ld32(Device));
        mapped = mapDrawable(device);
        if (mapped)
        {
            mapDraws(app, cpu, device, *mesh, in);
            // The registers and the loop slot as the draw loop leaves them.
            for (x86::reg32 left = mesh->strips; left; --left)
            {
                drawEsi = header + 3;
                header += rc::ld8(drawEsi) * 8 + 4;
                cpu.ebx = header;
                cpu.esi = drawEsi;
                cpu.edi = first;
                first += rc::ld8(drawEsi);
                rc::st32(f.esp + 0x20, left - 1);
            }
        }
        else
        {
            // Not the FE mask pass with the fill's vertex layout: the fill, and the CPU fill for this mesh a while.
            if (!s_fallbacks++)
                pf::logInfo("fatline gpu: the draw is not an FE mask pass with the line mesh's vertex layout: CPU "
                            "fill");
            mesh->cpuUntil = s_gpuCalls + RetryCalls;
            if (!lockFill(f, in, object))
                return;
        }
    }
    // DrawPrimitive(D3DPT_TRIANGLEFAN, first, count - 2) for each filled strip.
    for (x86::reg32 left = mapped ? 0 : rc::ld32(base + 0x1c); left; --left)
    {
        rc::st32(f.esp + 0x20, left);
        const x86::reg32 count = rc::ld8(header + 3);
        drawEsi = header + 3;
        header += count * 8 + 4;
        f.push(rc::ld8(drawEsi) - 2);
        f.push(first);
        f.push(6);
        cpu.ebx = header;
        cpu.esi = drawEsi;
        cpu.edi = first;
        if (!f.method(rc::ld32(Device), 0x144, 0x74304d, 0x743053))
            return;
        first += rc::ld8(drawEsi);
        rc::st32(f.esp + 0x20, left - 1);
        if (left > 1)
            app->allowPreemptionInLoop(cpu);
    }
    const x86::reg32 saved = rc::ld32(f.esp + 0x2c);
    cpu.esi = saved;
    if (!f.call(&sub_713920, rc::ld32(CurrentEffect)))
        return;
    if (saved)
    {
        f.push(0);
        if (!f.call(&sub_71e4e0, saved))
            return;
    }
    cpu.edi = savedEdi;
    cpu.esi = savedEsi;
    cpu.ebx = savedEbx;
    cpu.ebp = savedEbp;
    cpu.esp = entry + 4 + 0x24;
}

namespace
{

void report(const char* what)
{
    ++s_differ;
    if (s_reports >= MaxReports)
        return;
    ++s_reports;
    pf::logInfo("shadow_fatline: call %u: %s", s_compared, what);
}

// The translated body with a native plan of its fill, compared with the vertices, total and strip count it left
// (its frame's cursor, total and strip slots). The first two calls are not compared: the buffer's lock copy may
// not outlive its unlock then.
void fatLineShadow(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 entry = cpu.esp;
    const FillInputs in = fillInputs(cpu.ecx, entry);
    s_plan.clear();
    PlanOut out{ s_plan };
    x86::reg32 total = 0;
    const x86::reg32 strips = fill(in, out, total);
    sub_742df0_guest(app, cpu);
    if (cpu.terminate || ++s_calls <= 2)
        return;
    ++s_compared;
    const x86::reg32 base = ((entry - 4) & ~0xfu) - 0x50;
    const x86::reg32 cursor = rc::ld32(base + 0x14);
    char text[160];
    if (rc::ld32(base + 0x18) != total || rc::ld32(base + 0x1c) != strips)
    {
        snprintf(text, sizeof(text), "total T %u N %u, strips T %u N %u", unsigned(rc::ld32(base + 0x18)),
                 unsigned(total), unsigned(rc::ld32(base + 0x1c)), unsigned(strips));
        report(text);
        return;
    }
    const x86::reg32 start = cursor - total * VertexSize;
    for (size_t i = 0; i < s_plan.size(); ++i)
    {
        const uint32_t word = rc::ld32(start + 4 * x86::reg32(i));
        if (word != s_plan[i])
        {
            snprintf(text, sizeof(text), "vertex %u word %u: T %08x N %08x", unsigned(i / 8), unsigned(i % 8),
                     unsigned(word), unsigned(s_plan[i]));
            report(text);
            return;
        }
    }
}

}

void logShadow()
{
    logWalkShadow();
    if (mapOn())
        pf::logInfo("fatline gpu: %u calls, %u drawn from map-space points, %u mesh builds, %u CPU fills for the "
                    "draw state", unsigned(s_gpuCalls), unsigned(s_mapped), unsigned(s_builds),
                    unsigned(s_fallbacks));
    if (s_shadow <= 0)
        return;
    pf::logInfo("shadow_fatline: %u calls compared, %u differ", s_compared, s_differ);
}

}

namespace native
{

// The HUD line mesh renderer's draw (0x742df0).
void sub_742df0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (hud::shadowOn())
        hud::fatLineShadow(app, cpu);
    else
        hud::fatLineNative(app, cpu);
}

}
}
