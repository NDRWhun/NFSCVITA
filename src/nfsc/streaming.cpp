// Track section activation. TrackStreamer::SectionLoadedCallback (0x79e780) activates a section as soon as its read
// completes (among ServiceResourceLoading's file callbacks) when it is in the current streaming list, and
// StartLoadingSections (0x7a5590) activates every loaded section of that list during a loading phase.
//
// An activation that SectionLoadedCallback starts in MainLoop's loading with no display call beside it (the deferred
// file callbacks of the serial part) while the world is serviced runs natively, as ActivateSection and
// LoadTempPermChunks do it, in steps: the set-up (split of the read block, perm copy), each chunk load of LoadChunks,
// LoadChunks' fix-up tail, and the end (temporary chunks unloaded, read block freed, the section activated). Once the
// frame's steps have taken 6 ms the rest waits for the next frame's serial part: the section stays loaded (status 3)
// and the activation's counters are put back until the steps go on, so game code in between sees a section whose
// activation has not begun, with some of its chunks loaded, as when sections load in parts across frames. Game code
// that would see the difference first runs the rest at once (finishSteps): other chunk loads and unloads (their order
// with the section's is kept), section unloads, memory decisions on the streaming pool, loading waits, other
// activations, and TrackStreamer::HandleLoading from outside MainLoop; MainLoop's ServiceNonGameState waits for the
// barrier while an activation is unfinished, and the deferred service and file callbacks wait a frame.

#include "streaming.h"

#include "audioupdate.h"
#include "display.h"
#include "framephases.h"
#include "guestcall.h"
#include "overlap.h"

#include <platform/perf.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <recomp.h>

#include <atomic>
#include <initializer_list>

