#!/usr/bin/env python3
"""Randomised differential checks for the integer-recurrence shading path.

The PS compiler folds unrolled integer recurrences of the form

    a, b = b, (a + b*b + bias) % d          (quadratic step)
    a, b = b, (a + k*b + bias) % d          (linear step, 0 <= k < d)

into ps_int_shade_row().  Every program is rendered and compared byte for
byte against an exact Python integer model of the same recurrence, across
all bytecode templates, small and large divisors, lazy/non-lazy boundaries,
odd widths and mixed step sequences.  A seeded random cohort then checks
arbitrary mixtures of the two step kinds.

Usage: python3 tests/int_shade_rand.py [LIB]
       KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/int_shade_rand.py
"""
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from int_shade import shading_pdf, compare_rgba  # noqa: E402
from thin_fill import Engine, Report  # noqa: E402

TPL_Q = [
    "dup dup mul {b} add 3 2 roll add {d} mod",
    "dup dup mul {b} exch add 3 2 roll add {d} mod",
    "dup dup mul {b} add 3 -1 roll add {d} mod",
    "dup dup exch mul {b} add 3 2 roll add {d} mod",
    "dup 1 copy mul {b} add 3 2 roll add {d} mod",
]
TPL_L = [
    "dup {k} mul {b} add 3 2 roll add {d} mod",
    "dup {k} exch mul {b} add 3 2 roll add {d} mod",
    "dup {k} mul {b} add 3 -1 roll add {d} mod",
]


def program_for(steps, d, which):
    """steps: list of (kind, k, bias, template_index), kind is 'q' or 'l'."""
    lines = ["{ cvi exch cvi exch"]
    for kind, k, bias, tpl in steps:
        template = TPL_Q[tpl] if kind == "q" else TPL_L[tpl]
        lines.append(template.format(k=k, b=bias, d=d))
    lines.append(("pop" if which == "a" else "exch pop") + " %d div }" % (d - 1))
    return "\n".join(lines)


def expected_bytes(w, h, steps, d, which):
    out = bytearray()
    for y in range(h):
        for x in range(w):
            a, b = x, h - 1 - y
            for kind, k, bias, _tpl in steps:
                if kind == "q":
                    a, b = b, (a + b * b + bias) % d
                else:
                    a, b = b, (a + k * b + bias) % d
            v = (a if which == "a" else b) / (d - 1)
            out.append(max(0, min(255, int(v * 255.0 + 0.5))))
    return bytes(out)


