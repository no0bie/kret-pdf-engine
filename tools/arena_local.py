#!/usr/bin/env python3
"""Local five-axis evaluation of kret-pdf-engine on the official pdf-arena harness.

One command builds the engine from a clean committed source snapshot (git archive), verifies the
pinned upstream harness and its generated inputs, measures the five axes the official site scores
(performance, fidelity, conformance, interactivity, stability), and writes a redacted report.

Nothing is published and the upstream clone and its generated inputs are only read:
  * the harness is used through a fresh `git archive` of the pinned commit, never from the clone;
  * generated PDFs and reference answers are symlinked read-only into that evaluation copy;
  * the clone is fingerprinted before and after, and MANIFEST.sha256 is verified before and after;
  * optional libraries are forced OFF by the official adapter and that is checked in CMakeCache;
  * AddressSanitizer + UBSan are a separate build and a separate stability pass (on by default,
    switch off with --no-sanitizer).

Run `python3 tools/arena_local.py --help` or read docs/arena-local.md.
"""
from __future__ import annotations

import argparse
import datetime
import getpass
import hashlib
import json
import os
import platform
import re
import shutil
import socket
import subprocess
import sys
import time

# --------------------------------------------------------------------------------------------- pin

TOOL_VERSION = "1.4"
UPSTREAM = "https://github.com/devruso-php-caca/pdf-arena"
PIN_COMMIT = "8b977ca26eb49211c06e094b54c243c15538f957"
PIN_TREE = "9b6fa024436cd54fc4f0bf5c0a978f4c26d6d26c"
MANIFEST_SHA256 = "1e4c71a5983d3f38a4b2608b04a689953405b89f84e0672ae85999df17395ad4"
DATOS_JS_SHA256 = "5a8e2d9ca15435b1fa0a3d9f6b69e2a80eef3900fcaa6cfae2aaee5201461d4b"
SEED = 186718383
PERF_TOTAL = 16  # official sessions: 13 PDFS + infinito aleatoria/honda + babel zoom
FID_TOTAL = 14  # sessions with a reference PPM (9 previous + fractal, gigapixel, 3 infinito)
CONF_TOTAL = 56
STAB_TOTAL = 26  # hostile cases (normal + ASan each)
READER = "kret-pdf-engine"
OFFICIAL_REF = "arena-5f0974a"  # published kret build the official round measured
GITIGNORED_DIRS = ("__pycache__",)
FID_D = 16.0  # official fidelity constant (docs/visor.js)
EST_PESO = {"aguanta": 0, "memoria": 1, "cuelgue": 2, "cierre": 3}  # official stability weights
AXES = ("performance", "fidelity", "conformance", "interactivity", "stability")
INTERACTIVITY_SUBTESTS = ("scroll", "salto", "zoom", "gigante")
INTERACTIVITY_RUN_CHOICES = (1, 3)  # 1 = official single run (default); 3 = median of three official runs
OFFICIAL_TESTS_REF = ("base_devicergb", "filtro_flate_pred", "capa_oculta")
OPTIONAL_LIBS = ("KRET_PDF_FREETYPE", "KRET_PDF_OPENJPEG", "KRET_PDF_JBIG2DEC", "KRET_PDF_LCMS2")
# libcrypto.so is OpenSSL 3+ Crypto, an unconditional engine dependency for PDF
# decryption. ldd also lists libcrypto's own runtime dependencies: some OpenSSL
# builds (4.x) link libbrotli*/libzstd for compression, so those are allowed only
# as transitive libraries (the engine never links them). libssl, the optional
# libraries and any other shared library stay rejected.
RELEASE_LIBS_ALLOWED = ("linux-vdso", "libm.so", "libz.so", "libc.so", "libpthread.so", "libdl.so",
                        "librt.so", "libgcc_s.so", "ld-linux", "libcrypto.so",
                        "libbrotli", "libzstd.so")
SANITIZER_LIBS_REQUIRED = ("libasan.so",)


class IntegrityError(RuntimeError):
    """A pin, manifest, build or read-only check failed. Never caught silently."""


# --------------------------------------------------------------------------------------------- basics

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sh(cmd, cwd=None, env=None, check=True, timeout=None, stdin=None):
    """Run a command and return (rc, stdout, stderr) as text. On failure the error names the command."""
    proc = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                          timeout=timeout, input=stdin)
    if check and proc.returncode != 0:
        tail = "\n".join((proc.stderr or proc.stdout or "").splitlines()[-12:])
        raise RuntimeError(f"command failed ({proc.returncode}): {' '.join(map(str, cmd))}\n{tail}")
    return proc.returncode, proc.stdout or "", proc.stderr or ""


def git_out(repo, *args, check=True):
    return sh(["git", "-C", repo, *args], check=check)[1].strip()


def utcnow():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")


# --------------------------------------------------------------------------------------------- redaction

_PATH_HOME_RE = re.compile(r"/(?:home|Users)/[^/\s:'\"\)\],]+")


def build_redactor(mappings=(), user=None, hosts=()):
    """Return a function that removes local paths, user names and host names from text.

    `mappings` is a list of (absolute path, placeholder); longest paths win, and a path only matches
    at a boundary (so /home/a/out does not rewrite /home/a/output). Remaining /home/<name> or
    /Users/<name> paths become ~/<rest>. The user name and host names are replaced with tags when
    they are long enough not to be ordinary words.
    """
    pairs = sorted(((os.path.abspath(p), tag) for p, tag in mappings if p), key=lambda x: -len(x[0]))

    def redact(text):
        if not isinstance(text, str) or not text:
            return text
        for path, tag in pairs:
            for variant in {path, os.path.realpath(path)}:
                pattern = re.compile(re.escape(variant) + r"(?=$|[^A-Za-z0-9_.-])")
                text = pattern.sub(tag, text)
        text = _PATH_HOME_RE.sub("~", text)
        if user and len(user) >= 3:
            text = re.sub(r"(?<![\w.-])" + re.escape(user) + r"(?![\w.-])", "<user>", text)
        for host in hosts:
            if host and len(host) >= 3 and host.lower() != "localhost":
                text = re.sub(r"(?<![\w.-])" + re.escape(host) + r"(?![\w.-])", "<host>", text, flags=re.IGNORECASE)
        return text

    return redact


def redact_obj(obj, redact):
    if isinstance(obj, str):
        return redact(obj)
    if isinstance(obj, list):
        return [redact_obj(x, redact) for x in obj]
    if isinstance(obj, dict):
        return {k: redact_obj(v, redact) for k, v in obj.items()}
    return obj


def current_identity():
    user = os.environ.get("USER") or os.environ.get("LOGNAME") or getpass.getuser()
    names = {socket.gethostname(), socket.getfqdn()}
    for n in list(names):
        names.add(n.split(".")[0])
    return user, sorted(n for n in names if n)


# --------------------------------------------------------------------------------------------- linux metrics

class RusageBytes:
    """Read-only struct_rusage view whose ru_maxrss is in bytes, as the official code expects (macOS)."""

    def __init__(self, usage, factor):
        self._usage = usage
        self.ru_maxrss = usage.ru_maxrss * factor

    def __getattr__(self, name):
        return getattr(self._usage, name)


def wait4_factor(platform_name=None):
    """ru_maxrss units: Linux reports KiB, macOS reports bytes. Official code divides by 2**20."""
    name = sys.platform if platform_name is None else platform_name
    return 1024 if name.startswith("linux") else 1


def install_wait4_bytes(os_module=None, platform_name=None):
    """Make os.wait4 return ru_maxrss in bytes (idempotent). Fixes the 1024x-too-small Linux RSS."""
    os_module = os_module or os
    if getattr(os_module.wait4, "_arena_local_bytes", False):
        return os_module.wait4
    original = os_module.wait4
    factor = wait4_factor(platform_name)

    def wait4(pid, options):
        p, status, usage = original(pid, options)
        return p, status, RusageBytes(usage, factor)

    wait4._arena_local_bytes = True
    wait4._original = original
    os_module.wait4 = wait4
    return wait4


def huella_grupo_linux(pgid, proc_root="/proc", page_size=None):
    """Resident bytes of every process in process group `pgid`, read from /proc (official returns 0 off macOS)."""
    page_size = page_size or os.sysconf("SC_PAGE_SIZE")
    total = 0
    try:
        names = os.listdir(proc_root)
    except OSError:
        return 0
    for name in names:
        if not name.isdigit():
            continue
        try:
            with open(os.path.join(proc_root, name, "stat"), "rb") as f:
                stat = f.read()
            tail = stat[stat.rfind(b")") + 2:].split()
            if int(tail[2]) != pgid:
                continue
            with open(os.path.join(proc_root, name, "statm"), "rb") as f:
                rss_pages = int(f.read().split()[1])
            total += rss_pages * page_size
        except (OSError, ValueError, IndexError):
            continue
    return total


def machine_string(proc_root="/proc", release=None):
    """CPU model and RAM from /proc, where the official maquina() returns '?' on Linux."""
    model = "?"
    kb = 0
    try:
        with open(os.path.join(proc_root, "cpuinfo")) as f:
            for line in f:
                if line.lower().startswith("model name"):
                    model = line.split(":", 1)[1].strip()
                    break
        with open(os.path.join(proc_root, "meminfo")) as f:
            kb = int(f.readline().split()[1])
    except (OSError, ValueError, IndexError):
        pass
    release = release or platform.release()
    return f"{model}, {kb // 2**20} GB (Linux {release})"


def linux_metrics_report():
    return {
        "rusage": "os.wait4 wrapper: ru_maxrss KiB x 1024 = bytes before the official / 2**20 (Linux fix)",
        "footprint": "arena.huella_grupo reads RSS of the process group from /proc (official: 0 on Linux)",
        "machine": "arena.maquina reads /proc/cpuinfo and /proc/meminfo (official: '?' on Linux)",
        "platform": sys.platform,
        "kernel": platform.release(),
    }


