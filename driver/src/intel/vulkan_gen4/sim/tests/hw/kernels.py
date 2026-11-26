#!/usr/bin/env python3
# Copyright © 2026 Yes_We_Vul-can_x200 contributors
# SPDX-License-Identifier: MIT
#
# Hand-assembled SIMD8 fragment kernels of the g4sim hardware probes, for
# instruction forms a shader cannot express (driver/STATUS.md "g4sim",
# hardware probes).  On the X200s they replace the SIMD8 program of the
# template probe hw-kern-template through an experiment build only
# (G4VK_EXP_FS8=<kernel.bin>, artifacts/sim-probe/exp-kernel.patch; never
# deployed as current).  The capture of such a draw holds the kernel, so the
# host replays exactly what ran.
#
#   kernels.py gen <dir>      write <dir>/<kernel>.asm (elk_asm syntax, g4x,
#                             uncompacted: jump counts in instructions)
#   kernels.py list           kernel names, "risk" for those that may hang
#
# Every kernel ends with the template's SIMD8 render-target write: m1 the
# header from g0 (the send's implied move), m2 = g1, m3..m6 the four
# 32-bit colour channels; the target is r32g32b32a32_uint.  Channel c of a
# thread holds the per-lane value c (0..7) where a kernel uses lane values.

import os
import sys

RT_WRITE = """\
mov(8)          m2<1>UD         g1<8,8,1>UD                     { align1 nomask };
send(8) 1       null<1>UW       g0<8,8,1>UW     0x85604c00
                write MsgDesc: RT write SIMD8 LastRT Surface = 0  mlen 6 rlen 0 { align1 EOT };
"""

LANES = """\
mov(8)          g20<1>UW        0x76543210V                     { align1 };
mov(8)          g21<1>UD        g20<8,8,1>UW                    { align1 };
"""


def lane_set(reg, typ, vals):
    return "".join("mov(1)          g%d.%d<1>%s        0x%08x%s                    { align1 nomask };\n"
                   % (reg, i, typ, v & 0xffffffff, typ) for i, v in enumerate(vals))


def out(m3, m4, m5, m6):
    return "".join("mov(8)          m%d<1>UD         %s     { align1 };\n" % (m, src)
                   for m, src in ((3, m3), (4, m4), (5, m5), (6, m6)))


K = {}
DOC = {}
RISK = set()

# Implied move of a SEND (quirk implied_move_region): a math INV whose
# source region is 8 words (16 bytes, dwords 0-3 of g22).  m4 is preset to
# 100.0; channels 4-7 of the result are 1/(5..8) if the implied move copies
# the whole register, 1/100 if it copies only the region.
DOC["hw-k-imov"] = "implied move of a math SEND with an 8-word UW source region"
K["hw-k-imov"] = LANES + """\
mov(8)          g22<1>F         g20<8,8,1>UW                    { align1 };
add(8)          g22<1>F         g22<8,8,1>F     0x3f800000F     { align1 };
mov(8)          m4<1>F          0x42c80000F                     { align1 };
send(8) 4       g23<1>F         g22<8,8,1>UW    0x01110001
                math MsgDesc: inv mlen 1 rlen 1                 { align1 };
""" + out("g23<8,8,1>UD", "g22<8,8,1>UD", "0x00000000UD", "0x00000001UD") + RT_WRITE

# Flag update under a partial execution mask (quirk flag_write_all): inside
# an IFF taken by channels 0-3, f0.0 preset with mov(1) nomask, then a cmp
# writing f0.0.  r: preset 0x0000, cmp true everywhere (enabled only:
# 0x000f; all channels: 0x00ff).  g: preset 0x00f0, cmp false everywhere
# (enabled only: 0x00f0; all: 0x0000).  b: the predicated form, f0.0 =
# 0x000f as predicate and destination, cmp true (enabled only: 0x000f; all:
# 0x00ff).
DOC["hw-k-flag"] = "flag bits written by cmp under an IFF mask and under predication"
K["hw-k-flag"] = LANES + """\
mov(8)          g30<1>UD        0x00000000UD                    { align1 };
cmp.l.f0.0(8)   null<1>D        g21<8,8,1>D     4D              { align1 };
(+f0.0) iff(8)  Jump: 7                                         { align1 switch };
mov(1)          f0.0<1>UW       0x0000UW                        { align1 nomask };
cmp.z.f0.0(8)   null<1>D        g21<8,8,1>D     g21<8,8,1>D     { align1 };
mov(1)          g30<1>UW        f0.0<0,1,0>UW                   { align1 nomask };
mov(1)          f0.0<1>UW       0x00f0UW                        { align1 nomask };
cmp.nz.f0.0(8)  null<1>D        g21<8,8,1>D     g21<8,8,1>D     { align1 };
endif(8)        Pop: 1                                          { align1 switch };
mov(1)          g30.2<1>UW      f0.0<0,1,0>UW                   { align1 nomask };
mov(1)          f0.0<1>UW       0x000fUW                        { align1 nomask };
(+f0.0) cmp.z.f0.0(8) null<1>D  g21<8,8,1>D     g21<8,8,1>D     { align1 };
mov(1)          g30.4<1>UW      f0.0<0,1,0>UW                   { align1 nomask };
""" + out("g30<0,1,0>UW", "g30.2<0,1,0>UW", "g30.4<0,1,0>UW", "0x00000002UD") + RT_WRITE

