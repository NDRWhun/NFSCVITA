// The front end's render tree walk natively (hudwalk_native): FEngine::RenderGroup (0x5f7000, thiscall on the
// engine: group, matrix, view matrix, context; ret 0x10) and FEngine::RenderObject (0x5f2860, thiscall: object,
// matrix, context; ret 0xc), with the leaves they call inlined: the quaternion matrix (0x5eb430), the vector
// transform (0x5eb560) and the 4x4 product (0x5f1c00), in the translated code's double steps and float stores. The
// walk collects the visible objects with their depth into the engine's render list (+0x110, count +0x10c), numbers
// the groups' render contexts (+0xd4) and stores each object's context; the renderer's visibility test (inlined when
// it is cFEngGameInterface::IsFEObjectVisible, 0x5720b0) and GenerateRenderContext stay guest calls with the
// translated code's stack, arguments and registers. The local matrices live on the host (the guest's copies on its
// stack are not read once the calls return). shadow_hudwalk plans each outermost call natively (without the context
// calls), runs the translated code, plans it again and compares the planned stores and the result register with what
// it left when both plans agree.

#include "hudports.h"

#include <platform/config.h>
#include <platform/log.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace nfsc
{

// Translated bodies of the overridden functions.
void sub_5f7000_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5f2860_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace hud
{

namespace
{

const x86::reg32 VisibleTest = 0x5720b0;    // cFEngGameInterface::IsFEObjectVisible
const x86::reg32 GroupType = 5;
const unsigned MaxReports = 16;

bool walkNative()
{
    static const bool s_on = pf::Config::getBool("hudwalk_native", true);
    return s_on;
}

bool walkShadow()
{
    static const bool s_on = pf::Config::getBool("shadow_hudwalk", false);
    return s_on;
}

// Set while the translated walk of a shadowed call runs: its inner calls stay translated.
bool s_shadowing = false;
unsigned s_compared = 0, s_differ = 0, s_unplanned = 0, s_changed = 0, s_reports = 0;

// The guest's loads and stores, or a plan: stores kept in a list (later loads see them), guest memory untouched.
struct Store
{
    x86::reg32 address;
    uint32_t value;
    uint8_t size;
};

struct Memory
{
    bool plan = false;
    std::vector<Store> stores;
    // A plan's values of words as they were before the call (not stores, not compared).
    std::vector<Store> before;

    static bool find(const std::vector<Store>& list, x86::reg32 a, uint8_t size, uint32_t& value)
    {
        for (size_t i = list.size(); i-- > 0;)
        {
            if (list[i].address == a && list[i].size == size)
            {
                value = list[i].value;
                return true;
            }
        }
        return false;
    }

    uint32_t ld32(x86::reg32 a) const
    {
        uint32_t v;
        if (plan && (find(stores, a, 4, v) || find(before, a, 4, v)))
            return v;
        return rc::ld32(a);
    }

    uint16_t ld16(x86::reg32 a) const
    {
        uint32_t v;
        if (plan && (find(stores, a, 2, v) || find(before, a, 2, v)))
            return uint16_t(v);
        return rc::ld16(a);
    }

    void st32(x86::reg32 a, uint32_t v)
    {
        if (plan)
            stores.push_back({ a, v, 4 });
        else
            rc::st32(a, v);
    }

    void st16(x86::reg32 a, uint16_t v)
    {
        if (plan)
            stores.push_back({ a, v, 2 });
        else
            rc::st16(a, v);
    }
};

uint32_t bits(float f)
{
    return __builtin_bit_cast(uint32_t, f);
}

// 0x5eb430 (thiscall: quaternion x, y, z, w; out): the rotation matrix, its temporaries rounded to float where the
// guest stores them.
void quaternionMatrix(x86::reg32 q, float* out)
{
    const double qx = rc::ldf32(q), qy = rc::ldf32(q + 4), qz = rc::ldf32(q + 8), qw = rc::ldf32(q + 12);
    const double x2 = qx + qx;
    const double y2 = qy + qy;
    const float z2 = float(qz + qz);
    const float xx = float(x2 * qx);
    const float xy = float(y2 * qx);
    const float xz = float(double(z2) * qx);
    const float yy = float(y2 * qy);
    const float yz = float(double(z2) * qy);
    const float zz = float(double(z2) * qz);
    const float xw = float(x2 * qw);
    const double yw = y2 * qw;
    const double zw = double(z2) * qw;
    out[3] = out[7] = out[11] = out[12] = out[13] = out[14] = 0.0f;
    out[0] = float(1.0 - (double(zz) + double(yy)));
    out[15] = 1.0f;
    out[4] = float(double(xy) - zw);
    out[8] = float(yw + double(xz));
    out[1] = float(zw + double(xy));
    out[5] = float(1.0 - (double(zz) + double(xx)));
    out[9] = float(double(yz) - double(xw));
    out[2] = float(double(xz) - yw);
    out[6] = float(double(xw) + double(yz));
    out[10] = float(1.0 - (double(yy) + double(xx)));
}

// 0x5eb560 (cdecl: out, matrix, vector): the point transformed, each term in the guest's order.
void transformPoint(const float* m, const float* v, float* out)
{
    const double v0 = v[0], v1 = v[1], v2 = v[2];
    const double y = ((double(m[9]) * v2 + double(m[1]) * v0) + double(m[5]) * v1) + double(m[13]);
    const double z = ((double(m[10]) * v2 + double(m[2]) * v0) + double(m[6]) * v1) + double(m[14]);
    const double x = ((double(m[8]) * v2 + double(m[4]) * v1) + double(m[0]) * v0) + double(m[12]);
    out[0] = float(x);
    out[1] = float(y);
    out[2] = float(z);
}

// 0x5f1c00 (cdecl: out, a, b): each element's four products summed in the guest's order.
void product(const float* a, const float* b, float* out)
{
    auto p = [](float u, float v) { return double(u) * double(v); };
    float r[16];
    r[0] = float(((p(a[0], b[0]) + p(b[3], a[12])) + p(b[2], a[8])) + p(b[1], a[4]));
    r[1] = float(((p(a[13], b[3]) + p(a[1], b[0])) + p(b[1], a[5])) + p(a[9], b[2]));
    r[2] = float(((p(a[10], b[2]) + p(a[6], b[1])) + p(a[2], b[0])) + p(b[3], a[14]));
    r[3] = float(((p(a[7], b[1]) + p(a[15], b[3])) + p(b[2], a[11])) + p(b[0], a[3]));
    r[4] = float(((p(b[6], a[8]) + p(a[4], b[5])) + p(b[7], a[12])) + p(b[4], a[0]));
    r[5] = float(((p(b[6], a[9]) + p(b[4], a[1])) + p(b[5], a[5])) + p(b[7], a[13]));
    r[6] = float(((p(b[7], a[14]) + p(b[6], a[10])) + p(a[6], b[5])) + p(b[4], a[2]));
    r[7] = float(((p(a[15], b[7]) + p(b[6], a[11])) + p(b[4], a[3])) + p(a[7], b[5]));
    r[8] = float(((p(b[10], a[8]) + p(b[9], a[4])) + p(b[11], a[12])) + p(b[8], a[0]));
    r[9] = float(((p(b[10], a[9]) + p(b[8], a[1])) + p(b[9], a[5])) + p(b[11], a[13]));
    r[10] = float(((p(b[11], a[14]) + p(b[10], a[10])) + p(a[6], b[9])) + p(b[8], a[2]));
    r[11] = float(((p(a[15], b[11]) + p(b[10], a[11])) + p(b[8], a[3])) + p(a[7], b[9]));
    r[12] = float(((p(b[14], a[8]) + p(b[13], a[4])) + p(b[15], a[12])) + p(b[12], a[0]));
    r[13] = float(((p(b[14], a[9]) + p(b[12], a[1])) + p(b[13], a[5])) + p(b[15], a[13]));
    r[14] = float(((p(b[15], a[14]) + p(b[14], a[10])) + p(a[6], b[13])) + p(b[12], a[2]));
    r[15] = float(((p(a[15], b[15]) + p(b[14], a[11])) + p(b[12], a[3])) + p(a[7], b[13]));
    memcpy(out, r, sizeof(r));
}

void loadMatrix(x86::reg32 m, float* out)
{
    for (int k = 0; k < 16; ++k)
        out[k] = rc::ldf32(m + 4 * x86::reg32(k));
}

// One walk: the guest state it runs on and the registers the translated code would hold.
struct Walk
{
    win32::WinApplication* app;
    x86::CPU& cpu;
    Memory mem;
    x86::reg32 fpuCount;
    // eax and edx as the translated code leaves them (eaxKnown false in a plan after a context call it skipped).
    x86::reg32 eax = 0, edx = 0;
    bool eaxKnown = true;
    bool unplanned = false;
    uint16_t fpuStatus = 0;

    // A guest method of the renderer (thiscall) with its stack arguments already stored at esp + 4...; the return
    // address is stored at esp. Registers as the translated code holds them at the call.
    bool guest(x86::reg32 target, x86::reg32 esp, x86::reg32 returnAddress, x86::reg32 site, x86::reg32 ecx,
               x86::reg32 callEax, x86::reg32 callEdx, x86::reg32 ebx, x86::reg32 esi, x86::reg32 edi, x86::reg32 ebp)
    {
        rc::st32(esp, returnAddress);
        cpu.ip = target;
        cpu.eax = callEax;
        cpu.ecx = ecx;
        cpu.edx = callEdx;
        cpu.ebx = ebx;
        cpu.esi = esi;
        cpu.edi = edi;
        cpu.ebp = ebp;
        cpu.esp = esp;
        cpu.fpu.count = fpuCount;
        app->dynamic_call(target, cpu);
        if (cpu.terminate)
            return false;
        RC_FPU_CALL(cpu, fpuCount, site);
        eax = cpu.eax;
        edx = cpu.edx;
        return true;
    }

    // The renderer's visibility test of an object (vtable +0x50, one argument at esp + 4, ret 4); eax and edx as it
    // leaves them. Inlined when it is IsFEObjectVisible; a plan cannot make any other.
    bool visible(x86::reg32 renderer, x86::reg32 object, x86::reg32 esp, x86::reg32 returnAddress, x86::reg32 site,
                 x86::reg32 ebx, x86::reg32 esi, x86::reg32 edi, x86::reg32 ebp)
    {
        const x86::reg32 table = mem.ld32(renderer);
        const x86::reg32 target = mem.ld32(table + 0x50);
        if (target == VisibleTest)
        {
            if (!mem.plan)
                app->allowPreemption(cpu);
            eax = (object && !(rc::ld8(object + 0x1c) & 1)) ? 1 : 0;
            return true;
        }
        if (mem.plan)
        {
            unplanned = true;
            return false;
        }
        rc::st32(esp + 4, object);
        return guest(target, esp, returnAddress, site, renderer, table, edx, ebx, esi, edi, ebp);
    }

    bool object(x86::reg32 engine, x86::reg32 object, const float* matrix, x86::reg32 matrixGuest, uint16_t context,
                x86::reg32 entry, x86::reg32 ebp);
    bool group(x86::reg32 engine, x86::reg32 group, const float* matrix, x86::reg32 matrixGuest, x86::reg32 view,
               uint16_t context, x86::reg32 entry, x86::reg32 ebp);
};

// FEngine::RenderObject; entry: the guest esp at its entry (the return address slot). matrix: the host copy of the
// caller's matrix, or null with matrixGuest its guest address.
bool Walk::object(x86::reg32 engine, x86::reg32 object, const float* matrix, x86::reg32 matrixGuest,
                  uint16_t context, x86::reg32 entry, x86::reg32 ebp)
{
    const x86::reg32 e = entry - 0x24;
    const x86::reg32 data = mem.ld32(object + 0x2c);
    if (!mem.ld32(data + 0xc))
    {
        eax = 0;
        eaxKnown = true;
        return true;
    }
    const x86::reg32 renderer = mem.ld32(engine + 0x108);
    if (!visible(renderer, object, e - 8, 0x5f2886, 0x5f2883, object, engine, data, ebp))
        return false;
    eaxKnown = true;
    if (!uint8_t(eax))
        return true;
    float local[16];
    if (!matrix)
    {
        loadMatrix(matrixGuest, local);
        matrix = local;
    }
    const float v[3] = { float(double(rc::ldf32(data + 0x10)) + double(rc::ldf32(data + 0x1c))),
                         float(double(rc::ldf32(data + 0x14)) + double(rc::ldf32(data + 0x20))),
                         float(double(rc::ldf32(data + 0x18)) + double(rc::ldf32(data + 0x24))) };
    float out[3];
    transformPoint(matrix, v, out);
    // fcomp with 0.0, fnstsw ax, test ah, 0x41, jnp: listed when the depth is above 0 or unordered.
    uint16_t status;
    if (mem.plan)
    {
        auto fpu = cpu.fpu;
        fpu.status.word = fpuStatus;
        fpu.compare(x86::Float(out[2]), x86::Float(0.0f));
        status = fpu.status.word;
        fpuStatus = status;
    }
    else
    {
        cpu.fpu.compare(x86::Float(out[2]), x86::Float(0.0f));
        status = cpu.fpu.status.word;
    }
    mem.st16(object + 0x20, context);
    const bool skip = x86::parity8(x86::reg8(x86::reg8(status >> 8) & 0x41));
    if (skip)
    {
        eax = ((e + 0x18) & 0xffff0000u) | status;
        edx = ((e + 0xc) & 0xffff0000u) | context;
        return true;
    }
    const x86::reg32 slot = mem.ld32(engine + 0x10c);
    mem.st32(engine + slot * 8 + 0x110, object);
    const x86::reg32 slot2 = mem.ld32(engine + 0x10c);
    mem.st32(engine + slot2 * 8 + 0x114, bits(out[2]));
    mem.st32(engine + 0x10c, mem.ld32(engine + 0x10c) + 1);
    eax = bits(out[2]);
    edx = slot2;
    return true;
}

// FEngine::RenderGroup; view: the guest address of the view matrix (read at each use, as the guest does).
bool Walk::group(x86::reg32 engine, x86::reg32 group, const float* matrix, x86::reg32 matrixGuest, x86::reg32 view,
                 uint16_t context, x86::reg32 entry, x86::reg32 ebp)
{
    const x86::reg32 e = entry - 0xa8;
    const x86::reg32 data = mem.ld32(group + 0x2c);
    const x86::reg32 shown = mem.ld32(data + 0xc);
    if (!shown)
    {
        eax = 0;
        eaxKnown = true;
        return true;
    }
    if (!rc::ld8(engine))
    {
        const x86::reg32 flags = mem.ld32(group + 0x1c);
        if (x86::sreg32(flags) < 0)
        {
            eax = flags;
            eaxKnown = true;
            return true;
        }
    }
    const x86::reg32 renderer = mem.ld32(engine + 0x108);
    if (!visible(renderer, group, e - 4, 0x5f706c, 0x5f7069, group, data, engine, ebp))
        return false;
    eaxKnown = true;
    if (!uint8_t(eax))
        return true;
    float rotation[16];
    quaternionMatrix(data + 0x28, rotation);
    const float negated[3] = { float(double(rc::ldf32(data + 0x10)) * -1.0),
                               float(double(rc::ldf32(data + 0x14)) * -1.0),
                               float(double(rc::ldf32(data + 0x18)) * -1.0) };
    float pivot[3];
    transformPoint(rotation, negated, pivot);
    rotation[12] = float((double(rc::ldf32(data + 0x1c)) + double(rc::ldf32(data + 0x10))) + double(pivot[0]));
    rotation[13] = float((double(rc::ldf32(data + 0x20)) + double(rc::ldf32(data + 0x14))) + double(pivot[1]));
    rotation[14] = float((double(rc::ldf32(data + 0x24)) + double(rc::ldf32(data + 0x18))) + double(pivot[2]));
    float parent[16];
    if (!matrix)
    {
        loadMatrix(matrixGuest, parent);
        matrix = parent;
    }
    float local[16];       // the guest's [esp + 0x68]: rotation * matrix
    product(rotation, matrix, local);
    float viewMatrix[16];
    loadMatrix(view, viewMatrix);
    float objects[16];     // the guest's [esp + 0x28]: local * view
    product(local, viewMatrix, objects);
    mem.st16(engine + 0xd4, uint16_t(mem.ld16(engine + 0xd4) + 1));
    const uint16_t inner = mem.ld16(engine + 0xd4);
    mem.st16(group + 0x20, context);
    // GenerateRenderContext(inner, group): vtable +0x28 of the renderer, after pushes of group and context.
    {
        const x86::reg32 r = mem.ld32(engine + 0x108);
        const x86::reg32 table = mem.ld32(r);
        if (mem.plan)
        {
            eaxKnown = false;
        }
        else
        {
            rc::st32(e - 4, group);
            rc::st32(e - 8, inner);
            if (!guest(mem.ld32(table + 0x28), e - 0xc, 0x5f7149, 0x5f7146, r, ((e + 0x68) & 0xffff0000u) | context,
                       table, group, data, engine, inner))
                return false;
        }
    }
    for (x86::reg32 child = mem.ld32(group + 0x64); child; child = mem.ld32(child + 4))
    {
        if (mem.ld32(child + 0x18) == GroupType)
        {
            if (!this->group(engine, child, local, 0, view, inner, e - 0x14, inner))
                return false;
        }
        else
        {
            edx = e + 0x28;
            if (!this->object(engine, child, objects, 0, inner, e - 0x10, inner))
                return false;
        }
    }
    return true;
}

// The translated code's registers at an outermost call's return (callee-saved restored, arguments removed).
void finish(x86::CPU& cpu, const Walk& w, x86::reg32 entry, x86::reg32 arguments, const x86::CPU& saved)
{
    cpu.eax = w.eax;
    cpu.edx = w.edx;
    cpu.ebx = saved.ebx;
    cpu.esi = saved.esi;
    cpu.edi = saved.edi;
    cpu.ebp = saved.ebp;
    cpu.esp = entry + 4 + arguments;
    cpu.fpu.count = w.fpuCount;
}

void report(const char* what, unsigned call)
{
    ++s_differ;
    if (s_reports >= MaxReports)
        return;
    ++s_reports;
    pf::logInfo("shadow_hudwalk: call %u: %s", call, what);
}

// Compares a plan with what the translated call left: its stores and, when the plan knows it, eax.
void comparePlan(const Walk& plan, const x86::CPU& cpu)
{
    ++s_compared;
    char text[160];
    const std::vector<Store>& stores = plan.mem.stores;
    for (const Store& s : stores)
    {
        const uint32_t found = s.size == 4 ? rc::ld32(s.address) : rc::ld16(s.address);
        // A later planned store to the same address decides.
        bool last = true;
        for (const Store* t = &s + 1; t < stores.data() + stores.size(); ++t)
            last = last && !(t->address == s.address && t->size == s.size);
        if (last && found != s.value)
        {
            snprintf(text, sizeof(text), "store %u bytes at 0x%08x: T %08x N %08x", unsigned(s.size),
                     unsigned(s.address), unsigned(found), unsigned(s.value));
            report(text, s_compared);
            return;
        }
    }
    if (plan.eaxKnown && cpu.eax != plan.eax)
    {
        snprintf(text, sizeof(text), "eax T %08x N %08x", unsigned(cpu.eax), unsigned(plan.eax));
        report(text, s_compared);
    }
}

template< bool IsGroup >
void runNative(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::CPU saved = cpu;
    const x86::reg32 entry = cpu.esp;
    Walk w{ app, cpu, Memory(), cpu.fpu.count };
    w.eax = cpu.eax;
    w.edx = cpu.edx;
    bool ok;
    if (IsGroup)
        ok = w.group(cpu.ecx, rc::ld32(entry + 4), nullptr, rc::ld32(entry + 8), rc::ld32(entry + 12),
                     rc::ld16(entry + 16), entry, saved.ebp);
    else
        ok = w.object(cpu.ecx, rc::ld32(entry + 4), nullptr, rc::ld32(entry + 8), rc::ld16(entry + 12), entry,
                      saved.ebp);
    if (!ok)
        return;
    finish(cpu, w, entry, IsGroup ? 0x10 : 0xc, saved);
}

// A call's stack arguments, read at its entry (RenderObject stores the depth over its context argument).
struct Arguments
{
    x86::reg32 node, matrix, view;
    uint16_t context;
};

// Plans a call from the registers at its entry (at): the walk's stores in plan.mem.stores. The engine's list count
// and context counter are read as given in before (the translated walk changes them).
template< bool IsGroup >
void makePlan(Walk& plan, const x86::CPU& at, const Arguments& a, const std::vector<Store>& before)
{
    plan.mem.plan = true;
    plan.mem.before = before;
    plan.eax = at.eax;
    plan.edx = at.edx;
    plan.fpuStatus = at.fpu.status.word;
    if (IsGroup)
        plan.group(at.ecx, a.node, nullptr, a.matrix, a.view, a.context, at.esp, at.ebp);
    else
        plan.object(at.ecx, a.node, nullptr, a.matrix, a.context, at.esp, at.ebp);
}

bool samePlan(const Walk& a, const Walk& b)
{
    if (a.unplanned != b.unplanned || a.eaxKnown != b.eaxKnown || (a.eaxKnown && a.eax != b.eax) ||
        a.mem.stores.size() != b.mem.stores.size())
        return false;
    for (size_t i = 0; i < a.mem.stores.size(); ++i)
    {
        const Store& s = a.mem.stores[i];
        const Store& t = b.mem.stores[i];
        if (s.address != t.address || s.value != t.value || s.size != t.size)
            return false;
    }
    return true;
}

// The call is planned before and again after the translated walk runs. The sim changes HUD objects (visibility
// flags, sizes, scripts) while the display call runs beside it, so a writer can change the walk's inputs between a
// plan and the translated run; a call whose two plans differ is counted as changed, not compared. The second plan
// reads the walk's inputs as the first did: the translated walk writes only the list, the count and counter (taken
// from before the call), the objects' context words (+0x20, not read by the walk) and the renderer's contexts.
template< bool IsGroup >
void runShadow(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 engine = cpu.ecx;
    const std::vector<Store> before{ { engine + 0x10c, rc::ld32(engine + 0x10c), 4 },
                                     { engine + 0xd4, rc::ld16(engine + 0xd4), 2 } };
    const x86::reg32 entry = cpu.esp;
    const Arguments a = IsGroup ? Arguments{ rc::ld32(entry + 4), rc::ld32(entry + 8), rc::ld32(entry + 12),
                                             rc::ld16(entry + 16) }
                                : Arguments{ rc::ld32(entry + 4), rc::ld32(entry + 8), 0, rc::ld16(entry + 12) };
    x86::CPU at = cpu;
    Walk plan{ app, at, Memory(), cpu.fpu.count };
    makePlan<IsGroup>(plan, at, a, before);
    s_shadowing = true;
    if (IsGroup)
        sub_5f7000_guest(app, cpu);
    else
        sub_5f2860_guest(app, cpu);
    s_shadowing = false;
    if (cpu.terminate)
        return;
    Walk again{ app, at, Memory(), at.fpu.count };
    makePlan<IsGroup>(again, at, a, before);
    if (!samePlan(plan, again))
    {
        ++s_changed;
        return;
    }
    if (plan.unplanned)
    {
        ++s_unplanned;
        return;
    }
    comparePlan(plan, cpu);
}

}

void logWalkShadow()
{
    if (!walkShadow())
        return;
    pf::logInfo("shadow_hudwalk: %u calls compared, %u differ, %u not planned (other visibility test), %u changed "
                "during the call (plans before and after it differ)", s_compared, s_differ, s_unplanned, s_changed);
}

}

namespace native
{

// FEngine::RenderGroup (0x5f7000).
void sub_5f7000(win32::WinApplication* app, x86::CPU& cpu)
{
    if (hud::s_shadowing)
        sub_5f7000_guest(app, cpu);
    else if (hud::walkShadow())
        hud::runShadow<true>(app, cpu);
    else if (hud::walkNative())
        hud::runNative<true>(app, cpu);
    else
        sub_5f7000_guest(app, cpu);
}

// FEngine::RenderObject (0x5f2860).
void sub_5f2860(win32::WinApplication* app, x86::CPU& cpu)
{
    if (hud::s_shadowing)
        sub_5f2860_guest(app, cpu);
    else if (hud::walkShadow())
        hud::runShadow<false>(app, cpu);
    else if (hud::walkNative())
        hud::runNative<false>(app, cpu);
    else
        sub_5f2860_guest(app, cpu);
}

}
}
