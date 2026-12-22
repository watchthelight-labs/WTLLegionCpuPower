// <wtl> project: legioncpupower | file: src/LegionCpuPower.cpp | author: watchthelight </wtl>
//
// LegionCpuPower: lets the Core Ultra 9 275HX (Arrow Lake-HX) in the Legion 5 15IAX10 run at its real clocks and power
// under macOS 26.
//
// hwp, pl, sched and guard are on at boot (boot-args -legioncpunohwp / -legioncpunopl / -legioncpunosched turn one off);
// fan is 0 (auto) at boot. All are switchable at runtime (sudo sysctl -w debug.legioncpu.<name>=<value>); the ones
// described below:
//
// hwp  XCPM writes IA32_HWP_REQUEST (0x774) with min/max in 100 MHz ratios (max 54 = 5.4 GHz from MSR 0x1AD). On Arrow
//      Lake the HWP fields are in per-core-type performance units (about 61 MHz on P-cores, 70 MHz on E-cores here), so
//      max 54 stops P-cores at 3.3 GHz and E-cores at 3.8 GHz. With hwp=1 this kext clears XCPM's _xcpm_hwp_enabled flag
//      (XCPM then writes IA32_PERF_CTL, which the CPU ignores while HWP is enabled) and programs each core's request
//      itself: min = lowest, max = highest from IA32_HWP_CAPABILITIES (0x771), desired 0 (autonomous), EPP from
//      debug.legioncpu.epp. The request is checked when something can have changed and every hwpcheck seconds, and
//      written again if anything changed it. The check reaches the other cpus with mp_cpus_call (NOSYNC): the call is
//      queued on each cpu and never waited for, a cpu that answers late shows in the status and delays only the next
//      pass. Without the kernel symbol _mp_cpus_call there is no per-cpu work: hwp and sched stay off.
//
// pl   The firmware keeps a second package power limit in MCHBAR + 0x59A0 and sets it to about 30 W at boot; Lenovo's
//      Windows software raises it, nothing does under macOS. The CPU obeys the lower of it and MSR 0x610 (PL1 120 W,
//      PL2 168 W, locked). With pl=1 this kext copies 0x610's PL1/PL2 fields into MCHBAR (unless MCHBAR is locked) and
//      keeps them there; with pl=0 it puts the firmware's value back. Heat guard (debug.legioncpu.guard, default 1):
//      30 of the last 60 s at 100 C or more cap PL1/PL2 at the measured package power minus 10 W (never below 45 W),
//      and again each time that happens; each 30 s below 90 C raises the cap 5 W until it reaches 0x610's limits.
//      Thermal MSRs and TjMax are never touched, so the CPU's own throttling at TjMax stays in charge.
//
// fan  0 auto (the EC's own curve), 1 full speed, 2 custom curve (debug.legioncpu.fancurve), 3 low (the EC curve at
//      60 % for the lower eight points, the two hottest kept). Full speed is Lenovo's WMI feature 0x04020000 through
//      \_SB.GZFD.WMAE SetFeatureValue (sets EC bit FNST, EC RAM 0xFE50058B bit 0, under the firmware's EC mutex), the
//      call Lenovo Vantage makes on Windows. Curves go through \_SB.GZFD.WMAB method 6 (EC F9F0-F9F9) and are read
//      back with method 5; the curve found at boot is restored when leaving modes 2 and 3. Checked every 5 s. In modes 2
//      and 3, 10 s at 95 C or more switches to full speed until the package has been below 80 C for a minute.
//      On this EC generation (0x5508) the EC only follows FNST and the table in Lenovo's Custom power mode, so modes
//      1-3 switch to Custom (GZFD.WMAA 0x2C with 0xFF; AC only) and fan=0 puts the previous mode back. Curve values are
//      fan levels 1-10 (LenovoLegionLinux model_s2cn); the sysctl refuses anything else with EINVAL. No mode change in the first two minutes after boot (GPU bring-up).
//
// sched macOS does not know P-cores from E-cores. On Intel the scheduler picks an idle CPU in choose_processor_smt
//      (xnu osfmk/kern/sched_prim.c): first from pset->perfcontrol_cpu_preferred_bitmask, then from CPUs outside
//      perfcontrol_cpu_migration_bitmask, then any idle CPU, and it moves a waking thread off its last CPU when that
//      CPU is in the migration mask and a CPU outside it is idle. Only Apple Silicon's Edge scheduler writes the two
//      masks, so on Intel they stay 0. With sched=1 this kext sets preferred = the favoured P-cores (highest HWP
//      performance) and migration = the E-cores, so work goes to the fastest cores first, then the other P-cores, and
//      to E-cores only when no P-core is idle. Under full load every CPU is still used. The pset field offsets
//      (+0x8a0, +0x8a8; same on 25G241 and 25G332) are checked against the instructions in choose_processor_smt before
//      any write, so a build that moves them turns the scheduler part off instead of writing to the wrong field.
//
// Gates: CPUID family 6 model 0xC5/0xC6 (read with the instruction, not the OpenCore-spoofed kernel copy), Tahoe only,
// and the _xcpm_hwp_enabled symbol must resolve. Boot-arg -legioncpuoff disables the kext.

