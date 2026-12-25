# Local five-axis pdf-arena evaluation

- Engine: `kret-pdf-engine` from clean committed source `97b61f3` = `97b61f338974e02662edd889069edb9161f487a2` (snapshot sha256 `8338fa808c28de8d8f24e637b7f7f9b89861686207c0a620dc0320e1822a4e3b`), built with the official adapter.
- Harness: pdf-arena pin `a667c1006ad224b25ea861259175b6e4922a9024` (tree `ebbe4ec4506ed3f5c2ba8a0ecf5770c560a9eb88`), origin https://github.com/devruso-php-caca/pdf-arena; verified clean, never modified during the run.
- Seed: 836952754. Limits: 300 s and 24 GB per performance case. Sanitizer: on (ASan+UBSan build and pass).
- Published: no. Generated: 2026-12-21T10:51:12+00:00.

## Axes

| axis | local | published official (`arena-5f0974a`) | notes |
|---|---|---|---|
| Performance (sessions ok) | 15/15 (100.0%) | 15/15 | 0 non-ok |
| Fidelity (mean max(0, 1 - dif/16)) | 99.1% (8/8 refs) | 94.1% | dif vs referencia_*.ppm |
| Conformance (features drawn) | 33/33 (100.0%) | 25/33 | > 30 s/test |
| Interactivity (mean of 4 notes) | 0.9708 (97.1%) | 82.2% | scroll/salto/zoom/gigante |
| Stability (stable cases) | 24/24 (100.0%) | 23/24 | sanitizer on |

Overall (official media of the five normalised axes): **99.2%**.

## Performance and fidelity per session

| case | class | page s | open s | real s | cpu s | rss MB | dif | exact px | PPM sha256 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| fractal:portada | ok (ok) | 0.024 | 0.000 | 0.027 | 0.089 | 43.500 | - | - | 543c95bf843c7880 |
| gigapixel:portada | ok (ok) | 1.484 | 0.000 | 1.487 | 15.972 | 124.400 | - | - | 86c0f56b50e71b58 |
| abismo:portada | ok (ok) | 0.362 | 0.000 | 0.368 | 2.856 | 195.500 | - | - | 32f1b0cdabdf1319 |
| malla:portada | ok (ok) | 0.162 | 0.000 | 0.167 | 1.642 | 72.800 | - | - | ded05e8c0df65344 |
| infinito:portada | ok (ok) | 0.020 | 0.023 | 0.045 | 0.280 | 80.800 | - | - | 987e92105970afa2 |
| babel:portada | ok (ok) | 0.006 | 0.000 | 0.008 | 0.010 | 49.500 | 0.000 | 1.000 | d38aa3fb7d5c9057 |
| oraculo:portada | ok (ok) | 0.025 | 0.000 | 0.027 | 0.255 | 49.500 | 0.037 | 0.999 | 9b18720cab2597bf |
| firmamento:portada | ok (ok) | 0.087 | 0.000 | 0.089 | 1.132 | 49.500 | 0.012 | 0.999 | 43a06d527a20dff9 |
| enigma:portada | ok (ok) | 10.101 | 0.000 | 10.103 | 159.628 | 66.700 | 0.000 | 1.000 | edb2a2f420947e89 |
| guiones:portada | ok (ok) | 0.007 | 0.000 | 0.009 | 0.031 | 49.500 | 0.000 | 1.000 | 1523843938bde5dd |
| ovillo:portada | ok (ok) | 0.097 | 0.000 | 0.099 | 0.915 | 129.600 | 0.606 | 0.600 | c52b4ebf16ddf523 |
| cebolla:portada | ok (ok) | 1.678 | 0.000 | 1.680 | 1.920 | 58.500 | 0.530 | 0.585 | 4d7b57ce873f1805 |
| infinito:aleatoria | ok (ok) | 0.080 | 0.027 | 0.109 | 1.015 | 80.900 | - | - | 7a1a29fe8d6c6cd4 |
| infinito:honda | ok (ok) | 0.071 | 0.026 | 0.100 | 0.931 | 81.000 | - | - | 589f33b3059911f5 |
| babel:zoom | ok (ok) | 0.015 | 0.000 | 0.018 | 0.132 | 49.500 | 0.000 | 1.000 | e448da6f9e2b2240 |

