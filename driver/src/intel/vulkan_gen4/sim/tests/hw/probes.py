#!/usr/bin/env python3
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Hardware probe shaders of g4sim (docs/design/eu-simulator.md section 9,
# "It encodes the documentation"; driver/STATUS.md "g4sim").  Each probe is
# one fragment shader over a 32x32 target: every pixel is one test vector,
# its inputs are computed from the pixel position (tables selected by
# compare+select chains, or a xorshift hash), so the shader needs no
# buffer, sampler or pull-constant read (tier 1 of the replay).
#
#   probes.py gen <dir>             write <dir>/<probe>.probe (grammar of
#                                   tests/README.md section 4, kind: shader)
#   probes.py inputs <probe> x y    print the input bits of one pixel
#   probes.py diff <probe> a.g4i b.g4i [--limit N]
#                                   per-channel comparison of two images of
#                                   the probe, with the inputs of each
#                                   differing pixel
#   probes.py list                  probe names with their driver switches
#
# The Python mirror of the input generators (table(), hsh(), rf()) must
# produce exactly the bits the GLSL computes; "diff" relies on it.

import math
import os
import struct
import sys

M32 = 0xffffffff


def hsh(v):
    v &= M32
    v ^= (v << 13) & M32
    v ^= v >> 17
    v ^= (v << 5) & M32
    return v


def rnd(x, y, salt):
    return hsh(hsh(((x | (y << 5)) + salt) & M32))


def rf(h, elo, ebits, sign):
    """Random float bits: mantissa from h, exponent elo + (h >> 23 & mask),
    sign: 'pos', 'neg', 'rand' (bit 31 of h)."""
    e = elo + ((h >> 23) & ((1 << ebits) - 1))
    b = (h & 0x007fffff) | ((e & 0xff) << 23)
    if sign == "rand":
        b |= h & 0x80000000
    elif sign == "neg":
        b |= 0x80000000
    return b & M32


def f2b(f):
    return struct.unpack("<I", struct.pack("<f", f))[0]


def b2f(b):
    return struct.unpack("<f", struct.pack("<I", b & M32))[0]


def i2b(i):
    return i & M32


# ---------------------------------------------------------------------------
# Tables (32 entries each, bit patterns)
# ---------------------------------------------------------------------------

T_SPECIAL = [
    0x00000000, 0x80000000, 0x00000001, 0x807fffff, 0x00800000, 0x80800000,
    0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000,
    0x7f800001, 0x7fffffff, 0x7f7fffff, 0xff7fffff, 0x3f000000, 0xbf000000,
    0x40000000, 0x40490fdb, 0x42c80000, 0xc2c80000, 0x4b000000, 0x4b800000,
    0x3f7fffff, 0x3f800001, 0x00400000, 0x42fe0000, 0x43000000, 0xc3160000,
    0x4effffff, 0x4f000000,
]

T_SPECIAL2 = [
    0x34000000, 0x3e800000, 0x40400000, 0x41200000, 0x3fc00000, 0xc0400000,
    0x501502f9, 0x00ffffff, 0x01000000, 0x7e800000, 0x3effffff, 0x42fffffe,
    0xc3150000, 0xc3140000, 0xc2fc0000, 0xc2fe0000, 0xc2fa0000, 0x3dcccccd,
    0x3a83126f, 0x4cbebc20, 0x3fb504f3, 0x3f3504f3, 0x40c90fdb, 0xc0490fdb,
    0x3fc90fdb, 0x43c8f5c3, 0x449d1463, 0x461c4000, 0x49742400, 0xc1200000,
    0xbdcccccd, 0x00000002,
]

T_CONV_F = [
    0x3f000000, 0xbf000000, 0x3fc00000, 0xbfc00000, 0x40200000, 0xc0200000,
    0x3f7fffff, 0xbf7fffff, 0x4effffff, 0x4f000000, 0xcf000000, 0xcf000001,
    0x4f7fffff, 0x4f800000, 0x501502f9, 0xd01502f9, 0x7f800000, 0xff800000,
    0x7fc00000, 0xffc00000, 0x00000001, 0x80000001, 0x80000000, 0x3f800000,
    0xbf800000, 0x477fff80, 0x4affffff, 0x4b800000, 0x407fffff, 0x0da24260,
    0x8da24260, 0x4e6e6b28,
]

T_POW_BASE = [
    0x00000000, 0x80000000, 0x00000001, 0x80000001, 0x3f800000, 0xbf800000,
    0x40000000, 0xc0000000, 0x3f000000, 0xbf000000, 0x7f800000, 0xff800000,
    0x7fc00000, 0xffc00000, 0x7f7fffff, 0x00800000, 0x41200000, 0xc1200000,
    0x40400000, 0x3f800001, 0x3f7fffff, 0x3dcccccd, 0x42c80000, 0x501502f9,
    0x2edbe6ff, 0x40490fdb, 0xc0490fdb, 0x3fc00000, 0x3f400000, 0x40800000,
    0x7149f2ca, 0x40e00000,
]

T_POW_EXP = [
    0x00000000, 0x80000000, 0x00000001, 0x3f800000, 0xbf800000, 0x40000000,
    0xc0000000, 0x3f000000, 0xbf000000, 0x40400000, 0xc0400000, 0x7f800000,
    0xff800000, 0x7fc00000, 0x41200000, 0xc1200000, 0x3e800000, 0x3fc00000,
    0x42c80000, 0xc2c80000, 0x42fe0000, 0x43000000, 0xc2fc0000, 0xc3150000,
    0x501502f9, 0x3dcccccd, 0x3eaaaaab, 0x40800000, 0x40e00000, 0xc0e00000,
    0x4b800000, 0x4b800001,
]

T_IDIV_NUM = [i2b(v) for v in [
    0, 1, -1, 2, -2, 7, -7, 100, -100, 0x7fffffff, -0x80000000, -0x7fffffff,
    0x7ffffffe, 0x40000000, -0x40000000, 0x12345678, -0x12345678, 65535,
    65536, -65536, -0x10000, 3, -3, 5, 6, 1000000007, -999, 0x55555555,
    -0x55555556, -0x7fffffff + 0, 13, 255]]

T_IDIV_DEN = [i2b(v) for v in [
    0, 1, -1, 2, -2, 3, -3, 7, -7, 0x7fffffff, -0x80000000, 65536, -65536,
    0x10000001, 10, -10, 100, 255, 256, 0x7ffffffe, 5, -5, 13, 0x40000000,
    0x12345678, 16, -16, 1000, 31, 32, 17, 11]]

T_ROUND_A = [
    0x3f800000, 0x3fc00000, 0x3f800001, 0x3fffffff, 0x4b7fffff, 0x4b800000,
    0x4b000001, 0xbf800000, 0xbfc00000, 0xbf800001, 0x7f7fffff, 0xff7fffff,
    0x00800000, 0x80800000, 0x00000001, 0x00400000, 0x807fffff, 0x00000000,
    0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0x3eaaaaab, 0x3f2aaaab,
    0x40490fdb, 0x3dcccccd, 0x7f000000, 0x00ffffff, 0x00800001, 0x34000000,
    0x33800000, 0x33c00000,
]

T_ROUND_B = [
    0x33c00000, 0xb3c00000, 0x33800000, 0x34000000, 0x3f800000, 0xbf800000,
    0x3f800001, 0x00000000, 0x80000000, 0x3effffff, 0x40000000, 0x3f000000,
    0x00800000, 0x80800000, 0x7f7fffff, 0x3eaaaaab,
]

T_RND = [
    0x00000000, 0x80000000, 0x3f000000, 0xbf000000, 0x3fc00000, 0xbfc00000,
    0x40200000, 0xc0200000, 0x3e800000, 0xbe800000, 0x00000001, 0x80000001,
    0x7f800000, 0xff800000, 0x7fc00000, 0x4b000000, 0x4affffff, 0xcaffffff,
    0x4b800000, 0x4b7fffff, 0x3effffff, 0xbeffffff, 0x3f7fffff, 0xbf7fffff,
    0x2edbe6ff, 0xaedbe6ff, 0x40600000, 0xc0600000, 0x40a00000, 0xc0a00000,
    0x7f7fffff, 0xff7fffff,
]

T_RND2 = [
    0x3f400000, 0xbf400000, 0x40100000, 0xc0100000, 0x3fa00000, 0xbfa00000,
    0x4afffffe, 0x4b000001, 0xcb000001, 0x4b3fffff, 0x3dcccccd, 0xbdcccccd,
    0x40490fdb, 0xc0490fdb, 0x00800000, 0x80800000, 0x3f800000, 0xbf800000,
    0x447a0000, 0xc47a0000, 0x3f800001, 0xbf800001, 0x4e6e6b28, 0xce6e6b28,
    0x40400000, 0x40500000, 0xc0500000, 0x3fe00000, 0xbfe00000, 0x7fffffff,
    0xffc00000, 0x00400000,
]

T_MINMAX = [
    0x00000000, 0x80000000, 0x00000001, 0x80000001, 0x3f800000, 0xbf800000,
    0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7f800001, 0x3f000000,
    0x40000000, 0xc0000000, 0x7f7fffff, 0x00800000, 0x3f7fffff, 0x3f800001,
    0x00400000, 0x807fffff, 0x80800000, 0xbf000000, 0x42c80000, 0xc2c80000,
    0x3fc00000, 0x7fffffff, 0xffffffff, 0x3eaaaaab, 0x4b000000, 0xbf7fffff,
    0x3e800000, 0x41200000,
]

T_BITS = [
    0x00000000, 0x00000001, 0x80000000, 0xffffffff, 0x7fffffff, 0x12345678,
    0x0000ffff, 0x00010000, 0x80000001, 0x00000002, 0x00000003, 0x40000000,
    0xc0000000, 0xfffffffe, 0x55555555, 0xaaaaaaaa, 0x00008000, 0xffff0000,
    0x000000ff, 0x00000100, 0x7ffffffe, 0x0f0f0f0f, 0xf0f0f0f0, 0x00800000,
    0xfedcba98, 0x00000010, 0x10000000, 0x20000000, 0x01000000, 0x0000007f,
    0x87654321, 0x3f800000,
]

T_SHIFT = [
    0, 1, 4, 15, 16, 17, 30, 31, 32, 33, 34, 47, 48, 63, 64, 65, 95, 96, 127,
    128, 255, 256, 0x7fffffff, 0x80000000, 0x80000001, 0xffffffe0, 0xffffffe1,
    0xffffffff, 0x20, 0x3f, 0x1f, 0x21,
]

T_MUL = [
    0x00000000, 0x00000001, 0xffffffff, 0x80000000, 0x7fffffff, 0x0000ffff,
    0x00010000, 0x12345678, 0x0001ffff, 0xffff0000, 0x00008000, 0x00007fff,
    0xfffffffe, 0x80000001, 0x55555555, 0xaaaaaaaa, 0x00000002, 0x00000003,
    0xdeadbeef, 0x0000fffe, 0x00018000, 0x40000000, 0xc0000000, 0x7ffffffe,
    0x00000010, 0x00100000, 0x10000000, 0x0f0f0f0f, 0x0000abcd, 0xabcd0000,
    0x00010001, 0xfffeffff,
]

for _t in (T_SPECIAL, T_SPECIAL2, T_CONV_F, T_POW_BASE, T_POW_EXP, T_IDIV_NUM,
           T_IDIV_DEN, T_ROUND_A, T_RND, T_RND2, T_MINMAX, T_BITS, T_SHIFT,
           T_MUL):
    assert len(_t) == 32, _t
assert len(T_ROUND_B) == 16


# ---------------------------------------------------------------------------
# Input specs.  An input is a function (x, y) -> bits (Python) and a GLSL
# expression in X, Y.
# ---------------------------------------------------------------------------

class Inp:
    def __init__(self, name, py, glsl, tables):
        self.name, self.py, self.glsl, self.tables = name, py, glsl, tables


def tname(t):
    for k, v in globals().items():
        if k.startswith("T_") and v is t:
            return "t" + k[2:].lower().replace("_", "")
    raise KeyError


def inp_rows(name, row_tables, rand, rand_from=None):
    """Rows 0..len(row_tables)-1: table[x]; the other rows: rand, a tuple
    ('rf', salt, elo, ebits, sign) or ('raw', salt) or a list of
    (first_row, spec)."""
    nt = len(row_tables)
    specs = rand if isinstance(rand, list) else [(nt, rand)]

    def spec_py(sp, x, y):
        if sp[0] == "rf":
            _, salt, elo, ebits, sign = sp
            return rf(rnd(x, y, salt), elo, ebits, sign)
        if sp[0] == "raw":
            return rnd(x, y, sp[1])
        if sp[0] == "fn":
            return sp[1](x, y) & M32
        raise ValueError(sp)

    def py(x, y):
        if y < nt:
            return row_tables[y][x]
        cur = None
        for first, sp in specs:
            if y >= first:
                cur = sp
        return spec_py(cur, x, y)

    def spec_glsl(sp):
        if sp[0] == "rf":
            _, salt, elo, ebits, sign = sp
            return "rfs(hsh(hsh((X | (Y << 5u)) + 0x%08xu)), %du, 0x%xu, %s)" % (
                salt, elo, (1 << ebits) - 1,
                {"rand": "0x80000000u", "neg": "0xffffffffu", "pos": "0u"}[sign])
        if sp[0] == "raw":
            return "hsh(hsh((X | (Y << 5u)) + 0x%08xu))" % sp[1]
        if sp[0] == "fn":
            return sp[2]
        raise ValueError(sp)

    # Y < first of the next spec ? this spec : (the rest), from the last
    # spec backwards; the table rows in front.
    e = spec_glsl(specs[-1][1])
    for i in range(len(specs) - 2, -1, -1):
        e = "(Y < %du ? %s : %s)" % (specs[i + 1][0], spec_glsl(specs[i][1]), e)
    for r in range(nt - 1, -1, -1):
        e = "(Y == %du ? %s(X) : %s)" % (r, tname(row_tables[r]), e)
    return Inp(name, py, e, list(row_tables))


def inp_cross_x(name, table):
    return Inp(name, lambda x, y: table[x], "%s(X)" % tname(table), [table])


def inp_cross_y(name, table):
    if len(table) == 32:
        return Inp(name, lambda x, y: table[y], "%s(Y)" % tname(table), [table])
    raise ValueError


# ---------------------------------------------------------------------------
# Probes
# ---------------------------------------------------------------------------

class Probe:
    def __init__(self, name, doc, fmt, inputs, outs, decl="", env=None,
                 tol=None, kind="float"):
        self.name, self.doc, self.fmt = name, doc, fmt
        self.inputs, self.outs, self.decl = inputs, outs, decl
        self.env = env or []
        self.tol = tol
        self.kind = kind   # how the outputs are typed in diff: 'float' / 'uint'


A_UNARY = inp_rows("a", [T_SPECIAL, T_SPECIAL2],
                   [(2, ("rf", 0x1001, 96, 6, "pos")), (17, ("rf", 0x1002, 96, 6, "rand"))])
E_UNARY = inp_rows("e", [T_SPECIAL, T_SPECIAL2], ("rf", 0x2001, 126, 3, "rand"))
A_TRIG = inp_rows("a", [T_SPECIAL, T_SPECIAL2],
                  [(2, ("rf", 0x3001, 118, 4, "rand")), (16, ("rf", 0x3002, 122, 4, "rand")),
                   (26, ("rf", 0x3003, 127, 5, "rand"))])

PROBES = [
    Probe("hw-math-a",
          "EXP, LOG, SQRT, RSQ: special values (rows 0-1) and random inputs",
          "r32g32b32a32_uint", [A_UNARY, E_UNARY],
          ["floatBitsToUint(exp2(ef))", "floatBitsToUint(log2(af))",
           "floatBitsToUint(sqrt(af))", "floatBitsToUint(inversesqrt(af))"]),
    Probe("hw-math-b",
          "INV, and moves with negate / abs / raw of the same inputs",
          "r32g32b32a32_uint", [A_UNARY],
          ["floatBitsToUint(1.0 / af)", "floatBitsToUint(-af)",
           "floatBitsToUint(abs(af))", "floatBitsToUint(af)"]),
    Probe("hw-math-trig",
          "SIN, COS: special values, |x| < 2^7, < 2^11 (beyond 100 pi), < 2^32",
          "r32g32b32a32_uint", [A_TRIG],
          ["floatBitsToUint(sin(af))", "floatBitsToUint(cos(af))", "0u", "0u"]),
    Probe("hw-math-pow",
          "POW (G4VK_DEBUG=nofpowlower), base table x exponent table, vector source structure",
          "r32g32b32a32_uint", [inp_cross_x("a", T_POW_BASE), inp_cross_y("b", T_POW_EXP)],
          ["floatBitsToUint(pow(af, bf))", "floatBitsToUint(pow(abs(af), bf))", "0u", "0u"],
          env=["G4VK_DEBUG=nofpowlower"]),
    Probe("hw-pow-lowered",
          "pow as the driver lowers it (exp2(log2(a) * b)), same table as hw-math-pow",
          "r32g32b32a32_uint", [inp_cross_x("a", T_POW_BASE), inp_cross_y("b", T_POW_EXP)],
          ["floatBitsToUint(pow(af, bf))", "floatBitsToUint(pow(abs(af), bf))", "0u", "0u"]),
    Probe("hw-math-idiv",
          "INT DIV (G4VK_DEBUG=noidivlower): signed / %, unsigned / %, numerator x denominator tables",
          "r32g32b32a32_uint", [inp_cross_x("a", T_IDIV_NUM), inp_cross_y("b", T_IDIV_DEN)],
          ["uint(ai / bi)", "uint(ai % bi)", "a / b", "a % b"],
          env=["G4VK_DEBUG=noidivlower"], kind="uint"),
    Probe("hw-idiv-lowered",
          "integer division as the driver lowers it (nir_lower_idiv), same tables as hw-math-idiv",
          "r32g32b32a32_uint", [inp_cross_x("a", T_IDIV_NUM), inp_cross_y("b", T_IDIV_DEN)],
          ["uint(ai / bi)", "uint(ai % bi)", "a / b", "a % b"], kind="uint"),
    Probe("hw-conv",
          "int/uint to float rounding (rows 0-15 near 2^24..2^31, 16-31 random); float to int/uint rounding and saturation",
          "r32g32b32a32_uint",
          [inp_rows("a", [], [(0, ("fn", lambda x, y: (1 << (24 + (y & 7))) + (x - 16) if y < 8 else -((1 << (24 + (y & 7))) + (x - 16)),
                                    "(Y < 8u ? ((1u << (24u + (Y & 7u))) + X - 16u) : (0u - ((1u << (24u + (Y & 7u))) + X - 16u)))")),
                              (16, ("raw", 0x4001))]),
           inp_rows("f", [T_CONV_F, T_SPECIAL], ("rf", 0x4002, 120, 6, "rand"))],
          ["floatBitsToUint(float(ai))", "floatBitsToUint(float(a))", "uint(int(ff))", "uint(ff)"],
          kind="mixed-conv"),
    Probe("hw-alu-round",
          "ADD, MUL rounding and denormal flushing: rows 0-15 table x table, 16-31 random with close exponents",
          "r32g32b32a32_uint",
          [inp_rows("a", [], [(0, ("fn", lambda x, y: T_ROUND_A[x], "tbl_ra(X)")), (16, ("rf", 0x5001, 120, 4, "rand"))]),
           inp_rows("b", [], [(0, ("fn", lambda x, y: T_ROUND_B[y & 15], "tbl_rb(Y & 15u)")), (16, ("rf", 0x5002, 120, 4, "rand"))])],
          ["floatBitsToUint(af + bf)", "floatBitsToUint(af * bf)", "floatBitsToUint(af - bf)",
           "floatBitsToUint(af * bf + bf)"]),
    Probe("hw-alu-rnd",
          "RNDD (floor), RNDZ (trunc), RNDE (roundEven), FRC (fract)",
          "r32g32b32a32_uint", [inp_rows("a", [T_RND, T_RND2], ("rf", 0x6001, 120, 5, "rand"))],
          ["floatBitsToUint(floor(af))", "floatBitsToUint(trunc(af))",
           "floatBitsToUint(roundEven(af))", "floatBitsToUint(fract(af))"]),
    Probe("hw-alu-rnd2",
          "ceil, round, floor(-a), clamp(a, 0, 1) (saturate)",
          "r32g32b32a32_uint", [inp_rows("a", [T_RND, T_RND2], ("rf", 0x6001, 120, 5, "rand"))],
          ["floatBitsToUint(ceil(af))", "floatBitsToUint(round(af))",
           "floatBitsToUint(floor(-af))", "floatBitsToUint(clamp(af, 0.0, 1.0))"]),
    Probe("hw-alu-minmax",
          "min, max (cmp + sel) and the compare results with NaN, infinities, zeros and denormals",
          "r32g32b32a32_uint", [inp_cross_x("a", T_MINMAX), inp_cross_y("b", T_MINMAX)],
          ["floatBitsToUint(min(af, bf))", "floatBitsToUint(max(af, bf))",
           "floatBitsToUint(af < bf ? af : bf)",
           "uint(af < bf) | (uint(af <= bf) << 1u) | (uint(af > bf) << 2u) | (uint(af >= bf) << 3u) | "
           "(uint(af == bf) << 4u) | (uint(af != bf) << 5u) | (uint(isnan(af)) << 6u) | (uint(isinf(af)) << 7u)"],
          kind="uint"),
    Probe("hw-int-bits",
          "SHL, SHR, ASR with counts 0-63 and beyond; LZD (findMSB), findLSB, bitCount",
          "r32g32b32a32_uint",
          [inp_rows("a", [T_BITS, T_BITS], ("raw", 0x7001)),
           inp_rows("s", [], [(0, ("fn", lambda x, y: [4, 35][y], "(Y == 0u ? 4u : 35u)")),
                              (2, ("fn", lambda x, y: x | ((y & 1) << 5), "(X | ((Y & 1u) << 5u))")),
                              (16, ("fn", lambda x, y: T_SHIFT[x], "tshift(X)")),
                              (17, ("raw", 0x7002))])],
          ["a << s", "a >> s", "uint(ai >> s)",
           "(uint(findMSB(a)) & 0xffu) | ((uint(findMSB(ai)) & 0xffu) << 8u) | "
           "((uint(findLSB(a)) & 0xffu) << 16u) | (uint(bitCount(a)) << 24u)"],
          kind="uint"),
    Probe("hw-int-mul",
          "32x32 multiply low (MUL to acc + MACH), umulExtended / imulExtended high words",
          "r32g32b32a32_uint",
          [inp_rows("a", [T_MUL, T_MUL], ("raw", 0x8001)),
           inp_rows("b", [], [(0, ("fn", lambda x, y: [0xffffffff, 0x00010001][y], "(Y == 0u ? 0xffffffffu : 0x00010001u)")),
                              (2, ("fn", lambda x, y: T_MUL[(x * 7 + y) & 31], "tmul(((X << 3u) - X + Y) & 31u)")),
                              (8, ("raw", 0x8002))])],
          ["a * b", "umh", "uint(imh)", "uml"],
          decl="uint umh, uml; int imh, iml; umulExtended(a, b, umh, uml); imulExtended(ai, bi, imh, iml);",
          kind="uint"),
]

# Round 2 (after the first comparison): the guard bits of ADD, saturation,
# sin/cos inside the range where the hardware error stays below 4e-4, and
# the template whose SIMD8 program the hand-assembled kernels replace.
T_GUARD_A = [0xbf800000, 0xbfc00000, 0xbfffffff, 0xbf800001,
             0x3f800000, 0x3fc00000, 0x3fffffff, 0x3f800001] + [0] * 24

T_TRIG = [
    0x00000000, 0x80000000, 0x00000001, 0x80000001, 0x7f800000, 0xff800000,
    0x7fc00000, 0x7f800001, 0x3fc90fdb, 0xbfc90fdb, 0x40490fdb, 0xc0490fdb,
    0x439d1463, 0xc39d1463, 0x447a0000, 0x49800000, 0xc9800000, 0x3f000000,
    0x2edbe6ff, 0x3f800000, 0xbf800000, 0x40c90fdb, 0x41200000, 0x42c80000,
    0x3a83126f, 0x40000000, 0x40400000, 0x40800000, 0x40a00000, 0x40e00000,
    0x41000000, 0x48000000,
]
assert len(T_GUARD_A) == 32 and len(T_TRIG) == 32


def guard_b(x, y):
    k = 24 + x + 32 * (y & 3)
    b = ((127 - k) << 23) if k <= 126 else 1
    return b | (0x80000000 if (y >> 2) >= 4 else 0)


PROBES += [
    Probe("hw-add-guard",
          "ADD of +-(1..2) and +-2^-k, k = 24..151: the guard bits of the operand alignment",
          "r32g32b32a32_uint",
          [inp_rows("a", [], [(0, ("fn", lambda x, y: T_GUARD_A[y >> 2], "tguarda(Y >> 2u)"))]),
           inp_rows("b", [], [(0, ("fn", guard_b,
                                    "((24u + X + ((Y & 3u) << 5u)) <= 126u ? ((127u - (24u + X + ((Y & 3u) << 5u))) << 23u) : 1u)"
                                    " | ((Y >> 2u) >= 4u ? 0x80000000u : 0u)"))])],
          ["floatBitsToUint(af + bf)", "floatBitsToUint(bf + af)",
           "floatBitsToUint((af + bf) - af)", "0u"]),
    Probe("hw-sat",
          "saturate: clamp(a, 0, 1) (mov.sat), of a + b (add.sat), of a * b (mul.sat), of -a (mov.sat with negate)",
          "r32g32b32a32_uint", [inp_cross_x("a", T_MINMAX), inp_cross_y("b", T_MINMAX)],
          ["floatBitsToUint(clamp(af, 0.0, 1.0))", "floatBitsToUint(clamp(af + bf, 0.0, 1.0))",
           "floatBitsToUint(clamp(af * bf, 0.0, 1.0))", "floatBitsToUint(clamp(-af, 0.0, 1.0))"]),
    Probe("hw-math-trig-range",
          "SIN, COS: special values (row 0) and |x| < 2^20 (hardware error below 4e-4)",
          "r32g32b32a32_uint",
          [inp_rows("a", [T_TRIG], [(1, ("rf", 0x9001, 110, 4, "rand")), (9, ("rf", 0x9002, 126, 3, "rand")),
                                    (21, ("rf", 0x9003, 131, 4, "rand"))])],
          ["floatBitsToUint(sin(af))", "floatBitsToUint(cos(af))", "0u", "0u"]),
    Probe("hw-kern-template",
          "template for the hand-assembled kernels (constant output; the experiment build replaces its SIMD8 program)",
          "r32g32b32a32_uint", [],
          ["1u", "2u", "3u", "4u"], kind="uint"),
]

PROBE_BY_NAME = {p.name: p for p in PROBES}

# Corpus fixtures (tests/hw/<probe>.g4t): tolerance of the comparison of the
# replay with the hardware image, and extra replays with a quirk flipped and
# the expected outcome (the refuted alternatives must not reproduce the
# hardware).  Probes not listed are measurements only (see STATUS "g4sim").
FIXTURES = {
    "hw-math-a": ("fbits ulp 1", ["+math_log2_zero_nan: fail", "-nan_canonical: fail"]),
    "hw-math-b": ("fbits ulp 1", ["-nan_canonical: fail"]),
    "hw-math-pow": ("fbits ulp 64", ["+math_pow_src1_scalar: fail",
                                     "+math_pow_special_poison: check POISON_USED"]),
    "hw-pow-lowered": ("fbits ulp 1", ["+math_log2_zero_nan: fail"]),
    "hw-math-idiv": ("exact", ["+math_idiv_zero_poison: check POISON_USED"]),
    "hw-idiv-lowered": ("exact", []),
    "hw-conv": ("exact", ["-fp_round_toward_zero: fail"]),
    "hw-alu-round": ("exact", ["-fp_round_toward_zero: fail", "-nan_canonical: fail"]),
    "hw-alu-rnd": ("exact", ["-nan_canonical: fail"]),
    "hw-alu-rnd2": ("exact", ["-sat_keeps_denorm: fail"]),
    "hw-alu-minmax": ("exact", ["-cmp_inf_eq: fail", "-cmpn_src0_nan: fail"]),
    "hw-int-bits": ("exact", []),
    "hw-int-mul": ("exact", []),
    "hw-add-guard": ("exact", ["-fp_round_toward_zero: fail"]),
    "hw-sat": ("exact", ["-sat_keeps_denorm: fail"]),
    "hw-math-trig-range": ("fbits abs 4e-4", []),
}


def fixture_text(p, width, build, date):
    tol, extra = FIXTURES[p.name]
    env = ",".join(["capture"] + [e.split("=", 1)[1] for e in p.env if e.startswith("G4VK_DEBUG=")])
    simd = "SIMD8 only (INTEL_SIMD_DEBUG=fs8)" if width == "w8" else "SIMD16 (default dispatch)"
    name = p.name + ("-simd8" if width == "w8" else "")
    lines = [
        "# Hardware probe %s, %s: %s." % (p.name, simd, p.doc),
        "# The capture and the image come from the X200s; the replay must",
        "# reproduce the image (driver/STATUS.md \"g4sim\", hardware probes).",
        "# Generated by tests/hw/probes.py fixtures; the shader is src/%s.probe." % p.name,
        "name: %s" % name,
        "kind: capture",
        "origin: driver/STATUS.md \"g4sim\" (hardware probes); docs/design/eu-simulator.md section 9",
        "capture: %s-%s.g4c" % (p.name, width),
        "expect-image: %s-hw.g4i" % p.name,
        "tolerance: %s" % tol,
        "built-from: Mesa bb986060e010, %s, G4VK_DEBUG=%s%s, g4sim_vkrun src/%s.probe on the X200s (GM45), %s" % (
            build, env, ", INTEL_SIMD_DEBUG=fs8" if width == "w8" else "", p.name, date),
        "regenerate: |",
        "  probes.py gen <kit>/src; g4sim_vkrun on lavapipe compiles <kit>/<probe>/spv;",
        "  on the X200s: artifacts/sim-probe/hw-run.sh (g4sim_vkrun --icd <current",
        "  libvulkan_intel_gen4.so> --spv-dir <kit>/<probe>/spv --capture-dir ... --out",
        "  ...%s); then probes.py fixtures <run> tests/hw <build> <date>." % (
            " --env INTEL_SIMD_DEBUG=fs8" if width == "w8" else ""),
        "expect: pass",
    ]
    for e in extra:
        q, _, form = e.partition(": ")
        lines.append("expect[%s]: %s" % (q, form))
    return "\n".join(lines) + "\n"


def table_fn(name, t):
    lines = ["uint %s(uint i)" % name, "{", "   uint r = 0x%08xu;" % t[0]]
    for i in range(1, len(t)):
        lines.append("   r = i == %du ? 0x%08xu : r;" % (i, t[i]))
    lines.append("   return r;")
    lines.append("}")
    return "\n".join(lines)


def glsl(p):
    used = {}
    for inp in p.inputs:
        for t in inp.tables:
            used[tname(t)] = t
    # Tables referenced only from "fn" expressions.
    src_all = " ".join(i.glsl for i in p.inputs) + " " + " ".join(p.outs)
    extra = {"tbl_ra": T_ROUND_A, "tbl_rb": T_ROUND_B + T_ROUND_B, "tshift": T_SHIFT, "tmul": T_MUL,
             "tguarda": T_GUARD_A}
    for k, t in extra.items():
        if k + "(" in src_all:
            used[k] = t
    out = ["#version 450",
           "layout(location = 0) out uvec4 o;",
           "uint hsh(uint v) { v ^= v << 13u; v ^= v >> 17u; v ^= v << 5u; return v; }",
           "uint rfs(uint h, uint elo, uint emask, uint smode)",
           "{",
           "   uint b = (h & 0x007fffffu) | (((elo + ((h >> 23u) & emask)) & 0xffu) << 23u);",
           "   return smode == 0xffffffffu ? (b | 0x80000000u) : (b | (h & smode));",
           "}"]
    for k in sorted(used):
        out.append(table_fn(k, used[k]))
    out += ["void main()", "{",
            "   uint X = uint(gl_FragCoord.x);",
            "   uint Y = uint(gl_FragCoord.y);"]
    for inp in p.inputs:
        n = inp.name
        out.append("   uint %s = %s;" % (n, inp.glsl))
        out.append("   int %si = int(%s);" % (n, n))
        out.append("   float %sf = uintBitsToFloat(%s);" % (n, n))
    if p.decl:
        out.append("   " + p.decl)
    out.append("   o = uvec4(%s);" % ", ".join(p.outs))
    out.append("}")
    return "\n".join(out) + "\n"


def g4t_text(p):
    lines = ["# g4sim hardware probe %s (generated by tests/hw/probes.py; do not edit)." % p.name,
             "# " + p.doc,
             "name: %s" % p.name, "kind: shader",
             "origin: docs/design/eu-simulator.md section 9 (hardware probes); tests/hw/probes.py",
             "target: 32x32 %s" % p.fmt, "vs: fullscreen", "simd: both", "expect: pass", "fs: |"]
    for l in glsl(p).splitlines():
        lines.append("  " + l if l else "")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------
# .g4i reader and diff
# ---------------------------------------------------------------------------

def load_g4i(path):
    b = open(path, "rb").read()
    magic, w, h, fmt, ts, cov = struct.unpack_from("<6I", b, 0)
    assert magic == 0x31493447 and ts == 16, (path, fmt, ts)
    vals = struct.unpack_from("<%dI" % (w * h * 4), b, 32)
    return w, h, vals


def fmt_bits(b):
    f = b2f(b)
    return "%08x(%.9g)" % (b, f)


def main(argv):
    if len(argv) < 2:
        print(__doc__ if __doc__ else "usage: probes.py gen|inputs|diff|list ...")
        return 2
    cmd = argv[1]
    if cmd == "gen":
        d = argv[2]
        os.makedirs(d, exist_ok=True)
        for p in PROBES:
            with open(os.path.join(d, p.name + ".probe"), "w", newline="\n") as f:
                f.write(g4t_text(p))
        return 0
    if cmd == "fixtures":
        run, out, build, date = argv[2], argv[3], argv[4], argv[5]
        import shutil
        os.makedirs(os.path.join(out, "src"), exist_ok=True)
        for p in PROBES:
            if p.name not in FIXTURES or not os.path.isdir(os.path.join(run, p.name)):
                continue
            with open(os.path.join(out, "src", p.name + ".probe"), "w", newline="\n") as f:
                f.write(g4t_text(p))
            shutil.copyfile(os.path.join(run, p.name, "hw-w16.g4i"), os.path.join(out, p.name + "-hw.g4i"))
            for width in ("w16", "w8"):
                caps = sorted(os.listdir(os.path.join(run, p.name, "cap-" + width)))
                shutil.copyfile(os.path.join(run, p.name, "cap-" + width, caps[0]),
                                os.path.join(out, "%s-%s.g4c" % (p.name, width)))
                fn = p.name + ("-simd8" if width == "w8" else "") + ".g4t"
                with open(os.path.join(out, fn), "w", newline="\n") as f:
                    f.write(fixture_text(p, width, build, date))
        return 0
    if cmd == "list":
        for p in PROBES:
            print(p.name, ",".join(p.env) or "-")
        return 0
    if cmd == "inputs":
        p = PROBE_BY_NAME[argv[2]]
        x, y = int(argv[3]), int(argv[4])
        for inp in p.inputs:
            print(inp.name, fmt_bits(inp.py(x, y)))
        return 0
    if cmd == "diff":
        p = PROBE_BY_NAME[argv[2]]
        limit = 40
        if "--limit" in argv:
            limit = int(argv[argv.index("--limit") + 1])
        wa, ha, a = load_g4i(argv[3])
        wb, hb, b = load_g4i(argv[4])
        assert (wa, ha) == (wb, hb)
        nd = [0, 0, 0, 0]
        shown = 0
        for y in range(ha):
            for x in range(wa):
                for c in range(4):
                    i = (y * wa + x) * 4 + c
                    if a[i] != b[i]:
                        nd[c] += 1
                        if shown < limit:
                            ins = " ".join("%s=%s" % (inp.name, fmt_bits(inp.py(x, y))) for inp in p.inputs)
                            print("%2d,%2d c%d: %s %s  | %s" % (x, y, c, fmt_bits(a[i]), fmt_bits(b[i]), ins))
                            shown += 1
        print("%s: differing pixels per channel: %s" % (p.name, " ".join(str(n) for n in nd)))
        return 1 if any(nd) else 0
    print("unknown command", cmd)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
