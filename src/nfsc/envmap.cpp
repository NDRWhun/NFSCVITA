// Car environment map: the cube faces the game draws each frame.
//
// The faces the game draws are kept (winapi/d3d9_envcache.h) and ReplayFaces faces a frame are replayed from what was
// kept, with the frame's view of the face: the face camera's view matrix (set every frame for
// all six faces by 0x7218a0) times the inverse of the view matrix of the face's last set-up, times that set-up's
// combined matrices (the projection does not change). The game draws (and the cache keeps anew) at most one face a
// frame: one without a kept copy, else the oldest one once the eye moved RecordMove metres from where it was kept or
// after RecordAge frames; all six on the frames that refresh the whole cube. If the replayed views cannot be trusted
// (the view check below), the game's faces are drawn again: envmap_faces=1 draws one face a frame in turn at every
// update rate; all six are drawn on the first race frame after the cube is created and after frames without it.

#include <lib/winapp.h>
#include <native.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <recomp.h>
#include <winapi/d3d9_direct.h>
#include <winapi/d3d9_envcache.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace nfsc
{

// Translated bodies of the overridden guest functions.
void sub_70de00_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7218a0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_72e460_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

namespace envcache = win32::d3d9::envcache;

const x86::reg32 FrameCount = 0x00AB0A78;      // frames drawn, counted at the end of each frame
const x86::reg32 GameState = 0x00A99BBC;       // 6 in a race: the only state whose frames draw the cube faces
const x86::reg32 RaceState = 6;
const x86::reg32 ViewActive = 0x0C;            // eView: drawn this frame (byte)
const x86::reg32 ViewId = 0x08;                // eView: its index in the view table
const x86::reg32 ViewCamera = 0x40;            // eView: its camera; the camera's first 16 floats: the view matrix
const x86::reg32 FaceViews = 0x00B4BA10;       // the six face eViews, 0x80 bytes apart
const x86::reg32 ViewTable = 0x00B47A90;       // per view id 0x1e0 bytes: eye +0x40, projection +0xc0, view +0x100,
                                               // combined +0x140, combined of flagged records +0x190
const x86::reg32 DeviceAddress = 0x00AB0ABC;   // the Direct3D device (guest COM pointer)
const uint32_t Faces = 6;
const uint32_t PendingFrames = 8;              // a capture not back after this many frames is given up
const uint32_t LineUs = 5000000;

int s_faces = -1;               // envmap_faces: 1 one face a frame, 0 the game's schedule
bool s_created = true;          // the cube was created since the last race frame
x86::reg32 s_lastFrame = 0;     // frame count of the last race frame

// Kept faces: replayed per race frame; drawn again by the game once the eye moved this many metres from where the
// face was kept, or after this many race frames; kept draws whose bounding sphere is farther than this many metres
// from the eye, or smaller than this many pixels of a face, are left out.
const uint32_t ReplayFaces = 3;
const float RecordMove = 30.0f;
const uint32_t RecordAge = 90;
const envcache::Filter KeepFilter = { 250.0f, 2.0f };

bool s_gpuFrame = false;        // this race frame's faces follow the plan below
bool s_gpuOff = false;          // the view check failed: the game's faces again
uint32_t s_record = 0, s_replay = 0;    // face masks of this frame
uint32_t s_plans = 0;           // race frames planned
uint32_t s_recordedAt[Faces] = {};
uint32_t s_recordCursor = 0, s_replayCursor = 0;
uint32_t s_checkFails = 0, s_checkRun = 0;

// perf_log
uint32_t s_lineStart = 0, s_lineFrames = 0, s_recordUs = 0, s_refreshes = 0;

const float* floats(x86::reg32 address)
{
    return reinterpret_cast<const float*>(rc::host(address));
}

// out = a * b (row vectors).
void multiply(const float* a, const float* b, float* out)
{
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            out[4 * i + j] = a[4 * i] * b[j] + a[4 * i + 1] * b[4 + j] + a[4 * i + 2] * b[8 + j]
                           + a[4 * i + 3] * b[12 + j];
}

// Inverse of a rigid view matrix: the transposed rotation and the negated translation through it.
void rigidInverse(const float* m, float* out)
{
    for (int i = 0; i < 3; ++i)
    {
        for (int j = 0; j < 3; ++j)
            out[4 * i + j] = m[4 * j + i];
        out[4 * i + 3] = 0.0f;
    }
    for (int j = 0; j < 3; ++j)
        out[12 + j] = -(m[12] * m[4 * j] + m[13] * m[4 * j + 1] + m[14] * m[4 * j + 2]);
    out[15] = 1.0f;
}

// The eye of a view matrix.
void eyeOf(const float* view, float* eye)
{
    for (int j = 0; j < 3; ++j)
        eye[j] = -(view[12] * view[4 * j] + view[13] * view[4 * j + 1] + view[14] * view[4 * j + 2]);
}

void columns(const float* m, float* out, uint32_t count)
{
    for (uint32_t j = 0; j < count; ++j)
        for (uint32_t i = 0; i < 4; ++i)
            out[4 * j + i] = m[4 * i + j];
}

int faceOf(x86::reg32 view)
{
    if (view < FaceViews || (view - FaceViews) % 0x80 || (view - FaceViews) / 0x80 >= Faces)
        return -1;
    return int((view - FaceViews) / 0x80);
}

x86::reg32 platformView(x86::reg32 view)
{
    return ViewTable + rc::ld32(view + ViewId) * 0x1e0;
}

const float* cameraView(x86::reg32 view)
{
    const x86::reg32 camera = rc::ld32(view + ViewCamera);
    return camera ? floats(camera) : nullptr;
}

// The face's view blocks (slot 0, slot 1) for this frame: the camera's view matrix V, the combined matrices of the
// last set-up C carried over as V * inverse(V of the set-up) * C, the eye and the headlight view of the frame.
bool faceBlocks(x86::reg32 view, float* blocks)
{
    const float* v = cameraView(view);
    if (!v)
        return false;
    const x86::reg32 p = platformView(view);
    float inverse[16], carry[16];
    rigidInverse(floats(p + 0x100), inverse);
    multiply(v, inverse, carry);
    static const float bias[16] = { 0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0.5f, 0, 0.5f, 0.5f, 0.5f, 1 };
    float headlight[16];
    multiply(floats(ViewTable + 9 * 0x1e0 + 0x140), bias, headlight);
    float eye[3];
    eyeOf(v, eye);
    for (uint32_t slot = 0; slot < 2; ++slot)
    {
        float* out = blocks + slot * envcache::BlockFloats;
        float combined[16];
        multiply(carry, floats(p + (slot ? 0x190 : 0x140)), combined);
        columns(combined, out + 4 * pf::render::ViewViewProj, 4);
        columns(v, out + 4 * pf::render::ViewView, 3);
        float* e = out + 4 * pf::render::ViewEye;
        e[0] = eye[0];
        e[1] = eye[1];
        e[2] = eye[2];
        e[3] = 1.0f;
        columns(headlight, out + 4 * pf::render::ViewHeadlight, 4);
    }
    return true;
}

bool sameMatrix(const float* a, const float* b)
{
    for (int i = 0; i < 16; ++i)
    {
        if (std::fabs(a[i] - b[i]) > 1e-3f * (1.0f + std::fabs(a[i])))
            return false;
    }
    return true;
}

// After the game drew a face: its set-up view matrix is the camera's, this frame's or the one before (kept at
// +0xf0 when the camera is set), which faceBlocks relies on.
bool viewChecks(x86::reg32 view)
{
    const float* v = cameraView(view);
    if (!v)
        return false;
    const float* set = floats(platformView(view) + 0x100);
    return sameMatrix(v, set) || sameMatrix(v + 0x3c, set);
}

win32::d3d9::Device* device()
{
    return win32::d3d9::direct::device(rc::ld32(DeviceAddress));
}

void perfLine()
{
    const uint32_t now = pf::perf::now();
    if (!s_lineStart)
        s_lineStart = now;
    ++s_lineFrames;
    if (now - s_lineStart < LineUs)
        return;
    envcache::Stats s;
    envcache::takeStats(&s);
    const double frames = s_lineFrames ? double(s_lineFrames) : 1.0;
    pf::logInfo("perf: envgpu: %u frames: replayed %.2f faces/frame, %.0f us/face, %.0f draws/face; recorded %.2f "
                "faces/frame, %.0f us/face (the game's face pass); refreshes %u | captures %u, %.0f us each (render "
                "thread), %.0f draws kept each, left out: program %u cpu %u geometry %u volatile %u far %u small %u "
                "movie %u | adopted %u discarded %u released %u written %u lost %u | view check fails %u%s",
                s_lineFrames, double(s.replays) / frames, s.replays ? double(s.replayUs) / s.replays : 0.0,
                s.replays ? double(s.replayDraws) / s.replays : 0.0, double(s.records) / frames,
                s.records ? double(s_recordUs) / s.records : 0.0, s_refreshes, s.captures,
                s.captures ? double(s.captureUs) / s.captures : 0.0, s.captures ? double(s.kept) / s.captures : 0.0,
                s.dropped[envcache::DropProgram], s.dropped[envcache::DropCpuTransform],
                s.dropped[envcache::DropGeometry], s.dropped[envcache::DropVolatile], s.dropped[envcache::DropFar],
                s.dropped[envcache::DropSmall], s.dropped[envcache::DropMovie], s.adopted, s.discarded, s.released,
                s.written, s.lost, s_checkFails, s_gpuOff ? " (off: the game's faces)" : "");
    s_lineStart = now;
    s_lineFrames = 0;
    s_recordUs = 0;
    s_refreshes = 0;
}

// The faces of a race frame: recorded by the game (active) and replayed. Faces are numbered by their eView's place.
void plan(x86::reg32 views, bool refresh)
{
    envcache::update();
    ++s_plans;
    s_record = 0;
    s_replay = 0;
    x86::reg32 faceView[Faces] = {};
    for (uint32_t i = 0; i < Faces; ++i)
    {
        const x86::reg32 view = rc::ld32(views + 4 * i);
        const int face = faceOf(view);
        if (face >= 0)
            faceView[face] = view;
    }
    if (refresh)
    {
        s_record = (1u << Faces) - 1;
        ++s_refreshes;
    }
    else
    {
        float eye[3] = {};
        const float* v = nullptr;
        for (uint32_t face = 0; face < Faces && !v; ++face)
            v = faceView[face] ? cameraView(faceView[face]) : nullptr;
        if (v)
            eyeOf(v, eye);
        int pick = -1;
        uint32_t oldest = 0;
        for (uint32_t i = 0; i < Faces; ++i)
        {
            const uint32_t face = (s_recordCursor + i) % Faces;
            if (!faceView[face])
                continue;
            const bool pending = envcache::pendingFrame(face) && s_plans - s_recordedAt[face] <= PendingFrames;
            if (pending)
                continue;
            if (!envcache::valid(face))
            {
                pick = int(face);
                break;
            }
            const float* kept = envcache::recordEye(face);
            const float dx = eye[0] - kept[0], dy = eye[1] - kept[1], dz = eye[2] - kept[2];
            const uint32_t age = s_plans - s_recordedAt[face];
            if ((v && dx * dx + dy * dy + dz * dz > RecordMove * RecordMove) || age > RecordAge)
            {
                if (pick < 0 || age > oldest)
                {
                    pick = int(face);
                    oldest = age;
                }
            }
        }
        if (pick >= 0)
        {
            s_record = 1u << pick;
            s_recordCursor = uint32_t(pick + 1) % Faces;
        }
        for (uint32_t i = 0; i < ReplayFaces; ++i)
        {
            const uint32_t face = (s_replayCursor + i) % Faces;
            if (!(s_record & (1u << face)))
                s_replay |= 1u << face;
        }
        s_replayCursor = (s_replayCursor + ReplayFaces) % Faces;
    }
    // Table entries outside the six faces keep what the game set.
    for (uint32_t face = 0; face < Faces; ++face)
    {
        if (faceView[face])
            rc::st8(faceView[face] + ViewActive, (s_record >> face) & 1);
    }
    if (pf::perf::enabled())
        perfLine();
}

}

