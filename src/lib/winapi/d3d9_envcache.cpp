// Car environment cube faces kept and replayed (d3d9_envcache.h).

#include <winapi/d3d9_envcache.h>
#include <platform/perf.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace win32 { namespace d3d9 { namespace envcache {

namespace
{

static_assert(sizeof(EnvCaptureRecord) % 4 == 0, "EnvCaptureRecord is whole words");
static_assert(sizeof(EnvNote) % 4 == 0, "EnvNote is whole words");

const uint32_t NoArena = ~0u;
const uint32_t ArenaLimit = 4096;       // bytes of per-frame vertices (and of indices) a kept draw copies
const uint32_t BoundSamples = 32;       // vertices sampled for a draw's bounding sphere
const uint32_t VolatileLimit = 512;

// A kept draw: the finished draw with its view block as 1 + slot (0: none), its constant offsets into the face's
// constants, and per-frame geometry as offsets into the face's arena.
struct KeptDraw
{
    render::DrawCall                call;
    render::Viewport                viewport;
    uint32_t                        vertexArena, indexArena;
    const render::BufferStorage*    vertexBuffer;
    const render::BufferStorage*    indexBuffer;
};

struct Face
{
    uint32_t                        face = 0, frame = 0;
    uint32_t                        releases = 0;   // release log entries checked
    float                           eye[3] = {};
    render::Target                  target = {};
    uint16_t                        width = 0, height = 0;
    bool                            depthCleared = false;
    float                           clearDepth = 1.0f;
    std::vector<KeptDraw>           draws;
    std::vector<float>              constants;
    std::vector<uint8_t>            arena;          // 16-byte aligned pieces
    std::vector<const void*>        resources;      // sorted: storage the draws and the target read
    std::vector<std::pair<const render::BufferStorage*, uint32_t>> buffers;    // in-place writes when captured
};

// Render thread to display thread.
std::atomic<Face*> s_mailbox[Faces];
std::atomic<uint32_t> s_captures{0}, s_captureUs{0}, s_kept{0};
std::atomic<uint32_t> s_dropped[DropCount];

// Display thread.
Face* s_faces[Faces] = {};
uint32_t s_pending[Faces] = {};
std::vector<EnvNote> s_notes;
EnvCaptureRecord s_record = {};
Device* s_recordDevice = nullptr;
render::Frame* s_recordFrame = nullptr;
std::vector<const void*> s_volatile;        // sorted: buffers written in place while kept
const void* s_released[render::ReleaseLogSize];
Stats s_stats = {};

// Render thread: bounding spheres by vertex pointer and count.
struct Bounds
{
    float center[3];
    float radius;
};
std::unordered_map<uint64_t, Bounds> s_bounds;

bool inArena(const render::Frame& f, const void* p)
{
    const uint8_t* b = static_cast<const uint8_t*>(p);
    return b >= f.vertices && b < f.vertices + f.vertexCapacity;
}

bool keptProgram(uint8_t cpuProgram)
{
    switch (cpuProgram)
    {
    case render::VpWorld:
    case render::VpWorldLow:
    case render::VpPrelit:
    case render::VpSky:
    case render::VpWorldNormalMap:
    case render::VpRoad:
    case render::VpWorld1:
    case render::VpWorldNormalMap1:
    case render::VpRoad1:
        return true;
    default:
        return false;
    }
}

uint32_t elementFloats(uint8_t type)
{
    return type == render::TypeFloat3 ? 3 : type == render::TypeFloat4 ? 4 : 0;
}

// The local bounding sphere of a draw's vertices [0, vertexCount) from evenly spaced samples; false without a float
// position.
bool localBounds(const render::DrawCall& d, Bounds& out)
{
    const render::VertexLayout& l = render::layout(d.state.layout);
    const render::VertexElement* position = nullptr;
    for (uint32_t i = 0; i < l.count; ++i)
    {
        if (l.elements[i].usage == render::UsagePosition && elementFloats(l.elements[i].type))
            position = &l.elements[i];
    }
    if (!position || !l.stride || !d.vertexCount || l.positionT)
        return false;
    const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(d.vertices)) << 20 ^ d.vertexCount;
    const auto found = s_bounds.find(key);
    if (found != s_bounds.end())
    {
        out = found->second;
        return true;
    }
    float low[3] = { 1e30f, 1e30f, 1e30f }, high[3] = { -1e30f, -1e30f, -1e30f };
    const uint32_t samples = std::min(d.vertexCount, BoundSamples);
    const uint8_t* base = static_cast<const uint8_t*>(d.vertices) + position->offset;
    for (uint32_t s = 0; s < samples; ++s)
    {
        const uint32_t v = samples > 1 ? uint32_t(uint64_t(s) * (d.vertexCount - 1) / (samples - 1)) : 0;
        float p[3];
        memcpy(p, base + size_t(v) * l.stride, sizeof(p));
        for (int k = 0; k < 3; ++k)
        {
            low[k] = std::min(low[k], p[k]);
            high[k] = std::max(high[k], p[k]);
        }
    }
    float r2 = 0.0f;
    for (int k = 0; k < 3; ++k)
    {
        out.center[k] = 0.5f * (low[k] + high[k]);
        const float h = 0.5f * (high[k] - low[k]);
        r2 += h * h;
    }
    // Samples miss extremes: a quarter more.
    out.radius = 1.25f * std::sqrt(r2);
    if (s_bounds.size() > 8192)
        s_bounds.clear();
    s_bounds.emplace(key, out);
    return true;
}

