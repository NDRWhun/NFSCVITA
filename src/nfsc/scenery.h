#ifndef NFSC_SCENERY_H_
#define NFSC_SCENERY_H_

// Scenery culling: the native per-instance cull (displayports.cpp).

#include <native.h>
#include <recomp.h>

namespace nfsc { namespace scenery {

// ScenerySectionHeader::DrawAScenery (0x79fa60), native.
void drawAScenery(win32::WinApplication* app, x86::CPU& cpu);

}}

#endif
