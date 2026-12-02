// VisibleSectionManager::FindClosestBoundary (0x7a03e0, thiscall: list head; point, distance out; ret 8) natively
// (boundary_native), with its leaf callees bBoundingBoxIsInside 0x46fcc0, VisibleSectionBoundary::IsPointInside
// 0x79b620 and GetDistanceOutside 0x79b970, bDistToLine 0x4702d0 and bNormalize 0x46f690 inlined: x87 steps in double,
// the stores to single precision where the translated code makes them. shadow_boundary plans each call natively
// without its list move and compares the translated call's result, distance and list front.

#include "sections.h"
#include "display.h"
#include "guestcall.h"

#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <utility>
#include <vector>

namespace nfsc
{

void sub_7a03e0_guest(win32::WinApplication* app, x86::CPU& cpu);
void sub_7a00f0(win32::WinApplication* app, x86::CPU& cpu);

namespace sections
{

namespace
{

const x86::reg32 NoBoundaryDistance = 0x4b18967f;   // 9999999.0f
const unsigned MaxReports = 16;

int s_native = -1;
int s_shadow = -1;
unsigned s_compared = 0, s_differ = 0, s_reports = 0;

bool nativeOn()
{
    if (s_native < 0)
        s_native = pf::Config::getBool("boundary_native", true) ? 1 : 0;
    return s_native != 0;
}

bool shadowOn()
{
    if (s_shadow < 0)
        s_shadow = pf::Config::getBool("shadow_boundary", false) ? 1 : 0;
    return s_shadow != 0;
}

typedef x86::Float F;

uint32_t bits(float value)
{
    return __builtin_bit_cast(uint32_t, value);
}

// bBoundingBoxIsInside: the point within [min - margin, max + margin] on both axes (a NaN compare passes).
bool boxInside(x86::reg32 min, x86::reg32 max, float px, float py, float margin)
{
    if (F(rc::ldf32(min)) - F(margin) > F(px))
        return false;
    if (F(margin) + F(rc::ldf32(max)) < F(px))
        return false;
    if (F(rc::ldf32(min + 4)) - F(margin) > F(py))
        return false;
    if (F(margin) + F(rc::ldf32(max + 4)) < F(py))
        return false;
    return true;
}

// VisibleSectionBoundary::IsPointInside: even-odd crossings of the edges from each point to the one before it.
bool pointInside(int count, float px, float py, x86::reg32 points)
{
    bool inside = false;
    for (int i = 0; i < count; ++i)
    {
        const x86::reg32 pi = points + 8 * x86::reg32(i);
        const x86::reg32 pj = points + 8 * x86::reg32(i ? i - 1 : count - 1);
        const float yi = rc::ldf32(pi + 4), yj = rc::ldf32(pj + 4);
        const bool spans = (F(yi) <= F(py) && F(py) < F(yj)) || (F(yj) <= F(py) && F(py) < F(yi));
        if (!spans)
            continue;
        const float xi = rc::ldf32(pi), xj = rc::ldf32(pj);
        F x = F(py) - F(yi);
        x *= F(xj) - F(xi);
        x /= F(yj) - F(yi);
        x += F(xi);
        if (x > F(px))
            inside = !inside;
    }
    return inside;
}

// bDistToLine: distance from the point to the segment a-b.
F distToLine(float px, float py, x86::reg32 a, x86::reg32 b)
{
    const float ax = rc::ldf32(a), ay = rc::ldf32(a + 4);
    const float vx = float(F(px) - F(ax));
    const float vy = float(F(py) - F(ay));
    float dx = float(F(rc::ldf32(b)) - F(ax));
    const F rawDy = F(rc::ldf32(b + 4)) - F(ay);
    float dy = float(rawDy);
    const float length = float(std::sqrt(rawDy * F(dy) + F(dx) * F(dx)));
    // bNormalize of (dx, dy) in place; (1, 0) when its single precision length is 0.
    const float norm = float(std::sqrt(F(dy) * F(dy) + F(dx) * F(dx)));
    if (!(norm == 0.0f))
    {
        const F inverse = F(1.0f) / F(norm);
        const float nx = float(inverse * F(dx));
        const float ny = float(inverse * F(dy));
        dx = nx;
        dy = ny;
    }
    else
    {
        dx = 1.0f;
        dy = 0.0f;
    }
    const float t = float(F(vy) * F(dy) + F(vx) * F(dx));
    const F cross = -F(dx) * F(vy) + F(vx) * F(dy);
    if (F(t) < F(0.0f))
        return std::sqrt(cross * cross + F(t) * F(t));
    if (!(F(t) > F(length)))
        return std::fabs(cross);
    const F beyond = F(t) - F(length);
    return std::sqrt(beyond * beyond + cross * cross);
}

// VisibleSectionBoundary::GetDistanceOutside: maxDistance when the point is beyond the box grown by it, 0 inside the
// polygon, else the nearest edge distance below maxDistance.
F distanceOutside(x86::reg32 boundary, float px, float py, float maxDistance)
{
    const x86::reg32 min = boundary + 0x18, max = boundary + 0x20, points = boundary + 0x30;
    const int count = int8_t(rc::ld8(boundary + 0xa));
    if (!boxInside(min, max, px, py, maxDistance))
        return F(maxDistance);
    if (boxInside(min, max, px, py, 0.0f) && pointInside(count, px, py, points))
        return F(0.0f);
    float nearest = maxDistance;
    for (int i = 0; i < count; ++i)
    {
        const int j = (i + 1) % count;
        const F d = distToLine(px, py, points + 8 * x86::reg32(i), points + 8 * x86::reg32(j));
        if (d < F(nearest))
            nearest = float(d);
    }
    return F(nearest);
}

struct Result
{
    x86::reg32 boundary;
    uint32_t distance;
    bool inside;
};

// The walk of the list from its head; the boundary holding the point moves to the front when move is set.
template< bool Move >
Result closest(win32::WinApplication* app, const x86::CPU& cpu, x86::reg32 head, x86::reg32 point)
{
    const float px = rc::ldf32(point), py = rc::ldf32(point + 4);
    Result r{ 0, NoBoundaryDistance, false };
    for (x86::reg32 node = rc::ld32(head); node != head; node = rc::ld32(node))
    {
        if (boxInside(node + 0x18, node + 0x20, px, py, 0.0f) &&
            pointInside(int8_t(rc::ld8(node + 0xa)), px, py, node + 0x30))
        {
            if (Move)
            {
                const x86::reg32 next = rc::ld32(node), previous = rc::ld32(node + 4);
                rc::st32(previous, next);
                rc::st32(next + 4, previous);
                const x86::reg32 first = rc::ld32(head);
                rc::st32(head, node);
                rc::st32(first + 4, node);
                rc::st32(node + 4, head);
                rc::st32(node, first);
            }
            r.boundary = node;
            r.distance = 0;
            r.inside = true;
            return r;
        }
        const F d = distanceOutside(node, px, py, __builtin_bit_cast(float, r.distance));
        if (!r.boundary || d < F(__builtin_bit_cast(float, r.distance)))
        {
            r.distance = bits(float(d));
            r.boundary = node;
        }
        if (Move)
            app->allowPreemptionInLoop(cpu);
    }
    return r;
}

void report(const char* what)
{
    ++s_differ;
    if (s_reports >= MaxReports)
        return;
    ++s_reports;
    pf::logInfo("shadow_boundary: call %u: %s", s_compared, what);
}

// The native plan (no list move, no stores), then the translated call; compared: the boundary, the distance and,
// when the point was inside one, that boundary at the front.
void shadow(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 head = cpu.ecx;
    const x86::reg32 point = rc::ld32(cpu.esp + 4);
    const x86::reg32 out = rc::ld32(cpu.esp + 8);
    const Result plan = closest<false>(app, cpu, head, point);
    sub_7a03e0_guest(app, cpu);
    if (cpu.terminate)
        return;
    ++s_compared;
    char text[160];
    if (cpu.eax != plan.boundary || (out && rc::ld32(out) != plan.distance) ||
        (plan.inside && rc::ld32(head) != plan.boundary))
    {
        snprintf(text, sizeof(text), "boundary T %08x N %08x, distance T %08x N %08x, front %08x",
                 unsigned(cpu.eax), unsigned(plan.boundary), unsigned(out ? rc::ld32(out) : 0),
                 unsigned(plan.distance), unsigned(rc::ld32(head)));
        report(text);
    }
}

}

void findClosestBoundaryNative(win32::WinApplication* app, x86::CPU& cpu)
{
    const x86::reg32 point = rc::ld32(cpu.esp + 4);
    const x86::reg32 out = rc::ld32(cpu.esp + 8);
    const Result r = closest<true>(app, cpu, cpu.ecx, point);
    if (out)
        rc::st32(out, r.distance);
    cpu.eax = r.boundary;
    cpu.esp += 12;
}

void findClosestBoundary(win32::WinApplication* app, x86::CPU& cpu)
{
    if (shadowOn())
        shadow(app, cpu);
    else if (nativeOn())
        findClosestBoundaryNative(app, cpu);
    else
        sub_7a03e0_guest(app, cpu);
}

namespace
{

// VisibleSectionManager: the boundary list head, and the drivable section list head 0x10 above it.
const x86::reg32 Manager = 0x00b69cd0;
const x86::reg32 DrivableHead = Manager + 0x10;
// FindDrivableSection(bVector3)'s largest distance outside the nearest boundary (0.1f at 0x9c27b0).
const float MaxOutside = 0.1f;
// Longest list the copy walks.
const size_t MaxNodes = 65536;

int s_copyOn = -1;
// The lists' order when the overlapped display call started (game thread), then the display thread's.
bool s_copied = false;
std::vector<x86::reg32> s_boundaries;
std::vector<x86::reg32> s_drivables;
// Nodes the display thread moved to the front of a list (head, node), in order. With section_copy_late the display
// thread reads the copy only after s_copyPending (below) is clear.
std::vector<std::pair<x86::reg32, x86::reg32>> s_moves;
// Check at the barrier: the drivable sections the display thread's lookups returned, the depth table's count and
// address at the copy, the calls with a copy, its lookups, the calls whose lists or depth table changed during the
// call and the returned sections no longer in the list then.
std::vector<x86::reg32> s_results;
x86::reg32 s_depthCount = 0, s_depthTable = 0;
unsigned s_copyCalls = 0, s_copyLookups = 0, s_copyChanged = 0, s_copyStale = 0, s_copyReports = 0;

bool copyOn()
{
    if (s_copyOn < 0)
        s_copyOn = pf::Config::getBool("section_copy", true) ? 1 : 0;
    return s_copyOn != 0;
}

// section_copy_check=0 leaves out the check of the copy at each barrier (it only reports).
int s_checkOn = -1;

bool checkOn()
{
    if (s_checkOn < 0)
        s_checkOn = pf::Config::getBool("section_copy_check", false) ? 1 : 0;
    return s_checkOn != 0;
}

// section_copy_late: set from before the display thread starts until the game thread has taken the copy; the display
// thread's waits for it (perf_log).
int s_lateOn = -1;
std::atomic<bool> s_copyPending{false};
std::atomic<uint32_t> s_copyWaits{0};
std::atomic<uint32_t> s_copyWaitUs{0};

bool copyList(x86::reg32 head, std::vector<x86::reg32>& nodes)
{
    nodes.clear();
    for (x86::reg32 node = rc::ld32(head); node != head; node = rc::ld32(node))
    {
        if (!node || nodes.size() >= MaxNodes)
            return false;
        nodes.push_back(node);
    }
    return true;
}

// The node at index to the front of the copy, the move kept for the barrier.
void moveCopyToFront(std::vector<x86::reg32>& nodes, size_t index, x86::reg32 head)
{
    const x86::reg32 node = nodes[index];
    nodes.erase(nodes.begin() + index);
    nodes.insert(nodes.begin(), node);
    s_moves.emplace_back(head, node);
}

// FindDrivableSection(int) on the copy: the first section numbered number, moved to the front.
x86::reg32 drivableSection(int number)
{
    for (size_t i = 0; i < s_drivables.size(); ++i)
    {
        const x86::reg32 node = s_drivables[i];
        if (int16_t(rc::ld16(node + 0xc)) == number)
        {
            moveCopyToFront(s_drivables, i, DrivableHead);
            s_results.push_back(node);
            return node;
        }
    }
    return 0;
}

// The list's members, sorted, as now in guest memory and in the copy: equal unless the list changed during the call.
bool sameMembers(x86::reg32 head, const std::vector<x86::reg32>& copy, std::vector<x86::reg32>& live)
{
    if (!copyList(head, live) || live.size() != copy.size())
        return false;
    std::vector<x86::reg32> copied(copy);
    std::sort(live.begin(), live.end());
    std::sort(copied.begin(), copied.end());
    return live == copied;
}

// Game thread at the barrier: the copied lists against the lists now, and the returned sections against the list.
void checkCopy()
{
    static std::vector<x86::reg32> s_liveBoundaries, s_liveDrivables;
    const bool boundaries = sameMembers(Manager, s_boundaries, s_liveBoundaries);
    const bool drivables = sameMembers(DrivableHead, s_drivables, s_liveDrivables);
    const bool depth = rc::ld32(Manager + 0x5c) == s_depthCount && rc::ld32(Manager + 0x60) == s_depthTable;
    unsigned stale = 0;
    for (const x86::reg32 result : s_results)
    {
        if (!std::binary_search(s_liveDrivables.begin(), s_liveDrivables.end(), result))
            ++stale;
    }
    s_copyStale += stale;
    if (boundaries && drivables && depth && !stale)
        return;
    ++s_copyChanged;
    if (s_copyReports >= MaxReports)
        return;
    ++s_copyReports;
    pf::logInfo("section_copy: call %u: lists changed during the display call (boundaries %s, drivable sections %s, "
                "depth table %s), %u of %u returned sections not in the list", s_copyCalls,
                boundaries ? "same" : "changed", drivables ? "same" : "changed", depth ? "same" : "changed", stale,
                unsigned(s_results.size()));
}

}

void copyForDisplay()
{
    s_moves.clear();
    s_results.clear();
    s_moves.reserve(256);
    s_results.reserve(256);
    s_copied = copyOn() && copyList(Manager, s_boundaries) && copyList(DrivableHead, s_drivables);
    if (s_copied)
    {
        ++s_copyCalls;
        s_depthCount = rc::ld32(Manager + 0x5c);
        s_depthTable = rc::ld32(Manager + 0x60);
    }
    s_copyPending.store(false, std::memory_order_release);
}

bool lateCopy()
{
    if (s_lateOn < 0)
        s_lateOn = pf::Config::getBool("section_copy_late", true) ? 1 : 0;
    return s_lateOn != 0;
}

void beginLateCopy()
{
    s_copyPending.store(true, std::memory_order_seq_cst);
}

void waitCopy()
{
    if (!s_copyPending.load(std::memory_order_acquire))
        return;
    const uint32_t start = pf::perf::now();
    while (s_copyPending.load(std::memory_order_acquire))
        __asm__ volatile("yield");
    s_copyWaits.fetch_add(1, std::memory_order_relaxed);
    s_copyWaitUs.fetch_add(pf::perf::now() - start, std::memory_order_relaxed);
}

void takeCopyWaits(uint32_t& count, uint32_t& microseconds)
{
    count = s_copyWaits.exchange(0, std::memory_order_relaxed);
    microseconds = s_copyWaitUs.exchange(0, std::memory_order_relaxed);
}

void replayDisplayMoves()
{
    if (s_copied && checkOn())
        checkCopy();
    s_copied = false;
    for (const std::pair<x86::reg32, x86::reg32>& move : s_moves)
    {
        const x86::reg32 head = move.first;
        x86::reg32 node = rc::ld32(head);
        size_t walked = 0;
        while (node != head && node != move.second && node && ++walked < MaxNodes)
            node = rc::ld32(node);
        if (node != move.second || rc::ld32(head) == node)
            continue;
        const x86::reg32 next = rc::ld32(node), previous = rc::ld32(node + 4);
        rc::st32(previous, next);
        rc::st32(next + 4, previous);
        const x86::reg32 first = rc::ld32(head);
        rc::st32(head, node);
        rc::st32(first + 4, node);
        rc::st32(node + 4, head);
        rc::st32(node, first);
    }
    s_moves.clear();
}

bool findDrivableOnCopy(win32::WinApplication* app, x86::CPU& cpu)
{
    if (cpu.ecx != Manager || !display::concurrent() || !display::onDisplayThread(cpu))
        return false;
    waitCopy();
    if (!s_copied)
        return false;
    const x86::reg32 point = rc::ld32(cpu.esp + 4);
    const float px = rc::ldf32(point), py = rc::ldf32(point + 4);
    ++s_copyLookups;
    // FindClosestBoundary on the copy.
    Result r{ 0, NoBoundaryDistance, false };
    for (size_t i = 0; i < s_boundaries.size(); ++i)
    {
        const x86::reg32 node = s_boundaries[i];
        if (boxInside(node + 0x18, node + 0x20, px, py, 0.0f) &&
            pointInside(int8_t(rc::ld8(node + 0xa)), px, py, node + 0x30))
        {
            moveCopyToFront(s_boundaries, i, Manager);
            r = Result{ node, 0, true };
            break;
        }
        const F d = distanceOutside(node, px, py, __builtin_bit_cast(float, r.distance));
        if (!r.boundary || d < F(__builtin_bit_cast(float, r.distance)))
        {
            r.distance = bits(float(d));
            r.boundary = node;
        }
    }
    x86::reg32 result = 0;
    if (F(__builtin_bit_cast(float, r.distance)) > F(MaxOutside))
        result = 0;
    else if (!r.boundary)
        return false;
    else
    {
        const x86::reg32 b = r.boundary;
        int number = int16_t(rc::ld16(b + 8));
        if (rc::ld16(b + 0xc))
        {
            const x86::CPU guest = callGuest(app, cpu, &sub_7a00f0, Manager, { point });
            if (guest.terminate)
            {
                cpu.terminate = true;
                return true;
            }
            const x86::reg32 depth = guest.eax;
            if (depth && depth == rc::ld32(b + 0x10))
                number = int16_t(rc::ld16(b + 0xc));
            else if (depth && depth == rc::ld32(b + 0x14))
                number = int16_t(rc::ld16(b + 0xe));
        }
        result = drivableSection(number);
    }
    cpu.eax = result;
    cpu.esp += 8;
    return true;
}

void logShadow()
{
    if (s_copyCalls)
        pf::logInfo("section_copy: %u display calls on a copy, %u lookups, %u calls whose lists changed during the "
                    "call, %u returned sections not in the list at the barrier", s_copyCalls, s_copyLookups,
                    s_copyChanged, s_copyStale);
    if (s_shadow <= 0)
        return;
    pf::logInfo("shadow_boundary: %u calls compared, %u differ", s_compared, s_differ);
}

}
}
