#ifndef PLATFORM_HOSTHEAP_H_
#define PLATFORM_HOSTHEAP_H_

#include <cstdint>

// The host heap (the C library heap, one memblock of _newlib_heap_size_user bytes; malloc and operator new). Every
// allocation goes through this module (the link wraps malloc, free, calloc, realloc and memalign, and operator new and
// delete are defined here):
// - a failed allocation is logged with its size, caller and the heap state; operator new then stops the process with
//   a fatal line (it could not go on anyway); malloc returns null to its caller after the line;
// - host_heap_reserve=<KB> keeps that much allocated from start-up and frees it at the first failure, so the process
//   can still log and stop cleanly;
// - heap_owners=1 counts the live bytes of every allocation site (caller address) and logs the largest in the perf
//   lines (heap_owners_lines sites, by live bytes, with the change since the previous line).
// abort, failed C library assertions and std::terminate also end with a fatal line naming their caller.
namespace pf { namespace hostheap {

// Reads the switches (after the configuration is loaded); allocations before this are not counted by owner.
void configure();

struct Stats
{
    uint32_t capKb;         // the heap memblock
    uint32_t takenKb;       // sbrk high-water (mallinfo arena)
    uint32_t usedKb;        // in use (mallinfo uordblks)
    uint32_t roomKb;        // largest request that can still succeed at the top: cap - taken + the free top chunk
    uint32_t failures;      // failed allocations so far
};
Stats stats();
// Failed allocations so far; takes no lock (the watchdog's heartbeat).
uint32_t failures();

// heap_owners: one perf line with the largest owners; nothing when off.
void logOwners();

}}

#endif
