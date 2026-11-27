#!/usr/bin/env python3
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Owner: P4 (runner + corpus tooling).  Corpus driver of g4sim
# (docs/design/eu-simulator.md sections 6.4-6.8, tests/README.md sections
# 4-6).  For every .g4t test under the given paths:
#
#   kind: shader   1. reference: g4sim_vkrun on lavapipe -> ref.g4i (this
#                     also compiles the shaders once, into spv/)
#                  2. probes, if any, checked against the reference image
#                  3. capture: g4sim_vkrun on g4vk under the no-op drm-shim
#                     with --capture-dir -> one .g4c
#                  4. g4sim replay <capture> --out sim.g4i
#                  5. g4sim cmp ref.g4i sim.g4i
#                  plus one extra capture+replay+cmp per expect-with entry
#                  and one extra replay+cmp per expect[<quirks>] qualifier
#   kind: capture  g4sim lint, then g4sim replay unless lint-only
#   kind: eu       g4sim eu
#
# Results: <out>/results.csv (name,status,checker,detail; status in the
# deqp-runner vocabulary of tests/README.md section 6), <out>/failures.csv
# (results outside the baseline), <out>/summary.txt; work directories of
# non-passing tests are kept under <out>/work/<name>/.
#
# Distinct outcome for unwritten packages: a step whose program exits 3
# with "not implemented (P<n>)" (a P0 stub), or a capture that does not
# appear because the driver has no capture hook yet (P3), is reported as
# status Unimplemented with checker STUB.  STUB results are listed in the
# summary and do not fail the run unless --stub-fails is given.
#
# Exit status: 0 every result is Pass, expected by the baseline, or STUB;
# 1 at least one result outside the baseline (including a baseline entry
# that now passes, as deqp-runner's UnexpectedPass); 2 usage or setup error.

import argparse
import concurrent.futures
import csv
import glob
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import threading
import time

STATUSES = ("Pass", "Fail", "Check", "Hang", "Unimplemented", "CompileFail", "Skip")
STUB_RE = re.compile(r"not implemented \(P\d+\)")
REPORT_RE = re.compile(r"^g4sim: ([A-Z][A-Z0-9_]*)\b", re.M)
REFUSE_RE = re.compile(r"^(?:MESA: error: )?(g4vk: .*(?:not implemented|failed|refus).*)$", re.M)

# g4sim_vkrun exit codes
VK_OK, VK_USAGE, VK_UNSUPPORTED, VK_COMPILE, VK_PIPELINE, VK_VULKAN = 0, 2, 3, 4, 5, 6


# ---------------------------------------------------------------------------
# .g4t parser (grammar: tests/README.md section 2; the C parser is
# g4sim_testfile.c, which g4sim_vkrun uses)
# ---------------------------------------------------------------------------

class TestFileError(Exception):
    pass


KEY_RE = re.compile(r"^([a-z0-9_.\-]+)(?:\[([^\]]*)\])?:(.*)$")


def parse_g4t(path):
    with open(path, "rb") as f:
        text = f.read().decode("utf-8")
    lines = text.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    lines = [l[:-1] if l.endswith("\r") else l for l in lines]
    entries = []
    i = 0
    while i < len(lines):
        line = lines[i]
        lineno = i + 1
        stripped = line.strip()
        if stripped == "" or stripped.startswith("#"):
            i += 1
            continue
        if line[:1] in (" ", "\t"):
            raise TestFileError("%s:%d: indented line outside a block" % (path, lineno))
        m = KEY_RE.match(line)
        if not m:
            raise TestFileError("%s:%d: expected 'key: value'" % (path, lineno))
        key, qual, value = m.group(1), m.group(2), m.group(3).strip()
        i += 1
        if value == "|":
            block = []
            while i < len(lines) and (lines[i] == "" or lines[i][:1] in (" ", "\t") or lines[i].strip() == ""):
                block.append(lines[i])
                i += 1
            while block and block[-1].strip() == "":
                block.pop()
            indent = None
            for b in block:
                if b.strip():
                    indent = len(b) - len(b.lstrip(" \t"))
                    break
            out = []
            for n, b in enumerate(block):
                if b.strip() == "":
                    out.append("")
                    continue
                if len(b) - len(b.lstrip(" \t")) < indent:
                    raise TestFileError("%s: block of '%s' indented less than its first line" % (path, key))
                out.append(b[indent:])
            entries.append((key, qual, "\n".join(out) + "\n" if out else "", True, lineno))
        else:
            entries.append((key, qual, value, False, lineno))
    return entries


