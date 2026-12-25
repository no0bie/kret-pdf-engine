#!/usr/bin/env python3
"""BestPDF Linux benchmark & visual verification runner for the 12 PDF Arena sessions.

Invokes `engine/build/bestpdf_arena` via the `comun.h` CLI protocol:
    ADAPTADOR FICHERO.pdf LADO_PX PREFIJO PAGINA

Measures per-session open/draw/total/real/cpu timings, Linux-accurate Peak RSS (MiB),
uniformity (blank/single-color detection), and pixel MAE against
`arena/out/medidas/referencia_*.ppm`. Generates a 3x4 contact sheet PNG and JSON report.
"""
import argparse
import datetime
import json
import os
import platform
import re
import signal
import subprocess
import sys
import threading
import time

import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_BIN = os.path.join(ROOT, "engine", "build", "bestpdf_arena.exe" if sys.platform == "win32" else "bestpdf_arena")
PDFS_DIR = os.path.join(ROOT, "arena", "out")
REF_DIR = os.path.join(ROOT, "arena", "out", "medidas")
DEFAULT_OUT_DIR = os.path.join(ROOT, "bench", "out")
DEFAULT_SHEET = os.path.join(ROOT, "bench", "sheet.png")
DEFAULT_JSON = os.path.join(ROOT, "bench", "latest.json")

LADO = 1000

# All 12 PDF Arena sessions: (pdf, session_name, page_number)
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

BASELINES = [
    ("LaminaPDF (M1 Pro)", 25.60, 2758.0, "12/12 (real)"),
    ("LaminaPDF (M5)",     14.79, 2758.0, "12/12 (total)"),
    ("Quijote (M5)",        5.99,  172.0, "12/12 (total)"),
]


def read_ppm(path: str) -> np.ndarray:
    """Parse a binary P6 PPM file into a (H, W, 3) uint8 numpy array."""
    with open(path, "rb") as f:
        data = f.read()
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
    if magic != b"P6":
        raise ValueError(f"Unsupported PPM magic {magic!r} in {path} (expected P6)")
    w, h, maxval = int(w_b), int(h_b), int(maxval_b)
    if maxval > 255 or w <= 0 or h <= 0:
        raise ValueError(f"Unsupported PPM geometry {w}x{h} maxval={maxval} in {path}")
    pixel_offset = pos + 1
    expected = w * h * 3
    if len(data) < pixel_offset + expected:
        raise ValueError(
            f"Truncated PPM data in {path}: got {len(data) - pixel_offset} bytes, expected {expected}"
        )
    return np.frombuffer(data, np.uint8, expected, pixel_offset).reshape(h, w, 3).copy()


def read_seed(pdf_path: str):
    """Extract `%semilla <N>` from the PDF header if present."""
    if not os.path.exists(pdf_path):
        return None
    with open(pdf_path, "rb") as f:
        head = f.read(256)
    m = re.search(rb"^%semilla\s+(\d+)\s*$", head, re.M)
    return int(m.group(1)) if m else None


def get_machine_info() -> str:
    cpu = platform.processor() or platform.machine()
    try:
        if sys.platform.startswith("linux") and os.path.exists("/proc/cpuinfo"):
            with open("/proc/cpuinfo", "r", encoding="utf-8", errors="replace") as f:
                for line in f:
                    if line.lower().startswith("model name"):
                        cpu = line.split(":", 1)[1].strip()
                        break
    except OSError:
        pass
    mem_gb = None
    try:
        if sys.platform.startswith("linux") and os.path.exists("/proc/meminfo"):
            with open("/proc/meminfo", "r", encoding="utf-8", errors="replace") as f:
                for line in f:
                    if line.startswith("MemTotal:"):
                        kb = int(line.split()[1])
                        mem_gb = kb / (1024.0 * 1024.0)
                        break
    except (OSError, ValueError):
        pass
    cores = os.cpu_count()
    parts = [cpu]
    if cores:
        parts.append(f"{cores} cores")
    if mem_gb is not None:
        parts.append(f"{mem_gb:.0f} GB RAM")
    return ", ".join(parts)


