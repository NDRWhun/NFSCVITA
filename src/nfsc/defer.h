#ifndef NFSC_DEFER_H_
#define NFSC_DEFER_H_

// The sim posts a world, a render and a camera update event at the end of every sim step, and the event flush runs
// each between the steps. The port queues the three updates with their step's time instead and runs them in the same
// order once the flush that ran the steps returns, so they see the state after the frame's last step.
namespace nfsc { namespace defer {

// Reads serial_detail (development builds); before guest code runs.
void configure();

// serial_detail=1 with perf_log while the queued updates run: their vehicle and camera parts are timed.
bool detailTiming();

}}

#endif
