#include "audioupdate.h"
#include "bankcode.h"
#include "bench.h"
#include "census.h"
#include "defer.h"
#include "display.h"
#include "input.h"
#include "mixrate.h"
#include "pools.h"
#include "worldtex.h"

#include <lib/file.h>
#include <lib/memmap.h>
#include <lib/registry.h>
#include <platform/config.h>
#include <platform/cores.h>
#include <platform/faulthandler.h>
#include <platform/gxm.h>
#include <platform/hostheap.h>
#include <platform/log.h>
#include <platform/perf.h>
#ifdef NFSC_PGO_GENERATE
#include <platform/pgo.h>
#endif
#include <platform/sha256.h>
#include <platform/watchdog.h>
#include <fpu.h>
#include <mmx.h>
#include <nfsc.h>
#include <nfsc_layout.h>
#include <winapi/kernel32.h>
#include <psp2/ctrl.h>
#include <psp2/power.h>
#include <psp2/kernel/processmgr.h>
#include <sys/stat.h>
#include <cstdio>
#include <string>
#include <vector>

// Process parameters picked up by the VitaSDK runtime.
extern "C" {
int          _newlib_heap_size_user      = 32 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize  = 4 * 1024 * 1024;
}

// The data folder is the game folder and the guest's C:\ drive: NFSC.exe and the game's data folders lie in it
// beside nfscvita.cfg, nfscvita.log and registry.txt.
static std::string s_dataDirectory = "ux0:data/NFSCVITA";
static const char* const s_exeName = "NFSC.exe";

static std::string dataPath(const char* name)
{
    return s_dataDirectory + "/" + name;
}

// Guest view of the executable and its folder.
static const char* s_guestGameFolder = "C:\\";
static const char* s_guestExePath = "C:\\NFSC.exe";
static const char* s_commandLine = "\"C:\\NFSC.exe\"";

// Reads the executable and checks it is the one the code was generated from.
static bool loadExecutable(std::vector<uint8_t>& image)
{
    const std::string exePath = dataPath(s_exeName);
    const char* const exeFile = exePath.c_str();
    FILE* file = fopen(exeFile, "rb");
    if (!file)
    {
        pf::logError("%s not found: copy the game folder's contents to %s/", exeFile, s_dataDirectory.c_str());
        return false;
    }
    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    image.resize(size > 0 ? size_t(size) : 0);
    const size_t read = image.empty() ? 0 : fread(image.data(), 1, image.size(), file);
    fclose(file);
    if (read != image.size() || image.size() != nfsc::layout::exeSize)
    {
        pf::logError("%s: %u bytes, expected %u", exeFile, unsigned(image.size()), nfsc::layout::exeSize);
        return false;
    }
    const std::string hash = pf::sha256Hex(image.data(), image.size());
    if (hash != nfsc::layout::exeSha256)
    {
        pf::logError("%s: SHA-256 %s, expected %s", exeFile, hash.c_str(), nfsc::layout::exeSha256);
        return false;
    }
    pf::logNote("%s: found, SHA-256 matches", exeFile);
    return true;
}

// The headers and the raw data of every section at their guest addresses. Each section also gets an entry without
// data that covers its whole size (the arena is zeroed, so the rest of a section reads as zero).
static std::vector<win32::Section> imageSections(const std::vector<uint8_t>& image)
{
    std::vector<win32::Section> sections;
    sections.push_back(win32::Section{ image.data(), nfsc::layout::imageBase, nfsc::layout::headerSize });
    for (const nfsc::layout::ImageSection& s : nfsc::layout::sections)
    {
        if (s.rawSize)
            sections.push_back(win32::Section{ image.data() + s.fileOffset, s.address, s.rawSize });
        sections.push_back(win32::Section{ nullptr, s.address, s.virtualSize > s.rawSize ? s.virtualSize : s.rawSize });
    }
    return sections;
}

int main(int, char**)
{
    const int clock500 = scePowerSetArmClockFrequency(500);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    mkdir("ux0:data", 0777);
    mkdir(s_dataDirectory.c_str(), 0777);
    pf::logInit(dataPath("nfscvita.log").c_str());
    pf::logNote("%s; free software under the GNU GPL v3, without warranty; source: "
                "https://github.com/NDRWhun/NFSCVITA", pf::logSession());
    pf::logInfo("arm clock: request 500 MHz returned 0x%08X, running at %d MHz", unsigned(clock500),
                scePowerGetArmClockFrequency());
#ifndef NFSC_PLAYTEST
    x86::mmxSelfTest();
    x86::fpuSelfTest();
#endif
    pf::Config::load(dataPath("nfscvita.cfg").c_str());
    pf::logSetConsole(pf::Config::devBool("tty_log", false));
    pf::hostheap::configure();
    pf::cores::init();
    pf::logSetAsync(pf::Config::devBool("log_async", false));
    pf::perf::init(pf::Config::devBool("perf_log", pf::Config::devBool("bench", false)));
    if (pf::perf::enabled())
        pf::logStartDeferWriter();
    pf::watchdog::start();
    pf::faulthandler::start();
    pf::logNote("ARM %d MHz, core 3 %s, crash reports %s", scePowerGetArmClockFrequency(),
                pf::cores::hasCore3() ? "available (CapUnlocker)" : "not available",
                pf::faulthandler::on() ? "on (kubridge)" : "off (the kubridge plugin is not loaded)");
#ifdef NFSC_PGO_GENERATE
    pf::pgo::start(dataPath(pf::pgo::FileName).c_str());
#endif
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);

    std::vector<uint8_t> image;
    if (!loadExecutable(image))
        pf::fatal("the game executable is missing or not the supported version (see the log)");
    if (!pf::gxm::Device::get().init())
        pf::fatal("graphics initialisation failed");

    win32::File::setDataDirectory((s_dataDirectory + "/").c_str());
    win32::File::setCdDirectory((s_dataDirectory + "/").c_str());
    win32::registry::load(dataPath("registry.txt").c_str());
    win32::kernel32::setModulePath(s_guestExePath);
    win32::kernel32::setResourceSection(nfsc::layout::imageBase, nfsc::layout::resourceSection);
    {
        nfsc::Application app(s_commandLine, imageSections(image));
        std::vector<uint8_t>().swap(image);
        nfsc::bench::configure();
        nfsc::input::install();
        nfsc::bankcode::install();
        nfsc::worldtex::install();
        nfsc::pools::install();
        nfsc::mixrate::install();
#ifndef NFSC_PLAYTEST
        nfsc::census::configure(dataPath("census.txt").c_str());
#endif
        nfsc::audioupdate::configure();
        nfsc::display::configure();
        nfsc::defer::configure();
        if (!win32::File::setCurrentDirectory(s_guestGameFolder))
            pf::fatal("%s (the game folder) is missing", s_guestGameFolder);
        app.execute();
        nfsc::audioupdate::shutdown();
        nfsc::display::shutdown();
    }
    pf::logInfo("NFSCVITA exiting");
#ifdef NFSC_PGO_GENERATE
    pf::pgo::write();
#endif
    pf::gxm::Device::get().shutdown();
    pf::logShutdown();
    sceKernelExitProcess(0);
    return 0;
}