# --------------------------------------------------------------------------------------------- integrity

def snapshot_digest(root):
    """Same recipe recorded in .tmp/latest-arena: find . -type f | sort | xargs sha256sum | sha256sum."""
    lines = []
    for base, dirs, files in os.walk(root):
        dirs.sort()
        for name in files:
            full = os.path.join(base, name)
            rel = "./" + os.path.relpath(full, root).replace(os.sep, "/")
            lines.append((rel, full))
    lines.sort(key=lambda x: x[0])
    h = hashlib.sha256()
    for rel, full in lines:
        h.update(f"{sha256_file(full)}  {rel}\n".encode())
    return h.hexdigest()


def parse_manifest(text):
    entries = []
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 1)
        if len(parts) != 2 or len(parts[0]) != 64:
            raise IntegrityError(f"malformed MANIFEST line: {raw!r}")
        rel = parts[1].strip()
        if rel.startswith("/") or ".." in rel.split("/"):
            raise IntegrityError(f"unsafe MANIFEST path: {rel!r}")
        entries.append((rel, parts[0].lower()))
    return entries


def verify_manifest(root, entries):
    """Return (checked, errors). Every listed file must exist and hash exactly as listed."""
    errors = []
    for rel, expected in entries:
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            errors.append({"path": rel, "problem": "missing"})
            continue
        actual = sha256_file(path)
        if actual != expected:
            errors.append({"path": rel, "problem": "sha256 mismatch", "expected": expected, "actual": actual})
    return len(entries), errors


def verify_inputs(inputs_dir, expected_manifest_sha=MANIFEST_SHA256):
    """Verify MANIFEST.sha256 itself and every file it lists. Read-only."""
    manifest = os.path.join(inputs_dir, "MANIFEST.sha256")
    if not os.path.isfile(manifest):
        raise IntegrityError(f"missing {manifest}: generated inputs and their manifest are required")
    actual_manifest = sha256_file(manifest)
    if expected_manifest_sha and actual_manifest != expected_manifest_sha:
        raise IntegrityError(f"MANIFEST.sha256 changed: {actual_manifest} != pinned {expected_manifest_sha}")
    entries = parse_manifest(open(manifest, encoding="utf-8").read())
    checked, errors = verify_manifest(inputs_dir, entries)
    if errors:
        detail = "; ".join(f"{e['path']} ({e['problem']})" for e in errors[:6])
        raise IntegrityError(f"{len(errors)} input files failed verification: {detail}")
    return {"manifest_sha256": actual_manifest, "files": checked}


def verify_harness(harness, expected_commit=PIN_COMMIT, expected_tree=PIN_TREE, upstream=UPSTREAM):
    """The harness clone must be the pinned commit, its tree, tracked files clean, origin = upstream."""
    if not os.path.isdir(harness):
        raise IntegrityError(
            f"pinned harness not found at {harness}; clone {upstream} and check out {expected_commit}")
    if not os.path.isdir(os.path.join(harness, ".git")):
        raise IntegrityError(f"{harness} is not a git clone of {upstream}")
    head = git_out(harness, "rev-parse", "HEAD")
    if head != expected_commit:
        raise IntegrityError(f"harness HEAD is {head}, expected pin {expected_commit}")
    tree = git_out(harness, "rev-parse", "HEAD^{tree}")
    if expected_tree and tree != expected_tree:
        raise IntegrityError(f"harness tree is {tree}, expected {expected_tree}")
    dirty = git_out(harness, "status", "--porcelain", "--untracked-files=no")
    if dirty:
        raise IntegrityError(f"harness has modified tracked files:\n{dirty}")
    origin = git_out(harness, "remote", "get-url", "origin", check=False)
    if origin.rstrip("/").removesuffix(".git") != upstream.rstrip("/").removesuffix(".git"):
        raise IntegrityError(f"harness origin is {origin!r}, expected {upstream}")
    datos = os.path.join(harness, "docs", "datos.js")
    if os.path.isfile(datos) and DATOS_JS_SHA256 and sha256_file(datos) != DATOS_JS_SHA256:
        raise IntegrityError("harness docs/datos.js does not match the pinned digest")
    return {"url": upstream, "commit": head, "tree": tree, "origin": origin, "tracked_clean": True}


def fingerprint_tree(root, exclude=(".git",)):
    """Relative path -> (size, mtime_ns) for every file; used to prove the clone was read-only."""
    out = {}
    for base, dirs, files in os.walk(root):
        rel_base = os.path.relpath(base, root)
        if rel_base == ".":
            dirs[:] = [d for d in dirs if d not in exclude]
        for name in files:
            full = os.path.join(base, name)
            rel = os.path.relpath(full, root).replace(os.sep, "/")
            try:
                st = os.stat(full, follow_symlinks=False)
            except OSError:
                out[rel] = ["missing", 0]
                continue
            out[rel] = ["symlink" if os.path.islink(full) else "file", st.st_size, st.st_mtime_ns]
    return out


def fingerprint_diff(before, after):
    problems = []
    for rel in sorted(set(before) | set(after)):
        if rel not in before:
            problems.append(f"new: {rel}")
        elif rel not in after:
            problems.append(f"removed: {rel}")
        elif before[rel] != after[rel]:
            problems.append(f"changed: {rel}")
        if len(problems) >= 8:
            break
    return problems


# --------------------------------------------------------------------------------------------- source snapshot

def prepare_snapshot(repo, ref, dest):
    """Extract `ref` with git archive (committed tree only; the dirty worktree is never used)."""
    commit = git_out(repo, "rev-parse", f"{ref}^{{commit}}")
    tree = git_out(repo, "rev-parse", f"{commit}^{{tree}}")
    if os.path.exists(dest) and os.listdir(dest):
        raise RuntimeError(f"snapshot directory not empty: {dest}")
    os.makedirs(dest, exist_ok=True)
    archive = subprocess.Popen(["git", "-C", repo, "archive", "--format=tar", commit], stdout=subprocess.PIPE)
    extract = subprocess.run(["tar", "-x", "-C", dest], stdin=archive.stdout)
    archive.stdout.close()
    if archive.wait() != 0 or extract.returncode != 0:
        raise RuntimeError(f"git archive {commit} failed")
    entries = git_out(repo, "ls-tree", "-r", "--name-only", commit).splitlines()
    files = []
    for base, dirs, names in os.walk(dest):
        dirs.sort()
        files.extend(os.path.join(base, n) for n in names)
    if len(files) != len(entries):
        raise IntegrityError(f"snapshot has {len(files)} files, commit tree lists {len(entries)}")
    return {"ref": ref, "commit": commit, "tree": tree, "short": commit[:7],
            "digest": snapshot_digest(dest), "files": len(files)}


# --------------------------------------------------------------------------------------------- build

def build_engine(adapter_dir, snapshot_dir, ref_label, build_dir, bin_dir, sanitizer, jobs, log_path, redact):
    """Configure and build the official adapter against our snapshot. Optional libraries stay OFF."""
    cfg = ["cmake", "-S", adapter_dir, "-B", build_dir, "-DCMAKE_BUILD_TYPE=Release",
           f"-DKRET_PDF_ENGINE_FUENTE={snapshot_dir}", f"-DKRET_PDF_ENGINE_REF={ref_label}",
           "-DFETCHCONTENT_FULLY_DISCONNECTED=ON", f"-DCMAKE_RUNTIME_OUTPUT_DIRECTORY={bin_dir}"]
    if sanitizer:
        flags = "-fsanitize=address,undefined -fno-omit-frame-pointer -g -fno-sanitize-recover=all"
        cfg += [f"-DCMAKE_C_FLAGS={flags}", f"-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address,undefined"]
    logs = []
    for cmd in (cfg, ["cmake", "--build", build_dir, "--parallel", str(jobs)]):
        rc, out, err = sh(cmd, check=False)
        logs.append(f"$ {' '.join(cmd)}\n{out}{err}\n")
        if rc != 0:
            os.makedirs(os.path.dirname(log_path), exist_ok=True)
            with open(log_path, "w", encoding="utf-8") as f:
                f.write(redact("".join(logs)))
            raise RuntimeError(f"build failed ({'sanitizer' if sanitizer else 'release'}); see {log_path}")
    os.makedirs(os.path.dirname(log_path), exist_ok=True)
    with open(log_path, "w", encoding="utf-8") as f:
        f.write(redact("".join(logs)))
    binary = os.path.join(bin_dir, READER)
    if not os.path.isfile(binary):
        raise RuntimeError(f"build did not produce {binary}")
    return binary


def parse_cmake_cache(path):
    values = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.startswith("#") or "=" not in line:
                continue
            key, value = line.rstrip("\n").split("=", 1)
            values[key.split(":", 1)[0]] = value
    return values


def shared_libraries(binary):
    rc, out, _ = sh(["ldd", binary], check=False)
    if rc != 0:
        return None
    libs = []
    for line in out.splitlines():
        name = line.strip().split(" ")[0]
        if name:
            libs.append(os.path.basename(name))
    return libs


