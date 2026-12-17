#!/usr/bin/env python3
"""
BestPDF Sample Document Generator (pure Python, zero external dependencies).

Generates two ISO 32000-2 compliant sample PDFs in web/samples/:
  1. philosophy_of_physics_sample.pdf (12 pages, book layout + /Outlines tree)
  2. why_the_sky_is_blue_review.pdf (4 pages, manuscript + /Annots sticky notes & highlights)
"""

from __future__ import annotations

import os
import zlib
from pathlib import Path
from typing import Dict, List, Optional, Tuple


PAGE_W = 612.0  # US Letter width in points
PAGE_H = 792.0  # US Letter height in points
MARGIN_L = 72.0
MARGIN_R = 72.0
MARGIN_T = 72.0
MARGIN_B = 72.0
CONTENT_W = PAGE_W - MARGIN_L - MARGIN_R  # 468 pt


def pdf_escape(text: str) -> str:
    """Escape a string for a PDF literal string (...) using WinAnsi-safe ASCII."""
    clean = (
        text.replace("\u2014", "--")
        .replace("\u2013", "-")
        .replace("\u2018", "'")
        .replace("\u2019", "'")
        .replace("\u201c", '"')
        .replace("\u201d", '"')
        .replace("\u2212", "-")
        .replace("\u00d7", "x")
        .replace("\u03bb", "lambda")
        .replace("\u03c4", "tau")
        .replace("\u03b8", "theta")
        .replace("\u03c8", "psi")
        .replace("\u210f", "hbar")
    )
    out = []
    for ch in clean:
        code = ord(ch)
        if ch == "\\":
            out.append("\\\\")
        elif ch == "(":
            out.append("\\(")
        elif ch == ")":
            out.append("\\)")
        elif 32 <= code <= 126:
            out.append(ch)
        else:
            out.append(" ")
    return "".join(out)


def approx_char_width(ch: str, font_size: float, font_key: str) -> float:
    """Approximate glyph width in points for standard Type 1 fonts."""
    if font_key == "/F6":  # Courier monospace
        return 0.60 * font_size
    base = 0.48 if font_key in ("/F1", "/F2", "/F3") else 0.52
    if ch in "ilIjtfr.,;:'!| ":
        return base * 0.52 * font_size
    if ch in "mwMW@%#":
        return base * 1.48 * font_size
    if ch.isupper():
        return base * 1.22 * font_size
    return base * font_size


def approx_text_width(text: str, font_size: float, font_key: str) -> float:
    return sum(approx_char_width(c, font_size, font_key) for c in text)


def wrap_paragraph(text: str, font_size: float, font_key: str, max_w: float) -> List[str]:
    """Word-wrap text into lines fitting within max_w points."""
    words = text.split()
    if not words:
        return [""]
    lines: List[str] = []
    cur = words[0]
    for w in words[1:]:
        candidate = cur + " " + w
        if approx_text_width(candidate, font_size, font_key) <= max_w:
            cur = candidate
        else:
            lines.append(cur)
            cur = w
    lines.append(cur)
    return lines


class PageCanvas:
    """Helper to compose PDF content stream operators on a 612x792 page."""

    def __init__(self, width: float = PAGE_W, height: float = PAGE_H) -> None:
        self.width = width
        self.height = height
        self.ops: List[str] = []
        self.cursor_y = height - MARGIN_T

    def text_at(
        self,
        x: float,
        y: float,
        text: str,
        font: str = "/F1",
        size: float = 11.0,
        rgb: Tuple[float, float, float] = (0.10, 0.10, 0.12),
    ) -> Tuple[float, float, float, float]:
        """Draw single-line text at (x, y) baseline and return approximate bbox."""
        esc = pdf_escape(text)
        r, g, b = rgb
        self.ops.append(
            f"BT {r:.3f} {g:.3f} {b:.3f} rg {font} {size:.2f} Tf 1 0 0 1 {x:.2f} {y:.2f} Tm ({esc}) Tj ET"
        )
        w = approx_text_width(text, size, font)
        return (x, y - 0.25 * size, x + w, y + 0.85 * size)

    def draw_paragraph(
        self,
        text: str,
        font: str = "/F1",
        size: float = 11.0,
        leading: float = 16.0,
        x: float = MARGIN_L,
        max_w: float = CONTENT_W,
        rgb: Tuple[float, float, float] = (0.12, 0.12, 0.14),
        space_after: float = 8.0,
    ) -> List[Tuple[float, float, float, float]]:
        """Draw wrapped paragraph advancing cursor_y; returns per-line bboxes."""
        lines = wrap_paragraph(text, size, font, max_w)
        boxes: List[Tuple[float, float, float, float]] = []
        for ln in lines:
            box = self.text_at(x, self.cursor_y, ln, font=font, size=size, rgb=rgb)
            boxes.append(box)
            self.cursor_y -= leading
        self.cursor_y -= space_after
        return boxes

    def draw_heading(
        self,
        text: str,
        size: float = 16.0,
        font: str = "/F5",
        rgb: Tuple[float, float, float] = (0.08, 0.12, 0.22),
        space_before: float = 6.0,
        space_after: float = 10.0,
    ) -> Tuple[float, float, float, float]:
        self.cursor_y -= space_before
        box = self.text_at(MARGIN_L, self.cursor_y, text, font=font, size=size, rgb=rgb)
        self.cursor_y -= (size * 1.35 + space_after)
        return box

    def draw_rule(
        self,
        x0: float = MARGIN_L,
        x1: float = PAGE_W - MARGIN_R,
        y: Optional[float] = None,
        width: float = 0.6,
        rgb: Tuple[float, float, float] = (0.75, 0.77, 0.82),
    ) -> None:
        yy = self.cursor_y if y is None else y
        r, g, b = rgb
        self.ops.append(f"q {r:.3f} {g:.3f} {b:.3f} RG {width:.2f} w {x0:.2f} {yy:.2f} m {x1:.2f} {yy:.2f} l S Q")

    def draw_header_footer(self, running_head: str, page_num: int, total_pages: int) -> None:
        self.text_at(MARGIN_L, self.height - 40.0, running_head, font="/F4", size=8.5, rgb=(0.45, 0.48, 0.54))
        self.draw_rule(MARGIN_L, self.width - MARGIN_R, y=self.height - 47.0, width=0.4, rgb=(0.82, 0.84, 0.88))
        footer = f"{page_num} / {total_pages}"
        fw = approx_text_width(footer, 8.5, "/F4")
        self.text_at((self.width - fw) * 0.5, 38.0, footer, font="/F4", size=8.5, rgb=(0.45, 0.48, 0.54))

    def to_bytes(self) -> bytes:
        return ("\n".join(self.ops) + "\n").encode("latin-1")


