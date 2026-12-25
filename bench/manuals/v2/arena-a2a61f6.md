# Local five-axis pdf-arena evaluation

- Engine: `kret-pdf-engine` from clean committed source `a2a61f6cf43336f048fa0d6c530a05c2bf1f2e1b` = `a2a61f6cf43336f048fa0d6c530a05c2bf1f2e1b` (snapshot sha256 `f14ccbcb69e413acba78683f04550c34204581c76544df36be766d2e4a22400a`), built with the official adapter.
- Harness: pdf-arena pin `6787ccb8e485e0222e1bfbe7d3852544a40e1867` (tree `f35b7676635511359b46e3eb12c37ece1d4d6272`), origin https://github.com/devruso-php-caca/pdf-arena; verified clean, never modified during the run.
- Seed: 186718383. Limits: 300 s and 24 GB per performance case. Sanitizer: on (ASan+UBSan build and pass).
- Interactivity: median of 3 independent official runs (`--interactivity-runs 3`); every run and raw row is kept.
- Published: no. Generated: 2026-12-21T17:33:34+00:00.

## Axes

| axis | local | published official (`arena-5f0974a`) | notes |
|---|---|---|---|
| Performance (sessions ok) | 16/16 (100.0%) | 16/16 | 0 non-ok |
| Fidelity (mean max(0, 1 - dif/16)) | 99.1% (9/9 refs) | 93.0% | dif vs referencia_*.ppm |
| Conformance (features drawn) | 33/33 (100.0%) | 25/33 | > 30 s/test |
| Interactivity (mean of 4 notes) | 0.9523 (95.2%) | 81.7% | median of 3 official run scores; scroll/salto/zoom/gigante |
| Stability (stable cases) | 26/26 (100.0%) | 24/26 | sanitizer on |

Overall (official media of the five normalised axes): **98.9%**.

## Performance and fidelity per session

| case | class | page s | open s | real s | cpu s | rss MB | dif | exact px | PPM sha256 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| fractal:portada | ok (ok) | 0.027 | 0.000 | 0.030 | 0.125 | 43.600 | - | - | 69f4336a78130b22 |
| gigapixel:portada | ok (ok) | 1.612 | 0.000 | 1.616 | 16.757 | 123.400 | - | - | bcd62891d2cd0e49 |
| abismo:portada | ok (ok) | 0.380 | 0.000 | 0.387 | 2.771 | 201.100 | - | - | 12cb985a8ad5549c |
| malla:portada | ok (ok) | 0.160 | 0.000 | 0.165 | 1.573 | 108.000 | - | - | ded05e8c0df65344 |
| infinito:portada | ok (ok) | 0.023 | 0.026 | 0.052 | 0.273 | 108.000 | - | - | c006b1e5b2b5dcfb |
| babel:portada | ok (ok) | 0.014 | 0.000 | 0.016 | 0.085 | 108.000 | 0.000 | 1.000 | b59c50d669ae233c |
| oraculo:portada | ok (ok) | 0.027 | 0.000 | 0.029 | 0.261 | 123.200 | 0.037 | 0.999 | 9b18720cab2597bf |
| firmamento:portada | ok (ok) | 0.093 | 0.000 | 0.095 | 1.199 | 123.200 | 0.012 | 0.999 | 43a06d527a20dff9 |
| enigma:portada | ok (ok) | 1.094 | 0.000 | 1.097 | 16.450 | 123.200 | 0.000 | 1.000 | edb2a2f420947e89 |
| guiones:portada | ok (ok) | 0.006 | 0.000 | 0.009 | 0.024 | 123.200 | 0.000 | 1.000 | 1523843938bde5dd |
| ovillo:portada | ok (ok) | 0.092 | 0.000 | 0.095 | 0.812 | 128.600 | 0.606 | 0.600 | 90dfab3d33c40469 |
| cebolla:portada | ok (ok) | 1.671 | 0.000 | 1.673 | 1.875 | 123.200 | 0.530 | 0.585 | 4d7b57ce873f1805 |
| helipuerto:portada | ok (ok) | 1.627 | 0.000 | 1.632 | 6.218 | 123.200 | 0.178 | 0.995 | 4bdb73c01583362c |
| infinito:aleatoria | ok (ok) | 0.078 | 0.024 | 0.105 | 0.986 | 123.200 | - | - | 4a25807289658b21 |
| infinito:honda | ok (ok) | 0.071 | 0.024 | 0.098 | 0.904 | 123.200 | - | - | de02f470c52b5d31 |
| babel:zoom | ok (ok) | 0.016 | 0.000 | 0.018 | 0.112 | 123.200 | 0.000 | 1.000 | fd8c25fa55fc6feb |

## Conformance

