#!/usr/bin/env python3
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Owner: P4 (runner + corpus tooling).  Generator of the arithmetic and
# control-flow shader corpus (docs/design/eu-simulator.md section 6.5,
# "tests/gen/"): one small kind: shader test per case (tests/README.md
# section 4), deterministic for a given --seed (the values of one case
# depend only on the seed and the case name, so adding cases does not
# change the others).
#
#   gen-corpus.py --out DIR [--seed N] [--max-if-depth 16] [--max-loop-depth 8]
#
# Writes DIR/gen-*.g4t (removing gen-*.g4t files of earlier runs) and
# DIR/MANIFEST.txt.  Coverage, each case one operator or built-in:
#
#   fbin   float + - * / pow min max mod atan(y,x) step: every pair of
#          operand sources from C (constant), U (uniform: push constant),
#          F (varying: function of gl_FragCoord), I (varying: interpolated
#          input), except C,C; the first/second-operand order is part of
#          the axis because elk's scalar math bug depends on which operand
#          is uniform (design 4.1 #1)
#   fun    float exp exp2 log log2 sqrt inversesqrt 1/x sin cos tan asin acos
#          abs sign floor ceil fract trunc roundEven, from U, F, I
#   ibin   int and uint + - * / % & | ^ << >> min max (integer divide and
#          modulo go through the math unit on Gen4 unless lowered), every
#          pair from C, U, F except C,C
#   iun    int and uint - ~ abs bitCount findLSB findMSB bitfieldReverse
#   cmp    < <= > >= == != on float, int, uint, as a select, operand pairs
#          from C, U, F
#   sel    ?: with uniform and varying conditions, mix(x, y, bool), clamp
#   vec    vec2/vec3/vec4 + * dot length normalize pow, cross on vec3
#   if     nested if (with and without else) to depths 1..--max-if-depth,
#          uniform and varying conditions
#   loop   nested for loops to depths 1..--max-loop-depth, constant,
#          uniform and varying trip counts, plain/break/continue bodies;
#          while and do-while with varying exit
#   kill   discard under uniform and varying conditions, discard in a loop,
#          early return
#   cfmath pow/idiv/imod/exp2 inside a divergent if
#   simd   register pressure 4..24 live vec4 values: small cases are SIMD8
#          and SIMD16 eligible, large ones exceed what elk fits in SIMD16
#   vs     pow / idiv / imod / exp2 / log2 / sqrt / inversesqrt / sin / mul /
#          compare evaluated in the vertex shader from C, U and V
#          (per-vertex) operands, passed to the FS through a flat varying
#
# Operand domains are chosen so that lavapipe and the GM45 agree up to the
# test tolerance: dyadic values (exact in float32) for ALU operators,
# denominators bounded away from zero, mod() with power-of-two divisors and
# dividends that are never a multiple, rounding inputs never at integers or
# halves, integer % on non-negative operands, shift counts 0..31.

import argparse
import glob
import os
import random
import sys

TARGET = 16

ALU_TOL = "rel 4e-6"          # ~2^-18 (design 6.3, ALU-only)
ALU_INTERP_TOL = "abs 1e-4"   # ALU on interpolated inputs (not exact)
MATH_TOL = "rel 2.5e-4"       # ~2^-12 (design 6.3, math function)

VS_INTERP = """#version 450
layout(location = 0) in vec4 g4_position;
layout(location = 0) out vec2 v_uv;
void main()
{
   v_uv = g4_position.xy * 0.5 + 0.5;
   gl_Position = g4_position;
}
"""

X = "floor(gl_FragCoord.x)"
Y = "floor(gl_FragCoord.y)"
XI = "int(gl_FragCoord.x)"
YI = "int(gl_FragCoord.y)"
XU = "uint(gl_FragCoord.x)"
YU = "uint(gl_FragCoord.y)"


def flit(v):
    s = repr(float(v))
    if "e" in s or "inf" in s or "nan" in s:
        raise ValueError(s)
    return s


def ilit(v, t):
    return "%du" % v if t == "uint" else ("%d" % v if v >= 0 else "(%d)" % v)


# ---------------------------------------------------------------------------
# Operands
# ---------------------------------------------------------------------------

class Case:
    """Collects push-constant values and the inputs a shader needs."""

    def __init__(self, rng):
        self.rng = rng
        self.pf, self.pi, self.pu = [], [], []
        self.uses_interp = False

    def uniform(self, t, value):
        lst = {"float": self.pf, "int": self.pi, "uint": self.pu}[t]
        if len(lst) >= 4:
            raise ValueError("more than 4 uniforms of one type")
        lst.append(value)
        name = {"float": "f", "int": "i", "uint": "u"}[t]
        return "pc.%s.%s" % (name, "xyzw"[len(lst) - 1])

    def push_lines(self):
        def pad(l, z):
            return l + [z] * (4 - len(l))
        return ["push: f32 " + " ".join(flit(v) for v in pad(self.pf, 0.0)),
                "push: i32 " + " ".join(str(v) for v in pad(self.pi, 0)),
                "push: u32 " + " ".join(str(v) for v in pad(self.pu, 0))]