class Test:
    def __init__(self, path):
        self.path = path
        self.entries = parse_g4t(path)

    def get(self, key, default=None):
        for k, q, v, b, l in self.entries:
            if k == key:
                return v
        return default

    def all(self, key):
        return [(q, v) for k, q, v, b, l in self.entries if k == key]

    @property
    def name(self):
        return self.get("name") or os.path.splitext(os.path.basename(self.path))[0]

    @property
    def kind(self):
        return self.get("kind", "")


# ---------------------------------------------------------------------------
# .g4i images (g4sim_private.h section 7) and tolerances, for probes
# ---------------------------------------------------------------------------

G4I_MAGIC = 0x31493447
G4I_HEADER = struct.Struct("<8I")

# VkFormat -> (struct code per component, components, kind)
VK_FORMATS = {
    109: ("f", 4, "float"), 107: ("I", 4, "uint"), 108: ("i", 4, "sint"),
    103: ("f", 2, "float"), 101: ("I", 2, "uint"), 102: ("i", 2, "sint"),
    100: ("f", 1, "float"), 98: ("I", 1, "uint"), 99: ("i", 1, "sint"),
    97: ("e", 4, "float"), 91: ("H", 4, "unorm"), 95: ("H", 4, "uint"),
    96: ("h", 4, "sint"), 76: ("e", 1, "float"),
    37: ("B", 4, "unorm"), 38: ("b", 4, "snorm"), 41: ("B", 4, "uint"),
    42: ("b", 4, "sint"), 44: ("B", 4, "unorm_bgra"), 9: ("B", 1, "unorm"),
    13: ("B", 1, "uint"),
}


class Image:
    def __init__(self, path):
        with open(path, "rb") as f:
            data = f.read()
        if len(data) < G4I_HEADER.size:
            raise ValueError("%s: short file" % path)
        magic, w, h, fmt, ts, cov, _, _ = G4I_HEADER.unpack_from(data)
        if magic != G4I_MAGIC:
            raise ValueError("%s: not a .g4i file" % path)
        if fmt not in VK_FORMATS:
            raise ValueError("%s: VkFormat %d not decoded by run-corpus.py" % (path, fmt))
        self.width, self.height, self.format, self.texel_size = w, h, fmt, ts
        self.code, self.comps, self.kind = VK_FORMATS[fmt]
        self.data = data[G4I_HEADER.size:G4I_HEADER.size + w * h * ts]

    def texel(self, x, y):
        off = (y * self.width + x) * self.texel_size
        vals = list(struct.unpack_from("<%d%s" % (self.comps, self.code), self.data, off))
        if self.kind.startswith("unorm"):
            m = 255.0 if self.code == "B" else 65535.0
            vals = [v / m for v in vals]
            if self.kind == "unorm_bgra":
                vals = [vals[2], vals[1], vals[0], vals[3]]
        elif self.kind == "snorm":
            vals = [max(v / 127.0, -1.0) for v in vals]
        is_int = self.kind in ("uint", "sint")
        while len(vals) < 3:
            vals.append(0 if is_int else 0.0)
        if len(vals) < 4:
            vals.append(1 if is_int else 1.0)
        return vals


def parse_number(s):
    s = s.strip()
    m = re.match(r"^2\^(-?\d+)$", s)
    if m:
        return 2.0 ** int(m.group(1))
    if s.lower() in ("inf", "+inf"):
        return math.inf
    if s.lower() == "-inf":
        return -math.inf
    if s.lower() == "nan":
        return math.nan
    return float(int(s, 0)) if re.match(r"^-?0x[0-9a-fA-F]+$", s) else float(s)


