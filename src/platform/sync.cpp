#include <platform/sync.h>
#include <platform/log.h>
#include <platform/watchdog.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/error.h>
#include <atomic>
#include <cstring>

namespace pf
{

namespace
{

// Objects created and not deleted yet, for syncCounts.
std::atomic<int> s_threads{0};
std::atomic<uint32_t> s_stackBytes{0};
std::atomic<int> s_semaphores{0};
std::atomic<int> s_mutexes{0};
std::atomic<int> s_lwMutexes{0};
std::atomic<int> s_condVars{0};

// Longest kernel wait timeout used, in microseconds.
const uint32_t MaxTimeoutUs = 0x7fffffff;

// Locks that exist, one per slot, for forEachHeldLock; locks past the last slot are not listed.
const int TrackedLocks = 256;
std::atomic<Mutex*> s_trackedMutexes[TrackedLocks];
std::atomic<LwMutex*> s_trackedLwMutexes[TrackedLocks];

template< typename T >
void track(std::atomic<T*> (&slots)[TrackedLocks], T* lock)
{
    for (std::atomic<T*>& slot : slots)
    {
        T* expected = nullptr;
        if (!slot.load(std::memory_order_relaxed)
            && slot.compare_exchange_strong(expected, lock, std::memory_order_acq_rel))
            return;
    }
}

template< typename T >
void untrack(std::atomic<T*> (&slots)[TrackedLocks], T* lock)
{
    for (std::atomic<T*>& slot : slots)
    {
        T* expected = lock;
        if (slot.load(std::memory_order_relaxed) == lock
            && slot.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel))
            return;
    }
}

// SceLibKernel exports these without a declaration in the SDK headers.
struct LwMutexInfo
{
    SceSize     size;
    SceUID      id;
    char        name[32];
    int         attr;
    void*       work;
    int         initCount;
    int         currentCount;
    SceUID      currentOwnerId;
    SceUInt32   numWaitThreads;
};
static_assert(sizeof(LwMutexInfo) == 0x40, "SceKernelLwMutexInfo size");

extern "C" int sceKernelGetLwMutexInfo(SceKernelLwMutexWork* work, LwMutexInfo* info);
extern "C" int sceKernelGetLwMutexInfoById(SceUID lwMutexId, LwMutexInfo* info);

void copyName(char (&to)[32], const char* from)
{
    memcpy(to, from, sizeof(to));
    to[sizeof(to) - 1] = 0;
}

bool mutexState(SceUID id, LockState* state)
{
    SceKernelMutexInfo info;
    info.size = sizeof(info);
    if (sceKernelGetMutexInfo(id, &info) < 0)
        return false;
    copyName(state->name, info.name);
    state->owner = info.currentOwnerId;
    state->count = info.currentCount;
    state->waiters = info.numWaitThreads;
    state->lightweight = false;
    return true;
}

bool lwMutexState(const LwMutexInfo& info, LockState* state)
{
    copyName(state->name, info.name);
    state->owner = info.currentOwnerId;
    state->count = info.currentCount;
    state->waiters = int(info.numWaitThreads);
    state->lightweight = true;
    return true;
}

SceUInt timeoutUs(uint32_t milliseconds)
{
    const uint64_t us = uint64_t(milliseconds) * 1000u;
    return us == 0 ? 1 : us > MaxTimeoutUs ? MaxTimeoutUs : SceUInt(us);
}

// True when a wait got the object, false on timeout; fatal on any other error.
bool waitResult(int result, const char* function)
{
    if (result == int(SCE_KERNEL_ERROR_WAIT_TIMEOUT))
        return false;
    if (result < 0)
        fatal("%s failed: 0x%08x", function, result);
    return true;
}

}

Mutex::Mutex(const char* name, bool recursive, bool priorityOrder)
    :   m_id(sceKernelCreateMutex(name, (recursive ? SCE_KERNEL_MUTEX_ATTR_RECURSIVE : 0)
                                        | (priorityOrder ? SCE_KERNEL_ATTR_THREAD_PRIO : 0), 0, nullptr))
{
    strncpy(m_name, name, sizeof(m_name) - 1);
    m_name[sizeof(m_name) - 1] = 0;
    if (m_id < 0)
        fatal("sceKernelCreateMutex(%s) failed: 0x%08x", name, m_id);
    s_mutexes.fetch_add(1, std::memory_order_relaxed);
    track(s_trackedMutexes, this);
}

Mutex::~Mutex()
{
    untrack(s_trackedMutexes, this);
    sceKernelDeleteMutex(m_id);
    m_id = -1;
    s_mutexes.fetch_sub(1, std::memory_order_relaxed);
}

void Mutex::lock()
{
    int result = sceKernelLockMutex(m_id, 1, nullptr);
    if (result < 0)
        logError("sceKernelLockMutex(%s) failed: 0x%08x", m_name, result);
}

void Mutex::unlock()
{
    int result = sceKernelUnlockMutex(m_id, 1);
    if (result < 0)
        logError("sceKernelUnlockMutex(%s) failed: 0x%08x", m_name, result);
}

