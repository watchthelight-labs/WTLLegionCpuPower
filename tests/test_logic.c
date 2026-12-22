// <wtl> project: legioncpupower | file: tests/test_logic.c | author: watchthelight </wtl>
// Host test of src/lcp_logic.h: the per-CPU pass driver against a fake machine, the heat window, the fan curve limits
// and the power limit value. Build and run with tests/run.sh.

#include <stdio.h>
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
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
