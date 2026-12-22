// <wtl> project: legioncpupower | file: tests/test_logic.c | author: watchthelight </wtl>
// Host test of src/lcp_logic.h: the per-CPU pass driver against a fake machine, the heat window, the fan curve limits
// and the power limit value. Build and run with tests/run.sh.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/lcp_logic.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

// ---- fake machine: each cpu answers at once, after `delay` ticks, or never; offline cpus are skipped by the call ----
enum { IMMEDIATE = 0, LATE = 1, NEVER = 2, OFFLINE = 3 };
static int mode[LCP_MAX_CPUS], delay[LCP_MAX_CPUS], readFails[LCP_MAX_CPUS], pendingAt[LCP_MAX_CPUS], pending[LCP_MAX_CPUS];
static uint32_t now, fakeCalls;

static void machine_reset(void) {
    memset(mode, 0, sizeof mode); memset(delay, 0, sizeof delay); memset(readFails, 0, sizeof readFails);
    memset(pending, 0, sizeof pending); memset(pendingAt, 0, sizeof pendingAt);
    now = 0; fakeCalls = 0;
}

// what the kext's callback does on cpu c: read, write the slot, and always mark itself done
static void callback(int c, LcpState *s) {
    if (!readFails[c]) {
        s->slot[c].highest = c < 8 ? 90 : 60;
        s->slot[c].ok = 1;
        if (s->pass.kind == LCP_KIND_HWP && s->pass.epp != 0x20) s->slot[c].changed = 1;
    }
    lcp_pass_mark(&s->pass, c);
}

static uint32_t fake_queue(uint64_t mask, LcpState *s) {
    uint32_t n = 0;
    fakeCalls++;
    for (int c = 0; c < LCP_MAX_CPUS; c++) {
        if (!(mask >> c & 1) || mode[c] == OFFLINE) continue;
        n++;
        if (mode[c] == IMMEDIATE) callback(c, s);
        else if (mode[c] == LATE) { pending[c] = 1; pendingAt[c] = (int)now + delay[c]; }
        else if (mode[c] == NEVER) { /* the cpu does not take its interrupt */ }
    }
    return n;
}

// late cpus answer when their time has come
static void machine_tick(LcpState *s) {
    for (int c = 0; c < LCP_MAX_CPUS; c++)
        if (pending[c] && (int)now >= pendingAt[c]) { pending[c] = 0; callback(c, s); }
}

static LcpIn base(unsigned ncpus) {
    LcpIn in = {0};
    in.ncpus = ncpus; in.cpuOk = 1; in.canQueue = 1; in.hwp = 1; in.sched = 0; in.epp = 0x20; in.check = 60;
    return in;
}

static LcpOut tick(LcpState *s, LcpIn *in) {
    now++;
    in->tick = now;
    machine_tick(s);
    return lcp_step(s, in, fake_queue);
}

static void test_all_answer(void) {
    machine_reset();
    LcpState s; memset(&s, 0, sizeof s); s.eppApplied = -1;
    LcpIn in = base(20);
    LcpOut o = tick(&s, &in);
    CHECK(o.started == LCP_KIND_HWP);
    CHECK(fakeCalls == 1);
    CHECK(s.pass.queued == 20);
    CHECK(lcp_pass_missing(&s.pass) == 0);
    o = tick(&s, &in);                       // collected, and the first ten ticks start the next one
    CHECK(o.completed == LCP_KIND_HWP);
    CHECK(s.passes == 1);
    CHECK(s.slot[3].highest == 90 && s.slot[12].highest == 60);
    // after the first ten ticks and with nothing changed, only the check interval starts a pass
    for (int i = 0; i < 20; i++) tick(&s, &in);
    uint32_t calls = fakeCalls;
    for (int i = 0; i < 40; i++) tick(&s, &in);  // 40 s: not yet due
    CHECK(fakeCalls == calls);
    for (int i = 0; i < 30; i++) tick(&s, &in);  // 70 s since the last pass
    CHECK(fakeCalls == calls + 1);
}

