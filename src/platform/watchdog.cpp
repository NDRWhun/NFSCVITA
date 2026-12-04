#include <platform/watchdog.h>
#include <platform/config.h>
#include <platform/hostheap.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <nfsc_build.h>
#include <psp2/display.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <algorithm>
#include <cstring>

// SceLibKernel exports this without a declaration in the SDK headers.
extern "C" int sceKernelGetCondInfo(SceUID condId, SceKernelCondInfo* info);

namespace pf { namespace watchdog {

std::atomic<uint32_t> g_frames{0};
bool g_crumbs = false;
std::atomic<const char*> g_gxmStep{"none"};

namespace
{

const int MaxThreads = 64;
std::atomic<int> s_threads[MaxThreads];
std::atomic<Reporter> s_reporter{nullptr};
std::atomic<StallProbe> s_stallProbe{nullptr};
// Beats in a row without a frame (watchdog thread).
uint32_t s_stalledBeats = 0;
// A stall this long gets a report.
const uint32_t LimitMs = 5000;
// CPU time is sampled twice this far apart to show which threads run.
const uint32_t SampleMs = 500;
// A stall still going on this long after the first report gets a second one.
const uint32_t SecondReportMs = 30000;

// The watchdog file, on the internal storage so that it does not depend on the memory card: its first BeatBytes
// hold the heartbeat lines, rewritten every second; reports follow.
const char* const WatchPath = "ur0:data/NFSCVITA_watchdog.txt";
// Each report is also added to this file beside the log at its end, where players find it, by the writer thread
// (flushReport; not while a log write is stuck: the memory card is then what hangs).
const char* const FreezePath = "ux0:data/NFSCVITA/freeze.txt";
// 8192 with watchdog_detail, for the thread states in every beat.
const uint32_t MaxBeatBytes = 8192;
uint32_t s_beatBytes = 4096;
// The heartbeat lists the thread states once frames have stalled this long.
const uint32_t StallStatesMs = 1000;
// CPU time of the registered threads at the last heartbeat, by slot of s_threads; written by the watchdog thread.
int s_beatIds[MaxThreads];
uint64_t s_beatClocks[MaxThreads];
uint32_t s_beatMs[MaxThreads];
uint64_t s_beatUs = 0;
// For the screen thread: what the watchdog thread does now and since when, and when its last heartbeat ended.
std::atomic<const char*> s_watchStep{"starting"};
std::atomic<uint32_t> s_watchStepMs{0};
std::atomic<uint32_t> s_beatDoneMs{0};
// The watchdog screen: no heartbeat for this long puts the thread states on the display, once a second.
const uint32_t ScreenAfterMs = 3000;
// watchdog_detail: the screen buffer is taken at start, the screen is shown before the thread queries and kept on
// the display (the game's frames are not shown) while the heartbeat is missing, and every heartbeat lists every
// thread's state and the file calls finished since the previous beat.
#ifdef NFSC_PLAYTEST
constexpr bool s_detail = false;
#else
bool s_detail = false;
#endif
std::atomic<bool> s_screenUp{false};
// File calls finished (FileCall), and when the last write and the last read ended.
std::atomic<uint32_t> s_callsDone{0};
std::atomic<uint32_t> s_writesDone{0};
std::atomic<uint32_t> s_readsDone{0};
std::atomic<uint32_t> s_lastWriteEndMs{0};
std::atomic<uint32_t> s_lastReadEndMs{0};

void watchStep(const char* step)
{
    s_watchStepMs.store(ticksMs(), std::memory_order_relaxed);
    s_watchStep.store(step, std::memory_order_release);
}

// The core of a one-core affinity mask, -1 for several or none.
int affinityCore(int mask)
{
    int core = -1;
    for (int i = 0; i < 4; ++i)
    {
        if (mask & (Thread::Cpu0 << i))
        {
            if (core >= 0)
                return -1;
            core = i;
        }
    }
    return core;
}

const char* statusName(SceUInt32 status);
void describeObject(SceUID id, Text& out);
SceUID s_watchFile = -1;
SceOff s_watchOffset = 0;

// The report being written, copied to the log file at its end.
char s_report[64 * 1024];
size_t s_reportLength = 0;

// A log file write in progress this long is taken as stuck: the report then stays in the watchdog file only.
const uint32_t StuckWriteMs = 1000;

struct FileCallSlot
{
    std::atomic<int>            thread;
    std::atomic<const char*>    what;
    std::atomic<uint32_t>       startMs;
};
const int FileCallSlots = 32;
FileCallSlot s_fileCalls[FileCallSlots];

// The oldest file call in progress, or false.
bool oldestFileCall(int* thread, const char** what, uint32_t* ageMs, int* count)
{
    const uint32_t now = ticksMs();
    bool found = false;
    *count = 0;
    for (FileCallSlot& slot : s_fileCalls)
    {
        const int id = slot.thread.load(std::memory_order_acquire);
        const char* name = slot.what.load(std::memory_order_acquire);
        if (id == 0 || !name)
            continue;
        ++*count;
        const uint32_t age = now - slot.startMs.load(std::memory_order_relaxed);
        if (!found || age > *ageMs)
        {
            *thread = id;
            *what = name;
            *ageMs = age;
            found = true;
        }
    }
    return found;
}

// True while a log file write has run StuckWriteMs or longer.
bool logWriteStuck()
{
    const uint32_t now = ticksMs();
    for (FileCallSlot& slot : s_fileCalls)
    {
        const char* name = slot.what.load(std::memory_order_acquire);
        if (slot.thread.load(std::memory_order_acquire) != 0 && name && name[0] == 'l' && name[1] == 'o'
            && name[2] == 'g' && now - slot.startMs.load(std::memory_order_relaxed) >= StuckWriteMs)
            return true;
    }
    return false;
}

// CPU time each registered thread used since the last heartbeat: the sums of the cores they last ran on, then the
// threads that used 1 ms or more (kernel name, core, ms).
void appendThreadCpu(Text& text)
{
    const uint64_t now = ticksUs();
    const uint32_t spanMs = s_beatUs ? uint32_t((now - s_beatUs) / 1000) : 0;
    s_beatUs = now;
    // Cores 0-3, then threads allowed on several cores.
    uint32_t coreMs[5] = {};
    static char s_names[MaxThreads][32];
    static int s_cores[MaxThreads];
    for (int i = 0; i < MaxThreads; ++i)
    {
        s_beatMs[i] = 0;
        const int id = s_threads[i].load(std::memory_order_acquire);
        SceKernelThreadInfo info;
        info.size = sizeof(info);
        if (id <= 0 || sceKernelGetThreadInfo(id, &info) < 0)
        {
            s_beatIds[i] = 0;
            continue;
        }
        const bool known = s_beatIds[i] == id;
        const uint64_t before = s_beatClocks[i];
        s_beatIds[i] = id;
        s_beatClocks[i] = info.runClocks;
        if (!known)
            continue;
        s_beatMs[i] = uint32_t((info.runClocks - before) / 1000);
        s_cores[i] = affinityCore(info.currentCpuAffinityMask);
        memcpy(s_names[i], info.name, sizeof(s_names[i]));
        s_names[i][sizeof(s_names[i]) - 1] = 0;
        coreMs[s_cores[i] < 0 ? 4 : s_cores[i]] += s_beatMs[i];
    }
    text.append("\ncpu ms of our threads in %u ms by core: %u %u %u %u, on several cores %u; by thread (name@core ms, "
                "* several):", unsigned(spanMs), unsigned(coreMs[0]), unsigned(coreMs[1]), unsigned(coreMs[2]),
                unsigned(coreMs[3]), unsigned(coreMs[4]));
    for (int i = 0; i < MaxThreads; ++i)
    {
        if (s_beatMs[i] != 0)
            text.append(" %s@%c %u", s_names[i], s_cores[i] < 0 ? '*' : char('0' + s_cores[i]),
                        unsigned(s_beatMs[i]));
    }
}

// While frames are stalled (or every beat with watchdog_detail): every registered thread's kernel state and the
// object it waits on; with watchdog_detail also its priority.
void appendThreadStates(Text& text, uint32_t sinceFrameMs)
{
    text.append("\nno frame for %u ms, thread states:", unsigned(sinceFrameMs));
    for (int i = 0; i < MaxThreads; ++i)
    {
        const int id = s_threads[i].load(std::memory_order_acquire);
        SceKernelThreadInfo info;
        info.size = sizeof(info);
        if (id <= 0 || sceKernelGetThreadInfo(id, &info) < 0)
            continue;
        info.name[sizeof(info.name) - 1] = 0;
        text.append(" %s 0x%x %s", info.name, unsigned(id), statusName(info.status));
        if (s_detail)
            text.append(" p%d", info.currentPriority);
        if ((info.status & SCE_THREAD_WAITING) && info.waitId > 0)
        {
            text.append(" (type 0x%x on 0x%x: ", unsigned(info.waitType), unsigned(info.waitId));
            describeObject(info.waitId, text);
            text.append(")");
        }
        else if (info.status & SCE_THREAD_WAITING)
        {
            text.append(" (type 0x%x)", unsigned(info.waitType));
        }
        text.append(";");
    }
}

// The heartbeat lines at the start of the watchdog file: proof the watchdog runs, the frame count, the oldest file
// call in progress and the CPU time of our threads since the last beat.
void heartbeat(uint32_t beat, uint32_t frames, uint32_t sinceFrameMs)
{
    if (s_watchFile < 0)
        return;
    static char s_beat[MaxBeatBytes];
    const uint32_t beatBytes = s_beatBytes;
    Text text(s_beat, beatBytes);
    text.append("watchdog beat %u at %u ms: %u frames, %u ms since the last;", unsigned(beat), unsigned(ticksMs()),
                unsigned(frames), unsigned(sinceFrameMs));
    int thread = 0, count = 0;
    const char* what = nullptr;
    uint32_t age = 0;
    if (oldestFileCall(&thread, &what, &age, &count))
        text.append(" %d file call(s) in progress, oldest %s on host thread 0x%x for %u ms", count, what,
                    unsigned(thread), unsigned(age));
    else
        text.append(" no file call in progress");
    if (const uint32_t failed = hostheap::failures())
        text.append("; %u failed host heap allocation(s)", unsigned(failed));
    if (s_detail)
    {
        static uint32_t s_lastCalls = 0, s_lastWrites = 0, s_lastReads = 0;
        const uint32_t calls = s_callsDone.load(std::memory_order_relaxed);
        const uint32_t writes = s_writesDone.load(std::memory_order_relaxed);
        const uint32_t reads = s_readsDone.load(std::memory_order_relaxed);
        const uint32_t now = ticksMs();
        const uint32_t lastWrite = s_lastWriteEndMs.load(std::memory_order_relaxed);
        const uint32_t lastRead = s_lastReadEndMs.load(std::memory_order_relaxed);
        text.append("; file calls ended since the last beat %u (writes %u, reads %u); last write ended %u ms ago, "
                    "last read %u ms ago", unsigned(calls - s_lastCalls), unsigned(writes - s_lastWrites),
                    unsigned(reads - s_lastReads), unsigned(lastWrite ? now - lastWrite : 0),
                    unsigned(lastRead ? now - lastRead : 0));
        s_lastCalls = calls;
        s_lastWrites = writes;
        s_lastReads = reads;
    }
    // watchdog_crumbs: the probe's memory-only lines go out first, so a thread query that never returns still
    // leaves them in the file.
    s_stalledBeats = sinceFrameMs >= StallStatesMs && frames ? s_stalledBeats + 1 : 0;
    StallProbe probe = s_stallProbe.load(std::memory_order_acquire);
    if (probe && s_stalledBeats)
    {
        watchStep("heartbeat stall probe");
        text.append("\nstall probe, beat %u without a frame:", unsigned(s_stalledBeats));
        probe(text, sinceFrameMs, s_stalledBeats);
        size_t length = text.length();
        while (length < beatBytes - 1)
            s_beat[length++] = ' ';
        s_beat[beatBytes - 1] = '\n';
        watchStep("heartbeat probe write to ur0");
        sceIoPwrite(s_watchFile, s_beat, beatBytes, 0);
        s_beat[text.length()] = 0;
    }
    watchStep("heartbeat thread queries");
    appendThreadCpu(text);
    if (sinceFrameMs >= StallStatesMs || s_detail)
        appendThreadStates(text, sinceFrameMs);
    size_t length = text.length();
    while (length < beatBytes - 1)
        s_beat[length++] = ' ';
    s_beat[beatBytes - 1] = '\n';
    watchStep("heartbeat write to ur0");
    sceIoPwrite(s_watchFile, s_beat, beatBytes, 0);
    s_beatDoneMs.store(ticksMs(), std::memory_order_release);
    watchStep("after the heartbeat");
}

// The memory card writes of the text gathered in s_report (the log, and for a report the freeze file) are made by a
// thread of their own, so that a card that hangs (a stuck open, read or write on ux0) never holds up the watchdog
// thread: it hands the text over only while the writer is idle, and never waits for it.
enum WriterState { WriterIdle, WriterBusy };
std::atomic<int> s_writerState{WriterIdle};
Semaphore* s_writerWake = nullptr;
char s_handoff[sizeof(s_report)];
size_t s_handoffLength = 0;
bool s_handoffFreeze = false;

int writerRun(void*)
{
    for (;;)
    {
        s_writerWake->wait();
        logWriteRaw(s_handoff, int(s_handoffLength));
        if (s_handoffFreeze)
        {
            bool written = false;
            {
                const FileCall call("freeze report");
                const SceUID file = sceIoOpen(FreezePath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
                if (file >= 0)
                {
                    written = sceIoWrite(file, s_handoff, SceSize(s_handoffLength)) == int(s_handoffLength);
                    sceIoClose(file);
                }
            }
            static const char Note[] = "[note] freeze report written to ux0:data/NFSCVITA/freeze.txt\n";
            if (written)
                logWriteRaw(Note, int(sizeof(Note)) - 1);
        }
        logSyncRaw();
        s_writerState.store(WriterIdle, std::memory_order_release);
    }
    return 0;
}

// Hands the text gathered so far to the writer thread for the log file and, for a report (freeze), the freeze file;
// it stays in the watchdog file only while a log write is stuck or the writer is still busy with earlier text.
void flushReport(bool freeze)
{
    if (!s_reportLength)
        return;
    int idle = WriterIdle;
    if (logWriteStuck())
        line("watchdog: a log file write is stuck, the report is in %s only", WatchPath);
    else if (!s_writerWake || !s_writerState.compare_exchange_strong(idle, WriterBusy, std::memory_order_acq_rel))
        line("watchdog: the memory card writes of the previous report are not done, this one is in %s only", WatchPath);
    else
    {
        // With its terminating NUL (logWriteRaw).
        memcpy(s_handoff, s_report, s_reportLength + 1);
        s_handoffLength = s_reportLength;
        s_handoffFreeze = freeze;
        s_writerWake->post();
    }
    s_reportLength = 0;
    s_report[0] = 0;
}

const char* statusName(SceUInt32 status)
{
    if (status & SCE_THREAD_RUNNING)    return "running";
    if (status & SCE_THREAD_READY)      return "ready";
    if (status & SCE_THREAD_STANDBY)    return "standby";
    if (status & SCE_THREAD_WAITING)    return "waiting";
    if (status & SCE_THREAD_SUSPENDED)  return "suspended";
    if (status & SCE_THREAD_DORMANT)    return "dormant";
    if (status & SCE_THREAD_STAGNANT)   return "stagnant";
    if (status & SCE_THREAD_DELETED)    return "deleted";
    if (status & SCE_THREAD_DEAD)       return "dead";
    return "unknown";
}

// Kind, name and state of the kernel object a thread waits on.
void describeObject(SceUID id, Text& out)
{
    LockState lock;
    if (lockState(id, &lock))
    {
        out.append("%s '%s' owner 0x%x count %d waiters %d", lock.lightweight ? "lw mutex" : "mutex", lock.name,
                   unsigned(lock.owner), lock.count, lock.waiters);
        return;
    }
    SceKernelSemaInfo sema;
    sema.size = sizeof(sema);
    if (sceKernelGetSemaInfo(id, &sema) >= 0)
    {
        sema.name[sizeof(sema.name) - 1] = 0;
        out.append("semaphore '%s' count %d of %d waiters %d", sema.name, sema.currentCount, sema.maxCount,
                   sema.numWaitThreads);
        return;
    }
    SceKernelCondInfo cond;
    cond.size = sizeof(cond);
    if (sceKernelGetCondInfo(id, &cond) >= 0)
    {
        cond.name[sizeof(cond.name) - 1] = 0;
        out.append("condition '%s' of mutex 0x%x waiters %d", cond.name, unsigned(cond.mutexId), cond.numWaitThreads);
        return;
    }
    out.append("no mutex, semaphore or condition");
}

bool runClocks(int threadId, uint64_t* clocks)
{
    SceKernelThreadInfo info;
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(threadId, &info) < 0)
        return false;
    *clocks = info.runClocks;
    return true;
}

// before: CPU time of an earlier sample, or null.
void describe(int threadId, Text& out, const uint64_t* before)
{
    SceKernelThreadInfo info;
    info.size = sizeof(info);
    const int result = sceKernelGetThreadInfo(threadId, &info);
    if (result < 0)
    {
        out.append("0x%x: no thread info (0x%08x)", unsigned(threadId), unsigned(result));
        return;
    }
    info.name[sizeof(info.name) - 1] = 0;
    out.append("0x%x '%s' %s, priority %d, core %d (mask 0x%x), cpu %llu ms", unsigned(threadId), info.name,
               statusName(info.status), info.currentPriority, info.currentCpuId, unsigned(info.currentCpuAffinityMask),
               static_cast<unsigned long long>(info.runClocks / 1000));
    if (before)
        out.append(" (+%llu ms in %u ms)", static_cast<unsigned long long>((info.runClocks - *before) / 1000),
                   unsigned(SampleMs));
    if (info.status & SCE_THREAD_WAITING)
    {
        out.append(", waits (type 0x%x) on 0x%x: ", unsigned(info.waitType), unsigned(info.waitId));
        if (info.waitId > 0)
            describeObject(info.waitId, out);
        else
            out.append("no object");
    }
}

// ---- Screen report: the thread states on the display while the heartbeat write is stuck ----

const int ScreenWidth = 960;
const int ScreenHeight = 544;
const uint32_t ScreenBytes = 2 * 1024 * 1024;
const int GlyphScale = 2;
const int CellWidth = 4 * GlyphScale;
const int CellHeight = 6 * GlyphScale;
const int ScreenColumns = ScreenWidth / CellWidth;
const int ScreenRows = ScreenHeight / CellHeight;
const uint32_t ScreenBackground = 0xff602000;   // A8B8G8R8
const uint32_t ScreenInk = 0xffffffff;

// 3x5 glyphs of the characters 32-95, five rows of three bits from the top, the leftmost pixel highest.
#define G(a, b, c, d, e) uint16_t(((a) << 12) | ((b) << 9) | ((c) << 6) | ((d) << 3) | (e))
const uint16_t s_glyphs[64] =
{
    G(0, 0, 0, 0, 0), G(2, 2, 2, 0, 2), G(5, 5, 0, 0, 0), G(5, 7, 5, 7, 5),     //   ! " #
    G(3, 6, 2, 3, 6), G(5, 1, 2, 4, 5), G(2, 5, 2, 5, 3), G(2, 2, 0, 0, 0),     // $ % & '
    G(1, 2, 2, 2, 1), G(4, 2, 2, 2, 4), G(0, 5, 2, 5, 0), G(0, 2, 7, 2, 0),     // ( ) * +
    G(0, 0, 0, 2, 4), G(0, 0, 7, 0, 0), G(0, 0, 0, 0, 2), G(1, 1, 2, 4, 4),     // , - . /
    G(7, 5, 5, 5, 7), G(2, 6, 2, 2, 7), G(7, 1, 7, 4, 7), G(7, 1, 7, 1, 7),     // 0 1 2 3
    G(5, 5, 7, 1, 1), G(7, 4, 7, 1, 7), G(7, 4, 7, 5, 7), G(7, 1, 1, 1, 1),     // 4 5 6 7
    G(7, 5, 7, 5, 7), G(7, 5, 7, 1, 7), G(0, 2, 0, 2, 0), G(0, 2, 0, 2, 4),     // 8 9 : ;
    G(1, 2, 4, 2, 1), G(0, 7, 0, 7, 0), G(4, 2, 1, 2, 4), G(7, 1, 2, 0, 2),     // < = > ?
    G(7, 5, 7, 4, 7), G(2, 5, 7, 5, 5), G(6, 5, 6, 5, 6), G(3, 4, 4, 4, 3),     // @ A B C
    G(6, 5, 5, 5, 6), G(7, 4, 6, 4, 7), G(7, 4, 6, 4, 4), G(3, 4, 5, 5, 3),     // D E F G
    G(5, 5, 7, 5, 5), G(7, 2, 2, 2, 7), G(1, 1, 1, 5, 2), G(5, 5, 6, 5, 5),     // H I J K
    G(4, 4, 4, 4, 7), G(5, 7, 7, 5, 5), G(6, 5, 5, 5, 5), G(2, 5, 5, 5, 2),     // L M N O
    G(6, 5, 6, 4, 4), G(2, 5, 5, 6, 3), G(6, 5, 6, 5, 5), G(3, 4, 2, 1, 6),     // P Q R S
    G(7, 2, 2, 2, 2), G(5, 5, 5, 5, 7), G(5, 5, 5, 5, 2), G(5, 5, 7, 7, 5),     // T U V W
    G(5, 5, 2, 5, 5), G(5, 5, 2, 2, 2), G(7, 1, 2, 4, 7), G(3, 2, 2, 2, 3),     // X Y Z [
    G(4, 4, 2, 1, 1), G(6, 2, 2, 2, 6), G(2, 5, 0, 0, 0), G(0, 0, 0, 0, 7),     // \ ] ^ _
};
#undef G

uint32_t* s_screen = nullptr;
// CPU time per slot of s_threads at the last paint.
int s_screenIds[MaxThreads];
uint64_t s_screenClocks[MaxThreads];

// The display buffer, allocated at the first paint and kept; false when no memory is left for it.
bool screenBuffer()
{
    if (s_screen)
        return true;
    for (const SceKernelMemBlockType type : { SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                              SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW })
    {
        const SceUID block = sceKernelAllocMemBlock("watchdog_screen", type, ScreenBytes, nullptr);
        void* base = nullptr;
        if (block >= 0 && sceKernelGetMemBlockBase(block, &base) >= 0)
        {
            s_screen = static_cast<uint32_t*>(base);
            return true;
        }
        if (block >= 0)
            sceKernelFreeMemBlock(block);
    }
    return false;
}

void drawText(int row, const char* text)
{
    if (row >= ScreenRows)
        return;
    for (int column = 0; column < ScreenColumns && text[column]; ++column)
    {
        int c = static_cast<unsigned char>(text[column]);
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
        const uint16_t glyph = c >= 32 && c < 96 ? s_glyphs[c - 32] : s_glyphs['?' - 32];
        uint32_t* const cell = s_screen + row * CellHeight * ScreenWidth + column * CellWidth;
        for (int y = 0; y < 5 * GlyphScale; ++y)
        {
            const int bits = (glyph >> (3 * (4 - y / GlyphScale))) & 7;
            for (int x = 0; x < 3 * GlyphScale; ++x)
            {
                if (bits & (4 >> (x / GlyphScale)))
                    cell[y * ScreenWidth + x] = ScreenInk;
            }
        }
    }
}

void showScreen()
{
    SceDisplayFrameBuf frame;
    memset(&frame, 0, sizeof(frame));
    frame.size = sizeof(frame);
    frame.base = s_screen;
    frame.pitch = ScreenWidth;
    frame.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    frame.width = ScreenWidth;
    frame.height = ScreenHeight;
    sceDisplaySetFrameBuf(&frame, SCE_DISPLAY_SETBUF_NEXTFRAME);
}

// The stall, what the watchdog thread is doing, the file calls in progress and every registered thread with its CPU
// time since the last paint. With watchdog_detail the screen is shown before the thread queries too, so a query
// that never returns still leaves the first lines on the display.
void paintScreen(uint32_t sinceBeatMs, uint32_t paint)
{
    if (!screenBuffer())
        return;
    for (int i = 0; i < ScreenWidth * ScreenHeight; ++i)
        s_screen[i] = ScreenBackground;
    static char s_text[256];
    int row = 0;
    const uint32_t now = ticksMs();
    {
        Text text(s_text, sizeof(s_text));
        text.append("NFSCVITA %s (%s, build %s) watchdog screen, paint %u at %u ms: no heartbeat for %u ms; %u frames",
                    NFSC_VERSION_TEXT, NFSC_VERSION, NFSC_BUILD_ID, unsigned(paint), unsigned(now),
                    unsigned(sinceBeatMs), unsigned(g_frames.load(std::memory_order_relaxed)));
        drawText(row++, text.text());
    }
    {
        Text text(s_text, sizeof(s_text));
        text.append("watchdog thread: %s for %u ms", s_watchStep.load(std::memory_order_acquire),
                    unsigned(now - s_watchStepMs.load(std::memory_order_relaxed)));
        drawText(row++, text.text());
    }
    for (FileCallSlot& slot : s_fileCalls)
    {
        const int id = slot.thread.load(std::memory_order_acquire);
        const char* what = slot.what.load(std::memory_order_acquire);
        if (id == 0 || !what)
            continue;
        Text text(s_text, sizeof(s_text));
        text.append("file call %s on 0x%x for %u ms", what, unsigned(id),
                    unsigned(now - slot.startMs.load(std::memory_order_relaxed)));
        drawText(row++, text.text());
    }
    if (s_detail)
    {
        const uint32_t lastWrite = s_lastWriteEndMs.load(std::memory_order_relaxed);
        const uint32_t lastRead = s_lastReadEndMs.load(std::memory_order_relaxed);
        Text text(s_text, sizeof(s_text));
        text.append("file calls ended %u (writes %u, reads %u); last write ended %u ms ago, last read %u ms ago",
                    unsigned(s_callsDone.load(std::memory_order_relaxed)),
                    unsigned(s_writesDone.load(std::memory_order_relaxed)),
                    unsigned(s_readsDone.load(std::memory_order_relaxed)), unsigned(lastWrite ? now - lastWrite : 0),
                    unsigned(lastRead ? now - lastRead : 0));
        drawText(row++, text.text());
        s_screenUp.store(true, std::memory_order_release);
        showScreen();
    }
    drawText(row++, "thread id  name                     state     prio core cpu-ms wait-type wait-id object");
    for (int i = 0; i < MaxThreads && row < ScreenRows; ++i)
    {
        const int id = s_threads[i].load(std::memory_order_acquire);
        SceKernelThreadInfo info;
        info.size = sizeof(info);
        if (id <= 0 || sceKernelGetThreadInfo(id, &info) < 0)
        {
            s_screenIds[i] = 0;
            continue;
        }
        const bool known = s_screenIds[i] == id;
        const uint64_t cpuMs = known ? (info.runClocks - s_screenClocks[i]) / 1000 : 0;
        s_screenIds[i] = id;
        s_screenClocks[i] = info.runClocks;
        info.name[sizeof(info.name) - 1] = 0;
        Text text(s_text, sizeof(s_text));
        text.append("%-10x %-24s %-9s %4d %4d %6u %9x %7x ", unsigned(id), info.name, statusName(info.status),
                    info.currentPriority, affinityCore(info.currentCpuAffinityMask), unsigned(cpuMs),
                    unsigned(info.waitType),
                    unsigned(info.waitId));
        if ((info.status & SCE_THREAD_WAITING) && info.waitId > 0)
            describeObject(info.waitId, text);
        drawText(row++, text.text());
    }
    showScreen();
}

// Checks the heartbeat once a second; makes no file call itself. With watchdog_detail the game's frames are shown
// again once a heartbeat has ended.
int screenRun(void*)
{
    for (uint32_t paint = 1;;)
    {
        sleepMs(1000);
        const uint32_t sinceBeatMs = ticksMs() - s_beatDoneMs.load(std::memory_order_acquire);
        if (sinceBeatMs >= ScreenAfterMs)
            paintScreen(sinceBeatMs, paint++);
        else
            s_screenUp.store(false, std::memory_order_release);
    }
    return 0;
}

void heldLock(const LockState& lock, void*)
{
    line("watchdog: %s '%s' held by host thread 0x%x (count %d), %d waiting", lock.lightweight ? "lw mutex" : "mutex",
         lock.name, unsigned(lock.owner), lock.count, lock.waiters);
}

void report(uint32_t stalledMs, uint32_t frames)
{
    line("watchdog: %s; report at %u ms", logSession(), unsigned(ticksMs()));
    line("watchdog: no frame from the game thread for %u ms (%u frames so far); thread states follow",
         unsigned(stalledMs), unsigned(frames));
    const uint32_t now = ticksMs();
    for (FileCallSlot& slot : s_fileCalls)
    {
        const int id = slot.thread.load(std::memory_order_acquire);
        const char* what = slot.what.load(std::memory_order_acquire);
        if (id != 0 && what)
            line("watchdog: file call in progress: %s on host thread 0x%x for %u ms", what, unsigned(id),
                 unsigned(now - slot.startMs.load(std::memory_order_relaxed)));
    }
    LockState logLock;
    if (lockState(logMutexId(), &logLock) && logLock.owner > 0)
        line("watchdog: log lock held by host thread 0x%x", unsigned(logLock.owner));
    SceKernelFreeMemorySizeInfo free;
    free.size = sizeof(free);
    if (sceKernelGetFreeMemorySize(&free) >= 0)
        line("watchdog: free user %u KB, cdram %u KB, phycont %u KB", unsigned(free.size_user) / 1024,
             unsigned(free.size_cdram) / 1024, unsigned(free.size_phycont) / 1024);

    static int s_ids[MaxThreads];
    static uint64_t s_clocks[MaxThreads];
    static bool s_sampled[MaxThreads];
    int count = 0;
    const int self = sceKernelGetThreadId();
    for (std::atomic<int>& slot : s_threads)
    {
        const int id = slot.load(std::memory_order_acquire);
        if (id > 0 && id != self)
        {
            s_ids[count] = id;
            s_sampled[count] = runClocks(id, &s_clocks[count]);
            ++count;
        }
    }
    sleepMs(SampleMs);
    static char s_text[512];
    for (int i = 0; i < count; ++i)
    {
        Text text(s_text, sizeof(s_text));
        describe(s_ids[i], text, s_sampled[i] ? &s_clocks[i] : nullptr);
        line("watchdog: host thread %s", text.text());
    }
    line("watchdog: held locks (kernel owner ids as above):");
    forEachHeldLock(&heldLock, nullptr);
    if (Reporter reporter = s_reporter.load(std::memory_order_acquire))
        reporter();
    line("watchdog: end of report");
    if (s_watchFile >= 0)
        sceIoSyncByFd(s_watchFile, 0);
    flushReport(true);
}

int run(void*)
{
    uint32_t lastFrames = 0;
    uint64_t lastChange = ticksUs();
    // Reports made in the current stall: the first after LimitMs, a second SecondReportMs later.
    int reports = 0;
    for (uint32_t beat = 1;; ++beat)
    {
        watchStep("sleep between beats");
        sleepMs(1000);
        watchStep("frame count");
        const uint32_t frames = g_frames.load(std::memory_order_relaxed);
        const uint64_t now = ticksUs();
        const uint32_t stalledMs = uint32_t((now - lastChange) / 1000);
        heartbeat(beat, frames, frames != lastFrames ? 0 : stalledMs);
        if (frames != lastFrames)
        {
            if (reports)
            {
                // To the log only: the freeze file gets reports alone.
                line("watchdog: the game thread presents frames again after %u ms", unsigned(stalledMs));
                flushReport(false);
            }
            lastFrames = frames;
            lastChange = now;
            reports = 0;
            continue;
        }
        // Start-up loads before the first frame are not watched.
        if (frames == 0 || reports >= 2 || stalledMs < LimitMs + (reports ? SecondReportMs : 0))
            continue;
        ++reports;
        watchStep("stall report");
        report(stalledMs, frames);
    }
    return 0;
}

}

Text::Text(char* buffer, size_t size)
    :   m_text(buffer)
    ,   m_size(size)
    ,   m_length(0)
{
    if (size)
        buffer[0] = 0;
}

void Text::put(char c)
{
    if (m_length + 1 >= m_size)
        return;
    m_text[m_length++] = c;
    m_text[m_length] = 0;
}

void Text::number(unsigned long long value, unsigned base, bool upper, bool negative, int width, bool zeros,
                  bool left)
{
    char digits[24];
    int count = 0;
    do
    {
        const unsigned digit = unsigned(value % base);
        digits[count++] = char(digit < 10 ? '0' + digit : (upper ? 'A' : 'a') + digit - 10);
        value /= base;
    } while (value && count < int(sizeof(digits)));
    const int size = count + (negative ? 1 : 0);
    if (!left && !zeros)
        for (int i = size; i < width; ++i)
            put(' ');
    if (negative)
        put('-');
    if (!left && zeros)
        for (int i = size; i < width; ++i)
            put('0');
    while (count)
        put(digits[--count]);
    if (left)
        for (int i = size; i < width; ++i)
            put(' ');
}

void Text::append(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    appendList(format, args);
    va_end(args);
}

void Text::appendList(const char* format, va_list args)
{
    for (const char* p = format; *p; ++p)
    {
        if (*p != '%')
        {
            put(*p);
            continue;
        }
        ++p;
        bool left = false, zeros = false;
        for (;; ++p)
        {
            if (*p == '-')
                left = true;
            else if (*p == '0')
                zeros = true;
            else
                break;
        }
        int width = 0;
        while (*p >= '0' && *p <= '9')
            width = width * 10 + (*p++ - '0');
        int longs = 0;
        while (*p == 'l')
        {
            ++longs;
            ++p;
        }
        switch (*p)
        {
        case 'd':
        case 'i':
        {
            const long long value = longs >= 2 ? va_arg(args, long long)
                                  : longs == 1 ? va_arg(args, long) : va_arg(args, int);
            const unsigned long long magnitude = value < 0 ? 0ull - static_cast<unsigned long long>(value)
                                                           : static_cast<unsigned long long>(value);
            number(magnitude, 10, false, value < 0, width, zeros, left);
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        {
            const unsigned long long value = longs >= 2 ? va_arg(args, unsigned long long)
                                           : longs == 1 ? va_arg(args, unsigned long) : va_arg(args, unsigned);
            number(value, *p == 'u' ? 10 : 16, *p == 'X', false, width, zeros, left);
            break;
        }
        case 'p':
            put('0');
            put('x');
            number(reinterpret_cast<uintptr_t>(va_arg(args, void*)), 16, false, false, 0, false, false);
            break;
        case 's':
        {
            const char* text = va_arg(args, const char*);
            if (!text)
                text = "(null)";
            int size = 0;
            while (text[size])
                ++size;
            if (!left)
                for (int i = size; i < width; ++i)
                    put(' ');
            for (int i = 0; i < size; ++i)
                put(text[i]);
            if (left)
                for (int i = size; i < width; ++i)
                    put(' ');
            break;
        }
        case 'c':
            put(char(va_arg(args, int)));
            break;
        case '%':
            put('%');
            break;
        case 0:
            return;
        default:
            put('%');
            put(*p);
            break;
        }
    }
}

void line(const char* format, ...)
{
    static char s_line[1024];
    // Room for the newline after a line cut at the buffer's end.
    Text text(s_line, sizeof(s_line) - 1);
    text.append("[info] ");
    va_list args;
    va_start(args, format);
    text.appendList(format, args);
    va_end(args);
    const size_t length = text.length();
    s_line[length] = '\n';
    s_line[length + 1] = 0;
    if (s_watchFile >= 0 && sceIoPwrite(s_watchFile, s_line, length + 1, s_watchOffset) == int(length + 1))
        s_watchOffset += SceOff(length + 1);
    if (s_reportLength + length + 1 < sizeof(s_report))
    {
        memcpy(s_report + s_reportLength, s_line, length + 2);
        s_reportLength += length + 1;
    }
}

FileCall::FileCall(const char* what)
    :   m_slot(-1)
{
    const int thread = sceKernelGetThreadId();
    for (int i = 0; i < FileCallSlots; ++i)
    {
        FileCallSlot& slot = s_fileCalls[i];
        int expected = 0;
        if (slot.thread.load(std::memory_order_relaxed) == 0
            && slot.thread.compare_exchange_strong(expected, thread, std::memory_order_acq_rel))
        {
            slot.startMs.store(ticksMs(), std::memory_order_relaxed);
            slot.what.store(what, std::memory_order_release);
            m_slot = i;
            return;
        }
    }
}

FileCall::~FileCall()
{
    if (m_slot < 0)
        return;
    FileCallSlot& slot = s_fileCalls[m_slot];
    if (s_detail)
    {
        const char* what = slot.what.load(std::memory_order_relaxed);
        s_callsDone.fetch_add(1, std::memory_order_relaxed);
        if (what && strstr(what, " write"))
        {
            s_writesDone.fetch_add(1, std::memory_order_relaxed);
            s_lastWriteEndMs.store(ticksMs(), std::memory_order_relaxed);
        }
        else if (what && strstr(what, " read"))
        {
            s_readsDone.fetch_add(1, std::memory_order_relaxed);
            s_lastReadEndMs.store(ticksMs(), std::memory_order_relaxed);
        }
    }
    slot.what.store(nullptr, std::memory_order_release);
    slot.thread.store(0, std::memory_order_release);
}

bool screenShown()
{
    return s_screenUp.load(std::memory_order_acquire);
}

void start()
{
    addThread(sceKernelGetThreadId());
#ifndef NFSC_PLAYTEST
    s_detail = Config::getBool("watchdog_detail", false);
    g_crumbs = Config::getBool("watchdog_crumbs", false);
#endif
    s_beatBytes = s_detail || g_crumbs ? MaxBeatBytes : 4096;
    s_watchOffset = s_beatBytes;
    s_watchFile = sceIoOpen(WatchPath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (s_watchFile < 0)
        logError("watchdog: %s not opened (0x%08x), heartbeat and reports go to the log only", WatchPath,
                 unsigned(s_watchFile));
    heartbeat(0, 0, 0);
    // These live until the process exits.
    s_writerWake = new Semaphore("watchdog_write", 0);
    Thread* writer = new Thread("watchdog_write", &writerRun, nullptr, Thread::PriorityHigh, 16 * 1024,
                                Thread::CpuAll);
    writer->start();
    Thread* thread = new Thread("watchdog", &run, nullptr, Thread::PriorityHigh, 64 * 1024, Thread::CpuAll);
    thread->start();
    const bool screen = s_watchFile >= 0;
    if (screen && s_detail && !screenBuffer())
        logError("watchdog: no memory for the watchdog screen (watchdog_detail)");
    if (screen)
    {
        Thread* painter = new Thread("watchdog_screen", &screenRun, nullptr, Thread::PriorityHigh, 16 * 1024,
                                     Thread::CpuAll);
        painter->start();
    }
    logInfo("watchdog: on, report after %u s without a frame; heartbeat every second and reports also in %s%s%s",
            unsigned(LimitMs / 1000), WatchPath,
            screen ? "; thread states on the screen after 3 s without a heartbeat" : "",
            s_detail ? "; detail: thread states and file calls in every beat, the screen kept on the display" : "");
}

void addThread(int threadId)
{
    for (std::atomic<int>& slot : s_threads)
    {
        int expected = 0;
        if (slot.compare_exchange_strong(expected, threadId, std::memory_order_acq_rel))
            return;
    }
}

void removeThread(int threadId)
{
    for (std::atomic<int>& slot : s_threads)
    {
        int expected = threadId;
        if (slot.compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
            return;
    }
}

void setReporter(Reporter reporter)
{
    s_reporter.store(reporter, std::memory_order_release);
}

bool crumbsOn()
{
    return g_crumbs;
}

void setStallProbe(StallProbe probe)
{
    s_stallProbe.store(probe, std::memory_order_release);
}

}}