def fvalue(rng, dom):
    """A float constant/uniform value of a domain (all exact in float32)."""
    if dom == "any":
        return rng.randint(-32, 32) / 8
    if dom == "pos":
        return rng.randint(4, 32) / 8
    if dom == "nz":
        return rng.choice((-1, 1)) * rng.randint(4, 32) / 8
    if dom == "pow2":
        return rng.choice((-1, 1)) * rng.choice((0.5, 1.0, 2.0, 4.0))
    if dom == "offq":
        return rng.randint(-16, 15) * 0.25 + 0.125
    if dom == "trig":
        return rng.randint(-45, 45) / 16
    if dom == "small":
        return rng.randint(-14, 14) / 16
    if dom == "int":
        return float(rng.randint(-8, 8))
    raise KeyError(dom)


def ivalue(rng, dom, t):
    if dom == "any":
        return rng.randint(0, 60) if t == "uint" else rng.randint(-50, 50)
    if dom == "nz":
        return rng.randint(1, 9) if t == "uint" else rng.choice((-1, 1)) * rng.randint(1, 9)
    if dom == "pos":
        return rng.randint(0, 100)
    if dom == "pdiv":
        return rng.randint(1, 9)
    if dom == "shift":
        return rng.randint(0, 31)
    raise KeyError(dom)


def fvarying_frag(rng, dom):
    c = rng.randint(-16, 16) / 8
    return {
        "any": "(%s * 0.5 - %s * 0.25 + %s)" % (X, Y, flit(c)),
        "pos": "(%s * 0.25 + %s * 0.125 + 0.5)" % (X, Y),
        "nz": "((%s * 0.25 + 0.5) * (mod(%s, 2.0) * 2.0 - 1.0))" % (X, Y),
        "pow2": "((mod(%s, 2.0) == 0.0 ? 2.0 : 0.5) * (mod(%s, 2.0) * 2.0 - 1.0))" % (X, Y),
        "offq": "(%s * 0.5 + %s * 0.25 - 3.875)" % (X, Y),
        "trig": "(%s * 0.375 - %s * 0.0625 - 2.5)" % (X, Y),
        "small": "(%s * 0.1 - %s * 0.0125 - 0.75)" % (X, Y),
        "int": "(%s - %s)" % (X, Y),
    }[dom]


def fvarying_interp(rng, dom):
    c = rng.randint(-8, 8) / 8
    return {
        "any": "(v_uv.x * 8.0 - v_uv.y * 4.0 + %s)" % flit(c),
        "pos": "(v_uv.x * 4.0 + v_uv.y * 2.0 + 0.5)",
        "nz": "((v_uv.x * 3.0 + 0.5) * (v_uv.y < 0.5 ? -1.0 : 1.0))",
        "offq": "(v_uv.x * 8.0 - 1.9375)",
        "trig": "(v_uv.x * 5.5 - v_uv.y * 0.5 - 2.5)",
        "small": "(v_uv.x * 1.6 - v_uv.y * 0.2 - 0.75)",
    }.get(dom)


def ivarying_frag(rng, dom, t):
    x, y = (XU, YU) if t == "uint" else (XI, YI)
    a, b = rng.randint(1, 5), rng.randint(1, 5)
    if dom == "any":
        if t == "uint":
            return "(%s * %du + %s * %du + %du)" % (x, a, y, b, rng.randint(0, 40))
        return "(%s * %d - %s * %d + %s)" % (x, a, y, b, ilit(rng.randint(-20, 20), t))
    if dom == "nz":
        if t == "uint":
            return "((%s & 7u) + 1u + (%s & 1u))" % (x, y)
        return "(((%s & 7) + 1) * (((%s & 1) * 2) - 1))" % (x, y)
    if dom == "pos":
        return "(%s * %s + %s * %s + %s)" % (x, ilit(a, t), y, ilit(b, t), ilit(rng.randint(0, 20), t))
    if dom == "pdiv":
        return "((%s & %s) + %s + (%s & %s))" % (x, ilit(7, t), ilit(1, t), y, ilit(1, t))
    if dom == "shift":
        return "((%s + %s * %s) & %s)" % (x, y, ilit(a, t), ilit(31, t))
    raise KeyError(dom)


def foperand(case, kind, dom):
    """GLSL text of a float operand, or None if the kind cannot cover dom."""
    rng = case.rng
    if kind == "C":
        return flit(fvalue(rng, dom))
    if kind == "U":
        return case.uniform("float", fvalue(rng, dom))
    if kind == "F":
        return fvarying_frag(rng, dom)
    if kind == "I":
        e = fvarying_interp(rng, dom)
        if e:
            case.uses_interp = True
        return e
    raise KeyError(kind)


def ioperand(case, kind, dom, t):
    rng = case.rng
    if kind == "C":
        return ilit(ivalue(rng, dom, t), t)
    if kind == "U":
        return case.uniform(t, ivalue(rng, dom, t))
    if kind == "F":
        return ivarying_frag(rng, dom, t)
    raise KeyError(kind)


# ---------------------------------------------------------------------------
# Test text
# ---------------------------------------------------------------------------

OUT_DECL = {"float": "vec4", "int": "ivec4", "uint": "uvec4"}
FORMAT = {"float": "r32g32b32a32_sfloat", "int": "r32g32b32a32_sint", "uint": "r32g32b32a32_uint"}