33/33 features drawn. No failures.

## Interactivity

Axis value: median of the 3 independent official run scores = 0.952314423731 (95.231442%).

Per-subtest median latencies across runs (sensitivity check; the axis value is the median of the run scores above):

| subtest | ms | note |
|---|---:|---:|
| scroll | 2.8 | 0.895469022 |
| salto | 7.16 | 1.0 |
| zoom | 16.61 | 0.970924557 |
| gigante | 393.6 | 0.930585099 |

| run | fecha | official score | scroll ms | salto ms | zoom ms | gigante ms | states |
|---|---|---:|---:|---:|---:|---:|---|
| 1 | 2026-12-21T18:33:06 | 0.946343445136 | 2.81 | 6.94 | 16.61 | 410.1 | ok, ok, ok |
| 2 | 2026-12-21T18:33:07 | 0.956978034932 | 2.52 | 7.16 | 16.93 | 388.03 | ok, ok, ok |
| 3 | 2026-12-21T18:33:07 | 0.952314423731 | 2.8 | 7.72 | 15.91 | 393.6 | ok, ok, ok |

- Run scores: 0.946343445136, 0.956978034932, 0.952314423731.
- Mean of run scores (sensitivity): 0.951878634599746 (95.187863%).
- Score recomputed from per-subtest median latencies (sensitivity): 0.949244669677 (94.924467%).
- Aggregation: axis value = median of the 3 independent official run scores (sorted 0.946343445136, 0.952314423731, 0.956978034932 -> 0.952314423731); all 3 runs kept, each scored by official interactividad.py puntuar().

## Stability

26/26 stable. No unstable case.
- Fuzz normal: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.
- Fuzz asan: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.

## Published official round vs local

Published engine: `kret-pdf-engine 0.1.0 (arena-5f0974a)` on Apple M1 Pro, 32 GB, limit 300 s, memory 24 GB, updated 2026-12-21.

| case | official page s | local page s | official real s | local real s | official cpu s | local cpu s | official rss MB | local rss MB | official dif | local dif |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| fractal:portada | 0.020 | 0.027 | 0.024 | 0.030 | 0.059 | 0.125 | 23.500 | 43.600 | - | - |
| gigapixel:portada | 2.217 | 1.612 | 2.229 | 1.616 | 13.782 | 16.757 | 227.300 | 123.400 | - | - |
| abismo:portada | 0.550 | 0.380 | 0.557 | 0.387 | 2.292 | 2.771 | 317.700 | 201.100 | - | - |
| malla:portada | 0.182 | 0.160 | 0.187 | 0.165 | 1.019 | 1.573 | 106.600 | 108.000 | - | - |
| infinito:portada | 0.013 | 0.023 | 0.041 | 0.052 | 0.168 | 0.273 | 117.800 | 108.000 | - | - |
| babel:portada | 0.017 | 0.014 | 0.020 | 0.016 | 0.072 | 0.085 | 9.700 | 108.000 | 0.000 | 0.000 |
| oraculo:portada | 0.050 | 0.027 | 0.053 | 0.029 | 0.346 | 0.261 | 18.300 | 123.200 | 0.037 | 0.037 |
| firmamento:portada | 0.127 | 0.093 | 0.130 | 0.095 | 0.901 | 1.199 | 28.600 | 123.200 | 0.012 | 0.012 |
| enigma:portada | 1.518 | 1.094 | 1.522 | 1.097 | 10.735 | 16.450 | 87.800 | 123.200 | 0.000 | 0.000 |
| guiones:portada | 0.002 | 0.006 | 0.005 | 0.009 | 0.009 | 0.024 | 9.200 | 123.200 | 0.000 | 0.000 |
| ovillo:portada | 15.301 | 0.092 | 15.306 | 0.095 | 98.676 | 0.812 | 164.000 | 128.600 | 6.399 | 0.606 |
| cebolla:portada | 1.097 | 1.671 | 1.101 | 1.673 | 1.258 | 1.875 | 92.800 | 123.200 | 1.162 | 0.530 |
| helipuerto:portada | 2.989 | 1.627 | 2.998 | 1.632 | 4.821 | 6.218 | 179.000 | 123.200 | 2.406 | 0.178 |
| infinito:aleatoria | 0.137 | 0.078 | 0.172 | 0.105 | 0.889 | 0.986 | 135.500 | 123.200 | - | - |
| infinito:honda | 0.110 | 0.071 | 0.137 | 0.098 | 0.885 | 0.904 | 132.300 | 123.200 | - | - |
| babel:zoom | 0.025 | 0.016 | 0.028 | 0.018 | 0.112 | 0.112 | 12.800 | 123.200 | 0.000 | 0.000 |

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
