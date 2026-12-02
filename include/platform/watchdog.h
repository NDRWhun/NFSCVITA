#ifndef PLATFORM_WATCHDOG_H_
#define PLATFORM_WATCHDOG_H_

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>

// Hang watchdog: a thread of its own checks once a second that the game thread presents frames. After a stall of
// watchdog_seconds (5 by default, watchdog=0 turns it off) it logs, once per stall, the kernel state of every host
// thread, the held locks, then the guest view from the reporter, and logs again when frames come back; a stall
// still going on 30 s later gets a second report. The report takes no lock and allocates nothing: each line goes
// to a watchdog file on the internal storage (ur0:data/NFSCVITA_watchdog.txt) at once and the whole report to the
// log file at its end, unless a log file write is stuck. The watchdog file starts with a heartbeat rewritten every
// second: the beat count, the frames, the oldest file call in progress and the CPU time of each thread since the
// last beat.
namespace pf { namespace watchdog
{

extern std::atomic<uint32_t> g_frames;

// Main thread, after the config is loaded; registers the calling thread.
void start();
// Game thread: a frame was presented.
inline void progress() { g_frames.fetch_add(1, std::memory_order_relaxed); }
// Host threads the report lists (pf::Thread registers its own).
void addThread(int threadId);
void removeThread(int threadId);

// watchdog_detail: true while the watchdog screen is on the display; the display queue then leaves it there.
bool screenShown();

// Guest view of the report: runs on the watchdog thread after the host threads are logged; writes with line().
typedef void (*Reporter)();
void setReporter(Reporter reporter);

class Text;

// watchdog_crumbs (default 0): true when on. The beat area is then 8192 bytes, and every beat 1 s or more without a
// frame is written twice: first with the stall probe's lines (memory reads only: no kernel query of another thread,
// no lock), then again with the thread queries added.
bool crumbsOn();
extern bool g_crumbs;
// watchdog_crumbs: the last named step of the frame renderer (frame slot and GPU waits, texture and buffer creation)
// with the thread's display call: a plain store, read by the stall probe.
extern std::atomic<const char*> g_gxmStep;
inline void gxmStep(const char* step)
{
    if (__builtin_expect(g_crumbs, 0))
        g_gxmStep.store(step, std::memory_order_relaxed);
}
// Fills a stalled beat (watchdog thread): stalledBeat counts the beats without a frame, from 1.
typedef void (*StallProbe)(Text& text, uint32_t sinceFrameMs, uint32_t stalledBeat);
void setStallProbe(StallProbe probe);

// Text in a fixed buffer, cut at its end. Formats like printf for c, s, d, i, u, x, X and p with the flags - and 0,
// a width and the l and ll sizes, without the C library: no lock, no allocation.
class Text
{
public:
    Text(char* buffer, size_t size);
    void append(const char* format, ...) __attribute__((format(printf, 2, 3)));
    void appendList(const char* format, va_list args);
    const char* text() const { return m_text; }
    size_t length() const { return m_length; }

private:
    void put(char c);
    void number(unsigned long long value, unsigned base, bool upper, bool negative, int width, bool zeros, bool left);

    char*   m_text;
    size_t  m_size;
    size_t  m_length;
};

// One report line: written at once to the watchdog file, and to the log file with the rest of the report at its
// end. Watchdog thread only.
void line(const char* format, ...) __attribute__((format(printf, 1, 2)));

// A file system call in progress, for the hang watchdog: holds a slot of a fixed table (32 slots; none when all are
// taken) with the calling thread, what the call does and when it began.
class FileCall
{
public:
    explicit FileCall(const char* what);
    ~FileCall();

private:
    FileCall(const FileCall&) = delete;
    FileCall& operator=(const FileCall&) = delete;
    int m_slot;
};

}}

#endif
