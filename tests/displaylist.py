#!/usr/bin/env python3
"""Display-list module and renderer-wiring tests (bp_dlist.c / bp_dlist.h).

Usage:
    python3 tests/displaylist.py [--lib LIB] [--corpus] [--keep]

Without --lib the module is tested on its own: this script compiles
src/bp_dlist.c into a temporary shared object and drives every public entry
point through ctypes.  Checks cover the admission state machine (FIRST,
ADMIT, REPLAY, REJECTED, DISABLED), exact bounded accounting, page-size
rejection, the 64-page cap, LRU eviction, the 128-marker negative cap,
pinning/trim/release lifetime, the slot helpers, and concurrent use.

The strict parser is checked against a Python mirror of the renderer's
streaming tokenizer: number bits (integer/digit-limit/frac/inv_pow10/exponent),
literal strings (escapes, octal, EOL normalisation, nesting, line
continuation), hex strings (whitespace, odd nibble), #xx names, TJ element
order and adjustments, dash arrays and empty arrays, every whitelisted
vector/text/marked-content operator and its operand shape, and the case of
explicit quoted text operators.  A table of unsupported constructs (inline
images, XObjects, shadings, dictionaries, procedure braces, malformed tokens,
wrong arity, over-long operand runs) must reject the whole page with the
unsupported reason and leave only a negative marker.

With --lib LIB (or KRET_PDF_LIB) and a wired bp_render.c, an integration
section compiles a tiny bridge that reads doc->dlist stats and renders
generated vector+text PDFs through the public API.  Each page is rendered at
a sequence of unique zoom/pan viewports by a warmed document (expecting
display-list hits after admission) and by a fresh oracle document (first
sight of every viewport, so the normal content-stream path).  Outputs must be
byte-identical at every viewport; an unsupported page must be marked rejected
and never hit.  --corpus adds real manual pages from KRET_PDF_CORPUS /
--corpus DIR using the same warm-oracle comparison.  If the bridge cannot be
built (engine not wired yet), the integration section reports SKIP and the
module checks still decide the exit code.

Exit codes: 0 all selected checks passed, 1 a check failed, 2 setup error.
"""
from __future__ import annotations

import argparse
import ctypes as C
import hashlib
import json
import math
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
DEFAULT_CORPUS = (
    "/tmp/kret-no0bie/-home-no0bie-.kret-projects-bestpdf/"
    "e70fea9b-71ae-40d8-b0d5-a6090342252a/corpus"
)

K_NUMS, K_NAME, K_STR, K_TJ, K_DASH = 0, 1, 2, 8, 9
TJ_STR_BIT = 0x80000000
REPLAY, FIRST, ADMIT, REJECTED, DISABLED = 0, 1, 2, 3, 4

MIB = 1024 * 1024


# --------------------------------------------------------------------------
# ctypes bindings to the display-list module
# --------------------------------------------------------------------------

class Cmd(C.Structure):
    _fields_ = [
        ("op_code", C.c_uint32), ("arg_off", C.c_uint32), ("str_off", C.c_uint32),
        ("str_len", C.c_uint16), ("n_args", C.c_uint8), ("kind", C.c_uint8),
    ]


class TjElem(C.Structure):
    _fields_ = [("num", C.c_double), ("str_off", C.c_uint32), ("str_len_flag", C.c_uint32)]


class Stats(C.Structure):
    _fields_ = [(name, C.c_size_t) for name in (
        "budget_bytes", "charged_bytes", "entries", "rejected")] + [
        (name, C.c_uint64) for name in (
            "hits", "misses", "first_seen", "admit_requests", "rejected_hits",
            "builds", "build_unsupported", "build_too_large", "build_nomem",
            "evictions", "trims")]


class Dlist:
    def __init__(self, so_path: Path):
        L = C.CDLL(str(so_path))
        self.L = L
        L.bp_dlist_budget.restype = C.c_size_t
        L.bp_dlist_budget.argtypes = [C.c_size_t]
        L.bp_dlist_max_page_bytes.restype = C.c_size_t
        L.bp_dlist_max_page_bytes.argtypes = [C.c_size_t]
        L.bp_dlist_create.restype = C.c_void_p
        L.bp_dlist_create.argtypes = [C.c_size_t]
        L.bp_dlist_destroy.argtypes = [C.c_void_p]
        L.bp_dlist_trim.argtypes = [C.c_void_p]
        L.bp_dlist_get_stats.argtypes = [C.c_void_p, C.POINTER(Stats)]
        L.bp_dlist_prepare.restype = C.c_int
        L.bp_dlist_prepare.argtypes = [C.c_void_p, C.c_int, C.POINTER(C.c_void_p)]
        L.bp_dlist_admit.restype = C.c_int
        L.bp_dlist_admit.argtypes = [C.c_void_p, C.c_int, C.c_char_p, C.c_size_t,
                                     C.POINTER(C.c_void_p)]
        L.bp_dlist_page_release.argtypes = [C.c_void_p]
        L.bp_dlist_page_commands.restype = C.POINTER(Cmd)
        L.bp_dlist_page_commands.argtypes = [C.c_void_p, C.POINTER(C.c_size_t)]
        L.bp_dlist_page_nums.restype = C.POINTER(C.c_double)
        L.bp_dlist_page_nums.argtypes = [C.c_void_p, C.POINTER(C.c_size_t)]
        L.bp_dlist_page_strings.restype = C.POINTER(C.c_uint8)
        L.bp_dlist_page_strings.argtypes = [C.c_void_p, C.POINTER(C.c_size_t)]
        L.bp_dlist_page_tj.restype = C.POINTER(TjElem)
        L.bp_dlist_page_tj.argtypes = [C.c_void_p, C.POINTER(C.c_size_t)]
        L.bp_dlist_page_index.restype = C.c_int
        L.bp_dlist_page_index.argtypes = [C.c_void_p]
        L.bp_dlist_page_bytes.restype = C.c_size_t
        L.bp_dlist_page_bytes.argtypes = [C.c_void_p]
        self.has_slot = hasattr(L, "bp_dlist_slot_acquire")
        if self.has_slot:
            L.bp_dlist_slot_acquire.restype = C.c_void_p
            L.bp_dlist_slot_acquire.argtypes = [C.POINTER(C.c_void_p), C.c_size_t]
            L.bp_dlist_trim_slot.argtypes = [C.POINTER(C.c_void_p)]
            L.bp_dlist_destroy_slot.argtypes = [C.POINTER(C.c_void_p)]

    # -- thin helpers ------------------------------------------------------
    def create(self, budget: int):
        return self.L.bp_dlist_create(budget)

    def stats(self, dl) -> Stats:
        s = Stats()
        self.L.bp_dlist_get_stats(dl, C.byref(s))
        return s

    def prepare(self, dl, page_idx: int):
        p = C.c_void_p()
        rc = self.L.bp_dlist_prepare(dl, page_idx, C.byref(p))
        return rc, p.value

    def admit(self, dl, page_idx: int, data: bytes):
        p = C.c_void_p()
        rc = self.L.bp_dlist_admit(dl, page_idx, data, len(data), C.byref(p))
        return rc, p.value

    def release(self, page):
        if page:
            self.L.bp_dlist_page_release(page)

    def dump(self, page) -> dict:
        """Read a pinned page into plain Python data (commands, pools)."""
        L = self.L
        cn, nn, sn, tn = (C.c_size_t() for _ in range(4))
        pc = L.bp_dlist_page_commands(page, C.byref(cn))
        pn = L.bp_dlist_page_nums(page, C.byref(nn))
        ps = L.bp_dlist_page_strings(page, C.byref(sn))
        pt = L.bp_dlist_page_tj(page, C.byref(tn))
        nums = [pn[i] for i in range(nn.value)] if nn.value else []
        strs = C.string_at(ps, sn.value) if sn.value else b""
        tjs = []
        for i in range(tn.value):
            e = pt[i]
            if e.str_len_flag & TJ_STR_BIT:
                ln = e.str_len_flag & ~TJ_STR_BIT
                tjs.append(("s", strs[e.str_off:e.str_off + ln]))
            else:
                tjs.append(("n", e.num))
        cmds = []
        for i in range(cn.value):
            c = pc[i]
            raw = bytes((c.op_code & 255, (c.op_code >> 8) & 255, (c.op_code >> 16) & 255))
            op = raw.rstrip(b"\0").decode("latin1")
            d = {"op": op, "kind": c.kind, "args": [], "str": b"", "tj": []}
            if c.kind == K_NUMS:
                d["args"] = nums[c.arg_off:c.arg_off + c.n_args]
            elif c.kind in (K_NAME, K_STR):
                d["str"] = strs[c.str_off:c.str_off + c.str_len]
                d["args"] = nums[c.arg_off:c.arg_off + c.n_args]
            elif c.kind == K_DASH:
                d["args"] = nums[c.arg_off:c.arg_off + c.n_args]
            elif c.kind == K_TJ:
                d["tj"] = tjs[c.arg_off:c.arg_off + c.str_len]
            cmds.append(d)
        return {
            "index": L.bp_dlist_page_index(page), "bytes": L.bp_dlist_page_bytes(page),
            "cmds": cmds, "nums": nums, "strs": strs, "tjs": tjs,
        }


# --------------------------------------------------------------------------
# Small assertion helpers
# --------------------------------------------------------------------------

def expect(cond, msg):
    if not cond:
        raise AssertionError(msg)


def bits(x: float) -> bytes:
    return struct.pack("<d", x)


