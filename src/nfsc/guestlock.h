#ifndef NFSC_GUESTLOCK_H_
#define NFSC_GUESTLOCK_H_

#include "display.h"

#include <lib/teb.h>
#include <lib/winapp.h>
#include <platform/perf.h>
#include <platform/sync.h>
#include <recomp.h>

#include <atomic>

namespace nfsc
{

// Lock attempts before a contended host lock waits in the kernel.
const int LockSpinTries = 64;

// Releases every level of the execution lock the calling thread holds for its lifetime (none on a thread running
// without it).
class ContextRelease
{
public:
    ContextRelease(win32::WinApplication* app, const x86::CPU& cpu)
        :   m_app(app)
        ,   m_cpu(cpu)
        ,   m_depth(app->contextDepth())
    {
        for (int i = 0; i < m_depth; ++i)
            m_app->unlockContext(m_cpu);
    }
    ~ContextRelease()
    {
        for (int i = 0; i < m_depth; ++i)
            m_app->lockContext(m_cpu);
    }

private:
    ContextRelease(const ContextRelease&) = delete;
    ContextRelease& operator=(const ContextRelease&) = delete;
    win32::WinApplication*  m_app;
    const x86::CPU&         m_cpu;
    const int               m_depth;
};

// Takes a host lock; a thread holding the execution lock waits for it with the execution lock released, as for a
// guest critical section: the owner may need the execution lock to finish. Waits are counted for perf_log; device:
// the Direct3D layer.
template< typename M >
inline void lockReleasingContext(M& mutex, win32::WinApplication* app, const x86::CPU& cpu, bool device = false)
{
    // A short spin first: the other thread's sections are short, a kernel wait and hand-over is not.
    for (int i = 0; i < LockSpinTries; ++i)
    {
        if (mutex.tryLock())
            return;
        __asm__ volatile("yield");
    }
    const bool timed = pf::perf::enabled();
    const uint32_t start = timed ? pf::perf::now() : 0;
    pf::perf::blocking(pf::perf::BlockCritSec);
    {
        const ContextRelease release(app, cpu);
        mutex.lock();
    }
    if (!timed)
        return;
    const bool display = display::onDisplayThread(cpu);
    const pf::perf::Overlap count = device ? pf::perf::OverlapDeviceWaits
                                  : display ? pf::perf::OverlapDisplayWaits : pf::perf::OverlapGameWaits;
    pf::perf::overlap(count, 1);
    pf::perf::overlap(pf::perf::Overlap(count + 1), pf::perf::now() - start);
}

// A recursive host lock that the display call can take while it runs beside the game thread (game state, colliders,
// effects, events, allocators), knowing the guest thread block that holds it. Lock order: no thread waits for the
// display call while it holds one (display::barrier names a caller that does, once), and every wait for one releases
// the execution lock (the holder may need it to finish).
class SharedLock
{
public:
    explicit SharedLock(const char* name);

    bool heldBy(const x86::CPU& cpu) const
    {
        return cpu.efs && m_owner.load(std::memory_order_relaxed) == cpu.efs;
    }
    void lock(win32::WinApplication* app, const x86::CPU& cpu)
    {
        lockReleasingContext(m_mutex, app, cpu);
        acquired(cpu);
    }
    // After a lock of mutex() by other means (a timed wait).
    void acquired(const x86::CPU& cpu)
    {
        if (m_depth++ == 0)
            m_owner.store(cpu.efs, std::memory_order_relaxed);
    }
    void unlock()
    {
        if (--m_depth == 0)
            m_owner.store(0, std::memory_order_relaxed);
        m_mutex.unlock();
    }
    pf::LwMutex& mutex() { return m_mutex; }
    const char* name() const { return m_name; }

private:
    SharedLock(const SharedLock&) = delete;
    SharedLock& operator=(const SharedLock&) = delete;
    const char*                 m_name;
    pf::LwMutex                 m_mutex;
    std::atomic<x86::reg32>     m_owner{ 0 };
    int                         m_depth = 0;    // the owner's only
};

// The first shared lock the calling guest thread holds, or null.
const SharedLock* sharedLockHeld(const x86::CPU& cpu);

class SharedLockGuard
{
public:
    SharedLockGuard(SharedLock& lock, win32::WinApplication* app, const x86::CPU& cpu)
        :   m_lock(lock)
    {
        m_lock.lock(app, cpu);
    }
    ~SharedLockGuard()
    {
        m_lock.unlock();
    }

private:
    SharedLockGuard(const SharedLockGuard&) = delete;
    SharedLockGuard& operator=(const SharedLockGuard&) = delete;
    SharedLock& m_lock;
};

// Holds a recursive host lock that guards game state.
class GuestLockGuard
{
public:
    GuestLockGuard(pf::LwMutex& mutex, win32::WinApplication* app, const x86::CPU& cpu)
        :   m_mutex(mutex)
    {
        lockReleasingContext(m_mutex, app, cpu);
    }
    ~GuestLockGuard()
    {
        m_mutex.unlock();
    }

private:
    GuestLockGuard(const GuestLockGuard&) = delete;
    GuestLockGuard& operator=(const GuestLockGuard&) = delete;
    pf::LwMutex& m_mutex;
};

// Holds the front end lock (win32::WinApplication::frontEndLock), nested holds counted; keep: also while the thread
// gives the execution lock up.
class FrontEndGuard
{
public:
    FrontEndGuard(win32::WinApplication* app, const x86::CPU& cpu, bool keep = false)
        :   m_app(app)
        ,   m_holds(cpu.efs + win32::teb::HostFrontEnd)
    {
        const x86::reg32 holds = rc::ld32(m_holds);
        if (!holds)
            lockReleasingContext(app->frontEndLock(), app, cpu);
        rc::st32(m_holds, holds ? holds + 1 : keep ? win32::WinApplication::FrontEndKept + 1 : 1);
    }
    ~FrontEndGuard()
    {
        const x86::reg32 holds = rc::ld32(m_holds) - 1;
        const bool last = (holds & ~win32::WinApplication::FrontEndKept) == 0;
        rc::st32(m_holds, last ? 0 : holds);
        if (last)
            m_app->frontEndLock().unlock();
    }

private:
    FrontEndGuard(const FrontEndGuard&) = delete;
    FrontEndGuard& operator=(const FrontEndGuard&) = delete;
    win32::WinApplication* const m_app;
    const x86::reg32 m_holds;
};

// Holds the lock only while a display call runs beside the game thread; the flags
// change only on the game thread outside such guards.
class ConcurrentLockGuard
{
public:
    ConcurrentLockGuard(SharedLock& lock, win32::WinApplication* app, const x86::CPU& cpu)
        :   m_lock(lock)
        ,   m_locked(display::concurrent())
    {
        if (!m_locked)
            return;
        m_lock.lock(app, cpu);
        if (pf::perf::enabled() && display::concurrent())
            pf::perf::overlap(pf::perf::OverlapStateLocks, 1);
    }
    ~ConcurrentLockGuard()
    {
        if (m_locked)
            m_lock.unlock();
    }

private:
    ConcurrentLockGuard(const ConcurrentLockGuard&) = delete;
    ConcurrentLockGuard& operator=(const ConcurrentLockGuard&) = delete;
    SharedLock& m_lock;
    const bool m_locked;
};

}

#endif
