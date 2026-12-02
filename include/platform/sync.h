#ifndef PLATFORM_SYNC_H_
#define PLATFORM_SYNC_H_

#include <cstdint>
#include <psp2/types.h>

namespace pf
{

struct LockState;

// Unlock passes a contended mutex to a waiter: the first one (FIFO), or with priorityOrder the one with the highest
// thread priority.
class Mutex
{
public:
    explicit Mutex(const char* name, bool recursive = true, bool priorityOrder = false);
    ~Mutex();

    void lock();
    void unlock();
    bool tryLock();
    SceUID handle() const { return m_id; }
    // Kernel state (owner, count, waiters); false if the kernel has none.
    bool state(LockState* state) const;

private:
    Mutex(const Mutex&) = delete;
    Mutex& operator=(const Mutex&) = delete;
    SceUID m_id;
    char   m_name[32]; // kept for error messages
};

// Lightweight mutex: locking and unlocking without contention make no system call. Unlock passes it to the first
// waiter (FIFO). The kernel keeps the object's address, so it must not move.
class LwMutex
{
public:
    explicit LwMutex(const char* name, bool recursive = false);
    ~LwMutex();

    void lock();
    void unlock();
    bool tryLock();
    // Kernel state (owner, count, waiters); false if the kernel has none.
    bool state(LockState* state);

private:
    LwMutex(const LwMutex&) = delete;
    LwMutex& operator=(const LwMutex&) = delete;
    alignas(8) int64_t m_work[4];   // SceKernelLwMutexWork
    char   m_name[32];              // kept for error messages
};

template< typename M >
class BasicLockGuard
{
public:
    explicit BasicLockGuard(M& mutex) : m_mutex(mutex) { m_mutex.lock(); }
    ~BasicLockGuard() { m_mutex.unlock(); }
private:
    BasicLockGuard(const BasicLockGuard&) = delete;
    BasicLockGuard& operator=(const BasicLockGuard&) = delete;
    M& m_mutex;
};

typedef BasicLockGuard<Mutex>   LockGuard;
typedef BasicLockGuard<LwMutex> LwLockGuard;

// Bound to one mutex; wait() must be called with that mutex held. Waits may return without a signal.
// Timeouts are cut to about 35 minutes; wait errors other than a timeout are fatal.
class CondVar
{
public:
    CondVar(const char* name, Mutex& mutex);
    ~CondVar();

    void wait();
    bool waitFor(uint32_t milliseconds); // false on timeout
    void signal();
    void broadcast();

private:
    CondVar(const CondVar&) = delete;
    CondVar& operator=(const CondVar&) = delete;
    SceUID m_id;
};

// Timeouts are cut to about 35 minutes; wait errors other than a timeout are fatal.
class Semaphore
{
public:
    Semaphore(const char* name, int initialCount, int maxCount = 0x7fffffff);
    ~Semaphore();

    void wait();
    bool waitFor(uint32_t milliseconds); // false on timeout
    bool waitForUs(uint32_t microseconds); // false on timeout; 0 only polls
    bool tryWait();
    void post(int count = 1);

private:
    Semaphore(const Semaphore&) = delete;
    Semaphore& operator=(const Semaphore&) = delete;
    SceUID m_id;
};

class Thread
{
public:
    typedef int (*Entry)(void* argument);

    // Lower is more urgent; user threads range from 64 to 191.
    enum Priority
    {
        PriorityHigh   = 64,
        PriorityNormal = 96,
        PriorityLow    = 127,
        PriorityLowest = 191
    };

    enum Cpu
    {
        CpuDefault = 0,             // inherit the process affinity
        Cpu0       = 0x00010000,
        Cpu1       = 0x00020000,
        Cpu2       = 0x00040000,
        Cpu3       = 0x00080000,    // the system core; user threads may use it only with CapUnlocker
        CpuAll     = Cpu0 | Cpu1 | Cpu2
    };

    Thread(const char* name, Entry entry, void* argument,
           int priority = PriorityNormal, uint32_t stackSize = 256 * 1024, int cpuMask = CpuDefault);
    ~Thread();

    void start();
    int join(); // exit status
    // False (logged) if the kernel refuses the value.
    bool setPriority(int priority);
    bool setCpuMask(int cpuMask);

    static int currentId();
    static bool setCurrentPriority(int priority);
    static bool setCurrentCpuMask(int cpuMask);
    // Threads whose mask is Cpu3 alone get every priority this many steps lower (at most PriorityLowest).
    static void setCore3Lower(int steps);

private:
    Thread(const Thread&) = delete;
    Thread& operator=(const Thread&) = delete;
    static int trampoline(SceSize argumentSize, void* argument);

    SceUID  m_id;
    Entry   m_entry;
    void*   m_argument;
    bool    m_started;
    uint32_t m_stackSize;
    int     m_cpuMask;
};

// Kernel objects of the classes above that exist now, and the stack bytes of the existing threads.
struct SyncCounts
{
    int         threads;
    uint32_t    stackBytes;
    int         semaphores;
    int         mutexes;
    int         lwMutexes;
    int         condVars;
};
SyncCounts syncCounts();

// State of a kernel mutex or lightweight mutex, for the hang watchdog.
struct LockState
{
    char    name[32];
    int     owner;      // kernel thread id, 0 when free
    int     count;
    int     waiters;
    bool    lightweight;
};
// By kernel object id; false if the id is no mutex or lightweight mutex.
bool lockState(SceUID id, LockState* state);
// Calls visit for every Mutex and LwMutex that exists (the first 256 of each kind) and is held now. Kernel queries
// only: no lock, no allocation.
void forEachHeldLock(void (*visit)(const LockState& state, void* context), void* context);

}

#endif