def frag_shader(case, body, out_t="float", extra_decl=""):
    lines = ["#version 450",
             "layout(push_constant) uniform P { vec4 f; ivec4 i; uvec4 u; } pc;"]
    if case.uses_interp:
        lines.append("layout(location = 0) in vec2 v_uv;")
    if extra_decl:
        lines.append(extra_decl.rstrip("\n"))
    lines.append("layout(location = 0) out %s o;" % OUT_DECL[out_t])
    lines.append("void main()")
    lines.append("{")
    lines += ["   " + l if l else "" for l in body.rstrip("\n").split("\n")]
    lines.append("}")
    return "\n".join(lines) + "\n"


def block(text):
    return "".join("  " + l + "\n" if l else "\n" for l in text.rstrip("\n").split("\n"))


class Writer:
    def __init__(self, out, seed):
        self.out, self.seed = out, seed
        self.names = []
        self.by_cat = {}

    def rng(self, name):
        return random.Random("g4sim-gen:%d:%s" % (self.seed, name))

    def emit(self, name, cat, desc, fs, out_t="float", tol=None, vs=None, notes=(), case=None):
        if name in self.names:
            raise SystemExit("gen-corpus.py: duplicate case %s" % name)
        self.names.append(name)
        self.by_cat[cat] = self.by_cat.get(cat, 0) + 1
        t = []
        for n in notes:
            t.append("# " + n)
        t.append("name: %s" % name)
        t.append("kind: shader")
        t.append("origin: generated by sim/gen-corpus.py --seed %d, category %s (design 6.5): %s" % (self.seed, cat, desc))
        t.append("target: %dx%d %s" % (TARGET, TARGET, FORMAT[out_t]))
        if vs is None and case is not None and case.uses_interp:
            vs = VS_INTERP
        if vs is None:
            t.append("vs: fullscreen")
        else:
            t.append("vs: |")
            t.append(block(vs).rstrip("\n"))
        if case is not None:
            t += case.push_lines()
        t.append("fs: |")
        t.append(block(fs).rstrip("\n"))
        if tol and out_t == "float":
            t.append("tolerance: %s" % tol)
        t.append("expect: pass")
        with open(os.path.join(self.out, name + ".g4t"), "w", newline="\n") as f:
            f.write("\n".join(t) + "\n")


def float_out(expr_vec):
    return "o = %s;" % expr_vec


# ---------------------------------------------------------------------------
# Categories
# ---------------------------------------------------------------------------

FKINDS = ("C", "U", "F", "I")
IKINDS = ("C", "U", "F")


def pairs(kinds):
    return [(a, b) for a in kinds for b in kinds if not (a == "C" and b == "C")]


def gen_fbin(w):
    ops = [  # name, glsl, dom a, dom b, tolerance (None: ALU)
        ("add", "{a} + {b}", "any", "any", None),
        ("sub", "{a} - {b}", "any", "any", None),
        ("mul", "{a} * {b}", "any", "any", None),
        ("div", "{a} / {b}", "any", "nz", MATH_TOL),
        ("pow", "pow({a}, {b})", "pos", "any", "rel 5e-4"),
        ("min", "min({a}, {b})", "any", "any", None),
        ("max", "max({a}, {b})", "any", "any", None),
        ("mod", "mod({a}, {b})", "offq", "pow2", None),
        ("atan2", "atan({a}, {b})", "any", "nz", "abs 2e-3"),
        ("step", "step({a}, {b})", "any", "any", None),
    ]
    for op, fmt, da, db, tol in ops:
        for ka, kb in pairs(FKINDS):
            name = "gen-fbin-%s-%s%s" % (op, ka, kb)
            case = Case(w.rng(name))
            a = foperand(case, ka, da)
            b = foperand(case, kb, db)
            if a is None or b is None:
                continue
            expr = fmt.format(a=a, b=b)
            body = "float r = %s;\n%s" % (expr, float_out("vec4(r, 0.0, 0.0, 1.0)"))
            t = tol or (ALU_INTERP_TOL if case.uses_interp else ALU_TOL)
            w.emit(name, "fbin", "float %s, operands %s and %s" % (op, ka, kb),
                   frag_shader(case, body), tol=t, case=case)


