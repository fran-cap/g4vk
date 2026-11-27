#!/usr/bin/env python3
"""Configuration of run_caselist.py from a case list (validate.sh).

Case list format (driver/ci/validate/<tier>.txt), one workload group per
line, '#' starts a comment:

    deqp    NAME  REGEX [EVERY]
        the dEQP-VK cases of the vk-main mustpass list that match REGEX
        (Python re, anchored at both ends), every EVERY-th of them
        (default 1), in chunks of --chunk cases: workloads NAME-0, NAME-1..
    g4bench NAME  [VAR=VALUE ...] ARGS...
        one g4bench run with ARGS (environment VAR=VALUE; G4B_WARMUP=0
        unless given)
    perfvfy NAME  [VAR=VALUE ...] ARGS...
    depthlayer NAME [VAR=VALUE ...] ARGS...
        one driver/tools/perfvfy or driver/tools/depthlayer run with ARGS
        (VFY_IGNORE_IMAGE=1: the shim renders nothing, so their image
        checks only report)

Writes the JSON configuration on stdout; exit 1 on a malformed line or a
deqp line that matches no case.
"""

import argparse
import json
import re
import sys

DEBUG_B = "nostatecache,noprogcache,forcereloc,nobindcache"
# Mode N: the dirty tracking off (every group of every draw packed and
# compared, as before it); its stream must equal mode A's per draw.
DEBUG_N = "nodirty"


def main():
    ap = argparse.ArgumentParser()
    for a in ("cases", "mustpass", "only", "modes", "out", "work", "check",
              "waivers", "crashes", "shim", "icd", "lib", "deqp", "deqp-dir",
              "g4bench", "perfvfy", "depthlayer", "debug-a"):
        ap.add_argument("--" + a, default="")
    ap.add_argument("--chunk", type=int, default=150)
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--keep", type=int, default=0)
    a = ap.parse_args()

    with open(a.mustpass) as f:
        mustpass = [l.strip() for l in f if l.strip()]
    only = re.compile(a.only) if a.only else None
    workloads = []
    bad = False
    deqp_argv = [a.deqp, "--deqp-log-filename=/dev/null", "--deqp-log-images=disable",
                 "--deqp-log-shader-sources=disable", "--deqp-surface-type=pbuffer",
                 "--deqp-terminate-on-fail=disable", "--deqp-archive-dir=" + a.deqp_dir]
    with open(a.cases) as f:
        for n, line in enumerate(f, 1):
            s = line.split("#", 1)[0].split()
            if not s:
                continue
            if s[0] == "deqp" and len(s) in (3, 4):
                rx = re.compile(s[2])
                every = int(s[3]) if len(s) == 4 else 1
                cases = [c for c in mustpass if rx.fullmatch(c)][::every]
                print("%-12s %7d cases (every %d of %s)" % (s[1], len(cases), every, s[2]),
                      file=sys.stderr)
                if not cases:
                    print("%s:%d: %s matches no case" % (a.cases, n, s[2]), file=sys.stderr)
                    bad = True
                    continue
                for i in range(0, len(cases), a.chunk):
                    name = "%s-%d" % (s[1], i // a.chunk)
                    if only and not only.search(name):
                        continue
                    workloads.append({"name": name, "argv": deqp_argv, "cwd": a.deqp_dir,
                                      "cases": cases[i:i + a.chunk]})
            elif s[0] in ("g4bench", "perfvfy", "depthlayer") and len(s) >= 3:
                name = s[0] + "-" + s[1]
                if only and not only.search(name):
                    continue
                prog = getattr(a, s[0])
                if not prog:
                    print("%s:%d: no %s binary" % (a.cases, n, s[0]), file=sys.stderr)
                    bad = True
                    continue
                env = {"G4B_WARMUP": "0"} if s[0] == "g4bench" else {"VFY_IGNORE_IMAGE": "1"}
                rest = s[2:]
                while rest and re.fullmatch(r"[A-Z0-9_]+=\S*", rest[0]):
                    k, v = rest.pop(0).split("=", 1)
                    env[k] = v
                workloads.append({"name": name, "argv": [prog] + rest,
                                  "env": env, "min_draws": 1})
            else:
                print("%s:%d: malformed line" % (a.cases, n), file=sys.stderr)
                bad = True
    if bad:
        return 1
    names = [w["name"] for w in workloads]
    if len(set(names)) != len(names):
        print("%s: duplicate workload names" % a.cases, file=sys.stderr)
        return 1
    # Big dEQP chunks first, so that the parallel jobs end together.
    workloads.sort(key=lambda w: -len(w.get("cases", [])))
    cfg = {
        "out": a.out, "work": a.work, "batchcheck": a.check,
        "waivers": a.waivers, "crashes": a.crashes,
        "jobs": a.jobs, "timeout": a.timeout, "keep_work": bool(a.keep),
        "env": {"LD_PRELOAD": a.shim, "INTEL_STUB_GPU_PLATFORM": "g4x",
                "DRM_SHIM_SYNCOBJ": "1",
                "VK_DRIVER_FILES": a.icd, "VK_ICD_FILENAMES": a.icd,
                "LD_LIBRARY_PATH": a.lib, "MESA_DEBUG": "silent",
                "G4VAL_CAPTURE_MAXBO": "4096"},
        "modes": {
            # --debug-a: G4VK_DEBUG of mode A (checkdirty runs).
            "A": {"env": {"G4VAL_MOVE": "none", "G4VK_DEBUG": a.debug_a}, "record": True,
                  "debug": a.debug_a},
            "B": {"env": {"G4VAL_MOVE": "none", "G4VK_DEBUG": DEBUG_B}, "record": True,
                  "debug": DEBUG_B},
            "E": {"env": {"G4VAL_MOVE": "evict:7", "G4VK_DEBUG": a.debug_a}, "record": False},
            "N": {"env": {"G4VAL_MOVE": "none", "G4VK_DEBUG": DEBUG_N}, "record": True,
                  "debug": DEBUG_N},
        },
        "default_modes": [m for m in a.modes.split(",") if m],
        "workloads": workloads,
    }
    json.dump(cfg, sys.stdout, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
