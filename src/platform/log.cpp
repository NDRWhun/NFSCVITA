#include <platform/log.h>
#include <platform/sync.h>
#include <platform/watchdog.h>
#include <nfsc_build.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/rtc.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace pf
{

// s_logPath is read and cleared under s_logMutex, which stays until the process exits so that no logger can use a
// deleted mutex. The path is copied: callers may pass a temporary.
static char        s_logPathBuffer[256];
static const char* s_logPath = nullptr;
static SceUID      s_logMutex = -1;
static std::atomic<SceUID> s_logFile{-1};
static bool        s_console = false;
// Version, build and the local time logInit ran: the first log line and the head of every freeze and crash report.
static char        s_session[128] = "NFSCVITA " NFSC_VERSION_TEXT " (" NFSC_VERSION ", build " NFSC_BUILD_ID ")";

static const SceUInt LockTimeoutUs = 2000000;
static std::atomic<bool> s_lockTimedOut{false};

// Statistics since the last logTakeStats.
static std::atomic<uint32_t> s_statLines{0};
static std::atomic<uint32_t> s_statWrites{0}, s_statWriteUs{0}, s_statWriteMax{0};
static std::atomic<uint32_t> s_statLockWaits{0}, s_statLockWaitUs{0}, s_statLockWaitMax{0};
static std::atomic<uint32_t> s_statDropped{0}, s_statErrors{0}, s_statQueuedMax{0};
static std::atomic<int>      s_statLastError{0};

// log_async: a ring of line text (under s_queueLock). One drainer at a time (it holds s_logMutex) copies the oldest
// text out, writes it and only then removes it, so text whose write failed stays queued for the next try.
static const uint32_t QueueBytes = 128 * 1024;
static const uint32_t WriteChunk = 1024;         // longest write: a few whole lines (a line is at most 1023 bytes)
static const uint32_t WriterWakeMs = 100;        // the writer also looks at the queue this often
static char*       s_queue = nullptr;
static uint32_t    s_queueStart = 0, s_queueUsed = 0;
static uint32_t    s_queueProgressMs = 0;        // when the queue last became non-empty or lost text to a write
static uint32_t    s_dropLines = 0, s_dropBytes = 0;    // lines a full queue refused since the last drop note
static LwMutex*    s_queueLock = nullptr;
static Semaphore*  s_queueReady = nullptr;
static Thread*     s_writer = nullptr;
static bool        s_async = false;              // under s_queueLock
// logStartDeferWriter: the queue and writer exist, but only the lines of threads inside a LogDefer scope are queued,
// and the writer writes them one line a write, as the synchronous mode does. Host thread ids of the open scopes.
static std::atomic<bool> s_lineWrites{false};
static const int   DeferSlots = 8;
static std::atomic<int> s_deferIds[DeferSlots];
static std::atomic<int> s_deferOpen{0};
static uint32_t nowMs()
{
    return uint32_t(sceKernelGetProcessTimeWide() / 1000);
}

static void raiseMax(std::atomic<uint32_t>& max, uint32_t value)
{
    uint32_t current = max.load(std::memory_order_relaxed);
    while (value > current && !max.compare_exchange_weak(current, value, std::memory_order_relaxed))
    {
    }
}

// The file stays open so logging needs no new descriptor when the process has none left; writes are unbuffered, so
// nothing is lost if the process dies. Kernel I/O calls, so no C library lock is taken. A short write goes on with the
// rest; a failed write reopens the file once. False when the text could not be written (counted, last error kept).
static bool writeText(const char* text, int length)
{
    if (s_console)
        sceClibPrintf("%.*s", length, text);
    if (!s_logPath)
        return true;
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        SceUID file = s_logFile.load(std::memory_order_acquire);
        if (file < 0)
        {
            const watchdog::FileCall call("log open");
            file = sceIoOpen(s_logPath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
            s_logFile.store(file, std::memory_order_release);
        }
        if (file < 0)
        {
            s_statErrors.fetch_add(1, std::memory_order_relaxed);
            s_statLastError.store(file, std::memory_order_relaxed);
            return false;
        }
        int written = 0;
        {
            const watchdog::FileCall call("log write");
            const uint32_t start = sceKernelGetProcessTimeLow();
            while (written < length)
            {
                const int result = sceIoWrite(file, text + written, length - written);
                if (result <= 0)
                {
                    s_statErrors.fetch_add(1, std::memory_order_relaxed);
                    s_statLastError.store(result, std::memory_order_relaxed);
                    break;
                }
                written += result;
            }
            const uint32_t us = sceKernelGetProcessTimeLow() - start;
            s_statWrites.fetch_add(1, std::memory_order_relaxed);
            s_statWriteUs.fetch_add(us, std::memory_order_relaxed);
            raiseMax(s_statWriteMax, us);
        }
        if (written == length)
            return true;
        text += written;
        length -= written;
        s_logFile.store(-1, std::memory_order_release);
        const watchdog::FileCall call("log close");
        sceIoClose(file);
    }
    return false;
}

void logWriteRaw(const char* text, int length)
{
    if (s_console)
        sceClibPrintf("%s", text);
    const SceUID file = s_logFile.load(std::memory_order_acquire);
    if (file < 0)
        return;
    const watchdog::FileCall call("log write (watchdog)");
    sceIoWrite(file, text, length);
}

void logSyncRaw()
{
    const SceUID file = s_logFile.load(std::memory_order_acquire);
    if (file < 0)
        return;
    const watchdog::FileCall call("log sync");
    sceIoSyncByFd(file, 0);
}

// Takes the log mutex (2 s at most; after one timeout lines are written without it). True when taken.
static bool lockLog()
{
    SceUInt timeout = LockTimeoutUs;
    const bool lockable = s_logMutex >= 0 && !s_lockTimedOut.load(std::memory_order_relaxed);
    const uint32_t start = sceKernelGetProcessTimeLow();
    const bool locked = lockable && sceKernelLockMutex(s_logMutex, 1, &timeout) >= 0;
    if (lockable)
    {
        const uint32_t us = sceKernelGetProcessTimeLow() - start;
        if (us >= 100)
        {
            s_statLockWaits.fetch_add(1, std::memory_order_relaxed);
            s_statLockWaitUs.fetch_add(us, std::memory_order_relaxed);
            raiseMax(s_statLockWaitMax, us);
        }
    }
    if (lockable && !locked && !s_lockTimedOut.exchange(true))
    {
        SceKernelMutexInfo info;
        info.size = sizeof(info);
        const int owner = sceKernelGetMutexInfo(s_logMutex, &info) >= 0 ? info.currentOwnerId : 0;
        char note[128];
        const int noteLength = snprintf(note, sizeof(note), "[error] log: lock held by host thread 0x%x for 2 s, "
                                        "lines are written without it from now on\n", unsigned(owner));
        writeText(note, std::min(noteLength, int(sizeof(note)) - 1));
    }
    return locked;
}

// Drainer only (log mutex held): writes the queued text in order, in batches of at most size bytes, at most
// maxBatches of them (0: until the queue is empty), with a note where a full queue refused lines. False when a write
// failed (the text stays queued).
static bool drainQueue(char* batch, uint32_t size, uint32_t maxBatches)
{
    for (uint32_t done = 0; maxBatches == 0 || done < maxBatches; ++done)
    {
        uint32_t n = 0, dropLines = 0, dropBytes = 0;
        {
            LwLockGuard guard(*s_queueLock);
            n = std::min(s_queueUsed, size);
            const uint32_t first = std::min(n, QueueBytes - s_queueStart);
            memcpy(batch, s_queue + s_queueStart, first);
            memcpy(batch + first, s_queue, n - first);
            if (!n)
            {
                dropLines = s_dropLines;
                dropBytes = s_dropBytes;
                s_dropLines = s_dropBytes = 0;
            }
        }
        // Whole lines, at most WriteChunk bytes per write; the deferred lines' writer alone: one line per write.
        if (s_lineWrites)
        {
            for (uint32_t i = 0; i < n; ++i)
            {
                if (batch[i] == '\n')
                {
                    n = i + 1;
                    break;
                }
            }
        }
        else if (n == WriteChunk)
        {
            uint32_t cut = 0;
            for (uint32_t i = 0; i < WriteChunk; ++i)
            {
                if (batch[i] == '\n')
                    cut = i + 1;
            }
            if (cut)
                n = cut;
        }
        if (!n)
        {
            if (dropLines)
            {
                // After the text queued before the queue ran full: the lines refused while it was.
                char note[160];
                const int length = snprintf(note, sizeof(note), "[error] log: %u lines (%u bytes) not written here, "
                                            "the log queue was full\n", dropLines, dropBytes);
                writeText(note, std::min(length, int(sizeof(note)) - 1));
            }
            return true;
        }
        if (!writeText(batch, int(n)))
            return false;
        LwLockGuard guard(*s_queueLock);
        s_queueStart = (s_queueStart + n) % QueueBytes;
        s_queueUsed -= n;
        s_queueProgressMs = nowMs();
    }
    return true;
}

static uint32_t queuedBytes()
{
    LwLockGuard guard(*s_queueLock);
    return s_queueUsed;
}

// Wakes for each line queued, and every WriterWakeMs: a failed write is tried again then.
static int writerEntry(void*)
{
    static char batch[WriteChunk];
    while (true)
    {
        s_queueReady->waitFor(WriterWakeMs);
        while (s_queueReady->tryWait())
        {
        }
        // The log mutex for one write at a time: a logger that finds the queue off is never held up by a long drain.
        while (true)
        {
            const bool locked = lockLog();
            const bool more = drainQueue(batch, sizeof(batch), 1) && queuedBytes() > 0;
            if (locked)
                sceKernelUnlockMutex(s_logMutex, 1);
            if (!more)
                break;
        }
    }
    return 0;
}

// log_async: queues the line and wakes the writer; false when the queue is off (the caller writes the line). A full
// queue never makes the caller wait: the line is counted and the writer notes the count in the log. The caller never
// writes to the file itself.
static bool enqueue(const char* text, int length, bool deferred)
{
    if (!s_queueLock)
        return false;
    {
        LwLockGuard guard(*s_queueLock);
        if (!s_async && !deferred)
            return false;
        if (s_queueUsed + uint32_t(length) <= QueueBytes)
        {
            if (!s_queueUsed)
                s_queueProgressMs = nowMs();
            const uint32_t end = (s_queueStart + s_queueUsed) % QueueBytes;
            const uint32_t first = std::min(uint32_t(length), QueueBytes - end);
            memcpy(s_queue + end, text, first);
            memcpy(s_queue, text + first, uint32_t(length) - first);
            s_queueUsed += uint32_t(length);
            raiseMax(s_statQueuedMax, s_queueUsed);
        }
        else
        {
            ++s_dropLines;
            s_dropBytes += uint32_t(length);
            s_statDropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    s_queueReady->post();
    return true;
}

// Whether the calling thread is inside a LogDefer scope (once logStartDeferWriter has run).
static std::atomic<bool> s_deferOn{false};
static bool deferredHere()
{
    if (!s_deferOpen.load(std::memory_order_acquire) || !s_deferOn.load(std::memory_order_acquire))
        return false;
    const int self = sceKernelGetThreadId();
    for (int i = 0; i < DeferSlots; ++i)
    {
        if (s_deferIds[i].load(std::memory_order_relaxed) == self)
            return true;
    }
    return false;
}

LogDefer::LogDefer()
{
    if (!s_deferOn.load(std::memory_order_acquire))
        return;
    const int self = sceKernelGetThreadId();
    for (int i = 0; i < DeferSlots; ++i)
    {
        int expected = 0;
        if (s_deferIds[i].compare_exchange_strong(expected, self, std::memory_order_acq_rel))
        {
            m_slot = i;
            s_deferOpen.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
    }
}

LogDefer::~LogDefer()
{
    if (m_slot < 0)
        return;
    s_deferIds[m_slot].store(0, std::memory_order_release);
    s_deferOpen.fetch_sub(1, std::memory_order_acq_rel);
}

static void writeLine(const char* level, const char* fmt, va_list args)
{
    char buffer[1024];
    int prefix = snprintf(buffer, sizeof(buffer), "[%s] ", level);
    int len = vsnprintf(buffer + prefix, sizeof(buffer) - prefix - 1, fmt, args);
    if (len < 0)
        return;
    len += prefix;
    if (len > int(sizeof(buffer)) - 2)
        len = int(sizeof(buffer)) - 2;
    buffer[len++] = '\n';
    buffer[len] = 0;
    s_statLines.fetch_add(1, std::memory_order_relaxed);

    if (enqueue(buffer, len, deferredHere()))
        return;
    // A writer stuck with the lock does not stop the others: after the timeout the line is written without it.
    const bool locked = lockLog();
    writeText(buffer, len);
    if (locked)
        sceKernelUnlockMutex(s_logMutex, 1);
}

void logInit(const char* logFilePath)
{
    SceDateTime now;
    if (sceRtcGetCurrentClockLocalTime(&now) >= 0)
        snprintf(s_session, sizeof(s_session), "NFSCVITA %s (%s, build %s), session %04u-%02u-%02u %02u:%02u:%02u",
                 NFSC_VERSION_TEXT, NFSC_VERSION, NFSC_BUILD_ID, unsigned(now.year), unsigned(now.month),
                 unsigned(now.day), unsigned(now.hour), unsigned(now.minute), unsigned(now.second));
    s_logMutex = sceKernelCreateMutex("log",0, 0, nullptr);
    if (logFilePath)
    {
        snprintf(s_logPathBuffer, sizeof(s_logPathBuffer), "%s", logFilePath);
        s_logPath = s_logPathBuffer;
    }
    // Each start begins a new log: the old one is removed first, as SCE_O_TRUNC beside SCE_O_APPEND leaves the file
    // as it was and every run would be added to it.
    if (s_logPath)
    {
        sceIoRemove(s_logPath);
        s_logFile.store(sceIoOpen(s_logPath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666));
    }
}

void logSetConsole(bool enabled)
{
    s_console = enabled;
}

static void startWriter()
{
    s_queue = new char[QueueBytes];
    s_queueReady = new Semaphore("log_queued", 0);
    s_queueLock = new LwMutex("log_queue");
    // Cores 0-2, where the synchronous mode's writes ran: file writes from core 3 stopped for good in free roam
    // (writer on core 3 at priority 96, then 64). It sleeps in its waits and file writes and needs little CPU.
    s_writer = new Thread("log_writer", &writerEntry, nullptr, Thread::PriorityNormal, 16 * 1024, Thread::CpuAll);
    s_writer->start();
}

void logStartDeferWriter()
{
    // With log_async every line is queued already.
    if (s_queueLock)
        return;
    s_lineWrites = true;
    startWriter();
    s_deferOn.store(true, std::memory_order_release);
}

void logSetAsync(bool enabled)
{
    if (!enabled || s_async)
        return;
    if (!s_queueLock)
        startWriter();
    {
        LwLockGuard guard(*s_queueLock);
        s_async = true;
        s_lineWrites = false;
    }
    logInfo("log: lines written by a thread of their own on cores 0-2, at most %u bytes a write (log_async=1)",
            WriteChunk);
}

void logTakeStats(LogStats* stats)
{
    stats->lines = s_statLines.exchange(0, std::memory_order_relaxed);
    stats->writes = s_statWrites.exchange(0, std::memory_order_relaxed);
    stats->writeUs = s_statWriteUs.exchange(0, std::memory_order_relaxed);
    stats->writeMaxUs = s_statWriteMax.exchange(0, std::memory_order_relaxed);
    stats->lockWaits = s_statLockWaits.exchange(0, std::memory_order_relaxed);
    stats->lockWaitUs = s_statLockWaitUs.exchange(0, std::memory_order_relaxed);
    stats->lockWaitMaxUs = s_statLockWaitMax.exchange(0, std::memory_order_relaxed);
    stats->dropped = s_statDropped.exchange(0, std::memory_order_relaxed);
    stats->errors = s_statErrors.exchange(0, std::memory_order_relaxed);
    stats->lastError = s_statLastError.load(std::memory_order_relaxed);
    stats->queuedMax = s_statQueuedMax.exchange(0, std::memory_order_relaxed);
    stats->queued = 0;
    stats->queueAgeMs = 0;
    if (s_queueLock)
    {
        LwLockGuard guard(*s_queueLock);
        stats->queued = s_queueUsed;
        stats->queueAgeMs = s_queueUsed ? nowMs() - s_queueProgressMs : 0;
    }
}

int logMutexId()
{
    return s_logMutex;
}

const char* logSession()
{
    return s_session;
}

void logShutdown()
{
    // Lines queued from now on are written by their callers; those queued before go first.
    s_deferOn.store(false, std::memory_order_release);
    if (s_queueLock)
    {
        LwLockGuard guard(*s_queueLock);
        s_async = false;
    }
    bool locked = false;
    if (s_logMutex >= 0)
    {
        // Without the queue as before; with it, a writer stuck in a write does not keep the queued lines back.
        SceUInt timeout = LockTimeoutUs;
        locked = sceKernelLockMutex(s_logMutex, 1, s_queueLock ? &timeout : nullptr) >= 0;
    }
    if (s_queueLock)
    {
        static char batch[4096];
        drainQueue(batch, sizeof(batch), 0);
    }
    s_logPath = nullptr;
    const SceUID file = s_logFile.exchange(-1);
    if (file >= 0)
        sceIoClose(file);
    if (locked)
        sceKernelUnlockMutex(s_logMutex, 1);
}

void logDebug(const char* fmt, ...)
{
#ifdef NFSC_LOG_DEBUG
    va_list args;
    va_start(args, fmt);
    writeLine("debug", fmt, args);
    va_end(args);
#else
    (void)fmt;
#endif
}

void logNote(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    writeLine("note", fmt, args);
    va_end(args);
}

#ifndef NFSC_PLAYTEST
void logInfo(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    writeLine("info", fmt, args);
    va_end(args);
}
#endif

void logError(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    writeLine("error", fmt, args);
    va_end(args);
}

void fatal(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    writeLine("fatal", fmt, args);
    va_end(args);
    logShutdown();
    sceKernelExitProcess(1);
    for (;;) {}
}

}
