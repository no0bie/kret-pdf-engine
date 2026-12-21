# Local five-axis pdf-arena evaluation

- Engine: `kret-pdf-engine` from clean committed source `f636ec7a8ff33d5a7b01e55469d613678f303e2a` = `f636ec7a8ff33d5a7b01e55469d613678f303e2a` (snapshot sha256 `eef4a02a93e832262d64c4caf3bc40d10ac18b1432537bfe13bffa51936ece0e`), built with the official adapter.
- Harness: pdf-arena pin `6787ccb8e485e0222e1bfbe7d3852544a40e1867` (tree `f35b7676635511359b46e3eb12c37ece1d4d6272`), origin https://github.com/devruso-php-caca/pdf-arena; verified clean, never modified during the run.
- Seed: 186718383. Limits: 300 s and 24 GB per performance case. Sanitizer: on (ASan+UBSan build and pass).
- Interactivity: median of 3 independent official runs (`--interactivity-runs 3`); every run and raw row is kept.
- Published: no. Generated: 2026-12-21T19:06:24+00:00.

## Axes

| axis | local | published official (`arena-5f0974a`) | notes |
|---|---|---|---|
| Performance (sessions ok) | 16/16 (100.0%) | 16/16 | 0 non-ok |
| Fidelity (mean max(0, 1 - dif/16)) | 99.1% (9/9 refs) | 93.0% | dif vs referencia_*.ppm |
| Conformance (features drawn) | 33/33 (100.0%) | 25/33 | > 30 s/test |
| Interactivity (mean of 4 notes) | 0.9586 (95.9%) | 81.7% | median of 3 official run scores; scroll/salto/zoom/gigante |
| Stability (stable cases) | 26/26 (100.0%) | 24/26 | sanitizer on |

Overall (official media of the five normalised axes): **99.0%**.

## Performance and fidelity per session

| case | class | page s | open s | real s | cpu s | rss MB | dif | exact px | PPM sha256 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| fractal:portada | ok (ok) | 0.026 | 0.000 | 0.026 | 0.128 | 42.300 | - | - | 69f4336a78130b22 |
| gigapixel:portada | ok (ok) | 1.344 | 0.000 | 1.347 | 14.493 | 103.000 | - | - | bcd62891d2cd0e49 |
| abismo:portada | ok (ok) | 0.409 | 0.000 | 0.418 | 2.959 | 198.400 | - | - | 12cb985a8ad5549c |
| malla:portada | ok (ok) | 0.171 | 0.000 | 0.177 | 1.654 | 106.700 | - | - | ded05e8c0df65344 |
| infinito:portada | ok (ok) | 0.022 | 0.025 | 0.050 | 0.296 | 106.700 | - | - | c006b1e5b2b5dcfb |
| babel:portada | ok (ok) | 0.013 | 0.000 | 0.015 | 0.085 | 106.700 | 0.000 | 1.000 | b59c50d669ae233c |
| oraculo:portada | ok (ok) | 0.025 | 0.000 | 0.028 | 0.258 | 122.200 | 0.037 | 0.999 | 9b18720cab2597bf |
| firmamento:portada | ok (ok) | 0.091 | 0.000 | 0.093 | 1.172 | 122.200 | 0.012 | 0.999 | 43a06d527a20dff9 |
| enigma:portada | ok (ok) | 1.087 | 0.000 | 1.089 | 16.439 | 122.200 | 0.000 | 1.000 | edb2a2f420947e89 |
| guiones:portada | ok (ok) | 0.007 | 0.000 | 0.009 | 0.022 | 122.200 | 0.000 | 1.000 | 1523843938bde5dd |
| ovillo:portada | ok (ok) | 0.098 | 0.000 | 0.102 | 0.839 | 128.100 | 0.606 | 0.600 | 90dfab3d33c40469 |
| cebolla:portada | ok (ok) | 1.686 | 0.000 | 1.689 | 1.886 | 122.200 | 0.530 | 0.585 | 4d7b57ce873f1805 |
| helipuerto:portada | ok (ok) | 1.663 | 0.000 | 1.667 | 6.348 | 122.200 | 0.178 | 0.995 | 4bdb73c01583362c |
| infinito:aleatoria | ok (ok) | 0.079 | 0.024 | 0.106 | 0.976 | 122.200 | - | - | 4a25807289658b21 |
| infinito:honda | ok (ok) | 0.075 | 0.025 | 0.103 | 0.979 | 122.200 | - | - | de02f470c52b5d31 |
| babel:zoom | ok (ok) | 0.016 | 0.000 | 0.019 | 0.111 | 122.200 | 0.000 | 1.000 | fd8c25fa55fc6feb |

## Conformance

