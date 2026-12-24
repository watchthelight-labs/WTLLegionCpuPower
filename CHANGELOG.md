# Changelog

## Unreleased

- The per-CPU work (HWP requests, and the capabilities for the scheduler setup) no longer uses `mp_rendezvous_no_intrs`
  or any thread binding. It is queued on every core with `mp_cpus_call` in NOSYNC mode and never waited for: results go
  into one slot per core, a done mask says who has answered, and a new pass starts only when all have. A core that is
  late or silent shows in `debug.legioncpu.status` (`waiting for N of M cpus since S s`) and is not waited for.
  The kernel symbol `_mp_cpus_call` is looked up at load; without it `hwp` and `sched` stay off. Not run on hardware.
- `-legioncpunosched` skips the scheduler setup completely (it used to read every core with the all-core stop anyway,
  also with `-legioncpunohwp`), and the setup gives up after five tries with `gave up: no HWP range from all recommended
  cpus (or the recommended mask is empty)` in the status instead of repeating every second.
- LegionCpuProbe no longer stops all cores every 2 s (`mp_rendezvous_no_intrs`). It reads the per-core MSRs on the one
  core its timer runs on, keeps the last values of every core it has seen and publishes `CpuNN_Tick` for each. The
  table fills over time. `tools/cpuload.py` finds the cores from the property names and averages only cores read in the
  last 10 s. Not run on hardware.
- Heat guard: it steps the power limit down when 30 of the last 60 seconds were at 100 C or more, not 60 in a row. The
  cooler of the Legion 5 15IAX10 swings between 93 and 104 C, so the old counter was reset before it reached 60 and the
  guard never stepped. `debug.legioncpu.status` shows `hot N of 60 s`.
- Custom fan curve: each of the ten points must be a fan level from 1 to 10. The sysctl used to take 0 to 255 and wrote
  it to the EC. `debug.legioncpu.fancurve` now answers EINVAL outside that range, the boot-time script ignores such a
  curve, and LegionFan limits its sliders to 1 to 10 and no longer traps on `nan` or `inf` in its settings file. "Load current" shows a point that the EC reports as 0 as 1 (the kext refuses 0).
  LegionFan was not built or run for this change.
- The memory controller power limit is not written when reading MSR 0x610 fails (it would have been written as 0 W).
- Scheduler setup: P-cores and E-cores are told apart by CPUID leaf 0x1A (core type), read on each core in the same
  per-core pass. If any core reports no type, or only one type is seen, the old rule (HWP highest 80 or more is a
  P-core) decides, so a part whose P-cores report a lower value is no longer taken for E-cores. The log line `sched:
  favoured ...` names the source. A host test replays a made-up MADT and CPUID set shaped like the 8 P + 16 E layout.
  Not run on hardware.
- Fan curve: in extreme mode the firmware answers a table read with the fixed levels 1 to 10, whatever the EC holds. The
  kext now ignores such a read (power mode 0xE0 and exactly 1,2,..,10). It used to keep it as the boot curve and write
  it back when fan control was turned off again. Not run on hardware.
- Host tests for the pass bookkeeping: `bash tests/run.sh`.

## 0.4.2 (2026-11-26)

- The HWP check on all cores (`mp_rendezvous_no_intrs`, every core stopped with interrupts off) no longer runs every
  second. It runs ten times after start, when XCPM takes the requests back, when `debug.legioncpu.epp` changes, and
  every `debug.legioncpu.hwpcheck` seconds (new, default 60, 0 = never). Reason: panics with a core that did not
  answer that call, on two machines ([issue 1](https://github.com/watchthelight-labs/WTLLegionCpuPower/issues/1)).
  It lowers the rate; it is not shown to end the panics.
- `debug.legioncpu.status` shows `passes N, check N s`.
- Booted on the Legion 5 15IAX10 with macOS 26.7.3 beta (25G416): P-core and E-core ranges, scheduler masks and power
  limit as with 0.4.1.

## 0.4.1 (2026-10-27)

- `debug.legioncpu.sched` (0.4.0, on by default in the kext): the scheduler prefers the favoured P-cores and avoids the
  E-cores by writing the per-processor-set preferred and migration masks. Offsets are checked against the kernel first;
  `-legioncpunosched` turns it off. Measured +10-13 % on one thread.
- 0.4.1: core types are taken from the per-cpu HWP pass and the setup is retried every tick until every recommended cpu
  has reported (0.4.0 found empty masks at the first tick and stayed off).
- Experimental: a desktop freeze followed a session with sched on and the cause is not fully ruled out.
- LegionFan 0.3: CPU profile (EPP 0 / 32 / 128), P-core and heat guard toggles, glass panel (macOS 26).

## 0.3.3 (2026-10-19)

- Fan control for the Legion 5 15IAX10: `debug.legioncpu.fan` (auto, full, custom curve, low) and
  `debug.legioncpu.fancurve`, through Lenovo's WMI methods, switching to Custom power mode where the EC needs it.
  No power-mode change in the first two minutes after boot (it disturbed the NVIDIA display bring-up).
- LegionFan menu bar app and boot-time LaunchDaemon (`legionfan/`).
- Heat guard steps down instead of dropping to the firmware's 30 W: measured package power minus 10 W after each minute
  at 100 C or more, floor 45 W, back up 5 W per 30 s below 90 C. `debug.legioncpu.guard=0` turns it off.
- Package power in watts in `debug.legioncpu.status`.

## 0.2.0 (2026-10-19)

- Both fixes on at boot. Boot-args `-legioncpunohwp` and `-legioncpunopl` turn one off.
- Heat guard steps back up: after 30 s at 100 C or more the firmware's power limit returns until the package has been
  below 85 C for a minute, then the raised limit applies again.

## 0.1.0 (2026-10-19)

- First version: per-core HWP requests (`debug.legioncpu.hwp`) and the MCHBAR power limit copied from MSR 0x610
  (`debug.legioncpu.pl`), both switched at runtime and off at boot.
- LegionCpuProbe 1.1 (read-only MSR and MCHBAR probe) and `tools/cpuload.py` for measuring.