bool Mutex::tryLock()
{
    return sceKernelTryLockMutex(m_id, 1) == 0;
}

static SceKernelLwMutexWork* lwWork(int64_t* work)
{
    static_assert(sizeof(SceKernelLwMutexWork) == 4 * sizeof(int64_t), "LwMutex work area size");
    return reinterpret_cast<SceKernelLwMutexWork*>(work);
}

LwMutex::LwMutex(const char* name, bool recursive)
{
    strncpy(m_name, name, sizeof(m_name) - 1);
    m_name[sizeof(m_name) - 1] = 0;
    const int result = sceKernelCreateLwMutex(lwWork(m_work), m_name, recursive ? SCE_KERNEL_MUTEX_ATTR_RECURSIVE : 0, 0,
                                              nullptr);
    if (result < 0)
        fatal("sceKernelCreateLwMutex(%s) failed: 0x%08x", name, result);
    s_lwMutexes.fetch_add(1, std::memory_order_relaxed);
    track(s_trackedLwMutexes, this);
}

LwMutex::~LwMutex()
{
    untrack(s_trackedLwMutexes, this);
    sceKernelDeleteLwMutex(lwWork(m_work));
    s_lwMutexes.fetch_sub(1, std::memory_order_relaxed);
}

void LwMutex::lock()
{
    const int result = sceKernelLockLwMutex(lwWork(m_work), 1, nullptr);
    if (result < 0)
        logError("sceKernelLockLwMutex(%s) failed: 0x%08x", m_name, result);
}

void LwMutex::unlock()
{
    const int result = sceKernelUnlockLwMutex(lwWork(m_work), 1);
    if (result < 0)
        logError("sceKernelUnlockLwMutex(%s) failed: 0x%08x", m_name, result);
}

bool LwMutex::tryLock()
{
    return sceKernelTryLockLwMutex(lwWork(m_work), 1) == 0;
}

CondVar::CondVar(const char* name, Mutex& mutex)
    :   m_id(sceKernelCreateCond(name, 0, mutex.handle(), nullptr))
{
    if (m_id < 0)
        fatal("sceKernelCreateCond(%s) failed: 0x%08x", name, m_id);
    s_condVars.fetch_add(1, std::memory_order_relaxed);
}

CondVar::~CondVar()
{
    sceKernelDeleteCond(m_id);
    s_condVars.fetch_sub(1, std::memory_order_relaxed);
}

void CondVar::wait()
{
    waitResult(sceKernelWaitCond(m_id, nullptr), "sceKernelWaitCond");
}

bool CondVar::waitFor(uint32_t milliseconds)
{
    SceUInt timeout = timeoutUs(milliseconds);
    return waitResult(sceKernelWaitCond(m_id, &timeout), "sceKernelWaitCond");
}

void CondVar::signal()
{
    sceKernelSignalCond(m_id);
}

void CondVar::broadcast()
{
    sceKernelSignalCondAll(m_id);
}

Semaphore::Semaphore(const char* name, int initialCount, int maxCount)
    :   m_id(sceKernelCreateSema(name, 0, initialCount, maxCount, nullptr))
{
    if (m_id < 0)
        fatal("sceKernelCreateSema(%s) failed: 0x%08x", name, m_id);
    s_semaphores.fetch_add(1, std::memory_order_relaxed);
}

Semaphore::~Semaphore()
{
    sceKernelDeleteSema(m_id);
    s_semaphores.fetch_sub(1, std::memory_order_relaxed);
}

void Semaphore::wait()
{
    waitResult(sceKernelWaitSema(m_id, 1, nullptr), "sceKernelWaitSema");
}

bool Semaphore::waitFor(uint32_t milliseconds)
{
    SceUInt timeout = timeoutUs(milliseconds);
    return waitResult(sceKernelWaitSema(m_id, 1, &timeout), "sceKernelWaitSema");
}

bool Semaphore::waitForUs(uint32_t microseconds)
{
    if (microseconds == 0)
        return tryWait();
    SceUInt timeout = microseconds > MaxTimeoutUs ? MaxTimeoutUs : microseconds;
    return waitResult(sceKernelWaitSema(m_id, 1, &timeout), "sceKernelWaitSema");
}

bool Semaphore::tryWait()
{
    return sceKernelPollSema(m_id, 1) == 0;
}

void Semaphore::post(int count)
{
    int result = sceKernelSignalSema(m_id, count);
    if (result < 0)
        logError("sceKernelSignalSema failed: 0x%08x", result);
}

// core3_lower: priority steps added for threads on core 3 alone.
static std::atomic<int> s_core3Lower{0};

static int adjustedPriority(int cpuMask, int priority)
{
    const int lower = s_core3Lower.load(std::memory_order_relaxed);
    if (lower == 0 || cpuMask != Thread::Cpu3)
        return priority;
    return priority + lower < Thread::PriorityLowest ? priority + lower : Thread::PriorityLowest;
}

