#!/usr/bin/env python3
# <wtl> project: legioncpupower | file: tests/test_cpuload.py | author: watchthelight </wtl>
"""Host test for tools/cpuload.py: cores whose last read is old must not be averaged with fresh ones."""
import importlib.util, os, sys

sys.dont_write_bytecode = True  # no tools/__pycache__ in the tree

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("cpuload", os.path.join(HERE, "../tools/cpuload.py"))
cl = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cl)


def probe(ticks, cores):
    """cores: {cpu: (last tick, ratio)}; P-cores have highest 100, ratio in bits 8..15 of MSR 0x198"""
    p = {"Ticks": ticks, "Pkg_Msr1A2": 100 << 16}
    for c, (t, ratio) in cores.items():
        p[f"Cpu{c:02d}_Msr771"] = 100
        p[f"Cpu{c:02d}_Msr198"] = ratio << 8
        p[f"Cpu{c:02d}_Tick"] = t
    return p


fail = 0
def check(name, cond):
    global fail
    print(("ok: " if cond else "FAIL: ") + name)
    fail |= 0 if cond else 1

# a core read 100 ticks ago at ratio 10 must not drag down the average of two fresh cores at ratio 50
cores, tj = cl.fields(probe(200, {0: (200, 50), 1: (199, 50), 2: (100, 10)}))
s = cl.summarize(cores)["P"]
check("stale core is left out of the average", s["ratio_avg"] == 50 and s["n"] == 2)
check("stale core is counted", s["stale"] == 1)
check("per-core list keeps every core with its age", [c["age"] for c in cores] == [0, 1, 100])
# good case: all cores fresh, nothing is dropped
cores, tj = cl.fields(probe(200, {0: (200, 50), 1: (198, 40), 2: (196, 30)}))
s = cl.summarize(cores)["P"]
check("fresh cores are all used", s["n"] == 3 and s["ratio_avg"] == 40 and s["stale"] == 0)
# an old probe without CpuNN_Tick: no age is known, so nothing is dropped
p = probe(200, {0: (0, 50), 1: (0, 30)})
del p["Cpu00_Tick"], p["Cpu01_Tick"]
cores, tj = cl.fields(p)
s = cl.summarize(cores)["P"]
check("no CpuNN_Tick means no filtering", s["n"] == 2 and s["stale"] == 0)
sys.exit(fail)