class PdfBuilder:
    """Minimal deterministic PDF 1.7 writer."""

    def __init__(self) -> None:
        self.objects: List[bytes] = []  # 0-indexed -> object number is idx + 1

    def reserve_id(self) -> int:
        self.objects.append(b"")
        return len(self.objects)

    def set_obj(self, obj_id: int, body: bytes | str) -> int:
        raw = body.encode("latin-1") if isinstance(body, str) else body
        self.objects[obj_id - 1] = raw
        return obj_id

    def add_obj(self, body: bytes | str) -> int:
        obj_id = self.reserve_id()
        return self.set_obj(obj_id, body)

    def add_stream_obj(self, data: bytes, extra_dict: str = "", compress: bool = True) -> int:
        if compress:
            payload = zlib.compress(data, level=6)
            header = f"<< /Length {len(payload)} /Filter /FlateDecode {extra_dict}>>\nstream\n".encode("latin-1")
        else:
            payload = data
            header = f"<< /Length {len(payload)} {extra_dict}>>\nstream\n".encode("latin-1")
        return self.add_obj(header + payload + b"\nendstream")

    def add_standard_fonts(self) -> int:
        fonts = [
            ("F1", "Times-Roman"),
            ("F2", "Times-Bold"),
            ("F3", "Times-Italic"),
            ("F4", "Helvetica"),
            ("F5", "Helvetica-Bold"),
            ("F6", "Courier"),
        ]
        entries = []
        for key, base in fonts:
            fid = self.add_obj(
                f"<< /Type /Font /Subtype /Type1 /BaseFont /{base} /Encoding /WinAnsiEncoding >>"
            )
            entries.append(f"/{key} {fid} 0 R")
        return self.add_obj("<< /Font << " + " ".join(entries) + " >> >>")

    def build(self, catalog_id: int, info_id: Optional[int] = None) -> bytes:
        chunks: List[bytes] = [b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n"]
        offsets: List[int] = [0]
        pos = len(chunks[0])

        for idx, body in enumerate(self.objects, start=1):
            offsets.append(pos)
            obj_bytes = f"{idx} 0 obj\n".encode("latin-1") + body + b"\nendobj\n"
            chunks.append(obj_bytes)
            pos += len(obj_bytes)

        xref_pos = pos
        xref_lines = [f"xref\n0 {len(self.objects) + 1}\n", "0000000000 65535 f \n"]
        for off in offsets[1:]:
            xref_lines.append(f"{off:010d} 00000 n \n")

        info_part = f" /Info {info_id} 0 R" if info_id else ""
        trailer = (
            f"trailer\n<< /Size {len(self.objects) + 1} /Root {catalog_id} 0 R{info_part} >>\n"
            f"startxref\n{xref_pos}\n%%EOF\n"
        )
        chunks.append("".join(xref_lines).encode("latin-1"))
        chunks.append(trailer.encode("latin-1"))
        return b"".join(chunks)


def build_outlines(
    pdf: PdfBuilder,
    tree: List[Tuple[str, int, List[Tuple[str, int]]]],
    page_ids: List[int],
) -> int:
    """
    Build ISO 32000-2 /Outlines hierarchy.
    tree: list of (title, 0-based page_idx, [(child_title, child_page_idx), ...])
    """
    root_id = pdf.reserve_id()
    top_ids = [pdf.reserve_id() for _ in tree]
    total_visible = 0

    for i, (title, p_idx, children) in enumerate(tree):
        tid = top_ids[i]
        child_ids = [pdf.reserve_id() for _ in children]

        parts = [
            f"<< /Title ({pdf_escape(title)})",
            f"/Parent {root_id} 0 R",
            f"/Dest [{page_ids[p_idx]} 0 R /XYZ 0 {PAGE_H:.0f} null]",
        ]
        if i > 0:
            parts.append(f"/Prev {top_ids[i - 1]} 0 R")
        if i + 1 < len(tree):
            parts.append(f"/Next {top_ids[i + 1]} 0 R")
        if child_ids:
            parts.append(f"/First {child_ids[0]} 0 R")
            parts.append(f"/Last {child_ids[-1]} 0 R")
            parts.append(f"/Count {len(child_ids)}")
            total_visible += 1 + len(child_ids)
        else:
            total_visible += 1
        parts.append(">>")
        pdf.set_obj(tid, " ".join(parts))

        for j, (ctitle, cp_idx) in enumerate(children):
            cid = child_ids[j]
            cparts = [
                f"<< /Title ({pdf_escape(ctitle)})",
                f"/Parent {tid} 0 R",
                f"/Dest [{page_ids[cp_idx]} 0 R /XYZ 0 {PAGE_H:.0f} null]",
            ]
            if j > 0:
                cparts.append(f"/Prev {child_ids[j - 1]} 0 R")
            if j + 1 < len(children):
                cparts.append(f"/Next {child_ids[j + 1]} 0 R")
            cparts.append(">>")
            pdf.set_obj(cid, " ".join(cparts))

    pdf.set_obj(
        root_id,
        f"<< /Type /Outlines /First {top_ids[0]} 0 R /Last {top_ids[-1]} 0 R /Count {total_visible} >>",
    )
    return root_id


def generate_philosophy_of_physics(out_path: Path) -> None:
    """Create 12-page book PDF 'The Philosophy of Physics' with nested /Outlines."""
    pdf = PdfBuilder()
    res_id = pdf.add_standard_fonts()
    pages_id = pdf.reserve_id()
    total_pages = 12
    canvases: List[PageCanvas] = []

    # Page 1: Title page & Table of Contents
    c1 = PageCanvas()
    c1.cursor_y = 670.0
    c1.text_at(MARGIN_L, c1.cursor_y, "LECTURES ON MODERN FOUNDATIONS", font="/F5", size=9.5, rgb=(0.35, 0.42, 0.56))
    c1.cursor_y -= 32.0
    c1.text_at(MARGIN_L, c1.cursor_y, "The Philosophy of Physics", font="/F2", size=28.0, rgb=(0.07, 0.10, 0.18))
    c1.cursor_y -= 26.0
    c1.text_at(
        MARGIN_L,
        c1.cursor_y,
        "Computation, Chaos, Simulation, and Quantum Reality",
        font="/F3",
        size=14.0,
        rgb=(0.25, 0.28, 0.36),
    )
    c1.cursor_y -= 18.0
    c1.draw_rule(width=1.2, rgb=(0.15, 0.22, 0.38))
    c1.cursor_y -= 28.0
    c1.draw_paragraph(
        "This volume examines four intersecting pillars of contemporary physics: the physical limits of computation, "
        "the simulation hypothesis, deterministic chaos in classical mechanics, and the interpretive structure of "
        "quantum theory. Each chapter pairs formal mathematical principles with conceptual analysis.",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=20.0,
    )
    c1.draw_heading("Contents", size=14.0, font="/F5", space_after=8.0)
    toc_rows = [
        ("Chapter 1. Computation & Physical Law", "2"),
        ("   1.1 Turing Machines and Physical Realizability", "2"),
        ("   1.2 The Church-Turing-Deutsch Principle", "3"),
        ("   1.3 Landauer's Principle & Thermodynamics of Information", "4"),
        ("Chapter 2. The Simulation Thesis", "5"),
        ("   2.1 Bostrom's Simulation Trilemma", "5"),
        ("   2.2 Lattice Field Theory & Finite State Bounds", "6"),
        ("   2.3 Complexity Barriers and Empirical Signatures", "7"),
        ("Chapter 3. Double Pendulums & Chaos", "8"),
        ("   3.1 Hamiltonian Phase Space & Non-Integrability", "8"),
        ("   3.2 Lyapunov Exponents & Horizon of Predictability", "9"),
        ("Chapter 4. Quantum Mechanics", "10"),
        ("   4.1 Superposition, Born Rule & Wavefunction Realism", "10"),
        ("   4.2 Decoherence and the Emergence of Classicality", "11"),
        ("   4.3 Entanglement, Bell Inequalities & Locality", "12"),
    ]
    for label, pnum in toc_rows:
        is_chap = not label.startswith("   ")
        fnt = "/F5" if is_chap else "/F1"
        sz = 10.5 if is_chap else 10.0
        col = (0.10, 0.14, 0.24) if is_chap else (0.20, 0.22, 0.26)
        c1.text_at(MARGIN_L, c1.cursor_y, label, font=fnt, size=sz, rgb=col)
        pw = approx_text_width(pnum, sz, fnt)
        c1.text_at(PAGE_W - MARGIN_R - pw, c1.cursor_y, pnum, font=fnt, size=sz, rgb=col)
        c1.cursor_y -= 17.5 if is_chap else 15.0
    c1.draw_header_footer("The Philosophy of Physics", 1, total_pages)
    canvases.append(c1)

    # Pages 2-12 structured content
    pages_spec = [
        # Page 2 (idx 1)
        (
            "Chapter 1: Computation & Physical Law",
            [
                ("h", "Chapter 1. Computation & Physical Law"),
                ("s", "1.1 Turing Machines and Physical Realizability"),
                (
                    "p",
                    "In 1936, Alan Turing formalized computation not as an abstract Platonic hierarchy, but as an "
                    "idealized mechanical agent reading and writing discrete symbols on an unbounded tape. Though framed "
                    "mathematically, Turing's model implicitly appealed to physics: finite state transitions, bounded "
                    "information density per unit volume, and local causal interactions.",
                ),
                (
                    "p",
                    "When we ask what functions can be computed in our universe, we are asking a question about physical "
                    "law. A computer is a physical system whose state evolution implements an isomorphism between input "
                    "encodings and output states. Consequently, the boundaries of computability depend on geometry, "
                    "thermodynamics, and quantum dynamics.",
                ),
                (
                    "q",
                    "\"Information is physical.\" -- Rolf Landauer (1991). Every logical bit corresponds to at least "
                    "two distinguishable physical microstates separated by a macroscopic energy barrier.",
                ),
                (
                    "p",
                    "Classical digital architectures encode bits in capacitor voltages or magnetic domains. Yet the "
                    "underlying substrate obeys continuous differential equations or unitary operator evolution. Reconciling "
                    "discrete symbolic logic with continuous dynamics requires understanding error correction, noise "
                    "margins, and attractor basins in dissipative physical systems.",
                ),
            ],
            None,
        ),
        # Page 3 (idx 2)
        (
            "Chapter 1: Computation & Physical Law",
            [
                ("s", "1.2 The Church-Turing-Deutsch Principle"),
                (
                    "p",
                    "The classical Church-Turing thesis asserts that any function effectively calculable by an algorithmic "
                    "procedure can be computed by a universal Turing machine. David Deutsch (1985) strengthened this "
                    "statement into a physical principle: every finitely realizable physical system can be perfectly "
                    "simulated by a universal model computing machine operating by finite means.",
                ),
                (
                    "p",
                    "Crucially, classical Turing machines fail to satisfy Deutsch's principle efficiently when simulating "
                    "quantum mechanics. Representing the entangled state of N spin-1/2 particles requires 2^N complex "
                    "amplitudes. A universal quantum computer, by contrast, reproduces the statistics of local quantum "
                    "observables using polynomial resources.",
                ),
                (
                    "p",
                    "Does nature permit hypercomputation -- the physical realization of uncomputable functions such as the "
                    "halting oracle? Proposals involving Malament-Hogarth spacetimes rely on infinite blueshift near "
                    "Cauchy horizons, where quantum gravitational instabilities and Planck-scale cutoffs likely destroy "
                    "the readout signal before computation completes.",
                ),
                (
                    "p",
                    "Thus, the Bekenstein bound -- stating that a region of radius R and energy E contains at most "
                    "S <= 2*pi*R*E / (hbar*c*ln 2) bits of entropy -- enforces finite state capacity on any bounded "
                    "laboratory experiment, grounding discrete computation in gravitational thermodynamics.",
                ),
            ],
            None,
        ),
        # Page 4 (idx 3)
        (
            "Chapter 1: Computation & Physical Law",
            [
                ("s", "1.3 Landauer's Principle & Thermodynamics of Information"),
                (
                    "p",
                    "Logical irreversibility carries an unavoidable physical cost. Whenever a many-to-one logical "
                    "operation such as resetting a single bit to zero is performed, phase space volume corresponding to "
                    "two possible initial states must be compressed into one. By Liouville's theorem, total Hamiltonian "
                    "phase space volume is conserved, so entropy must be expelled into the thermal environment.",
                ),
                (
                    "p",
                    "Landauer's bound states that erasing one bit of information in a thermal bath at temperature T "
                    "dissipates at least Q >= k_B * T * ln(2) joules of heat. At room temperature (300 K), this minimum "
                    "is roughly 2.87 x 10^-21 J -- modest individually, yet decisive for the resolution of Maxwell's demon.",
                ),
                (
                    "p",
                    "A demon sorting fast and slow molecules appears to violate the Second Law only if we ignore the "
                    "demon's memory register. Once the demon must reset its finite memory to operate cyclically, "
                    "Landauer erasure pays back the exact entropy reduction achieved during sorting.",
                ),
                (
                    "p",
                    "Reversible logic gates -- such as the Fredkin and Toffoli gates -- preserve bijection between inputs "
                    "and outputs and therefore face no fundamental thermodynamic lower bound per operation, provided "
                    "computations proceed quasi-statically.",
                ),
            ],
            None,
        ),
        # Page 5 (idx 4)
        (
            "Chapter 2: The Simulation Thesis",
            [
                ("h", "Chapter 2. The Simulation Thesis"),
                ("s", "2.1 Bostrom's Simulation Trilemma"),
                (
                    "p",
                    "Nick Bostrom's simulation argument (2003) applies anthropic reasoning and computational substrate "
                    "independence to argue that at least one of three propositions must hold: (1) human-level "
                    "civilizations almost always go extinct before achieving posthuman technological maturity; "
                    "(2) posthuman civilizations have virtually no interest in running ancestor simulations; or "
                    "(3) we are almost certainly living inside a computer simulation.",
                ),
                (
                    "p",
                    "Philosophically, the thesis assumes substrate independence: conscious experience arises from "
                    "functional information-processing patterns rather than carbon biochemistry specifically. If minds "
                    "can be instantiated in silicon or optical circuits, simulated observers vastly outnumber biological "
                    "ones whenever ancestor simulations are commonplace.",
                ),
                (
                    "p",
                    "Critics challenge both the anthropic reference class and the assumption that simulating an entire "
                    "observable biosphere is computationally tractable. Even a coarse-grained simulation must maintain "
                    "consistency across macroscopic observables whenever observers probe microscopic scales.",
                ),
            ],
            None,
        ),
        # Page 6 (idx 5)
        (
            "Chapter 2: The Simulation Thesis",
            [
                ("s", "2.2 Lattice Field Theory & Finite State Bounds"),
                (
                    "p",
                    "If physical reality were computed on a finite digital architecture, continuous symmetries such as "
                    "Lorentz invariance and rotational symmetry could only be approximate emergent features of an "
                    "underlying discrete lattice. In modern lattice quantum chromodynamics (QCD), physicists regularly "
                    "simulate quark-gluon dynamics on 4D hypercubic grids.",
                ),
                (
                    "p",
                    "On a discrete lattice of spacing a, momentum modes are restricted to a finite Brillouin zone. "
                    "High-energy particles approaching the lattice cutoff scale exhibit dispersion anomalies and preferred "
                    "directional axes aligned with the grid geometry.",
                ),
                (
                    "p",
                    "Astronomical observations of ultra-high-energy cosmic rays (above the Greisen-Zatsepin-Kuzmin "
                    "cutoff near 5 x 10^19 eV) and gamma-ray arrival times from distant blazars place stringent lower "
                    "bounds on any spatial discreteness scale, constraining simple hypercubic lattice artifacts well "
                    "below the femtometer and even approaching Planck-scale bounds for linear dispersion terms.",
                ),
            ],
            None,
        ),
        # Page 7 (idx 6)
        (
            "Chapter 2: The Simulation Thesis",
            [
                ("s", "2.3 Complexity Barriers and Empirical Signatures"),
                (
                    "p",
                    "A profound obstacle to literal universe-scale simulation is the quantum sign problem and exponential "
                    "Hilbert space growth. Simulating just 300 entangled qubits directly in classical memory requires "
                    "storing more complex numbers than there are baryons in the observable universe. Lazy evaluation "
                    "-- computing detail only when observed -- reduces cost for classical scenes, yet entangled quantum "
                    "interference depends globally on unmeasured paths.",
                ),
                (
                    "p",
                    "Moreover, non-abelian gauge theories with chiral fermions resist naive discretization due to the "
                    "Nielsen-Ninomiya fermion-doubling theorem. Any realistic simulator built on classical bits would "
                    "either require quantum hardware natively or face exponential slowdowns in strongly correlated regimes.",
                ),
                (
                    "p",
                    "Regardless of whether cosmic simulation is physically plausible, the hypothesis functions as a "
                    "fruitful epistemic lens: it forces physicists to quantify the algorithmic complexity of natural laws "
                    "and ask why our universe is governed by extraordinarily compact symmetry principles.",
                ),
            ],
            None,
        ),
        # Page 8 (idx 7)
        (
            "Chapter 3: Double Pendulums & Chaos",
            [
                ("h", "Chapter 3. Double Pendulums & Chaos"),
                ("s", "3.1 Hamiltonian Phase Space & Non-Integrability"),
                (
                    "p",
                    "A simple planar pendulum is integrable: energy conservation confines every trajectory to a smooth "
                    "closed curve in two-dimensional phase space (theta, p_theta). Attach a second rigid pendulum to the "
                    "bob of the first, however, and the four-dimensional phase space (theta_1, theta_2, p_1, p_2) loses "
                    "a second independent constant of motion.",
                ),
                (
                    "p",
                    "The Lagrangian L = T - V couples the two angular velocities through cosine(theta_1 - theta_2). At "
                    "low energies, trajectories remain quasi-periodic on invariant KAM tori. As total energy exceeds the "
                    "threshold for the outer arm to flip overhead, invariant tori break apart into chaotic seas.",
                ),
                (
                    "p",
                    "Crucially, the double pendulum is completely deterministic: no stochastic noise enters Hamilton's "
                    "equations. Yet determinism does not imply long-term predictability.",
                ),
            ],
            "pendulum",
        ),
        # Page 9 (idx 8)
        (
            "Chapter 3: Double Pendulums & Chaos",
            [
                ("s", "3.2 Lyapunov Exponents & Horizon of Predictability"),
                (
                    "p",
                    "Chaotic systems exhibit sensitive dependence on initial conditions: two trajectories separated "
                    "initially by an infinitesimal displacement |delta x(0)| diverge exponentially on average according "
                    "to |delta x(t)| ~ |delta x(0)| * exp(lambda * t), where lambda > 0 is the maximal Lyapunov exponent.",
                ),
                (
                    "p",
                    "Because any measurement or floating-point representation specifies initial angles to finite "
                    "precision epsilon, the predictability horizon scales only logarithmically with precision: "
                    "T_pred ~ (1 / lambda) * ln(Delta / epsilon). Even doubling the number of bits in a double-precision "
                    "simulation merely adds a fixed constant duration before trajectories decorrelate.",
                ),
                (
                    "p",
                    "Philosophically, deterministic chaos severs Laplace's equation between determinism and "
                    "epistemic certainty. In double pendulums, planetary three-body orbits, and fluid turbulence, the "
                    "microscopic equations are exact while macroscopic long-horizon forecasts become fundamentally "
                    "statistical.",
                ),
            ],
            None,
        ),
        # Page 10 (idx 9)
        (
            "Chapter 4: Quantum Mechanics",
            [
                ("h", "Chapter 4. Quantum Mechanics"),
                ("s", "4.1 Superposition, Born Rule & Wavefunction Realism"),
                (
                    "p",
                    "In standard quantum theory, the state of an isolated system is a unit vector |psi> in a complex "
                    "Hilbert space H, evolving deterministically under the Schrodinger equation i * hbar * d|psi>/dt = "
                    "H |psi>. When a projective measurement is performed in an observable basis {|a_k>}, outcomes occur "
                    "with Born probabilities P(a_k) = |<a_k | psi>|^2.",
                ),
                (
                    "p",
                    "This dual architecture raises the central ontological question of quantum philosophy: does |psi> "
                    "represent a real physical field living on high-dimensional 3N-dimensional configuration space "
                    "(wavefunction realism), or an incomplete catalog of an agent's information and beliefs (QBism and "
                    "epistemic interpretations)?",
                ),
                (
                    "p",
                    "The Pusey-Barrett-Rudolph (PBR) theorem demonstrates that under plausible preparation-independence "
                    "assumptions, distinct pure quantum states cannot correspond to overlapping distributions over an "
                    "underlying classical ontic state -- ruling out naive psi-epistemic hidden-variable models.",
                ),
            ],
            None,
        ),
        # Page 11 (idx 10)
        (
            "Chapter 4: Quantum Mechanics",
            [
                ("s", "4.2 Decoherence and the Emergence of Classicality"),
                (
                    "p",
                    "Why do macroscopic objects never appear in observable spatial superpositions like Schrodinger's cat? "
                    "Environment-induced decoherence supplies a quantitative dynamical mechanism. No macroscopic object "
                    "is isolated: ambient photons, air molecules, and thermal phonons continuously scatter off it.",
                ),
                (
                    "p",
                    "When a system interacts with an environment E, initially coherent superposition components "
                    "(|x_1> + |x_2>) become entangled with nearly orthogonal environmental states |E_1> and |E_2>. "
                    "Tracing out the unobserved environment yields a reduced density matrix rho_S whose off-diagonal "
                    "interference terms decay exponentially on timescales often shorter than 10^-20 seconds.",
                ),
                (
                    "p",
                    "Decoherence explains the suppression of interference and selects preferred pointer bases (einselection), "
                    "yet by itself it does not select a single definite outcome without additional interpretive structure "
                    "-- such as Everettian branching, Bohmian particle positions, or spontaneous collapse dynamics.",
                ),
            ],
            None,
        ),
        # Page 12 (idx 11)
        (
            "Chapter 4: Quantum Mechanics",
            [
                ("s", "4.3 Entanglement, Bell Inequalities & Locality"),
                (
                    "p",
                    "Consider two spacelike-separated observers, Alice and Bob, sharing a singlet pair "
                    "(|01> - |10>) / sqrt(2). Neither particle possesses an independent pure state prior to measurement; "
                    "only the joint system carries complete correlations.",
                ),
                (
                    "p",
                    "In 1964, John Stewart Bell proved that any theory satisfying local causality and statistical "
                    "independence obeys the Bell-CHSH inequality |S| <= 2. Quantum mechanics predicts |S| = 2 * sqrt(2) "
                    "~ 2.828 for optimal analyzer angles, and loophole-free photonic and atomic experiments decisively "
                    "confirm the quantum violation.",
                ),
                (
                    "p",
                    "Bell's theorem shows that quantum nonlocality is not an artifact of a specific formalism, but an "
                    "empirical constraint on nature itself. Any viable physical ontology must abandon local realism -- "
                    "either embracing nonlocal dynamical influences, non-separable holistic states, or radical "
                    "relativization of measurement outcomes.",
                ),
            ],
            None,
        ),
    ]

    for idx, (running_head, blocks, diagram) in enumerate(pages_spec, start=2):
        c = PageCanvas()
        c.cursor_y = PAGE_H - MARGIN_T - 8.0
        for kind, text in blocks:
            if kind == "h":
                c.draw_heading(text, size=18.0, font="/F5", rgb=(0.07, 0.12, 0.24), space_after=6.0)
                c.draw_rule(width=0.9, rgb=(0.22, 0.34, 0.56))
                c.cursor_y -= 16.0
            elif kind == "s":
                c.draw_heading(text, size=13.0, font="/F5", rgb=(0.14, 0.22, 0.38), space_before=4.0, space_after=6.0)
            elif kind == "q":
                c.draw_rule(x0=MARGIN_L + 8, x1=MARGIN_L + 8, y=c.cursor_y + 10, width=2.0)
                c.draw_paragraph(
                    text,
                    font="/F3",
                    size=10.5,
                    leading=15.0,
                    x=MARGIN_L + 16.0,
                    max_w=CONTENT_W - 24.0,
                    rgb=(0.22, 0.25, 0.32),
                    space_after=10.0,
                )
            else:
                c.draw_paragraph(text, font="/F1", size=11.0, leading=16.5, space_after=10.0)

        if diagram == "pendulum":
            # Draw clean double pendulum vector diagram below the text
            cx, cy = PAGE_W * 0.5, 290.0
            x1, y1 = cx + 52.0, cy - 82.0
            x2, y2 = x1 + 66.0, y1 - 58.0
            c.ops.append("q")
            # Box frame
            c.ops.append(f"0.96 0.97 0.99 rg 0.78 0.82 0.88 RG 0.8 w {MARGIN_L + 60:.1f} 115 348 205 re B")
            # Pivot bar & dashed vertical
            c.ops.append(f"0.45 0.50 0.58 RG 1.2 w {cx - 35:.1f} {cy:.1f} m {cx + 35:.1f} {cy:.1f} l S")
            c.ops.append(f"[3 3] 0 d 0.65 0.68 0.74 RG 0.8 w {cx:.1f} {cy:.1f} m {cx:.1f} {cy - 150:.1f} l S [] 0 d")
            # Rods
            c.ops.append(f"0.12 0.22 0.42 RG 2.2 w {cx:.1f} {cy:.1f} m {x1:.1f} {y1:.1f} l {x2:.1f} {y2:.1f} l S")
            # Pivot and masses (circles approximated via cubic Beziers)
            for px, py, rad, col in [
                (cx, cy, 4.0, "0.20 0.24 0.30"),
                (x1, y1, 8.5, "0.14 0.38 0.72"),
                (x2, y2, 8.5, "0.78 0.24 0.22"),
            ]:
                k = rad * 0.5523
                c.ops.append(
                    f"{col} rg {px + rad:.2f} {py:.2f} m "
                    f"{px + rad:.2f} {py + k:.2f} {px + k:.2f} {py + rad:.2f} {px:.2f} {py + rad:.2f} c "
                    f"{px - k:.2f} {py + rad:.2f} {px - rad:.2f} {py + k:.2f} {px - rad:.2f} {py:.2f} c "
                    f"{px - rad:.2f} {py - k:.2f} {px - k:.2f} {py - rad:.2f} {px:.2f} {py - rad:.2f} c "
                    f"{px + k:.2f} {py - rad:.2f} {px + rad:.2f} {py - k:.2f} {px + rad:.2f} {py:.2f} c f"
                )
            c.ops.append("Q")
            c.text_at(x1 + 14, y1 + 4, "m1, L1, theta_1", font="/F4", size=9.0, rgb=(0.14, 0.30, 0.58))
            c.text_at(x2 + 12, y2 - 4, "m2, L2, theta_2", font="/F4", size=9.0, rgb=(0.68, 0.20, 0.18))
            c.text_at(
                MARGIN_L + 84,
                126.0,
                "Figure 3.1: Coupled double pendulum configuration space (4D phase space).",
                font="/F3",
                size=9.5,
                rgb=(0.30, 0.34, 0.40),
            )

        c.draw_header_footer(running_head, idx, total_pages)
        canvases.append(c)

    page_ids: List[int] = []
    for c in canvases:
        stream_id = pdf.add_stream_obj(c.to_bytes())
        pid = pdf.add_obj(
            f"<< /Type /Page /Parent {pages_id} 0 R /MediaBox [0 0 {PAGE_W:.0f} {PAGE_H:.0f}] "
            f"/Resources {res_id} 0 R /Contents {stream_id} 0 R >>"
        )
        page_ids.append(pid)

    kids = " ".join(f"{pid} 0 R" for pid in page_ids)
    pdf.set_obj(pages_id, f"<< /Type /Pages /Kids [ {kids} ] /Count {len(page_ids)} >>")

    outline_tree = [
        ("Title & Contents", 0, []),
        (
            "Chapter 1. Computation & Physical Law",
            1,
            [
                ("1.1 Turing Machines and Physical Realizability", 1),
                ("1.2 The Church-Turing-Deutsch Principle", 2),
                ("1.3 Landauer's Principle & Thermodynamics", 3),
            ],
        ),
        (
            "Chapter 2. The Simulation Thesis",
            4,
            [
                ("2.1 Bostrom's Simulation Trilemma", 4),
                ("2.2 Lattice Field Theory & Finite State Bounds", 5),
                ("2.3 Complexity Barriers & Empirical Signatures", 6),
            ],
        ),
        (
            "Chapter 3. Double Pendulums & Chaos",
            7,
            [
                ("3.1 Hamiltonian Phase Space & Non-Integrability", 7),
                ("3.2 Lyapunov Exponents & Predictability Horizon", 8),
            ],
        ),
        (
            "Chapter 4. Quantum Mechanics",
            9,
            [
                ("4.1 Superposition, Born Rule & Wavefunction Realism", 9),
                ("4.2 Decoherence and Emergence of Classicality", 10),
                ("4.3 Entanglement, Bell Inequalities & Locality", 11),
            ],
        ),
    ]
    outlines_id = build_outlines(pdf, outline_tree, page_ids)
    catalog_id = pdf.add_obj(
        f"<< /Type /Catalog /Pages {pages_id} 0 R /Outlines {outlines_id} 0 R /PageMode /UseOutlines >>"
    )
    info_id = pdf.add_obj(
        "<< /Title (The Philosophy of Physics) /Author (BestPDF Sample Press) /Creator (BestPDF make_sample_pdf.py) >>"
    )

    out_path.write_bytes(pdf.build(catalog_id, info_id))


def make_highlight_annot(
    boxes: List[Tuple[float, float, float, float]],
    author: str,
    contents: str,
    color: Tuple[float, float, float],
) -> str:
    """Create PDF /Highlight annotation dictionary from line bounding boxes."""
    x0 = min(b[0] for b in boxes) - 2.0
    y0 = min(b[1] for b in boxes) - 1.5
    x1 = max(b[2] for b in boxes) + 2.0
    y1 = max(b[3] for b in boxes) + 1.5
    quads: List[str] = []
    for bx0, by0, bx1, by1 in boxes:
        # QuadPoints: top-left, top-right, bottom-left, bottom-right
        quads.append(
            f"{bx0 - 1:.2f} {by1 + 1:.2f} {bx1 + 1:.2f} {by1 + 1:.2f} "
            f"{bx0 - 1:.2f} {by0 - 1:.2f} {bx1 + 1:.2f} {by0 - 1:.2f}"
        )
    r, g, b = color
    return (
        f"<< /Type /Annot /Subtype /Highlight "
        f"/Rect [{x0:.2f} {y0:.2f} {x1:.2f} {y1:.2f}] "
        f"/QuadPoints [{' '.join(quads)}] "
        f"/C [{r:.3f} {g:.3f} {b:.3f}] "
        f"/T ({pdf_escape(author)}) "
        f"/Contents ({pdf_escape(contents)}) "
        f"/M (D:20261217103000Z) /F 4 >>"
    )


def make_sticky_annot(
    x: float,
    y: float,
    author: str,
    contents: str,
    color: Tuple[float, float, float] = (1.0, 0.86, 0.22),
) -> str:
    """Create PDF /Text sticky-note annotation dictionary."""
    r, g, b = color
    return (
        f"<< /Type /Annot /Subtype /Text "
        f"/Rect [{x:.2f} {y:.2f} {x + 20.0:.2f} {y + 20.0:.2f}] "
        f"/C [{r:.3f} {g:.3f} {b:.3f}] "
        f"/Name /Comment /Open false "
        f"/T ({pdf_escape(author)}) "
        f"/Contents ({pdf_escape(contents)}) "
        f"/M (D:20261217103000Z) /F 4 >>"
    )


def generate_why_the_sky_is_blue_review(out_path: Path) -> None:
    """Create 4-page draft manuscript with embedded /Highlight and /Text /Annots."""
    pdf = PdfBuilder()
    res_id = pdf.add_standard_fonts()
    pages_id = pdf.reserve_id()
    total_pages = 4

    yellow = (1.00, 0.92, 0.23)
    green = (0.42, 0.88, 0.46)
    note_amber = (1.00, 0.84, 0.20)
    note_mint = (0.48, 0.86, 0.56)

    page_annots_specs: List[List[str]] = [[] for _ in range(total_pages)]
    canvases: List[PageCanvas] = []

    # ---------------- Page 1 ----------------
    c1 = PageCanvas()
    c1.cursor_y = 708.0
    c1.text_at(MARGIN_L, c1.cursor_y, "MANUSCRIPT DRAFT -- PEER REVIEW COPY", font="/F5", size=8.5, rgb=(0.55, 0.25, 0.20))
    c1.cursor_y -= 24.0
    c1.draw_heading(
        "Why the Sky Is Blue: Rayleigh Scattering, Chromatic",
        size=16.5,
        font="/F2",
        rgb=(0.08, 0.10, 0.14),
        space_before=0.0,
        space_after=2.0,
    )
    c1.draw_heading(
        "Adaptation, and Atmospheric Radiative Transfer",
        size=16.5,
        font="/F2",
        rgb=(0.08, 0.10, 0.14),
        space_before=0.0,
        space_after=8.0,
    )
    c1.text_at(MARGIN_L, c1.cursor_y, "E. Vance, M. Lindqvist -- Department of Atmospheric Physics", font="/F3", size=10.5, rgb=(0.28, 0.30, 0.36))
    c1.cursor_y -= 18.0
    c1.draw_rule(width=0.8, rgb=(0.70, 0.72, 0.78))
    c1.cursor_y -= 18.0

    c1.draw_heading("Abstract", size=12.0, font="/F5", space_before=0.0, space_after=6.0)
    c1.draw_paragraph(
        "Daytime skylight presents an interplay between elastic dipole scattering by atmospheric nitrogen and oxygen "
        "molecules, the spectral distribution of solar radiation, and the trichromatic response of human retinal cones. "
        "We review the physical cross-sections governing short-wavelength scattering and reconcile why the zenith sky "
        "appears azure blue rather than violet.",
        font="/F1",
        size=10.5,
        leading=15.0,
        space_after=12.0,
    )

    c1.draw_heading("1. Introduction", size=13.0, font="/F5", space_before=2.0, space_after=6.0)
    opening_boxes = c1.draw_paragraph(
        "Since antiquity, every curious observer has wondered why the daytime sky glows a vivid cerulean rather "
        "than violet or pitch black.",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=8.0,
    )
    page_annots_specs[0].append(
        make_highlight_annot(
            opening_boxes,
            author="Reviewer 2",
            contents="Drop this opening. A review should not assume it.",
            color=yellow,
        )
    )

    tyndall_boxes = c1.draw_paragraph(
        "John Tyndall demonstrated in 1869 that finely suspended colloidal particles scatter short-wavelength blue "
        "light far more strongly than red light, producing polarized blue illumination perpendicular to the beam. "
        "Shortly thereafter, Lord Rayleigh showed that suspended dust is unnecessary: clean air molecules themselves "
        "act as oscillating electric dipoles excited by incident sunlight.",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=10.0,
    )
    page_annots_specs[0].append(
        make_highlight_annot(
            tyndall_boxes[:2],
            author="Editor",
            contents="Good historical framing here; keep the Tyndall 1869 citation.",
            color=green,
        )
    )

    sticky_y1 = c1.cursor_y + 18.0
    c1.draw_paragraph(
        "A complete explanation of skylight color requires combining three ingredients: (i) the Rayleigh differential "
        "scattering cross-section, (ii) the solar photospheric spectrum attenuated by ozone Chappuis and Huggins "
        "bands, and (iii) human cone fundamentals (S, M, L) integrated over the scattered radiance spectrum.",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=10.0,
    )
    page_annots_specs[0].append(
        make_sticky_annot(
            PAGE_W - MARGIN_R + 10.0,
            sticky_y1,
            author="Reviewer 2",
            contents="Clarify the distinction between Rayleigh scattering cross-section and solar spectral irradiance early in Section 1.",
            color=note_amber,
        )
    )
    c1.draw_header_footer("Draft Manuscript -- Why the Sky Is Blue", 1, total_pages)
    canvases.append(c1)

    # ---------------- Page 2 ----------------
    c2 = PageCanvas()
    c2.cursor_y = PAGE_H - MARGIN_T - 8.0
    c2.draw_heading("2. Dipole Scattering & Wavelength Scaling", size=13.0, font="/F5", space_after=6.0)
    c2.draw_paragraph(
        "When an electromagnetic wave of wavelength lambda and electric field E_0 encounters a non-absorbing molecule "
        "of polarizability alpha, it induces an oscillating dipole moment p = alpha * E_0 cos(omega * t). By Larmor's "
        "radiation formula, the total power radiated by an accelerating dipole scales as the fourth power of frequency.",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=10.0,
    )
    eq_boxes = c2.draw_paragraph(
        "Eq. (1):  sigma_R(lambda) = (8 * pi^3 / 3) * ((n^2 - 1)^2 / (N^2 * lambda^4)) * F_K",
        font="/F6",
        size=9.5,
        leading=14.5,
        x=MARGIN_L + 16.0,
        max_w=CONTENT_W - 24.0,
        space_after=10.0,
    )
    page_annots_specs[1].append(
        make_highlight_annot(
            eq_boxes,
            author="Reviewer 2",
            contents="State explicitly that Eq. (1) assumes particle radius r << lambda (size parameter x = 2*pi*r/lambda << 1) and include the King depolarization factor F_K.",
            color=yellow,
        )
    )

    c2.draw_paragraph(
        "Because scattering efficiency varies inversely as lambda^4, violet light at 410 nm scatters roughly 7.6 times "
        "more strongly per molecule than red light at 680 nm, and blue light at 470 nm scatters roughly 4.4 times "
        "more strongly than red light.",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=12.0,
    )

    # Small schematic comparing Rayleigh lambda^-4 vs flat aerosol curve
    gx0, gy0, gw, gh = MARGIN_L + 36.0, 260.0, 396.0, 145.0
    c2.ops.append("q")
    c2.ops.append(f"0.97 0.98 1.00 rg 0.78 0.82 0.88 RG 0.8 w {gx0:.1f} {gy0:.1f} {gw:.1f} {gh:.1f} re B")
    # Axes
    c2.ops.append(f"0.25 0.28 0.34 RG 1.0 w {gx0 + 36:.1f} {gy0 + 24:.1f} m {gx0 + 36:.1f} {gy0 + gh - 16:.1f} l S")
    c2.ops.append(f"0.25 0.28 0.34 RG 1.0 w {gx0 + 36:.1f} {gy0 + 24:.1f} m {gx0 + gw - 18:.1f} {gy0 + 24:.1f} l S")
    # Rayleigh curve (steep decay from 400nm to 700nm)
    pts = []
    for k in range(25):
        t = k / 24.0
        lam = 400.0 + 300.0 * t
        rel = (400.0 / lam) ** 4
        px = gx0 + 42.0 + t * (gw - 68.0)
        py = gy0 + 26.0 + rel * (gh - 52.0)
        pts.append((px, py))
    path_str = f"{pts[0][0]:.2f} {pts[0][1]:.2f} m " + " ".join(f"{px:.2f} {py:.2f} l" for px, py in pts[1:])
    c2.ops.append(f"0.14 0.36 0.78 RG 2.0 w {path_str} S")
    # Mie curve (much flatter)
    c2.ops.append(f"[4 3] 0 d 0.75 0.32 0.22 RG 1.4 w {gx0 + 42:.1f} {gy0 + 62:.1f} m {gx0 + gw - 26:.1f} {gy0 + 44:.1f} l S [] 0 d")
    c2.ops.append("Q")
    c2.text_at(gx0 + 115, gy0 + gh - 26, "Rayleigh (~ lambda^-4)", font="/F4", size=8.5, rgb=(0.14, 0.36, 0.78))
    c2.text_at(gx0 + 245, gy0 + 52, "Mie aerosol (r ~ lambda)", font="/F4", size=8.5, rgb=(0.75, 0.32, 0.22))
    c2.text_at(gx0 + 150, gy0 + 8, "Wavelength lambda (400 nm -> 700 nm)", font="/F4", size=8.5, rgb=(0.30, 0.32, 0.38))

    page_annots_specs[1].append(
        make_sticky_annot(
            PAGE_W - MARGIN_R + 10.0,
            gy0 + gh - 30.0,
            author="Editor",
            contents="Nice addition! Consider labeling the vertical axis explicitly as Normalized Scattering Cross-Section.",
            color=note_mint,
        )
    )
    c2.draw_header_footer("Draft Manuscript -- Why the Sky Is Blue", 2, total_pages)
    canvases.append(c2)

    # ---------------- Page 3 ----------------
    c3 = PageCanvas()
    c3.cursor_y = PAGE_H - MARGIN_T - 8.0
    c3.draw_heading("3. Why Not Violet? Solar Spectrum & Cone Vision", size=13.0, font="/F5", space_after=6.0)
    c3.draw_paragraph(
        "A common misconception asserts that sky radiance peaks in the blue band. In fact, multiplying the Planck "
        "spectrum of the 5,772 K solar photosphere by lambda^-4 yields a scattered zenith spectrum whose physical "
        "spectral irradiance peaks in the violet near 410 nm, even after modest ozone absorption.",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=10.0,
    )
    cone_boxes = c3.draw_paragraph(
        "The sky appears blue rather than violet because of human trichromatic color vision. Short-wavelength (S) cones "
        "peak near 445 nm, medium-wavelength (M) cones near 535 nm, and long-wavelength (L) cones near 575 nm. "
        "Violet photons stimulate S cones almost exclusively, whereas the broad skylight spectrum stimulates S strongly "
        "alongside substantial M and weaker L excitation -- matching the chromaticity of white diluted with 475 nm blue.",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=10.0,
    )
    page_annots_specs[2].append(
        make_highlight_annot(
            cone_boxes[:3],
            author="Editor",
            contents="Very clear explanation of why violet scatterers appear sky blue to trichromatic human vision.",
            color=green,
        )
    )
    page_annots_specs[2].append(
        make_sticky_annot(
            PAGE_W - MARGIN_R + 10.0,
            cone_boxes[0][1],
            author="Reviewer 2",
            contents="Cite Stockman & Sharpe (2000) or CIE 1931 standard observer curves when quoting S/M/L cone peak wavelengths.",
            color=note_amber,
        )
    )

    c3.draw_paragraph(
        "At twilight and near the horizon, sunlight traverses a much longer air mass (proportional to sec(theta_z)). "
        "Short wavelengths are extinguished along the direct path by exp(-tau_R * sec(theta_z)), shifting transmitted "
        "light toward amber and crimson while overhead twilight remains deep cobalt due to Chappuis-band ozone absorption.",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=10.0,
    )
    c3.draw_header_footer("Draft Manuscript -- Why the Sky Is Blue", 3, total_pages)
    canvases.append(c3)

    # ---------------- Page 4 ----------------
    c4 = PageCanvas()
    c4.cursor_y = PAGE_H - MARGIN_T - 8.0
    c4.draw_heading("4. Optical Depth & Conclusion", size=13.0, font="/F5", space_after=6.0)
    tau_y = c4.cursor_y
    c4.draw_paragraph(
        "Integrating the molecular number density N(z) over a hydrostatic atmospheric column gives the vertical "
        "Rayleigh optical depth at sea level:",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=8.0,
    )
    c4.draw_paragraph(
        "Eq. (4):  tau_R(lambda) = 0.008569 * lambda_um^-4 * (1 + 0.0113 * lambda_um^-2)",
        font="/F6",
        size=9.5,
        leading=14.5,
        x=MARGIN_L + 16.0,
        max_w=CONTENT_W - 24.0,
        space_after=12.0,
    )
    page_annots_specs[3].append(
        make_sticky_annot(
            PAGE_W - MARGIN_R + 10.0,
            tau_y - 36.0,
            author="Reviewer 2",
            contents="Minor: specify that lambda_um is wavelength in micrometers and cite Hansen & Travis (1974) for Eq. (4).",
            color=note_amber,
        )
    )

    concl_boxes = c4.draw_paragraph(
        "In summary, the cerulean color of a clear daytime sky emerges from two distinct physical pillars: elastic "
        "Rayleigh dipole scattering favoring short wavelengths as lambda^-4, and human cone-opponent processing that "
        "maps the resulting broad short-wavelength spectrum onto blue plus white.",
        font="/F1",
        size=11.0,
        leading=16.5,
        space_after=16.0,
    )
    page_annots_specs[3].append(
        make_highlight_annot(
            concl_boxes,
            author="Editor",
            contents="Decision: Minor Revision. Strong conclusion; address Reviewer 2's opening remark and Eq. (1)/(4) clarifications.",
            color=green,
        )
    )

    c4.draw_heading("References", size=12.0, font="/F5", space_before=4.0, space_after=6.0)
    refs = [
        "[1] Rayleigh, Lord (1871). On the light from the sky, its polarization and colour. Phil. Mag. 41, 107-120.",
        "[2] Bohren, C. F., & Clothiaux, E. E. (2006). Fundamentals of Atmospheric Radiation. Wiley-VCH.",
        "[3] Smith, G. S. (2005). Human color vision and the unsaturated blue color of the daytime sky. Am. J. Phys. 73.",
    ]
    for r in refs:
        c4.draw_paragraph(r, font="/F1", size=9.5, leading=13.5, space_after=4.0)

    c4.draw_header_footer("Draft Manuscript -- Why the Sky Is Blue", 4, total_pages)
    canvases.append(c4)

    page_ids: List[int] = []
    for p_idx, c in enumerate(canvases):
        annot_ids = [pdf.add_obj(spec) for spec in page_annots_specs[p_idx]]
        stream_id = pdf.add_stream_obj(c.to_bytes())
        annots_entry = f" /Annots [ {' '.join(f'{aid} 0 R' for aid in annot_ids)} ]" if annot_ids else ""
        pid = pdf.add_obj(
            f"<< /Type /Page /Parent {pages_id} 0 R /MediaBox [0 0 {PAGE_W:.0f} {PAGE_H:.0f}] "
            f"/Resources {res_id} 0 R /Contents {stream_id} 0 R{annots_entry} >>"
        )
        page_ids.append(pid)

    kids = " ".join(f"{pid} 0 R" for pid in page_ids)
    pdf.set_obj(pages_id, f"<< /Type /Pages /Kids [ {kids} ] /Count {len(page_ids)} >>")

    outline_tree = [
        ("Abstract & 1. Introduction", 0, []),
        ("2. Dipole Scattering & Wavelength Scaling", 1, []),
        ("3. Solar Spectrum & Cone Vision", 2, []),
        ("4. Optical Depth, Conclusion & References", 3, []),
    ]
    outlines_id = build_outlines(pdf, outline_tree, page_ids)
    catalog_id = pdf.add_obj(
        f"<< /Type /Catalog /Pages {pages_id} 0 R /Outlines {outlines_id} 0 R /PageMode /UseOutlines >>"
    )
    info_id = pdf.add_obj(
        "<< /Title (Why the Sky Is Blue -- Peer Review Draft) /Author (E. Vance, M. Lindqvist) /Creator (BestPDF make_sample_pdf.py) >>"
    )
    out_path.write_bytes(pdf.build(catalog_id, info_id))


def main() -> None:
    samples_dir = Path(__file__).resolve().parent / "samples"
    samples_dir.mkdir(parents=True, exist_ok=True)

    p1 = samples_dir / "philosophy_of_physics_sample.pdf"
    p2 = samples_dir / "why_the_sky_is_blue_review.pdf"

    generate_philosophy_of_physics(p1)
    generate_why_the_sky_is_blue_review(p2)

    print(f"Generated {p1} ({p1.stat().st_size} bytes)")
    print(f"Generated {p2} ({p2.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
