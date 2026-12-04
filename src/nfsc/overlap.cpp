// Around a display call running beside the game thread: events the display thread posts wait for
// the barrier in a buffer of its own, and code that loads or unloads data waits for the barrier first (and for an audio
// update running beside the game thread, audio_parallel).

#include "audioupdate.h"
#include "display.h"
#include "framephases.h"
#include "guestcall.h"
#include "guestlock.h"
#include "overlap.h"
#include "streaming.h"

#include <lib/memmap.h>
#include <native.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <recomp.h>

#include <cstring>
#include <vector>

namespace nfsc
{

// Translated bodies of the overridden guest functions.
void sub_561590_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6b68d0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_725b40_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_5bb510_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_726090_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6b7be0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_45e690_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_45b050_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_453d80_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_45ba20_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7d9320_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7da310_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e3b40_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e3be0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7bf630_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a2a20_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e3580_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e4700_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6ad8f0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_759510_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55bf70_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79f150_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_750e30_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55bb60_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_45d830_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_699d20_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6a8ad0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a2ed0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_759510_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_750e30_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_75aa10_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6b5f00(win32::WinApplication* app, x86::CPU& cpu);
void sub_5f9e40_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace native
{
void sub_561590(win32::WinApplication* app, x86::CPU& cpu);
void sub_6b68d0(win32::WinApplication* app, x86::CPU& cpu);
}

namespace overlap
{

namespace
{

// EventSys queues by index (base, end, read position).
const x86::reg32 EventQueues = 0x00a95230;
const x86::reg32 EventChunkSize = 64 * 1024;
// ServiceResourceLoading's queued and newly added load completion callbacks.
const x86::reg32 LoadCallbacks = 0x00a995dc;
const x86::reg32 NewLoadCallbacks = 0x00a995e4;
// MainLoop's return address from FEManager::Update.
const x86::reg32 MainLoopFrontEndUpdate = 0x006b7b4a;
// MainLoop's return address from ServiceResourceLoading.
const x86::reg32 MainLoopServiceLoading = 0x006b7b6f;
// ServiceResourceLoading's return address from CheckQueuedFileCallbacks (the callbacks' own waits, such as
// BlockWhileQueuedFileBusy, call it from elsewhere and are never deferred).
const x86::reg32 ServiceCheckCallbacks = 0x006b6960;
// The queued file list: count, first entry (its status at +0x40: 2 done, 3 failed). CheckQueuedFileCallbacks takes
// the status from the joylog instead when joylog use is on (byte, 1 in the exe) and a replay runs.
const x86::reg32 QueuedFileCount = 0x00a99698;
const x86::reg32 QueuedFileFirst = 0x00a99a94;
const x86::reg32 QueuedFileStatus = 0x40;
const x86::reg32 JoylogEnabled = 0x00a62ecc;
const x86::reg32 JoylogReplaying = 0x00a99660;

SharedLock s_eventLock("event_alloc");
// The effects lock: held by the display thread while it renders the particles and by the game thread while it creates
// or destroys an effect beside a running display call.
SharedLock s_effects("effects");
// Set while a thread other than the display thread holds the effects lock.
bool s_gameInEffect = false;
// A finished queued file's callback seen by MainLoop's ServiceResourceLoading while a display call runs waits for the
// frame's barrier (before FEManager::Update) instead of an early barrier.
// bFile: reads outstanding (counted from submission until the completion service runs their callback) and the
// completion service's list of finished reads (sentinel at its own address).
const x86::reg32 BFileOutstanding = 0x00a996bc;
const x86::reg32 BFileCompleted = 0x00a99a54;
bool s_mainLoopService = false;
// The return address of the ServiceResourceLoading call running (0: none): the site of its callbacks' barrier.
x86::reg32 s_serviceCaller = 0;
bool s_fileCallbacksWaiting = false;
// MainLoop's ServiceResourceLoading call beside a running display call that would wait for it (delayed resource
// callbacks to run, or a resource file whose read has finished to load) runs at the frame's barrier instead, whole.
bool s_serviceWaiting = false;
// ServiceResourceLoading: resource files loading (count), their list (sentinel at its own address, next at +0); a
// resource file's loaded flag +0x30 and read in progress +0x2c.
const x86::reg32 ResourcePending = 0x00a995d8;
const x86::reg32 ResourceFiles = 0x00a99c58;
const x86::reg32 ResourceLoaded = 0x30;
const x86::reg32 ResourceReading = 0x2c;
const x86::reg32 MaxResourceFiles = 4096;
// AcidEffect: deletion subscriber's context and callback.
const x86::reg32 EffectSubscriber = 0x60;
const x86::reg32 EffectSubscriberCallback = 0x70;

// The scenery override setter 0x79f250 and 0x79f230 call the scenery helper 0x79f150 (thiscall: the override, the
// section's scenery pack) and return at once: their return addresses from it.
const x86::reg32 SceneryOverrideSet = 0x0079f27b;
const x86::reg32 SceneryOverrideApply = 0x0079f24b;
// Scenery override: section number (int16) +0, instance index (int16) +2, flags (uint16) +4. Scenery pack: instance
// records (0x60 bytes) at +0x20; a record's flags word at +0x0c, whose low half the helper sets from the override.
// The instance's hidden bit, which ScenerySectionHeader::DrawAScenery tests against the cull info's flags.
const x86::reg32 SceneryInstances = 0x20;
const x86::reg32 SceneryInstanceSize = 0x60;
const x86::reg32 SceneryInstanceFlags = 0x0c;
const x86::reg32 SceneryHidden = 0x8;
// The loaded scenery packs by section number: an entry's pack at +4.
const x86::reg32 SceneryPacks = 0x00b69d3c;
// Overrides whose helper call (a change of only the instance's hidden bit beside a running display call) waits for the
// barrier, in order.
std::vector<x86::reg32> s_sceneryWaiting;

// The helper's change to the instance's flags word: true when it changes nothing but the hidden bit (the record's
// matrix is then left alone too: that needs a change of bit 0x800).
bool sceneryHiddenOnly(x86::reg32 override, x86::reg32 pack)
{
    const x86::reg32 index = x86::reg32(x86::sreg32(x86::sreg16(rc::ld16(override + 2))));
    const x86::reg32 instance = rc::ld32(pack + SceneryInstances) + index * SceneryInstanceSize;
    const x86::reg32 flags = rc::ld32(instance + SceneryInstanceFlags);
    const x86::reg32 next = (flags & 0xffff0000u) + rc::ld16(override + 4);
    return ((flags ^ next) & ~SceneryHidden) == 0;
}

// Whether ServiceResourceLoading would wait for a running display call now: it has delayed resource callbacks to run
// (it waits for them), or the first resource file still to load has finished its read, so
// ResourceFile::LoadResourceIfFileTransferFinished loads its chunks (LoadTempPermChunks, which waits in LoadChunks).
bool serviceWouldWait()
{
    if (rc::ld32(LoadCallbacks) || rc::ld32(NewLoadCallbacks))
        return true;
    if (!rc::ld32(ResourcePending))
        return false;
    x86::reg32 file = rc::ld32(ResourceFiles);
    for (x86::reg32 n = 0; file != ResourceFiles && file && n < MaxResourceFiles; ++n, file = rc::ld32(file))
    {
        if (!rc::ld32(file + ResourceLoaded))
            return !rc::ld32(file + ResourceReading);
    }
    return false;
}

// The scenery helper calls left for the barrier, with each override's flags as they are then and its
// section's scenery pack if the section is still loaded (as 0x79f250 finds it).
void drainScenery(win32::WinApplication* app, x86::CPU& cpu)
{
    if (s_sceneryWaiting.empty())
        return;
    std::vector<x86::reg32> waiting;
    waiting.swap(s_sceneryWaiting);
    for (x86::reg32 override : waiting)
    {
        const x86::reg32 section = x86::reg32(x86::sreg32(x86::sreg16(rc::ld16(override))));
        const x86::reg32 entry = rc::ld32(SceneryPacks + 4 * section);
        const x86::reg32 pack = entry ? rc::ld32(entry + 4) : 0;
        if (pack && !cpu.terminate)
            callGuest(app, cpu, &sub_79f150_guest, override, { pack });
    }
}

struct PostedEvent
{
    x86::reg32 queue;
    x86::reg32 size;
    x86::reg32 address;
};

// The display thread's events of the running call, in order, in guest chunks of their own.
std::vector<win32::MemMap*> s_eventChunks;
size_t s_chunk = 0;
x86::reg32 s_chunkUsed = 0;
std::vector<PostedEvent> s_posted;
// The engine's two deferred Direct3D release passes, skipped while a display call ran.
bool s_releasesWaiting = false;
bool s_frameReleasesWaiting = false;

// Room for an event in the display thread's chunks, 16-byte aligned as in a queue.
x86::reg32 postedEvent(x86::reg32 size, x86::reg32 queue, x86::reg32 caller)
{
    const x86::reg32 rounded = (size + 15) & ~15u;
    if (rounded > EventChunkSize)
        x86::guestTrap(caller, "display thread event larger than its buffer");
    if (s_chunk < s_eventChunks.size() && s_chunkUsed + rounded > EventChunkSize)
    {
        ++s_chunk;
        s_chunkUsed = 0;
    }
    if (s_chunk == s_eventChunks.size())
        s_eventChunks.push_back(new win32::MemMap(EventChunkSize));
    const x86::reg32 address = s_eventChunks[s_chunk]->getBlockStart() + s_chunkUsed;
    s_chunkUsed += rounded;
    s_posted.push_back(PostedEvent{ queue, size, address });
    return address;
}

// The display thread's events of the call, to their queues in order.
void drainEvents(win32::WinApplication* app, x86::CPU& cpu)
{
    for (const PostedEvent& event : s_posted)
    {
        const x86::CPU guest = callGuest(app, cpu, &native::sub_561590, cpu.ecx, { event.size, event.queue });
        if (guest.eax)
            memcpy(rc::host(guest.eax), rc::host(event.address), event.size);
    }
    s_posted.clear();
    s_chunk = 0;
    s_chunkUsed = 0;
}

}

void drain(win32::WinApplication* app, x86::CPU& cpu)
{
    const bool timed = pf::perf::enabled();
    uint32_t mark = timed ? pf::perf::now() : 0;
    // perf_log: the time since the last mark to a serial part.
    const auto lap = [&](phases::SerialPart part)
    {
        if (!timed)
            return;
        const uint32_t now = pf::perf::now();
        phases::serial(part, now - mark);
        mark = now;
    };
    drainEvents(app, cpu);
    drainScenery(app, cpu);
    lap(phases::SerialEvents);
    if (s_releasesWaiting && !cpu.terminate)
        callGuest(app, cpu, &sub_725b40_guest, cpu.ecx, {});
    if (s_frameReleasesWaiting && !cpu.terminate)
        callGuest(app, cpu, &sub_726090_guest, cpu.ecx, {});
    s_releasesWaiting = false;
    s_frameReleasesWaiting = false;
    lap(phases::SerialReleases);
    drainFrees(app, cpu);
    lap(phases::SerialFrees);
}

bool beforeQueuedFileCallbacks(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!display::concurrent() || !rc::ld32(QueuedFileCount))
        return false;
    const x86::reg32 status = rc::ld32(rc::ld32(QueuedFileFirst) + QueuedFileStatus);
    const bool joylog = rc::ld8(JoylogEnabled) && rc::ld32(JoylogReplaying);
    const bool deferrable = s_mainLoopService && rc::ld32(cpu.esp) == ServiceCheckCallbacks && !joylog &&
                            !display::onDisplayThread(cpu);
    // CheckQueuedFileCallbacks first runs bFile's completion service when reads are outstanding (0xa996bc), whose
    // callbacks can finish the first queued file just before its status is read; with completions waiting in the
    // service's list the call is deferred too.
    const bool completions = deferrable && rc::ld32(BFileOutstanding) &&
                             rc::ld32(BFileCompleted) != BFileCompleted;
    if (status != 2 && status != 3 && !joylog && !completions)
        return false;
    if (deferrable)
    {
        s_fileCallbacksWaiting = true;
        return true;
    }
    display::barrier(app, cpu, true, rc::ld32(cpu.esp) == ServiceCheckCallbacks ? s_serviceCaller : 0);
    return false;
}

// The deferred service and file callbacks (deferredFileCallbacks).
static void deferredLoading(win32::WinApplication* app, x86::CPU& cpu);

void deferredFileCallbacks(win32::WinApplication* app, x86::CPU& cpu)
{
    // An unfinished stepped section activation goes on first; while it is unfinished the service and the file
    // callbacks wait (their loads would finish it at once).
    streaming::continueSteps(app, cpu);
    if (streaming::stepping())
    {
        if (s_serviceWaiting)
            phases::loadHeld(phases::LoadService);
        if (s_fileCallbacksWaiting)
            phases::loadHeld(phases::LoadCallbacks);
        return;
    }
    streaming::mainLoopLoading(true);
    deferredLoading(app, cpu);
    streaming::mainLoopLoading(false);
}

static void deferredLoading(win32::WinApplication* app, x86::CPU& cpu)
{
    bool serviced = false;
    if (s_serviceWaiting && !cpu.terminate)
    {
        // The whole service, as MainLoop calls it (no display call runs now, so nothing in it waits).
        s_serviceWaiting = false;
        const uint32_t start = pf::perf::now();
        callGuest(app, cpu, &native::sub_6b68d0, cpu.ecx, {});
        phases::loadPiece(phases::LoadService, pf::perf::now() - start);
        serviced = true;
    }
    if (!s_fileCallbacksWaiting || cpu.terminate)
        return;
    s_fileCallbacksWaiting = false;
    // The service's own CheckQueuedFileCallbacks and StartQueuedFileReading have run the skipped call's work.
    if (serviced)
        return;
    // ServiceQueuedFiles: CheckQueuedFileCallbacks, then StartQueuedFileReading for the next queued file.
    const uint32_t start = pf::perf::now();
    callGuest(app, cpu, &sub_6b5f00, cpu.ecx, {});
    phases::loadPiece(phases::LoadCallbacks, pf::perf::now() - start);
}

namespace
{

// An effect's constructor or destructor (its emitters and their particle clouds, which EmitterSystem::Render draws):
// after a running audio update; then after a running display call, or under the effects lock while a display call
// runs (on either thread).
void effectChange(win32::MethodPtr self, win32::MethodPtr body, win32::WinApplication* app, x86::CPU& cpu)
{
    if (audioupdate::handOver(app, cpu, self))
        return;
    audioupdate::barrier(app, cpu);
    if (!display::concurrent())
    {
        display::barrier(app, cpu);
        body(app, cpu);
        return;
    }
    const bool game = !display::onDisplayThread(cpu);
    s_effects.lock(app, cpu);
    if (game)
        s_gameInEffect = true;
    body(app, cpu);
    if (game)
        s_gameInEffect = false;
    s_effects.unlock();
}

}

bool insideEffectChange(const x86::CPU& cpu)
{
    return s_gameInEffect && !display::onDisplayThread(cpu);
}

}

