# Local five-axis pdf-arena evaluation

- Engine: `kret-pdf-engine` from clean committed source `HEAD` = `91db066582257e177ebd84089d7a3c1c6ec9379e` (snapshot sha256 `8ca755c10c877d1b69cf2bd6473e0c8f1b7875dcc7c3c700006f6f8c479ad0c5`), built with the official adapter.
- Harness: pdf-arena pin `6787ccb8e485e0222e1bfbe7d3852544a40e1867` (tree `f35b7676635511359b46e3eb12c37ece1d4d6272`), origin https://github.com/devruso-php-caca/pdf-arena; verified clean, never modified during the run.
- Seed: 186718383. Limits: 300 s and 24 GB per performance case. Sanitizer: on (ASan+UBSan build and pass).
- Interactivity: median of 3 independent official runs (`--interactivity-runs 3`); every run and raw row is kept.
- Published: no. Generated: 2026-12-21T16:34:24+00:00.

## Axes

| axis | local | published official (`arena-5f0974a`) | notes |
|---|---|---|---|
| Performance (sessions ok) | 16/16 (100.0%) | 16/16 | 0 non-ok |
| Fidelity (mean max(0, 1 - dif/16)) | 99.1% (9/9 refs) | 93.0% | dif vs referencia_*.ppm |
| Conformance (features drawn) | 33/33 (100.0%) | 25/33 | > 30 s/test |
| Interactivity (mean of 4 notes) | 0.9429 (94.3%) | 81.7% | median of 3 official run scores; scroll/salto/zoom/gigante |
| Stability (stable cases) | 26/26 (100.0%) | 24/26 | sanitizer on |

Overall (official media of the five normalised axes): **98.7%**.

## Performance and fidelity per session

| case | class | page s | open s | real s | cpu s | rss MB | dif | exact px | PPM sha256 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| fractal:portada | ok (ok) | 0.027 | 0.000 | 0.030 | 0.117 | 43.300 | - | - | 69f4336a78130b22 |
| gigapixel:portada | ok (ok) | 1.519 | 0.000 | 1.522 | 16.139 | 124.000 | - | - | bcd62891d2cd0e49 |
| abismo:portada | ok (ok) | 0.393 | 0.000 | 0.400 | 2.832 | 201.800 | - | - | 12cb985a8ad5549c |
| malla:portada | ok (ok) | 0.158 | 0.000 | 0.164 | 1.574 | 107.900 | - | - | ded05e8c0df65344 |
| infinito:portada | ok (ok) | 0.022 | 0.024 | 0.049 | 0.271 | 107.900 | - | - | c006b1e5b2b5dcfb |
| babel:portada | ok (ok) | 0.015 | 0.000 | 0.017 | 0.086 | 107.900 | 0.000 | 1.000 | b59c50d669ae233c |
| oraculo:portada | ok (ok) | 0.026 | 0.000 | 0.028 | 0.253 | 123.000 | 0.037 | 0.999 | 9b18720cab2597bf |
| firmamento:portada | ok (ok) | 0.087 | 0.000 | 0.089 | 1.118 | 123.000 | 0.012 | 0.999 | 43a06d527a20dff9 |
| enigma:portada | ok (ok) | 1.093 | 0.000 | 1.095 | 16.475 | 123.000 | 0.000 | 1.000 | edb2a2f420947e89 |
| guiones:portada | ok (ok) | 0.007 | 0.000 | 0.009 | 0.028 | 123.000 | 0.000 | 1.000 | 1523843938bde5dd |
| ovillo:portada | ok (ok) | 0.100 | 0.000 | 0.103 | 0.862 | 128.800 | 0.606 | 0.600 | 90dfab3d33c40469 |
| cebolla:portada | ok (ok) | 1.660 | 0.000 | 1.662 | 1.865 | 123.000 | 0.530 | 0.585 | 4d7b57ce873f1805 |
| helipuerto:portada | ok (ok) | 1.635 | 0.000 | 1.638 | 6.338 | 123.000 | 0.178 | 0.995 | 4bdb73c01583362c |
| infinito:aleatoria | ok (ok) | 0.076 | 0.024 | 0.102 | 0.980 | 123.000 | - | - | 4a25807289658b21 |
| infinito:honda | ok (ok) | 0.072 | 0.024 | 0.099 | 0.970 | 123.000 | - | - | de02f470c52b5d31 |
| babel:zoom | ok (ok) | 0.016 | 0.000 | 0.019 | 0.111 | 123.000 | 0.000 | 1.000 | fd8c25fa55fc6feb |

## Conformance

33/33 features drawn. No failures.

## Interactivity

Axis value: median of the 3 independent official run scores = 0.942946084298 (94.294608%).

Per-subtest median latencies across runs (sensitivity check; the axis value is the median of the run scores above):

| subtest | ms | note |
|---|---:|---:|
| scroll | 3.22 | 0.852049534 |
| salto | 7.08 | 1.0 |
| zoom | 16.73 | 0.968871664 |
| gigante | 393.85 | 0.930422789 |

