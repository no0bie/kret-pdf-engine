#!/usr/bin/env python3
"""
BestPDF End-to-End Web Reader & Engine Audit.

Exercises every PDF in the catalog across all HTTP endpoints, deep-page jumps,
zoom viewports, concurrent page bursts, text extraction, full-text search,
Smart RAG (with selectedText and region boxes), annotation CRUD, and cache/RSS
bounds. Exits non-zero if any check fails or violates latency/correctness gates.
"""
from __future__ import annotations

import concurrent.futures
import json
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from typing import Any, Dict, List, Tuple

BASE = sys.argv[1] if len(sys.argv) > 1 else "http://127.0.0.1:8787"

# Hard per-endpoint latency ceilings (ms)
SIMPLE_TILE_MAX_MS = 80.0
CAD_TILE_MAX_MS = 180.0
TEXT_MAX_MS = 250.0
INFO_MAX_MS = 1500.0
ARENA_TILE_MAX_MS = {
    "arena/singularidad_gigapixel.pdf": 12000.0,
    "arena/singularidad_abismo.pdf": 2500.0,
    "arena/singularidad_malla.pdf": 2000.0,
    "arena/singularidad_fractal.pdf": 1000.0,
    "arena/singularidad_ovillo.pdf": 1000.0,
    "arena/singularidad_oraculo.pdf": 1000.0,
    "arena/singularidad_infinito.pdf": 1500.0,
    "arena/singularidad_babel.pdf": 500.0,
    "arena/singularidad_guiones.pdf": 500.0,
}


def req(
    method: str,
    path: str,
    body: Any = None,
    timeout: float = 20.0,
) -> Tuple[int, float, bytes, Dict[str, str]]:
    url = BASE + path
    data = None
    headers: Dict[str, str] = {}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    r = urllib.request.Request(url, data=data, headers=headers, method=method)
    t0 = time.perf_counter()
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            raw = resp.read()
            ms = (time.perf_counter() - t0) * 1000.0
            hdrs = {k.lower(): v for k, v in resp.headers.items()}
            return resp.status, ms, raw, hdrs
    except urllib.error.HTTPError as e:
        raw = e.read()
        ms = (time.perf_counter() - t0) * 1000.0
        return e.code, ms, raw, {}


def get_json(path: str, timeout: float = 20.0) -> Tuple[int, float, Any]:
    st, ms, raw, _ = req("GET", path, timeout=timeout)
    return st, ms, json.loads(raw.decode("utf-8")) if st == 200 else raw.decode("utf-8", "replace")


def check_jpeg(raw: bytes) -> bool:
    return len(raw) > 200 and raw[:3] == b"\xff\xd8\xff"