static void test_cpu_never_answers(void) {
    machine_reset();
    mode[7] = NEVER;
    LcpState s; memset(&s, 0, sizeof s); s.eppApplied = -1;
    LcpIn in = base(20);
    tick(&s, &in);
    CHECK(fakeCalls == 1);
    for (int i = 0; i < 600; i++) {
        in.xcpmFlag = (i % 7 == 0);          // XCPM keeps taking the request back
        if (i == 100) in.epp = 0x40;
        tick(&s, &in);
    }
    CHECK(fakeCalls == 1);                   // never queued again while cpu 7 owes the last pass
    CHECK(s.passes == 0 && s.completions == 0);
    CHECK(lcp_pass_missing(&s.pass) == 1);
    CHECK(lcp_pass_waiting(&s.pass, now) == 600);
    CHECK(s.hwpPending == 1);                // the due pass waits, it is not lost
}

static void test_cpu_late(void) {
    machine_reset();
    mode[5] = LATE; delay[5] = 30;
    LcpState s; memset(&s, 0, sizeof s); s.eppApplied = -1;
    LcpIn in = base(20);
    tick(&s, &in);
    for (int i = 0; i < 20; i++) tick(&s, &in);
    CHECK(fakeCalls == 1 && lcp_pass_missing(&s.pass) == 1);
    for (int i = 0; i < 15; i++) tick(&s, &in);   // cpu 5 answers at tick 31
    CHECK(s.passes >= 1);
    CHECK(lcp_pass_missing(&s.pass) <= 1);
    CHECK(fakeCalls >= 2);                   // the pass that waited behind the slow cpu ran after it answered
}

static void test_more_cpus_than_mask(void) {
    machine_reset();
    LcpState s; memset(&s, 0, sizeof s); s.eppApplied = -1;
    LcpIn in = base(70);
    tick(&s, &in);
    CHECK(lcp_cpu_mask(70) == ~0ULL && lcp_cpu_mask(64) == ~0ULL && lcp_cpu_mask(20) == (1ULL << 20) - 1);
    CHECK(lcp_cpus_beyond(70) == 6 && lcp_cpus_beyond(64) == 0 && lcp_cpus_beyond(20) == 0);
    CHECK(s.pass.queued == 64);              // the call can only reach 64
    tick(&s, &in);
    CHECK(s.passes == 1);
    // a cpu number outside the mask is ignored by the callback side
    LcpPass p; memset(&p, 0, sizeof p);
    lcp_pass_mark(&p, 64); lcp_pass_mark(&p, -1);
    CHECK(p.done == 0);
}

static void test_offline_and_failed_read(void) {
    machine_reset();
    mode[4] = OFFLINE; mode[9] = OFFLINE;
    readFails[2] = 1;                        // reads fail on cpu 2 but it still answers
    LcpState s; memset(&s, 0, sizeof s); s.eppApplied = -1;
    LcpIn in = base(20);
    tick(&s, &in);
    CHECK(s.pass.queued == 18);
    tick(&s, &in);
    CHECK(s.passes == 1);
    CHECK(s.slot[2].ok == 0 && s.slot[3].ok == 1);
}

static void test_epp_changes_during_pass(void) {
    machine_reset();
    mode[3] = LATE; delay[3] = 5;
    LcpState s; memset(&s, 0, sizeof s); s.eppApplied = -1;
    LcpIn in = base(8);
    in.epp = 0x20;
    tick(&s, &in);                           // pass 1 with epp 0x20
    CHECK(s.pass.epp == 0x20);
    in.epp = 0x80;                           // sysctl changes while cpu 3 is still out
    tick(&s, &in); tick(&s, &in);
    CHECK(fakeCalls == 1 && s.pass.epp == 0x20);
    for (int i = 0; i < 10; i++) tick(&s, &in);
    CHECK(fakeCalls >= 2);
    CHECK(s.eppApplied == 0x80);
}

static void test_sched_off(void) {
    machine_reset();
    LcpState s; memset(&s, 0, sizeof s); s.eppApplied = -1;
    LcpIn in = base(20);
    in.hwp = 0; in.sched = 0;
    for (int i = 0; i < 100; i++) tick(&s, &in);
    CHECK(fakeCalls == 0);                   // no switch left that stops all cpus
    // hwp on with check 0 and sched 0: ten passes at the start and no more
    memset(&s, 0, sizeof s); s.eppApplied = -1; machine_reset();
    in.hwp = 1; in.check = 0;
    for (int i = 0; i < 100; i++) tick(&s, &in);
    CHECK(fakeCalls <= 10 && fakeCalls >= 5);
    uint32_t c = fakeCalls;
    for (int i = 0; i < 200; i++) tick(&s, &in);
    CHECK(fakeCalls == c);
    // no cross-cpu call available: nothing is queued
    memset(&s, 0, sizeof s); s.eppApplied = -1; machine_reset();
    in.canQueue = 0;
    for (int i = 0; i < 50; i++) tick(&s, &in);
    CHECK(fakeCalls == 0);
}

