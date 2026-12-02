#include <platform/hostheap.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <psp2/kernel/sysmem.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cxxabi.h>
#include <exception>
#include <malloc.h>
#include <new>

// The C library's own functions, reached through the link's --wrap of malloc, free, calloc, realloc and memalign.
extern "C" {
void* __real_malloc(size_t size);
void  __real_free(void* block);
void* __real_realloc(void* block, size_t size);
void* __real_memalign(size_t alignment, size_t size);
// The heap memblock's size (the C library's start-up code).
unsigned int _get_vita_heap_size(void);
}

namespace pf { namespace hostheap {

namespace
{

// heap_owners: 8 bytes before each block counted by owner: a tag (the block's address xor Magic), the owner's slot
// and the distance from the C library's block in 8-byte units. Blocks from before configure() or from the C library's
// internal calls have no such header; free tells them apart by the tag.
struct Header
{
    uint32_t tag;
    uint16_t site;
    uint16_t offset8;
};
static_assert(sizeof(Header) == 8, "the header keeps the C library's 8-byte alignment");
const uint32_t Magic = 0x4f57e3a5u;

// Owners by caller address, open addressing; slot 0 collects the callers that find no free slot.
const uint32_t SiteBits = 12;
const uint32_t SiteCount = 1u << SiteBits;
const uint32_t SiteProbes = 32;
struct Site
{
    uint32_t pc;
    uint32_t live;          // bytes, the C library's block sizes with the headers
    uint32_t count;         // blocks
    uint32_t reported;      // live at the last line
};
Site s_sites[SiteCount];

bool s_owners = false;
int s_ownerLines = 10;
// heap_owners_min: smaller blocks get no header and are not counted (the line gives the rest as uncounted).
size_t s_ownerMinBytes = 256;
alignas(LwMutex) unsigned char s_lockStorage[sizeof(LwMutex)];
LwMutex* s_lock = nullptr;
// Runtime address minus ELF address of the code (the text memblock's base minus the ELF's 0x81000000).
uint32_t s_elfOffset = 0;

std::atomic<void*> s_reserve{nullptr};
uint32_t s_reserveKb = 0;
std::atomic<uint32_t> s_failures{0};

inline uint32_t caller(void* address)
{
    return uint32_t(reinterpret_cast<uintptr_t>(address));
}

uint32_t elf(uint32_t address)
{
    return address - s_elfOffset;
}

uint16_t account(uint32_t pc, uint32_t bytes)
{
    LwLockGuard guard(*s_lock);
    uint32_t slot = ((pc >> 1) * 2654435761u) >> (32 - SiteBits);
    uint16_t index = 0;
    for (uint32_t probe = 0; probe < SiteProbes; ++probe, slot = (slot + 1) & (SiteCount - 1))
    {
        if (slot == 0)
            continue;
        if (s_sites[slot].pc == pc || s_sites[slot].pc == 0)
        {
            s_sites[slot].pc = pc;
            index = uint16_t(slot);
            break;
        }
    }
    s_sites[index].live += bytes;
    ++s_sites[index].count;
    return index;
}

void unaccount(uint16_t index, uint32_t bytes)
{
    LwLockGuard guard(*s_lock);
    s_sites[index].live -= bytes;
    --s_sites[index].count;
}

// The header of a block counted by owner, or null.
Header* header(void* block)
{
    if (!block || (reinterpret_cast<uintptr_t>(block) & 7))
        return nullptr;
    Header* h = reinterpret_cast<Header*>(static_cast<unsigned char*>(block) - sizeof(Header));
    if (h->tag != (caller(block) ^ Magic) || h->site >= SiteCount || h->offset8 == 0)
        return nullptr;
    return h;
}

void* counted(size_t size, size_t alignment, uint32_t pc)
{
    const size_t pad = alignment > sizeof(Header) ? alignment : sizeof(Header);
    if (size > size_t(-1) - pad || pad / 8 > 0xffff)
        return nullptr;
    void* real = alignment > sizeof(Header) ? __real_memalign(alignment, size + pad) : __real_malloc(size + pad);
    if (!real)
        return nullptr;
    unsigned char* block = static_cast<unsigned char*>(real) + pad;
    Header* h = reinterpret_cast<Header*>(block - sizeof(Header));
    h->site = account(pc, uint32_t(malloc_usable_size(real)));
    h->offset8 = uint16_t(pad / 8);
    h->tag = caller(block) ^ Magic;
    return block;
}

void release(void* block)
{
    if (!block)
        return;
    if (s_owners)
    {
        if (Header* h = header(block))
        {
            void* real = static_cast<unsigned char*>(block) - h->offset8 * 8u;
            unaccount(h->site, uint32_t(malloc_usable_size(real)));
            h->tag = 0;
            __real_free(real);
            return;
        }
    }
    __real_free(block);
}

// Bytes the caller may use in a block from allocate.
size_t usable(void* block)
{
    if (s_owners)
    {
        if (Header* h = header(block))
            return malloc_usable_size(static_cast<unsigned char*>(block) - h->offset8 * 8u) - h->offset8 * 8u;
    }
    return malloc_usable_size(block);
}

void* raw(size_t size, size_t alignment, uint32_t pc)
{
    if (s_owners && size >= s_ownerMinBytes)
        return counted(size, alignment, pc);
    return alignment > 8 ? __real_memalign(alignment, size) : __real_malloc(size);
}

// After a failed allocation: frees the reserve the first time (true when it did).
bool releaseReserve()
{
    void* reserve = s_reserve.exchange(nullptr);
    if (!reserve)
        return false;
    __real_free(reserve);
    return true;
}

void logFailure(const char* what, size_t size, size_t alignment, uint32_t pc, uint32_t failures)
{
    // The first 16, then one in 256: a caller that retries in a loop does not flood the log.
    if (failures > 16 && (failures & 255))
        return;
    const Stats s = stats();
    logError("host heap: %s of %u bytes (alignment %u) from 0x%08x (ELF 0x%08x) failed (failure %u): %u KB used, "
             "%u KB taken of the %u KB cap, room at the top %u KB", what, unsigned(size), unsigned(alignment),
             unsigned(pc), unsigned(elf(pc)), unsigned(failures), unsigned(s.usedKb), unsigned(s.takenKb),
             unsigned(s.capKb), unsigned(s.roomKb));
}

// A failed allocation is logged; true when the reserve was freed for it (the caller then tries once more).
bool noteFailure(const char* what, size_t size, size_t alignment, uint32_t pc)
{
    const uint32_t failures = s_failures.fetch_add(1, std::memory_order_relaxed) + 1;
    logFailure(what, size, alignment, pc, failures);
    if (!releaseReserve())
        return false;
    logError("host heap: the %u KB reserve is freed (host_heap_reserve)", unsigned(s_reserveKb));
    return true;
}

// Null after a logged failure, or a fatal line when the allocation must succeed.
void* allocate(const char* what, size_t size, size_t alignment, uint32_t pc, bool mustSucceed)
{
    if (void* block = raw(size, alignment, pc))
        return block;
    if (noteFailure(what, size, alignment, pc))
    {
        if (void* block = raw(size, alignment, pc))
            return block;
    }
    if (!mustSucceed)
        return nullptr;
    logOwners();
    const Stats s = stats();
    fatal("host heap exhausted: %s of %u bytes from 0x%08x (ELF 0x%08x) failed; %u KB used, %u KB taken of the %u KB "
          "cap, room at the top %u KB", what, unsigned(size), unsigned(pc), unsigned(elf(pc)), unsigned(s.usedKb),
          unsigned(s.takenKb), unsigned(s.capKb), unsigned(s.roomKb));
}

void* reallocate(void* block, size_t size, uint32_t pc)
{
    if (!block)
        return allocate("realloc", size, 0, pc, false);
    if (!s_owners)
    {
        if (void* grown = __real_realloc(block, size))
            return grown;
        // Size 0 frees the block and gives null.
        if (!size || !noteFailure("realloc", size, 0, pc))
            return nullptr;
        return __real_realloc(block, size);
    }
    // While counting: a new counted block, the old one (with or without a header) freed.
    if (!size)
    {
        release(block);
        return nullptr;
    }
    void* grown = allocate("realloc", size, 0, pc, false);
    if (!grown)
        return nullptr;
    memcpy(grown, block, std::min(usable(block), size));
    release(block);
    return grown;
}

[[noreturn]] void onTerminate()
{
    const std::type_info* type = abi::__cxa_current_exception_type();
    fatal("std::terminate: %s", type ? type->name() : "no exception in flight (a pure virtual call or a direct call)");
}

}

void configure()
{
    std::set_terminate(&onTerminate);
    SceKernelMemBlockInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetMemBlockInfoByAddr(reinterpret_cast<void*>(&configure), &info) >= 0)
        s_elfOffset = caller(info.mappedBase) - 0x81000000u;
    s_reserveKb = uint32_t(std::min(std::max(Config::getInt("host_heap_reserve", 0), 0), 4096));
    if (s_reserveKb)
        s_reserve.store(__real_malloc(s_reserveKb * 1024));
    s_ownerLines = std::min(std::max(Config::getInt("heap_owners_lines", 10), 1), 24);
    s_ownerMinBytes = size_t(std::min(std::max(Config::getInt("heap_owners_min", 256), 0), 1 << 20));
    if (Config::getBool("heap_owners", false))
    {
        s_lock = new (s_lockStorage) LwMutex("hostheap");
        s_owners = true;
    }
    const Stats s = stats();
    logInfo("host heap: %u KB cap, %u KB used; reserve %u KB%s; heap_owners %s; ELF address = address - 0x%08x "
            "(pf::hostheap::configure at 0x%08x)", unsigned(s.capKb), unsigned(s.usedKb), unsigned(s_reserveKb),
            s_reserveKb && !s_reserve.load() ? " (not allocated)" : "", s_owners ? "on" : "off",
            unsigned(s_elfOffset), unsigned(caller(reinterpret_cast<void*>(&configure))));
}

Stats stats()
{
    const struct mallinfo info = mallinfo();
    Stats s;
    s.capKb = _get_vita_heap_size() / 1024;
    s.takenKb = uint32_t(info.arena) / 1024;
    s.usedKb = uint32_t(info.uordblks) / 1024;
    const uint32_t cap = _get_vita_heap_size();
    const uint32_t taken = uint32_t(info.arena);
    s.roomKb = ((cap > taken ? cap - taken : 0) + uint32_t(info.keepcost)) / 1024;
    s.failures = s_failures.load(std::memory_order_relaxed);
    return s;
}

uint32_t failures()
{
    return s_failures.load(std::memory_order_relaxed);
}

void logOwners()
{
    if (!s_owners)
        return;
    struct Row
    {
        uint32_t pc;
        uint32_t live;
        uint32_t count;
        int32_t  change;
    };
    static Row s_rows[SiteCount];
    uint32_t rows = 0;
    uint64_t live = 0, blocks = 0;
    int64_t change = 0;
    {
        LwLockGuard guard(*s_lock);
        for (uint32_t i = 0; i < SiteCount; ++i)
        {
            Site& site = s_sites[i];
            if (!site.count && !site.live && !site.reported)
                continue;
            const int32_t delta = int32_t(site.live - site.reported);
            site.reported = site.live;
            s_rows[rows++] = Row{ site.pc, site.live, site.count, delta };
            live += site.live;
            blocks += site.count;
            change += delta;
        }
    }
    const uint32_t usedKb = stats().usedKb;
    char line[1024];
    int length = snprintf(line, sizeof(line), "host heap owners: %u KB in %u blocks counted (%+d KB since the last line),"
                          " %d KB in blocks under %u bytes not counted; by live KB (ELF caller KB/blocks change):",
                          unsigned(live / 1024), unsigned(blocks), int(change / 1024),
                          int(usedKb) - int(live / 1024), unsigned(s_ownerMinBytes));
    const auto put = [&](const Row& row) {
        if (length >= int(sizeof(line)))
            return;
        length += snprintf(line + length, sizeof(line) - size_t(length), " 0x%08x %u/%u %+d;",
                           unsigned(row.pc ? elf(row.pc) : 0), unsigned(row.live / 1024), unsigned(row.count),
                           int(row.change / 1024));
    };
    // The largest owners by live bytes, then the ones that grew most among the rest.
    const uint32_t top = std::min(rows, uint32_t(s_ownerLines));
    std::partial_sort(s_rows, s_rows + top, s_rows + rows,
                      [](const Row& a, const Row& b) { return a.live > b.live; });
    for (uint32_t i = 0; i < top; ++i)
        put(s_rows[i]);
    const uint32_t growers = std::min(rows - top, 4u);
    std::partial_sort(s_rows + top, s_rows + top + growers, s_rows + rows,
                      [](const Row& a, const Row& b) { return a.change > b.change; });
    if (growers && length < int(sizeof(line)))
        length += snprintf(line + length, sizeof(line) - size_t(length), " grew most besides:");
    for (uint32_t i = top; i < top + growers; ++i)
    {
        if (s_rows[i].change > 0)
            put(s_rows[i]);
    }
    logInfo("%s", line);
}

}}

