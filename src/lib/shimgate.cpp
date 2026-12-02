#include <lib/shimgate.h>

namespace win32 { namespace shimgate
{

std::atomic<int> g_open{0};
EnterFn g_enter = nullptr;
LeaveFn g_leave = nullptr;
std::atomic<x86::reg32> g_skipBlock{0};

void install(EnterFn enter, LeaveFn leave)
{
    g_enter = enter;
    g_leave = leave;
}

}}
