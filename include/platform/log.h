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

void logDebug(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logInfo(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logError(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// Logs, flushes and terminates the process.
[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

}

#endif
