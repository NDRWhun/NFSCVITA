#ifndef WINAPI_D3D9_ENVCACHE_H_
#define WINAPI_D3D9_ENVCACHE_H_

// The car environment cube's cached faces (nfsc/envmap.cpp): when the game draws a face, the render thread keeps
// the face's finished draws that stay valid from frame to frame (static world geometry drawn by the GPU transform
// programs, the sky and the clears), with copies of their constant blocks. Later frames replay a kept face into the
// cube with that frame's view blocks only: no culling, no effect or device layer, no resolution; the GPU clips what
// is outside the face. A kept face reads the vertex, index and texture storage of its draws: it is dropped as soon as
// one of them is released (render::readReleases), and draws whose buffer is written in place are left out.

#include <winapi/d3d9_internal.h>
#include <cstdint>

namespace win32 { namespace d3d9 { namespace envcache {

enum : uint32_t
{
    Faces = 6,
    BlockFloats = render::ViewRegisters * 4
};

// What a recorded face keeps: draws whose bounding sphere is farther than radius from the eye, or smaller than
// minSize pixels of the face across, are left out (0: no limit).
struct Filter
{
    float radius;
    float minSize;
};

// Why the capture of a recorded face left draws out.
enum Drop : uint32_t
{
    DropProgram,        // a program of moving or per-frame objects (cars, particles, flares, skinned meshes)
    DropCpuTransform,   // the CPU set its view-dependent constants (no GPU transform)
    DropGeometry,       // per-frame vertices too large to copy, or a buffer that was not noted
    DropVolatile,       // a buffer written in place since a face kept it
    DropFar,            // beyond the radius
    DropSmall,          // below the size
    DropMovie,          // a streamed texture
    DropCount
};

struct Stats
{
    // Display thread.
    uint32_t    replays, replayUs, replayDraws, records, adopted, discarded, released, written, lost;
    // Render thread (captures since the last take).
    uint32_t    captures, captureUs, kept, dropped[DropCount];
};

// ---- Display thread (the thread recording the device's frames) ----

// Takes the captures the render thread finished and drops kept faces whose resources were released since; once per
// frame before the faces are used.
void update();
// A kept face: its frame (0: none) and the eye it was recorded from.
bool valid(uint32_t face);
uint32_t recordFrame(uint32_t face);
const float* recordEye(uint32_t face);
// A capture of the face is on its way from the render thread (recorded in frame recordFrame of pending()).
uint32_t pendingFrame(uint32_t face);
// The game draws the face from now until endRecord; its draws are captured (eye: the face's eye position).
void beginRecord(Device* device, WinApplication* app, x86::CPU& cpu, uint32_t face, const float eye[3],
                 const Filter& filter);
void endRecord(Device* device);
// Draws the kept face into the frame being recorded with view blocks blocks[0] (slot 0) and blocks[1] (slot 1, the
// flagged records' combined matrix); false when there is none or the frame cannot take it.
bool replay(Device* device, WinApplication* app, x86::CPU& cpu, uint32_t face, const float* blocks);
// Drops every kept face (the cube was created again).
void invalidate();
// Counts since the last call.
void takeStats(Stats* stats);

// ---- Render thread (the resolver) ----

// A CmdEnvCapture command's payload (after the header): builds the face from the frame's finished draws, viewSlots
// mapping the frame's view blocks to their slots (0xff: none). Returns the command's end.
const uint32_t* capture(render::Frame& frame, const uint32_t* payload, const uint8_t* viewSlots);

}}}

#endif
