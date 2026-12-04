#ifndef PLATFORM_LOG_H_
#define PLATFORM_LOG_H_

#include <cstdint>

namespace pf
{

// A log file under the data directory, plus console output when enabled.
void logInit(const char* logFilePath);
void logShutdown();

// Console output on or off (off by default).
void logSetConsole(bool enabled);
// Setting log_async: lines are queued (128 KB) and written by a thread of its own (cores 0-2, whole lines, at most
// 1 KB a write), which wakes for each line, so the logging thread never waits for the storage device or for another
// thread's write. A full queue does not make the logger wait: the line is left out and counted, and the log gets a
// note with the count. Text whose write failed stays queued and is tried again. Call once, at start-up. logShutdown
// and fatal write what is queued first.
void logSetAsync(bool enabled);
// With perf_log: the lines a thread logs inside a LogDefer scope (the periodic perf_log lines of the render, game,
// display and audio threads) are queued for the log_async writer thread, which writes them in order, one line a
// write; every other line is written by its caller as before. Call once, at start-up, after logSetAsync.
void logStartDeferWriter();
// The calling thread's lines go to the writer while the scope lives (once logStartDeferWriter has run).
class LogDefer
{
public:
    LogDefer();
    ~LogDefer();
    LogDefer(const LogDefer&) = delete;
    LogDefer& operator=(const LogDefer&) = delete;
private:
    int m_slot = -1;
};

// Logging since the last take (any thread): lines logged, file writes with their time and the longest, waits for the
// log mutex, and for log_async the lines a full queue left out, failed writes (and the last error code, kept), the
// most text queued, and now: the text queued and for how long none of it has been written.
struct LogStats
{
    uint32_t lines;
    uint32_t writes, writeUs, writeMaxUs;
    uint32_t lockWaits, lockWaitUs, lockWaitMaxUs;
    uint32_t dropped, errors;
    int      lastError;
    uint32_t queuedMax, queued, queueAgeMs;
};
void logTakeStats(LogStats* stats);
// Kernel mutex that orders the log lines (the hang watchdog reports its owner).
int logMutexId();
// Writes text (length bytes, NUL-terminated) to the open log file without the log mutex and without the C
// library: no lock, no allocation. For the hang watchdog.
void logWriteRaw(const char* text, int length);
// Commits the log file's written data to the storage device, so a forced power-off keeps it. No lock.
void logSyncRaw();
// The session marker, set by logInit: "NFSCVITA <version> (<app version>, build <id>), session <local date time>".
// The first log line and every freeze and crash report start with it. No lock, no allocation.
const char* logSession();

void logDebug(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// The few lines every build writes (version, start-up facts, settings taken, reports written): "[note]".
void logNote(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// Development detail; the playtest build writes none of it.
#ifdef NFSC_PLAYTEST
inline void logInfo(const char*, ...) __attribute__((format(printf, 1, 2)));
inline void logInfo(const char*, ...) {}
#else
void logInfo(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
#endif
void logError(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// Logs, flushes and terminates the process.
[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

}

#endif