def default_tolerance(img):
    if img.kind in ("uint", "sint"):
        return ("exact", 0.0)
    if img.kind.startswith("unorm") or img.kind == "snorm":
        return ("unorm", 1.0)
    return ("rel", 2.0 ** -18)


def parse_tolerance(spec, img):
    if not spec:
        return default_tolerance(img)
    parts = spec.split()
    if parts[0] == "exact":
        return ("exact", 0.0)
    if parts[0] in ("unorm", "abs", "rel", "ulp") and len(parts) == 2:
        return (parts[0], parse_number(parts[1]))
    raise ValueError("bad tolerance '%s'" % spec)


def f32_bits(v):
    return struct.unpack("<i", struct.pack("<f", v))[0]


def value_ok(got, want, tol, img):
    kind, x = tol
    if isinstance(want, float) and math.isnan(want):
        return isinstance(got, float) and math.isnan(got)
    if kind == "exact":
        return got == want
    if kind == "abs":
        return abs(got - want) <= x
    if kind == "rel":
        return abs(got - want) <= x * max(abs(got), abs(want)) or got == want
    if kind == "unorm":
        m = 255.0 if img.code in ("B", "b") else 65535.0
        return abs(got - want) * m <= x + 1e-6
    if kind == "ulp":
        return abs(f32_bits(got) - f32_bits(want)) <= x
    return False


def check_probes(test, img):
    """Returns None or a mismatch description."""
    tol = parse_tolerance(test.get("tolerance"), img)
    for _, probe in test.all("probe"):
        m = re.match(r"^\s*(\d+)\s*,\s*(\d+)\s*=\s*(.+)$", probe)
        if not m:
            return "bad probe '%s'" % probe
        x, y = int(m.group(1)), int(m.group(2))
        if x >= img.width or y >= img.height:
            return "probe %d,%d outside the target" % (x, y)
        want = [parse_number(v) for v in m.group(3).split(",")]
        got = img.texel(x, y)
        for c, w in enumerate(want):
            if not value_ok(got[c], w, tol, img):
                return "probe %d,%d component %d: lavapipe %r, expected %r" % (x, y, c, got[c], w)
    return None


# ---------------------------------------------------------------------------
# Running programs
# ---------------------------------------------------------------------------

class Result:
    def __init__(self, name, status, checker="", detail="", stub=False):
        self.name, self.status, self.checker, self.detail = name, status, checker, detail
        self.stub = stub
        self.expected = False      # set by the baseline
        self.unexpected_pass = False


class Runner:
    def __init__(self, args):
        self.args = args
        self.log_lock = threading.Lock()

    def run(self, cmd, log, env=None, timeout=None):
        """Runs cmd, appends its output to log; returns (exit code, output)."""
        t0 = time.monotonic()
        e = dict(os.environ)
        if env:
            e.update(env)
        try:
            p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               env=e, timeout=timeout or self.args.timeout)
            out = p.stdout.decode("utf-8", "replace")
            code = p.returncode
        except subprocess.TimeoutExpired as ex:
            out = (ex.stdout or b"").decode("utf-8", "replace") + "\n[timeout after %ss]\n" % (timeout or self.args.timeout)
            code = None
        with open(log, "a") as f:
            f.write("$ %s\n%s[exit %s, %.2f s]\n\n" % (" ".join(cmd), out, code, time.monotonic() - t0))
        return code, out


def last_line(out):
    """The most telling line of a program's output: its last error message."""
    lines = [l for l in out.strip().splitlines() if l.strip() and not l.startswith("[")]
    errs = [l for l in lines if re.search(r"g4sim_vkrun: |error|ERROR|not implemented|Assertion", l)]
    pick = errs or lines
    return pick[-1].strip() if pick else ""


