# Local five-axis pdf-arena evaluation

- Engine: `kret-pdf-engine` from clean committed source `HEAD` = `03d65d00c2c9983f4c7ca66cf9c6c10b2eb686e4` (snapshot sha256 `75fddbecb82a3039d7be6c89ffa9e02ad52432760efd9c168df11a867bb2ce33`), built with the official adapter.
- Harness: pdf-arena pin `098ff1fc8b0d8ac914c3f197e9f429b7d7e06d6e` (tree `fc872252e8c343592ec50a7203b58d26b23f0c81`), origin https://github.com/devruso-php-caca/pdf-arena; verified clean, never modified during the run.
- Seed: 186718383. Limits: 300 s and 24 GB per performance case. Sanitizer: on (ASan+UBSan build and pass).
- Interactivity: median of 3 independent official runs (`--interactivity-runs 3`); every run and raw row is kept.
- Published: no. Generated: 2026-12-21T23:17:35+00:00.

## Axes

| axis | local | published official (`arena-5f0974a`) | notes |
|---|---|---|---|
| Performance (sessions ok) | 16/16 (100.0%) | 16/16 | 0 non-ok |
| Fidelity (mean max(0, 1 - dif/16)) | 97.2% (9/9 refs) | 91.7% | dif vs referencia_*.ppm |
| Conformance (features drawn) | 50/52 (96.2%) | 34/52 | > 30 s/test |
| Interactivity (mean of 4 notes) | 0.9585 (95.9%) | 81.7% | median of 3 official run scores; scroll/salto/zoom/gigante |
| Stability (stable cases) | 26/26 (100.0%) | 24/26 | sanitizer on |

Overall (official media of the five normalised axes): **97.8%**.

## Performance and fidelity per session

| case | class | page s | open s | real s | cpu s | rss MB | dif | exact px | PPM sha256 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| fractal:portada | ok (ok) | 0.032 | 0.000 | 0.036 | 0.133 | 51.300 | - | - | 65b9f7bc756c69e5 |
| gigapixel:portada | ok (ok) | 1.323 | 0.000 | 1.327 | 13.722 | 105.900 | - | - | df8ef896e9b6695c |
| abismo:portada | ok (ok) | 0.434 | 0.000 | 0.437 | 3.292 | 166.000 | - | - | 9e9de80bce3f2905 |
| malla:portada | ok (ok) | 0.161 | 0.000 | 0.167 | 1.651 | 113.700 | - | - | 4039b0d50b2d636b |
| infinito:portada | ok (ok) | 0.024 | 0.026 | 0.053 | 0.309 | 113.700 | - | - | 84657d7f16a7492f |
| babel:portada | ok (ok) | 0.016 | 0.000 | 0.019 | 0.112 | 113.700 | 1.472 | 0.497 | e20bc3b881c4c233 |
| oraculo:portada | ok (ok) | 0.025 | 0.000 | 0.028 | 0.260 | 124.700 | 0.023 | 1.000 | 1f1ecf69e782bdf2 |
| firmamento:portada | ok (ok) | 27.848 | 0.000 | 27.851 | 442.922 | 124.700 | 0.002 | 1.000 | 401be235b8be35e9 |
| enigma:portada | ok (ok) | 89.053 | 0.000 | 89.056 | 1419.204 | 124.700 | 0.000 | 1.000 | abb1a8a7e46e9a89 |
| guiones:portada | ok (ok) | 0.007 | 0.000 | 0.010 | 0.031 | 124.700 | 0.000 | 1.000 | b97dbc14a7fcfecd |
| ovillo:portada | ok (ok) | 0.110 | 0.000 | 0.114 | 0.940 | 130.900 | 0.524 | 0.556 | 8c01986437c5fba9 |
| cebolla:portada | ok (ok) | 1.581 | 0.000 | 1.584 | 1.824 | 124.700 | 0.433 | 0.639 | 2d96350b7ba418e0 |
| helipuerto:portada | ok (ok) | 1.735 | 0.000 | 1.739 | 6.544 | 124.700 | 0.205 | 0.925 | 742be4242e66f100 |
| infinito:aleatoria | ok (ok) | 0.080 | 0.025 | 0.108 | 0.986 | 124.700 | - | - | bcaf101868e4a8ea |
| infinito:honda | ok (ok) | 0.085 | 0.026 | 0.113 | 1.002 | 124.700 | - | - | 8a5660e0f2ea645f |
| babel:zoom | ok (ok) | 0.018 | 0.000 | 0.021 | 0.136 | 124.700 | 1.340 | 0.601 | 36ea67ed74f4065d |

## Conformance

50/52 features drawn. Failures: cifrado_rc4 (mal), cifrado_aes (mal).

## Interactivity

Axis value: median of the 3 independent official run scores = 0.958506663718 (95.850666%).

Per-subtest median latencies across runs (sensitivity check; the axis value is the median of the run scores above):

