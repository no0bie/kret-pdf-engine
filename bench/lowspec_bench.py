#!/usr/bin/env python3
"""
BestPDF Low-Spec Container Benchmark & Profiler.

Runs each PDF Arena session inside its own strictly cgroup-v2 constrained Docker
container (no Python/numpy overhead inside the cgroup!), capturing:
  - Wall open/draw/total/real time
  - Kernel cgroup memory.peak & process VmHWM / MaxRSS
  - OOM-kill detection (exit code 137 / memory.events oom_kill)
  - CPU throttling stats (cpu.stat throttled_usec / nr_throttled)
  - Visual correctness (uniformity + MAE vs arena/out/medidas/referencia_*.ppm)
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
PDFS_DIR = ROOT / "arena" / "out"
REF_DIR = ROOT / "arena" / "out" / "medidas"

SESSIONS = [
    ("fractal",   "portada",   1),
    ("gigapixel", "portada",   1),
    ("abismo",    "portada",   1),
    ("malla",     "portada",   1),
    ("infinito",  "portada",   1),
    ("babel",     "portada",   1),
    ("oraculo",   "portada",   1),
    ("guiones",   "portada",   1),
    ("ovillo",    "portada",   1),
    ("infinito",  "aleatoria", 982335),
    ("infinito",  "honda",     999999),
    ("babel",     "zoom",      2),
]

REF_SESSIONS = {
    ("babel", 1),
    ("babel", 2),
    ("oraculo", 1),
    ("guiones", 1),
    ("ovillo", 1),
}

PROFILES = {
    "micro16": {
        "desc": "0.25 CPU (1 core), 16 MiB RAM (0 swap), 24 pids - worst-Android 512MB Go native heap",
        "cpus": "0.25",
        "cpuset": "0",
        "memory": "16m",
        "pids": "24",
    },
    "android24": {
        "desc": "0.25 CPU (1 core), 24 MiB RAM (0 swap), 24 pids - $30 budget Android Go phone",
        "cpus": "0.25",
        "cpuset": "0",
        "memory": "24m",
        "pids": "24",
    },
    "extreme32": {
        "desc": "0.5 CPU (1 core), 32 MiB RAM (0 swap), 24 pids — extreme OOM torture test",
        "cpus": "0.5",
        "cpuset": "0",
        "memory": "32m",
        "pids": "24",
    },
    "potato": {
        "desc": "0.5 CPU (1 core), 48 MiB RAM (0 swap), 32 pids — ultra-low-end $50 device",
        "cpus": "0.5",
        "cpuset": "0",
        "memory": "48m",
        "pids": "32",
    },
    "tight": {
        "desc": "1.0 CPU (1 core), 64 MiB RAM (0 swap), 32 pids — low-end phone / e-reader",
        "cpus": "1.0",
        "cpuset": "0",
        "memory": "64m",
        "pids": "32",
    },
    "budget": {
        "desc": "1.0 CPU (unpinned cgroup quota, host shows 32 vCPUs!), 96 MiB RAM (0 swap), 48 pids",
        "cpus": "1.0",
        "cpuset": "",
        "memory": "96m",
        "pids": "48",
    },
    "lowend2c": {
        "desc": "2.0 CPU (2 cores), 128 MiB RAM (0 swap), 64 pids — budget 2-core tablet",
        "cpus": "2.0",
        "cpuset": "0-1",
        "memory": "128m",
        "pids": "64",
    },
}


def read_ppm(path: Path) -> np.ndarray:
    data = path.read_bytes()
    fields = []
    pos = 0
    token_re = re.compile(rb"\s*(?:#[^\n]*\n\s*)*(\S+)")
    while len(fields) < 4:
        m = token_re.match(data, pos)
        if not m:
            raise ValueError(f"Invalid PPM header in {path}")
        fields.append(m.group(1))
        pos = m.end()
    magic, w_b, h_b, maxval_b = fields
    w, h, maxval = int(w_b), int(h_b), int(maxval_b)
    if magic != b"P6" or maxval > 255 or w <= 0 or h <= 0:
        raise ValueError(f"Bad PPM {path}")
    pixel_offset = pos + 1
    expected = w * h * 3
    return np.frombuffer(data, np.uint8, expected, pixel_offset).reshape(h, w, 3).copy()


def run_one(profile_name: str, prof: dict, pdf: str, session: str, page: int,
            bin_rel: str, out_dir: Path, image: str, timeout_s: int,
            drop_cache_note: bool = False) -> dict:
    pdf_path = PDFS_DIR / f"singularidad_{pdf}.pdf"
    if not pdf_path.exists():
        return {
            "pdf": pdf, "session": session, "page": page,
            "status": "SKIP", "error": f"Missing {pdf_path.name}",
        }

    prefix_rel = f"bench/{out_dir.name}/bestpdf_{pdf}"
    ppm_path = out_dir / f"bestpdf_{pdf}_p{page}.ppm"
    if ppm_path.exists():
        ppm_path.unlink()

    inner_cmd = (
        f"/usr/bin/time -f 'TIME_MAXRSS_KB=%M TIME_USER=%U TIME_SYS=%S TIME_MAJFLT=%F TIME_MINFLT=%R' "
        f"/workspace/{bin_rel} /workspace/arena/out/singularidad_{pdf}.pdf 1000 /workspace/{prefix_rel} {page}; "
        f"RC=$?; "
        f"echo \"CGROUP_MEM_PEAK=$(cat /sys/fs/cgroup/memory.peak 2>/dev/null || echo 0)\"; "
        f"echo \"CGROUP_CPU_STAT=$(tr '\\n' ' ' < /sys/fs/cgroup/cpu.stat 2>/dev/null || echo '')\"; "
        f"echo \"CGROUP_MEM_EVENTS=$(tr '\\n' ' ' < /sys/fs/cgroup/memory.events 2>/dev/null || echo '')\"; "
        f"exit $RC"
    )

    docker_cmd = [
        "docker", "run", "--rm",
        f"--cpus={prof['cpus']}",
        f"--memory={prof['memory']}",
        f"--memory-swap={prof['memory']}",
        f"--pids-limit={prof['pids']}",
        "-v", f"{ROOT}:/workspace",
        "-w", "/workspace",
        image,
        "sh", "-c", inner_cmd,
    ]
    if prof["cpuset"]:
        docker_cmd.insert(3, f"--cpuset-cpus={prof['cpuset']}")

    t0 = time.monotonic()
    timed_out = False
    try:
        proc = subprocess.run(
            docker_cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout_s,
        )
        rc = proc.returncode
        stdout, stderr = proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as exc:
        timed_out = True
        rc = -1
        stdout = (exc.stdout or b"").decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        stderr = (exc.stderr or b"").decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
    wall_s = time.monotonic() - t0

    open_s = None
    draw_s = None
    cg_mem_peak_mib = None
    throttled_ms = None
    oom_kills = 0
    errors = []

    for line in stdout.splitlines():
        line_s = line.strip()
        if line_s.startswith("{"):
            try:
                ev = json.loads(line_s)
                if ev.get("paso") == "abrir" and "s" in ev:
                    open_s = float(ev["s"])
                elif ev.get("paso") == "pagina" and ev.get("n") == page and "s" in ev:
                    draw_s = float(ev["s"])
                if "error" in ev:
                    errors.append(str(ev["error"]))
            except json.JSONDecodeError:
                pass
        elif line_s.startswith("CGROUP_MEM_PEAK="):
            try:
                cg_mem_peak_mib = round(int(line_s.split("=", 1)[1]) / (1024 * 1024), 2)
            except ValueError:
                pass
        elif line_s.startswith("CGROUP_CPU_STAT="):
            m = re.search(r"throttled_usec\s+(\d+)", line_s)
            if m:
                throttled_ms = round(int(m.group(1)) / 1000.0, 1)
        elif line_s.startswith("CGROUP_MEM_EVENTS="):
            m = re.search(r"oom_kill\s+(\d+)", line_s)
            if m:
                oom_kills = int(m.group(1))

    maxrss_mib = None
    cpu_s = None
    majflt = None
    for line in stderr.splitlines():
        m = re.search(r"TIME_MAXRSS_KB=(\d+)\s+TIME_USER=([\d.]+)\s+TIME_SYS=([\d.]+)\s+TIME_MAJFLT=(\d+)", line)
        if m:
            maxrss_mib = round(int(m.group(1)) / 1024.0, 2)
            cpu_s = round(float(m.group(2)) + float(m.group(3)), 4)
            majflt = int(m.group(4))

    mae = None
    uniform = None
    ppm_err = None
    if ppm_path.exists():
        try:
            img = read_ppm(ppm_path)
            uniform = bool((img == img[0, 0]).all())
            if (pdf, page) in REF_SESSIONS:
                ref_path = REF_DIR / f"referencia_{pdf}_p{page}.ppm"
                if ref_path.exists():
                    ref = read_ppm(ref_path)
                    if ref.shape == img.shape:
                        mae = round(float(np.mean(np.abs(img.astype(np.int16) - ref.astype(np.int16)))), 4)
        except Exception as exc:
            ppm_err = str(exc)
    else:
        ppm_err = "missing PPM"

    total_s = round(open_s + draw_s, 6) if (open_s is not None and draw_s is not None) else None

    if timed_out:
        status = "TIMEOUT"
        err = f"timeout>{timeout_s}s"
    elif rc == 137 or oom_kills > 0:
        status = "OOM"
        err = f"OOM killed (rc={rc}, oom_kill={oom_kills})"
    elif rc != 0:
        status = "FAIL"
        err = f"rc={rc}" + (f" ({'; '.join(errors)})" if errors else "")
    elif errors:
        status = "FAIL"
        err = "; ".join(errors)
    elif ppm_err:
        status = "FAIL"
        err = ppm_err
    elif uniform:
        status = "FAIL"
        err = "uniform image"
    else:
        status = "PASS"
        err = None

    return {
        "pdf": pdf,
        "session": session,
        "page": page,
        "status": status,
        "rc": rc,
        "open_s": open_s,
        "draw_s": draw_s,
        "total_s": total_s,
        "wall_docker_s": round(wall_s, 3),
        "cpu_s": cpu_s,
        "maxrss_mib": maxrss_mib,
        "cg_peak_mib": cg_mem_peak_mib,
        "majflt": majflt,
        "throttled_ms": throttled_ms,
        "mae": mae,
        "error": err,
    }


def fmt_s(v):
    if v is None:
        return "—"
    if v < 0.001:
        return f"{v*1e6:5.0f}us"
    if v < 1.0:
        return f"{v*1000:5.1f}ms"
    return f"{v:6.3f}s"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--profile", default="tight", choices=list(PROFILES.keys()))
    ap.add_argument("--bin", default="engine/build_lowspec/bestpdf_arena")
    ap.add_argument("--image", default="bestpdf-lowspec:latest")
    ap.add_argument("--only", default="", help="Comma-separated pdf names to run")
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--json", default="")
    args = ap.parse_args()

    prof = PROFILES[args.profile]
    out_dir = ROOT / "bench" / f"out_lowspec_{args.profile}"
    out_dir.mkdir(parents=True, exist_ok=True)
    only_set = {x.strip() for x in args.only.split(",") if x.strip()} if args.only else None

    print(f"\n=== BestPDF Low-Spec Container Benchmark [{args.profile}] ===")
    print(f"Container specs: {prof['desc']}")
    print(f"Binary: {args.bin}")
    print("=" * 114)
    print(f"{'PDF':<10} {'Session':<9} {'Page':>7} | {'Open':>7} {'Draw':>7} {'Total':>7} {'CPU':>7} | {'MaxRSS':>7} {'CgPeak':>7} {'Throt':>7} {'MAE':>6} | Status")
    print("-" * 114)

    results = []
    for pdf, sess, page in SESSIONS:
        if only_set and pdf not in only_set:
            continue
        r = run_one(args.profile, prof, pdf, sess, page, args.bin, out_dir, args.image, args.timeout)
        results.append(r)
        rss_s = f"{r['maxrss_mib']:5.1f}M" if r.get("maxrss_mib") is not None else "    —"
        cg_s = f"{r['cg_peak_mib']:5.1f}M" if r.get("cg_peak_mib") is not None else "    —"
        thr_s = f"{r['throttled_ms']:5.0f}ms" if r.get("throttled_ms") is not None else "     —"
        mae_s = f"{r['mae']:.2f}" if r.get("mae") is not None else "   —"
        st = r["status"] + (f" ({r['error']})" if r.get("error") else "")
        print(
            f"{pdf:<10} {sess:<9} {page:>7} | "
            f"{fmt_s(r.get('open_s')):>7} {fmt_s(r.get('draw_s')):>7} {fmt_s(r.get('total_s')):>7} {fmt_s(r.get('cpu_s')):>7} | "
            f"{rss_s:>7} {cg_s:>7} {thr_s:>7} {mae_s:>6} | {st}",
            flush=True,
        )

    passed = sum(1 for r in results if r["status"] == "PASS")
    ran = sum(1 for r in results if r["status"] != "SKIP")
    tot_s = sum(r["total_s"] for r in results if r.get("total_s") is not None)
    peak_rss = max((r["maxrss_mib"] for r in results if r.get("maxrss_mib") is not None), default=0.0)
    print("-" * 114)
    print(f"Summary [{args.profile}]: {passed}/{ran} PASS | Sum(open+draw)={tot_s:.3f}s | Peak MaxRSS={peak_rss:.1f} MiB\n")

    out_json = Path(args.json) if args.json else (ROOT / "bench" / f"lowspec_{args.profile}.json")
    out_json.write_text(json.dumps({"profile": args.profile, "specs": prof, "results": results}, indent=2))


if __name__ == "__main__":
    main()
