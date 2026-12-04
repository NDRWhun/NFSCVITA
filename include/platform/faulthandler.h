#ifndef PLATFORM_FAULTHANDLER_H_
#define PLATFORM_FAULTHANDLER_H_

#include <cstdint>

// Handlers for data aborts, prefetch aborts and undefined instructions in our process, through the kernel plugin
// kubridge (its exception handler API; the import is weak, so the game starts without it).
// The faulting thread formats a report into a static buffer (no heap, no lock, no C library): thread, registers,
// fault status and address, the pc and lr as ELF addresses, the words on its stack that point into our code, and the
// guest thread it runs with its guest registers. It writes the report, headed by the version and build id, to a file
// opened at start (an empty work file, renamed to ux0:data/NFSCVITA/crash.txt after the report, or crash.txt itself
// when an earlier crash left one: appended), so crash.txt exists only after a crash. It also writes the report to the
// log without the log mutex, then removes the handlers and returns, so the fault happens again and the system ends
// the process as it does without the handler.
// fault_test=1/2/3 (default 0, development builds): 10 s after the first race frame the game thread makes a data abort
// (store to 0x10), an undefined instruction or a prefetch abort (call to 0x8), to check the handler.
namespace pf { namespace watchdog { class Text; } }

namespace pf { namespace faulthandler
{

// Main thread, after the watchdog has started.
void start();
// True when the handlers are registered (kubridge loaded).
bool on();

// The guest side of the report: the guest thread a host thread runs, its registers, and the guest address a fault
// address maps to. Runs on the faulting thread inside the handler: memory reads only, no lock, no allocation.
typedef void (*GuestReporter)(int hostThreadId, uint32_t faultAddress, watchdog::Text& out);
void setGuestReporter(GuestReporter reporter);

// fault_test: the game thread, once a frame (Main_DisplayFrame), only while g_test is set.
extern int g_test;
void testFrame(bool racing);

}}

#endif
