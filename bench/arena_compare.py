#!/usr/bin/env python3
"""Paired A/B benchmark runner for the 12 BestPDF PDF Arena sessions.

Compares two versions of the standalone kret-pdf-engine on the same machine:

  * baseline: a clean `git archive` of a revision (default: `main`)
  * candidate: either a clean `git archive` of another revision, or `worktree`
    (tracked files as they are in the working tree plus untracked new engine
    sources under src/, include/ and third_party/)

Each version is exported to a fresh directory, an embedded arena adapter
(same CLI/JSON protocol as `bench/run_bench.py`) is compiled against the public
`include/kret_pdf_engine.h` API, and the shared library is built with the
repository's top-level Makefile (`make shared`). No git state is modified:
only read-only git commands are used.

The runner then executes the 12 sessions from `bench/run_bench.py` at 1000 px,
one fresh subprocess per measurement, in balanced alternating order. For
every run it records timings from the adapter (`open_s`, `draw_s`, `total_s`),
wall time (`real_s`), CPU time (`cpu_s`) and peak RSS (`peak_rss_mib`) from
wait4 rusage, plus the SHA-256 of the rendered PPM. Results include per-session
medians, paired bootstrap uncertainty for the median difference, pixel
identity checks, expected session ID/dimension validation, and exact snapshot
and hardware metadata in a JSON report.

Only the Python standard library is required.

Usage examples:
  python3 bench/arena_compare.py 4bdb5cc --baseline main
  python3 bench/arena_compare.py worktree --baseline main --repeats 6
  python3 bench/arena_compare.py 4bdb5cc --baseline main --only fractal,babel:zoom --repeats 2
"""

import argparse
import datetime
import hashlib
import json
import os
import platform
import random
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PDFS_DIR = os.path.join(ROOT, "arena", "out")
REF_DIR = os.path.join(ROOT, "arena", "out", "medidas")
DEFAULT_JSON = os.path.join(ROOT, "bench", "arena_compare.json")
SCRATCH_BASE = os.path.join(ROOT, ".tmp")
LADO = 1000
DEFAULT_REPEATS = 6
DEFAULT_TIMEOUT = 60.0
DEFAULT_BOOTSTRAP_ITERS = 2000
DEFAULT_BOOTSTRAP_SEED = 20261218

# All 12 PDF Arena sessions, identical to bench/run_bench.py:
# (pdf, session_name, page_number, expected [wpx, hpx] at LADO=1000)
SESSIONS = [
    ("fractal", "portada", 1, (1000, 1000)),
    ("gigapixel", "portada", 1, (1000, 1000)),
    ("abismo", "portada", 1, (1000, 1000)),
    ("malla", "portada", 1, (1000, 1000)),
    ("infinito", "portada", 1, (773, 1000)),
    ("babel", "portada", 1, (1000, 1000)),
    ("oraculo", "portada", 1, (1000, 1000)),
    ("guiones", "portada", 1, (1000, 1000)),
    ("ovillo", "portada", 1, (1000, 1000)),
    ("infinito", "aleatoria", 982335, (773, 1000)),
    ("infinito", "honda", 999999, (1000, 707)),
    ("babel", "zoom", 2, (1000, 1000)),
]

METRICS = ("open_s", "draw_s", "total_s", "real_s", "cpu_s", "peak_rss_mib")
TIMING_METRIC = "real_s"

# Embedded adapter source. Kept inside this file so the runner works on a clean
# git checkout of any revision without depending on engine/ files.
ADAPTER_SOURCE = r'''/* SPDX-License-Identifier: AGPL-3.0-only
 * BestPDF arena adapter for kret-pdf-engine, embedded in bench/arena_compare.py.
 *
 * Protocol (same as bench/run_bench.py / arena/medir/adaptadores/comun.h):
 *   arena_adapter FILE.pdf LADO_PX PREFIJO PAGINA [PAGINA...]
 * One JSON event line per step on stdout; writes PREFIJO_pN.ppm (binary P6).
 * PPM writing is outside the timed open/page measurements.
 */
#define _POSIX_C_SOURCE 200809L
#include "kret_pdf_engine.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
static double ahora(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)freq.QuadPart;
}
#else
static double ahora(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
#endif

static void json_str(const char *s) {
    putchar('"');
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            putchar('\\');
            putchar(c);
        } else if (c < 0x20) {
            printf("\\u%04x", c);
        } else {
            putchar(c);
        }
    }
    putchar('"');
}

static void evento_motor(const char *nombre, const char *version) {
    printf("{\"paso\":\"motor\",\"nombre\":");
    json_str(nombre);
    printf(",\"version\":");
    json_str(version);
    printf("}\n");
    fflush(stdout);
}

static void evento_abrir(double s, int paginas) {
    printf("{\"paso\":\"abrir\",\"s\":%.6f,\"paginas\":%d}\n", s, paginas);
    fflush(stdout);
}

static void evento_pagina(int n, double s, double w, double h, int wpx, int hpx) {
    printf("{\"paso\":\"pagina\",\"n\":%d,\"s\":%.6f,\"pt\":[%.3f,%.3f],\"px\":[%d,%d]}\n",
           n, s, w, h, wpx, hpx);
    fflush(stdout);
}

static void evento_error(const char *paso, int n, const char *msg) {
    printf("{\"paso\":\"%s\"", paso);
    if (n > 0) printf(",\"n\":%d", n);
    printf(",\"error\":");
    json_str(msg ? msg : "");
    printf("}\n");
    fflush(stdout);
}

static void encajar(double w, double h, int lado, int *wpx, int *hpx) {
    if (w >= h) {
        *wpx = lado;
        *hpx = (int)llround((double)lado * (h / w));
    } else {
        *hpx = lado;
        *wpx = (int)llround((double)lado * (w / h));
    }
    if (*wpx < 1) *wpx = 1;
    if (*hpx < 1) *hpx = 1;
}

static int write_ppm_rgb_from_rgba(const char *path, const uint8_t *rgba, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    int chunk_rows = 64;
    if (chunk_rows > h) chunk_rows = h;
    size_t chunk_px = (size_t)w * (size_t)chunk_rows;
    uint8_t *rgb = (uint8_t *)malloc(chunk_px * 3u);
    if (!rgb) {
        size_t npx = (size_t)w * (size_t)h;
        for (size_t i = 0; i < npx; i++) {
            fwrite(rgba + i * 4u, 1, 3, f);
        }
        fclose(f);
        return 0;
    }
    for (int y = 0; y < h; y += chunk_rows) {
        int rows = h - y;
        if (rows > chunk_rows) rows = chunk_rows;
        size_t npx = (size_t)w * (size_t)rows;
        const uint8_t *s = rgba + (size_t)y * (size_t)w * 4u;
        uint8_t *d = rgb;
        for (size_t i = 0; i < npx; i++) {
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
            s += 4;
            d += 3;
        }
        fwrite(rgb, 1, npx * 3u, f);
    }
    free(rgb);
    if (fclose(f) != 0) return -1;
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "Usage: %s FILE.pdf LADO_PX PREFIJO PAGINA [PAGINA...]\n", argv[0]);
        return 1;
    }

    const char *pdf_path = argv[1];
    int lado = atoi(argv[2]);
    if (lado < 1) lado = 1;
    const char *prefijo = argv[3];

    evento_motor("kret-pdf-engine", bp_version());

    char err_buf[256] = {0};
    double t0 = ahora();
    bp_doc *doc = bp_open_file(pdf_path, err_buf, sizeof(err_buf));
    double dt_open = ahora() - t0;
    if (!doc) {
        evento_error("abrir", 0, err_buf[0] ? err_buf : "bp_open_file failed");
        return 1;
    }

    int n_pages = bp_page_count(doc);
    evento_abrir(dt_open, n_pages);

    for (int i = 4; i < argc; i++) {
        int p = atoi(argv[i]);
        if (p < 1 || p > n_pages) {
            evento_error("pagina", p, "page out of range");
            continue;
        }

        double tp0 = ahora();
        bp_page_box box;
        if (bp_page_info(doc, p - 1, &box) != 0) {
            evento_error("pagina", p, "bp_page_info failed");
            continue;
        }

        double uu = (box.user_unit > 0.0) ? box.user_unit : 1.0;
        double w = fabs(box.x1 - box.x0) * uu;
        double h = fabs(box.y1 - box.y0) * uu;
        int rot = ((box.rotate % 360) + 360) % 360;
        if (rot == 90 || rot == 270) {
            double tmp = w;
            w = h;
            h = tmp;
        }
        if (w <= 0.0) w = 612.0;
        if (h <= 0.0) h = 792.0;

        int wpx = 0, hpx = 0;
        encajar(w, h, lado, &wpx, &hpx);

        uint8_t *rgba = (uint8_t *)malloc((size_t)wpx * (size_t)hpx * 4u);
        if (!rgba) {
            evento_error("pagina", p, "out of memory");
            continue;
        }

        bp_render_opts opts = {0};
        opts.bg_rgba = 0xFFFFFFFFu;
        int rc = bp_render_page(doc, p - 1, wpx, hpx, &opts, rgba);
        double dt_page = ahora() - tp0;

        if (rc != 0) {
            free(rgba);
            evento_error("pagina", p, "bp_render_page failed");
            continue;
        }

        evento_pagina(p, dt_page, w, h, wpx, hpx);

        char ppm_path[1024];
        snprintf(ppm_path, sizeof(ppm_path), "%s_p%d.ppm", prefijo, p);
        if (write_ppm_rgb_from_rgba(ppm_path, rgba, wpx, hpx) != 0) {
            free(rgba);
            evento_error("pagina", p, "failed to write ppm");
            continue;
        }
        free(rgba);
    }

    bp_close(doc);
    return 0;
}
'''


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def git(args, cwd=ROOT) -> str:
    """Run a read-only git command and return stdout decoded."""
    proc = subprocess.run(
        ["git", *args],
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"git {' '.join(args)} failed ({proc.returncode}): "
            f"{proc.stderr.decode('utf-8', 'replace').strip()}"
        )
    return proc.stdout.decode("utf-8", "replace")