def gen_fun(w):
    ops = [
        ("exp", "exp({a})", "any", MATH_TOL), ("exp2", "exp2({a})", "any", MATH_TOL),
        ("log", "log({a})", "pos", "abs 2.5e-4"), ("log2", "log2({a})", "pos", "abs 2.5e-4"),
        ("sqrt", "sqrt({a})", "pos", MATH_TOL), ("inversesqrt", "inversesqrt({a})", "pos", MATH_TOL),
        ("rcp", "1.0 / {a}", "nz", MATH_TOL),
        ("sin", "sin({a})", "trig", "abs 1e-3"), ("cos", "cos({a})", "trig", "abs 1e-3"),
        ("tan", "tan({a})", "small", "abs 2e-3"),
        ("asin", "asin({a})", "small", "abs 2e-3"), ("acos", "acos({a})", "small", "abs 2e-3"),
        ("abs", "abs({a})", "any", None), ("sign", "sign({a})", "any", None),
        ("floor", "floor({a})", "offq", None), ("ceil", "ceil({a})", "offq", None),
        ("fract", "fract({a})", "offq", None), ("trunc", "trunc({a})", "offq", None),
        ("roundeven", "roundEven({a})", "offq", None),
        ("neg", "-{a}", "any", None),
    ]
    for op, fmt, dom, tol in ops:
        for k in ("U", "F", "I"):
            name = "gen-fun-%s-%s" % (op, k)
            case = Case(w.rng(name))
            a = foperand(case, k, dom)
            if a is None:
                continue
            body = "float r = %s;\n%s" % (fmt.format(a=a), float_out("vec4(r, 0.0, 0.0, 1.0)"))
            t = tol or (ALU_INTERP_TOL if case.uses_interp else ALU_TOL)
            w.emit(name, "fun", "float %s of %s" % (op, k), frag_shader(case, body), tol=t, case=case)


def gen_ibin(w):
    ops = [  # name, glsl, dom a, dom b
        ("add", "{a} + {b}", "any", "any"), ("sub", "{a} - {b}", "any", "any"),
        ("mul", "{a} * {b}", "any", "any"), ("div", "{a} / {b}", "any", "nz"),
        ("mod", "{a} % {b}", "pos", "pdiv"),
        ("and", "{a} & {b}", "any", "any"), ("or", "{a} | {b}", "any", "any"),
        ("xor", "{a} ^ {b}", "any", "any"),
        ("shl", "{a} << {b}", "any", "shift"), ("shr", "{a} >> {b}", "any", "shift"),
        ("min", "min({a}, {b})", "any", "any"), ("max", "max({a}, {b})", "any", "any"),
    ]
    for t in ("int", "uint"):
        for op, fmt, da, db in ops:
            for ka, kb in pairs(IKINDS):
                name = "gen-ibin-%s-%s-%s%s" % (op, t, ka, kb)
                case = Case(w.rng(name))
                expr = fmt.format(a=ioperand(case, ka, da, t), b=ioperand(case, kb, db, t))
                vec = "ivec4" if t == "int" else "uvec4"
                body = "%s r = %s;\no = %s(r, %s, %s, %s);" % (
                    t, expr, vec, ilit(0, t), ilit(0, t), ilit(1, t))
                w.emit(name, "ibin", "%s %s, operands %s and %s" % (t, op, ka, kb),
                       frag_shader(case, body, t), out_t=t, case=case)


def gen_iun(w):
    ops = [("neg", "-{a}"), ("not", "~{a}"), ("abs", "abs({a})"),
           ("bitcount", "bitCount({a})"), ("findlsb", "findLSB({a})"),
           ("findmsb", "findMSB({a})"), ("bitreverse", "bitfieldReverse({a})")]
    for t in ("int", "uint"):
        for op, fmt in ops:
            if op == "abs" and t == "uint":
                continue
            for k in ("U", "F"):
                name = "gen-iun-%s-%s-%s" % (op, t, k)
                case = Case(w.rng(name))
                expr = fmt.format(a=ioperand(case, k, "any", t))
                if op in ("bitcount", "findlsb", "findmsb"):
                    expr = "%s(%s)" % (t, expr)
                vec = "ivec4" if t == "int" else "uvec4"
                body = "%s r = %s;\no = %s(r, %s, %s, %s);" % (t, expr, vec, ilit(0, t), ilit(0, t), ilit(1, t))
                w.emit(name, "iun", "%s %s of %s" % (t, op, k), frag_shader(case, body, t), out_t=t, case=case)


def gen_cmp(w):
    ops = [("lt", "<"), ("le", "<="), ("gt", ">"), ("ge", ">="), ("eq", "=="), ("ne", "!=")]
    for t in ("float", "int", "uint"):
        for op, sym in ops:
            for ka, kb in pairs(IKINDS):
                name = "gen-cmp-%s-%s-%s%s" % (op, t, ka, kb)
                case = Case(w.rng(name))
                if t == "float":
                    a, b = foperand(case, ka, "int"), foperand(case, kb, "int")
                else:
                    a, b = ioperand(case, ka, "any", t), ioperand(case, kb, "any", t)
                body = "bool c = %s %s %s;\no = vec4(c ? 1.0 : -1.0, 0.0, 0.0, 1.0);" % (a, sym, b)
                w.emit(name, "cmp", "%s %s, operands %s and %s, as a select" % (t, op, ka, kb),
                       frag_shader(case, body), tol=ALU_TOL, case=case)