// The world bounding sphere of a GPU transform draw: the world matrix is in its WorldViewProj registers (register j:
// column j).
bool worldBounds(const render::Frame& f, const render::DrawCall& d, const render::VertexProgramInfo& vp, Bounds& out)
{
    Bounds local;
    if (d.vertexConstants == render::NoConstants || !localBounds(d, local))
        return false;
    const float* w = f.constants + d.vertexConstants + 4 * vp.worldRegister;
    float scale = 0.0f;
    for (int j = 0; j < 3; ++j)
    {
        const float* column = w + 4 * j;
        out.center[j] = local.center[0] * column[0] + local.center[1] * column[1] + local.center[2] * column[2]
                      + column[3];
    }
    for (int i = 0; i < 3; ++i)
        scale = std::max(scale, w[i] * w[i] + w[4 + i] * w[4 + i] + w[8 + i] * w[8 + i]);
    out.radius = local.radius * std::sqrt(scale);
    return true;
}

uint32_t copyArena(Face& face, const void* data, uint32_t bytes)
{
    const uint32_t offset = uint32_t((face.arena.size() + 15) & ~size_t(15));
    face.arena.resize(offset + bytes);
    memcpy(face.arena.data() + offset, data, bytes);
    return offset;
}

uint32_t copyConstants(Face& face, std::unordered_map<uint32_t, uint32_t>& copied, const render::Frame& f,
                       uint32_t offset, uint32_t floats)
{
    if (offset == render::NoConstants || !floats || offset + floats > f.constantCount)
        return render::NoConstants;
    const auto found = copied.find(offset);
    if (found != copied.end())
        return found->second;
    const uint32_t at = uint32_t(face.constants.size());
    face.constants.insert(face.constants.end(), f.constants + offset, f.constants + offset + floats);
    copied.emplace(offset, at);
    return at;
}

bool sameTarget(const render::Target& a, const render::Target& b)
{
    return a.color == b.color && a.face == b.face && a.level == b.level && a.depth == b.depth;
}

// Release log entries since the face last looked: true when one of its resources went (or the log lost entries).
bool releasedSince(Face& face)
{
    uint32_t count = 0;
    face.releases = render::readReleases(face.releases, s_released, &count);
    if (count == ~0u)
    {
        ++s_stats.lost;
        return true;
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        if (std::binary_search(face.resources.begin(), face.resources.end(), s_released[i]))
            return true;
    }
    return false;
}

