#!/usr/bin/env python3
"""Generate and verify local arena inputs (Python 3.10+, NumPy, git, 4 GB free).

Use --from-clone PATH offline or explicitly allow an upstream download with --fetch.
Pin exactly the 14 PDFs (13 arena monsters plus pergamino) and 9 reference PPMs
written by the official generators at the Dec 21 round commit, as a 23-file manifest.
The evaluator's MANIFEST_SHA256 is the digest of this same manifest.
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

import arena_local as arena


# SHA-256 of the pinned 23-line manifest (14 singularidad PDFs + 9 referencia PPMs, path order).
INPUT_SHA256 = "e1ec5f34d66be5609684aec90f0b37c382fa06da2870838dd0d742bcea69e564"


def generate(root, source):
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
    files = sorted(out.glob("singularidad_*.pdf")) + sorted(out.glob("medidas/referencia_*.ppm"))
    with (root / "MANIFEST.sha256").open("x", encoding="utf-8") as manifest:
        for path in files:
            print(arena.sha256_file(path), path.relative_to(root), sep="  ", file=manifest)
    arena.verify_inputs(root, INPUT_SHA256)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--from-clone", type=Path, help="local pdf-arena git repository containing the pin")
    source.add_argument("--fetch", action="store_true", help="download the pinned commit from GitHub")
    parser.add_argument("--inputs", type=Path, default=Path(__file__).resolve().parents[1] / ".tmp/arena-inputs",
                        help="new input directory (default: .tmp/arena-inputs)")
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
        generate(root, args.from_clone.resolve() if args.from_clone else None)
        root.rename(target)
    for command in ("verify", "run"):
        print(shlex.join([sys.executable, str(Path(arena.__file__).resolve()), command,
                          "--inputs", str(target), "--expected-manifest-sha", INPUT_SHA256]))


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        sys.exit(f"arena_provision: {exc}")
