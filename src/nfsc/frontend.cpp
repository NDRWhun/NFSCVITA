// The front end (FEng) beside the game thread. FEngine::Render on the display thread walks the engine's packages, their
// objects, the objects' strings and render caches, and the package data; the game thread changes them at any time (sim
// events, chyrons, unloads, text), not only in FEManager::Update. Render holds the front end lock from start to end,
// and every guest function that links, unlinks or frees something Render follows takes it: Render and those run in
// turn, everything else of the game thread beside Render. Values in an object (position, colour, flags) may change
// while it is drawn: one frame shows either. The lists of the package data move an entry to the front on each lookup,
// from both threads, so they have a lock of their own that no draw is made under.

#include "display.h"
#include "framephases.h"
#include "guestcall.h"
#include "guestlock.h"

#include <native.h>
#include <platform/perf.h>
#include <recomp.h>

namespace nfsc
{

// Translated bodies of the overridden guest functions.
void sub_5f9e40_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5ea370_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5ea420_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5f4470_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5f8430_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_599be0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5fd610_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6005f0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_600c90_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5b0de0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5858d0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_585890_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_585a30_guest(win32::WinApplication* app, x86::CPU& cpu);
// Through their overrides.
void sub_5f7000(win32::WinApplication* app, x86::CPU& cpu);
void sub_5f2860(win32::WinApplication* app, x86::CPU& cpu);
void sub_5ee9d0(win32::WinApplication* app, x86::CPU& cpu);

namespace frontend
{

namespace
{

// FEngine.
const x86::reg32 PackageFirst = 0xe0;
const x86::reg32 RenderContexts = 0xd4;     // word
const x86::reg32 Interface = 0x108;
const x86::reg32 RenderList = 0x10c;        // count, then the entries
const x86::reg32 RenderedFlag = 0x5254;
// FEPackage, FEObject: the list's next node, the package's priority and first object, the object's type.
const x86::reg32 Next = 0x4;
const x86::reg32 Priority = 0x1c;
const x86::reg32 FirstObject = 0x4c;
const x86::reg32 ObjectType = 0x18;
const x86::reg32 TypeGroup = 5;
// The game interface's methods.
const x86::reg32 BeginPackage = 0x20;
const x86::reg32 EndPackage = 0x24;
const x86::reg32 RenderObjects = 0x30;
const x86::reg32 ViewMatrix = 0x3c;

SharedLock s_packageData("fe_package_data");

template< x86::reg32 Offset >
void method(win32::WinApplication* app, x86::CPU& cpu)
{
    app->dynamic_call(rc::ld32(rc::ld32(cpu.ecx) + Offset), cpu);
}

// Render sorts the packages by priority, ties in list order: nothing moves when they are in order.
bool inOrder(x86::reg32 engine)
{
    x86::reg32 package = rc::ld32(engine + PackageFirst);
    while (package)
    {
        const x86::reg32 next = rc::ld32(package + Next);
        if (next && x86::sreg32(rc::ld32(next + Priority)) < x86::sreg32(rc::ld32(package + Priority)))
            return false;
        package = next;
    }
    return true;
}

// FEngine::Render without its sort, which unlinks every package and links it again: the game thread reads that list
// under the execution lock alone.
void render(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 engine = cpu.ecx;
    x86::CPU frame = cpu;
    frame.esp = (cpu.esp - 0x90) & ~15u;
    rc::st32(frame.esp, rc::ld32(cpu.esp));
    const x86::reg32 identity = frame.esp + 0x10;
    const x86::reg32 view = frame.esp + 0x50;
    for (int i = 0; i < 16; ++i)
        rc::st32(identity + 4 * i, i % 5 == 0 ? 0x3f800000 : 0);
    callGuest(app, frame, &method<ViewMatrix>, rc::ld32(engine + Interface), { view });
    rc::st16(engine + RenderContexts, 0);
    for (x86::reg32 package = rc::ld32(engine + PackageFirst); package && !frame.terminate;
         package = rc::ld32(package + Next))
    {
        callGuest(app, frame, &method<BeginPackage>, rc::ld32(engine + Interface), { package });
        rc::st32(engine + RenderList, 0);
        for (x86::reg32 object = rc::ld32(package + FirstObject); object; object = rc::ld32(object + Next))
        {
            if (rc::ld32(object + ObjectType) == TypeGroup)
                callGuest(app, frame, &sub_5f7000, engine, { object, identity, view, 0 });
            else
                callGuest(app, frame, &sub_5f2860, engine, { object, view, 0 });
        }
        callGuest(app, frame, &sub_5ee9d0, engine + RenderList, {});
        callGuest(app, frame, &method<RenderObjects>, rc::ld32(engine + Interface),
                  { engine + RenderList + 4, rc::ld32(engine + RenderList) });
        callGuest(app, frame, &method<EndPackage>, rc::ld32(engine + Interface), { package });
    }
    rc::st8(engine + RenderedFlag, rc::ld8(engine));
    cpu.terminate = frame.terminate;
    cpu.esp += 4;
}

}

}

namespace native
{

// FEngine::Render: on the display thread of a call that started before MainLoop's FEManager::Update, after that
// update. Out of order packages are sorted by the translated code with the execution lock held for the whole call.
void sub_5f9e40(win32::WinApplication* app, x86::CPU& cpu)
{
    display::waitFrontEnd(cpu);
    if (!display::onDisplayThread(cpu) || !display::concurrent())
    {
        sub_5f9e40_guest(app, cpu);
        return;
    }
    const bool timed = pf::perf::enabled();
    const uint32_t start = timed ? pf::perf::now() : 0;
    const FrontEndGuard guard(app, cpu, true);
    const bool sorted = frontend::inOrder(cpu.ecx);
    const bool held = !sorted && app->holdContext(cpu);
    const uint32_t acquired = timed ? pf::perf::now() : 0;
    if (sorted)
        frontend::render(app, cpu);
    else
        sub_5f9e40_guest(app, cpu);
    if (held)
        app->releaseHeldContext(cpu);
    if (timed)
    {
        phases::frontEndLock(acquired - start);
        pf::perf::overlap(pf::perf::OverlapHolds, 1);
        pf::perf::overlap(pf::perf::OverlapHoldUs, acquired - start);
        pf::perf::overlap(pf::perf::OverlapHeldUs, pf::perf::now() - acquired);
    }
}

#define NFSC_FRONT_END_CHANGE(address)                                                          \
    void sub_##address(win32::WinApplication* app, x86::CPU& cpu)                               \
    {                                                                                           \
        const FrontEndGuard guard(app, cpu);                                                    \
        sub_##address##_guest(app, cpu);                                                        \
    }

NFSC_FRONT_END_CHANGE(5ea370)   // FEMinList::AddNode
NFSC_FRONT_END_CHANGE(5ea420)   // FEMinList::RemNode
NFSC_FRONT_END_CHANGE(5f4470)   // a string's buffer replaced by a larger one
NFSC_FRONT_END_CHANGE(5f8430)   // a string's text
NFSC_FRONT_END_CHANGE(599be0)   // an object's render cache freed
NFSC_FRONT_END_CHANGE(5fd610)   // FEngine::UnloadPackage
NFSC_FRONT_END_CHANGE(6005f0)   // FEngine::PushPackage
NFSC_FRONT_END_CHANGE(600c90)   // FEngine::Update: messages, package commands, scripts
NFSC_FRONT_END_CHANGE(5b0de0)   // unload of a package's data

#define NFSC_PACKAGE_DATA(address)                                                              \
    void sub_##address(win32::WinApplication* app, x86::CPU& cpu)                               \
    {                                                                                           \
        const SharedLockGuard guard(frontend::s_packageData, app, cpu);                         \
        sub_##address##_guest(app, cpu);                                                        \
    }

NFSC_PACKAGE_DATA(5858d0)       // the lookup by package name, which moves the entry to the front
NFSC_PACKAGE_DATA(585890)       // the lookup by file
NFSC_PACKAGE_DATA(585a30)       // a loaded package's data linked

}
}