static int setupGood(void *ctx) { (void)ctx; return 1; }
static int setupBad(void *ctx) { (*(int *)ctx)++; return 0; }

static void test_sched_setup(void) {
    machine_reset();
    LcpState s; memset(&s, 0, sizeof s); s.eppApplied = -1;
    LcpIn in = base(20);
    in.hwp = 0; in.sched = 1;
    int looks = 0, res = 0, gave = 0, done = 0;
    for (int i = 0; i < 60 && !done; i++) {
        tick(&s, &in);
        res = lcp_sched_poll(&s, in.sched, in.cpuOk, done, now, setupBad, &looks);
        if (res == LCP_SCHED_GAVE_UP) { gave = 1; done = 1; }
    }
    CHECK(gave && looks == LCP_SCHED_TRIES);
    uint32_t calls = fakeCalls;
    CHECK(calls == LCP_SCHED_TRIES);
    for (int i = 0; i < 100; i++) {
        in.schedDone = 1;
        tick(&s, &in);
        CHECK(lcp_sched_poll(&s, in.sched, in.cpuOk, 1, now, setupBad, &looks) == LCP_SCHED_IDLE);
    }
    CHECK(fakeCalls == calls && looks == LCP_SCHED_TRIES);   // nothing repeats after giving up
    // the good case: every cpu reads, the first look succeeds after one pass
    machine_reset();
    memset(&s, 0, sizeof s); s.eppApplied = -1;
    in.schedDone = 0;
    done = 0;
    for (int i = 0; i < 10 && !done; i++) {
        tick(&s, &in);
        if (lcp_sched_poll(&s, in.sched, in.cpuOk, done, now, setupGood, NULL) == LCP_SCHED_DONE) done = 1;
    }
    CHECK(done && fakeCalls == 1);
    // a cpu that never answers keeps the setup waiting without more calls
    machine_reset();
    mode[6] = NEVER;
    memset(&s, 0, sizeof s); s.eppApplied = -1;
    in.schedDone = 0;
    for (int i = 0; i < 200; i++) {
        tick(&s, &in);
        CHECK(lcp_sched_poll(&s, in.sched, in.cpuOk, 0, now, setupBad, &looks) == LCP_SCHED_IDLE);
    }
    CHECK(fakeCalls == 1);
}

static void test_heat(void) {
    // the cooler swings 93 to 104 C: 60 in a row never happens, 30 of 60 does
    uint64_t bits = 0; int hot = 0, steps = 0;
    for (int t = 0; t < 600; t++)
        if (lcp_heat_tick(&bits, (t % 3) ? 104 : 93, &hot)) steps++;
    CHECK(steps >= 5);
    // steady 99 C: never
    bits = 0; steps = 0;
    for (int t = 0; t < 600; t++) if (lcp_heat_tick(&bits, 99, &hot)) steps++;
    CHECK(steps == 0 && hot == 0);
    // 29 hot seconds then cool: no step; the 30th makes one
    bits = 0; steps = 0;
    for (int t = 0; t < 29; t++) if (lcp_heat_tick(&bits, 100, &hot)) steps++;
    for (int t = 0; t < 31; t++) if (lcp_heat_tick(&bits, 80, &hot)) steps++;
    CHECK(steps == 0);
    bits = 0;
    for (int t = 0; t < 29; t++) lcp_heat_tick(&bits, 100, &hot);
    CHECK(lcp_heat_tick(&bits, 100, &hot) && hot == 30 && bits == 0);
    // old hot seconds leave the window: 29 hot, 40 cool, 29 hot is not 58 of 60
    bits = 0; steps = 0;
    for (int t = 0; t < 29; t++) if (lcp_heat_tick(&bits, 101, &hot)) steps++;
    for (int t = 0; t < 40; t++) if (lcp_heat_tick(&bits, 70, &hot)) steps++;
    for (int t = 0; t < 29; t++) if (lcp_heat_tick(&bits, 101, &hot)) steps++;
    CHECK(steps == 0);
    // an unreadable temperature (-1) is not hot
    bits = 0;
    for (int t = 0; t < 100; t++) CHECK(!lcp_heat_tick(&bits, -1, &hot));
}

