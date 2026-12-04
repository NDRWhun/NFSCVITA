#include <platform/layers.h>

#include <platform/config.h>
#include <platform/cores.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sync.h>

#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <vector>

namespace pf { namespace layers {

#ifndef NFSC_PLAYTEST
bool g_on = false;
bool g_passTags = false;
#endif
std::atomic<uint8_t> g_layer{LayerGame};
std::atomic<uint8_t> g_pass{PassOther};
std::atomic<uint16_t> g_shim{0};
std::atomic<uint32_t> g_counts[CountCount];

namespace
{

const uint32_t LineUs = 5000000;

const char* const s_layerNames[LayerCount] = {
    "game", "flush", "flushguest", "runset", "runcommit", "rundraw", "runbegin", "fxset", "fxcommit", "fxbegin",
    "devstate", "devdraw", "devother", "d3dx", "crt", "hold" };
const char* const s_passNames[PassCount] = {
    "other", "reflection", "envmap", "mirror", "depth", "main", "post", "hud" };
const char* const s_countNames[CountCount] = {
    "compact draws", "native draws", "device draws", "run commits", "run scans", "run ops", "run uploads",
    "fx commits", "fx scans", "fx ops", "fx uploads", "fx begins", "fx saved", "fx sets", "fx sets same",
    "fx sets skipped", "constants", "constant registers", "shims", "d3dx direct" };

uint32_t s_periodUs = 250;
// Set from a display call's start to its end; the display thread's id.
std::atomic<bool> s_inCall{false};
std::atomic<int> s_displayThread{0};
// Display calls and their wall time since the last line.
std::atomic<uint32_t> s_calls{0};
std::atomic<uint32_t> s_callUs{0};
// Shim names and the display thread's calls by shim.
const char* const* s_shimNames = nullptr;
uint32_t s_shimCount = 0;
std::atomic<uint32_t>* s_shimCalls = nullptr;

// Sampler thread only.
uint32_t s_samples[PassCount][LayerCount];
uint32_t s_waiting = 0;         // in a call, the display thread not running
std::vector<uint32_t> s_shimSamples;

void appendf(char* text, size_t size, size_t& length, const char* format, ...) __attribute__((format(printf, 4, 5)));

void appendf(char* text, size_t size, size_t& length, const char* format, ...)
{
    if (length >= size)
        return;
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(text + length, size - length, format, args);
    va_end(args);
    if (n > 0)
        length += size_t(n);
}

uint32_t take(std::atomic<uint32_t>& value)
{
    return value.exchange(0, std::memory_order_relaxed);
}

// The interval's lines: layers, passes, shims and counts per display call.
void report()
{
    const uint32_t calls = take(s_calls);
    const uint32_t callUs = take(s_callUs);
    uint32_t counts[CountCount];
    for (int c = 0; c < CountCount; ++c)
        counts[c] = take(g_counts[c]);
    uint32_t layerSamples[LayerCount] = {};
    uint32_t passSamples[PassCount] = {};
    uint32_t running = 0;
    for (int p = 0; p < PassCount; ++p)
        for (int l = 0; l < LayerCount; ++l)
        {
            layerSamples[l] += s_samples[p][l];
            passSamples[p] += s_samples[p][l];
            running += s_samples[p][l];
        }
    const uint32_t total = running + s_waiting;
    if (!calls || !total)
    {
        std::fill(&s_samples[0][0], &s_samples[0][0] + PassCount * LayerCount, 0u);
        s_waiting = 0;
        std::fill(s_shimSamples.begin(), s_shimSamples.end(), 0u);
        return;
    }
    // ms per display call of n samples: their share of the samples taken in calls times the calls' wall time.
    const double perSample = double(callUs) / 1000.0 / double(calls) / double(total);
    char text[1600];
    size_t length = 0;
    appendf(text, sizeof(text), length, "perf: fx layers: %u calls, %u samples, call %.2f ms = running %.2f + not "
            "running %.2f |", unsigned(calls), unsigned(total), double(callUs) / 1000.0 / calls, running * perSample,
            s_waiting * perSample);
    for (int l = 0; l < LayerCount; ++l)
        appendf(text, sizeof(text), length, " %s %.2f", s_layerNames[l], layerSamples[l] * perSample);
    pf::logInfo("%s", text);
    length = 0;
    appendf(text, sizeof(text), length, "perf: fx passes:");
    for (int p = 0; p < PassCount; ++p)
    {
        if (!passSamples[p])
            continue;
        appendf(text, sizeof(text), length, " %s %.2f (", s_passNames[p], passSamples[p] * perSample);
        // The pass's four largest layers.
        uint32_t shown[LayerCount] = {};
        for (int n = 0; n < 4; ++n)
        {
            int best = -1;
            for (int l = 0; l < LayerCount; ++l)
            {
                if (!shown[l] && s_samples[p][l] && (best < 0 || s_samples[p][l] > s_samples[p][best]))
                    best = l;
            }
            if (best < 0)
                break;
            shown[best] = 1;
            appendf(text, sizeof(text), length, "%s%s %.2f", n ? " " : "", s_layerNames[best],
                    s_samples[p][best] * perSample);
        }
        appendf(text, sizeof(text), length, ");");
    }
    pf::logInfo("%s", text);
    length = 0;
    appendf(text, sizeof(text), length, "perf: fx shims (ms, calls per display call):");
    for (int n = 0; n < 16; ++n)
    {
        int best = -1;
        for (uint32_t i = 1; i < s_shimSamples.size(); ++i)
        {
            if (s_shimSamples[i] && (best < 0 || s_shimSamples[i] > s_shimSamples[size_t(best)]))
                best = int(i);
        }
        if (best < 0)
            break;
        const uint32_t shimCalls = s_shimCalls ? take(s_shimCalls[best]) : 0;
        appendf(text, sizeof(text), length, " %s %.2f %.0f;", s_shimNames[best - 1],
                s_shimSamples[size_t(best)] * perSample, double(shimCalls) / calls);
        s_shimSamples[size_t(best)] = 0;
    }
    pf::logInfo("%s", text);
    length = 0;
    appendf(text, sizeof(text), length, "perf: fx counts per display call:");
    for (int c = 0; c < CountCount; ++c)
        appendf(text, sizeof(text), length, "%s %s %.1f", c ? "," : "", s_countNames[c], double(counts[c]) / calls);
    pf::logInfo("%s", text);
    std::fill(&s_samples[0][0], &s_samples[0][0] + PassCount * LayerCount, 0u);
    s_waiting = 0;
    std::fill(s_shimSamples.begin(), s_shimSamples.end(), 0u);
    for (uint32_t i = 0; s_shimCalls && i <= s_shimCount; ++i)
        s_shimCalls[i].store(0, std::memory_order_relaxed);
}

int sampler(void*)
{
    uint32_t lineStart = pf::perf::now();
    for (;;)
    {
        sceKernelDelayThread(s_periodUs);
        if (s_shimSamples.size() != s_shimCount + 1)
            s_shimSamples.assign(s_shimCount + 1, 0u);
        const int thread = s_displayThread.load(std::memory_order_relaxed);
        if (thread && s_inCall.load(std::memory_order_acquire))
        {
            SceKernelThreadInfo info;
            info.size = sizeof(info);
            const bool running = sceKernelGetThreadInfo(thread, &info) < 0 || info.status == SCE_THREAD_RUNNING;
            if (running)
            {
                const uint8_t layer = g_layer.load(std::memory_order_relaxed);
                const uint8_t pass = g_pass.load(std::memory_order_relaxed);
                ++s_samples[pass < PassCount ? pass : PassOther][layer < LayerCount ? layer : LayerGame];
                const uint16_t shim = g_shim.load(std::memory_order_relaxed);
                if (shim && shim < s_shimSamples.size())
                    ++s_shimSamples[shim];
            }
            else
            {
                ++s_waiting;
            }
        }
        const uint32_t now = pf::perf::now();
        if (now - lineStart >= LineUs)
        {
            lineStart = now;
            report();
        }
    }
    return 0;
}

}

void configure()
{
#ifndef NFSC_PLAYTEST
    g_on = pf::perf::enabled() && pf::Config::devBool("fx_profile", false);
    g_passTags = g_on || pf::Config::devBool("watchdog_crumbs", false);
#endif
    if (!g_on)
        return;
    s_periodUs = uint32_t(std::max(50, std::min(5000, pf::Config::devInt("fx_profile_us", 250))));
    int core = pf::Config::devInt("fx_profile_core", pf::cores::hasCore3() ? 3 : 1);
    if (core < 0 || core > 3 || (core == 3 && !pf::cores::hasCore3()))
        core = 1;
    for (std::atomic<uint32_t>& c : g_counts)
        c.store(0, std::memory_order_relaxed);
    pf::Thread* thread = new pf::Thread("fx_profile", &sampler, nullptr, pf::Thread::PriorityHigh, 64 * 1024,
                                        pf::Thread::Cpu0 << core);
    thread->start();
    pf::logInfo("perf: fx_profile samples the display thread's layers every %u us on core %d", unsigned(s_periodUs),
                core);
}

void setShims(const char* const* names, uint32_t count)
{
    if (!g_on || s_shimCalls)
        return;
    s_shimCalls = new std::atomic<uint32_t>[count + 1];
    for (uint32_t i = 0; i <= count; ++i)
        s_shimCalls[i].store(0, std::memory_order_relaxed);
    s_shimNames = names;
    s_shimCount = count;
}

void shimCalled(uint16_t shim)
{
    if (s_shimCalls && shim <= s_shimCount)
        s_shimCalls[shim].store(s_shimCalls[shim].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

void callStart()
{
    if (g_passTags)
        g_pass.store(PassOther, std::memory_order_relaxed);
    if (!g_on)
        return;
    if (!s_displayThread.load(std::memory_order_relaxed))
        s_displayThread.store(sceKernelGetThreadId(), std::memory_order_relaxed);
    g_layer.store(LayerGame, std::memory_order_relaxed);
    g_pass.store(PassOther, std::memory_order_relaxed);
    g_shim.store(0, std::memory_order_relaxed);
    s_inCall.store(true, std::memory_order_release);
}

void callEnd(uint32_t wallUs)
{
    if (!g_on)
        return;
    s_inCall.store(false, std::memory_order_release);
    s_calls.store(s_calls.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    s_callUs.store(s_callUs.load(std::memory_order_relaxed) + wallUs, std::memory_order_relaxed);
}

}}
