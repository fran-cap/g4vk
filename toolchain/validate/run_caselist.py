#!/usr/bin/env python3
"""Workload runner of the g4val validation (toolchain/validate.sh).

Runs workloads (fixed chunks of a dEQP-VK case list, or single commands
such as g4bench) under the modelling drm-shim libg4vk_val_drm_shim.so in up
to four modes per workload:

    A  caches on, G4VAL_MOVE=none        rules over every capture, record
    B  G4VK_DEBUG=<uncached>, move none  rules over every capture, record
    E  caches on, G4VAL_MOVE=evict:7     rules over every capture
    N  G4VK_DEBUG=nodirty, move none     rules over every capture, record

and per workload compares the records of A with B and with N
(g4vk-batchcheck diff, per draw: N packs every group of every draw, A only
those the dirty tracking marks).
A workload whose A/B or A/N records differ is run in mode A once more (A2): an
A/A2 difference means the workload itself is not deterministic (reported
as UNSTABLE, not as a cache bug).

Every execbuf is attributed to the test case that was running when it was
submitted: the shim prints "g4val-shim: capture <file>" on the process's
stdout (G4VAL_CAPTURE_LOG=1), between deqp-vk's own "Test case '...'.."
lines.  Captures are checked once per process, in submission order, with
`g4vk-batchcheck check --every`, so that each finding keeps its execbuf.
Waivers: site and draw:internal selectors are applied by the checker,
case: selectors here, against the attributed case.

A process that dies or prints nothing for --timeout seconds is restarted
after the case that was running, which is recorded as Crash (or Timeout);
crashes matching the shim crash baseline are known, others are new.

Test results themselves are not judged: the shim executes nothing.

usage: run_caselist.py --config CONFIG.json
The configuration (written by validate.sh) is documented in main().
Output in config["out"]: findings.jsonl, diff.jsonl, crashes.jsonl,
workloads.jsonl (one line per workload and mode), results.json (totals),
findings/ (captures of unwaived findings), diff/ (diff reports).
"""

import concurrent.futures
import fnmatch
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import threading
import time

CASE_RX = re.compile(r"^Test case '([^']+)'\.\.")
RESULT_RX = re.compile(
    r"^  (Pass|Fail|NotSupported|QualityWarning|CompatibilityWarning|"
    r"InternalError|ResourceError|Crash|Timeout|Waiver|DeviceLost)\b")
CAPTURE_RX = re.compile(r"^g4val-shim: capture (exec-(\d+)-(\d+)-(\d+)\.g4x)$")
CAPFILE_RX = re.compile(r"^exec-(\d+)-(\d+)-(\d+)\.g4x$")


def load_waivers(path):
    """case: waivers of the baseline: [(rule, glob, reason, line)]."""
    out = []
    if not path or not os.path.isfile(path):
        return out
    with open(path) as f:
        for n, line in enumerate(f, 1):
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            parts = s.split(None, 2)
            if len(parts) == 3 and parts[1].startswith("case:"):
                out.append((parts[0], parts[1][5:], parts[2], n))
    return out


def load_crash_baseline(path):
    """Lines "REGEX  reason": [(compiled, reason)]."""
    out = []
    if not path or not os.path.isfile(path):
        return out
    with open(path) as f:
        for line in f:
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            parts = s.split(None, 1)
            out.append((re.compile(parts[0]), parts[1] if len(parts) > 1 else ""))
    return out


CONTENTS_RX = re.compile(r"contents [0-9a-f]+")


def data_only(text):
    """True when every DIFF group of a diff report differs only in the
    contents of the same object at the same offset and layout ("object nN
    + 0x.. (size, layout, contents H)"): the command streams agree and only
    data the shim never wrote differs (a recycled buffer object holds what
    an earlier case left in it; on hardware the GPU writes it)."""
    groups = 0
    a = None
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("DIFF stream"):
            groups += 1
            a = None
        elif s.startswith("A (cached)"):
            a = s[len("A (cached)"):].strip()
            if not a.startswith("object ") or "contents " not in a:
                return False
        elif s.startswith("B (uncached)"):
            b = s[len("B (uncached)"):].strip()
            if a is None or CONTENTS_RX.sub("", a) != CONTENTS_RX.sub("", b):
                return False
            a = None
    return groups > 0


