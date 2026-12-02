#ifndef NFSC_HUDPORTS_H_
#define NFSC_HUDPORTS_H_

// Native ports of the HUD layer's hot game functions (hudports.cpp).

#include <native.h>
#include <recomp.h>

namespace nfsc { namespace hud {

// The line mesh renderer's draw (0x742df0) natively; the port check's entry.
void fatLineNative(win32::WinApplication* app, x86::CPU& cpu);
// The benchmark summary lines of shadow_fatline and shadow_hudwalk.
void logShadow();
void logWalkShadow();

} }

#endif
