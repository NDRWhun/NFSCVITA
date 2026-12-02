#ifndef PLATFORM_CORES_H_
#define PLATFORM_CORES_H_

// CPU core layout. The Vita gives applications cores 0-2; CapUnlocker also opens core 3 (the system core). Each
// kind of thread has a role and runs on that role's core (a pf::Thread::Cpu mask).
//
//   role     without core 3   with core 3   threads
//   Game     0                0             guest game thread
//   Render   1                1             GXM render thread
//   Main     0                0             process main thread (guest message loop and game loop)
//   Audio    2                3             SceAudioOut mixer
//   Helper   2                3             other guest threads
//   Io       2                3             guest file reading threads
//   Mixer    1                1             guest audio mixer thread (runs without the execution lock)
//   Timer    2                3             timer service (guest timer callbacks)

namespace pf { namespace cores
{

enum Role
{
    Game,
    Render,
    Main,
    Audio,
    Helper,
    Io,
    Mixer,
    Timer,
    RoleCount
};

// Threads that may run on core 3; the setting core3_use names those that do (all by default).
enum User
{
    UseAudio,           // SceAudioOut mixer (role Audio)
    UseTimer,           // timer service (role Timer)
    UseHelper,          // guest helper threads (role Helper)
    UseIo,              // guest file threads and the world texture builder (role Io)
    UseMixwork,         // the audio mixer's block service worker (nfsc/mixsplit.cpp)
    UseAudioUpdate,     // the race frames' audio update thread (audio_parallel)
    UseGxm,             // GXM command list helper
    UseMovie,           // movie decode threads
    UseDisplay,         // the display thread with display_core=3
    UserCount
};

// Probes core 3 (unless the setting core3=0 turns it off), reads the core-3 experiment settings (core3_use,
// core3_lower, core3_burst), moves the calling (main) thread to the Main core and logs the layout. Call once at
// start-up, before threads with a role are created.
void init();

// True when user threads may run on core 3.
bool hasCore3();
// True when core 3 is available and core3_use names the user.
bool core3For(User user);
// Core number (0-3) and pf::Thread::Cpu mask of a role.
int core(Role role);
int mask(Role role);
const char* name(Role role);

// The GXM render thread's affinity.
inline int renderCore() { return core(Render); }
inline int renderMask() { return mask(Render); }

}}

#endif
