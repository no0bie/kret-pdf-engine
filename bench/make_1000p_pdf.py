#!/usr/bin/env python3
"""Generate a realistic 1,000-page technical engineering manual PDF with
20 chapters, full /Outlines bookmarks, vector diagrams, tables, and body text
for ultra-low-cache navigation & scrubbing benchmarks.
"""
from pathlib import Path
import math
import zlib

OUT_PATH = Path(__file__).resolve().parent.parent / "web" / "samples" / "manual_ingenieria_1000p.pdf"

CHAPTERS = [
    "System Architecture & Safety Envelope",
    "Structural Load Cases & Finite Element Basis",
    "Thermal Dissipation & Cryogenic Loops",
    "High-Voltage Busbar & Power Distribution",
    "Avionics Telemetry & Redundant Flight Control",
    "Hydraulic Actuation & Valve Timing",
    "Acoustic Damping & Vibration Isolation",
    "Composite Layup & Delamination Tolerances",
    "RF Link Budgets & Phased-Array Geometry",
    "Embedded Real-Time Scheduler & Watchdogs",
    "Optical Alignment & Interferometry Calibration",
    "Propulsion Feedlines & Cavitation Margins",
    "Environmental Sealing & IP69K Enclosures",
    "Fault-Tree Diagnostics & Failure Modes",
    "Manufacturing Jig & Metrology Verification",
    "Field Servicing & Hot-Swap Procedures",
    "EMI / EMC Shielding & Grounding Topology",
    "Data Logging & Lossless Ring Telemetry",
    "Acceptance Testing & Qualification Matrix",
    "Appendix: Reference Constants & Schematics",
]


def pdf_esc(s: str) -> str:
    return s.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")


