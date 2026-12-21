# Local five-axis pdf-arena evaluation

`tools/arena_local.py` is one command that evaluates kret-pdf-engine the way the official
[pdf-arena](https://github.com/devruso-php-caca/pdf-arena) site scores it: the engine is built from a
**clean committed source snapshot**, run against the **pinned official harness**, and scored on the five axes
the site publishes.

```sh
python3 tools/arena_local.py                         # full run at official limits, report in build/arena-local/<commit7>/
python3 tools/arena_local.py verify                  # pins, MANIFEST and inputs only; writes nothing
python3 tools/arena_local.py --out /path/to/report   # explicit output directory
python3 tools/arena_local.py --help
```

Nothing is published. The upstream clone and its generated inputs are only read; the run never calls
`web`, never touches the site data files, never commits or pushes, and uses no network.

## What it does

1. Verifies the pinned harness and its inputs (before and after the run).
2. Extracts the engine source with `git archive <ref>` (default `HEAD`): the dirty worktree is never
   built, so a result always corresponds to a commit and a snapshot digest.
3. Builds the official adapter against that snapshot with CMake, optional libraries forced OFF, and
   FetchContent disconnected; checks the cache and the binary.
4. Optionally builds a second AddressSanitizer + UBSan binary from the same snapshot.
5. Makes a fresh `git archive` of the pinned harness in the output directory, copies the binaries into
   `lectores/bin/` and `lectores/bin-asan/`, symlinks the read-only PDFs and reference answers, and
   generates the conformance and hostile/fuzz corpora there.
6. Runs the unmodified official modules (`arena.py medir`, `conformidad.py`, `interactividad.py`,
   `estabilidad.py`) with three in-memory patches for Linux (below) and the output redactor.
7. Writes `informe.json` and `informe.md` plus redacted copies of the raw harness rows, then re-verifies
   the inputs and the clone, proves the clone did not change, and removes the heavy work directory.

## Five axes

The definitions mirror `docs/visor.js` of the pinned harness (`a667c10`).

| axis | official rule | local measurement |
|---|---|---|
| performance | a session counts when the page step is `ok` (`valor_paso`, including `veredictos.json`) | `arena.medir` on the 15 sessions, 300 s and 24 GB caps |
| fidelity | mean of `max(0, 1 - dif/16)` over sessions with a calculable reference | mean absolute RGB difference against `referencia_*.ppm`, 8 sessions |
| conformance | features whose solid page colour matches the known target (`clase == bien`) | `conformidad.medir` on the 33 generated tests |
| interactivity | mean of four notes: scroll, jump, zoom, giant | `interactividad.medir` on `pergamino` + `abismo` |
| stability | cases where the normal run and the ASan run both end in `aguanta` with no sanitizer report | `estabilidad.medir` on the 24 hostile cases, normal + ASan, plus 150 fuzz files per pass |

The overall figure (official "media") is the mean of the five normalised axes and is reported only when
every axis ran in full. Any subset run is marked `partial` and has no overall figure.

## Requirements and inputs

Linux with Python 3.10+ and numpy, `git`, `cmake` 3.22+, a C compiler with AddressSanitizer and
libasan, and the pinned materials in `.tmp/latest-arena` (override with `--inputs`):

| path | what |
|---|---|
| `.tmp/latest-arena/pdf-arena/` | read-only clone of `https://github.com/devruso-php-caca/pdf-arena` at `a667c10` (tree `ebbe4ec...`), tracked files clean, origin set to upstream |
| `.tmp/latest-arena/MANIFEST.sha256` | sha256 of every generated input, reference, PPM and result (56 entries) |
| `.tmp/latest-arena/pdf-arena/out/` | generated `singularidad_*.pdf` for seed 836952754 and `medidas/referencia_*.ppm` |

Those inputs come from the official generator at the round seed
(`python3 generar.py todos --semilla 836952754`, `medir/referencia.py`), are several GB and are not in
git. The arguments that can point elsewhere are `--repo`, `--inputs`, `--harness` and `--source-ref`.
`verify` checks them without building anything and exits non-zero on any mismatch.

## Provision fresh inputs

With Git, Python 3.10+, NumPy and 4 GB free, choose **one** source:

```sh
python3 tools/arena_provision.py --from-clone /path/to/pdf-arena  # offline, must contain a667c10
python3 tools/arena_provision.py --fetch                          # explicitly allow GitHub access
```

The helper creates `.tmp/arena-inputs` (override with `--inputs DIR`; must not exist).
It checks the 13 PDFs and 8 reference PPMs against a pinned 21-file manifest, excluding
machine-specific artifacts. Use the printed `verify` and `run` commands: they set `--inputs`
and `--expected-manifest-sha` without changing the evaluator's 56-file default.

## Options

| option | meaning |
|---|---|
| `--out DIR` | output directory; default `build/arena-local/<commit7>`. A non-empty directory is refused unless `--force` and it was created by this tool. |
| `--axes a,b` | subset of `performance,fidelity,conformance,interactivity,stability` (partial run) |
| `--source-ref REF` | committed git ref to archive and build; default `HEAD` |
| `--timeout`, `--memory-gb` | performance caps; defaults are the official 300 s and 24 GB |
| `--conformance-timeout`, `--interactivity-timeout`, `--stability-timeout`, `--fuzz-n` | other official limits; defaults 30 s, 120 s, 45 s, 150 |
| `--no-sanitizer` | turn OFF the ASan+UBSan build and the ASan stability pass (stability is then partial) |
| `--no-official` | turn OFF the comparison with the published official round |
| `--no-fuzz` | skip the fuzz files (partial run) |
| `--pdfs`, `--pruebas`, `--casos` | subsets for development (partial run, never official numbers) |
| `--keep-work`, `--keep-ppm` | keep `<out>/work` (snapshot, builds, evaluation copy) and/or copy rendered PPMs into `evidence/ppm` |
| `--jobs N` | parallel build jobs (default 8) |

Optional things are on by default and can be switched OFF explicitly: the sanitizer (`--no-sanitizer`),
the official comparison (`--no-official`), the fuzz pass (`--no-fuzz`). The optional engine libraries
(FreeType, OpenJPEG, JBIG2DEC, LCMS2) are not optional here: the official adapter forces them OFF and
the run asserts `=OFF` in `CMakeCache.txt`, `FETCHCONTENT_FULLY_DISCONNECTED=ON`, the snapshot as source
directory, and that the release binary links no optional library.

## Output

```
OUT/
  informe.json, informe.md        redacted report (machine-readable and readable)
  evidence/*.jsonl                redacted raw rows: resultados, conformidad, interactividad, estabilidad
  evidence/ppm/                   only with --keep-ppm
  logs/build-release.log, build-sanitizer.log, corpora.log   redacted build and generator logs
  work/                           only with --keep-work (snapshot, builds, evaluation copy, PPMs)
```

Exit codes: `0` finished with all integrity checks passing (some cases may still fail for the engine:
those are results), `2` build or harness error, `3` integrity check failed.

## Integrity

- **Harness pin**: `HEAD` equals `a667c10...`, `HEAD^{tree}` equals `ebbe4ec...`, tracked files clean,
  origin equals upstream, `docs/datos.js` digest equals the pinned one. On any mismatch the run stops.
- **Inputs**: the MANIFEST's own sha256 must match the selected pin, then all listed files are hashed.
  Verified before the run and again after it.
- **Read-only clone**: every file under the clone (except `.git`) is fingerprinted (size, mtime) before
  and after; the clone must come out byte-for-byte the same. Nothing is ever extracted or generated in it.
- **Clean committed source**: the snapshot is a `git archive` of the commit, checked to contain exactly
  the files of the commit tree and re-hashed after the run; the dirty worktree is irrelevant.
- **Build**: CMake cache as described above; the binary's reported `motor` version must carry the commit
  prefix; the sanitizer binary must link libasan, the release binary no sanitizer runtime and no optional
  library.
- **No publishing**: no site data is generated, no git write command runs, no network is used. The report
  states this and the clone fingerprint proves the site files did not change.

## Linux metrics

The official harness assumes macOS. Three in-memory patches make its numbers correct on Linux without
editing a single harness line:

1. `os.wait4` wrapper: Linux reports `ru_maxrss` in KiB, macOS in bytes, and the official code divides by
   `2**20`. The wrapper multiplies `ru_maxrss` by 1024 on Linux so RSS is no longer 1024x too small.
2. `arena.huella_grupo`: the official version returns 0 off macOS, so the memory cap never fired. The
   replacement sums the resident size of every process in the process group from `/proc/<pid>/statm`.
3. `arena.maquina`: the official version returns `?` on Linux. The replacement reads the CPU model from
   `/proc/cpuinfo` and RAM from `/proc/meminfo`.

The report records these fixes under `linux_metrics`.

## Output redaction

The harness's `limpiar` is replaced by a redactor and the report is redacted again before writing. Local
absolute paths (output, work, evaluation copy, snapshot, builds, harness, inputs, repository, home) become
placeholders (`<out>`, `<eval>`, `<harness>`, `<inputs>`, `.`, `~`), any remaining `/home/<name>` or
`/Users/<name>` becomes `~/...`, the user name becomes `<user>` and host names become `<host>`. Names only
match as whole tokens, so ordinary words are untouched. The raw rows in `evidence/` and the logs are
written through the same redactor.

## Published official round (optional comparison)

When enabled, the report adds the published data for `kret-pdf-engine` read from the pinned clone
(`docs/datos.js`, `docs/conformidad.js`, `docs/interactividad.js`, `docs/estabilidad.js` and the official
rows tagged `arena-5f0974a`): per-session page, real, CPU, RSS and dif next to the local values, and each
published axis ratio. The published round was measured on another machine with an older engine build, so
the comparison is informative, not pass/fail. With `--no-official` the `official` block is `null`.

## Tests

```sh
python3 tests/test_arena_provision.py -v        # provisioning, no downloads
python3 tests/test_arena_local.py -v            # 41 tests, includes one real partial CLI run (about 35 s, one build)
ARENA_LOCAL_SLOW=0 python3 tests/test_arena_local.py -v   # unit tests only (about 5 s)
```

The suite covers redaction (paths, boundaries, user and host tokens, real identity, nested objects),
Linux metrics (rusage factor, bytes conversion against `/proc/<pid>/status`, group footprint isolation,
machine string from real and fake `/proc`), MANIFEST parsing and tamper detection, snapshot digest
against the documented shell recipe, `git archive` versus a dirty worktree, official scoring rules,
build-cache verification, output-directory safety, and one end-to-end CLI run that checks report
contents, evidence rows, absence of local paths or identity in every published output, untouched inputs
and the `verify` subcommand.

## Limits

- Numbers depend on the machine and its load; the report records kernel, CPU model, RAM and CMake
  version, and the local raw rows keep per-case timings.
- The local source ref is normally newer than the published `arena-5f0974a` build, so local and published
  figures legitimately differ.
- The full run takes several minutes, dominated by the performance sessions (the 300 s cap applies per
  session); a fast partial check is `--axes conformance --pruebas capa_oculta --no-sanitizer --no-official`.
- The corpus generators (`conforme.py`, `hostil.py`) run from the evaluation copy and need the same Python
  with numpy for the harness itself.
