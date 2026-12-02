// Game state that both the sim and the display call change (Attrib reference counts and collections, bRandom, shared
// strings, joylog, map icons): while a display call runs beside the game thread, each override runs the translated
// body under one recursive host lock. The display thread draws bRandom numbers from a seed of its own then.

#include "display.h"
#include "guestcall.h"
#include "guestlock.h"
#include "overlap.h"
#include "sections.h"

#include <lib/memmap.h>
#include <lib/scheduler.h>
#include <lib/teb.h>
#include <native.h>
#include <platform/config.h>
#include <platform/perf.h>
#include <recomp.h>

#include <algorithm>
#include <atomic>

namespace nfsc
{

namespace
{

// Every shared lock (guestlock.h), registered as it is constructed (the table is constant-initialised).
const int MaxSharedLocks = 48;
SharedLock* s_sharedLocks[MaxSharedLocks] = {};
std::atomic<int> s_sharedLockCount{0};

}

SharedLock::SharedLock(const char* name)
    :   m_name(name)
    ,   m_mutex(name, true)
{
    const int index = s_sharedLockCount.fetch_add(1, std::memory_order_relaxed);
    if (index < MaxSharedLocks)
        s_sharedLocks[index] = this;
}

const SharedLock* sharedLockHeld(const x86::CPU& cpu)
{
    const int count = std::min(MaxSharedLocks, s_sharedLockCount.load(std::memory_order_relaxed));
    for (int i = 0; i < count; ++i)
    {
        if (s_sharedLocks[i] && s_sharedLocks[i]->heldBy(cpu))
            return s_sharedLocks[i];
    }
    return nullptr;
}

namespace
{

SharedLock s_gameStateLock("game_state");
// perf_log: thread block of the outermost holder (0: none), its pf::perf::Holder kind + 1 (top byte) with its guest
// thread id, and the outermost takes so far.
std::atomic<x86::reg32> s_stateHolder{0};
std::atomic<uint32_t> s_stateHolderKind{0};
std::atomic<uint32_t> s_stateTakes{0};
// perf_log: set while the display thread waits for the lock; outermost takes by other threads meanwhile are timed.
std::atomic<bool> s_displayWaiting{false};

// bRandom's global seed; the display thread's copy, taken as each overlapped call starts.
const x86::reg32 RandomSeed = 0x00a4d3d0;
win32::MemMap* s_displaySeed = nullptr;

// The game state lock while a display call or an audio update runs beside the game thread (as ConcurrentLockGuard),
// for the override of the guest function at address. With perf_log the display thread's waits are reported with
// their parts, the outermost holder is recorded, and the outermost holds that begin during such a wait are timed.
class StateLockGuard
{
public:
    StateLockGuard(win32::WinApplication* app, const x86::CPU& cpu, x86::reg32 function)
        :   m_locked(display::concurrent() || audioupdate::concurrent())
        ,   m_outer(false)
        ,   m_watched(false)
    {
        if (!m_locked)
            return;
        // The lists may not change under the game thread's section list copy.
        if (display::onDisplayThread(cpu))
            sections::waitCopy();
        if (display::onDisplayThread(cpu) && !rc::ld32(cpu.efs + win32::teb::HostLock))
            lockOnDisplay(app, cpu);
        else
            lockReleasingContext(s_gameStateLock.mutex(), app, cpu);
        s_gameStateLock.acquired(cpu);
        if (!pf::perf::enabled())
            return;
        if (display::concurrent())
            pf::perf::overlap(pf::perf::OverlapStateLocks, 1);
        if (s_stateHolder.load(std::memory_order_relaxed) == cpu.efs)
            return;
        m_outer = true;
        s_stateTakes.fetch_add(1, std::memory_order_relaxed);
        s_stateHolder.store(cpu.efs, std::memory_order_relaxed);
        const int kind = win32::scheduler::holder(app->getMemory<win32::ThreadControl*>(cpu.efs +
                                                                                         win32::teb::HostControl));
        const uint32_t guestId = rc::ld32(cpu.efs + win32::teb::ThreadId);
        s_stateHolderKind.store(uint32_t(kind + 1) << 24 | (guestId & 0xffffff), std::memory_order_relaxed);
        if (!s_displayWaiting.load(std::memory_order_relaxed) || display::onDisplayThread(cpu))
            return;
        m_watched = true;
        m_hold.kind = kind;
        m_hold.guestId = guestId;
        m_hold.hostThread = pf::perf::currentThread();
        m_hold.function = function;
        m_hold.caller = rc::ld32(cpu.esp);
        m_hold.unlockedUs = pf::perf::gameUnlockedTotal();
        m_hold.us = pf::perf::now();
    }
    ~StateLockGuard()
    {
        if (!m_locked)
            return;
        if (m_watched)
        {
            m_hold.us = pf::perf::now() - m_hold.us;
            m_hold.unlockedUs = pf::perf::gameUnlockedTotal() - m_hold.unlockedUs;
            pf::perf::stateLockHold(m_hold);
        }
        if (m_outer)
        {
            s_stateHolderKind.store(0, std::memory_order_relaxed);
            s_stateHolder.store(0, std::memory_order_relaxed);
        }
        s_gameStateLock.unlock();
    }

private:
    StateLockGuard(const StateLockGuard&) = delete;
    StateLockGuard& operator=(const StateLockGuard&) = delete;