def g4sim_outcome(name, step, code, out):
    """Maps a g4sim subcommand exit (README section 6) to a Result, or None on success."""
    if code == 0:
        return None
    if code is None:
        return Result(name, "Fail", "TIMEOUT", "%s: timeout" % step)
    if code < 0:
        return Result(name, "Fail", "CRASH", "%s: killed by signal %d" % (step, -code))
    if code == 3:
        if STUB_RE.search(out):
            return Result(name, "Unimplemented", "STUB", "%s: %s" % (step, STUB_RE.search(out).group(0)), stub=True)
        return Result(name, "Unimplemented", "", "%s: %s" % (step, last_line(out)))
    if code == 1:
        ids = REPORT_RE.findall(out)
        if "HANG" in ids:
            return Result(name, "Hang", "HANG", "%s: %s" % (step, last_line(out)))
        if ids:
            uniq = sorted(set(ids))
            return Result(name, "Check", " ".join(uniq), "%s: %s" % (step, last_line(out)))
        return Result(name, "Fail", "", "%s: %s" % (step, last_line(out)))
    return Result(name, "Fail", "ERROR", "%s exit %d: %s" % (step, code, last_line(out)))


def match_expect(raw, form, name):
    """Applies the test's own expectation (README sections 3-5) to a raw Result."""
    form = form.strip()
    if raw.stub or raw.status in ("Skip",):
        return raw
    if form == "pass":
        return raw
    if form == "fail":
        if raw.status == "Fail" and raw.checker in ("", "IMAGE"):
            return Result(name, "Pass", "", "image differs, as expected")
        if raw.status == "Pass":
            return Result(name, "Fail", "EXPECT", "expected an image mismatch, the images match")
        return raw
    m = re.match(r"^check\s+([A-Z0-9_]+)", form)
    if m:
        if raw.status in ("Check", "Hang") and m.group(1) in raw.checker.split():
            return Result(name, "Pass", m.group(1), "fired, as expected")
        if raw.status in ("Pass", "Fail", "Check"):
            return Result(name, "Fail", "EXPECT", "expected %s; got %s %s" % (m.group(1), raw.status, raw.checker))
        return raw
    m = re.match(r"^status\s+(\S+)", form)
    if m:
        want = m.group(1).upper()
        got = {"Hang": "HANG", "Unimplemented": "UNIMPLEMENTED", "Check": "CHECK", "Pass": "OK"}.get(raw.status, raw.status.upper())
        if got == want:
            return Result(name, "Pass", raw.checker, "status %s, as expected" % want)
        if raw.status in ("Pass", "Fail", "Check", "Hang"):
            return Result(name, "Fail", "EXPECT", "expected status %s; got %s" % (want, raw.status))
        return raw
    return Result(name, "Fail", "EXPECT", "expectation '%s' not understood" % form)


# ---------------------------------------------------------------------------
# One test
# ---------------------------------------------------------------------------

