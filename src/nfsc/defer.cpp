#include "defer.h"
#include "audioupdate.h"
#include "bench.h"
#include "census.h"
#include "display.h"
#include "framephases.h"
#include "streaming.h"

#include <lib/memmap.h>
#include <native.h>
#include <platform/config.h>
#include <platform/perf.h>
#include <recomp.h>

#include <vector>

namespace nfsc
{

// Translated bodies of the overridden guest functions.
void sub_5612c0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6741f0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_671b20_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_66c2a0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_66b8c0_guest(win32::WinApplication* app, x86::CPU& cpu);
// The updates' callees (serial_detail).
void sub_459f30(win32::WinApplication* app, x86::CPU& cpu);
void sub_80a8b0(win32::WinApplication* app, x86::CPU& cpu);
void sub_6a25f0(win32::WinApplication* app, x86::CPU& cpu);
void sub_494250(win32::WinApplication* app, x86::CPU& cpu);
void sub_7fcc00(win32::WinApplication* app, x86::CPU& cpu);
void sub_8037a0(win32::WinApplication* app, x86::CPU& cpu);
void sub_811860(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e2ee0(win32::WinApplication* app, x86::CPU& cpu);
void sub_45fb00(win32::WinApplication* app, x86::CPU& cpu);
void sub_75b210(win32::WinApplication* app, x86::CPU& cpu);
void sub_7bf5f0(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e3440(win32::WinApplication* app, x86::CPU& cpu);
void sub_494e10(win32::WinApplication* app, x86::CPU& cpu);
void sub_494bc0(win32::WinApplication* app, x86::CPU& cpu);

namespace defer
{

namespace
{

// Update events: vtable, size and the step's time at +8; the base event's vtable.
const x86::reg32 EventTime = 8;
const x86::reg32 EventSize = 12;
const x86::reg32 BaseEventVtable = 0x009ceae4;
// MainLoop's return address from its first flush.
const x86::reg32 MainLoopFirstFlush = 0x006b7aa4;

struct Deferred
{
    win32::MethodPtr body;
    x86::reg32 time;
};

bool s_enabled = false;
bool s_replaying = false;
std::vector<Deferred> s_queue;
// Stands in for the event object while a queued update runs.
win32::MemMap* s_event = nullptr;

// An update event's body: run now, or queued while deferring.
void update(win32::MethodPtr body, win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_enabled && !s_replaying)
    {
        s_queue.push_back(Deferred{ body, rc::ld32(cpu.ecx + EventTime) });
        cpu.esp += 4;
        return;
    }
    census::handlerStart();
    body(app, cpu);
    census::handlerEnd();
}

// perf_log: the serial part a deferred update counts to.
phases::SerialPart partOf(win32::MethodPtr body)
{
    if (body == &sub_6741f0_guest)
        return phases::SerialWorld;
    if (body == &sub_671b20_guest)
        return phases::SerialRender;
    if (body == &sub_66c2a0_guest)
        return phases::SerialCamera;
    return phases::SerialAnim;
}

// serial_detail=1 (with perf_log): queued updates run as their bodies' callees, each timed.
bool s_detail = false;

// One call of an update body: the function, ecx (0: left as it is), whether the step's time is its one stack
// argument, the return address and the stack depth of the call (return address slot below the body's frame) as in
// the body (the callees of RenderConn::UpdateServices, WorldConn::UpdateServices and CarRender_Service one or two
// levels down), and its part of the perf line.
struct Callee
{
    win32::MethodPtr function;
    x86::reg32 self;
    bool time;
    x86::reg32 returnAddress;
    x86::reg32 depth;
    phases::DeferredPart part;
};

// The body's frame below the return address: exception record (12 bytes), ecx and esi.
const x86::reg32 BodyFrame = 0x14;

// Props::Pose 0x66b8c0: CAnimScene update 0x459f30, Props::Animation::Pose.
const Callee AnimCallees[] = {
    { &sub_459f30, 0, true, 0x0066b8f4, 8, phases::DeferredAnimScene },
    { &sub_80a8b0, 0, false, 0x0066b8fc, 4, phases::DeferredAnimProps } };
// 0x6741f0: PrepareWorldTimestep, ICEManager::Update, WorldConn::UpdateServices (WorldBodyConn::FetchData,
// WorldEffectConn::FetchData).
const Callee WorldCallees[] = {
    { &sub_6a25f0, 0, true, 0x00674224, 8, phases::DeferredTimestep },
    { &sub_494250, 0x00a88990, false, 0x00674231, 4, phases::DeferredIce },
    { &sub_7fcc00, 0, true, 0x008037eb, 20, phases::DeferredBodies },
    { &sub_8037a0, 0, true, 0x008037f1, 24,phases::DeferredEffects } };
// 0x671b20: RenderConn::UpdateServices: DynamicSurface::Update, SmackableRender_Service, CAnimPlayer::UpdateTime,
// EmitterSystem::Update, CarRender_Service (VehicleRenderConn::FetchData, VehicleFragmentConn::FetchData).
const Callee RenderCallees[] = {
    { &sub_811860, 0, true, 0x0075b2eb, 20, phases::DeferredSurfaces },
    { &sub_7e2ee0, 0, true, 0x0075b2f1, 24,phases::DeferredSmackables },
    { &sub_45fb00, 0x00a84364, true, 0x0075b2ff, 20, phases::DeferredAnimPlayer },
    { &sub_75b210, 0x00b4be70, true, 0x0075b30a, 20, phases::DeferredEmitters },
    { &sub_7bf5f0, 0, true, 0x007e3b2b, 32, phases::DeferredVehicles },
    { &sub_7e3440, 0, true, 0x007e3b31, 36,phases::DeferredFragments } };
// 0x66c2a0: CameraAI::Update, Camera::UpdateAll.
const Callee CameraCallees[] = {
    { &sub_494e10, 0, true, 0x0066c2d4, 8, phases::DeferredCameraAi },
    { &sub_494bc0, 0, true, 0x0066c2dd, 12,phases::DeferredCameras } };

// An update body as its callees: the same calls in order with the same arguments, ecx, return addresses and stack
// positions, one register and x87 state passed through them all. Left out: the body's exception record (nothing
// raises) and its stores of its own vtable to the event (the replay's stand-in event, which nothing else reads).
template< size_t N >
void runCallees(const Callee (&callees)[N], win32::WinApplication* app, x86::CPU& cpu)
{
    phases::deferredUpdate();
    const x86::reg32 entry = cpu.esp;
    const x86::reg32 time = rc::ld32(cpu.ecx + EventTime);
    const x86::reg32 base = entry - BodyFrame;
    for (const Callee& callee : callees)
    {
        cpu.esp = base - callee.depth;
        rc::st32(cpu.esp, callee.returnAddress);
        if (callee.time)
            rc::st32(cpu.esp + 4, time);
        if (callee.self)
            cpu.ecx = callee.self;
        const uint32_t start = pf::perf::now();
        callee.function(app, cpu);
        phases::deferred(callee.part, pf::perf::now() - start);
        if (cpu.terminate)
            return;
    }
    cpu.esp = entry + 4;
}

// The queued update's body, timed by callee with serial_detail.
void runQueued(win32::MethodPtr body, win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_detail || !pf::perf::enabled())
    {
        update(body, app, cpu);
        return;
    }
    census::handlerStart();
    if (body == &sub_6741f0_guest)
        runCallees(WorldCallees, app, cpu);
    else if (body == &sub_671b20_guest)
        runCallees(RenderCallees, app, cpu);
    else if (body == &sub_66c2a0_guest)
        runCallees(CameraCallees, app, cpu);
    else
        runCallees(AnimCallees, app, cpu);
    census::handlerEnd();
}

// Runs the queued updates in order on a copy of the caller's state, below its stack.
void replay(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_event)
        s_event = new win32::MemMap(16);
    const x86::reg32 event = s_event->getBlockStart();
    s_replaying = true;
    uint32_t steps = 0;
    for (const Deferred& deferred : s_queue)
        steps += deferred.body == &sub_6741f0_guest;
    bench::sample(bench::SeriesSimSteps, steps);
    for (const Deferred& deferred : s_queue)
    {
        rc::st32(event, BaseEventVtable);
        rc::st32(event + 4, EventSize);
        rc::st32(event + EventTime, deferred.time);
        x86::CPU guest = cpu;
        guest.ecx = event;
        guest.esp = (cpu.esp - 0x100) & ~3u;
        rc::st32(guest.esp, rc::ld32(cpu.esp - 4));
        const uint32_t start = pf::perf::enabled() ? pf::perf::now() : 0;
        runQueued(deferred.body, app, guest);
        if (pf::perf::enabled())
            phases::serial(partOf(deferred.body), pf::perf::now() - start);
        if (guest.terminate)
        {
            cpu.terminate = true;
            break;
        }
    }
    s_queue.clear();
    s_replaying = false;
}

}

void configure()
{
    s_enabled = pf::Config::getBool("display_defer", true) || display::overlapEnabled();
    s_detail = pf::Config::getBool("serial_detail", false);
}

bool detailTiming()
{
    return s_detail && s_replaying && pf::perf::enabled();
}

}

