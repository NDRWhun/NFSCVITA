#ifndef NFSC_AUDIOUPDATE_H_
#define NFSC_AUDIOUPDATE_H_

// The game's per-frame audio update (EAXSound::Update 0x521fe0, MainLoop's call): in race frames it takes the audio
// System lock once and holds it to its end; the lock is free while the update blocks on something else.

#include <lib/winapp.h>
#include <platform/perf.h>

namespace nfsc { namespace audioupdate {

// Before guest code runs.
void configure();

// Game thread, perf_log: what it is doing, for its waits for the audio System lock.
class PartScope
{
public:
    explicit PartScope(pf::perf::AudioLockPart part);
    ~PartScope();

private:
    PartScope(const PartScope&) = delete;
    PartScope& operator=(const PartScope&) = delete;
    const pf::perf::AudioLockPart m_previous;
};

}}

#endif