using namespace pf::hostheap;

// Wrapped C library entry points (the link's --wrap).
extern "C" {

__attribute__((noinline)) void* __wrap_malloc(size_t size)
{
    return allocate("malloc", size, 0, caller(__builtin_return_address(0)), false);
}

__attribute__((noinline)) void __wrap_free(void* block)
{
    release(block);
}

__attribute__((noinline)) void* __wrap_calloc(size_t count, size_t size)
{
    if (size && count > size_t(-1) / size)
        return nullptr;
    void* block = allocate("calloc", count * size, 0, caller(__builtin_return_address(0)), false);
    if (block)
        memset(block, 0, count * size);
    return block;
}

__attribute__((noinline)) void* __wrap_realloc(void* block, size_t size)
{
    return reallocate(block, size, caller(__builtin_return_address(0)));
}

__attribute__((noinline)) void* __wrap_memalign(size_t alignment, size_t size)
{
    return allocate("memalign", size, alignment, caller(__builtin_return_address(0)), false);
}

// abort and the C library's assertions: a fatal line with the caller instead of the C library's undefined
// instruction (its abort raises SIGABRT, which its kill turns into one), which stops the process without a line.
void abort(void)
{
    const uint32_t pc = caller(__builtin_return_address(0));
    pf::fatal("abort called from 0x%08x (ELF 0x%08x)", unsigned(pc), unsigned(elf(pc)));
}

void __assert_func(const char* file, int line, const char* function, const char* expression)
{
    pf::fatal("C library assertion failed: %s in %s (%s:%d)", expression ? expression : "?",
              function ? function : "?", file ? file : "?", line);
}

}