def parse_once(lib: Dlist, stream: bytes, budget: int = MIB, idx: int = 0) -> dict:
    """FIRST -> ADMIT -> admit(REPLAY) -> dump -> release on a fresh cache."""
    dl = lib.create(budget)
    expect(bool(dl), "create failed")
    try:
        rc, p = lib.prepare(dl, idx)
        expect(rc == FIRST and p is None, f"expected FIRST, got {rc}")
        rc, p = lib.prepare(dl, idx)
        expect(rc == ADMIT and p is None, f"expected ADMIT, got {rc}")
        rc, page = lib.admit(dl, idx, stream)
        expect(rc == REPLAY and bool(page), f"expected REPLAY, got {rc}")
        d = lib.dump(page)
        expect(d["index"] == idx, "page index mismatch")
        s = lib.stats(dl)
        expect(s.entries == 1 and s.builds == 1 and s.charged_bytes <= s.budget_bytes,
               f"bad accounting after admit: {s.entries} {s.charged_bytes}/{s.budget_bytes}")
        lib.release(page)
        rc, p = lib.prepare(dl, idx)
        expect(rc == REPLAY and bool(p), "expected cached REPLAY")
        lib.release(p)
        s2 = lib.stats(dl)
        expect(s2.hits == 1, "hit not counted")
        return d
    finally:
        lib.L.bp_dlist_destroy(dl)


def reject_case(lib: Dlist, stream: bytes, why: str, budget: int = MIB, unsupported: bool = True):
    dl = lib.create(budget)
    expect(bool(dl), "create failed")
    try:
        rc, p = lib.prepare(dl, 0)
        expect(rc == FIRST, f"{why}: expected FIRST, got {rc}")
        rc, p = lib.prepare(dl, 0)
        expect(rc == ADMIT, f"{why}: expected ADMIT, got {rc}")
        rc, page = lib.admit(dl, 0, stream)
        expect(rc == REJECTED and page is None, f"{why}: expected REJECTED, got {rc}")
        s = lib.stats(dl)
        if unsupported:
            expect(s.build_unsupported == 1, f"{why}: build_unsupported={s.build_unsupported}")
        expect(s.build_too_large == 0 and s.build_nomem == 0,
               f"{why}: wrong reject reason too_large={s.build_too_large} nomem={s.build_nomem}")
        expect(s.entries == 0 and s.rejected == 1 and s.charged_bytes == 0 and s.builds == 0,
               f"{why}: leaked storage or entry")
        rc, p = lib.prepare(dl, 0)
        expect(rc == REJECTED and p is None, f"{why}: marker did not stick ({rc})")
        s2 = lib.stats(dl)
        expect(s2.rejected_hits == 1 and s2.hits == 0 and s2.builds == 0,
               f"{why}: rejected hit accounting")
        expect(s2.admit_requests == 1, f"{why}: rejected page asked to admit again")
    finally:
        lib.L.bp_dlist_destroy(dl)


# --------------------------------------------------------------------------
# Module tests: bounds and cache behaviour
# --------------------------------------------------------------------------

def test_budget_and_limits(lib: Dlist):
    L = lib.L
    cases = [(0, 32 * MIB), (1, 0), (191 * MIB - 1, 0), (191 * MIB, 0),
             (192 * MIB, 16 * MIB), (512 * MIB - 1, 16 * MIB), (512 * MIB, 32 * MIB),
             (2048 * MIB - 1, 32 * MIB), (2048 * MIB, 64 * MIB), (1 << 40, 64 * MIB)]
    for mem, want in cases:
        got = L.bp_dlist_budget(mem)
        expect(got == want, f"budget({mem})={got} want {want}")
    expect(L.bp_dlist_max_page_bytes(64 * MIB) == 16 * MIB, "16 MiB page cap missing")
    expect(L.bp_dlist_max_page_bytes(16 * MIB) == 8 * MIB, "half-budget page cap missing")
    expect(L.bp_dlist_max_page_bytes(2 * MIB) == 1 * MIB, "small-budget page cap")
    expect(not L.bp_dlist_create(0), "create(0) must return NULL")
    expect(not lib.prepare(None, 0)[0] == FIRST, "prepare(NULL) not disabled")
    dl = lib.create(MIB)
    try:
        page_ptr = C.c_void_p()
        expect(L.bp_dlist_prepare(dl, -1, C.byref(page_ptr)) == DISABLED, "negative index not disabled")
        expect(L.bp_dlist_prepare(dl, 0, None) == DISABLED, "NULL out_page not disabled")
        expect(L.bp_dlist_admit(None, 0, b"q", 1, C.byref(page_ptr)) == DISABLED, "admit(NULL) not disabled")
        expect(L.bp_dlist_admit(dl, -1, b"q", 1, C.byref(page_ptr)) == DISABLED, "admit(-1) not disabled")
        expect(L.bp_dlist_admit(dl, 0, None, 6, C.byref(page_ptr)) == DISABLED, "admit(NULL stream,len>0) not disabled")
        expect(L.bp_dlist_admit(dl, 0, b"q", 1, None) == DISABLED, "admit(NULL out_page) not disabled")
        s = lib.stats(dl)
        expect(s.entries == 0 and s.rejected == 0 and s.builds == 0 and s.misses == 0,
               "disabled calls changed cache state")
    finally:
        L.bp_dlist_destroy(dl)
    L.bp_dlist_destroy(None)
    L.bp_dlist_trim(None)
    L.bp_dlist_page_release(None)


def test_admission_protocol(lib: Dlist):
    dl = lib.create(4 * MIB)
    try:
        rc, p = lib.prepare(dl, 3)
        expect(rc == FIRST and p is None, "first sight")
        s = lib.stats(dl)
        expect(s.first_seen == 1 and s.misses == 1 and s.entries == 0, "first-sight stats")
        rc, p = lib.prepare(dl, 3)
        expect(rc == ADMIT and p is None, "second sight should request admit")
        rc, page = lib.admit(dl, 3, b"q 1 0 0 1 5 6 cm Q")
        expect(rc == REPLAY and page, "admit should succeed")
        s = lib.stats(dl)
        expect(s.builds == 1 and s.entries == 1 and s.charged_bytes > 0, "admit accounting")
        expect(s.admit_requests == 1 and s.first_seen == 1 and s.misses == 2, "admit stats")
        rc, hit = lib.prepare(dl, 3)
        expect(rc == REPLAY and hit == page, "cached page should replay and be shared")
        expect(lib.stats(dl).hits == 1, "hit accounting")
        lib.release(hit)
        lib.release(page)
        # unsupported page becomes a negative marker
        rc, p = lib.prepare(dl, 4)
        expect(rc == FIRST, "site 4 first")
        rc, p = lib.prepare(dl, 4)
        expect(rc == ADMIT, "site 4 admit")
        rc, p = lib.admit(dl, 4, b"q /Im1 Do Q")
        expect(rc == REJECTED and p is None, "Do must reject")
        s = lib.stats(dl)
        expect(s.entries == 1 and s.rejected == 1 and s.build_unsupported == 1, "reject stats")
        rc, p = lib.prepare(dl, 4)
        expect(rc == REJECTED and p is None, "negative marker must stick")
        s = lib.stats(dl)
        expect(s.rejected_hits == 1 and s.hits == 1, "negative marker hit stats")
        # second positive page with a different index
        rc, p = lib.prepare(dl, 5)
        expect(rc == FIRST, "site 5 first")
        rc, page5 = lib.admit(dl, 5, b"BT /F1 12 Tf (x) Tj ET")
        expect(rc == REPLAY and page5, "direct admit from first sight")
        s = lib.stats(dl)
        expect(s.entries == 2 and s.builds == 2, "two positive entries")
        lib.release(page5)
        # a duplicate admission of an already cached page returns the cached page
        rc, dup = lib.admit(dl, 3, b"q Q")
        expect(rc == REPLAY and dup == page, "duplicate admit shares cached page")
        expect(lib.dump(dup)["cmds"][0]["op"] == "q", "duplicate admit overwrote cached list")
        lib.release(dup)
        # empty stream is a valid (empty) page
        rc, p = lib.prepare(dl, 6)
        expect(rc == FIRST, "empty page first")
        rc, ep = lib.admit(dl, 6, b"")
        expect(rc == REPLAY and ep, "empty page should admit")
        d = lib.dump(ep)
        expect(d["cmds"] == [] and d["nums"] == [] and d["strs"] == b"" and d["tjs"] == [], "empty page content")
        lib.release(ep)
    finally:
        lib.L.bp_dlist_destroy(dl)


def test_trim_and_pinning(lib: Dlist):
    dl = lib.create(4 * MIB)
    try:
        for idx in range(5):
            lib.prepare(dl, idx)
            rc, page = lib.admit(dl, idx, b"q 1 0 0 1 7 9 cm Q")
            expect(rc == REPLAY, "admit in loop")
            lib.release(page)
        lib.prepare(dl, 100)
        rc, p = lib.prepare(dl, 100)
        expect(rc == ADMIT, "page 100 admit")
        rc, p = lib.admit(dl, 100, b"q /X Do Q")
        expect(rc == REJECTED, "page 100 reject")
        rc, pin = lib.prepare(dl, 2)
        expect(rc == REPLAY and pin, "pin page 2")
        s = lib.stats(dl)
        expect(s.entries == 5 and s.rejected == 1, "pre-trim entries")
        lib.L.bp_dlist_trim(dl)
        s = lib.stats(dl)
        expect(s.entries == 0 and s.rejected == 0 and s.charged_bytes == 0 and s.trims == 1,
               f"trim must empty cache: {s.entries} {s.rejected} {s.charged_bytes} {s.trims}")
        # pinned page survives trim and remains fully readable
        d = lib.dump(pin)
        expect([c["op"] for c in d["cmds"]] == ["q", "cm", "Q"], "pinned page data after trim")
        expect(d["cmds"][1]["args"] == [1.0, 0.0, 0.0, 1.0, 7.0, 9.0], "pinned args after trim")
        lib.release(pin)
        # admission memory was forgotten: every page is FIRST again
        for idx in (0, 1, 2, 3, 4, 100):
            rc, p = lib.prepare(dl, idx)
            expect(rc == FIRST and p is None, f"after trim page {idx} should be FIRST, got {rc}")
        lib.L.bp_dlist_trim(dl)
        expect(lib.stats(dl).trims == 2, "trim count")
    finally:
        lib.L.bp_dlist_destroy(dl)