def verify_build(build_dir, binary, snapshot_dir, ref_label, sanitizer, probe_version="__skip__"):
    """Check the build really used our snapshot, optional libraries OFF, and only allowed shared libs."""
    cache_path = os.path.join(build_dir, "CMakeCache.txt")
    cache = parse_cmake_cache(cache_path)
    problems = []
    for opt in OPTIONAL_LIBS:
        if cache.get(opt) != "OFF":
            problems.append(f"{opt}={cache.get(opt)} (must be OFF)")
    if cache.get("FETCHCONTENT_FULLY_DISCONNECTED") != "ON":
        problems.append("FETCHCONTENT_FULLY_DISCONNECTED is not ON")
    if cache.get("FETCHCONTENT_SOURCE_DIR_KRET_PDF_ENGINE") != os.path.abspath(snapshot_dir):
        problems.append("FETCHCONTENT_SOURCE_DIR_KRET_PDF_ENGINE does not point to the snapshot")
    if cache.get("kret_pdf_engine_SOURCE_DIR") != os.path.abspath(snapshot_dir):
        problems.append("kret_pdf_engine_SOURCE_DIR does not point to the snapshot")
    if problems:
        raise IntegrityError("build integrity failed: " + "; ".join(problems))
    libs = shared_libraries(binary) if sys.platform.startswith("linux") else None
    if libs is not None:
        bad = [l for l in libs if any(t in l.lower() for t in ("freetype", "openjp", "jbig2", "lcms"))]
        if bad:
            problems.append("optional libraries linked: " + ", ".join(bad))
        if sanitizer:
            if not any(any(req in l for req in SANITIZER_LIBS_REQUIRED) for l in libs):
                problems.append("sanitizer binary does not link libasan")
        else:
            if any("asan" in l.lower() or "ubsan" in l.lower() for l in libs):
                problems.append("release binary unexpectedly links a sanitizer runtime")
            if not all(any(l.startswith(a) or a in l for a in RELEASE_LIBS_ALLOWED) for l in libs):
                problems.append("unexpected shared library: " + ", ".join(libs))
    if problems:
        raise IntegrityError("build integrity failed: " + "; ".join(problems))
    info = {"sanitizer": sanitizer, "binary_sha256": sha256_file(binary), "binary_bytes": os.path.getsize(binary),
            "optional_libraries_off": list(OPTIONAL_LIBS), "fetchcontent_disconnected": True,
            "shared_libraries": libs, "cmake_cache": cache_path}
    if probe_version != "__skip__":
        info["reported_version"] = probe_version
        if not probe_version or ref_label not in probe_version:
            raise IntegrityError(f"binary reports {probe_version!r}, expected it to carry ref {ref_label!r}")
    return info


# --------------------------------------------------------------------------------------------- eval copy

def extract_archive(harness, commit, dest):
    if os.path.exists(dest) and os.listdir(dest):
        raise RuntimeError(f"evaluation directory not empty: {dest}")
    os.makedirs(dest, exist_ok=True)
    archive = subprocess.Popen(["git", "-C", harness, "archive", "--format=tar", commit], stdout=subprocess.PIPE)
    extract = subprocess.run(["tar", "-x", "-C", dest], stdin=archive.stdout)
    archive.stdout.close()
    if archive.wait() != 0 or extract.returncode != 0:
        raise RuntimeError(f"git archive {commit} failed")


def load_rondas(pdfs_dir):
    """Read the optional out/rondas.json mapping hidden %ronda ids to their seed."""
    path = os.path.join(pdfs_dir, "rondas.json")
    if not os.path.isfile(path):
        return {}
    try:
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
    except (OSError, ValueError) as exc:
        raise IntegrityError(f"rondas.json is not valid JSON: {exc}")
    if not isinstance(data, dict):
        raise IntegrityError("rondas.json must be a JSON object")
    return {str(k): v for k, v in data.items()}


def pdf_seed_from_header(pdf_path, rondas):
    """Return the seed named by a PDF's %semilla or %ronda header, or None if absent."""
    with open(pdf_path, "rb") as f:
        m = re.search(rb"^%(semilla|ronda) (\w+)$", f.read(256), re.M)
    if not m:
        return None
    if m.group(1) == b"semilla":
        return int(m.group(2))
    rid = m.group(2).decode("ascii", "replace")
    seed = rondas.get(rid)
    if seed is None:
        raise IntegrityError(f"{os.path.basename(pdf_path)}: round id {rid} is not in rondas.json")
    try:
        return int(seed)
    except (TypeError, ValueError):
        raise IntegrityError(f"rondas.json maps round id {rid} to a non-integer seed")


def prepare_eval(harness, eval_dir, binaries, inputs_out=None, seed=SEED):
    """Fresh git archive of the pinned harness plus our binaries; inputs symlinked, never written."""
    extract_archive(harness, PIN_COMMIT, eval_dir)
    inputs_out = inputs_out or os.path.join(harness, "out")
    out = os.path.join(eval_dir, "out")
    medidas = os.path.join(out, "medidas")
    os.makedirs(medidas, exist_ok=True)
    pdfs_dir = os.path.join(inputs_out)
    linked = {"pdfs": 0, "references": 0, "rondas": 0}
    pdf_names = []
    for name in sorted(os.listdir(pdfs_dir)):
        if name.startswith("singularidad_") and name.endswith(".pdf"):
            os.symlink(os.path.join(pdfs_dir, name), os.path.join(out, name))
            pdf_names.append(name)
            linked["pdfs"] += 1
    if linked["pdfs"] == 0:
        raise IntegrityError(f"no generated singularidad_*.pdf inputs in {pdfs_dir}")
    rondas = load_rondas(pdfs_dir)
    rondas_src = os.path.join(pdfs_dir, "rondas.json")
    if os.path.isfile(rondas_src):
        os.symlink(rondas_src, os.path.join(out, "rondas.json"))
        linked["rondas"] = 1
    # New layout: one reference answer set per seed under medidas/referencias/<seed>/.
    ref_dir = os.path.join(pdfs_dir, "medidas", "referencias", str(seed))
    if os.path.isdir(ref_dir):
        dest_dir = os.path.join(medidas, "referencias", str(seed))
        os.makedirs(dest_dir, exist_ok=True)
        for name in sorted(os.listdir(ref_dir)):
            if name.startswith("referencia_") and name.endswith(".ppm"):
                os.symlink(os.path.join(ref_dir, name), os.path.join(dest_dir, name))
                linked["references"] += 1
    # Legacy flat reference layout.
    flat_dir = os.path.join(pdfs_dir, "medidas")
    if os.path.isdir(flat_dir):
        for name in sorted(os.listdir(flat_dir)):
            if name.startswith("referencia_") and name.endswith(".ppm"):
                os.symlink(os.path.join(flat_dir, name), os.path.join(medidas, name))
                linked["references"] += 1
    for rel, path in binaries.items():
        if path:
            dest = os.path.join(eval_dir, "lectores", rel, READER)
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            shutil.copy2(path, dest)
            os.chmod(dest, 0o755)
    for name in ("resultados.jsonl", "conformidad.jsonl", "interactividad.jsonl", "estabilidad.jsonl"):
        with open(os.path.join(eval_dir, "medir", name), "w"):
            pass
    # Seed headers (%semilla or hidden %ronda via out/rondas.json) must all equal the pinned seed.
    for name in pdf_names:
        actual = pdf_seed_from_header(os.path.join(pdfs_dir, name), rondas)
        if actual != seed:
            raise IntegrityError(f"{name}: seed header missing or not {seed}")
    return {"eval_dir": eval_dir, "out_dir": out, "linked": linked}


def generate_corpora(eval_dir, log_path, redact, fuzz_n=150):
    """Generate the official conformance corpus and hostile/fuzz corpus inside the evaluation copy."""
    logs = []
    for name, cmd in (("conforme.py", [sys.executable, "conforme.py", "todos", "--out", "out/conforme"]),
                      ("hostil.py", [sys.executable, "hostil.py", "todos", "--out", "out/hostil", "--n", str(fuzz_n)])):
        rc, out, err = sh(cmd, cwd=eval_dir, check=False)
        logs.append(f"$ {' '.join(cmd)}\n{out}{err}\n")
        if rc != 0:
            with open(log_path, "w", encoding="utf-8") as f:
                f.write(redact("".join(logs)))
            raise RuntimeError(f"corpus generator {name} failed; see {log_path}")
    with open(log_path, "w", encoding="utf-8") as f:
        f.write(redact("".join(logs)))


# --------------------------------------------------------------------------------------------- scoring

def fidelity_score(difs, official_total=None):
    """Official rule: mean of max(0, 1 - dif/16) over sessions that produced a comparable render."""
    vals = [max(0.0, 1.0 - float(d) / FID_D) for d in difs if d is not None]
    return (sum(vals) / len(vals)) if vals else None


def reference_difference(a, b):
    """Official arena.diferencia rule: allow one pixel of rounding on non-square pages, then crop."""
    if a.shape != b.shape and all(abs(x - y) <= 1 for x, y in zip(a.shape, b.shape)):
        h, w = min(a.shape[0], b.shape[0]), min(a.shape[1], b.shape[1])
        a, b = a[:h, :w], b[:h, :w]
    if a.shape != b.shape:
        return None, None
    ad = abs(a - b)
    return round(float(ad.mean()), 3), round(float((ad.max(axis=2) == 0).mean()), 6)


def stability_effective(normal, asan=None):
    """Official rule (docs/visor.js): worst state of normal and ASan runs; a sanitizer report is a failure."""
    if normal is None and asan is None:
        return None
    san = bool((normal or {}).get("sanitizer") or (asan or {}).get("sanitizer"))
    estados = [e for e in ((normal or {}).get("estado"), (asan or {}).get("estado")) if e]
    worst = max(estados, key=lambda e: EST_PESO.get(e, 0)) if estados else "aguanta"
    if san and worst == "aguanta":
        worst = "cierre"
    return {"state": worst, "sanitizer_report": san, "stable": worst == "aguanta" and not san}


