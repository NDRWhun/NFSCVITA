// The HUD line mesh renderer's draw (0x742df0, method, 9 stack arguments, ret 0x24) natively (fatline_native): its
// vertex fill runs without the per-vertex guest calls; every other guest call keeps the translated code's stack frame,
// arguments and order. shadow_fatline plans the fill natively, runs the translated body and compares the vertices.

#include "hudports.h"

#include <platform/config.h>
#include <platform/log.h>

#include <cstdio>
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

int s_native = -1;
int s_shadow = -1;
unsigned s_calls = 0, s_compared = 0, s_differ = 0, s_reports = 0;
std::vector<uint32_t> s_plan;

bool nativeOn()
{
    if (s_native < 0)
        s_native = pf::Config::getBool("fatline_native", true) ? 1 : 0;
    return s_native != 0;
}

bool shadowOn()
{
    if (s_shadow < 0)
        s_shadow = pf::Config::getBool("shadow_fatline", false) ? 1 : 0;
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
    // IDirect3DVertexBuffer9::Lock(0, 0, &cursor, D3DLOCK_DISCARD).
    f.push(0x2000);
    const x86::reg32 cursorSlot = f.esp + 0x18;
    f.push(cursorSlot);
    f.push(0);
    f.push(0);
    rc::st32(f.esp + 0x34, object);
    if (!f.method(rc::ld32(VertexBuffer), 0x2c, 0x742e16, 0x742e19))
        return;
    const x86::reg32 base = f.esp;
    const FillInputs in = fillInputs(object, entry);
    GuestOut out{ rc::ld32(cursorSlot) };
    x86::reg32 total = 0;
    const x86::reg32 strips = fill(in, out, total);
    rc::st32(cursorSlot, out.at);
    rc::st32(base + 0x18, total);
    rc::st32(base + 0x1c, strips);
    // Unlock, then SetStreamSource(0, buffer, 0, 32).
    if (!f.method(rc::ld32(VertexBuffer), 0x30, 0x742fab, 0x742fae))
        return;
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
    // DrawPrimitive(D3DPT_TRIANGLEFAN, first, count - 2) for each filled strip.
    x86::reg32 header = in.data;
    x86::reg32 first = 0;
    x86::reg32 drawEsi = effect;
    for (x86::reg32 left = rc::ld32(base + 0x1c); left; --left)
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
    else if (hud::nativeOn())
        hud::fatLineNative(app, cpu);
    else
        sub_742df0_guest(app, cpu);
}

}
}