namespace native
{

// EventSys event allocation in a queue (cdecl: size, queue index): the display thread's events of an overlapped call
// go to its own buffer until the barrier, the others are allocated under a lock.
void sub_561590(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 size = rc::ld32(cpu.esp + 4);
    const x86::reg32 queue = rc::ld32(cpu.esp + 8);
    if (size && display::concurrent() && display::onDisplayThread(cpu))
    {
        cpu.eax = overlap::postedEvent(size, queue, rc::ld32(cpu.esp));
        cpu.ecx = rc::ld32(overlap::EventQueues + 4 * queue);
        cpu.esp += 4;
        return;
    }
    const ConcurrentLockGuard guard(overlap::s_eventLock, app, cpu);
    sub_561590_guest(app, cpu);
}

// After a running audio update and a running display call; on the audio thread they run on the game thread.
#define NFSC_AFTER_BARRIER(address)                                                             \
    void sub_##address(win32::WinApplication* app, x86::CPU& cpu)                               \
    {                                                                                           \
        if (audioupdate::handOver(app, cpu, &sub_##address))                                    \
            return;                                                                             \
        audioupdate::barrier(app, cpu);                                                         \
        display::barrier(app, cpu);                                                             \
        sub_##address##_guest(app, cpu);                                                        \
    }

// Character and NIS animation the sim advances (it rewrites the poses the display call skins with):
// CAnimScene::UpdateTime, CAnimCtrl::UpdateAnimPose, CAnimCtrl::AdvanceAnimTime,
// CBasicCharacterAnimEntity::UpdateTimeStep.
NFSC_AFTER_BARRIER(45e690)
NFSC_AFTER_BARRIER(45b050)
NFSC_AFTER_BARRIER(453d80)
NFSC_AFTER_BARRIER(45ba20)
// Vehicle render connections, which the display call walks and renders: the VehicleRenderConn constructor (joins the
// list), the VehicleRenderConn and CarRenderConn destructors (HeliRenderConn's tail-jumps to the first) and OnLoaded.
NFSC_AFTER_BARRIER(7da310)
NFSC_AFTER_BARRIER(7e3b40)
NFSC_AFTER_BARRIER(7e3be0)
NFSC_AFTER_BARRIER(7bf630)
// Streaming decisions read the pools' free memory, which frees deferred to the barrier would understate (sections and
// cars thrown out to make room that is already there): CarLoader::MakeSpaceInCarMemoryPool and MakeSpaceInPool
// (TrackStreamer::HandleMemoryAllocation and MakeSpaceInPool are in streaming.cpp).
// TrackStreamer::UnactivateSection unloads the chunks of a section the display call may be drawing (ActivateSection,
// which loads them, is in streaming.cpp); below with the loading functions.
NFSC_AFTER_BARRIER(7e3580)
NFSC_AFTER_BARRIER(7e4700)
// LoadChunks: every chunk load (scenery, solids, texture packs, lights...), also from ResourceFile's own service
// without queued callbacks (below). UnloadChunks waits for rendering itself (0x732840).
// From the census: eModel::UnInit (also from AI and car code outside chunk unloads); the scenery hierarchy helper
// 0x79f150 and eStreamPackLoader::UnloadStreamingEntry are below.
NFSC_AFTER_BARRIER(55bf70)
// From the race census: CAnimScene::UnBindToGame.
NFSC_AFTER_BARRIER(45d830)
// Scenery groups and the world's topology changed by race and career events (barriers, NIS world animations):
// EnableBarrierSceneryGroup, RedoTopologyAndSceneryGroups and the per-section group refresh 0x7a2ed0; UnloadResourceFile,
// World_Shutdown: below.

#undef NFSC_AFTER_BARRIER

// After a running audio update and a running display call, and after the rest of an unfinished stepped section
// activation: other chunk loads and unloads, resource file unloads, the world's shutdown and scenery group changes keep
// their order with the section's chunk loads.
#define NFSC_AFTER_LOADING(address)                                                             \
    void sub_##address(win32::WinApplication* app, x86::CPU& cpu)                               \
    {                                                                                           \
        if (audioupdate::handOver(app, cpu, &sub_##address))                                    \
            return;                                                                             \
        audioupdate::barrier(app, cpu);                                                         \
        display::barrier(app, cpu);                                                             \
        streaming::finishSteps(app, cpu);                                                       \
        sub_##address##_guest(app, cpu);                                                        \
    }

NFSC_AFTER_LOADING(7a2a20)
NFSC_AFTER_LOADING(6ad8f0)
NFSC_AFTER_LOADING(699d20)
NFSC_AFTER_LOADING(6a8ad0)
NFSC_AFTER_LOADING(7a2ed0)
NFSC_AFTER_LOADING(6b7be0)
NFSC_AFTER_LOADING(7d9320)

#undef NFSC_AFTER_LOADING

// The scenery hierarchy helper (thiscall: scenery override, scenery pack; ret 4): sets the low half of the override's
// instance's flags word from the override and, when bit 0x800 changes on an instance with bit 0x800000, turns its
// matrix; after the barriers. A call of the override setter (0x79f250, 0x79f230) beside a running display call that
// changes only the instance's hidden bit runs at the barrier (game code sees the old flags word until then).
void sub_79f150(win32::WinApplication* app, x86::CPU& cpu)
{
    if (audioupdate::handOver(app, cpu, &sub_79f150))
        return;
    audioupdate::barrier(app, cpu);
    const x86::reg32 caller = rc::ld32(cpu.esp);
    const x86::reg32 override = cpu.ecx;
    const x86::reg32 pack = rc::ld32(cpu.esp + 4);
    if (display::concurrent() && !display::onDisplayThread(cpu) &&
        (caller == overlap::SceneryOverrideSet || caller == overlap::SceneryOverrideApply) &&
        overlap::sceneryHiddenOnly(override, pack))
    {
        // The registers the helper leaves on this path; the flags word is written at the barrier.
        const x86::reg32 index = x86::reg32(x86::sreg32(x86::sreg16(rc::ld16(override + 2))));
        const x86::reg32 instance =
            rc::ld32(pack + overlap::SceneryInstances) + index * overlap::SceneryInstanceSize;
        const x86::reg32 flags = rc::ld32(instance + overlap::SceneryInstanceFlags);
        overlap::s_sceneryWaiting.push_back(override);
        cpu.eax = flags & 0xffff0000u;
        cpu.edx = cpu.eax + rc::ld16(override + 4);
        cpu.ecx = (flags & 0x800000u) ? (x86::reg32(rc::ld16(override + 4)) ^ flags) : override;
        cpu.esp += 8;
        return;
    }
    display::barrier(app, cpu);
    sub_79f150_guest(app, cpu);
}

// eStreamPackLoader::UnloadStreamingEntry (thiscall: name hashes, count; ret 8): for each hash, moves its stream pack to
// the front of the loader's pack list, takes one from the entry's use count and, at none, waits for the end of
// rendering (0x732840, the barriers) and unloads the entry. After a running audio update; beside a running display
// call, so only an entry's unload waits.
void sub_55bb60(win32::WinApplication* app, x86::CPU& cpu)
{
    if (audioupdate::handOver(app, cpu, &sub_55bb60))
        return;
    audioupdate::barrier(app, cpu);
    sub_55bb60_guest(app, cpu);
}

// AcidEffect's constructor (emitters and their particle clouds) and destructor (kills its emitters' particles, leaves
// the emitter system's effect list); a destructor with a deletion subscriber runs it after the barrier.
void sub_759510(win32::WinApplication* app, x86::CPU& cpu)
{
    overlap::effectChange(&sub_759510, &sub_759510_guest, app, cpu);
}

void sub_750e30(win32::WinApplication* app, x86::CPU& cpu)
{
    if (rc::ld32(cpu.ecx + overlap::EffectSubscriber) && rc::ld32(cpu.ecx + overlap::EffectSubscriberCallback))
    {
        if (audioupdate::handOver(app, cpu, &sub_750e30))
            return;
        audioupdate::barrier(app, cpu);
        display::barrier(app, cpu);
        sub_750e30_guest(app, cpu);
        return;
    }
    overlap::effectChange(&sub_750e30, &sub_750e30_guest, app, cpu);
}

// EmitterSystem::Render (particle clouds, linked and geometry particles, DrawXenonEmitters): under the effects lock
// while the call runs beside the game thread.
void sub_75aa10(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!display::concurrent() || !display::onDisplayThread(cpu))
    {
        sub_75aa10_guest(app, cpu);
        return;
    }
    const SharedLockGuard guard(overlap::s_effects, app, cpu);
    sub_75aa10_guest(app, cpu);
}

// ServiceResourceLoading: after the barriers when it has load completion callbacks to run (counts at 0xa995dc and
// 0xa995e4); starting file reads needs no wait. On the audio thread it runs on the game thread. MainLoop's call beside
// a running display call that would wait (or while an earlier one waits) runs at the frame's barrier instead (MainLoop
// does not read its result).
void sub_6b68d0(win32::WinApplication* app, x86::CPU& cpu)
{
    if (audioupdate::handOver(app, cpu, &sub_6b68d0))
        return;
    const bool mainLoopCall = rc::ld32(cpu.esp) == overlap::MainLoopServiceLoading;
    if (mainLoopCall)
    {
        if (display::concurrent() && !display::onDisplayThread(cpu) &&
            (overlap::s_serviceWaiting || overlap::serviceWouldWait()))
        {
            overlap::s_serviceWaiting = true;
            cpu.esp += 4;
            return;
        }
        // This call does the work of one left waiting.
        overlap::s_serviceWaiting = false;
    }
    if (rc::ld32(overlap::LoadCallbacks) || rc::ld32(overlap::NewLoadCallbacks))
    {
        audioupdate::barrier(app, cpu);
        display::barrier(app, cpu);
    }
    const bool outer = overlap::s_mainLoopService;
    const x86::reg32 outerCaller = overlap::s_serviceCaller;
    overlap::s_serviceCaller = rc::ld32(cpu.esp);
    overlap::s_mainLoopService = overlap::s_serviceCaller == overlap::MainLoopServiceLoading;
    const uint32_t start = pf::perf::now();
    if (mainLoopCall)
        streaming::mainLoopLoading(true);
    sub_6b68d0_guest(app, cpu);
    if (mainLoopCall)
        streaming::mainLoopLoading(false);
    phases::loading(pf::perf::now() - start);
    overlap::s_mainLoopService = outer;
    overlap::s_serviceCaller = outerCaller;
}

// FEManager::Update; MainLoop's call starts a race frame's display call before it (the display
// thread's front end layer then waits until this update has run), other frames' after it.
void sub_5bb510(win32::WinApplication* app, x86::CPU& cpu)
{
    const bool mainLoop = rc::ld32(cpu.esp) == overlap::MainLoopFrontEndUpdate;
    if (mainLoop)
        phases::frontEndEntry();
    // The front end and HUD objects (FEMinList nodes, visibility) change here while FEngine::Render walks them.
    display::barrier(app, cpu);
    if (mainLoop)
    {
        const uint32_t callbacksStart = pf::perf::enabled() ? pf::perf::now() : 0;
        overlap::deferredFileCallbacks(app, cpu);
        streaming::deferredNonGameState(app, cpu);
        streaming::endSteps();
        if (pf::perf::enabled())
            phases::serial(phases::SerialFileCallbacks, pf::perf::now() - callbacksStart);
    }
    const bool overlapped = mainLoop && display::frontEndStart(app, cpu);
    if (mainLoop && !overlapped)
        display::watchBarriers(phases::RegionFrontEnd);
    const uint32_t start = pf::perf::now();
    sub_5bb510_guest(app, cpu);
    phases::frontEnd(pf::perf::now() - start);
    if (!mainLoop)
        return;
    if (overlapped)
    {
        display::frontEndDone();
        return;
    }
    phases::serial(phases::SerialFrontEnd, pf::perf::now() - start);
    display::startEarly(app, cpu);
}

// FEngine::Render: on the display thread of a call that started before MainLoop's FEManager::Update, after that
// update. Render first unlinks every package of the engine's package list (+0xd8:
// count +0xdc, ends +0xe0 and +0xe4; FEMinList::RemNode leaves 0xabadcafe in the links) and then links them back
// sorted by priority (+0x1c), then draws each package's objects. Game-thread code reads that list at any time
// (cFEng::IsPackageInControl from the sim) and changes it (FEngine::UnloadPackage from event stimuli, chyron dismissal,
// cFEng::PopNoControlPackage, FEngine::PushPackage and ProcessPackageCommands from FEManager::Update, which a
// display_frontend call no longer waits for after 100 ms or once the game thread waits for the Direct3D layer), and an
// unloaded package is freed. On a call beside the game thread, the display thread holds the execution lock for the
// whole of Render, so Render and game-thread code run in turn as in the game's own single thread. The game
// thread gives the lock up at its next preemption point (the FEMinList link changes have none inside).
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
    const bool held = app->holdContext(cpu);
    const uint32_t acquired = timed ? pf::perf::now() : 0;
    sub_5f9e40_guest(app, cpu);
    if (!held)
        return;
    app->releaseHeldContext(cpu);
    if (timed)
    {
        phases::frontEndLock(acquired - start);
        pf::perf::overlap(pf::perf::OverlapHolds, 1);
        pf::perf::overlap(pf::perf::OverlapHoldUs, acquired - start);
        pf::perf::overlap(pf::perf::OverlapHeldUs, pf::perf::now() - acquired);
    }
}

// The engine's passes that release up to three Direct3D objects queued for release (lists at 0xb1dbf8 and 0xb1eab0):
// while a display call runs beside the game thread they run at the barrier instead.
void sub_725b40(win32::WinApplication* app, x86::CPU& cpu)
{
    if (display::concurrent() && !display::onDisplayThread(cpu))
    {
        overlap::s_releasesWaiting = true;
        cpu.esp += 4;
        return;
    }
    sub_725b40_guest(app, cpu);
}

void sub_726090(win32::WinApplication* app, x86::CPU& cpu)
{
    if (display::concurrent() && !display::onDisplayThread(cpu))
    {
        overlap::s_frameReleasesWaiting = true;
        cpu.esp += 4;
        return;
    }
    sub_726090_guest(app, cpu);
}

// The engine's empty wait for the end of rendering, called before chunks unload, streaming sections and entries are
// freed, car skins and logos are rewritten and the front end's cars go: the barriers of the audio update and the
// display call.
void sub_732840(win32::WinApplication* app, x86::CPU& cpu)
{
    if (audioupdate::handOver(app, cpu, &sub_732840))
        return;
    audioupdate::barrier(app, cpu);
    display::barrier(app, cpu);
    // What follows unloads or frees: after an unfinished stepped section activation.
    streaming::finishSteps(app, cpu);
    cpu.esp += 4;
}

}
}