bool isVolatile(const void* buffer)
{
    return buffer && std::binary_search(s_volatile.begin(), s_volatile.end(), buffer);
}

// Leaves out the draws that read a volatile buffer.
void dropVolatile(Face& face)
{
    if (s_volatile.empty())
        return;
    size_t kept = 0;
    for (size_t i = 0; i < face.draws.size(); ++i)
    {
        const KeptDraw& k = face.draws[i];
        if (isVolatile(k.vertexBuffer) || isVolatile(k.indexBuffer))
            continue;
        face.draws[kept++] = k;
    }
    face.draws.resize(kept);
    size_t buffers = 0;
    for (size_t i = 0; i < face.buffers.size(); ++i)
    {
        if (!isVolatile(face.buffers[i].first))
            face.buffers[buffers++] = face.buffers[i];
    }
    face.buffers.resize(buffers);
}

}

// ---- Render thread ----

const uint32_t* capture(render::Frame& f, const uint32_t* payload, const uint8_t* viewSlots)
{
    EnvCaptureRecord r;
    memcpy(&r, payload, sizeof(r));
    const uint32_t* noteWords = payload + sizeof(r) / 4;
    const uint32_t* end = noteWords + r.notes * (sizeof(EnvNote) / 4);
    const uint32_t start = pf::perf::now();
    if (r.face >= Faces || r.firstScene >= f.sceneCount || r.endDraw > f.drawCount || r.firstDraw >= r.endDraw)
        return end;
    const render::Scene& first = f.scenes[r.firstScene];
    if (!first.target.color || !first.target.color->desc.cube)
        return end;
    std::vector<const EnvNote*> notes(r.endDraw - r.firstDraw, nullptr);
    for (uint32_t i = 0; i < r.notes; ++i)
    {
        const EnvNote* n = reinterpret_cast<const EnvNote*>(noteWords) + i;
        if (n->draw >= r.firstDraw && n->draw < r.endDraw)
            notes[n->draw - r.firstDraw] = n;
    }

    Face* face = new Face;
    face->face = r.face;
    face->frame = f.index;
    face->releases = r.releases;
    memcpy(face->eye, r.eye, sizeof(face->eye));
    face->target = first.target;
    face->width = first.width;
    face->height = first.height;
    face->depthCleared = first.depthCleared;
    face->clearDepth = first.clearDepth;
    face->resources.push_back(first.target.color);
    if (first.target.depth)
        face->resources.push_back(first.target.depth);
    std::unordered_map<uint32_t, uint32_t> copied;
    uint32_t dropped[DropCount] = {};

    for (uint32_t si = r.firstScene; si < f.sceneCount; ++si)
    {
        const render::Scene& scene = f.scenes[si];
        if (!sameTarget(scene.target, first.target))
            continue;
        const uint32_t from = std::max(scene.firstDraw, r.firstDraw);
        const uint32_t to = std::min(scene.firstDraw + scene.drawCount, r.endDraw);
        for (uint32_t i = from; i < to; ++i)
        {
            const render::DrawCall& d = f.draws[i];
            if (!d.count)
                continue;
            const render::VertexProgramInfo& vp = render::vertexProgram(render::VertexProgram(d.state.vertexProgram));
            const bool clear = d.state.vertexProgram == render::VpClear;
            const bool sky = vp.cpuProgram == render::VpSky;
            uint8_t view = 0;
            if (!clear)
            {
                if (!keptProgram(vp.cpuProgram))
                {
                    ++dropped[DropProgram];
                    continue;
                }
                if (d.state.view)
                {
                    const uint8_t slot = d.state.view <= render::MaxViews ? viewSlots[d.state.view - 1] : 0xff;
                    if (slot >= ViewSlots)
                    {
                        ++dropped[DropCpuTransform];
                        continue;
                    }
                    view = uint8_t(slot + 1);
                }
                else if (!sky)
                {
                    ++dropped[DropCpuTransform];
                    continue;
                }
            }
            bool movie = false;
            for (const render::TextureStorage* t : d.state.textures)
                movie = movie || (t && (t->desc.linear || t->desc.yuv));
            if (movie)
            {
                ++dropped[DropMovie];
                continue;
            }
            // Geometry: per-frame bytes copied, buffers kept by reference.
            const render::VertexLayout& layout = render::layout(d.state.layout);
            const bool arenaVertices = inArena(f, d.vertices);
            const bool arenaIndices = d.indices && inArena(f, d.indices);
            const EnvNote* note = notes[i - r.firstDraw];
            const uint32_t vertexBytes = d.vertexCount * layout.stride;
            const uint32_t indexBytes = d.indices ? d.count * 2 : 0;
            if ((arenaVertices && vertexBytes > ArenaLimit) || (arenaIndices && indexBytes > ArenaLimit)
                || (!arenaVertices && (!note || !note->vertex))
                || (d.indices && !arenaIndices && (!note || !note->index)))
            {
                ++dropped[DropGeometry];
                continue;
            }
            // Detail: whole draws beyond the radius or below the size (the sky and clears always stay).
            if (!clear && !sky && view && (r.radius > 0.0f || r.minSize > 0.0f))
            {
                Bounds b;
                if (!arenaVertices && worldBounds(f, d, vp, b))
                {
                    const float dx = b.center[0] - r.eye[0], dy = b.center[1] - r.eye[1], dz = b.center[2] - r.eye[2];
                    const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (r.radius > 0.0f && distance - b.radius > r.radius)
                    {
                        ++dropped[DropFar];
                        continue;
                    }
                    if (r.minSize > 0.0f && distance > b.radius && b.radius / distance * first.width < r.minSize)
                    {
                        ++dropped[DropSmall];
                        continue;
                    }
                }
            }
            KeptDraw k;
            k.call = d;
            k.call.state.view = view;
            k.viewport = f.viewports[d.viewport < f.viewportCount ? d.viewport : 0];
            k.vertexArena = arenaVertices ? copyArena(*face, d.vertices, vertexBytes) : NoArena;
            k.indexArena = arenaIndices ? copyArena(*face, d.indices, indexBytes) : NoArena;
            k.vertexBuffer = arenaVertices ? nullptr : note->vertex;
            k.indexBuffer = d.indices && !arenaIndices ? note->index : nullptr;
            k.call.vertexConstants = copyConstants(*face, copied, f, d.vertexConstants, vp.constantFloats);
            k.call.fragmentConstants = copyConstants(
                *face, copied, f, d.fragmentConstants,
                render::fragmentProgram(render::FragmentProgram(d.state.fragmentProgram)).constantFloats);
            for (const render::TextureStorage* t : d.state.textures)
            {
                if (t)
                    face->resources.push_back(t);
            }
            if (k.vertexBuffer)
            {
                face->resources.push_back(k.vertexBuffer);
                face->buffers.emplace_back(k.vertexBuffer, note->vertexWrites);
            }
            if (k.indexBuffer)
            {
                face->resources.push_back(k.indexBuffer);
                face->buffers.emplace_back(k.indexBuffer, note->indexWrites);
            }
            face->draws.push_back(k);
        }
    }
    std::sort(face->resources.begin(), face->resources.end());
    face->resources.erase(std::unique(face->resources.begin(), face->resources.end()), face->resources.end());
    std::sort(face->buffers.begin(), face->buffers.end());
    face->buffers.erase(std::unique(face->buffers.begin(), face->buffers.end(),
                                    [](const std::pair<const render::BufferStorage*, uint32_t>& a,
                                       const std::pair<const render::BufferStorage*, uint32_t>& b) {
                                        return a.first == b.first;
                                    }),
                        face->buffers.end());

    s_kept.fetch_add(uint32_t(face->draws.size()), std::memory_order_relaxed);
    for (uint32_t i = 0; i < DropCount; ++i)
        s_dropped[i].fetch_add(dropped[i], std::memory_order_relaxed);
    s_captures.fetch_add(1, std::memory_order_relaxed);
    // A face of clears only is not kept: the game draws it again.
    bool drawn = false;
    for (const KeptDraw& k : face->draws)
        drawn = drawn || k.call.state.vertexProgram != render::VpClear;
    if (drawn)
        delete s_mailbox[r.face].exchange(face, std::memory_order_acq_rel);
    else
        delete face;
    s_captureUs.fetch_add(pf::perf::now() - start, std::memory_order_relaxed);
    return end;
}