def test_page_cap_and_lru_eviction(lib: Dlist):
    # 64-page cap with an ample budget
    dl = lib.create(64 * MIB)
    try:
        stream = b"q 1 0 0 1 3 4 cm Q"
        for idx in range(70):
            rc, p = lib.prepare(dl, idx)
            expect(rc == FIRST, f"page {idx} first")
            rc, p = lib.prepare(dl, idx)
            expect(rc == ADMIT, f"page {idx} admit")
            rc, page = lib.admit(dl, idx, stream)
            expect(rc == REPLAY and page, f"page {idx} replay")
            lib.release(page)
        s = lib.stats(dl)
        expect(s.entries == 64, f"page cap violated: {s.entries}")
        expect(s.charged_bytes <= s.budget_bytes, "charged over budget")
        expect(s.evictions >= 6, "expected evictions at page cap")
        for idx in range(6):
            rc, p = lib.prepare(dl, idx)
            # An evicted page is no longer cached.  Depending on whether its
            # seen-ring slot survived, prepare reports FIRST or ADMIT.
            expect(rc in (FIRST, ADMIT) and p is None, f"page {idx} should have been evicted, got rc {rc}")
        rc, newest = lib.prepare(dl, 69)
        expect(rc == REPLAY and newest, "newest page should remain (MRU)")
        lib.release(newest)
        expect(lib.stats(dl).entries == 64, "prepare calls must not change the positive entry count")
    finally:
        lib.L.bp_dlist_destroy(dl)

    # budget-driven LRU eviction with large string payloads
    dl = lib.create(MIB)
    try:
        payload = b"(" + b"x" * 60000 + b") Tj"
        admitted = []
        for idx in range(25):
            rc, p = lib.prepare(dl, idx)
            expect(rc == FIRST, "lru first")
            rc, p = lib.prepare(dl, idx)
            expect(rc == ADMIT, "lru admit")
            rc, page = lib.admit(dl, idx, payload)
            expect(rc == REPLAY and page, "lru admit replay")
            pb = lib.dump(page)["bytes"]
            expect(pb <= lib.L.bp_dlist_max_page_bytes(MIB), "page exceeds page cap")
            lib.release(page)
            s = lib.stats(dl)
            expect(s.charged_bytes <= s.budget_bytes, f"lru charged {s.charged_bytes} > {s.budget_bytes}")
            admitted.append(pb)
        s = lib.stats(dl)
        per = max(admitted) + 32
        max_fit = MIB // (min(admitted) + 32)
        expect(s.evictions >= 1, "budget eviction did not happen")
        expect(s.entries <= max_fit, f"entries {s.entries} exceed fit {max_fit}")
        expect(s.charged_bytes <= s.budget_bytes, "charged over budget after eviction")
        expect(s.charged_bytes > 60000 * (s.entries - 1), "charged not reflecting live entries")
        rc, p = lib.prepare(dl, 0)
        expect(rc in (FIRST, ADMIT) and p is None, "oldest page should be evicted under budget pressure")
        rc, newest = lib.prepare(dl, 24)
        expect(rc == REPLAY and newest, "newest page should remain after LRU eviction")
        lib.release(newest)
    finally:
        lib.L.bp_dlist_destroy(dl)


def test_negative_marker_cap(lib: Dlist):
    dl = lib.create(4 * MIB)
    try:
        bad = b"q 1 0 0 1 0 0 cm /Im1 Do Q"
        for idx in range(140):
            lib.prepare(dl, idx)
            lib.prepare(dl, idx)
            rc, p = lib.admit(dl, idx, bad)
            expect(rc == REJECTED and p is None, "bad page rejected")
        s = lib.stats(dl)
        expect(s.rejected == 128, f"negative marker cap: {s.rejected}")
        expect(s.entries == 0 and s.charged_bytes == 0, "markers must carry no page data")
        expect(s.build_unsupported == 140, "all rejects counted")
        rc, p = lib.prepare(dl, 0)
        expect(rc == FIRST, "oldest marker should be evicted")
        rc, p = lib.prepare(dl, 139)
        expect(rc == REJECTED, "newest marker should remain")
    finally:
        lib.L.bp_dlist_destroy(dl)


def test_slot_helpers(lib: Dlist):
    if not lib.has_slot:
        return "SKIP"
    L = lib.L
    slot = C.c_void_p()
    a = L.bp_dlist_slot_acquire(C.byref(slot), 0)
    expect(bool(a) and slot.value == a, "slot acquire should create and store")
    expect(lib.stats(a).budget_bytes == 32 * MIB, "zero mem budget maps to 32 MiB")
    b = L.bp_dlist_slot_acquire(C.byref(slot), 300 * MIB)
    expect(b == a, "slot acquire should return the installed cache")
    expect(lib.stats(b).budget_bytes == 32 * MIB, "installed cache budget must not change")
    rc, p = lib.prepare(a, 1)
    expect(rc == FIRST, "slot cache first")
    lib.enter = None
    rc, p = lib.prepare(a, 1)
    expect(rc == ADMIT, "slot cache admit")
    rc, page = lib.admit(a, 1, b"q Q")
    expect(rc == REPLAY, "slot cache admit replay")
    lib.release(page)
    L.bp_dlist_trim_slot(C.byref(slot))
    expect(lib.stats(a).entries == 0 and lib.stats(a).trims == 1, "trim_slot must trim")
    L.bp_dlist_destroy_slot(C.byref(slot))
    expect(not slot.value, "destroy_slot must empty the slot")
    c = L.bp_dlist_slot_acquire(C.byref(slot), 100 * MIB)
    expect(not c and not slot.value, "tight memory budget must disable display lists")
    d = L.bp_dlist_slot_acquire(C.byref(slot), 200 * MIB)
    expect(bool(d) and lib.stats(d).budget_bytes == 16 * MIB, "200 MiB budget maps to 16 MiB cache")
    L.bp_dlist_destroy_slot(C.byref(slot))
    expect(not slot.value, "second destroy_slot")
    L.bp_dlist_trim_slot(None)
    L.bp_dlist_destroy_slot(None)


# --------------------------------------------------------------------------
# Module tests: strict parser and tokenizer equivalence
# --------------------------------------------------------------------------

INV_POW10 = [10.0 ** -i for i in range(19)]


def expected_number(tok: str) -> float:
    """Mirror the renderer's operand conversion: the fast paths use one uint64
    mantissa times inv_pow10 for <= 15 mantissa digits and separate int/fraction
    parts above that; exponents and overlong parts go through the streaming
    tokenizer (capped fraction, overflow accumulation, then pow(10, e))."""
    s = tok
    i = 0
    neg = False
    if s[i] == "-":
        neg = True; i += 1
    elif s[i] == "+":
        i += 1
    int_part = 0; digits = 0; slow = 0.0; overflow = False
    while i < len(s) and s[i].isdigit():
        if digits < 18:
            int_part = int_part * 10 + int(s[i]); digits += 1
        else:
            if not overflow:
                slow = float(int_part); overflow = True
            slow = slow * 10.0 + float(int(s[i]))
        i += 1
    if not overflow:
        slow = float(int_part)
    frac_int = 0; frac_digits = 0; frac_long = False
    if i < len(s) and s[i] == ".":
        i += 1
        while i < len(s) and s[i].isdigit():
            if frac_digits < 18:
                frac_int = frac_int * 10 + int(s[i]); frac_digits += 1
            else:
                frac_long = True
            i += 1
        if frac_int != 0:
            slow += float(frac_int) * INV_POW10[frac_digits]
    expv = 0; has_exp = False
    if i < len(s) and s[i] in "eE":
        k = i + 1; eneg = False
        if k < len(s) and s[k] == "-":
            eneg = True; k += 1
        elif k < len(s) and s[k] == "+":
            k += 1
        if k < len(s) and s[k].isdigit():
            while k < len(s) and s[k].isdigit():
                if expv < 400:
                    expv = expv * 10 + int(s[k])
                k += 1
            i = k
            if eneg:
                expv = -expv
            has_exp = True
    if has_exp or overflow or frac_long:
        val = slow
        if has_exp:
            val *= math.pow(10.0, float(expv))
    elif digits + frac_digits <= 15:
        mant = int_part * (10 ** frac_digits) + frac_int
        val = float(mant) * INV_POW10[frac_digits]
    else:
        val = float(int_part) + float(frac_int) * INV_POW10[frac_digits]
    return -val if neg else val


