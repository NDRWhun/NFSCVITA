// Cars set up while the front end loads (game flow 1) are set up as front-end cars: LoadedRideInfo's constructor,
// CarRenderInfo's constructor and CarRenderInfo::RefreshParts choose the front-end parts and LOD range only in game
// flow 3. Setting front_end_car_flow (default 1; 0: the game's checks as they are).

#include <lib/winapp.h>
#include <native.h>
#include <platform/config.h>
#include <recomp.h>

namespace nfsc
{

void sub_7d0060_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7e55e0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7d5500_guest(win32::WinApplication* app, x86::CPU& cpu);

namespace
{

const x86::reg32 GameFlowState = 0x00A99BBC;
const x86::reg32 FlowLoadingFrontEnd = 1;
const x86::reg32 FlowInFrontEnd = 3;

typedef void (*Guest)(win32::WinApplication* app, x86::CPU& cpu);

// Runs a translated function with the game flow read as "in front end" while the front end loads.
void asFrontEnd(win32::WinApplication* app, x86::CPU& cpu, Guest guest)
{
    static const bool s_enabled = pf::Config::getBool("front_end_car_flow", true);
    if (!s_enabled || rc::ld32(GameFlowState) != FlowLoadingFrontEnd)
    {
        guest(app, cpu);
        return;
    }
    rc::st32(GameFlowState, FlowInFrontEnd);
    guest(app, cpu);
    if (rc::ld32(GameFlowState) == FlowInFrontEnd)
        rc::st32(GameFlowState, FlowLoadingFrontEnd);
}

}

namespace native
{

// 0x7d0060: LoadedRideInfo::LoadedRideInfo(RideInfo*, int, int, int).
void sub_7d0060(win32::WinApplication* app, x86::CPU& cpu)
{
    asFrontEnd(app, cpu, &sub_7d0060_guest);
}

// 0x7e55e0: CarRenderInfo::CarRenderInfo(RideInfo*): the LOD range +0x30C8/+0x30CC from the RideInfo's front-end pair
// (+0x10/+0x14) in game flow 3, else its first pair (+0x08/+0x0C).
void sub_7e55e0(win32::WinApplication* app, x86::CPU& cpu)
{
    asFrontEnd(app, cpu, &sub_7e55e0_guest);
}

// 0x7d5500: CarRenderInfo::RefreshParts().
void sub_7d5500(win32::WinApplication* app, x86::CPU& cpu)
{
    asFrontEnd(app, cpu, &sub_7d5500_guest);
}

}
}