namespace native
{

// 0x70de00: creates the car environment cube and its depth surfaces.
void sub_70de00(win32::WinApplication* app, x86::CPU& cpu)
{
    sub_70de00_guest(app, cpu);
    s_created = true;
}

// 0x7218a0 (thiscall: ecx the six face views, two position arguments): sets each face view's matrices and whether
// it is drawn this frame.
void sub_7218a0(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 views = cpu.ecx;
    sub_7218a0_guest(app, cpu);
    s_gpuFrame = false;
    if (cpu.terminate || rc::ld32(GameState) != RaceState)
        return;
    if (s_faces < 0)
        s_faces = pf::Config::getInt("envmap_faces", 1) == 0 ? 0 : 1;
    const x86::reg32 frame = rc::ld32(FrameCount);
    const bool created = s_created;
    const bool refresh = s_created || frame != s_lastFrame + 1;
    s_created = false;
    s_lastFrame = frame;
    if (!s_gpuOff)
    {
        if (created)
            envcache::invalidate();
        s_gpuFrame = true;
        plan(views, refresh);
        return;
    }
    if (!refresh && !s_faces)
        return;
    for (uint32_t face = 0; face < Faces; ++face)
    {
        const x86::reg32 view = rc::ld32(views + 4 * face);
        if (view)
            rc::st8(view + ViewActive, refresh || face == frame % Faces ? 1 : 0);
    }
}

}