namespace nfsc
{

// Translated bodies of the overridden guest functions.
void sub_79e670_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a85e0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a7e30_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a7e10_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79e700_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a2a90_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a81b0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79def0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a7060_guest(win32::WinApplication* app, x86::CPU& cpu);
// Guest functions the stepped activation calls (through their entries, as the game's code calls them).
void sub_6ad870(win32::WinApplication* app, x86::CPU& cpu);
void sub_699420(win32::WinApplication* app, x86::CPU& cpu);
void sub_477230(win32::WinApplication* app, x86::CPU& cpu);
void sub_699570(win32::WinApplication* app, x86::CPU& cpu);
void sub_46cec0(win32::WinApplication* app, x86::CPU& cpu);
void sub_699320(win32::WinApplication* app, x86::CPU& cpu);
void sub_557f30(win32::WinApplication* app, x86::CPU& cpu);
void sub_6a83a0(win32::WinApplication* app, x86::CPU& cpu);
void sub_476d70(win32::WinApplication* app, x86::CPU& cpu);
void sub_55a0b0(win32::WinApplication* app, x86::CPU& cpu);
void sub_79a520(win32::WinApplication* app, x86::CPU& cpu);

namespace native
{
void sub_7a7e10(win32::WinApplication* app, x86::CPU& cpu);
}

namespace streaming
{

namespace
{

// TheTrackStreamer: sections +0.
const x86::reg32 TrackStreamer = 0x00B70650;
const x86::reg32 TsSections = 0x000;
// Section records: in the current streaming list while +0x0B (a bit per streaming position) is set; status +0x0C,
// 3 loaded.
const x86::reg32 SecVisible = 0x0B;
const x86::reg32 SecStatus = 0x0C;
const x86::reg32 StatusLoaded = 3;
// Return addresses of ActivateSection's calls in SectionLoadedCallback and StartLoadingSections, and of
// ServiceGameState's call in World_Service.
const x86::reg32 LoadedCallbackReturn = 0x0079e7bb;
const x86::reg32 StartLoadingReturn = 0x007a560d;
const x86::reg32 WorldServiceReturn = 0x007dcd3e;
// Activations run in steps while World_Service called ServiceGameState this recently.
const uint32_t WorldServiceMs = 250;
// Return addresses of the calls of the section unload (0x79e700) that free the least recently used section:
// HandleMemoryAllocation's two and MakeSpaceInPool's.
const x86::reg32 UnloadReturns[] = { 0x007a70ad, 0x007a7132, 0x007a820c };
// Section record: loaded size +0x54.
const x86::reg32 SecLoadedSize = 0x54;
// TheTrackStreamer's TSMemoryPool +0x73C: total size +0x08, free +0x14. The car pool's size in it (CarLoader).
const x86::reg32 TsMemoryPool = 0x73C;
const x86::reg32 PoolTotal = 0x08;
const x86::reg32 PoolFree = 0x14;
const x86::reg32 CarPoolSize = 0x00B77084;
// bMalloc's pool number of the Track Streaming pool (HandleMemoryAllocation counts its free memory with
// bCountFreeMemory(7); TSMemoryPool::OverrideMalloc serves it).
const x86::reg32 TrackPoolNumber = 7;

// HandleMemoryAllocation runs beside a display call when no heap free of the Track Streaming pool waits for the
// barrier; never again once the display thread has allocated from that pool during a call.
std::atomic<bool> s_displayTrackPool{ false };

// MainLoop's ServiceNonGameState beside a running display call, when its HandleLoading would unactivate a section
// (UnactivateSection waits for the display call), runs at the frame's barrier instead.
bool s_nonGameWaiting = false;
// MainLoop's return address from ServiceNonGameState.
const x86::reg32 MainLoopNonGameReturn = 0x006b7b88;
// TheTrackStreamer: section count +4, loading phase +0x1F0, sections still loading +0x20, the flag at +0x328 that
// makes HandleLoading take its other path. Section records are 0x5C bytes; status 4 activated.
const x86::reg32 TsSectionCount = 0x004;
const x86::reg32 TsPhase = 0x1F0;
const x86::reg32 TsLoadingCount = 0x020;
const x86::reg32 TsOtherPath = 0x328;
const x86::reg32 SectionSize = 0x5C;
const x86::reg32 StatusActivated = 4;

std::atomic<uint32_t> s_unloads{ 0 };
std::atomic<uint32_t> s_unloadedKb{ 0 };
std::atomic<uint32_t> s_jettisons{ 0 };
std::atomic<uint32_t> s_makeSpace{ 0 };
std::atomic<uint32_t> s_trackPeak{ 0 };

bool s_worldServiced = false;
uint32_t s_worldServiceMs = 0;

bool worldServiced()
{
    return s_worldServiced && pf::ticksMs() - s_worldServiceMs < WorldServiceMs;
}

// TrackStreamer::HandleLoading (0x7a7230) as the call would start: in an unloading phase (1, 3, 5) with no section
// still loading it unactivates the activated sections outside the current streaming list (+0x0B clear) that the
// phase's test picks. True when there is such a section (whatever the test says), so that the call may wait.
bool unactivateAhead()
{
    const x86::reg32 ts = TrackStreamer;
    if (rc::ld8(ts + TsOtherPath))
        return false;
    const x86::reg32 phase = rc::ld32(ts + TsPhase);
    if ((phase != 1 && phase != 3 && phase != 5) || x86::sreg32(rc::ld32(ts + TsLoadingCount)) > 0)
        return false;
    const x86::sreg32 count = x86::sreg32(rc::ld32(ts + TsSectionCount));
    const x86::reg32 sections = rc::ld32(ts + TsSections);
    for (x86::sreg32 i = 0; i < count; ++i)
    {
        const x86::reg32 section = sections + x86::reg32(i) * SectionSize;
        if (rc::ld32(section + SecStatus) == StatusActivated && !rc::ld8(section + SecVisible))
            return true;
    }
    return false;
}

// ActivateSection: TrackStreamer's activated count +0x24, the activation depth the solid loader reads (0xa8ff90),
// SetDuplicateTextureWarning's flag (0xa5e008), the section's read block +0x4c (size +0x54), +0x40 cleared, its number
// (int16) +8. LoadTempPermChunks' allocation flags; LoadChunks skips its fix-up tail while HandleLoading allocates
// (0xa995f8).
const x86::reg32 TsActivated = 0x24;
const x86::reg32 ActivationDepth = 0x00a8ff90;
const x86::reg32 DuplicateWarning = 0x00a5e008;
const x86::reg32 SecMemory = 0x4C;
const x86::reg32 SecSize = 0x54;
const x86::reg32 SecLoadedFrame = 0x40;
const x86::reg32 SecNumber = 0x08;
const x86::reg32 PermFlags = 0x2087;
const x86::reg32 SkipFixUps = 0x00a995f8;
// Return addresses of the calls the steps make, as in ActivateSection (0x79e670), LoadTempPermChunks (0x6adbc0) and
// LoadChunks (0x6ad8f0).
const x86::reg32 RetDuplicateOff = 0x0079e68e;
const x86::reg32 RetDuplicateOn = 0x0079e6e5;
const x86::reg32 RetNotify = 0x0079e6f6;
const x86::reg32 RetCheck = 0x006adbed;
const x86::reg32 RetPermSize = 0x006adbfc;
const x86::reg32 RetTempSize = 0x006adc11;
const x86::reg32 RetMalloc = 0x006adc36;
const x86::reg32 RetCopy = 0x006adc46;
const x86::reg32 RetClobber = 0x006adc4d;
const x86::reg32 RetTempLoad = 0x006adc55;
const x86::reg32 RetPermLoad = 0x006adc61;
const x86::reg32 RetPermOnlyLoad = 0x006adc20;
const x86::reg32 RetUnload = 0x006adc6c;
const x86::reg32 RetFree = 0x006adc72;
const x86::reg32 RetChunksCheck = 0x006ad906;
const x86::reg32 RetTicker = 0x006ad915;
const x86::reg32 RetChunk = 0x006ad91b;
const x86::reg32 RetTailTicker = 0x006ad942;

// The steps' time per frame.
const uint32_t StepBudgetUs = 6000;
// MainLoop's resource service or its deferred file callbacks are running.
bool s_mainLoopLoading = false;

enum StepPhase { StepIdle, StepBegin, StepTempChunks, StepPermChunks, StepEnd };

struct Steps
{
    StepPhase phase = StepIdle;
    x86::reg32 streamer = 0;
    x86::reg32 section = 0;
    x86::reg32 memory = 0, size = 0;        // the read block
    x86::reg32 perm = 0, permSize = 0;      // the perm block (the read block when nothing is temporary)
    bool split = false;
    x86::reg32 cursor = 0, end = 0;         // LoadChunks' walk
    x86::reg32 duplicateWarning = 0;        // the flag before the activation
    bool open = false;                      // the activation's counters are raised
    int thread = 0;                         // the game thread, which alone runs the steps
};
Steps s_steps;
// Inside a step's calls: the guards do nothing.
bool s_inStep = false;
// The frame's step budget ends at this time (while s_budgetOpen).
uint32_t s_deadline = 0;
bool s_budgetOpen = false;

// callGuest with the return address the game's own call has.
x86::CPU callAt(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr function, x86::reg32 returnAddress,
                x86::reg32 ecx, std::initializer_list<x86::reg32> arguments)
{
    x86::CPU guest = cpu;
    guest.ecx = ecx;
    guest.esp = ((cpu.esp - 0x100) & ~3u) - 4 * x86::reg32(arguments.size()) - 4;
    x86::reg32 slot = guest.esp + 4;
    for (x86::reg32 argument : arguments)
    {
        rc::st32(slot, argument);
        slot += 4;
    }
    rc::st32(guest.esp, returnAddress);
    function(app, guest);
    if (guest.terminate)
        cpu.terminate = true;
    return guest;
}

// The activation's counters as ActivateSection raises them at its start (open) and as they were before it (closed):
// between two frames' steps game code sees them closed.
void openCounters()
{
    Steps& s = s_steps;
    if (s.open)
        return;
    rc::st32(s.streamer + TsActivated, rc::ld32(s.streamer + TsActivated) + 1);
    rc::st32(ActivationDepth, rc::ld32(ActivationDepth) + 1);
    rc::st32(DuplicateWarning, 0);
    s.open = true;
}

void closeCounters()
{
    Steps& s = s_steps;
    if (!s.open)
        return;
    rc::st32(s.streamer + TsActivated, rc::ld32(s.streamer + TsActivated) - 1);
    rc::st32(ActivationDepth, rc::ld32(ActivationDepth) - 1);
    rc::st32(DuplicateWarning, s.duplicateWarning);
    s.open = false;
}

// LoadChunks' start: its check of the chunk walk, then the walk.
void startChunks(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 memory, x86::reg32 size, StepPhase phase)
{
    Steps& s = s_steps;
    callAt(app, cpu, &sub_6ad870, RetChunksCheck, cpu.ecx, { memory, size, s.section });
    s.cursor = memory;
    s.end = memory + size;
    s.phase = phase;
}

// One step of the activation; false once it has ended.
bool step(win32::WinApplication* app, x86::CPU& cpu)
{
    Steps& s = s_steps;
    switch (s.phase)
    {
    case StepBegin:
    {
        // LoadTempPermChunks up to its first LoadChunks.
        callAt(app, cpu, &sub_6ad870, RetCheck, cpu.ecx, { s.memory, s.size, s.section });
        const x86::reg32 permSize =
            callAt(app, cpu, &sub_699420, RetPermSize, cpu.ecx, { 0, s.memory, s.size, 0, 0, 0 }).eax;
        const x86::reg32 tempSize =
            callAt(app, cpu, &sub_699420, RetTempSize, cpu.ecx, { 1, s.memory, s.size, 0, 0, 0 }).eax;
        if (!tempSize)
        {
            s.split = false;
            s.perm = s.memory;
            s.permSize = s.size;
            startChunks(app, cpu, s.memory, s.size, StepPermChunks);
            return true;
        }
        s.split = true;
        s.permSize = permSize;
        s.perm = callAt(app, cpu, &sub_477230, RetMalloc, cpu.ecx, { permSize, PermFlags }).eax;
        callAt(app, cpu, &sub_699420, RetCopy, cpu.ecx, { 0, s.memory, s.size, s.perm, 0, 0 });
        callAt(app, cpu, &sub_699570, RetClobber, cpu.ecx, { s.memory, s.size });
        startChunks(app, cpu, s.memory, s.size, StepTempChunks);
        return true;
    }
    case StepTempChunks:
    case StepPermChunks:
    {
        if (s.cursor < s.end)
        {
            // One chunk: the ticker read, the chunk's loader (a failed load stores to address 0 in the game).
            callAt(app, cpu, &sub_46cec0, RetTicker, cpu.ecx, {});
            if (cpu.terminate)
                return false;
            if (!callAt(app, cpu, &sub_699320, RetChunk, cpu.ecx, { s.cursor }).eax)
                x86::guestTrap(0x006ad922, "chunk loader failed in a stepped section activation");
            s.cursor += rc::ld32(s.cursor + 4) + 8;
            return true;
        }
        // LoadChunks' tail: the ticker and eFixUpTables unless HandleLoading allocates.
        const bool temp = s.phase == StepTempChunks;
        const x86::reg32 loadReturn = temp ? RetTempLoad : (s.split ? RetPermLoad : RetPermOnlyLoad);
        if (!rc::ld8(SkipFixUps))
        {
            callAt(app, cpu, &sub_46cec0, RetTailTicker, cpu.ecx, {});
            callAt(app, cpu, &sub_557f30, loadReturn, cpu.ecx, {});
        }
        if (temp)
            startChunks(app, cpu, s.perm, s.permSize, StepPermChunks);
        else
            s.phase = StepEnd;
        return true;
    }
    case StepEnd:
    {
        x86::reg32 memory = s.memory, size = s.size;
        if (s.split)
        {
            callAt(app, cpu, &sub_6a83a0, RetUnload, cpu.ecx, { s.memory, s.size, s.section });
            callAt(app, cpu, &sub_476d70, RetFree, cpu.ecx, { s.memory });
            memory = s.perm;
            size = s.permSize;
        }
        // ActivateSection after LoadTempPermChunks.
        rc::st32(s.section + SecSize, size);
        rc::st32(s.section + SecMemory, memory);
        rc::st32(s.section + SecStatus, StatusActivated);
        rc::st32(s.section + SecLoadedFrame, 0);
        rc::st32(ActivationDepth, rc::ld32(ActivationDepth) - 1);
        callAt(app, cpu, &sub_55a0b0, RetDuplicateOn, cpu.ecx, { 1 });
        s.open = false;
        s.phase = StepIdle;
        const x86::reg32 number = x86::reg32(x86::sreg32(x86::sreg16(rc::ld16(s.section + SecNumber))));
        callAt(app, cpu, &sub_79a520, RetNotify, s.streamer, { number, 1 });
        return false;
    }
    case StepIdle:
        break;
    }
    return false;
}

// Runs steps until the activation ends, or (without force) until the budget's deadline once one step has run.
void runSteps(win32::WinApplication* app, x86::CPU& cpu, bool force)
{
    Steps& s = s_steps;
    if (s.phase == StepIdle)
        return;
    openCounters();
    bool more = true;
    do
    {
        s_inStep = true;
        more = step(app, cpu);
        s_inStep = false;
    }
    while (more && !cpu.terminate && (force || int32_t(pf::perf::now() - s_deadline) < 0));
    if (more)
        closeCounters();
}

// HandleLoading would go past the loading of its phase's sections (no section loading in a phase: the next phase,
// FinishedLoading, unactivations, HandleMemoryAllocation): while an activation is unfinished, MainLoop's
// ServiceNonGameState waits for it. With sections still loading it only starts reads and activates loaded sections.
bool nonGameWaitsForSteps()
{
    return s_steps.phase != StepIdle && rc::ld32(TrackStreamer + TsPhase) != 0 &&
           x86::sreg32(rc::ld32(TrackStreamer + TsLoadingCount)) <= 0;
}

// The frame's step budget: from now unless a budget is open (the serial part's).
void openBudget()
{
    if (s_budgetOpen)
        return;
    s_deadline = pf::perf::now() + StepBudgetUs;
    s_budgetOpen = true;
}

// ActivateSection's start; its steps run within the frame's budget.
void beginSteps(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 streamer, x86::reg32 section)
{
    Steps& s = s_steps;
    s = Steps();
    s.streamer = streamer;
    s.section = section;
    s.thread = pf::Thread::currentId();
    s.memory = rc::ld32(section + SecMemory);
    s.size = rc::ld32(section + SecSize);
    s.duplicateWarning = rc::ld32(DuplicateWarning);
    rc::st32(streamer + TsActivated, rc::ld32(streamer + TsActivated) + 1);
    rc::st32(ActivationDepth, rc::ld32(ActivationDepth) + 1);
    callAt(app, cpu, &sub_55a0b0, RetDuplicateOff, cpu.ecx, { 0 });
    s.open = true;
    s.phase = StepBegin;
    openBudget();
    runSteps(app, cpu, false);
}

}

Counters counters()
{
    Counters c;
    c.unloads = s_unloads.load(std::memory_order_relaxed);
    c.unloadedKb = s_unloadedKb.load(std::memory_order_relaxed);
    c.jettisons = s_jettisons.load(std::memory_order_relaxed);
    c.makeSpace = s_makeSpace.load(std::memory_order_relaxed);
    c.trackPeakKb = s_trackPeak.load(std::memory_order_relaxed) / 1024;
    return c;
}

void deferredNonGameState(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_nonGameWaiting || cpu.terminate || nonGameWaitsForSteps())
        return;
    s_nonGameWaiting = false;
    const uint32_t start = pf::perf::now();
    callGuest(app, cpu, &native::sub_7a7e10, TrackStreamer, {});
    phases::loadPiece(phases::LoadNonGame, pf::perf::now() - start);
}

bool stepping()
{
    return s_steps.phase != StepIdle;
}

void continueSteps(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!stepping() || cpu.terminate || pf::Thread::currentId() != s_steps.thread)
        return;
    const uint32_t start = pf::perf::now();
    s_budgetOpen = false;
    openBudget();
    runSteps(app, cpu, false);
    phases::loadPiece(phases::LoadSteps, pf::perf::now() - start);
}