Thread::Thread(const char* name, Entry entry, void* argument, int priority, uint32_t stackSize, int cpuMask)
    :   m_id(sceKernelCreateThread(name, &trampoline, adjustedPriority(cpuMask, priority), stackSize, 0, cpuMask,
                                   nullptr))
    ,   m_entry(entry)
    ,   m_argument(argument)
    ,   m_started(false)
    ,   m_stackSize(stackSize)
    ,   m_cpuMask(cpuMask)
{
    if (m_id < 0)
        fatal("sceKernelCreateThread(%s) failed: 0x%08x", name, m_id);
    s_threads.fetch_add(1, std::memory_order_relaxed);
    s_stackBytes.fetch_add(stackSize, std::memory_order_relaxed);
}

Thread::~Thread()
{
    if (m_started)
        join();
    sceKernelDeleteThread(m_id);
    s_threads.fetch_sub(1, std::memory_order_relaxed);
    s_stackBytes.fetch_sub(m_stackSize, std::memory_order_relaxed);
}

void Thread::start()
{
    Thread* self = this;
    m_started = true;
    int result = sceKernelStartThread(m_id, sizeof(self), &self);
    if (result < 0)
        fatal("sceKernelStartThread failed: 0x%08x", result);
}

int Thread::join()
{
    int status = 0;
    if (m_started)
    {
        sceKernelWaitThreadEnd(m_id, &status, nullptr);
        m_started = false;
    }
    return status;
}

static bool changePriority(SceUID id, int priority)
{
    const int result = sceKernelChangeThreadPriority(id, priority);
    if (result < 0)
        logError("sceKernelChangeThreadPriority(%d) failed: 0x%08x", priority, result);
    return result >= 0;
}

static bool changeCpuMask(SceUID id, int cpuMask)
{
    const int result = sceKernelChangeThreadCpuAffinityMask(id, cpuMask);
    if (result < 0)
        logError("sceKernelChangeThreadCpuAffinityMask(0x%x) failed: 0x%08x", cpuMask, result);
    return result >= 0;
}

bool Thread::setPriority(int priority)
{
    return changePriority(m_id, adjustedPriority(m_cpuMask, priority));
}

bool Thread::setCpuMask(int cpuMask)
{
    if (!changeCpuMask(m_id, cpuMask))
        return false;
    m_cpuMask = cpuMask;
    return true;
}

int Thread::currentId()
{
    return sceKernelGetThreadId();
}

bool Thread::setCurrentPriority(int priority)
{
    const SceUID id = sceKernelGetThreadId();
    return changePriority(id, adjustedPriority(sceKernelGetThreadCpuAffinityMask(id), priority));
}

void Thread::setCore3Lower(int steps)
{
    s_core3Lower.store(steps, std::memory_order_relaxed);
}

bool Thread::setCurrentCpuMask(int cpuMask)
{
    return changeCpuMask(sceKernelGetThreadId(), cpuMask);
}

bool Mutex::state(LockState* state) const
{
    return mutexState(m_id, state);
}

bool LwMutex::state(LockState* state)
{
    LwMutexInfo info;
    info.size = sizeof(info);
    return sceKernelGetLwMutexInfo(lwWork(m_work), &info) >= 0 && lwMutexState(info, state);
}

bool lockState(SceUID id, LockState* state)
{
    if (mutexState(id, state))
        return true;
    LwMutexInfo info;
    info.size = sizeof(info);
    return sceKernelGetLwMutexInfoById(id, &info) >= 0 && lwMutexState(info, state);
}

void forEachHeldLock(void (*visit)(const LockState& state, void* context), void* context)
{
    LockState state;
    for (std::atomic<Mutex*>& slot : s_trackedMutexes)
    {
        const Mutex* lock = slot.load(std::memory_order_acquire);
        if (lock && lock->state(&state) && (state.owner > 0 || state.count > 0))
            visit(state, context);
    }
    for (std::atomic<LwMutex*>& slot : s_trackedLwMutexes)
    {
        LwMutex* lock = slot.load(std::memory_order_acquire);
        if (lock && lock->state(&state) && (state.owner > 0 || state.count > 0))
            visit(state, context);
    }
}

SyncCounts syncCounts()
{
    SyncCounts counts;
    counts.threads = s_threads.load(std::memory_order_relaxed);
    counts.stackBytes = s_stackBytes.load(std::memory_order_relaxed);
    counts.semaphores = s_semaphores.load(std::memory_order_relaxed);
    counts.mutexes = s_mutexes.load(std::memory_order_relaxed);
    counts.lwMutexes = s_lwMutexes.load(std::memory_order_relaxed);
    counts.condVars = s_condVars.load(std::memory_order_relaxed);
    return counts;
}

int Thread::trampoline(SceSize argumentSize, void* argument)
{
    (void)argumentSize;
    Thread* self = *static_cast<Thread**>(argument);
    const int id = sceKernelGetThreadId();
    watchdog::addThread(id);
    const int status = self->m_entry(self->m_argument);
    watchdog::removeThread(id);
    return status;
}

}
