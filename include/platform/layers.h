#ifndef PLATFORM_LAYERS_H_
#define PLATFORM_LAYERS_H_

// fx_profile (with perf_log): where the display call's CPU time goes, by layer. The display thread keeps a tag of the
// layer it is in (a store at each entry and exit of a tagged layer), the display pass and the Direct3D or D3DX shim it
// is in; a sampler thread reads them every fx_profile_us microseconds while a display call runs and counts the samples
// in which the display thread runs. Every 5 s it logs the layers in ms per display call (the call's wall time split by
// the samples), the passes with their largest layers, the shims with the most samples, and per-call counts of the
// effect and device work. With fx_profile=0 (default) nothing is tagged or counted.

#include <atomic>
#include <cstdint>

namespace pf { namespace layers {

// What code the display thread is in. Inner tags replace outer ones until they end.
enum Layer : uint8_t
{
    LayerGame,          // translated game code and native game ports
    LayerFlush,         // the native draw list flush's own code (record loop, its setters' maths)
    LayerFlushGuest,    // translated code the flush calls (Start methods, texture animations, vertex buffers)
    LayerRunSet,        // native renderer run: state and direct parameter writes
    LayerRunCommit,     // native renderer run: CommitChanges (direct parameters, constant uploads)
    LayerRunDraw,       // native renderer run: a draw recorded (geometry, compact or finished draw)
    LayerRunBegin,      // native renderer run: begin, BeginPass, end
    LayerFxSet,         // D3DX effect parameter setters and getters
    LayerFxCommit,      // D3DX effect CommitChanges (constant uploads and states)
    LayerFxBegin,       // D3DX effect SetTechnique, Begin, BeginPass, EndPass, End (state save and restore)
    LayerDevState,      // Direct3D device state setters
    LayerDevDraw,       // Direct3D device draws
    LayerDevOther,      // other Direct3D calls
    LayerD3dx,          // D3DX maths
    LayerCrt,           // other shims that run without the execution lock (C library, kernel32)
    LayerHold,          // shims that take the execution lock
    LayerCount
};

// The display pass the display thread is in (outermost timed pass functions; nested ones replace it).
enum Pass : uint8_t
{
    PassOther, PassReflection, PassEnvmap, PassMirror, PassDepth, PassMain, PassPost, PassHud, PassCount
};

// Per display call counts (all threads while fx_profile is on; nearly all of it is the display thread's).
enum Count
{
    CountCompactDraws,      // native renderer compact draws
    CountNativeDraws,       // native renderer finished draws
    CountDeviceDraws,       // Device::draw (effect layer and fixed function draws)
    CountRunCommits,        // native run commits
    CountRunScans,          // of them, with a parameter change since the last (the commit list walked)
    CountRunOps,            // commit list entries walked
    CountRunUploads,        // constants uploaded by native runs
    CountFxCommits,         // D3DX CommitChanges
    CountFxScans,           // of them, with a parameter change since the last
    CountFxOps,             // commit list entries walked
    CountFxUploads,         // constants uploaded by the effect layer
    CountFxBegins,          // D3DX Begin (state capture)
    CountFxSaved,           // states captured and restored
    CountFxSets,            // D3DX numeric parameter sets (matrices, vectors, floats)
    CountFxSetsSame,        // of them, setting the value the parameter already held
    CountFxSetsSkipped,     // of them, not marked changed (effect_same_skip)
    CountConstants,         // Device::setConstants calls
    CountConstantRegisters, // registers recorded by them
    CountShims,             // shims called by the display thread
    CountD3dxDirect,        // D3DX maths called without the import path (d3dx_direct)
    CountPowCalls,          // _CIpow calls that reach the power function (pow_memo)
    CountPowHits,           // of them, answered from the memo
    CountCount
};

extern bool g_on;
// Passes are tagged: fx_profile or watchdog_crumbs (the hang watchdog's stall probe shows the pass).
extern bool g_passTags;
// The display thread's tags: layer, pass and shim (index + 1 into the shim names, 0: none).
extern std::atomic<uint8_t> g_layer;
extern std::atomic<uint8_t> g_pass;
extern std::atomic<uint16_t> g_shim;
extern std::atomic<uint32_t> g_counts[CountCount];

inline bool on() { return g_on; }

// Reads fx_profile and fx_profile_us; starts the sampler on the core of fx_profile_core when on (with perf_log).
void configure();
// The shim names (registered methods), indexed by shim id - 1; kept by the caller for the run.
void setShims(const char* const* names, uint32_t count);
// Display thread: a call of the shim with this id (fx_profile on).
void shimCalled(uint16_t shim);
// Display thread: a display call starts / ends after wallUs microseconds.
void callStart();
void callEnd(uint32_t wallUs);

inline void count(Count c, uint32_t n = 1)
{
    if (__builtin_expect(g_on, 0))
        g_counts[c].store(g_counts[c].load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
}

// Display thread: tags a layer for its lifetime when active (fx_profile on and the caller on the display thread).
class Scope
{
public:
    Scope(Layer layer, bool active)
        :   m_active(active)
        ,   m_previous(0)
    {
        if (__builtin_expect(m_active, 0))
        {
            m_previous = g_layer.load(std::memory_order_relaxed);
            g_layer.store(layer, std::memory_order_relaxed);
        }
    }
    ~Scope()
    {
        if (__builtin_expect(m_active, 0))
            g_layer.store(m_previous, std::memory_order_relaxed);
    }

private:
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    const bool m_active;
    uint8_t m_previous;
};

// Display thread: tags a pass for its lifetime when fx_profile or watchdog_crumbs is on.
class PassScope
{
public:
    explicit PassScope(Pass pass)
        :   m_previous(0)
    {
        if (__builtin_expect(g_passTags, 0))
        {
            m_previous = g_pass.load(std::memory_order_relaxed);
            g_pass.store(pass, std::memory_order_relaxed);
        }
    }
    ~PassScope()
    {
        if (__builtin_expect(g_passTags, 0))
            g_pass.store(m_previous, std::memory_order_relaxed);
    }

private:
    PassScope(const PassScope&) = delete;
    PassScope& operator=(const PassScope&) = delete;
    uint8_t m_previous;
};

}}

#endif