| subtest | ms | note |
|---|---:|---:|
| scroll | 2.6 | 0.918491958 |
| salto | 7.25 | 1.0 |
| zoom | 13.95 | 1.0 |
| gigante | 411.42 | 0.919266294 |

| run | fecha | official score | scroll ms | salto ms | zoom ms | gigante ms | states |
|---|---|---:|---:|---:|---:|---:|---|
| 1 | 2026-12-22T00:17:07 | 0.958506663718 | 2.6 | 7.45 | 14.01 | 417.47 | ok, ok, ok |
| 2 | 2026-12-22T00:17:07 | 0.956374441667 | 2.74 | 7.25 | 13.95 | 404.98 | ok, ok, ok |
| 3 | 2026-12-22T00:17:08 | 0.965656229386 | 2.4 | 6.76 | 13.7 | 411.42 | ok, ok, ok |

- Run scores: 0.958506663718, 0.956374441667, 0.965656229386.
- Mean of run scores (sensitivity): 0.960179111590558 (96.017911%).
- Score recomputed from per-subtest median latencies (sensitivity): 0.959439563070 (95.943956%).
- Aggregation: axis value = median of the 3 independent official run scores (sorted 0.956374441667, 0.958506663718, 0.965656229386 -> 0.958506663718); all 3 runs kept, each scored by official interactividad.py puntuar().

## Stability

26/26 stable. No unstable case.
- Fuzz normal: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.
- Fuzz asan: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.

## Published official round vs local

Published engine: `kret-pdf-engine 0.1.0 (arena-5f0974a)` on Apple M1 Pro, 32 GB, limit 300 s, memory 24 GB, updated 2026-12-21.

| case | official page s | local page s | official real s | local real s | official cpu s | local cpu s | official rss MB | local rss MB | official dif | local dif |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| fractal:portada | 0.019 | 0.032 | 0.023 | 0.036 | 0.055 | 0.133 | 23.500 | 51.300 | - | - |
| gigapixel:portada | 2.544 | 1.323 | 2.559 | 1.327 | 13.620 | 13.722 | 206.800 | 105.900 | - | - |
| abismo:portada | 0.598 | 0.434 | 0.605 | 0.437 | 2.311 | 3.292 | 351.400 | 166.000 | - | - |
| malla:portada | 0.214 | 0.161 | 0.219 | 0.167 | 1.002 | 1.651 | 110.500 | 113.700 | - | - |
| infinito:portada | 0.010 | 0.024 | 0.040 | 0.053 | 0.150 | 0.309 | 121.100 | 113.700 | - | - |
| babel:portada | 0.020 | 0.016 | 0.023 | 0.019 | 0.085 | 0.112 | 16.100 | 113.700 | 1.416 | 1.472 |
| oraculo:portada | 0.055 | 0.025 | 0.059 | 0.028 | 0.338 | 0.260 | 18.600 | 124.700 | 0.019 | 0.023 |
| firmamento:portada | 84.140 | 27.848 | 84.142 | 27.851 | 535.173 | 442.922 | 37.800 | 124.700 | 0.001 | 0.002 |
| enigma:portada | 274.719 | 89.053 | 274.718 | 89.056 | 1731.195 | 1419.204 | 89.200 | 124.700 | 0.001 | 0.000 |
| guiones:portada | 0.037 | 0.007 | 0.040 | 0.010 | 0.042 | 0.031 | 14.800 | 124.700 | 0.285 | 0.000 |
| ovillo:portada | 16.201 | 0.110 | 16.206 | 0.114 | 89.512 | 0.940 | 166.900 | 130.900 | 6.111 | 0.524 |
| cebolla:portada | 123.673 | 1.581 | 123.676 | 1.584 | 121.231 | 1.824 | 91.500 | 124.700 | 0.951 | 0.433 |
| helipuerto:portada | 2.809 | 1.735 | 2.815 | 1.739 | 4.343 | 6.544 | 189.000 | 124.700 | 1.698 | 0.205 |
| infinito:aleatoria | 0.129 | 0.080 | 0.160 | 0.108 | 0.883 | 0.986 | 134.500 | 124.700 | - | - |
| infinito:honda | 0.144 | 0.085 | 0.175 | 0.113 | 0.855 | 1.002 | 139.900 | 124.700 | - | - |
| babel:zoom | 0.032 | 0.018 | 0.035 | 0.021 | 0.111 | 0.136 | 17.500 | 124.700 | 1.433 | 1.340 |

The published engine is an older build (`arena-5f0974a`) on other hardware; the comparison is informative, not pass/fail.

## Integrity

- MANIFEST.sha256 `6d5c002471c2271f575964e46cd171036314c401536cad69e3a254ee0a648a94`; 24 input files verified before and after the run: ok.
- Pinned harness clone unchanged after the run: yes; tracked files clean: yes.
- Build: optional libraries OFF (verified in CMakeCache), FetchContent disconnected, release binary links no optional library.
- No publishing: no web/README data generated, no git push or commit, no network access.

## Reproduce

```sh
python3 tools/arena_local.py --out $OUT --interactivity-runs 3
```