def gen_sel(w):
    combos = [("U", "F"), ("F", "U"), ("F", "F"), ("C", "F"), ("U", "U")]
    for ck in ("U", "F"):
        for ka, kb in combos:
            for t in ("float", "int"):
                name = "gen-sel-ternary-%s-c%s-%s%s" % (t, ck, ka, kb)
                case = Case(w.rng(name))
                cond = "%s > 0" % ioperand(case, ck, "any", "int")
                if t == "float":
                    a, b = foperand(case, ka, "any"), foperand(case, kb, "any")
                    body = "float r = (%s) ? %s : %s;\no = vec4(r, 0.0, 0.0, 1.0);" % (cond, a, b)
                else:
                    a, b = ioperand(case, ka, "any", "int"), ioperand(case, kb, "any", "int")
                    body = "int r = (%s) ? %s : %s;\no = ivec4(r, 0, 0, 1);" % (cond, a, b)
                w.emit(name, "sel", "%s ?: with a %s condition, values %s and %s" % (t, ck, ka, kb),
                       frag_shader(case, body, t), out_t=t, tol=ALU_TOL, case=case)
            name = "gen-sel-mix-c%s-%s%s" % (ck, ka, kb)
            case = Case(w.rng(name))
            cond = "%s > 0" % ioperand(case, ck, "any", "int")
            a, b = foperand(case, ka, "any"), foperand(case, kb, "any")
            body = "float r = mix(%s, %s, %s);\no = vec4(r, 0.0, 0.0, 1.0);" % (a, b, cond)
            w.emit(name, "sel", "mix(x, y, bool) with a %s condition, values %s and %s" % (ck, ka, kb),
                   frag_shader(case, body), tol=ALU_TOL, case=case)
    for kx, klo in (("F", "U"), ("U", "F"), ("F", "C"), ("I", "U")):
        name = "gen-sel-clamp-%s%s" % (kx, klo)
        case = Case(w.rng(name))
        x = foperand(case, kx, "any")
        lo = foperand(case, klo, "any")
        body = "float lo = %s;\nfloat r = clamp(%s, lo, lo + 2.0);\no = vec4(r, 0.0, 0.0, 1.0);" % (lo, x)
        w.emit(name, "sel", "clamp(x, lo, lo + 2), x %s, lo %s" % (kx, klo), frag_shader(case, body),
               tol=ALU_INTERP_TOL if case.uses_interp else ALU_TOL, case=case)


def fvec(case, kind, dom, n):
    """A vecN operand; a uniform vector takes pc.f (one per case)."""
    if kind == "U":
        for _ in range(n):
            case.uniform("float", fvalue(case.rng, dom))
        return "pc.f.%s" % "xyzw"[:n] if n < 4 else "pc.f"
    comps = [foperand(case, kind, dom) for _ in range(n)]
    # Distinct components: offset each by a constant (keeps the domain's sign).
    comps = ["(%s + %s)" % (c, flit(i * 0.5)) for i, c in enumerate(comps)]
    return "vec%d(%s)" % (n, ", ".join(comps))


def gen_vec(w):
    ops = [("add", "{a} + {b}", "any", "any", True, None), ("mul", "{a} * {b}", "any", "any", True, None),
           ("dot", "dot({a}, {b})", "any", "any", False, None),
           ("length", "length({a})", "any", None, False, MATH_TOL),
           ("normalize", "normalize({a})", "pos", None, True, MATH_TOL),
           ("pow", "pow({a}, {b})", "pos", "any", True, "rel 5e-4")]
    for n in (2, 3, 4):
        for op, fmt, da, db, is_vec, tol in ops:
            combos = (("U", "F"), ("F", "U"), ("F", "I")) if db else (("U", None), ("F", None), ("I", None))
            for ka, kb in combos:
                name = "gen-vec-%s-vec%d-%s%s" % (op, n, ka, kb or "")
                case = Case(w.rng(name))
                a = fvec(case, ka, da, n)
                b = fvec(case, kb, db, n) if db else None
                expr = fmt.format(a=a, b=b)
                if is_vec:
                    pad = ", 0.0" * (3 - n) + ", 1.0" if n < 4 else ""
                    body = "vec%d r = %s;\no = vec4(r%s);" % (n, expr, pad)
                else:
                    body = "float r = %s;\no = vec4(r, 0.0, 0.0, 1.0);" % expr
                t = tol or (ALU_INTERP_TOL if case.uses_interp else ALU_TOL)
                w.emit(name, "vec", "vec%d %s, operands %s%s" % (n, op, ka, (" and " + kb) if db else ""),
                       frag_shader(case, body), tol=t, case=case)
    for ka, kb in (("U", "F"), ("F", "U"), ("F", "I")):
        name = "gen-vec-cross-vec3-%s%s" % (ka, kb)
        case = Case(w.rng(name))
        a, b = fvec(case, ka, "any", 3), fvec(case, kb, "any", 3)
        body = "vec3 r = cross(%s, %s);\no = vec4(r, 1.0);" % (a, b)
        w.emit(name, "vec", "cross, operands %s and %s" % (ka, kb), frag_shader(case, body),
               tol=ALU_INTERP_TOL if case.uses_interp else ALU_TOL, case=case)


