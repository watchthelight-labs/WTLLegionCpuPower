// <wtl> project: legioncpupower | file: src/lcp_logic.h | author: watchthelight </wtl>
//
// The parts of LegionCpuPower that need no kernel: bookkeeping of the per-CPU passes, the heat window, the fan curve
// limits and the power limit value. Plain C so that tests/ can build it on any host (tests/run.sh).
//
// A pass is queued with xnu's mp_cpus_call(mask, NOSYNC, func, arg): the call goes to every CPU and returns at once.
// Each CPU runs func when it takes its interrupt and sets its bit in `done` as the last thing it does. tick() starts a
// pass, looks at `done` on later ticks and never waits. A new pass is queued only when every CPU has answered the last
// one, so a CPU that is slow (or gone) can cost a missed pass but never uses up xnu's call buffers.

#ifndef LCP_LOGIC_H
#define LCP_LOGIC_H

#include <stdint.h>
#include <stdbool.h>

#define LCP_MAX_CPUS 64
#define LCP_NOSYNC 2             // mp_sync_t NOSYNC in osfmk/i386/mp_events.h
#define LCP_QUEUED_UNSET 0xFFFFFFFFu
#define LCP_SCHED_TRIES 5

#define LCP_KIND_NONE 0
#define LCP_KIND_HWP 1           // program the HWP request
#define LCP_KIND_CAPS 2          // only read the HWP capabilities (hwp=0, needs them for sched)

#define LCP_SCHED_IDLE 0
#define LCP_SCHED_DONE 1
#define LCP_SCHED_RETRY 2
#define LCP_SCHED_GAVE_UP 3

typedef struct {
    uint64_t done;               // bit per cpu, set by the callback with an atomic or
    uint64_t asked;              // cpus in the mask of this pass
    uint32_t queued;             // cpus mp_cpus_call says it called or queued; LCP_QUEUED_UNSET until it returned
    uint32_t startTick;
    uint32_t kind;
    int epp;                     // fixed at the start: a change of the sysctl waits for the next pass
    int active;
} LcpPass;

// result of one cpu, written by its callback before it sets its bit in `done`
typedef struct {
    uint8_t highest;             // HWP highest performance, kept from the last good read
    uint8_t ok;                  // the last pass read the capabilities
    uint8_t ctype;               // CPUID leaf 0x1A core type (LCP_CTYPE_*), 0 when the cpu did not report one
    uint32_t changed;            // requests this cpu rewrote in the last pass
} LcpSlot;

typedef struct {
    LcpPass pass;
    LcpSlot slot[LCP_MAX_CPUS];
    int hwpApplied, eppApplied, hwpPending;
    uint32_t lastPassTick, passes, rewrites, completions, schedEval, schedTries, calls;
} LcpState;

typedef struct {
    uint32_t tick;
    uint32_t ncpus;              // real_ncpus, 0 when unknown
    int cpuOk, canQueue, hwp, sched, schedDone, xcpmFlag, epp, check;
} LcpIn;

typedef struct {
    int started;                 // LCP_KIND_* of a pass queued in this call
    int completed;               // LCP_KIND_* of a pass that finished in this call
} LcpOut;

typedef uint32_t (*LcpQueueFn)(uint64_t mask, LcpState *s);

// cpus that a pass can reach: bits 0..63 (xnu's cpu_to_cpumask is 0 above that)
static inline uint64_t lcp_cpu_mask(uint32_t ncpus) {
    if (!ncpus || ncpus >= LCP_MAX_CPUS) return ~0ULL;
    return (1ULL << ncpus) - 1;
}
static inline uint32_t lcp_cpus_beyond(uint32_t ncpus) { return ncpus > LCP_MAX_CPUS ? ncpus - LCP_MAX_CPUS : 0; }

static inline void lcp_pass_mark(LcpPass *p, int cpu) {  // called on the cpu itself, interrupts off
    if (cpu >= 0 && cpu < LCP_MAX_CPUS) __atomic_fetch_or(&p->done, 1ULL << cpu, __ATOMIC_RELEASE);
}
static inline uint32_t lcp_pass_answered(const LcpPass *p) {
    return (uint32_t)__builtin_popcountll(__atomic_load_n(&p->done, __ATOMIC_ACQUIRE));
}
static inline bool lcp_pass_complete(const LcpPass *p) {
    return p->active && p->queued != LCP_QUEUED_UNSET && lcp_pass_answered(p) >= p->queued;
}
static inline uint32_t lcp_pass_missing(const LcpPass *p) {
    if (!p->active || p->queued == LCP_QUEUED_UNSET) return 0;
    uint32_t a = lcp_pass_answered(p);
    return a >= p->queued ? 0 : p->queued - a;
}
static inline uint32_t lcp_pass_waiting(const LcpPass *p, uint32_t tick) {  // seconds, one tick is one second
    return p->active && lcp_pass_missing(p) ? tick - p->startTick : 0;
}
static inline void lcp_pass_begin(LcpPass *p, uint64_t mask, uint32_t kind, int epp, uint32_t tick) {
    __atomic_store_n(&p->done, 0, __ATOMIC_RELEASE);
    p->asked = mask;
    p->queued = LCP_QUEUED_UNSET;
    p->startTick = tick;
    p->kind = kind;
    p->epp = epp;
    p->active = 1;
}