def make_page_stream(page_num: int, total_pages: int) -> bytes:
    chap_idx = (page_num - 1) // 50
    chap_num = chap_idx + 1
    chap_title = CHAPTERS[chap_idx % len(CHAPTERS)]
    sec_num = ((page_num - 1) % 50) // 5 + 1
    sub_num = ((page_num - 1) % 5) + 1

    # Distinct subtle accent hue per chapter
    hue = (chap_idx * 0.13) % 1.0
    ar = 0.12 + 0.55 * abs(math.sin(hue * math.pi))
    ag = 0.16 + 0.35 * abs(math.cos(hue * math.pi * 1.3))
    ab = 0.28 + 0.45 * abs(math.sin((hue + 0.35) * math.pi))

    ops = []
    a = ops.append

    # Header rule & chapter badge
    a(f"{ar:.2f} {ag:.2f} {ab:.2f} rg 48 756 516 2.5 re f\n")
    a(f"0.12 0.14 0.18 rg BT /F2 9 Tf 48 764 Td ({pdf_esc(f'BESTPDF SYSTEMS MANUAL  |  CH {chap_num:02d}: {chap_title.upper()}')}) Tj ET\n")
    a(f"0.42 0.45 0.50 rg BT /F1 9 Tf 508 764 Td (Page {page_num:04d} / {total_pages}) Tj ET\n")

    # Section title
    a(f"0.08 0.10 0.14 rg BT /F2 17 Tf 48 722 Td ({pdf_esc(f'{chap_num}.{sec_num}.{sub_num}  Subsystem Verification & Envelope Spec')}) Tj ET\n")
    a(f"{ar:.2f} {ag:.2f} {ab:.2f} rg 48 710 62 3 re f\n")

    # Technical body paragraphs
    a("0.18 0.20 0.24 rg\n")
    y = 690
    lines = [
        f"Specification ID: SYS-{chap_num:02d}{sec_num:02d}-{page_num:04d}   Revision: 4.{sub_num}   Status: QUALIFIED",
        f"Nominal operating margin for module {chap_num}.{sec_num} is bounded to +/-{(0.25 + (page_num % 7) * 0.15):.2f}% under full thermal",
        f"cycling across -40 C to +85 C. Structural bus latency remains strictly deterministic below {(1.2 + (page_num % 9) * 0.3):.1f} ms.",
        f"Cross-check telemetry channel CH-{((page_num * 7) % 64) + 1:02d} against baseline curve B-{chap_num:02d} prior to final sign-off.",
    ]
    for ln in lines:
        a(f"BT /F1 10.5 Tf 48 {y} Td ({pdf_esc(ln)}) Tj ET\n")
        y -= 16

    # Embedded vector schematic / waveform plot box (distinct curve per page!)
    bx, by, bw, bh = 48, 430, 516, 175
    a(f"0.96 0.97 0.98 rg {bx} {by} {bw} {bh} re f\n")
    a(f"0.78 0.81 0.85 RG 0.8 w {bx} {by} {bw} {bh} re S\n")
    # Grid lines
    a("0.88 0.90 0.93 RG 0.5 w\n")
    for gx in range(1, 8):
        x = bx + bw * gx / 8.0
        a(f"{x:.1f} {by} m {x:.1f} {by + bh} l S\n")
    for gy in range(1, 5):
        yy = by + bh * gy / 5.0
        a(f"{bx} {yy:.1f} m {bx + bw} {yy:.1f} l S\n")

    # Waveform curve (unique frequency & damping per page)
    freq = 1.5 + (page_num % 11) * 0.35
    phase = (page_num * 0.29) % (2.0 * math.pi)
    damp = 0.002 + (chap_idx % 5) * 0.0012
    a(f"{ar:.2f} {ag:.2f} {ab:.2f} RG 1.8 w\n")
    pts = 64
    for i in range(pts + 1):
        t = i / pts
        px = bx + 12 + t * (bw - 24)
        py = by + bh * 0.5 + math.sin(t * freq * 2.0 * math.pi + phase) * math.exp(-t * damp * 400.0) * (bh * 0.36)
        a(f"{px:.1f} {py:.1f} {'m' if i == 0 else 'l'} ")
    a("S\n")
    a(f"0.25 0.28 0.33 rg BT /F2 9 Tf {bx + 10} {by + bh - 15} Td (Fig {chap_num}.{page_num}: Harmonic Response f={freq:.2f} Hz  Peak={(1.0 + (page_num % 5)*0.12):.2f} g) Tj ET\n")

    # Structured parameter table (6 rows x 4 cols)
    tx, ty, tw, row_h = 48, 395, 516, 22
    a(f"{ar:.2f} {ag:.2f} {ab:.2f} rg {tx} {ty - row_h} {tw} {row_h} re f\n")
    a(f"1 1 1 rg BT /F2 9.5 Tf {tx + 8} {ty - 15} Td (PARAMETER) Tj 180 0 Td (NOMINAL) Tj 120 0 Td (LIMIT) Tj 115 0 Td (UNIT) Tj ET\n")
    params = [
        ("Primary Rail Voltage", f"{24.0 + (page_num % 5) * 0.2:.2f}", "28.00", "VDC"),
        ("Peak Thermal Flux", f"{112.5 + (page_num % 19) * 1.4:.1f}", "180.0", "W/cm2"),
        ("Axial Shear Load", f"{4.20 + (chap_num * 0.35):.2f}", "12.50", "kN"),
        ("Control Loop Jitter", f"{8.0 + (page_num % 13) * 0.5:.1f}", "25.0", "us"),
        ("Seal Differential", f"{101.3 + (page_num % 7) * 2.1:.1f}", "250.0", "kPa"),
        ("MTBF Confidence", f"{99.10 + (sub_num * 0.14):.2f}", "99.95", "%"),
    ]
    for r_idx, (pname, nom, lim, unit) in enumerate(params):
        ry = ty - row_h * (r_idx + 2)
        if r_idx % 2 == 0:
            a(f"0.96 0.96 0.97 rg {tx} {ry} {tw} {row_h} re f\n")
        a(f"0.84 0.86 0.89 RG 0.5 w {tx} {ry} {tw} {row_h} re S\n")
        a(f"0.16 0.18 0.22 rg BT /F1 9.5 Tf {tx + 8} {ry + 7} Td ({pdf_esc(pname)}) Tj 180 0 Td ({nom}) Tj 120 0 Td ({lim}) Tj 115 0 Td ({unit}) Tj ET\n")

    # Lower notes & checklist
    a("0.20 0.22 0.26 rg\n")
    ny = 225
    notes = [
        f"Verification Protocol {chap_num}.{sec_num}: Inspect torque marks on fastener group FG-{page_num % 32 + 1:02d}.",
        f"Record cold-soak resistance and verify telemetry packet CRC32 matches reference table {chap_num}-B.",
        "Zero-cache streaming validation: this page is independently addressable in O(log N) via balanced Pages tree.",
    ]
    for nt in notes:
        a(f"BT /F1 10 Tf 48 {ny} Td ({pdf_esc(nt)}) Tj ET\n")
        ny -= 16

    # Footer
    a("0.82 0.84 0.87 RG 0.6 w 48 52 m 564 52 l S\n")
    a(f"0.45 0.48 0.52 rg BT /F1 8.5 Tf 48 38 Td (BestPDF 1,000-Page Navigation Benchmark  |  Chapter {chap_num:02d}) Tj 430 0 Td ({page_num} / {total_pages}) Tj ET\n")

    return "".join(ops).encode("latin1")