def test_numbers_bit_exact(lib: Dlist):
    toks = ["0", "-0", "+17", "0.1", "0.2", "0.3", ".5", "-.007", "1.",
            "123.456789012345678901", "123456789012345678901", "00012.3400",
            "1.5e2", "2E-3", "3e+1", "1e0", ".0e10", "9" * 25, "0." + "0" * 30 + "1"]
    stream = b"".join((t + " w ").encode() for t in toks)
    d = parse_once(lib, stream)
    expect(len(d["cmds"]) == len(toks), f"number cmds {len(d['cmds'])}")
    expect(len(d["nums"]) == len(toks), "number pool length")
    for i, tok in enumerate(toks):
        want = expected_number(tok)
        got = d["cmds"][i]["args"][0]
        expect(d["cmds"][i]["op"] == "w" and d["cmds"][i]["kind"] == K_NUMS, "w op")
        expect(bits(got) == bits(want), f"number {tok!r}: got {got!r} want {want!r}")
    # Spot values: <=15 mantissa digits multiply the whole mantissa by
    # inv_pow10 (so "0.3" is 3 * 1e-1, not 0.3); >15 digits split int and
    # fraction; an exponent takes the streaming-tokenizer formula.
    expect(bits(expected_number("0.3")) == bits(3 * 1e-1) and expected_number("0.3") != 0.3,
           "fast mantissa form for 0.3")
    expect(bits(expected_number("0.1")) == bits(1 * 1e-1), "fast mantissa form for 0.1")
    expect(bits(expected_number("0.12345678901234567")) == bits(0.0 + 12345678901234567 * 1e-17),
           "split form above 15 mantissa digits")
    expect(bits(expected_number("1.5e2")) == bits((1.0 + 5.0 * 1e-1) * math.pow(10.0, 2.0)), "exponent sanity")


def test_strings_names_and_escapes(lib: Dlist):
    stream = (b"(line1\\nline2\\t\\f\\r\\b x\\101\\0\\777\\\ncont\\)paren (nested) end) Tj "
              b"<48 65 6c 6c 6f 2> Tj "
              b"<Fe ff 00 41> Tj "
              b"(a\rb\r\nc\nd) Tj "
              b"/F#31#2b#ZZ gs /A#20B gs / gs /ab# gs")
    d = parse_once(lib, stream)
    cmds = d["cmds"]
    expect([c["op"] for c in cmds] == ["Tj", "Tj", "Tj", "Tj", "gs", "gs", "gs", "gs"], "ops")
    want0 = b"line1\nline2\t\f\r\b xA\x00\xffcont)paren (nested) end"
    expect(cmds[0]["kind"] == K_STR and cmds[0]["str"] == want0, f"literal escapes: {cmds[0]['str']!r}")
    expect(cmds[1]["str"] == b"Hello ", f"hex whitespace/odd nibble: {cmds[1]['str']!r}")
    expect(cmds[2]["str"] == b"\xfe\xff\x00A", "hex bytes")
    expect(cmds[3]["str"] == b"a\nb\nc\nd", f"EOL normalisation: {cmds[3]['str']!r}")
    names = [cmds[i]["str"] for i in range(4, 8)]
    expect(names == [b"F1+#ZZ", b"A B", b"", b"ab#"], f"names: {names!r}")
    for i in range(4, 8):
        expect(cmds[i]["kind"] == K_NAME and cmds[i]["args"] == [], "name operand shape")
    # an embedded NUL byte inside a literal string survives (length-based storage)
    d = parse_once(lib, b"(A\\000B) Tj (x) Tj")
    expect(d["cmds"][0]["str"] == b"A\x00B" and d["cmds"][1]["str"] == b"x", "NUL in literal string")


def test_vector_text_commands(lib: Dlist):
    stream = b"""
q 1 0 0 1 10 20 cm 0.25 0.5 0.75 rg 0 0 100 50 re 2 w [4 2] 0 d S Q
BT /F1 12 Tf 14 TL 1 0 0 1 72 700 Tm (Hello \\(world\\)) Tj [(A) -120 (B)] TJ ET
% graphics state and paths
1 0 0 1 0 0 cm 0 J 1 j 10 M 0 ri 0.5 i 0.2 g 0.3 G
0.1 0.2 0.3 0.4 k 0.4 0.3 0.2 0.1 K 0.1 0.2 0.3 rg 0.4 0.3 0.2 RG
/GS0 gs /DeviceRGB cs /DeviceCMYK CS 0.2 0.3 0.4 sc 0.5 0.6 SCN 0.5 0.6 0.7 0.8 scn
10 10 m 20 10 l 30 20 40 30 50 40 c 60 50 70 60 v 80 70 90 80 y h
10 10 30 40 re S 1 0 0 1 2 3 cm s f F f* B B* b b* n W W* 0 0 m 1 1 l h f
"""
    d = parse_once(lib, stream)
    ops = [c["op"] for c in d["cmds"]]
    want = ["q", "cm", "rg", "re", "w", "d", "S", "Q", "BT", "Tf", "TL", "Tm", "Tj", "TJ", "ET",
            "cm", "J", "j", "M", "ri", "i", "g", "G", "k", "K", "rg", "RG",
            "gs", "cs", "CS", "sc", "SCN", "scn", "m", "l", "c", "v", "y", "h",
            "re", "S", "cm", "s", "f", "F", "f*", "B", "B*", "b", "b*", "n", "W", "W*", "m", "l", "h", "f"]
    expect(ops == want, f"op list mismatch: {ops}")
    by = {}
    for c in d["cmds"]:
        by.setdefault(c["op"], []).append(c)
    expect(by["cm"][0]["args"] == [1.0, 0.0, 0.0, 1.0, 10.0, 20.0], "cm args")
    f03 = 3 * 1e-1  # "0.3" through the fast mantissa conversion
    expect(by["rg"][0]["args"] == [0.25, 0.5, 0.75] and by["rg"][1]["args"] == [0.1, 0.2, f03], "rg args")
    expect(by["RG"][0]["args"] == [0.4, f03, 0.2], "RG args")
    expect(by["k"][0]["args"] == [0.1, 0.2, f03, 0.4] and by["K"][0]["args"] == [0.4, f03, 0.2, 0.1], "k/K args")
    expect(by["re"][0]["args"] == [0.0, 0.0, 100.0, 50.0], "re args")
    expect(by["c"][0]["args"] == [30.0, 20.0, 40.0, 30.0, 50.0, 40.0], "c args")
    expect(by["v"][0]["args"] == [60.0, 50.0, 70.0, 60.0], "v args")
    expect(by["y"][0]["args"] == [80.0, 70.0, 90.0, 80.0], "y args")
    expect(by["d"][0]["kind"] == K_DASH and by["d"][0]["args"] == [4.0, 2.0, 0.0], "dash shape")
    expect(by["Tf"][0]["kind"] == K_NAME and by["Tf"][0]["str"] == b"F1" and by["Tf"][0]["args"] == [12.0], "Tf shape")
    expect(by["Tj"][0]["kind"] == K_STR and by["Tj"][0]["str"] == b"Hello (world)", "Tj literal")
    expect(by["TJ"][0]["kind"] == K_TJ and by["TJ"][0]["args"] == [], "TJ shape")
    expect(by["TJ"][0]["tj"] == [("s", b"A"), ("n", -120.0), ("s", b"B")], f"TJ elems {by['TJ'][0]['tj']}")
    expect(by["ri"][0]["kind"] == K_NUMS and by["ri"][0]["args"] == [0.0], "ri numeric no-op")
    expect(by["gs"][0]["kind"] == K_NAME and by["gs"][0]["str"] == b"GS0", "gs")
    expect(by["cs"][0]["str"] == b"DeviceRGB" and by["CS"][0]["str"] == b"DeviceCMYK", "cs/CS")
    expect(by["scn"][0]["args"] == [0.5, expected_number("0.6"), expected_number("0.7"), 0.8]
           and by["sc"][0]["args"] == [0.2, f03, 0.4], "sc/scn nums")
    expect(by["m"][0]["args"] == [10.0, 10.0] and by["l"][0]["args"] == [20.0, 10.0], "m/l args")
    for z in ("q", "Q", "BT", "ET", "h", "s", "f", "F", "f*", "B", "B*", "b", "b*", "n", "W", "W*"):
        expect(len(by[z][0]["args"]) == 0, f"{z} takes no args")


def test_text_state_and_quotes(lib: Dlist):
    stream = (b"q BT /F1 10 Tf 1.5 Tc 2.5 Tw 90 Tz 12 TL 0 Tr 1.5 Ts "
              b"10 20 Td 5 -14 TD (a) Tj T* (b) ' 1 2 (c) \" "
              b"[(d) 5 (e)] TJ ET Q")
    d = parse_once(lib, stream)
    ops = [c["op"] for c in d["cmds"]]
    want = ["q", "BT", "Tf", "Tc", "Tw", "Tz", "TL", "Tr", "Ts", "Td", "TD",
            "Tj", "T*", "'", "\"", "TJ", "ET", "Q"]
    expect(ops == want, f"text ops: {ops}")
    c = d["cmds"]
    expect(c[3]["args"] == [1.5] and c[4]["args"] == [2.5] and c[5]["args"] == [90.0], "spacing/scaling")
    expect(c[6]["args"] == [12.0] and c[7]["args"] == [0.0] and c[8]["args"] == [1.5], "TL/Tr/Ts")
    expect(c[9]["args"] == [10.0, 20.0], "Td")
    expect(c[10]["args"] == [5.0, -14.0], "TD")
    expect(c[11]["op"] == "Tj" and c[11]["kind"] == K_STR and c[11]["str"] == b"a", "Tj before T*")
    expect(c[12]["op"] == "T*" and c[12]["args"] == [], "T*")
    expect(c[13]["op"] == "'" and c[13]["args"] == [] and c[13]["str"] == b"b", "' shape")
    expect(c[14]["op"] == '"' and c[14]["args"] == [1.0, 2.0] and c[14]["str"] == b"c", '" shape')
    expect(c[15]["kind"] == K_TJ and c[15]["tj"] == [("s", b"d"), ("n", 5.0), ("s", b"e")], "TJ after quotes")