// P and E cores. CPUID leaf 0x1A EAX[31:24] names the core type of the cpu that runs it. A cpu without the leaf answers
// with the data of its highest basic leaf, so maxLeaf (CPUID.0 EAX) has to be 0x1A or more before the byte means anything.
#define LCP_CTYPE_ATOM 0x20
#define LCP_CTYPE_CORE 0x40
#define LCP_HWP_P_MIN 80         // old rule: HWP highest of 80 or more is a P-core
#define LCP_SPLIT_HWP 0
#define LCP_SPLIT_TYPE 1
static inline uint8_t lcp_ctype(uint32_t maxLeaf, uint32_t eax1a) { return maxLeaf >= 0x1A ? (uint8_t)(eax1a >> 24) : 0; }

// P and E masks of the cpus in `cpus`. By core type when every one of them reported a type and both types are there,
// else by the HWP highest value (the rule of 0.4.x). Returns LCP_SPLIT_TYPE or LCP_SPLIT_HWP.
static inline int lcp_split_cores(const LcpSlot *slot, uint64_t cpus, uint64_t *p, uint64_t *e) {
    bool anyCore = false, anyAtom = false, typed = cpus != 0;
    for (int c = 0; c < LCP_MAX_CPUS; c++) {
        if (!(cpus >> c & 1)) continue;
        if (slot[c].ctype == LCP_CTYPE_CORE) anyCore = true;
        else if (slot[c].ctype == LCP_CTYPE_ATOM) anyAtom = true;
        else typed = false;
    }
    typed = typed && anyCore && anyAtom;
    *p = *e = 0;
    for (int c = 0; c < LCP_MAX_CPUS; c++) {
        if (!(cpus >> c & 1)) continue;
        bool isP = typed ? slot[c].ctype == LCP_CTYPE_CORE : slot[c].highest >= LCP_HWP_P_MIN;
        if (isP) *p |= 1ULL << c; else *e |= 1ULL << c;
    }
    return typed ? LCP_SPLIT_TYPE : LCP_SPLIT_HWP;
}

// is a HWP pass due: first start, the first ten ticks, XCPM's flag back on, a new EPP, or hwpcheck seconds since the last
static inline bool lcp_hwp_due(int applied, uint32_t tick, int xcpmFlag, int epp, int eppApplied, int check, uint32_t last) {
    return !applied || tick <= 10 || xcpmFlag || epp != eppApplied || (check > 0 && tick - last >= (uint32_t)check);
}

// one tick of the pass driver: collect a finished pass, note that one is due, queue at most one new pass
static inline LcpOut lcp_step(LcpState *s, const LcpIn *in, LcpQueueFn queue) {
    LcpOut o = {0, 0};
    if (lcp_pass_complete(&s->pass)) {
        if (s->pass.kind == LCP_KIND_HWP) {
            s->passes++;
            for (int c = 0; c < LCP_MAX_CPUS; c++) s->rewrites += s->slot[c].changed;
        }
        s->completions++;
        o.completed = (int)s->pass.kind;
        s->pass.active = 0;
    }
    if (!in->hwp)
        s->hwpPending = 0;
    else if (lcp_hwp_due(s->hwpApplied, in->tick, in->xcpmFlag, in->epp, s->eppApplied, in->check, s->lastPassTick))
        s->hwpPending = 1;  // stays set while a pass is still out
    if (!in->canQueue || s->pass.active) return o;
    int kind = LCP_KIND_NONE;
    if (in->hwp && s->hwpPending)
        kind = LCP_KIND_HWP;
    else if (!in->hwp && in->sched && in->cpuOk && !in->schedDone && s->completions == s->schedEval)
        kind = LCP_KIND_CAPS;
    if (kind == LCP_KIND_NONE) return o;
    uint64_t mask = lcp_cpu_mask(in->ncpus);
    lcp_pass_begin(&s->pass, mask, (uint32_t)kind, in->epp, in->tick);
    for (int c = 0; c < LCP_MAX_CPUS; c++) {
        s->slot[c].changed = 0;
        s->slot[c].ok = 0;
    }
    uint32_t n = queue(mask, s);
    s->calls++;
    __atomic_store_n(&s->pass.queued, n, __ATOMIC_RELEASE);
    if (kind == LCP_KIND_HWP) {
        s->hwpApplied = 1;
        s->hwpPending = 0;
        s->eppApplied = in->epp;
        s->lastPassTick = in->tick;
    }
    o.started = kind;
    return o;
}