// ---- Display thread ----

void update()
{
    for (uint32_t i = 0; i < Faces; ++i)
    {
        if (Face* p = s_mailbox[i].exchange(nullptr, std::memory_order_acq_rel))
        {
            if (s_pending[i] && p->frame >= s_pending[i])
                s_pending[i] = 0;
            dropVolatile(*p);
            if (releasedSince(*p))
            {
                delete p;
                ++s_stats.discarded;
            }
            else
            {
                delete s_faces[i];
                s_faces[i] = p;
                ++s_stats.adopted;
            }
        }
        if (s_faces[i] && releasedSince(*s_faces[i]))
        {
            delete s_faces[i];
            s_faces[i] = nullptr;
            ++s_stats.released;
        }
    }
}

bool valid(uint32_t face)
{
    return face < Faces && s_faces[face];
}

uint32_t recordFrame(uint32_t face)
{
    return valid(face) ? s_faces[face]->frame : 0;
}

const float* recordEye(uint32_t face)
{
    return valid(face) ? s_faces[face]->eye : nullptr;
}

uint32_t pendingFrame(uint32_t face)
{
    return face < Faces ? s_pending[face] : 0;
}

void beginRecord(Device* device, WinApplication* app, x86::CPU& cpu, uint32_t face, const float eye[3],
                 const Filter& filter)
{
    s_recordDevice = nullptr;
    render::Frame* f = device ? device->recordingFrame(app, cpu) : nullptr;
    if (!f || face >= Faces)
        return;
    s_record = EnvCaptureRecord{};
    s_record.face = face;
    s_record.firstDraw = f->drawCount;
    s_record.firstScene = f->sceneCount;
    s_record.releases = render::releaseCount();
    memcpy(s_record.eye, eye, sizeof(s_record.eye));
    s_record.radius = filter.radius;
    s_record.minSize = filter.minSize;
    s_notes.clear();
    device->setEnvNotes(&s_notes);
    s_recordDevice = device;
    s_recordFrame = f;
}

