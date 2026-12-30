#ifndef NFSC_MIXSPLIT_H_
#define NFSC_MIXSPLIT_H_

#include <cpu.h>

// The audio mixer's SND11 block service on a worker thread (mixsplit.cpp).
namespace nfsc { namespace mixsplit {

// The calling guest thread is the mixer's: the DAC thread or the worker (which has its id).
bool mixes(const x86::CPU& cpu);

}}

#endif