static void test_curve(void) {
    uint8_t v[10], keep[10] = {9, 9, 9, 9, 9, 9, 9, 9, 9, 9};
    CHECK(lcp_curve_parse("2,2,3,4,5,6,7,8,9,10", v) && v[0] == 2 && v[9] == 10);
    CHECK(lcp_curve_parse("1,1,1,1,1,1,1,1,1,1\n", v) && v[5] == 1);
    CHECK(lcp_curve_parse("10,10,10,10,10,10,10,10,10,10", v) && v[3] == 10);
    CHECK(lcp_curve_ok(v));
    const char *bad[] = {"0,0,0,0,0,0,0,0,0,0", "0,2,3,4,5,6,7,8,9,10", "2,2,3,4,5,6,7,8,9,11", "255,255,255,255,255,255,255,255,255,255",
                         "2,2,3,4,5,6,7,8,9,256", "2,2,3,4,5,6,7,8,9", "2,2,3,4,5,6,7,8,9,10,5", "2,2,3,4,5,6,7,8,9,x",
                         "", "2,2,3,4,5,6,7,8,9,10 ", " 2,2,3,4,5,6,7,8,9,10", "-1,2,3,4,5,6,7,8,9,10", "2;2;3;4;5;6;7;8;9;10",
                         "2,2,3,4,5,6,7,8,9,00010000"};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memcpy(v, keep, 10);
        CHECK(!lcp_curve_parse(bad[i], v));
        CHECK(memcmp(v, keep, 10) == 0);
    }
    uint8_t z[10] = {0}, hi[10] = {11, 11, 11, 11, 11, 11, 11, 11, 11, 11}, ok[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    CHECK(!lcp_curve_ok(z) && !lcp_curve_ok(hi) && lcp_curve_ok(ok));
}

static void test_pl(void) {
    uint64_t want = 0xDEAD;
    // unit shift 3: 1/8 W. PL1 120 W = 960, PL2 168 W = 1344, locked
    uint64_t raw = (1ULL << 63) | (1344ULL << 32) | 960ULL;
    CHECK(!lcp_pl_want(0, false, 0, 3, &want) && want == 0xDEAD);   // a failed read writes nothing
    CHECK(lcp_pl_want(raw, true, 0, 3, &want) && want == (raw & ~(1ULL << 63)));
    CHECK(lcp_pl_want(raw, true, 60, 3, &want) && (want & 0x7FFF) == 480 && ((want >> 32) & 0x7FFF) == 480 && !(want >> 63));
    CHECK(lcp_pl_want(raw, true, 200, 3, &want) && (want & 0x7FFF) == 960 && ((want >> 32) & 0x7FFF) == 1344);
}

// ---- core types: P and E cores from CPUID leaf 0x1A, replayed over a saved MADT and CPUID set ----
static int read_hex_bytes(const char *path, unsigned char *out, int max) {
    FILE *f = fopen(path, "r");
    char line[256];
    int n = 0;
    if (!f) { printf("FAIL cannot open %s\n", path); fails++; return -1; }
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        for (char *p = line;;) {
            char *end;
            unsigned long v = strtoul(p, &end, 16);
            if (end == p || n >= max) break;
            out[n++] = (unsigned char)v;
            p = end;
        }
    }
    fclose(f);
    return n;
}

// the enabled x2APIC entries of the MADT, in table order; returns how many
static int madt_enabled_ids(const char *path, uint32_t *ids, int max) {
    static unsigned char t[1024];
    int len = read_hex_bytes(path, t, sizeof t), n = 0;
    if (len < 44 || memcmp(t, "APIC", 4) != 0) { CHECK(!"MADT has the APIC signature"); return 0; }
    unsigned sum = 0;
    for (int i = 0; i < len; i++) sum += t[i];
    CHECK((sum & 0xFF) == 0);
    for (int off = 44; off + 2 <= len && t[off + 1] >= 2; off += t[off + 1]) {
        if (t[off] != 9 || t[off + 1] != 16) continue;  // only processor x2APIC entries
        uint32_t id, flags;
        memcpy(&id, t + off + 4, 4); memcpy(&flags, t + off + 8, 4);
        if (!(flags & 1) || id == 0xFFFFFFFFu) continue;  // disabled entry
        if (n < max) ids[n] = id;
        n++;
    }
    return n;
}