class Runner:
    def __init__(self, cfg):
        self.cfg = cfg
        self.out = cfg["out"]
        self.work = cfg["work"]
        self.check = cfg["batchcheck"]
        self.waivers_path = cfg.get("waivers")
        self.case_waivers = load_waivers(self.waivers_path)
        self.crash_known = load_crash_baseline(cfg.get("crashes"))
        self.timeout = cfg.get("timeout", 120)
        self.lock = threading.Lock()
        self.keep_captures = cfg.get("keep_findings", 40)
        self.kept = 0
        for d in ("findings", "diff"):
            os.makedirs(os.path.join(self.out, d), exist_ok=True)
        self.files = {
            name: open(os.path.join(self.out, name + ".jsonl"), "a")
            for name in ("findings", "diff", "crashes", "workloads")
        }

    def emit(self, name, obj):
        with self.lock:
            self.files[name].write(json.dumps(obj, sort_keys=True) + "\n")
            self.files[name].flush()

    # --- one process -------------------------------------------------------

    def run_process(self, argv, env, cwd, capdir, cases_left, workload):
        """Runs one process; returns (status per case, capture -> case,
        crashed case or None, kind, rc, seconds)."""
        os.makedirs(capdir, exist_ok=True)
        t0 = time.time()
        proc = subprocess.Popen(argv, cwd=cwd, env=env, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                start_new_session=True)
        last = [time.time()]
        state = {"current": None, "timeout": False}
        statuses = {}
        capmap = {}
        logf = open(os.path.join(capdir, "output.txt"), "wb")

        def watchdog():
            while proc.poll() is None:
                if time.time() - last[0] > self.timeout:
                    state["timeout"] = True
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except OSError:
                        pass
                    return
                time.sleep(1)

        wd = threading.Thread(target=watchdog, daemon=True)
        wd.start()
        assert proc.stdout is not None
        for raw in proc.stdout:
            last[0] = time.time()
            logf.write(raw)
            line = raw.decode("utf-8", "replace").rstrip("\n")
            m = CASE_RX.match(line)
            if m:
                state["current"] = m.group(1)
                continue
            m = CAPTURE_RX.match(line)
            if m:
                capmap[m.group(1)] = state["current"] or workload or "<init>"
                continue
            m = RESULT_RX.match(line)
            if m and state["current"]:
                statuses[state["current"]] = m.group(1)
                state["current"] = None
        rc = proc.wait()
        logf.close()
        crashed = None
        kind = None
        if state["timeout"]:
            kind = "Timeout"
        elif rc != 0 and (rc < 0 or rc >= 128 or state["current"] or cases_left is None):
            kind = "Crash"
        if kind and cases_left is not None:
            crashed = state["current"]
            if crashed is None:
                # Died between cases: the first case without a result.
                crashed = next((c for c in cases_left if c not in statuses), None)
            if crashed is not None:
                statuses[crashed] = kind
        elif kind:
            crashed = workload
        return statuses, capmap, crashed, kind, rc, time.time() - t0

    # --- checking ----------------------------------------------------------

    def check_captures(self, capdir, capmap, workload, mode):
        """Rules over the captures of one process; emits findings; returns
        (unwaived, waived, execbufs, draws)."""
        files = []
        for name in os.listdir(capdir):
            m = CAPFILE_RX.match(name)
            if m:
                files.append(((int(m.group(2)), int(m.group(3))), name))
        files.sort()
        if not files:
            return 0, 0, 0, 0
        jsonl = os.path.join(capdir, "findings.jsonl")
        args = [self.check, "check", "--every", "--brief", "--summary",
                "--jsonl", jsonl]
        if self.waivers_path:
            args += ["--waivers", self.waivers_path]
        res = subprocess.run(args + [os.path.join(capdir, n) for _, n in files],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        summary = res.stdout.decode("utf-8", "replace")
        m = re.search(r"g4val: (\d+) execbufs, (\d+) packets, (\d+) draws", summary)
        execbufs = int(m.group(1)) if m else len(files)
        draws = int(m.group(3)) if m else 0
        if res.returncode not in (0, 1):
            self.emit("findings", {"workload": workload, "mode": mode,
                                   "rule": "CHECKER", "sev": "ERROR",
                                   "message": summary[-2000:], "waived": False})
            return 1, 0, execbufs, draws
        name_of = {}
        for (stream, seq), n in files:
            name_of[(stream, seq)] = n
        unwaived = waived = 0
        if os.path.isfile(jsonl):
            with open(jsonl) as f:
                for line in f:
                    fd = json.loads(line)
                    cap = name_of.get((fd.get("stream"), fd.get("seq")))
                    case = capmap.get(cap, workload) if cap else workload
                    fd["case"] = case
                    fd["workload"] = workload
                    fd["mode"] = mode
                    fd["capture"] = cap
                    if not fd.get("waived"):
                        for rule, glob, reason, n in self.case_waivers:
                            if rule == fd["rule"] and case and fnmatch.fnmatchcase(case, glob):
                                fd["waived"] = True
                                fd["waiver"] = reason
                                fd["waiver_line"] = n
                                break
                    gate = not fd["waived"] and fd["sev"] != "WARN"
                    if gate:
                        unwaived += 1
                        with self.lock:
                            keep = self.kept < self.keep_captures
                            self.kept += keep
                        if keep and cap:
                            dst = os.path.join(self.out, "findings",
                                               "%s-%s-%s" % (fd["rule"], mode, cap))
                            shutil.copy(os.path.join(capdir, cap), dst)
                            fd["kept"] = os.path.basename(dst)
                    elif fd["waived"]:
                        waived += 1
                    self.emit("findings", fd)
        return unwaived, waived, execbufs, draws

    def record(self, capdir, debug, rec):
        files = sorted(n for n in os.listdir(capdir) if CAPFILE_RX.match(n))
        if not files:
            return False
        res = subprocess.run([self.check, "record", "--debug", debug, rec] +
                             [os.path.join(capdir, n) for n in files],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return res.returncode == 0 and os.path.isfile(rec)

    # --- one workload in one mode -------------------------------------------

    def run_mode(self, wl, mode):
        mcfg = self.cfg["modes"][mode]
        base = os.path.join(self.work, wl["name"], mode)
        shutil.rmtree(base, ignore_errors=True)
        os.makedirs(base)
        env = dict(os.environ)
        env.update(self.cfg["env"])
        env.update(wl.get("env", {}))
        env.update(mcfg.get("env", {}))
        env["G4VAL_CAPTURE_LOG"] = "1"
        cases = list(wl.get("cases", []))
        part = 0
        crashes = []
        statuses = {}
        totals = {"unwaived": 0, "waived": 0, "execbufs": 0, "draws": 0}
        recs = []
        t0 = time.time()
        while True:
            capdir = os.path.join(base, "p%d" % part)
            env["G4VAL_CAPTURE"] = capdir
            if cases:
                listfile = os.path.join(base, "cases-%d.txt" % part)
                with open(listfile, "w") as f:
                    f.write("\n".join(cases) + "\n")
                argv = wl["argv"] + ["--deqp-caselist-file=" + listfile]
            else:
                argv = wl["argv"]
            st, capmap, crashed, kind, rc, secs = self.run_process(
                argv, env, wl.get("cwd"), capdir, cases if cases else None,
                wl["name"] if not wl.get("cases") else None)
            statuses.update(st)
            u, w, e, d = self.check_captures(capdir, capmap, wl["name"], mode)
            totals["unwaived"] += u
            totals["waived"] += w
            totals["execbufs"] += e
            totals["draws"] += d
            if mcfg.get("record"):
                rec = os.path.join(base, "p%d.g4rec" % part)
                recs.append(rec if self.record(capdir, mcfg.get("debug", ""), rec) else None)
            for n in os.listdir(capdir):
                if CAPFILE_RX.match(n):
                    os.unlink(os.path.join(capdir, n))
            if kind:
                known = None
                for rx, why in self.crash_known:
                    if crashed and rx.search(crashed):
                        known = why
                        break
                crashes.append({"workload": wl["name"], "mode": mode,
                                "case": crashed, "kind": kind, "rc": rc,
                                "known": known,
                                "output": os.path.join(capdir, "output.txt")})
            if not (kind and cases and crashed in cases):
                break
            cases = cases[cases.index(crashed) + 1:]
            if not cases:
                break
            part += 1
        for c in crashes:
            self.emit("crashes", c)
        result = {"workload": wl["name"], "mode": mode, "seconds": round(time.time() - t0, 1),
                  "processes": part + 1, "cases": len(wl.get("cases", [])),
                  "statuses": {}, **totals}
        for s in statuses.values():
            result["statuses"][s] = result["statuses"].get(s, 0) + 1
        if wl.get("min_draws") and totals["draws"] < wl["min_draws"] and not crashes:
            # A workload that is meant to draw and captured no draw tests
            # nothing (a capture limit, a wrong argument).
            result["error"] = "%d draws captured, at least %d expected" % (
                totals["draws"], wl["min_draws"])
        self.emit("workloads", result)
        return result, recs, crashes

    def diff(self, wl, recs_a, recs_b, tag):
        out = os.path.join(self.out, "diff", "%s-%s.txt" % (wl["name"], tag))
        if len(recs_a) != len(recs_b):
            return "STRUCTURE", "process count A %d B %d" % (len(recs_a), len(recs_b))
        verdict, notes = "EQUAL", []
        with open(out, "w") as f:
            for i, (a, b) in enumerate(zip(recs_a, recs_b)):
                if a is None and b is None:
                    continue
                if a is None or b is None:
                    verdict = "STRUCTURE"
                    notes.append("process %d: record missing in one run" % i)
                    continue
                res = subprocess.run([self.check, "diff", a, b], stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
                text = res.stdout.decode("utf-8", "replace")
                f.write("== process %d\n%s\n" % (i, text))
                if res.returncode == 1:
                    data = data_only(text)
                    if not data or verdict in ("EQUAL", "DATA"):
                        verdict = "DATA" if data and verdict != "DIFF" else "DIFF"
                    notes.append(text.strip().splitlines()[-1] if text.strip() else "")
                elif res.returncode != 0:
                    verdict = "ERROR"
                    notes.append(text.strip()[-300:])
        if verdict == "EQUAL":
            os.unlink(out)
        return verdict, "; ".join(n for n in notes if n)

    def run_workload(self, wl):
        res = {}
        recs = {}
        for mode in wl.get("modes", self.cfg["default_modes"]):
            r, rr, _ = self.run_mode(wl, mode)
            res[mode] = r
            recs[mode] = rr
        verdicts = []
        control = None
        # A-B: the caches off; A-N: the dirty tracking off.
        for other in ("B", "N"):
            if "A" not in recs or other not in recs:
                continue
            pair = "A-" + other
            verdict, note = self.diff(wl, recs["A"], recs[other], pair)
            entry = {"workload": wl["name"], "pair": pair, "verdict": verdict, "note": note}
            if verdict in ("DIFF", "STRUCTURE"):
                # Nondeterminism control: A once more (once per workload).
                if control is None:
                    _, ra2, _ = self.run_mode(dict(wl, name=wl["name"] + "~A2"), "A")
                    control = self.diff(wl, recs["A"], ra2, "A-A2")
                entry["control"], entry["control_note"] = control
                if control[0] != "EQUAL":
                    entry["verdict"] = verdict = "UNSTABLE"
            self.emit("diff", entry)
            verdicts.append("%s %s" % (pair, verdict))
        verdict = ", ".join(verdicts) or None
        if not self.cfg.get("keep_work"):
            shutil.rmtree(os.path.join(self.work, wl["name"]), ignore_errors=True)
            shutil.rmtree(os.path.join(self.work, wl["name"] + "~A2"), ignore_errors=True)
        return wl["name"], verdict


def main():
    """CONFIG.json keys:
        out, work            result and scratch directories
        batchcheck           path of g4vk-batchcheck
        waivers, crashes     baselines (driver/ci/g4val-waivers.txt,
                             driver/ci/g4val-shim-crashes.txt)
        env                  environment of every process (shim, ICD, ...)
        modes                {name: {env: {...}, record: bool, debug: str}}
        default_modes        e.g. ["A", "B", "E"]
        jobs, timeout        parallel workloads, seconds without output
        workloads            [{name, argv, cwd?, env?, cases?: [...],
                               modes?: [...], min_draws?}]
    """
    if len(sys.argv) != 3 or sys.argv[1] != "--config":
        print(__doc__, file=sys.stderr)
        return 2
    with open(sys.argv[2]) as f:
        cfg = json.load(f)
    runner = Runner(cfg)
    t0 = time.time()
    verdicts = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=cfg.get("jobs", 1)) as ex:
        futs = [ex.submit(runner.run_workload, wl) for wl in cfg["workloads"]]
        for fu in concurrent.futures.as_completed(futs):
            name, v = fu.result()
            verdicts[name] = v
            print("  %-60s %s" % (name, v or "-"), flush=True)
    with open(os.path.join(cfg["out"], "results.json"), "w") as f:
        json.dump({"seconds": round(time.time() - t0, 1), "verdicts": verdicts}, f,
                  indent=1, sort_keys=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