class TestJob:
    def __init__(self, ctx, test):
        self.ctx, self.test = ctx, test
        self.name = test.name
        self.dir = os.path.join(ctx.args.out, "work", re.sub(r"[^A-Za-z0-9_.+@-]", "_", self.name))
        self.log = os.path.join(self.dir, "log.txt")
        self.results = []
        self.timings = {}

    def timed(self, key, fn, *a, **kw):
        t0 = time.monotonic()
        r = fn(*a, **kw)
        self.timings[key] = self.timings.get(key, 0.0) + time.monotonic() - t0
        return r

    def run(self):
        shutil.rmtree(self.dir, ignore_errors=True)
        os.makedirs(self.dir)
        t = self.test
        if t.get("skip") is not None:
            self.results.append(Result(self.name, "Skip", "", t.get("skip")))
        elif t.kind == "shader":
            self.run_shader()
        elif t.kind == "capture":
            self.run_capture()
        elif t.kind == "eu":
            self.run_eu()
        else:
            self.results.append(Result(self.name, "Fail", "TESTFILE", "unknown kind '%s'" % t.kind))
        if all(r.status in ("Pass", "Skip") for r in self.results) and not self.ctx.args.keep:
            shutil.rmtree(self.dir, ignore_errors=True)
        return self

    # -- kind: eu ----------------------------------------------------------
    def run_eu(self):
        a = self.ctx.args
        code, out = self.timed("eu", self.ctx.runner.run, [a.g4sim, "eu", self.test.path], self.log)
        r = g4sim_outcome(self.name, "eu", code, out)
        self.results.append(r or Result(self.name, "Pass"))

    # -- kind: capture -----------------------------------------------------
    def run_capture(self):
        a, t = self.ctx.args, self.test
        cap = t.get("capture")
        lint_target = os.path.join(os.path.dirname(t.path), cap) if cap else t.path
        allow = []
        for _, v in t.all("allow"):
            allow += ["--allow", v]
        code, out = self.timed("lint", self.ctx.runner.run, [a.g4sim, "lint"] + allow + [lint_target], self.log)
        raw = g4sim_outcome(self.name, "lint", code, out) or Result(self.name, "Pass")
        # expect-image: the image the captured draw produced on the X200s
        # (tests/hw, the hardware probes): the replay is compared with it.
        image = t.get("expect-image")
        if image:
            image = os.path.join(os.path.dirname(t.path), image)
        lint_ok = raw.status == "Pass"
        if lint_ok and cap and t.get("lint-only", "no") != "yes":
            raw = self.replay_and_compare(self.name, lint_target, image, t.get("quirks"))
        forms = [v for q, v in t.all("expect") if not q]
        self.results.append(self.apply_forms(raw, forms))
        # expect[<quirk spec>]: one more replay of the capture per qualifier.
        if not (lint_ok and cap and t.get("lint-only", "no") != "yes"):
            return
        quals = []
        for q, v in t.all("expect"):
            if q and q not in quals:
                quals.append(q)
        quirks = t.get("quirks")
        for q in quals:
            name = "%s@%s" % (self.name, q)
            spec = (quirks + "," + q) if quirks else q
            raw = self.replay_and_compare(name, lint_target, image, spec)
            self.results.append(self.apply_forms(raw, [v for qq, v in t.all("expect") if qq == q]))

    # -- kind: shader ------------------------------------------------------
    def vkrun(self, icd, extra, env=None):
        a = self.ctx.args
        cmd = [a.vkrun, "--icd", icd, "--spv-dir", os.path.join(self.dir, "spv"),
               "--glslang", a.glslang, "--spirv-as", a.spirv_as] + extra + [self.test.path]
        return self.ctx.runner.run(cmd, self.log, env=env)

    def reference(self):
        a = self.ctx.args
        code, out = self.timed("reference", self.vkrun, a.lvp, ["--out", os.path.join(self.dir, "ref")])
        if code == VK_OK:
            return None
        if code == VK_COMPILE:
            return Result(self.name, "CompileFail", "GLSLANG", last_line(out))
        if code == VK_PIPELINE:
            return Result(self.name, "CompileFail", "REFERENCE", "lavapipe: " + last_line(out))
        if code is None:
            return Result(self.name, "Fail", "TIMEOUT", "lavapipe: timeout")
        return Result(self.name, "Fail", "REFERENCE", "lavapipe exit %s: %s" % (code, last_line(out)))

    def capture(self, tag, env_pairs):
        """Returns (capture path, None) or (None, Result)."""
        a = self.ctx.args
        cdir = os.path.join(self.dir, "capture" + tag)
        extra = ["--shim", a.shim, "--capture-dir", cdir]
        for k, v in env_pairs:
            extra += ["--env", "%s=%s" % (k, v)]
        name = self.name + tag
        code, out = self.timed("capture", self.vkrun, a.gen4, extra)
        # g4vk compiles shader variants at draw time; a refused or failed
        # variant is logged ("g4vk: ... not implemented", "draw refused")
        # and the command buffer fails or the draw is skipped.
        refused = REFUSE_RE.search(out)
        files = sorted(glob.glob(os.path.join(cdir, "*.g4c")))
        if refused and not files and code not in (None, VK_COMPILE) and (code >= 0):
            return None, Result(name, "CompileFail", "G4VK", refused.group(1).strip())
        if code == VK_PIPELINE:
            return None, Result(name, "CompileFail", "G4VK", last_line(out))
        if code == VK_COMPILE:
            return None, Result(name, "CompileFail", "GLSLANG", last_line(out))
        if code is None:
            return None, Result(name, "Fail", "TIMEOUT", "g4vk under the shim: timeout")
        if code != VK_OK:
            what = "killed by signal %d" % -code if code < 0 else "exit %d" % code
            return None, Result(name, "Fail", "CRASH" if code < 0 else "G4VK", "g4vk under the shim %s: %s" % (what, last_line(out)))
        if not files:
            if not self.ctx.capture_hook:
                return None, Result(name, "Unimplemented", "STUB",
                                    "draw ran on g4vk under the shim; no capture: the driver has no capture hook (P3)",
                                    stub=True)
            return None, Result(name, "Fail", "CAPTURE", "the driver wrote no capture for the draw")
        return files[0], None

    def replay_and_compare(self, name, capture, ref, quirks):
        a, t = self.ctx.args, self.test
        sim = os.path.join(self.dir, re.sub(r"[^A-Za-z0-9_.+-]", "_", name[len(self.name):] or "base") + ".sim")
        cmd = [a.g4sim, "replay", capture, "--out", sim + ".g4i"]
        simd = t.get("simd", "both")
        cmd += ["--width", simd]
        if quirks:
            cmd += ["--quirk", quirks]
        for _, v in t.all("allow"):
            cmd += ["--allow", v]
        if t.get("step-limit"):
            cmd += ["--step-limit", t.get("step-limit")]
        code, out = self.timed("replay", self.ctx.runner.run, cmd, self.log)
        r = g4sim_outcome(name, "replay", code, out)
        if r:
            return r
        if ref is None:
            return Result(name, "Pass")
        cmd = [a.g4sim, "cmp", ref, sim + ".g4i"]
        tol = t.get("tolerance")
        if tol:
            cmd += ["--tol", tol]
        code, out = self.timed("cmp", self.ctx.runner.run, cmd, self.log)
        r = g4sim_outcome(name, "cmp", code, out)
        if r and r.status == "Fail" and not r.checker:
            r.checker = "IMAGE"
        return r or Result(name, "Pass")

    def apply_forms(self, raw, forms):
        if not forms:
            return raw
        out = raw
        for form in forms:
            out = match_expect(raw, form, raw.name)
            if out.status != "Pass":
                return out
        return out

    def run_shader(self):
        a, t = self.ctx.args, self.test
        r = self.reference()
        if r:
            self.results.append(r)
            return
        ref = os.path.join(self.dir, "ref.g4i")
        if t.all("probe"):
            try:
                msg = check_probes(t, Image(ref))
            except (ValueError, struct.error) as ex:
                msg = str(ex)
            if msg:
                self.results.append(Result(self.name, "Fail", "PROBE", msg))
                return
        if a.reference_only:
            self.results.append(Result(self.name, "Pass", "", "reference only"))
            return

        base_forms = [v for q, v in t.all("expect") if not q]
        quirks = t.get("quirks")
        cap, r = self.capture("", [])
        if r:
            self.results.append(r)
        else:
            raw = self.replay_and_compare(self.name, cap, ref, quirks)
            self.results.append(self.apply_forms(raw, base_forms))
            # expect[<quirk spec>]: one more replay of the same capture per qualifier.
            quals = []
            for q, v in t.all("expect"):
                if q and q not in quals:
                    quals.append(q)
            for q in quals:
                name = "%s@%s" % (self.name, q)
                spec = (quirks + "," + q) if quirks else q
                raw = self.replay_and_compare(name, cap, ref, spec)
                self.results.append(self.apply_forms(raw, [v for qq, v in t.all("expect") if qq == q]))

        # expect-with: an extra driver run with environment variables.
        for n, (_, v) in enumerate(t.all("expect-with")):
            name = "%s@with%d" % (self.name, n + 1)
            m = re.match(r"^(.*?)->(.*)$", v)
            if not m:
                self.results.append(Result(name, "Fail", "TESTFILE", "bad expect-with '%s'" % v))
                continue
            pairs = []
            for item in m.group(1).split(","):
                item = item.strip()
                if not item:
                    continue
                k, _, val = item.partition("=")
                if k and not re.match(r"^[A-Z_][A-Z0-9_]*$", k):
                    # A comma inside a value (G4VK_DEBUG=a,b): continuation.
                    if pairs:
                        pairs[-1] = (pairs[-1][0], pairs[-1][1] + "," + item)
                        continue
                pairs.append((k, val))
            cap2, r = self.capture("@with%d" % (n + 1), pairs)
            if r:
                r.name = name
                self.results.append(r)
                continue
            raw = self.replay_and_compare(name, cap2, ref, quirks)
            self.results.append(match_expect(raw, m.group(2), name))


