// D3DX maths without the import call path (d3dx_direct=1): the import thunks of D3DXMatrixMultiply,
// D3DXVec4Transform and D3DXVec3Transform and the game's wrappers around them (0x70e040, 0x70e060, 0x70e080 and
// 0x46efb0, 0x46efd0, 0x46efe0) call the shim's D3DX function directly. Each leaves eax, ecx, edx and esp as its
// translated body does; the arguments and return addresses those bodies push lie below the caller's esp and are not
// read after the calls. The D3DX functions are free shims: they take no lock on any thread, so the gate has nothing to
// do for them. While the import address table slot does not hold the import, the translated body runs.
// shadow_d3dx_direct runs the translated body, then the native one on a copy of the registers with the output as it
// was before, and compares the registers and the output.

#include "display.h"

#include <platform/config.h>
#include <platform/layers.h>
#include <platform/log.h>
#include <recomp.h>
#include <native.h>
#include <winapi/d3dx9_30.h>

#include <atomic>
#include <cstring>

namespace nfsc
{

// Translated bodies of the overridden guest functions.
void sub_86b296_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_86b29c_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_86b2a2_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_70e040_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_70e060_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_70e080_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_46efb0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_46efd0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_46efe0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

namespace layers = pf::layers;

typedef void (*Body)(win32::WinApplication* app, x86::CPU& cpu);

// Import address table slots and the fake addresses the generated registration stores in them.
enum : x86::reg32
{
    MultiplySlot    = 0x9c1594, MultiplyImport  = 0x400b58,     // D3DXMatrixMultiply
    Vec4Slot        = 0x9c1574, Vec4Import      = 0x400b50,     // D3DXVec4Transform
    Vec3Slot        = 0x9c1554, Vec3Import      = 0x400b48      // D3DXVec3Transform
};

enum Function
{
    Multiply, Vec4, Vec3
};

const char* const s_names[] = { "D3DXMatrixMultiply", "D3DXVec4Transform", "D3DXVec3Transform" };

bool enabled()
{
    static const bool s_on = pf::Config::getBool("d3dx_direct", true);
    return s_on;
}

bool shadowOn()
{
    static const bool s_on = pf::Config::getBool("shadow_d3dx_direct", false);
    return s_on;
}

// The import is bound as the registration left it.
bool bound(Function f)
{
    static const x86::reg32 slots[] = { MultiplySlot, Vec4Slot, Vec3Slot };
    static const x86::reg32 imports[] = { MultiplyImport, Vec4Import, Vec3Import };
    return rc::ld32(slots[f]) == imports[f];
}

x86::reg32 arg(const x86::CPU& cpu, int index)
{
    return rc::ld32(cpu.esp + 4 + 4 * index);
}

// The D3DX function, tagged as D3DX maths for fx_profile on the display thread; its result (out).
x86::reg32 call(win32::WinApplication* app, x86::CPU& cpu, Function f, x86::reg32 out, x86::reg32 a, x86::reg32 b)
{
    const bool tag = layers::on() && display::onDisplayThread(cpu);
    const layers::Scope scope(layers::LayerD3dx, tag);
    layers::count(layers::CountD3dxDirect);
    switch (f)
    {
    case Multiply:
        return win32::d3dx9_30::D3DXMatrixMultiply(app, cpu, out, a, b);
    case Vec4:
        return win32::d3dx9_30::D3DXVec4Transform(app, cpu, out, a, b);
    default:
        return win32::d3dx9_30::D3DXVec3Transform(app, cpu, out, a, b);
    }
}

// An import thunk (jmp [slot]): the stdcall function with its 3 arguments; it pops them with the return address.
void thunk(win32::WinApplication* app, x86::CPU& cpu, Function f)
{
    cpu.eax = call(app, cpu, f, arg(cpu, 0), arg(cpu, 1), arg(cpu, 2));
    cpu.esp += 4 + 12;
}

// A cdecl wrapper (mov eax, [esp+8 or +0xc]; mov ecx, [esp+0xc or +8]; mov edx, [esp+4]; push eax; push ecx;
// push edx; call thunk; ret): the thunk gets (edx, ecx, eax); swapped: the wrapper's second and third arguments in
// the other order. eax is the thunk's result, ecx and edx keep what the wrapper loaded.
void wrapper(win32::WinApplication* app, x86::CPU& cpu, Function f, bool swapped)
{
    const x86::reg32 a0 = arg(cpu, 0), a1 = arg(cpu, 1), a2 = arg(cpu, 2);
    const x86::reg32 second = swapped ? a2 : a1;
    const x86::reg32 third = swapped ? a1 : a2;
    cpu.eax = call(app, cpu, f, a0, second, third);
    cpu.ecx = second;
    cpu.edx = a0;
    cpu.esp += 4;
}

std::atomic<uint32_t> s_compared{0}, s_differ{0};

bool sameRegisters(const x86::CPU& a, const x86::CPU& b)
{
    return a.eax == b.eax && a.ecx == b.ecx && a.edx == b.edx && a.ebx == b.ebx && a.esp == b.esp
        && a.ebp == b.ebp && a.esi == b.esi && a.edi == b.edi && a.fpu.count == b.fpu.count;
}

// shadow_d3dx_direct: the translated body runs and its results stay; the native one runs on a copy of the
// registers with the output bytes as before and is compared with it. A difference can also come from another thread
// changing the operands while the translated body gave up the execution lock at its preemption point.
void shadow(win32::WinApplication* app, x86::CPU& cpu, Function f, Body guest, Body native, uint32_t function)
{
    const x86::reg32 out = arg(cpu, 0), a1 = arg(cpu, 1), a2 = arg(cpu, 2);
    const uint32_t bytes = f == Multiply ? 64 : 16;
    uint8_t before[64], translated[64];
    memcpy(before, rc::host(out), bytes);
    x86::CPU copy = cpu;
    guest(app, cpu);
    if (cpu.terminate)
        return;
    memcpy(translated, rc::host(out), bytes);
    memcpy(rc::host(out), before, bytes);
    native(app, copy);
    const bool same = sameRegisters(cpu, copy) && memcmp(translated, rc::host(out), bytes) == 0;
    memcpy(rc::host(out), translated, bytes);
    const uint32_t compared = s_compared.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!same)
    {
        const uint32_t differ = s_differ.fetch_add(1, std::memory_order_relaxed) + 1;
        if (differ <= 16)
            pf::logInfo("shadow_d3dx_direct: 0x%06x (%s) out 0x%08x args 0x%08x 0x%08x differ: eax 0x%08x/0x%08x "
                        "ecx 0x%08x/0x%08x edx 0x%08x/0x%08x esp 0x%08x/0x%08x, output %s",
                        function, s_names[f], out, a1, a2, cpu.eax, copy.eax, cpu.ecx, copy.ecx, cpu.edx, copy.edx,
                        cpu.esp, copy.esp, memcmp(translated, before, bytes) == 0 ? "unchanged" : "written");
    }
    if (compared % 200000 == 0)
        pf::logInfo("shadow_d3dx_direct: %u calls compared, %u differ", compared,
                    s_differ.load(std::memory_order_relaxed));
}