def gen_if(w, max_depth):
    depths = sorted(set([1, 2, 3, 4, 6, 8, 12, 16, max_depth]) & set(range(1, max_depth + 1)))
    for d in depths:
        for ck in ("U", "F"):
            for with_else in (False, True):
                name = "gen-if-depth%02d-%s%s" % (d, ck, "-else" if with_else else "")
                case = Case(w.rng(name))
                if ck == "U":
                    thr = case.uniform("int", case.rng.randint(0, d))
                # Each branch holds more ALU work than NIR's peephole select
                # flattens (elk: limit 8), so every level stays a real IF.
                lines = ["float acc = 0.0;", "float acc2 = 1.0;"]
                ind = ""
                for k in range(d):
                    if ck == "U":
                        cond = "%s > %d" % (thr, k - 1) if k % 2 == 0 else "%s != %d" % (thr, k + 7)
                    else:
                        cond = "((%s + %s * %d + %d) %% %d) != 0" % (XI, YI, k + 1, k, 2 + k % 3)
                    lines.append(ind + "if (%s) {" % cond)
                    ind += "   "
                    lines += [ind + "acc += %s;" % flit(k + 1),
                              ind + "acc2 = acc2 * 0.5 + acc;",
                              ind + "acc = acc - acc2 * 0.25;",
                              ind + "acc2 += acc * 0.125;",
                              ind + "acc = abs(acc) + float(%s & %d);" % (XI, k + 1),
                              ind + "acc2 = max(acc2, acc * 0.75) - float(%s & 3);" % YI,
                              ind + "acc = min(acc, 64.0) + acc2 * 0.0625;",
                              ind + "acc2 = abs(acc2 - acc * 0.5) + 0.25;"]
                for k in reversed(range(d)):
                    ind = ind[:-3]
                    if with_else:
                        lines.append(ind + "} else {")
                        lines.append(ind + "   acc -= %s;" % flit(0.5 * (k + 1)))
                    lines.append(ind + "}")
                lines.append("o = vec4(acc, acc2, 0.0, 1.0);")
                notes = ["IF nesting depth %d (driver limit 16, CLAUDE.md)" % d]
                w.emit(name, "if", "nested if depth %d, %s conditions%s" % (d, ck, ", with else" if with_else else ""),
                       frag_shader(case, "\n".join(lines)), tol=ALU_TOL, notes=notes, case=case)


def gen_loop(w, max_depth):
    depths = sorted(set([1, 2, 3, 4, 6, 8, max_depth]) & set(range(1, max_depth + 1)))
    for d in depths:
        trips = 3 if d <= 3 else 2
        for tk in ("C", "U", "F"):
            for body_kind in ("plain", "break", "continue"):
                name = "gen-loop-depth%d-%s-%s" % (d, tk, body_kind)
                case = Case(w.rng(name))
                if tk == "C":
                    n = str(trips)
                elif tk == "U":
                    n = case.uniform("int", trips)
                else:
                    n = "(%d + (%s & 1))" % (trips - 1, XI)
                lines = ["float acc = 0.0;"]
                ind = ""
                for k in range(d):
                    lines.append(ind + "for (int i%d = 0; i%d < %s; i%d++) {" % (k, k, n, k))
                    ind += "   "
                inner = " + ".join("i%d" % k for k in range(d))
                if body_kind == "break":
                    lines.append(ind + "if ((%s + %s) %% 3 == 2) break;" % (inner, XI))
                elif body_kind == "continue":
                    lines.append(ind + "if ((%s + %s) %% 2 == 1) continue;" % (inner, YI))
                lines.append(ind + "acc += float(%s) * 0.25 + 1.0;" % inner)
                for k in range(d):
                    ind = ind[:-3]
                    lines.append(ind + "}")
                lines.append("o = vec4(acc, 0.0, 0.0, 1.0);")
                notes = ["loop nesting depth %d (driver limit 8, CLAUDE.md)" % d]
                if tk == "C":
                    notes.append("constant trip count: NIR may unroll these loops completely")
                w.emit(name, "loop", "nested for depth %d, %s trip count, %s body" % (d, tk, body_kind),
                       frag_shader(case, "\n".join(lines)), tol=ALU_TOL, notes=notes, case=case)
    # while / do-while with a varying exit, and a loop around a math op.
    for kind in ("while", "dowhile"):
        for ek in ("U", "F"):
            name = "gen-loop-%s-%s" % (kind, ek)
            case = Case(w.rng(name))
            limit = case.uniform("int", 5) if ek == "U" else "(%s & 7)" % XI
            if kind == "while":
                body = "int i = 0;\nfloat acc = 0.0;\nwhile (i < %s) {\n   acc += 1.5;\n   i++;\n}\n" % limit
            else:
                body = "int i = 0;\nfloat acc = 0.0;\ndo {\n   acc += 1.5;\n   i++;\n} while (i < %s);\n" % limit
            body += "o = vec4(acc, float(i), 0.0, 1.0);"
            w.emit(name, "loop", "%s loop, %s exit" % (kind, ek), frag_shader(case, body), tol=ALU_TOL, case=case)
    for ka in ("U", "F"):
        name = "gen-loop-pow-%s" % ka
        case = Case(w.rng(name))
        base = foperand(case, ka, "pos")
        body = ("float acc = 0.0;\nfor (int i = 0; i < 3 + (%s & 1); i++)\n"
                "   acc += pow(%s, float(i) * 0.5);\no = vec4(acc, 0.0, 0.0, 1.0);" % (XI, base))
        w.emit(name, "loop", "pow in a loop with a varying trip count, base %s" % ka,
               frag_shader(case, body), tol="rel 5e-4", case=case)