    static void lockOnDisplay(win32::WinApplication* app, const x86::CPU& cpu)
    {
        if (s_gameStateLock.mutex().tryLock())
            return;
        const bool timed = pf::perf::enabled();
        if (timed)
            s_displayWaiting.store(true, std::memory_order_relaxed);
        pf::perf::StateWait wait{};
        const uint32_t holder = s_stateHolderKind.load(std::memory_order_relaxed);
        wait.holder = int(holder >> 24) - 1;
        wait.guestId = holder & 0xffffff;
        const uint32_t takes = s_stateTakes.load(std::memory_order_relaxed);
        const uint32_t start = pf::perf::now();
        lockReleasingContext(s_gameStateLock.mutex(), app, cpu);
        if (!timed)
            return;
        s_displayWaiting.store(false, std::memory_order_relaxed);
        wait.us = pf::perf::now() - start;
        wait.takes = s_stateTakes.load(std::memory_order_relaxed) - takes;
        pf::perf::stateLockWait(wait);
    }

    const bool m_locked;
    bool m_outer;
    bool m_watched;
    pf::perf::StateHold m_hold{};
};

}

namespace overlap
{

void starting()
{
    if (!s_displaySeed)
        s_displaySeed = new win32::MemMap(16);
    rc::st32(s_displaySeed->getBlockStart(), rc::ld32(RandomSeed));
    sections::beginLateCopy();
}

void started()
{
    sections::copyForDisplay();
}

}

#define NFSC_GAME_STATE_LOCKED(address)                                                         \
    void sub_##address##_guest(win32::WinApplication* app, x86::CPU& cpu);                    \
    namespace native                                                                            \
    {                                                                                           \
    void sub_##address(win32::WinApplication* app, x86::CPU& cpu)                               \
    {                                                                                           \
        const StateLockGuard guard(app, cpu, 0x##address);                                      \
        sub_##address##_guest(app, cpu);                                                        \
    }                                                                                           \
    }

// Attrib: every function that changes a collection's reference count (the 16-bit word at +8) or frees one.
NFSC_GAME_STATE_LOCKED(461340)
NFSC_GAME_STATE_LOCKED(461380)
NFSC_GAME_STATE_LOCKED(461b50)
NFSC_GAME_STATE_LOCKED(465a30)
NFSC_GAME_STATE_LOCKED(465a80)
NFSC_GAME_STATE_LOCKED(467370)
NFSC_GAME_STATE_LOCKED(4681c0)
NFSC_GAME_STATE_LOCKED(4682b0)
NFSC_GAME_STATE_LOCKED(468880)
NFSC_GAME_STATE_LOCKED(468cc0)
NFSC_GAME_STATE_LOCKED(4691d0)
NFSC_GAME_STATE_LOCKED(469270)
NFSC_GAME_STATE_LOCKED(4693d0)
NFSC_GAME_STATE_LOCKED(469610)
NFSC_GAME_STATE_LOCKED(469870)
NFSC_GAME_STATE_LOCKED(469a20)
NFSC_GAME_STATE_LOCKED(469bc0)
NFSC_GAME_STATE_LOCKED(469c40)
NFSC_GAME_STATE_LOCKED(469cb0)
NFSC_GAME_STATE_LOCKED(469d10)
NFSC_GAME_STATE_LOCKED(469d50)
NFSC_GAME_STATE_LOCKED(46ac80)
NFSC_GAME_STATE_LOCKED(46ad10)
NFSC_GAME_STATE_LOCKED(46ad80)
NFSC_GAME_STATE_LOCKED(46b3c0)
// bRandom(int, seed*), bRandom(float, seed*).
NFSC_GAME_STATE_LOCKED(46daa0)
NFSC_GAME_STATE_LOCKED(46dae0)
// bSharedStringPool::Allocate, Free.
NFSC_GAME_STATE_LOCKED(471c80)
NFSC_GAME_STATE_LOCKED(471ec0)
// Joylog::GetData (two forms), GetSignedData, AddData (two forms), AddOrGetData (unsigned, string, wide string).
NFSC_GAME_STATE_LOCKED(6b3b30)
NFSC_GAME_STATE_LOCKED(6b3bc0)
NFSC_GAME_STATE_LOCKED(6b3b90)
NFSC_GAME_STATE_LOCKED(6b3c50)
NFSC_GAME_STATE_LOCKED(6b3c80)
NFSC_GAME_STATE_LOCKED(6b3d00)
NFSC_GAME_STATE_LOCKED(6b3db0)
NFSC_GAME_STATE_LOCKED(6b3ee0)
// GManager::AllocIcon.
NFSC_GAME_STATE_LOCKED(626f90)
// GetTextureInfo (moves the pack it found to the front of the texture pack list at 0xa90084).
NFSC_GAME_STATE_LOCKED(55cfd0)
// WCollisionMgr::GetInstanceListGuts (two forms; they mark the instances they visit).
NFSC_GAME_STATE_LOCKED(8127b0)
NFSC_GAME_STATE_LOCKED(812a70)
// VisibleSectionManager::FindDrivableSection(int) (moves the section it found to the front of the drivable list).
NFSC_GAME_STATE_LOCKED(7a0590)
// TrackStreamer::DetermineStreamingSections (its own inlined copy of that search moves the section to the front).
NFSC_GAME_STATE_LOCKED(7a4680)
// VisibleSectionManager::ActivateOverlay (another inlined copy of that search).
NFSC_GAME_STATE_LOCKED(7a3160)
// Walks of that list: FindDrivableSection(bVector3) (below), FindClosestBoundary (below).

#undef NFSC_GAME_STATE_LOCKED

namespace
{

// A car's collider (its instance cache list at +0x5c and the caches' face vectors) is rebuilt by the sim
// (RigidBody::UpdateCollider -> WCollider::Refresh; InvalidateAllCachedData, also per collider from
// InvalidateIntersectingColliders) while the display call's car shadow and Render walk it (WWorldPos::FindClosestFace
// -> FindClosestFaceInternal, whose loops end on cursor == end, reloading the end; a list rebuilt under it is read
// past its end). A lock per collider (16 recursive stripes by the collider's address), taken by those writers on the
// game thread while a display call runs beside it and by the display thread's FindClosestFace. The game thread waits
// for a stripe with the execution lock released (the display thread may need it inside FindClosestFace).
const int ColliderStripeCount = 16;

SharedLock& colliderStripe(x86::reg32 collider)
{
    static SharedLock* const* const s_stripes = []
    {
        static SharedLock* stripes[ColliderStripeCount];
        for (SharedLock*& stripe : stripes)
            stripe = new SharedLock("collider");
        return stripes;
    }();
    return *s_stripes[((collider >> 3) * 2654435761u) >> 28];
}

// Runs a writer of the collider at thisAddress (thiscall: ecx) on the game thread.
void colliderWriter(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr guest)
{
    // The game thread starts and ends display calls itself, so the flag cannot change during the call.
    if (!display::concurrent() || display::onDisplayThread(cpu))
    {
        guest(app, cpu);
        return;
    }
    const SharedLockGuard guard(colliderStripe(cpu.ecx), app, cpu);
    guest(app, cpu);
}

}

void sub_816ac0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_816bf0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_812440_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_817060_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace native
{

// WCollider::Refresh(Vector4 const*), Refresh(Vector3 const&, float, bool) (EmptyLists, ReserveLists, PrepareRegion
// and the instance lists), InvalidateAllCachedData.
void sub_816ac0(win32::WinApplication* app, x86::CPU& cpu)
{
    colliderWriter(app, cpu, &sub_816ac0_guest);
}

void sub_816bf0(win32::WinApplication* app, x86::CPU& cpu)
{
    colliderWriter(app, cpu, &sub_816bf0_guest);
}

void sub_812440(win32::WinApplication* app, x86::CPU& cpu)
{
    colliderWriter(app, cpu, &sub_812440_guest);
}

// WWorldPos::FindClosestFace(WCollider const*, ...): on the display thread, under the collider's lock; the game
// thread's own calls cannot race with its writes. A null collider takes the instance list path that builds its own
// list.
void sub_817060(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 collider = rc::ld32(cpu.esp + 4);
    if (!collider || !display::onDisplayThread(cpu))
    {
        sub_817060_guest(app, cpu);
        return;
    }
    const SharedLockGuard guard(colliderStripe(collider), app, cpu);
    sub_817060_guest(app, cpu);
}

}

void sub_7a3290_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_46db30_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_46db70_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_46daa0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_46dae0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

// bRandom of the global seed on the display thread of an overlapped call: the seeded form (cdecl: range, seed*) with
// the display thread's seed, returning as the global form (cdecl: range).
bool displayRandom(win32::WinApplication* app, x86::CPU& cpu, win32::MethodPtr seeded)
{
    if (!display::concurrent() || !display::onDisplayThread(cpu))
        return false;
    const x86::CPU guest = callGuest(app, cpu, seeded, cpu.ecx, { rc::ld32(cpu.esp + 4),
                                                                   s_displaySeed->getBlockStart() });
    const x86::reg32 esp = cpu.esp;
    const bool terminate = cpu.terminate;
    cpu = guest;
    cpu.esp = esp + 4;
    cpu.terminate = terminate;
    return true;
}

}

namespace native
{

// bRandom(int).
void sub_46db30(win32::WinApplication* app, x86::CPU& cpu)
{
    if (displayRandom(app, cpu, &sub_46daa0_guest))
        return;
    const StateLockGuard guard(app, cpu, 0x46db30);
    sub_46db30_guest(app, cpu);
}

// bRandom(float).
void sub_46db70(win32::WinApplication* app, x86::CPU& cpu)
{
    if (displayRandom(app, cpu, &sub_46dae0_guest))
        return;
    const StateLockGuard guard(app, cpu, 0x46db70);
    sub_46db70_guest(app, cpu);
}

// VisibleSectionManager::FindDrivableSection(bVector3) (scenery culling of each view, light flares): on the display
// thread of an overlapped call on the copied section lists (sections.cpp), elsewhere under the game state lock.
void sub_7a3290(win32::WinApplication* app, x86::CPU& cpu)
{
    if (sections::findDrivableOnCopy(app, cpu))
        return;
    const StateLockGuard guard(app, cpu, 0x7a3290);
    sub_7a3290_guest(app, cpu);
}

// VisibleSectionManager::FindClosestBoundary (sections.cpp), under the game state lock.
void sub_7a03e0(win32::WinApplication* app, x86::CPU& cpu)
{
    const StateLockGuard guard(app, cpu, 0x7a03e0);
    sections::findClosestBoundary(app, cpu);
}

}

}