# AVG (no GLSL form): (a + b + 1) >> 1 per lane, D and UD.
AVG_A = [1, 2, -1, -2, 0x7fffffff, -0x80000000, 3, -3]
AVG_B = [2, 2, 0, -3, 0x7fffffff, -0x80000000, -4, 4]
DOC["hw-k-avg"] = "AVG on D and UD lanes, rounding and overflow"
K["hw-k-avg"] = lane_set(22, "D", AVG_A) + lane_set(23, "D", AVG_B) + """\
avg(8)          g24<1>D         g22<8,8,1>D     g23<8,8,1>D     { align1 };
avg(8)          g25<1>UD        g22<8,8,1>UD    g23<8,8,1>UD    { align1 };
""" + out("g24<8,8,1>UD", "g25<8,8,1>UD", "g22<8,8,1>UD", "g23<8,8,1>UD") + RT_WRITE

# MAC (no GLSL form on Gen4): the precision and range of the accumulator
# between a mul to acc0 (or an add to acc0) and the mac that reads it.
F = {
    "1+2^-12": 0x3f800800, "-1": 0xbf800000, "1": 0x3f800000, "3": 0x40400000,
    "1/3": 0x3eaaaaab, "max": 0x7f7fffff, "-max": 0xff7fffff, "2": 0x40000000,
    "1.5*2^-24": 0x33c00000, "min": 0x00800000, "0.5": 0x3f000000,
    "1+2^-23": 0x3f800001, "2^-30": 0x30800000,
}
MAC_A = ["1+2^-12", "1", "3", "max", "1", "min", "-1", "2^-30"]
MAC_B = ["1+2^-12", "1", "1/3", "2", "1", "0.5", "1+2^-23", "1"]
MAC_C = ["-1", "1.5*2^-24", "-1", "-max", "1", "min", "1", "1"]
MAC_D = ["1", "1", "1", "1", "1", "1", "1", "1"]
DOC["hw-k-mac"] = "MUL/ADD to acc0 followed by MAC: accumulator precision, rounding and range"
K["hw-k-mac"] = (lane_set(22, "F", [F[v] for v in MAC_A]) + lane_set(23, "F", [F[v] for v in MAC_B]) +
                 lane_set(24, "F", [F[v] for v in MAC_C]) + lane_set(25, "F", [F[v] for v in MAC_D]) + """\
mul(8)          acc0<1>F        g22<8,8,1>F     g23<8,8,1>F     { align1 };
mac(8)          g26<1>F         g24<8,8,1>F     g25<8,8,1>F     { align1 };
mul(8)          g27<1>F         g22<8,8,1>F     g23<8,8,1>F     { align1 };
add(8)          acc0<1>F        g22<8,8,1>F     g23<8,8,1>F     { align1 };
mac(8)          g28<1>F         g24<8,8,1>F     g25<8,8,1>F     { align1 };
""" + out("g26<8,8,1>UD", "g27<8,8,1>UD", "g28<8,8,1>UD", "0x00000003UD") + RT_WRITE)

# The render-target header and the implied move (quirk implied_move_region,
# design section 9): m1 cleared before the EOT write, whose implied move
# copies g0 with an 8-word region.  Whole register: m1 = g0 and the draw
# completes; region only: dwords 4-7 of the header (FFTID in dword 5) stay
# 0 and the thread frees a wrong thread slot.  May hang: run last, alone.
DOC["hw-k-rtw-imov"] = "render-target write header after m1 was cleared (implied move size; may hang)"
RISK.add("hw-k-rtw-imov")
K["hw-k-rtw-imov"] = LANES + out("g21<8,8,1>UD", "0x00000005UD", "0x00000006UD", "0x00000007UD") + """\
mov(8)          m1<1>UD         0x00000000UD                    { align1 nomask };
""" + RT_WRITE