def axis_overall(axes, full):
    """Official overview media: mean of the five normalised axes, only when every axis is complete."""
    if not full:
        return None
    ratios = []
    for name in AXES:
        a = axes.get(name)
        if a is None or a.get("partial") or a.get("ratio") is None:
            return None
        ratios.append(a["ratio"])
    return sum(ratios) / len(ratios)


# --------------------------------------------------------------------------------------------- official round

def _read_js_assignment(path, prefix):
    text = open(path, encoding="utf-8").read()
    start = text.index("{")
    data, _ = json.JSONDecoder().raw_decode(text[start:])
    return data


def load_official(harness, seed=SEED):
    """Published official round data for kret-pdf-engine from the pinned clone (read-only)."""
    docs = os.path.join(harness, "docs")
    datos_path = os.path.join(docs, "datos.js")
    if not os.path.isfile(datos_path):
        return None
    try:
        datos = _read_js_assignment(datos_path, "window.ARENA")
        lector = next((l for l in datos.get("lectores", []) if l.get("id") == READER), {})
        official_seed = lector.get("semilla", seed)
        rows = {}
        for line in open(os.path.join(harness, "medir", "resultados.jsonl"), encoding="utf-8"):
            if not line.strip():
                continue
            r = json.loads(line)
            if r.get("lector") != READER or r.get("semilla") != official_seed:
                continue
            if OFFICIAL_REF in str((r.get("motor") or {}).get("version", "")):
                rows[(r["pdf"], r["sesion"])] = r
        sessions = {}
        ok_count = 0
        for key, v in datos.get("resultados", {}).items():
            if not key.startswith(READER + ":"):
                continue
            _, pdf, ses = key.split(":")
            r = rows.get((pdf, ses), {})
            sessions[f"{pdf}:{ses}"] = {
                "state": v.get("clase"), "page_s": v.get("pagina"), "open_s": v.get("abrir"),
                "real_s": r.get("real"), "cpu_s": v.get("cpu"), "rss_mb": v.get("rss_mb"),
                "dif": v.get("dif"), "limit_s": v.get("limite"), "date": v.get("fecha"),
            }
            if v.get("clase") == "ok":
                ok_count += 1
        n_sessions = len(sessions)
        axes = {"performance": {"ok": ok_count, "total": n_sessions,
                                "ratio": (ok_count / n_sessions) if n_sessions else None,
                                "pct": round(100 * ok_count / n_sessions, 1) if n_sessions else None}}
        difs = [v["dif"] for v in sessions.values() if v.get("dif") is not None]
        published_refs = sum(1 for p in datos.get("pruebas", []) for s in p.get("sesiones", [])
                             if s.get("referencia"))
        axes["fidelity"] = {"ratio": fidelity_score(difs), "attempted": len(difs), "of": published_refs}
        axes["fidelity"]["pct"] = None if axes["fidelity"]["ratio"] is None else round(100 * axes["fidelity"]["ratio"], 1)
        conf_path = os.path.join(docs, "conformidad.js")
        if os.path.isfile(conf_path):
            conf = _read_js_assignment(conf_path, "window.ARENA_CONFORMIDAD")
            tests = conf.get("pruebas", [])
            res = conf.get("resultados", {}).get(READER, {})
            passed = sum(1 for t in tests if (res.get(t["id"]) or {}).get("clase") == "bien")
            axes["conformance"] = {"passed": passed, "total": len(tests),
                                   "ratio": passed / len(tests) if tests else None}
        inter_path = os.path.join(docs, "interactividad.js")
        if os.path.isfile(inter_path):
            inter = _read_js_assignment(inter_path, "window.ARENA_INTERACTIVIDAD")
            r = inter.get("resultados", {}).get(READER)
            if r:
                axes["interactivity"] = {"score": r.get("inter"), "ms": r.get("ms"), "notes": r.get("notas"),
                                         "ratio": r.get("inter")}
        est_path = os.path.join(docs, "estabilidad.js")
        if os.path.isfile(est_path):
            est = _read_js_assignment(est_path, "window.ARENA_ESTABILIDAD")
            casos = [c["id"] for c in est.get("casos", [])]
            res = est.get("resultados", {}).get(READER, {})
            stable = 0
            for cid in casos:
                cell = res.get(cid)
                if cell:
                    eff = stability_effective(cell, cell.get("asan"))
                    if eff and eff["stable"]:
                        stable += 1
            axes["stability"] = {"stable": stable, "total": len(casos),
                                 "ratio": stable / len(casos) if casos else None,
                                 "fuzz": est.get("fuzz", {}).get(READER)}
        return {"engine": lector.get("nombre"), "machine": datos.get("maquina"), "limit_s": datos.get("limite"),
                "memory_gb": datos.get("memoria_gb"), "seed": official_seed,
                "updated": datos.get("actualizado"), "axes": axes, "sessions": sessions}
    except (OSError, ValueError, KeyError, IndexError):
        return None


# --------------------------------------------------------------------------------------------- harness run

def import_harness(eval_dir):
    """Import the unmodified official harness modules from the evaluation copy (one shared copy)."""
    medir = os.path.join(eval_dir, "medir")
    for p in (eval_dir, medir):
        while p in sys.path:
            sys.path.remove(p)
    sys.path.insert(0, eval_dir)
    sys.path.insert(0, medir)
    for name in ("arena", "estabilidad", "conformidad", "interactividad", "conforme", "hostil"):
        sys.modules.pop(name, None)
    import arena  # noqa: E402
    import conformidad  # noqa: E402
    import conforme  # noqa: E402
    import estabilidad  # noqa: E402
    import hostil  # noqa: E402
    import interactividad  # noqa: E402
    for mod in (arena, conformidad, estabilidad, interactividad):
        if not os.path.abspath(mod.__file__).startswith(os.path.abspath(eval_dir) + os.sep):
            raise IntegrityError(f"module {mod.__name__} was imported from outside the evaluation copy")
    return {"arena": arena, "conformidad": conformidad, "conforme": conforme, "estabilidad": estabilidad,
            "hostil": hostil, "interactividad": interactividad}


def install_shims(h, redact, memory_gb, machine=None):
    """Patch the harness in memory with the Linux metrics and the redactor; official files stay untouched."""
    install_wait4_bytes(os)
    arena = h["arena"]
    machine = machine or machine_string()
    arena.huella_grupo = lambda pgid: huella_grupo_linux(pgid)
    arena.maquina = lambda: machine
    arena.limpiar = redact
    arena.MEMORIA_GB = memory_gb
    return machine


def probe_version(binary, pdf, workdir, timeout=120, env_extra=None):
    """Run one cheap page through the adapter and read the version it reports in its `motor` event."""
    os.makedirs(workdir, exist_ok=True)
    prefix = os.path.join(workdir, "probe")
    env = dict(os.environ)
    if env_extra:
        env.update(env_extra)
    proc = subprocess.run([binary, pdf, "48", prefix, "1"], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, timeout=timeout, env=env, cwd=workdir)
    for line in proc.stdout.splitlines():
        try:
            ev = json.loads(line)
        except ValueError:
            continue
        if ev.get("paso") == "motor":
            return str(ev.get("version", ""))
    return None


def read_rows(path):
    rows = []
    if os.path.isfile(path):
        with open(path, encoding="utf-8") as f:
            for line in f:
                if line.strip():
                    rows.append(json.loads(line))
    return rows


def measure_performance(h, args, pdfs):
    arena = h["arena"]
    ns = argparse.Namespace(lectores=[READER], pdfs=list(pdfs), sesiones=None, limite=args.timeout)
    t0 = time.time()
    arena.medir(ns)
    elapsed = round(time.time() - t0, 1)
    rows = read_rows(arena.RESULTADOS)
    veredictos = arena.cargar_veredictos()
    sessions = {}
    for pdf, nombre, paginas in arena.SESIONES:
        if pdf not in pdfs:
            continue
        r = next((x for x in reversed(rows) if x.get("lector") == READER and x.get("pdf") == pdf
                  and x.get("sesion") == nombre), None)
        if r is None:
            continue
        n = paginas[0]
        clase, seg, motivo = arena.valor_paso(r, veredictos, "pagina", n)
        img = os.path.join(arena.IMAGENES, f"{READER}_{pdf}_p{n}.ppm")
        ref = arena.ruta_referencia(pdf, n, SEED)
        dif = iguales = None
        if os.path.exists(img) and ref and os.path.exists(ref):
            import numpy as np
            a = arena.leer_ppm(img).astype(np.int16)
            b = arena.leer_ppm(ref).astype(np.int16)
            dif, iguales = reference_difference(a, b)
        clase, motivo = arena.con_referencia(clase, motivo, pdf, dif)
        pasos = {p.get("paso") + (str(p["n"]) if "n" in p else ""): p for p in r.get("pasos", [])}
        uniforme = any(p.get("uniforme") for p in r.get("pasos", []))
        sessions[f"{pdf}:{nombre}"] = {
            "pdf": pdf, "session": nombre, "page": n, "state": r.get("estado"), "class": clase,
            "reason": motivo, "code": r.get("codigo"), "signal": r.get("senal"), "limit_s": r.get("limite"),
            "page_s": seg, "open_s": pasos.get("abrir", {}).get("s"), "real_s": r.get("real"),
            "cpu_s": r.get("cpu"), "rss_mb": r.get("rss_mb"), "uniform": uniforme,
            "engine": r.get("motor"), "dif": dif, "exact_pixel_fraction": iguales,
            "has_reference": bool(ref and os.path.exists(ref)),
            "ppm_sha256": sha256_file(img) if os.path.exists(img) else None,
            "stderr": r.get("stderr"),
        }
    return sessions, elapsed


