#ifndef NFSC_STREAMING_H_
#define NFSC_STREAMING_H_

// Track streaming: a section activation begun in MainLoop's loading runs in steps across frames; the streamer's memory
// use and the calls that make room in it are counted (streaming.cpp).

#include <lib/winapp.h>

#include <cstdint>

namespace nfsc { namespace streaming {

// Totals since start for the perf_log pool line (any thread).
struct Counters
{
    uint32_t unloads;       // least recently used sections unloaded to make room
    uint32_t unloadedKb;
    uint32_t jettisons;     // sections of the current streaming list thrown out to make room (0x7a2a90)
    uint32_t makeSpace;     // TrackStreamer::MakeSpaceInPool calls
    uint32_t trackPeakKb;   // most of the Track Streaming pool in use besides the car pool
};
Counters counters();

// Game thread at MainLoop's barrier before FEManager::Update, after the deferred resource service and file callbacks:
// MainLoop's TrackStreamer::ServiceNonGameState left for it.
void deferredNonGameState(win32::WinApplication* app, x86::CPU& cpu);

// A track section activation begun in MainLoop's loading runs in steps (one chunk load each) over the following frames'
// serial parts, up to 6 ms of steps per frame (StepBudgetUs).
// True while an activation is unfinished.
bool stepping();
// Game thread at MainLoop's FEManager::Update, after the barrier: the unfinished activation's next steps, within the
// frame's budget; the frame's budget ends with endSteps.
void continueSteps(win32::WinApplication* app, x86::CPU& cpu);
void endSteps();
// Game thread: game code that must see the activation finished (other chunk loads and unloads, memory decisions,
// loading waits) runs it to its end first, after the display overlap's barrier. Nothing within a step's own calls.
void finishSteps(win32::WinApplication* app, x86::CPU& cpu);
// Game thread: while MainLoop's resource service or its deferred file callbacks run.
void mainLoopLoading(bool on);

}}

#endif /* !NFSC_STREAMING_H_ */
