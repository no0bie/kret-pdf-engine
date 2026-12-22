#!/usr/bin/env python3
"""Repeatable full integration gate for kret-pdf-engine.

What it does, all from real sources in this checkout (never stubs or fakes):

  1. Preflight: parse the Makefile and CMakeLists.txt source lists, verify that
     every listed real source file exists and is non-empty, that both build
     systems list the same sources, and record the toolchain, optional
     pkg-config libraries and DejaVuSans.ttf.  If any real source is missing the
     gate stops and reports MISSING / INCOMPLETE (exit 2); it does not build a
     partial tree and never counts that as success.
  2. Isolated builds under the scratch directory, one fresh directory per
     configuration:
       - Make, all optional features on  (static + shared)
       - Make, all optional features off (static + shared)
       - CMake, all optional features on  (static and shared, separate dirs)
       - CMake, all optional features off (static and shared, separate dirs)
       - the same four configurations as non-native scalar builds: Make runs
         with ARCH_FLAGS= (and the ordinary CFLAGS without any -march=native),
         CMake runs with -DKRET_PDF_NATIVE_ARCH=OFF.  Their compile commands
         are checked to contain no -march=native/-mcpu=native/-mtune=native,
         so the portable baseline/scalar code paths are compiled, not AVX2
         or other host-native ISA paths.
     "All on" requires the four optional libraries (freetype2, libopenjp2,
     jbig2dec, lcms2) to be discoverable; compile commands are inspected to
     prove the expected BP_HAVE_* macros were active (on) or absent (off).
     Fax/CCITT decoding is native and self-contained, with no TIFF dependency
     or flag.
     Build failures are classified (configure / compile / link / artifact /
     feature mismatch) and the command, log and error lines are recorded.
  3. Static link probe: compile and run a public-API probe against every static
     archive with --whole-archive (or -force_load on macOS), linking the
     libraries that configuration should need, to catch unresolved symbols that
     `ar` alone would not.  Shared libraries are dlopen'ed and bp_version()
     called.
  4. tests/manual_fonts.py against every shared library: required with its
     exact embedded glyph-shape assertions on all-on builds; on all-off builds
     (no FreeType) its exact shape run is informational, and an explicit
     fallback probe instead requires visible fallback ink, exact UTF-8
     extraction and glyph positions that follow the PDF /W advance widths
     within 12 px on the same ordinary embedded Type0 fixture.
     Every other tests/*.py or tests/*.sh discovered at run time (excluding
     manual_matrix.py, manual_fonts.py and underscore-prefixed helpers) is run
     as `python3 <test> <shared_lib>` or `bash <test> <shared_lib>` against every
     shared library.  The two Arena unittest suites (tests/test_arena_local.py
     and tests/test_arena_provision.py) are invoked as plain unittest suites
     without a shared-library positional argument: they test tools/arena_local.py
     and tools/arena_provision.py, not the shared library, and unittest would
     otherwise treat the library path as a test name.  A Python test that
     declares a --stub option (tests/jpx.py)
     also receives --stub on all-off libraries, so it checks the stub contract
     instead of a codec that was not compiled in.  For tests/jpx.py the matrix
     additionally calls bp_jpx_available() in the tested shared library itself:
     every all-on library must report 1 (ON) and every all-off library must
     report 0 (OFF).  Those stub runs and availability proofs are required on
     both sides, so an all-off build that fails to report JPEG 2000 as OFF, or
     an all-on build that cannot report it as ON, fails the matrix.
     Every tests/*.c discovered there is treated as a C test
     program (see the build comment at the top of such files), compiled against
     each static archive with `-Iinclude -Isrc -Ithird_party` and the libraries
     of that configuration, then run with no arguments.  Feature runs on all-on
     libraries/archives are required; only the remaining runs on all-off
     configurations are recorded as informational because optional codecs may be
     unavailable there by design.  KRET_PDF_LIB, KRET_MATRIX_CONFIG and
     KRET_MATRIX_FEATURES are also exported to each test.
     For tests/manual_real.py, every printed corpus case is additionally
     classified against Poppler pdfinfo's "Encrypted:" metadata for the PDF
     that the case names in tests/manual_real.py CASES.  The engine decrypts
     Standard security handler revision 3/4 documents (RC4-128 and AES-128)
     with the empty password through the historical bp_open_* entry points,
     including the previously excluded Hioki and Lumix CropBox cases, so an
     encrypted case whose pdfinfo algorithm is RC4 or AES is classified
     "supported-encrypted" and is required exactly like an unencrypted case.
     An encrypted case with any other pdfinfo result is classified
     "unsupported-encrypted"; missing or unreadable metadata is "unknown".
     Every failure keeps its original status, exit code, error lines and
     message in the report; nothing is hidden, downgraded or rewritten.
     KNOWN_ENCRYPTED_ONLY_EXCLUSIONS is empty: its two old entries (Hioki and
     Lumix CropBox) became obsolete when encryption support landed, so no
     manual_real.py failure is accepted by the gate and the matrix requires a
     raw pass.  The exclusion accounting stays as an audited, inert path in
     case a future explicit decision is ever recorded; preflight rc=2,
     truncation, traceback and duplicate cases remain required failures.
     Other script/C tests get a light output scan that only notes encryption
     mentions.
     The top-level summary also carries a separate honest breakdown: cases
     whose pdfinfo says Encrypted: no, and encrypted cases whose pdfinfo
     algorithm is RC4/AES and which PASS, are counted as successes;
     unsupported-encrypted and unknown cases are reported separately and are
     never counted as successes even if a test happened to print PASS for one.
     --corpus-version v2 runs tests/manual_real.py against the explicit
     bench/manuals/v2 overlay (same strict hash checks and gate criteria); v1
     remains the default.  The summary reports total and unencrypted cases
     separately for either corpus version.
  5. ASan/UBSan: build sanitized static libraries with Make for all-off and
     all-on (ordinary flags, no fuzzing), generate ordinary valid font fixture
     PDFs (embedded Type0/Identity-H TrueType from manual_fonts, a simple
     TrueType WinAnsi font, a standard Type1 Helvetica page), then compile and
     run a small public-API harness (open, page info, text extraction, search,
     outlines, annotations, render at two sizes/thread counts, trim, close) on
     every fixture under AddressSanitizer + UndefinedBehaviorSanitizer with
     halt_on_error.  The same sanitized archives also build and run a separate
     image harness over every generated inline-image and stencil-image fixture
     from tests/inline.py and tests/stencil.py: it renders at the fixture's
     exact size and thread count through bp_open_memory/bp_render_page, checks
     pixels against the test's analytic expectation within its tolerance,
     checks serial-vs-parallel and inline-vs-XObject parity where the test
     does, and checks text extraction for the inline-text fixture.  This
     validates normal font/image handling only; it is not vulnerability
     research.

All build trees, logs, fixtures, harnesses and report.json live under the
scratch directory (default below).  Only this script is written in the project.
No git commands are run and the project tree is not modified.

Exit codes: 0 PASS, 1 FAIL, 2 INCOMPLETE (missing real sources, missing tools,
missing all-on prerequisites, missing font, or build source lists disagree).
"""

from __future__ import annotations

import argparse
import ctypes
import datetime as _dt
import hashlib
import importlib.util
import json
import os
import platform
import re
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path

DEFAULT_SCRATCH = Path(
    "/tmp/kret-no0bie/-home-no0bie-.kret-projects-bestpdf/"
    "e70fea9b-71ae-40d8-b0d5-a6090342252a/matrix"
)

FEATURES = ("freetype", "openjpeg", "jbig2dec", "lcms2")
MAKE_VAR = {
    "freetype": "FREETYPE",
    "openjpeg": "OPENJPEG",
    "jbig2dec": "JBIG2DEC",
    "lcms2": "LCMS2",
}
CMAKE_VAR = {
    "freetype": "KRET_PDF_FREETYPE",
    "openjpeg": "KRET_PDF_OPENJPEG",
    "jbig2dec": "KRET_PDF_JBIG2DEC",
    "lcms2": "KRET_PDF_LCMS2",
}
PKG_NAME = {
    "freetype": "freetype2",
    "openjpeg": "libopenjp2",
    "jbig2dec": "jbig2dec",
    "lcms2": "lcms2",
}
MACRO = {
    "freetype": "BP_HAVE_FREETYPE",
    "openjpeg": "BP_HAVE_OPENJPEG",
    "jbig2dec": "BP_HAVE_JBIG2DEC",
    "lcms2": "BP_HAVE_LCMS2",
}
ALL_MACROS = set(MACRO.values())

BUILD_TIMEOUT = 1800
CONFIGURE_TIMEOUT = 600
TEST_TIMEOUT = 300
PROBE_TIMEOUT = 180
SANITIZER_TIMEOUT = 180

LINK_ERROR_RE = re.compile(
    r"undefined reference to|collect2: error: ld returned|ld returned \d+ exit status|"
    r"ld: cannot find|ld: does not support|linker command failed|error: linker command failed|"
    r"ld\.lld: error|cannot find -l|unable to find library|error adding symbols"
)
ERROR_LINE_RE = re.compile(
    r"error:|undefined reference|ld returned|cannot find -l|No such file or directory|"
    r"fatal error:|Segmentation fault|AddressSanitizer|UndefinedBehaviorSanitizer|"
    r"runtime error:|LeakSanitizer|Killed|timed out"
)
SANITIZER_RE = re.compile(
    r"AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:|"
    r"SUMMARY: (?:AddressSanitizer|UndefinedBehaviorSanitizer)"
)
NATIVE_ARCH_RE = re.compile(r"(?:^|\s)(-march=native|-mcpu=native|-mtune=native)(?=\s|$)")
SCALAR_MAKE_CFLAGS = "-O3 -ffast-math -fno-finite-math-only"


# --------------------------------------------------------------------------- #
# small utilities
# --------------------------------------------------------------------------- #

def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def reset_dir(path: Path, scratch: Path) -> None:
    """Create path fresh, refusing to delete anything outside scratch."""
    rp = path.resolve()
    rs = scratch.resolve()
    if rp == rs or rs not in rp.parents:
        raise RuntimeError(f"refusing to reset directory outside scratch: {rp}")
    if path.exists():
        shutil.rmtree(path)
    path.mkdir(parents=True, exist_ok=True)


def tail_lines(text: str, n: int) -> list[str]:
    lines = [ln for ln in text.splitlines() if ln.strip()]
    return lines[-n:]


def error_lines(text: str, limit: int = 25) -> list[str]:
    out = []
    for ln in text.splitlines():
        s = ln.strip()
        if ERROR_LINE_RE.search(s):
            out.append(s[:500])
    return out[-limit:]