def measure_conformance(h, args, tests):
    conf = h["conformidad"]
    ns = argparse.Namespace(lectores=[READER], pruebas=list(tests) if args.pruebas else None,
                            limite=args.conformance_timeout)
    conf.medir(ns)
    latest = conf.ultimos()
    out = {}
    for name in tests:
        r = latest.get((READER, name))
        if r is None:
            out[name] = {"class": "missing"}
            continue
        out[name] = {"class": r.get("clase"), "dif": r.get("dif"), "mean": r.get("medio"),
                     "target": r.get("objetivo"), "state": r.get("estado"), "signal": r.get("senal"),
                     "real_s": r.get("real"), "rss_mb": r.get("rss_mb"), "stderr": r.get("stderr")}
    return out


def _numeric_median(values):
    """Median of a non-empty list of numbers; None when empty or when any value is missing."""
    if not values or any(v is None for v in values):
        return None
    ordered = sorted(float(v) for v in values)
    mid = len(ordered) // 2
    if len(ordered) % 2:
        return ordered[mid]
    return (ordered[mid - 1] + ordered[mid]) / 2.0


def _interactivity_reading(inter, row):
    notes, score = inter.puntuar(row)
    return {"score": float(score), "notes": {k: float(notes.get(k, 0.0)) for k in INTERACTIVITY_SUBTESTS},
            "ms": {k: row.get(f"{k}_ms") for k in INTERACTIVITY_SUBTESTS}, "open_ms": row.get("abrir"),
            "zoom1000_ms": row.get("zoom1000_ms"),
            "states": {"scroll": row.get("scroll_estado"), "zoom": row.get("zoom_estado"),
                       "gigante": row.get("gigante_estado")}, "limit_s": row.get("limite")}


def single_interactivity(inter, row):
    """Default axis block: one official run, same fields and rounding as before."""
    rd = _interactivity_reading(inter, row)
    return {"score": round(rd["score"], 4), "notes": {k: round(v, 4) for k, v in rd["notes"].items()},
            "ms": rd["ms"], "open_ms": rd["open_ms"], "zoom1000_ms": rd["zoom1000_ms"],
            "states": rd["states"], "limit_s": rd["limit_s"]}


def aggregate_interactivity(inter, rows):
    """Median of independent official runs, mirroring the prior aba77a0 report's aggregation block.

    Each run is scored by the unmodified official interactividad.puntuar(); the axis value is the median
    of the 3 official run scores. Mean of run scores and score-from-median-latencies are sensitivities.
    """
    readings = []
    for index, row in enumerate(rows, 1):
        rd = _interactivity_reading(inter, row)
        readings.append({
            "run": index, "fecha": row.get("fecha"), "_score_full": rd["score"],
            "inter": round(rd["score"], 12), "inter_pct": round(100.0 * rd["score"], 6),
            "notas": {k: round(v, 9) for k, v in rd["notes"].items()}, "ms": rd["ms"],
            "estados": [rd["states"]["scroll"], rd["states"]["zoom"], rd["states"]["gigante"]],
            "abrir_ms": rd["open_ms"], "zoom1000_ms": rd["zoom1000_ms"]})
    n = len(readings)
    run_scores = [r["inter"] for r in readings]
    axis_fraction = round(_numeric_median(run_scores), 12)
    mean_full = sum(r["_score_full"] for r in readings) / n
    median_ms = {k: _numeric_median([r["ms"].get(k) for r in readings]) for k in INTERACTIVITY_SUBTESTS}
    median_row = {f"{k}_ms": median_ms[k] for k in INTERACTIVITY_SUBTESTS}
    med_notes, med_score = inter.puntuar(median_row)
    median_notes = {k: round(float(med_notes.get(k, 0.0)), 9) for k in INTERACTIVITY_SUBTESTS}
    sorted_scores = ", ".join(f"{v:.12f}" for v in sorted(run_scores))
    aggregation = ("axis value = median of the %d independent official run scores (sorted %s -> %.12f); "
                   "all %d runs kept, each scored by official interactividad.py puntuar()"
                   % (n, sorted_scores, axis_fraction, n))
    median_reading = min(readings, key=lambda r: abs(r["_score_full"] - axis_fraction))
    return {
        "score": axis_fraction,
        "notes": median_notes,
        "ms": median_ms,
        "open_ms": _numeric_median([r["abrir_ms"] for r in readings]),
        "zoom1000_ms": _numeric_median([r["zoom1000_ms"] for r in readings]),
        "states": {"scroll": median_reading["estados"][0], "zoom": median_reading["estados"][1],
                   "gigante": median_reading["estados"][2]},
        "limit_s": rows[-1].get("limite"),
        "runs": [{k: v for k, v in r.items() if not k.startswith("_")} for r in readings],
        "run_scores": run_scores,
        "median_run_score": axis_fraction,
        "median_run_score_percent": round(100.0 * axis_fraction, 6),
        "mean_run_score": round(mean_full, 15),
        "mean_run_score_percent": round(100.0 * mean_full, 6),
        "score_from_median_latencies": round(float(med_score), 12),
        "score_from_median_latencies_percent": round(100.0 * float(med_score), 6),
        "median_latencies_ms": median_ms,
        "median_latency_notas": median_notes,
        "aggregation": aggregation,
        "axis_fraction": axis_fraction,
        "axis_percent": round(100.0 * axis_fraction, 6),
    }


def measure_interactivity(h, args):
    inter = h["interactividad"]
    runs = getattr(args, "interactivity_runs", 1)
    if runs not in INTERACTIVITY_RUN_CHOICES:
        raise ValueError(f"interactivity runs must be one of {INTERACTIVITY_RUN_CHOICES}, not {runs}")
    ns = argparse.Namespace(lectores=[READER], limite=args.interactivity_timeout)
    rows = []
    for index in range(runs):
        before = len(read_rows(inter.RESULTADOS))
        inter.medir(ns)
        all_rows = read_rows(inter.RESULTADOS)
        # Only a row appended by this call counts: never reuse a stale row from an earlier run.
        row = next((x for x in reversed(all_rows[before:]) if x.get("lector") == READER), None)
        if row is None:
            if runs == 1:
                return None
            raise RuntimeError(f"interactivity run {index + 1} of {runs} produced no official row for {READER}")
        rows.append(row)
    if runs == 1:
        return single_interactivity(inter, rows[0])
    return aggregate_interactivity(inter, rows)


def measure_stability(h, args, cases, sanitizer):
    est = h["estabilidad"]
    for asan in ([False, True] if sanitizer else [False]):
        ns = argparse.Namespace(lectores=[READER], casos=list(cases) if args.casos else None,
                                limite=args.stability_timeout, sin_fuzz=args.no_fuzz, solo_fuzz=False, asan=asan)
        est.medir(ns)
    latest = est.ultimos()
    out_cases = {}
    for name in cases:
        normal = latest.get((READER, name, False))
        asan_row = latest.get((READER, name, True)) if sanitizer else None
        eff = stability_effective(normal, asan_row)
        out_cases[name] = {
            "normal": {"state": normal.get("estado"), "signal": normal.get("senal"),
                       "sanitizer": normal.get("sanitizer"), "real_s": normal.get("real"),
                       "rss_mb": normal.get("rss_mb"), "stderr": normal.get("stderr")} if normal else None,
            "asan": {"state": asan_row.get("estado"), "signal": asan_row.get("senal"),
                     "sanitizer": asan_row.get("sanitizer"), "real_s": asan_row.get("real"),
                     "rss_mb": asan_row.get("rss_mb"), "stderr": asan_row.get("stderr")} if asan_row else None,
            "effective": eff,
        }
    fuzz = {}
    for key, label in ((False, "normal"), (True, "asan")):
        row = latest.get((READER, "fuzz", key))
        if row is not None:
            fuzz[label] = {"n": row.get("n"), "counts": row.get("cuenta"), "worst": row.get("peores")}
    return out_cases, fuzz


# --------------------------------------------------------------------------------------------- report

def build_axes(args, sessions, conformance, interactivity, stability_cases, fuzz, measured_performance, sanitizer):
    axes = {}
    partial_notes = []

    if measured_performance:
        perf = list(sessions.values())
        p_ok = sum(1 for s in perf if s["class"] == "ok")
        p_total = len(perf)
        p_full = p_total == PERF_TOTAL
        axes["performance"] = {"ok": p_ok, "total": p_total, "ratio": (p_ok / p_total) if p_total else None,
                               "pct": round(100 * p_ok / p_total, 1) if p_total else None,
                               "rule": "valor_paso(pagina) == ok", "partial": not p_full,
                               "measured_s": round(sum(s.get("real_s") or 0 for s in perf), 2)}
        if not p_full:
            partial_notes.append("performance")
        ref_sessions = [k for k, s in sessions.items() if s.get("has_reference") and s.get("dif") is not None]
        difs = [sessions[k]["dif"] for k in ref_sessions]
        fid_ratio = fidelity_score(difs)
        axes["fidelity"] = {"ratio": fid_ratio, "pct": None if fid_ratio is None else round(100 * fid_ratio, 1),
                            "attempted": len(difs), "of": FID_TOTAL,
                            "dif_by_session": {k: sessions[k]["dif"] for k in ref_sessions},
                            "exact_fraction_by_session": {k: sessions[k]["exact_pixel_fraction"] for k in ref_sessions},
                            "partial": len(difs) != FID_TOTAL}
        if len(difs) != FID_TOTAL:
            partial_notes.append("fidelity")
    else:
        axes["performance"] = None
        axes["fidelity"] = None
        partial_notes += ["performance", "fidelity"]

    if conformance is not None:
        passed = sum(1 for v in conformance.values() if v["class"] == "bien")
        total = len(conformance)
        axes["conformance"] = {"passed": passed, "total": total, "ratio": passed / total if total else None,
                               "pct": round(100 * passed / total, 1) if total else None,
                               "tests": conformance, "partial": total != CONF_TOTAL or bool(args.pruebas)}
        if total != CONF_TOTAL or args.pruebas:
            partial_notes.append("conformance")
    else:
        axes["conformance"] = None
        partial_notes.append("conformance")

    if interactivity is not None:
        axes["interactivity"] = dict(interactivity, ratio=interactivity["score"],
                                     pct=round(100 * interactivity["score"], 1), partial=False)
    else:
        axes["interactivity"] = None
        partial_notes.append("interactivity")

    if stability_cases is not None:
        stable = sum(1 for c in stability_cases.values() if c["effective"] and c["effective"]["stable"])
        total = len(stability_cases)
        axes["stability"] = {"stable": stable, "total": total, "ratio": stable / total if total else None,
                             "pct": round(100 * stable / total, 1) if total else None,
                             "sanitizer": sanitizer, "cases": stability_cases, "fuzz": fuzz or {},
                             "partial": total != STAB_TOTAL or bool(args.casos) or args.no_fuzz or not sanitizer}
        if axes["stability"]["partial"]:
            partial_notes.append("stability")
    else:
        axes["stability"] = None
        partial_notes.append("stability")

    full = not partial_notes
    overall = axis_overall(axes, full)
    return axes, {"ratio": overall, "pct": None if overall is None else round(100 * overall, 1), "official": full,
                  "partial_axes": partial_notes}