def resolve_commit(rev: str) -> str:
    out = git(["rev-parse", "--verify", f"{rev}^{{commit}}"]).strip()
    if not re.fullmatch(r"[0-9a-fA-F]{40,64}", out):
        raise RuntimeError(f"Unexpected commit id for {rev!r}: {out!r}")
    return out


def commit_info(rev: str):
    commit = resolve_commit(rev)
    subject = git(["log", "-1", "--format=%s", commit]).strip()
    committer_date = git(["log", "-1", "--format=%cI", commit]).strip()
    return {
        "requested": rev,
        "resolved_commit": commit,
        "subject": subject,
        "commit_date": committer_date,
    }


def _copy_or_link(src: str, dst: str):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if os.path.islink(src):
        linkto = os.readlink(src)
        if os.path.lexists(dst):
            os.unlink(dst)
        os.symlink(linkto, dst)
    else:
        shutil.copy2(src, dst)


def export_git_snapshot(commit: str, dest: str):
    """Extract a clean git archive of commit into dest."""
    os.makedirs(dest, exist_ok=True)
    tar_path = dest.rstrip(os.sep) + ".tar"
    try:
        subprocess.run(
            ["git", "archive", "--format=tar", f"--output={tar_path}", commit],
            cwd=ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=True,
        )
        with tarfile.open(tar_path, "r:") as tf:
            try:
                tf.extractall(dest, filter="data")
            except TypeError:  # Python < 3.12
                tf.extractall(dest)
    finally:
        if os.path.exists(tar_path):
            os.unlink(tar_path)


def export_worktree_snapshot(dest: str):
    """Copy tracked working-tree files plus untracked new engine sources."""
    os.makedirs(dest, exist_ok=True)
    tracked = [p for p in git(["ls-files", "-z"]).split("\0") if p]
    copied_tracked = 0
    skipped_deleted = []
    for rel in tracked:
        src = os.path.join(ROOT, rel)
        dst = os.path.join(dest, rel)
        if os.path.isfile(src) or os.path.islink(src):
            _copy_or_link(src, dst)
            copied_tracked += 1
        else:
            skipped_deleted.append(rel)

    untracked = [p for p in git(["ls-files", "--others", "--exclude-standard", "-z"]).split("\0") if p]
    new_engine_prefixes = ("src/", "include/", "third_party/")
    copied_new = []
    for rel in sorted(untracked):
        if not rel.startswith(new_engine_prefixes):
            continue
        src = os.path.join(ROOT, rel)
        dst = os.path.join(dest, rel)
        if os.path.isfile(src) or os.path.islink(src):
            _copy_or_link(src, dst)
            copied_new.append(rel)

    status = git(["status", "--porcelain=v1"])
    info = {
        "head_commit": resolve_commit("HEAD"),
        "head_subject": git(["log", "-1", "--format=%s", "HEAD"]).strip(),
        "dirty": bool(status.strip()),
        "git_status_porcelain": [ln for ln in status.splitlines() if ln.strip()],
        "tracked_files_copied": copied_tracked,
        "tracked_files_absent_in_worktree": skipped_deleted,
        "untracked_engine_sources_included": copied_new,
    }
    return info


def snapshot_manifest(dest: str) -> dict:
    """SHA-256 every file in a snapshot; return manifest and aggregate digest."""
    files = {}
    for dirpath, dirnames, filenames in os.walk(dest):
        dirnames.sort()
        for name in sorted(filenames):
            path = os.path.join(dirpath, name)
            rel = os.path.relpath(path, dest).replace(os.sep, "/")
            if os.path.islink(path):
                files[rel] = "symlink:" + os.readlink(path)
            else:
                files[rel] = sha256_file(path)
    digest = hashlib.sha256()
    for rel in sorted(files):
        digest.update(rel.encode("utf-8"))
        digest.update(b"\0")
        digest.update(files[rel].encode("utf-8"))
        digest.update(b"\n")
    return {
        "file_count": len(files),
        "digest_sha256": digest.hexdigest(),
        "files": files,
    }


