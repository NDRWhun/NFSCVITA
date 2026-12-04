#include <platform/faulthandler.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/time.h>
#include <platform/watchdog.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

// The exception API of the kernel plugin kubridge (v0.3.1): kuKernelRegisterExceptionHandler(type, handler, old, opt)
// sets a handler for the calling process. On a fault in user mode the plugin copies the context below the thread's
// stack pointer (it needs 0x560 bytes of stack left, else the system handles the fault as usual) and runs the handler
// on the faulting thread in user mode. When the handler returns, the thread resumes at context.pc with the context's
// registers.
extern "C"
{

struct KuKernelExceptionContext
{
    uint32_t r[13];
    uint32_t sp;
    uint32_t lr;
    uint32_t pc;
    uint64_t vfpRegisters[32];
    uint32_t SPSR;
    uint32_t FPSCR;
    uint32_t FPEXC;
    uint32_t FSR;
    uint32_t FAR;
    uint32_t exceptionType;
};
static_assert(offsetof(KuKernelExceptionContext, pc) == 0x3c, "kubridge context layout");
static_assert(offsetof(KuKernelExceptionContext, SPSR) == 0x140, "kubridge context layout");
static_assert(offsetof(KuKernelExceptionContext, exceptionType) == 0x154, "kubridge context layout");
static_assert(sizeof(KuKernelExceptionContext) == 0x158, "kubridge context layout");

typedef void (*KuKernelExceptionHandler)(KuKernelExceptionContext*);
int kuKernelRegisterExceptionHandler(uint32_t exceptionType, KuKernelExceptionHandler handler,
                                     KuKernelExceptionHandler* oldHandler, void* opt);
void kuKernelReleaseExceptionHandler(uint32_t exceptionType);

}

// Weak import stubs of the library "kubridge" (library NID 0x6DB9389B, the first 4 bytes of SHA-256("kubridge"), version
// 1, flag 0x8 = weak): the process loads without the plugin, and the loader leaves these words as they are when the
// library is missing (start() checks them before any call).
asm(R"(
    .pushsection .vitalink.fstubs.kubridge,"ax",%progbits
    .arm
    .p2align 4
    .global kuKernelRegisterExceptionHandler
    .type kuKernelRegisterExceptionHandler, %function
kuKernelRegisterExceptionHandler:
    .word 0x00010008
    .word 0x6DB9389B
    .word 0xF9025D19
    .p2align 4
    .global kuKernelReleaseExceptionHandler
    .type kuKernelReleaseExceptionHandler, %function
kuKernelReleaseExceptionHandler:
    .word 0x00010008
    .word 0x6DB9389B
    .word 0xDF9F3BED
    .p2align 4
    .thumb
    .popsection
)");

