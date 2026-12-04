// The scenery culling overrides: the scenery tree walk and its callees run translated, the per-instance cull
// (DrawAScenery) natively (displayports.cpp). The scenery submission (StuffScenery) is in framephases.cpp.

#include "scenery.h"

namespace nfsc
{

// Translated bodies of the overridden guest functions.
void sub_79fdb0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_559bd0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7472d0_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace native
{

// ScenerySectionHeader::TreeCull (0x79fdb0).
void sub_79fdb0(win32::WinApplication* app, x86::CPU& cpu)
{
    sub_79fdb0_guest(app, cpu);
}

// ScenerySectionHeader::DrawAScenery (0x79fa60, thiscall: index, cull info, visibility state; ret 0xc).
void sub_79fa60(win32::WinApplication* app, x86::CPU& cpu)
{
    scenery::drawAScenery(app, cpu);
}

// eView::GetVisibleState (0x559bd0, thiscall: box min, box max, matrix; ret 0xc), a jump to 0x71b630.
void sub_559bd0(win32::WinApplication* app, x86::CPU& cpu)
{
    sub_559bd0_guest(app, cpu);
}

// StuffScenery's light context set-up (0x7472d0, cdecl: context, light database, matrix, camera, eye, view, solid
// flags).
void sub_7472d0(win32::WinApplication* app, x86::CPU& cpu)
{
    sub_7472d0_guest(app, cpu);
}

}
}
