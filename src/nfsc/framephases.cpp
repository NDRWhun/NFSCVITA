#include "framephases.h"
#include "display.h"
#include "overlap.h"
#include "sections.h"
#include "solids.h"

#include <native.h>
#include <recomp.h>
#include <platform/layers.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sync.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>

namespace nfsc
{

// Translated bodies of the timed guest functions.
void sub_72eba0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_72e0f0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_72e460_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_72e350_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7275a0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_72e5b0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_729770_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_730cb0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_79afa0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7d1c40_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_72bc30_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_74e350_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7103c0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_714db0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7300d0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_750c30_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_750d40_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a4ec0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7dcd20_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6adcc0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6b4760_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_557f30_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_69ede0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_6b5d30_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_699320_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55c240_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55eed0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55c830_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55dd60_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7473a0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_560400_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55f6c0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55dfc0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55ebd0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55cd60_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_55caa0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_76ada0_guest(win32::WinApplication* app, x86::CPU& cpu);
// A car environment map face (envmap.cpp): the translated body or its kept-face replacement.
void envmapFace(win32::WinApplication* app, x86::CPU& cpu);

namespace phases
{

namespace
{

const uint32_t SlowUs = 33400;
const uint32_t LineUs = 5000000;
const int Worst = 3;

// Display call parts: the 3D frame (inclusive) and the passes inside it, the front end/HUD layer, the GPU query wait.
// After them, parts inside those (inclusive, any pass): scenery culling, world models, list sorting, the 3D frame's
// set-up calls, the HUD layer's 2D call and light flare pools.
enum DisplayPart { Frame3d, Reflection, EnvFace, Mirror, Depth, MainView, Post, Hud, GpuQuery, SceneryCull,
                   WorldModels, ListSort, PreDisplay, Setup1, Setup2, Hud2d, HudFlares, FeLock, DisplayPartCount };
const char* const s_displayNames[DisplayPartCount] = {
    "3d", "reflection", "envmap", "mirror", "depth", "main", "post", "hud", "gpuquery", "scenerycull",
    "worldmodels", "listsort", "predisplay", "setup7103c0", "setup714db0", "hud7300d0", "hudflares", "felock" };
// Game frame parts; the loading parts nest (inclusive): resource file service (decompression and its chunks),
// queued file callbacks (section loads and their chunks), chunk loads, table fix-ups, decompression, file reads.
enum GamePart { Sim, Updates, Events, World, FrontEnd, Loading, Barrier, FileService, FileCallbacks, Chunks, FixUps,
                Decompress, FileReads, Direct3d, GamePartCount };
const char* const s_gameNames[GamePartCount] = {
    "sim", "updates", "events", "world", "frontend", "loading", "barrier", "fileservice", "filecallbacks", "chunks",
    "fixups", "decompress", "filereads", "d3d" };

// Direct3D call time of the game thread by shim over the interval (while a display call overlaps).
const int DeviceShims = 16;
const char* s_deviceName[DeviceShims];
uint32_t s_deviceUs[DeviceShims];
uint32_t s_deviceCount[DeviceShims];
// Parts that sit inside others and are left out of the frame's sum.
bool nested(int part)
{
    return part == Barrier || part >= FileService;
}

// Inside the solid list and texture pack loaders (inclusive, game thread), over the interval.
enum LoaderPart { SolidHeaders, Solids, SolidNotify, ConnectSolid, FixTextureTable, LightMaterial, PackHeaders,
                  AssignTextures, CreateTexture, TextureNotify, SolidTextureNotify, TextureAnims, VramData,
                  LoaderPartCount };
const char* const s_loaderNames[LoaderPartCount] = {
    "solidheaders", "solids", "solidnotify", "connectsolid", "fixtexturetable", "lightmaterial", "packheaders",
    "assigntextures", "createtexture", "texturenotify", "solidtexturenotify", "textureanims", "vramdata" };
uint32_t s_loaderUs[LoaderPartCount];
uint32_t s_loaderCount[LoaderPartCount];

// Chunk load time by chunk id over the interval (game thread only).
const int ChunkIds = 32;
uint32_t s_chunkId[ChunkIds];
uint32_t s_chunkUs[ChunkIds];
uint32_t s_chunkCount[ChunkIds];

// Sim steps per game frame: frames by step count over the interval (the last bucket: that many or more).
const int StepBuckets = 9;
uint32_t s_stepFrames[StepBuckets];
// Game thread's waits for a running display call before the frame's barrier over the interval, by guest return
// address; frames that had one and the time they waited.
const int EarlySites = 16;
uint32_t s_earlySite[EarlySites];
uint32_t s_earlyCount[EarlySites];
uint32_t s_earlyUs[EarlySites];
uint32_t s_earlyFrames = 0;
uint32_t s_earlyFrameUs = 0;

// The serial part over the interval (game thread only): frames, their totals (all, with an early barrier), the parts,
// barriers passed in its regions by site, and the display thread's front end waits (under s_lock).
const char* const s_serialNames[SerialPartCount] = {
    "events", "releases", "frees", "sections", "anim", "world", "render", "camera", "post", "filecallbacks",
    "frontend", "start" };
uint32_t s_serialFrames = 0, s_serialUs = 0, s_serialEarlyFrames = 0, s_serialEarlyUs = 0, s_serialMaxUs = 0;
uint32_t s_serialParts[SerialPartCount];
const int RegionSites = 16;
uint32_t s_regionSite[RegionCount][RegionSites];
uint32_t s_regionCount[RegionCount][RegionSites];
uint32_t s_flushEndUs = 0;
// The hand-over around the frame's first wait over the interval (game thread): waits, the display thread's start
// latency; waits begun before the call ended, their wake-up after the call's end and their relock; waits begun after
// it (the game thread later than the display call) and by how much; relocks with the lock held by another thread.
uint32_t s_handoffs = 0, s_goUs = 0, s_goMaxUs = 0, s_waited = 0, s_wakeUs = 0, s_wakeMaxUs = 0, s_relockUs = 0;
uint32_t s_relockMaxUs = 0, s_lateFrames = 0, s_lateUs = 0, s_lockTaken = 0, s_lockTakenUs = 0;
// Display call starts after a serial part over the interval: their periods and the length of the calls before them.
uint32_t s_periods = 0, s_periodUs = 0, s_periodCallUs = 0;
// Set from the end of a frame's first wait for the display call until the next display call starts: parts outside a
// serial part (frames without a display call beside them) are not counted.
bool s_serialArmed = false;
uint32_t s_feWaits = 0, s_feWaitUs = 0, s_feWaitMaxUs = 0, s_feTimeouts = 0;
// The serial part's loading pieces over the interval (game thread only): runs, their total and longest, holds.
const char* const s_loadNames[LoadPieceCount] = { "service", "callbacks", "nongame", "steps", "forced" };
uint32_t s_loadRuns[LoadPieceCount], s_loadUs[LoadPieceCount], s_loadMaxUs[LoadPieceCount], s_loadHolds[LoadPieceCount];
// serial_detail: the deferred updates' callees over the interval and in the current frame, the frame's update count,
// and the interval's frame whose callees took longest.
const char* const s_deferredNames[DeferredPartCount] = {
    "animscene", "animprops", "timestep", "ice", "bodies", "effects", "surfaces", "smackables", "animplayer",
    "emitters", "vehicles", "fragments", "cameraai", "cameras" };
uint32_t s_deferredParts[DeferredPartCount];
uint32_t s_deferredFrame[DeferredPartCount];
uint32_t s_deferredWorst[DeferredPartCount];
uint32_t s_deferredFrames = 0, s_deferredUpdates = 0, s_deferredFrameUpdates = 0;
uint32_t s_deferredWorstUs = 0, s_deferredWorstUpdates = 0;
// serial_detail: functions inside the deferred updates over the interval (time and calls).
const char* const s_vehicleNames[VehiclePartCount] = {
    "parts", "buildmatrix", "steering", "tires", "tireworld", "tirefx", "tireskids", "roadnoise", "body", "engine",
    "rendermatrix", "effects", "acideffects", "particlehits", "cameramovers" };
uint32_t s_vehicleUs[VehiclePartCount];
uint32_t s_vehicleCalls[VehiclePartCount];

struct DisplayRecord
{
    uint32_t total = 0;
    uint32_t parts[DisplayPartCount] = {};
    uint32_t renderLate = 0;    // the waited frame's render start after its submit (gpu query wait)
};

// The over-50 census: classes, the interval's counts and period time per class (game thread).
enum Over50Class { O50Query, O50QueryRenderLate, O50FeLock, O50FrontEnd, O50Envmap, O50Main, O50DisplayOther,
                   O50Early, O50SerialLoad, O50Serial, O50Updates, O50Loading, O50SimCatchUp, O50Sim, O50GameOther,
                   O50ClassCount };
const char* const s_over50Names[O50ClassCount] = {
    "display gpu query", "display gpu query render late", "display front end lock", "display front end",
    "display envmap", "display main", "display other", "game early barrier", "game serial loading", "game serial",
    "game updates", "game window loading", "game sim catch-up", "game sim", "game other" };
const uint32_t Over50Us = 50000;
uint32_t s_over50Count[O50ClassCount];
uint32_t s_over50Us[O50ClassCount];
uint32_t s_over50Max[O50ClassCount];
uint32_t s_periodCount = 0;
// Set as a display call starts (game thread): the period before it, the last call's record, the serial part, its
// loading pieces and how late the game thread reached its barrier after the call had ended.
uint32_t s_periodPendingUs = 0;
DisplayRecord s_periodCall;
uint32_t s_frameSerialUs = 0, s_periodLoadUs = 0, s_periodLateUs = 0;
// The current frame's serial loading pieces and lateness (game thread).
uint32_t s_frameLoadUs = 0, s_frameLateUs = 0;

struct GameRecord
{
    uint32_t total = 0;
    uint32_t parts[GamePartCount] = {};
    uint32_t steps = 0;
    uint32_t earlySite = 0;
};

// The current frame's parts (each array written by its own thread), sim steps and first early barrier.
uint32_t s_display[DisplayPartCount];
uint32_t s_game[GamePartCount];
uint32_t s_steps = 0;
uint32_t s_frameEarlySite = 0;
uint32_t s_frameEarlyUs = 0;

// The interval's counts and worst frames; the display side under the lock.
pf::LwMutex s_lock("frame_phases");
uint32_t s_displayFrames = 0, s_displaySlow = 0;
DisplayRecord s_displayWorst[Worst];
DisplayRecord s_lastCall;
uint32_t s_gameFrames = 0, s_gameSlow = 0;
GameRecord s_gameWorst[Worst];
uint32_t s_lineStart = 0;

template< typename R >
void keepWorst(R (&worst)[Worst], const R& record)
{
    int lowest = 0;
    for (int i = 1; i < Worst; ++i)
    {
        if (worst[i].total < worst[lowest].total)
            lowest = i;
    }
    if (record.total > worst[lowest].total)
        worst[lowest] = record;
}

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

double ms(uint32_t us)
{
    return double(us) / 1000.0;
}

uint32_t over(uint32_t value, uint32_t base)
{
    return value > base ? value - base : 0;
}

// Game thread, at the end of the game frame whose MainLoop started the display call that ended a period over 50 ms:
// the class of that period (see framephases.h).
Over50Class over50Class(const DisplayRecord& call, const GameRecord& game, uint32_t serialUs, uint32_t serialLoadUs,
                        uint32_t lateUs)
{
    // Display-led: a long call that the game thread waited for (it reached its barrier before the call ended, or
    // less than 5 ms after).
    if (call.total >= 40000 && lateUs < 5000)
    {
        // The call's part with the largest excess over its ordinary length.
        const uint32_t feLock = call.parts[FeLock];
        const uint32_t hud = over(call.parts[Hud], feLock);
        const uint32_t excess[] = { over(call.parts[GpuQuery], 3000), over(feLock, 500), over(hud, 4000),
                                    over(call.parts[EnvFace], 2000), over(call.parts[MainView], 16000),
                                    over(call.total, call.parts[GpuQuery] + call.parts[Hud] + call.parts[EnvFace] +
                                         call.parts[MainView] + 12000) };
        const Over50Class classes[] = { O50Query, O50FeLock, O50FrontEnd, O50Envmap, O50Main, O50DisplayOther };
        int best = 0;
        for (int i = 1; i < 6; ++i)
        {
            if (excess[i] > excess[best])
                best = i;
        }
        if (classes[best] == O50Query && call.renderLate > 15000)
            return O50QueryRenderLate;
        return classes[best];
    }
    if (game.earlySite && game.parts[Barrier] >= 10000)
        return O50Early;
    // Game-led: the serial part's loading pieces (section activation steps, deferred service and file callbacks,
    // ServiceNonGameState), the rest of the serial part, the deferred updates, and, when the game thread reached its
    // barrier after the call had ended, the loading in its window, its sim (catch-up with 3+ steps) or the rest.
    const uint32_t load = std::max(game.parts[Loading], game.parts[FileCallbacks] + game.parts[FileService]);
    const uint32_t windowLoad = over(load, serialLoadUs);
    // The sim flush holds the file callbacks it runs and its barrier waits.
    const uint32_t sim = over(game.parts[Sim], game.parts[Barrier] + game.parts[FileCallbacks]);
    const uint32_t counted = load + game.parts[Sim] + game.parts[Updates] + game.parts[FrontEnd] + game.parts[World] +
                             game.parts[Events];
    const uint32_t values[] = { serialLoadUs, over(serialUs, serialLoadUs + game.parts[Updates] + 4000),
                                game.parts[Updates], windowLoad, sim, over(game.total, counted) };
    int best = 0;
    for (int i = 1; i < 6; ++i)
    {
        if (values[i] > values[best])
            best = i;
    }
    switch (best)
    {
    case 0: return O50SerialLoad;
    case 1: return O50Serial;
    case 2: return O50Updates;
    case 3: return O50Loading;
    case 4: return game.steps >= 3 ? O50SimCatchUp : O50Sim;
    default: return O50GameOther;
    }
}

// Game thread: the serial part's line (per frame: total, frames with an early barrier, max, parts, barriers passed in
// its regions by site, the display thread's waits for FEManager::Update).
void logSerial(char* text, size_t size)
{
    uint32_t feWaits, feWaitUs, feWaitMaxUs, feTimeouts;
    {
        pf::LwLockGuard guard(s_lock);
        feWaits = s_feWaits;
        feWaitUs = s_feWaitUs;
        feWaitMaxUs = s_feWaitMaxUs;
        feTimeouts = s_feTimeouts;
        s_feWaits = s_feWaitUs = s_feWaitMaxUs = s_feTimeouts = 0;
    }
    size_t length = 0;
    if (s_serialFrames)
    {
        const uint32_t clean = s_serialFrames - s_serialEarlyFrames;
        appendf(text, size, length, "perf: serial %u frames: %.2f ms/frame (without early barriers %.2f, %u with "
                "%.2f), max %.1f =", unsigned(s_serialFrames), ms(s_serialUs) / s_serialFrames,
                clean ? ms(s_serialUs - s_serialEarlyUs) / clean : 0.0, unsigned(s_serialEarlyFrames),
                s_serialEarlyFrames ? ms(s_serialEarlyUs) / s_serialEarlyFrames : 0.0, ms(s_serialMaxUs));
        for (int p = 0; p < SerialPartCount; ++p)
            appendf(text, size, length, " %s %.2f", s_serialNames[p], ms(s_serialParts[p]) / s_serialFrames);
    }
    for (int r = RegionPost; r < RegionCount; ++r)
    {
        for (int n = 0; n < 6; ++n)
        {
            int best = -1;
            for (int i = 0; i < RegionSites; ++i)
            {
                if (s_regionCount[r][i] && (best < 0 || s_regionCount[r][i] > s_regionCount[r][best]))
                    best = i;
            }
            if (best < 0)
                break;
            appendf(text, size, length, "%s 0x%08x %u", n ? "," : (r == RegionPost ? " | barriers passed: post" :
                    " | barriers passed: frontend"), unsigned(s_regionSite[r][best]),
                    unsigned(s_regionCount[r][best]));
            s_regionCount[r][best] = 0;
        }
        std::fill(s_regionSite[r], s_regionSite[r] + RegionSites, 0u);
        std::fill(s_regionCount[r], s_regionCount[r] + RegionSites, 0u);
    }
    if (feWaits || feTimeouts)
        appendf(text, size, length, " | front end waits %u in %.1f ms (max %.2f), %u ran out", unsigned(feWaits),
                ms(feWaitUs), ms(feWaitMaxUs), unsigned(feTimeouts));
    if (s_handoffs)
    {
        uint32_t copyWaits, copyWaitUs;
        sections::takeCopyWaits(copyWaits, copyWaitUs);
        appendf(text, size, length, " | handoff %u: go %.2f ms (max %.2f), waited %u: wake %.2f (max %.2f) relock %.2f "
                "(max %.2f, lock taken %u: %.2f), late %u by %.2f ms, copy waits %u in %.2f ms", unsigned(s_handoffs),
                ms(s_goUs) / s_handoffs, ms(s_goMaxUs), unsigned(s_waited), s_waited ? ms(s_wakeUs) / s_waited : 0.0,
                ms(s_wakeMaxUs), ms(s_relockUs) / s_handoffs, ms(s_relockMaxUs), unsigned(s_lockTaken),
                s_lockTaken ? ms(s_lockTakenUs) / s_lockTaken : 0.0, unsigned(s_lateFrames),
                s_lateFrames ? ms(s_lateUs) / s_lateFrames : 0.0, unsigned(copyWaits), ms(copyWaitUs));
        // Per frame over the interval: period = call + go + wake + relock + late + serial (+ rest, unaccounted).
        if (s_periods)
        {
            const double period = ms(s_periodUs) / s_periods;
            const double call = ms(s_periodCallUs) / s_periods;
            const double go = ms(s_goUs) / s_handoffs;
            const double wake = ms(s_wakeUs) / s_handoffs;
            const double relock = ms(s_relockUs) / s_handoffs;
            const double late = ms(s_lateUs) / s_handoffs;
            const double serialMs = s_serialFrames ? ms(s_serialUs) / s_serialFrames : 0.0;
            appendf(text, size, length, "; period %.2f = call %.2f + go %.2f + wake %.2f + relock %.2f + late %.2f + "
                    "serial %.2f + rest %.2f", period, call, go, wake, relock, late, serialMs,
                    period - call - go - wake - relock - late - serialMs);
        }
        s_handoffs = s_goUs = s_goMaxUs = s_waited = s_wakeUs = s_wakeMaxUs = s_relockUs = s_relockMaxUs = 0;
        s_lateFrames = s_lateUs = s_lockTaken = s_lockTakenUs = 0;
        s_periods = s_periodUs = s_periodCallUs = 0;
    }
    bool loadShown = false;
    for (int p = 0; p < LoadPieceCount; ++p)
    {
        if (!s_loadRuns[p] && !s_loadHolds[p])
            continue;
        appendf(text, size, length, "%s %s %u in %.1f ms (max %.1f)", loadShown ? "," : " | loading:", s_loadNames[p],
                unsigned(s_loadRuns[p]), ms(s_loadUs[p]), ms(s_loadMaxUs[p]));
        if (s_loadHolds[p])
            appendf(text, size, length, " held %u", unsigned(s_loadHolds[p]));
        loadShown = true;
    }
    std::fill(s_loadRuns, s_loadRuns + LoadPieceCount, 0u);
    std::fill(s_loadUs, s_loadUs + LoadPieceCount, 0u);
    std::fill(s_loadMaxUs, s_loadMaxUs + LoadPieceCount, 0u);
    std::fill(s_loadHolds, s_loadHolds + LoadPieceCount, 0u);
    s_serialFrames = s_serialUs = s_serialEarlyFrames = s_serialEarlyUs = s_serialMaxUs = 0;
    std::fill(s_serialParts, s_serialParts + SerialPartCount, 0u);
    if (length)
        pf::logInfo("%s", text);
    if (!s_deferredFrames)
        return;
    length = 0;
    appendf(text, size, length, "perf: deferred %u frames, %.2f updates/frame:", unsigned(s_deferredFrames),
            double(s_deferredUpdates) / s_deferredFrames);
    for (int p = 0; p < DeferredPartCount; ++p)
        appendf(text, size, length, " %s %.2f", s_deferredNames[p], ms(s_deferredParts[p]) / s_deferredFrames);
    appendf(text, size, length, " | max %.2f (%u updates) =", ms(s_deferredWorstUs), unsigned(s_deferredWorstUpdates));
    for (int p = 0; p < DeferredPartCount; ++p)
        appendf(text, size, length, " %s %.2f", s_deferredNames[p], ms(s_deferredWorst[p]));
    pf::logInfo("%s", text);
    length = 0;
    appendf(text, size, length, "perf: vehicle parts %u frames (ms/calls per frame):", unsigned(s_deferredFrames));
    for (int p = 0; p < VehiclePartCount; ++p)
        appendf(text, size, length, " %s %.2f/%.1f", s_vehicleNames[p], ms(s_vehicleUs[p]) / s_deferredFrames,
                double(s_vehicleCalls[p]) / s_deferredFrames);
    pf::logInfo("%s", text);
    std::fill(s_vehicleUs, s_vehicleUs + VehiclePartCount, 0u);
    std::fill(s_vehicleCalls, s_vehicleCalls + VehiclePartCount, 0u);
    s_deferredFrames = s_deferredUpdates = s_deferredWorstUs = s_deferredWorstUpdates = 0;
    std::fill(s_deferredParts, s_deferredParts + DeferredPartCount, 0u);
    std::fill(s_deferredWorst, s_deferredWorst + DeferredPartCount, 0u);
}

// Game thread: one line per interval.
void logLine()
{
    DisplayRecord display[Worst];
    uint32_t displayFrames, displaySlow;
    {
        pf::LwLockGuard guard(s_lock);
        std::copy(s_displayWorst, s_displayWorst + Worst, display);
        displayFrames = s_displayFrames;
        displaySlow = s_displaySlow;
        s_displayFrames = s_displaySlow = 0;
        std::fill(s_displayWorst, s_displayWorst + Worst, DisplayRecord());
    }
    char text[1600];
    size_t length = 0;
    appendf(text, sizeof(text), length, "perf: slow frames: display %u of %u, game %u of %u |", displaySlow,
            displayFrames, s_gameSlow, s_gameFrames);
    std::sort(display, display + Worst, [](const DisplayRecord& a, const DisplayRecord& b) { return a.total > b.total; });
    for (const DisplayRecord& r : display)
    {
        if (!r.total)
            break;
        uint32_t passes = 0;
        for (int p = Reflection; p <= Post; ++p)
            passes += r.parts[p];
        const uint32_t inner = r.parts[Frame3d] > passes ? r.parts[Frame3d] - passes : 0;
        const uint32_t counted = r.parts[Frame3d] + r.parts[Hud] + r.parts[GpuQuery];
        appendf(text, sizeof(text), length, " display %.1f =", ms(r.total));
        for (int p = Reflection; p <= Post; ++p)
        {
            if (r.parts[p])
                appendf(text, sizeof(text), length, " %s %.1f", s_displayNames[p], ms(r.parts[p]));
        }
        appendf(text, sizeof(text), length, " 3d-other %.1f hud %.1f gpuquery %.1f rest %.1f (inside:", ms(inner),
                ms(r.parts[Hud]), ms(r.parts[GpuQuery]), ms(r.total > counted ? r.total - counted : 0));
        for (int p = SceneryCull; p < DisplayPartCount; ++p)
        {
            if (r.parts[p] >= 100)
                appendf(text, sizeof(text), length, " %s %.1f", s_displayNames[p], ms(r.parts[p]));
        }
        appendf(text, sizeof(text), length, ");");
    }
    std::sort(s_gameWorst, s_gameWorst + Worst, [](const GameRecord& a, const GameRecord& b) { return a.total > b.total; });
    for (const GameRecord& r : s_gameWorst)
    {
        if (!r.total)
            break;
        uint32_t counted = 0;
        appendf(text, sizeof(text), length, " game %.1f (%u steps", ms(r.total), unsigned(r.steps));
        if (r.earlySite)
            appendf(text, sizeof(text), length, ", early 0x%08x", unsigned(r.earlySite));
        appendf(text, sizeof(text), length, ") =");
        for (int p = 0; p < GamePartCount; ++p)
        {
            if (!nested(p))
                counted += r.parts[p];
            if (r.parts[p])
                appendf(text, sizeof(text), length, " %s %.1f", s_gameNames[p], ms(r.parts[p]));
        }
        appendf(text, sizeof(text), length, " rest %.1f;", ms(r.total > counted ? r.total - counted : 0));
    }
    appendf(text, sizeof(text), length, " | steps per frame:");
    for (int s = 0; s < StepBuckets; ++s)
    {
        if (s_stepFrames[s])
            appendf(text, sizeof(text), length, " %d%s %u", s, s == StepBuckets - 1 ? "+" : "", unsigned(s_stepFrames[s]));
    }
    std::fill(s_stepFrames, s_stepFrames + StepBuckets, 0u);
    appendf(text, sizeof(text), length, " | early barriers in %u frames, %.1f ms waited", unsigned(s_earlyFrames),
            ms(s_earlyFrameUs));
    for (int n = 0; n < 5; ++n)
    {
        int best = -1;
        for (int i = 0; i < EarlySites; ++i)
        {
            if (s_earlyCount[i] && (best < 0 || s_earlyUs[i] > s_earlyUs[best]))
                best = i;
        }
        if (best < 0)
            break;
        appendf(text, sizeof(text), length, "%s 0x%08x %u in %.1f ms", n ? "," : ":", unsigned(s_earlySite[best]),
                unsigned(s_earlyCount[best]), ms(s_earlyUs[best]));
        s_earlyCount[best] = 0;
    }
    std::fill(s_earlySite, s_earlySite + EarlySites, 0u);
    std::fill(s_earlyCount, s_earlyCount + EarlySites, 0u);
    std::fill(s_earlyUs, s_earlyUs + EarlySites, 0u);
    s_earlyFrames = s_earlyFrameUs = 0;
    pf::logInfo("%s", text);
    // The chunk ids that took longest to load over the interval.
    length = 0;
    text[0] = 0;
    for (int n = 0; n < 6; ++n)
    {
        int best = -1;
        for (int i = 0; i < ChunkIds; ++i)
        {
            if (s_chunkUs[i] && (best < 0 || s_chunkUs[i] > s_chunkUs[best]))
                best = i;
        }
        if (best < 0)
            break;
        appendf(text, sizeof(text), length, "%s chunk 0x%08x %u in %.1f ms", n ? "," : "perf: chunk loads:",
                unsigned(s_chunkId[best]), unsigned(s_chunkCount[best]), ms(s_chunkUs[best]));
        s_chunkUs[best] = 0;
    }
    std::fill(s_chunkId, s_chunkId + ChunkIds, 0u);
    std::fill(s_chunkUs, s_chunkUs + ChunkIds, 0u);
    std::fill(s_chunkCount, s_chunkCount + ChunkIds, 0u);
    // The game thread's Direct3D calls that took longest.
    for (int n = 0; n < 5; ++n)
    {
        int best = -1;
        for (int i = 0; i < DeviceShims; ++i)
        {
            if (s_deviceUs[i] && (best < 0 || s_deviceUs[i] > s_deviceUs[best]))
                best = i;
        }
        if (best < 0)
            break;
        appendf(text, sizeof(text), length, "%s %s %u in %.1f ms", n ? "," : (length ? " | game d3d:" :
                "perf: chunk loads: none | game d3d:"), s_deviceName[best], unsigned(s_deviceCount[best]),
                ms(s_deviceUs[best]));
        s_deviceUs[best] = 0;
    }
    std::fill(s_deviceName, s_deviceName + DeviceShims, nullptr);
    std::fill(s_deviceUs, s_deviceUs + DeviceShims, 0u);
    std::fill(s_deviceCount, s_deviceCount + DeviceShims, 0u);
    if (length)
        pf::logInfo("%s", text);
    length = 0;
    for (int p = 0; p < LoaderPartCount; ++p)
    {
        if (s_loaderCount[p])
            appendf(text, sizeof(text), length, "%s %s %u in %.1f ms", length ? "," : "perf: chunk loaders:",
                    s_loaderNames[p], unsigned(s_loaderCount[p]), ms(s_loaderUs[p]));
    }
    std::fill(s_loaderUs, s_loaderUs + LoaderPartCount, 0u);
    std::fill(s_loaderCount, s_loaderCount + LoaderPartCount, 0u);
    // The Direct3D layer's texture calls of any thread (creation, lock, unlock with conversion and upload).
    static const char* const textureNames[pf::perf::TextureCallCount] = { "d3dcreate", "d3dlock", "d3dunlock" };
    uint32_t textureCounts[pf::perf::TextureCallCount];
    uint32_t textureUs[pf::perf::TextureCallCount];
    pf::perf::takeTextureCalls(textureCounts, textureUs);
    for (int c = 0; c < pf::perf::TextureCallCount; ++c)
    {
        if (textureCounts[c])
            appendf(text, sizeof(text), length, "%s %s %u in %.1f ms", length ? "," : "perf: chunk loaders:",
                    textureNames[c], unsigned(textureCounts[c]), ms(textureUs[c]));
    }
    if (length)
        pf::logInfo("%s", text);
    // The over-50 census of the interval.
    length = 0;
    uint32_t periods = 0;
    for (int c = 0; c < O50ClassCount; ++c)
        periods += s_over50Count[c];
    appendf(text, sizeof(text), length, "perf: over 50: %u of %u periods (presents over 50 ms %u)", unsigned(periods),
            unsigned(s_periodCount), unsigned(pf::perf::takePresentsOver50()));
    s_periodCount = 0;
    bool shown = false;
    for (int c = 0; c < O50ClassCount; ++c)
    {
        if (!s_over50Count[c])
            continue;
        appendf(text, sizeof(text), length, "%s %s %u in %.1f ms (max %.1f)", shown ? "," : " |", s_over50Names[c],
                unsigned(s_over50Count[c]), ms(s_over50Us[c]), ms(s_over50Max[c]));
        shown = true;
    }
    pf::logInfo("%s", text);
    std::fill(s_over50Count, s_over50Count + O50ClassCount, 0u);
    std::fill(s_over50Us, s_over50Us + O50ClassCount, 0u);
    std::fill(s_over50Max, s_over50Max + O50ClassCount, 0u);
    logSerial(text, sizeof(text));
    s_gameFrames = s_gameSlow = 0;
    std::fill(s_gameWorst, s_gameWorst + Worst, GameRecord());
}

void addDisplay(DisplayPart part, uint32_t us)
{
    s_display[part] += us;
}

void addGame(GamePart part, uint32_t us)
{
    s_game[part] += us;
}

void addLoader(LoaderPart part, uint32_t us)
{
    s_loaderUs[part] += us;
    ++s_loaderCount[part];
}

void addChunk(uint32_t id, uint32_t us)
{
    for (int i = 0; i < ChunkIds; ++i)
    {
        if (s_chunkId[i] == id || (!s_chunkId[i] && !s_chunkUs[i]))
        {
            s_chunkId[i] = id;
            s_chunkUs[i] += us;
            ++s_chunkCount[i];
            return;
        }
    }
}

}

void textureCreation(uint32_t microseconds)
{
    addLoader(CreateTexture, microseconds);
}

void displayDone(uint32_t microseconds)
{
    if (!pf::perf::enabled())
        return;
    DisplayRecord record;
    record.total = microseconds;
    s_display[GpuQuery] = pf::perf::takeDisplayFrameWait(pf::perf::DisplayGpu);
    record.renderLate = pf::perf::takeQueryRenderLate();
    std::copy(s_display, s_display + DisplayPartCount, record.parts);
    std::fill(s_display, s_display + DisplayPartCount, 0u);
    pf::LwLockGuard guard(s_lock);
    s_lastCall = record;
    ++s_displayFrames;
    if (microseconds > SlowUs)
    {
        ++s_displaySlow;
        keepWorst(s_displayWorst, record);
    }
}

void gameDone(uint32_t microseconds)
{
    if (!pf::perf::enabled())
        return;
    GameRecord record;
    record.total = microseconds;
    std::copy(s_game, s_game + GamePartCount, record.parts);
    std::fill(s_game, s_game + GamePartCount, 0u);
    record.steps = s_steps;
    record.earlySite = s_frameEarlySite;
    ++s_stepFrames[std::min<uint32_t>(s_steps, StepBuckets - 1)];
    if (s_frameEarlySite)
    {
        ++s_earlyFrames;
        s_earlyFrameUs += s_frameEarlyUs;
    }
    s_steps = 0;
    s_frameEarlySite = 0;
    s_frameEarlyUs = 0;
    ++s_gameFrames;
    if (microseconds > SlowUs)
    {
        ++s_gameSlow;
        keepWorst(s_gameWorst, record);
    }
    if (s_periodPendingUs > Over50Us)
    {
        const Over50Class c = over50Class(s_periodCall, record, s_frameSerialUs, s_periodLoadUs, s_periodLateUs);
        ++s_over50Count[c];
        s_over50Us[c] += s_periodPendingUs;
        s_over50Max[c] = std::max(s_over50Max[c], s_periodPendingUs);
    }
    s_periodPendingUs = 0;
    s_frameSerialUs = s_periodLoadUs = s_periodLateUs = 0;
    const uint32_t now = pf::perf::now();
    if (!s_lineStart)
        s_lineStart = now;
    if (now - s_lineStart >= LineUs)
    {
        s_lineStart = now;
        // The lines go to the log writer, so the game thread (holding the execution lock, which the
        // display thread's FEngine::Render waits for) never waits for the memory card here.
        const pf::LogDefer deferred;
        logLine();
    }
}

void gameDevice(const char* shim, uint32_t microseconds)
{
    if (!pf::perf::enabled())
        return;
    addGame(Direct3d, microseconds);
    for (int i = 0; i < DeviceShims; ++i)
    {
        if (s_deviceName[i] == shim || !s_deviceName[i])
        {
            s_deviceName[i] = shim;
            s_deviceUs[i] += microseconds;
            ++s_deviceCount[i];
            return;
        }
    }
}

void earlyBarrier(uint32_t site, uint32_t microseconds)
{
    if (!pf::perf::enabled())
        return;
    if (!s_frameEarlySite)
        s_frameEarlySite = site;
    s_frameEarlyUs += microseconds;
    for (int i = 0; i < EarlySites; ++i)
    {
        if (s_earlySite[i] == site || !s_earlyCount[i])
        {
            if (!s_earlyCount[i])
                s_earlyUs[i] = 0;
            s_earlySite[i] = site;
            s_earlyUs[i] += microseconds;
            ++s_earlyCount[i];
            return;
        }
    }
}

void serialArm()
{
    s_serialArmed = pf::perf::enabled();
}

void serial(SerialPart part, uint32_t microseconds)
{
    if (s_serialArmed)
        s_serialParts[part] += microseconds;
}

void serialTotal(uint32_t microseconds, bool early)
{
    if (!s_serialArmed)
        return;
    s_serialArmed = false;
    s_frameSerialUs = microseconds;
    ++s_serialFrames;
    s_serialUs += microseconds;
    s_serialMaxUs = std::max(s_serialMaxUs, microseconds);
    if (early)
    {
        ++s_serialEarlyFrames;
        s_serialEarlyUs += microseconds;
    }
    if (!s_deferredFrameUpdates)
        return;
    uint32_t frameUs = 0;
    for (int p = 0; p < DeferredPartCount; ++p)
    {
        s_deferredParts[p] += s_deferredFrame[p];
        frameUs += s_deferredFrame[p];
    }
    ++s_deferredFrames;
    s_deferredUpdates += s_deferredFrameUpdates;
    if (frameUs >= s_deferredWorstUs)
    {
        s_deferredWorstUs = frameUs;
        s_deferredWorstUpdates = s_deferredFrameUpdates;
        std::copy(s_deferredFrame, s_deferredFrame + DeferredPartCount, s_deferredWorst);
    }
    std::fill(s_deferredFrame, s_deferredFrame + DeferredPartCount, 0u);
    s_deferredFrameUpdates = 0;
}

void deferred(DeferredPart part, uint32_t microseconds)
{
    if (s_serialArmed)
        s_deferredFrame[part] += microseconds;
}

void vehiclePart(VehiclePart part, uint32_t microseconds)
{
    if (!s_serialArmed)
        return;
    s_vehicleUs[part] += microseconds;
    ++s_vehicleCalls[part];
}

void deferredUpdate()
{
    if (s_serialArmed)
        ++s_deferredFrameUpdates;
}

void handoff(uint32_t goUs, uint32_t doneAt, uint32_t waitAt, uint32_t wokeAt, uint32_t lockedAt, bool lockTaken)
{
    ++s_handoffs;
    s_goUs += goUs;
    s_goMaxUs = std::max(s_goMaxUs, goUs);
    const uint32_t relock = lockedAt - wokeAt;
    s_relockUs += relock;
    s_relockMaxUs = std::max(s_relockMaxUs, relock);
    if (lockTaken)
    {
        ++s_lockTaken;
        s_lockTakenUs += relock;
    }
    // Signed: the call ended before the wait began (the game thread was the later one).
    if (int32_t(waitAt - doneAt) >= 0)
    {
        ++s_lateFrames;
        s_lateUs += waitAt - doneAt;
        s_frameLateUs = waitAt - doneAt;
        return;
    }
    const uint32_t wake = int32_t(wokeAt - doneAt) > 0 ? wokeAt - doneAt : 0;
    ++s_waited;
    s_wakeUs += wake;
    s_wakeMaxUs = std::max(s_wakeMaxUs, wake);
}

void period(uint32_t periodUs, uint32_t callUs)
{
    ++s_periods;
    ++s_periodCount;
    s_periodUs += periodUs;
    s_periodCallUs += callUs;
    s_periodPendingUs = periodUs;
    s_periodLoadUs = s_frameLoadUs;
    s_periodLateUs = s_frameLateUs;
    s_frameLoadUs = s_frameLateUs = 0;
    pf::LwLockGuard guard(s_lock);
    s_periodCall = s_lastCall;
}

void frontEndLock(uint32_t microseconds)
{
    addDisplay(FeLock, microseconds);
}

void serialBarrier(SerialRegion region, uint32_t site)
{
    if (!pf::perf::enabled() || region <= RegionNone || region >= RegionCount)
        return;
    for (int i = 0; i < RegionSites; ++i)
    {
        if (s_regionSite[region][i] == site || !s_regionCount[region][i])
        {
            s_regionSite[region][i] = site;
            ++s_regionCount[region][i];
            return;
        }
    }
}

void firstFlushEnd()
{
    s_flushEndUs = pf::perf::enabled() ? pf::perf::now() : 0;
}

void frontEndEntry()
{
    if (s_flushEndUs && pf::perf::enabled())
        serial(SerialPost, pf::perf::now() - s_flushEndUs);
    s_flushEndUs = 0;
}

void frontEndWait(uint32_t microseconds, bool timedOut)
{
    if (!pf::perf::enabled())
        return;
    pf::LwLockGuard guard(s_lock);
    ++s_feWaits;
    s_feWaitUs += microseconds;
    s_feWaitMaxUs = std::max(s_feWaitMaxUs, microseconds);
    s_feTimeouts += timedOut;
}

void loadPiece(LoadPiece piece, uint32_t microseconds)
{
    if (!pf::perf::enabled() || piece >= LoadPieceCount)
        return;
    // The serial part's pieces (a rest run at once may also come in the game thread's window, or inside a callback).
    if (piece != LoadForced)
        s_frameLoadUs += microseconds;
    ++s_loadRuns[piece];
    s_loadUs[piece] += microseconds;
    s_loadMaxUs[piece] = std::max(s_loadMaxUs[piece], microseconds);
}

void loadHeld(LoadPiece piece)
{
    if (pf::perf::enabled() && piece < LoadPieceCount)
        ++s_loadHolds[piece];
}

void sim(uint32_t microseconds) { addGame(Sim, microseconds); }
void updates(uint32_t microseconds) { addGame(Updates, microseconds); }
void barrier(uint32_t microseconds) { addGame(Barrier, microseconds); }
void frontEnd(uint32_t microseconds) { addGame(FrontEnd, microseconds); }
void loading(uint32_t microseconds) { addGame(Loading, microseconds); }

}

namespace native
{

#define NFSC_DISPLAY_TIMED(address, part)                                                       \
    void sub_##address(win32::WinApplication* app, x86::CPU& cpu)                               \
    {                                                                                           \
        if (!pf::perf::enabled())                                                               \
        {                                                                                       \
            sub_##address##_guest(app, cpu);                                                    \
            return;                                                                             \
        }                                                                                       \
        const uint32_t start = pf::perf::now();                                                 \
        sub_##address##_guest(app, cpu);                                                        \
        phases::addDisplay(phases::part, pf::perf::now() - start);                              \
    }

// A display pass, also tagged for fx_profile.
#define NFSC_DISPLAY_PASS(address, part, pass)                                                  \
    void sub_##address(win32::WinApplication* app, x86::CPU& cpu)                               \
    {                                                                                           \
        const pf::layers::PassScope tag(pf::layers::pass);                                      \
        if (!pf::perf::enabled())                                                               \
        {                                                                                       \
            sub_##address##_guest(app, cpu);                                                    \
            return;                                                                             \
        }                                                                                       \
        const uint32_t start = pf::perf::now();                                                 \
        sub_##address##_guest(app, cpu);                                                        \
        phases::addDisplay(phases::part, pf::perf::now() - start);                              \
    }

#define NFSC_GAME_TIMED(address, part)                                                          \
    void sub_##address(win32::WinApplication* app, x86::CPU& cpu)                               \
    {                                                                                           \
        if (!pf::perf::enabled())                                                               \
        {                                                                                       \
            sub_##address##_guest(app, cpu);                                                    \
            return;                                                                             \
        }                                                                                       \
        const uint32_t start = pf::perf::now();                                                 \
        sub_##address##_guest(app, cpu);                                                        \
        phases::addGame(phases::part, pf::perf::now() - start);                                 \
    }

// The 3D frame and its passes: road reflection, a car environment map face, mirror/PIP views, the motion blur depth
// pass, the main view, the post chain; the front end/HUD layer.
NFSC_DISPLAY_TIMED(72eba0, Frame3d)
NFSC_DISPLAY_PASS(72e0f0, Reflection, PassReflection)
// A car environment map face: drawn by the game, or replayed from the kept faces or left as it is (envmap.cpp).
void sub_72e460(win32::WinApplication* app, x86::CPU& cpu)
{
    const pf::layers::PassScope tag(pf::layers::PassEnvmap);
    if (!pf::perf::enabled())
    {
        envmapFace(app, cpu);
        return;
    }
    const uint32_t start = pf::perf::now();
    envmapFace(app, cpu);
    phases::addDisplay(phases::EnvFace, pf::perf::now() - start);
}
NFSC_DISPLAY_PASS(72e350, Mirror, PassMirror)
NFSC_DISPLAY_PASS(7275a0, Depth, PassDepth)
NFSC_DISPLAY_PASS(72e5b0, MainView, PassMain)
NFSC_DISPLAY_PASS(729770, Post, PassPost)
// The front end/HUD layer; while display calls run beside the game thread, after MainLoop's FEManager::Update of the
// call's frame.
void sub_730cb0(win32::WinApplication* app, x86::CPU& cpu)
{
    const pf::layers::PassScope tag(pf::layers::PassHud);
    display::waitFrontEnd(cpu);
    if (!pf::perf::enabled())
    {
        sub_730cb0_guest(app, cpu);
        return;
    }
    const uint32_t start = pf::perf::now();
    sub_730cb0_guest(app, cpu);
    phases::addDisplay(phases::Hud, pf::perf::now() - start);
}
// GrandSceneryCullInfo::StuffScenery, WorldModel::Render, the draw list sort, Render::PreDisplay, two set-up calls of
// the 3D frame, the HUD layer's 2D call and its two light flare pool calls.
NFSC_DISPLAY_TIMED(79afa0, SceneryCull)
NFSC_DISPLAY_TIMED(7d1c40, WorldModels)
NFSC_DISPLAY_TIMED(72bc30, ListSort)
NFSC_DISPLAY_TIMED(74e350, PreDisplay)
NFSC_DISPLAY_TIMED(7103c0, Setup1)
NFSC_DISPLAY_TIMED(714db0, Setup2)
NFSC_DISPLAY_TIMED(7300d0, Hud2d)
NFSC_DISPLAY_TIMED(750c30, HudFlares)
NFSC_DISPLAY_TIMED(750d40, HudFlares)
// emProcessAllEvents, World_Service.
NFSC_GAME_TIMED(7a4ec0, Events)
NFSC_GAME_TIMED(7dcd20, World)
// Loading: ResourceFile service (decompress, load its chunks), queued file callbacks, eFixUpTables, LZDecompress,
// StartQueuedFileReading.
NFSC_GAME_TIMED(6adcc0, FileService)

// CheckQueuedFileCallbacks: after the display overlap's barrier when a finished file's callback runs.
void sub_6b4760(win32::WinApplication* app, x86::CPU& cpu)
{
    if (overlap::beforeQueuedFileCallbacks(app, cpu))
    {
        cpu.esp += 4;
        return;
    }
    if (!pf::perf::enabled())
    {
        sub_6b4760_guest(app, cpu);
        return;
    }
    const uint32_t start = pf::perf::now();
    sub_6b4760_guest(app, cpu);
    phases::addGame(phases::FileCallbacks, pf::perf::now() - start);
}
NFSC_GAME_TIMED(557f30, FixUps)
NFSC_GAME_TIMED(69ede0, Decompress)
NFSC_GAME_TIMED(6b5d30, FileReads)

#define NFSC_LOADER_TIMED(address, part)                                                        \
    void sub_##address(win32::WinApplication* app, x86::CPU& cpu)                               \
    {                                                                                           \
        if (!pf::perf::enabled() || display::onDisplayThread(cpu))                              \
        {                                                                                       \
            sub_##address##_guest(app, cpu);                                                    \
            return;                                                                             \
        }                                                                                       \
        const uint32_t start = pf::perf::now();                                                 \
        sub_##address##_guest(app, cpu);                                                        \
        phases::addLoader(phases::part, pf::perf::now() - start);                               \
    }

// Solid lists: InternalLoaderSolidHeaderChunks, InternalLoaderSolidChunks, eModel::ConnectSolid,
// eSolid::FixTextureTable, elGetLightMaterial (NotifySolidLoader below).
NFSC_LOADER_TIMED(55c240, SolidHeaders)
NFSC_LOADER_TIMED(55eed0, Solids)
// eModel::ConnectSolid also runs outside chunk loads (eModel::Init for cars and props): after the display overlap's
// barrier, since it changes a model the display call may be drawing.
void sub_55c830(win32::WinApplication* app, x86::CPU& cpu)
{
    display::barrier(app, cpu);
    if (!pf::perf::enabled() || display::onDisplayThread(cpu))
    {
        sub_55c830_guest(app, cpu);
        return;
    }
    const uint32_t start = pf::perf::now();
    sub_55c830_guest(app, cpu);
    phases::addLoader(phases::ConnectSolid, pf::perf::now() - start);
}
NFSC_LOADER_TIMED(55dd60, FixTextureTable)
NFSC_LOADER_TIMED(7473a0, LightMaterial)
// Texture packs: InternalLoadTexturePackHeaderChunks, TexturePack::AssignTextureData (the texture creation is the
// rest of it), eTexture::NotifyTexturePackLoading, eSolidNotifyTextureLoading, InitTextureAnimations,
// InternalLoadVRAMDataChunks.
NFSC_LOADER_TIMED(560400, PackHeaders)
NFSC_LOADER_TIMED(55f6c0, AssignTextures)
NFSC_LOADER_TIMED(55dfc0, TextureNotify)
NFSC_LOADER_TIMED(55ebd0, SolidTextureNotify)
NFSC_LOADER_TIMED(55cd60, TextureAnims)
NFSC_LOADER_TIMED(55caa0, VramData)

#undef NFSC_LOADER_TIMED

// NotifySolidLoader (solids.cpp), timed.
void sub_55dc20(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!pf::perf::enabled() || display::onDisplayThread(cpu))
    {
        solids::notifySolidLoader(app, cpu);
        return;
    }
    const uint32_t start = pf::perf::now();
    solids::notifySolidLoader(app, cpu);
    phases::addLoader(phases::SolidNotify, pf::perf::now() - start);
}

// One chunk's load (cdecl: chunk), timed by chunk id.
void sub_699320(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!pf::perf::enabled())
    {
        sub_699320_guest(app, cpu);
        return;
    }
    const uint32_t id = rc::ld32(rc::ld32(cpu.esp + 4));
    const uint32_t start = pf::perf::now();
    sub_699320_guest(app, cpu);
    const uint32_t spent = pf::perf::now() - start;
    phases::addGame(phases::Chunks, spent);
    phases::addChunk(id, spent);
}

// The start of one 60 Hz sim step (the step event's body posts the step's own events), counted per frame.
void sub_76ada0(win32::WinApplication* app, x86::CPU& cpu)
{
    ++phases::s_steps;
    sub_76ada0_guest(app, cpu);
}

#undef NFSC_DISPLAY_TIMED
#undef NFSC_DISPLAY_PASS
#undef NFSC_GAME_TIMED

}
}