typedef struct { uint32_t apic, max, eax, highest; } CpuidRow;
static int cpuid_rows(const char *path, CpuidRow *r, int max) {
    FILE *f = fopen(path, "r");
    char line[256];
    int n = 0;
    if (!f) { printf("FAIL cannot open %s\n", path); fails++; return 0; }
    while (fgets(line, sizeof line, f))
        if (line[0] != '#' && n < max && sscanf(line, "%u %x %x %u", &r[n].apic, &r[n].max, &r[n].eax, &r[n].highest) == 4) n++;
    fclose(f);
    return n;
}

// logical cpus in MADT order take the CPUID rows of their APIC id; the same decision the kext makes
static int replay(const char *madt, const char *cpuid, int useType, uint64_t *p, uint64_t *e, uint32_t *ncpu) {
    uint32_t ids[64] = {0};
    CpuidRow rows[64];
    LcpSlot slot[LCP_MAX_CPUS];
    memset(slot, 0, sizeof slot);
    int n = madt_enabled_ids(madt, ids, 64), m = cpuid_rows(cpuid, rows, 64);
    CHECK(n == m && n > 0);
    for (int i = 0; i < n && i < m; i++) {
        CHECK(rows[i].apic == ids[i]);
        slot[i].highest = (uint8_t)rows[i].highest;
        slot[i].ctype = useType ? lcp_ctype(rows[i].max, rows[i].eax) : 0;
    }
    *ncpu = (uint32_t)n;
    return lcp_split_cores(slot, lcp_cpu_mask((uint32_t)n), p, e);
}

