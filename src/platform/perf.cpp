#include <platform/perf.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>

namespace pf { namespace perf {

bool g_enabled = false;
int g_nextBlock = BlockOther;
std::atomic<int> g_lockHolder{0};

int currentThread()
{
    return sceKernelGetThreadId();
}

namespace
{

const uint32_t LogIntervalUs = 5000000;

std::atomic<uint32_t> s_counters[CounterCount];
std::atomic<Reporter> s_reporter{nullptr};
std::atomic<FrameObserver> s_frameObserver{nullptr};
std::atomic<GpuObserver> s_gpuObserver{nullptr};
std::atomic<uint32_t> s_preemptCount{0};
std::atomic<uint32_t> s_preemptSum{0};
std::atomic<uint32_t> s_preemptMax{0};
std::atomic<uint32_t> s_gpuBusyCount{0};
std::atomic<uint32_t> s_gpuBusySum{0};

// The display thread's waits for the game state lock since the last log line, under s_stateWaitLock.
struct StateWaits
{
    uint32_t count;
    uint32_t us;
    uint32_t takes;
    StateWait longest;
    uint32_t holds;
    StateHold longestHold;
};
StateWaits s_stateWaits{};
LwMutex s_stateWaitLock("perf_state_waits");
// The game thread's time without the execution lock since start.
std::atomic<uint32_t> s_gameUnlockedTotal{0};

double msPerFrame(uint32_t microseconds, uint32_t frames)
{
    return double(microseconds) / 1000.0 / double(frames);
}

std::atomic<uint32_t> s_blocked[BlockCount];
std::atomic<uint32_t> s_blockCount{0};
std::atomic<uint32_t> s_relock{0};
std::atomic<uint32_t> s_held[HolderCount];
// Helper lock time by guest thread id; the last slot collects higher ids.
const uint32_t HelperIds = 32;
std::atomic<uint32_t> s_helperHeld[HelperIds];

// Audio mixer: its guest thread id, blocks rendered and the block service split since the last log line.
std::atomic<uint32_t> s_mixerThread{0};
std::atomic<uint32_t> s_mixerBlocks{0};
std::atomic<uint32_t> s_mixerWorkerUs{0};
std::atomic<uint32_t> s_mixerWaitUs{0};
std::atomic<uint32_t> s_mixerInlineUs{0};

// Timer callbacks by guest address; written by the timer service thread.
struct TimerStats
{
    std::atomic<uint32_t> callback;
    std::atomic<uint32_t> count;
    std::atomic<uint32_t> us;
    std::atomic<uint32_t> max;
};
const int TimerCount = 4;
TimerStats s_timers[TimerCount];

// Threads whose CPU time is logged.
struct Tracked
{
    std::atomic<const char*> name;
    SceUID thread;
    uint64_t lastClocks;    // updated by the log
};
const int TrackedCount = 12;
Tracked s_tracked[TrackedCount];
std::atomic<int> s_trackedCount{0};

std::atomic<uint32_t> s_overlap[OverlapCount];
std::atomic<int> s_displayThread{0};
std::atomic<uint32_t> s_displayWaits[DisplayWaitCount];
// The display thread's waits of the current frame (that thread only).
uint32_t s_frameDisplayWaits[DisplayWaitCount];

// Waits by key (a critical section's guest address, a shim name) with the first caller and owner seen; the busiest
// is logged.
struct KeyedWait
{
    std::atomic<uint32_t> key;
    std::atomic<uint32_t> caller;
    std::atomic<int> owner;
    std::atomic<uint32_t> us;
    std::atomic<uint32_t> count;
};
const int KeyedWaitCount = 8;
KeyedWait s_csWaits[KeyedWaitCount];
std::atomic<CsWaitObserver> s_csWaitObserver{nullptr};

// Audio update counters, and the game thread's audio System lock waits by part and by calling game code.
std::atomic<uint32_t> s_audio[AudioCount];
std::atomic<uint32_t> s_audioLockCount[AudioLockPartCount];
std::atomic<uint32_t> s_audioLockUs[AudioLockPartCount];
std::atomic<uint32_t> s_audioLockTakes[AudioLockPartCount];
KeyedWait s_audioLockCallers[KeyedWaitCount];
const char* const s_audioLockPartNames[AudioLockPartCount] = { "sim", "audio update", "other" };

// The log name of a tracked host thread, or null.
const char* trackedName(int thread)
{
    const int tracked = std::min(s_trackedCount.load(std::memory_order_acquire), TrackedCount);
    for (int i = 0; i < tracked; ++i)
    {
        if (s_tracked[i].thread == thread)
            return s_tracked[i].name.load(std::memory_order_acquire);
    }
    return nullptr;
}

KeyedWait s_deviceWaits[KeyedWaitCount];

void keyedWait(KeyedWait* waits, uint32_t key, uint32_t caller, int owner, uint32_t microseconds)
{
    for (int i = 0; i < KeyedWaitCount; ++i)
    {
        KeyedWait& wait = waits[i];
        uint32_t current = wait.key.load(std::memory_order_relaxed);
        if (current == 0 && wait.key.compare_exchange_strong(current, key, std::memory_order_relaxed))
        {
            wait.caller.store(caller, std::memory_order_relaxed);
            current = key;
        }
        if (current == key)
        {
            if (owner)
                wait.owner.store(owner, std::memory_order_relaxed);
            wait.us.fetch_add(microseconds, std::memory_order_relaxed);
            wait.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

// The busiest keyed wait since the last call (all are reset), or null.
KeyedWait* busiestWait(KeyedWait* waits, uint32_t& us, uint32_t& count)
{
    KeyedWait* busiest = nullptr;
    us = 0;
    count = 0;
    for (int i = 0; i < KeyedWaitCount; ++i)
    {
        const uint32_t waited = waits[i].us.exchange(0, std::memory_order_relaxed);
        const uint32_t times = waits[i].count.exchange(0, std::memory_order_relaxed);
        if (waited > us)
        {
            busiest = &waits[i];
            us = waited;
            count = times;
        }
    }
    return busiest;
}

const char* const s_blockNames[BlockCount] = { "other", "sleep", "wait", "cs", "file", "swap", "gpu", "preempt" };
const char* const s_holderNames[HolderCount] = { "game", "timer", "io", "helper", "main" };

void raiseMax(std::atomic<uint32_t>& max, uint32_t value)
{
    uint32_t current = max.load(std::memory_order_relaxed);
    while (value > current && !max.compare_exchange_weak(current, value, std::memory_order_relaxed))
    {
    }
}

struct Line
{
    char text[1024] = {};
    int length = 0;

    __attribute__((format(printf, 2, 3))) void append(const char* format, ...)
    {
        if (length >= int(sizeof(text)))
            return;
        va_list args;
        va_start(args, format);
        length += vsnprintf(text + length, sizeof(text) - length, format, args);
        va_end(args);
    }
};

// Second log line, per frame: where the game thread's time without the execution lock went, who held the lock,
// CPU time of the tracked threads and the timer callbacks.
void logBlocking(uint32_t elapsed, uint32_t frames)
{
    Line line;
    uint32_t blocked[BlockCount];
    uint32_t total = 0;
    for (int i = 0; i < BlockCount; ++i)
    {
        blocked[i] = s_blocked[i].exchange(0, std::memory_order_relaxed);
        total += blocked[i];
    }
    line.append("perf: game blocked %.1f ms (%.1f releases, relock %.1f):", msPerFrame(total, frames),
                double(s_blockCount.exchange(0, std::memory_order_relaxed)) / frames,
                msPerFrame(s_relock.exchange(0, std::memory_order_relaxed), frames));
    for (int i = 0; i < BlockCount; ++i)
        line.append(" %s %.1f", s_blockNames[i], msPerFrame(blocked[i], frames));
    line.append(" | lock held:");
    for (int i = 0; i < HolderCount; ++i)
        line.append(" %s %.1f", s_holderNames[i],
                    msPerFrame(s_held[i].exchange(0, std::memory_order_relaxed), frames));
    uint32_t helpers[HelperIds];
    for (uint32_t i = 0; i < HelperIds; ++i)
        helpers[i] = s_helperHeld[i].exchange(0, std::memory_order_relaxed);
    const uint32_t mixerThread = s_mixerThread.load(std::memory_order_relaxed);
    const uint32_t mixerHeld = mixerThread ? helpers[std::min(mixerThread, HelperIds - 1)] : 0;
    line.append(" (");
    for (int n = 0; n < 3; ++n)
    {
        const uint32_t* busiest = std::max_element(helpers, helpers + HelperIds);
        if (*busiest == 0)
            break;
        line.append("%sthread 0x%x %.1f", n ? ", " : "", unsigned(busiest - helpers), msPerFrame(*busiest, frames));
        helpers[busiest - helpers] = 0;
    }
    line.append(")");
    const uint32_t blocks = s_mixerBlocks.exchange(0, std::memory_order_relaxed);
    const uint32_t workerUs = s_mixerWorkerUs.exchange(0, std::memory_order_relaxed);
    const uint32_t waitUs = s_mixerWaitUs.exchange(0, std::memory_order_relaxed);
    const uint32_t inlineUs = s_mixerInlineUs.exchange(0, std::memory_order_relaxed);
    if (mixerThread)
    {
        const double seconds = double(elapsed) / 1000000.0;
        line.append(" | mixer %.0f blocks/s held %.0f ms/s %.0f us/block split %.0f ms/s wait %.0f ms/s inline %.0f ms/s",
                    blocks / seconds, mixerHeld / 1000.0 / seconds, blocks ? double(mixerHeld) / blocks : 0.0,
                    workerUs / 1000.0 / seconds, waitUs / 1000.0 / seconds, inlineUs / 1000.0 / seconds);
    }
    line.append(" | cpu");
    // The display thread's CPU time over the interval: a running thread's run time is only brought up to date when
    // it leaves the CPU, so readings around each call miss its current time slice.
    uint32_t displayCpu = 0;
    const int tracked = std::min(s_trackedCount.load(std::memory_order_acquire), TrackedCount);
    for (int i = 0; i < tracked; ++i)
    {
        Tracked& thread = s_tracked[i];
        const char* name = thread.name.load(std::memory_order_acquire);
        SceKernelThreadInfo info;
        info.size = sizeof(info);
        if (!name || sceKernelGetThreadInfo(thread.thread, &info) < 0)
            continue;
        const uint64_t clocks = info.runClocks;
        line.append(" %s %.1f", name, msPerFrame(uint32_t(clocks - thread.lastClocks), frames));
        if (thread.thread == s_displayThread.load(std::memory_order_relaxed))
            displayCpu = uint32_t(clocks - thread.lastClocks);
        thread.lastClocks = clocks;
    }
    line.append(" | timers");
    for (TimerStats& timer : s_timers)
    {
        const uint32_t callback = timer.callback.load(std::memory_order_relaxed);
        if (!callback)
            break;
        const uint32_t count = timer.count.exchange(0, std::memory_order_relaxed);
        const uint32_t us = timer.us.exchange(0, std::memory_order_relaxed);
        const uint32_t max = timer.max.exchange(0, std::memory_order_relaxed);
        line.append(" %08x %.0f/s %.2f max %.1f ms", unsigned(callback), double(count) * 1000000.0 / double(elapsed),
                    count ? double(us) / 1000.0 / double(count) : 0.0, double(max) / 1000.0);
    }
    uint32_t keyedUs = 0, keyedCount = 0;
    if (const KeyedWait* cs = busiestWait(s_csWaits, keyedUs, keyedCount))
    {
        const int owner = cs->owner.load(std::memory_order_relaxed);
        const char* ownerName = trackedName(owner);
        line.append(" | cs wait most 0x%08x (first caller 0x%08x, owner %s",
                    unsigned(cs->key.load(std::memory_order_relaxed)),
                    unsigned(cs->caller.load(std::memory_order_relaxed)), ownerName ? ownerName : "thread");
        if (!ownerName)
            line.append(" 0x%x", unsigned(owner));
        line.append(") %.1f/frame %.2f ms", double(keyedCount) / frames, msPerFrame(keyedUs, frames));
    }
    if (const KeyedWait* device = busiestWait(s_deviceWaits, keyedUs, keyedCount))
    {
        line.append(" | device wait most %s (first caller 0x%08x) %.1f/frame %.2f ms",
                    reinterpret_cast<const char*>(uintptr_t(device->key.load(std::memory_order_relaxed))),
                    unsigned(device->caller.load(std::memory_order_relaxed)), double(keyedCount) / frames,
                    msPerFrame(keyedUs, frames));
    }
    uint32_t overlap[OverlapCount];
    for (int i = 0; i < OverlapCount; ++i)
        overlap[i] = s_overlap[i].exchange(0, std::memory_order_relaxed);
    if (overlap[OverlapCalls])
    {
        const double perFrame = 1.0 / double(frames);
        line.append(" | overlap %.2f/frame: window %.1f barrier %.1f display %.1f ms, display holds %.1f/frame %.2f ms "
                    "(held %.2f ms) lock waits %.1f/frame %.2f ms, game lock waits %.1f/frame %.2f ms device waits %.1f/frame %.2f "
                    "ms, "
                    "lock-free cs waits %.1f/frame %.2f ms, game-state locks %.0f/frame, early barriers %u",
                    overlap[OverlapCalls] * perFrame, msPerFrame(overlap[OverlapWindowUs], frames),
                    msPerFrame(overlap[OverlapBarrierUs], frames), msPerFrame(overlap[OverlapDisplayUs], frames),
                    overlap[OverlapHolds] * perFrame, msPerFrame(overlap[OverlapHoldUs], frames),
                    msPerFrame(overlap[OverlapHeldUs], frames), overlap[OverlapDisplayWaits] * perFrame, msPerFrame(overlap[OverlapDisplayWaitUs], frames),
                    overlap[OverlapGameWaits] * perFrame, msPerFrame(overlap[OverlapGameWaitUs], frames),
                    overlap[OverlapDeviceWaits] * perFrame, msPerFrame(overlap[OverlapDeviceWaitUs], frames),
                    overlap[OverlapFreeCsWaits] * perFrame, msPerFrame(overlap[OverlapFreeCsWaitUs], frames),
                    overlap[OverlapStateLocks] * perFrame, unsigned(overlap[OverlapEarlyBarriers]));
    }
    uint32_t displayWaits[DisplayWaitCount];
    for (int i = 0; i < DisplayWaitCount; ++i)
        displayWaits[i] = s_displayWaits[i].exchange(0, std::memory_order_relaxed);
    if (overlap[OverlapCalls])
    {
        // The display call's wall time = its CPU time + the measured waits + the rest (preempted or unmeasured).
        const uint32_t measured = displayCpu + overlap[OverlapHoldUs] +
                                  overlap[OverlapDisplayWaitUs] + displayWaits[DisplaySlot] +
                                  displayWaits[DisplaySubmit] + displayWaits[DisplayGpu] + displayWaits[DisplayCs];
        const uint32_t wall = overlap[OverlapDisplayUs];
        StateWaits state;
        {
            LwLockGuard guard(s_stateWaitLock);
            state = s_stateWaits;
            s_stateWaits = StateWaits{};
        }
        const StateWait& longest = state.longest;
        const StateHold& hold = state.longestHold;
        const char* holdThread = hold.us ? trackedName(hold.hostThread) : nullptr;
        logInfo("%s", line.text);
        logInfo("perf: display blocked: call %.1f ms = cpu %.1f + frame slot %.1f + submit %.1f + gpu query %.1f + "
                "cs %.1f + execution lock %.1f + port locks %.1f + preempted or unmeasured %.1f | game state lock "
                "waits %.1f/frame %.2f ms (%.1f takes by others/wait), longest %.1f ms (%u takes by others, holder "
                "%s 0x%x) | holds begun in them %.1f/frame, longest %.1f ms by %s 0x%x (host %s 0x%x) in 0x%08x "
                "from 0x%08x, %.1f ms of it without the execution lock",
                msPerFrame(wall, frames), msPerFrame(displayCpu, frames),
                msPerFrame(displayWaits[DisplaySlot], frames), msPerFrame(displayWaits[DisplaySubmit], frames),
                msPerFrame(displayWaits[DisplayGpu], frames), msPerFrame(displayWaits[DisplayCs], frames),
                msPerFrame(overlap[OverlapHoldUs], frames), msPerFrame(overlap[OverlapDisplayWaitUs], frames),
                msPerFrame(wall > measured ? wall - measured : 0, frames), double(state.count) / frames,
                msPerFrame(state.us, frames), state.count ? double(state.takes) / state.count : 0.0,
                double(longest.us) / 1000.0, unsigned(longest.takes),
                longest.holder >= 0 && longest.holder < HolderCount ? s_holderNames[longest.holder] : "none",
                unsigned(longest.guestId), double(state.holds) / frames, double(hold.us) / 1000.0,
                hold.kind >= 0 && hold.kind < HolderCount ? s_holderNames[hold.kind] : "-", unsigned(hold.guestId),
                holdThread ? holdThread : "thread", unsigned(hold.hostThread), unsigned(hold.function),
                unsigned(hold.caller), double(hold.unlockedUs) / 1000.0);
        return;
    }
    logInfo("%s", line.text);
}

// Last log line, per frame, when the audio update ran or the game thread took the audio System lock: the update's
// thread and the game thread's waits for it, then the lock's takes and waits by part and the game code that waited
// most.
void logAudio(uint32_t frames)
{
    uint32_t audio[AudioCount];
    for (int i = 0; i < AudioCount; ++i)
        audio[i] = s_audio[i].exchange(0, std::memory_order_relaxed);
    uint32_t count[AudioLockPartCount];
    uint32_t us[AudioLockPartCount];
    uint32_t takes[AudioLockPartCount];
    uint32_t totalCount = 0, totalUs = 0, totalTakes = 0;
    for (int i = 0; i < AudioLockPartCount; ++i)
    {
        count[i] = s_audioLockCount[i].exchange(0, std::memory_order_relaxed);
        us[i] = s_audioLockUs[i].exchange(0, std::memory_order_relaxed);
        takes[i] = s_audioLockTakes[i].exchange(0, std::memory_order_relaxed);
        totalCount += count[i];
        totalUs += us[i];
        totalTakes += takes[i];
    }
    uint32_t callerUs[KeyedWaitCount], callerCount[KeyedWaitCount], callers[KeyedWaitCount], vias[KeyedWaitCount];
    for (int i = 0; i < KeyedWaitCount; ++i)
    {
        callers[i] = s_audioLockCallers[i].key.exchange(0, std::memory_order_relaxed);
        vias[i] = s_audioLockCallers[i].caller.load(std::memory_order_relaxed);
        callerUs[i] = s_audioLockCallers[i].us.exchange(0, std::memory_order_relaxed);
        callerCount[i] = s_audioLockCallers[i].count.exchange(0, std::memory_order_relaxed);
    }
    if (!audio[AudioAsync] && !audio[AudioSync] && !totalCount && !totalTakes)
        return;
    const double perFrame = 1.0 / double(frames);
    Line line;
    line.append("perf: audio update async %.2f/frame sync %.2f/frame: thread %.1f ms (cpu %.1f), hand-over %.2f ms "
                "(%.2f calls/frame run for it), barrier %.2f ms, early barriers %u, lock batch wait %.2f held %.2f ms "
                "released %.1f/frame | game audio lock takes %.1f/frame (%u beside the audio thread), waits %.1f/frame %.2f ms:",
                audio[AudioAsync] * perFrame, audio[AudioSync] * perFrame, msPerFrame(audio[AudioThreadUs], frames),
                msPerFrame(audio[AudioThreadCpuUs], frames), msPerFrame(audio[AudioHandoffUs], frames),
                audio[AudioServed] * perFrame, msPerFrame(audio[AudioBarrierUs], frames),
                unsigned(audio[AudioEarlyBarriers]), msPerFrame(audio[AudioBatchWaitUs], frames),
                msPerFrame(audio[AudioBatchHeldUs], frames), audio[AudioBatchReleases] * perFrame,
                totalTakes * perFrame, unsigned(audio[AudioInterleaved]),
                totalCount * perFrame, msPerFrame(totalUs, frames));
    for (int i = 0; i < AudioLockPartCount; ++i)
        line.append(" %s %.1f/frame %.2f ms (takes %.1f)", s_audioLockPartNames[i], count[i] * perFrame,
                    msPerFrame(us[i], frames), takes[i] * perFrame);
    line.append(" | most from");
    for (int n = 0; n < 3; ++n)
    {
        const uint32_t* busiest = std::max_element(callerUs, callerUs + KeyedWaitCount);
        if (*busiest == 0)
            break;
        const int i = int(busiest - callerUs);
        line.append(" 0x%08x (via 0x%08x) %.1f/frame %.2f ms", unsigned(callers[i]), unsigned(vias[i]),
                    callerCount[i] * perFrame, msPerFrame(callerUs[i], frames));
        callerUs[i] = 0;
    }
    logInfo("%s", line.text);
}

// Render thread only (set by init() before that thread starts).
uint32_t s_intervalStart = 0;
uint32_t s_frames = 0;
uint32_t s_drawCalls = 0;
uint32_t s_triangles = 0;
uint32_t s_peakTriangles = 0;
uint32_t s_lastPresent = 0;
uint32_t s_frameMax = 0;
const int ListRecorders = 4;
uint32_t s_listFrames = 0;
uint32_t s_listRanges[ListRecorders] = {};
int s_listRecorders = 0;
uint32_t s_listWaits = 0;
uint32_t s_listWaitUs = 0;
uint32_t s_listWaitMax = 0;

// First log line's command list part: per frame recorded into lists, the ranges by recorder and the render thread's
// waits for the helpers.
void appendLists(Line& line)
{
    if (!s_listFrames)
        return;
    const double frames = s_listFrames;
    line.append(" | lists %u frames: ranges", unsigned(s_listFrames));
    for (int i = 0; i < s_listRecorders; ++i)
        line.append("%s%.1f", i ? "/" : " ", s_listRanges[i] / frames);
    line.append(", helper waits %.0f%% %.2f ms (max %.1f)", s_listWaits * 100.0 / frames,
                s_listWaitUs / 1000.0 / frames, s_listWaitMax / 1000.0);
    s_listFrames = 0;
    for (uint32_t& ranges : s_listRanges)
        ranges = 0;
    s_listWaits = s_listWaitUs = s_listWaitMax = 0;
}

}

void init(bool enabled)
{
    g_enabled = enabled;
    s_intervalStart = now();
    logInfo("perf: timing log %s (perf_log), main thread priority %d affinity 0x%x, clocks arm %d bus %d gpu %d xbar %d MHz",
            enabled ? "on" : "off", sceKernelGetThreadCurrentPriority(),
            sceKernelGetThreadCpuAffinityMask(sceKernelGetThreadId()),
            scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
            scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
    // A profiler maps sampled PCs to the ELF with this (load address minus the symbol's ELF address).
    if (enabled)
        logInfo("perf: pf::perf::init at %p", reinterpret_cast<void*>(&init));
}

uint32_t now()
{
    return sceKernelGetProcessTimeLow();
}

void add(Counter counter, uint32_t microseconds)
{
    s_counters[counter].fetch_add(microseconds, std::memory_order_relaxed);
}

void overlap(Overlap counter, uint32_t value)
{
    s_overlap[counter].fetch_add(value, std::memory_order_relaxed);
}

void setDisplayThread(int thread)
{
    s_displayThread.store(thread, std::memory_order_relaxed);
}

void displayWait(DisplayWait wait, uint32_t microseconds)
{
    if (currentThread() == s_displayThread.load(std::memory_order_relaxed))
    {
        s_displayWaits[wait].fetch_add(microseconds, std::memory_order_relaxed);
        s_frameDisplayWaits[wait] += microseconds;
    }
}

uint32_t takeDisplayFrameWait(DisplayWait wait)
{
    const uint32_t waited = s_frameDisplayWaits[wait];
    s_frameDisplayWaits[wait] = 0;
    return waited;
}

std::atomic<uint32_t> s_textureCalls[TextureCallCount];
std::atomic<uint32_t> s_textureUs[TextureCallCount];

void textureCall(TextureCall call, uint32_t microseconds)
{
    s_textureCalls[call].fetch_add(1, std::memory_order_relaxed);
    s_textureUs[call].fetch_add(microseconds, std::memory_order_relaxed);
}

TextureTimer::TextureTimer(TextureCall call)
    : m_call(call), m_start(0), m_on(enabled())
{
    if (m_on)
        m_start = now();
}

TextureTimer::~TextureTimer()
{
    if (m_on)
        textureCall(m_call, now() - m_start);
}

void takeTextureCalls(uint32_t counts[TextureCallCount], uint32_t microseconds[TextureCallCount])
{
    for (int i = 0; i < TextureCallCount; ++i)
    {
        counts[i] = s_textureCalls[i].exchange(0, std::memory_order_relaxed);
        microseconds[i] = s_textureUs[i].exchange(0, std::memory_order_relaxed);
    }
}

void criticalSectionWait(uint32_t section, uint32_t caller, uint32_t stack, int owner, uint32_t microseconds)
{
    keyedWait(s_csWaits, section, caller, owner, microseconds);
    if (CsWaitObserver observer = s_csWaitObserver.load(std::memory_order_acquire))
        observer(section, stack, microseconds);
}

void setCsWaitObserver(CsWaitObserver observer)
{
    s_csWaitObserver.store(observer, std::memory_order_release);
}

void audio(Audio counter, uint32_t value)
{
    s_audio[counter].fetch_add(value, std::memory_order_relaxed);
}

void audioLockWait(AudioLockPart part, uint32_t caller, uint32_t via, uint32_t microseconds)
{
    s_audioLockCount[part].fetch_add(1, std::memory_order_relaxed);
    s_audioLockUs[part].fetch_add(microseconds, std::memory_order_relaxed);
    if (caller)
        keyedWait(s_audioLockCallers, caller, via, 0, microseconds);
}

void audioLockTaken(AudioLockPart part)
{
    s_audioLockTakes[part].fetch_add(1, std::memory_order_relaxed);
}

void deviceWait(const char* shim, uint32_t caller, uint32_t microseconds)
{
    keyedWait(s_deviceWaits, uint32_t(reinterpret_cast<uintptr_t>(shim)), caller, 0, microseconds);
}

void preemptWait(uint32_t microseconds)
{
    s_preemptCount.fetch_add(1, std::memory_order_relaxed);
    s_preemptSum.fetch_add(microseconds, std::memory_order_relaxed);
    raiseMax(s_preemptMax, microseconds);
}

void stateLockWait(const StateWait& wait)
{
    LwLockGuard guard(s_stateWaitLock);
    ++s_stateWaits.count;
    s_stateWaits.us += wait.us;
    s_stateWaits.takes += wait.takes;
    if (wait.us >= s_stateWaits.longest.us)
        s_stateWaits.longest = wait;
}

void stateLockHold(const StateHold& hold)
{
    LwLockGuard guard(s_stateWaitLock);
    ++s_stateWaits.holds;
    if (hold.us >= s_stateWaits.longestHold.us)
        s_stateWaits.longestHold = hold;
}

uint32_t gameUnlockedTotal()
{
    return s_gameUnlockedTotal.load(std::memory_order_relaxed);
}

void gpuBusy(uint32_t microseconds)
{
    s_gpuBusyCount.fetch_add(1, std::memory_order_relaxed);
    s_gpuBusySum.fetch_add(microseconds, std::memory_order_relaxed);
    if (GpuObserver observer = s_gpuObserver.load(std::memory_order_acquire))
        observer(microseconds);
}

void setGpuObserver(GpuObserver observer)
{
    s_gpuObserver.store(observer, std::memory_order_release);
}

void gameBlocked(Block block, uint32_t microseconds, uint32_t relockUs)
{
    s_blocked[block].fetch_add(microseconds, std::memory_order_relaxed);
    s_gameUnlockedTotal.fetch_add(microseconds, std::memory_order_relaxed);
    s_blockCount.fetch_add(1, std::memory_order_relaxed);
    s_relock.fetch_add(relockUs, std::memory_order_relaxed);
}

void trackThread(const char* name)
{
    const int index = s_trackedCount.fetch_add(1, std::memory_order_relaxed);
    if (index >= TrackedCount)
        return;
    Tracked& thread = s_tracked[index];
    thread.thread = sceKernelGetThreadId();
    SceKernelThreadInfo info;
    info.size = sizeof(info);
    thread.lastClocks = sceKernelGetThreadInfo(thread.thread, &info) < 0 ? 0 : info.runClocks;
    thread.name.store(name, std::memory_order_release);
}

void held(Holder holder, uint32_t microseconds)
{
    s_held[holder].fetch_add(microseconds, std::memory_order_relaxed);
}

void helperHeld(uint32_t threadId, uint32_t microseconds)
{
    s_helperHeld[std::min<uint32_t>(threadId, HelperIds - 1)].fetch_add(microseconds, std::memory_order_relaxed);
}

void mixerBlock(uint32_t threadId)
{
    s_mixerThread.store(threadId, std::memory_order_relaxed);
    s_mixerBlocks.fetch_add(1, std::memory_order_relaxed);
}

void mixerSplit(uint32_t workerUs, uint32_t waitUs, uint32_t inlineUs)
{
    s_mixerWorkerUs.fetch_add(workerUs, std::memory_order_relaxed);
    s_mixerWaitUs.fetch_add(waitUs, std::memory_order_relaxed);
    s_mixerInlineUs.fetch_add(inlineUs, std::memory_order_relaxed);
}

void timerFired(uint32_t callback, uint32_t microseconds)
{
    for (TimerStats& timer : s_timers)
    {
        uint32_t current = timer.callback.load(std::memory_order_relaxed);
        if (current == 0)
        {
            timer.callback.store(callback, std::memory_order_relaxed);
            current = callback;
        }
        if (current == callback)
        {
            timer.count.fetch_add(1, std::memory_order_relaxed);
            timer.us.fetch_add(microseconds, std::memory_order_relaxed);
            raiseMax(timer.max, microseconds);
            return;
        }
    }
}

void commandLists(const uint32_t* ranges, int recorders, ListWait wait, uint32_t waitUs)
{
    ++s_listFrames;
    s_listRecorders = std::min(recorders, ListRecorders);
    for (int i = 0; i < s_listRecorders; ++i)
        s_listRanges[i] += ranges[i];
    if (wait == ListNoWait)
        return;
    ++s_listWaits;
    s_listWaitUs += waitUs;
    s_listWaitMax = std::max(s_listWaitMax, waitUs);
}

namespace
{

// GPU event timeline, under s_timelineLock. Moments of the last frames by frame index (0: not seen).
const uint32_t TimelineFrames = 16;
struct FrameMoments
{
    uint32_t frame;
    uint32_t at[MomentCount];
};
FrameMoments s_moments[TimelineFrames] = {};

// Waits of a kind summed: each moment of the waited frame relative to its submit (frames that have the moment).
struct WaitTimeline
{
    uint32_t us;                    // the wait
    uint32_t frame;
    uint32_t sum[MomentCount];      // microseconds after the submit
    uint32_t count[MomentCount];
    uint32_t began, done;           // wait start and end after the submit
    uint32_t flip, flipCount;       // display callback of frame - 2 (frees the frame's display buffer) after submit
    uint32_t gated;                 // waits whose frame was kicked before that callback
    uint32_t blocks, blockUs;       // memory blocks allocated between the submit and the end of the wait
};
struct QueryStats
{
    uint32_t waits, done, us;
    WaitTimeline all, worst;
};
QueryStats s_query{};
// The latest render start after submit of the waited frames since takeQueryRenderLate (display thread's waits).
uint32_t s_queryRenderLate = 0;
// Presents more than 50 ms after the previous one since takePresentsOver50.
std::atomic<uint32_t> s_presentsOver50{0};

// The last memory blocks allocated, and the interval's counts.
const uint32_t RecentBlocks = 32;
struct MemoryBlock
{
    const char* name;
    uint32_t start, us;
};
MemoryBlock s_blocks[RecentBlocks] = {};
uint32_t s_blockNext = 0;
uint32_t s_blockAllocs = 0, s_blockAllocUs = 0, s_blockAllocMax = 0;
const char* s_blockAllocMaxName = "";

// Display: the vblank counter at the last game frame's callback end and the vblanks it asked for; frames held longer.
uint32_t s_shownVcount = 0, s_shownVblanks = 0, s_shownFrames = 0, s_shownLate = 0, s_shownMax = 0;

LwMutex s_timelineLock("perf_timeline");

const char* const s_momentNames[MomentCount] = { "submit", "render start", "resolved", "recorded", "kicked", "queued",
                                                 "callback" };

void addWait(WaitTimeline& t, const FrameMoments& m, const FrameMoments* flip, uint32_t start, uint32_t end)
{
    const uint32_t submit = m.at[MomentSubmit];
    t.us += end - start;
    t.frame = m.frame;
    for (int i = 1; i < MomentCount; ++i)
    {
        // A moment after the end of the wait (the callback) still counts: the waiter woke first.
        if (m.at[i] && int32_t(m.at[i] - submit) >= 0)
        {
            t.sum[i] += m.at[i] - submit;
            ++t.count[i];
        }
    }
    t.began += int32_t(start - submit) > 0 ? start - submit : 0;
    t.done += end - submit;
    if (flip && flip->at[MomentCallback])
    {
        const int32_t after = int32_t(flip->at[MomentCallback] - submit);
        t.flip += after > 0 ? uint32_t(after) : 0;
        ++t.flipCount;
        if (m.at[MomentKicked] && int32_t(flip->at[MomentCallback] - m.at[MomentKicked]) > 0)
            ++t.gated;
    }
    for (const MemoryBlock& b : s_blocks)
    {
        if (b.us && int32_t(b.start + b.us - submit) > 0 && int32_t(end - b.start) > 0)
        {
            ++t.blocks;
            t.blockUs += b.us;
        }
    }
}

void appendWait(Line& line, const WaitTimeline& t, uint32_t n)
{
    for (int i = 1; i < MomentCount; ++i)
    {
        if (t.count[i])
            line.append(" %s +%.1f", s_momentNames[i], double(t.sum[i]) / 1000.0 / double(t.count[i]));
    }
    line.append(", wait from +%.1f to +%.1f; flip of frame - 2 +%.1f", double(t.began) / 1000.0 / n,
                double(t.done) / 1000.0 / n, t.flipCount ? double(t.flip) / 1000.0 / t.flipCount : 0.0);
}

// Render thread, at each log line.
void logQuery(uint32_t frames)
{
    QueryStats q;
    uint32_t allocs, allocUs, allocMax, shownFrames, shownLate, shownMax;
    const char* allocMaxName;
    {
        LwLockGuard guard(s_timelineLock);
        q = s_query;
        s_query = QueryStats{};
        allocs = s_blockAllocs;
        allocUs = s_blockAllocUs;
        allocMax = s_blockAllocMax;
        allocMaxName = s_blockAllocMaxName;
        s_blockAllocs = s_blockAllocUs = s_blockAllocMax = 0;
        shownFrames = s_shownFrames;
        shownLate = s_shownLate;
        shownMax = s_shownMax;
        s_shownFrames = s_shownLate = s_shownMax = 0;
    }
    Line line;
    line.append("perf: gpu query: %u waits, %u done, %.2f ms/frame | waited frames, ms after their submit:", q.waits,
                q.done, frames ? msPerFrame(q.us, frames) : 0.0);
    if (q.waits)
    {
        appendWait(line, q.all, q.waits);
        line.append(" (kicked before it in %u) | worst %.1f ms, frame %u:", q.all.gated, double(q.worst.us) / 1000.0,
                    q.worst.frame);
        appendWait(line, q.worst, 1);
        line.append(", memory blocks %u in %.1f ms during it", q.worst.blocks, double(q.worst.blockUs) / 1000.0);
    }
    line.append(" | memory blocks %u in %.1f ms (max %.1f %s) | shown %u frames, %u held over their vblanks (max %u)",
                allocs, double(allocUs) / 1000.0, double(allocMax) / 1000.0, allocMaxName, shownFrames, shownLate,
                shownMax);
    logInfo("%s", line.text);
}

}

void frameMoment(uint32_t frame, FrameMoment moment)
{
    if (!enabled() || !frame)
        return;
    const uint32_t time = now();
    LwLockGuard guard(s_timelineLock);
    FrameMoments& m = s_moments[frame % TimelineFrames];
    if (m.frame != frame)
    {
        m = FrameMoments{};
        m.frame = frame;
    }
    m.at[moment] = time;
}

void queryWait(uint32_t frame, uint32_t startUs, uint32_t endUs)
{
    if (!enabled() || !frame)
        return;
    LwLockGuard guard(s_timelineLock);
    const FrameMoments& m = s_moments[frame % TimelineFrames];
    if (m.frame != frame || !m.at[MomentSubmit])
        return;
    const FrameMoments* flip = frame > 2 && s_moments[(frame - 2) % TimelineFrames].frame == frame - 2
                             ? &s_moments[(frame - 2) % TimelineFrames] : nullptr;
    ++s_query.waits;
    s_query.us += endUs - startUs;
    if (m.at[MomentRenderStart] && int32_t(m.at[MomentRenderStart] - m.at[MomentSubmit]) > 0)
        s_queryRenderLate = std::max(s_queryRenderLate, m.at[MomentRenderStart] - m.at[MomentSubmit]);
    else if (!m.at[MomentRenderStart] && int32_t(endUs - m.at[MomentSubmit]) > 0)
        s_queryRenderLate = std::max(s_queryRenderLate, endUs - m.at[MomentSubmit]);
    addWait(s_query.all, m, flip, startUs, endUs);
    if (endUs - startUs >= s_query.worst.us)
    {
        s_query.worst = WaitTimeline{};
        addWait(s_query.worst, m, flip, startUs, endUs);
    }
}

uint32_t takeQueryRenderLate()
{
    if (!enabled())
        return 0;
    LwLockGuard guard(s_timelineLock);
    const uint32_t late = s_queryRenderLate;
    s_queryRenderLate = 0;
    return late;
}

uint32_t takePresentsOver50()
{
    return s_presentsOver50.exchange(0, std::memory_order_relaxed);
}

void queryDone()
{
    if (!enabled())
        return;
    LwLockGuard guard(s_timelineLock);
    ++s_query.done;
}

void memoryBlock(const char* name, uint32_t startUs, uint32_t microseconds)
{
    if (!enabled())
        return;
    LwLockGuard guard(s_timelineLock);
    s_blocks[s_blockNext] = MemoryBlock{ name, startUs, microseconds ? microseconds : 1 };
    s_blockNext = (s_blockNext + 1) % RecentBlocks;
    ++s_blockAllocs;
    s_blockAllocUs += microseconds;
    if (microseconds >= s_blockAllocMax)
    {
        s_blockAllocMax = microseconds;
        s_blockAllocMaxName = name;
    }
}

void frameShown(uint32_t vcount, uint32_t vblanks)
{
    if (!enabled())
        return;
    LwLockGuard guard(s_timelineLock);
    if (s_shownVcount)
    {
        const uint32_t held = uint16_t(vcount - s_shownVcount); // the vblank count is 16 bits
        ++s_shownFrames;
        if (held > s_shownVblanks)
            ++s_shownLate;
        s_shownMax = std::max(s_shownMax, held);
    }
    s_shownVcount = vcount;
    s_shownVblanks = vblanks;
}

bool framePresented(uint32_t drawCalls, uint32_t triangles)
{
    const FrameObserver observer = s_frameObserver.load(std::memory_order_acquire);
    if (!enabled())
    {
        if (observer)
            observer(now());
        return false;
    }
    ++s_frames;
    s_drawCalls += drawCalls;
    s_triangles += triangles;
    if (triangles > s_peakTriangles)
        s_peakTriangles = triangles;
    const uint32_t time = now();
    if (s_lastPresent && time - s_lastPresent > s_frameMax)
        s_frameMax = time - s_lastPresent;
    if (s_lastPresent && time - s_lastPresent > 50000)
        s_presentsOver50.fetch_add(1, std::memory_order_relaxed);
    s_lastPresent = time;
    if (observer)
        observer(time);
    const uint32_t elapsed = time - s_intervalStart;
    if (elapsed < LogIntervalUs)
        return false;

    uint32_t sums[CounterCount];
    for (int i = 0; i < CounterCount; ++i)
        sums[i] = s_counters[i].exchange(0, std::memory_order_relaxed);
    const uint32_t frames = s_frames;
    const double frame = msPerFrame(elapsed, frames);
    const double wait = msPerFrame(sums[SlotWait], frames);
    const double gil = msPerFrame(sums[GilWait], frames);
    const double game = frame > wait + gil ? frame - wait - gil : 0.0;
    const uint32_t preempts = s_preemptCount.exchange(0, std::memory_order_relaxed);
    const uint32_t preemptSum = s_preemptSum.exchange(0, std::memory_order_relaxed);
    const uint32_t preemptMax = s_preemptMax.exchange(0, std::memory_order_relaxed);
    const uint32_t gpuBusyCount = s_gpuBusyCount.exchange(0, std::memory_order_relaxed);
    const uint32_t gpuBusySum = s_gpuBusySum.exchange(0, std::memory_order_relaxed);
    // This thread's lines go to the log writer, so the render thread takes the next frame at once.
    const LogDefer deferred;
    Line line;
    line.append("perf: %.1f fps | frame %.1f ms (max %.1f) = game %.1f (preempted %.1f) + wait %.1f (fence %.1f) + gil "
                "%.1f | render %.1f (queue %.1f) | gpu %.1f flip %.1f busy %.1f (%u%%) | %u calls %u tris (peak %u)"
                " | preempt %.0f/s wait %.2f max %.1f ms",
                double(frames) * 1000000.0 / double(elapsed), frame, double(s_frameMax) / 1000.0, game,
                msPerFrame(sums[Preempted], frames), wait,
                msPerFrame(sums[FenceWait], frames), gil,
                msPerFrame(sums[Render], frames), msPerFrame(sums[QueueWait], frames),
                msPerFrame(sums[GpuLatency], frames), msPerFrame(sums[FlipWait], frames),
                gpuBusyCount ? msPerFrame(gpuBusySum, gpuBusyCount) : 0.0, gpuBusyCount * 100 / frames,
                s_drawCalls / frames, s_triangles / frames, s_peakTriangles,
                double(preempts) * 1000000.0 / double(elapsed), preempts ? msPerFrame(preemptSum, preempts) : 0.0,
                double(preemptMax) / 1000.0);
    appendLists(line);
    logInfo("%s", line.text);
    logQuery(frames);
    logBlocking(elapsed, frames);
    logAudio(frames);
    if (Reporter reporter = s_reporter.load(std::memory_order_acquire))
        reporter(elapsed);
    s_intervalStart = time;
    s_frames = 0;
    s_frameMax = 0;
    s_drawCalls = 0;
    s_triangles = 0;
    s_peakTriangles = 0;
    return true;
}

void setReporter(Reporter reporter)
{
    s_reporter.store(reporter, std::memory_order_release);
}

void setFrameObserver(FrameObserver observer)
{
    s_frameObserver.store(observer, std::memory_order_release);
}

}}
