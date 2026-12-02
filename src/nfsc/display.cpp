#include "display.h"
#include "audioupdate.h"
#include "bench.h"
#include "census.h"
#include "framephases.h"
#include "guestlock.h"
#include "overlap.h"
#include "sections.h"

#include <lib/memmap.h>
#include <lib/scheduler.h>
#include <lib/shimgate.h>
#include <lib/teb.h>
#include <native.h>
#include <platform/config.h>
#include <platform/cores.h>
#include <platform/faulthandler.h>
#include <platform/gxm.h>
#include <platform/layers.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <platform/watchdog.h>
#include <recomp.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace nfsc
{

// Translated body of Main_DisplayFrame.
void sub_699230_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace display
{

namespace
{

const x86::reg32 GuestStackSize = 1024 * 1024;
const uint32_t HostStackSize = 1024 * 1024;
// MainLoop's return address from its display call; game flow manager state, 6 while racing.
const x86::reg32 MainLoopDisplayReturn = 0x006b7bae;
const x86::reg32 GameFlowState = 0x00A99BBC;
const x86::reg32 FlowRacing = 6;

inline uint32_t readFpscr()
{
    uint32_t value;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(value));
    return value;
}

inline void writeFpscr(uint32_t value)
{
    __asm__ volatile("vmsr fpscr, %0" : : "r"(value) : "memory");
}

// Priority of the calling host thread.
int currentHostPriority()
{
    SceKernelThreadInfo info;
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0)
        return pf::Thread::PriorityNormal;
    return info.currentPriority;
}

int s_overlap = 0;
// The display thread's shims that need no lock skip the gate's enter call (not with fx_profile).
bool s_shimInline = false;
// Set by the game thread as an overlapped call starts, cleared at the barrier; the display thread sees it set.
std::atomic<bool> s_concurrent{false};
// Guest thread block of the display thread (0 before it exists).
std::atomic<x86::reg32> s_displayBlock{0};
// The Direct3D layer: the display thread holds it for an overlapped call, other threads for each Direct3D call.
pf::LwMutex s_deviceLock("display_device", true);
// Serialises barrier callers.
pf::LwMutex s_barrierLock("display_barrier", true);
// Game thread's waits for display calls in the current MainLoop frame (bench summary).
uint32_t s_gameWaitUs = 0;

// watchdog_crumbs: the display thread's breadcrumbs and the game thread's last barrier, plain stores read by the
// hang watchdog's stall probe.
bool s_crumbs = false;
std::atomic<uint32_t> s_crumbCalls{0};
std::atomic<uint32_t> s_crumbStartUs{0};
std::atomic<bool> s_crumbInCall{false};
std::atomic<const x86::CPU*> s_crumbCpu{nullptr};
std::atomic<x86::reg32> s_crumbBarrierSite{0};
std::atomic<bool> s_crumbBarrierEarly{false};
std::atomic<uint32_t> s_crumbBarrierUs{0};
std::atomic<x86::reg32> s_crumbGameBlock{0};

// How a shim may run on the display thread without the execution lock.
enum ShimClass : uint8_t
{
    ShimHold,       // takes the execution lock
    ShimFree,       // safe without it
    ShimDevice      // Direct3D: the display thread owns the layer, other threads lock it
};

enum ShimToken
{
    TokenNone,
    TokenHeld,
    TokenDevice,
    TokenHeldDevice,    // the audio thread: the Direct3D layer, then the execution lock
    // fx_profile on the display thread: with the token above, bits 8-15 the outer layer, 16-31 the outer shim id.
    TokenTagged = 0x10
};

// Shims that touch no shared host state, or lock it themselves.
const char* const s_freeShims[] = {
    "<msvcr71>memcpy", "<msvcr71>memmove", "<msvcr71>memset", "<msvcr71>memcmp", "<msvcr71>strlen",
    "<msvcr71>strncpy", "<msvcr71>strcmp", "<msvcr71>strncmp", "<msvcr71>strchr", "<msvcr71>strrchr",
    "<msvcr71>strstr", "<msvcr71>strcspn", "<msvcr71>strncat", "<msvcr71>strcoll", "<msvcr71>_strnicmp",
    "<msvcr71>_strcmpi", "<msvcr71>tolower", "<msvcr71>toupper", "<msvcr71>isdigit", "<msvcr71>isspace",
    "<msvcr71>isprint", "<msvcr71>abs", "<msvcr71>floor", "<msvcr71>ceil", "<msvcr71>sqrt", "<msvcr71>cos",
    "<msvcr71>_CIacos", "<msvcr71>_CIasin", "<msvcr71>_CIpow", "<msvcr71>_CIfmod", "<msvcr71>_CIcosh",
    "<msvcr71>_CIsinh", "<msvcr71>_CItanh", "<msvcr71>_isnan", "<msvcr71>atoi", "<msvcr71>strtol",
    "<msvcr71>strtoul", "<msvcr71>sprintf", "<msvcr71>_snprintf", "<msvcr71>vsprintf", "<msvcr71>_vsnprintf",
    "<msvcr71>?vswprintf@@YAHPAGIPBGPAD@Z", "<msvcr71>wcslen", "<msvcr71>wcscpy", "<msvcr71>_mbscpy",
    "<msvcr71>_mbscat", "<msvcr71>sscanf", "<msvcr71>malloc", "<msvcr71>free", "<msvcr71>calloc",
    "<msvcr71>realloc", "<msvcr71>_aligned_malloc", "<msvcr71>_aligned_free", "<msvcr71>_aligned_realloc",
    "<msvcr71>longjmp", "<msvcr71>_setjmp3", "<msvcr71>qsort", "<msvcr71>bsearch",
    "<kernel32>QueryPerformanceCounter", "<kernel32>QueryPerformanceFrequency", "<kernel32>GetTickCount",
    "<kernel32>GetCurrentThreadId", "<kernel32>GetCurrentThread", "<kernel32>GetCurrentProcess",
    "<kernel32>GetCurrentProcessId", "<kernel32>InterlockedExchange", "<kernel32>InterlockedDecrement",
    "<kernel32>InterlockedIncrement", "<kernel32>InterlockedCompareExchange", "<kernel32>InterlockedExchangeAdd",
    "<kernel32>EnterCriticalSection", "<kernel32>LeaveCriticalSection", "<kernel32>TryEnterCriticalSection",
    "<kernel32>Sleep", "<kernel32>SleepEx", "<kernel32>GetLastError",
    "<user32>GetClientRect", "<user32>GetWindowRect", "<user32>GetCursorPos",
    "<winmm>timeGetTime",
    "<d3dx9_30>D3DXVec3Transform", "<d3dx9_30>D3DXMatrixInverse", "<d3dx9_30>D3DXVec4Transform",
    "<d3dx9_30>D3DXMatrixPerspectiveLH", "<d3dx9_30>D3DXMatrixTranslation", "<d3dx9_30>D3DXVec3TransformCoordArray",
    "<d3dx9_30>D3DXVec3Normalize", "<d3dx9_30>D3DXVec3TransformNormal", "<d3dx9_30>D3DXMatrixMultiply",
    "<d3dx9_30>D3DXMatrixOrthoLH", "<d3dx9_30>D3DXMatrixTranspose",
};

ShimClass classOf(const std::string& name)
{
    for (const char* free : s_freeShims)
    {
        if (name == free)
            return ShimFree;
    }
    if (name.compare(0, 9, "IDirect3D") == 0 || name.compare(0, 5, "ID3DX") == 0 ||
        name.compare(0, 6, "<d3d9>") == 0 || name.compare(0, 10, "<d3dx9_30>") == 0)
        return ShimDevice;
    return ShimHold;
}

struct ShimEntry
{
    win32::MethodPtr method;
    ShimClass kind;
    const char* name;   // the registered name (the method table keeps it)
    uint8_t layer;      // fx_profile: the layer the display thread is in while it runs (pf::layers::Layer)
};

// Every import and interface method, sorted by method; others (registered later) take the lock.
std::vector<ShimEntry> s_shimClasses;
// fx_profile: their names in the same order (shim id = index + 1).
std::vector<const char*> s_shimNames;

bool startsWith(const char* text, const char* prefix)
{
    return strncmp(text, prefix, strlen(prefix)) == 0;
}

// fx_profile: the layer of a shim by its name and class.
uint8_t layerOf(const char* name, ShimClass kind)
{
    namespace layers = pf::layers;
    if (kind == ShimHold)
        return layers::LayerHold;
    if (kind == ShimFree)
        return startsWith(name, "<d3dx9_30>") ? layers::LayerD3dx : layers::LayerCrt;
    if (startsWith(name, "IDirect3DDevice9::Draw"))
        return layers::LayerDevDraw;
    if (startsWith(name, "IDirect3DDevice9::Set"))
        return layers::LayerDevState;
    if (startsWith(name, "ID3DXEffect::CommitChanges"))
        return layers::LayerFxCommit;
    if (startsWith(name, "ID3DXEffect::Begin") || startsWith(name, "ID3DXEffect::End")
        || startsWith(name, "ID3DXEffect::SetTechnique"))
        return layers::LayerFxBegin;
    if (startsWith(name, "ID3DXEffect::"))
        return layers::LayerFxSet;
    if (startsWith(name, "<d3dx9_30>"))
        return layers::LayerD3dx;
    return layers::LayerDevOther;
}

void classifyShims(win32::WinApplication* app)
{
    app->forEachMethod([](const std::string& name, win32::MethodPtr method)
    {
        if (!name.empty() && (name[0] == '<' || name[0] == 'I'))
            s_shimClasses.push_back(ShimEntry{ method, classOf(name), name.c_str(), 0 });
    });
    std::sort(s_shimClasses.begin(), s_shimClasses.end(), [](const ShimEntry& a, const ShimEntry& b)
              { return reinterpret_cast<uintptr_t>(a.method) < reinterpret_cast<uintptr_t>(b.method); });
    if (!pf::layers::on())
        return;
    for (ShimEntry& entry : s_shimClasses)
    {
        entry.layer = layerOf(entry.name, entry.kind);
        s_shimNames.push_back(entry.name);
    }
    pf::layers::setShims(s_shimNames.data(), uint32_t(s_shimNames.size()));
}

const ShimEntry* shimEntry(win32::MethodPtr shim)
{
    const auto it = std::lower_bound(s_shimClasses.begin(), s_shimClasses.end(), shim,
                                     [](const ShimEntry& entry, win32::MethodPtr key)
                                     { return reinterpret_cast<uintptr_t>(entry.method) <
                                              reinterpret_cast<uintptr_t>(key); });
    return it != s_shimClasses.end() && it->method == shim ? &*it : nullptr;
}

ShimClass shimClass(win32::MethodPtr shim)
{
    const ShimEntry* entry = shimEntry(shim);
    return entry ? entry->kind : ShimHold;
}

void releaseFrontEnd();

// perf_log: the Direct3D call another thread is in, and since when (under the device lock, so one at a time).
win32::MethodPtr s_deviceShim = nullptr;
uint32_t s_deviceShimStart = 0;

// Shim gate while an overlapped call or an audio update runs: the display thread takes the execution lock for shims
// that need it, other threads take the Direct3D layer for Direct3D calls while a call overlaps; the audio thread takes
// the execution lock for every shim that is not free, and the Direct3D layer first for Direct3D calls. A shim's class
// is looked up once and kept in its slot.
int shimEnter(win32::WinApplication* app, const x86::CPU& cpu, win32::MethodPtr shim, win32::shimgate::Slot& slot)
{
    const bool display = cpu.efs == s_displayBlock.load(std::memory_order_relaxed);
    const bool audio = !display && audioupdate::onAudioThread(cpu);
    if (!display && !audio && !s_concurrent.load(std::memory_order_acquire))
        return TokenNone;
    int kind = slot.load(std::memory_order_relaxed);
    if (kind < 0)
    {
        kind = shimClass(shim);
        slot.store(int8_t(kind), std::memory_order_relaxed);
    }
    if (audio)
    {
        if (kind == ShimFree)
            return TokenNone;
        const bool device = kind == ShimDevice;
        if (device)
            s_deviceLock.lock();
        if (!app->holdContext(cpu))
        {
            if (device)
                s_deviceLock.unlock();
            return TokenNone;
        }
        return device ? TokenHeldDevice : TokenHeld;
    }
    if (display)
    {
        // fx_profile: the shim's layer and id are tagged until it returns; the token keeps the outer ones.
        int tagged = 0;
        if (pf::layers::on())
        {
            // The entries looked up last, by the method's address bits (display thread only).
            static const ShimEntry* s_recent[256];
            const ShimEntry*& recent = s_recent[(reinterpret_cast<uintptr_t>(shim) >> 4) & 255];
            if (!recent || recent->method != shim)
                recent = shimEntry(shim);
            const ShimEntry* entry = recent;
            const uint16_t id = entry ? uint16_t(entry - s_shimClasses.data() + 1) : 0;
            tagged = TokenTagged | int(pf::layers::g_layer.load(std::memory_order_relaxed)) << 8
                   | int(pf::layers::g_shim.load(std::memory_order_relaxed)) << 16;
            pf::layers::g_layer.store(entry ? entry->layer : uint8_t(pf::layers::LayerDevOther),
                                      std::memory_order_relaxed);
            pf::layers::g_shim.store(id, std::memory_order_relaxed);
            pf::layers::count(pf::layers::CountShims);
            pf::layers::shimCalled(id);
        }
        if (kind != ShimHold)
            return tagged;
        const uint32_t start = pf::perf::enabled() ? pf::perf::now() : 0;
        if (!app->holdContext(cpu))
            return tagged;
        if (pf::perf::enabled())
        {
            pf::perf::overlap(pf::perf::OverlapHolds, 1);
            pf::perf::overlap(pf::perf::OverlapHoldUs, pf::perf::now() - start);
        }
        return tagged | TokenHeld;
    }
    if (kind != ShimDevice)
        return TokenNone;
    const uint32_t start = pf::perf::enabled() ? pf::perf::now() : 0;
    const bool waited = !s_deviceLock.tryLock();
    if (waited)
    {
        // The display call holds the layer to its end, so it must not wait for FEManager::Update.
        releaseFrontEnd();
        lockReleasingContext(s_deviceLock, app, cpu, true);
    }
    if (waited && pf::perf::enabled())
    {
        const ShimEntry* entry = shimEntry(shim);
        pf::perf::deviceWait(entry ? entry->name : "?", rc::ld32(cpu.esp), pf::perf::now() - start);
    }
    if (pf::perf::enabled() && !s_deviceShim)
    {
        // perf_log: the time of the call itself, without the wait, for the slow-frame line.
        s_deviceShim = shim;
        s_deviceShimStart = pf::perf::now();
    }
    return TokenDevice;
}

void shimLeave(win32::WinApplication* app, const x86::CPU& cpu, int token)
{
    if (token & TokenTagged)
    {
        pf::layers::g_layer.store(uint8_t(token >> 8), std::memory_order_relaxed);
        pf::layers::g_shim.store(uint16_t(uint32_t(token) >> 16), std::memory_order_relaxed);
        token &= TokenTagged - 1;
    }
    if (token == TokenHeld || token == TokenHeldDevice)
        app->releaseHeldContext(cpu);
    if (token == TokenDevice && s_deviceShim)
    {
        const ShimEntry* entry = shimEntry(s_deviceShim);
        phases::gameDevice(entry ? entry->name : "?", pf::perf::now() - s_deviceShimStart);
        s_deviceShim = nullptr;
    }
    if (token == TokenDevice || token == TokenHeldDevice)
        s_deviceLock.unlock();
}

// The host thread that runs the game thread's display calls, with its own guest thread block and stack.
class DisplayThread
{
public:
    DisplayThread(win32::WinApplication* app, const x86::CPU& caller, int cpuMask)
        :   m_app(app)
        ,   m_block(win32::teb::Size)
        ,   m_stack(GuestStackSize)
        ,   m_cpu(caller)
        ,   m_fpscr(0)
        ,   m_executionLock(nullptr)
        ,   m_free(false)
        ,   m_stop(false)
        ,   m_go("display_go", 0)
        ,   m_done("display_done", 0)
        ,   m_thread("display", &DisplayThread::entry, this, currentHostPriority(), HostStackSize, cpuMask)
    {
        using namespace win32;
        const x86::reg32 block = m_block.getBlockStart();
        memset(rc::host(block), 0, teb::Size);
        rc::st32(block + teb::ExceptionList, 0xffffffff);
        rc::st32(block + teb::StackBase, stackTop());
        rc::st32(block + teb::StackLimit, m_stack.getBlockStart());
        rc::st32(block + teb::Self, block);
        rc::st32(block + teb::ProcessId, rc::ld32(caller.efs + teb::ProcessId));
        // The game thread's id: code that checks for the main thread sees it.
        rc::st32(block + teb::ThreadId, rc::ld32(caller.efs + teb::ThreadId));
        m_executionLock = app->getMemory<Mutex*>(caller.efs + teb::HostLock);
        app->getMemory<Mutex*>(block + teb::HostLock) = m_executionLock;
        s_displayBlock.store(block);
        if (s_shimInline)
            win32::shimgate::g_skipBlock.store(block, std::memory_order_relaxed);
        m_thread.start();
    }

    ~DisplayThread()
    {
        m_stop = true;
        m_go.post();
        m_thread.join();
        win32::shimgate::g_skipBlock.store(0, std::memory_order_relaxed);
        s_displayBlock.store(0);
    }

    // Game thread, holding the execution lock once: runs the call on the display thread and waits for it.
    void call(x86::CPU& cpu)
    {
        using namespace win32;
        const x86::reg32 block = m_block.getBlockStart();
        prepare(cpu, false);
        const uint32_t start = pf::perf::now();
        pf::perf::blocking(pf::perf::BlockOther);
        m_app->unlockContext(cpu);
        m_go.post();
        m_done.wait();
        m_app->lockContext(cpu);
        s_gameWaitUs += pf::perf::now() - start;
        memcpy(rc::host(cpu.efs + teb::TlsSlots), rc::host(block + teb::TlsSlots), 4 * teb::TlsSlotCount);
        rc::st32(cpu.efs + teb::LastError, rc::ld32(block + teb::LastError));
        const x86::reg32 esp = cpu.esp;
        const x86::reg32 efs = cpu.efs;
        const bool terminate = cpu.terminate || m_cpu.terminate;
        cpu = m_cpu;
        cpu.esp = esp + 4;
        cpu.efs = efs;
        cpu.terminate = terminate;
    }

    // Game thread, holding the execution lock: takes the call for the display thread to run without the execution
    // lock; start() runs it, wait() ends it.
    void take(const x86::CPU& cpu)
    {
        prepare(cpu, true);
    }

    void start()
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        m_go.post();
    }

    void wait()
    {
        m_done.wait();
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    bool terminated() const { return m_cpu.terminate; }
    // After wait(): when the last call began running on the display thread and when it ended (perf::now).
    uint32_t callStartUs() const { return m_startUs; }
    uint32_t callDoneUs() const { return m_doneUs; }

private:
    DisplayThread(const DisplayThread&) = delete;
    DisplayThread& operator=(const DisplayThread&) = delete;

    x86::reg32 stackTop() const
    {
        return m_stack.getBlockStart() + m_stack.getBlockSize();
    }

    // The caller's state, TLS and last error on the display thread's block; free: without the execution lock.
    void prepare(const x86::CPU& cpu, bool free)
    {
        using namespace win32;
        const x86::reg32 block = m_block.getBlockStart();
        memcpy(rc::host(block + teb::TlsSlots), rc::host(cpu.efs + teb::TlsSlots), 4 * teb::TlsSlotCount);
        rc::st32(block + teb::LastError, rc::ld32(cpu.efs + teb::LastError));
        rc::st32(block + teb::ExceptionList, 0xffffffff);
        m_app->getMemory<Mutex*>(block + teb::HostLock) = free ? nullptr : m_executionLock;
        m_free = free;
        m_cpu = cpu;
        m_cpu.efs = block;
        m_cpu.terminate = false;
        // The caller's return address above an empty stack, as after its call instruction.
        m_cpu.esp = stackTop() - 8;
        rc::st32(m_cpu.esp, rc::ld32(cpu.esp));
        m_fpscr = readFpscr();
    }

    static int entry(void* self)
    {
        static_cast<DisplayThread*>(self)->loop();
        return 0;
    }

    void loop()
    {
        using namespace win32;
        // Registered with the game thread's guest id (scheduler::currentControl).
        ThreadControl* const control = scheduler::currentControl();
        scheduler::setCurrentDisplayThread(s_overlap != 0);
        // A waiting display thread makes the game thread give up the execution lock at its next preemption point.
        if (s_overlap)
            scheduler::raiseCurrentLevel(scheduler::LevelAboveNormal);
        m_app->getMemory<ThreadControl*>(m_block.getBlockStart() + teb::HostControl) = control;
        census::displayThreadStarted();
        pf::perf::setDisplayThread(pf::Thread::currentId());
        for (;;)
        {
            m_go.wait();
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (m_stop)
                break;
            writeFpscr(m_fpscr);
            const uint32_t start = pf::perf::now();
            m_startUs = start;
            pf::gxm::Device::get().displayCall(true);
            if (s_crumbs)
            {
                s_crumbCpu.store(&m_cpu, std::memory_order_relaxed);
                s_crumbStartUs.store(start, std::memory_order_relaxed);
                s_crumbCalls.store(s_crumbCalls.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                s_crumbInCall.store(true, std::memory_order_release);
            }
            pf::layers::callStart();
            if (m_free)
            {
                scheduler::watchFree(control, m_cpu);
                s_deviceLock.lock();
                sub_699230_guest(m_app, m_cpu);
                s_deviceLock.unlock();
                if (pf::perf::enabled())
                    pf::perf::overlap(pf::perf::OverlapDisplayUs, pf::perf::now() - start);
            }
            else
            {
                m_app->lockContext(m_cpu);
                sub_699230_guest(m_app, m_cpu);
                m_app->unlockContext(m_cpu);
            }
            pf::layers::callEnd(pf::perf::now() - start);
            if (s_crumbs)
                s_crumbInCall.store(false, std::memory_order_release);
            bench::sample(bench::SeriesDisplay, pf::perf::now() - start);
            phases::displayDone(pf::perf::now() - start);
            scheduler::watchState(control, scheduler::WatchIdle);
            pf::gxm::Device::get().displayCall(false);
            m_doneUs = pf::perf::now();
            std::atomic_thread_fence(std::memory_order_seq_cst);
            m_done.post();
        }
    }

    win32::WinApplication*  m_app;
    win32::MemMap           m_block;
    win32::MemMap           m_stack;
    x86::CPU                m_cpu;
    uint32_t                m_fpscr;
    uint32_t                m_startUs = 0;
    uint32_t                m_doneUs = 0;
    win32::Mutex*           m_executionLock;
    bool                    m_free;
    bool                    m_stop;
    pf::Semaphore           m_go;
    pf::Semaphore           m_done;
    pf::Thread              m_thread;
};

bool s_parallel = false;
int s_cpuMask = pf::Thread::Cpu2;
DisplayThread* s_thread = nullptr;
// A call taken for overlap, started when its MainLoop frame ends (game thread only).
bool s_pending = false;
// perf_log: when the running overlapped call started.
uint32_t s_startUs = 0;
// perf_log: the serial part runs from the end of the frame's first wait for the display call (0: none yet), with an
// early barrier or not; the region of the serial part the game thread is in (its barriers are counted by site).
uint32_t s_serialFrom = 0;
bool s_serialEarly = false;
phases::SerialRegion s_region = phases::RegionNone;

// Game thread: runs the taken call beside it.
void startPending()
{
    if (!s_pending)
        return;
    s_pending = false;
    const uint32_t copyStart = pf::perf::enabled() ? pf::perf::now() : 0;
    overlap::starting();
    census::overlapStart();
    if (pf::perf::enabled())
    {
        pf::perf::overlap(pf::perf::OverlapCalls, 1);
        const uint32_t previous = s_startUs;
        s_startUs = pf::perf::now();
        phases::serial(phases::SerialStart, s_startUs - copyStart);
        if (s_serialFrom)
        {
            phases::serialTotal(s_startUs - s_serialFrom, s_serialEarly);
            // From the last call's start to this one, and the last call's own length on the display thread.
            phases::period(s_startUs - previous, s_thread->callDoneUs() - s_thread->callStartUs());
        }
    }
    s_serialFrom = 0;
    s_serialEarly = false;
    s_region = phases::RegionNone;
    s_concurrent.store(true, std::memory_order_seq_cst);
    win32::shimgate::g_open.fetch_add(1, std::memory_order_relaxed);
    s_thread->start();
    overlap::started();
}

// An overlapped call: from MainLoop, in a race frame unless display_overlap=2.
bool overlapCall(const x86::CPU& cpu)
{
    return s_overlap && !cpu.terminate && rc::ld32(cpu.esp) == MainLoopDisplayReturn &&
           (s_overlap == 2 || rc::ld32(GameFlowState) == FlowRacing);
}

// display_overlap=3: the frame's display call started after its first flush; MainLoop's call then returns at once.
bool s_startedEarly = false;

// With display_overlap=4 the race frame's display call starts before MainLoop's FEManager::Update; the display
// thread's front end layer and FEngine::Render wait for that update.
bool s_frontEnd = false;
// FrontEndNone: no wait; FrontEndPending: the running call's FEManager::Update has not ended; FrontEndDone.
enum FrontEndState { FrontEndNone, FrontEndPending, FrontEndDone };
std::atomic<int> s_frontEndState{FrontEndNone};
pf::Semaphore* s_frontEndDone = nullptr;
// The longest the display thread waits for FEManager::Update before it renders the front end anyway.
const uint32_t FrontEndWaitMs = 100;

// The game's code (a site outside it on the stack is not a return address).
const x86::reg32 CodeStart = 0x00401000;
const x86::reg32 CodeEnd = 0x009c0000;

bool inCode(x86::reg32 address)
{
    return address >= CodeStart && address < CodeEnd;
}

// perf_log: the guest return address on top of the stack; when that is not in the game's code, the first word above
// it that is, with the top bit set (0 when none is found within 64 words).
x86::reg32 stackSite(const x86::CPU& cpu)
{
    const x86::reg32 top = rc::ld32(cpu.esp);
    if (inCode(top))
        return top;
    for (x86::reg32 i = 1; i < 64; ++i)
    {
        const x86::reg32 word = rc::ld32(cpu.esp + 4 * i);
        if (inCode(word))
            return word | 0x80000000u;
    }
    return top;
}

// Game thread: the running call's front end wait ends (FEManager::Update has run, or the game thread is about to
// wait for the display call).
void releaseFrontEnd()
{
    if (!s_frontEndDone)
        return;
    int pending = FrontEndPending;
    if (s_frontEndState.compare_exchange_strong(pending, FrontEndDone, std::memory_order_seq_cst))
        s_frontEndDone->post();
}
// MainLoop's flag that skips the frame's display call.
const x86::reg32 SkipDisplay = 0x00a995d4;

// Code addresses of the game among the first 256 words above esp (stale ones included: translated calls do not
// store their return addresses).
void appendStackCode(pf::watchdog::Text& text, x86::reg32 esp)
{
    const int Words = 256, MaxCodes = 16;
    if (!win32::MemMap::isGuestRange(esp, Words * 4))
    {
        text.append(" (esp outside guest memory)");
        return;
    }
    int found = 0;
    for (int i = 0; i < Words && found < MaxCodes; ++i)
    {
        const x86::reg32 word = rc::ld32(esp + 4 * i);
        if (inCode(word))
        {
            text.append(" +%x:0x%06x", unsigned(4 * i), unsigned(word));
            ++found;
        }
    }
}

// The hang watchdog's stall probe (watchdog thread): memory reads, short sleeps, no lock, no kernel query of
// another thread.
void stallProbe(pf::watchdog::Text& text, uint32_t, uint32_t stalledBeat)
{
    static const char* const s_passNames[pf::layers::PassCount] = {
        "other", "reflection", "envmap", "mirror", "depth", "main", "post", "hud" };
    const uint32_t now = pf::perf::now();
    const bool inCall = s_crumbInCall.load(std::memory_order_acquire);
    const uint8_t pass = pf::layers::g_pass.load(std::memory_order_relaxed);
    text.append("\ndisplay: call %u %s for %u ms, pass %s, layer %u, shim %u, gxm step '%s'",
                unsigned(s_crumbCalls.load(std::memory_order_relaxed)), inCall ? "running" : "not running",
                unsigned((now - s_crumbStartUs.load(std::memory_order_relaxed)) / 1000),
                pass < pf::layers::PassCount ? s_passNames[pass] : "?",
                unsigned(pf::layers::g_layer.load(std::memory_order_relaxed)),
                unsigned(pf::layers::g_shim.load(std::memory_order_relaxed)),
                pf::watchdog::g_gxmStep.load(std::memory_order_relaxed));
    const x86::reg32 displayBlock = s_displayBlock.load(std::memory_order_relaxed);
    if (displayBlock && win32::MemMap::isGuestRange(displayBlock, win32::teb::Size))
        text.append("; last shim call from 0x%08x", unsigned(rc::ld32(displayBlock + win32::teb::LastShimCall)));
    // The display thread's guest registers as its translated code last stored them (at calls), four times 5 ms
    // apart: values that move show a loop that calls.
    if (const volatile x86::CPU* cpu = s_crumbCpu.load(std::memory_order_relaxed))
    {
        for (int i = 0; i < 4; ++i)
        {
            if (i)
                pf::sleepMs(5);
            text.append("\ndisplay regs %d: eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x",
                        i, unsigned(cpu->eax), unsigned(cpu->ecx), unsigned(cpu->edx), unsigned(cpu->ebx),
                        unsigned(cpu->esp), unsigned(cpu->ebp), unsigned(cpu->esi), unsigned(cpu->edi));
        }
        text.append("\ndisplay stack code:");
        appendStackCode(text, cpu->esp);
    }
    const x86::reg32 gameBlock = s_crumbGameBlock.load(std::memory_order_relaxed);
    text.append("\ngame: last barrier %s at 0x%08x, %u ms ago", s_crumbBarrierEarly.load() ? "early" : "normal",
                unsigned(s_crumbBarrierSite.load(std::memory_order_relaxed)),
                unsigned((now - s_crumbBarrierUs.load(std::memory_order_relaxed)) / 1000));
    if (gameBlock && win32::MemMap::isGuestRange(gameBlock, win32::teb::Size))
        text.append("; last shim call from 0x%08x", unsigned(rc::ld32(gameBlock + win32::teb::LastShimCall)));
    win32::WinApplication::probeGuest(text, 100);
    win32::MemMap::watchChanges(text, stalledBeat == 1);
}

}

void configure()
{
    pf::layers::configure();
    s_crumbs = pf::watchdog::crumbsOn();
    if (s_crumbs)
    {
        pf::watchdog::setStallProbe(&stallProbe);
        pf::logInfo("watchdog: crumbs on: beats without a frame first get the display thread's pass, call, guest "
                    "registers and preemption points, the game thread's last barrier and the guest pages changed");
    }
    // fx_profile tags the shims in the gate's enter call, so it keeps every call.
    s_shimInline = !pf::layers::on();
    s_overlap = std::max(0, std::min(4, pf::Config::getInt("display_overlap", 4)));
    if (s_overlap && census::recordsFrames())
    {
        pf::logError("display: display_overlap is off while display_census 1-3 records frames");
        s_overlap = 0;
    }
    s_frontEnd = s_overlap == 4;
    if (s_frontEnd)
    {
        s_frontEndDone = new pf::Semaphore("display_fe_wait", 0);
        pf::logInfo("display: race frames' display calls start before FEManager::Update; the front end layer waits "
                    "for it");
    }
    s_parallel = pf::Config::getBool("display_parallel", true) || s_overlap;
    if (s_overlap || audioupdate::enabled())
        win32::shimgate::install(&shimEnter, &shimLeave);
    if (!s_parallel)
        return;
    int core = pf::Config::getInt("display_core", 2);
    if (core < 0 || core > 3 || (core == 3 && !pf::cores::core3For(pf::cores::UseDisplay)))
        core = 2;
    s_cpuMask = pf::Thread::Cpu0 << core;
    pf::logInfo("display: Main_DisplayFrame runs on its own thread on core %d, %s", core,
                s_overlap == 4 ? "beside the game thread from each race frame's front end update"
                : s_overlap == 3 ? "beside the game thread from the end of each race frame's first flush"
                : s_overlap == 2 ? "beside the game thread's next frame in every frame"
                : s_overlap == 1 ? "beside the game thread's next frame in race frames"
                : "in turn with the game thread");
}

void shutdown()
{
    delete s_thread;
    s_thread = nullptr;
}

bool overlapEnabled()
{
    return s_overlap != 0;
}

void frameEnd(const x86::CPU& cpu)
{
    if (cpu.terminate)
        s_pending = false;
    s_startedEarly = false;
    startPending();
}

void startEarly(win32::WinApplication* app, x86::CPU& cpu, int mode)
{
    if (s_overlap != mode || !s_thread || s_concurrent.load(std::memory_order_relaxed) || s_pending ||
        cpu.terminate || app->contextDepth() != 1 || rc::ld32(GameFlowState) != FlowRacing || rc::ld8(SkipDisplay))
        return;
    if (s_shimClasses.empty())
        classifyShims(app);
    s_thread->take(cpu);
    s_pending = true;
    startPending();
    s_startedEarly = true;
}

bool frontEndStart(win32::WinApplication* app, x86::CPU& cpu)
{
    if (!s_frontEnd || s_startedEarly)
        return false;
    // Set before the call can start; a post left from the last call (FEManager::Update ended after the display thread
    // passed FEngine::Render) is taken back, as no call runs.
    if (!s_thread || s_concurrent.load(std::memory_order_relaxed))
        return false;
    while (s_frontEndDone->tryWait())
    {
    }
    s_frontEndState.store(FrontEndPending, std::memory_order_seq_cst);
    startEarly(app, cpu, 4);
    if (s_startedEarly)
    {
        census::frontEndUpdate(true);
        return true;
    }
    s_frontEndState.store(FrontEndNone, std::memory_order_seq_cst);
    return false;
}

void frontEndDone()
{
    census::frontEndUpdate(false);
    releaseFrontEnd();
}

void waitFrontEnd(const x86::CPU& cpu)
{
    if (!s_frontEndDone || !onDisplayThread(cpu) || !s_concurrent.load(std::memory_order_acquire))
        return;
    if (s_frontEndState.load(std::memory_order_acquire) != FrontEndPending)
    {
        census::frontEndWaited();
        return;
    }
    const uint32_t start = pf::perf::now();
    const bool done = s_frontEndDone->waitFor(FrontEndWaitMs);
    if (!done)
    {
        // Later FEngine::Render calls of this call do not wait again; a post that comes after stays for the next start.
        int pending = FrontEndPending;
        s_frontEndState.compare_exchange_strong(pending, FrontEndDone, std::memory_order_seq_cst);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    census::frontEndWaited();
    phases::frontEndWait(pf::perf::now() - start, !done);
}

void watchBarriers(phases::SerialRegion region)
{
    s_region = pf::perf::enabled() && s_overlap && rc::ld32(GameFlowState) == FlowRacing ? region
               : phases::RegionNone;
}

uint32_t takeGameWaits()
{
    const uint32_t waits = s_gameWaitUs;
    s_gameWaitUs = 0;
    return waits;
}

bool concurrent()
{
    return s_concurrent.load(std::memory_order_acquire);
}

bool onDisplayThread(const x86::CPU& cpu)
{
    return cpu.efs == s_displayBlock.load(std::memory_order_relaxed);
}

void barrier(win32::WinApplication* app, x86::CPU& cpu, bool early, x86::reg32 site)
{
    if (!s_concurrent.load(std::memory_order_acquire) || onDisplayThread(cpu))
    {
        if (s_region != phases::RegionNone && !onDisplayThread(cpu))
            phases::serialBarrier(s_region, site ? site : stackSite(cpu));
        return;
    }
    if (overlap::insideEffectChange(cpu))
        x86::guestTrap(rc::ld32(cpu.esp), "display barrier inside an effect change under the effects lock");
    // Lock order: the display call may wait for a shared lock this thread holds (game state, collider, effects, events,
    // allocators): named once, then waited for as before.
    static std::atomic<bool> s_lockedBarrierNamed{ false };
    if (const SharedLock* held = sharedLockHeld(cpu))
    {
        if (!s_lockedBarrierNamed.exchange(true, std::memory_order_relaxed))
            pf::logError("display: a barrier from 0x%08x waits for the display call while holding the %s lock",
                         site ? site : stackSite(cpu), held->name());
    }
    const GuestLockGuard guard(s_barrierLock, app, cpu);
    if (!s_concurrent.load(std::memory_order_acquire))
        return;
    if (early && pf::perf::enabled())
        pf::perf::overlap(pf::perf::OverlapEarlyBarriers, 1);
    // A display call waiting for FEManager::Update renders the front end as it is now.
    if (s_frontEnd)
        releaseFrontEnd();
    const uint32_t start = pf::perf::now();
    if (s_crumbs)
    {
        s_crumbBarrierSite.store(site ? site : stackSite(cpu), std::memory_order_relaxed);
        s_crumbBarrierEarly.store(early, std::memory_order_relaxed);
        s_crumbBarrierUs.store(start, std::memory_order_relaxed);
        s_crumbGameBlock.store(cpu.efs, std::memory_order_relaxed);
    }
    pf::perf::blocking(pf::perf::BlockOther);
    uint32_t woken = start;
    bool lockTaken = false;
    {
        const ContextRelease release(app, cpu);
        s_thread->wait();
        woken = pf::perf::now();
        lockTaken = pf::perf::g_lockHolder.load(std::memory_order_relaxed) != 0;
    }
    const uint32_t end = pf::perf::now();
    // perf_log: the hand-over of the frame's first wait (the serial part begins at its end).
    if (pf::perf::enabled() && !s_serialFrom)
        phases::handoff(s_thread->callStartUs() - s_startUs, s_thread->callDoneUs(), start, woken, end, lockTaken);
    s_gameWaitUs += end - start;
    phases::barrier(end - start);
    if (early)
        phases::earlyBarrier(site ? site : (pf::perf::enabled() ? stackSite(cpu) : rc::ld32(cpu.esp)), end - start);
    if (pf::perf::enabled())
    {
        pf::perf::overlap(pf::perf::OverlapWindowUs, start - s_startUs);
        pf::perf::overlap(pf::perf::OverlapBarrierUs, end - start);
        if (!s_serialFrom)
        {
            s_serialFrom = end;
            s_serialEarly = early;
            phases::serialArm();
        }
    }
    closeShimGate();
    s_concurrent.store(false, std::memory_order_seq_cst);
    sections::replayDisplayMoves();
    if (pf::perf::enabled())
        phases::serial(phases::SerialSections, pf::perf::now() - end);
    if (s_thread->terminated())
        cpu.terminate = true;
    census::overlapEnd();
    overlap::drain(app, cpu);
}

void openShimGate(win32::WinApplication* app)
{
    if (s_shimClasses.empty())
        classifyShims(app);
    win32::shimgate::g_open.fetch_add(1, std::memory_order_relaxed);
}

void closeShimGate()
{
    win32::shimgate::g_open.fetch_sub(1, std::memory_order_relaxed);
}

}

namespace native
{

// Main_DisplayFrame: on the display thread with display_parallel=1, else here; with display_overlap the game thread
// returns at once from an overlapped call. A game thread holding the execution lock more than once keeps the call.
void sub_699230(win32::WinApplication* app, x86::CPU& cpu)
{
    if (__builtin_expect(pf::faulthandler::g_test != 0, 0))
        pf::faulthandler::testFrame(rc::ld32(display::GameFlowState) == display::FlowRacing);
    if (display::s_startedEarly)
    {
        display::s_startedEarly = false;
        cpu.esp += 4;
        return;
    }
    if (display::s_parallel && app->contextDepth() == 1)
    {
        display::startPending();
        display::barrier(app, cpu, false);
        if (!display::s_thread)
            display::s_thread = new display::DisplayThread(app, cpu, display::s_cpuMask);
        if (display::overlapCall(cpu))
        {
            if (display::s_shimClasses.empty())
                display::classifyShims(app);
            display::s_thread->take(cpu);
            display::s_pending = true;
            cpu.esp += 4;
            return;
        }
        census::displayStart();
        display::s_thread->call(cpu);
        census::displayEnd();
        return;
    }
    census::displayStart();
    const uint32_t start = pf::perf::now();
    pf::layers::callStart();
    sub_699230_guest(app, cpu);
    const uint32_t length = pf::perf::now() - start;
    pf::layers::callEnd(length);
    display::s_gameWaitUs += length;
    bench::sample(bench::SeriesDisplay, length);
    phases::displayDone(length);
    census::displayEnd();
}

}
}