// The native body when the switch is on and the import bound, else the translated one; both under the shadow.
void dispatch(win32::WinApplication* app, x86::CPU& cpu, Function f, Body guest, Body native, uint32_t function)
{
    if (!bound(f) || !(enabled() || shadowOn()))
        return guest(app, cpu);
    if (shadowOn())
        return shadow(app, cpu, f, guest, native, function);
    native(app, cpu);
}

}

namespace native
{

// Import thunk of D3DXMatrixMultiply(out, a, b).
void sub_86b296(win32::WinApplication* app, x86::CPU& cpu)
{
    dispatch(app, cpu, Multiply, sub_86b296_guest,
             [](win32::WinApplication* a, x86::CPU& c) { thunk(a, c, Multiply); }, 0x86b296);
}

// Import thunk of D3DXVec4Transform(out, v, m).
void sub_86b29c(win32::WinApplication* app, x86::CPU& cpu)
{
    dispatch(app, cpu, Vec4, sub_86b29c_guest, [](win32::WinApplication* a, x86::CPU& c) { thunk(a, c, Vec4); },
             0x86b29c);
}

// Import thunk of D3DXVec3Transform(out, v, m).
void sub_86b2a2(win32::WinApplication* app, x86::CPU& cpu)
{
    dispatch(app, cpu, Vec3, sub_86b2a2_guest, [](win32::WinApplication* a, x86::CPU& c) { thunk(a, c, Vec3); },
             0x86b2a2);
}

// (out, a, b): D3DXMatrixMultiply(out, a, b).
void sub_70e040(win32::WinApplication* app, x86::CPU& cpu)
{
    dispatch(app, cpu, Multiply, sub_70e040_guest,
             [](win32::WinApplication* a, x86::CPU& c) { wrapper(a, c, Multiply, false); }, 0x70e040);
}

// (out, m, v): D3DXVec4Transform(out, v, m).
void sub_70e060(win32::WinApplication* app, x86::CPU& cpu)
{
    dispatch(app, cpu, Vec4, sub_70e060_guest,
             [](win32::WinApplication* a, x86::CPU& c) { wrapper(a, c, Vec4, true); }, 0x70e060);
}

// (out, m, v): D3DXVec3Transform(out, v, m).
void sub_70e080(win32::WinApplication* app, x86::CPU& cpu)
{
    dispatch(app, cpu, Vec3, sub_70e080_guest,
             [](win32::WinApplication* a, x86::CPU& c) { wrapper(a, c, Vec3, true); }, 0x70e080);
}

// (out, a, b): pushes (out, b, a) for 0x70e040, so D3DXMatrixMultiply(out, b, a); then add esp, 0xc (its flags are
// not read after the call) and ret. ecx is 0x70e040's second argument (b).
void sub_46efb0(win32::WinApplication* app, x86::CPU& cpu)
{
    dispatch(app, cpu, Multiply, sub_46efb0_guest,
             [](win32::WinApplication* a, x86::CPU& c) { wrapper(a, c, Multiply, true); }, 0x46efb0);
}

// jmp 0x70e060.
void sub_46efd0(win32::WinApplication* app, x86::CPU& cpu)
{
    dispatch(app, cpu, Vec4, sub_46efd0_guest,
             [](win32::WinApplication* a, x86::CPU& c) { wrapper(a, c, Vec4, true); }, 0x46efd0);
}

// jmp 0x70e080.
void sub_46efe0(win32::WinApplication* app, x86::CPU& cpu)
{
    dispatch(app, cpu, Vec3, sub_46efe0_guest,
             [](win32::WinApplication* a, x86::CPU& c) { wrapper(a, c, Vec3, true); }, 0x46efe0);
}

}
}
