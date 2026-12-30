// MainLoop calls EAXSound::Update (0x521fe0, from 0x6b7b65) after its second event flush: the AEMS bank loader, sound
// cameras, the stream manager, speech, the sound objects' updates (cars, effects, music) and the dynamic mix, which
// pass their parameters to the audio system through the Csis interface under the System lock (critical section
// 0x00bc9a50) the mixer holds for each block service. The race frame's update takes that lock once and holds it.

#include "audioupdate.h"
#include "guestcall.h"
#include "guestlock.h"
#include "mixsplit.h"

#include <lib/mutex.h>
#include <native.h>
#include <platform/sync.h>
#include <recomp.h>
#include <winapi/kernel32.h>

#include <atomic>

namespace nfsc
{

// Translated bodies of the overridden guest functions.
void sub_521fe0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_8cf74b_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_50e600_guest(win32::WinApplication* app, x86::CPU& cpu);
// Csis::System::Lock (through its override) and Unlock.
void sub_8cf74b(win32::WinApplication* app, x86::CPU& cpu);
void sub_8cf75d(win32::WinApplication* app, x86::CPU& cpu);

namespace audioupdate
{

namespace
{

// MainLoop's return address from its audio update; game flow manager state, 6 while racing.
const x86::reg32 MainLoopAudioReturn = 0x006b7b6a;
const x86::reg32 GameFlowState = 0x00A99BBC;
const x86::reg32 FlowRacing = 6;
// Csis::System's critical section, the audio System lock (Csis::System::Lock 0x8cf74b; the System's lock hooks
// 0x89cb10/0x89cb15 take it too).
const x86::reg32 AudioSystemLock = 0x00bc9a50;
// The EA mutex's lock count (0x8d8640 adds one per take, 0x8d8700 takes one off).
const x86::reg32 AudioLockCount = 0x20;
// The game's code, for the first game caller on a waiting game thread's stack.
const x86::reg32 GameCodeStart = 0x00401000;
const x86::reg32 GameCodeEnd = 0x00860000;
// The libraries after it (audio, Csis, EA core), and the EA mutex's return from EnterCriticalSection.
const x86::reg32 LibraryCodeEnd = 0x00990000;
const x86::reg32 EaMutexReturn = 0x008d865e;
const int CallerScanWords = 96;
// Game thread only: its host thread id.
int s_gameThread = 0;
// Game thread only (perf_log): what it is doing.
pf::perf::AudioLockPart s_part = pf::perf::AudioLockOther;
// The host thread holding the batched lock (0: none), and whether a wait of its gave the lock up meanwhile.
std::atomic<int> s_batchOwner{0};
bool s_batchReleased = false;

// Takes the audio System lock for a whole update (counted for perf_log), and gives it back.
uint32_t batchLock(win32::WinApplication* app, x86::CPU& cpu)
{
    const bool timed = pf::perf::enabled();
    const uint32_t start = timed ? pf::perf::now() : 0;
    callGuest(app, cpu, &sub_8cf74b, cpu.ecx, {});
    s_batchOwner.store(pf::Thread::currentId(), std::memory_order_relaxed);
    const uint32_t taken = timed ? pf::perf::now() : 0;
    if (timed)
        pf::perf::audio(pf::perf::AudioBatchWaitUs, taken - start);
    return taken;
}

void batchUnlock(win32::WinApplication* app, x86::CPU& cpu, uint32_t taken)
{
    s_batchOwner.store(0, std::memory_order_relaxed);
    callGuest(app, cpu, &sub_8cf75d, cpu.ecx, {});
    if (pf::perf::enabled())
        pf::perf::audio(pf::perf::AudioBatchHeldUs, pf::perf::now() - taken);
}

// The host mutex behind the audio System lock's critical section.
win32::Mutex* audioSystemMutex()
{
    return *reinterpret_cast<win32::Mutex**>(rc::host(AudioSystemLock));
}

// The speech stream's state (0x50e600: idle, or less than 100 ms left to play), asked in every sim step under the
// audio System lock, which the mixer holds for a third of the time, up to a whole block service. The last answer
// stands in while the mixer has the lock, when no other thread has taken the lock since it was given: only the
// mixing itself can have changed the state. The frame's audio update refreshes it. Game thread only, but for the
// count of takes.
const x86::reg32 SpeechManager = 0x00b5713c;
const x86::reg32 SpeechStreamHolder = 0x2c;
const uint32_t SpeechAnswerUs = 50 * 1000;
std::atomic<uint32_t> s_takes{0};
x86::reg32 s_speechStream = 0;
bool s_speechIdle = false;
uint32_t s_speechTakes = 0;
uint32_t s_speechUs = 0;

// With the lock held.
void askSpeech(win32::WinApplication* app, x86::CPU& cpu, x86::reg32 stream)
{
    const x86::CPU after = callGuest(app, cpu, &sub_50e600_guest, stream, {});
    s_speechStream = stream;
    s_speechIdle = (after.eax & 0xff) != 0;
    s_speechTakes = s_takes.load(std::memory_order_relaxed);
    s_speechUs = pf::perf::now();
}

void refreshSpeech(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 manager = rc::ld32(SpeechManager);
    if (s_speechStream && manager && rc::ld32(manager + SpeechStreamHolder) + 4 == s_speechStream && !cpu.terminate)
        askSpeech(app, cpu, s_speechStream);
    else
        s_speechStream = 0;
}

// Wait hook: while the batch's owner blocks (another lock, Sleep, an object) and only the batch holds the audio
// System lock (the EA mutex's count is 1), the lock is free for the others: inside the update the game code may wait
// for a thread that needs it (the stream service takes its channel lock, then this one; the update polls the channel
// lock with Sleep). It is taken back after the wait, the execution lock released while that waits.
void batchWait(win32::WinApplication* app, const x86::CPU& cpu, bool waiting)
{
    if (s_batchOwner.load(std::memory_order_relaxed) != pf::Thread::currentId())
        return;
    if (waiting)
    {
        if (rc::ld32(AudioSystemLock + AudioLockCount) != 1)
            return;
        s_batchReleased = true;
        audioSystemMutex()->unlock();
        if (pf::perf::enabled())
            pf::perf::audio(pf::perf::AudioBatchReleases, 1);
        return;
    }
    if (!s_batchReleased)
        return;
    s_batchReleased = false;
    win32::Mutex* const mutex = audioSystemMutex();
    if (mutex->tryLock())
        return;
    const uint32_t start = pf::perf::enabled() ? pf::perf::now() : 0;
    {
        const ContextRelease release(app, cpu);
        mutex->lock();
    }
    if (pf::perf::enabled())
        pf::perf::audio(pf::perf::AudioBatchWaitUs, pf::perf::now() - start);
}

// A return address that follows a call instruction: call rel32, call [mem32] / [reg+disp32], call [reg+disp8],
// call reg / [reg].
bool afterCall(x86::reg32 value)
{
    if (value < GameCodeStart + 8 || value >= LibraryCodeEnd)
        return false;
    const uint8_t* code = rc::host(value);
    return code[-5] == 0xe8 || (code[-6] == 0xff && (code[-5] & 0x38) == 0x10) ||
           (code[-3] == 0xff && (code[-2] & 0x38) == 0x10) || (code[-2] == 0xff && (code[-1] & 0x38) == 0x10);
}

// Game thread waiting for the audio System lock (perf_log): its part, the first game code that called in and the
// library code it called (the last library return address below it; the EA mutex's own is skipped).
void lockWaited(uint32_t section, uint32_t stack, uint32_t microseconds)
{
    if (section != AudioSystemLock || pf::Thread::currentId() != s_gameThread)
        return;
    x86::reg32 caller = 0, via = 0;
    for (int i = 1; i < CallerScanWords && !caller; ++i)
    {
        const x86::reg32 value = rc::ld32(stack + 4 * i);
        if (!afterCall(value))
            continue;
        if (value < GameCodeEnd)
            caller = value;
        else if (value != EaMutexReturn)
            via = value;
    }
    pf::perf::audioLockWait(s_part, caller, via, microseconds);
}

}

void configure()
{
    win32::kernel32::setWaitHook(&batchWait);
    s_gameThread = pf::Thread::currentId();
    // perf_log: the game thread's waits for the audio System lock by part.
    if (pf::perf::enabled())
        pf::perf::setCsWaitObserver(&lockWaited);
}

PartScope::PartScope(pf::perf::AudioLockPart part)
    :   m_previous(s_part)
{
    s_part = part;
}

PartScope::~PartScope()
{
    s_part = m_previous;
}

}

namespace native
{

// EAXSound::Update(float) (thiscall): MainLoop's race-frame update holds the audio System lock throughout.
void sub_521fe0(win32::WinApplication* app, x86::CPU& cpu)
{
    using namespace audioupdate;
    const bool mainLoop = rc::ld32(cpu.esp) == MainLoopAudioReturn;
    const PartScope part(pf::perf::AudioLockUpdate);
    const bool batch = mainLoop && app->contextDepth() == 1 && !cpu.terminate &&
                       rc::ld32(GameFlowState) == FlowRacing;
    const uint32_t taken = batch ? batchLock(app, cpu) : 0;
    sub_521fe0_guest(app, cpu);
    if (batch)
    {
        refreshSpeech(app, cpu);
        batchUnlock(app, cpu, taken);
    }
    if (mainLoop && pf::perf::enabled())
        pf::perf::audio(pf::perf::AudioUpdates, 1);
}

// Csis::System::Lock, also the audio System's lock hook: perf_log counts the game thread's takes by part.
void sub_8cf74b(win32::WinApplication* app, x86::CPU& cpu)
{
    using namespace audioupdate;
    if (pf::perf::enabled() && pf::Thread::currentId() == s_gameThread)
        pf::perf::audioLockTaken(s_part);
    const bool mixer = mixsplit::mixes(cpu);
    sub_8cf74b_guest(app, cpu);
    // Counted with the lock held: an answer's count then has every take before it and none after.
    if (!mixer)
        s_takes.fetch_add(1, std::memory_order_relaxed);
}

// The speech stream's idle test (thiscall), true when nothing is queued or less than 100 ms is left.
void sub_50e600(win32::WinApplication* app, x86::CPU& cpu)
{
    using namespace audioupdate;
    if (app->contextDepth() != 1 || rc::ld32(GameFlowState) != FlowRacing ||
        pf::Thread::currentId() != s_gameThread)
    {
        sub_50e600_guest(app, cpu);
        return;
    }
    win32::Mutex* const mutex = audioSystemMutex();
    if (mutex->tryLock())
    {
        askSpeech(app, cpu, cpu.ecx);
        mutex->unlock();
    }
    else if (cpu.ecx != s_speechStream || s_speechTakes != s_takes.load(std::memory_order_relaxed) ||
             pf::perf::now() - s_speechUs > SpeechAnswerUs)
    {
        sub_50e600_guest(app, cpu);
        return;
    }
    cpu.eax = s_speechIdle ? 1 : 0;
    cpu.esp += 4;
}

}
}
