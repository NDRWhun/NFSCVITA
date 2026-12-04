#ifndef NFSC_FRAMEPHASES_H_
#define NFSC_FRAMEPHASES_H_

// perf_log: where the slow frames' time went. The display call's passes and the game thread's frame parts are timed
// per frame; frames whose display call or game thread (its waits for the display call excluded) take over 33.4 ms
// are kept, and every 5 s one line gives how many there were and the worst three of each with their breakdown.
// The line also gives the frames by sim step count and the early barriers by site (a site outside the game's code is
// replaced by the first code address above it on the stack, marked with 0x80000000). Further lines give chunk loads by
// id, the game thread's Direct3D calls, the solid/texture pack loaders' parts and the serial part of the frame.

#include <cstdint>

namespace nfsc { namespace phases {

// Display thread, after each display call: its length.
void displayDone(uint32_t microseconds);
// Game thread, after each MainLoop frame: its length without the waits for the display call.
void gameDone(uint32_t microseconds);
// Game thread: the frame's sim flush, deferred updates and barrier wait.
void sim(uint32_t microseconds);
void updates(uint32_t microseconds);
void barrier(uint32_t microseconds);
void frontEnd(uint32_t microseconds);
void loading(uint32_t microseconds);
// Game thread: one texture creation from a TextureInfo (0x725c80), for the chunk loaders' line.
void textureCreation(uint32_t microseconds);
// Game thread (or another thread than the display's): one Direct3D call of a display overlap, by its shim name.
void gameDevice(const char* shim, uint32_t microseconds);
// Game thread: a wait for a running display call before the frame's barrier (early barrier), by the guest return
// address on top of the waiting code's stack, and its length.
void earlyBarrier(uint32_t site, uint32_t microseconds);

// The serial part of a race frame: from the end of the game thread's first wait for the display call in a frame to
// the start of the next display call. Its parts per frame on one line every 5 s: the barrier's drain (display thread
// events, Direct3D releases, frees, section list moves and check), the deferred sim updates by kind, MainLoop's calls
// between its first flush and FEManager::Update, the deferred file callbacks, FEManager::Update and the display call's
// start (section list copy); and the barriers that game code there passes with no display call running (they would
// wait if a display call ran beside that code), by site.
enum SerialPart { SerialEvents, SerialReleases, SerialFrees, SerialSections, SerialAnim, SerialWorld, SerialRender,
                  SerialCamera, SerialPost, SerialFileCallbacks, SerialFrontEnd, SerialStart, SerialPartCount };
enum SerialRegion { RegionNone, RegionPost, RegionFrontEnd, RegionCount };
// Game thread at the end of the frame's first wait for the display call: the serial part begins.
void serialArm();
void serial(SerialPart part, uint32_t microseconds);
// Game thread as a display call starts: the serial part before it; early: the frame had an early barrier.
void serialTotal(uint32_t microseconds, bool early);
// Game thread at the end of the frame's first wait for the display call (perf::now times): the display thread's start
// latency (from the game thread's start of the call to its first instruction on the display thread), when the call
// ended, when the wait began, when the game thread woke from it and when it held the execution lock again, and whether
// another thread held that lock as it woke. On the serial line as `handoff`.
void handoff(uint32_t goUs, uint32_t doneAt, uint32_t waitAt, uint32_t wokeAt, uint32_t lockedAt, bool lockTaken);
// Game thread as a display call starts after a serial part: the time since the last call's start (period) and that
// call's length on the display thread. On the handoff part: period = call + go + wake + relock + late + serial, so
// the line accounts for the whole display-to-display interval.
void period(uint32_t periodUs, uint32_t callUs);
// Display thread: FEngine::Render's wait for the execution lock on a call beside the game thread (inside `hud`).
void frontEndLock(uint32_t microseconds);
// The over-50 census (perf_log, `perf: over 50` line every 5 s): each display-to-display period over 50 ms is put in
// one class by what made it long. Display-led (the call before it took >= 40 ms and the game thread reached its barrier
// less than 5 ms after it ended): the call's part with the largest excess (gpu query wait, split by whether the waited
// frame's render start came > 15 ms after its submit; the front end layer's execution lock wait; the rest of the front
// end layer; the car environment map faces; the main view; other). Otherwise game-led: an early barrier that
// serialised the frame, or the largest of the serial part's loading pieces, the rest of the serial part, the deferred
// updates, the loading beside the display call, the sim (3+ steps = catch-up) and the rest.
// The line also gives the presented frames over 50 ms of the interval (the benchmark's measure) for comparison.
// Game thread: a barrier passed with no display call running, in a region of the serial part.
void serialBarrier(SerialRegion region, uint32_t site);
// Game thread: MainLoop's first flush has ended (its barrier and updates) / its FEManager::Update begins: the time
// between is SerialPost.
void firstFlushEnd();
void frontEndEntry();
// The display thread's waits for FEManager::Update at FEngine::Render, and the waits that ran out.
void frontEndWait(uint32_t microseconds, bool timedOut);
// Game thread: the loading work of the serial part by piece (MainLoop's resource service, its queued file callbacks and
// TrackStreamer::ServiceNonGameState left for the barrier, the steps of a track section activation run in the frame,
// and the remaining steps run at once because game code needed the activation finished): one that ran and its
// length, or one held over to the next frame while an activation is unfinished. On the serial line.
enum LoadPiece { LoadService, LoadCallbacks, LoadNonGame, LoadSteps, LoadForced, LoadPieceCount };
void loadPiece(LoadPiece piece, uint32_t microseconds);
void loadHeld(LoadPiece piece);

// serial_detail=1: the deferred sim updates' callees in the serial part, on a line of their own every 5 s (ms per frame
// over the interval, then the split of the frame whose updates took longest, with its update count).
enum DeferredPart { DeferredAnimScene, DeferredAnimProps, DeferredTimestep, DeferredIce, DeferredBodies,
                    DeferredEffects, DeferredSurfaces, DeferredSmackables, DeferredAnimPlayer, DeferredEmitters,
                    DeferredVehicles, DeferredFragments, DeferredCameraAi, DeferredCameras, DeferredPartCount };
void deferred(DeferredPart part, uint32_t microseconds);
// One deferred update replayed (counted with serial_detail).
void deferredUpdate();
// serial_detail=1: functions inside the deferred vehicle, emitter and camera updates, timed and counted, on a
// `perf: vehicle parts` line after the deferred one (ms and calls per frame). Tire world, fx and skids are parts of
// tires; acid effects (every effect's update, from the emitter system and the cars) and particle hits (world hit
// tests of spawned particles, inside acid effects) cross the vehicles and emitters parts.
enum VehiclePart { VehicleParts, VehicleBuildMatrix, VehicleSteering, VehicleTires, VehicleTireWorld, VehicleTireFx,
                   VehicleTireSkids, VehicleRoadNoise, VehicleBody, VehicleEngine, VehicleRenderMatrix,
                   VehicleEffects, VehicleAcidEffects, VehicleParticleHits, VehicleCameraMovers, VehiclePartCount };
void vehiclePart(VehiclePart part, uint32_t microseconds);

}}

#endif
