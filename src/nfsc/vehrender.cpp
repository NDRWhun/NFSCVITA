// The deferred car render update's helpers: native leaf functions (vehleaf_native, shadow_vehleaf) and the timers of
// its parts (serial_detail).
//
// The leaf ports follow the translated x87 code step by step: the same double-precision operations in the same order,
// the same float stores, the compares applied to the x87 status word in the same sequence (ax keeps the last one where
// the guest stores it with fnstsw), the results pushed on the x87 stack, and the registers the guest leaves (eax, ecx,
// edx; the others restored). The Attrib lookups are integer code: the same probes, the same reads and the same
// registers. Memory below a function's entry stack pointer is dead when it returns and is written only where a
// callee reads it.

#include "vehrender.h"
#include "defer.h"
#include "framephases.h"
#include "shadow.h"

#include <native.h>
#include <platform/config.h>
#include <platform/perf.h>
#include <recomp.h>

#include <cstring>
#include <initializer_list>

namespace nfsc
{

// Translated bodies of the overridden guest functions, and translated functions called from here.
void sub_46dc30_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_46dfd0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6063e0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_401fb0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_70e290_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_70e3a0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_70e460_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_462b60_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_462dc0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_4633d0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_463480_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_463a80_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7c03c0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7af0f0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7c01f0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7c1090_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7aed00_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7c00b0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7bfe60_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7c0480_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7c0c80_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7c0730_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7c1b10_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7d5df0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_755dd0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_747860_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_490a00_guest(win32::WinApplication* app, x86::CPU& cpu);
// D3DXMatrixMultiply's import thunk (stdcall: out, a, b).
void sub_86b296(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

using x86::reg16;
using x86::reg32;
using x86::reg8;
using x86::sreg16;
using x86::sreg32;

// A constant of the read-only data.
double constant(reg32 address)
{
    return rc::ldf32a(address);
}

reg32 floatBits(float value)
{
    reg32 bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

bool s_nativeRead = false;
bool s_native = false;
shadow::Group s_shadow("shadow_vehleaf");

bool leafNative()
{
    if (!s_nativeRead)
    {
        s_native = pf::Config::getBool("vehleaf_native", true);
        s_nativeRead = true;
    }
    return s_native;
}

// The translated body runs: the switch is off, or a compare of this group runs the translated side (its nested calls
// stay translated).
bool translated()
{
    return !leafNative() || s_shadow.running();
}

// ax after fnstsw: the status word of the last compare in the low half.
reg32 withStatus(const x86::CPU& cpu, reg32 eax)
{
    return (eax & 0xffff0000u) | cpu.fpu.status.word;
}

// bSin of a 16-bit angle (0x46dc30 after its argument is zero-extended): the angle in radians folded into
// -pi/2..pi/2 with a sign, then the odd polynomial to x^9.
double sine(x86::CPU& cpu, reg32 angle)
{
    double x = double(sreg32(angle)) * constant(0x9c6b7c);
    double sign = constant(0x9c2478);
    cpu.fpu.compare(x, constant(0x9c6ba4));
    if (__builtin_isgreaterequal(x, constant(0x9c6ba4)))
    {
        x = x - constant(0x9c6ba0);
    }
    else
    {
        cpu.fpu.compare(x, constant(0x9c33b8));
        if (__builtin_isgreaterequal(x, constant(0x9c33b8)))
        {
            x = x - constant(0x9c6b9c);
            sign = constant(0x9c2914);
        }
    }
    const double x2 = x * x;
    const double x3 = x2 * x;
    const double x5 = x3 * x2;
    const double x7 = x5 * x2;
    double sum = x - x3 * constant(0x9c6b98);
    sum = sum + x5 * constant(0x9c6b94);
    sum = sum - x7 * constant(0x9c6b90);
    sum = sum + (x7 * x2) * constant(0x9c6b8c);
    return sum * sign;
}

// The registers a port leaves that its guest body changes.
struct Regs
{
    reg32 eax, ecx, edx;
};

// bATan (cdecl: x, y), 0x46dfd0, with its arguments at args: the 16-bit angle of (x, y) from the arctangent table at
// 0xa4da60 by octant; a negative x is stored back negated.
Regs arcTangent(x86::CPU& cpu, reg32 args, reg32 eax, reg32 ecx, reg32 edx)
{
    const double zero = constant(0x9c248c);
    const double scale = constant(0x9c5834);
    const double x = rc::ldf32(args);
    cpu.fpu.compare(x, zero);
    eax = withStatus(cpu, eax);
    reg32 octant = 0;
    if (x < zero)
    {
        octant = 1;
        rc::stf32(args, float(-x));
    }
    double y = rc::ldf32(args + 4);
    cpu.fpu.compare(y, zero);
    eax = withStatus(cpu, eax);
    if (y < zero)
    {
        octant ^= 3;
        y = -y;
    }
    const double ax = rc::ldf32(args);
    cpu.fpu.compare(ax, y);
    eax = withStatus(cpu, eax);
    if (__builtin_isgreater(ax, y))
    {
        const x86::reg64 q = x86::reg64(x86::truncInteger64((y / ax) * scale));
        eax = reg32(q);
        ecx = reg32(sreg32(eax) >> 8) * 2 + 0xa4da60u;
        edx = rc::ld16(ecx);
        ecx = rc::ld16(ecx + 2);
        ecx -= edx;
        eax &= 0xff;
        ecx = reg32(sreg32(ecx * eax) >> 8) + edx;
    }
    else
    {
        cpu.fpu.compare(y, ax);
        eax = withStatus(cpu, eax);
        if (__builtin_isgreater(y, ax))
        {
            const x86::reg64 q = x86::reg64(x86::truncInteger64((ax / y) * scale));
            eax = reg32(q);
            edx = reg32(sreg32(eax) >> 8);
            reg32 edi = rc::ld16(edx * 2 + 0xa4da62u);
            ecx = edx * 2 + 0xa4da60u;
            edx = (edx & 0xffff0000u) | rc::ld16(ecx);
            ecx = edx & 0xffffu;
            edi -= ecx;
            eax &= 0xff;
            edi = reg32(sreg32(edi * eax) >> 8);
            ecx = 0x4000u - edi - edx;
        }
        else
        {
            cpu.fpu.compare(y, zero);
            eax = withStatus(cpu, eax);
            ecx = y == zero ? 0 : 0x2000u;
        }
    }
    if (octant == 0)
        eax = (eax & 0xffff0000u) | (ecx & 0xffffu);
    else if (octant == 3)
        eax = 0u - ecx;
    else if (octant == 1)
        eax = 0x8000u - ecx;
    else
        eax = ecx + 0x8000u;
    return { eax, ecx, edx };
}

// The rotation matrix about z of a 16-bit angle (0x70e290) at out: cos and sin from bSin of angle + 0x4000 and of
// angle, the identity elsewhere. Returns the cosine's bits (ecx when the guest returns).
reg32 rotationZ(x86::CPU& cpu, reg32 out, reg32 angle)
{
    const float c = float(sine(cpu, (angle + 0x4000u) & 0xffffu));
    const double s = sine(cpu, angle & 0xffffu);
    const reg32 cosine = floatBits(c);
    rc::st32(out, cosine);
    rc::stf32(out + 4, float(s));
    rc::st32(out + 0x14, cosine);
    rc::stf32(out + 0x10, float(-s));
    for (const reg32 k : { 8u, 0xcu, 0x18u, 0x1cu, 0x20u, 0x24u, 0x2cu, 0x30u, 0x34u, 0x38u })
        rc::st32(out + k, 0);
    rc::st32(out + 0x28, 0x3f800000u);
    rc::st32(out + 0x3c, 0x3f800000u);
    return cosine;
}

// out = a * rotation through D3DXMatrixMultiply's thunk, called from the guest frame: ebp the frame, esi as the guest
// has it, the three arguments and the return address below sp.
void multiply(win32::WinApplication* app, x86::CPU& cpu, reg32 sp, reg32 out, reg32 a, reg32 rotation, reg32 ret)
{
    rc::st32(sp - 4, rotation);
    rc::st32(sp - 8, a);
    rc::st32(sp - 12, out);
    rc::st32(sp - 16, ret);
    cpu.eax = a;
    cpu.ecx = out;
    cpu.edx = rotation;
    cpu.esp = sp - 16;
    sub_86b296(app, cpu);
}

// Attrib layout entry data (thiscall: layout, index; ret 4), 0x462b60: the index-th element, 0 past the count.
reg32 layoutData(reg32 layout, reg32 index)
{
    if (index >= rc::ld16(layout + 2))
        return 0;
    const reg32 stride = rc::ld16(layout + 4);
    const reg32 base = layout + ((reg32(rc::ld16(layout + 6)) >> 12) & 8);
    if (!stride)
        return rc::ld32(base + index * 4 + 8);
    return stride * index + base + 8;
}

// Attrib hash table slot of a key (thiscall: table, key; ret 4), 0x462dc0: the key rotated by the table's shift
// modulo its size, then linear probing up to the start slot's probe count; the size when the key is absent or the
// table empty. ecx and edx as the guest leaves them (ecx the table, edx unchanged on the early return).
Regs hashSlot(reg32 table, reg32 key, reg32 edx)
{
    const reg32 size = rc::ld16(table + 4);
    if (!rc::ld16(table + 6) || !key)
        return { size, table, edx };
    const reg32 shift = rc::ld8(table + 0xb);
    const reg32 entries = rc::ld32(table);
    const reg32 hash = (key >> ((32u - shift) & 31u)) | (key << (shift & 31u));
    // div with edx 0, as the translated code divides (a zero size included).
    reg32 slot = rc::divideUnsigned(0, hash, size).remainder;
    auto keyAt = [entries](reg32 at) {
        const reg32 entry = entries + at * 12;
        return (rc::ld8(entry + 0xb) & 0x30) || rc::ld32(entry + 4) != entry ? rc::ld32(entry) : 0u;
    };
    const reg32 probes = rc::ld8(entries + slot * 12 + 0xa);
    for (reg32 i = 0; i < probes; ++i)
    {
        if (keyAt(slot) == key)
            break;
        slot = rc::divideUnsigned(0, slot + 1, size).remainder;
    }
    return { keyAt(slot) == key ? slot : size, slot * 3, slot };
}

// Attrib collection lookup through the parents (thiscall: collection, key, collection out; ret 8), 0x4633d0: the
// entry of the key in the collection or the nearest parent holding it, else in the class's default table; out the
// collection it came from (the collection itself for the class table), 0 and eax 0 when absent.
Regs collectionLookup(reg32 collection, reg32 key, reg32 out, Regs r)
{
    // One table probed: whether the entry was found (eax, ecx and edx as the guest leaves them either way).
    auto probe = [&](reg32 table) {
        const Regs slot = hashSlot(table, key, r.edx);
        r.eax = slot.eax;
        r.edx = slot.edx;
        r.ecx = rc::ld16(table + 4);
        if (r.eax >= r.ecx)
            return false;
        r.edx = r.eax * 3;
        const reg32 base = rc::ld32(table);
        const reg8 flags = rc::ld8(base + r.edx * 4 + 0xb);
        r.ecx = (r.ecx & 0xffffff00u) | flags;
        r.eax = base + r.edx * 4;
        if (!(flags & 0x30) && rc::ld32(r.eax + 4) == r.eax)
            return false;
        return r.eax != 0;
    };
    r.ecx = collection;
    if (collection)
    {
        reg32 at = collection;
        do
        {
            if (key && probe(at))
            {
                rc::st32(out, at);
                r.ecx = out;
                return r;
            }
            at = rc::ld32(at + 0xc);
        } while (at);
    }
    r.eax = rc::ld32(collection + 0x18);
    if (r.eax)
    {
        r.edx = rc::ld32(collection + 0x14);
        const reg32 table = rc::ld32(r.edx + 4) + 8;
        if (key && probe(table))
        {
            rc::st32(out, collection);
            r.ecx = out;
            return r;
        }
    }
    rc::st32(out, 0);
    r.eax = 0;
    r.edx = out;
    return r;
}

// Attrib::Collection::GetData (ecx collection; key, index; ret 8), 0x463480, with its arguments at args: the key's
// entry looked up (its collection stored over the key argument), then the data: an array's index-th element through
// the layout, else the inline value, the collection's data block, the class's data block or the entry's pointer.
Regs collectionData(reg32 collection, reg32 args, Regs r)
{
    const reg32 index = rc::ld32(args + 4);
    r = collectionLookup(collection, rc::ld32(args), args, { args, r.ecx, rc::ld32(args) });
    if (!r.eax)
        return r;
    const reg8 flags = rc::ld8(r.eax + 0xb);
    r.ecx = (r.ecx & 0xffffff00u) | flags;
    if (flags & 2)
    {
        if (flags & 0x10)
        {
            r.edx = rc::ld32(r.eax + 4);
            r.ecx = rc::ld32(rc::ld32(args) + 0x18) + r.edx;
        }
        else if (flags & 0x20)
        {
            r.edx = rc::ld32(args);
            r.ecx = rc::ld32(r.edx + 0x14);
            r.edx = rc::ld32(r.ecx + 4);
            r.ecx = rc::ld32(r.edx + 0x2c);
            r.edx = rc::ld32(r.eax + 4);
            r.ecx += r.edx;
        }
        else
        {
            r.ecx = rc::ld32(r.eax + 4);
        }
        // The layout entry call's argument slot below the arguments' return address.
        rc::st32(args - 8, index);
        r.eax = layoutData(r.ecx, index);
        r.edx = index;
        return r;
    }
    if (flags & 0x40)
    {
        r.ecx = r.eax + 4;
    }
    else if (flags & 0x10)
    {
        r.edx = rc::ld32(r.eax + 4);
        r.ecx = rc::ld32(rc::ld32(args) + 0x18) + r.edx;
    }
    else if (flags & 0x20)
    {
        r.edx = rc::ld32(args);
        r.ecx = rc::ld32(r.edx + 0x14);
        r.edx = rc::ld32(r.ecx + 4);
        r.ecx = rc::ld32(r.edx + 0x2c) + rc::ld32(r.eax + 4);
    }
    else
    {
        r.ecx = rc::ld32(r.eax + 4);
    }
    r.eax = r.ecx;
    return r;
}

// ---- Ports (MethodPtr form: the shadow compare runs them directly) -----------------------------------------------

// bSin(unsigned short) (cdecl), 0x46dc30: the argument is stored back zero-extended; the result in st0.
void sinePort(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 angle = rc::ld16(cpu.esp + 4);
    rc::st32(cpu.esp + 4, angle);
    const double value = sine(cpu, angle);
    cpu.eax = cpu.fpu.status.word;
    cpu.fpu.push(x86::Float(value));
    cpu.esp += 4;
}

// bATan(float, float) (cdecl), 0x46dfd0: the angle in ax.
void arcTangentPort(win32::WinApplication*, x86::CPU& cpu)
{
    const Regs r = arcTangent(cpu, cpu.esp + 4, cpu.eax, cpu.ecx, cpu.edx);
    cpu.eax = r.eax;
    cpu.ecx = r.ecx;
    cpu.edx = r.edx;
    cpu.esp += 4;
}

// VU0_Atan2(y, x) (cdecl), 0x6063e0: arguments of magnitude at most the epsilon taken as 0, bATan(x, y), the angle
// scaled to radians in st0; the sign-extended angle is stored over the x argument.
void atan2Port(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 e = cpu.esp;
    const double zero = constant(0x9c248c);
    const double epsilon = constant(0x9d77f8);
    reg32 eax = cpu.eax, ecx = cpu.ecx;
    // The value, or 0 when its magnitude is at most the epsilon.
    auto significant = [&](reg32 at) {
        const double v = rc::ldf32(at);
        cpu.fpu.compare(v, zero);
        eax = withStatus(cpu, eax);
        const double magnitude = v < zero ? -v : v;
        cpu.fpu.compare(magnitude, epsilon);
        eax = withStatus(cpu, eax);
        return __builtin_isgreater(magnitude, epsilon);
    };
    reg32 x = 0;
    if (significant(e + 8))
    {
        x = rc::ld32(e + 8);
        eax = x;
    }
    rc::st32(e - 4, x);
    reg32 y = 0;
    if (significant(e + 4))
    {
        ecx = rc::ld32(e + 4);
        y = ecx;
    }
    rc::st32(e + 8, y);
    // bATan's arguments and return address below the local.
    rc::st32(e - 8, y);
    rc::st32(e - 12, x);
    rc::st32(e - 16, 0x606459u);
    const Regs r = arcTangent(cpu, e - 12, x, ecx, y);
    const reg32 angle = reg32(sreg32(sreg16(reg16(r.eax))));
    rc::st32(e + 8, angle);
    cpu.eax = r.eax;
    cpu.ecx = angle;
    cpu.edx = r.edx;
    cpu.fpu.push(x86::Float(double(sreg32(angle)) * constant(0x9c2670)));
    cpu.esp = e + 4;
}

// (x - low) / (high - low) clamped to 0..1, 0 for a range up to the epsilon (cdecl: x, low, high), 0x401fb0: the
// unclamped quotient is stored over the low argument; the result in st0.
void rampPort(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 e = cpu.esp;
    const double x = rc::ldf32(e + 4), low = rc::ldf32(e + 8), high = rc::ldf32(e + 0xc);
    const double zero = constant(0x9c248c), one = constant(0x9c2478);
    const double range = high - low;
    cpu.fpu.compare(range, constant(0x9c1760));
    cpu.eax = withStatus(cpu, cpu.eax);
    double result = zero;
    if (__builtin_isgreater(range, constant(0x9c1760)))
    {
        const float t = float((x - low) / range);
        rc::stf32(e + 8, t);
        cpu.fpu.compare(double(t), one);
        cpu.eax = withStatus(cpu, cpu.eax);
        if (!(double(t) < one))
        {
            result = one;
        }
        else
        {
            cpu.fpu.compare(zero, double(t));
            cpu.eax = withStatus(cpu, cpu.eax);
            result = zero > double(t) ? zero : double(t);
        }
    }
    cpu.fpu.push(x86::Float(result));
    cpu.esp = e + 4;
}

// The rotation matrix about z of a 16-bit angle (cdecl: out, angle), 0x70e290.
void rotationZPort(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 out = rc::ld32(cpu.esp + 4);
    cpu.ecx = rotationZ(cpu, out, rc::ld32(cpu.esp + 8));
    cpu.eax = out;
    cpu.edx = 0x3f800000u;
    cpu.esp += 4;
}

// out = a * the rotation about y of a 16-bit angle (cdecl: out, a, angle), 0x70e3a0: the rotation built in the
// guest frame, the product through D3DXMatrixMultiply.
void rotateYPort(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 e = cpu.esp;
    const reg32 ebp = cpu.ebp, esi = cpu.esi;
    const reg32 out = rc::ld32(e + 4), a = rc::ld32(e + 8), angle = rc::ld32(e + 0xc);
    const reg32 frame = e - 4;
    const reg32 sp = (frame & ~0xfu) - 0x4c;
    rc::st32(frame, ebp);
    rc::st32(sp - 4, esi);
    const float c = float(sine(cpu, (angle + 0x4000u) & 0xffffu));
    const double s = sine(cpu, angle & 0xffffu);
    const reg32 m = sp + 0xc;
    const reg32 cosine = floatBits(c);
    rc::st32(sp + 8, cosine);
    rc::st32(m, cosine);
    rc::stf32(m + 8, float(-s));
    rc::stf32(m + 0x20, float(s));
    rc::st32(m + 0x28, cosine);
    for (const reg32 k : { 4u, 0xcu, 0x10u, 0x18u, 0x1cu, 0x24u, 0x2cu, 0x30u, 0x34u, 0x38u })
        rc::st32(m + k, 0);
    rc::st32(m + 0x14, 0x3f800000u);
    rc::st32(m + 0x3c, 0x3f800000u);
    cpu.ebp = frame;
    cpu.esi = angle;
    multiply(app, cpu, sp - 4, out, a, m, 0x70e44cu);
    if (cpu.terminate)
        return;
    cpu.esi = esi;
    cpu.ebp = ebp;
    cpu.esp = e + 4;
}

// out = a * the rotation about z of a 16-bit angle (cdecl: out, a, angle), 0x70e460.
void rotateZPort(win32::WinApplication* app, x86::CPU& cpu)
{
    const reg32 e = cpu.esp;
    const reg32 ebp = cpu.ebp;
    const reg32 out = rc::ld32(e + 4), a = rc::ld32(e + 8), angle = rc::ld32(e + 0xc);
    const reg32 frame = e - 4;
    const reg32 sp = (frame & ~0xfu) - 0x40;
    rc::st32(frame, ebp);
    rotationZ(cpu, sp, angle);
    cpu.ebp = frame;
    multiply(app, cpu, sp, out, a, sp, 0x70e48bu);
    if (cpu.terminate)
        return;
    cpu.ebp = ebp;
    cpu.esp = e + 4;
}

void layoutDataPort(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 index = rc::ld32(cpu.esp + 4);
    cpu.eax = layoutData(cpu.ecx, index);
    cpu.edx = index;
    cpu.esp += 8;
}

void hashSlotPort(win32::WinApplication*, x86::CPU& cpu)
{
    const Regs r = hashSlot(cpu.ecx, rc::ld32(cpu.esp + 4), cpu.edx);
    cpu.eax = r.eax;
    cpu.ecx = r.ecx;
    cpu.edx = r.edx;
    cpu.esp += 8;
}

void collectionLookupPort(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 e = cpu.esp;
    const Regs r = collectionLookup(cpu.ecx, rc::ld32(e + 4), rc::ld32(e + 8), { cpu.eax, cpu.ecx, cpu.edx });
    cpu.eax = r.eax;
    cpu.ecx = r.ecx;
    cpu.edx = r.edx;
    cpu.esp = e + 12;
}

void collectionDataPort(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 e = cpu.esp;
    const Regs r = collectionData(cpu.ecx, e + 4, { cpu.eax, cpu.ecx, cpu.edx });
    cpu.eax = r.eax;
    cpu.ecx = r.ecx;
    cpu.edx = r.edx;
    cpu.esp = e + 12;
}

// Attrib::Instance::GetAttributePointer (thiscall: instance, key, index; ret 8), 0x463a80: GetData of the
// instance's collection, 0 without one.
void attributePointerPort(win32::WinApplication*, x86::CPU& cpu)
{
    const reg32 e = cpu.esp;
    const reg32 collection = rc::ld32(cpu.ecx);
    if (!collection)
    {
        cpu.eax = 0;
        cpu.ecx = 0;
        cpu.esp = e + 12;
        return;
    }
    const Regs r = collectionData(collection, e + 4, { cpu.eax, collection, cpu.edx });
    cpu.eax = r.eax;
    cpu.ecx = r.ecx;
    cpu.edx = r.edx;
    cpu.esp = e + 12;
}

// A leaf: compared with shadow_vehleaf, native with vehleaf_native, else translated. live: the registers compared,
// those the translated body hands back (it leaves out the ones no caller reads; the port sets them as the x86 code
// does).
void leaf(const char* name, win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr guest, win32::MethodPtr port,
          std::initializer_list<shadow::Region> regions, reg32 live = shadow::AllRegisters)
{
    if (s_shadow.active())
    {
        s_shadow.call(name, app, cpu, guest, port, regions, live);
        return;
    }
    if (translated())
        guest(app, cpu);
    else
        port(app, cpu);
}

// A part of the deferred updates timed with serial_detail.
void timed(phases::VehiclePart part, win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr guest)
{
    if (!defer::detailTiming())
    {
        guest(app, cpu);
        return;
    }
    const uint32_t start = pf::perf::now();
    guest(app, cpu);
    phases::vehiclePart(part, pf::perf::now() - start);
}

}

namespace vehrender
{

void logShadow()
{
    s_shadow.log();
}

}

namespace native
{

void sub_46dc30(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("bSin 0x46dc30", app, cpu, &sub_46dc30_guest, &sinePort, { { cpu.esp, 8 } });
}

void sub_46dfd0(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("bATan 0x46dfd0", app, cpu, &sub_46dfd0_guest, &arcTangentPort, { { cpu.esp, 12 } });
}

void sub_6063e0(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("VU0_Atan2 0x6063e0", app, cpu, &sub_6063e0_guest, &atan2Port, { { cpu.esp, 12 } });
}

void sub_401fb0(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("ramp 0x401fb0", app, cpu, &sub_401fb0_guest, &rampPort, { { cpu.esp, 16 } });
}

void sub_70e290(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("rotation z 0x70e290", app, cpu, &sub_70e290_guest, &rotationZPort,
         { { cpu.esp, 12 }, { rc::ld32(cpu.esp + 4), 0x40 } }, 0xf8);
}

void sub_70e3a0(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("rotate y 0x70e3a0", app, cpu, &sub_70e3a0_guest, &rotateYPort,
         { { cpu.esp, 16 }, { rc::ld32(cpu.esp + 4), 0x40 } }, 0xf9);
}

void sub_70e460(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("rotate z 0x70e460", app, cpu, &sub_70e460_guest, &rotateZPort,
         { { cpu.esp, 16 }, { rc::ld32(cpu.esp + 4), 0x40 } }, 0xf9);
}

void sub_462b60(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("layout data 0x462b60", app, cpu, &sub_462b60_guest, &layoutDataPort, { { cpu.esp, 8 } });
}

void sub_462dc0(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("hash slot 0x462dc0", app, cpu, &sub_462dc0_guest, &hashSlotPort, { { cpu.esp, 8 } }, 0xfd);
}

void sub_4633d0(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("collection lookup 0x4633d0", app, cpu, &sub_4633d0_guest, &collectionLookupPort,
         { { cpu.esp, 12 }, { rc::ld32(cpu.esp + 8), 4 } });
}

void sub_463480(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("GetData 0x463480", app, cpu, &sub_463480_guest, &collectionDataPort, { { cpu.esp, 12 } });
}

void sub_463a80(win32::WinApplication* app, x86::CPU& cpu)
{
    leaf("GetAttributePointer 0x463a80", app, cpu, &sub_463a80_guest, &attributePointerPort, { { cpu.esp, 12 } });
}

// serial_detail timers of the deferred car render update's parts (CarRenderConn::Update's callees, the tires' world
// position, effects and skids), every effect update, the spawned particles' world hits and the camera movers.
void sub_7c03c0(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleParts, app, cpu, &sub_7c03c0_guest);
}

void sub_7af0f0(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleBuildMatrix, app, cpu, &sub_7af0f0_guest);
}

void sub_7c01f0(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleSteering, app, cpu, &sub_7c01f0_guest);
}

void sub_7c1090(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleTires, app, cpu, &sub_7c1090_guest);
}

void sub_7aed00(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleTireWorld, app, cpu, &sub_7aed00_guest);
}

void sub_7c00b0(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleTireFx, app, cpu, &sub_7c00b0_guest);
}

void sub_7bfe60(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleTireSkids, app, cpu, &sub_7bfe60_guest);
}

void sub_7c0480(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleRoadNoise, app, cpu, &sub_7c0480_guest);
}

void sub_7c0c80(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleBody, app, cpu, &sub_7c0c80_guest);
}

void sub_7c0730(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleEngine, app, cpu, &sub_7c0730_guest);
}

void sub_7c1b10(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleRenderMatrix, app, cpu, &sub_7c1b10_guest);
}

void sub_7d5df0(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleEffects, app, cpu, &sub_7d5df0_guest);
}

void sub_755dd0(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleAcidEffects, app, cpu, &sub_755dd0_guest);
}

void sub_747860(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleParticleHits, app, cpu, &sub_747860_guest);
}

void sub_490a00(win32::WinApplication* app, x86::CPU& cpu)
{
    timed(phases::VehicleCameraMovers, app, cpu, &sub_490a00_guest);
}

}
}
