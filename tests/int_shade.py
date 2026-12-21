#!/usr/bin/env python3
"""Focused checks for the integer-recurrence shading fast path.

A Type 4 function with an unrolled quadratic recurrence
``a, b = b, (a + b*b + bias) % d`` is recognised by the PS compiler and
rendered by ps_int_shade_row() (src/bp_int_shade.h).  The scalar, NEON,
AVX2 and SSE2 implementations must all return the exact recurrence value
for every pixel, including lanes past a vector block, odd step counts,
the non-lazy fallback and parallel rendering.

Usage: python3 tests/int_shade.py [LIB]
       KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/int_shade.py
"""
import os
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from thin_fill import Engine, Report  # noqa: E402


def shading_pdf(w, h, program):
    """One DeviceGray axial-free Type 1 shading over [0 w] x [0 h]."""
    fn = zlib.compress(program.encode("ascii"))
    content = zlib.compress(b"q /Sh sh Q")
    objs = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] "
         "/Resources << /Shading << /Sh 6 0 R >> >> /Contents 5 0 R >>"
         % (w, h)).encode("ascii"),
        ("<< /FunctionType 4 /Domain [0 %d 0 %d] /Range [0 1] "
         "/Filter /FlateDecode /Length %d >>\nstream\n" % (w, h, len(fn))).encode("ascii")
        + fn + b"\nendstream",
        ("<< /Filter /FlateDecode /Length %d >>\nstream\n" % len(content)).encode("ascii")
        + content + b"\nendstream",
        ("<< /ShadingType 1 /ColorSpace /DeviceGray /Domain [0 %d 0 %d] "
         "/Function 4 0 R >>" % (w, h)).encode("ascii"),
    ]
    pdf = bytearray(b"%PDF-1.7\n")
    offsets = []
    for number, body in enumerate(objs, 1):
        offsets.append(len(pdf))
        pdf += ("%d 0 obj\n" % number).encode("ascii") + body + b"\nendobj\n"
    xref = len(pdf)
    pdf += ("xref\n0 %d\n" % (len(objs) + 1)).encode("ascii") + b"0000000000 65535 f \n"
    for offset in offsets:
        pdf += ("%010d 00000 n \n" % offset).encode("ascii")
    pdf += ("trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objs) + 1, xref)).encode("ascii")
    return bytes(pdf)


def recurrence_program(biases, d, which):
    """The same bytecode shapes the PS compiler folds into a recurrence."""
    lines = ["{ cvi exch cvi exch"]
    for bias in biases:
        lines.append("dup dup mul %d add 3 2 roll add %d mod" % (bias, d))
    lines.append(("pop" if which == "a" else "exch pop") + " %d div }" % (d - 1))
    return "\n".join(lines)


def expected_bytes(w, h, biases, d, which):
    out = bytearray()
    for y in range(h):
        for x in range(w):
            a, b = x, h - 1 - y
            for bias in biases:
                a, b = b, (a + b * b + bias) % d
            v = (a if which == "a" else b) / (d - 1)
            out.append(max(0, min(255, int(v * 255.0 + 0.5))))
    return bytes(out)


def compare_rgba(raw, want, label, rep):
    bad = None
    for i, value in enumerate(want):
        o = i * 4
        if raw[o] != value or raw[o + 1] != value or raw[o + 2] != value or raw[o + 3] != 255:
            bad = (i, tuple(raw[o:o + 4]), (value, value, value, 255))
            break
    rep.check(bad is None, label, "pixel %d = %s, want %s" % bad if bad else
              "%d pixels exact" % len(want))


def main():
    lib = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KRET_PDF_LIB")
    if not lib:
        lib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build",
                           "libkret_pdf_engine.so")
    if not os.path.exists(lib):
        print("usage: int_shade.py [LIB]  (or set KRET_PDF_LIB)", file=sys.stderr)
        return 2
    engine = Engine(lib)
    rep = Report()
    print("int_shade: %s" % lib)

    # (label, width, height, steps, divisor, output residue, non_lazy_bias)
    cases = [
        ("lazy 17 steps, single pixel", 1, 1, 17, 4093, "a", False),
        ("lazy 18 steps, partial block", 13, 5, 18, 4093, "b", False),
        ("lazy 24 steps, vector tail", 41, 3, 24, 4093, "a", False),
        ("lazy 25 steps, partial width", 39, 3, 25, 1009, "b", False),
        ("lazy 51 steps, odd tail", 45, 3, 51, 257, "a", False),
        ("lazy 100 steps, full block", 40, 5, 100, 4093, "b", False),
        ("lazy 101 steps, parallel rows", 45, 33, 101, 4093, "a", False),
        ("non-lazy bias >= divisor", 43, 3, 33, 4093, "a", True),
        ("non-lazy small divisor", 45, 3, 25, 257, "b", True),
        # Division and lazy cut-off edges: smallest divisors, the largest
        # divisor the PS compiler accepts, both sides of the lazy bound and
        # initial coordinates near the 32768 shading coordinate limit.
        ("lazy 16 steps, divisor 2", 41, 3, 16, 2, "a", False),
        ("lazy 17 steps, divisor 3", 43, 2, 17, 3, "b", False),
        ("lazy 16 steps, last lazy divisor", 40, 2, 16, 23169, "a", False),
        ("non-lazy 16 steps, divisor 2 excess bias", 41, 2, 16, 2, "b", True),
        ("non-lazy 17 steps, max divisor 32768", 43, 3, 17, 32768, "b", True),
        ("lazy 16 steps, large x coordinates", 32768, 1, 16, 4093, "a", False),
        ("lazy 17 steps, large y coordinates", 1, 32768, 17, 257, "b", False),
        ("non-lazy 16 steps, max divisor, large coordinates", 32768, 1, 16, 32768, "a", True),
    ]
    for label, w, h, steps, d, which, non_lazy in cases:
        biases = [(i * 1777 + 2964) % d for i in range(steps)]
        if non_lazy:
            biases = [bias + d for bias in biases]
        pdf = shading_pdf(w, h, recurrence_program(biases, d, which))
        want = expected_bytes(w, h, biases, d, which)
        serial = engine.render_memory(pdf, w, h, num_threads=1)
        compare_rgba(serial, want, label, rep)
        parallel = engine.render_memory(pdf, w, h, num_threads=4)
        rep.check(parallel == serial, label + ", threads=4 byte-identical",
                  "parallel render differs from serial" if parallel != serial else
                  "%d bytes identical" % len(serial))

    # Maximum bias accepted by PUSH_NUM, which always disables the lazy path
    # whenever divisor <= 32768.
    explicit = [
        ("non-lazy 16 steps, max bias 65535", 41, 2, 4093, "a", [65535] * 16),
        ("non-lazy 17 steps, mixed max bias", 43, 3, 257, "b",
         [65535 if i % 2 else i for i in range(17)]),
    ]
    for label, w, h, d, which, biases in explicit:
        pdf = shading_pdf(w, h, recurrence_program(biases, d, which))
        want = expected_bytes(w, h, biases, d, which)
        serial = engine.render_memory(pdf, w, h, num_threads=1)
        compare_rgba(serial, want, label, rep)
        parallel = engine.render_memory(pdf, w, h, num_threads=4)
        rep.check(parallel == serial, label + ", threads=4 byte-identical",
                  "parallel render differs from serial" if parallel != serial else
                  "%d bytes identical" % len(serial))

    print("%d checks passed, %d failed" % (rep.passed, rep.failed))
    return 1 if rep.failed else 0


if __name__ == "__main__":
    sys.exit(main())