| run | fecha | official score | scroll ms | salto ms | zoom ms | gigante ms | states |
|---|---|---:|---:|---:|---:|---:|---|
| 1 | 2026-12-21T17:33:56 | 0.942946084298 | 3.22 | 7.08 | 15.89 | 385.09 | ok, ok, ok |
| 2 | 2026-12-21T17:33:57 | 0.932254063732 | 3.27 | 6.92 | 17.78 | 394.13 | ok, ok, ok |
| 3 | 2026-12-21T17:33:57 | 0.946233715402 | 2.89 | 7.7 | 16.73 | 393.85 | ok, ok, ok |

- Run scores: 0.942946084298, 0.932254063732, 0.946233715402.
- Mean of run scores (sensitivity): 0.940477954477434 (94.047795%).
- Score recomputed from per-subtest median latencies (sensitivity): 0.937835996500 (93.783600%).
- Aggregation: axis value = median of the 3 independent official run scores (sorted 0.932254063732, 0.942946084298, 0.946233715402 -> 0.942946084298); all 3 runs kept, each scored by official interactividad.py puntuar().

## Stability

26/26 stable. No unstable case.
- Fuzz normal: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.
- Fuzz asan: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.

## Published official round vs local

Published engine: `kret-pdf-engine 0.1.0 (arena-5f0974a)` on Apple M1 Pro, 32 GB, limit 300 s, memory 24 GB, updated 2026-12-21.

| case | official page s | local page s | official real s | local real s | official cpu s | local cpu s | official rss MB | local rss MB | official dif | local dif |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| fractal:portada | 0.020 | 0.027 | 0.024 | 0.030 | 0.059 | 0.117 | 23.500 | 43.300 | - | - |
| gigapixel:portada | 2.217 | 1.519 | 2.229 | 1.522 | 13.782 | 16.139 | 227.300 | 124.000 | - | - |
| abismo:portada | 0.550 | 0.393 | 0.557 | 0.400 | 2.292 | 2.832 | 317.700 | 201.800 | - | - |
| malla:portada | 0.182 | 0.158 | 0.187 | 0.164 | 1.019 | 1.574 | 106.600 | 107.900 | - | - |
| infinito:portada | 0.013 | 0.022 | 0.041 | 0.049 | 0.168 | 0.271 | 117.800 | 107.900 | - | - |
| babel:portada | 0.017 | 0.015 | 0.020 | 0.017 | 0.072 | 0.086 | 9.700 | 107.900 | 0.000 | 0.000 |
| oraculo:portada | 0.050 | 0.026 | 0.053 | 0.028 | 0.346 | 0.253 | 18.300 | 123.000 | 0.037 | 0.037 |
| firmamento:portada | 0.127 | 0.087 | 0.130 | 0.089 | 0.901 | 1.118 | 28.600 | 123.000 | 0.012 | 0.012 |
| enigma:portada | 1.518 | 1.093 | 1.522 | 1.095 | 10.735 | 16.475 | 87.800 | 123.000 | 0.000 | 0.000 |
| guiones:portada | 0.002 | 0.007 | 0.005 | 0.009 | 0.009 | 0.028 | 9.200 | 123.000 | 0.000 | 0.000 |
| ovillo:portada | 15.301 | 0.100 | 15.306 | 0.103 | 98.676 | 0.862 | 164.000 | 128.800 | 6.399 | 0.606 |
| cebolla:portada | 1.097 | 1.660 | 1.101 | 1.662 | 1.258 | 1.865 | 92.800 | 123.000 | 1.162 | 0.530 |
| helipuerto:portada | 2.989 | 1.635 | 2.998 | 1.638 | 4.821 | 6.338 | 179.000 | 123.000 | 2.406 | 0.178 |
| infinito:aleatoria | 0.137 | 0.076 | 0.172 | 0.102 | 0.889 | 0.980 | 135.500 | 123.000 | - | - |
| infinito:honda | 0.110 | 0.072 | 0.137 | 0.099 | 0.885 | 0.970 | 132.300 | 123.000 | - | - |
| babel:zoom | 0.025 | 0.016 | 0.028 | 0.019 | 0.112 | 0.111 | 12.800 | 123.000 | 0.000 | 0.000 |

The published engine is an older build (`arena-5f0974a`) on other hardware; the comparison is informative, not pass/fail.

## Integrity

- MANIFEST.sha256 `e1ec5f34d66be5609684aec90f0b37c382fa06da2870838dd0d742bcea69e564`; 23 input files verified before and after the run: ok.
- Pinned harness clone unchanged after the run: yes; tracked files clean: yes.
- Build: optional libraries OFF (verified in CMakeCache), FetchContent disconnected, release binary links no optional library.
- No publishing: no web/README data generated, no git push or commit, no network access.

## Reproduce

```sh
python3 tools/arena_local.py --out $OUT --interactivity-runs 3
```
