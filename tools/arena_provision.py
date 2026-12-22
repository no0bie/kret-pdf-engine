#!/usr/bin/env python3
"""Generate and verify local arena inputs (Python 3.10+, NumPy, git, 5 GB free).

Use --from-clone PATH offline or explicitly allow an upstream download with --fetch.
Pin exactly the 14 PDFs (13 arena monsters plus pergamino), the out/rondas.json round-id
map and the 14 reference PPMs under out/medidas/referencias/<seed>/, as a 29-file manifest.
The PDFs carry a hidden %ronda id (HMAC with the clone's private out/.clave_ronda key),
so a fresh clone writes a new key and its manifest digest is new; pass the printed digest
to the evaluator, or --expected-manifest-sha to pin a previously recorded one.
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

import arena_local as arena


# Optional SHA-256 pin for a previously recorded manifest. A fresh clone writes its own private
# out/.clave_ronda key, so its %ronda ids and manifest digest are new unless the key is reused.
INPUT_SHA256 = None


def generate(root, source, expected_manifest_sha=None):
    harness = root / "pdf-arena"
    harness.mkdir()
    env = dict(os.environ, GIT_ALLOW_PROTOCOL="file" if source else "https")

    def git(*args):
        subprocess.run(["git", *args], cwd=harness, env=env, check=True)

    git("init", "-q")
    git("remote", "add", "origin", arena.UPSTREAM)
    git("fetch", "--no-tags", "--depth=1", source.as_uri() if source else "origin", arena.PIN_COMMIT)
    git("checkout", "-q", "--detach", arena.PIN_COMMIT)
    arena.verify_harness(harness)
    subprocess.run([sys.executable, "-B", "generar.py", "todos", "--semilla", str(arena.SEED)],
                   cwd=harness, check=True)
    subprocess.run([sys.executable, "-B", "medir/referencia.py"], cwd=harness, check=True)
    arena.verify_harness(harness)
    out = harness / "out"
    pdfs = sorted(out.glob("singularidad_*.pdf"))
    refs = sorted((out / "medidas" / "referencias" / str(arena.SEED)).glob("referencia_*.ppm"))
    rondas = out / "rondas.json"
    if len(pdfs) != 14 or len(refs) != 14 or not rondas.is_file():
        raise RuntimeError(f"incomplete generated inputs: {len(pdfs)} PDFs, {len(refs)} references, "
                           f"rondas.json {'present' if rondas.is_file() else 'missing'}")
    files = [*pdfs, rondas, *refs]
    with (root / "MANIFEST.sha256").open("x", encoding="utf-8") as manifest:
        for path in files:
            print(arena.sha256_file(path), path.relative_to(root), sep="  ", file=manifest)
    return arena.verify_inputs(root, expected_manifest_sha)["manifest_sha256"]


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--from-clone", type=Path, help="local pdf-arena git repository containing the pin")
    source.add_argument("--fetch", action="store_true", help="download the pinned commit from GitHub")
    parser.add_argument("--inputs", type=Path, default=Path(__file__).resolve().parents[1] / ".tmp/arena-inputs",
                        help="new input directory (default: .tmp/arena-inputs)")
    parser.add_argument("--expected-manifest-sha", default=INPUT_SHA256,
                        help="optional digest to require from the generated manifest")
    args = parser.parse_args()
    target = args.inputs.absolute()
    if os.path.lexists(target):
        parser.error(f"refusing to overwrite {target}")
    if args.from_clone and not args.from_clone.is_dir():
        parser.error("--from-clone must point to a local repository")
    try:
        import numpy  # noqa: F401 - required by medir/referencia.py
    except ImportError:
        parser.error("install NumPy before provisioning")
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
        root = Path(tmp) / "inputs"
        root.mkdir()
        manifest_sha = generate(root, args.from_clone.resolve() if args.from_clone else None,
                                args.expected_manifest_sha)
        root.rename(target)
    for command in ("verify", "run"):
        print(shlex.join([sys.executable, str(Path(arena.__file__).resolve()), command,
                          "--inputs", str(target), "--expected-manifest-sha", manifest_sha]))


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        sys.exit(f"arena_provision: {exc}")