#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <sys/sysctl.h>

#include "lcp_logic.h"

extern "C" {
int cpu_number(void);
int rdmsr_carefully(uint32_t msr, uint32_t *lo, uint32_t *hi);
}

namespace {

constexpr uint32_t kMsrRaplUnit = 0x606, kMsrPkgEnergy = 0x611, kMsrPkgPowerLimit = 0x610, kMsrPkgThermStatus = 0x1B1, kMsrTempTarget = 0x1A2;
constexpr uint32_t kMsrHwpCaps = 0x771, kMsrHwpRequest = 0x774;

volatile uint32_t *gXcpmHwpEnabled;
bool gCpuOk;
int gHwp = 1, gPl = 1, gGuard = 1, gFan = 0, gEpp = 0x20, gHotSeconds, gCoolSeconds, gCapW, gPkgW = -1;
uint32_t gHolds, gLastEnergy;
uint64_t gHotBits;  // one bit per second of the last 60, set when the package was at 100 C or more
uint64_t gLastEnergyTime;
char gStatus[512] = "starting";
thread_call_t gTick;
IOMemoryMap *gMchMap;
volatile uint32_t *gMchPl;  // MCHBAR + 0x59A0
uint64_t gMchOriginal;
bool gMchSaved;
// osfmk/i386/mp.c: queues the call on every cpu in the mask and, with mode NOSYNC (2), returns without waiting
using MpCpusCallFn = uint32_t (*)(uint64_t cpus, int mode, void (*func)(void *), void *arg);

int gPlApplied, gHwpCheck = 60;
MpCpusCallFn gMpCpusCall;
const volatile uint32_t *gRealNcpus;
LcpState gState;  // static: the per-cpu callbacks run on other cpus, possibly late
char gPassText[96] = "no per-cpu calls yet";
IOACPIPlatformDevice *gGzfd;
int gFanApplied, gFanRpm1, gFanRpm2, gFanState = -1, gFanHot, gFanCool, gFanRescue, gCurveTouched;
unsigned gTicks;
int gSched = 1, gSchedApplied;
uint64_t gMaskFav, gMaskP, gMaskE;
volatile uint64_t *gPsetPreferred, *gPsetMigration;
const char *gSchedWhy = "starting";
uint64_t gSchedMissing;
const uint8_t *gChooseProc;
void **gPsetArray;
uint8_t gCurveNow[10], gCurveBoot[10], gCurveWant[10];
bool gCurveNowOk, gCurveBootOk, gCurveWantSet;
int gPowerMode = -1, gPrevMode = -1;  // WMAA 0x2D: 1 quiet, 2 balanced, 3 performance, 0xFF custom, 0xE0 extreme
const uint8_t kLowCurve[10] = {1, 1, 2, 2, 3, 4, 5, 6, 8, 10};

inline void wrmsr64(uint32_t msr, uint64_t v) {
    asm volatile("wrmsr" : : "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
inline uint64_t rdmsr64(uint32_t msr, bool *ok = nullptr) {
    uint32_t lo = 0, hi = 0;
    bool r = rdmsr_carefully(msr, &lo, &hi) == 0;
    if (ok) *ok = r;
    return ((uint64_t)hi << 32) | lo;
}

bool arrowLake() {
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    uint32_t family = (a >> 8) & 0xF, model = ((a >> 4) & 0xF) | (((a >> 16) & 0xF) << 4);
    return family == 6 && (model == 0xC5 || model == 0xC6);
}

// every pass runs on the cpu itself with interrupts off (see lcp_logic.h): a few MSR accesses, then its bit in `done`
void hwpPerCpu(void *arg) {
    auto *st = static_cast<LcpState *>(arg);
    int cpu = cpu_number();
    if (cpu < 0 || cpu >= LCP_MAX_CPUS) return;
    LcpSlot *slot = &st->slot[cpu];
    bool ok = false;
    uint32_t a, b, c, d, maxLeaf;
    asm volatile("cpuid" : "=a"(maxLeaf), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x1A), "c"(0));
    slot->ctype = lcp_ctype(maxLeaf, a);
    uint64_t caps = rdmsr64(kMsrHwpCaps, &ok);
    if (ok) {
        uint64_t highest = caps & 0xFF, lowest = (caps >> 24) & 0xFF;
        slot->highest = (uint8_t)highest;
        slot->ok = 1;
        if (st->pass.kind == LCP_KIND_HWP) {
            uint64_t want = lowest | (highest << 8) | ((uint64_t)(st->pass.epp & 0xFF) << 24);  // desired 0 = autonomous
            uint64_t cur = rdmsr64(kMsrHwpRequest, &ok);
            if (ok && (cur & 0xFFFFFFFFULL) != want) {
                wrmsr64(kMsrHwpRequest, (cur & ~0xFFFFFFFFULL & ~(1ULL << 42)) | want);
                slot->changed++;
            }
        }
    }
    lcp_pass_mark(&st->pass, cpu);  // also when a read failed: a slow answer and no answer are different things
}

uint32_t queuePass(uint64_t mask, LcpState *st) { return gMpCpusCall(mask, LCP_NOSYNC, hwpPerCpu, st); }

// true if the 0x400 bytes after p contain "8b <modrm> <disp32>" for this displacement (any register)
bool readsDisp(const uint8_t *p, uint32_t disp) {
    for (int i = 0; i < 0x400 - 6; i++)
        if (p[i] == 0x8b && (p[i + 1] & 0xC0) == 0x80 &&
            (p[i + 2] | p[i + 3] << 8 | p[i + 4] << 16 | (uint32_t)p[i + 5] << 24) == disp)
            return true;
    return false;
}

// core types from CPUID leaf 0x1A (HWP highest when a cpu does not report one), then the pset fields, checked before use; false = try again next tick
bool schedSetup() {
    if (!gChooseProc || !gPsetArray) { gSchedWhy = "scheduler symbols missing"; return true; }
    auto *pset = static_cast<uint8_t *>(gPsetArray[0]);
    if (!pset) { gSchedWhy = "pset_array[0] empty"; return true; }
    uint64_t recommended = *reinterpret_cast<volatile uint64_t *>(pset + 0x30), seen = 0;
    uint8_t top = 0;
    for (int c = 0; c < 64; c++) {
        if (gState.slot[c].highest) seen |= 1ULL << c;
        top = gState.slot[c].highest > top ? gState.slot[c].highest : top;
    }
    if (!recommended || (seen & recommended) != recommended) {
        gSchedWhy = "waiting for all cpus";
        gSchedMissing = recommended & ~seen;
        return false;
    }
    gMaskFav = 0;
    int split = lcp_split_cores(gState.slot, recommended, &gMaskP, &gMaskE);
    for (int c = 0; c < 64; c++)
        if ((recommended >> c & 1) && gState.slot[c].highest == top) gMaskFav |= 1ULL << c;
    if (!readsDisp(gChooseProc, 0x8a0) || !readsDisp(gChooseProc, 0x8a8)) {
        gSchedWhy = "choose_processor_smt does not read pset +0x8a0/+0x8a8 on this build";
        return true;
    }
    auto *pref = reinterpret_cast<volatile uint64_t *>(pset + 0x8a0), *mig = reinterpret_cast<volatile uint64_t *>(pset + 0x8a8);
    if (*pref || *mig || (recommended & (gMaskP | gMaskE)) != (gMaskP | gMaskE) || !gMaskE || gMaskFav == (gMaskP | gMaskE)) {
        gSchedWhy = "pset fields do not look as expected";
        SYSLOG("lcp", "sched off: preferred 0x%llx migration 0x%llx recommended 0x%llx P 0x%llx E 0x%llx",
               (unsigned long long)*pref, (unsigned long long)*mig, (unsigned long long)recommended,
               (unsigned long long)gMaskP, (unsigned long long)gMaskE);
        return true;
    }
    gPsetPreferred = pref;
    gPsetMigration = mig;
    gSchedWhy = "ok";
    SYSLOG("lcp", "sched: favoured 0x%llx P 0x%llx E 0x%llx (core types from %s)", (unsigned long long)gMaskFav,
           (unsigned long long)gMaskP, (unsigned long long)gMaskE, split == LCP_SPLIT_TYPE ? "cpuid 0x1a" : "hwp highest");
    return true;
}
bool gSchedSetupDone;

bool mapMchbar() {
    if (gMchPl) return true;
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    if (!match) return false;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return false;
    IOPCIDevice *host = nullptr;
    while (OSObject *o = it->getNextObject()) {
        auto *d = OSDynamicCast(IOPCIDevice, o);
        if (d && d->getBusNumber() == 0 && d->getDeviceNumber() == 0 && d->getFunctionNumber() == 0 &&
            (d->configRead32(0) & 0xFFFF) == 0x8086) {
            host = d;
            break;
        }
    }
    if (!host) { it->release(); return false; }
    uint64_t bar = ((uint64_t)host->configRead32(0x4C) << 32) | host->configRead32(0x48);
    it->release();
    if (!(bar & 1)) return false;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((bar & 0x7FFFFFE0000ULL) + 0x5000, 0x1000,
                                                                     kIODirectionInOut);
    if (!md) return false;
    gMchMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    md->release();
    if (!gMchMap) return false;
    gMchPl = reinterpret_cast<volatile uint32_t *>(gMchMap->getVirtualAddress() + 0x9A0);
    gMchOriginal = ((uint64_t)gMchPl[1] << 32) | gMchPl[0];
    gMchSaved = true;
    SYSLOG("lcp", "MCHBAR power limit at boot 0x%llx", (unsigned long long)gMchOriginal);
    return true;
}

void writeMch(uint64_t v) {
    gMchPl[0] = (uint32_t)v;
    gMchPl[1] = (uint32_t)(v >> 32);
}

int pkgTempC() {
    bool ok1 = false, ok2 = false;
    uint64_t tt = rdmsr64(kMsrTempTarget, &ok1), ts = rdmsr64(kMsrPkgThermStatus, &ok2);
    if (!ok1 || !ok2) return -1;
    return (int)((tt >> 16) & 0xFF) - (int)((ts >> 16) & 0x7F);
}

// \_SB.GZFD.<name>(0, method, buffer); the caller releases *result
bool gzfd(const char *name, uint32_t method, const void *buf, unsigned len, OSObject **result) {
    if (!gGzfd) {
        gGzfd = OSDynamicCast(IOACPIPlatformDevice, IORegistryEntry::fromPath("IOACPIPlane:/_SB/GZFD"));
        if (!gGzfd) return false;
    }
    OSObject *params[3] = {OSNumber::withNumber(0ULL, 32), OSNumber::withNumber(method, 32), OSData::withBytes(buf, len)};
    IOReturn r = (params[0] && params[1] && params[2]) ? gGzfd->evaluateObject(name, result, params, 3)
                                                       : kIOReturnNoMemory;
    for (auto *o : params) OSSafeReleaseNULL(o);
    return r == kIOReturnSuccess;
}

// WMAE 0x11 GetFeatureValue, 0x12 SetFeatureValue
bool wmae(uint32_t method, uint32_t feature, uint32_t value, uint32_t *out) {
    uint32_t args[2] = {feature, value};
    OSObject *result = nullptr;
    bool ok = gzfd("WMAE", method, args, 8, &result);
    if (ok && out) {
        auto *n = OSDynamicCast(OSNumber, result);
        if (n) *out = n->unsigned32BitValue(); else ok = false;
    }
    OSSafeReleaseNULL(result);
    return ok;
}

// WMAB 5: count dword, then F9F0-F9F9 as dwords
bool readCurve(uint8_t out[10]) {
    uint32_t zero = 0;
    OSObject *result = nullptr;
    bool ok = gzfd("WMAB", 5, &zero, 4, &result);
    auto *d = OSDynamicCast(OSData, result);
    ok = ok && d && d->getLength() >= 44;
    if (ok) {
        auto *w = static_cast<const uint32_t *>(d->getBytesNoCopy());
        for (int i = 0; i < 10; i++) out[i] = (uint8_t)w[1 + i];
    }
    OSSafeReleaseNULL(result);
    return ok;
}

// WMAB 6: points as bytes at 6, 8, .., 0x18
void writeCurve(const uint8_t v[10]) {
    uint8_t buf[0x1A] = {};
    for (int i = 0; i < 10; i++) buf[6 + 2 * i] = v[i];
    OSObject *result = nullptr;
    gzfd("WMAB", 6, buf, sizeof(buf), &result);
    OSSafeReleaseNULL(result);
}

// GZFD.WMAA: 0x2C set power mode, 0x2D get
bool wmaa(uint32_t method, uint32_t arg, uint32_t *out) {
    OSObject *result = nullptr;
    bool ok = gzfd("WMAA", method, &arg, 4, &result);
    if (ok && out) {
        auto *n = OSDynamicCast(OSNumber, result);
        if (n) *out = n->unsigned32BitValue(); else ok = false;
    }
    OSSafeReleaseNULL(result);
    return ok;
}

void fan(int temp) {
    uint32_t v = 0;
    if (wmaa(0x2D, 0, &v)) gPowerMode = (int)v;
    // a mode change notifies NPCF and the GPU; during the NVIDIA driver's display bring-up it kept the framebuffer
    // heads from publishing, so no mode change in the first two minutes after boot
    uint64_t now, limit;
    clock_get_uptime(&now);
    nanoseconds_to_absolutetime(120ULL * NSEC_PER_SEC, &limit);
    if (now < limit) {
    } else if (gFan || gFanRescue) {
        if (gPowerMode >= 0 && gPowerMode != 0xFF) {
            if (gPrevMode < 0) gPrevMode = gPowerMode;
            wmaa(0x2C, 0xFF, nullptr);
            if (wmaa(0x2D, 0, &v)) gPowerMode = (int)v;
        }
    } else if (gPrevMode >= 0) {
        if (gPowerMode == 0xFF) wmaa(0x2C, (uint32_t)gPrevMode, nullptr);
        if (wmaa(0x2D, 0, &v)) gPowerMode = (int)v;
        gPrevMode = -1;
    }
    if (!wmae(0x11, 0x04020000, 0, &v)) { gFanState = -1; return; }
    gFanState = (int)v;
    gCurveNowOk = readCurve(gCurveNow) && lcp_curve_read_real(gCurveNow, gPowerMode);  // extreme mode answers 1..10
    if (gCurveNowOk && !gCurveBootOk) {
        memcpy(gCurveBoot, gCurveNow, 10);
        gCurveBootOk = true;
        SYSLOG("lcp", "fan curve at boot %u,%u,%u,%u,%u,%u,%u,%u,%u,%u", gCurveBoot[0], gCurveBoot[1], gCurveBoot[2],
               gCurveBoot[3], gCurveBoot[4], gCurveBoot[5], gCurveBoot[6], gCurveBoot[7], gCurveBoot[8], gCurveBoot[9]);
    }
    // a quieter curve gives way to full speed when hot
    if (gFan >= 2) {
        gFanHot = temp >= 95 ? gFanHot + 1 : 0;
        if (gFanHot >= 2 && !gFanRescue) { gFanRescue = 1; SYSLOG("lcp", "package %d C: fans to full speed", temp); }
        if (gFanRescue) {
            gFanCool = (temp >= 0 && temp < 80) ? gFanCool + 1 : 0;
            if (gFanCool >= 12) { gFanRescue = 0; gFanCool = 0; }
        }
    } else {
        gFanRescue = gFanHot = gFanCool = 0;
    }
    bool full = gFan == 1 || gFanRescue;
    if (full) {
        if (v != 1) wmae(0x12, 0x04020000, 1, nullptr);
        gFanApplied = 1;
    } else if (gFanApplied) {
        if (v != 0) wmae(0x12, 0x04020000, 0, nullptr);
        gFanApplied = 0;
    }
    uint8_t want[10];
    bool custom = false;
    if (gFan == 2 && gCurveWantSet) {
        memcpy(want, gCurveWant, 10);
        custom = true;
    } else if (gFan == 3 && gCurveBootOk) {
        bool empty = true;
        for (int i = 0; i < 10; i++) empty = empty && !gCurveBoot[i];
        for (int i = 0; i < 10; i++)
            want[i] = empty ? kLowCurve[i] : (i >= 8 ? gCurveBoot[i] : (uint8_t)max(1, gCurveBoot[i] * 6 / 10));
        custom = true;
    } else if (gCurveTouched && gCurveBootOk) {
        memcpy(want, gCurveBoot, 10);
    } else {
        memcpy(want, gCurveNow, 10);
    }
    if (gCurveNowOk && memcmp(want, gCurveNow, 10) != 0) {
        writeCurve(want);
        memcpy(gCurveNow, want, 10);
    }
    gCurveTouched = custom;
    if (wmae(0x11, 0x04030001, 0, &v)) gFanRpm1 = (int)v;
    if (wmae(0x11, 0x04030002, 0, &v)) gFanRpm2 = (int)v;
}

// "waiting for 1 of 24 cpus since 90 s" while a pass is out, so a cpu that does not answer shows in the status
void passText() {
    const LcpPass *p = &gState.pass;
    uint32_t missing = lcp_pass_missing(p), beyond = lcp_cpus_beyond(gRealNcpus ? *gRealNcpus : 0);
    if (!gCpuOk)
        snprintf(gPassText, sizeof(gPassText), "off");
    else if (!gMpCpusCall)
        snprintf(gPassText, sizeof(gPassText), "no per-cpu calls: _mp_cpus_call not found");
    else if (missing)
        snprintf(gPassText, sizeof(gPassText), "waiting for %u of %u cpus since %u s", missing, p->queued, lcp_pass_waiting(p, gTicks));
    else if (beyond)
        snprintf(gPassText, sizeof(gPassText), "async, %u cpus above %d not reached", beyond, LCP_MAX_CPUS);
    else
        snprintf(gPassText, sizeof(gPassText), "async");
}

int schedLook(void *) { return schedSetup(); }

void tick(thread_call_param_t, thread_call_param_t) {
    bool fanDue = gTicks++ % 5 == 0;
    bool hwpOn = gHwp && gXcpmHwpEnabled;
    // per-cpu passes (HWP requests, and the capabilities the scheduler setup needs): queued, never waited for
    LcpIn in = {};
    in.tick = gTicks;
    in.ncpus = gRealNcpus ? *gRealNcpus : 0;
    in.cpuOk = gCpuOk;
    in.canQueue = gMpCpusCall != nullptr;
    in.hwp = hwpOn;
    in.sched = gSched;
    in.schedDone = gSchedSetupDone;
    in.xcpmFlag = hwpOn ? (int)*gXcpmHwpEnabled : 0;
    in.epp = gEpp;
    in.check = gHwpCheck;
    lcp_step(&gState, &in, queuePass);
    switch (lcp_sched_poll(&gState, gSched, gCpuOk, gSchedSetupDone, gTicks, schedLook, nullptr)) {
    case LCP_SCHED_DONE:
        gSchedSetupDone = true;
        break;
    case LCP_SCHED_GAVE_UP:
        gSchedSetupDone = true;
        gSchedWhy = "gave up: no HWP range from all recommended cpus (or the recommended mask is empty)";
        SYSLOG("lcp", "sched off after %d tries, cpus 0x%llx did not report", LCP_SCHED_TRIES, (unsigned long long)gSchedMissing);
        break;
    default:
        break;
    }
    if (fanDue) fan(pkgTempC());
    // sched
    if (gPsetPreferred) {
        if (gSched) {
            if (*gPsetPreferred != gMaskFav) *gPsetPreferred = gMaskFav;
            if (*gPsetMigration != gMaskE) *gPsetMigration = gMaskE;
            gSchedApplied = 1;
        } else if (gSchedApplied) {
            *gPsetPreferred = 0;
            *gPsetMigration = 0;
            gSchedApplied = 0;
        }
    }
    // hwp: XCPM's flag is cleared every tick; the pass above saw it first
    if (hwpOn) {
        *gXcpmHwpEnabled = 0;
    } else if (!gHwp && gState.hwpApplied && gXcpmHwpEnabled) {
        *gXcpmHwpEnabled = 1;  // XCPM takes the request back at its next p-state change
        gState.hwpApplied = 0;
    }
    passText();
    // package power over the last tick, from the energy counter
    int temp = pkgTempC();
    uint64_t unit = rdmsr64(kMsrRaplUnit), nowAbs, ns;
    uint32_t energy = (uint32_t)rdmsr64(kMsrPkgEnergy);
    clock_get_uptime(&nowAbs);
    if (gLastEnergyTime) {
        absolutetime_to_nanoseconds(nowAbs - gLastEnergyTime, &ns);
        uint64_t uj = ((uint64_t)(energy - gLastEnergy) * 1000000ULL) >> ((unit >> 8) & 0x1F);
        if (ns) gPkgW = (int)(uj * 1000 / ns);
    }
    gLastEnergy = energy;
    gLastEnergyTime = nowAbs;
    // heat guard: step the cap down when 30 of the last 60 s were at 100 C or more, back up 5 W per 30 s below 90 C
    if (!gPl || !gGuard) {
        gCapW = gHotSeconds = gCoolSeconds = 0;
        gHotBits = 0;
    } else {
        // a window, not a run: the package swings between 93 and 104 C within seconds and is never hot 60 s in a row
        if (lcp_heat_tick(&gHotBits, temp, &gHotSeconds)) {
            int from = gCapW ? gCapW : gPkgW;
            gCapW = max(45, from - 10);
            gHotSeconds = 0;
            gHolds++;
            SYSLOG("lcp", "package at 100 C or more for %d of %d s (%d C, %d W now): power limit capped at %d W", LCP_HEAT_STEP,
                   LCP_HEAT_WINDOW, temp, gPkgW, gCapW);
        }
        if (gCapW) {
            gCoolSeconds = (temp >= 0 && temp < 90) ? gCoolSeconds + 1 : 0;
            if (gCoolSeconds >= 30) {
                gCapW += 5;
                gCoolSeconds = 0;
                if (gCapW >= (int)(((rdmsr64(kMsrPkgPowerLimit) & 0x7FFF)) >> (unit & 0xF))) gCapW = 0;
            }
        }
    }
    if (gPl && mapMchbar()) {
        if (gMchOriginal >> 63) {
            snprintf(gStatus, sizeof(gStatus), "MCHBAR power limit locked (0x%llx); pl not applied",
                     (unsigned long long)gMchOriginal);
            gPl = 0;
        } else {
            bool plOk = false;
            uint64_t raw = rdmsr64(kMsrPkgPowerLimit, &plOk), want = 0;
            // a failed read of MSR 0x610 writes nothing: 0 W in the memory controller would be the lower limit
            if (lcp_pl_want(raw, plOk, gCapW, (unsigned)(unit & 0xF), &want)) {
                uint64_t cur = ((uint64_t)gMchPl[1] << 32) | gMchPl[0];
                if (cur != want) writeMch(want);
                gPlApplied = 1;
            }
        }
    }
    if (!gPl && gPlApplied && gMchSaved) {
        writeMch(gMchOriginal);
        gPlApplied = 0;
    }
    if (strncmp(gStatus, "MCHBAR power limit locked", 25) != 0)
        snprintf(gStatus, sizeof(gStatus),
                 "cpu %s, xcpm hwp flag %s, hwp %d (%s, rewrites %u, passes %u, check %d s), pl %d (guard %d, hot %d of 60 s, cap %d W, steps %u), epp %d, pkg %d C %d W, "
                 "mchbar %s, "
                 "fan mode %d%s, power mode 0x%x%s, full speed %s (%d / %d rpm), sched %d (%s, favoured 0x%llx, avoid 0x%llx)",
                 gCpuOk ? "arrow lake" : "unsupported", gXcpmHwpEnabled ? (*gXcpmHwpEnabled ? "1" : "0") : "missing",
                 gState.hwpApplied, gPassText, gState.rewrites, gState.passes, gHwpCheck, gPlApplied, gGuard, gHotSeconds, gCapW, gHolds, gEpp, temp, gPkgW,
                 gMchPl ? "mapped" : "not mapped", gFan, gFanRescue ? " (hot: full)" : "", gPowerMode,
                 (gFan && gPowerMode >= 0 && gPowerMode != 0xFF) ? " (custom needs AC)" : "",
                 gFanState < 0 ? "unknown" : (gFanState ? "on" : "off"), gFanRpm1,
                 gFanRpm2, gSchedApplied, gSchedWhy, (unsigned long long)gMaskFav, (unsigned long long)gMaskE);
    uint64_t deadline;
    clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
    thread_call_enter_delayed(gTick, deadline);
}

int sysctlInt(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    int v = *static_cast<int *>(arg1);
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (arg1 == &gEpp) {
        if (v < 0 || v > 255) return EINVAL;
    } else if (arg1 == &gFan) {
        if (v < 0 || v > 3) return EINVAL;
    } else if (arg1 == &gHwpCheck) {
        if (v < 0 || v > 86400) return EINVAL;
    } else if (v != 0 && v != 1) {
        return EINVAL;
    }
    if (arg1 == &gHwp && v && (!gXcpmHwpEnabled || !gMpCpusCall)) return ENOTSUP;
    if (!gCpuOk && v && arg1 != &gEpp && arg1 != &gFan && arg1 != &gHwpCheck) return ENOTSUP;
    *static_cast<int *>(arg1) = v;
    return 0;
}

// "a,b,..,j": ten points; reading shows the EC's current curve
int sysctlCurve(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    char buf[64];
    const uint8_t *c = gCurveNowOk ? gCurveNow : gCurveWant;
    snprintf(buf, sizeof(buf), "%u,%u,%u,%u,%u,%u,%u,%u,%u,%u", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9]);
    int err = sysctl_handle_string(oidp, buf, sizeof(buf), req);
    if (err || !req->newptr) return err;
    uint8_t v[10];
    if (!lcp_curve_parse(buf, v)) return EINVAL;  // ten fan levels, 1 to 10 each
    memcpy(gCurveWant, v, 10);
    gCurveWantSet = true;
    return 0;
}

}  // namespace
extern struct sysctl_oid sysctl__debug_legioncpu, sysctl__debug_legioncpu_hwp, sysctl__debug_legioncpu_pl,
    sysctl__debug_legioncpu_sched, sysctl__debug_legioncpu_guard, sysctl__debug_legioncpu_fan, sysctl__debug_legioncpu_fancurve, sysctl__debug_legioncpu_epp, sysctl__debug_legioncpu_hwpcheck, sysctl__debug_legioncpu_status;