def gen_kill(w):
    for ck in ("U", "F"):
        name = "gen-kill-discard-%s" % ck
        case = Case(w.rng(name))
        cond = "%s > 2" % ioperand(case, ck, "any", "int")
        body = "if (%s)\n   discard;\no = vec4(1.0, %s, 0.0, 1.0);" % (cond, X)
        w.emit(name, "kill", "discard under a %s condition" % ck, frag_shader(case, body), tol=ALU_TOL, case=case)
        name = "gen-kill-discard-loop-%s" % ck
        case = Case(w.rng(name))
        n = case.uniform("int", 4) if ck == "U" else "(2 + (%s & 3))" % YI
        body = ("float acc = 0.0;\nfor (int i = 0; i < %s; i++) {\n"
                "   if (((%s + i) & 7) == 6)\n      discard;\n   acc += 1.0;\n}\n"
                "o = vec4(acc, 0.0, 0.0, 1.0);" % (n, XI))
        w.emit(name, "kill", "discard inside a loop, %s trip count (design 4.1 #4/#5)" % ck,
               frag_shader(case, body), tol=ALU_TOL, case=case)
        name = "gen-kill-return-%s" % ck
        case = Case(w.rng(name))
        cond = "%s > 1" % ioperand(case, ck, "any", "int")
        body = "o = vec4(0.25, 0.0, 0.0, 1.0);\nif (%s)\n   return;\no = vec4(%s, 1.0, 0.0, 1.0);" % (cond, Y)
        w.emit(name, "kill", "early return under a %s condition" % ck, frag_shader(case, body), tol=ALU_TOL, case=case)


def gen_cfmath(w):
    for op in ("pow", "idiv", "imod", "exp2"):
        for ka, kb in (("U", "F"), ("F", "U"), ("U", "U")):
            name = "gen-cfmath-%s-%s%s" % (op, ka, kb)
            case = Case(w.rng(name))
            if op == "pow":
                expr = "pow(%s, %s)" % (foperand(case, ka, "pos"), foperand(case, kb, "any"))
                tol, t = "rel 5e-4", "float"
            elif op == "exp2":
                expr = "exp2(%s) + %s" % (foperand(case, ka, "any"), foperand(case, kb, "any"))
                tol, t = MATH_TOL, "float"
            else:
                sym = "/" if op == "idiv" else "%"
                da, db = ("any", "nz") if op == "idiv" else ("pos", "pdiv")
                expr = "%s %s %s" % (ioperand(case, ka, da, "int"), sym, ioperand(case, kb, db, "int"))
                tol, t = None, "int"
            cond = "((%s ^ %s) & 1) == 0" % (XI, YI)
            if t == "float":
                body = "float r = -1.0;\nif (%s)\n   r = %s;\no = vec4(r, 0.0, 0.0, 1.0);" % (cond, expr)
            else:
                body = "int r = -1;\nif (%s)\n   r = %s;\no = ivec4(r, 0, 0, 1);" % (cond, expr)
            w.emit(name, "cfmath", "%s inside a divergent if, operands %s and %s" % (op, ka, kb),
                   frag_shader(case, body, t), out_t=t, tol=tol, case=case)


def gen_simd(w):
    for live in (4, 8, 12, 16, 24):
        for with_pow in (False, True):
            name = "gen-simd-pressure%02d%s" % (live, "-pow" if with_pow else "")
            case = Case(w.rng(name))
            u = case.uniform("float", fvalue(case.rng, "pos"))
            lines = []
            for k in range(live):
                lines.append("vec4 t%d = vec4(%s * %s, %s + %s, %s - %s, %s * 0.5 + %s);" % (
                    k, X, flit((k % 5 + 1) * 0.25), Y, flit(k * 0.125), X, Y, Y, flit(k * 0.5)))
            for k in range(live):
                j = (k * 7 + 3) % live
                lines.append("t%d = t%d * t%d.yzwx + vec4(%s);" % (k, k, j, flit(k * 0.0625)))
            if with_pow:
                lines.append("t0.x = pow(%s, %s * 0.125);" % (u, X))
            acc = " + ".join("t%d" % k for k in range(live))
            lines.append("vec4 r = %s;" % acc)
            lines.append("o = vec4(r.x, r.y, r.z, 1.0);")
            notes = ["%d live vec4 temporaries; SIMD16 eligibility in elk ends somewhere in this series" % live]
            w.emit(name, "simd", "register pressure, %d live vec4%s" % (live, ", pow with a uniform base" if with_pow else ""),
                   frag_shader(case, "\n".join(lines)), tol="rel 1e-5" if not with_pow else "rel 5e-4",
                   notes=notes, case=case)


def vs_operand(case, kind, dom, t):
    if kind == "C":
        return flit(fvalue(case.rng, dom)) if t == "float" else ilit(ivalue(case.rng, dom, t), t)
    if kind == "U":
        return case.uniform(t, fvalue(case.rng, dom) if t == "float" else ivalue(case.rng, dom, t))
    if t == "float":
        return {
            "any": "(g4_position.x * 2.0 - g4_position.y + float(gl_VertexIndex) * 0.25)",
            "pos": "(g4_position.x * 0.75 + g4_position.y * 0.5 + float(gl_VertexIndex) * 0.125 + 2.0)",
            "nz": "((float(gl_VertexIndex) * 0.5 + 0.5) * g4_position.x)",
        }[dom]
    return {
        "any": "(gl_VertexIndex * 3 - 7)",
        "nz": "((gl_VertexIndex + 1) * (g4_position.x > 0.0 ? 1 : -1))",
        "pos": "(gl_VertexIndex * 7 + 3)",
        "pdiv": "(gl_VertexIndex + 1)",
    }[dom]