def build_1000p_pdf(n_pages: int = 1000) -> None:
    OUT_PATH.parent.mkdir(parents=True, exist_ok=True)

    # Object numbering:
    # 1: Catalog
    # 2: Root Pages (20 chapter Pages nodes of 50 pages each -> balanced depth 2!)
    # 3: Font F1 (Helvetica)
    # 4: Font F2 (Helvetica-Bold)
    # 5: Outlines root
    # 6..25: 20 Outline items (1 per chapter)
    # 26..45: 20 intermediate /Pages nodes (50 pages each)
    # 46..46+2*n_pages-1: (page_obj, content_stream_obj) pairs
    n_chaps = (n_pages + 49) // 50
    outlines_root_id = 5
    outline_base = 6
    group_base = outline_base + n_chaps
    page_base = group_base + n_chaps

    def page_obj_id(p0: int) -> int:
        return page_base + p0 * 2

    def stream_obj_id(p0: int) -> int:
        return page_base + p0 * 2 + 1

    total_objs = page_base + n_pages * 2 - 1
    offsets = [0] * (total_objs + 1)

    with open(OUT_PATH, "wb") as f:
        f.write(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")

        def write_obj(obj_id: int, body: bytes) -> None:
            offsets[obj_id] = f.tell()
            f.write(f"{obj_id} 0 obj\n".encode("ascii"))
            f.write(body)
            if not body.endswith(b"\n"):
                f.write(b"\n")
            f.write(b"endobj\n")

        # 1: Catalog
        write_obj(1, f"<< /Type /Catalog /Pages 2 0 R /Outlines {outlines_root_id} 0 R >>".encode("ascii"))

        # 2: Root Pages
        kids = " ".join(f"{group_base + c} 0 R" for c in range(n_chaps))
        write_obj(2, f"<< /Type /Pages /Kids [{kids}] /Count {n_pages} /MediaBox [0 0 612 792] /Resources << /Font << /F1 3 0 R /F2 4 0 R >> >> >>".encode("ascii"))

        # 3 & 4: Built-in Type1 fonts
        write_obj(3, b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
        write_obj(4, b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >>")

        # 5: Outlines root
        write_obj(outlines_root_id, f"<< /Type /Outlines /First {outline_base} 0 R /Last {outline_base + n_chaps - 1} 0 R /Count {n_chaps} >>".encode("ascii"))

        # 6..25: Chapter outline items
        for c in range(n_chaps):
            oid = outline_base + c
            title = pdf_esc(f"Ch. {c + 1:02d}: {CHAPTERS[c % len(CHAPTERS)]}")
            p0 = c * 50
            parts = [f"/Title ({title})", f"/Parent {outlines_root_id} 0 R", f"/Dest [{page_obj_id(p0)} 0 R /Fit]"]
            if c > 0:
                parts.append(f"/Prev {oid - 1} 0 R")
            if c + 1 < n_chaps:
                parts.append(f"/Next {oid + 1} 0 R")
            write_obj(oid, ("<< " + " ".join(parts) + " >>").encode("latin1"))

        # 26..45: Intermediate /Pages nodes (50 pages each)
        for c in range(n_chaps):
            gid = group_base + c
            p_start = c * 50
            p_end = min(n_pages, p_start + 50)
            gkids = " ".join(f"{page_obj_id(p0)} 0 R" for p0 in range(p_start, p_end))
            write_obj(gid, f"<< /Type /Pages /Parent 2 0 R /Kids [{gkids}] /Count {p_end - p_start} >>".encode("ascii"))

        # Pages + compressed content streams
        for p0 in range(n_pages):
            gid = group_base + (p0 // 50)
            pid = page_obj_id(p0)
            sid = stream_obj_id(p0)
            write_obj(pid, f"<< /Type /Page /Parent {gid} 0 R /Contents {sid} 0 R >>".encode("ascii"))
            raw = make_page_stream(p0 + 1, n_pages)
            comp = zlib.compress(raw, level=6)
            header = f"<< /Length {len(comp)} /Filter /FlateDecode >>\nstream\n".encode("ascii")
            write_obj(sid, header + comp + b"\nendstream")

        # Classic XRef
        xref_off = f.tell()
        f.write(f"xref\n0 {total_objs + 1}\n".encode("ascii"))
        f.write(b"0000000000 65535 f \n")
        for i in range(1, total_objs + 1):
            f.write(f"{offsets[i]:010d} 00000 n \n".encode("ascii"))
        f.write(f"trailer\n<< /Size {total_objs + 1} /Root 1 0 R >>\nstartxref\n{xref_off}\n%%EOF\n".encode("ascii"))

    sz_mb = OUT_PATH.stat().st_size / (1024 * 1024)
    print(f"Generated {OUT_PATH} ({n_pages} pages, {sz_mb:.2f} MiB)")


if __name__ == "__main__":
    build_1000p_pdf(1000)