def rusage_maxrss_mib(ru_maxrss: int) -> float:
    """Convert rusage.ru_maxrss to MiB accurately on Linux (KiB) and macOS (bytes)."""
    if sys.platform == "darwin":
        return ru_maxrss / 1048576.0
    return ru_maxrss / 1024.0


def filter_sessions(only_arg: str):
    if not only_arg:
        return list(SESSIONS)
    tokens = [t.strip() for t in only_arg.split(",") if t.strip()]
    selected = []
    for pdf, session, page in SESSIONS:
        keys = {
            pdf,
            session,
            f"{pdf}:{session}",
            f"{pdf}_{session}",
            f"{pdf}_p{page}",
            f"{pdf}:{page}",
        }
        if any(tok in keys for tok in tokens):
            selected.append((pdf, session, page))
    if not selected:
        raise SystemExit(f"No sessions matched --only={only_arg!r}")
    return selected


def run_session(bin_path: str, pdf: str, session: str, page: int, out_dir: str, timeout: float) -> dict:
    pdf_path = os.path.join(PDFS_DIR, f"singularidad_{pdf}.pdf")
    prefix = os.path.join(out_dir, f"bestpdf_{pdf}")
    ppm_path = f"{prefix}_p{page}.ppm"
    log_path = f"{prefix}_{session}.log"

    if os.path.exists(ppm_path):
        os.remove(ppm_path)

    result = {
        "pdf": pdf,
        "session": session,
        "page": page,
        "status": "FAIL",
        "returncode": None,
        "signal": None,
        "open_s": None,
        "draw_s": None,
        "total_s": None,
        "real_s": None,
        "cpu_s": None,
        "peak_rss_mib": None,
        "doc_pages": None,
        "pt": None,
        "px": None,
        "uniform": False,
        "mae": None,
        "mae_note": None,
        "ppm_path": ppm_path,
        "log_path": log_path,
        "motor": {},
        "error": None,
        "stderr": [],
    }

    if not os.path.exists(pdf_path):
        result["error"] = f"Missing PDF: {pdf_path}"
        return result

    cmd = [bin_path, pdf_path, str(LADO), prefix, str(page)]
    events = []

    done_lock = threading.Lock()
    finished = False
    timed_out = False

    with open(log_path, "w", encoding="utf-8", errors="replace") as ferr:
        popen_kw = {"stdout": subprocess.PIPE, "stderr": ferr}
        if sys.platform != "win32":
            popen_kw["start_new_session"] = True
        proc = subprocess.Popen(cmd, **popen_kw)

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
            nonlocal timed_out
            with done_lock:
                if finished:
                    return
                timed_out = True
            try:
                if sys.platform == "win32":
                    proc.kill()
                else:
                    os.kill(proc.pid, signal.SIGTERM)
                    for _ in range(25):
                        time.sleep(0.1)
                        with done_lock:
                            if finished:
                                return
                    os.killpg(proc.pid, signal.SIGKILL)
            except (ProcessLookupError, OSError):
                pass

        timer = threading.Timer(timeout, kill_proc)
        t0 = time.perf_counter()
        timer.start()
        if sys.platform == "win32":
            returncode = proc.wait()
            real_s = time.perf_counter() - t0
            cpu_s = 0.0
            peak_rss_mib = 0.0
            try:
                import ctypes
                class FILETIME(ctypes.Structure):
                    _fields_ = [("dwLowDateTime", ctypes.c_uint32), ("dwHighDateTime", ctypes.c_uint32)]
                class PMC(ctypes.Structure):
                    _fields_ = [
                        ("cb", ctypes.c_uint32), ("PageFaultCount", ctypes.c_uint32),
                        ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
                        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t), ("QuotaPagedPoolUsage", ctypes.c_size_t),
                        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t), ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                        ("PagefileUsage", ctypes.c_size_t), ("PeakPagefileUsage", ctypes.c_size_t),
                    ]
                h = int(proc._handle)
                ct, et, kt, ut = FILETIME(), FILETIME(), FILETIME(), FILETIME()
                if ctypes.windll.kernel32.GetProcessTimes(h, ctypes.byref(ct), ctypes.byref(et), ctypes.byref(kt), ctypes.byref(ut)):
                    k100 = (kt.dwHighDateTime << 32) | kt.dwLowDateTime
                    u100 = (ut.dwHighDateTime << 32) | ut.dwLowDateTime
                    cpu_s = (k100 + u100) * 1e-7
                pmc = PMC()
                pmc.cb = ctypes.sizeof(PMC)
                if ctypes.windll.psapi.GetProcessMemoryInfo(h, ctypes.byref(pmc), pmc.cb):
                    peak_rss_mib = pmc.PeakWorkingSetSize / (1024.0 * 1024.0)
            except Exception:
                pass
        else:
            _, status, usage = os.wait4(proc.pid, 0)
            real_s = time.perf_counter() - t0
            returncode = os.waitstatus_to_exitcode(status)
            cpu_s = usage.ru_utime + usage.ru_stime
            peak_rss_mib = rusage_maxrss_mib(usage.ru_maxrss)

        with done_lock:
            finished = True
        timer.cancel()
        reader.join(timeout=5.0)

    result["returncode"] = returncode
    if returncode < 0 and not timed_out:
        try:
            result["signal"] = signal.Signals(-returncode).name
        except ValueError:
            result["signal"] = f"SIG{-returncode}"
    result["real_s"] = round(real_s, 6)
    result["cpu_s"] = round(cpu_s, 6)
    result["peak_rss_mib"] = round(peak_rss_mib, 3)

    if os.path.exists(log_path):
        with open(log_path, "r", encoding="utf-8", errors="replace") as f:
            result["stderr"] = [ln.rstrip() for ln in f if ln.strip()][-5:]

    errors = []
    for ev in events:
        paso = ev.get("paso")
        if paso == "motor":
            result["motor"] = {
                "nombre": ev.get("nombre", ""),
                "version": ev.get("version", ""),
            }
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

    if result["open_s"] is not None and result["draw_s"] is not None:
        result["total_s"] = round(result["open_s"] + result["draw_s"], 6)

    # Verify rendered PPM, uniformity, and MAE vs reference PPM
    img = None
    ppm_err = None
    if os.path.exists(ppm_path):
        try:
            img = read_ppm(ppm_path)
            result["uniform"] = bool((img == img[0, 0]).all())
        except Exception as exc:
            ppm_err = f"Invalid PPM: {exc}"
    else:
        ppm_err = "Missing output PPM"

    if img is not None and (pdf, page) in REF_SESSIONS:
        ref_path = os.path.join(REF_DIR, f"referencia_{pdf}_p{page}.ppm")
        if os.path.exists(ref_path):
            try:
                ref_img = read_ppm(ref_path)
                if img.shape == ref_img.shape:
                    mae = float(np.mean(np.abs(img.astype(np.int16) - ref_img.astype(np.int16))))
                    result["mae"] = round(mae, 4)
                else:
                    result["mae_note"] = (
                        f"shape {img.shape[1]}x{img.shape[0]} != ref {ref_img.shape[1]}x{ref_img.shape[0]}"
                    )
            except Exception as exc:
                result["mae_note"] = f"ref error: {exc}"
        else:
            result["mae_note"] = "no ref"

    # Determine final session status
    if timed_out:
        result["status"] = "TIMEOUT"
        result["error"] = f"Exceeded {timeout:g}s timeout"
    elif returncode != 0:
        result["status"] = "FAIL"
        sig_msg = f"signal {result['signal']}" if result["signal"] else f"exit code {returncode}"
        result["error"] = "; ".join(errors) if errors else sig_msg
    elif errors:
        result["status"] = "FAIL"
        result["error"] = "; ".join(errors)
    elif result["open_s"] is None or result["draw_s"] is None:
        result["status"] = "FAIL"
        result["error"] = "Missing abrir/pagina JSON timing events"
    elif ppm_err:
        result["status"] = "FAIL"
        result["error"] = ppm_err
    elif result["uniform"]:
        result["status"] = "FAIL"
        result["error"] = "Uniform (blank/single-color) image"
    else:
        result["status"] = "PASS"

    return result


