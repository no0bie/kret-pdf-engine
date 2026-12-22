#!/usr/bin/env python3
"""Floating-point semantics of rolled ``{ ... } if`` runs.

The PS compiler summarises consecutive equal conditional blocks into a
repeat register transition (bp_ps.c, build_repeat_if_info).  A transition is
only equivalent to the unrolled blocks if every operation keeps IEEE-754
behaviour, including the sign of zero and overflow to infinity.  These cases
pin the three rewrites that must not be enabled in summaries:

  * ``-(a + b)`` is not always ``(-a) + (-b)``: for a = b = +0 the left side
    is -0 and the right side +0.  The sign of zero is observed with ``exp``
    (pow(-0, -3) = -inf clamps to 0, pow(+0, -3) = +inf clamps to 1).
  * overflow of ``a - b`` to +-inf must keep the same sign in base and
    rolled form; the same loop starts with +0 and -0 and overflows.
  * decimal spellings that the fast number parser rounds one ULP apart
    (``0.85`` versus ``.8500``) are distinct constants: a loop summary may
    only merge blocks whose constants are bit-identical.

Usage: python3 tests/ps_loop_semantics.py [LIB]
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from int_shade import shading_pdf, compare_rgba  # noqa: E402
from thin_fill import Engine, Report  # noqa: E402


def signed_zero_program():
    body = "2 copy sub neg 3 -1 roll pop"
    cond = "2 copy dup mul exch dup mul add 1000 lt"
    blocks = "\n".join(["%s { %s } if" % (cond, body)] * 6)
    return "{ cvi exch cvi exch\n%s\nexch pop -3 exp }" % blocks


def overflow_program():
    body = "2 copy sub neg 3 -1 roll pop"
    blocks = "\n".join(["1 0 gt { %s } if" % body] * 6)
    return ("{ cvi exch cvi exch pop dup 1e308 mul exch -1e308 mul\n"
            "%s\nexch pop -3 exp }" % blocks)


def near_constant_program():
    return ("{ cvi exch cvi exch pop dup 100 div\n"
            "dup 0.85 eq { 0.05 add } if\n"
            "dup .8500 eq { 0.05 add } if\n"
            "exch pop }")


def gray_bytes(rows, w, h):
    out = bytearray()
    for y in range(h):
        out.extend(bytes([rows[y]]) * w)
    return bytes(out)


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        lib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build",
                           "libkret_pdf_engine.so")
    if not os.path.exists(lib):
        print("usage: ps_loop_semantics.py [LIB]  (or set KRET_PDF_LIB)", file=sys.stderr)
        return 2
    engine = Engine(lib)
    rep = Report()
    print("ps_loop_semantics: %s" % lib)

    # Six identical blocks roll into one repeat transition over six copies.
    # Rows start from b = 3, 2, 1, 0.  The zero row must stay -0 (pow -> -inf
    # -> 0), not become +0 (+inf -> 1 -> 255).
    pdf = shading_pdf(16, 4, signed_zero_program())
    raw = engine.render_memory(pdf, 16, 4, num_threads=1)
    want = bytearray()
    for y, value in enumerate([9, 32, 255, 0]):
        want.extend([value] * 16)
    compare_rgba(raw, bytes(want), "signed zero survives rolled -(a - b)", rep)

    # Columns hold a = +x*1e308 and b = -x*1e308: x >= 1 overflows every
    # subtraction to -inf, x = 0 carries the signed-zero corner.  Both must
    # match the unrolled bytecode: all four columns render 0.
    pdf = shading_pdf(4, 2, overflow_program())
    raw = engine.render_memory(pdf, 4, 2, num_threads=1)
    compare_rgba(raw, bytes(8), "overflow and signed zero clamp identically", rep)

    # 85/100 rounds to the double of 0.85.  The first block adds 0.05 there;
    # the second block compares against the next double (.8500) and does not.
    # Merging the two constants would use one of them twice and change the
    # pixel at x = 85 from 230 to 217 (or 242 for the other direction).
    w, h = 100, 2
    pdf = shading_pdf(w, h, near_constant_program())
    raw = engine.render_memory(pdf, w, h, num_threads=1)
    want = bytearray()
    for _y in range(h):
        for x in range(w):
            b = x / 100.0
            if b == 0.85:
                b = b + 0.05
            want.append(max(0, min(255, int(b * 255.0 + 0.5))))
    compare_rgba(raw, bytes(want), "0.85 and .8500 stay distinct constants", rep)

    print("%d checks passed, %d failed" % (rep.passed, rep.failed))
    if rep.failed:
        for label, detail in rep.failures:
            print("FAIL %s: %s" % (label, detail))
    return 1 if rep.failed else 0


if __name__ == "__main__":
    sys.exit(main())