// operator new and delete: through the same paths; new that cannot allocate ends with a fatal line (it threw before,
// and the throw ended in abort).
__attribute__((noinline)) void* operator new(std::size_t size)
{
    return allocate("operator new", size, 0, caller(__builtin_return_address(0)), true);
}

__attribute__((noinline)) void* operator new[](std::size_t size)
{
    return allocate("operator new[]", size, 0, caller(__builtin_return_address(0)), true);
}

__attribute__((noinline)) void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    return allocate("operator new", size, 0, caller(__builtin_return_address(0)), false);
}

__attribute__((noinline)) void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
    return allocate("operator new[]", size, 0, caller(__builtin_return_address(0)), false);
}

__attribute__((noinline)) void* operator new(std::size_t size, std::align_val_t alignment)
{
    return allocate("operator new", size, size_t(alignment), caller(__builtin_return_address(0)), true);
}

__attribute__((noinline)) void* operator new[](std::size_t size, std::align_val_t alignment)
{
    return allocate("operator new[]", size, size_t(alignment), caller(__builtin_return_address(0)), true);
}

__attribute__((noinline)) void* operator new(std::size_t size, std::align_val_t alignment,
                                             const std::nothrow_t&) noexcept
{
    return allocate("operator new", size, size_t(alignment), caller(__builtin_return_address(0)), false);
}

__attribute__((noinline)) void* operator new[](std::size_t size, std::align_val_t alignment,
                                               const std::nothrow_t&) noexcept
{
    return allocate("operator new[]", size, size_t(alignment), caller(__builtin_return_address(0)), false);
}

void operator delete(void* block) noexcept { release(block); }
void operator delete[](void* block) noexcept { release(block); }
void operator delete(void* block, std::size_t) noexcept { release(block); }
void operator delete[](void* block, std::size_t) noexcept { release(block); }
void operator delete(void* block, const std::nothrow_t&) noexcept { release(block); }
void operator delete[](void* block, const std::nothrow_t&) noexcept { release(block); }
void operator delete(void* block, std::align_val_t) noexcept { release(block); }
void operator delete[](void* block, std::align_val_t) noexcept { release(block); }
void operator delete(void* block, std::size_t, std::align_val_t) noexcept { release(block); }
void operator delete[](void* block, std::size_t, std::align_val_t) noexcept { release(block); }
void operator delete(void* block, std::align_val_t, const std::nothrow_t&) noexcept { release(block); }
void operator delete[](void* block, std::align_val_t, const std::nothrow_t&) noexcept { release(block); }