## Conformance

33/33 features drawn. No failures.

## Interactivity

| subtest | ms | note |
|---|---:|---:|
| scroll | 2.41 | 0.9421 |
| salto | 6.84 | 1.0 |
| zoom | 15.06 | 0.9989 |
| gigante | 376.04 | 0.9423 |

## Stability

24/24 stable. No unstable case.
- Fuzz normal: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.
- Fuzz asan: 150 files, {'aguanta': 150, 'cierre': 0, 'cuelgue': 0, 'memoria': 0, 'sanitizer': 0}.

## Published official round vs local

Published engine: `kret-pdf-engine 0.1.0 (arena-5f0974a)` on Apple M1 Pro, 32 GB, limit 300 s, memory 24 GB, updated 2026-12-20.

| case | official page s | local page s | official real s | local real s | official cpu s | local cpu s | official rss MB | local rss MB | official dif | local dif |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| fractal:portada | 0.019 | 0.024 | 0.024 | 0.027 | 0.055 | 0.089 | 23.500 | 43.500 | - | - |
| gigapixel:portada | 2.549 | 1.484 | 2.568 | 1.487 | 13.693 | 15.972 | 233.800 | 124.400 | - | - |
| abismo:portada | 0.574 | 0.362 | 0.584 | 0.368 | 2.304 | 2.856 | 304.700 | 195.500 | - | - |
| malla:portada | 0.187 | 0.162 | 0.193 | 0.167 | 0.990 | 1.642 | 108.300 | 72.800 | - | - |
| infinito:portada | 0.015 | 0.020 | 0.060 | 0.045 | 0.161 | 0.280 | 121.400 | 80.800 | - | - |
| babel:portada | 0.005 | 0.006 | 0.009 | 0.008 | 0.010 | 0.010 | 10.400 | 49.500 | 0.000 | 0.000 |
| oraculo:portada | 0.056 | 0.025 | 0.059 | 0.027 | 0.338 | 0.255 | 18.600 | 49.500 | 0.037 | 0.037 |
| firmamento:portada | 0.144 | 0.087 | 0.147 | 0.089 | 0.853 | 1.132 | 26.500 | 49.500 | 0.012 | 0.012 |
| enigma:portada | 1.798 | 10.101 | 1.803 | 10.103 | 10.597 | 159.628 | 88.800 | 66.700 | 0.000 | 0.000 |
| guiones:portada | 0.004 | 0.007 | 0.008 | 0.009 | 0.013 | 0.031 | 10.900 | 49.500 | 0.000 | 0.000 |
| ovillo:portada | 16.064 | 0.097 | 16.069 | 0.099 | 97.103 | 0.915 | 162.100 | 129.600 | 6.399 | 0.606 |
| cebolla:portada | 1.109 | 1.678 | 1.114 | 1.680 | 1.236 | 1.920 | 94.400 | 58.500 | 1.162 | 0.530 |
| infinito:aleatoria | 0.127 | 0.080 | 0.155 | 0.109 | 0.879 | 1.015 | 128.600 | 80.900 | - | - |
| infinito:honda | 0.117 | 0.071 | 0.145 | 0.100 | 0.855 | 0.931 | 130.200 | 81.000 | - | - |
| babel:zoom | 0.026 | 0.015 | 0.029 | 0.018 | 0.126 | 0.132 | 9.300 | 49.500 | 0.000 | 0.000 |

The published engine is an older build (`arena-5f0974a`) on other hardware; the comparison is informative, not pass/fail.

## Integrity

- MANIFEST.sha256 `6564c308810bd33c53bb05e3809573edc6e2efe85e4d1a6d946b30b786597594`; 56 input files verified before and after the run: ok.
- Pinned harness clone unchanged after the run: yes; tracked files clean: yes.
- Build: optional libraries OFF (verified in CMakeCache), FetchContent disconnected, release binary links no optional library.
- No publishing: no web/README data generated, no git push or commit, no network access.

## Reproduce

```sh
python3 tools/arena_local.py --out $OUT
```
