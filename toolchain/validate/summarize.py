#!/usr/bin/env python3
"""summary.txt, VERDICT and the exit status of a validate.sh run.

usage: summarize.py OUTDIR HEADER

Exit status: the sum of 1 (findings above WARN outside the waivers),
2 (differential DIFF/STRUCTURE), 4 (crash or timeout outside the crash
baseline), or 8 alone (setup error: a workload without the draws it is
meant to capture, a checker or diff error, or no workload at all).
"""

import collections
import json
import os
import re
import sys


def load(out, name):
    path = os.path.join(out, name + ".jsonl")
    if not os.path.isfile(path):
        return []
    with open(path) as f:
        return [json.loads(l) for l in f if l.strip()]


def main():
    out, header = sys.argv[1], sys.argv[2]
    findings = load(out, "findings")
    diffs = load(out, "diff")
    crashes = load(out, "crashes")
    wls = load(out, "workloads")
    res = {}
    rp = os.path.join(out, "results.json")
    if os.path.isfile(rp):
        with open(rp) as f:
            res = json.load(f)

    lines = ["g4val validation: " + header]
    setup = []
    modes = collections.defaultdict(lambda: collections.Counter())
    cases = 0
    for w in wls:
        m = modes[w["mode"]]
        for k in ("execbufs", "draws", "unwaived", "waived"):
            m[k] += w.get(k, 0)
        m["workloads"] += 1
        m["seconds"] += w.get("seconds", 0)
        if w["mode"] == "A":
            cases += w.get("cases", 0)
        if w.get("error"):
            setup.append("%s mode %s: %s" % (w["workload"], w["mode"], w["error"]))
    if not wls:
        setup.append("no workload ran")
    lines.append("runtime %s s; %d workloads, %d dEQP cases" % (
        res.get("seconds", "?"), len({w["workload"] for w in wls if "~" not in w["workload"]}), cases))
    for mode in sorted(modes):
        m = modes[mode]
        lines.append("  mode %s: %d workloads, %d execbufs, %d draws, %.0f s process+check time"
                     % (mode, m["workloads"], m["execbufs"], m["draws"], m["seconds"]))

    # 1. rules
    gate = [f for f in findings if not f.get("waived") and f.get("sev") != "WARN"]
    waived = [f for f in findings if f.get("waived")]
    warns = [f for f in findings if not f.get("waived") and f.get("sev") == "WARN"]
    for f in findings:
        if f.get("rule") == "CHECKER":
            setup.append("checker error in %s mode %s" % (f["workload"], f["mode"]))
    gate = [f for f in gate if f.get("rule") != "CHECKER"]
    lines.append("")
    lines.append("1. rules: %d findings above WARN outside the waivers, %d waived, %d WARN"
                 % (len(gate), len(waived), len(warns)))
    # Grouped by rule and site; without a site (unannotated captures) by
    # the message with its numbers masked.
    by = collections.OrderedDict()
    for f in gate:
        key = (f["rule"], f.get("site") or re.sub(r"0x[0-9a-fA-F]+|\d+", "#", f.get("message", "")))
        by.setdefault(key, []).append(f)
    for (rule, _), fs in sorted(by.items(), key=lambda kv: -len(kv[1])):
        f0 = fs[0]
        cs = sorted({f.get("case") or f["workload"] for f in fs})
        lines.append("   %s %s x%d at %s modes %s" % (
            rule, f0.get("sev"), len(fs), f0.get("site") or "(no site: unannotated)",
            ",".join(sorted({f["mode"] for f in fs}))))
        lines.append("      %s" % f0.get("message", "")[:300])
        lines.append("      cases (%d): %s%s" % (len(cs), ", ".join(cs[:4]), " ..." if len(cs) > 4 else ""))
        if f0.get("kept"):
            lines.append("      capture: findings/%s" % f0["kept"])
    wv = collections.Counter((f["rule"], f.get("waiver", "")) for f in waived)
    for (rule, why), n in sorted(wv.items()):
        lines.append("   waived %s x%d: %s" % (rule, n, why))
    wn = collections.Counter(f["rule"] for f in warns)
    for rule, n in sorted(wn.items()):
        lines.append("   WARN %s x%d (informational)" % (rule, n))

    # 2. differential: A-B (caches off), A-N (dirty tracking off)
    bad_diff = [d for d in diffs if d["verdict"] in ("DIFF", "STRUCTURE")]
    for d in diffs:
        if d["verdict"] == "ERROR":
            setup.append("diff error in %s %s: %s" % (
                d["workload"], d.get("pair", "A-B"), d.get("note", "")))
    pairs = sorted({d.get("pair", "A-B") for d in diffs}) or ["A-B"]
    for pair in pairs:
        pd = [d for d in diffs if d.get("pair", "A-B") == pair]
        v = collections.Counter(d["verdict"] for d in pd)
        what = {"A-B": "caches off", "A-N": "dirty tracking off"}.get(pair, "")
        lines.append("")
        lines.append("2. differential %s (%s): " % (pair.replace("-", "/"), what) +
                     (", ".join("%s %d" % kv for kv in sorted(v.items())) or "not run"))
        for d in pd:
            if d["verdict"] in ("DIFF", "STRUCTURE"):
                lines.append("   %s %s: %s (diff/%s-%s.txt)" % (
                    d["verdict"], d["workload"], d.get("note", ""), d["workload"], pair))
        for d in pd:
            if d["verdict"] == "DATA":
                lines.append("   DATA %s: only the contents of objects differ, the command streams "
                             "agree (not counted; diff/%s-%s.txt)" % (d["workload"], d["workload"], pair))
        for d in pd:
            if d["verdict"] == "UNSTABLE":
                lines.append("   UNSTABLE %s: A/A2 %s (not counted: the workload is not "
                             "deterministic)" % (d["workload"], d.get("control")))

    # 3. movement and crashes
    lines.append("")
    lines.append("3. movement (mode E, evict:7): %d execbufs checked, findings in section 1 (mode E)"
                 % modes["E"]["execbufs"] if "E" in modes else "3. movement: not run")
    new_crash = [c for c in crashes if not c.get("known")]
    lines.append("")
    lines.append("crashes and timeouts: %d outside the baseline, %d known" % (
        len(new_crash), len(crashes) - len(new_crash)))
    for c in crashes:
        lines.append("   %s %s %s mode %s rc %s%s" % (
            "known" if c.get("known") else "NEW", c["kind"], c.get("case"), c["mode"], c["rc"],
            ": " + c["known"] if c.get("known") else ""))

    status = 0
    if setup:
        lines.append("")
        lines.append("setup errors:")
        lines.extend("   " + s for s in setup)
        status = 8
    else:
        status = (1 if gate else 0) | (2 if bad_diff else 0) | (4 if new_crash else 0)
    words = {0: "CLEAN", 8: "SETUP-ERROR"}
    verdict = words.get(status) or "+".join(
        w for b, w in ((1, "FINDINGS"), (2, "DIFF"), (4, "CRASH")) if status & b)
    lines.append("")
    lines.append("verdict: %s (exit %d)" % (verdict, status))
    with open(os.path.join(out, "summary.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    with open(os.path.join(out, "VERDICT"), "w") as f:
        f.write(verdict + "\n")
    return status


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:  # a broken result directory is a setup error
        print("summarize.py: %r" % (e,), file=sys.stderr)
        sys.exit(8)