// the scheduler setup looks at the capabilities once per finished pass and gives up after LCP_SCHED_TRIES looks
static inline int lcp_sched_poll(LcpState *s, int sched, int cpuOk, int done, uint32_t tick, int (*setup)(void *), void *ctx) {
    if (!sched || !cpuOk || done || tick < 2 || s->completions == s->schedEval) return LCP_SCHED_IDLE;
    s->schedEval = s->completions;
    if (setup(ctx)) return LCP_SCHED_DONE;
    return ++s->schedTries >= LCP_SCHED_TRIES ? LCP_SCHED_GAVE_UP : LCP_SCHED_RETRY;
}

// heat guard: one bit per second of the last 60, set when the package was at 100 C or more. True when LCP_HEAT_STEP of
// them are set: the caller caps the power limit and the window starts empty again. *hot is the count before that.
#define LCP_HEAT_WINDOW 60
#define LCP_HEAT_STEP 30
static inline bool lcp_heat_tick(uint64_t *bits, int tempC, int *hot) {
    *bits = ((*bits << 1) | (tempC >= 100 ? 1u : 0u)) & ((1ULL << LCP_HEAT_WINDOW) - 1);
    *hot = __builtin_popcountll(*bits);
    if (*hot < LCP_HEAT_STEP) return false;
    *bits = 0;
    return true;
}

// fan curve: ten points, each a fan level 1 to 10
#define LCP_CURVE_POINTS 10
#define LCP_CURVE_MIN 1
#define LCP_CURVE_MAX 10
static inline bool lcp_curve_ok(const uint8_t v[LCP_CURVE_POINTS]) {
    for (int i = 0; i < LCP_CURVE_POINTS; i++)
        if (v[i] < LCP_CURVE_MIN || v[i] > LCP_CURVE_MAX) return false;
    return true;
}
// In extreme mode (WMAA 0x2D answers 0xE0) the firmware answers a table read with the fixed levels 1..10, whatever the EC
// holds. Such a read is not the table: taking it for the boot curve would write 1..10 back later. In other modes 1..10
// is an ordinary curve.
#define LCP_MODE_CUSTOM 0xFF
#define LCP_MODE_EXTREME 0xE0
static inline bool lcp_curve_read_real(const uint8_t v[LCP_CURVE_POINTS], int powerMode) {
    if (powerMode != LCP_MODE_EXTREME) return true;
    for (int i = 0; i < LCP_CURVE_POINTS; i++)
        if (v[i] != i + 1) return true;
    return false;
}
// "a,b,..,j" with an optional newline at the end; false leaves out untouched
static inline bool lcp_curve_parse(const char *p, uint8_t out[LCP_CURVE_POINTS]) {
    uint8_t v[LCP_CURVE_POINTS];
    for (int i = 0; i < LCP_CURVE_POINTS; i++) {
        unsigned n = 0, digits = 0;
        while (*p >= '0' && *p <= '9' && digits < 4) { n = n * 10 + (unsigned)(*p++ - '0'); digits++; }
        if (!digits || n < LCP_CURVE_MIN || n > LCP_CURVE_MAX) return false;
        v[i] = (uint8_t)n;
        if (i < LCP_CURVE_POINTS - 1 && *p++ != ',') return false;
    }
    if (*p && *p != '\n') return false;
    for (int i = 0; i < LCP_CURVE_POINTS; i++) out[i] = v[i];
    return true;
}

// MCHBAR value from MSR 0x610: the lock bit off and, with a cap, PL1 and PL2 held at capW watts. false when MSR 0x610
// could not be read: writing 0 W into the memory controller would be the lower limit.
static inline bool lcp_pl_want(uint64_t raw, bool readOk, int capW, unsigned unitShift, uint64_t *want) {
    if (!readOk) return false;
    uint64_t w = raw & ~(1ULL << 63);
    if (capW) {
        uint64_t cap = (uint64_t)capW << unitShift;
        if ((w & 0x7FFF) > cap) w = (w & ~0x7FFFULL) | cap;
        if (((w >> 32) & 0x7FFF) > cap) w = (w & ~(0x7FFFULL << 32)) | (cap << 32);
    }
    *want = w;
    return true;
}

#endif