def run_case(engine, rep, label, w, h, steps, d, which, parallel=False):
    pdf = shading_pdf(w, h, program_for(steps, d, which))
    want = expected_bytes(w, h, steps, d, which)
    serial = engine.render_memory(pdf, w, h, num_threads=1)
    compare_rgba(serial, want, label, rep)
    if parallel:
        other = engine.render_memory(pdf, w, h, num_threads=4)
        rep.check(other == serial, label + ", threads=4 byte-identical",
                  "parallel render differs from serial" if other != serial
                  else "%d bytes identical" % len(serial))


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        lib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build",
                           "libkret_pdf_engine.so")
    if not os.path.exists(lib):
        print("usage: int_shade_rand.py [LIB]  (or set KRET_PDF_LIB)", file=sys.stderr)
        return 2
    engine = Engine(lib)
    rep = Report()
    print("int_shade_rand: %s" % lib)

    # Every quadratic and linear bytecode template, not just the canonical one.
    d = 3613
    for tpl in range(len(TPL_Q)):
        steps = [("q", 0, (i * 977 + tpl * 61 + 3) % d, tpl) for i in range(19)]
        run_case(engine, rep, "quadratic template %d" % tpl, 37, 3, steps, d, "b", True)
    for tpl in range(len(TPL_L)):
        steps = [("l", (i * 211 + tpl * 37 + 1) % d, (i * 137 + 59) % d, tpl)
                 for i in range(19)]
        run_case(engine, rep, "linear template %d" % tpl, 37, 3, steps, d, "a", True)

    # Fixed corners: coefficients 0, 1, d-1; extreme biases; step counts on
    # both sides of the lazy thresholds and the largest accepted divisor.
    corners = [
        ("linear k=0", 41, 3, 17, 3613, "a", lambda i: ("l", 0, (i * 53) % 3613, i % 3)),
        ("linear k=1", 41, 3, 17, 3613, "b", lambda i: ("l", 1, (i * 53 + 7) % 3613, i % 3)),
        ("linear k=d-1", 41, 3, 17, 997, "a", lambda i: ("l", 996, (i * 131) % 997, i % 3)),
        ("linear max divisor", 43, 3, 17, 32768, "b", lambda i: ("l", 32767 - i, 32767, i % 3)),
        ("linear step 16", 40, 2, 16, 4093, "a", lambda i: ("l", (i * 7 + 1) % 4093, i, i % 3)),
        ("linear step 17", 40, 2, 17, 4093, "b", lambda i: ("l", (i * 7 + 1) % 4093, i, i % 3)),
        ("linear step 24", 41, 3, 24, 1009, "a", lambda i: ("l", (i * 13) % 1009, 1008, i % 3)),
        ("linear step 25", 39, 3, 25, 1009, "b", lambda i: ("l", (i * 13) % 1009, 1008, i % 3)),
        ("linear step 101", 45, 33, 101, 4093, "a", lambda i: ("l", (i * 29) % 4093, (i * 17) % 4093, i % 3)),
        ("mixed lazy 16", 43, 2, 16, 257, "a",
         lambda i: ("q", 0, (i * 31) % 257, i % 5) if i % 2 else ("l", (i * 11) % 257, i * 3 % 257, i % 3)),
        ("mixed lazy 17", 42, 2, 17, 257, "b",
         lambda i: ("q", 0, (i * 31) % 257, i % 5) if i % 2 else ("l", (i * 11) % 257, i * 3 % 257, i % 3)),
        ("mixed minimal divisor", 41, 3, 18, 2, "a",
         lambda i: ("q", 0, i % 2, i % 5) if i % 2 else ("l", i % 2, i % 2, i % 3)),
        ("mixed max divisor, large width", 32768, 1, 16, 32768, "a",
         lambda i: ("l", (i * 1777 + 3) % 32768, (i * 911 + 7) % 32768, i % 3)),
    ]
    for label, w, h, n, dd, which, mk in corners:
        steps = [mk(i) for i in range(n)]
        run_case(engine, rep, label, w, h, steps, dd, which, True)

    # Seeded randomised mixtures: arbitrary divisors, widths, heights, step
    # counts and both kinds in one recurrence.
    rng = random.Random(20261222)
    divisors = [2, 3, 5, 7, 13, 101, 257, 997, 3613, 10007, 23169, 32749, 32768]
    for ci in range(48):
        dd = rng.choice(divisors)
        n = rng.choice([1, 2, 3, 15, 16, 17, 18, 23, 24, 25, 31, 32, 33, 47, 64, 65, 100, 101])
        mode = rng.choice(["mix", "mix", "q", "l"])
        w = rng.choice([1, 2, 3, 7, 13, 17, 31, 32, 33, 47, 63, 64, 65, 79, 96])
        h = rng.choice([1, 2, 3, 4, 5])
        which = rng.choice(["a", "b"])
        steps = []
        for i in range(n):
            quad = (mode == "q") or (mode == "mix" and rng.random() < 0.5)
            bias = rng.randrange(dd)
            if quad:
                steps.append(("q", 0, bias, rng.randrange(len(TPL_Q))))
            else:
                k = rng.choice([0, 1, dd - 1]) if i < 2 else rng.randrange(dd)
                steps.append(("l", k, bias, rng.randrange(len(TPL_L))))
        run_case(engine, rep, "random %d (d=%d n=%d %s %dx%d)" % (ci, dd, n, mode, w, h),
                 w, h, steps, dd, which, ci % 8 == 0)

    print("%d checks passed, %d failed" % (rep.passed, rep.failed))
    return 1 if rep.failed else 0


if __name__ == "__main__":
    sys.exit(main())