def fmt_s(s):
    if s is None:
        return "-"
    return f"{s:.3f}"


def render_markdown(report):
    lines = []
    src = report["source"]
    har = report["harness"]
    lim = report["limits"]
    lines.append("# Local five-axis pdf-arena evaluation")
    lines.append("")
    lines.append(f"- Engine: `{READER}` from clean committed source `{src['ref']}` = `{src['commit']}` "
                 f"(snapshot sha256 `{src['digest']}`), built with the official adapter.")
    lines.append(f"- Harness: pdf-arena pin `{har['commit']}` (tree `{har['tree']}`), origin {har['url']}; "
                 f"verified clean, never modified during the run.")
    lines.append(f"- Seed: {report['seed']}. Limits: {lim['timeout_s']:g} s and {lim['memory_gb']:g} GB per "
                 f"performance case. Sanitizer: {'on (ASan+UBSan build and pass)' if lim['sanitizer'] else 'OFF'}.")
    if lim.get("interactivity_runs", 1) != 1:
        lines.append(f"- Interactivity: median of {lim['interactivity_runs']} independent official runs "
                     f"(`--interactivity-runs {lim['interactivity_runs']}`); every run and raw row is kept.")
    lines.append(f"- Published: no. Generated: {report['generated']}.")
    lines.append("")
    axes = report["axes"]
    off = report.get("official")
    lines.append("## Axes")
    lines.append("")
    head = "| axis | local | " + ("published official (`" + OFFICIAL_REF + "`) | " if off else "") + "notes |"
    lines.append(head)
    lines.append("|---|---|" + ("---|" if off else "") + "---|")

    def off_cell(name, local_text):
        if not off:
            return ""
        oa = off["axes"].get(name, {})
        if name == "performance":
            return f" {oa.get('ok')}/{oa.get('total')} |"
        if name == "fidelity":
            return f" {oa.get('pct')}% |"
        if name == "conformance":
            return f" {oa.get('passed')}/{oa.get('total')} |"
        if name == "interactivity":
            return f" {round(100 * (oa.get('score') or 0), 1)}% |"
        if name == "stability":
            return f" {oa.get('stable')}/{oa.get('total')} |"
        return " - |"

    a = axes["performance"]
    if a is None:
        lines.append("| Performance (sessions ok) | not run |" + (" - |" if off else "") + " |")
    else:
        lines.append(f"| Performance (sessions ok) | {a['ok']}/{a['total']} ({a['pct']}%) |"
                     + off_cell("performance", "") + f" {a['total'] - a['ok']} non-ok |")
    a = axes["fidelity"]
    if a is None:
        lines.append("| Fidelity (mean max(0, 1 - dif/16)) | not run |" + (" - |" if off else "") + " |")
    else:
        pct = "n/a" if a["pct"] is None else f"{a['pct']}%"
        lines.append(f"| Fidelity (mean max(0, 1 - dif/16)) | {pct} ({a['attempted']}/{a['of']} refs) |"
                     + off_cell("fidelity", "") + " dif vs referencia_*.ppm |")
    a = axes["conformance"]
    if a is None:
        lines.append("| Conformance (features drawn) | not run |" + (" - |" if off else "") + " |")
    else:
        lines.append(f"| Conformance (features drawn) | {a['passed']}/{a['total']} ({a['pct']}%) |"
                     + off_cell("conformance", "") + f" > {report['limits']['conformance_timeout_s']:g} s/test |")
    a = axes["interactivity"]
    if a is None:
        lines.append("| Interactivity (mean of 4 notes) | not run |" + (" - |" if off else "") + " |")
    else:
        int_note = " scroll/salto/zoom/gigante |"
        if a.get("runs"):
            int_note = f" median of {len(a['runs'])} official run scores; scroll/salto/zoom/gigante |"
        lines.append(f"| Interactivity (mean of 4 notes) | {a['score']:.4f} ({a['pct']}%) |"
                     + off_cell("interactivity", "") + int_note)
    a = axes["stability"]
    if a is None:
        lines.append("| Stability (stable cases) | not run |" + (" - |" if off else "") + " |")
    else:
        lines.append(f"| Stability (stable cases) | {a['stable']}/{a['total']} ({a['pct']}%) |"
                     + off_cell("stability", "") + f" sanitizer {'on' if a['sanitizer'] else 'OFF'} |")
    overall = report["overall"]
    if overall["official"]:
        lines.append("")
        lines.append(f"Overall (official media of the five normalised axes): **{overall['pct']}%**.")
    else:
        lines.append("")
        lines.append("Overall: not computed (partial run: " + ", ".join(overall["partial_axes"]) + ").")
    lines.append("")
    lines.append("## Performance and fidelity per session")
    lines.append("")
    lines.append("| case | class | page s | open s | real s | cpu s | rss MB | dif | exact px | PPM sha256 |")
    lines.append("|---|---|---:|---:|---:|---:|---:|---:|---:|---|")
    for key, s in report["sessions"].items():
        lines.append(f"| {key} | {s['class']} ({s['state']}) | {fmt_s(s['page_s'])} | {fmt_s(s['open_s'])} | "
                     f"{fmt_s(s['real_s'])} | {fmt_s(s['cpu_s'])} | {fmt_s(s['rss_mb'])} | {fmt_s(s['dif'])} | "
                     f"{fmt_s(s['exact_pixel_fraction'])} | {(s['ppm_sha256'] or '-')[:16]} |")
    if report["axes"]["conformance"] is not None:
        axes_c = report["axes"]["conformance"]
        bad = [k for k, v in axes_c["tests"].items() if v["class"] != "bien"]
        lines.append("")
        lines.append("## Conformance")
        lines.append("")
        lines.append(f"{axes_c['passed']}/{axes_c['total']} features drawn. "
                     + ("Failures: " + ", ".join(f"{k} ({axes_c['tests'][k]['class']})" for k in bad) + "." if bad else "No failures."))
    if report["axes"]["interactivity"]:
        a = report["axes"]["interactivity"]
        lines.append("")
        lines.append("## Interactivity")
        lines.append("")
        if a.get("runs"):
            lines.append(f"Axis value: median of the {len(a['runs'])} independent official run scores = "
                         f"{a['median_run_score']:.12f} ({a['median_run_score_percent']:.6f}%).")
            lines.append("")
            lines.append("Per-subtest median latencies across runs (sensitivity check; the axis value is the "
                         "median of the run scores above):")
            lines.append("")
        lines.append("| subtest | ms | note |")
        lines.append("|---|---:|---:|")
        for k in INTERACTIVITY_SUBTESTS:
            lines.append(f"| {k} | {a['ms'].get(k)} | {a['notes'].get(k)} |")
        if a.get("runs"):
            lines.append("")
            lines.append("| run | fecha | official score | scroll ms | salto ms | zoom ms | gigante ms | states |")
            lines.append("|---|---|---:|---:|---:|---:|---:|---|")
            for r in a["runs"]:
                ms = r.get("ms") or {}
                lines.append(f"| {r['run']} | {r.get('fecha') or '-'} | {r['inter']:.12f} | {ms.get('scroll')} | "
                             f"{ms.get('salto')} | {ms.get('zoom')} | {ms.get('gigante')} | "
                             f"{', '.join(str(x) for x in (r.get('estados') or []))} |")
            lines.append("")
            lines.append(f"- Run scores: {', '.join(f'{x:.12f}' for x in a['run_scores'])}.")
            lines.append(f"- Mean of run scores (sensitivity): {a['mean_run_score']:.15f} "
                         f"({a['mean_run_score_percent']:.6f}%).")
            lines.append(f"- Score recomputed from per-subtest median latencies (sensitivity): "
                         f"{a['score_from_median_latencies']:.12f} "
                         f"({a['score_from_median_latencies_percent']:.6f}%).")
            lines.append(f"- Aggregation: {a['aggregation']}.")
    if report["axes"]["stability"]:
        a = report["axes"]["stability"]
        lines.append("")
        lines.append("## Stability")
        lines.append("")
        unstable = [k for k, v in a["cases"].items() if not (v["effective"] and v["effective"]["stable"])]
        lines.append(f"{a['stable']}/{a['total']} stable. "
                     + ("Unstable: " + ", ".join(unstable) + "." if unstable else "No unstable case."))
        for label, fz in (a.get("fuzz") or {}).items():
            lines.append(f"- Fuzz {label}: {fz['n']} files, {fz['counts']}.")
    if off:
        lines.append("")
        lines.append("## Published official round vs local")
        lines.append("")
        lines.append(f"Published engine: `{off.get('engine')}` on {off.get('machine')}, "
                     f"limit {off.get('limit_s')} s, memory {off.get('memory_gb')} GB, updated {off.get('updated')}.")
        lines.append("")
        lines.append("| case | official page s | local page s | official real s | local real s | official cpu s | local cpu s | official rss MB | local rss MB | official dif | local dif |")
        lines.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
        for key, s in report["sessions"].items():
            o = off["sessions"].get(key, {})
            lines.append(f"| {key} | {fmt_s(o.get('page_s'))} | {fmt_s(s['page_s'])} | {fmt_s(o.get('real_s'))} | "
                         f"{fmt_s(s['real_s'])} | {fmt_s(o.get('cpu_s'))} | {fmt_s(s['cpu_s'])} | "
                         f"{fmt_s(o.get('rss_mb'))} | {fmt_s(s['rss_mb'])} | {fmt_s(o.get('dif'))} | {fmt_s(s['dif'])} |")
        lines.append("")
        lines.append("The published engine is an older build (`" + OFFICIAL_REF + "`) on other hardware; the "
                     "comparison is informative, not pass/fail.")
    integ = report["integrity"]
    lines.append("")
    lines.append("## Integrity")
    lines.append("")
    lines.append(f"- MANIFEST.sha256 `{integ['manifest_sha256']}`; {integ['manifest_files']} input files verified "
                 f"before and after the run: {'ok' if integ['inputs_intact'] else 'FAILED'}.")
    lines.append(f"- Pinned harness clone unchanged after the run: {'yes' if integ['harness_intact'] else 'NO'}; "
                 f"tracked files clean: {'yes' if integ['harness_tracked_clean'] else 'NO'}.")
    lines.append("- Build: optional libraries OFF (verified in CMakeCache), FetchContent disconnected, "
                 "release binary links no optional library.")
    lines.append("- No publishing: no web/README data generated, no git push or commit, no network access.")
    lines.append("")
    lines.append("## Reproduce")
    lines.append("")
    lines.append("```sh")
    lines.append(report["command"])
    lines.append("```")
    lines.append("")
    return "\n".join(lines)