# Mask stack depth: n nested IFFs taken by channels 0-3; after every ENDIF
# g25 += 1 (channels 0-3 n times, channels 4-7 once); the innermost body
# g24 += 1 (channels 0-3); after the outermost ENDIF g26 = 1 for all.  The
# driver refuses more than 16 levels.  Jump counts as in tests/eu
# flow-nest-iff-16 (to the instruction after the matching ENDIF).
def iff_kernel(n):
    lines = [LANES,
             "mov(8)          g24<1>UD        0x00000000UD                    { align1 };\n",
             "mov(8)          g25<1>UD        0x00000000UD                    { align1 };\n",
             "mov(8)          g26<1>UD        0x00000000UD                    { align1 };\n",
             "cmp.l.f0.0(8)   null<1>D        g21<8,8,1>D     4D              { align1 };\n"]
    # Positions relative to the first IFF (index 1..n), body at n+1, the
    # ENDIF of level L at n+2+2(n-L), followed by the g25 add.
    for L in range(1, n + 1):
        endif = n + 2 + 2 * (n - L)
        lines.append("(+f0.0) iff(8)  Jump: %d                                         { align1 switch };\n"
                     % (endif + 1 - L))
    lines.append("add(8)          g24<1>D         g24<8,8,1>D     1D              { align1 };\n")
    for L in range(n, 0, -1):
        lines.append("endif(8)        Pop: 1                                          { align1 switch };\n")
        lines.append("add(8)          g25<1>D         g25<8,8,1>D     1D              { align1 };\n")
    lines.append("mov(8)          g26<1>UD        0x00000001UD                    { align1 };\n")
    lines.append(out("g24<8,8,1>UD", "g25<8,8,1>UD", "g26<8,8,1>UD", "0x%08xUD" % n))
    lines.append(RT_WRITE)
    return "".join(lines)


# n nested DO/WHILE, each run once (WHILE predicated on f0.0 = 0), as
# tests/eu flow-nest-loop-9.  The driver refuses more than 8 levels.
def loop_kernel(n):
    lines = [LANES,
             "mov(8)          g24<1>UD        0x00000000UD                    { align1 };\n",
             "mov(8)          g25<1>UD        0x00000000UD                    { align1 };\n",
             "mov(1)          f0.0<1>UW       0x0000UW                        { align1 nomask };\n"]
    lines += ["do(8)                                                           { align1 };\n"] * n
    lines.append("add(8)          g24<1>D         g24<8,8,1>D     1D              { align1 };\n")
    for k in range(1, n + 1):
        lines.append("(+f0.0) while(8) Jump: %d                                     { align1 };\n" % -(2 * k - 1))
    lines.append("mov(8)          g25<1>UD        0x00000001UD                    { align1 };\n")
    lines.append(out("g24<8,8,1>UD", "g25<8,8,1>UD", "g21<8,8,1>UD", "0x%08xUD" % n))
    lines.append(RT_WRITE)
    return "".join(lines)


for n in range(12, 18):
    name = "hw-k-iff%d" % n
    DOC[name] = "%d nested IFF (mask stack; the driver refuses more than 16)" % n
    K[name] = iff_kernel(n)
    if n > 16:
        RISK.add(name)
for n in (7, 8, 9):
    name = "hw-k-loop%d" % n
    DOC[name] = "%d nested DO/WHILE (loop mask stack; the driver refuses more than 8)" % n
    K[name] = loop_kernel(n)
    if n > 8:
        RISK.add(name)


def main(argv):
    if len(argv) >= 2 and argv[1] == "list":
        for k in K:
            print(k, "risk" if k in RISK else "-")
        return 0
    if len(argv) >= 3 and argv[1] == "gen":
        os.makedirs(argv[2], exist_ok=True)
        for k, src in K.items():
            with open(os.path.join(argv[2], k + ".asm"), "w", newline="\n") as f:
                f.write("// %s: %s (tests/hw/kernels.py)\n" % (k, DOC[k]))
                f.write(src)
        return 0
    print("usage: kernels.py gen <dir> | list")
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