# ---------------------------------------------------------------------------
# Baseline
# ---------------------------------------------------------------------------

def read_baseline(path):
    base = {}
    if not path:
        return base
    with open(path) as f:
        for n, line in enumerate(f, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            name, _, status = line.rpartition(",")
            if not name or status not in STATUSES:
                raise SystemExit("%s:%d: expected '<name>,<Status>' with Status one of %s" % (path, n, ", ".join(STATUSES)))
            base[name] = status
    return base


def apply_baseline(results, base):
    for r in results:
        want = base.get(r.name)
        if r.status in ("Pass", "Skip"):
            if want and want != r.status:
                r.unexpected_pass = r.status == "Pass"
                r.expected = not r.unexpected_pass
            else:
                r.expected = True
        else:
            r.expected = want == r.status


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------

class Ctx:
    pass


def find_tests(paths, regex):
    files = []
    for p in paths:
        if os.path.isdir(p):
            files += sorted(glob.glob(os.path.join(p, "**", "*.g4t"), recursive=True))
        elif os.path.isfile(p):
            files.append(p)
        else:
            raise SystemExit("run-corpus.py: no such file or directory: %s" % p)
    tests, seen = [], {}
    for f in files:
        t = Test(f)
        if regex and not re.search(regex, t.name):
            continue
        if t.name in seen:
            raise SystemExit("run-corpus.py: test name %s in %s and %s" % (t.name, seen[t.name], f))
        seen[t.name] = f
        tests.append(t)
    return tests


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description="Run g4sim test corpora (tests/README.md).")
    ap.add_argument("paths", nargs="+", help=".g4t files or directories (searched recursively)")
    ap.add_argument("--build", default=os.environ.get("G4SIM_BUILD", "/work/build/mesa-core2"),
                    help="Mesa build directory (default %(default)s)")
    ap.add_argument("--out", required=True, help="result directory")
    ap.add_argument("--baseline", help="expected non-passes, <name>,<Status> per line (driver/ci/g4sim-fails.txt)")
    ap.add_argument("--jobs", "-j", type=int, default=os.cpu_count() or 1)
    ap.add_argument("--filter", help="regular expression on test names")
    ap.add_argument("--timeout", type=float, default=120.0, help="per program run, seconds")
    ap.add_argument("--reference-only", action="store_true",
                    help="kind: shader: compile and render on lavapipe (and check probes) only")
    ap.add_argument("--stub-fails", action="store_true", help="count STUB results as failures")
    ap.add_argument("--keep", action="store_true", help="keep the work directories of passing tests")
    ap.add_argument("--g4sim"), ap.add_argument("--vkrun"), ap.add_argument("--lvp")
    ap.add_argument("--gen4"), ap.add_argument("--shim")
    ap.add_argument("--glslang", default="glslangValidator"), ap.add_argument("--spirv-as", default="spirv-as")
    a = ap.parse_args()

    b = a.build
    a.g4sim = a.g4sim or os.path.join(b, "src/intel/vulkan_gen4/sim/g4sim")
    a.vkrun = a.vkrun or os.path.join(b, "src/intel/vulkan_gen4/sim/g4sim_vkrun")
    a.lvp = a.lvp or os.path.join(b, "src/gallium/targets/lavapipe/libvulkan_lvp.so")
    a.gen4 = a.gen4 or os.path.join(b, "src/intel/vulkan_gen4/libvulkan_intel_gen4.so")
    a.shim = a.shim or os.path.join(b, "src/intel/tools/libintel_noop_drm_shim.so")
    needed = [a.vkrun, a.lvp] + ([] if a.reference_only else [a.g4sim, a.gen4, a.shim])
    missing = [p for p in needed if not os.path.exists(p)]
    if missing:
        print("run-corpus.py: missing (build with toolchain/run.ps1 -Action mesa): " + ", ".join(missing), file=sys.stderr)
        return 2
    for prog in (a.glslang, a.spirv_as):
        if not shutil.which(prog):
            print("run-corpus.py: %s not on PATH" % prog, file=sys.stderr)
            return 2

    try:
        tests = find_tests(a.paths, a.filter)
    except TestFileError as ex:
        print("run-corpus.py: %s" % ex, file=sys.stderr)
        return 2
    base = read_baseline(a.baseline)
    os.makedirs(a.out, exist_ok=True)

    ctx = Ctx()
    ctx.args, ctx.runner = a, Runner(a)
    # Whether the driver has the capture hook (P3): its library carries the
    # variable names of the capture format.
    ctx.capture_hook = False
    if not a.reference_only:
        with open(a.gen4, "rb") as f:
            ctx.capture_hook = b"G4VK_CAPTURE_DIR" in f.read()

    t0 = time.monotonic()
    jobs, done = [], 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as ex:
        futs = [ex.submit(TestJob(ctx, t).run) for t in tests]
        for fu in concurrent.futures.as_completed(futs):
            j = fu.result()
            jobs.append(j)
            done += 1
            if sys.stdout.isatty() or done % 100 == 0 or done == len(futs):
                print("  %d/%d tests, %.0f s" % (done, len(futs), time.monotonic() - t0), flush=True)
    wall = time.monotonic() - t0

    results = sorted((r for j in jobs for r in j.results), key=lambda r: r.name)
    apply_baseline(results, base)
    stubs = [r for r in results if r.stub]
    failing = [r for r in results if not r.expected and not (r.stub and not a.stub_fails and r.name not in base)]

    with open(os.path.join(a.out, "results.csv"), "w", newline="") as f:
        w = csv.writer(f, lineterminator="\n")
        for r in results:
            w.writerow([r.name, r.status, r.checker, r.detail])
    with open(os.path.join(a.out, "failures.csv"), "w", newline="") as f:
        w = csv.writer(f, lineterminator="\n")
        for r in failing:
            w.writerow([r.name, "UnexpectedPass" if r.unexpected_pass else r.status, r.checker, r.detail])

    counts = {}
    for r in results:
        counts[r.status] = counts.get(r.status, 0) + 1
    stale = sorted(set(base) - set(r.name for r in results))
    steps = {}
    for j in jobs:
        for k, v in j.timings.items():
            steps[k] = steps.get(k, 0.0) + v
    lines = ["g4sim corpus: %d tests, %d results, %.1f s wall, %d jobs" % (len(tests), len(results), wall, a.jobs)]
    for s in STATUSES:
        if counts.get(s):
            extra = ""
            if s == "Unimplemented" and stubs:
                extra = " (%d STUB: package not written yet%s)" % (len(stubs), "" if a.stub_fails else ", not counted")
            lines.append("  %-14s %6d%s" % (s, counts[s], extra))
    lines.append("  expected by baseline: %d, outside the baseline: %d" %
                 (sum(1 for r in results if r.expected and r.status not in ("Pass", "Skip")), len(failing)))
    if steps:
        lines.append("  time per step, summed over jobs: " +
                     ", ".join("%s %.1f s" % (k, v) for k, v in sorted(steps.items())))
    if stale:
        lines.append("  baseline entries without a result: %d (first: %s)" % (len(stale), stale[0]))
    for r in failing[:40]:
        lines.append("  %s: %s %s %s" % ("UnexpectedPass" if r.unexpected_pass else r.status, r.name, r.checker, r.detail))
    if len(failing) > 40:
        lines.append("  ... %d more in failures.csv" % (len(failing) - 40))
    lines.append("verdict: %s" % ("PASS" if not failing else "FAIL"))
    text = "\n".join(lines) + "\n"
    with open(os.path.join(a.out, "summary.txt"), "w") as f:
        f.write(text)
    sys.stdout.write(text)
    return 1 if failing else 0


if __name__ == "__main__":
    sys.exit(main())
