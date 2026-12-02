#include <platform/cores.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/error.h>
#include <psp2/kernel/threadmgr.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace pf { namespace cores
{

namespace
{

// The probe thread gets this long to report where it ran.
const SceUInt ProbeTimeoutUs = 200000;

const char* const s_names[RoleCount] = { "game", "render", "main", "audio", "helper", "io", "mixer", "timer" };

// core3_use names, in User order.
const char* const s_userNames[UserCount] =
{
    "audio", "timer", "helper", "io", "mixwork", "audioupdate", "gxm", "movie", "display"
};

// Core of each role without and with core 3. The mixer shares the render core, which the render thread leaves
// mostly idle, apart from the helpers and file threads, so a helper the game thread hands the lock to does not wait
// behind it. With core 3 the audio output and timer threads join the helpers there, leaving core 2 to the display
// thread.
const int s_layout[2][RoleCount] =
{
    { 0, 1, 0, 2, 2, 2, 1, 2 },
    { 0, 1, 0, 3, 3, 3, 1, 3 },
};

// The core-3 user of each role, or UserCount for roles that never run there.
const User s_roleUser[RoleCount] =
{
    UserCount, UserCount, UserCount, UseAudio, UseHelper, UseIo, UserCount, UseTimer
};

bool s_core3 = false;
unsigned s_users = 0;

// core3_burst: the burst thread's length and period.
uint32_t s_burstMs = 0;
uint32_t s_burstEveryMs = 0;

int probeEntry(SceSize, void*)
{
    return sceKernelGetCpuId();
}

// Core 3 is usable when a thread created with its mask is accepted and actually runs there.
bool probeCore3()
{
    const SceUID id = sceKernelCreateThread("core3_probe",&probeEntry, Thread::PriorityHigh, 4096, 0,
                                            Thread::Cpu3, nullptr);
    if (id < 0)
    {
        logInfo("cores: a core 3 thread is refused (0x%08x)", id);
        return false;
    }
    int cpu = -1;
    bool ran = false;
    int result = sceKernelStartThread(id, 0, nullptr);
    if (result >= 0)
    {
        SceUInt timeout = ProbeTimeoutUs;
        result = sceKernelWaitThreadEnd(id, &cpu, &timeout);
        ran = result >= 0;
    }
    if (!ran)
    {
        // A thread that never got the core cannot be deleted; it is left to finish whenever it runs.
        logInfo("cores: the core 3 probe did not run (0x%08x)", result);
        return false;
    }
    sceKernelDeleteThread(id);
    if (cpu != 3)
        logInfo("cores: the core 3 probe ran on core %d", cpu);
    return cpu == 3;
}

// The core3_use list: comma-separated user names, "all" or "none".
unsigned parseUsers(const char* list)
{
    unsigned users = 0;
    const unsigned all = (1u << UserCount) - 1;
    while (*list)
    {
        const char* end = strchr(list, ',');
        const size_t length = end ? size_t(end - list) : strlen(list);
        bool known = false;
        if (length == 3 && strncmp(list, "all", 3) == 0)
        {
            users = all;
            known = true;
        }
        else if (length == 4 && strncmp(list, "none", 4) == 0)
        {
            known = true;
        }
        for (int i = 0; i < UserCount && !known; ++i)
        {
            if (strlen(s_userNames[i]) == length && strncmp(list, s_userNames[i], length) == 0)
            {
                users |= 1u << i;
                known = true;
            }
        }
        if (!known && length)
            logError("cores: core3_use names an unknown thread kind '%.*s'", int(length), list);
        list += length;
        if (*list == ',')
            ++list;
    }
    return users;
}

// Spins on core 3 for s_burstMs every s_burstEveryMs, at the priority of the audio output thread.
int burstEntry(void*)
{
    volatile uint32_t sink = 0;
    for (;;)
    {
        sleepMs(s_burstEveryMs);
        const uint64_t end = ticksUs() + uint64_t(s_burstMs) * 1000;
        do
        {
            for (int i = 0; i < 1024; ++i)
                sink = sink + 1;
        } while (ticksUs() < end);
    }
    return 0;
}

}

void init()
{
    const bool allowed = Config::getBool("core3", true);
    s_core3 = allowed && probeCore3();
    s_users = s_core3 ? parseUsers(Config::getString("core3_use", "all")) : 0;
    const int lower = s_core3 ? std::min(std::max(Config::getInt("core3_lower", 0), 0), 127) : 0;
    Thread::setCore3Lower(lower);
    Thread::setCurrentCpuMask(mask(Main));
    logInfo("cores: %s; game %d, render %d, main %d, audio %d, timer %d, helpers %d, io %d, mixer %d",
            s_core3 ? "core 3 available (CapUnlocker)" : allowed ? "cores 0-2" : "cores 0-2 (core3=0)",
            core(Game), core(Render), core(Main), core(Audio), core(Timer), core(Helper), core(Io), core(Mixer));
    if (!s_core3)
        return;
    char used[96] = "";
    for (int i = 0; i < UserCount; ++i)
    {
        if (s_users & (1u << i))
            snprintf(used + strlen(used), sizeof(used) - strlen(used), "%s%s", used[0] ? "," : "", s_userNames[i]);
    }
    logInfo("cores: on core 3: %s; their priorities %d steps lower (core3_lower)", used[0] ? used : "none", lower);
    s_burstMs = uint32_t(std::min(std::max(Config::getInt("core3_burst", 0), 0), 5000));
    if (!s_burstMs)
        return;
    s_burstEveryMs = uint32_t(std::min(std::max(Config::getInt("core3_burst_every", 10), 1), 3600)) * 1000;
    // Lives until the process exits.
    Thread* thread = new Thread("core3_burst", &burstEntry, nullptr, Thread::PriorityHigh, 16 * 1024, Thread::Cpu3);
    thread->start();
    logInfo("cores: core3_burst: a thread spins on core 3 for %u ms every %u s at priority %d", unsigned(s_burstMs),
            unsigned(s_burstEveryMs / 1000), Thread::PriorityHigh + lower);
}

bool hasCore3()
{
    return s_core3;
}

bool core3For(User user)
{
    return s_core3 && (s_users & (1u << user)) != 0;
}

int core(Role role)
{
    const User user = s_roleUser[role];
    return s_layout[user != UserCount && core3For(user) ? 1 : 0][role];
}

int mask(Role role)
{
    return Thread::Cpu0 << core(role);
}

const char* name(Role role)
{
    return s_names[role];
}

}}
