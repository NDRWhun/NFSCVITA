// The mixer rate is set twice: the DAC set-up 0x8a8396 stores the float at 0xa03990 (also the reverb's rate cap in
// 0x89a287), then RWAudioCoreWrapper::Initialize 0x5177f0 sends the integer at 0xa59a70 as the DAC's rate command.
// The port mixes at 24000 Hz, one of the DAC's rates (0xa04240), instead of the game's 48000 (half the mixing work).

#include "mixrate.h"

#include <recomp.h>

namespace nfsc { namespace mixrate {

namespace
{

constexpr x86::reg32 SetupRate = 0xa03990;
constexpr x86::reg32 CommandRate = 0xa59a70;
constexpr int Rate = 24000;

}

void install()
{
    rc::stf32(SetupRate, float(Rate));
    rc::st32(CommandRate, x86::reg32(Rate));
}

}}