def test_marked_content_and_comments(lib: Dlist):
    stream = (b"% leading comment\r\n/BMC0 BMC /P <</MCID 0>> BDC /MP0 MP EMC EMC EMC "
              b"BX 0 0 m 1 1 l S EX (x) Tj % trailing comment\n")
    # BDC with a property dictionary, property names and dictionaries are not
    # supported; this stream must be rejected as a unit.
    reject_case(lib, stream, "BDC dictionary")
    ok = b"% c\nBX q /Tag BMC /P MP EMC EMC EX Q (x) Tj"
    d = parse_once(lib, ok)
    ops = [c["op"] for c in d["cmds"]]
    expect(ops == ["BX", "q", "BMC", "MP", "EMC", "EMC", "EX", "Q", "Tj"], f"ignored ops: {ops}")
    expect(d["cmds"][2]["str"] == b"Tag" and d["cmds"][3]["str"] == b"P", "marked-content names")
    # comments can split operators and operands
    d = parse_once(lib, b"1 0 0 1 % comment between operands\n10 20 cm")
    expect(d["cmds"][0]["op"] == "cm" and d["cmds"][0]["args"][4:] == [10.0, 20.0], "comment inside operands")


def test_compatibility_sections(lib: Dlist):
    # BX...EX brackets operators unknown to an older reader.  Unknown
    # operators are ignored together with operands of every PDF type
    # (dictionaries, nested arrays, strings, names, booleans and null);
    # recognised operators inside the section still run, and sections nest.
    stream = (b"BX 1 2.5 -3 /Nombre (cadena (anidada)) <414243> [1 [2] (x) /N] "
              b"<< /K [1 2] /V (v) /D << /S (>> EX) /A [1 /N (x\\)y)] >> >> arenaDesconocido\n"
              b"BX true false null otroOperador EX\n"
              b"0 0 1 rg 0 0 200 200 re 3 4 zzz EX\n"
              b"0.27 0.66 0.35 rg 0 0 200 200 re f")
    d = parse_once(lib, stream)
    ops = [c["op"] for c in d["cmds"]]
    expect(ops == ["BX", "BX", "EX", "rg", "re", "EX", "rg", "re", "f"], f"compat ops: {ops}")
    expect(d["cmds"][3]["args"] == [0.0, 0.0, 1.0] and d["cmds"][4]["args"] == [0.0, 0.0, 200.0, 200.0],
           "known operators inside BX...EX keep their operands")
    expect(d["cmds"][6]["args"] == [expected_number("0.27"), expected_number("0.66"), expected_number("0.35")],
           "known operators after nested EX")
    expect(d["cmds"][8]["op"] == "f" and d["cmds"][8]["args"] == [], "paint after compatibility section")

    # Arbitrary operand shapes of an unknown operator, including nested
    # dictionaries/arrays and strings that contain '>>' or 'EX', are skipped
    # without touching the command pools; >24 operands are discarded too.
    stream = (b"BX /A << /K 1 >> zzz "
              b"[[1 [2] (a(b)c) <4142>]] << /S (>> EX) /N << /X [1 /N (x\\)y)] >> /C 50 20 R >> "
              b"true false null largerUnknownWord "
              b"[1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17] /N <<>> "
              + b"1 " * 26 + b"moreOperands 0 1 0 rg EX")
    d = parse_once(lib, stream)
    expect([c["op"] for c in d["cmds"]] == ["BX", "rg", "EX"], f"compat operand shapes: {d['cmds']}")
    expect(d["cmds"][1]["args"] == [0.0, 1.0, 0.0], "rg after discarded operand runs")
    expect(len(d["nums"]) == 3 and d["nums"] == [0.0, 1.0, 0.0], "no pool bytes retained by ignored operands")
    expect(len(d["strs"]) == 0 and len(d["tjs"]) == 0, "no string/TJ bytes retained by ignored operands")

    # A well-formed TJ-shaped array operand of an unknown operator must also
    # be released from the TJ/string pools; a later real TJ starts clean.
    d = parse_once(lib, b"BX [(abc) -120 (def)] 0 0 (x) <41> unknownTJ EX [(ok) -50] TJ")
    expect([c["op"] for c in d["cmds"]] == ["BX", "EX", "TJ"], f"TJ array operand to unknown: {d['cmds']}")
    expect(len(d["tjs"]) == 2 and d["tjs"][0] == ("s", b"ok"), f"TJ pool after ignored array: {d['tjs']}")
    expect(d["strs"] == b"ok", f"string pool after ignored array: {d['strs']!r}")

    # Nested sections with only compatibility operators around known ones.
    d = parse_once(lib, b"BX BX BX EX q BX Q EX EX 1 w")
    expect([c["op"] for c in d["cmds"]] == ["BX", "BX", "BX", "EX", "q", "BX", "Q", "EX", "EX", "w"], "nested compat")

    # Outside a compatibility section the strict whitelist is unchanged, and
    # a known operator never treats an arbitrary operand as ignorable.
    reject_case(lib, b"<< /A 1 >> BX EX", "dictionary outside BX")
    reject_case(lib, b"BX EX 1 2 zzz", "unknown operator outside BX")
    reject_case(lib, b"BX << /A 1 >> rg EX", "known operator with dictionary operand in BX")
    reject_case(lib, b"BX 1 rg EX", "known operator with wrong arity in BX")
    reject_case(lib, b"BX << /A 1 EX", "unterminated dictionary in BX")
    reject_case(lib, b"BX [1 2 EX", "unterminated array in BX")
    reject_case(lib, b"BX (unterminated EX", "unterminated literal string in BX")


def test_tj_dash_array_shapes(lib: Dlist):
    # numeric-only arrays are dash operands; >16 values are not supported for d
    d = parse_once(lib, b"[] 0 d [1] 0.5 d [1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16] 0 d [1 2] 0 d")
    ds = [c for c in d["cmds"] if c["op"] == "d"]
    expect(ds[0]["args"] == [0.0] and ds[0]["kind"] == K_DASH, "empty dash array")
    expect(ds[1]["args"] == [1.0, 0.5], "single dash value")
    expect(ds[2]["args"] == [float(i) for i in range(1, 17)] + [0.0], "16 dash values")
    reject_case(lib, b"[1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17] 0 d", "17 dash values")
    # TJ arrays: mixed strings and numbers, many numeric adjustments, hex and literal
    many = b"".join(b"%d " % i for i in range(1, 25))
    d = parse_once(lib, b"[(a) " + many + b"<62> (c)] TJ")
    tj = d["cmds"][0]["tj"]
    expect(len(tj) == 27 and tj[0] == ("s", b"a") and tj[-1] == ("s", b"c") and tj[-2] == ("s", b"b"),
           "TJ with >16 numeric elements")
    expect(tj[1:5] == [("n", 1.0), ("n", 2.0), ("n", 3.0), ("n", 4.0)], "TJ adjustments order")
    # arrays in unsupported shapes reject
    for bad, why in [
        (b"[] TJ", "empty TJ array"),
        (b"[1 2 3] TJ", "numeric-only TJ array"),
        (b"[/Name] TJ", "name in TJ array"),
        (b"[[1]] TJ", "nested array"),
        (b"[(a) [1]] TJ", "nested array in TJ"),
        (b"[(a) (b)] 0 d", "strings in dash array"),
        (b"(x) 0 d", "string as dash operand"),
        (b"[1 2] 0.5 1 d", "d with extra operand"),
        (b"[1 2] 0 d 7 [1] 0 d", "extra operand before d"),
        (b"[] 0 d 1 0 0 1 0 0 7 cm", "extra operand before cm"),
        (b"q (unterminated", "unterminated literal"),
        (b"q <414", "unterminated hex"),
        (b"q [1 2", "unterminated array"),
    ]:
        reject_case(lib, bad, why)
    # Operands left pending at end of stream are ignored by the renderer (no
    # operator consumes them), so the page is accepted with only its real ops.
    for tail, ops in [(b"q /Name", ["q"]), (b"q 1 2", ["q"]), (b"q 25", ["q"]), (b"1 scn /A", ["scn"])]:
        d = parse_once(lib, tail)
        expect([c["op"] for c in d["cmds"]] == ops, f"trailing operand handling for {tail!r}")
    # Accepted arrays: all three d forms in one page (empty dash array = solid).
    d = parse_once(lib, b"[1 2] 0 d [1] 0 d [] 0 d [1 2] 0 d")
    expect([c["op"] for c in d["cmds"]] == ["d", "d", "d", "d"], "sequence of d arrays")
    expect(d["cmds"][0]["args"] == [1.0, 2.0, 0.0] and d["cmds"][1]["args"] == [1.0, 0.0]
           and d["cmds"][2]["args"] == [0.0] and d["cmds"][3]["args"] == [1.0, 2.0, 0.0],
           "dash arrays and phases")


