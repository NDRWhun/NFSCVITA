#ifndef NFSC_SECTIONS_H_
#define NFSC_SECTIONS_H_

// Native visible section lookups (sections.cpp).

#include <native.h>
#include <recomp.h>

namespace nfsc { namespace sections {

// VisibleSectionManager::FindClosestBoundary (0x7a03e0): natively (boundary_native), compared (shadow_boundary) or
// translated; the caller holds the game state lock.
void findClosestBoundary(win32::WinApplication* app, x86::CPU& cpu);
// The native body; the port check's entry.
void findClosestBoundaryNative(win32::WinApplication* app, x86::CPU& cpu);
// The benchmark summary lines of section_copy and shadow_boundary.
void logShadow();

// Game thread, as an overlapped display call starts: copies the order of the boundary and drivable section lists for
// the display thread (section_copy).
void copyForDisplay();
// section_copy_late=1: the copy is taken by the game thread just after the display thread has been started, before the
// game thread runs any guest code; until it is taken the display thread waits for it before it uses the copy or takes
// the game state lock (beginLateCopy before the start, copyForDisplay after it).
bool lateCopy();
void beginLateCopy();
// Display thread: waits while a late copy is being taken.
void waitCopy();
// perf_log: the display thread's waits for a late copy since the last call (count, microseconds).
void takeCopyWaits(uint32_t& count, uint32_t& microseconds);
// Game thread, once that call has ended: the display thread's moves to the front of the lists, in order, on the lists.
void replayDisplayMoves();
// VisibleSectionManager::FindDrivableSection(bVector3) (0x7a3290) on the display thread of an overlapped call, on the
// copied lists without the game state lock; false (nothing done) elsewhere.
bool findDrivableOnCopy(win32::WinApplication* app, x86::CPU& cpu);

} }

#endif