namespace {
void pluginStart() {
    gCpuOk = arrowLake();
    if (!gCpuOk) gHwp = gPl = 0;
    if (checkKernelArgument("-legioncpunohwp")) gHwp = 0;
    if (checkKernelArgument("-legioncpunopl")) gPl = 0;
    if (checkKernelArgument("-legioncpunofan")) gFan = 0;
    if (checkKernelArgument("-legioncpunosched") || !gCpuOk) gSched = 0;
    gState.eppApplied = -1;
    SYSLOG("lcp", "start, cpu %s", gCpuOk ? "Arrow Lake" : "not Arrow Lake: switches stay off");
    sysctl_register_oid(&sysctl__debug_legioncpu);
    sysctl_register_oid(&sysctl__debug_legioncpu_hwp);
    sysctl_register_oid(&sysctl__debug_legioncpu_pl);
    sysctl_register_oid(&sysctl__debug_legioncpu_sched);
    sysctl_register_oid(&sysctl__debug_legioncpu_guard);
    sysctl_register_oid(&sysctl__debug_legioncpu_fan);
    sysctl_register_oid(&sysctl__debug_legioncpu_fancurve);
    sysctl_register_oid(&sysctl__debug_legioncpu_epp);
    sysctl_register_oid(&sysctl__debug_legioncpu_hwpcheck);
    sysctl_register_oid(&sysctl__debug_legioncpu_status);
    lilu.onPatcherLoadForce([](void *, KernelPatcher &patcher) {
        if (gCpuOk) {
            auto addr = patcher.solveSymbol(KernelPatcher::KernelID, "_xcpm_hwp_enabled");
            if (addr) gXcpmHwpEnabled = reinterpret_cast<volatile uint32_t *>(addr);
            else { SYSLOG("lcp", "_xcpm_hwp_enabled not found: hwp stays off"); gHwp = 0; }
            patcher.clearError();
            gChooseProc = reinterpret_cast<const uint8_t *>(patcher.solveSymbol(KernelPatcher::KernelID, "_choose_processor_smt"));
            patcher.clearError();
            gPsetArray = reinterpret_cast<void **>(patcher.solveSymbol(KernelPatcher::KernelID, "_pset_array"));
            patcher.clearError();
            gMpCpusCall = reinterpret_cast<MpCpusCallFn>(patcher.solveSymbol(KernelPatcher::KernelID, "_mp_cpus_call"));
            patcher.clearError();
            gRealNcpus = reinterpret_cast<const volatile uint32_t *>(patcher.solveSymbol(KernelPatcher::KernelID, "_real_ncpus"));
            patcher.clearError();
            if (gMpCpusCall) {
                SYSLOG("lcp", "per-cpu passes: mp_cpus_call, queued and not waited for");
            } else {
                // without it there is no way to reach another cpu that cannot stop the machine: no per-cpu work at all
                SYSLOG("lcp", "_mp_cpus_call not found: hwp and sched stay off");
                gHwp = 0;
                gSchedWhy = "needs _mp_cpus_call, not found";
            }
        }
        gTick = thread_call_allocate(tick, nullptr);
        uint64_t deadline;
        clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
        if (gTick) thread_call_enter_delayed(gTick, deadline);
    });
}

}  // namespace