static void test_core_types(void) {
    uint64_t p, e;
    uint32_t n;
    // leaf 0x1A EAX[31:24]: 0x40 core, 0x20 atom, and nothing when the CPU has no such leaf
    CHECK(lcp_ctype(0x20, 0x40000001) == LCP_CTYPE_CORE);
    CHECK(lcp_ctype(0x20, 0x20000001) == LCP_CTYPE_ATOM);
    CHECK(lcp_ctype(0x16, 0x16000000) == 0);       // below leaf 0x1A the CPU repeats its highest leaf: not a type
    CHECK(lcp_ctype(0x20, 0) == 0);
    // the 8P+16E part: P at logical 0, 1, 10-13, 22, 23, the layout Windows and macOS both report on the 275HX
    int how = replay("tests/fixtures/madt-hybrid24.txt", "tests/fixtures/cpuid-hybrid24.txt", 1, &p, &e, &n);
    CHECK(n == 24 && how == LCP_SPLIT_TYPE);
    CHECK(p == 0xC03C03ULL && e == 0x3FC3FCULL);
    // the same part with the old rule gives the same answer: the new rule changes nothing here
    how = replay("tests/fixtures/madt-hybrid24.txt", "tests/fixtures/cpuid-hybrid24.txt", 0, &p, &e, &n);
    CHECK(how == LCP_SPLIT_HWP && p == 0xC03C03ULL && e == 0x3FC3FCULL);
    // a different order: the E cores come first in APIC id order, the P cores last
    how = replay("tests/fixtures/madt-reversed24.txt", "tests/fixtures/cpuid-reversed24.txt", 1, &p, &e, &n);
    CHECK(n == 24 && how == LCP_SPLIT_TYPE && p == 0xFF0000ULL && e == 0x00FFFFULL);
    // here the P cores stay under 80, so the old rule cannot find them: only the type split gets the masks right
    how = replay("tests/fixtures/madt-reversed24.txt", "tests/fixtures/cpuid-reversed24.txt", 0, &p, &e, &n);
    CHECK(how == LCP_SPLIT_HWP && p == 0 && e == 0xFFFFFFULL);
    // no hybrid cores: no types, so the old rule decides and every core is the same kind
    how = replay("tests/fixtures/madt-plain12.txt", "tests/fixtures/cpuid-plain12.txt", 1, &p, &e, &n);
    CHECK(n == 12 && how == LCP_SPLIT_HWP && p == 0xFFFULL && e == 0);
    // known bad: one cpu did not report a type, so the types are not used at all
    LcpSlot s[LCP_MAX_CPUS];
    memset(s, 0, sizeof s);
    for (int c = 0; c < 24; c++) { s[c].ctype = c < 8 ? LCP_CTYPE_CORE : LCP_CTYPE_ATOM; s[c].highest = c < 8 ? 86 : 65; }
    CHECK(lcp_split_cores(s, lcp_cpu_mask(24), &p, &e) == LCP_SPLIT_TYPE && p == 0xFF && e == 0xFFFF00);
    s[13].ctype = 0;
    CHECK(lcp_split_cores(s, lcp_cpu_mask(24), &p, &e) == LCP_SPLIT_HWP && p == 0xFF && e == 0xFFFF00);
    // known bad: a value that is neither core nor atom (a future type) also falls back
    s[13].ctype = 0x10;
    CHECK(lcp_split_cores(s, lcp_cpu_mask(24), &p, &e) == LCP_SPLIT_HWP);
    // known bad: all cores report the same type, that is not a hybrid part
    for (int c = 0; c < 24; c++) s[c].ctype = LCP_CTYPE_CORE;
    CHECK(lcp_split_cores(s, lcp_cpu_mask(24), &p, &e) == LCP_SPLIT_HWP && p == 0xFF && e == 0xFFFF00);
    // the type wins over the HWP value: P cores of a lower bin that stay under 80 are still P cores
    for (int c = 0; c < 24; c++) { s[c].ctype = c < 8 ? LCP_CTYPE_CORE : LCP_CTYPE_ATOM; s[c].highest = c < 8 ? 76 : 65; }
    CHECK(lcp_split_cores(s, lcp_cpu_mask(24), &p, &e) == LCP_SPLIT_TYPE && p == 0xFF && e == 0xFFFF00);
    for (int c = 0; c < 24; c++) s[c].ctype = 0;
    CHECK(lcp_split_cores(s, lcp_cpu_mask(24), &p, &e) == LCP_SPLIT_HWP && p == 0 && e == 0xFFFFFF);  // what the old rule did
    // only the cpus in the mask count
    for (int c = 0; c < 24; c++) { s[c].ctype = c < 8 ? LCP_CTYPE_CORE : LCP_CTYPE_ATOM; s[c].highest = c < 8 ? 86 : 65; }
    s[20].ctype = 0;
    CHECK(lcp_split_cores(s, lcp_cpu_mask(24) & ~(1ULL << 20), &p, &e) == LCP_SPLIT_TYPE && !(e >> 20 & 1));
}

static void test_curve_placeholder(void) {
    uint8_t ladder[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, real[10] = {1, 2, 3, 4, 5, 6, 7, 8, 8, 8}, zero[10] = {0};
    // extreme mode: the firmware answers 1..10 whatever the table holds, so the read says nothing
    CHECK(!lcp_curve_read_real(ladder, LCP_MODE_EXTREME));
    // the same bytes in custom mode are the table (the curve 1..10 is a valid curve)
    CHECK(lcp_curve_read_real(ladder, LCP_MODE_CUSTOM));
    CHECK(lcp_curve_read_real(ladder, 2) && lcp_curve_read_real(ladder, 3) && lcp_curve_read_real(ladder, -1));
    // another table in extreme mode is not the placeholder, and an empty table is the old empty-table case
    CHECK(lcp_curve_read_real(real, LCP_MODE_EXTREME));
    CHECK(lcp_curve_read_real(zero, LCP_MODE_EXTREME));
    CHECK(lcp_curve_read_real(real, LCP_MODE_CUSTOM));
}

int main(void) {
    test_all_answer();
    test_cpu_never_answers();
    test_cpu_late();
    test_more_cpus_than_mask();
    test_offline_and_failed_read();
    test_epp_changes_during_pass();
    test_sched_off();
    test_sched_setup();
    test_heat();
    test_curve();
    test_pl();
    test_core_types();
    test_curve_placeholder();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