def fmt_dur(sec) -> str:
    if sec is None:
        return "—"
    if sec < 0.001:
        return f"{sec * 1e6:5.0f} us"
    if sec < 1.0:
        return f"{sec * 1000:5.1f} ms"
    return f"{sec:6.3f} s"


def fmt_dur_short(sec) -> str:
    if sec is None:
        return "-"
    if sec < 0.001:
        return f"{sec * 1e6:.0f}us"
    if sec < 1.0:
        return f"{sec * 1000:.1f}ms"
    return f"{sec:.2f}s"


def print_report(results: list, seed, motor: dict, machine: str):
    motor_label = f"{motor.get('nombre', 'BestPDF')} {motor.get('version', '')}".strip()
    print(f"\nBestPDF Arena Benchmark — {motor_label}")
    print(f"Machine: {machine} | Seed: {seed if seed is not None else 'unknown'} | Lado: {LADO}px")
    print("=" * 116)
    header = (
        f"{'PDF':<10} {'Session':<9} {'Page':>7} | "
        f"{'Open':>8} {'Draw':>8} {'Total':>8} {'Real':>8} {'CPU':>8} | "
        f"{'RSS(MiB)':>8} {'MAE':>7} | {'Status'}"
    )
    print(header)
    print("-" * 116)

    for r in results:
        if r["mae"] is not None:
            mae_s = f"{r['mae']:7.2f}"
        elif r["mae_note"]:
            mae_s = f"{r['mae_note'][:7]:>7}"
        else:
            mae_s = f"{'—':>7}"

        rss_s = f"{r['peak_rss_mib']:8.1f}" if r["peak_rss_mib"] is not None else f"{'—':>8}"
        status_s = r["status"]
        if r["status"] != "PASS" and r["error"]:
            status_s = f"{r['status']} ({r['error']})"

        print(
            f"{r['pdf']:<10} {r['session']:<9} {r['page']:>7} | "
            f"{fmt_dur(r['open_s']):>8} {fmt_dur(r['draw_s']):>8} {fmt_dur(r['total_s']):>8} "
            f"{fmt_dur(r['real_s']):>8} {fmt_dur(r['cpu_s']):>8} | "
            f"{rss_s} {mae_s} | {status_s}"
        )

    passed = sum(1 for r in results if r["status"] == "PASS")
    sum_open = sum(r["open_s"] for r in results if r["open_s"] is not None)
    sum_draw = sum(r["draw_s"] for r in results if r["draw_s"] is not None)
    sum_total = sum(r["total_s"] for r in results if r["total_s"] is not None)
    sum_real = sum(r["real_s"] for r in results if r["real_s"] is not None)
    sum_cpu = sum(r["cpu_s"] for r in results if r["cpu_s"] is not None)
    rss_vals = [r["peak_rss_mib"] for r in results if r["peak_rss_mib"] is not None]
    max_rss = max(rss_vals) if rss_vals else 0.0
    mae_vals = [r["mae"] for r in results if r["mae"] is not None]
    mean_mae = (sum(mae_vals) / len(mae_vals)) if mae_vals else None

    print("-" * 116)
    mean_mae_s = f"{mean_mae:7.2f}" if mean_mae is not None else f"{'—':>7}"
    print(
        f"{'TOTAL':<10} {f'{passed}/{len(results)} PASS':<17} | "
        f"{fmt_dur(sum_open):>8} {fmt_dur(sum_draw):>8} {fmt_dur(sum_total):>8} "
        f"{fmt_dur(sum_real):>8} {fmt_dur(sum_cpu):>8} | "
        f"{max_rss:8.1f} {mean_mae_s} |"
    )
    print("=" * 116)

    # Comparison vs LaminaPDF and Quijote
    print("\nReference Comparison (12-session suite):")
    print(f"  {'Engine':<22} {'Total / Wall':>14} {'Peak RSS':>12} {'Notes'}")
    print("  " + "-" * 68)
    best_time = sum_total if all(r["total_s"] is not None for r in results) else sum_real
    print(
        f"  {'BestPDF (this run)':<22} {best_time:>12.3f} s {max_rss:>8.1f} MiB  "
        f"{passed}/{len(results)} sessions (wall {sum_real:.3f} s)"
    )
    for name, ref_s, ref_rss, note in BASELINES:
        speedup = f"{ref_s / best_time:.2f}x" if best_time > 0 and len(results) == len(SESSIONS) else "partial"
        mem_ratio = f"{ref_rss / max_rss:.1f}x less RAM" if max_rss > 0 else ""
        extra = f"{note}" + (f" | BestPDF {speedup}, {mem_ratio}" if speedup != "partial" else "")
        print(f"  {name:<22} {ref_s:>12.2f} s {ref_rss:>8.0f} MiB  {extra}")

    if any(r["mae_note"] == "no ref" for r in results):
        print("\nNote: Missing referencia_*.ppm files in arena/out/medidas/ — run `python3 arena/medir/referencia.py` for pixel MAE.")
    print()