// 0x72e460 (cdecl: the face's eView): draws a face when it is active. The game's draws of a recorded face are
// captured, and a face planned for replay (inactive: the translated body returns at once) is replayed.
void envmapFace(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 view = rc::ld32(cpu.esp + 4);
    const int face = s_gpuFrame ? faceOf(view) : -1;
    if (face < 0)
    {
        sub_72e460_guest(app, cpu);
        return;
    }
    const uint32_t bit = 1u << face;
    win32::d3d9::Device* d = device();
    if ((s_record & bit) && rc::ld8(view + ViewActive) && d)
    {
        const float* v = cameraView(view);
        float eye[3] = {};
        if (v)
            eyeOf(v, eye);
        const uint32_t start = pf::perf::enabled() ? pf::perf::now() : 0;
        envcache::beginRecord(d, app, cpu, uint32_t(face), eye, KeepFilter);
        sub_72e460_guest(app, cpu);
        envcache::endRecord(d);
        if (pf::perf::enabled())
            s_recordUs += pf::perf::now() - start;
        s_recordedAt[face] = s_plans;
        // The replayed views rest on the set-up view matrix being the camera's; three failures in a row turn the
        // kept faces off (the game's faces again, envmap_faces).
        if (viewChecks(view))
        {
            s_checkRun = 0;
        }
        else
        {
            ++s_checkFails;
            if (++s_checkRun >= 3)
            {
                s_gpuOff = true;
                envcache::invalidate();
                pf::logInfo("envmap: the face set-up view differs from the face camera's; kept faces off");
            }
        }
        return;
    }
    sub_72e460_guest(app, cpu);
    if ((s_replay & bit) && d && !cpu.terminate)
    {
        float blocks[2 * envcache::BlockFloats];
        if (faceBlocks(view, blocks))
            envcache::replay(d, app, cpu, uint32_t(face), blocks);
    }
}

}