33/33 features drawn. No failures.

## Interactivity

Axis value: median of the 3 independent official run scores = 0.958604350059 (95.860435%).

Per-subtest median latencies across runs (sensitivity check; the axis value is the median of the run scores above):

| subtest | ms | note |
|---|---:|---:|
| scroll | 2.55 | 0.924524526 |
| salto | 7.45 | 1.0 |
| zoom | 16.29 | 0.976472306 |
| gigante | 382.7 | 0.937763935 |

| run | fecha | official score | scroll ms | salto ms | zoom ms | gigante ms | states |
|---|---|---:|---:|---:|---:|---:|---|
| 1 | 2026-12-21T20:05:55 | 0.958604350059 | 2.55 | 7.64 | 16.54 | 382.7 | ok, ok, ok |
| 2 | 2026-12-21T20:05:56 | 0.955875592353 | 2.69 | 6.96 | 16.29 | 380.69 | ok, ok, ok |
| 3 | 2026-12-21T20:05:56 | 0.961612508218 | 2.52 | 7.45 | 16.02 | 383.83 | ok, ok, ok |

- Run scores: 0.958604350059, 0.955875592353, 0.961612508218.
- Mean of run scores (sensitivity): 0.958697483543279 (95.869748%).
- Score recomputed from per-subtest median latencies (sensitivity): 0.959690191747 (95.969019%).
- Aggregation: axis value = median of the 3 independent official run scores (sorted 0.955875592353, 0.958604350059, 0.961612508218 -> 0.958604350059); all 3 runs kept, each scored by official interactividad.py puntuar().

## Stability

26/26 stable. No unstable case.
- Fuzz normal: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.
- Fuzz asan: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.

## Published official round vs local

Published engine: `kret-pdf-engine 0.1.0 (arena-5f0974a)` on Apple M1 Pro, 32 GB, limit 300 s, memory 24 GB, updated 2026-12-21.

| case | official page s | local page s | official real s | local real s | official cpu s | local cpu s | official rss MB | local rss MB | official dif | local dif |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| fractal:portada | 0.020 | 0.026 | 0.024 | 0.026 | 0.059 | 0.128 | 23.500 | 42.300 | - | - |
| gigapixel:portada | 2.217 | 1.344 | 2.229 | 1.347 | 13.782 | 14.493 | 227.300 | 103.000 | - | - |
| abismo:portada | 0.550 | 0.409 | 0.557 | 0.418 | 2.292 | 2.959 | 317.700 | 198.400 | - | - |
| malla:portada | 0.182 | 0.171 | 0.187 | 0.177 | 1.019 | 1.654 | 106.600 | 106.700 | - | - |
| infinito:portada | 0.013 | 0.022 | 0.041 | 0.050 | 0.168 | 0.296 | 117.800 | 106.700 | - | - |
| babel:portada | 0.017 | 0.013 | 0.020 | 0.015 | 0.072 | 0.085 | 9.700 | 106.700 | 0.000 | 0.000 |
| oraculo:portada | 0.050 | 0.025 | 0.053 | 0.028 | 0.346 | 0.258 | 18.300 | 122.200 | 0.037 | 0.037 |
| firmamento:portada | 0.127 | 0.091 | 0.130 | 0.093 | 0.901 | 1.172 | 28.600 | 122.200 | 0.012 | 0.012 |
| enigma:portada | 1.518 | 1.087 | 1.522 | 1.089 | 10.735 | 16.439 | 87.800 | 122.200 | 0.000 | 0.000 |
| guiones:portada | 0.002 | 0.007 | 0.005 | 0.009 | 0.009 | 0.022 | 9.200 | 122.200 | 0.000 | 0.000 |
| ovillo:portada | 15.301 | 0.098 | 15.306 | 0.102 | 98.676 | 0.839 | 164.000 | 128.100 | 6.399 | 0.606 |
| cebolla:portada | 1.097 | 1.686 | 1.101 | 1.689 | 1.258 | 1.886 | 92.800 | 122.200 | 1.162 | 0.530 |
| helipuerto:portada | 2.989 | 1.663 | 2.998 | 1.667 | 4.821 | 6.348 | 179.000 | 122.200 | 2.406 | 0.178 |
| infinito:aleatoria | 0.137 | 0.079 | 0.172 | 0.106 | 0.889 | 0.976 | 135.500 | 122.200 | - | - |
| infinito:honda | 0.110 | 0.075 | 0.137 | 0.103 | 0.885 | 0.979 | 132.300 | 122.200 | - | - |
| babel:zoom | 0.025 | 0.016 | 0.028 | 0.019 | 0.112 | 0.111 | 12.800 | 122.200 | 0.000 | 0.000 |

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