void endSteps()
{
    s_budgetOpen = false;
}

void finishSteps(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!stepping() || s_inStep || cpu.terminate || pf::Thread::currentId() != s_steps.thread)
        return;
    display::barrier(app, cpu);
    const uint32_t start = pf::perf::now();
    runSteps(app, cpu, true);
    phases::loadPiece(phases::LoadForced, pf::perf::now() - start);
}

void mainLoopLoading(bool on)
{
    s_mainLoopLoading = on;
}

}

namespace native
{

// TrackStreamer::ActivateSection (thiscall: the section) loads the section's chunks, after the display overlap's
// barrier. SectionLoadedCallback's call in MainLoop's loading with no display call beside it runs in steps; any other
// call first finishes an unfinished one (and returns when that was this section's).
void sub_79e670(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 section = rc::ld32(cpu.esp + 4);
    if (!streaming::s_inStep)
    {
        const bool unfinished = streaming::stepping() && streaming::s_steps.section == section;
        // StartLoadingSections activates every loaded section of the streaming list: the game would find this one
        // activated and pass it by, so the call is left out and the activation goes on in its steps.
        if (unfinished && rc::ld32(cpu.esp) == streaming::StartLoadingReturn && streaming::worldServiced())
        {
            cpu.esp += 8;
            return;
        }
        streaming::finishSteps(app, cpu);
        if (cpu.terminate)
            return;
        if (unfinished)
        {
            cpu.esp += 8;
            return;
        }
        if (rc::ld32(cpu.esp) == streaming::LoadedCallbackReturn && streaming::s_mainLoopLoading &&
            streaming::worldServiced() && !display::concurrent() && !display::onDisplayThread(cpu) &&
            rc::ld32(section + streaming::SecStatus) == streaming::StatusLoaded)
        {
            const x86::reg32 streamer = cpu.ecx;
            streaming::beginSteps(app, cpu, streamer, section);
            cpu.esp += 8;
            return;
        }
    }
    display::barrier(app, cpu);
    sub_79e670_guest(app, cpu);
}

// TrackStreamer::ServiceGameState; whether World_Service calls it (activations run in steps only then).
void sub_7a85e0(win32::WinApplication* app, x86::CPU& cpu)
{
    const bool world = rc::ld32(cpu.esp) == streaming::WorldServiceReturn;
    if (!world)
        streaming::finishSteps(app, cpu);
    sub_7a85e0_guest(app, cpu);
    if (cpu.terminate)
        return;
    streaming::s_worldServiced = world;
    if (world)
        streaming::s_worldServiceMs = pf::ticksMs();
}

// TrackStreamer::WaitForCurrentLoadingToComplete (BlockUntilLoadingComplete, MakeSpaceInPool, ...) runs the loading
// until every section of the current streaming list is activated: an unfinished activation is finished first.
void sub_7a7e30(win32::WinApplication* app, x86::CPU& cpu)
{
    streaming::finishSteps(app, cpu);
    sub_7a7e30_guest(app, cpu);
}

// TrackStreamer::ServiceNonGameState (every MainLoop frame and loading screen step). MainLoop's call beside a running
// display call whose HandleLoading would unactivate a section runs at the frame's barrier instead.
void sub_7a7e10(win32::WinApplication* app, x86::CPU& cpu)
{
    if (rc::ld32(cpu.esp) == streaming::MainLoopNonGameReturn)
    {
        // While an activation is unfinished MainLoop's call waits for the barrier too when HandleLoading would go
        // past its phase's loading, and there until the activation has ended.
        if (!display::onDisplayThread(cpu) &&
            (streaming::nonGameWaitsForSteps() ||
             (display::concurrent() && (streaming::s_nonGameWaiting || streaming::unactivateAhead()))))
        {
            streaming::s_nonGameWaiting = true;
            cpu.esp += 4;
            return;
        }
        streaming::s_nonGameWaiting = false;
    }
    else
    {
        streaming::finishSteps(app, cpu);
    }
    sub_7a7e10_guest(app, cpu);
}

// The section unload (thiscall: the section); counted with its size when HandleMemoryAllocation or MakeSpaceInPool
// frees the least recently used section.
void sub_79e700(win32::WinApplication* app, x86::CPU& cpu)
{
    streaming::finishSteps(app, cpu);
    const x86::reg32 caller = rc::ld32(cpu.esp);
    for (x86::reg32 address : streaming::UnloadReturns)
    {
        if (caller != address)
            continue;
        const x86::reg32 section = rc::ld32(cpu.esp + 4);
        if (rc::ld32(section + streaming::SecStatus) == streaming::StatusLoaded)
        {
            streaming::s_unloads.fetch_add(1, std::memory_order_relaxed);
            streaming::s_unloadedKb.fetch_add(rc::ld32(section + streaming::SecLoadedSize) / 1024,
                                              std::memory_order_relaxed);
        }
        break;
    }
    sub_79e700_guest(app, cpu);
}

// Throws a section of the current streaming list out to make room (thiscall: the section), counted.
void sub_7a2a90(win32::WinApplication* app, x86::CPU& cpu)
{
    streaming::s_jettisons.fetch_add(1, std::memory_order_relaxed);
    sub_7a2a90_guest(app, cpu);
}

// TrackStreamer::MakeSpaceInPool(size, jettison), counted; after the display overlap's barrier, since it decides on
// the pool's free memory.
void sub_7a81b0(win32::WinApplication* app, x86::CPU& cpu)
{
    streaming::s_makeSpace.fetch_add(1, std::memory_order_relaxed);
    display::barrier(app, cpu);
    streaming::finishSteps(app, cpu);
    sub_7a81b0_guest(app, cpu);
}

// TrackStreamer::HandleMemoryAllocation (thiscall, returns al): unloads loaded sections outside the current streaming
// list, allocates the memory of the sections to load and throws sections out until bCountFreeMemory(7) leaves room.
// It decides on the Track Streaming pool's free memory, which heap frees waiting for the barrier understate, so it
// runs after the display overlap's barrier, except that while no free of that pool waits it runs beside the call: the game thread's frees of that pool during it run at once, as after the barrier (the sections it frees
// are not activated, so the display call does not draw them; activated ones go through UnactivateSection, which
// waits itself); the pool's state is then what it would be after the barrier, unless the display thread used the pool
// during the call (seen in TSMemoryPool::Malloc, which turns this off).
void sub_7a7060(win32::WinApplication* app, x86::CPU& cpu)
{
    if (audioupdate::handOver(app, cpu, &sub_7a7060))
        return;
    audioupdate::barrier(app, cpu);
    streaming::finishSteps(app, cpu);
    if (display::concurrent() && !display::onDisplayThread(cpu) &&
        !streaming::s_displayTrackPool.load(std::memory_order_relaxed) &&
        !overlap::heapFreesPending(streaming::TrackPoolNumber))
    {
        overlap::immediateFrees(int(streaming::TrackPoolNumber));
        sub_7a7060_guest(app, cpu);
        overlap::immediateFrees(-1);
        return;
    }
    display::barrier(app, cpu);
    sub_7a7060_guest(app, cpu);
}

// TSMemoryPool::Malloc; for the Track Streaming pool, the most it held besides the car pool (while the car pool is
// allocated) is kept.
void sub_79def0(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 pool = cpu.ecx;
    if (display::concurrent() && display::onDisplayThread(cpu))
        streaming::s_displayTrackPool.store(true, std::memory_order_relaxed);
    sub_79def0_guest(app, cpu);
    const x86::reg32 cars = rc::ld32(streaming::CarPoolSize);
    if (!cars || pool != rc::ld32(streaming::TrackStreamer + streaming::TsMemoryPool))
        return;
    const x86::reg32 used = rc::ld32(pool + streaming::PoolTotal) - rc::ld32(pool + streaming::PoolFree);
    if (used < cars)
        return;
    uint32_t peak = streaming::s_trackPeak.load(std::memory_order_relaxed);
    while (used - cars > peak && !streaming::s_trackPeak.compare_exchange_weak(peak, used - cars))
    {
    }
}

}
}