namespace pf { namespace faulthandler
{

int g_test = 0;

namespace
{

const uint32_t StubFlags = 0x00010008;
const uint32_t LibraryNid = 0x6DB9389B;
const uint32_t DataAbort = 0, PrefetchAbort = 1, UndefinedInstruction = 2;
// The report beside the log, where players find it; it exists only after a crash. Until then the handle opened at start
// is a work file (WorkPath, empty) that the handler renames to FaultPath once the report is in it and committed, so
// the report never depends on opening a file inside the handler, and a rename that fails still leaves it on the card
// (start() moves it then). After a crash FaultPath itself is opened at start, and later reports are appended to it.
const char* const FaultPath = "ux0:data/NFSCVITA/crash.txt";
const char* const WorkPath = "ux0:data/NFSCVITA/.crash.tmp";
// Words above the faulting thread's sp searched for addresses in our code.
const uint32_t StackWords = 512;
const int StackCodes = 32;

enum State { Idle, Writing, Done };

bool s_on = false;
std::atomic<int> s_owner{0};
std::atomic<int> s_state{Idle};
std::atomic<GuestReporter> s_guest{nullptr};
SceUID s_file = -1;
// s_file is the work file: renamed to FaultPath after the report.
bool s_workFile = false;
// Our module's code: runtime start and size, and runtime minus ELF address.
uint32_t s_textStart = 0, s_textSize = 0, s_elfOffset = 0;

char s_report[12 * 1024];
alignas(watchdog::Text) unsigned char s_textStorage[sizeof(watchdog::Text)];
watchdog::Text* s_text = nullptr;
SceKernelThreadInfo s_info;

bool inText(uint32_t address)
{
    return address - s_textStart < s_textSize;
}

uint32_t elf(uint32_t address)
{
    return address - s_elfOffset;
}

void newLine()
{
    s_text->append("\n[fatal] fault: ");
}

// Short-descriptor fault status (DFSR/IFSR bits 10 and 3:0).
const char* statusText(uint32_t fsr)
{
    switch ((fsr & 0xf) | ((fsr >> 6) & 0x10))
    {
    case 0x01: return "alignment fault";
    case 0x02: return "debug event";
    case 0x03: return "access flag fault (section)";
    case 0x04: return "instruction cache maintenance fault";
    case 0x05: return "translation fault (section): address not mapped";
    case 0x06: return "access flag fault (page)";
    case 0x07: return "translation fault (page): address not mapped";
    case 0x08: return "synchronous external abort";
    case 0x09: return "domain fault (section)";
    case 0x0b: return "domain fault (page)";
    case 0x0c: case 0x0e: return "external abort on translation table walk";
    case 0x0d: return "permission fault (section)";
    case 0x0f: return "permission fault (page)";
    case 0x16: return "asynchronous external abort";
    default:   return "other status";
    }
}

void appendAddress(const char* name, uint32_t address)
{
    s_text->append(" %s 0x%08x", name, unsigned(address));
    if (inText(address))
        s_text->append(" (ELF 0x%08x)", unsigned(elf(address)));
}

void format(const KuKernelExceptionContext* context, int self)
{
    static const char* const s_kinds[3] = { "data abort", "prefetch abort", "undefined instruction" };
    const uint32_t type = context->exceptionType;
    s_text = new (s_textStorage) watchdog::Text(s_report, sizeof(s_report));
    memset(&s_info, 0, sizeof(s_info));
    s_info.size = sizeof(s_info);
    const bool info = sceKernelGetThreadInfo(self, &s_info) >= 0;
    s_info.name[sizeof(s_info.name) - 1] = 0;
    s_text->append("[fatal] fault: %s", logSession());
    newLine();
    s_text->append("%s on host thread 0x%x '%s' (priority %d, core %d) at %u ms, %u frames presented",
                   type < 3 ? s_kinds[type] : "unknown exception", unsigned(self), info ? s_info.name : "?",
                   info ? s_info.currentPriority : -1, info ? s_info.currentCpuId : -1, unsigned(ticksMs()),
                   unsigned(watchdog::g_frames.load(std::memory_order_relaxed)));
    newLine();
    if (type == DataAbort || type == PrefetchAbort)
        s_text->append("%s 0x%08x: %s%s; %s 0x%08x", type == DataAbort ? "DFSR" : "IFSR", unsigned(context->FSR),
                       statusText(context->FSR),
                       type == DataAbort ? ((context->FSR & 0x800) ? " on a write" : " on a read") : "",
                       type == DataAbort ? "DFAR" : "IFAR", unsigned(context->FAR));
    else
        s_text->append("no fault status (undefined instruction)");
    if (inText(context->FAR))
        s_text->append(" (ELF 0x%08x)", unsigned(elf(context->FAR)));
    const bool thumb = (context->SPSR & 0x20) != 0;
    newLine();
    s_text->append("pc 0x%08x (%s)", unsigned(context->pc), thumb ? "thumb" : "arm");
    if (inText(context->pc))
        s_text->append(" = ELF 0x%08x", unsigned(elf(context->pc)));
    else
        s_text->append(" outside our code");
    appendAddress("lr", context->lr);
    s_text->append(" sp 0x%08x cpsr 0x%08x fpscr 0x%08x fpexc 0x%08x", unsigned(context->sp), unsigned(context->SPSR),
                   unsigned(context->FPSCR), unsigned(context->FPEXC));
    newLine();
    for (int i = 0; i < 13; ++i)
        appendAddress(i == 0 ? "r0" : i == 1 ? "r1" : i == 2 ? "r2" : i == 3 ? "r3" : i == 4 ? "r4" : i == 5 ? "r5"
                      : i == 6 ? "r6" : i == 7 ? "r7" : i == 8 ? "r8" : i == 9 ? "r9" : i == 10 ? "r10"
                      : i == 11 ? "r11" : "r12", context->r[i]);
    newLine();
    s_text->append("d0-d31:");
    for (int i = 0; i < 32; ++i)
        s_text->append(" %llx", static_cast<unsigned long long>(context->vfpRegisters[i]));
    // The instruction words around pc, when pc is in our code (readable).
    const uint32_t pc = context->pc & ~1u;
    if (inText(pc) && pc - s_textStart >= 8 && pc + 8 - s_textStart <= s_textSize)
    {
        newLine();
        s_text->append("code at pc-8..pc+7:");
        const uint16_t* half = reinterpret_cast<const uint16_t*>(pc - 8);
        for (int i = 0; i < 8; ++i)
            s_text->append(" %04x", unsigned(half[i]));
    }
    // Our code addresses on the stack above sp (return addresses and stale ones), up to the stack's top.
    newLine();
    s_text->append("host stack (sp+offset: ELF):");
    const uint32_t top = info ? uint32_t(reinterpret_cast<uintptr_t>(s_info.stack)) + uint32_t(s_info.stackSize) : 0;
    int found = 0;
    for (uint32_t i = 0; i < StackWords && found < StackCodes; ++i)
    {
        const uint32_t slot = context->sp + 4 * i;
        if (slot < context->sp || slot + 4 > top)
            break;
        const uint32_t word = *reinterpret_cast<const volatile uint32_t*>(slot);
        if (inText(word))
        {
            s_text->append(" +%x:0x%08x", unsigned(4 * i), unsigned(elf(word)));
            ++found;
        }
    }
    if (!found)
        s_text->append(" none");
    if (GuestReporter guest = s_guest.load(std::memory_order_acquire))
        guest(self, context->FAR, *s_text);
    s_text->append("\n[fatal] fault: end of report (ELF = address - 0x%08x)\n", unsigned(s_elfOffset));
}

void releaseAll()
{
    kuKernelReleaseExceptionHandler(DataAbort);
    kuKernelReleaseExceptionHandler(PrefetchAbort);
    kuKernelReleaseExceptionHandler(UndefinedInstruction);
}

// Appends the report to the pre-opened file and commits it (a work file is then renamed to the crash report), copies
// it to the log (raw write, no log mutex), then removes the handlers: the thread returns to the faulting instruction,
// faults again and the system handles that as it does without the handler.
void finish()
{
    const int length = int(s_text->length());
    bool atReport = false, inWork = false;
    if (s_file >= 0)
    {
        sceIoWrite(s_file, s_report, SceSize(length));
        sceIoSyncByFd(s_file, 0);
        atReport = !s_workFile;
        if (s_workFile)
        {
            sceIoClose(s_file);
            s_file = -1;
            s_workFile = false;
            atReport = sceIoRename(WorkPath, FaultPath) >= 0;
            inWork = !atReport;
        }
    }
    logWriteRaw(s_report, length);
    static const char Note[] = "[note] crash report written to ux0:data/NFSCVITA/crash.txt\n";
    static const char WorkNote[] = "[note] crash report written to ux0:data/NFSCVITA/.crash.tmp\n";
    if (atReport)
        logWriteRaw(Note, int(sizeof(Note)) - 1);
    else if (inWork)
        logWriteRaw(WorkNote, int(sizeof(WorkNote)) - 1);
    logSyncRaw();
    releaseAll();
    s_state.store(Done, std::memory_order_release);
}

void onFault(KuKernelExceptionContext* context)
{
    const int self = sceKernelGetThreadId();
    int expected = 0;
    if (!s_owner.compare_exchange_strong(expected, self, std::memory_order_acq_rel))
    {
        if (expected == self && s_state.load(std::memory_order_acquire) == Writing)
        {
            // A fault while the report was formatted: send what there is.
            s_text->append("\n[fatal] fault: a second fault inside the handler at pc 0x%08x (ELF 0x%08x), address "
                           "0x%08x; report cut here\n", unsigned(context->pc), unsigned(elf(context->pc)),
                           unsigned(context->FAR));
            finish();
            return;
        }
        // Another thread faulted first: wait until its report is out and the handlers are gone, then fault again.
        while (s_state.load(std::memory_order_acquire) != Done)
            sceKernelDelayThread(20 * 1000);
        return;
    }
    s_state.store(Writing, std::memory_order_release);
    format(context, self);
    finish();
}

// Size of a file, -1 when it does not exist.
SceOff fileSize(const char* path)
{
    SceIoStat stat;
    memset(&stat, 0, sizeof(stat));
    return sceIoGetstat(path, &stat) >= 0 ? stat.st_size : -1;
}

// Appends the whole of the file at from to the file at to (created when missing), through s_report (unused before a
// fault). True when all of it was written.
bool appendFile(const char* from, const char* to)
{
    const SceUID in = sceIoOpen(from, SCE_O_RDONLY, 0);
    if (in < 0)
        return false;
    const SceUID out = sceIoOpen(to, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    bool ok = out >= 0;
    while (ok)
    {
        const int read = sceIoRead(in, s_report, sizeof(s_report));
        if (read <= 0)
        {
            ok = read == 0;
            break;
        }
        ok = sceIoWrite(out, s_report, SceSize(read)) == read;
    }
    if (out >= 0)
    {
        if (ok)
            ok = sceIoSyncByFd(out, 0) >= 0;
        sceIoClose(out);
    }
    sceIoClose(in);
    return ok;
}

// Start: a report a crash left in the work file (its rename did not happen) goes to the crash report: renamed to it when
// there is none, else appended to it. Then the work file is emptied (removed when the crash report is used, else
// opened empty), except when that report could not be moved: it then stays for the next start, and this session's
// reports go to the crash report. A non-empty crash report is opened for appending; an empty one (from an earlier
// build) is removed.
void openReportFile()
{
    bool keepWork = false;
    if (fileSize(WorkPath) > 0)
    {
        const bool renamed = fileSize(FaultPath) < 0 && sceIoRename(WorkPath, FaultPath) >= 0;
        keepWork = !renamed && !appendFile(WorkPath, FaultPath);
    }
    const SceOff report = fileSize(FaultPath);
    if (report > 0 || keepWork)
    {
        if (!keepWork)
            sceIoRemove(WorkPath);
        s_file = sceIoOpen(FaultPath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
        s_workFile = false;
        return;
    }
    if (report == 0)
        sceIoRemove(FaultPath);
    s_file = sceIoOpen(WorkPath, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    s_workFile = s_file >= 0;
}

// fault_test: 10 s after the first race frame.
uint32_t s_raceMs = 0;
volatile uintptr_t s_badAddress = 0x10;
volatile uintptr_t s_badCall = 0x8;

}

void start()
{
    const int test = Config::devInt("fault_test", 0);
    SceKernelMemBlockInfo block;
    memset(&block, 0, sizeof(block));
    block.size = sizeof(block);
    if (sceKernelGetMemBlockInfoByAddr(reinterpret_cast<void*>(&start), &block) >= 0)
    {
        s_textStart = uint32_t(reinterpret_cast<uintptr_t>(block.mappedBase));
        s_textSize = uint32_t(block.mappedSize);
        s_elfOffset = s_textStart - 0x81000000u;
    }
    // A stub the loader resolved no longer holds its import words.
    const volatile uint32_t* stub = reinterpret_cast<const volatile uint32_t*>(
        reinterpret_cast<uintptr_t>(&kuKernelRegisterExceptionHandler) & ~uintptr_t(1));
    const uint32_t words[3] = { stub[0], stub[1], stub[2] };
    // Without the plugin (optional) the start-up note says crash reports are off.
    if (words[0] == StubFlags && words[1] == LibraryNid)
        return;
    openReportFile();
    const uint32_t types[3] = { DataAbort, PrefetchAbort, UndefinedInstruction };
    for (int i = 0; i < 3; ++i)
    {
        const int result = kuKernelRegisterExceptionHandler(types[i], &onFault, nullptr, nullptr);
        if (result < 0)
        {
            for (int j = 0; j < i; ++j)
                kuKernelReleaseExceptionHandler(types[j]);
            logError("fault handler: unavailable, kuKernelRegisterExceptionHandler(%u) returned 0x%08x (stub %08x %08x "
                     "%08x)", unsigned(types[i]), unsigned(result), unsigned(words[0]), unsigned(words[1]),
                     unsigned(words[2]));
            if (s_file >= 0)
                sceIoClose(s_file);
            s_file = -1;
            return;
        }
    }
    s_on = true;
    g_test = test;
    logInfo("fault handler: on (kubridge) for data aborts, prefetch aborts and undefined instructions; the faulting "
            "thread writes the report to %s%s and the log; our code 0x%08x-0x%08x, ELF = address - 0x%08x "
            "(pf::faulthandler::start at 0x%08x); stub %08x %08x %08x", FaultPath, s_file < 0 ? " (not opened)" : "",
            unsigned(s_textStart), unsigned(s_textStart + s_textSize), unsigned(s_elfOffset),
            unsigned(reinterpret_cast<uintptr_t>(&start)), unsigned(words[0]), unsigned(words[1]),
            unsigned(words[2]));
    if (g_test)
        logInfo("fault_test=%d: a %s on the game thread 10 s after the first race frame", g_test,
                g_test == 2 ? "undefined instruction" : g_test == 3 ? "prefetch abort (call to 0x8)"
                                                                    : "data abort (store to 0x10)");
}

bool on()
{
    return s_on;
}

void setGuestReporter(GuestReporter reporter)
{
    s_guest.store(reporter, std::memory_order_release);
}

void testFrame(bool racing)
{
    if (!racing)
        return;
    const uint32_t now = ticksMs();
    if (!s_raceMs)
    {
        s_raceMs = now ? now : 1;
        return;
    }
    if (now - s_raceMs < 10000)
        return;
    const int kind = g_test;
    g_test = 0;
    logInfo("fault_test: faulting now");
    if (kind == 2)
        __builtin_trap();
    if (kind == 3)
        reinterpret_cast<void (*)()>(s_badCall)();
    else
        *reinterpret_cast<volatile uint32_t*>(s_badAddress) = 0xfa017e57;
}

}}