def test_unsupported_falls_back(lib: Dlist):
    cases = [
        (b"q /Im1 Do Q", "image XObject Do"),
        (b"q Do Q", "Do without name"),
        (b"q 1 0 0 1 0 0 cm sh Q", "shading sh"),
        (b"q BI /W 1 /H 1 /CS /G /BPC 8 ID \x00 EI Q", "inline image BI"),
        (b"q 1 0 0 1 0 0 cm d0 Q", "type 3 d0"),
        (b"q 1 0 0 1 0 0 cm d1 Q", "type 3 d1"),
        (b"q /Tag <</MCID 0>> BDC Q", "BDC property dictionary"),
        (b"q 1 2 (x) BDC Q", "BDC operands"),
        (b"q true Q", "boolean keyword"),
        (b"q false Q", "false keyword"),
        (b"q null Q", "null keyword"),
        (b"q zzz Q", "unknown operator"),
        (b"q abcd Q", "four-letter operator"),
        (b"q { 1 2 } Q", "procedure braces"),
        (b"q << /A 1 >> Q", "dictionary operand"),
        (b"q ) Q", "stray close paren"),
        (b"q ] Q", "stray close bracket"),
        (b"1 2 3 m", "wrong arity m"),
        (b"1 2 c", "wrong arity c"),
        (b"0 0 1 2 3 4 5 6 cm", "wrong arity cm"),
        (b"q 1 0 0 1 0 0 cm", "cm is fine but missing q closers is allowed"),
    ]
    # the last case is actually valid (unbalanced q is legal in content streams)
    for stream, why in cases[:-1]:
        reject_case(lib, stream, why)
    d = parse_once(lib, cases[-1][0])
    expect([c["op"] for c in d["cmds"]] == ["q", "cm"], "unbalanced q should be accepted")

    # operand-arity and type errors for every family of operators
    bad = [
        b"1 w 2 w extra", b"1 2 3 w", b"1 2 3 4 5 6 7 cm", b"0.1 0.2 rg", b"0.1 0.2 0.3 0.4 0.5 k",
        b"1 0 0 1 0 0 Td", b"1 0 0 1 0 TD", b"1 0 0 1 0 0 0 Tm",
        b"q " + b"0.1 " * 17 + b"sc", b"q " + b"0.1 " * 17 + b"SCN",
        b"/A /B gs", b"1 gs", b"/A 12 13 Tf", b"(F1) 12 Tf", b"/F1 (12) Tf",
        b"/A 1 sc scn", b"1 2 (x) Tj", b"(x) 1 Tj", b"1 (x) '", b"(x) 1.0 '",
        b"1 (x) \"", b"1 2 3 (x) \"", b"1 2 (x) 3 \"",
        b"q " + b"1 " * 25 + b"Q",          # 25 pending operands exceed the 24 cap
        b"q 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 q",
    ]
    for i, operands in enumerate(bad):
        reject_case(lib, operands, f"operand shape #{i}")
    # Accepted edge shapes: a lone colour-space name for sc/scn and 1 to 16 numeric
    # components. Operands still pending at end of stream are discarded (the
    # renderer has no operator to consume them), and pending operands before an
    # operator that does not take them reject as unsupported.
    d = parse_once(lib, b"/Pattern sc /Pattern SCN 0.2 scn " + b" ".join(b"0.1" for _ in range(16)) + b" sc")
    kinds = [(c["op"], c["kind"], len(c["args"])) for c in d["cmds"]]
    expect(kinds[0] == ("sc", K_NAME, 0) and kinds[1] == ("SCN", K_NAME, 0), "named colour space operands")
    expect(kinds[2] == ("scn", K_NUMS, 1) and kinds[3] == ("sc", K_NUMS, 16), "numeric scn/sc counts")
    reject_case(lib, b"1 " * 24 + b"q", "24 operands before a zero-operand operator")
    reject_case(lib, b"q 2 mu Q", "unknown operator")
    reject_case(lib, b"q 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 q", "25 operands then q")
    # ... 24 pending operands then a 16-arg operator still reject (arity mismatch)
    reject_case(lib, b"1 " * 24 + b"sc", "24 operands before sc")


def test_streaming_size_rejection(lib: Dlist):
    # Small budget: max page bytes = 512, page header is counted in the page bytes.
    L = lib.L
    expect(L.bp_dlist_max_page_bytes(1024) == 512, "max page for 1 KiB budget")
    # 27 commands fit comfortably; 33 do not.
    d = parse_once(lib, b"q " * 27, budget=1024)
    expect(len(d["cmds"]) == 27 and d["bytes"] <= 512, "small page should fit under 512 bytes")
    dl = lib.create(1024)
    try:
        lib.prepare(dl, 0)
        lib.prepare(dl, 0)
        rc, page = lib.admit(dl, 0, b"q " * 33)
        expect(rc == REJECTED and page is None, "33 cmds should exceed small page bound")
        s = lib.stats(dl)
        expect(s.build_too_large == 1 and s.build_unsupported == 0, "oversize reason")
        expect(s.entries == 0 and s.charged_bytes == 0 and s.rejected == 1, "oversize leaves no entry")
        # 28 commands exceed 512 bytes only through command pool + header
        lib.prepare(dl, 1)
        lib.prepare(dl, 1)
        rc, page = lib.admit(dl, 1, b"q " * 28)
        expect(rc == REJECTED and page is None and lib.stats(dl).build_too_large == 2, "exact bound check")
    finally:
        L.bp_dlist_destroy(dl)

    # 1 MiB budget, max page 512 KiB: nine 65 kB strings exceed the page cap even
    # though each individual literal string is within the 65535-byte operand bound.
    big = b"".join(b"(" + b"x" * 65000 + b") Tj " for _ in range(9))
    dl = lib.create(MIB)
    try:
        lib.prepare(dl, 0)
        lib.prepare(dl, 0)
        rc, page = lib.admit(dl, 0, big)
        expect(rc == REJECTED and page is None, "oversized page should reject")
        s = lib.stats(dl)
        expect(s.build_too_large == 1 and s.entries == 0 and s.charged_bytes == 0, "oversize accounting")
        expect(s.rejected == 1, "oversize marker")
    finally:
        L.bp_dlist_destroy(dl)
    # individual literal strings longer than 65535 bytes are unsupported shape
    over = b"(" + b"x" * 65536 + b") Tj"
    reject_case(lib, over, "over-long literal string")
    # a page that fits exactly once is retained and counted
    d = parse_once(lib, b"(hello) Tj [ (a) 10 (b) ] TJ", budget=MIB)
    expect(len(d["cmds"]) == 2 and d["cmds"][1]["kind"] == K_TJ and d["cmds"][1]["tj"] ==
           [("s", b"a"), ("n", 10.0), ("s", b"b")], "TJ payload after fit")


# --------------------------------------------------------------------------
# Module tests: concurrency
# --------------------------------------------------------------------------

def test_threads(lib: Dlist):
    dl = lib.create(16 * MIB)
    expect(bool(dl), "create for threads")
    errors = []
    stop = threading.Event()
    streams = [b"q 1 0 0 1 0 0 cm 0.5 0.5 0.5 rg 0 0 4 4 re f Q BT /F%d 9 Tf (t%d) Tj ET" % (i, i)
               for i in range(9)]
    barrier = threading.Barrier(9)

    def worker(t: int):
        try:
            barrier.wait()
            idx = t  # private page for the first phase
            for it in range(60):
                for _ in range(4):
                    rc, p = lib.prepare(dl, idx)
                    if rc == FIRST:
                        continue
                    if rc == ADMIT:
                        rc2, page = lib.admit(dl, idx, streams[t])
                        expect(rc2 == REPLAY and page, f"thread {t}: admit failed {rc2}")
                    elif rc == REPLAY:
                        expect(bool(p), f"thread {t}: replay without page")
                        page = p
                    else:
                        raise AssertionError(f"thread {t}: unexpected rc {rc}")
                    d = lib.dump(page)
                    expect(d["index"] == idx and d["cmds"], f"thread {t}: bad page")
                    lib.release(page)
                # shared page race: every thread tries to admit/replay page 1000
                rc, p = lib.prepare(dl, 1000)
                if rc == ADMIT:
                    rc2, page = lib.admit(dl, 1000, streams[8])
                    expect(rc2 == REPLAY and page, "shared admit")
                    d = lib.dump(page)
                    expect(d["index"] == 1000 and d["cmds"][-1]["op"] == "ET", "shared page dump")
                    lib.release(page)
                elif rc == REPLAY:
                    expect(bool(p), "shared replay page")
                    d = lib.dump(p)
                    expect(d["index"] == 1000, "shared index")
                    lib.release(p)
                elif rc != FIRST:
                    raise AssertionError(f"shared prepare rc {rc}")
        except Exception as exc:  # noqa: BLE001
            errors.append(f"thread {t}: {exc!r}")
            stop.set()

    threads = [threading.Thread(target=worker, args=(t,)) for t in range(9)]
    for th in threads:
        th.start()
    for th in threads:
        th.join(timeout=120)
    expect(all(not th.is_alive() for th in threads), "thread timeout")
    expect(not errors, "thread errors: " + "; ".join(errors[:4]))
    # The shared page must end up cached (it may have been admitted concurrently
    # several times, but only one entry exists and every later prepare hits it).
    rc, page = lib.prepare(dl, 1000)
    if rc == ADMIT:
        rc2, page = lib.admit(dl, 1000, streams[8])
        expect(rc2 == REPLAY and page, "final shared admit")
    else:
        expect(rc == REPLAY and page, f"shared page should be cached, got {rc}")
    lib.release(page)
    s = lib.stats(dl)
    expect(s.entries <= 64, "entries over cap")
    expect(s.charged_bytes <= s.budget_bytes, "charged over budget under threads")
    expect(s.entries >= 8, f"expected cached entries, got {s.entries}")
    L = lib.L
    L.bp_dlist_destroy(dl)


# --------------------------------------------------------------------------
# Optional engine integration (requires wired bp_render.c + doc->dlist)
# --------------------------------------------------------------------------

BRIDGE_C = r"""
#include "bp_internal.h"
#include "bp_dlist.h"
#include <string.h>
bp_doc *br_open_file(const char *path, char *err, size_t cap) { return bp_open_file(path, err, cap); }
int br_render_page(bp_doc *doc, int page, int w, int h, const bp_render_opts *o, uint8_t *out) {
    return bp_render_page(doc, page, w, h, o, out);
}
void br_close(bp_doc *doc) { bp_close(doc); }
int br_page_count(const bp_doc *doc) { return bp_page_count(doc); }
int br_dlist_stats(bp_doc *doc, bp_dlist_stats *out) {
    if (!doc || !out) return -1;
    memset(out, 0, sizeof(*out));
    if (!doc->dlist) return 0;
    bp_dlist_get_stats(doc->dlist, out);
    return 1;
}
"""