namespace native
{

// EventSys flush: runs the queued events, then the updates deferred during it; MainLoop's first flush starts after an
// audio update running beside it (audio_parallel=2), and after it waits for a display call running beside it first,
// activates the track section the last frame's ServiceGameState left (section_activate_per_frame), and may start the
// frame's own display call (display_overlap=3).
void sub_5612c0(win32::WinApplication* app, x86::CPU& cpu)
{
    const bool first = rc::ld32(cpu.esp) == defer::MainLoopFirstFlush;
    if (first)
        audioupdate::firstFlush(app, cpu);
    const uint32_t start = pf::perf::now();
    if (first)
    {
        const audioupdate::PartScope part(pf::perf::AudioLockSim);
        sub_5612c0_guest(app, cpu);
    }
    else
    {
        sub_5612c0_guest(app, cpu);
    }
    if (first)
        phases::sim(pf::perf::now() - start);
    if (first)
        display::barrier(app, cpu, false);
    if (!defer::s_queue.empty() && !cpu.terminate && !display::concurrent())
    {
        const uint32_t replayStart = pf::perf::now();
        defer::replay(app, cpu);
        phases::updates(pf::perf::now() - replayStart);
    }
    if (first && !display::concurrent())
    {
        const uint32_t streamingStart = pf::perf::enabled() ? pf::perf::now() : 0;
        streaming::afterBarrier(app, cpu);
        if (pf::perf::enabled())
            phases::serial(phases::SerialStreaming, pf::perf::now() - streamingStart);
    }
    if (!first)
        return;
    display::startEarly(app, cpu, 3);
    phases::firstFlushEnd();
    if (!display::concurrent())
        display::watchBarriers(phases::RegionPost);
}

// The sim's world update event (PrepareWorldTimestep, ICEManager::Update, WorldConn::UpdateServices).
void sub_6741f0(win32::WinApplication* app, x86::CPU& cpu)
{
    defer::update(&sub_6741f0_guest, app, cpu);
}

// The sim's render update event (RenderConn::UpdateServices).
void sub_671b20(win32::WinApplication* app, x86::CPU& cpu)
{
    defer::update(&sub_671b20_guest, app, cpu);
}

// The sim's camera update event (CameraAI::Update, Camera::UpdateAll).
void sub_66c2a0(win32::WinApplication* app, x86::CPU& cpu)
{
    defer::update(&sub_66c2a0_guest, app, cpu);
}

// The sim's animation update event: deferred like the others with display_overlap, else run at once.
void sub_66b8c0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (display::overlapEnabled())
        defer::update(&sub_66b8c0_guest, app, cpu);
    else
        sub_66b8c0_guest(app, cpu);
}

}
}