def gen_vs(w):
    ops = [  # name, glsl, type, dom a, dom b, tolerance
        ("pow", "pow({a}, {b})", "float", "pos", "any", "rel 5e-4"),
        ("idiv", "{a} / {b}", "int", "any", "nz", None),
        ("imod", "{a} % {b}", "int", "pos", "pdiv", None),
        ("div", "{a} / {b}", "float", "any", "nz", MATH_TOL),
        ("exp2", "exp2({a})", "float", "any", None, MATH_TOL),
        ("log2", "log2({a})", "float", "pos", None, "abs 2.5e-4"),
        ("sqrt", "sqrt({a})", "float", "pos", None, MATH_TOL),
        ("inversesqrt", "inversesqrt({a})", "float", "pos", None, MATH_TOL),
        ("sin", "sin({a})", "float", "any", None, "abs 1e-3"),
        ("mul", "{a} * {b}", "float", "any", "any", ALU_TOL),
        ("lt", "({a} < {b}) ? 1.0 : -1.0", "float", "any", "any", ALU_TOL),
    ]
    for op, fmt, t, da, db, tol in ops:
        combos = [("U", "V"), ("V", "U"), ("V", "V"), ("C", "V"), ("V", "C"), ("U", "U")] if db else \
                 [("U", None), ("V", None)]
        for ka, kb in combos:
            name = "gen-vs-%s-%s%s" % (op, ka, kb or "")
            case = Case(w.rng(name))
            a = vs_operand(case, ka, da, t)
            b = vs_operand(case, kb, db, t) if db else None
            expr = fmt.format(a=a, b=b)
            out_t = "int" if t == "int" else "float"
            decl = "flat out ivec4 v_r;" if out_t == "int" else "flat out vec4 v_r;"
            res = "ivec4(%s, 0, 0, 1)" % expr if out_t == "int" else "vec4(%s, 0.0, 0.0, 1.0)" % expr
            vs = ("#version 450\n"
                  "layout(push_constant) uniform P { vec4 f; ivec4 i; uvec4 u; } pc;\n"
                  "layout(location = 0) in vec4 g4_position;\n"
                  "layout(location = 0) %s\n"
                  "void main()\n{\n   v_r = %s;\n   gl_Position = g4_position;\n}\n" % (decl, res))
            fdecl = "layout(location = 0) flat in %s v_r;" % ("ivec4" if out_t == "int" else "vec4")
            fs = frag_shader(case, "o = v_r;", out_t, extra_decl=fdecl)
            w.emit(name, "vs", "%s in the vertex shader, operands %s%s, flat varying" % (op, ka, (" and " + kb) if kb else ""),
                   fs, out_t=out_t, tol=tol, vs=vs, case=case)


def main():
    ap = argparse.ArgumentParser(description="Generate the g4sim arithmetic/control-flow corpus.")
    ap.add_argument("--out", required=True, help="directory for the gen-*.g4t files")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--max-if-depth", type=int, default=16)
    ap.add_argument("--max-loop-depth", type=int, default=8)
    ap.add_argument("--only", help="comma-separated categories")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    for old in glob.glob(os.path.join(a.out, "gen-*.g4t")):
        os.remove(old)
    w = Writer(a.out, a.seed)
    cats = {
        "fbin": lambda: gen_fbin(w), "fun": lambda: gen_fun(w), "ibin": lambda: gen_ibin(w),
        "iun": lambda: gen_iun(w), "cmp": lambda: gen_cmp(w), "sel": lambda: gen_sel(w),
        "vec": lambda: gen_vec(w), "if": lambda: gen_if(w, a.max_if_depth),
        "loop": lambda: gen_loop(w, a.max_loop_depth), "kill": lambda: gen_kill(w),
        "cfmath": lambda: gen_cfmath(w), "simd": lambda: gen_simd(w), "vs": lambda: gen_vs(w),
    }
    only = a.only.split(",") if a.only else list(cats)
    for c in only:
        if c not in cats:
            print("gen-corpus.py: unknown category %s" % c, file=sys.stderr)
            return 2
        cats[c]()
    with open(os.path.join(a.out, "MANIFEST.txt"), "w", newline="\n") as f:
        f.write("# generated by sim/gen-corpus.py --seed %d --max-if-depth %d --max-loop-depth %d\n"
                % (a.seed, a.max_if_depth, a.max_loop_depth))
        for c in only:
            f.write("%s %d\n" % (c, w.by_cat.get(c, 0)))
        f.write("total %d\n" % len(w.names))
    print("gen-corpus.py: %d cases in %s (%s)" % (len(w.names), a.out,
          ", ".join("%s %d" % (c, w.by_cat.get(c, 0)) for c in only)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