def hardware_metadata() -> dict:
    cpu_model = platform.processor() or platform.machine()
    vendor = None
    physical_cores = None
    siblings = None
    cpu_max_mhz = None
    try:
        with open("/proc/cpuinfo", "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                key, _, value = line.partition(":")
                k = key.strip().lower()
                v = value.strip()
                if k == "model name" and cpu_model in (platform.processor() or "", platform.machine()):
                    cpu_model = v
                elif k == "vendor_id" and vendor is None:
                    vendor = v
                elif k == "cpu cores" and physical_cores is None:
                    physical_cores = int(v)
                elif k == "siblings" and siblings is None:
                    siblings = int(v)
                elif k == "cpu mhz" and cpu_max_mhz is None:
                    try:
                        cpu_max_mhz = float(v)
                    except ValueError:
                        pass
    except (OSError, ValueError):
        pass
    mem_total_mib = None
    try:
        with open("/proc/meminfo", "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    mem_total_mib = round(int(line.split()[1]) / 1024.0, 1)
                    break
    except (OSError, ValueError):
        pass
    affinity = None
    try:
        affinity = len(os.sched_getaffinity(0))
    except (AttributeError, OSError):
        pass
    uname = platform.uname()
    load_avg = None
    try:
        load_avg = [round(x, 3) for x in os.getloadavg()]
    except OSError:
        pass
    return {
        "system": uname.system,
        "kernel_release": uname.release,
        "kernel_version": uname.version,
        "machine": uname.machine,
        "processor": platform.processor(),
        "cpu_model": cpu_model,
        "cpu_vendor": vendor,
        "logical_cpus": os.cpu_count(),
        "schedulable_cpus": affinity,
        "physical_cores": physical_cores,
        "threads_per_core": (siblings // physical_cores) if siblings and physical_cores else None,
        "cpu_mhz_first_core": cpu_max_mhz,
        "memory_total_mib": mem_total_mib,
        "load_average_start": load_avg,
        "python": platform.python_version(),
    }


def clean_build_env() -> dict:
    remove = {
        "CC", "AR", "CFLAGS", "CPPFLAGS", "LDFLAGS", "LDLIBS", "ARCH_FLAGS",
        "BUILD_DIR", "FREETYPE", "USE_ZLIB_NG", "MAKEFLAGS", "MFLAGS", "MAKELEVEL",
        "MAKE_TERMOUT", "MAKE_TERMERR", "LD_PRELOAD", "LD_LIBRARY_PATH",
        "DYLD_LIBRARY_PATH", "DYLD_INSERT_LIBRARIES",
    }
    env = {k: v for k, v in os.environ.items() if k not in remove}
    env["LC_ALL"] = "C"
    env["LANG"] = "C"
    return env


def adapter_compile_flags(snapshot_dir: str) -> list:
    machine = platform.machine().lower()
    if machine in ("arm64", "aarch64"):
        arch = "-mcpu=native"
    else:
        arch = "-march=native"
    flags = [
        "-std=c11", "-O3", arch, "-ffast-math", "-fno-finite-math-only",
        "-Wall", "-Wextra", "-fPIC",
    ]
    if platform.system() == "Darwin":
        flags.append("-D_DARWIN_C_SOURCE")
    flags.append(f"-I{os.path.join(snapshot_dir, 'include')}")
    return flags


def shared_library_path(build_dir: str) -> str:
    candidates = [
        os.path.join(build_dir, "libkret_pdf_engine.so"),
        os.path.join(build_dir, "libkret_pdf_engine.dylib"),
        os.path.join(build_dir, "libkret_pdf_engine.dll"),
    ]
    for path in candidates:
        if os.path.isfile(path):
            return path
    raise RuntimeError(f"Shared library not found in {build_dir}: tried {candidates}")


def build_variant(label: str, snapshot_dir: str, work_dir: str, env: dict) -> dict:
    """Build shared library via Make and compile the embedded arena adapter."""
    cc = shutil.which("cc") or "cc"
    ar = shutil.which("ar") or "ar"
    build_dir = os.path.join(snapshot_dir, "build")
    make_cmd = [
        "make", "-C", snapshot_dir, "-j4", "shared",
        f"CC={cc}", f"AR={ar}",
    ]
    make_proc = subprocess.run(
        make_cmd,
        cwd=snapshot_dir,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
        check=False,
    )
    make_log_path = os.path.join(work_dir, f"build_{label}_make.log")
    with open(make_log_path, "w", encoding="utf-8") as f:
        f.write(make_proc.stdout)
    if make_proc.returncode != 0:
        tail = "\n".join(make_proc.stdout.splitlines()[-40:])
        raise RuntimeError(
            f"make shared failed for {label} (exit {make_proc.returncode})\n"
            f"log: {make_log_path}\n{tail}"
        )
    lib_path = shared_library_path(build_dir)
    lib_dir = os.path.dirname(lib_path)

    adapter_src = os.path.join(work_dir, f"arena_adapter_{label}.c")
    with open(adapter_src, "w", encoding="utf-8") as f:
        f.write(ADAPTER_SOURCE)
    adapter_bin = os.path.join(lib_dir, "arena_adapter")
    adapter_flags = adapter_compile_flags(snapshot_dir)
    link_flags = [
        f"-L{lib_dir}", "-lkret_pdf_engine",
        f"-Wl,-rpath,{lib_dir}",
        "-lz", "-lm", "-lpthread",
    ]
    adapter_cmd = [cc, *adapter_flags, adapter_src, *link_flags, "-o", adapter_bin]
    adapter_proc = subprocess.run(
        adapter_cmd,
        cwd=snapshot_dir,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
        check=False,
    )
    adapter_log_path = os.path.join(work_dir, f"build_{label}_adapter.log")
    with open(adapter_log_path, "w", encoding="utf-8") as f:
        f.write(adapter_proc.stdout)
    if adapter_proc.returncode != 0:
        raise RuntimeError(
            f"Adapter build failed for {label} (exit {adapter_proc.returncode})\n"
            f"log: {adapter_log_path}\n{adapter_proc.stdout}"
        )

    build_commands = [
        ln.strip() for ln in make_proc.stdout.splitlines()
        if " -c " in ln or " -shared " in ln or " -dynamiclib " in ln
    ]
    return {
        "snapshot_dir": snapshot_dir,
        "adapter_bin": adapter_bin,
        "library_path": lib_path,
        "library_sha256": sha256_file(lib_path),
        "adapter_binary_sha256": sha256_file(adapter_bin),
        "adapter_source_sha256": sha256_bytes(ADAPTER_SOURCE.encode("utf-8")),
        "make_command": make_cmd,
        "make_log": make_log_path,
        "make_compile_commands": build_commands,
        "adapter_command": adapter_cmd,
        "adapter_compile_flags": adapter_flags,
        "adapter_log": adapter_log_path,
    }


def validate_session_table():
    if len(SESSIONS) != 12:
        raise RuntimeError(f"Expected 12 sessions, found {len(SESSIONS)}")
    ids = [f"{pdf}:{session}:p{page}" for pdf, session, page, _ in SESSIONS]
    if len(set(ids)) != len(ids):
        raise RuntimeError("Duplicate session IDs in SESSIONS table")
    for pdf, session, page, px in SESSIONS:
        if not pdf or not session or page < 1:
            raise RuntimeError(f"Invalid session entry: {(pdf, session, page, px)}")
        if len(px) != 2 or px[0] < 1 or px[1] < 1:
            raise RuntimeError(f"Invalid expected px for {pdf}:{session}: {px}")


def filter_sessions(only_arg: str):
    if not only_arg:
        return list(SESSIONS)
    tokens = [t.strip() for t in only_arg.split(",") if t.strip()]
    selected = []
    for pdf, session, page, px in SESSIONS:
        keys = {
            pdf,
            session,
            f"{pdf}:{session}",
            f"{pdf}_{session}",
            f"{pdf}_p{page}",
            f"{pdf}:{page}",
            f"{pdf}:{session}:p{page}",
        }
        if any(tok in keys for tok in tokens):
            selected.append((pdf, session, page, px))
    if not selected:
        raise SystemExit(f"No sessions matched --only={only_arg!r}")
    return selected


def parse_ppm_and_hash(path: str):
    """Return (sha256, width, height, uniform, nbytes) for a binary P6 PPM."""
    with open(path, "rb") as f:
        data = f.read()
    digest = sha256_bytes(data)
    fields = []
    pos = 0
    token_re = re.compile(rb"\s*(?:#[^\n]*\n\s*)*(\S+)")
    while len(fields) < 4:
        m = token_re.match(data, pos)
        if not m:
            raise ValueError("invalid PPM header")
        fields.append(m.group(1))
        pos = m.end()
    magic, w_b, h_b, maxval_b = fields
    if magic != b"P6":
        raise ValueError(f"unsupported PPM magic {magic!r}")
    w, h, maxval = int(w_b), int(h_b), int(maxval_b)
    if w <= 0 or h <= 0 or maxval != 255:
        raise ValueError(f"unsupported PPM geometry {w}x{h} maxval={maxval}")
    if pos >= len(data):
        raise ValueError("truncated PPM header")
    pixel_offset = pos + 1
    expected = w * h * 3
    available = len(data) - pixel_offset
    if available < expected:
        raise ValueError(f"truncated PPM data: got {available} bytes, expected {expected}")
    if available != expected:
        raise ValueError(f"unexpected trailing PPM data: {available - expected} extra bytes")
    pixels = data[pixel_offset:pixel_offset + expected]
    uniform = pixels == pixels[:3] * (w * h)
    return digest, w, h, bool(uniform), len(data)


def run_measurement(bin_path: str, pdf_path: str, page: int, expected_px, base_dir: str,
                    timeout: float, env: dict) -> dict:
    """Run one fresh adapter process and collect timing, rusage, events and PPM hash."""
    os.makedirs(base_dir, exist_ok=True)
    prefix = os.path.join(base_dir, "out")
    ppm_path = f"{prefix}_p{page}.ppm"
    log_path = os.path.join(base_dir, "stderr.log")
    if os.path.exists(ppm_path):
        os.remove(ppm_path)

    result = {
        "status": "FAIL",
        "returncode": None,
        "signal": None,
        "timed_out": False,
        "open_s": None,
        "draw_s": None,
        "total_s": None,
        "real_s": None,
        "cpu_s": None,
        "peak_rss_mib": None,
        "doc_pages": None,
        "pt": None,
        "px": None,
        "ppm_sha256": None,
        "ppm_dimensions": None,
        "ppm_bytes": None,
        "uniform": False,
        "motor": {},
        "errors": [],
        "stderr": [],
        "error": None,
    }
    if not os.path.isfile(pdf_path):
        result["error"] = f"Missing PDF: {pdf_path}"
        return result

    cmd = [bin_path, pdf_path, str(LADO), prefix, str(page)]
    events = []
    finished = threading.Event()
    timed_out_flag = {"value": False}
    with open(log_path, "w", encoding="utf-8", errors="replace") as ferr:
        proc = subprocess.Popen(
            cmd,
            cwd=ROOT,
            env=env,
            stdout=subprocess.PIPE,
            stderr=ferr,
            start_new_session=True,
        )

        def read_stdout():
            assert proc.stdout is not None
            for raw_line in proc.stdout:
                line = raw_line.decode("utf-8", errors="replace").strip()
                if not line:
                    continue
                try:
                    events.append(json.loads(line))
                except json.JSONDecodeError:
                    pass

        reader = threading.Thread(target=read_stdout, daemon=True)
        reader.start()

        def kill_proc():
            if finished.is_set():
                return
            timed_out_flag["value"] = True
            try:
                os.killpg(proc.pid, signal.SIGTERM)
            except (ProcessLookupError, OSError):
                return
            if finished.wait(2.0):
                return
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except (ProcessLookupError, OSError):
                pass

        timer = threading.Timer(timeout, kill_proc)
        t0 = time.perf_counter()
        timer.start()
        try:
            _, status, usage = os.wait4(proc.pid, 0)
            real_s = time.perf_counter() - t0
            returncode = os.waitstatus_to_exitcode(status)
            cpu_s = usage.ru_utime + usage.ru_stime
            peak_rss_mib = usage.ru_maxrss / 1024.0
        finally:
            finished.set()
            timer.cancel()
        proc.returncode = returncode
        reader.join(timeout=5.0)

    result["returncode"] = returncode
    result["timed_out"] = bool(timed_out_flag["value"])
    if returncode is not None and returncode < 0 and not result["timed_out"]:
        try:
            result["signal"] = signal.Signals(-returncode).name
        except ValueError:
            result["signal"] = f"SIG{-returncode}"
    result["real_s"] = real_s
    result["cpu_s"] = cpu_s
    result["peak_rss_mib"] = peak_rss_mib

    if os.path.isfile(log_path):
        with open(log_path, "r", encoding="utf-8", errors="replace") as f:
            result["stderr"] = [ln.rstrip() for ln in f if ln.strip()][-10:]

    errors = []
    motor = {}
    for ev in events:
        paso = ev.get("paso")
        if paso == "motor":
            motor = {"nombre": str(ev.get("nombre", "")), "version": str(ev.get("version", ""))}
        elif paso == "abrir":
            if "s" in ev:
                result["open_s"] = float(ev["s"])
            if "paginas" in ev:
                result["doc_pages"] = int(ev["paginas"])
            if "error" in ev:
                errors.append(f"abrir: {ev['error']}")
        elif paso == "pagina":
            if ev.get("n") == page:
                if "s" in ev:
                    result["draw_s"] = float(ev["s"])
                if "pt" in ev:
                    result["pt"] = ev["pt"]
                if "px" in ev:
                    result["px"] = ev["px"]
                if "error" in ev:
                    errors.append(f"pagina {page}: {ev['error']}")
            elif "error" in ev:
                errors.append(f"pagina {ev.get('n')}: {ev['error']}")
        elif "error" in ev:
            errors.append(str(ev["error"]))
    result["motor"] = motor
    result["errors"] = errors
    if result["open_s"] is not None and result["draw_s"] is not None:
        result["total_s"] = result["open_s"] + result["draw_s"]

    ppm_err = None
    if os.path.isfile(ppm_path):
        try:
            digest, w, h, uniform, nbytes = parse_ppm_and_hash(ppm_path)
            result["ppm_sha256"] = digest
            result["ppm_dimensions"] = [w, h]
            result["uniform"] = uniform
            result["ppm_bytes"] = nbytes
        except Exception as exc:  # noqa: BLE001 - report any PPM parsing failure
            ppm_err = f"Invalid PPM: {exc}"
    else:
        ppm_err = "Missing output PPM"
    if os.path.exists(ppm_path):
        os.remove(ppm_path)

    expected_px_list = [int(expected_px[0]), int(expected_px[1])]
    checks = []
    if result["timed_out"]:
        checks.append(f"Exceeded {timeout:g}s timeout")
    elif returncode != 0:
        sig_msg = f"signal {result['signal']}" if result["signal"] else f"exit code {returncode}"
        checks.append("; ".join(errors) if errors else sig_msg)
    elif errors:
        checks.append("; ".join(errors))
    elif result["open_s"] is None or result["draw_s"] is None:
        checks.append("Missing abrir/pagina JSON timing events")
    if ppm_err:
        checks.append(ppm_err)
    if result["px"] != expected_px_list:
        checks.append(f"page event px {result['px']} != expected {expected_px_list}")
    if result["ppm_dimensions"] != expected_px_list:
        checks.append(f"PPM dimensions {result['ppm_dimensions']} != expected {expected_px_list}")
    if result["doc_pages"] is not None and result["doc_pages"] < page:
        checks.append(f"doc_pages {result['doc_pages']} < requested page {page}")
    if result["pt"] is not None:
        if not (isinstance(result["pt"], list) and len(result["pt"]) == 2
                and all(isinstance(v, (int, float)) and v > 0 for v in result["pt"])):
            checks.append(f"invalid page event pt {result['pt']!r}")
    if not result["uniform"] and result["ppm_sha256"] is not None:
        pass
    elif result["ppm_sha256"] is not None:
        checks.append("Uniform (blank/single-color) image")
    if checks:
        result["status"] = "FAIL"
        result["error"] = "; ".join(checks)
    else:
        result["status"] = "PASS"
    return result


def r6(value):
    return None if value is None else round(float(value), 6)


def r3(value):
    return None if value is None else round(float(value), 3)


def metric_median(runs: list, metric: str):
    vals = [r[metric] for r in runs if r.get("status") == "PASS" and r.get(metric) is not None]
    return statistics.median(vals) if vals else None


def percentile_sorted(sorted_values: list, q: float) -> float:
    if len(sorted_values) == 1:
        return sorted_values[0]
    pos = q * (len(sorted_values) - 1)
    lo = int(pos)
    hi = min(lo + 1, len(sorted_values) - 1)
    frac = pos - lo
    return sorted_values[lo] * (1.0 - frac) + sorted_values[hi] * frac


def bootstrap_median_ci(values: list, key: str, iters: int, seed: int):
    """Deterministic percentile bootstrap 95% CI for the median of values."""
    if not values:
        return None, None
    if len(values) == 1:
        return values[0], values[0]
    rng = random.Random(seed ^ zlib.crc32(key.encode("utf-8")))
    n = len(values)
    medians = []
    for _ in range(iters):
        sample = [values[rng.randrange(n)] for _ in range(n)]
        medians.append(statistics.median(sample))
    medians.sort()
    return percentile_sorted(medians, 0.025), percentile_sorted(medians, 0.975)


def summarize_paired(diffs: list, key: str, iters: int, seed: int, round_fun) -> dict:
    if not diffs:
        return {"n_pairs": 0, "median_diff": None, "ci95_low": None, "ci95_high": None,
                "mean_diff": None, "min_diff": None, "max_diff": None,
                "negative": 0, "positive": 0, "zero": 0}
    lo, hi = bootstrap_median_ci(diffs, key, iters, seed)
    neg = sum(1 for d in diffs if d < 0)
    pos = sum(1 for d in diffs if d > 0)
    zero = sum(1 for d in diffs if d == 0)
    return {
        "n_pairs": len(diffs),
        "median_diff": round_fun(statistics.median(diffs)),
        "ci95_low": round_fun(lo),
        "ci95_high": round_fun(hi),
        "mean_diff": round_fun(statistics.mean(diffs)),
        "min_diff": round_fun(min(diffs)),
        "max_diff": round_fun(max(diffs)),
        "negative": neg,
        "positive": pos,
        "zero": zero,
    }


def session_summary(runs: list) -> dict:
    passed = [r for r in runs if r["status"] == "PASS"]
    medians = {}
    for metric in METRICS:
        value = metric_median(runs, metric)
        medians[metric] = r3(value) if metric == "peak_rss_mib" else r6(value)
    return {
        "runs": len(runs),
        "passed": len(passed),
        "failed": len(runs) - len(passed),
        "medians": medians,
        "min_real_s": r6(min((r["real_s"] for r in passed), default=None)),
        "max_real_s": r6(max((r["real_s"] for r in passed), default=None)),
        "max_peak_rss_mib": r3(max((r["peak_rss_mib"] for r in passed), default=None)),
        "raw": runs,
    }


def order_schedule(session_index: int, repeats: int) -> list:
    """Balanced alternating pair order; AB / BA alternates each round and by session."""
    schedule = []
    for rnd in range(repeats):
        first_baseline = ((rnd + session_index) % 2 == 0)
        order = ["baseline", "candidate"] if first_baseline else ["candidate", "baseline"]
        schedule.append(order)
    return schedule


def median_of_medians(variant_summary: dict, metric: str):
    value = variant_summary["medians"].get(metric)
    return value


def compare_metric_pairs(baseline_runs: list, candidate_runs: list, metric: str):
    """Pair runs by round (each round has one baseline and one candidate run)."""
    by_key_b = {(r["round"], r["variant"]): r for r in baseline_runs}
    by_key_c = {(r["round"], r["variant"]): r for r in candidate_runs}
    rounds = sorted({r["round"] for r in baseline_runs} | {r["round"] for r in candidate_runs})
    diffs = []
    per_round = []
    for rnd in rounds:
        rb = by_key_b.get((rnd, "baseline"))
        rc = by_key_c.get((rnd, "candidate"))
        vb = rb.get(metric) if rb and rb.get("status") == "PASS" else None
        vc = rc.get(metric) if rc and rc.get("status") == "PASS" else None
        diff = (vc - vb) if (vb is not None and vc is not None) else None
        if diff is not None:
            diffs.append(diff)
        per_round.append({
            "round": rnd,
            "baseline": vb,
            "candidate": vc,
            "diff": diff,
        })
    return diffs, per_round


def analyze_session(idx: int, session_spec, baseline_runs: list, candidate_runs: list,
                    baseline_build: dict, candidate_build: dict,
                    iters: int, seed: int) -> dict:
    pdf, session, page, expected_px = session_spec
    base_summary = session_summary(baseline_runs)
    cand_summary = session_summary(candidate_runs)
    paired = {"metrics": {}, "per_round_metric_real_s": []}
    metric_diffs = {}
    for metric in METRICS:
        diffs, per_round = compare_metric_pairs(baseline_runs, candidate_runs, metric)
        metric_diffs[metric] = diffs
        round_fun = r3 if metric == "peak_rss_mib" else r6
        paired["metrics"][metric] = summarize_paired(
            diffs, f"{pdf}:{session}:{page}:{metric}", iters, seed, round_fun
        )
        if metric == TIMING_METRIC:
            paired["per_round_metric_real_s"] = [
                {
                    "round": p["round"],
                    "baseline": r6(p["baseline"]),
                    "candidate": r6(p["candidate"]),
                    "diff": r6(p["diff"]),
                }
                for p in per_round
            ]
    b_med = base_summary["medians"]
    c_med = cand_summary["medians"]
    for metric, mult in (("total_s", 1), ("real_s", 1), ("cpu_s", 1), ("peak_rss_mib", 1)):
        bv, cv = b_med.get(metric), c_med.get(metric)
        if bv is not None and cv is not None and cv > 0:
            paired[f"speedup_{metric}"] = round(bv / cv, 4)
            paired[f"change_pct_{metric}"] = round((cv - bv) / bv * 100.0, 3) if bv > 0 else None
        else:
            paired[f"speedup_{metric}"] = None
            paired[f"change_pct_{metric}"] = None

    # SHA-256 PPM comparison across all runs and per paired round.
    b_hashes = [r["ppm_sha256"] for r in baseline_runs if r["status"] == "PASS" and r["ppm_sha256"]]
    c_hashes = [r["ppm_sha256"] for r in candidate_runs if r["status"] == "PASS" and r["ppm_sha256"]]
    b_unique = sorted(set(b_hashes))
    c_unique = sorted(set(c_hashes))
    per_round_ppm = []
    b_by_round = {r["round"]: r for r in baseline_runs}
    c_by_round = {r["round"]: r for r in candidate_runs}
    for rnd in sorted(set(b_by_round) | set(c_by_round)):
        bh = b_by_round.get(rnd, {}).get("ppm_sha256")
        ch = c_by_round.get(rnd, {}).get("ppm_sha256")
        per_round_ppm.append({
            "round": rnd,
            "baseline_sha256": bh,
            "candidate_sha256": ch,
            "identical": bool(bh and ch and bh == ch),
        })
    identical = bool(b_hashes and c_hashes and len(b_unique) == 1 and len(c_unique) == 1
                     and b_unique[0] == c_unique[0])
    ppm_info = {
        "baseline_unique_sha256": b_unique,
        "candidate_unique_sha256": c_unique,
        "baseline_self_consistent": len(b_unique) <= 1,
        "candidate_self_consistent": len(c_unique) <= 1,
        "identical": identical,
        "all_rounds_identical": bool(per_round_ppm) and all(p["identical"] for p in per_round_ppm),
        "per_round": per_round_ppm,
        "reference_sha256": None,
        "baseline_matches_reference": None,
        "candidate_matches_reference": None,
    }
    ref_path = os.path.join(REF_DIR, f"referencia_{pdf}_p{page}.ppm")
    if os.path.isfile(ref_path):
        try:
            ref_sha = sha256_file(ref_path)
            ppm_info["reference_sha256"] = ref_sha
            ppm_info["baseline_matches_reference"] = bool(b_hashes) and all(h == ref_sha for h in b_hashes)
            ppm_info["candidate_matches_reference"] = bool(c_hashes) and all(h == ref_sha for h in c_hashes)
        except OSError:
            pass

    errors = []
    if base_summary["failed"]:
        failed = [r for r in baseline_runs if r["status"] != "PASS"]
        errors.append(f"baseline failed {len(failed)}/{len(baseline_runs)} runs: "
                      + "; ".join(sorted({r.get("error") or "unknown" for r in failed})))
    if cand_summary["failed"]:
        failed = [r for r in candidate_runs if r["status"] != "PASS"]
        errors.append(f"candidate failed {len(failed)}/{len(candidate_runs)} runs: "
                      + "; ".join(sorted({r.get("error") or "unknown" for r in failed})))
    return {
        "id": f"{pdf}:{session}:p{page}",
        "pdf": pdf,
        "session": session,
        "page": page,
        "expected_px": list(expected_px),
        "schedule": order_schedule(idx, len(baseline_runs)),
        "valid": not errors and base_summary["passed"] == len(baseline_runs)
                 and cand_summary["passed"] == len(candidate_runs),
        "errors": errors,
        "baseline": base_summary,
        "candidate": cand_summary,
        "paired": paired,
        "ppm": ppm_info,
    }


def strip_raw_runs(summary: dict) -> dict:
    return {k: v for k, v in summary.items() if k != "raw"}


def build_report(args, baseline_meta: dict, candidate_meta: dict, hardware: dict,
                 session_results: list, schedule_info: dict) -> dict:
    b_build = baseline_meta["build"]
    c_build = candidate_meta["build"]
    epoch = datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")

    def totals_for(side_key: str) -> dict:
        total = {metric: 0.0 for metric in ("open_s", "draw_s", "total_s", "real_s", "cpu_s")}
        have_all = {metric: True for metric in total}
        max_median_rss = None
        max_observed_rss = None
        for sr in session_results:
            side = sr[side_key]
            for metric in total:
                val = side["medians"].get(metric)
                if val is None:
                    have_all[metric] = False
                else:
                    total[metric] += val
            rss = side["medians"].get("peak_rss_mib")
            if rss is not None:
                max_median_rss = rss if max_median_rss is None else max(max_median_rss, rss)
            if side["max_peak_rss_mib"] is not None:
                max_observed_rss = (side["max_peak_rss_mib"] if max_observed_rss is None
                                    else max(max_observed_rss, side["max_peak_rss_mib"]))
        out = {
            "sum_median_open_s": r6(total["open_s"]) if have_all["open_s"] else None,
            "sum_median_draw_s": r6(total["draw_s"]) if have_all["draw_s"] else None,
            "sum_median_total_s": r6(total["total_s"]) if have_all["total_s"] else None,
            "sum_median_real_s": r6(total["real_s"]) if have_all["real_s"] else None,
            "sum_median_cpu_s": r6(total["cpu_s"]) if have_all["cpu_s"] else None,
            "max_session_median_peak_rss_mib": r3(max_median_rss),
            "max_observed_peak_rss_mib": r3(max_observed_rss),
        }
        return out

    b_tot = totals_for("baseline")
    c_tot = totals_for("candidate")

    aggregate_paired = {}
    for metric in METRICS:
        diffs = []
        for sr in session_results:
            if not sr["valid"]:
                continue
            bv = sr["baseline"]["medians"].get(metric)
            cv = sr["candidate"]["medians"].get(metric)
            if bv is not None and cv is not None:
                diffs.append(cv - bv)
        round_fun = r3 if metric == "peak_rss_mib" else r6
        aggregate_paired[metric] = summarize_paired(
            diffs, f"suite:{metric}", args.bootstrap_iters, args.bootstrap_seed, round_fun
        )

    valid_sessions = [sr for sr in session_results if sr["valid"]]
    total_faster = sum(
        1 for sr in valid_sessions
        if (sr["baseline"]["medians"].get("total_s") is not None
            and sr["candidate"]["medians"].get("total_s") is not None
            and sr["candidate"]["medians"]["total_s"] < sr["baseline"]["medians"]["total_s"])
    )
    real_faster = sum(
        1 for sr in valid_sessions
        if (sr["baseline"]["medians"].get("real_s") is not None
            and sr["candidate"]["medians"].get("real_s") is not None
            and sr["candidate"]["medians"]["real_s"] < sr["baseline"]["medians"]["real_s"])
    )
    identical_ids = [sr["id"] for sr in valid_sessions if sr["ppm"]["identical"]]
    different_ids = [sr["id"] for sr in valid_sessions if not sr["ppm"]["identical"]]

    def ratio(base, cand):
        if base is None or cand is None or cand <= 0:
            return None
        return round(base / cand, 4)

    speedups = {
        "sum_median_total": ratio(b_tot["sum_median_total_s"], c_tot["sum_median_total_s"]),
        "sum_median_real": ratio(b_tot["sum_median_real_s"], c_tot["sum_median_real_s"]),
        "sum_median_cpu": ratio(b_tot["sum_median_cpu_s"], c_tot["sum_median_cpu_s"]),
        "max_session_median_rss": ratio(
            b_tot["max_session_median_peak_rss_mib"], c_tot["max_session_median_peak_rss_mib"]
        ),
        "sessions_candidate_faster_total": total_faster,
        "sessions_candidate_faster_real": real_faster,
        "valid_sessions": len(valid_sessions),
    }

    all_valid = len(valid_sessions) == len(session_results) and len(session_results) > 0
    report = {
        "schema": "bestpdf.arena_compare.v1",
        "timestamp": epoch,
        "argv": sys.argv,
        "cwd": ROOT,
        "lado_px": LADO,
        "parameters": {
            "baseline": args.baseline,
            "candidate": args.candidate,
            "repeats": args.repeats,
            "timeout_s": args.timeout,
            "session_filter": args.only,
            "bootstrap_iters": args.bootstrap_iters,
            "bootstrap_seed": args.bootstrap_seed,
            "paired_uncertainty": "deterministic percentile bootstrap 95% CI of the median paired difference (candidate - baseline)",
            "order": schedule_info,
        },
        "hardware": hardware,
        "baseline": {
            "label": "baseline",
            **baseline_meta,
            "adapter": {"source": "embedded in bench/arena_compare.py",
                        "sha256": baseline_meta["build"]["adapter_source_sha256"]},
            "build": baseline_meta["build"],
        },
        "candidate": {
            "label": "candidate",
            **candidate_meta,
            "adapter": {"source": "embedded in bench/arena_compare.py",
                        "sha256": candidate_meta["build"]["adapter_source_sha256"]},
            "build": candidate_meta["build"],
        },
        "sessions": session_results,
        "totals": {
            "sessions": len(session_results),
            "valid_sessions": len(valid_sessions),
            "all_valid": all_valid,
            "baseline": b_tot,
            "candidate": c_tot,
            "paired_session_medians": aggregate_paired,
            "speedups": speedups,
            "ppm": {
                "identical_sessions": identical_ids,
                "different_sessions": different_ids,
                "identical_count": len(identical_ids),
                "total_count": len(session_results),
            },
        },
    }
    return report


def fmt_ms(sec):
    if sec is None:
        return "-"
    if abs(sec) < 0.001:
        return f"{sec * 1e6:.0f}us"
    if abs(sec) < 1.0:
        return f"{sec * 1000:.1f}ms"
    return f"{sec:.3f}s"


def print_report(report: dict):
    base = report["baseline"]
    cand = report["candidate"]
    print("\nBestPDF Arena paired comparison (kret-pdf-engine)")
    print(f"  baseline : {base['requested']} -> {base.get('resolved_commit', base.get('head_commit'))}")
    print(f"             snapshot {base['snapshot']['digest_sha256']} ({base['snapshot']['file_count']} files)")
    print(f"             lib sha256 {base['build']['library_sha256']}")
    print(f"  candidate: {cand['requested']} -> {cand.get('resolved_commit', cand.get('head_commit'))}")
    print(f"             snapshot {cand['snapshot']['digest_sha256']} ({cand['snapshot']['file_count']} files)")
    print(f"             lib sha256 {cand['build']['library_sha256']}")
    hw = report["hardware"]
    print(f"  hardware : {hw['cpu_model']} | {hw['logical_cpus']} logical CPUs | "
          f"{hw['memory_total_mib']} MiB RAM | kernel {hw['kernel_release']}")
    p = report["parameters"]
    print(f"  settings : lado={report['lado_px']}px | repeats={p['repeats']} | timeout={p['timeout_s']}s | "
          f"order=balanced-alternating | bootstrap={p['bootstrap_iters']}")
    print("=" * 132)
    header = (
        f"{'Session':<28} {'Base tot':>9} {'Cand tot':>9} {'Speedup':>8} | "
        f"{'Paired dReal':>18} {'CPU b/c':>15} {'RSS b/c MiB':>15} {'PPM':>6} {'OK'}"
    )
    print(header)
    print("-" * 132)
    for sr in report["sessions"]:
        bm = sr["baseline"]["medians"]
        cm = sr["candidate"]["medians"]
        paired_real = sr["paired"]["metrics"]["real_s"]
        ci = "-"
        if paired_real["median_diff"] is not None:
            ci = f"{paired_real['median_diff'] * 1000:+.1f}ms [{paired_real['ci95_low'] * 1000:+.1f},{paired_real['ci95_high'] * 1000:+.1f}]"
        speed = sr["paired"].get("speedup_total_s")
        speed_s = f"{speed:.3f}x" if speed is not None else "-"
        cpu_s = (f"{fmt_ms(bm.get('cpu_s'))}/{fmt_ms(cm.get('cpu_s'))}")
        rss_s = (f"{bm.get('peak_rss_mib', 0):.1f}/{cm.get('peak_rss_mib', 0):.1f}"
                 if bm.get("peak_rss_mib") is not None and cm.get("peak_rss_mib") is not None else "-")
        ppm_s = "same" if sr["ppm"]["identical"] else "DIFF"
        ok_s = "OK" if sr["valid"] else "FAIL"
        print(
            f"{sr['id']:<28} {fmt_ms(bm.get('total_s')):>9} {fmt_ms(cm.get('total_s')):>9} "
            f"{speed_s:>8} | {ci:>18} {cpu_s:>15} {rss_s:>15} {ppm_s:>6} {ok_s}"
        )
        if not sr["valid"]:
            for err in sr["errors"]:
                print(f"    ERROR: {err}")
    print("=" * 132)
    tot = report["totals"]
    bt, ct, sp = tot["baseline"], tot["candidate"], tot["speedups"]
    print(f"TOTAL sessions valid: {tot['valid_sessions']}/{tot['sessions']}")
    print(f"  sum median open  : base {fmt_ms(bt['sum_median_open_s'])}  cand {fmt_ms(ct['sum_median_open_s'])}")
    print(f"  sum median draw  : base {fmt_ms(bt['sum_median_draw_s'])}  cand {fmt_ms(ct['sum_median_draw_s'])}")
    print(f"  sum median total : base {fmt_ms(bt['sum_median_total_s'])}  cand {fmt_ms(ct['sum_median_total_s'])}  speedup {sp['sum_median_total']}x")
    print(f"  sum median real  : base {fmt_ms(bt['sum_median_real_s'])}  cand {fmt_ms(ct['sum_median_real_s'])}  speedup {sp['sum_median_real']}x")
    print(f"  sum median cpu   : base {fmt_ms(bt['sum_median_cpu_s'])}  cand {fmt_ms(ct['sum_median_cpu_s'])}  speedup {sp['sum_median_cpu']}x")
    print(f"  max session RSS  : base {bt['max_session_median_peak_rss_mib']} MiB  cand {ct['max_session_median_peak_rss_mib']} MiB")
    print(f"  max observed RSS : base {bt['max_observed_peak_rss_mib']} MiB  cand {ct['max_observed_peak_rss_mib']} MiB")
    for metric in ("real_s", "total_s", "cpu_s", "peak_rss_mib"):
        agg = tot["paired_session_medians"][metric]
        if agg["median_diff"] is not None:
            unit = "MiB" if metric == "peak_rss_mib" else "s"
            scale = 1.0 if metric == "peak_rss_mib" else 1000.0
            unit_lbl = unit if metric == "peak_rss_mib" else "ms"
            print(
                f"  paired session-median diff {metric:<12}: "
                f"{agg['median_diff'] * scale:+.3f} {unit_lbl} "
                f"[CI95 {agg['ci95_low'] * scale:+.3f}, {agg['ci95_high'] * scale:+.3f}] "
                f"(cand faster/lower: {agg['negative']}/{agg['n_pairs']})"
            )
    print(f"  PPM SHA-256 identical: {tot['ppm']['identical_count']}/{tot['ppm']['total_count']} sessions")
    if tot["ppm"]["different_sessions"]:
        print("    differing sessions: " + ", ".join(tot["ppm"]["different_sessions"]))
    print()


def atomic_write_json(path: str, payload: dict):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(payload, f, indent=2)
        f.write("\n")
    os.replace(tmp, path)


def prepare_variant(label: str, spec: str, work_dir: str):
    snap_root = os.path.join(work_dir, label)
    snapshot_dir = os.path.join(snap_root, "srcsnapshot")
    if spec == "worktree":
        snap_info = export_worktree_snapshot(snapshot_dir)
        snapshot_meta = {
            "kind": "worktree",
            "requested": spec,
            "head_commit": snap_info["head_commit"],
            "head_subject": snap_info["head_subject"],
            "dirty": snap_info["dirty"],
            "git_status_porcelain": snap_info["git_status_porcelain"],
            "tracked_files_copied": snap_info["tracked_files_copied"],
            "tracked_files_absent_in_worktree": snap_info["tracked_files_absent_in_worktree"],
            "untracked_engine_sources_included": snap_info["untracked_engine_sources_included"],
        }
    else:
        info = commit_info(spec)
        export_git_snapshot(info["resolved_commit"], snapshot_dir)
        snapshot_meta = {
            "kind": "git-archive",
            **info,
        }
    manifest = snapshot_manifest(snapshot_dir)
    snapshot_meta["snapshot"] = manifest
    return snapshot_dir, snapshot_meta


def print_build_info(label: str, meta: dict):
    build = meta["build"]
    print(f"Built {label}: {meta['requested']} -> {meta.get('resolved_commit', meta.get('head_commit'))} "
          f"| snapshot {meta['snapshot']['digest_sha256'][:16]} "
          f"| lib {build['library_sha256'][:16]} | adapter {build['adapter_binary_sha256'][:16]}")


def main():
    validate_session_table()
    ap = argparse.ArgumentParser(
        description="Paired A/B benchmark for the 12 BestPDF PDF Arena sessions (kret-pdf-engine)."
    )
    ap.add_argument(
        "candidate_pos", nargs="?", default=None,
        help="Candidate git revision, or 'worktree' (default if neither positional nor --candidate given)",
    )
    ap.add_argument("--baseline", default="main", help="Baseline git revision (default: main)")
    ap.add_argument("--candidate", default=None, help="Candidate git revision or 'worktree'")
    ap.add_argument("--repeats", type=int, default=DEFAULT_REPEATS,
                    help=f"Paired rounds per session (default: {DEFAULT_REPEATS})")
    ap.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT,
                    help=f"Per-process timeout in seconds (default: {DEFAULT_TIMEOUT:g})")
    ap.add_argument("--only", default=None,
                    help="Comma-separated filter of pdfs/sessions (e.g. fractal,babel:zoom)")
    ap.add_argument("--json", dest="json_path", default=DEFAULT_JSON,
                    help="Output JSON path (default: bench/arena_compare.json)")
    ap.add_argument("--keep-work", action="store_true",
                    help="Keep snapshot/build/run scratch directory instead of deleting it")
    ap.add_argument("--work-dir", default=None,
                    help="Explicit scratch working directory (must be new/empty); implies keeping it")
    ap.add_argument("--bootstrap-iters", type=int, default=DEFAULT_BOOTSTRAP_ITERS,
                    help=f"Bootstrap resamples for paired median CI (default: {DEFAULT_BOOTSTRAP_ITERS})")
    ap.add_argument("--bootstrap-seed", type=int, default=DEFAULT_BOOTSTRAP_SEED,
                    help=f"Bootstrap RNG seed (default: {DEFAULT_BOOTSTRAP_SEED})")
    args = ap.parse_args()

    if args.candidate and args.candidate_pos:
        ap.error("Specify candidate either positionally or with --candidate, not both")
    args.candidate = args.candidate or args.candidate_pos or "worktree"
    if args.repeats < 1:
        ap.error("--repeats must be >= 1")
    if args.timeout <= 0:
        ap.error("--timeout must be > 0")
    if args.bootstrap_iters < 1:
        ap.error("--bootstrap-iters must be >= 1")
    if args.baseline == "worktree" or args.candidate == "worktree":
        if args.baseline == "worktree" and args.candidate == "worktree":
            ap.error("Baseline and candidate cannot both be 'worktree'")

    sessions = filter_sessions(args.only)
    missing_pdfs = []
    for pdf, _session, _page, _px in sessions:
        pdf_path = os.path.join(PDFS_DIR, f"singularidad_{pdf}.pdf")
        if not os.path.isfile(pdf_path):
            missing_pdfs.append(pdf_path)
    if missing_pdfs:
        raise SystemExit("Missing Arena PDFs:\n  " + "\n  ".join(missing_pdfs))

    # Resolve both specs before doing any expensive work.
    if args.candidate != "worktree":
        resolve_commit(args.candidate)
    if args.baseline != "worktree":
        resolve_commit(args.baseline)

    own_work_dir = args.work_dir is None
    if own_work_dir:
        os.makedirs(SCRATCH_BASE, exist_ok=True)
        work_dir = tempfile.mkdtemp(prefix="arena_compare_", dir=SCRATCH_BASE)
    else:
        work_dir = os.path.abspath(args.work_dir)
        os.makedirs(work_dir, exist_ok=True)
        if os.listdir(work_dir):
            raise SystemExit(f"--work-dir must be empty: {work_dir}")
        args.keep_work = True
    work_dir = os.path.abspath(work_dir)

    env_build = clean_build_env()
    run_env = clean_build_env()
    run_env.update({k: v for k, v in os.environ.items()
                    if k in ("TMPDIR", "TMP", "TEMP", "XDG_CACHE_HOME")})

    report = None
    exit_code = 0
    try:
        print(f"Scratch dir: {work_dir}")
        b_snapshot_dir, b_meta = prepare_variant("baseline", args.baseline, work_dir)
        b_meta["build"] = build_variant("baseline", b_snapshot_dir, work_dir, env_build)
        print_build_info("baseline", b_meta)

        c_snapshot_dir, c_meta = prepare_variant("candidate", args.candidate, work_dir)
        c_meta["build"] = build_variant("candidate", c_snapshot_dir, work_dir, env_build)
        print_build_info("candidate", c_meta)

        hardware = hardware_metadata()
        b_bin = b_meta["build"]["adapter_bin"]
        c_bin = c_meta["build"]["adapter_bin"]
        runs_by_session = {}
        run_counter = 0

        for idx, (pdf, session, page, expected_px) in enumerate(sessions):
            sid = f"{pdf}:{session}:p{page}"
            pdf_path = os.path.join(PDFS_DIR, f"singularidad_{pdf}.pdf")
            schedule = order_schedule(idx, args.repeats)
            print(f"[{idx + 1:>2}/{len(sessions)}] {sid} (page {page}, expected {expected_px[0]}x{expected_px[1]}) "
                  f"order {'|'.join(''.join('B' if v == 'baseline' else 'C' for v in pair) for pair in schedule)}")
            baseline_runs = []
            candidate_runs = []
            for rnd, order in enumerate(schedule):
                for pos, variant in enumerate(order):
                    run_counter += 1
                    bin_path = b_bin if variant == "baseline" else c_bin
                    run_dir = os.path.join(work_dir, "ppm_runs", f"{run_counter:04d}_{variant}")
                    started = time.perf_counter()
                    res = run_measurement(
                        bin_path, pdf_path, page, expected_px, run_dir, args.timeout, run_env
                    )
                    res.update({
                        "round": rnd,
                        "variant": variant,
                        "position": pos,
                        "order": list(order),
                        "pdf": pdf,
                        "session": session,
                        "page": page,
                        "status_checked_s": round(time.perf_counter() - started - (res.get("real_s") or 0.0), 6),
                    })
                    if not args.keep_work:
                        shutil.rmtree(run_dir, ignore_errors=True)
                    (baseline_runs if variant == "baseline" else candidate_runs).append(res)
                    if res["status"] != "PASS":
                        print(f"    FAIL {variant} round {rnd}: {res['error']}")
            runs_by_session[sid] = (baseline_runs, candidate_runs)

        session_results = []
        for idx, spec in enumerate(sessions):
            pdf, session, page, _px = spec
            sid = f"{pdf}:{session}:p{page}"
            baseline_runs, candidate_runs = runs_by_session[sid]
            sr = analyze_session(
                idx, spec, baseline_runs, candidate_runs,
                b_meta["build"], c_meta["build"],
                args.bootstrap_iters, args.bootstrap_seed,
            )
            session_results.append(sr)

        schedule_info = {
            "policy": "For each session, pairs alternate AB / BA each round; starting variant also alternates by session index.",
            "per_session_rounds": {
                f"{pdf}:{session}:p{page}": order_schedule(i, args.repeats)
                for i, (pdf, session, page, _px) in enumerate(sessions)
            },
            "fresh_subprocess_per_measurement": True,
        }
        report = build_report(args, b_meta, c_meta, hardware, session_results, schedule_info)

        # Raw runs can be large; keep them only for the JSON output.
        json_report = json.loads(json.dumps(report))
        for sr in json_report["sessions"]:
            for side in ("baseline", "candidate"):
                raw = sr[side].get("raw", [])
                for r in raw:
                    for key in ("open_s", "draw_s", "total_s", "real_s", "cpu_s", "peak_rss_mib"):
                        if r.get(key) is not None:
                            r[key] = r6(r[key])
            # paired per-round values are already rounded
        print_report(report)
        json_path = os.path.abspath(args.json_path)
        atomic_write_json(json_path, json_report)
        print(f"Saved JSON results: {json_path}")
        if not report["totals"]["all_valid"]:
            exit_code = 1
            print("ERROR: one or more session measurements failed validation", file=sys.stderr)
    except RuntimeError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        exit_code = 1
    finally:
        if args.keep_work:
            print(f"Kept scratch dir: {work_dir}")
        else:
            shutil.rmtree(work_dir, ignore_errors=True)
    sys.exit(exit_code)


if __name__ == "__main__":
    main()