SYSCTL_NODE(_debug, OID_AUTO, legioncpu, CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, "LegionCpuPower");
SYSCTL_PROC(_debug_legioncpu, OID_AUTO, hwp, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &gHwp, 0,
            sysctlInt, "I", "1 = program HWP requests per core (highest/lowest), 0 = leave them to XCPM");
SYSCTL_PROC(_debug_legioncpu, OID_AUTO, pl, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &gPl, 0,
            sysctlInt, "I", "1 = MCHBAR power limit follows MSR 0x610, 0 = firmware value");
SYSCTL_PROC(_debug_legioncpu, OID_AUTO, sched, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &gSched, 0,
            sysctlInt, "I", "1 = scheduler prefers the favoured P-cores and avoids E-cores, 0 = stock");
SYSCTL_PROC(_debug_legioncpu, OID_AUTO, guard, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &gGuard, 0,
            sysctlInt, "I", "1 = heat guard steps the power limit down at 100 C, 0 = only the CPU's own throttling");
SYSCTL_PROC(_debug_legioncpu, OID_AUTO, fan, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &gFan, 0,
            sysctlInt, "I", "fans: 0 auto (EC curve), 1 full speed, 2 custom curve, 3 low");
SYSCTL_PROC(_debug_legioncpu, OID_AUTO, fancurve, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            sysctlCurve, "A", "custom fan curve for fan=2: ten comma-separated EC values");
SYSCTL_PROC(_debug_legioncpu, OID_AUTO, epp, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &gEpp, 0,
            sysctlInt, "I", "EPP written with hwp=1 (0 performance .. 255 power saving)");
SYSCTL_PROC(_debug_legioncpu, OID_AUTO, hwpcheck, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, &gHwpCheck, 0,
            sysctlInt, "I", "seconds between HWP passes over all CPUs when nothing changed (0 = never)");
SYSCTL_STRING(_debug_legioncpu, OID_AUTO, status, CTLFLAG_RD | CTLFLAG_LOCKED, gStatus, sizeof(gStatus), "state");


static const char *bootargOff[] {"-legioncpuoff"};
static const char *bootargDebug[] {"-legioncpudbg"};
static const char *bootargBeta[] {"-legioncpubeta"};

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowSafeMode,
    bootargOff,
    arrsize(bootargOff),
    bootargDebug,
    arrsize(bootargDebug),
    bootargBeta,
    arrsize(bootargBeta),
    KernelVersion::Tahoe,
    KernelVersion::Tahoe,
    pluginStart
};
