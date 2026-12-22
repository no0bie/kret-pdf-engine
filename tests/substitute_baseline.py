#!/usr/bin/env python3
"""Substitute-font glyphs must be anchored at floor(baseline), like Poppler.

Usage: python3 tests/substitute_baseline.py [build/libkret_pdf_engine.so]
"""
import os
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from clip_fast_aa import render_replay
from thin_fill import Engine, Report

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_LIB = os.path.join(ROOT, "build", "libkret_pdf_engine.so")
rep = Report()
PAGE_W, PAGE_H = 100, 60


def make_text_pdf(content):
    objs = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] "
        b"/Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>" % (PAGE_W, PAGE_H),
        b"<< /Length %d >>\nstream\n" % len(content) + content.encode("ascii") + b"\nendstream",
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
    ]
    out = bytearray(b"%PDF-1.4\n")
    offsets = [0]
    for n, obj in enumerate(objs, 1):
        offsets.append(len(out))
        out += b"%d 0 obj\n" % n + obj + b"\nendobj\n"
    xref = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)
    for off in offsets[1:]:
        out += b"%010d 00000 n \n" % off
    out += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objs) + 1, xref)
    return bytes(out)


PDF = make_text_pdf(
    "BT /F1 10 Tf 1 0 0 1 10 20.2 Tm (H) Tj ET\n"
    "BT /F1 10 Tf 1 0 0 1 30 19.8 Tm (H) Tj ET\n"
)


def top_row(raw, x0, x1):
    for y in range(PAGE_H):
        for x in range(x0, x1):
            if raw[(y * PAGE_W + x) * 4] < 250:
                return y
    return None


def check(name, raw):
    # Top-of-page baselines are 39.8 and 40.2: same nearest integer, different floor.
    a = top_row(raw, 10, 20)
    b = top_row(raw, 30, 40)
    rep.check(a is not None and b is not None, f"substitute text rendered [{name}]")
    if a is None or b is None:
        return
    rep.check(b == a + 1, f"baseline floor moves lower baseline one row [{name}] (tops {a}, {b})")


lib = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_LIB
eng = Engine(lib)
check("fresh", eng.render_memory(PDF, PAGE_W, PAGE_H, 1))
check("replay", render_replay(eng, PDF, PAGE_W, PAGE_H))
print("%d checks passed, %d failed" % (rep.passed, rep.failed))
if rep.failed:
    sys.exit(1)
