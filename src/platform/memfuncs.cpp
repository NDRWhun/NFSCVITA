#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <cstddef>

// The compiler lowers memmove to these run-time helpers; the toolchain's own version copies one byte at a time.
// They forward to the system library's copy, as memmove itself already does.
extern "C"
{

void __aeabi_memmove(void* destination, const void* source, size_t count)
{
    sceClibMemmove(destination, source, count);
}

void __aeabi_memmove4(void* destination, const void* source, size_t count)
{
    sceClibMemmove(destination, source, count);
}

void __aeabi_memmove8(void* destination, const void* source, size_t count)
{
    sceClibMemmove(destination, source, count);
}

// Initialisation of function-local statics. The C++ library's versions are built for the case that no pthread library is
// linked, as here: a thread that reaches a static while another one initialises it ends the process ("recursive
// initialisation"). These make it wait. Bit 0 of the guard: initialised (the compiler tests it first); bit 8: a thread is
// at it.
const int GuardDone = 1;
const int GuardBusy = 0x100;
const SceUInt GuardWaitUs = 100;

int __cxa_guard_acquire(int* guard)
{
    for (;;)
    {
        int state = 0;
        if (__atomic_compare_exchange_n(guard, &state, GuardBusy, false, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
            return 1;
        if (state & GuardDone)
            return 0;
        // Sleeps, so the other thread gets on whatever its priority.
        sceKernelDelayThread(GuardWaitUs);
    }
}

void __cxa_guard_release(int* guard)
{
    __atomic_store_n(guard, GuardDone, __ATOMIC_RELEASE);
}

void __cxa_guard_abort(int* guard)
{
    __atomic_store_n(guard, 0, __ATOMIC_RELEASE);
}

}