class Opts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double), ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


def build_bridge(lib_path: Path, work: Path):
    bridge_c = work / "bridge.c"
    bridge_so = work / "libdlist_bridge.so"
    bridge_c.write_text(BRIDGE_C)
    cmd = ["cc", "-std=c11", "-O2", "-shared", "-fPIC", "-I", str(REPO / "src"), "-I", str(REPO / "include"),
           str(bridge_c), str(lib_path), "-Wl,-rpath," + str(lib_path.parent), "-lpthread", "-lm",
           "-o", str(bridge_so)]
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        return None, p.stderr.strip().splitlines()[-1] if p.stderr.strip() else "bridge build failed"
    return bridge_so, None


class Engine:
    def __init__(self, bridge_so: Path):
        L = C.CDLL(str(bridge_so))
        self.L = L
        L.br_open_file.restype = C.c_void_p
        L.br_open_file.argtypes = [C.c_char_p, C.c_char_p, C.c_size_t]
        L.br_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int, C.POINTER(Opts), C.c_void_p]
        L.br_close.argtypes = [C.c_void_p]
        L.br_page_count.restype = C.c_int
        L.br_page_count.argtypes = [C.c_void_p]
        L.br_dlist_stats.argtypes = [C.c_void_p, C.POINTER(Stats)]

    def open(self, pdf: Path):
        e = C.create_string_buffer(512)
        d = self.L.br_open_file(str(pdf).encode(), e, 512)
        if not d:
            raise RuntimeError(f"open failed: {pdf}: {e.value.decode(errors='replace')}")
        return d

    def close(self, d):
        if d:
            self.L.br_close(d)

    def pages(self, d) -> int:
        return self.L.br_page_count(d)

    def stats(self, d) -> Stats:
        s = Stats()
        self.L.br_dlist_stats(d, C.byref(s))
        return s

    def render(self, d, page: int, w: int, h: int, view=None, bg: int = 0, threads: int = 0):
        o = Opts()
        o.num_threads = threads
        o.use_viewport = 1 if view else 0
        if view:
            o.vx0, o.vy0, o.vx1, o.vy1 = view
        o.bg_rgba = bg
        o.font_dir = None
        buf = (C.c_uint8 * (w * h * 4))()
        t0 = time.perf_counter()
        rc = self.L.br_render_page(d, page, w, h, C.byref(o), buf)
        dt = time.perf_counter() - t0
        return rc, bytes(buf), dt


def make_pdf(pages: list[bytes]) -> bytes:
    """Minimal valid PDF 1.4 with Helvetica /F1 and uncompressed page streams."""
    objs: list[bytes] = []
    kids = " ".join(f"{4 + 2 * i} 0 R" for i in range(len(pages)))  # page objects: 4, 6, 8, ...
    objs.append(b"<< /Type /Catalog /Pages 2 0 R >>")
    objs.append(f"<< /Type /Pages /Kids [{kids}] /Count {len(pages)} >>".encode())
    objs.append(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>")
    for i, content in enumerate(pages):
        pages_id = 4 + 2 * i
        content_id = pages_id + 1
        objs.append(f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] "
                    f"/Resources << /Font << /F1 3 0 R >> >> /Contents {content_id} 0 R >>".encode())
        objs.append(b"<< /Length " + str(len(content)).encode() + b" >>\nstream\n" + content + b"\nendstream")
    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = [0]
    for num, body in enumerate(objs, 1):
        offsets.append(len(out))
        out += f"{num} 0 obj\n".encode() + body + b"\nendobj\n"
    xref = len(out)
    out += f"xref\n0 {len(objs) + 1}\n".encode()
    out += b"0000000000 65535 f \n"
    for off in offsets[1:]:
        out += f"{off:010d} 00000 n \n".encode()
    out += f"trailer\n<< /Size {len(objs) + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode()
    return bytes(out)


PAGE_SUPPORTED_A = b"""q
0.94 0.92 0.86 rg 0 0 300 200 re f
0.10 0.20 0.60 RG 3 w 1 J [6 3] 0 d 10 20 m 290 20 l S
0 0 0 RG 1 w [] 0 d 0.80 0.30 0.10 rg 40 60 80 50 re f
0.10 0.60 0.30 rg 150 80 90 70 re f
0.90 0.80 0.10 rg 40 130 200 40 re f
0 0 0 0 k 0.5 0.5 0.5 RG 2 w 20 140 m 120 178 l 200 130 l S
q 1 0 0 1 30 15 cm 0 0 1 rg 0 0 20 10 re f Q
0.2 0.3 0.8 rg 10 10 m 60 10 l 35 40 l h f
BT /F1 18 Tf 1 0 0 1 24 180 Tm 0 0 0 rg (Display list test) Tj ET
BT /F1 10 Tf 1 0 0 1 28 122 Tm 14 TL [(Replay) -250 (zoom) 120 (pan)] TJ T* (second line) Tj ET
Q
"""
PAGE_SUPPORTED_B = b"""q
0.97 0.97 0.99 rg 0 0 300 200 re f
0.05 0.25 0.35 rg 0 0 300 26 re f 0 174 300 26 re f
0.15 0.15 0.15 RG 1.5 w 2 J [] 0 d 20 150 m 280 150 l S
BT /F1 22 Tf 1 0 0 1 22 160 Tm 1 1 1 rg (Chapter 2) Tj ET
BT /F1 11 Tf 1 0 0 1 24 128 Tm 0 0 0 rg (Vector content with text layers) Tj 0 -16 Td (and a second text line.) Tj ET
0.75 0.15 0.15 rg 24 40 52 52 re f 0.95 0.75 0.2 rg 86 40 52 52 re f 0.2 0.55 0.2 rg 148 40 52 52 re f
0.9 0.9 0.9 RG 2 w 24 100 m 280 100 l S
Q
"""
PAGE_COMPATIBILITY = b"""q
0.94 0.92 0.86 rg 0 0 300 200 re f
BX 1 2 << /Name (value) /Nested << /A [1 2 3] /B true /S (>> EX) >> >> [1 [2] (x) /N] /X (more) unknownOperandWord
BX true false null 12 13 14 15 nestedUnknown EX
0 0 0 1 k 40 70 100 70 re 0.90 0.80 0.10 rg 170 60 80 90 re 3 4 zzz EX
0.10 0.20 0.60 rg 40 30 210 20 re f
Q
"""
PAGE_UNSUPPORTED = b"""q
0.2 0.4 0.8 rg 0 0 150 100 re f
Q
q BI /W 2 /H 2 /CS /DeviceGray /BPC 8 ID \x00\x80\xff\x40 EI Q
q 0.8 0.2 0.2 rg 150 100 150 100 re f Q
BT /F1 16 Tf 0 0 0 rg 1 0 0 1 20 180 Tm (fallback page) Tj ET
"""


def view_sequence(tag: int, count: int, warm: bool = False):
    levels = [(0.18, 0.22, 0.62, 0.60), (0.24, 0.26, 0.68, 0.64), (0.30, 0.28, 0.74, 0.66),
              (0.34, 0.32, 0.62, 0.56), (0.40, 0.36, 0.68, 0.60), (0.25, 0.15, 0.55, 0.42),
              (0.05, 0.08, 0.45, 0.47), (0.12, 0.14, 0.52, 0.53), (0.42, 0.44, 0.72, 0.72),
              (0.55, 0.50, 0.79, 0.74), (0.28, 0.30, 0.76, 0.78), (0.10, 0.20, 0.50, 0.60),
              (0.02, 0.03, 0.30, 0.31), (0.50, 0.52, 0.70, 0.72)]
    out = []
    for i in range(count):
        a, b, c, d = levels[i % len(levels)]
        if warm:
            j = 0.030 + 0.0006 * ((tag * 5 + i * 3) % 13)
            j2 = 0.020 + 0.0005 * ((tag * 3 + i * 7) % 11)
        else:
            j = 0.002 * (((tag * 7 + i * 3) % 11) - 5)
            j2 = 0.002 * (((tag * 5 + i * 9) % 11) - 5)
        a += j; c += j; b -= j2 * 0.5; d -= j2 * 0.5
        if i % 4 == 0:
            w, h = 1200, 800
        elif i % 4 == 1:
            w, h = 900, 620
        elif i % 4 == 2:
            w, h = 720, 520
        else:
            w, h = 1000, 700
        out.append((w, h, (round(a, 6), round(b, 6), round(c, 6), round(d, 6))))
    return out