# --------------------------------------------------------------------------------------------- main run

def default_paths(args):
    repo = os.path.abspath(args.repo or os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    inputs = os.path.abspath(args.inputs or os.path.join(repo, ".tmp", "latest-arena"))
    harness = os.path.abspath(args.harness or os.path.join(inputs, "pdf-arena"))
    return repo, inputs, harness


def prepare_out(out_dir, force):
    if os.path.exists(out_dir) and os.listdir(out_dir):
        marker = os.path.join(out_dir, ".arena-local")
        if not force or not os.path.isfile(marker):
            raise SystemExit(f"output directory {out_dir} is not empty; pass --force to clear a previous run "
                             f"created by this tool, or choose another --out")
        shutil.rmtree(out_dir)
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, ".arena-local"), "w") as f:
        f.write(f"arena_local {TOOL_VERSION}\n")


def cmd_verify(args):
    repo, inputs, harness = default_paths(args)
    info = {"harness": verify_harness(harness), "inputs": verify_inputs(inputs, args.expected_manifest_sha),
            "source": {}}
    commit = git_out(repo, "rev-parse", f"{args.source_ref}^{{commit}}")
    info["source"] = {"ref": args.source_ref, "commit": commit, "tree": git_out(repo, "rev-parse", f"{commit}^{{tree}}")}
    print(json.dumps(info, ensure_ascii=False, indent=1))
    return 0


def parse_axes(text):
    if not text:
        return set(AXES)
    wanted = {a.strip() for a in text.split(",") if a.strip()}
    return wanted or set(AXES)


def cmd_run(args):
    t_start = time.time()
    axes_wanted = parse_axes(args.axes)
    unknown = axes_wanted - set(AXES)
    if unknown:
        raise SystemExit(f"unknown axes: {sorted(unknown)}; choose from {', '.join(AXES)}")
    repo, inputs, harness = default_paths(args)
    if not args.out:
        ref_guess = git_out(repo, "rev-parse", f"{args.source_ref}^{{commit}}")
        args.out = os.path.join(repo, "build", "arena-local", ref_guess[:7])
    out_dir = os.path.abspath(args.out)
    prepare_out(out_dir, args.force)
    work = os.path.join(out_dir, "work")
    snapshot = os.path.join(work, "snapshot")
    build_dir = os.path.join(work, "build")
    build_asan = os.path.join(work, "build-asan")
    eval_dir = os.path.join(work, "eval")
    bin_dir = os.path.join(work, "bin")
    bin_asan_dir = os.path.join(work, "bin-asan")
    logs = os.path.join(out_dir, "logs")
    os.makedirs(work, exist_ok=True)

    user, hosts = current_identity()
    redact = build_redactor([(out_dir, "<out>"), (work, "<out>/work"), (eval_dir, "<eval>"), (snapshot, "<snapshot>"),
                             (build_dir, "<build>"), (build_asan, "<build-asan>"), (bin_dir, "<bin>"),
                             (bin_asan_dir, "<bin-asan>"), (harness, "<harness>"), (inputs, "<inputs>"),
                             (repo, "."), (os.path.expanduser("~"), "~")], user=user, hosts=hosts)

    # 1. Integrity of the pinned harness and its generated inputs (before anything runs).
    harness_info = verify_harness(harness, args.expected_commit, args.expected_tree, args.upstream)
    inputs_info = verify_inputs(inputs, args.expected_manifest_sha)
    fingerprint_before = fingerprint_tree(harness)

    # 2. Clean committed source snapshot.
    source = prepare_snapshot(repo, args.source_ref, snapshot)
    ref_label = source["short"]
    adapter_dir = os.path.join(harness, "medir", "adaptadores", "kret-pdf-engine")

    # 3. Evaluation copy (fresh archive of the pin) with our binaries and symlinked inputs.
    os.makedirs(bin_dir, exist_ok=True)
    os.makedirs(bin_asan_dir, exist_ok=True)
    # Build first into work/bin, then copy into the evaluation copy.
    build_logs = {}
    rel_bin = build_engine(adapter_dir, snapshot, ref_label, build_dir, bin_dir, False, args.jobs,
                           os.path.join(logs, "build-release.log"), redact)
    build_logs["release"] = os.path.join(logs, "build-release.log")
    build_info = {"release": None, "sanitizer": None}
    eval_info = prepare_eval(harness, eval_dir, {"bin": rel_bin,
                                                 "bin-asan": None}, inputs_out=os.path.join(harness, "out"))
    fractal = os.path.join(eval_dir, "out", "singularidad_fractal.pdf")
    v_release = probe_version(rel_bin, fractal, os.path.join(work, "probe-release"))
    build_info["release"] = verify_build(build_dir, rel_bin, snapshot, ref_label, False, probe_version=v_release)

    san_bin = None
    if args.sanitizer:
        san_bin = build_engine(adapter_dir, snapshot, ref_label, build_asan, bin_asan_dir, True, args.jobs,
                               os.path.join(logs, "build-sanitizer.log"), redact)
        build_logs["sanitizer"] = os.path.join(logs, "build-sanitizer.log")
        dest = os.path.join(eval_dir, "lectores", "bin-asan", READER)
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        shutil.copy2(san_bin, dest)
        os.chmod(dest, 0o755)
        v_san = probe_version(san_bin, fractal, os.path.join(work, "probe-sanitizer"),
                              env_extra={"ASAN_OPTIONS": "abort_on_error=1:halt_on_error=1:detect_leaks=0",
                                         "UBSAN_OPTIONS": "abort_on_error=1:halt_on_error=1"})
        build_info["sanitizer"] = verify_build(build_asan, san_bin, snapshot, ref_label, True, probe_version=v_san)

    # 4. Corpora generated by the pinned harness inside the evaluation copy (never in the clone).
    generate_corpora(eval_dir, os.path.join(logs, "corpora.log"), redact, fuzz_n=args.fuzz_n)

    # 5. Harness modules, Linux metrics and redaction.
    h = import_harness(eval_dir)
    arena = h["arena"]
    arena.RESULTADOS = os.path.join(eval_dir, "medir", "resultados.jsonl")
    arena.IMAGENES = os.path.join(eval_dir, "out", "medidas")
    machine = install_shims(h, redact, args.memory_gb)

    pdfs = list(args.pdfs) if args.pdfs else list(arena.PDFS)
    bad_pdfs = [p for p in pdfs if p not in arena.PDFS]
    if bad_pdfs:
        raise SystemExit(f"unknown PDFs: {bad_pdfs}; choose from {', '.join(arena.PDFS)}")

    sessions = {}
    perf_elapsed = None
    if axes_wanted & {"performance", "fidelity"}:
        print(f"[arena_local] performance: {len(pdfs)} PDFs, limit {args.timeout:g} s, memory {args.memory_gb:g} GB",
              flush=True)
        sessions, perf_elapsed = measure_performance(h, args, pdfs)

    conformance = None
    conf_tests = list(h["conforme"].PRUEBAS)
    if "conformance" in axes_wanted:
        tests = list(args.pruebas) if args.pruebas else conf_tests
        bad = [t for t in tests if t not in conf_tests]
        if bad:
            raise SystemExit(f"unknown conformance tests: {bad}")
        print(f"[arena_local] conformance: {len(tests)} tests", flush=True)
        conformance = measure_conformance(h, args, tests)

    interactivity = None
    if "interactivity" in axes_wanted:
        if args.interactivity_runs == 1:
            print("[arena_local] interactivity: pergamino + abismo (1 official run)", flush=True)
        else:
            print(f"[arena_local] interactivity: pergamino + abismo ({args.interactivity_runs} independent "
                  f"official runs, axis = median of the run scores)", flush=True)
        interactivity = measure_interactivity(h, args)

    stability_cases = fuzz = None
    cases = list(h["hostil"].CASOS)
    if "stability" in axes_wanted:
        selected = list(args.casos) if args.casos else cases
        bad = [c for c in selected if c not in cases]
        if bad:
            raise SystemExit(f"unknown hostile cases: {bad}")
        print(f"[arena_local] stability: {len(selected)} cases, sanitizer {'on' if args.sanitizer else 'OFF'}",
              flush=True)
        stability_cases, fuzz = measure_stability(h, args, selected, args.sanitizer)

    # 6. Report.
    measured_performance = bool(axes_wanted & {"performance", "fidelity"})
    axes, overall = build_axes(args, sessions, conformance, interactivity, stability_cases, fuzz,
                               measured_performance, args.sanitizer)
    official = None if args.no_official else load_official(harness)

    # 7. Integrity after the run: inputs, clone, no publication.
    fingerprint_after = fingerprint_tree(harness)
    fp_problems = fingerprint_diff(fingerprint_before, fingerprint_after)
    inputs_after = verify_inputs(inputs, args.expected_manifest_sha)
    harness_after = verify_harness(harness, args.expected_commit, args.expected_tree, args.upstream)
    snapshot_after = snapshot_digest(snapshot)
    if snapshot_after != source["digest"]:
        raise IntegrityError("source snapshot changed during the run")
    if fp_problems:
        raise IntegrityError("pinned harness clone changed during the run: " + "; ".join(fp_problems))

    # 8. Evidence copies (raw official rows, already redacted in memory by the patched limpiar).
    evidencia = os.path.join(out_dir, "evidence")
    os.makedirs(evidencia, exist_ok=True)
    for name in ("resultados.jsonl", "conformidad.jsonl", "interactividad.jsonl", "estabilidad.jsonl"):
        srcf = os.path.join(eval_dir, "medir", name)
        if os.path.exists(srcf):
            with open(os.path.join(evidencia, name), "w", encoding="utf-8") as f:
                f.write(redact(open(srcf, encoding="utf-8").read()))
    if args.keep_ppm:
        ppm_dir = os.path.join(evidencia, "ppm")
        os.makedirs(ppm_dir, exist_ok=True)
        for name in sorted(os.listdir(arena.IMAGENES)):
            if name.startswith(READER + "_") and name.endswith(".ppm"):
                shutil.copy2(os.path.join(arena.IMAGENES, name), os.path.join(ppm_dir, name))

    command = "python3 tools/arena_local.py --out " + "$OUT"
    if args.interactivity_runs != 1:
        command += f" --interactivity-runs {args.interactivity_runs}"
    report = {
        "schema": 1,
        "tool": {"name": "tools/arena_local.py", "version": TOOL_VERSION},
        "generated": utcnow(),
        "seed": SEED,
        "reader": READER,
        "source": {"ref": source["ref"], "commit": source["commit"], "short": source["short"],
                   "tree": source["tree"], "digest": source["digest"], "files": source["files"],
                   "origin": "git archive (clean committed tree)"},
        "harness": {"url": harness_info["url"], "commit": harness_info["commit"], "tree": harness_info["tree"],
                    "tracked_clean": True, "clone_modified": False},
        "environment": {"platform": sys.platform, "kernel": platform.release(), "python": platform.python_version(),
                        "machine": machine, "cmake": sh(["cmake", "--version"], check=False)[1].splitlines()[0]},
        "limits": {"timeout_s": args.timeout, "memory_gb": args.memory_gb,
                   "conformance_timeout_s": args.conformance_timeout,
                   "interactivity_timeout_s": args.interactivity_timeout,
                   "interactivity_runs": args.interactivity_runs,
                   "stability_timeout_s": args.stability_timeout, "fuzz_n": args.fuzz_n,
                   "fuzz": not args.no_fuzz, "sanitizer": args.sanitizer, "official_comparison": not args.no_official},
        "linux_metrics": linux_metrics_report(),
        "options": {"sanitizer": "on" if args.sanitizer else "OFF", "official_comparison": "OFF" if args.no_official else "on",
                    "fuzz": "OFF" if args.no_fuzz else "on", "keep_work": args.keep_work, "keep_ppm": args.keep_ppm},
        "build": {"release": build_info["release"], "sanitizer": build_info["sanitizer"],
                  "logs": {k: os.path.relpath(v, out_dir) for k, v in build_logs.items()}},
        "integrity": {"manifest_sha256": inputs_info["manifest_sha256"], "manifest_files": inputs_info["files"],
                      "inputs_intact": True, "inputs_verified_before": True, "inputs_verified_after": True,
                      "harness_intact": True, "harness_tracked_clean": harness_after["tracked_clean"],
                      "snapshot_unchanged": True, "published": False, "network_used": False},
        "axes": axes,
        "overall": overall,
        "sessions": sessions,
        "official": official,
        "timing": {"performance_measured_s": perf_elapsed, "total_s": None},
        "command": command,
    }
    # Belt and braces: redact every string in the report before writing it.
    report = redact_obj(report, redact)
    report["timing"]["total_s"] = round(time.time() - t_start, 1)
    with open(os.path.join(out_dir, "informe.json"), "w", encoding="utf-8") as f:
        json.dump(report, f, ensure_ascii=False, indent=1)
        f.write("\n")
    md = redact(render_markdown(report))
    with open(os.path.join(out_dir, "informe.md"), "w", encoding="utf-8") as f:
        f.write(md)

    # 9. Optional cleanup of the heavy work directory (evidence copied already).
    if not args.keep_work:
        shutil.rmtree(work, ignore_errors=True)

    print(md)
    return 0


