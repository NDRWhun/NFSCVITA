#ifndef NFSC_OVERLAP_H_
#define NFSC_OVERLAP_H_

// What a display call running beside the game thread (display_overlap) needs from the rest of the port: work that
// waits for the barrier, and per-call state of the display thread.

#include <lib/winapp.h>

namespace nfsc { namespace overlap {

// Game thread, holding the execution lock, as a display call starts beside it (gamestate.cpp): before the display
// thread is started, and just after it (section_copy_late takes the section list copy there).
void starting();
void started();
// Game thread at the barrier, after the display call: its events go to their queues (overlap.cpp), then the deferred
// frees run.
void drain(win32::WinApplication* app, x86::CPU& cpu);

// Frees asked for while a display call runs beside the game thread wait for the barrier (allocators.cpp). True when
// the heap block's free was queued.
bool deferHeapFree(x86::reg32 block, const x86::CPU& cpu);
void drainFrees(win32::WinApplication* app, x86::CPU& cpu);
// Whether a heap free of a block of that bMalloc pool is waiting for the barrier.
bool heapFreesPending(x86::reg32 pool);
// Game thread: heap frees of the pool's blocks it asks for run at once from here on (-1: none again).
void immediateFrees(int pool);

// Game thread, before CheckQueuedFileCallbacks: waits for a running display call when the first finished queued file
// has its callback to run (section, stream pack and car loads). With file_callback_defer, in MainLoop's
// ServiceResourceLoading it returns true instead: the callbacks are skipped and run at the frame's barrier.
bool beforeQueuedFileCallbacks(win32::WinApplication* app, x86::CPU& cpu);
// Game thread at MainLoop's barrier before FEManager::Update: MainLoop's resource service left for it
// (resource_service_defer), then the queued file callbacks skipped this frame; with load_budget_ms either may be held
// over to the next frame.
void deferredFileCallbacks(win32::WinApplication* app, x86::CPU& cpu);
// Game thread: loading work of the frame's serial part (load_budget_ms counts it from the frame's barrier).
void loadingWork(uint32_t microseconds);

// Reads effect_lock: particle effects created and destroyed beside a running display call wait only while the display
// call renders the particles, instead of for its end.
void configure();
// True on a thread other than the display thread while it changes an effect under the effects lock.
bool insideEffectChange(const x86::CPU& cpu);

}}

#endif