def run_engine_page(eng: Engine, pdf: Path, page: int, states: list, expected_admit: bool | None):
    """One page: warm document replays; fresh oracle renders each viewport first-sight."""
    steps = view_sequence(1000 + page * 37, 16)
    warm = view_sequence(1000 + page * 37, 2, warm=True)
    dw = eng.open(pdf)
    do = eng.open(pdf)
    try:
        # warm the display-list document: FIRST at warm[0], ADMIT+replay at warm[1]
        w0, h0, v0 = warm[0]
        rc, _, _ = eng.render(dw, page, w0, h0, v0)
        expect(rc == 0, f"page {page}: initial render failed {rc}")
        w1, h1, v1 = warm[1]
        rc, _, _ = eng.render(dw, page, w1, h1, v1)
        expect(rc == 0, f"display-list render failed {rc}")
        # the oracle document gets the warm viewports too, at first sight each
        rc, _, _ = eng.render(do, page, w0, h0, v0)
        expect(rc == 0, f"oracle initial render failed {rc}")
        rc, _, _ = eng.render(do, page, w1, h1, v1)
        expect(rc == 0, f"oracle warm render failed {rc}")
        s0 = eng.stats(dw)
        times_w, times_o = [], []
        for i, (w, h, v) in enumerate(steps):
            # oracle first-sight of this unique viewport = normal content-stream path
            rco, po, to = eng.render(do, page, w, h, v)
            rcw, pw, tw = eng.render(dw, page, w, h, v)
            expect(rco == 0 and rcw == 0, f"page {page} step {i}: render rc {rco}/{rcw}")
            if po != pw:
                nd = sum(1 for k in range(0, len(po), 4) if po[k:k + 4] != pw[k:k + 4])
                raise AssertionError(f"page {page} step {i}: pixel mismatch at {nd} pixels (view={v}, {w}x{h})")
            times_w.append(tw)
            times_o.append(to)
        s1 = eng.stats(dw)
        hits = s1.hits - s0.hits
        builds = s1.builds - s0.builds
        unsup = s1.build_unsupported - s0.build_unsupported
        rejected = s1.rejected - s0.rejected
        # Admission happens on the second render (warm[1], ADMIT), before s0,
        # so the measured deltas cover only the unique viewport replay loop.
        if expected_admit is True:
            expect(s0.builds == 1 and s0.hits == 0, f"page {page}: admission should build once at second sight (builds={s0.builds} hits={s0.hits})")
            expect(builds == 0 and hits == len(steps) and s1.builds == 1,
                   f"page {page}: builds={builds} hits={hits} total_builds={s1.builds} want 0/{len(steps)} of 1")
        elif expected_admit is False:
            expect(s0.build_unsupported == 1 and s0.rejected == 1,
                   f"page {page}: unsupported admission should leave one marker (unsup={s0.build_unsupported} markers={s0.rejected})")
            expect(builds == 0 and hits == 0 and unsup == 0 and s1.builds == 0 and s1.build_unsupported == 1,
                   f"page {page}: unsupported page admitted or missed: builds={builds} hits={hits} unsup_since={unsup} rej_live={rejected}")
        return {"page": page, "hits": hits, "builds": builds, "unsupported": unsup,
                "median_us_base": round(1000 * sorted(times_o)[len(times_o) // 2], 1),
                "median_us_dlist": round(1000 * sorted(times_w)[len(times_w) // 2], 1)}
    finally:
        eng.close(dw)
        eng.close(do)


def test_engine_integration(lib_path: Path, work: Path, corpus_opt: bool, corpus_dir: Path, keep: bool):
    bridge_so, err = build_bridge(lib_path, work)
    if not bridge_so:
        return {"status": "SKIP", "reason": f"engine bridge unavailable ({err})"}
    eng = Engine(bridge_so)
    pdf = work / "fixture_dlist.pdf"
    pdf.write_bytes(make_pdf([PAGE_SUPPORTED_A, PAGE_SUPPORTED_B, PAGE_COMPATIBILITY, PAGE_UNSUPPORTED]))
    out = {"fixture": []}
    for page, expect_admit in [(0, True), (1, True), (2, True), (3, False)]:
        out["fixture"].append(run_engine_page(eng, pdf, page, None, expect_admit))
    dcheck = eng.open(pdf)
    try:
        expect(eng.pages(dcheck) == 4, "fixture page count")
        # The cache is lazy: one render creates it, then its bounds are visible.
        rc, _, _ = eng.render(dcheck, 0, 300, 200, None)
        expect(rc == 0, "fixture cache probe render")
        s = eng.stats(dcheck)
        expect(s.budget_bytes > 0 and s.charged_bytes <= s.budget_bytes and s.entries <= 64, "fixture cache bounds")
    finally:
        eng.close(dcheck)

    if corpus_opt:
        pages = [
            ("electronics/texas-instruments_ne555_datasheet.pdf", 29),
            ("electronics/espressif_esp32-s3_series_datasheet.pdf", 4),
            ("equipment/fluke-87v-ex-users-manual.pdf", 3),
            ("technical/bash_reference_manual.pdf", 32),
        ]
        out["manual"] = []
        for rel, page in pages:
            p = corpus_dir / rel
            if not p.exists():
                out["manual"].append({"pdf": rel, "page": page, "status": "SKIP missing"})
                continue
            # real manual pages can differ between the very first render of a
            # document and a warmed one; accept admission either way and only
            # compare outputs (the display list is exercised when admitted).
            r = run_engine_page(eng, p, page, None, None)
            out["manual"].append({"pdf": p.name, **r})
    return out


# --------------------------------------------------------------------------
# Runner
# --------------------------------------------------------------------------

def compile_module(work: Path) -> Path:
    cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise RuntimeError("no C compiler found")
    src = REPO / "src" / "bp_dlist.c"
    if not src.exists():
        raise RuntimeError(f"missing {src}")
    so = work / "libbp_dlist_test.so"
    cmd = [cc, "-std=c11", "-O2", "-shared", "-fPIC", "-Wall", "-Wextra", "-I", str(REPO / "src"),
           str(src), "-o", str(so), "-lpthread", "-lm"]
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError("compiling bp_dlist.c failed:\n" + p.stderr[-2000:])
    return so


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="bp_dlist module and renderer integration tests")
    ap.add_argument("--lib", default=os.environ.get("KRET_PDF_LIB"), help="built engine shared library for integration")
    ap.add_argument("--corpus", action="store_true", help="also check real manual pages from the corpus")
    ap.add_argument("--corpus-dir", default=os.environ.get("KRET_PDF_CORPUS", DEFAULT_CORPUS))
    ap.add_argument("--keep", action="store_true", help="keep the temporary build directory")
    ap.add_argument("--filter", default="", help="only run tests whose name contains this substring")
    args = ap.parse_args(argv)

    work = Path(tempfile.mkdtemp(prefix="bp_dlist_test_"))
    try:
        try:
            so = compile_module(work)
            lib = Dlist(so)
        except Exception as exc:  # noqa: BLE001
            print(f"displaylist: setup error: {exc}", file=sys.stderr)
            return 2
        tests = [
            ("budget_and_limits", lambda: test_budget_and_limits(lib)),
            ("admission_protocol", lambda: test_admission_protocol(lib)),
            ("trim_and_pinning", lambda: test_trim_and_pinning(lib)),
            ("page_cap_and_lru_eviction", lambda: test_page_cap_and_lru_eviction(lib)),
            ("negative_marker_cap", lambda: test_negative_marker_cap(lib)),
            ("slot_helpers", lambda: test_slot_helpers(lib)),
            ("numbers_bit_exact", lambda: test_numbers_bit_exact(lib)),
            ("strings_names_and_escapes", lambda: test_strings_names_and_escapes(lib)),
            ("vector_text_commands", lambda: test_vector_text_commands(lib)),
            ("text_state_and_quotes", lambda: test_text_state_and_quotes(lib)),
            ("marked_content_and_comments", lambda: test_marked_content_and_comments(lib)),
            ("compatibility_sections", lambda: test_compatibility_sections(lib)),
            ("tj_dash_array_shapes", lambda: test_tj_dash_array_shapes(lib)),
            ("unsupported_falls_back", lambda: test_unsupported_falls_back(lib)),
            ("streaming_size_rejection", lambda: test_streaming_size_rejection(lib)),
            ("threads", lambda: test_threads(lib)),
        ]
        failed = 0
        ran = 0
        for name, fn in tests:
            if args.filter and args.filter not in name:
                continue
            ran += 1
            t0 = time.perf_counter()
            try:
                res = fn()
                if res == "SKIP":
                    print(f"SKIP {name}")
                else:
                    print(f"PASS {name} ({time.perf_counter() - t0:.2f}s)")
            except Exception as exc:  # noqa: BLE001
                failed += 1
                print(f"FAIL {name}: {exc}")
        # integration section
        if not args.filter or "engine" in args.filter or "manual" in args.filter:
            lib_path = Path(args.lib) if args.lib else None
            if not lib_path:
                cand = REPO / "build" / "libkret_pdf_engine.so"
                if cand.exists():
                    lib_path = cand
            if lib_path and not lib_path.exists():
                print(f"SKIP engine_integration: library not found: {lib_path}")
            elif lib_path:
                try:
                    res = test_engine_integration(lib_path, work, args.corpus, Path(args.corpus_dir), args.keep)
                    if res.get("status") == "SKIP":
                        print(f"SKIP engine_integration: {res['reason']}")
                    else:
                        ran += 1
                        for r in res["fixture"]:
                            print("PASS engine_fixture_page%d hits=%d builds=%d base=%sus dlist=%sus" % (
                                r["page"], r["hits"], r["builds"], r["median_us_base"], r["median_us_dlist"]))
                        for r in res.get("manual", []):
                            if r.get("status") == "SKIP":
                                print(f"SKIP manual {r['pdf']} p{r['page']}: {r['status']}")
                            else:
                                print("PASS manual %s p%d hits=%d builds=%d unsupported=%d base=%sus dlist=%sus" % (
                                    r["pdf"], r["page"], r["hits"], r["builds"], r["unsupported"],
                                    r["median_us_base"], r["median_us_dlist"]))
                except Exception as exc:  # noqa: BLE001
                    failed += 1
                    print(f"FAIL engine_integration: {exc}")
            else:
                print("SKIP engine_integration: no engine library")
        print(f"displaylist: {ran - failed}/{ran} groups passed" if ran else "displaylist: no tests ran")
        return 0 if failed == 0 else 1
    finally:
        if args.keep:
            print(f"kept {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