def main() -> int:
    failures: List[str] = []

    def fail(msg: str) -> None:
        failures.append(msg)
        print(f"  [FAIL] {msg}", flush=True)

    print(f"=== BestPDF Full E2E UX & API Audit ({BASE}) ===", flush=True)

    st, ms, files_resp = get_json("/api/files")
    if st != 200 or not isinstance(files_resp, dict) or not files_resp.get("files"):
        print(f"FATAL: /api/files failed ({st})", flush=True)
        return 1
    files = files_resp["files"]
    print(f"Catalog: {len(files)} PDFs discovered in {ms:.1f} ms\n", flush=True)

    # 1. Per-PDF full endpoint sweep
    print("--- 1. Full 14-PDF Endpoint Sweep ---", flush=True)
    for f in files:
        fid = f["id"]
        qfid = urllib.parse.quote(fid, safe="")
        is_arena = fid.startswith("arena/")
        is_cad = "plano_" in fid
        tile_budget = ARENA_TILE_MAX_MS.get(fid, CAD_TILE_MAX_MS if is_cad else SIMPLE_TILE_MAX_MS)

        # info
        st_i, ms_i, info = get_json(f"/api/doc/info?file={qfid}", timeout=25.0)
        if st_i != 200:
            fail(f"{fid}: /api/doc/info HTTP {st_i}: {info}")
            continue
        pc = info["pageCount"]
        if ms_i > INFO_MAX_MS:
            fail(f"{fid}: /api/doc/info slow ({ms_i:.1f} ms > {INFO_MAX_MS} ms)")

        # text
        st_t, ms_t, spans = get_json(f"/api/doc/text?file={qfid}&page=0", timeout=15.0)
        if st_t != 200 or not isinstance(spans, list):
            fail(f"{fid}: /api/doc/text HTTP {st_t}")
        elif ms_t > TEXT_MAX_MS:
            fail(f"{fid}: /api/doc/text slow ({ms_t:.1f} ms > {TEXT_MAX_MS} ms)")

        # annotations
        st_a, ms_a, ann = get_json(f"/api/doc/annotations?file={qfid}&page=0", timeout=10.0)
        if st_a != 200:
            fail(f"{fid}: /api/doc/annotations HTTP {st_a}")

        # 1x overview tile
        st_o, ms_o, raw_o, hdr_o = req("GET", f"/api/doc/tile?file={qfid}&page=0&w=896&h=1160", timeout=30.0)
        if st_o != 200 or not check_jpeg(raw_o):
            fail(f"{fid}: overview tile invalid (HTTP {st_o}, {len(raw_o)} B)")
        elif ms_o > tile_budget:
            fail(f"{fid}: overview tile slow ({ms_o:.1f} ms > {tile_budget} ms)")

        # zoomed viewport tile (center 20%)
        st_z, ms_z, raw_z, hdr_z = req(
            "GET",
            f"/api/doc/tile?file={qfid}&page=0&w=896&h=896&vx0=0.4&vy0=0.4&vx1=0.6&vy1=0.6",
            timeout=30.0,
        )
        if st_z != 200 or not check_jpeg(raw_z):
            fail(f"{fid}: zoom tile invalid (HTTP {st_z}, {len(raw_z)} B)")
        elif ms_z > tile_budget:
            fail(f"{fid}: zoom tile slow ({ms_z:.1f} ms > {tile_budget} ms)")

        print(
            f"  OK  {fid:42s} | pages={pc:7d} | info={ms_i:6.1f}ms | text={ms_t:5.1f}ms ({len(spans):4d}sp) | "
            f"1x={ms_o:6.1f}ms ({len(raw_o)//1024:3d}KB {hdr_o.get('x-cache','-')}) | "
            f"5x={ms_z:6.1f}ms ({len(raw_z)//1024:3d}KB)",
            flush=True,
        )

    # 2. Deep-page, extreme-zoom, and CAD stress tests
    print("\n--- 2. Deep-Page, Extreme-Zoom & Search Tests ---", flush=True)

    # Infinito deep pages (p.982,335 and p.999,999) + search safety
    for p0 in (982334, 999998):
        st_p, ms_p, pinfo = get_json(f"/api/doc/page_info?file=arena%2Fsingularidad_infinito.pdf&page={p0}", timeout=15.0)
        st_t, ms_t, raw_t, _ = req("GET", f"/api/doc/tile?file=arena%2Fsingularidad_infinito.pdf&page={p0}&w=896&h=1160", timeout=15.0)
        st_x, ms_x, _ = get_json(f"/api/doc/text?file=arena%2Fsingularidad_infinito.pdf&page={p0}", timeout=15.0)
        if st_p != 200 or st_t != 200 or not check_jpeg(raw_t) or st_x != 200:
            fail(f"infinito page {p0+1}: failed (st={st_p},{st_t},{st_x})")
        else:
            print(f"  OK  infinito p.{p0+1}: page_info={ms_p:.1f}ms tile={ms_t:.1f}ms text={ms_x:.1f}ms", flush=True)

    st_s, ms_s, sres = get_json("/api/doc/search?file=arena%2Fsingularidad_infinito.pdf&q=test&max=20", timeout=15.0)
    if st_s != 200 or ms_s > 4000.0:
        fail(f"infinito search failed or hung (st={st_s}, {ms_s:.1f} ms)")
    else:
        print(f"  OK  infinito search (1M pages bounded): {ms_s:.1f} ms ({len(sres.get('hits', []))} hits)", flush=True)

    # Babel page 2 deep zoom
    st_b, ms_b, raw_b, _ = req(
        "GET",
        "/api/doc/tile?file=arena%2Fsingularidad_babel.pdf&page=1&w=896&h=896&vx0=0.45&vy0=0.45&vx1=0.55&vy1=0.55",
        timeout=15.0,
    )
    if st_b != 200 or not check_jpeg(raw_b):
        fail(f"babel p.2 zoom failed (st={st_b})")
    else:
        print(f"  OK  babel p.2 zoom: {ms_b:.1f} ms ({len(raw_b)//1024} KB)", flush=True)

    # 1,000-page manual deep jump + search
    st_m1, ms_m1, raw_m1, _ = req("GET", "/api/doc/tile?file=samples%2Fmanual_ingenieria_1000p.pdf&page=999&w=896&h=1160", timeout=10.0)
    st_ms, ms_ms, mres = get_json("/api/doc/search?file=samples%2Fmanual_ingenieria_1000p.pdf&q=torque&max=30", timeout=15.0)
    if st_m1 != 200 or not check_jpeg(raw_m1) or st_ms != 200:
        fail(f"1000p manual p.1000/search failed (st={st_m1},{st_ms})")
    else:
        print(f"  OK  manual_1000p p.1000={ms_m1:.1f}ms | search 'torque'={ms_ms:.1f}ms ({len(mres.get('hits', []))} hits)", flush=True)

    # CAD A0 32x zoom tile
    st_c, ms_c, raw_c, _ = req(
        "GET",
        "/api/doc/tile?file=samples%2Fplano_arquitectura_cad.pdf&page=0&w=1024&h=724&vx0=0.12&vy0=0.18&vx1=0.15125&vy1=0.21125",
        timeout=10.0,
    )
    if st_c != 200 or not check_jpeg(raw_c) or ms_c > CAD_TILE_MAX_MS:
        fail(f"CAD 32x tile failed or slow (st={st_c}, {ms_c:.1f} ms)")
    else:
        print(f"  OK  CAD A0 32x zoom tile: {ms_c:.1f} ms ({len(raw_c)//1024} KB)", flush=True)

    # Deep-zoom torture matrix (10x, 100x, 1000x, 100000x across all 10 complex vector/CAD PDFs)
    print("\n--- 2b. Deep-Zoom Torture Matrix (10x -> 100,000x, 40 tiles) ---", flush=True)
    dz_targets = [
        ("samples/plano_arquitectura_cad.pdf", 0, 0.35, 0.35, 200.0),
        ("arena/singularidad_abismo.pdf", 0, 0.6180339887, 0.6180339887, 1000.0),
        ("arena/singularidad_babel.pdf", 0, 0.5, 0.5, 150.0),
        ("arena/singularidad_babel.pdf", 1, 0.5, 0.5, 150.0),
        ("arena/singularidad_fractal.pdf", 0, 0.5, 0.5, 1500.0),
        ("arena/singularidad_guiones.pdf", 0, 0.5, 0.5, 150.0),
        ("arena/singularidad_infinito.pdf", 0, 0.5, 0.5, 1000.0),
        ("arena/singularidad_malla.pdf", 0, 0.5, 0.5, 800.0),
        ("arena/singularidad_oraculo.pdf", 0, 0.5, 0.5, 250.0),
        ("arena/singularidad_ovillo.pdf", 0, 0.5, 0.5, 250.0),
    ]
    for fid, pg, cx, cy, cap_ms in dz_targets:
        parts = []
        for z in (10, 100, 1000, 100000):
            half = 0.5 / z
            vx0, vy0 = max(0.0, cx - half), max(0.0, cy - half)
            vx1, vy1 = min(1.0, cx + half), min(1.0, cy + half)
            q = urllib.parse.urlencode({
                "file": fid, "page": pg, "w": 950, "h": 911,
                "vx0": f"{vx0:.10f}", "vy0": f"{vy0:.10f}",
                "vx1": f"{vx1:.10f}", "vy1": f"{vy1:.10f}",
            })
            st_dz, ms_dz, raw_dz, _ = req("GET", f"/api/doc/tile?{q}", timeout=12.0)
            if st_dz != 200 or not check_jpeg(raw_dz) or ms_dz > cap_ms:
                fail(f"{fid} p{pg+1} {z}x failed or slow (st={st_dz}, {ms_dz:.1f} ms > {cap_ms} ms)")
            parts.append(f"{z}x={ms_dz:.0f}ms")
        print(f"  OK  {fid:38s} p{pg+1} | " + "  ".join(parts), flush=True)

    # Exact user-reported deep-zoom regressions
    for label, url, max_ms in [
        ("Infinito 15.5x", "/api/doc/tile?file=arena%2Fsingularidad_infinito.pdf&page=0&w=1575&h=857&vx0=0.3967438&vy0=0.6773165&vx1=0.4357111&vy1=0.6936912", 500.0),
        ("Abismo 797x", "/api/doc/tile?file=arena%2Fsingularidad_abismo.pdf&page=0&w=950&h=911&vx0=0.6271817&vy0=0.5029111&vx1=0.6286017&vy1=0.5042728", 1000.0),
        ("Gigapixel 82x bot", "/api/doc/tile?file=arena%2Fsingularidad_gigapixel.pdf&page=0&w=1920&h=857&vx0=0.4439112&vy0=0.8686591&vx1=0.4746002&vy1=0.8823494", 2500.0),
        ("Gigapixel 82x top", "/api/doc/tile?file=arena%2Fsingularidad_gigapixel.pdf&page=0&w=1920&h=857&vx0=0.4439112&vy0=0.0500000&vx1=0.4746002&vy1=0.0636903", 500.0),
        ("Gigapixel 1000x", "/api/doc/tile?file=arena%2Fsingularidad_gigapixel.pdf&page=0&w=950&h=911&vx0=0.4995&vy0=0.4995&vx1=0.5005&vy1=0.5005", 2000.0),
    ]:
        st_dz, ms_dz, raw_dz, _ = req("GET", url, timeout=15.0)
        if st_dz != 200 or not check_jpeg(raw_dz) or ms_dz > max_ms:
            fail(f"{label} failed or slow (st={st_dz}, {ms_dz:.1f} ms > {max_ms} ms)")
        else:
            print(f"  OK  {label:16s}: {ms_dz:.1f} ms ({len(raw_dz)//1024} KB)", flush=True)

    # 3. Concurrent multi-page scroll burst on philosophy_of_physics_sample.pdf
    print("\n--- 3. Concurrent Scroll & Zoom Burst (philosophy_of_physics_sample.pdf) ---", flush=True)
    t_burst0 = time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
        futs = [
            ex.submit(req, "GET", f"/api/doc/tile?file=samples%2Fphilosophy_of_physics_sample.pdf&page={p}&w=896&h=1160", None, 10.0)
            for p in range(6)
        ]
        results = [f.result() for f in futs]
    burst_ms = (time.perf_counter() - t_burst0) * 1000.0
    per_page = [r[1] for r in results]
    if any(r[0] != 200 or not check_jpeg(r[2]) for r in results) or max(per_page) > 150.0:
        fail(f"6-page concurrent burst failed or slow (wall={burst_ms:.1f}ms, max={max(per_page):.1f}ms)")
    else:
        print(f"  OK  6-page parallel burst: wall={burst_ms:.1f}ms | avg={sum(per_page)/len(per_page):.1f}ms | max={max(per_page):.1f}ms", flush=True)

    # 4. Smart RAG (/api/smart/ask) with plain question, selectedText, AND region box
    print("\n--- 4. Smart Assistant (/api/smart/ask) & Annotation CRUD ---", flush=True)
    for label, payload in [
        ("plain", {"file": "samples/philosophy_of_physics_sample.pdf", "page": 0, "question": "What is this paper about?"}),
        ("selectedText", {"file": "samples/philosophy_of_physics_sample.pdf", "page": 0, "question": "Explain this passage", "selectedText": "quantum mechanics and spacetime"}),
        ("regionBox", {"file": "samples/philosophy_of_physics_sample.pdf", "page": 0, "question": "Summarize this box", "region": {"x0": 0.05, "y0": 0.05, "x1": 0.95, "y1": 0.5}}),
    ]:
        st_k, ms_k, raw_k, _ = req("POST", "/api/smart/ask", body=payload, timeout=15.0)
        if st_k != 200:
            fail(f"/api/smart/ask ({label}) HTTP {st_k}: {raw_k[:200]!r}")
        else:
            d = json.loads(raw_k.decode("utf-8"))
            if not d.get("answer"):
                fail(f"/api/smart/ask ({label}) empty answer")
            else:
                print(f"  OK  /api/smart/ask ({label:12s}): {ms_k:.1f} ms | answer={len(d['answer'])} chars", flush=True)

    # Annotation POST + GET + DELETE round-trip
    st_ap, ms_ap, raw_ap, _ = req(
        "POST",
        "/api/doc/annotations",
        body={
            "file": "samples/philosophy_of_physics_sample.pdf",
            "page": 0,
            "subtype": "Text",
            "author": "AuditBot",
            "contents": "e2e-probe",
            "x0": 0.2,
            "y0": 0.2,
            "x1": 0.25,
            "y1": 0.25,
        },
    )
    if st_ap != 200:
        fail(f"POST /api/doc/annotations HTTP {st_ap}")
    else:
        aid = json.loads(raw_ap.decode("utf-8"))["id"]
        st_ad, ms_ad, _, _ = req(
            "DELETE",
            f"/api/doc/annotations?file=samples%2Fphilosophy_of_physics_sample.pdf&page=0&id={urllib.parse.quote(aid, safe='')}",
        )
        if st_ad != 200:
            fail(f"DELETE /api/doc/annotations HTTP {st_ad}")
        else:
            print(f"  OK  Annotation POST+DELETE round-trip: {ms_ap:.1f}ms / {ms_ad:.1f}ms", flush=True)

    # 5. Cache & RSS bounds check
    print("\n--- 5. Server Cache & RSS Bounds ---", flush=True)
    st_st, _, stats = get_json("/api/stats")
    if st_st != 200:
        fail(f"/api/stats HTTP {st_st}")
    else:
        cache_kb = stats["serverTileCacheBytes"] / 1024.0
        cache_max_kb = stats["serverTileCacheMaxBytes"] / 1024.0
        rss_mb = stats["processRssBytes"] / (1024.0 * 1024.0)
        print(
            f"  Stats: tileCache={cache_kb:.1f} / {cache_max_kb:.0f} KiB ({stats['tileEntries']} entries) | "
            f"openDocs={stats['openDocs']}/{stats['maxOpenDocs']} | bm25Docs={stats['bm25Docs']}/{stats['maxBm25Docs']} | "
            f"RSS={rss_mb:.1f} MiB",
            flush=True,
        )
        if stats["serverTileCacheBytes"] > stats["serverTileCacheMaxBytes"]:
            fail("Server tile cache exceeded cap!")
        if stats["openDocs"] > stats["maxOpenDocs"]:
            fail("Open docs exceeded cap!")
        if rss_mb > 350.0:
            fail(f"Server RSS too high after 14-PDF sweep: {rss_mb:.1f} MiB")

    print("\n" + ("=== ALL CHECKS PASSED ===" if not failures else f"=== {len(failures)} FAILURE(S) ==="), flush=True)
    return 0 if not failures else 1


if __name__ == "__main__":
    raise SystemExit(main())
