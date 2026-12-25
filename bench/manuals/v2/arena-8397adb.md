# Local five-axis pdf-arena evaluation

- Engine: `kret-pdf-engine` from clean committed source `HEAD` = `8397adbe900f1097e22284b608848fcb99407a6d` (snapshot sha256 `7eda1b7714e5052b3bc2b1b174d75c438e3a0b2e7724c26b23612460fda9c02f`), built with the official adapter.
- Harness: pdf-arena pin `6787ccb8e485e0222e1bfbe7d3852544a40e1867` (tree `f35b7676635511359b46e3eb12c37ece1d4d6272`), origin https://github.com/devruso-php-caca/pdf-arena; verified clean, never modified during the run.
- Seed: 186718383. Limits: 300 s and 24 GB per performance case. Sanitizer: on (ASan+UBSan build and pass).
- Interactivity: median of 3 independent official runs (`--interactivity-runs 3`); every run and raw row is kept.
- Published: no. Generated: 2026-12-21T20:11:18+00:00.

## Axes

| axis | local | published official (`arena-5f0974a`) | notes |
|---|---|---|---|
| Performance (sessions ok) | 16/16 (100.0%) | 16/16 | 0 non-ok |
| Fidelity (mean max(0, 1 - dif/16)) | 99.1% (9/9 refs) | 93.0% | dif vs referencia_*.ppm |
| Conformance (features drawn) | 33/33 (100.0%) | 25/33 | > 30 s/test |
| Interactivity (mean of 4 notes) | 0.9458 (94.6%) | 81.7% | median of 3 official run scores; scroll/salto/zoom/gigante |
| Stability (stable cases) | 26/26 (100.0%) | 24/26 | sanitizer on |

Overall (official media of the five normalised axes): **98.7%**.

## Performance and fidelity per session

| case | class | page s | open s | real s | cpu s | rss MB | dif | exact px | PPM sha256 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| fractal:portada | ok (ok) | 0.027 | 0.000 | 0.030 | 0.131 | 43.300 | - | - | 69f4336a78130b22 |
| gigapixel:portada | ok (ok) | 1.311 | 0.000 | 1.314 | 14.714 | 103.200 | - | - | bcd62891d2cd0e49 |
| abismo:portada | ok (ok) | 0.415 | 0.000 | 0.424 | 3.038 | 199.400 | - | - | 12cb985a8ad5549c |
| malla:portada | ok (ok) | 0.172 | 0.000 | 0.177 | 1.661 | 107.600 | - | - | ded05e8c0df65344 |
| infinito:portada | ok (ok) | 0.020 | 0.026 | 0.049 | 0.305 | 107.600 | - | - | c006b1e5b2b5dcfb |
| babel:portada | ok (ok) | 0.015 | 0.000 | 0.018 | 0.097 | 107.600 | 0.000 | 1.000 | b59c50d669ae233c |
| oraculo:portada | ok (ok) | 0.026 | 0.000 | 0.029 | 0.273 | 122.700 | 0.037 | 0.999 | 9b18720cab2597bf |
| firmamento:portada | ok (ok) | 0.096 | 0.000 | 0.099 | 1.277 | 122.700 | 0.012 | 0.999 | 43a06d527a20dff9 |
| enigma:portada | ok (ok) | 1.167 | 0.000 | 1.170 | 17.805 | 122.700 | 0.000 | 1.000 | edb2a2f420947e89 |
| guiones:portada | ok (ok) | 0.007 | 0.000 | 0.010 | 0.028 | 122.700 | 0.000 | 1.000 | 1523843938bde5dd |
| ovillo:portada | ok (ok) | 0.108 | 0.000 | 0.111 | 0.912 | 130.600 | 0.606 | 0.600 | 90dfab3d33c40469 |
| cebolla:portada | ok (ok) | 1.740 | 0.000 | 1.743 | 1.995 | 122.700 | 0.530 | 0.585 | 4d7b57ce873f1805 |
| helipuerto:portada | ok (ok) | 2.202 | 0.000 | 2.207 | 8.049 | 122.700 | 0.178 | 0.995 | 4bdb73c01583362c |
| infinito:aleatoria | ok (ok) | 0.104 | 0.029 | 0.136 | 1.200 | 122.700 | - | - | 4a25807289658b21 |
| infinito:honda | ok (ok) | 0.086 | 0.032 | 0.121 | 1.127 | 122.700 | - | - | de02f470c52b5d31 |
| babel:zoom | ok (ok) | 0.018 | 0.000 | 0.021 | 0.136 | 122.700 | 0.000 | 1.000 | fd8c25fa55fc6feb |

## Conformance

33/33 features drawn. No failures.

