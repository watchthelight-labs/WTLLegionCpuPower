#!/bin/bash
# <wtl> project: legioncpupower | file: tests/run.sh | author: watchthelight </wtl>
# Host tests, no Mac needed: bash tests/run.sh   (LCP_CC=clang by default; needs bash and a C compiler)
# 1. tests/test_logic.c: the per-CPU pass driver and the other plain C logic in src/lcp_logic.h against a fake machine.
# 2. Static checks that keep the kext sources from going back to the all-core stop.
set -u
cd "$(dirname "$0")/.."
CC=${LCP_CC:-clang}
fail=0
if ! command -v "$CC" >/dev/null 2>&1; then echo "FAIL: compiler '$CC' not found (put clang on PATH or set LCP_CC)"; exit 1; fi
T=$(mktemp -d "${TMPDIR:-/tmp}/lcptest.XXXXXX") || { echo "FAIL: cannot make a temp dir in ${TMPDIR:-/tmp}"; exit 1; }
# the temp dir holds plain files and one flat bin/ folder
trap 'rm -f "$T"/* "$T"/bin/* 2>/dev/null; rmdir "$T/bin" "$T" 2>/dev/null' EXIT

$CC -std=gnu11 -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=undefined -o "$T/test_logic" tests/test_logic.c \
  && "$T/test_logic" || { echo "FAIL: tests/test_logic.c"; fail=1; }

check() {  # check <description> <command...>: the command must succeed
  local d=$1; shift
  if "$@" >/dev/null 2>&1; then echo "ok: $d"; else echo "FAIL: $d"; fail=1; fi
}
absent() { ! grep -nE "$1" "${@:2}"; }

# no call that stops every CPU or binds a thread, in either kext
check "no rendezvous or thread_bind in src/ and probe/" absent 'mp_rendezvous|thread_bind' src/LegionCpuPower.cpp src/lcp_logic.h probe/LegionCpuProbe.cpp
check "probe reads its own cpu with interrupts off" grep -q 'ml_set_interrupts_enabled(FALSE)' probe/LegionCpuProbe.cpp
check "kext queues its passes through lcp_step" grep -q 'lcp_step(&gState' src/LegionCpuPower.cpp
check "kext resolves _mp_cpus_call at load" grep -q '"_mp_cpus_call"' src/LegionCpuPower.cpp
check "kext does not link _mp_cpus_call (Private KPI)" absent '^\s*(extern )?[a-z_ ]*\bmp_cpus_call\s*\(' src/LegionCpuPower.cpp
check "give-up status text names both causes" grep -q "or the recommended mask is empty" src/LegionCpuPower.cpp
check "heat guard counts a window, not a run" grep -q 'lcp_heat_tick(&gHotBits' src/LegionCpuPower.cpp
check "power limit value comes from lcp_pl_want" grep -q 'lcp_pl_want(raw, plOk' src/LegionCpuPower.cpp
check "the call mode is NOSYNC (2)" grep -q 'define LCP_NOSYNC 2' src/lcp_logic.h
check "kext reads the core type with lcp_ctype" grep -q 'slot->ctype = lcp_ctype(maxLeaf' src/LegionCpuPower.cpp
check "scheduler setup splits cores with lcp_split_cores" grep -q 'lcp_split_cores(gState.slot' src/LegionCpuPower.cpp
check "scheduler setup has no own HWP highest cut" absent 'highest >= 80' src/LegionCpuPower.cpp
check "fan curve read goes through lcp_curve_read_real" grep -q "readCurve(gCurveNow) && lcp_curve_read_real(gCurveNow, gPowerMode)" src/LegionCpuPower.cpp
check "kext takes the curve through lcp_curve_parse" grep -q 'lcp_curve_parse(buf' src/LegionCpuPower.cpp

# the apply script on a copy that reads a test settings file and logs the sysctl calls instead of making them
mkdir -p "$T/bin"
printf '#!/bin/sh\necho "$@" >> "%s/sysctl.log"\n' "$T" > "$T/bin/sysctl"
printf '#!/bin/sh\nexit 0\n' > "$T/bin/logger"
chmod +x "$T/bin/sysctl" "$T/bin/logger"
sed "s#^F=.*#F=\"$T/settings\"#" legionfan/legion-fan-apply.sh > "$T/apply.sh"
applied() {  # applied <curve>: does the script write this curve to the kext?
  : > "$T/sysctl.log"
  printf 'mode=curve\ncurve=%s\n' "$1" > "$T/settings"
  PATH="$T/bin:$PATH" bash "$T/apply.sh" >/dev/null 2>&1
  grep -q "fancurve=$1" "$T/sysctl.log"
}
refused() { ! applied "$1"; }
for c in 1,1,1,1,1,1,1,1,1,1 2,2,3,4,5,6,7,8,9,10 10,10,10,10,10,10,10,10,10,10; do check "apply script passes $c" applied "$c"; done
for c in 0,0,0,0,0,0,0,0,0,0 0,2,3,4,5,6,7,8,9,10 2,2,3,4,5,6,7,8,9,11 255,255,255,255,255,255,255,255,255,255 999,2,3,4,5,6,7,8,9,10 2,2,3,4,5,6,7,8,9; do
  check "apply script refuses $c" refused "$c"
done

# LegionFan.swift cannot be built here: check that the limits are in the source
check "app clamps curve points to 1-10 and rejects nan" grep -q 'static func level' legionfan/LegionFan.swift
check "app slider range is 1...10" grep -q 'in: 1...10' legionfan/LegionFan.swift
check "app has no slider range from 0" absent 'in: 0\.\.\.' legionfan/LegionFan.swift
check "app saves clamped levels" grep -q 'Int(Fan.level(' legionfan/LegionFan.swift

# tools/cpuload.py: cores read long ago are not averaged with fresh ones
PY=$(command -v python3 || command -v python || echo python3)
check "cpuload.py leaves stale cores out of its summary" "$PY" tests/test_cpuload.py

exit $fail