def load_font(size: int, bold: bool = False):
    if bold:
        candidates = [
            "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
            "/System/Library/Fonts/Helvetica.ttc",
        ]
    else:
        candidates = [
            "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "/usr/share/fonts/TTF/DejaVuSans.ttf",
            "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
            "/System/Library/Fonts/Helvetica.ttc",
        ]
    for path in candidates:
        if os.path.exists(path):
            try:
                return ImageFont.truetype(path, size)
            except OSError:
                pass
    return ImageFont.load_default()


def generate_contact_sheet(results: list, sheet_path: str, seed, motor: dict):
    """Generate a clean 3x4 (3 rows x 4 cols) contact sheet PNG showing all 12 sessions."""
    by_key = {(r["pdf"], r["session"], r["page"]): r for r in results}

    cols, rows = 4, 3
    thumb_sz = 260
    pad_x = 14
    card_w = thumb_sz + 2 * pad_x
    header_h = 26
    footer_h = 54
    card_h = header_h + thumb_sz + footer_h
    gap = 16
    margin = 20
    banner_h = 64

    canvas_w = margin * 2 + cols * card_w + (cols - 1) * gap
    canvas_h = margin * 2 + banner_h + rows * card_h + (rows - 1) * gap

    img = Image.new("RGB", (canvas_w, canvas_h), (22, 24, 29))
    draw = ImageDraw.Draw(img)

    f_banner = load_font(20, bold=True)
    f_sub = load_font(13, bold=False)
    f_title = load_font(14, bold=True)
    f_meta = load_font(12, bold=False)
    f_badge = load_font(11, bold=True)

    passed = sum(1 for r in results if r["status"] == "PASS")
    sum_total = sum(r["total_s"] for r in results if r["total_s"] is not None)
    sum_real = sum(r["real_s"] for r in results if r["real_s"] is not None)
    rss_vals = [r["peak_rss_mib"] for r in results if r["peak_rss_mib"] is not None]
    max_rss = max(rss_vals) if rss_vals else 0.0
    mae_vals = [r["mae"] for r in results if r["mae"] is not None]
    mean_mae_txt = f" | Mean MAE: {sum(mae_vals) / len(mae_vals):.2f}" if mae_vals else ""

    motor_label = f"{motor.get('nombre', 'BestPDF')} {motor.get('version', '')}".strip()
    banner_title = (
        f"BestPDF Arena 3x4 — {passed}/{len(results)} PASS | "
        f"Open+Draw: {sum_total:.3f}s (Wall: {sum_real:.3f}s) | Peak RSS: {max_rss:.1f} MiB{mean_mae_txt}"
    )
    banner_sub = (
        f"Engine: {motor_label} | Seed: {seed if seed is not None else '?'} | "
        f"vs LaminaPDF M5 (14.79s / 2758 MiB) & Quijote M5 (5.99s / 172 MiB)"
    )
    draw.text((margin, margin), banner_title, font=f_banner, fill=(240, 243, 248))
    draw.text((margin, margin + 28), banner_sub, font=f_sub, fill=(160, 170, 185))

    for idx, (pdf, session, page) in enumerate(SESSIONS):
        row = idx // cols
        col = idx % cols
        x0 = margin + col * (card_w + gap)
        y0 = margin + banner_h + row * (card_h + gap)
        x1 = x0 + card_w - 1
        y1 = y0 + card_h - 1

        r = by_key.get((pdf, session, page))
        if r is None:
            border_col = (70, 74, 84)
            badge_col = (95, 100, 112)
            status_txt = "SKIP"
        elif r["status"] == "PASS":
            border_col = (56, 170, 96)
            badge_col = (46, 150, 82)
            status_txt = "PASS"
        else:
            border_col = (215, 68, 68)
            badge_col = (195, 52, 52)
            status_txt = r["status"]

        draw.rounded_rectangle([x0, y0, x1, y1], radius=8, fill=(33, 36, 43), outline=border_col, width=2)

        # Card header: title + status badge
        page_lbl = f"p{page:,}".replace(",", ".")
        title_txt = f"{pdf} · {session} ({page_lbl})"
        draw.text((x0 + 10, y0 + 6), title_txt, font=f_title, fill=(238, 241, 246))

        bw = int(draw.textlength(status_txt, font=f_badge)) + 12
        bx0 = x1 - bw - 8
        by0 = y0 + 5
        draw.rounded_rectangle([bx0, by0, bx0 + bw, by0 + 17], radius=4, fill=badge_col)
        draw.text((bx0 + 6, by0 + 2), status_txt, font=f_badge, fill=(255, 255, 255))

        # Thumbnail box
        tx0 = x0 + pad_x
        ty0 = y0 + header_h
        draw.rectangle([tx0, ty0, tx0 + thumb_sz - 1, ty0 + thumb_sz - 1], fill=(18, 20, 24))

        rendered = False
        if r is not None and r["ppm_path"] and os.path.exists(r["ppm_path"]):
            try:
                arr = read_ppm(r["ppm_path"])
                thumb = Image.fromarray(arr)
                thumb.thumbnail((thumb_sz - 4, thumb_sz - 4), Image.Resampling.LANCZOS)
                px = tx0 + (thumb_sz - thumb.width) // 2
                py = ty0 + (thumb_sz - thumb.height) // 2
                img.paste(thumb, (px, py))
                rendered = True
            except Exception as exc:
                draw.text((tx0 + 10, ty0 + thumb_sz // 2 - 8), f"PPM err: {exc}"[:32], font=f_meta, fill=(240, 130, 130))

        if not rendered:
            msg = "Not run (--only)" if r is None else (r["error"] or r["status"])
            draw.text((tx0 + 12, ty0 + thumb_sz // 2 - 8), msg[:34], font=f_meta, fill=(180, 140, 140))

        # Card footer: timings, RSS, MAE
        fy = ty0 + thumb_sz + 7
        if r is not None:
            line1 = (
                f"open {fmt_dur_short(r['open_s'])} | "
                f"draw {fmt_dur_short(r['draw_s'])} | "
                f"tot {fmt_dur_short(r['total_s'])}"
            )
            rss_txt = f"RSS {r['peak_rss_mib']:.1f} MiB" if r["peak_rss_mib"] is not None else "RSS -"
            if r["mae"] is not None:
                mae_txt = f"MAE {r['mae']:.2f}"
            elif r["mae_note"]:
                mae_txt = f"MAE {r['mae_note']}"
            else:
                mae_txt = f"CPU {fmt_dur_short(r['cpu_s'])}"
            line2 = f"{rss_txt} | {mae_txt}"
            if r["uniform"]:
                line2 += " | UNIFORM!"
            draw.text((x0 + 10, fy), line1, font=f_meta, fill=(208, 214, 224))
            mae_fill = (245, 190, 95) if (r["mae"] is not None and r["mae"] > 5.0) else (165, 178, 196)
            draw.text((x0 + 10, fy + 19), line2, font=f_meta, fill=mae_fill)
        else:
            draw.text((x0 + 10, fy + 8), "Skipped by --only filter", font=f_meta, fill=(130, 136, 148))

    os.makedirs(os.path.dirname(os.path.abspath(sheet_path)), exist_ok=True)
    img.save(sheet_path, optimize=True)
    print(f"Saved contact sheet: {sheet_path} ({os.path.getsize(sheet_path) / 1024:.1f} KiB)")


def save_json(results: list, json_path: str, bin_path: str, timeout: float, seed, motor: dict, machine: str):
    passed = sum(1 for r in results if r["status"] == "PASS")
    failed = len(results) - passed
    sum_open = sum(r["open_s"] for r in results if r["open_s"] is not None)
    sum_draw = sum(r["draw_s"] for r in results if r["draw_s"] is not None)
    sum_total = sum(r["total_s"] for r in results if r["total_s"] is not None)
    sum_real = sum(r["real_s"] for r in results if r["real_s"] is not None)
    sum_cpu = sum(r["cpu_s"] for r in results if r["cpu_s"] is not None)
    rss_vals = [r["peak_rss_mib"] for r in results if r["peak_rss_mib"] is not None]
    mae_vals = [r["mae"] for r in results if r["mae"] is not None]

    payload = {
        "timestamp": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "platform": sys.platform,
        "machine": machine,
        "seed": seed,
        "binary": bin_path,
        "motor": motor,
        "timeout_s": timeout,
        "lado_px": LADO,
        "sessions": results,
        "totals": {
            "total_sessions": len(SESSIONS),
            "run_sessions": len(results),
            "passed": passed,
            "failed": failed,
            "open_s": round(sum_open, 6),
            "draw_s": round(sum_draw, 6),
            "total_s": round(sum_total, 6),
            "real_s": round(sum_real, 6),
            "cpu_s": round(sum_cpu, 6),
            "max_peak_rss_mib": round(max(rss_vals), 3) if rss_vals else None,
            "mean_mae": round(sum(mae_vals) / len(mae_vals), 4) if mae_vals else None,
        },
        "baselines": {
            name: {"total_s": t_s, "peak_rss_mib": rss, "note": note}
            for name, t_s, rss, note in BASELINES
        },
    }
    os.makedirs(os.path.dirname(os.path.abspath(json_path)), exist_ok=True)
    with open(json_path, "w", encoding="utf-8") as f:
        json.dump(payload, f, indent=2)
        f.write("\n")
    print(f"Saved JSON results: {json_path}")


def main():
    ap = argparse.ArgumentParser(description="BestPDF Linux benchmark & visual verification runner")
    ap.add_argument(
        "--only",
        default=None,
        help="Comma-separated filter of pdfs or sessions (e.g. fractal,babel,oraculo or babel:zoom)",
    )
    ap.add_argument("--timeout", type=float, default=60.0, help="Per-session timeout in seconds (default: 60)")
    ap.add_argument("--out-dir", default=DEFAULT_OUT_DIR, help="Output directory for PPMs/logs (default: bench/out)")
    ap.add_argument("--sheet", default=DEFAULT_SHEET, help="Output contact sheet PNG (default: bench/sheet.png)")
    ap.add_argument("--json", dest="json_path", default=DEFAULT_JSON, help="Output JSON path (default: bench/latest.json)")
    ap.add_argument("--bin", dest="bin_path", default=DEFAULT_BIN, help="Path to bestpdf_arena binary")
    ap.add_argument("--strict", action="store_true", help="Exit with code 1 if any session fails")
    args = ap.parse_args()

    bin_path = os.path.abspath(args.bin_path)
    if not os.path.isfile(bin_path) or not os.access(bin_path, os.X_OK):
        raise SystemExit(f"bestpdf_arena binary not found or not executable: {bin_path}")

    out_dir = os.path.abspath(args.out_dir)
    os.makedirs(out_dir, exist_ok=True)

    sessions = filter_sessions(args.only)
    machine = get_machine_info()

    results = []
    motor = {}
    seed = None
    for pdf, session, page in sessions:
        if seed is None:
            seed = read_seed(os.path.join(PDFS_DIR, f"singularidad_{pdf}.pdf"))
        r = run_session(bin_path, pdf, session, page, out_dir, args.timeout)
        if not motor and r.get("motor"):
            motor = r["motor"]
        results.append(r)

    print_report(results, seed, motor, machine)
    generate_contact_sheet(results, os.path.abspath(args.sheet), seed, motor)
    save_json(results, os.path.abspath(args.json_path), bin_path, args.timeout, seed, motor, machine)

    if args.strict and any(r["status"] != "PASS" for r in results):
        sys.exit(1)


if __name__ == "__main__":
    main()
