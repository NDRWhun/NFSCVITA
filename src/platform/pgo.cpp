#include <platform/pgo.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/watchdog.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <cstdio>
#include <string>

extern "C" {
#ifndef NFSC_PGO_GCOV
int __llvm_profile_runtime = 0;
#endif
// src/platform/pgo_writer.c (clang), src/platform/pgo_gcov.cpp (gcc)
int nfsc_profile_write(FILE* file);
}

namespace pf { namespace pgo
{

namespace
{

// pgo_interval: seconds between writes, 0 for none until the exit.
uint32_t s_intervalMs = 30 * 1000;

std::string s_path;
LwMutex s_lock("pgo");
Thread* s_thread = nullptr;

int writerEntry(void*)
{
    for (;;)
    {
        sleepMs(s_intervalMs);
        write();
    }
    return 0;
}

}

void start(const char* path)
{
    s_path = path;
    const int seconds = Config::getInt("pgo_interval", 30);
    if (seconds <= 0)
    {
        logInfo("pgo: profile written at the exit only (pgo_interval=0)");
        return;
    }
    s_intervalMs = uint32_t(seconds) * 1000;
    s_thread = new Thread("pgo_writer", &writerEntry, nullptr, Thread::PriorityLow, 64 * 1024);
    s_thread->start();
}

// Writes path.part, then renames it to path.
void write()
{
    LwLockGuard guard(s_lock);
    if (s_path.empty())
        return;
    const watchdog::FileCall call("pgo write");
    const std::string part = s_path + ".part";
    FILE* file = fopen(part.c_str(), "wb");
    if (!file)
    {
        logError("pgo: cannot create %s", part.c_str());
        return;
    }
    const bool written = nfsc_profile_write(file) == 0;
    const long size = ftell(file);
    if (fclose(file) != 0 || !written)
    {
        logError("pgo: writing %s failed", part.c_str());
        return;
    }
    remove(s_path.c_str());
    if (rename(part.c_str(), s_path.c_str()) != 0)
    {
        logError("pgo: renaming %s failed", part.c_str());
        return;
    }
    logInfo("pgo: %ld bytes written to %s", size, s_path.c_str());
}

}}