## Interactivity

Axis value: median of the 3 independent official run scores = 0.945835505653 (94.583551%).

Per-subtest median latencies across runs (sensitivity check; the axis value is the median of the run scores above):

| subtest | ms | note |
|---|---:|---:|
| scroll | 2.66 | 0.91140418 |
| salto | 6.79 | 1.0 |
| zoom | 18.28 | 0.943603565 |
| gigante | 403.72 | 0.92409577 |

| run | fecha | official score | scroll ms | salto ms | zoom ms | gigante ms | states |
|---|---|---:|---:|---:|---:|---:|---|
| 1 | 2026-12-21T21:10:49 | 0.945951705995 | 2.66 | 7.9 | 17.05 | 428.39 | ok, ok, ok |
| 2 | 2026-12-21T21:10:49 | 0.936007583140 | 2.87 | 6.62 | 19.03 | 403.72 | ok, ok, ok |
| 3 | 2026-12-21T21:10:50 | 0.945835505653 | 2.64 | 6.79 | 18.28 | 400.74 | ok, ok, ok |

- Run scores: 0.945951705995, 0.936007583140, 0.945835505653.
- Mean of run scores (sensitivity): 0.942598264929118 (94.259826%).
- Score recomputed from per-subtest median latencies (sensitivity): 0.944775878812 (94.477588%).
- Aggregation: axis value = median of the 3 independent official run scores (sorted 0.936007583140, 0.945835505653, 0.945951705995 -> 0.945835505653); all 3 runs kept, each scored by official interactividad.py puntuar().

## Stability

26/26 stable. No unstable case.
- Fuzz normal: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.
- Fuzz asan: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.

## Published official round vs local

Published engine: `kret-pdf-engine 0.1.0 (arena-5f0974a)` on Apple M1 Pro, 32 GB, limit 300 s, memory 24 GB, updated 2026-12-21.

| case | official page s | local page s | official real s | local real s | official cpu s | local cpu s | official rss MB | local rss MB | official dif | local dif |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| fractal:portada | 0.020 | 0.027 | 0.024 | 0.030 | 0.059 | 0.131 | 23.500 | 43.300 | - | - |
| gigapixel:portada | 2.217 | 1.311 | 2.229 | 1.314 | 13.782 | 14.714 | 227.300 | 103.200 | - | - |
| abismo:portada | 0.550 | 0.415 | 0.557 | 0.424 | 2.292 | 3.038 | 317.700 | 199.400 | - | - |
| malla:portada | 0.182 | 0.172 | 0.187 | 0.177 | 1.019 | 1.661 | 106.600 | 107.600 | - | - |
| infinito:portada | 0.013 | 0.020 | 0.041 | 0.049 | 0.168 | 0.305 | 117.800 | 107.600 | - | - |
| babel:portada | 0.017 | 0.015 | 0.020 | 0.018 | 0.072 | 0.097 | 9.700 | 107.600 | 0.000 | 0.000 |
| oraculo:portada | 0.050 | 0.026 | 0.053 | 0.029 | 0.346 | 0.273 | 18.300 | 122.700 | 0.037 | 0.037 |
| firmamento:portada | 0.127 | 0.096 | 0.130 | 0.099 | 0.901 | 1.277 | 28.600 | 122.700 | 0.012 | 0.012 |
| enigma:portada | 1.518 | 1.167 | 1.522 | 1.170 | 10.735 | 17.805 | 87.800 | 122.700 | 0.000 | 0.000 |
| guiones:portada | 0.002 | 0.007 | 0.005 | 0.010 | 0.009 | 0.028 | 9.200 | 122.700 | 0.000 | 0.000 |
| ovillo:portada | 15.301 | 0.108 | 15.306 | 0.111 | 98.676 | 0.912 | 164.000 | 130.600 | 6.399 | 0.606 |
| cebolla:portada | 1.097 | 1.740 | 1.101 | 1.743 | 1.258 | 1.995 | 92.800 | 122.700 | 1.162 | 0.530 |
| helipuerto:portada | 2.989 | 2.202 | 2.998 | 2.207 | 4.821 | 8.049 | 179.000 | 122.700 | 2.406 | 0.178 |
| infinito:aleatoria | 0.137 | 0.104 | 0.172 | 0.136 | 0.889 | 1.200 | 135.500 | 122.700 | - | - |
| infinito:honda | 0.110 | 0.086 | 0.137 | 0.121 | 0.885 | 1.127 | 132.300 | 122.700 | - | - |
| babel:zoom | 0.025 | 0.018 | 0.028 | 0.021 | 0.112 | 0.136 | 12.800 | 122.700 | 0.000 | 0.000 |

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