def build_parser():
    ap = argparse.ArgumentParser(
        prog="arena_local.py",
        description=__doc__.split("\n\n")[0],
        epilog="Examples:\n"
               "  python3 tools/arena_local.py                      # full five-axis run at official limits\n"
               "  python3 tools/arena_local.py verify               # pins, manifest and inputs only, no writes\n"
               "  python3 tools/arena_local.py --axes conformance --pruebas capa_oculta --no-sanitizer --out /tmp/x\n",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", nargs="?", choices=["run", "verify"], default="run")
    ap.add_argument("--repo", default=None, help="project git repository (default: parent of tools/)")
    ap.add_argument("--inputs", default=None, help="directory holding MANIFEST.sha256 and pdf-arena/ (default: .tmp/latest-arena)")
    ap.add_argument("--harness", default=None, help="pinned pdf-arena clone (default: <inputs>/pdf-arena)")
    ap.add_argument("--source-ref", default="HEAD", help="committed git ref to archive and build (default: HEAD)")
    ap.add_argument("--out", default=None, help="output directory (default: build/arena-local/<commit7>)")
    ap.add_argument("--force", action="store_true", help="clear an existing output directory created by this tool")
    ap.add_argument("--axes", default=None, help="comma list of: " + ",".join(AXES) + " (default: all)")
    ap.add_argument("--timeout", type=float, default=300.0, help="seconds per performance case (official: 300)")
    ap.add_argument("--memory-gb", type=float, default=24.0, help="RSS cap per case in GB, enforced via /proc (official: 24)")
    ap.add_argument("--conformance-timeout", type=float, default=30.0)
    ap.add_argument("--interactivity-timeout", type=float, default=120.0)
    ap.add_argument("--interactivity-runs", type=int, choices=INTERACTIVITY_RUN_CHOICES, default=1,
                    help="official interactividad runs: 1 = single official run and score (default); "
                         "3 = median of the 3 official run scores, all runs and raw rows kept")
    ap.add_argument("--stability-timeout", type=float, default=45.0)
    ap.add_argument("--pdfs", nargs="+", default=None, help="subset of PDFs (partial run, not official numbers)")
    ap.add_argument("--pruebas", nargs="+", default=None, help="subset of conformance tests (partial run)")
    ap.add_argument("--casos", nargs="+", default=None, help="subset of hostile cases (partial run)")
    ap.add_argument("--fuzz-n", type=int, default=150, help="number of fuzz files generated (official: 150)")
    ap.add_argument("--no-sanitizer", action="store_true", help="turn OFF the ASan+UBSan build and stability pass")
    ap.add_argument("--no-official", action="store_true", help="turn OFF comparison with the published official round")
    ap.add_argument("--no-fuzz", action="store_true", help="skip stability fuzzing (partial run)")
    ap.add_argument("--keep-work", action="store_true", help="keep <out>/work (snapshot, builds, eval copy)")
    ap.add_argument("--keep-ppm", action="store_true", help="copy rendered PPMs into <out>/evidence/ppm")
    ap.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1), help="parallel build jobs")
    ap.add_argument("--expected-commit", default=PIN_COMMIT, help=argparse.SUPPRESS)
    ap.add_argument("--expected-tree", default=PIN_TREE, help=argparse.SUPPRESS)
    ap.add_argument("--upstream", default=UPSTREAM, help=argparse.SUPPRESS)
    ap.add_argument("--expected-manifest-sha", default=MANIFEST_SHA256, help=argparse.SUPPRESS)
    return ap


def main(argv=None):
    args = build_parser().parse_args(argv)
    args.sanitizer = not args.no_sanitizer
    try:
        return cmd_verify(args) if args.command == "verify" else cmd_run(args)
    except IntegrityError as exc:
        print(f"arena_local: integrity check failed: {exc}", file=sys.stderr)
        return 3
    except RuntimeError as exc:
        print(f"arena_local: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