def run_cmd(cmd, *, cwd=None, env=None, timeout=None, log_path=None):
    """Run a command without a shell, capture output, optionally log it."""
    t0 = time.monotonic()
    timed_out = False
    try:
        proc = subprocess.run(
            [str(c) for c in cmd],
            cwd=str(cwd) if cwd is not None else None,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            errors="replace",
            timeout=timeout,
        )
        rc, out, err = proc.returncode, proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as exc:
        timed_out = True
        rc = -999
        out = exc.stdout.decode("utf-8", "replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode("utf-8", "replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
    except OSError as exc:
        rc, out, err = -998, "", f"{type(exc).__name__}: {exc}"
    dur = round(time.monotonic() - t0, 3)
    if log_path is not None:
        log_path.parent.mkdir(parents=True, exist_ok=True)
        with open(log_path, "w", encoding="utf-8") as f:
            f.write("$ " + shlex.join([str(c) for c in cmd]) + "\n")
            f.write(f"# rc={rc} duration_s={dur:.3f} cwd={cwd}\n")
            f.write("--- stdout ---\n" + out + "\n--- stderr ---\n" + err + "\n")
    return {
        "cmd": [str(c) for c in cmd],
        "rc": rc,
        "stdout": out,
        "stderr": err,
        "duration_s": dur,
        "timed_out": timed_out,
        "log": str(log_path) if log_path is not None else None,
    }


def combined_output(res) -> str:
    return (res.get("stdout") or "") + "\n" + (res.get("stderr") or "")


def tool_version(cmd) -> str:
    try:
        r = subprocess.run(list(cmd) + ["--version"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=15)
    except Exception as exc:  # noqa: BLE001 - reporting only
        return f"error: {exc}"
    text = (r.stdout or r.stderr or "").strip()
    return text.splitlines()[0] if text else ""


def find_dejavu_sans() -> Path | None:
    candidates = [
        os.environ.get("DEJAVU_SANS_TTF", ""),
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
        "/usr/local/share/fonts/DejaVuSans.ttf",
        "/Library/Fonts/DejaVuSans.ttf",
    ]
    for c in candidates:
        if c and Path(c).is_file():
            return Path(c)
    for root in ("/usr/share/fonts", "/usr/local/share/fonts", str(Path.home() / ".fonts")):
        p = Path(root)
        if p.is_dir():
            hits = sorted(p.rglob("DejaVuSans.ttf"))
            if hits:
                return hits[0]
    return None


# --------------------------------------------------------------------------- #
# preflight: source lists, tools, optional libraries, font
# --------------------------------------------------------------------------- #

def parse_make_sources(makefile: Path) -> list[str]:
    text = makefile.read_text(encoding="utf-8", errors="replace").replace("\\\n", " ")
    sources: list[str] = []
    for line in text.splitlines():
        m = re.match(r"^\s*SRCS\s*(?::=|\+=|\?=|=)\s*(.*)$", line)
        if not m:
            continue
        body = m.group(1).split("#", 1)[0]
        for tok in body.split():
            if tok.startswith("src/") and tok.endswith(".c") and tok not in sources:
                sources.append(tok)
    return sources


def parse_cmake_sources(cmake: Path) -> list[str]:
    text = cmake.read_text(encoding="utf-8", errors="replace")
    text = "\n".join(ln.split("#", 1)[0] for ln in text.splitlines())
    m = re.search(r"add_library\s*\(\s*kret_pdf_engine\b(.*?)\)", text, re.S)
    if not m:
        return []
    sources: list[str] = []
    for tok in m.group(1).split():
        tok = tok.strip('"')
        if tok.startswith("src/") and tok.endswith(".c") and tok not in sources:
            sources.append(tok)
    return sources


def probe_optional_pkgs() -> dict:
    pkg_config = shutil.which("pkg-config")
    info = {}
    for key, name in PKG_NAME.items():
        entry = {"package": name, "found": False, "version": None}
        if pkg_config:
            r = subprocess.run([pkg_config, "--exists", name], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            entry["found"] = r.returncode == 0
            if entry["found"]:
                v = subprocess.run([pkg_config, "--modversion", name], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                entry["version"] = (v.stdout or "").strip() or None
        info[key] = entry
    libs: list[str] = []
    if pkg_config and all(info[k]["found"] for k in FEATURES):
        r = subprocess.run(
            [pkg_config, "--libs"] + [PKG_NAME[k] for k in FEATURES],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        if r.returncode == 0:
            libs = shlex.split(r.stdout.strip())
    return {"pkg_config": pkg_config, "libs": info, "link_flags": libs}


def preflight(root: Path, scratch: Path, cc_cmd: list[str], tests_dir: Path) -> dict:
    pf: dict = {}
    missing_sources: list[str] = []
    preflight_errors: list[str] = []
    missing_tools: list[str] = []

    makefile = root / "Makefile"
    cmakefile = root / "CMakeLists.txt"
    make_sources: list[str] = []
    cmake_sources: list[str] = []
    if not makefile.is_file():
        preflight_errors.append("Makefile not found")
    else:
        make_sources = parse_make_sources(makefile)
        if not make_sources:
            preflight_errors.append("could not parse SRCS from Makefile")
    if not cmakefile.is_file():
        preflight_errors.append("CMakeLists.txt not found")
    else:
        cmake_sources = parse_cmake_sources(cmakefile)
        if not cmake_sources:
            preflight_errors.append("could not parse kret_pdf_engine sources from CMakeLists.txt")

    if make_sources and cmake_sources and set(make_sources) != set(cmake_sources):
        only_make = sorted(set(make_sources) - set(cmake_sources))
        only_cmake = sorted(set(cmake_sources) - set(make_sources))
        preflight_errors.append(
            f"Makefile and CMakeLists.txt source lists disagree: only Make={only_make}, only CMake={only_cmake}"
        )

    union_sources = sorted(set(make_sources) | set(cmake_sources))
    manifest = {}
    for rel in union_sources:
        p = root / rel
        if not p.is_file():
            missing_sources.append(rel)
        elif p.stat().st_size <= 0:
            missing_sources.append(rel + " (empty)")
        else:
            st = p.stat()
            manifest[rel] = {
                "size": st.st_size,
                "mtime_ns": st.st_mtime_ns,
                "sha256": sha256_file(p),
            }

    # Headers / non-C inputs the build needs.  Listed real files only.
    for rel in ("include/kret_pdf_engine.h", "third_party/stb_image.h", "third_party/stb_truetype.h"):
        p = root / rel
        if not p.is_file() or p.stat().st_size <= 0:
            missing_sources.append(rel)

    src_c_files = sorted(str(p.relative_to(root)) for p in (root / "src").glob("*.c")) if (root / "src").is_dir() else []
    unlisted_src = sorted(set(src_c_files) - set(union_sources))

    if not (tests_dir / "manual_fonts.py").is_file():
        preflight_errors.append("tests/manual_fonts.py not found")

    # required tools
    tools = {}
    for name, argv in (
        ("make", ["make"]),
        ("cmake", ["cmake"]),
        ("cc", cc_cmd),
        ("ar", ["ar"]),
        ("python3", [sys.executable]),
        ("pkg-config", ["pkg-config"]),
    ):
        exe = shutil.which(argv[0])
        tools[name] = {
            "path": exe,
            "version": tool_version(argv) if exe else None,
        }
        if exe is None:
            missing_tools.append(name)
    if tools["pkg-config"]["path"] is None:
        # pkg-config is optional for off builds, but all-on needs it here
        pass

    optional = probe_optional_pkgs()
    opt_found = {k: optional["libs"][k]["found"] for k in FEATURES}
    opt_missing = [k for k in FEATURES if not opt_found[k]]
    all_on_available = not opt_missing and bool(optional["link_flags"])

    font_path = find_dejavu_sans()

    pf.update(
        {
            "make_sources": make_sources,
            "cmake_sources": cmake_sources,
            "sources_match": set(make_sources) == set(cmake_sources) and bool(make_sources),
            "unlisted_src_c": unlisted_src,
            "missing_sources": missing_sources,
            "preflight_errors": preflight_errors,
            "missing_tools": missing_tools,
            "tools": tools,
            "optional_pkgs": optional["libs"],
            "optional_link_flags": optional["link_flags"],
            "optional_missing_for_all_on": opt_missing,
            "all_on_available": all_on_available,
            "font_path": str(font_path) if font_path else None,
            "makefile_sha256": sha256_file(makefile) if makefile.is_file() else None,
            "cmakelists_sha256": sha256_file(cmakefile) if cmakefile.is_file() else None,
            "source_manifest": manifest,
        }
    )
    return {
        "info": pf,
        "missing_sources": missing_sources,
        "preflight_errors": preflight_errors,
        "missing_tools": missing_tools,
        "all_on_available": all_on_available,
        "font_path": font_path,
        "optional_link_flags": optional["link_flags"],
    }


# --------------------------------------------------------------------------- #
# builds
# --------------------------------------------------------------------------- #

def shared_ext() -> str:
    return "dylib" if platform.system() == "Darwin" else "so"


def build_matrix():
    cfgs = [
        {"name": "make-all-on", "system": "make", "mode": "on", "linkage": "static+shared"},
        {"name": "make-all-off", "system": "make", "mode": "off", "linkage": "static+shared"},
        {"name": "cmake-all-on-static", "system": "cmake", "mode": "on", "linkage": "static"},
        {"name": "cmake-all-on-shared", "system": "cmake", "mode": "on", "linkage": "shared"},
        {"name": "cmake-all-off-static", "system": "cmake", "mode": "off", "linkage": "static"},
        {"name": "cmake-all-off-shared", "system": "cmake", "mode": "off", "linkage": "shared"},
        # Non-native scalar builds: host-native ISA tuning is disabled so the
        # portable scalar fallbacks are compiled and exercised as well.
        {"name": "make-all-on-nonative-scalar", "system": "make", "mode": "on", "linkage": "static+shared", "native_arch": False},
        {"name": "make-all-off-nonative-scalar", "system": "make", "mode": "off", "linkage": "static+shared", "native_arch": False},
        {"name": "cmake-all-on-nonative-scalar-static", "system": "cmake", "mode": "on", "linkage": "static", "native_arch": False},
        {"name": "cmake-all-on-nonative-scalar-shared", "system": "cmake", "mode": "on", "linkage": "shared", "native_arch": False},
        {"name": "cmake-all-off-nonative-scalar-static", "system": "cmake", "mode": "off", "linkage": "static", "native_arch": False},
        {"name": "cmake-all-off-nonative-scalar-shared", "system": "cmake", "mode": "off", "linkage": "shared", "native_arch": False},
    ]
    return cfgs


def native_arch_flags_in_text(text: str) -> list[str]:
    """Host-native ISA flags found in compiler command text, sorted unique."""
    return sorted(set(m.group(1) for m in NATIVE_ARCH_RE.finditer(text or "")))


def compile_command_text(build_dir: Path, combined: str) -> str:
    """Compiler command text for a build: compile_commands.json when present."""
    cc_json = build_dir / "compile_commands.json"
    if cc_json.is_file():
        try:
            entries = json.loads(cc_json.read_text(encoding="utf-8"))
            cmds = []
            for e in entries:
                cmd = e.get("command")
                if not cmd:
                    cmd = " ".join(e.get("arguments", []))
                cmds.append(cmd)
            if cmds:
                return "\n".join(cmds)
        except Exception:  # noqa: BLE001
            pass
    return combined


def artifact_entry(path: Path) -> dict:
    exists = path.is_file() and path.stat().st_size > 0
    entry = {"path": str(path), "exists": exists}
    if exists:
        entry["size"] = path.stat().st_size
        entry["sha256"] = sha256_file(path)
    return entry


def parse_make_macros(log_text: str) -> tuple[list[str], str]:
    found = set()
    compile_lines = 0
    for line in log_text.splitlines():
        if " -c " in line and re.search(r"-c\s+\S+\.c\b", line):
            compile_lines += 1
            for m in re.finditer(r"-D\s*(BP_HAVE_[A-Z0-9_]+)", line):
                found.add(m.group(1))
    if compile_lines == 0:
        for m in re.finditer(r"-D\s*(BP_HAVE_[A-Z0-9_]+)", log_text):
            found.add(m.group(1))
        return sorted(found & ALL_MACROS), "log-scan-no-compile-lines"
    return sorted(found & ALL_MACROS), "compile-log"


def parse_cmake_macros(build_dir: Path) -> tuple[list[str], str]:
    cc_json = build_dir / "compile_commands.json"
    if not cc_json.is_file():
        return [], "compile_commands.json missing"
    try:
        entries = json.loads(cc_json.read_text(encoding="utf-8"))
    except Exception as exc:  # noqa: BLE001
        return [], f"compile_commands.json unreadable: {exc}"
    found = set()
    for e in entries:
        cmd = e.get("command")
        if not cmd:
            cmd = " ".join(e.get("arguments", []))
        for m in re.finditer(r"-D\s*(BP_HAVE_[A-Z0-9_]+)", cmd):
            found.add(m.group(1))
    return sorted(found & ALL_MACROS), "compile_commands.json"


def build_one(cfg, *, root, scratch, jobs, all_on_available, optional_link_flags) -> dict:
    name = cfg["name"]
    entry = {
        "config": name,
        "build_system": cfg["system"],
        "mode": cfg["mode"],
        "linkage": cfg["linkage"],
        "native_arch": cfg.get("native_arch", True),
        "non_native_scalar": cfg.get("native_arch", True) is False,
        "compile_native_arch_flags": [],
        "status": "FAIL",
        "ok": False,
        "required": True,
        "build_dir": str(scratch / "build" / name),
        "duration_s": 0.0,
        "returncode": None,
        "configure_returncode": None,
        "failure_kind": None,
        "reason": None,
        "macros": [],
        "macro_source": None,
        "expected_macros": sorted(ALL_MACROS) if cfg["mode"] == "on" else [],
        "missing_macros": [],
        "unexpected_macros": [],
        "warnings": 0,
        "error_lines": [],
        "logs": {},
        "artifacts": {},
    }
    if cfg["mode"] == "on" and not all_on_available:
        entry["status"] = "UNAVAILABLE"
        entry["reason"] = "all-on prerequisites missing (pkg-config optional libraries)"
        return entry

    build_dir = scratch / "build" / name
    reset_dir(build_dir, scratch)
    logs_dir = scratch / "logs"
    logs_dir.mkdir(parents=True, exist_ok=True)
    ext = shared_ext()
    t0 = time.monotonic()
    combined = ""

    if cfg["system"] == "make":
        toggles = [f"{MAKE_VAR[k]}={1 if cfg['mode'] == 'on' else 0}" for k in FEATURES]
        cmd = ["make", "-C", str(root), f"-j{jobs}", f"BUILD_DIR={build_dir}", *toggles]
        if cfg.get("native_arch", True) is False:
            # Empty ARCH_FLAGS removes -march=native/-mcpu=native; explicit
            # CFLAGS keeps a stray environment CFLAGS from re-enabling it.
            cmd += ["ARCH_FLAGS=", f"CFLAGS={SCALAR_MAKE_CFLAGS}"]
        cmd += ["all"]
        log_path = logs_dir / f"build-{name}.log"
        res = run_cmd(cmd, cwd=root, timeout=BUILD_TIMEOUT, log_path=log_path)
        combined = combined_output(res)
        entry["logs"]["build"] = str(log_path)
        entry["returncode"] = res["rc"]
        entry["duration_s"] = round(time.monotonic() - t0, 3)

        st = artifact_entry(build_dir / "libkret_pdf_engine.a")
        sh = artifact_entry(build_dir / f"libkret_pdf_engine.{ext}")
        entry["artifacts"] = {"static": st, "shared": sh}
        macros, msrc = parse_make_macros(combined)
        entry["macros"], entry["macro_source"] = macros, msrc
        entry["compile_native_arch_flags"] = native_arch_flags_in_text(combined)

        if res["timed_out"]:
            entry["failure_kind"] = "timeout"
            entry["reason"] = f"make timed out after {BUILD_TIMEOUT}s"
        elif res["rc"] != 0:
            kind = "link" if LINK_ERROR_RE.search(combined) else "compile"
            entry["failure_kind"] = kind
            entry["reason"] = f"make failed with rc={res['rc']} ({kind})"
        elif not st["exists"] or not sh["exists"]:
            entry["failure_kind"] = "artifact"
            missing = [k for k, v in (("static", st), ("shared", sh)) if not v["exists"]]
            entry["reason"] = f"expected artifact missing after make: {', '.join(missing)}"
        else:
            entry["returncode"] = 0

    else:  # cmake
        shared = cfg["linkage"] == "shared"
        conf_cmd = [
            "cmake", "-S", str(root), "-B", str(build_dir),
            "-DCMAKE_BUILD_TYPE=Release",
            f"-DBUILD_SHARED_LIBS={'ON' if shared else 'OFF'}",
            "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
        ] + [f"-D{CMAKE_VAR[k]}={'ON' if cfg['mode'] == 'on' else 'OFF'}" for k in FEATURES]
        if cfg.get("native_arch", True) is False:
            conf_cmd.append("-DKRET_PDF_NATIVE_ARCH=OFF")
        conf_log = logs_dir / f"build-{name}-configure.log"
        build_log = logs_dir / f"build-{name}.log"
        conf = run_cmd(conf_cmd, cwd=root, timeout=CONFIGURE_TIMEOUT, log_path=conf_log)
        entry["logs"]["configure"] = str(conf_log)
        entry["configure_returncode"] = conf["rc"]
        combined = combined_output(conf)
        if conf["rc"] != 0 or conf["timed_out"]:
            entry["returncode"] = conf["rc"]
            entry["failure_kind"] = "timeout" if conf["timed_out"] else "configure"
            entry["reason"] = "cmake configure timed out" if conf["timed_out"] else f"cmake configure failed with rc={conf['rc']}"
            entry["duration_s"] = round(time.monotonic() - t0, 3)
            entry["artifacts"] = {
                "static": artifact_entry(build_dir / "libkret_pdf_engine.a"),
                "shared": artifact_entry(build_dir / f"libkret_pdf_engine.{ext}"),
            }
            entry["warnings"] = len(re.findall(r"\bwarning:", combined))
            entry["error_lines"] = error_lines(combined)
            entry["compile_native_arch_flags"] = native_arch_flags_in_text(combined)
            return entry

        build_cmd = ["cmake", "--build", str(build_dir), "--parallel", str(jobs)]
        res = run_cmd(build_cmd, cwd=root, timeout=BUILD_TIMEOUT, log_path=build_log)
        entry["logs"]["build"] = str(build_log)
        combined = combined_output(conf) + "\n" + combined_output(res)
        entry["returncode"] = res["rc"]
        entry["duration_s"] = round(time.monotonic() - t0, 3)

        st = artifact_entry(build_dir / "libkret_pdf_engine.a")
        sh = artifact_entry(build_dir / f"libkret_pdf_engine.{ext}")
        entry["artifacts"] = {"static": st, "shared": sh}
        macros, msrc = parse_cmake_macros(build_dir)
        entry["macros"], entry["macro_source"] = macros, msrc
        entry["compile_native_arch_flags"] = native_arch_flags_in_text(
            compile_command_text(build_dir, combined)
        )

        if res["timed_out"]:
            entry["failure_kind"] = "timeout"
            entry["reason"] = f"cmake --build timed out after {BUILD_TIMEOUT}s"
        elif res["rc"] != 0:
            kind = "link" if LINK_ERROR_RE.search(combined) else "compile"
            entry["failure_kind"] = kind
            entry["reason"] = f"cmake --build failed with rc={res['rc']} ({kind})"
        else:
            expected_art = sh if shared else st
            if not expected_art["exists"]:
                entry["failure_kind"] = "artifact"
                entry["reason"] = f"expected {'shared' if shared else 'static'} artifact missing after cmake --build"
            else:
                entry["returncode"] = 0

    entry["warnings"] = len(re.findall(r"\bwarning:", combined))
    entry["error_lines"] = error_lines(combined)

    expected = set(entry["expected_macros"])
    observed = set(entry["macros"])
    entry["missing_macros"] = sorted(expected - observed)
    entry["unexpected_macros"] = sorted((observed & ALL_MACROS) - expected) if cfg["mode"] == "off" else []

    if entry["failure_kind"] is None:
        if entry["missing_macros"]:
            entry["failure_kind"] = "feature-mismatch"
            entry["reason"] = "all-on build did not define expected macros: " + ", ".join(entry["missing_macros"])
        elif entry["unexpected_macros"]:
            entry["failure_kind"] = "feature-mismatch"
            entry["reason"] = "all-off build defined optional macros: " + ", ".join(entry["unexpected_macros"])

    if entry["failure_kind"] is None and cfg.get("native_arch", True) is False:
        if entry["compile_native_arch_flags"]:
            entry["failure_kind"] = "native-arch"
            entry["reason"] = (
                "non-native scalar build compiled with host-native ISA flags: "
                + ", ".join(entry["compile_native_arch_flags"])
            )

    entry["ok"] = entry["failure_kind"] is None
    entry["status"] = "PASS" if entry["ok"] else "FAIL"
    if entry["ok"]:
        entry["reason"] = None
    return entry


# --------------------------------------------------------------------------- #
# static link probes and shared dlopen checks
# --------------------------------------------------------------------------- #

PROBE_C = r'''
#include "kret_pdf_engine.h"
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc == 0x7fffffff) {
        char err[32];
        bp_doc *d = bp_open_file(argv[0], err, sizeof err);
        bp_close(d);
        bp_doc *m = bp_open_memory((const unsigned char *)"", 0, err, sizeof err);
        bp_close(m);
        bp_page_box box;
        (void)bp_page_info(d, 0, &box);
        (void)bp_page_count(d);
        (void)bp_render_page(d, 0, 1, 1, 0, 0);
        bp_text_span *spans = 0; int nspans = 0;
        (void)bp_extract_text(d, 0, &spans, &nspans);
        bp_free_text_spans(spans, nspans);
        bp_search_hit *hits = 0;
        (void)bp_search_text(d, "x", &hits, &nspans, 1);
        bp_free_search_hits(hits);
        bp_outline_item *outl = 0;
        (void)bp_get_outlines(d, &outl, &nspans, 1);
        bp_free_outlines(outl, nspans);
        bp_annot *ann = 0;
        (void)bp_get_annotations(d, 0, &ann, &nspans);
        bp_free_annotations(ann, nspans);
        bp_trim_caches(d);
    }
    const char *v = bp_version();
    printf("link probe ok: %s\n", v ? v : "(null)");
    return v ? 0 : 1;
}
'''


def link_libs(mode: str, optional_link_flags: list[str]) -> list[str]:
    libs = list(optional_link_flags) if mode == "on" else []
    # OpenSSL libcrypto is an unconditional engine dependency (PDF decryption),
    # in all optional-feature configurations, so static probes/tests link it too.
    libs += ["-lz", "-lm", "-lcrypto"]
    if platform.system() != "Darwin":
        libs += ["-lpthread"]
    return libs


def probe_static_links(configs, *, root, scratch, cc_cmd, optional_link_flags) -> list[dict]:
    probe_dir = scratch / "probe"
    reset_dir(probe_dir, scratch)
    probe_src = probe_dir / "link_probe.c"
    probe_src.write_text(PROBE_C, encoding="utf-8")
    probes = []
    for cfg in configs:
        st = cfg["artifacts"].get("static") or {}
        if not st.get("exists"):
            continue
        name = cfg["config"]
        archive = Path(st["path"])
        bin_path = probe_dir / f"probe-{name}"
        log_path = scratch / "logs" / f"link-probe-{name}.log"
        if platform.system() == "Darwin":
            archive_args = [f"-Wl,-force_load,{archive}"]
        else:
            archive_args = ["-Wl,--whole-archive", str(archive), "-Wl,--no-whole-archive"]
        cmd = (
            cc_cmd
            + ["-std=c11", "-O2", "-I", str(root / "include"), str(probe_src)]
            + archive_args
            + link_libs(cfg["mode"], optional_link_flags)
            + ["-o", str(bin_path)]
        )
        res = run_cmd(cmd, cwd=root, timeout=PROBE_TIMEOUT, log_path=log_path)
        combined = combined_output(res)
        entry = {
            "config": name,
            "archive": str(archive),
            "compile_rc": res["rc"],
            "compile_duration_s": res["duration_s"],
            "run_rc": None,
            "ok": False,
            "reason": None,
            "stdout": None,
            "error_lines": error_lines(combined),
            "log": str(log_path),
        }
        if res["rc"] == 0 and not res["timed_out"]:
            run = run_cmd([str(bin_path)], cwd=scratch, timeout=60, log_path=scratch / "logs" / f"link-probe-run-{name}.log")
            entry["run_rc"] = run["rc"]
            entry["stdout"] = (run["stdout"] or "").strip()
            if run["rc"] == 0 and "link probe ok:" in (run["stdout"] or ""):
                entry["ok"] = True
            else:
                entry["reason"] = f"link probe executable failed rc={run['rc']}"
        else:
            kind = "link" if LINK_ERROR_RE.search(combined) else "compile"
            entry["reason"] = f"static link probe {kind} failed rc={res['rc']}"
        probes.append(entry)
    return probes


def dlopen_checks(shared_configs) -> list[dict]:
    out = []
    for cfg in shared_configs:
        sh = cfg["artifacts"]["shared"]
        entry = {"config": cfg["config"], "library": sh["path"], "ok": False, "version": None, "error": None}
        try:
            lib = ctypes.CDLL(sh["path"])
            lib.bp_version.argtypes = []
            lib.bp_version.restype = ctypes.c_char_p
            ver = lib.bp_version()
            entry["version"] = ver.decode("utf-8", "replace") if ver else None
            entry["ok"] = bool(ver)
            if not ver:
                entry["error"] = "bp_version() returned NULL"
        except Exception as exc:  # noqa: BLE001
            entry["error"] = f"{type(exc).__name__}: {exc}"
        out.append(entry)
    return out


# --------------------------------------------------------------------------- #
# encryption classification: pdfinfo metadata for tests/manual_real.py cases
# --------------------------------------------------------------------------- #

# Explicit known encrypted-only exclusions for tests/manual_real.py failures.
# This registry is now EMPTY: its two former entries, cropbox_lumix_cautions_p10
# (RC4) and cropbox_hioki_options_p10 (AES), were obsolete once the engine gained
# Standard security handler decryption (RC4-128 and AES-128).  Both are now
# required cases that must pass on their own.  The accounting code below stays
# as an audited, inert path; with no configured names no failure is ever
# accepted, and raw test status/failures always stay in the report.
KNOWN_ENCRYPTED_ONLY_EXCLUSIONS: dict[str, str] = {}

# pdfinfo renders the Encrypted line as e.g. "yes (print:yes copy:no ... algorithm:RC4)"
# or "algorithm:AES".  Those are the algorithms the engine's Standard security
# handler (revision 3/4, 128-bit) decrypts; anything else stays unsupported.
PDFINFO_SUPPORTED_ENCRYPTION_RE = re.compile(r"algorithm:(?:RC4|AES)(?=[\s),;]|$)")
PDFINFO_TIMEOUT = 30
PDFINFO_CACHE: dict[str, dict] = {}
MANUAL_REAL_CASE_RE = re.compile(r"^\[(PASS|FAIL)\]\s+(\S+)\b(.*)$")
ENCRYPT_MENTION_RE = re.compile(
    r"\bencrypt(?:ed|ion|s)?\b|/Encrypt\b|\bdecrypt(?:ed|ion|ing)?\b|\bpassword[- ]protected\b",
    re.I,
)


def parse_pdfinfo_encrypted(stdout: str) -> tuple[bool | None, str | None]:
    """Read pdfinfo's ``Encrypted:`` line: (True/False/None, raw value or None)."""
    for line in stdout.splitlines():
        if line.startswith("Encrypted:"):
            value = line.split(":", 1)[1].strip()
            if not value:
                return None, None
            lowered = value.lower()
            if lowered == "no" or lowered.startswith("no "):
                return False, value
            if lowered == "yes" or lowered.startswith("yes ") or lowered.startswith("yes("):
                return True, value
            return None, value
    return None, None


def probe_pdfinfo_encryption(pdf: Path) -> dict:
    """pdfinfo metadata for one corpus PDF (cached).  Read-only: it never
    changes how a test result is judged."""
    key = str(pdf)
    if key in PDFINFO_CACHE:
        return PDFINFO_CACHE[key]
    exe = shutil.which("pdfinfo")
    info: dict = {
        "pdf": key, "exists": pdf.is_file(), "pdfinfo": exe,
        "encrypted": None, "encryption": None, "pages": None, "error": None,
    }
    if not info["exists"]:
        info["error"] = "PDF not found"
    elif not exe:
        info["error"] = "pdfinfo not installed"
    else:
        env = os.environ.copy()
        env["LC_ALL"] = "C"
        env["LANG"] = "C"
        try:
            proc = subprocess.run(
                [exe, str(pdf)], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, timeout=PDFINFO_TIMEOUT, env=env,
            )
        except subprocess.TimeoutExpired:
            info["error"] = f"pdfinfo timed out after {PDFINFO_TIMEOUT}s"
        except OSError as exc:
            info["error"] = f"pdfinfo failed to start: {type(exc).__name__}: {exc}"
        else:
            so = (proc.stdout or b"").decode("utf-8", "replace")
            se = (proc.stderr or b"").decode("utf-8", "replace")
            enc, raw = parse_pdfinfo_encrypted(so)
            info["encrypted"], info["encryption"] = enc, raw
            m = re.search(r"^Pages:\s*(\d+)", so, re.MULTILINE)
            if m:
                info["pages"] = int(m.group(1))
            if proc.returncode != 0:
                detail = (se.strip() or so.strip() or "no output")[:240]
                # pdfinfo can fail on a PDF that needs a user password; the
                # Encrypted line it printed is still kept.
                info["error"] = f"pdfinfo exited with code {proc.returncode}: {detail}"
    PDFINFO_CACHE[key] = info
    return info


def manual_real_case_table(tests_dir: Path,
                           corpus_version: str = "v1") -> tuple[dict[str, dict], str | None]:
    """name -> corpus PDF for every case in tests/manual_real.py CASES."""
    path = tests_dir / "manual_real.py"
    try:
        spec = importlib.util.spec_from_file_location("manual_real_for_matrix", str(path))
        if spec is None or spec.loader is None:
            return {}, "cannot load tests/manual_real.py"
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
    except Exception as exc:  # noqa: BLE001
        return {}, f"cannot read tests/manual_real.py CASES: {type(exc).__name__}: {exc}"
    corpus_env = os.environ.get("KRET_PDF_CORPUS")
    if corpus_env:
        corpus = Path(corpus_env)
    elif corpus_version == "v2":
        corpus = Path(getattr(mod, "V2_DEFAULT_CORPUS", ""))
    else:
        corpus = Path(getattr(mod, "DEFAULT_CORPUS", ""))
    table: dict[str, dict] = {}
    for case in getattr(mod, "CASES", ()):
        try:
            name = str(case["name"])
            filename = str(case["filename"])
            manifest = case.get("manifest")
        except Exception:  # noqa: BLE001
            continue
        rel = f"technical/{filename}" if manifest is None else f"{manifest}/{filename}"
        table[name] = {
            "name": name,
            "rel": rel,
            "pdf": corpus / rel,
            "kind": case.get("kind"),
            "note": case.get("note"),
        }
    return table, None


def scan_output_encryption(stdout: str, stderr: str) -> dict:
    """Light output scan for non-manual_real runs: records encryption mentions
    without judging or altering the run."""
    mentions = []
    for stream, text in (("stdout", stdout or ""), ("stderr", stderr or "")):
        for lineno, line in enumerate(text.splitlines(), 1):
            if ENCRYPT_MENTION_RE.search(line):
                mentions.append({"stream": stream, "line": lineno, "text": line.strip()[:300]})
    return {
        "source": "test-output-scan",
        "output_mentions_encryption": bool(mentions),
        "mention_count": len(mentions),
        "mentions": mentions[:50],
    }


def classify_manual_real_encryption(stdout: str, stderr: str, tests_dir: Path,
                                    corpus_version: str = "v1") -> dict:
    """Attach pdfinfo Encrypted: metadata to each manual_real.py case result.

    A case on an unencrypted PDF is classified "unencrypted".  An encrypted PDF
    whose pdfinfo line names algorithm RC4 or AES, and which pdfinfo read without
    a probe error (the empty user password opened it), is "supported-encrypted":
    the engine now decrypts Standard revision 3/4 RC4-128/AES-128 documents, so
    its PASS is a real success and its FAIL is a required failure.  Any other
    encrypted PDF is "unsupported-encrypted" and missing/unreadable metadata is
    "unknown".  Statuses, exit codes, error lists and failure strings stay
    exactly as the test printed them.
    """
    text = (stdout or "") + "\n" + (stderr or "")
    table, table_error = manual_real_case_table(tests_dir, corpus_version)
    order: list[str] = []
    seen: dict[str, dict] = {}
    current: dict | None = None
    for line in text.splitlines():
        m = MANUAL_REAL_CASE_RE.match(line)
        if m:
            name = m.group(2)
            if name in seen:
                seen[name]["duplicate"] = True
                continue
            current = {"status": m.group(1), "errors": [], "duplicate": False}
            seen[name] = current
            order.append(name)
        elif current is not None and line.strip().startswith("error:"):
            current["errors"].append(line.strip()[:500])
    cases: list[dict] = []
    summary = {
        "cases_seen": 0,
        "cases_total_in_manual_real": len(table),
        "supported-encrypted": {"passed": 0, "failed": 0, "names": []},
        "unsupported-encrypted": {"passed": 0, "failed": 0, "names": []},
        "unencrypted": {"passed": 0, "failed": 0, "names": []},
        "unknown": {"passed": 0, "failed": 0, "names": []},
    }
    failed_enc: list[str] = []
    failed_supported: list[str] = []
    failed_unenc: list[str] = []
    failed_unknown: list[str] = []
    for name in order:
        res = seen[name]
        meta = table.get(name)
        entry: dict = {
            "name": name,
            "status": res["status"],
            "errors": res["errors"],
            "kind": meta.get("kind") if meta else None,
            "pdf": meta["rel"] if meta else None,
            "found_in_manual_real_cases": meta is not None,
            "encrypted": None,
            "encryption": None,
            "classification": "unknown",
        }
        if meta is None:
            entry["probe_error"] = "case is not listed in tests/manual_real.py CASES"
        else:
            probe = probe_pdfinfo_encryption(meta["pdf"])
            entry["encrypted"] = probe["encrypted"]
            entry["encryption"] = probe["encryption"]
            entry["pages"] = probe["pages"]
            entry["pdf_exists"] = probe["exists"]
            if probe["error"]:
                entry["probe_error"] = probe["error"]
            if probe["encrypted"] is True:
                if (not probe["error"]
                        and PDFINFO_SUPPORTED_ENCRYPTION_RE.search(probe["encryption"] or "")):
                    entry["classification"] = "supported-encrypted"
                else:
                    entry["classification"] = "unsupported-encrypted"
            elif probe["encrypted"] is False:
                entry["classification"] = "unencrypted"
        cases.append(entry)
        summary["cases_seen"] += 1
        cls = entry["classification"]
        failed = res["status"] != "PASS"
        bucket = summary[cls]
        bucket["passed" if not failed else "failed"] += 1
        bucket["names"].append(name)
        if failed:
            if cls == "supported-encrypted":
                failed_supported.append(name)
            elif cls == "unsupported-encrypted":
                failed_enc.append(name)
            elif cls == "unencrypted":
                failed_unenc.append(name)
            else:
                failed_unknown.append(name)
    duplicate_cases = [name for name in order if seen[name].get("duplicate")]
    summary["failed_supported_encrypted_cases"] = failed_supported
    summary["failed_unsupported_encrypted_cases"] = failed_enc
    summary["failed_unencrypted_cases"] = failed_unenc
    summary["failed_unknown_cases"] = failed_unknown
    summary["duplicate_cases"] = duplicate_cases
    if table_error:
        summary["cases_table_error"] = table_error
    out: dict = {
        "source": "pdfinfo-metadata+manual_real-cases",
        "note": (
            "Encrypted corpus cases whose pdfinfo algorithm is RC4 or AES (and whose probe "
            "succeeded) are classified supported-encrypted: the engine decrypts Standard "
            "revision 3/4 RC4-128/AES-128, so they are required like unencrypted cases. "
            "Other encrypted cases are unsupported-encrypted. Classifications never change "
            "a case status, the run exit code, its error lines or any reported failure; the "
            "matrix gate requires a raw pass because KNOWN_ENCRYPTED_ONLY_EXCLUSIONS is empty "
            "(any failure is a failure)."
        ),
        "cases": cases,
        "summary": summary,
    }
    if table_error:
        out["cases_table_error"] = table_error
    return out


def classify_run_encryption(script: Path, stdout: str, stderr: str,
                            corpus_version: str = "v1") -> dict:
    if script.stem == "manual_real":
        return classify_manual_real_encryption(
            stdout, stderr, script.parent, corpus_version
        )
    return scan_output_encryption(stdout, stderr)


def known_encrypted_only_exclusion_accounting(tr: dict) -> dict:
    """Explicitly account for user-approved known encrypted-only manual_real failures.

    Pure reporting/accounting over a finished run record.  It never changes the
    raw test status, returncode, error lines or per-case results.  Acceptance is
    deliberately narrow: returncode must be 1 (a normal failure-only run, not a
    preflight rc=2 or a crash), there must be no traceback, duplicate or missing
    case lines, no failing unencrypted or unknown-encryption case, and every
    failed case must be named in KNOWN_ENCRYPTED_ONLY_EXCLUSIONS and confirmed
    Encrypted: yes by pdfinfo (with the PDF present and no probe error).
    Anything else stays a failure.
    """
    out: dict = {
        "source": "tests/manual_matrix.py KNOWN_ENCRYPTED_ONLY_EXCLUSIONS",
        "applied": False,
        "accepted_cases": [],
        "unexpected_failed_cases": [],
        "reason": None,
    }
    if tr.get("test") != "manual_real.py":
        out["reason"] = "not manual_real.py"
        return out
    enc = tr.get("encryption") or {}
    if enc.get("source") != "pdfinfo-metadata+manual_real-cases":
        out["reason"] = "no pdfinfo/manual_real classification available"
        return out
    summary = enc.get("summary") or {}
    cases = enc.get("cases") or []
    if summary.get("cases_table_error") or enc.get("cases_table_error"):
        out["reason"] = "manual_real CASES table could not be loaded"
        return out
    if tr.get("timed_out"):
        out["reason"] = "manual_real timed out"
        return out
    rc = tr.get("returncode")
    if rc != 1:
        out["reason"] = f"manual_real returncode {rc}, expected 1 for a failure-only run"
        return out
    if tr.get("traceback"):
        out["reason"] = "manual_real output contains a traceback"
        return out
    if summary.get("duplicate_cases"):
        out["unexpected_failed_cases"] = list(summary["duplicate_cases"])
        out["reason"] = "duplicate manual_real case result lines"
        return out
    total = summary.get("cases_total_in_manual_real")
    seen = summary.get("cases_seen")
    if not isinstance(total, int) or total <= 0 or seen != total:
        out["reason"] = f"manual_real reported {seen} of {total} CASES entries"
        return out
    failed_unenc = list(summary.get("failed_unencrypted_cases") or [])
    failed_unknown = list(summary.get("failed_unknown_cases") or [])
    failed_enc = list(summary.get("failed_unsupported_encrypted_cases") or [])
    failed_supported = list(summary.get("failed_supported_encrypted_cases") or [])
    if failed_unenc or failed_unknown or failed_supported:
        out["unexpected_failed_cases"] = failed_unenc + failed_unknown + failed_supported
        out["reason"] = (
            "failing unencrypted, supported-encrypted or unknown-encryption cases "
            "are never excluded"
        )
        return out
    failed_entries = [
        c for c in cases
        if isinstance(c, dict) and c.get("status") != "PASS"
    ]
    by_name = {
        str(c.get("name")): c for c in cases if isinstance(c, dict)
    }
    failed_names = sorted(str(c.get("name")) for c in failed_entries)
    if failed_names != sorted(failed_enc):
        out["unexpected_failed_cases"] = sorted(set(failed_names) ^ set(failed_enc))
        out["reason"] = "failed case lines and classification summary disagree"
        return out
    if len(failed_names) != len(set(failed_names)):
        out["unexpected_failed_cases"] = sorted(
            {n for n in failed_names if failed_names.count(n) > 1}
        )
        out["reason"] = "duplicate failed case names"
        return out
    accepted: list[dict] = []
    rejected: list[dict] = []
    for name in failed_names:
        entry = by_name.get(name) or {}
        why = KNOWN_ENCRYPTED_ONLY_EXCLUSIONS.get(name)
        if why is None:
            rejected.append({"name": name, "reason": "not in KNOWN_ENCRYPTED_ONLY_EXCLUSIONS"})
            continue
        if entry.get("classification") != "unsupported-encrypted" or entry.get("encrypted") is not True:
            rejected.append({"name": name, "reason": "pdfinfo did not confirm Encrypted: yes"})
            continue
        if entry.get("found_in_manual_real_cases") is not True:
            rejected.append({"name": name, "reason": "case is not listed in tests/manual_real.py CASES"})
            continue
        if entry.get("pdf_exists") is not True:
            rejected.append({"name": name, "reason": "corpus PDF missing"})
            continue
        if entry.get("probe_error"):
            rejected.append({"name": name, "reason": f"pdfinfo probe error: {entry['probe_error']}"})
            continue
        accepted.append({
            "name": name,
            "pdf": entry.get("pdf"),
            "encryption": entry.get("encryption"),
            "reason": why,
            "raw_status": entry.get("status"),
            "errors": list(entry.get("errors") or []),
        })
    if rejected:
        out["unexpected_failed_cases"] = [r["name"] for r in rejected]
        out["rejected_cases"] = rejected
        out["reason"] = "failure outside the confirmed known encrypted-only exclusions"
        return out
    if not accepted:
        out["reason"] = "no failing cases"
        return out
    out["applied"] = True
    out["accepted_cases"] = accepted
    out["raw_returncode"] = rc
    out["raw_status"] = tr.get("status")
    out["reason"] = (
        "all manual_real failures are user-approved known encrypted-only cases "
        "confirmed Encrypted: yes by pdfinfo"
    )
    return out


def feature_run_accepted(tr: dict) -> bool:
    """Gate outcome: raw pass, or a manual_real failure fully accounted for by
    the explicit known encrypted-only exclusions.  Raw ok/status never change."""
    if tr.get("ok"):
        return True
    acct = tr.get("known_encrypted_only_exclusions") or {}
    return bool(acct.get("applied"))


def build_unencrypted_breakdown(feature_runs: list[dict]) -> dict:
    """Separate, honest per-case breakdown for manual_real corpus cases.

    Cases whose Poppler pdfinfo metadata says "Encrypted: no" count in the
    unencrypted totals.  Encrypted cases pdfinfo reports with algorithm RC4 or
    AES (and whose probe succeeded) are classified "supported-encrypted": the
    engine decrypts Standard revision 3/4 RC4-128/AES-128, so a PASS there is a
    real success and counts in its own bucket and in counted_as_successes.
    Unsupported-encrypted and unknown cases are reported separately; a PASS
    printed for one of those is recorded as printed_pass_not_counted and is
    never counted as a success.  Existing run/test gates are not affected by
    this breakdown.
    """
    out: dict = {
        "source": "pdfinfo Encrypted: metadata + tests/manual_real.py per-case status",
        "note": (
            "Unencrypted cases (pdfinfo Encrypted: no) and supported-encrypted cases "
            "(pdfinfo algorithm RC4/AES with a successful probe) count as successes. "
            "Unsupported-encrypted and unknown cases are listed separately and are "
            "never counted as successes, even if the test printed PASS for one. "
            "This breakdown does not change any gate status or failure."
        ),
        "runs": 0,
        "counted_as_successes": 0,
        "unencrypted_counted_as_successes": 0,
        "encrypted_counted_as_successes": 0,
        "cases": {
            "unencrypted": {"passed": 0, "failed": 0},
            "supported_encrypted": {"passed": 0, "failed": 0},
            "unsupported_encrypted_not_counted": {"printed_pass_not_counted": 0, "failed": 0},
            "unknown_not_counted": {"printed_pass_not_counted": 0, "failed": 0},
        },
        "distinct": {
            "unencrypted_cases_total": 0,
            "unencrypted_cases_passed_in_every_run": [],
            "unencrypted_cases_failed_in_any_run": [],
            "supported_encrypted_cases_total": 0,
            "supported_encrypted_cases_passed_in_every_run": [],
            "supported_encrypted_cases_failed_in_any_run": [],
            "encrypted_cases": [],
            "encrypted_cases_printed_pass_not_counted": [],
        },
        "per_run": [],
    }
    seen_unenc: dict[str, dict] = {}
    seen_supported: dict[str, dict] = {}
    seen_enc: dict[str, dict] = {}

    def note_pass_or_fail(seen: dict[str, dict], name: str, case: dict,
                          printed_pass: bool, config) -> None:
        rec = seen.setdefault(name, {
            "name": name,
            "pdf": case.get("pdf"),
            "appearances": 0,
            "passed": 0,
            "failed": 0,
            "passed_configs": [],
            "failed_configs": [],
        })
        rec["appearances"] += 1
        rec["passed" if printed_pass else "failed"] += 1
        (rec["passed_configs"] if printed_pass else rec["failed_configs"]).append(config)

    for tr in feature_runs:
        enc = tr.get("encryption") or {}
        if enc.get("source") != "pdfinfo-metadata+manual_real-cases":
            continue
        out["runs"] += 1
        run_rec = {
            "config": tr.get("config"),
            "test": tr.get("test"),
            "required": bool(tr.get("required")),
            "ok": bool(tr.get("ok")),
            "unencrypted": {"passed": 0, "failed": 0},
            "supported_encrypted": {"passed": 0, "failed": 0},
            "unsupported_encrypted_not_counted": {"printed_pass_not_counted": 0, "failed": 0},
            "unknown_not_counted": {"printed_pass_not_counted": 0, "failed": 0},
        }
        for case in enc.get("cases") or []:
            name = str(case.get("name"))
            cls = case.get("classification")
            printed_pass = case.get("status") == "PASS"
            if cls == "unencrypted":
                key = "passed" if printed_pass else "failed"
                run_rec["unencrypted"][key] += 1
                out["cases"]["unencrypted"][key] += 1
                if printed_pass:
                    out["counted_as_successes"] += 1
                    out["unencrypted_counted_as_successes"] += 1
                note_pass_or_fail(seen_unenc, name, case, printed_pass, tr.get("config"))
            elif cls == "supported-encrypted":
                key = "passed" if printed_pass else "failed"
                run_rec["supported_encrypted"][key] += 1
                out["cases"]["supported_encrypted"][key] += 1
                if printed_pass:
                    out["counted_as_successes"] += 1
                    out["encrypted_counted_as_successes"] += 1
                note_pass_or_fail(seen_supported, name, case, printed_pass, tr.get("config"))
            else:
                bucket = ("unsupported_encrypted_not_counted"
                          if cls == "unsupported-encrypted" else "unknown_not_counted")
                if printed_pass:
                    run_rec[bucket]["printed_pass_not_counted"] += 1
                    out["cases"][bucket]["printed_pass_not_counted"] += 1
                else:
                    run_rec[bucket]["failed"] += 1
                    out["cases"][bucket]["failed"] += 1
                if cls == "unsupported-encrypted":
                    rec = seen_enc.setdefault(name, {
                        "name": name,
                        "pdf": case.get("pdf"),
                        "appearances": 0,
                        "printed_pass_not_counted": 0,
                        "failed": 0,
                        "failed_configs": [],
                    })
                    rec["appearances"] += 1
                    if printed_pass:
                        rec["printed_pass_not_counted"] += 1
                    else:
                        rec["failed"] += 1
                        rec["failed_configs"].append(tr.get("config"))
        out["per_run"].append(run_rec)
    out["distinct"]["unencrypted_cases_total"] = len(seen_unenc)
    out["distinct"]["unencrypted_cases_passed_in_every_run"] = sorted(
        name for name, rec in seen_unenc.items()
        if rec["appearances"] > 0 and rec["failed"] == 0
    )
    out["distinct"]["unencrypted_cases_failed_in_any_run"] = sorted(
        name for name, rec in seen_unenc.items() if rec["failed"] > 0
    )
    out["distinct"]["supported_encrypted_cases_total"] = len(seen_supported)
    out["distinct"]["supported_encrypted_cases_passed_in_every_run"] = sorted(
        name for name, rec in seen_supported.items()
        if rec["appearances"] > 0 and rec["failed"] == 0
    )
    out["distinct"]["supported_encrypted_cases_failed_in_any_run"] = sorted(
        name for name, rec in seen_supported.items() if rec["failed"] > 0
    )
    out["distinct"]["encrypted_cases"] = sorted(set(seen_supported) | set(seen_enc))
    out["distinct"]["encrypted_cases_printed_pass_not_counted"] = sorted(
        name for name, rec in seen_enc.items() if rec["printed_pass_not_counted"] > 0
    )
    out["distinct_encrypted_cases"] = [
        seen_enc[name] for name in sorted(seen_enc)
    ]
    out["distinct_supported_encrypted_cases"] = [
        seen_supported[name] for name in sorted(seen_supported)
    ]
    out["distinct_unencrypted_cases"] = [
        seen_unenc[name] for name in sorted(seen_unenc)
    ]
    return out


def build_manual_real_case_summary(feature_runs: list[dict], unenc_breakdown: dict,
                                   corpus_version: str) -> dict:
    """Total manual_real case counts plus separate per-classification subsets.

    Reporting only: the total is every printed case across every run, exactly
    as gated; the unencrypted and supported-encrypted buckets are the
    pdfinfo-classified subsets of it.
    """
    classes = ("unencrypted", "supported-encrypted", "unsupported-encrypted", "unknown")
    by_cls = {c: {"passed": 0, "failed": 0} for c in classes}
    total = {"passed": 0, "failed": 0, "runs": 0}
    for tr in feature_runs:
        enc = tr.get("encryption") or {}
        if enc.get("source") != "pdfinfo-metadata+manual_real-cases":
            continue
        total["runs"] += 1
        for case in enc.get("cases") or []:
            cls = case.get("classification")
            key = "passed" if case.get("status") == "PASS" else "failed"
            total[key] += 1
            if cls not in by_cls:
                cls = "unknown"
            by_cls[cls][key] += 1
    unenc = by_cls["unencrypted"]
    supp = by_cls["supported-encrypted"]
    d = unenc_breakdown["distinct"]
    return {
        "corpus_version": corpus_version,
        "source": "manual_real.py per-case status + pdfinfo Encrypted: metadata",
        "total": total,
        "unencrypted": {
            "passed": unenc["passed"],
            "failed": unenc["failed"],
            "distinct_passed_in_every_run": len(d["unencrypted_cases_passed_in_every_run"]),
            "distinct_total": d["unencrypted_cases_total"],
        },
        "supported_encrypted": {
            "passed": supp["passed"],
            "failed": supp["failed"],
            "distinct_passed_in_every_run": len(d["supported_encrypted_cases_passed_in_every_run"]),
            "distinct_total": d["supported_encrypted_cases_total"],
        },
        "by_classification": by_cls,
        "note": (
            "total counts every printed manual_real case across runs as gated; "
            "unencrypted counts only cases whose pdfinfo says Encrypted: no; "
            "supported_encrypted counts only encrypted cases whose pdfinfo algorithm "
            "is RC4/AES and whose probe succeeded. Unsupported-encrypted and unknown "
            "cases are never counted as successes. This separate summary never "
            "changes a gate status or failure."
        ),
    }


def encryption_failure_note(tr: dict) -> str:
    """Short print annotation for a failing manual_real.py run (report fields
    are the source of truth; failures are never changed by this)."""
    enc = tr.get("encryption") or {}
    if enc.get("source") != "pdfinfo-metadata+manual_real-cases":
        return ""
    s = enc.get("summary") or {}
    supported_failed = s.get("failed_supported_encrypted_cases") or []
    enc_failed = s.get("failed_unsupported_encrypted_cases") or []
    unenc_failed = s.get("failed_unencrypted_cases") or []
    unk_failed = s.get("failed_unknown_cases") or []
    return (
        " [pdfinfo: failed supported-encrypted=%d%s, failed unsupported-encrypted=%d%s, "
        "failed unencrypted=%d%s, failed unknown=%d; failures kept]"
        % (
            len(supported_failed), " (" + ", ".join(supported_failed) + ")" if supported_failed else "",
            len(enc_failed), " (" + ", ".join(enc_failed) + ")" if enc_failed else "",
            len(unenc_failed), " (" + ", ".join(unenc_failed) + ")" if unenc_failed else "",
            len(unk_failed),
        )
    )


# --------------------------------------------------------------------------- #
# tests: manual_fonts.py and dynamically discovered feature tests
# --------------------------------------------------------------------------- #

# Arena unittest suites test tools/arena_local.py and tools/arena_provision.py.
# They do not consume the built shared library: unittest treats a positional
# shared-library path as a test name and aborts with AttributeError, so the
# matrix invokes them without that argument (KRET_PDF_LIB is still exported).
ARENA_UNITTEST_SUITES = frozenset({"test_arena_local.py", "test_arena_provision.py"})
# Plain unittest suites under tests/ that do not consume the shared library.
UNITTEST_SUITES = ARENA_UNITTEST_SUITES | frozenset({"test_manuals_selection_ground_truth.py"})


def is_arena_unittest_suite(script: Path) -> bool:
    return script.name in ARENA_UNITTEST_SUITES


def is_unittest_suite(script: Path) -> bool:
    """True for a Python unittest suite that must be invoked without the
    positional shared-library path.  unittest treats a positional path as a
    test name and aborts with AttributeError.  KRET_PDF_LIB is still exported.
    Known suites are listed, and any other plain unittest module that defines
    TestCase classes, calls unittest.main() and does not build an argparse CLI
    is recognised too, so a new suite cannot regress the same way."""
    if script.suffix != ".py":
        return False
    if script.name in UNITTEST_SUITES:
        return True
    try:
        text = script.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return False
    return (
        "unittest.TestCase" in text
        and re.search(r"unittest\.main\s*\(", text) is not None
        and "ArgumentParser" not in text
    )


def discover_feature_tests(tests_dir: Path) -> tuple[list[Path], list[Path], list[str]]:
    """Discover feature tests at run time.

    Scripts: every tests/*.py or tests/*.sh except manual_matrix.py,
    manual_fonts.py, conftest.py and underscore/dot prefixed helpers.
    C tests: every tests/*.c (they are self-contained programs with main()).
    Anything else is reported as ignored, never silently dropped.
    """
    skip = {"manual_matrix.py", "manual_fonts.py", "conftest.py"}
    scripts: list[Path] = []
    c_tests: list[Path] = []
    ignored: list[str] = []
    if not tests_dir.is_dir():
        return scripts, c_tests, ignored
    for p in sorted(tests_dir.iterdir()):
        if not p.is_file():
            continue
        if p.name in skip or p.name.startswith(("_", ".")):
            continue
        if p.suffix in (".py", ".sh"):
            scripts.append(p)
        elif p.suffix == ".c":
            c_tests.append(p)
        else:
            ignored.append(p.name)
    return scripts, c_tests, ignored


def test_env(shared_cfg, shared_path: Path, font_path: Path | None, scratch: Path | None = None) -> dict:
    env = os.environ.copy()
    env["KRET_PDF_LIB"] = str(shared_path)
    env["KRET_MATRIX_CONFIG"] = shared_cfg["config"]
    env["KRET_MATRIX_FEATURES"] = ",".join(sorted(MACRO[k] for k in FEATURES if shared_cfg["mode"] == "on"))
    if font_path is not None:
        env["DEJAVU_SANS_TTF"] = str(font_path)
    if scratch is not None:
        tmp = scratch / "tmp"
        tmp.mkdir(parents=True, exist_ok=True)
        env["TMPDIR"] = str(tmp)
    return env


def script_accepts_lib_arg(script: Path) -> bool:
    """True when a Python test takes a shared-library path as a positional
    argument: either it parses argv itself (or ignores extras), or its argparse
    parser declares a positional argument.  Scripts whose argparse defines only
    options (for example embedded_cff.py, which builds its own libraries) get
    no positional argument; KRET_PDF_LIB is still exported in the environment."""
    try:
        text = script.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return True
    if script.suffix != ".py":
        return True
    if "ArgumentParser" not in text or "add_argument" not in text:
        return True
    for m in re.finditer(r"add_argument\s*\(\s*([\'\"])(.*?)\1", text):
        if not m.group(2).startswith("-"):
            return True
    return False


def script_accepts_stub(script: Path) -> bool:
    """True when a Python test declares a --stub option for a stub-only
    contract run (tests/jpx.py).  Only such scripts are given --stub, and they
    get it only when the shared library under test is an all-off build."""
    try:
        text = script.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return False
    if script.suffix != ".py":
        return False
    for m in re.finditer(r"add_argument\s*\(\s*([\'\"])(.*?)\1", text):
        if m.group(2) == "--stub":
            return True
    return False


def probe_jpx_available(shared_path: Path, expected: int) -> dict:
    """Call bp_jpx_available() in a built shared library and require it to
    report the configuration: 1 for an all-on build with OpenJPEG, 0 for the
    all-off stub.  A direct runtime proof of ON/OFF that does not depend on
    anything the test script prints."""
    result = {"expected": expected, "available": None, "ok": False, "error": None}
    try:
        lib = ctypes.CDLL(str(shared_path))
        fn = lib.bp_jpx_available
        fn.argtypes = []
        fn.restype = ctypes.c_int
        result["available"] = int(fn())
    except Exception as exc:  # noqa: BLE001 - load error or missing symbol
        result["error"] = f"{type(exc).__name__}: {exc}"
        return result
    result["ok"] = result["available"] == expected
    if not result["ok"]:
        got = "ON" if result["available"] else "OFF"
        want = "ON (1)" if expected else "OFF (0)"
        result["error"] = (
            f"bp_jpx_available() returned {result['available']} ({got}); expected {want}"
        )
    return result


def run_script_test(script: Path, shared_cfg, shared_path: Path, *, scratch: Path, font_path: Path | None, required: bool, corpus_version: str = "v1") -> dict:
    name = script.name
    stem = script.stem
    tag = f"{shared_cfg['config']}-{name}"
    out_dir = scratch / "runs" / shared_cfg["config"] / name
    reset_dir(out_dir, scratch)
    log_path = scratch / "logs" / f"test-{tag}.log"
    arena_unittest_suite = is_arena_unittest_suite(script)
    unittest_suite = is_unittest_suite(script)
    pass_lib_arg = script_accepts_lib_arg(script) and not unittest_suite
    pass_stub_arg = script_accepts_stub(script) and shared_cfg["mode"] == "off"
    if script.suffix == ".sh":
        cmd = ["bash", str(script), str(shared_path)]
    else:
        cmd = [sys.executable, str(script)]
        if pass_lib_arg:
            cmd.append(str(shared_path))
        if pass_stub_arg:
            # All-off library: check the stub contract, not the absent codec.
            cmd.append("--stub")
        if stem == "manual_real":
            cmd += ["--corpus-version", corpus_version]
        if stem == "embedded_cff" and "--workdir" not in cmd:
            # keep this test's compiled scratch libraries inside the matrix scratch
            cmd += ["--workdir", str(out_dir / "embedded_cff_work")]
    t0 = time.monotonic()
    res = run_cmd(cmd, cwd=out_dir, env=test_env(shared_cfg, shared_path, font_path, scratch), timeout=TEST_TIMEOUT, log_path=log_path)
    dur = round(time.monotonic() - t0, 3)
    stdout = res["stdout"] or ""
    stderr = res["stderr"] or ""
    ok = res["rc"] == 0 and not res["timed_out"]
    stage = None
    jpx_availability = None
    if stem == "jpx":
        # Explicitly verify ON/OFF from the library itself: all-on must
        # report 1, all-off must report 0 (the stub is really switched off).
        jpx_availability = probe_jpx_available(
            shared_path, 1 if shared_cfg["mode"] == "on" else 0
        )
        if ok and not jpx_availability["ok"]:
            ok = False
            stage = "jpx-availability"
    measured = {}
    if stem == "manual_fonts":
        m = re.search(r"dark ink pixels:\s*(\d+)", stdout)
        if m:
            measured["dark_ink_pixels"] = int(m.group(1))
        m = re.search(r"extracted UTF-8:\s*(.*)", stdout)
        if m:
            measured["extracted_utf8"] = m.group(1).strip()
    summary_out = tail_lines(stdout, 3)
    summary_err = tail_lines(stderr, 5) if not ok else []
    if stage == "jpx-availability":
        summary_err = [jpx_availability["error"]] + summary_err
    record = {
        "test": name,
        "config": shared_cfg["config"],
        "shared_lib": str(shared_path),
        "command": cmd,
        "invocation": (
            "arena-unittest-suite-no-lib-arg" if arena_unittest_suite
            else "unittest-suite-no-lib-arg" if unittest_suite
            else ("shared-library-script" if pass_lib_arg else "script-no-lib-arg")
        ),
        "lib_arg_passed": pass_lib_arg,
        "stub_arg_passed": pass_stub_arg,
        "jpx_availability": jpx_availability,
        "stage": stage,
        "required": required,
        "ok": ok,
        "status": "PASS" if ok else "FAIL",
        "timed_out": res["timed_out"],
        "returncode": res["rc"],
        "traceback": bool(re.search(r"Traceback \(most recent call last\):", stdout + "\n" + stderr)),
        "duration_s": dur,
        "measured": measured,
        "encryption": classify_run_encryption(script, stdout, stderr, corpus_version),
        "stdout_tail": summary_out,
        "stderr_tail": summary_err,
        "error_lines": error_lines(stdout + "\n" + stderr),
        "log": str(log_path),
        "run_dir": str(out_dir),
    }
    if stem == "manual_real":
        record["known_encrypted_only_exclusions"] = known_encrypted_only_exclusion_accounting(record)
    return record


def run_off_fallback_probe(cfg, shared_path: Path, *, tests_dir: Path, scratch: Path,
                           font_path: Path | None, required: bool = True) -> dict:
    """All-off builds have no FreeType, so exact embedded-outline shapes are not
    expected.  They must still show fallback glyphs, correct UTF-8 extraction
    and PDF-specified (/W) advance spacing for the ordinary embedded Type0
    fixture generated by tests/manual_fonts.py.  Checks are on that valid
    fixture only; no malformed input is involved."""
    name = "off_fallback_embedded_type0"
    tag = f"{cfg['config']}-{name}"
    out_dir = scratch / "runs" / cfg["config"] / "off_fallback"
    reset_dir(out_dir, scratch)
    log_path = scratch / "logs" / f"{tag}.log"
    lines: list[str] = []
    errors: list[str] = []
    measured: dict = {}
    t0 = time.monotonic()
    C = ctypes  # noqa: N806 - local alias used by the ctypes binding below
    try:
        mod = load_manual_fonts_module(tests_dir)
        ttf = mod.TTF(font_path if font_path is not None else mod.find_font())
        pdf, layout = mod.build_pdf(ttf)
        fx = out_dir / "embedded_type0_identity.pdf"
        fx.write_bytes(pdf)
        boxes = mod.expected_glyph_boxes(ttf, *layout)
        lines.append(f"fixture: {fx} ({len(pdf)} bytes); manual_fonts pytest PDF built from DejaVuSans")

        class Span(C.Structure):
            _fields_ = [("text", C.c_char_p), ("x0", C.c_double), ("y0", C.c_double),
                        ("x1", C.c_double), ("y1", C.c_double), ("font_size", C.c_double)]

        class RenderOpts(C.Structure):
            _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                        ("vx0", C.c_double), ("vy0", C.c_double), ("vx1", C.c_double),
                        ("vy1", C.c_double), ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]

        lib = C.CDLL(str(shared_path))
        lib.bp_open_memory.restype = C.c_void_p
        lib.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
        lib.bp_close.argtypes = [C.c_void_p]
        lib.bp_extract_text.argtypes = [C.c_void_p, C.c_int, C.POINTER(C.POINTER(Span)), C.POINTER(C.c_int)]
        lib.bp_free_text_spans.argtypes = [C.POINTER(Span), C.c_int]
        lib.bp_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int, C.POINTER(RenderOpts), C.c_void_p]

        err = C.create_string_buffer(512)
        doc = lib.bp_open_memory(pdf, len(pdf), err, 512)
        if not doc:
            raise RuntimeError("bp_open_memory failed: " + err.value.decode("utf-8", "replace"))
        try:
            spans = C.POINTER(Span)()
            count = C.c_int(0)
            rc_text = lib.bp_extract_text(doc, 0, C.byref(spans), C.byref(count))
            extracted = ""
            if rc_text == 0:
                try:
                    for i in range(count.value):
                        raw = spans[i].text
                        if raw is None:
                            raise RuntimeError("null text span")
                        extracted += raw.decode("utf-8")
                finally:
                    if spans:
                        lib.bp_free_text_spans(spans, count.value)
            checks: dict = {}
            checks["extraction_rc0"] = rc_text == 0
            checks["extraction_utf8_exact"] = rc_text == 0 and extracted == mod.TEXT
            lines.append(f"extract: rc={rc_text} spans={count.value} text={extracted!r} expected={mod.TEXT!r}")
            if not checks["extraction_utf8_exact"]:
                errors.append(f"off-build extraction mismatch: got {extracted!r}, expected {mod.TEXT!r} (rc={rc_text})")

            W, H = mod.RENDER_W, mod.RENDER_H
            buf = (C.c_uint8 * (W * H * 4))()
            opts = RenderOpts(1, 0, 0.0, 0.0, 1.0, 1.0, 0xFFFFFFFF, None)
            rc_render = lib.bp_render_page(doc, 0, W, H, C.byref(opts), buf)
            checks["render_rc0"] = rc_render == 0
            ink = 0
            cols: set[int] = set()
            rows: set[int] = set()
            if rc_render == 0:
                b = bytes(buf)
                for y in range(H):
                    base = y * W * 4
                    for x in range(W):
                        i = base + x * 4
                        if b[i] < 128 and b[i + 1] < 128 and b[i + 2] < 128:
                            ink += 1
                            cols.add(x)
                            rows.add(y)
            segs: list[tuple[int, int]] = []
            if cols:
                u = sorted(cols)
                st = pr = u[0]
                for x in u[1:]:
                    if x - pr > 4:
                        segs.append((st, pr))
                        st = x
                    pr = x
                segs.append((st, pr))
            checks["render_rc0_else_error"] = rc_render == 0
            checks["fallback_ink_visible"] = rc_render == 0 and ink > 500
            checks["fallback_glyph_clusters"] = len(segs) == len(boxes) and len(boxes) > 0
            diffs: list[float] = []
            spacing_ok = checks["fallback_glyph_clusters"]
            if spacing_ok:
                for (seg, box) in zip(segs, boxes):
                    got_c = 0.5 * (seg[0] + seg[1])
                    exp_c = 0.5 * (box[1] + box[3])
                    d = round(got_c - exp_c, 2)
                    diffs.append(d)
                    if abs(got_c - exp_c) > 12.0:
                        spacing_ok = False
            checks["pdf_w_spacing_cluster_centers"] = bool(spacing_ok)
            measured = {
                "extracted_utf8": extracted,
                "ink_pixels": ink,
                "ink_bbox": [min(cols), min(rows), max(cols), max(rows)] if cols else None,
                "clusters": [[a, b] for a, b in segs],
                "expected_cluster_count": len(boxes),
                "cluster_center_minus_expected_px": diffs,
                "spacing_tolerance_px": 12.0,
                "text_spans": count.value,
            }
            lines.append(
                f"render: rc={rc_render} ink={ink} clusters={segs} expected_glyphs={len(boxes)} "
                f"centre_diffs_px={diffs}"
            )
            if not checks["fallback_ink_visible"]:
                errors.append(f"off-build fallback ink not visibly present (rc={rc_render}, ink={ink})")
            if not checks["fallback_glyph_clusters"]:
                errors.append(
                    f"off-build fallback glyph clusters {len(segs)} != expected visible glyphs {len(boxes)}: {segs}"
                )
            elif not checks["pdf_w_spacing_cluster_centers"]:
                errors.append(
                    f"off-build fallback glyph spacing departs from PDF /W positions (>12 px): centre diffs {diffs}"
                )
        finally:
            lib.bp_close(doc)
    except Exception as exc:  # noqa: BLE001
        errors.append(f"{type(exc).__name__}: {exc}")
        lines.append("EXCEPTION: " + errors[-1])
    dur = round(time.monotonic() - t0, 3)
    ok = not errors
    try:
        log_path.write_text(
            f"$ off-build fallback probe {cfg['config']} shared={shared_path}\n"
            + "\n".join(lines) + "\n"
            + ("PASS\n" if ok else "FAIL\n" + "\n".join(errors) + "\n"),
            encoding="utf-8",
        )
    except OSError:
        pass
    return {
        "test": name,
        "config": cfg["config"],
        "shared_lib": str(shared_path),
        "required": required,
        "ok": ok,
        "status": "PASS" if ok else "FAIL",
        "duration_s": dur,
        "checks": checks if "checks" in locals() else {},
        "measured": measured,
        "errors": errors,
        "error_lines": errors,
        "log": str(log_path),
        "fixture": str(fx) if "fx" in locals() else None,
    }


def c_test_extra_sources(test_src: Path, engine_sources: set[str], root: Path) -> list[str]:
    """Honour a C test's own build comment: if its header names src/<name>.c as a
    needed translation unit and that file is not part of the engine source list
    the archive was built from (a module not yet wired into Make/CMake), compile
    the test together with that real source file.  Nothing is invented."""
    try:
        lines = test_src.read_text(encoding="utf-8", errors="replace").splitlines()[:60]
    except OSError:
        return []
    extras: list[str] = []
    for rel in re.findall(r"(?<![\w/])src/[A-Za-z0-9_]+\.c", "\n".join(lines)):
        if rel in engine_sources or rel in extras:
            continue
        if (root / rel).is_file() and (root / rel).stat().st_size > 0:
            extras.append(rel)
    return extras


def run_c_test(test_src: Path, cfg, archive: Path, *, root: Path, scratch: Path,
               cc_cmd: list[str], font_path: Path | None, optional_link_flags: list[str],
               required: bool, engine_sources: set[str]) -> dict:
    """Compile a standalone tests/*.c program against a built static archive and
    run it with no arguments, as documented in the test file's header.  A header
    may name an extra real src/*.c module that is not in the archive yet."""
    name = test_src.name
    tag = f"{cfg['config']}-{name}"
    build_dir = scratch / "runs" / cfg["config"] / f"{name}.build"
    reset_dir(build_dir, scratch)
    bin_path = build_dir / test_src.stem
    compile_log = scratch / "logs" / f"ctest-compile-{tag}.log"
    run_log = scratch / "logs" / f"ctest-run-{tag}.log"
    extra_sources = c_test_extra_sources(test_src, engine_sources, root)
    compile_cmd = (
        cc_cmd
        + ["-std=c11", "-O2", "-g",
           "-I", str(root / "include"), "-I", str(root / "src"), "-I", str(root / "third_party"),
           str(test_src)]
        + [str(root / rel) for rel in extra_sources]
        + [str(archive)]
        + link_libs(cfg["mode"], optional_link_flags)
        + ["-o", str(bin_path)]
    )
    t0 = time.monotonic()
    cres = run_cmd(compile_cmd, cwd=root, timeout=TEST_TIMEOUT, log_path=compile_log)
    ccombined = combined_output(cres)
    entry = {
        "test": name,
        "kind": "c",
        "config": cfg["config"],
        "archive": str(archive),
        "extra_sources": extra_sources,
        "required": required,
        "ok": False,
        "status": "FAIL",
        "timed_out": False,
        "returncode": None,
        "duration_s": 0.0,
        "stage": None,
        "measured": {},
        "stdout_tail": [],
        "stderr_tail": [],
        "error_lines": [],
        "compile_log": str(compile_log),
        "run_log": str(run_log),
        "run_dir": str(build_dir),
    }
    if cres["rc"] != 0 or cres["timed_out"]:
        entry["stage"] = "compile"
        entry["timed_out"] = cres["timed_out"]
        entry["returncode"] = cres["rc"]
        entry["duration_s"] = round(time.monotonic() - t0, 3)
        entry["stderr_tail"] = tail_lines(cres["stderr"] or "", 8)
        entry["error_lines"] = error_lines(ccombined)
        return entry
    env = test_env(cfg, archive, font_path, scratch)
    res = run_cmd([str(bin_path)], cwd=build_dir, env=env, timeout=TEST_TIMEOUT, log_path=run_log)
    dur = round(time.monotonic() - t0, 3)
    stdout = res["stdout"] or ""
    stderr = res["stderr"] or ""
    ok = res["rc"] == 0 and not res["timed_out"]
    entry.update({
        "ok": ok,
        "status": "PASS" if ok else "FAIL",
        "timed_out": res["timed_out"],
        "returncode": res["rc"],
        "duration_s": dur,
        "stage": "run",
        "stdout_tail": tail_lines(stdout, 3),
        "stderr_tail": tail_lines(stderr, 6) if not ok else [],
        "error_lines": error_lines(stdout + "\n" + stderr),
        "encryption": scan_output_encryption(stdout, stderr),
    })
    return entry


# --------------------------------------------------------------------------- #
# sanitizer fixtures and harness
# --------------------------------------------------------------------------- #

def pdf_stream(extra: bytes, payload: bytes) -> bytes:
    d = b"/Length " + str(len(payload)).encode() + (b" " + extra if extra else b"")
    return b"<< " + d + b" >>\nstream\n" + payload + b"\nendstream"


def serialize_pdf(objects: dict[int, bytes]) -> bytes:
    n = max(objects)
    out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offsets = {}
    for num in range(1, n + 1):
        offsets[num] = len(out)
        out += f"{num} 0 obj\n".encode() + objects[num] + b"\nendobj\n"
    xref = len(out)
    out += f"xref\n0 {n + 1}\n".encode() + b"0000000000 65535 f \n"
    for num in range(1, n + 1):
        out += f"{offsets[num]:010d} 00000 n \n".encode()
    out += b"trailer\n<< /Size " + str(n + 1).encode() + b" /Root 1 0 R >>\nstartxref\n"
    out += str(xref).encode() + b"\n%%EOF\n"
    return bytes(out)


def build_simple_truetype_pdf(mod, ttf) -> bytes:
    """Ordinary simple TrueType font page: DejaVuSans, WinAnsiEncoding, /Widths."""
    text = "Hello, World! 123"
    first, last = 32, 126
    widths = []
    for cp in range(first, last + 1):
        gid = ttf.cmap.get(cp, 0)
        widths.append(round(ttf.advance(gid) * 1000 / ttf.upem) if gid else 0)
    s = 1000.0 / ttf.upem
    fb = [round(v * s) for v in ttf.head_bbox]
    ascent = round(ttf.ascent * s)
    descent = round(ttf.descent * s)
    font_data = ttf.data
    content = (
        "BT\n/F1 24 Tf\n20 40 Td\n(" + text + ") Tj\nET\n"
    ).encode("latin-1")
    objs = {
        1: b"<< /Type /Catalog /Pages 2 0 R >>",
        2: b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        3: (
            b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 120] "
            b"/Resources << /Font << /F1 4 0 R >> >> /Contents 7 0 R >>"
        ),
        4: (
            b"<< /Type /Font /Subtype /TrueType /BaseFont /DejaVuSans "
            + f"/FirstChar {first} /LastChar {last} /Encoding /WinAnsiEncoding ".encode()
            + b"/FontDescriptor 5 0 R /Widths [" + " ".join(str(w) for w in widths).encode() + b"] >>"
        ),
        5: (
            b"<< /Type /FontDescriptor /FontName /DejaVuSans /Flags 32 "
            b"/FontBBox [" + " ".join(str(v) for v in fb).encode() + b"] "
            b"/ItalicAngle 0 /Ascent " + str(ascent).encode()
            + b" /Descent " + str(descent).encode()
            + b" /CapHeight 729 /StemV 80 /FontFile2 6 0 R >>"
        ),
        6: pdf_stream(b"/Length1 " + str(len(font_data)).encode(), font_data),
        7: pdf_stream(b"", content),
    }
    return serialize_pdf(objs)


def build_standard_helvetica_pdf() -> bytes:
    """Ordinary unembedded standard Type1 Helvetica page."""
    content = (
        "BT\n/F1 24 Tf\n20 40 Td\n(Standard Helvetica 14: The quick brown fox.) Tj\nET\n"
    ).encode("ascii")
    objs = {
        1: b"<< /Type /Catalog /Pages 2 0 R >>",
        2: b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        3: (
            b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 120] "
            b"/Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>"
        ),
        4: b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
        5: pdf_stream(b"", content),
    }
    return serialize_pdf(objs)


def load_manual_fonts_module(tests_dir: Path):
    path = tests_dir / "manual_fonts.py"
    spec = importlib.util.spec_from_file_location("manual_fonts_for_matrix", str(path))
    if spec is None or spec.loader is None:
        raise RuntimeError("cannot load manual_fonts.py as a module")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def generate_fixtures(tests_dir: Path, fixtures_dir: Path) -> tuple[list[dict], dict]:
    """Generate ordinary valid font PDF fixtures.  Returns (entries, info)."""
    fixtures_dir.mkdir(parents=True, exist_ok=True)
    fixtures: list[dict] = []
    info: dict = {}

    mod = load_manual_fonts_module(tests_dir)
    font_path = Path(mod.find_font())
    ttf = mod.TTF(font_path)
    info["font_used"] = str(font_path)

    # 1) Embedded DejaVuSans Type0 / Identity-H, non-identity CIDToGIDMap, /W,
    #    /ToUnicode: the same ordinary fixture manual_fonts.py checks.
    type0_bytes, _layout = mod.build_pdf(ttf)
    fixtures_dir.joinpath("embedded_type0_identity.pdf").write_bytes(type0_bytes)

    # 2) Simple TrueType font with WinAnsiEncoding and widths.
    simple_bytes = build_simple_truetype_pdf(mod, ttf)
    fixtures_dir.joinpath("simple_truetype_winansi.pdf").write_bytes(simple_bytes)

    # 3) Standard Type1 Helvetica, no embedded font file.
    helv_bytes = build_standard_helvetica_pdf()
    fixtures_dir.joinpath("standard_helvetica.pdf").write_bytes(helv_bytes)

    for name in (
        "embedded_type0_identity.pdf",
        "simple_truetype_winansi.pdf",
        "standard_helvetica.pdf",
    ):
        p = fixtures_dir / name
        fixtures.append(
            {
                "name": name,
                "path": str(p),
                "size": p.stat().st_size,
                "sha256": sha256_file(p),
            }
        )
    return fixtures, info


HARNESS_C = r'''
#include "kret_pdf_engine.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t count_ink(const uint8_t *rgba, int w, int h) {
    size_t n = 0;
    for (int i = 0; i < w * h; i++) {
        const uint8_t *p = rgba + (size_t)i * 4;
        if (p[0] != 0xFF || p[1] != 0xFF || p[2] != 0xFF) n++;
    }
    return n;
}

static int run_one(const char *path) {
    char err[256];
    memset(err, 0, sizeof err);
    bp_doc *doc = bp_open_file(path, err, sizeof err);
    if (!doc) {
        fprintf(stderr, "open failed: %s: %s\n", path, err);
        return 1;
    }
    int pages = bp_page_count(doc);
    if (pages < 1) {
        fprintf(stderr, "no pages: %s (%d)\n", path, pages);
        bp_close(doc);
        return 1;
    }
    bp_page_box box;
    memset(&box, 0, sizeof box);
    if (bp_page_info(doc, 0, &box) != 0) {
        fprintf(stderr, "page_info failed: %s\n", path);
        bp_close(doc);
        return 1;
    }

    bp_text_span *spans = NULL;
    int span_count = 0;
    int text_rc = bp_extract_text(doc, 0, &spans, &span_count);
    size_t text_bytes = 0;
    if (text_rc == 0 && spans) {
        for (int i = 0; i < span_count; i++) {
            if (spans[i].text) text_bytes += strlen(spans[i].text);
        }
        bp_free_text_spans(spans, span_count);
    }

    bp_search_hit *hits = NULL;
    int hit_count = 0;
    int search_rc = bp_search_text(doc, "e", &hits, &hit_count, 8);
    if (search_rc == 0 && hits) bp_free_search_hits(hits);

    bp_outline_item *outlines = NULL;
    int outline_count = 0;
    int outline_rc = bp_get_outlines(doc, &outlines, &outline_count, 32);
    if (outline_rc == 0 && outlines) bp_free_outlines(outlines, outline_count);

    bp_annot *annots = NULL;
    int annot_count = 0;
    int annot_rc = bp_get_annotations(doc, 0, &annots, &annot_count);
    if (annot_rc == 0 && annots) bp_free_annotations(annots, annot_count);

    size_t ink = 0;
    int widths[2] = {240, 160};
    int heights[2] = {160, 120};
    int threads[2] = {1, 2};
    for (int pass = 0; pass < 2; pass++) {
        int w = widths[pass], h = heights[pass];
        uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4);
        if (!rgba) {
            fprintf(stderr, "out of memory\n");
            bp_close(doc);
            return 1;
        }
        bp_render_opts opts;
        memset(&opts, 0, sizeof opts);
        opts.num_threads = threads[pass];
        opts.bg_rgba = 0xFFFFFFFFu;
        int rc = bp_render_page(doc, 0, w, h, &opts, rgba);
        if (rc != 0) {
            fprintf(stderr, "render failed: %s (%d)\n", path, rc);
            free(rgba);
            bp_close(doc);
            return 1;
        }
        size_t pass_ink = count_ink(rgba, w, h);
        if (pass == 0) ink = pass_ink;
        free(rgba);
    }
    bp_trim_caches(doc);
    bp_close(doc);
    if (ink == 0) {
        fprintf(stderr, "no visible ink rendered: %s\n", path);
        return 1;
    }
    printf("OK %s pages=%d text_rc=%d spans=%d text_bytes=%zu search_rc=%d hits=%d "
           "outline_rc=%d outlines=%d annot_rc=%d annots=%d ink_pixels=%zu\n",
           path, pages, text_rc, span_count, text_bytes, search_rc, hit_count,
           outline_rc, outline_count, annot_rc, annot_count, ink);
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: font_harness fixture.pdf [...]\n");
        return 2;
    }
    int failed = 0;
    for (int i = 1; i < argc; i++) {
        if (run_one(argv[i]) != 0) failed = 1;
    }
    return failed;
}
'''


IMAGE_HARNESS_C = r"""
#include "kret_pdf_engine.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *read_all(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        fprintf(stderr, "cannot seek %s\n", path);
        return NULL;
    }
    long n = ftell(f);
    if (n < 0) {
        fclose(f);
        fprintf(stderr, "cannot tell %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        fprintf(stderr, "cannot rewind %s\n", path);
        return NULL;
    }
    uint8_t *data = (uint8_t *)malloc((size_t)n + 1u);
    if (!data) {
        fclose(f);
        fprintf(stderr, "out of memory reading %s\n", path);
        return NULL;
    }
    if (n > 0 && fread(data, 1, (size_t)n, f) != (size_t)n) {
        fprintf(stderr, "short read on %s\n", path);
        free(data);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *len_out = (size_t)n;
    return data;
}

static int write_all(const char *path, const uint8_t *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "cannot create %s\n", path);
        return 1;
    }
    if (len > 0 && fwrite(data, 1, len, f) != len) {
        fprintf(stderr, "short write on %s\n", path);
        fclose(f);
        return 1;
    }
    if (fclose(f) != 0) {
        fprintf(stderr, "cannot close %s\n", path);
        return 1;
    }
    return 0;
}

static int render_one(const char *path, int w, int h, int threads, const char *out_path) {
    char err[256];
    size_t len = 0;
    uint8_t *data = read_all(path, &len);
    if (!data) return 1;
    memset(err, 0, sizeof err);
    bp_doc *doc = bp_open_memory(data, len, err, sizeof err);
    if (!doc) {
        fprintf(stderr, "bp_open_memory failed: %s: %s\n", path, err);
        free(data);
        return 1;
    }
    int pages = bp_page_count(doc);
    if (pages != 1) {
        fprintf(stderr, "bp_page_count returned %d for %s (expected 1)\n", pages, path);
        bp_close(doc);
        free(data);
        return 1;
    }
    bp_render_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.num_threads = threads;
    opts.use_viewport = 0;
    opts.bg_rgba = 0xFFFFFFFFu;
    opts.font_dir = NULL;
    size_t nbytes = (size_t)w * (size_t)h * 4u;
    uint8_t *rgba = (uint8_t *)malloc(nbytes ? nbytes : 1u);
    if (!rgba) {
        fprintf(stderr, "out of memory allocating render buffer\n");
        bp_close(doc);
        free(data);
        return 1;
    }
    int rc = bp_render_page(doc, 0, w, h, &opts, rgba);
    if (rc != 0) {
        fprintf(stderr, "bp_render_page(%s, %dx%d, threads=%d) returned %d\n",
                path, w, h, threads, rc);
        free(rgba);
        bp_close(doc);
        free(data);
        return 1;
    }
    int wr = write_all(out_path, rgba, nbytes);
    free(rgba);
    bp_close(doc);
    free(data);
    return wr;
}

static int extract_one(const char *path, const char *out_path) {
    char err[256];
    size_t len = 0;
    uint8_t *data = read_all(path, &len);
    if (!data) return 1;
    memset(err, 0, sizeof err);
    bp_doc *doc = bp_open_memory(data, len, err, sizeof err);
    if (!doc) {
        fprintf(stderr, "bp_open_memory failed: %s: %s\n", path, err);
        free(data);
        return 1;
    }
    bp_text_span *spans = NULL;
    int count = 0;
    int rc = bp_extract_text(doc, 0, &spans, &count);
    if (rc != 0) {
        fprintf(stderr, "bp_extract_text(%s) returned %d\n", path, rc);
        if (spans) bp_free_text_spans(spans, count);
        bp_close(doc);
        free(data);
        return 1;
    }
    FILE *f = fopen(out_path, "wb");
    if (!f) {
        fprintf(stderr, "cannot create %s\n", out_path);
        if (spans) bp_free_text_spans(spans, count);
        bp_close(doc);
        free(data);
        return 1;
    }
    int wr = 0;
    if (spans) {
        for (int i = 0; i < count; i++) {
            if (!spans[i].text) continue;
            size_t tlen = strlen(spans[i].text);
            if (tlen > 0 && fwrite(spans[i].text, 1, tlen, f) != tlen) wr = 1;
        }
        bp_free_text_spans(spans, count);
    }
    if (fclose(f) != 0) wr = 1;
    bp_close(doc);
    free(data);
    if (wr) fprintf(stderr, "short write on %s\n", out_path);
    return wr;
}

int main(int argc, char **argv) {
    if (argc != 10) {
        fprintf(stderr, "usage: image_harness pdf w h threads out_rgba serial_rgba|- "
                        "parity_pdf|- parity_rgba|- text_out|-\n");
        return 2;
    }
    const char *pdf = argv[1];
    int w = atoi(argv[2]);
    int h = atoi(argv[3]);
    int threads = atoi(argv[4]);
    const char *out = argv[5];
    const char *serial = argv[6];
    const char *parity_pdf = argv[7];
    const char *parity_out = argv[8];
    const char *text_out = argv[9];
    if (w <= 0 || h <= 0 || threads <= 0) {
        fprintf(stderr, "invalid geometry/threads: w=%d h=%d threads=%d\n", w, h, threads);
        return 2;
    }
    if (render_one(pdf, w, h, threads, out) != 0) return 1;
    if (strcmp(serial, "-") != 0 && render_one(pdf, w, h, 1, serial) != 0) return 1;
    if (strcmp(parity_pdf, "-") != 0) {
        if (strcmp(parity_out, "-") == 0) {
            fprintf(stderr, "parity output path missing\n");
            return 2;
        }
        if (render_one(parity_pdf, w, h, threads, parity_out) != 0) return 1;
    }
    if (strcmp(text_out, "-") != 0 && extract_one(pdf, text_out) != 0) return 1;
    printf("IMAGE_HARNESS_OK w=%d h=%d threads=%d serial=%s parity=%s text=%s\n",
           w, h, threads, strcmp(serial, "-") != 0 ? "yes" : "no",
           strcmp(parity_pdf, "-") != 0 ? "yes" : "no",
           strcmp(text_out, "-") != 0 ? "yes" : "no");
    fflush(stdout);
    return 0;
}
"""


def load_image_case_module(tests_dir: Path, name: str):
    path = tests_dir / f"{name}.py"
    mod_name = f"{name}_for_matrix"
    spec = importlib.util.spec_from_file_location(mod_name, str(path))
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load {path.name} as a module")
    mod = importlib.util.module_from_spec(spec)
    sys.modules[mod_name] = mod
    try:
        spec.loader.exec_module(mod)
    finally:
        sys.modules.pop(mod_name, None)
    return mod


def expected_rgba_bytes(expected) -> bytes:
    if isinstance(expected, (bytes, bytearray, memoryview)):
        return bytes(expected)
    out = bytearray()
    for px in expected:
        out.extend(int(v) & 0xFF for v in px[:4])
    return bytes(out)


def compare_rgba_tol(raw: bytes, expected: bytes, tol: int, w: int, h: int) -> tuple[int, int, list]:
    """Count pixels whose per-channel diff exceeds tol; return (nbad, maxd, samples)."""
    if len(raw) != len(expected) or len(raw) != w * h * 4:
        return w * h + 1, 999, [("size", len(raw), len(expected))]
    nbad = 0
    maxd = 0
    samples = []
    for i in range(w * h):
        o = i * 4
        d = 0
        for c in range(4):
            diff = abs(raw[o + c] - expected[o + c])
            if diff > d:
                d = diff
        if d > maxd:
            maxd = d
        if d > tol:
            nbad += 1
            if len(samples) < 4:
                samples.append((i % w, i // w, tuple(raw[o:o + 4]), tuple(expected[o:o + 4])))
    return nbad, maxd, samples


def generate_inline_stencil_fixtures(tests_dir: Path, fixtures_dir: Path) -> tuple[list[dict], dict]:
    """Generate inline-image and stencil-image PDF fixtures from their own tests.

    Every fixture is the exact PDF built by tests/inline.py or tests/stencil.py;
    the analytic expected RGBA is written beside it.  Returns (entries, info).
    """
    fixtures_dir.mkdir(parents=True, exist_ok=True)
    fixtures: list[dict] = []
    info: dict = {"modules": {}, "total": 0}
    for kind in ("inline", "stencil"):
        mod = load_image_case_module(tests_dir, kind)
        cases = mod.build_cases()
        if not cases:
            raise RuntimeError(f"tests/{kind}.py build_cases() returned no cases")
        info["modules"][kind] = {"cases": len(cases), "names": []}
        for case in cases:
            entry = {
                "kind": kind,
                "name": f"{kind}/{case.name}",
                "case_name": case.name,
                "path": "",
                "w": int(case.w),
                "h": int(case.h),
                "threads": int(getattr(case, "threads", 1)),
                "tol": int(getattr(case, "tol", getattr(mod, "TOL", 2))),
                "compare_serial": bool(getattr(case, "compare_serial", False)),
                "expected_path": None,
                "parity_pdf": None,
                "text_contains": None,
            }
            stem = f"{kind}_{case.name}"
            pdf_path = fixtures_dir / f"{stem}.pdf"
            pdf_path.write_bytes(case.pdf)
            entry["path"] = str(pdf_path)
            entry["pdf_size"] = len(case.pdf)
            entry["pdf_sha256"] = sha256_file(pdf_path)
            if case.expected is not None:
                raw_expected = expected_rgba_bytes(case.expected)
                want = entry["w"] * entry["h"] * 4
                if len(raw_expected) != want:
                    raise RuntimeError(
                        f"{kind}/{case.name}: expected RGBA is {len(raw_expected)} bytes, want {want}"
                    )
                exp_path = fixtures_dir / f"{stem}.expected.rgba"
                exp_path.write_bytes(raw_expected)
                entry["expected_path"] = str(exp_path)
            parity_pdf = getattr(case, "parity_pdf", None)
            if parity_pdf is not None:
                parity_path = fixtures_dir / f"{stem}.parity.pdf"
                parity_path.write_bytes(parity_pdf)
                entry["parity_pdf"] = str(parity_path)
                entry["parity_pdf_sha256"] = sha256_file(parity_path)
            check_fn = getattr(case, "check", None)
            if check_fn is not None:
                if kind == "inline" and case.name == "extract_text_after_inline":
                    entry["text_contains"] = "Hello inline"
                else:
                    raise RuntimeError(f"unsupported custom check on {kind}/{case.name}")
            if entry["expected_path"] is None and entry["text_contains"] is None:
                raise RuntimeError(f"{kind}/{case.name}: no expected pixels and no known check")
            fixtures.append(entry)
            info["modules"][kind]["names"].append(case.name)
            info["total"] += 1
    return fixtures, info


def sanitizer_cflags() -> str:
    return (
        "-std=c11 -O1 -g -fsanitize=address,undefined "
        "-fno-sanitize-recover=address,undefined -fno-omit-frame-pointer "
        "-fPIC -Iinclude -Isrc -Ithird_party"
    )


def run_sanitizers(*, root, scratch, jobs, cc_cmd, optional_link_flags, all_on_available, tests_dir, failures, incomplete):
    san = {
        "configs": [], "fixtures": [], "runs": [], "fixture_info": {}, "harness": {},
        "image_fixtures": [], "image_runs": [], "image_fixture_info": {}, "image_harness": {},
    }
    san_dir = scratch / "sanitize"
    san_dir.mkdir(parents=True, exist_ok=True)
    logs_dir = scratch / "logs"
    logs_dir.mkdir(parents=True, exist_ok=True)

    # 1) fixtures
    fixtures_dir = san_dir / "fixtures"
    try:
        reset_dir(fixtures_dir, scratch)
        fixtures, finfo = generate_fixtures(tests_dir, fixtures_dir)
        san["fixtures"] = fixtures
        san["fixture_info"] = finfo
        print(f"fixtures generated: {len(fixtures)} " + ", ".join(f["name"] for f in fixtures))
    except Exception as exc:  # noqa: BLE001
        failures.append(f"sanitizer fixtures could not be generated: {type(exc).__name__}: {exc}")
        print(f"[FAIL] sanitizer fixtures: {type(exc).__name__}: {exc}")
        return san

    # 1b) inline-image and stencil-image fixtures from their own test modules
    image_fixtures: list[dict] = []
    image_setup_error: str | None = None
    try:
        image_fixtures, image_info = generate_inline_stencil_fixtures(tests_dir, fixtures_dir)
        san["image_fixtures"] = image_fixtures
        san["image_fixture_info"] = image_info
        counts = ", ".join(
            f"{kind}={v['cases']}" for kind, v in image_info["modules"].items()
        )
        print(f"inline/stencil fixtures generated: {len(image_fixtures)} ({counts})")
    except Exception as exc:  # noqa: BLE001
        image_setup_error = f"{type(exc).__name__}: {exc}"
        failures.append(f"inline/stencil sanitizer fixtures could not be generated: {image_setup_error}")
        print(f"[FAIL] inline/stencil sanitizer fixtures: {image_setup_error}")

    # 2) harness sources
    harness_src = san_dir / "font_harness.c"
    harness_src.write_text(HARNESS_C, encoding="utf-8")
    san["harness"]["source"] = str(harness_src)
    image_harness_src = san_dir / "image_harness.c"
    image_harness_src.write_text(IMAGE_HARNESS_C, encoding="utf-8")
    san["image_harness"]["source"] = str(image_harness_src)

    asan_env = os.environ.copy()
    asan_env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1:abort_on_error=1:print_summary=1"
    asan_env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"

    for on in (False, True):
        cname = "asan-ubsan-all-on-static" if on else "asan-ubsan-all-off-static"
        cfg = {
            "config": cname,
            "mode": "on" if on else "off",
            "ok": False,
            "status": "FAIL",
            "required": True,
            "build_dir": str(scratch / "build" / cname),
            "duration_s": 0.0,
            "returncode": None,
            "failure_kind": None,
            "reason": None,
            "artifacts": {},
            "logs": {},
            "error_lines": [],
            "harness_compile_rc": None,
            "harness_bin": str(san_dir / f"font_harness_{'on' if on else 'off'}"),
            "image_harness_compile_rc": None,
            "image_harness_bin": str(san_dir / f"image_harness_{'on' if on else 'off'}"),
        }
        # all-on sanitizer requires the optional pkg-config libs as well
        if on and not all_on_available:
            cfg["status"] = "UNAVAILABLE"
            cfg["reason"] = "all-on prerequisites missing"
            san["configs"].append(cfg)
            incomplete.append(f"{cname} unavailable: optional libraries missing")
            continue

        build_dir = scratch / "build" / cname
        reset_dir(build_dir, scratch)
        toggles = [f"{MAKE_VAR[k]}={1 if on else 0}" for k in FEATURES]
        cmd = [
            "make", "-C", str(root), f"-j{jobs}", f"BUILD_DIR={build_dir}",
            f"CFLAGS={sanitizer_cflags()}", *toggles, "static",
        ]
        log_path = logs_dir / f"build-{cname}.log"
        t0 = time.monotonic()
        res = run_cmd(cmd, cwd=root, timeout=BUILD_TIMEOUT, log_path=log_path)
        cfg["duration_s"] = round(time.monotonic() - t0, 3)
        cfg["returncode"] = res["rc"]
        cfg["logs"]["build"] = str(log_path)
        combined = combined_output(res)
        cfg["error_lines"] = error_lines(combined)
        archive = artifact_entry(build_dir / "libkret_pdf_engine.a")
        cfg["artifacts"] = {"static": archive}
        if res["timed_out"] or res["rc"] != 0 or not archive["exists"]:
            if res["timed_out"]:
                cfg["failure_kind"] = "timeout"
                cfg["reason"] = f"sanitized make build timed out after {BUILD_TIMEOUT}s"
            elif res["rc"] != 0:
                cfg["failure_kind"] = "link" if LINK_ERROR_RE.search(combined) else "compile"
                cfg["reason"] = f"sanitized make build failed rc={res['rc']} ({cfg['failure_kind']})"
            else:
                cfg["failure_kind"] = "artifact"
                cfg["reason"] = "sanitized static archive missing"
            failures.append(f"{cname}: {cfg['reason']}")
            print(f"[FAIL] {cname} build: {cfg['reason']}")
            san["configs"].append(cfg)
            continue

        # 3) compile harness against sanitized archive
        harness_bin = Path(cfg["harness_bin"])
        hlog = logs_dir / f"harness-compile-{cname}.log"
        hcmd = (
            cc_cmd
            + [
                "-std=c11", "-O1", "-g", "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
                "-I", str(root / "include"), str(harness_src), str(archive["path"]),
            ]
            + link_libs("on" if on else "off", optional_link_flags)
            + ["-o", str(harness_bin)]
        )
        hres = run_cmd(hcmd, cwd=root, timeout=PROBE_TIMEOUT, log_path=hlog)
        cfg["logs"]["harness_compile"] = str(hlog)
        cfg["harness_compile_rc"] = hres["rc"]
        hcombined = combined_output(hres)
        if hres["rc"] != 0 or hres["timed_out"]:
            cfg["failure_kind"] = "link" if LINK_ERROR_RE.search(hcombined) else "harness-compile"
            cfg["reason"] = f"sanitizer harness link/compile failed rc={hres['rc']}"
            cfg["error_lines"] = error_lines(hcombined)
            failures.append(f"{cname}: {cfg['reason']}")
            print(f"[FAIL] {cname} harness compile: {cfg['reason']}")
            san["configs"].append(cfg)
            continue

        # 4) run harness on each fixture
        all_runs_ok = True
        for fx in san["fixtures"]:
            tag = f"{cname}-{Path(fx['name']).stem}"
            rlog = logs_dir / f"sanitizer-{tag}.log"
            t1 = time.monotonic()
            run = run_cmd([str(harness_bin), fx["path"]], cwd=san_dir, env=asan_env, timeout=SANITIZER_TIMEOUT, log_path=rlog)
            dur = round(time.monotonic() - t1, 3)
            out = run["stdout"] or ""
            err = run["stderr"] or ""
            san_err = bool(SANITIZER_RE.search(out + "\n" + err))
            parsed = {}
            m = re.search(
                r"^OK\s+.*?\spages=(\d+)\s+text_rc=(-?\d+)\s+spans=(\d+)\s+text_bytes=(\d+)\s+"
                r"search_rc=(-?\d+)\s+hits=(\d+)\s+outline_rc=(-?\d+)\s+outlines=(\d+)\s+"
                r"annot_rc=(-?\d+)\s+annots=(\d+)\s+ink_pixels=(\d+)\s*$",
                out, re.MULTILINE,
            )
            if m:
                keys = ["pages", "text_rc", "spans", "text_bytes", "search_rc", "hits",
                        "outline_rc", "outlines", "annot_rc", "annots", "ink_pixels"]
                parsed = {k: int(v) for k, v in zip(keys, m.groups())}
            ok = (
                run["rc"] == 0 and not run["timed_out"] and not san_err
                and bool(parsed)
                and parsed.get("pages", 0) >= 1
                and parsed.get("text_rc") == 0
                and parsed.get("spans", 0) >= 1
                and parsed.get("text_bytes", 0) > 0
                and parsed.get("ink_pixels", 0) > 0
            )
            if not ok:
                all_runs_ok = False
            fx_entry = {
                "config": cname,
                "fixture": fx["name"],
                "required": True,
                "ok": ok,
                "status": "PASS" if ok else "FAIL",
                "returncode": run["rc"],
                "timed_out": run["timed_out"],
                "duration_s": dur,
                "sanitizer_error": san_err,
                "measured": parsed,
                "stdout_tail": tail_lines(out, 2),
                "stderr_tail": tail_lines(err, 8) if not ok else [],
                "error_lines": error_lines(out + "\n" + err),
                "log": str(rlog),
            }
            # store per-run under the config entry
            cfg.setdefault("fixture_runs", []).append(fx_entry)
            if not ok:
                why = "sanitizer/runtime error" if san_err else f"rc={run['rc']} or unexpected harness output"
                failures.append(f"{cname} fixture {fx['name']}: {why}")
                print(f"  [FAIL] {cname} {fx['name']} ({dur}s): {why}")
            else:
                print(
                    f"  [OK] {cname} {fx['name']} ({dur}s): ink={parsed.get('ink_pixels')} "
                    f"spans={parsed.get('spans')} text_bytes={parsed.get('text_bytes')}"
                )

        # 5) inline-image and stencil-image fixtures, same sanitized archive
        image_runs_ok = True
        image_ok_count = 0
        if image_setup_error is not None:
            image_runs_ok = False
            if cfg["failure_kind"] is None:
                cfg["failure_kind"] = "fixture"
                cfg["reason"] = f"inline/stencil sanitizer fixtures unavailable: {image_setup_error}"
        else:
            image_bin = Path(cfg["image_harness_bin"])
            ilog = logs_dir / f"image-harness-compile-{cname}.log"
            icmd = (
                cc_cmd
                + [
                    "-std=c11", "-O1", "-g", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
                    "-I", str(root / "include"), str(image_harness_src), str(archive["path"]),
                ]
                + link_libs("on" if on else "off", optional_link_flags)
                + ["-o", str(image_bin)]
            )
            ires = run_cmd(icmd, cwd=root, timeout=PROBE_TIMEOUT, log_path=ilog)
            cfg["logs"]["image_harness_compile"] = str(ilog)
            cfg["image_harness_compile_rc"] = ires["rc"]
            icombined = combined_output(ires)
            if ires["rc"] != 0 or ires["timed_out"]:
                image_runs_ok = False
                cfg["failure_kind"] = "link" if LINK_ERROR_RE.search(icombined) else "harness-compile"
                cfg["reason"] = f"inline/stencil sanitizer harness link/compile failed rc={ires['rc']}"
                cfg["error_lines"] = error_lines(icombined)
                failures.append(f"{cname}: {cfg['reason']}")
                print(f"[FAIL] {cname} inline/stencil harness compile: {cfg['reason']}")
            else:
                image_dir = san_dir / "image_runs" / cname
                image_dir.mkdir(parents=True, exist_ok=True)
                for fx in image_fixtures:
                    kind = fx["kind"]
                    case_name = fx["case_name"]
                    stem = f"{kind}_{case_name}"
                    tag = f"{cname}-{kind}-{case_name}"
                    rlog = logs_dir / f"sanitizer-{tag}.log"
                    raw_path = image_dir / f"{stem}.rgba"
                    serial_path = image_dir / f"{stem}.serial.rgba" if fx["compare_serial"] else None
                    parity_out = image_dir / f"{stem}.parity.rgba" if fx["parity_pdf"] else None
                    text_out = image_dir / f"{stem}.txt" if fx["text_contains"] else None
                    for stale in (raw_path, serial_path, parity_out, text_out):
                        if stale is not None and stale.exists():
                            stale.unlink()
                    cmd = [
                        str(image_bin), fx["path"], str(fx["w"]), str(fx["h"]), str(fx["threads"]),
                        str(raw_path),
                        str(serial_path) if serial_path is not None else "-",
                        fx["parity_pdf"] or "-",
                        str(parity_out) if parity_out is not None else "-",
                        str(text_out) if text_out is not None else "-",
                    ]
                    t1 = time.monotonic()
                    run = run_cmd(cmd, cwd=image_dir, env=asan_env, timeout=SANITIZER_TIMEOUT, log_path=rlog)
                    dur = round(time.monotonic() - t1, 3)
                    out = run["stdout"] or ""
                    err = run["stderr"] or ""
                    san_err = bool(SANITIZER_RE.search(out + "\n" + err))
                    raw = raw_path.read_bytes() if raw_path.is_file() else None
                    expected_raw = (
                        Path(fx["expected_path"]).read_bytes() if fx.get("expected_path") else None
                    )
                    checks: dict = {}
                    measured: dict = {"threads": fx["threads"], "w": fx["w"], "h": fx["h"]}
                    errs: list[str] = []
                    checks["harness_ok"] = bool(
                        re.search(r"^IMAGE_HARNESS_OK\b", out, re.MULTILINE)
                    )
                    if not checks["harness_ok"]:
                        errs.append(f"missing IMAGE_HARNESS_OK (rc={run['rc']})")
                    want_bytes = fx["w"] * fx["h"] * 4
                    checks["rgba_written"] = raw is not None and len(raw) == want_bytes
                    if raw is None:
                        errs.append("renderer output file missing")
                    elif len(raw) != want_bytes:
                        errs.append(f"rendered RGBA is {len(raw)} bytes, want {want_bytes}")
                    if expected_raw is not None:
                        if raw is not None:
                            nbad, maxd, samples = compare_rgba_tol(
                                raw, expected_raw, fx["tol"], fx["w"], fx["h"]
                            )
                            measured["max_abs_diff"] = maxd
                            measured["bad_pixels"] = nbad
                            measured["tol"] = fx["tol"]
                            checks["pixels_within_tol"] = nbad == 0 and len(raw) == len(expected_raw)
                            if not checks["pixels_within_tol"]:
                                errs.append(
                                    f"{nbad} pixels differ by more than {fx['tol']} "
                                    f"(max |d|={maxd}): {samples[:2]}"
                                )
                        else:
                            checks["pixels_within_tol"] = False
                    if fx["compare_serial"]:
                        sraw = serial_path.read_bytes() if serial_path and serial_path.is_file() else None
                        same = raw is not None and sraw == raw
                        checks["serial_matches_parallel"] = same
                        measured["serial_parallel_identical"] = same
                        if not same:
                            errs.append(
                                f"threads=1 render differs from threads={fx['threads']} render"
                            )
                    if fx["parity_pdf"]:
                        praw = parity_out.read_bytes() if parity_out and parity_out.is_file() else None
                        same = raw is not None and praw == raw
                        checks["parity_matches_primary"] = same
                        measured["parity_identical"] = same
                        if not same:
                            errs.append("inline render differs from Image XObject Do render")
                    if fx["text_contains"]:
                        txt = ""
                        if text_out is not None and text_out.is_file():
                            txt = text_out.read_text(encoding="utf-8", errors="replace")
                        hit = fx["text_contains"] in txt
                        checks["text_contains_expected"] = hit
                        measured["extracted_text_bytes"] = len(txt)
                        if not hit:
                            errs.append(f"extracted text does not contain {fx['text_contains']!r}")
                    ok = (
                        run["rc"] == 0 and not run["timed_out"] and not san_err
                        and bool(checks) and all(checks.values()) and not errs
                    )
                    if not ok:
                        image_runs_ok = False
                    else:
                        image_ok_count += 1
                    img_entry = {
                        "config": cname,
                        "kind": kind,
                        "fixture": fx["name"],
                        "required": True,
                        "ok": ok,
                        "status": "PASS" if ok else "FAIL",
                        "returncode": run["rc"],
                        "timed_out": run["timed_out"],
                        "duration_s": dur,
                        "sanitizer_error": san_err,
                        "checks": checks,
                        "measured": measured,
                        "errors": errs,
                        "stdout_tail": tail_lines(out, 2),
                        "stderr_tail": tail_lines(err, 8) if not ok else [],
                        "error_lines": error_lines(out + "\n" + err),
                        "log": str(rlog),
                    }
                    cfg.setdefault("image_fixture_runs", []).append(img_entry)
                    if not ok:
                        why = "sanitizer/runtime error" if san_err else "; ".join(errs[:3] or [f"rc={run['rc']}"])
                        failures.append(f"{cname} {fx['name']}: {why}")
                        print(f"  [FAIL] {cname} {fx['name']} ({dur}s): {why}")
                if image_fixtures:
                    if image_runs_ok:
                        print(
                            f"  [OK] {cname} inline/stencil fixtures {image_ok_count}/{len(image_fixtures)} clean"
                        )
                    else:
                        print(
                            f"  [FAIL] {cname} inline/stencil fixtures {image_ok_count}/{len(image_fixtures)} clean"
                        )

        cfg["ok"] = all_runs_ok and image_runs_ok
        cfg["status"] = "PASS" if cfg["ok"] else "FAIL"
        if cfg["ok"]:
            cfg["reason"] = None
        elif cfg["failure_kind"] is None:
            cfg["failure_kind"] = "sanitizer-fixture"
            cfg["reason"] = "one or more sanitizer font/inline/stencil fixture runs failed"
        san["configs"].append(cfg)

    san["runs"] = [r for c in san["configs"] for r in c.get("fixture_runs", [])]
    san["image_runs"] = [
        r for c in san["configs"] for r in c.get("image_fixture_runs", [])
    ]
    return san


# --------------------------------------------------------------------------- #
# main orchestration and reporting
# --------------------------------------------------------------------------- #

def final_status(failures: list[str], incomplete: list[str]) -> tuple[str, int]:
    if failures:
        return "FAIL", 1
    if incomplete:
        return "INCOMPLETE", 2
    return "PASS", 0


def write_report(report: dict, scratch: Path) -> Path:
    scratch.mkdir(parents=True, exist_ok=True)
    path = scratch / "report.json"
    path.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return path


def print_final(report: dict, status: str, code: int, report_path: Path, scratch: Path) -> None:
    print()
    print("== summary ==")
    print(json.dumps(report.get("summary", {}), indent=2, sort_keys=False))
    if report.get("warnings"):
        print(f"warnings ({len(report['warnings'])}):")
        for w in report["warnings"]:
            print("  - " + w)
    if report.get("failures"):
        print(f"FAILURES ({len(report['failures'])}):")
        for f in report["failures"]:
            print("  - " + f)
    if report.get("incomplete"):
        print(f"INCOMPLETE ({len(report['incomplete'])}):")
        for f in report["incomplete"]:
            print("  - " + f)
    print(f"report: {report_path}")
    print(f"scratch: {scratch}")
    print(f"RESULT: {status} (exit {code})")


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Full integration gate for kret-pdf-engine (real sources only).")
    ap.add_argument("--scratch", default=str(DEFAULT_SCRATCH), help=f"scratch directory (default: {DEFAULT_SCRATCH})")
    ap.add_argument("--jobs", type=int, default=min(os.cpu_count() or 2, 16), help="parallel build jobs")
    ap.add_argument("--corpus-version", choices=("v1", "v2"), default="v1",
                    help="manuals corpus definition passed to tests/manual_real.py: "
                         "v1 manifests (default) or the v2 overlay in bench/manuals/v2")
    args = ap.parse_args(argv)

    root = Path(__file__).resolve().parent.parent
    tests_dir = root / "tests"
    scratch = Path(args.scratch).resolve()
    scratch.mkdir(parents=True, exist_ok=True)
    jobs = max(1, int(args.jobs))

    t_start = time.monotonic()
    started_at = _dt.datetime.now(_dt.timezone.utc).isoformat(timespec="seconds")
    cc_cmd = shlex.split(os.environ.get("CC", "cc")) or ["cc"]

    report: dict = {
        "generated_at": started_at,
        "host": {"platform": platform.platform(), "machine": platform.machine(), "python": sys.version.split()[0]},
        "project_root": str(root),
        "scratch": str(scratch),
        "corpus_version": args.corpus_version,
        "preflight": {},
        "builds": [],
        "link_probes": [],
        "dlopen_checks": [],
        "tests": {"manual_fonts": [], "fallback_checks": [], "feature_discovered": [], "feature_runs": [],
                  "known_encrypted_only_exclusions": []},
        "sanitizers": {
            "configs": [], "fixtures": [], "fixture_info": {}, "harness": {},
            "image_fixtures": [], "image_runs": [], "image_fixture_info": {}, "image_harness": {},
        },
        "missing_sources": [],
        "failures": [],
        "incomplete": [],
        "warnings": [],
        "summary": {},
    }
    failures: list[str] = report["failures"]
    incomplete: list[str] = report["incomplete"]
    warnings: list[str] = report["warnings"]

    print("== preflight ==")
    pf = preflight(root, scratch, cc_cmd, tests_dir)
    info = pf["info"]
    report["preflight"] = info
    report["missing_sources"] = pf["missing_sources"]

    print(f"project root : {root}")
    print(f"scratch      : {scratch}")
    print(f"corpus ver   : {args.corpus_version}")
    print(f"Makefile srcs: {len(info['make_sources'])}; CMake srcs: {len(info['cmake_sources'])}; lists match: {info['sources_match']}")
    print(f"cc           : {info['tools']['cc']['version']} ({cc_cmd[0]})")
    print(f"cmake        : {info['tools']['cmake']['version']}")
    print(
        "optional libs: "
        + ", ".join(
            f"{PKG_NAME[k]}={'found ' + str(info['optional_pkgs'][k]['version']) if info['optional_pkgs'][k]['found'] else 'MISSING'}"
            for k in FEATURES
        )
    )
    print(f"DejaVuSans   : {info['font_path'] or 'MISSING'}")
    if info["unlisted_src_c"]:
        warnings.append("src/*.c not listed by either build: " + ", ".join(info["unlisted_src_c"]))
        print("unlisted src/*.c: " + ", ".join(info["unlisted_src_c"]))

    blockers = bool(pf["missing_sources"] or pf["preflight_errors"] or pf["missing_tools"])
    if pf["missing_sources"]:
        print("MISSING real sources/files:")
        for s in pf["missing_sources"]:
            print(f"  - {s}")
    for e in pf["preflight_errors"]:
        print("PREFLIGHT ERROR: " + e)
        incomplete.append(e)
    if pf["missing_tools"]:
        print("MISSING required tools: " + ", ".join(pf["missing_tools"]))
        incomplete.append("missing required tools: " + ", ".join(pf["missing_tools"]))
    if pf["missing_sources"]:
        incomplete.append("missing real sources: " + ", ".join(pf["missing_sources"]))
    if info["font_path"] is None:
        print("MISSING font: DejaVuSans.ttf not found (set DEJAVU_SANS_TTF)")
        incomplete.append("DejaVuSans.ttf not found")

    if blockers or info["font_path"] is None:
        print("builds/tests/sanitizers: NOT ATTEMPTED (preflight incomplete; no stubs or partial tree built)")
        report["status"], code = final_status(failures, incomplete)
        report["exit_code"] = code
        report["duration_s"] = round(time.monotonic() - t_start, 3)
        report_path = write_report(report, scratch)
        print_final(report, report["status"], code, report_path, scratch)
        return code

    all_on_available = pf["all_on_available"]
    optional_link_flags = pf["optional_link_flags"]
    font_path = pf["font_path"]
    if not all_on_available:
        msg = "optional libraries missing for all-on: " + ", ".join(info["optional_missing_for_all_on"])
        print("WARNING: " + msg)
        incomplete.append(msg)

    # ---------------- builds ----------------
    print()
    print("== build matrix ==")
    cfgs_spec = build_matrix()
    built: list[dict] = []
    for spec in cfgs_spec:
        entry = build_one(
            spec,
            root=root,
            scratch=scratch,
            jobs=jobs,
            all_on_available=all_on_available,
            optional_link_flags=optional_link_flags,
        )
        built.append(entry)
        report["builds"].append(entry)
        arts = entry["artifacts"]
        art_txt = " ".join(
            f"{k}={v['size']}B" for k, v in arts.items() if v.get("exists")
        )
        if entry["status"] == "PASS":
            mac = ",".join(entry["macros"]) or "none"
            print(
                f"[OK] {entry['config']} ({entry['linkage']}) {entry['duration_s']:.1f}s "
                f"{art_txt} macros={mac} warnings={entry['warnings']}"
            )
        elif entry["status"] == "UNAVAILABLE":
            print(f"[SKIP] {entry['config']}: {entry['reason']}")
        else:
            print(
                f"[FAIL] {entry['config']} ({entry['linkage']}) {entry['duration_s']:.1f}s: "
                f"{entry['reason']} [kind={entry['failure_kind']}]"
            )
            for ln in entry["error_lines"][-5:]:
                print("       " + ln)
            failures.append(f"build {entry['config']}: {entry['reason']}")
        if entry["status"] == "UNAVAILABLE":
            incomplete.append(f"build {entry['config']} unavailable: {entry['reason']}")

    # Source snapshot consistency check (files may be arriving concurrently).
    manifest_post = {}
    for rel in sorted(info["source_manifest"]):
        p = root / rel
        manifest_post[rel] = sha256_file(p) if p.is_file() else None
    changed = sorted(
        rel for rel, m in info["source_manifest"].items()
        if manifest_post.get(rel) != m["sha256"]
    )
    report["sources_changed_during_run"] = changed
    if changed:
        msg = "source files changed while the matrix ran; results mix revisions, rerun: " + ", ".join(changed)
        warnings.append(msg)
        incomplete.append(msg)
        print("WARNING: " + msg)

    # ---------------- link probes / dlopen ----------------
    print()
    print("== static link probes (whole-archive public API) ==")
    probes = probe_static_links(
        built,
        root=root,
        scratch=scratch,
        cc_cmd=cc_cmd,
        optional_link_flags=optional_link_flags,
    )
    report["link_probes"] = probes
    for p in probes:
        if p["ok"]:
            print(f"[OK] {p['config']} ({p['compile_duration_s']}s): {p['stdout']}")
        else:
            print(f"[FAIL] {p['config']}: {p['reason']}")
            failures.append(f"static link probe {p['config']}: {p['reason']}")

    shared_cfgs = [
        c for c in built
        if c["status"] == "PASS" and "shared" in c["artifacts"] and c["artifacts"]["shared"].get("exists")
    ]
    print()
    print("== shared library dlopen ==")
    dchecks = dlopen_checks(shared_cfgs)
    report["dlopen_checks"] = dchecks
    for d in dchecks:
        if d["ok"]:
            print(f"[OK] {d['config']}: bp_version()={d['version']}")
        else:
            print(f"[FAIL] {d['config']}: {d['error']}")
            failures.append(f"dlopen {d['config']}: {d['error']}")

    # ---------------- tests ----------------
    print()
    print("== tests: manual_fonts.py ==")
    for cfg in shared_cfgs:
        sh_path = Path(cfg["artifacts"]["shared"]["path"])
        is_on = cfg["mode"] == "on"
        tr = run_script_test(
            tests_dir / "manual_fonts.py", cfg, sh_path,
            scratch=scratch, font_path=font_path, required=is_on,
        )
        tr["shape_assertions"] = (
            "required exact embedded glyph-shape assertions (all-on)"
            if is_on else
            "informational on all-off: exact embedded outline shape needs FreeType; fallback is checked explicitly below"
        )
        report["tests"]["manual_fonts"].append(tr)
        if tr["ok"]:
            extra = ""
            if "dark_ink_pixels" in tr["measured"]:
                extra += f" dark_ink_pixels={tr['measured']['dark_ink_pixels']}"
            if "extracted_utf8" in tr["measured"]:
                extra += f" extracted={tr['measured']['extracted_utf8']!r}"
            print(f"[OK] manual_fonts.py on {cfg['config']} ({tr['duration_s']}s){extra}{'' if is_on else ' [info]'}")
        elif is_on:
            print(f"[FAIL] manual_fonts.py on {cfg['config']} rc={tr['returncode']} ({tr['duration_s']}s)")
            for ln in (tr["stderr_tail"] or tr["stdout_tail"])[-4:]:
                print("       " + ln)
            failures.append(f"manual_fonts.py on {cfg['config']}: rc={tr['returncode']}")
        else:
            tr["status"] = "INFO"
            last = (tr["stderr_tail"] or tr["stdout_tail"] or [""])[-1]
            print(
                f"[INFO] manual_fonts.py on {cfg['config']} rc={tr['returncode']} ({tr['duration_s']}s): "
                f"exact embedded glyph-shape assertion is enabled-build only; {last.strip()}"
            )

    print()
    print("== tests: all-off fallback visibility, extraction and /W spacing ==")
    for cfg in shared_cfgs:
        if cfg["mode"] != "off":
            continue
        sh_path = Path(cfg["artifacts"]["shared"]["path"])
        fb = run_off_fallback_probe(
            cfg, sh_path, tests_dir=tests_dir, scratch=scratch,
            font_path=font_path, required=True,
        )
        report["tests"]["fallback_checks"].append(fb)
        if fb["ok"]:
            m = fb["measured"]
            print(
                f"[OK] fallback on {cfg['config']} ({fb['duration_s']}s): ink={m.get('ink_pixels')} "
                f"clusters={len(m.get('clusters', []))}/{m.get('expected_cluster_count')} "
                f"centre_diffs_px={m.get('cluster_center_minus_expected_px')} extracted={m.get('extracted_utf8')!r}"
            )
        else:
            print(f"[FAIL] fallback on {cfg['config']} ({fb['duration_s']}s): " + "; ".join(fb["errors"]))
            failures.append(f"off-build fallback on {cfg['config']}: " + "; ".join(fb["errors"]))
    if not shared_cfgs:
        failures.append("no usable shared library was produced; manual_fonts.py could not run")
        print("[FAIL] no shared library built")

    feature_scripts, feature_c_tests, ignored_tests = discover_feature_tests(tests_dir)
    feature_tests = feature_scripts + feature_c_tests
    report["tests"]["feature_discovered"] = [p.name for p in feature_tests]
    report["tests"]["ignored_files"] = ignored_tests
    static_cfgs = [
        c for c in built
        if c["status"] == "PASS" and "static" in c["artifacts"] and c["artifacts"]["static"].get("exists")
    ]
    print()
    print("== tests: discovered feature tests ==")
    if feature_tests:
        print("discovered scripts: " + (", ".join(p.name for p in feature_scripts) or "none"))
        print("discovered C tests: " + (", ".join(p.name for p in feature_c_tests) or "none"))
    else:
        print("discovered: none (only manual_fonts.py present)")
    if ignored_tests:
        print("ignored other files in tests/: " + ", ".join(ignored_tests))

    def feature_detail(tr: dict) -> str:
        """Extra facts recorded for a feature run: the --stub contract mode and
        the explicit bp_jpx_available() result (ON=1 / OFF=0)."""
        bits = []
        if tr.get("stub_arg_passed"):
            bits.append("--stub")
        ja = tr.get("jpx_availability")
        if ja:
            if ja.get("available") is None:
                bits.append("bp_jpx_available() error: " + str(ja.get("error")))
            else:
                bits.append(f"bp_jpx_available()={ja['available']}")
            if not ja.get("ok") and ja.get("available") is not None:
                bits.append("expected %d: %s" % (ja["expected"], ja["error"]))
        return (" (" + "; ".join(bits) + ")") if bits else ""

    def record_feature_run(test_name: str, cfg_name: str, required: bool, tr: dict) -> None:
        report["tests"]["feature_runs"].append(tr)
        detail = feature_detail(tr)
        acct = tr.get("known_encrypted_only_exclusions") or {}
        accepted_exclusions = bool(acct.get("applied")) and not tr["ok"]
        tr["gate_accepted"] = feature_run_accepted(tr)
        if tr["ok"]:
            tr["gate_status"] = "PASS"
            print(f"[OK] {test_name} on {cfg_name} ({tr['duration_s']}s){detail}{' [required]' if required else ' [info]'}")
        elif accepted_exclusions:
            # Raw status stays FAIL and every raw failure remains in the report;
            # only the matrix gate accounts for these explicit exclusions.
            tr["gate_status"] = "EXCLUDED_KNOWN_ENCRYPTED_ONLY"
            names = ", ".join(c["name"] for c in acct.get("accepted_cases", []))
            report["tests"]["known_encrypted_only_exclusions"].append({
                "test": test_name,
                "config": cfg_name,
                "required": required,
                "raw_status": tr.get("status"),
                "raw_returncode": tr.get("returncode"),
                "accepted_cases": acct.get("accepted_cases", []),
                "reason": acct.get("reason"),
            })
            print(f"[EXCLUDED] {test_name} on {cfg_name} rc={tr['returncode']} ({tr['duration_s']}s) "
                  f"{'[required]' if required else '[info]'}: raw FAIL kept; known encrypted-only "
                  f"exclusions accepted per user (pdfinfo Encrypted: yes): {names}")
        elif required:
            tr["gate_status"] = "FAIL"
            stage = f" stage={tr['stage']}" if tr.get("stage") else ""
            print(f"[FAIL] {test_name} on {cfg_name} rc={tr['returncode']}{stage} ({tr['duration_s']}s) [required]"
                  + detail + encryption_failure_note(tr))
            for ln in (tr["stderr_tail"] or tr["stdout_tail"])[-4:]:
                print("       " + ln)
            failures.append(f"{test_name} on {cfg_name}: rc={tr['returncode']}{stage}{detail}")
        else:
            tr["status"] = "WARN"
            tr["gate_status"] = "WARN"
            stage = f" stage={tr['stage']}" if tr.get("stage") else ""
            print(f"[WARN] {test_name} on {cfg_name} rc={tr['returncode']}{stage} ({tr['duration_s']}s) [info; off config]"
                  + detail + encryption_failure_note(tr))
            warnings.append(
                f"{test_name} failed on all-off config {cfg_name} (informational): rc={tr['returncode']}{detail}"
            )

    for script in feature_scripts:
        accepts_stub = script_accepts_stub(script)
        for cfg in shared_cfgs:
            # Required on all-on.  On all-off only a --stub contract run is
            # required, because it carries the explicit bp_jpx_available()==0
            # (OFF) proof; other all-off failures stay informational.
            stub_run = accepts_stub and cfg["mode"] == "off"
            required = cfg["mode"] == "on" or stub_run
            sh_path = Path(cfg["artifacts"]["shared"]["path"])
            tr = run_script_test(
                script, cfg, sh_path,
                scratch=scratch, font_path=font_path, required=required,
                corpus_version=args.corpus_version,
            )
            record_feature_run(script.name, cfg["config"], required, tr)

    for test_src in feature_c_tests:
        for cfg in static_cfgs:
            required = cfg["mode"] == "on"
            archive = Path(cfg["artifacts"]["static"]["path"])
            tr = run_c_test(
                test_src, cfg, archive,
                root=root, scratch=scratch, cc_cmd=cc_cmd, font_path=font_path,
                optional_link_flags=optional_link_flags, required=required,
                engine_sources=set(info["make_sources"]),
            )
            record_feature_run(test_src.name, cfg["config"], required, tr)

    enc_cls = {
        "source": ("pdfinfo Encrypted: metadata for tests/manual_real.py corpus cases "
                   "(raw failures kept; KNOWN_ENCRYPTED_ONLY_EXCLUSIONS is empty so the "
                   "matrix gate requires a raw pass)"),
        "runs": 0,
        "counted_as_successes": 0,
        "cases": {
            "supported-encrypted": {
                "passed": 0, "failed": 0,
                "counted_as_successes": 0,
            },
            "unsupported-encrypted": {
                "passed": 0, "failed": 0,
                "printed_pass_not_counted_as_success": 0,
                "counted_as_successes": 0,
            },
            "unencrypted": {"passed": 0, "failed": 0, "counted_as_successes": 0},
            "unknown": {
                "passed": 0, "failed": 0,
                "printed_pass_not_counted_as_success": 0,
                "counted_as_successes": 0,
            },
        },
        "failed_supported_encrypted_cases": [],
        "failed_unsupported_encrypted_cases": [],
        "failed_unencrypted_cases": [],
        "failed_unknown_cases": [],
    }
    for tr in report["tests"]["feature_runs"]:
        enc = tr.get("encryption") or {}
        if enc.get("source") != "pdfinfo-metadata+manual_real-cases":
            continue
        enc_cls["runs"] += 1
        es = enc.get("summary") or {}
        for cls in ("supported-encrypted", "unsupported-encrypted", "unencrypted", "unknown"):
            b = es.get(cls) or {}
            passed = int(b.get("passed", 0))
            failed = int(b.get("failed", 0))
            if cls in ("unencrypted", "supported-encrypted"):
                # Unencrypted cases and supported-encrypted cases (pdfinfo
                # algorithm RC4/AES, engine Standard R3/R4 decryption) that
                # PASS are real successes and count as such.
                enc_cls["cases"][cls]["passed"] += passed
                enc_cls["cases"][cls]["counted_as_successes"] += passed
                enc_cls["counted_as_successes"] += passed
            else:
                # Unsupported-encrypted/unknown cases are never successes, even
                # if the test printed PASS for one: keep only the printed status.
                enc_cls["cases"][cls]["printed_pass_not_counted_as_success"] += passed
                enc_cls["cases"][cls]["counted_as_successes"] += 0
            enc_cls["cases"][cls]["failed"] += failed
        for key in ("failed_supported_encrypted_cases", "failed_unsupported_encrypted_cases",
                    "failed_unencrypted_cases", "failed_unknown_cases"):
            for name in es.get(key, []):
                if name not in enc_cls[key]:
                    enc_cls[key].append(name)
    unenc_breakdown = build_unencrypted_breakdown(report["tests"]["feature_runs"])
    case_summary = build_manual_real_case_summary(
        report["tests"]["feature_runs"], unenc_breakdown, args.corpus_version
    )
    if enc_cls["runs"]:
        print(
            "manual_real case summary (corpus_version="
            f"{args.corpus_version}): total passed={case_summary['total']['passed']} "
            f"failed={case_summary['total']['failed']} over {case_summary['total']['runs']} run(s); "
            f"unencrypted passed={case_summary['unencrypted']['passed']} "
            f"failed={case_summary['unencrypted']['failed']} "
            f"distinct_passed={case_summary['unencrypted']['distinct_passed_in_every_run']}"
            f"/{case_summary['unencrypted']['distinct_total']}"
        )
        print(
            "manual_real encryption classification (pdfinfo; failures above are kept): "
            f"unencrypted passed={enc_cls['cases']['unencrypted']['passed']} "
            f"failed={enc_cls['cases']['unencrypted']['failed']}; "
            f"supported-encrypted passed={enc_cls['cases']['supported-encrypted']['passed']} "
            f"failed={enc_cls['cases']['supported-encrypted']['failed']}; "
            f"unsupported-encrypted passed={enc_cls['cases']['unsupported-encrypted']['passed']} "
            f"failed={enc_cls['cases']['unsupported-encrypted']['failed']} "
            f"printed_pass_not_counted={enc_cls['cases']['unsupported-encrypted']['printed_pass_not_counted_as_success']}; "
            f"unknown failed={enc_cls['cases']['unknown']['failed']} "
            f"printed_pass_not_counted={enc_cls['cases']['unknown']['printed_pass_not_counted_as_success']}"
        )
        ub = unenc_breakdown
        print(
            "manual_real case breakdown (unencrypted and supported-encrypted RC4/AES passes "
            "count as successes; unsupported-encrypted and unknown never do): "
            f"unencrypted passed={ub['cases']['unencrypted']['passed']} "
            f"failed={ub['cases']['unencrypted']['failed']} "
            f"distinct_passed={len(ub['distinct']['unencrypted_cases_passed_in_every_run'])}"
            f"/{ub['distinct']['unencrypted_cases_total']}; "
            f"supported_encrypted passed={ub['cases']['supported_encrypted']['passed']} "
            f"failed={ub['cases']['supported_encrypted']['failed']} "
            f"distinct_passed={len(ub['distinct']['supported_encrypted_cases_passed_in_every_run'])}"
            f"/{ub['distinct']['supported_encrypted_cases_total']}; "
            f"unsupported_encrypted printed_pass_not_counted={ub['cases']['unsupported_encrypted_not_counted']['printed_pass_not_counted']} "
            f"failed={ub['cases']['unsupported_encrypted_not_counted']['failed']}; "
            f"counted_as_successes={ub['counted_as_successes']} "
            f"(unencrypted={ub['unencrypted_counted_as_successes']} "
            f"encrypted={ub['encrypted_counted_as_successes']})"
        )

    # ---------------- sanitizers ----------------
    print()
    print("== ASan/UBSan validation of generated font, inline-image and stencil-image fixtures ==")
    san = run_sanitizers(
        root=root,
        scratch=scratch,
        jobs=jobs,
        cc_cmd=cc_cmd,
        optional_link_flags=optional_link_flags,
        all_on_available=all_on_available,
        tests_dir=tests_dir,
        failures=failures,
        incomplete=incomplete,
    )
    report["sanitizers"] = san
    for c in san["configs"]:
        if c["status"] == "PASS":
            runs = c.get("fixture_runs", [])
            iruns = c.get("image_fixture_runs", [])
            print(
                f"[OK] {c['config']} build+harness ({c['duration_s']}s): "
                f"{sum(1 for r in runs if r['ok'])}/{len(runs)} font fixtures and "
                f"{sum(1 for r in iruns if r['ok'])}/{len(iruns)} inline/stencil fixtures clean"
            )
        elif c["status"] == "UNAVAILABLE":
            print(f"[SKIP] {c['config']}: {c['reason']}")
        else:
            print(f"[FAIL] {c['config']}: {c['reason']}")

    # ---------------- final summary ----------------
    build_counts = {
        "total": len(built),
        "passed": sum(1 for c in built if c["status"] == "PASS"),
        "failed": sum(1 for c in built if c["status"] == "FAIL"),
        "unavailable": sum(1 for c in built if c["status"] == "UNAVAILABLE"),
    }
    mf_runs = report["tests"]["manual_fonts"]
    mf_req = [r for r in mf_runs if r["required"]]
    fb_runs = report["tests"]["fallback_checks"]
    feat_runs = report["tests"]["feature_runs"]
    req_feat = [r for r in feat_runs if r["required"]]
    info_feat = [r for r in feat_runs if not r["required"]]
    req_feat_excluded = [r for r in req_feat if not r["ok"] and feature_run_accepted(r)]
    known_excl = report["tests"]["known_encrypted_only_exclusions"]
    san_runs = [r for c in san["configs"] for r in c.get("fixture_runs", [])]
    san_image_runs = [r for c in san["configs"] for r in c.get("image_fixture_runs", [])]
    summary = {
        "builds": build_counts,
        "static_link_probes": {"passed": sum(1 for p in probes if p["ok"]), "total": len(probes)},
        "dlopen": {"passed": sum(1 for d in dchecks if d["ok"]), "total": len(dchecks)},
        "manual_fonts_runs": {
            "passed": sum(1 for r in mf_runs if r["ok"]),
            "total": len(mf_runs),
            "required_passed": sum(1 for r in mf_req if r["ok"]),
            "required_total": len(mf_req),
        },
        "off_fallback_checks": {
            "passed": sum(1 for r in fb_runs if r["ok"]),
            "total": len(fb_runs),
        },
        "feature_tests_discovered": [p.name for p in feature_tests],
        "feature_runs_required": {
            "passed": sum(1 for r in req_feat if r["ok"]),
            "accepted_with_known_encrypted_only_exclusions": len(req_feat_excluded),
            "gate_passed": sum(1 for r in req_feat if feature_run_accepted(r)),
            "total": len(req_feat),
        },
        "feature_runs_informational_off": {"passed": sum(1 for r in info_feat if r["ok"]), "total": len(info_feat)},
        "known_encrypted_only_exclusions": {
            "configured_cases": sorted(KNOWN_ENCRYPTED_ONLY_EXCLUSIONS),
            "accepted_runs": len(known_excl),
            "accepted_case_names": sorted({
                c["name"] for run in known_excl for c in run.get("accepted_cases", [])
            }) if known_excl else [],
            "raw_failures_kept": True,
        },
        "manual_real_encryption_classification": enc_cls,
        "manual_real_unencrypted_breakdown": unenc_breakdown,
        "manual_real_case_summary": case_summary,
        "unencrypted_case_breakdown": {
            "source": unenc_breakdown["source"],
            "unencrypted_passed": unenc_breakdown["cases"]["unencrypted"]["passed"],
            "unencrypted_failed": unenc_breakdown["cases"]["unencrypted"]["failed"],
            "supported_encrypted_passed": unenc_breakdown["cases"]["supported_encrypted"]["passed"],
            "supported_encrypted_failed": unenc_breakdown["cases"]["supported_encrypted"]["failed"],
            "counted_as_successes": unenc_breakdown["counted_as_successes"],
            "unencrypted_counted_as_successes": unenc_breakdown["unencrypted_counted_as_successes"],
            "encrypted_counted_as_successes": unenc_breakdown["encrypted_counted_as_successes"],
            "encrypted_printed_pass_not_counted": unenc_breakdown["cases"]["unsupported_encrypted_not_counted"]["printed_pass_not_counted"],
            "encrypted_failed": unenc_breakdown["cases"]["unsupported_encrypted_not_counted"]["failed"],
        },
        "sanitizer_configs": {
            "passed": sum(1 for c in san["configs"] if c["status"] == "PASS"),
            "failed": sum(1 for c in san["configs"] if c["status"] == "FAIL"),
            "unavailable": sum(1 for c in san["configs"] if c["status"] == "UNAVAILABLE"),
            "total": len(san["configs"]),
        },
        "sanitizer_fixture_runs": {"passed": sum(1 for r in san_runs if r["ok"]), "total": len(san_runs)},
        "fixtures": [f["name"] for f in san.get("fixtures", [])],
        "sanitizer_image_fixture_runs": {
            "passed": sum(1 for r in san_image_runs if r["ok"]),
            "total": len(san_image_runs),
        },
        "image_fixtures": [f["name"] for f in san.get("image_fixtures", [])],
        "non_native_scalar_builds": {
            "passed": sum(1 for c in built if c.get("non_native_scalar") and c["status"] == "PASS"),
            "total": sum(1 for c in built if c.get("non_native_scalar")),
            "configs": [c["config"] for c in built if c.get("non_native_scalar")],
        },
    }
    report["summary"] = summary
    report["manual_real_unencrypted_breakdown"] = unenc_breakdown
    report["manual_real_case_summary"] = case_summary
    if not feature_tests:
        warnings.append("no new feature tests (tests/*.py, *.sh, *.c) are present in tests/ yet (only manual_fonts.py was run)")

    status, code = final_status(failures, incomplete)
    report["status"] = status
    report["exit_code"] = code
    report["duration_s"] = round(time.monotonic() - t_start, 3)
    report_path = write_report(report, scratch)
    print_final(report, status, code, report_path, scratch)
    return code


if __name__ == "__main__":
    sys.exit(main())