void endRecord(Device* device)
{
    if (!s_recordDevice || device != s_recordDevice)
        return;
    device->setEnvNotes(nullptr);
    s_recordDevice = nullptr;
    Stream* stream = device->stream();
    if (!stream)
        return;
    s_record.endDraw = s_recordFrame->drawCount;
    s_record.notes = uint32_t(s_notes.size());
    if (s_record.endDraw <= s_record.firstDraw)
        return;
    const uint32_t noteWords = s_record.notes * (sizeof(EnvNote) / 4);
    uint32_t* w = stream->append(1 + sizeof(EnvCaptureRecord) / 4 + noteWords);
    w[0] = CmdEnvCapture;
    memcpy(w + 1, &s_record, sizeof(EnvCaptureRecord));
    if (noteWords)
        memcpy(w + 1 + sizeof(EnvCaptureRecord) / 4, s_notes.data(), noteWords * 4);
    s_pending[s_record.face] = s_recordFrame->index;
    ++s_stats.records;
}

bool replay(Device* device, WinApplication* app, x86::CPU& cpu, uint32_t face, const float* blocks)
{
    if (!valid(face))
        return false;
    const uint32_t start = pf::perf::now();
    Face& p = *s_faces[face];
    // Buffers written in place since the capture: their draws are left out from now on.
    bool written = false;
    for (const auto& b : p.buffers)
    {
        if (b.first->writes.load(std::memory_order_acquire) != b.second)
        {
            s_volatile.insert(std::lower_bound(s_volatile.begin(), s_volatile.end(), b.first), b.first);
            written = true;
        }
    }
    if (written)
    {
        ++s_stats.written;
        dropVolatile(p);
        if (s_volatile.size() > VolatileLimit)
            s_volatile.clear();
    }
    render::Frame* f = device->recordingFrame(app, cpu);
    if (!f)
        return false;
    const uint32_t n = uint32_t(p.draws.size());
    const uint32_t constantFloats = 2 * BlockFloats + uint32_t(p.constants.size());
    if (f->drawCount + n > f->drawCapacity || f->constantCount + constantFloats > f->constantCapacity
        || f->viewCount + 2 > render::MaxViews || f->sceneCount == f->sceneCapacity
        || ((f->vertexBytes + 15) & ~15u) + p.arena.size() > f->vertexCapacity)
        return false;
    render::Scene* scene = device->envScene(p.target, p.width, p.height);
    if (!scene)
        return false;
    scene->depthCleared = p.depthCleared;
    scene->clearDepth = p.clearDepth;
    uint32_t viewIndex[ViewSlots];
    for (uint32_t slot = 0; slot < ViewSlots; ++slot)
    {
        uint32_t offset = 0;
        float* block = render::allocateConstants(*f, BlockFloats, &offset);
        memcpy(block, blocks + slot * BlockFloats, BlockFloats * sizeof(float));
        viewIndex[slot] = f->viewCount;
        f->views[f->viewCount++] = offset;
    }
    uint32_t base = 0;
    if (!p.constants.empty())
    {
        float* c = render::allocateConstants(*f, uint32_t(p.constants.size()), &base);
        memcpy(c, p.constants.data(), p.constants.size() * sizeof(float));
    }
    uint8_t* arena = nullptr;
    if (!p.arena.empty())
    {
        arena = static_cast<uint8_t*>(render::allocateVertices(*f, uint32_t(p.arena.size())));
        memcpy(arena, p.arena.data(), p.arena.size());
    }
    for (const KeptDraw& k : p.draws)
    {
        render::DrawCall& d = f->draws[f->drawCount++];
        d = k.call;
        if (d.state.view)
            d.state.view = uint8_t(viewIndex[d.state.view - 1] + 1);
        if (d.vertexConstants != render::NoConstants)
            d.vertexConstants += base;
        if (d.fragmentConstants != render::NoConstants)
            d.fragmentConstants += base;
        if (k.vertexArena != NoArena)
            d.vertices = arena + k.vertexArena;
        if (k.indexArena != NoArena)
            d.indices = reinterpret_cast<const uint16_t*>(arena + k.indexArena);
        d.viewport = device->envViewport(*f, k.viewport);
    }
    scene->drawCount = f->drawCount - scene->firstDraw;
    for (const void* r : p.resources)
        const_cast<render::Resource*>(static_cast<const render::Resource*>(r))->lastUse = f->index;
    ++s_stats.replays;
    s_stats.replayDraws += n;
    s_stats.replayUs += pf::perf::now() - start;
    return true;
}

void invalidate()
{
    for (uint32_t i = 0; i < Faces; ++i)
    {
        delete s_faces[i];
        s_faces[i] = nullptr;
        s_pending[i] = 0;
        delete s_mailbox[i].exchange(nullptr, std::memory_order_acq_rel);
    }
}

void takeStats(Stats* stats)
{
    *stats = s_stats;
    s_stats = Stats{};
    stats->captures = s_captures.exchange(0, std::memory_order_relaxed);
    stats->captureUs = s_captureUs.exchange(0, std::memory_order_relaxed);
    stats->kept = s_kept.exchange(0, std::memory_order_relaxed);
    for (uint32_t i = 0; i < DropCount; ++i)
        stats->dropped[i] = s_dropped[i].exchange(0, std::memory_order_relaxed);
}

}}}
