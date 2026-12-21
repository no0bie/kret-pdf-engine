#!/usr/bin/env python3
"""Native Apple Silicon paired benchmark for unmodified ``main`` vs ``feat/manuals``.

One command on an Apple Silicon Mac:

    arch -arm64 /usr/bin/python3 bench/manuals/mac_pair.py

The tool resolves both local refs, exports each commit with ``git archive`` (so
dirty working-tree files are never built), builds each snapshot natively with
``make shared``, and runs the unmodified ``bench/manuals`` coordinator, worker
and metrics module from the candidate snapshot against both libraries.  It then
pairs the two reports page by page and prints latency, peak RSS, quality and
explicit non-regression gates.  No network access is performed: the full run
uses the cached corpus under ``bench/manuals/corpus`` (or explicit --corpus
directories), and a tiny generated fixture is used by --smoke.

Linux and other non-Apple hosts support ``--smoke`` only.  macOS runs are refused
when Python is translated by Rosetta or is not arm64, and every built library is
checked for an arm64 Mach-O slice before it is executed.

Exit codes: 0 all gates passed, 1 benchmark finished but at least one gate
failed, 2 configuration/build/harness error, 130 interrupted.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import math
import os
import platform
import shutil
import struct
import subprocess
import sys
import tarfile
import time
from pathlib import Path, PurePosixPath
from typing import Any, Mapping, Sequence

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
import run as manuals_run  # noqa: E402  (existing coordinator statistics helpers)

sys.dont_write_bytecode = True

SCHEMA = "bestpdf-manuals-mac-pair/v1"
REPORT_SCHEMA = "bestpdf-manuals-bench/v1"
MARKER_NAME = ".mac-pair-output"
DEFAULT_BASE_REF = "main"
DEFAULT_CAND_REF = "feat/manuals"
HARNESS_FILES = ("run.py", "worker.py", "metrics.py")
DEFAULT_TARGET_DOCS = 100
DEFAULT_TARGET_PAGES = 1000
SMOKE_TARGET_DOCS = 2
SMOKE_TARGET_PAGES = 5
DEFAULT_SEED = 2026
DEFAULT_PAGE_ALLOCATION = "even"
DEFAULT_JOBS = 1
DEFAULT_METRICS_JOBS = 4
SMOKE_METRICS_JOBS = 2
DEFAULT_TIMEOUT_S = 300.0
DEFAULT_KILL_GRACE_S = 5.0

DEFAULT_MAE_TOLERANCE = 0.05
DEFAULT_CER_TOLERANCE = 0.0005
DEFAULT_MISSING_GLYPHS_TOLERANCE = 0
DEFAULT_RECALL_TOLERANCE = 0.0
DEFAULT_MAX_RENDER_P50_REGRESSION = 0.10
DEFAULT_MAX_RENDER_P95_REGRESSION = 0.20
DEFAULT_MAX_RSS_P95_REGRESSION = 0.10

BUILD_ENV_DROP = {
    "CC", "AR", "CXX", "CFLAGS", "CPPFLAGS", "CXXFLAGS", "LDFLAGS", "LDLIBS",
    "ARCH_FLAGS", "BUILD_DIR", "MAKEFLAGS", "MFLAGS", "MAKELEVEL",
    "MAKEOVERRIDES", "MAKEFILES", "LD_PRELOAD", "BP_MANUAL_RENDER_ONLY",
}
RUN_ENV_DROP = {"BP_MANUAL_RENDER_ONLY", "LD_PRELOAD", "DYLD_INSERT_LIBRARIES"}

CPU_ARCH_NAMES = {
    7: "i386",
    0x01000007: "x86_64",
    12: "arm",
    0x0100000C: "arm64",
    0x0200000C: "arm64_32",
    18: "ppc",
    0x01000012: "ppc64",
}
ELF_MACHINE_NAMES = {0x03: "i386", 0x28: "arm", 0x3E: "x86_64", 0xB7: "aarch64"}


class ConfigError(Exception):
    """Invalid invocation or host, raised before any output is written."""


def iso_now() -> str:
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def log(message: str) -> None:
    print(message, file=sys.stderr, flush=True)


def sha256_file(path: Path | str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_head(path: Path | str, size: int = 4096) -> bytes:
    try:
        with open(path, "rb") as handle:
            return handle.read(size)
    except OSError:
        return b""


def read_tail(path: Path | str, limit: int = 2500) -> str:
    try:
        data = Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return "(log unreadable)"
    return data[-limit:]


def is_number(value: Any) -> bool:
    return (
        not isinstance(value, bool)
        and isinstance(value, (int, float))
        and math.isfinite(float(value))
    )


# ---------------------------------------------------------------------------
# Architecture detection
# ---------------------------------------------------------------------------

def _cpu_arch_name(cputype: int) -> str | None:
    return CPU_ARCH_NAMES.get(cputype)


def macho_archs_bytes(data: bytes) -> list[str]:
    """Return the architecture names in a Mach-O thin or universal header."""
    if len(data) < 8:
        return []
    magic = struct.unpack(">I", data[:4])[0]
    names: list[str] = []
    if magic in (0xFEEDFACE, 0xFEEDFACF):
        endian = ">"
    elif magic in (0xCEFAEDFE, 0xCFFAEDFE):
        endian = "<"
    elif magic in (0xCAFEBABE, 0xCAFEBABF, 0xBEBAFECA, 0xBFBAFECA):
        little = magic in (0xBEBAFECA, 0xBFBAFECA)
        endian = "<" if little else ">"
        fat64 = magic in (0xCAFEBABF, 0xBFBAFECA)
        count = struct.unpack(endian + "I", data[4:8])[0]
        if count > 64:
            return []
        entry_size = 32 if fat64 else 20
        for index in range(count):
            offset = 8 + index * entry_size
            if offset + 4 > len(data):
                return []
            name = _cpu_arch_name(struct.unpack(endian + "I", data[offset:offset + 4])[0])
            if name:
                names.append(name)
        return sorted(set(names))
    else:
        return []
    name = _cpu_arch_name(struct.unpack(endian + "I", data[4:8])[0])
    return [name] if name else []


def macho_archs_file(path: Path | str) -> list[str]:
    return macho_archs_bytes(read_head(path))


def elf_archs_bytes(data: bytes) -> list[str]:
    if len(data) < 20 or data[:4] != b"\x7fELF":
        return []
    order = "<" if data[5] == 1 else ">"
    name = ELF_MACHINE_NAMES.get(struct.unpack(order + "H", data[18:20])[0])
    return [name] if name else []


def binary_archs(path: Path | str) -> list[str]:
    """Architecture slices of a Mach-O or ELF file, or [] if unknown."""
    data = read_head(path)
    if data[:4] == b"\x7fELF":
        return elf_archs_bytes(data)
    if len(data) >= 4 and struct.unpack(">I", data[:4])[0] in {
        0xFEEDFACE, 0xFEEDFACF, 0xCEFAEDFE, 0xCFFAEDFE,
        0xCAFEBABE, 0xCAFEBABF, 0xBEBAFECA, 0xBFBAFECA,
    }:
        return macho_archs_bytes(data)
    return []


SYSCTL_INTEGER_KEYS = frozenset({"hw.optional.arm64", "sysctl.proc_translated", "hw.memsize"})


def _decode_sysctl_value(name: str, raw: bytes) -> str | None:
    """Decode a sysctlbyname result: little-endian integers or a NUL-terminated string."""
    if not raw:
        return None
    if name in SYSCTL_INTEGER_KEYS:
        return str(int.from_bytes(raw, "little"))
    text = raw.split(b"\x00", 1)[0].decode("utf-8", errors="replace").strip()
    return text or None


def _ctypes_sysctl_reader():
    """Read sysctl values through sysctlbyname(3) inside this process.

    Reading sysctl.proc_translated in-process is essential: a separately spawned
    /usr/sbin/sysctl reports its own translation state (usually native), not the
    state of this Python interpreter.
    """
    import ctypes

    libc = ctypes.CDLL(None, use_errno=True)
    try:
        sysctlbyname = libc.sysctlbyname
    except AttributeError as exc:
        raise OSError("sysctlbyname is not available in the C runtime") from exc
    sysctlbyname.argtypes = [
        ctypes.c_char_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t),
        ctypes.c_void_p, ctypes.c_size_t,
    ]
    sysctlbyname.restype = ctypes.c_int

    def read(name: str) -> str | None:
        encoded = name.encode("utf-8")
        size = ctypes.c_size_t(0)
        if sysctlbyname(encoded, None, ctypes.byref(size), None, 0) != 0 or size.value == 0:
            return None
        buffer = ctypes.create_string_buffer(size.value)
        if sysctlbyname(encoded, buffer, ctypes.byref(size), None, 0) != 0:
            return None
        return _decode_sysctl_value(name, buffer.raw[:size.value])

    return read


def _cli_sysctl_reader():
    """Fallback when ctypes cannot reach sysctlbyname; never trusts a child's proc_translated."""
    exe = shutil.which("sysctl") or ("/usr/sbin/sysctl" if Path("/usr/sbin/sysctl").exists() else None)

    def read(name: str) -> str | None:
        if not exe or name == "sysctl.proc_translated":
            return None
        try:
            proc = subprocess.run(
                [exe, "-n", name], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL, text=True, timeout=5,
            )
        except (OSError, subprocess.SubprocessError):
            return None
        if proc.returncode != 0:
            return None
        value = proc.stdout.strip()
        return value or None

    return read


def _real_sysctl_reader():
    try:
        return _ctypes_sysctl_reader()
    except Exception:
        return _cli_sysctl_reader()


def _linux_cpu_brand() -> str | None:
    try:
        with open("/proc/cpuinfo", encoding="utf-8", errors="replace") as handle:
            for line in handle:
                if line.lower().startswith("model name") and ":" in line:
                    return line.split(":", 1)[1].strip() or None
    except OSError:
        pass
    return None


def detect_host(
    read_sysctl: Any = None,
    platform_name: str | None = None,
    machine: str | None = None,
    python_executable: str | None = None,
) -> dict[str, Any]:
    """Collect host and interpreter architecture facts.

    The arguments are injection points for unit tests; production calls use no
    arguments and read sysctl values in-process through sysctlbyname(3).
    """
    read = read_sysctl if read_sysctl is not None else None
    system = platform.system() if platform_name is None else platform_name
    machine_name = platform.machine() if machine is None else machine
    exe = os.path.abspath(python_executable or sys.executable)

    optional_arm64_raw = None
    translated_raw = None
    apple_silicon = False
    rosetta_translated = False
    native_arm64 = False
    brand: str | None = None
    ram_mib: float | None = None
    exe_archs = binary_archs(exe) if Path(exe).exists() else []

    if system == "Darwin":
        if read is None:
            read = _real_sysctl_reader()
        optional_arm64_raw = read("hw.optional.arm64")
        translated_raw = read("sysctl.proc_translated")
        brand = read("machdep.cpu.brand_string") or platform.processor() or None
        optional_arm64 = int(optional_arm64_raw) if optional_arm64_raw in ("0", "1") else None
        mem_raw = read("hw.memsize")
        mem_text = "" if mem_raw is None else str(mem_raw).strip()
        if mem_text.isdigit():
            ram_mib = round(int(mem_text) / (1024 * 1024), 1)
        exe_has_arm64 = (not exe_archs) or ("arm64" in exe_archs)
        apple_silicon = bool(optional_arm64 == 1 or machine_name.startswith("arm64"))
        # On Apple Silicon an x86_64 machine string means this Python was translated by
        # Rosetta, even if the process-local flag could not be read. The flag is read
        # in-process through sysctlbyname(3); the CLI fallback reports None for it.
        machine_is_x86 = machine_name in ("x86_64", "amd64", "i386", "i686")
        rosetta_translated = bool(translated_raw == "1" or (apple_silicon and machine_is_x86))
        native_arm64 = bool(
            apple_silicon
            and machine_name.startswith("arm64")
            and not rosetta_translated
            and exe_has_arm64
        )
    else:
        if system == "Linux":
            brand = _linux_cpu_brand()
        try:
            ram_mib = round(
                os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE") / (1024 * 1024), 1
            )
        except (ValueError, OSError, AttributeError):
            ram_mib = None
    return {
        "system": system,
        "release": platform.release(),
        "machine": machine_name,
        "cpu_brand": brand,
        "cpu_count": os.cpu_count(),
        "ram_mib": ram_mib,
        "hw_optional_arm64": optional_arm64_raw,
        "proc_translated_raw": translated_raw,
        "rosetta_translated": rosetta_translated,
        "apple_silicon": apple_silicon,
        "native_arm64": native_arm64,
        "python_executable": exe,
        "python_version": platform.python_version(),
        "python_archs": exe_archs,
    }


def check_architecture(host: Mapping[str, Any], smoke: bool) -> None:
    """Refuse Rosetta, Intel Macs and non-smoke use away from Apple Silicon."""
    system = host.get("system")
    if system == "Darwin":
        if host.get("native_arm64"):
            return
        if host.get("rosetta_translated"):
            raise ConfigError(
                "this Python is running under Rosetta (x86_64 translation), which is not "
                "allowed. Rerun with a native arm64 Python (3.10 or newer), for example: "
                "arch -arm64 python3 bench/manuals/mac_pair.py ..."
            )
        raise ConfigError(
            "native Apple Silicon (macOS arm64) is required; this Mac reports "
            f"{host.get('machine')!r} with Python {host.get('python_executable')}. "
            "Use an arm64 Python on an Apple Silicon Mac."
        )
    if system == "Linux" and smoke:
        return
    if not smoke:
        raise ConfigError(
            "the full paired benchmark requires native Apple Silicon (macOS arm64, not "
            "Rosetta); on Linux only --smoke is supported, so rerun with --smoke"
        )
    raise ConfigError(
        f"--smoke is supported on Linux and native Apple Silicon only, not {system!r}"
    )


def format_host(host: Mapping[str, Any]) -> str:
    if host.get("system") == "Darwin":
        ram = f"{host['ram_mib']:g} MiB RAM" if is_number(host.get("ram_mib")) else "RAM n/a"
        return (
            f"{host.get('cpu_brand') or 'Apple Silicon'}, macOS {host.get('release')}, "
            f"{host.get('machine')} native arm64 (not Rosetta), {ram}, "
            f"Python {host.get('python_version')}"
        )
    ram = f", {host['ram_mib']:g} MiB RAM" if is_number(host.get("ram_mib")) else ""
    return (
        f"{host.get('cpu_brand') or host.get('machine')}, {host.get('system')} "
        f"{host.get('release')} {host.get('machine')}{ram}; smoke only, full run requires "
        f"native Apple Silicon, Python {host.get('python_version')}"
    )


# ---------------------------------------------------------------------------
# Clean environments, snapshots and builds
# ---------------------------------------------------------------------------

def clean_build_env(env: Mapping[str, str] | None = None) -> dict[str, str]:
    """Drop compiler and flag overrides so each snapshot builds with Makefile defaults."""
    result = dict(os.environ if env is None else env)
    for key in list(result):
        if key in BUILD_ENV_DROP or key.startswith("DYLD_"):
            result.pop(key, None)
    return result


def clean_run_env(env: Mapping[str, str] | None = None) -> dict[str, str]:
    result = dict(os.environ if env is None else env)
    for key in RUN_ENV_DROP:
        result.pop(key, None)
    for key in list(result):
        if key.startswith("DYLD_INSERT_") or key.startswith("DYLD_FORCE_"):
            result.pop(key, None)
    result["PYTHONDONTWRITEBYTECODE"] = "1"
    return result


def _git(repo: Path, args: Sequence[str], text: bool = True) -> subprocess.CompletedProcess:
    git = shutil.which("git")
    if not git:
        raise ConfigError("git is required but was not found on PATH")
    return subprocess.run(
        [git, "-C", str(repo), *args], stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=text,
    )


def resolve_commit(repo: Path, ref: str) -> str:
    if not ref or ref.startswith("-") or any(ch.isspace() for ch in ref):
        raise ConfigError(f"invalid git ref: {ref!r}")
    proc = _git(repo, ["rev-parse", "--verify", "--quiet", f"{ref}^{{commit}}"])
    commit = proc.stdout.strip() if proc.returncode == 0 else ""
    if not commit:
        raise ConfigError(f"cannot resolve git ref {ref!r} in {repo}")
    return commit


def resolve_tree(repo: Path, commit: str) -> str:
    proc = _git(repo, ["rev-parse", "--verify", "--quiet", f"{commit}^{{tree}}"])
    tree = proc.stdout.strip() if proc.returncode == 0 else ""
    if not tree:
        raise ConfigError(f"cannot resolve tree for commit {commit} in {repo}")
    return tree


def create_clean_snapshot(
    repo: Path, commit: str, dest_dir: Path, archive_path: Path
) -> dict[str, Any]:
    """Export exactly one commit with git archive and extract regular files only.

    The working tree and index are never read, so uncommitted edits cannot leak
    into the benchmark.  Symlinks and special files are rejected.
    """
    git = shutil.which("git")
    if not git:
        raise ConfigError("git is required but was not found on PATH")
    dest_dir = Path(dest_dir)
    archive_path = Path(archive_path)
    if dest_dir.exists():
        raise RuntimeError(f"snapshot destination already exists: {dest_dir}")
    archive_path.parent.mkdir(parents=True, exist_ok=True)
    with open(archive_path, "wb") as archive_handle:
        proc = subprocess.run(
            [git, "-C", str(repo), "archive", "--format=tar", commit],
            stdin=subprocess.DEVNULL, stdout=archive_handle, stderr=subprocess.PIPE,
        )
    if proc.returncode != 0:
        detail = proc.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"git archive failed for {commit}: {detail}")
    archive_bytes = archive_path.stat().st_size
    if archive_bytes == 0:
        raise RuntimeError(f"git archive produced an empty archive for {commit}")
    archive_sha256 = sha256_file(archive_path)

    dest_dir.mkdir(parents=True)
    root = dest_dir.resolve()
    try:
        with tarfile.open(archive_path, "r:") as bundle:
            members = []
            for member in bundle.getmembers():
                name = member.name
                pure = PurePosixPath(name)
                if not name or pure.is_absolute() or ".." in pure.parts:
                    raise RuntimeError(f"unsafe path in archive: {name!r}")
                if member.issym() or member.islnk() or member.isdev() or member.isfifo():
                    raise RuntimeError(f"unsupported special file in archive: {name!r}")
                if not (member.isfile() or member.isdir()):
                    continue
                target = (root / Path(*pure.parts)).resolve()
                if target != root and root not in target.parents:
                    raise RuntimeError(f"archive path escapes snapshot: {name!r}")
                members.append(member)
            bundle.extractall(root, members=members)
    except (tarfile.TarError, OSError) as exc:
        raise RuntimeError(f"cannot extract git archive for {commit}: {exc}") from exc

    return {
        "snapshot_dir": str(dest_dir.resolve()),
        "archive": str(archive_path.resolve()),
        "archive_sha256": archive_sha256,
        "archive_bytes": archive_bytes,
        "clean_git_archive": True,
    }


def make_snapshot(repo: Path, ref: str, commit: str, tree: str, dest_dir: Path, archive_path: Path) -> dict[str, Any]:
    info = create_clean_snapshot(repo, commit, dest_dir, archive_path)
    info.update({"ref": ref, "commit": commit, "tree": tree})
    return info


def build_snapshot(
    snapshot_dir: Path, label: str, host: Mapping[str, Any], log_path: Path, build_jobs: int
) -> dict[str, Any]:
    """Build one clean snapshot with the archive Makefile's native defaults."""
    make = shutil.which("make") or shutil.which("gmake")
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    ar = shutil.which("ar")
    missing = [name for name, value in (("make", make), ("cc", cc), ("ar", ar)) if not value]
    if missing:
        raise RuntimeError("missing build tool(s): " + ", ".join(missing))
    assert make and cc and ar
    command = [
        make, "-C", str(snapshot_dir), "-j", str(build_jobs), "shared",
        f"CC={cc}", f"AR={ar}",
    ]
    env = clean_build_env()
    log_path = Path(log_path)
    log_path.parent.mkdir(parents=True, exist_ok=True)
    with open(log_path, "wb") as handle:
        handle.write(("$ " + " ".join(command) + "\n").encode())
        handle.flush()
        proc = subprocess.run(
            command, stdin=subprocess.DEVNULL, stdout=handle, stderr=subprocess.STDOUT, env=env
        )
    if proc.returncode != 0:
        raise RuntimeError(
            f"native build failed for {label} (exit {proc.returncode}); see {log_path}\n"
            f"{read_tail(log_path)}"
        )
    library_name = "libkret_pdf_engine.dylib" if host.get("system") == "Darwin" else "libkret_pdf_engine.so"
    library = Path(snapshot_dir) / "build" / library_name
    if not library.is_file():
        raise RuntimeError(
            f"native build for {label} produced no {library_name}; see {log_path}\n"
            f"{read_tail(log_path)}"
        )
    archs = binary_archs(library)
    if host.get("system") == "Darwin" and "arm64" not in archs:
        raise RuntimeError(
            f"built library for {label} has no arm64 Mach-O slice (found {archs or 'unknown'}); "
            "refusing to benchmark a translated or non-native build"
        )
    return {
        "command": command,
        "cwd": str(Path(snapshot_dir).resolve()),
        "log": str(log_path.resolve()),
        "jobs": build_jobs,
        "cc": cc,
        "ar": ar,
        "lib_path": str(library.resolve()),
        "lib_sha256": sha256_file(library),
        "lib_archs": archs,
    }


# ---------------------------------------------------------------------------
# Output safety, corpus and smoke fixture
# ---------------------------------------------------------------------------

def prepare_output(out_dir: Path, force: bool, smoke: bool) -> Path:
    """Create a fresh output directory, replacing only previous tool-owned output."""
    out_dir = Path(out_dir)
    marker = out_dir / MARKER_NAME
    if out_dir.exists():
        if not out_dir.is_dir():
            raise ConfigError(f"output path exists and is not a directory: {out_dir}")
        if any(out_dir.iterdir()):
            if not force:
                raise ConfigError(
                    f"output directory {out_dir} is not empty; pass --force to replace a "
                    "previous mac_pair.py output or choose a new --out"
                )
            if not marker.is_file():
                raise ConfigError(
                    f"refusing to replace non-empty directory {out_dir}: it was not created "
                    f"by mac_pair.py (missing {MARKER_NAME})"
                )
            shutil.rmtree(out_dir)
        else:
            out_dir.rmdir()
    out_dir.mkdir(parents=True, exist_ok=False)
    marker.write_text(
        json.dumps({"schema": SCHEMA, "created_at": iso_now(), "mode": "smoke" if smoke else "full"}) + "\n",
        encoding="utf-8",
    )
    return out_dir.resolve()


def resolve_full_corpus(repo: Path, raw_corpus: Sequence[str] | None) -> list[Path]:
    if raw_corpus:
        roots = []
        for raw in raw_corpus:
            root = Path(raw).expanduser().resolve()
            if not root.is_dir():
                raise ConfigError(f"corpus directory does not exist or is not a directory: {root}")
            roots.append(root)
        if not roots:
            raise ConfigError("at least one --corpus directory is required")
        return roots
    base = (repo / "bench" / "manuals" / "corpus").resolve()
    categories = ("electronics", "equipment", "technical")
    named = [base / name for name in categories]
    existing = [path.resolve() for path in named if path.is_dir()]
    if existing:
        missing = [name for name, path in zip(categories, named) if not path.is_dir()]
        if missing:
            raise ConfigError(
                f"cached corpus at {base} is incomplete (missing {', '.join(missing)}); "
                "pass --corpus DIR for a complete cached corpus. This command never downloads PDFs"
            )
        return existing
    if base.is_dir() and any(base.rglob("*.pdf")):
        return [base]
    raise ConfigError(
        f"no cached manuals corpus found at {base} (expected electronics, equipment and "
        "technical subdirectories with PDFs); pass --corpus DIR (repeatable). "
        "This command never downloads PDFs"
    )


def _smoke_pdf_bytes(title: str, page_count: int) -> bytes:
    """Deterministic small PDF with filled shapes and selectable Helvetica text."""
    objects: list[bytes | None] = []

    def add(body: bytes | None) -> int:
        objects.append(body)
        return len(objects)

    catalog = add(b"<< /Type /Catalog /Pages 2 0 R >>")
    pages = add(None)
    font = add(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    kids = []
    lines = [
        "Technical manual benchmark page with searchable words.",
        "Rendering latency memory and quality are measured on paired pages.",
        "Alpha beta gamma delta epsilon zeta eta theta iota kappa lambda.",
        "The quick brown fox jumps over the lazy dog near the river bank.",
        "Section 4.2 describes installation clearance and torque settings.",
        "Inspect seals replace filters and record the measured values.",
        "Copyright notice text for repeatable reference queries.",
        "Final page paragraph with enough distinct tokens for recall.",
    ]
    for page_number in range(1, page_count + 1):
        parts = [
            "0.08 0.20 0.45 rg 48 684 516 72 re f\n",
            "0.90 0.92 0.96 rg 48 48 516 22 re f\n",
            f"BT /F1 24 Tf 64 714 Td ({title} - page {page_number}) Tj ET\n",
        ]
        for row in range(8):
            for col in range(3):
                x = 48 + col * 176
                y = 92 + row * 70
                shade = 0.20 + 0.07 * ((row + col) % 6)
                parts.append(
                    f"{shade:.2f} {shade + 0.08:.2f} {0.55 + 0.04 * row:.2f} rg "
                    f"{x} {y} 156 48 re f\n"
                )
                parts.append(f"0.98 0.98 0.98 rg {x + 10} {y + 10} 136 28 re f\n")
        for index, line in enumerate(lines):
            parts.append(f"BT /F1 11 Tf 58 {648 - index * 16} Td ({line}) Tj ET\n")
        content = "".join(parts).encode("ascii")
        content_obj = add(
            b"<< /Length %d >>\nstream\n" % len(content) + content + b"endstream"
        )
        page_obj = add(
            (
                "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
                f"/Resources << /Font << /F1 {font} 0 R >> >> /Contents {content_obj} 0 R >>"
            ).encode("ascii")
        )
        kids.append(page_obj)
    assert catalog == 1
    objects[pages - 1] = (
        f"<< /Type /Pages /Kids [{' '.join(f'{kid} 0 R' for kid in kids)}] /Count {len(kids)} >>"
    ).encode("ascii")

    data = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = [0]
    for number, body in enumerate(objects, 1):
        assert body is not None
        offsets.append(len(data))
        data += f"{number} 0 obj\n".encode("ascii") + body + b"\nendobj\n"
    xref = len(data)
    data += f"xref\n0 {len(objects) + 1}\n".encode("ascii") + b"0000000000 65535 f \n"
    for offset in offsets[1:]:
        data += f"{offset:010d} 00000 n \n".encode("ascii")
    data += (
        f"trailer\n<< /Size {len(objects) + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n"
    ).encode("ascii")
    return bytes(data)


def write_smoke_corpus(dest_dir: Path) -> list[str]:
    """Write the deterministic 2-document, 5-page fixture used by --smoke."""
    dest_dir = Path(dest_dir)
    dest_dir.mkdir(parents=True, exist_ok=False)
    (dest_dir / "alpha_manual.pdf").write_bytes(_smoke_pdf_bytes("Alpha Manual", 3))
    (dest_dir / "beta_guide.pdf").write_bytes(_smoke_pdf_bytes("Beta Guide", 2))
    return [str(dest_dir.resolve())]


# ---------------------------------------------------------------------------
# Running the unmodified harness
# ---------------------------------------------------------------------------

def load_report(path: Path) -> dict[str, Any]:
    try:
        report = json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise RuntimeError(f"cannot read benchmark report {path}: {exc}") from exc
    if not isinstance(report, dict) or report.get("schema") != REPORT_SCHEMA:
        raise RuntimeError(
            f"unexpected report schema in {path}: {report.get('schema') if isinstance(report, dict) else type(report).__name__!r}"
        )
    return report


def harness_hashes(harness_dir: Path) -> dict[str, str]:
    return {
        "coordinator_sha256": sha256_file(harness_dir / "run.py"),
        "worker_sha256": sha256_file(harness_dir / "worker.py"),
        "metrics_sha256": sha256_file(harness_dir / "metrics.py"),
    }


def run_harness_once(
    label: str,
    harness_dir: Path,
    snapshot_dir: Path,
    lib_info: Mapping[str, Any],
    corpus_roots: Sequence[Path],
    out_dir: Path,
    run_config: Mapping[str, Any],
    host: Mapping[str, Any],
    log_path: Path,
) -> dict[str, Any]:
    run_output = out_dir / "runs" / label
    command = [sys.executable, str(harness_dir / "run.py")]
    for root in corpus_roots:
        command.extend(["--corpus", str(root)])
    command.extend([
        "--lib", str(lib_info["lib_path"]),
        "--output", str(run_output),
        "--target-docs", str(run_config["target_docs"]),
        "--target-pages", str(run_config["target_pages"]),
        "--seed", str(run_config["seed"]),
        "--page-allocation", str(run_config["page_allocation"]),
        "--jobs", str(run_config["jobs"]),
        "--metrics-jobs", str(run_config["metrics_jobs"]),
        "--timeout", str(run_config["timeout_s"]),
        "--kill-grace", str(run_config["kill_grace_s"]),
    ])
    log_path.parent.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()
    with open(log_path, "wb") as handle:
        handle.write(("$ " + " ".join(command) + "\n").encode())
        handle.flush()
        proc = subprocess.run(
            command, cwd=str(snapshot_dir), stdin=subprocess.DEVNULL, stdout=handle,
            stderr=subprocess.STDOUT, env=clean_run_env(),
        )
    duration_s = round(time.monotonic() - started, 3)
    if proc.returncode not in (0, 1):
        raise RuntimeError(
            f"benchmark harness failed for {label} (exit {proc.returncode}); see {log_path}\n"
            f"{read_tail(log_path)}"
        )
    report_path = run_output / "report.json"
    report = load_report(report_path)

    lib_sha = report.get("config", {}).get("lib", {}).get("sha256")
    manifest_sha = report.get("manifest", {}).get("inputs", {}).get("lib_sha256")
    if lib_sha != lib_info["lib_sha256"] or manifest_sha != lib_info["lib_sha256"]:
        raise RuntimeError(
            f"report for {label} measured library {lib_sha or manifest_sha!r}, expected "
            f"{lib_info['lib_sha256']!r}; refusing to pair mismatched reports"
        )
    for role, filename in (("coordinator", "run.py"), ("worker", "worker.py"), ("metrics", "metrics.py")):
        recorded = report.get("config", {}).get(role, {}).get("sha256")
        actual = sha256_file(harness_dir / filename)
        if recorded != actual:
            raise RuntimeError(
                f"report for {label} recorded a different {filename} hash than the snapshot harness"
            )
    env = report.get("environment", {})
    if host.get("system") == "Darwin" and (env.get("system") != "Darwin" or env.get("machine") != "arm64"):
        raise RuntimeError(
            f"harness for {label} did not run natively on arm64 (reported "
            f"{env.get('system')}/{env.get('machine')}); refusing a translated result"
        )

    summary = report.get("summary", {}) if isinstance(report.get("summary"), dict) else {}
    counts = {
        key: summary.get(key)
        for key in ("docs_planned", "docs_complete", "pages_planned", "pages_ok", "pages_failed", "pages_metrics_failed")
    }
    return {
        "command": command,
        "cwd": str(snapshot_dir),
        "log": str(log_path.resolve()),
        "exit_code": proc.returncode,
        "duration_s": duration_s,
        "output": str(run_output.resolve()),
        "report": str(report_path.resolve()),
        "report_sha256": sha256_file(report_path),
        "report_complete": bool(report.get("complete")),
        "all_pages_ok": bool(report.get("all_pages_ok")),
        "counts": counts,
        "report_data": report,
    }


# ---------------------------------------------------------------------------
# Pairing, summary metrics and gates
# ---------------------------------------------------------------------------

def default_limits() -> dict[str, Any]:
    return {
        "mae_tolerance": DEFAULT_MAE_TOLERANCE,
        "cer_tolerance": DEFAULT_CER_TOLERANCE,
        "missing_glyphs_tolerance": DEFAULT_MISSING_GLYPHS_TOLERANCE,
        "recall_tolerance": DEFAULT_RECALL_TOLERANCE,
        "max_render_p50_regression": DEFAULT_MAX_RENDER_P50_REGRESSION,
        "max_render_p95_regression": DEFAULT_MAX_RENDER_P95_REGRESSION,
        "max_rss_p95_regression": DEFAULT_MAX_RSS_P95_REGRESSION,
    }


def _page_map(report: Mapping[str, Any]) -> dict[tuple[str, int], dict[str, Any]]:
    pages: dict[tuple[str, int], dict[str, Any]] = {}
    for doc in report.get("docs", []) or []:
        doc_id = str(doc.get("id"))
        for page in doc.get("pages", []) or []:
            try:
                number = int(page.get("page"))
            except (TypeError, ValueError):
                continue
            pages[(doc_id, number)] = page
    return pages


def _doc_identity(report: Mapping[str, Any]) -> dict[str, tuple[Any, Any, Any]]:
    identity = {}
    for doc in report.get("docs", []) or []:
        identity[str(doc.get("id"))] = (
            doc.get("relpath"), doc.get("sha256"), doc.get("pages_planned")
        )
    return identity


def _runner_hashes(report: Mapping[str, Any]) -> dict[str, Any]:
    config = report.get("config", {}) or {}
    result: dict[str, Any] = {}
    for role in ("coordinator", "worker", "metrics"):
        entry = config.get(role)
        result[role] = entry.get("sha256") if isinstance(entry, dict) else None
    return result


def _metric_comparison(
    base_values: Sequence[float], cand_values: Sequence[float], keys: Sequence[str]
) -> dict[str, Any]:
    base_stats = manuals_run.distribution(list(base_values))
    cand_stats = manuals_run.distribution(list(cand_values))
    result: dict[str, Any] = {
        "n_baseline": len(base_values),
        "n_candidate": len(cand_values),
        "baseline": base_stats,
        "candidate": cand_stats,
        "comparison": None,
    }
    if base_stats is None or cand_stats is None:
        return result
    comparisons: dict[str, Any] = {}
    for key in keys:
        base_value = base_stats[key]
        cand_value = cand_stats[key]
        delta = round(cand_value - base_value, 4)
        pct = (
            round((cand_value - base_value) / base_value * 100.0, 2)
            if base_value not in (0, None) else None
        )
        comparisons[key] = {"delta": delta, "pct": pct}
    result["comparison"] = comparisons
    return result


def _recall_on_pairs(both_ok: Sequence[tuple[tuple[str, int], Mapping[str, Any], Mapping[str, Any]]], side: int) -> dict[str, Any]:
    issued = found_total = missed_total = inconclusive_total = errored_total = 0
    evaluated_pages = pages_any_found = 0
    for _key, base_page, cand_page in both_ok:
        page = base_page if side == 1 else cand_page
        counts = (
            page.get("ref_queries"), page.get("ref_found"), page.get("ref_missed"),
            page.get("ref_inconclusive"), page.get("ref_errors"),
        )
        valid = (
            page.get("ref_excluded") is None
            and all(isinstance(value, int) and not isinstance(value, bool) and value >= 0 for value in counts)
            and counts[0] > 0
            and counts[0] == sum(counts[1:])
        )
        if not valid:
            continue
        queries, found, missed, inconclusive, errored = counts
        issued += queries
        found_total += found
        missed_total += missed
        inconclusive_total += inconclusive
        errored_total += errored
        if found + missed > 0:
            evaluated_pages += 1
            if found > 0:
                pages_any_found += 1
    evaluated = found_total + missed_total
    return {
        "queries_issued": issued,
        "queries_evaluated": evaluated,
        "queries_found": found_total,
        "queries_missed": missed_total,
        "queries_inconclusive": inconclusive_total,
        "queries_errored": errored_total,
        "pages_evaluated": evaluated_pages,
        "pages_with_any_found": pages_any_found,
        "recall": round(found_total / evaluated, 4) if evaluated else None,
        "page_recall": round(pages_any_found / evaluated_pages, 4) if evaluated_pages else None,
    }


def _gate(name: str, passed: bool, detail: str) -> dict[str, Any]:
    return {"name": name, "passed": bool(passed), "detail": detail}


def _quality_tolerance_gate(name: str, block: Mapping[str, Any], tolerance: float) -> dict[str, Any]:
    base = block.get("baseline")
    cand = block.get("candidate")
    if not base or not cand:
        return _gate(name, False, "unavailable: no paired both-ok pages with quality scores")
    passed = (
        cand["mean"] <= base["mean"] + tolerance + 1e-12
        and cand["p95"] <= base["p95"] + tolerance + 1e-12
    )
    return _gate(
        name, passed,
        f"mean {base['mean']:.4f} -> {cand['mean']:.4f}, p95 {base['p95']:.4f} -> "
        f"{cand['p95']:.4f} (absolute tolerance {tolerance:g})",
    )


def _relative_gate(
    name: str, base_value: float | None, cand_value: float | None, max_regression: float, unit: str
) -> dict[str, Any]:
    if not is_number(base_value) or not is_number(cand_value):
        return _gate(name, False, "unavailable: no paired measurements")
    assert base_value is not None and cand_value is not None
    if base_value > 0:
        passed = cand_value <= base_value * (1.0 + max_regression) + 1e-9
        pct = (cand_value - base_value) / base_value * 100.0
        change = f"{pct:+.1f}%"
    else:
        passed = cand_value <= base_value + 1e-9
        change = "n/a%"
    return _gate(
        name, passed,
        f"baseline {base_value:.3f} {unit} -> candidate {cand_value:.3f} {unit} "
        f"({change}), allowed regression +{max_regression * 100.0:g}%",
    )


def pair_reports(
    base_report: Mapping[str, Any],
    cand_report: Mapping[str, Any],
    limits: Mapping[str, Any],
    expected_harness: Mapping[str, str] | None = None,
) -> dict[str, Any]:
    """Pair two raw coordinator reports and evaluate quality/performance gates."""
    base_pages = _page_map(base_report)
    cand_pages = _page_map(cand_report)
    keys = sorted(set(base_pages) | set(cand_pages))

    both_ok: list[tuple[tuple[str, int], Mapping[str, Any], Mapping[str, Any]]] = []
    new_failure_details: list[dict[str, Any]] = []
    fixed_details: list[dict[str, Any]] = []
    both_not_ok: list[tuple[str, int]] = []
    only_base_keys: list[tuple[str, int]] = []
    only_cand_keys: list[tuple[str, int]] = []

    for key in keys:
        base_page = base_pages.get(key)
        cand_page = cand_pages.get(key)
        if base_page is None or cand_page is None:
            (only_base_keys if cand_page is None else only_cand_keys).append(key)
            continue
        base_ok = base_page.get("status") == "ok"
        cand_ok = cand_page.get("status") == "ok"
        if base_ok and cand_ok:
            both_ok.append((key, base_page, cand_page))
        elif base_ok and not cand_ok:
            new_failure_details.append({
                "doc": key[0], "page": key[1], "baseline_status": base_page.get("status"),
                "candidate_status": cand_page.get("status"), "candidate_stage": cand_page.get("stage"),
                "candidate_reason": cand_page.get("reason"),
            })
        elif cand_ok and not base_ok:
            fixed_details.append({
                "doc": key[0], "page": key[1], "baseline_status": base_page.get("status"),
                "candidate_status": cand_page.get("status"),
            })
        else:
            both_not_ok.append(key)

    # Plan and harness identity. Only output, lib and argv may differ between the two reports.
    plan_problems: list[str] = []
    base_cfg = base_report.get("config", {}) or {}
    cand_cfg = cand_report.get("config", {}) or {}
    shared_base = {k: v for k, v in base_cfg.items() if k not in ("output", "lib", "argv")}
    shared_cand = {k: v for k, v in cand_cfg.items() if k not in ("output", "lib", "argv")}
    changed_cfg = sorted(
        key for key in set(shared_base) | set(shared_cand)
        if shared_base.get(key) != shared_cand.get(key)
    )
    if changed_cfg:
        plan_problems.append("shared config differs: " + ", ".join(changed_cfg[:8]))
    base_plan = base_report.get("plan", {}) or {}
    cand_plan = cand_report.get("plan", {}) or {}
    if not (base_plan.get("complete") is True and cand_plan.get("complete") is True):
        plan_problems.append("selection plan is incomplete")
    if not base_plan.get("selection_sha256") or base_plan.get("selection_sha256") != cand_plan.get("selection_sha256"):
        plan_problems.append("selection_sha256 differs")
    base_content = (base_report.get("corpus", {}) or {}).get("content_sha256")
    cand_content = (cand_report.get("corpus", {}) or {}).get("content_sha256")
    if not base_content or base_content != cand_content:
        plan_problems.append("corpus content_sha256 differs")
    if _doc_identity(base_report) != _doc_identity(cand_report):
        plan_problems.append("selected document identities differ")
    if set(base_pages) != set(cand_pages):
        plan_problems.append(
            f"planned page sets differ (baseline-only {len(only_base_keys)}, candidate-only {len(only_cand_keys)})"
        )
    base_hashes = _runner_hashes(base_report)
    cand_hashes = _runner_hashes(cand_report)
    if base_hashes != cand_hashes or any(value is None for value in base_hashes.values()):
        plan_problems.append("harness hashes differ between reports")
    if expected_harness is not None:
        expected = {
            "coordinator": expected_harness.get("coordinator_sha256"),
            "worker": expected_harness.get("worker_sha256"),
            "metrics": expected_harness.get("metrics_sha256"),
        }
        if base_hashes != expected:
            plan_problems.append("harness hashes do not match the snapshot harness")
    plan_ok = not plan_problems

    # Documents paired for open latency and peak RSS: both measured and with at least one both-ok page.
    base_docs = {str(doc.get("id")): doc for doc in base_report.get("docs", []) or []}
    cand_docs = {str(doc.get("id")): doc for doc in cand_report.get("docs", []) or []}
    docs_with_both_ok = {key[0] for key, _base_page, _cand_page in both_ok}
    paired_docs: list[tuple[Mapping[str, Any], Mapping[str, Any]]] = []
    for doc_id in sorted(set(base_docs) & set(cand_docs)):
        if doc_id not in docs_with_both_ok:
            continue
        paired_docs.append((base_docs[doc_id], cand_docs[doc_id]))

    open_base = [base_doc["open_ms"] for base_doc, cand_doc in paired_docs if is_number(base_doc.get("open_ms")) and is_number(cand_doc.get("open_ms"))]
    open_cand = [cand_doc["open_ms"] for base_doc, cand_doc in paired_docs if is_number(base_doc.get("open_ms")) and is_number(cand_doc.get("open_ms"))]
    peak_base = [base_doc["peak_mib"] for base_doc, cand_doc in paired_docs if is_number(base_doc.get("peak_mib")) and is_number(cand_doc.get("peak_mib"))]
    peak_cand = [cand_doc["peak_mib"] for base_doc, cand_doc in paired_docs if is_number(base_doc.get("peak_mib")) and is_number(cand_doc.get("peak_mib"))]

    latency: dict[str, Any] = {
        "open": _metric_comparison(open_base, open_cand, ("mean", "p50", "p95")),
        "unit": "ms",
    }
    latency["open"]["scope"] = "paired documents"
    for phase, field in (("render", "render_ms"), ("extract", "extract_ms"), ("search", "search_ms"), ("repeat", "repeat_ms")):
        values_base: list[float] = []
        values_cand: list[float] = []
        for _key, base_page, cand_page in both_ok:
            if is_number(base_page.get(field)) and is_number(cand_page.get(field)):
                values_base.append(base_page[field])
                values_cand.append(cand_page[field])
        latency[phase] = _metric_comparison(values_base, values_cand, ("mean", "p50", "p95"))
        latency[phase]["scope"] = "paired both-ok pages"

    memory_peak = _metric_comparison(peak_base, peak_cand, ("mean", "p50", "p95", "max"))
    memory_peak["unit"] = "MiB"
    memory_peak["scope"] = "paired documents, worker peak RSS"

    # Quality on paired both-ok pages only.
    mae_base: list[float] = []
    mae_cand: list[float] = []
    cer_base: list[float] = []
    cer_cand: list[float] = []
    glyph_base: list[int] = []
    glyph_cand: list[int] = []
    for _key, base_page, cand_page in both_ok:
        if is_number(base_page.get("mae")) and is_number(cand_page.get("mae")):
            mae_base.append(base_page["mae"])
            mae_cand.append(cand_page["mae"])
        if is_number(base_page.get("cer")) and is_number(cand_page.get("cer")):
            cer_base.append(base_page["cer"])
            cer_cand.append(cand_page["cer"])
        if is_number(base_page.get("missing_glyphs")) and is_number(cand_page.get("missing_glyphs")):
            glyph_base.append(int(base_page["missing_glyphs"]))
            glyph_cand.append(int(cand_page["missing_glyphs"]))

    mae = _metric_comparison(mae_base, mae_cand, ("mean", "p50", "p95", "max"))
    cer = _metric_comparison(cer_base, cer_cand, ("mean", "p50", "p95", "max"))
    glyph = {
        "baseline": {
            "sum": sum(glyph_base),
            "pages_with_missing": sum(1 for value in glyph_base if value > 0),
            "per_page": manuals_run.distribution(glyph_base),
        },
        "candidate": {
            "sum": sum(glyph_cand),
            "pages_with_missing": sum(1 for value in glyph_cand if value > 0),
            "per_page": manuals_run.distribution(glyph_cand),
        },
        "delta_sum": sum(glyph_cand) - sum(glyph_base),
        "delta_pages_with_missing": (
            sum(1 for value in glyph_cand if value > 0) - sum(1 for value in glyph_base if value > 0)
        ),
    }
    recall_base = _recall_on_pairs(both_ok, 1)
    recall_cand = _recall_on_pairs(both_ok, 2)
    recall = {
        "baseline": recall_base,
        "candidate": recall_cand,
        "delta": (
            round(recall_cand["recall"] - recall_base["recall"], 4)
            if recall_base["recall"] is not None and recall_cand["recall"] is not None else None
        ),
    }
    quality = {
        "paired_pages": len(both_ok),
        "mae": mae,
        "cer": cer,
        "missing_glyphs": glyph,
        "search_recall": recall,
    }

    # Gates.
    checks: list[dict[str, Any]] = []
    if plan_ok:
        checks.append(_gate(
            "plan_identical", True,
            f"selection and content hashes, corpus, shared config, document identities and "
            f"harness match; plan complete ({base_plan.get('docs_selected')} docs, "
            f"{base_plan.get('pages_selected')} pages)",
        ))
    else:
        checks.append(_gate("plan_identical", False, "; ".join(plan_problems)))

    unpaired = len(only_base_keys) + len(only_cand_keys)
    if new_failure_details:
        sample = ", ".join(f"{item['doc']} p{item['page']}" for item in new_failure_details[:6])
        more = "" if len(new_failure_details) <= 6 else f" (+{len(new_failure_details) - 6} more)"
        checks.append(_gate(
            "no_new_failures", False,
            f"{len(new_failure_details)} page(s) ok in baseline but not in candidate: {sample}{more}",
        ))
    elif unpaired:
        checks.append(_gate(
            "no_new_failures", False,
            f"cannot verify: {unpaired} planned page(s) are missing from one report",
        ))
    else:
        checks.append(_gate(
            "no_new_failures", True,
            f"0 new failures; {len(both_not_ok)} non-ok page(s) on both sides, 0 unpaired",
        ))

    checks.append(_quality_tolerance_gate("mae_non_regression", mae, float(limits["mae_tolerance"])))
    checks.append(_quality_tolerance_gate("cer_non_regression", cer, float(limits["cer_tolerance"])))

    glyph_tol = int(limits["missing_glyphs_tolerance"])
    glyph_b = glyph["baseline"]
    glyph_c = glyph["candidate"]
    glyph_passed = (
        glyph_b["per_page"] is not None and glyph_c["per_page"] is not None
        and glyph_c["sum"] <= glyph_b["sum"] + glyph_tol
        and glyph_c["pages_with_missing"] <= glyph_b["pages_with_missing"] + glyph_tol
    )
    if glyph_b["per_page"] is None or glyph_c["per_page"] is None:
        glyph_detail = "unavailable: no paired pages with missing-glyph counts"
    else:
        glyph_detail = (
            f"total {glyph_b['sum']} -> {glyph_c['sum']}, pages affected "
            f"{glyph_b['pages_with_missing']} -> {glyph_c['pages_with_missing']} "
            f"(tolerance {glyph_tol:g})"
        )
    checks.append(_gate("missing_glyphs_non_regression", glyph_passed, glyph_detail))

    recall_tol = float(limits["recall_tolerance"])
    if recall_base["queries_evaluated"] <= 0:
        checks.append(_gate(
            "search_recall_non_regression", False,
            "unavailable: the baseline has no evaluated reference queries on paired pages",
        ))
    elif recall_cand["queries_evaluated"] <= 0:
        checks.append(_gate(
            "search_recall_non_regression", False,
            "unavailable: the candidate has no evaluated reference queries on paired pages",
        ))
    else:
        base_recall_exact = recall_base["queries_found"] / recall_base["queries_evaluated"]
        cand_recall_exact = recall_cand["queries_found"] / recall_cand["queries_evaluated"]
        recall_passed = cand_recall_exact >= base_recall_exact - recall_tol - 1e-12
        checks.append(_gate(
            "search_recall_non_regression", recall_passed,
            f"queries found/evaluated {recall_base['queries_found']}/{recall_base['queries_evaluated']} "
            f"({base_recall_exact:.4f}) -> {recall_cand['queries_found']}/{recall_cand['queries_evaluated']} "
            f"({cand_recall_exact:.4f}), tolerance {recall_tol:g}",
        ))

    checks.append(_relative_gate(
        "render_p50_non_regression",
        (latency["render"].get("baseline") or {}).get("p50"),
        (latency["render"].get("candidate") or {}).get("p50"),
        float(limits["max_render_p50_regression"]), "ms",
    ))
    checks.append(_relative_gate(
        "render_p95_non_regression",
        (latency["render"].get("baseline") or {}).get("p95"),
        (latency["render"].get("candidate") or {}).get("p95"),
        float(limits["max_render_p95_regression"]), "ms",
    ))
    checks.append(_relative_gate(
        "peak_rss_p95_non_regression",
        (memory_peak.get("baseline") or {}).get("p95"),
        (memory_peak.get("candidate") or {}).get("p95"),
        float(limits["max_rss_p95_regression"]), "MiB",
    ))

    passed_count = sum(1 for check in checks if check["passed"])
    gates = {
        "passed": passed_count == len(checks),
        "passed_count": passed_count,
        "total": len(checks),
        "checks": checks,
    }
    return {
        "plan": {
            "identical": plan_ok,
            "problems": plan_problems,
            "selection_sha256": base_plan.get("selection_sha256"),
            "content_sha256": base_content,
            "docs_selected": base_plan.get("docs_selected"),
            "pages_selected": base_plan.get("pages_selected"),
        },
        "pairing": {
            "pages_planned": len(keys),
            "both_ok": len(both_ok),
            "both_not_ok": len(both_not_ok),
            "baseline_only_ok": len(new_failure_details),
            "candidate_only_ok": len(fixed_details),
            "unpaired_baseline_only": len(only_base_keys),
            "unpaired_candidate_only": len(only_cand_keys),
            "paired_docs": len(paired_docs),
            "new_failures": new_failure_details[:50],
            "new_failures_truncated": len(new_failure_details) > 50,
            "fixed_pages": fixed_details[:50],
            "fixed_pages_truncated": len(fixed_details) > 50,
        },
        "latency": latency,
        "memory": {"peak_mib": memory_peak},
        "quality": quality,
        "gates": gates,
        "result": "PASS" if gates["passed"] else "FAIL",
    }


# ---------------------------------------------------------------------------
# Human-readable summary
# ---------------------------------------------------------------------------

def _fmt(value: Any, digits: int = 2) -> str:
    if not is_number(value):
        return "n/a"
    return f"{float(value):.{digits}f}"


def _fmt_delta(comparison: Mapping[str, Any] | None, digits: int = 2, with_pct: bool = True) -> str:
    if not comparison or not is_number(comparison.get("delta")):
        return "n/a"
    delta = float(comparison["delta"])
    text = f"{delta:+.{digits}f}"
    pct = comparison.get("pct")
    if with_pct and is_number(pct):
        text += f" ({float(pct):+.1f}%)"
    return text


def format_comparison(comparison: Mapping[str, Any]) -> str:
    host = comparison["host"]
    pairing = comparison["pairing"]
    snapshots = comparison["snapshots"]
    builds = comparison["builds"]
    lines = [f"BestPDF manuals paired benchmark [{comparison['mode']}]"]
    lines.append(f"host: {format_host(host)}")
    for label in ("baseline", "candidate"):
        snap = snapshots[label]
        build = builds[label]
        archs = ",".join(build.get("lib_archs") or []) or "arch unknown"
        lines.append(
            f"{label}: {snap['ref']} {snap['commit'][:7]} (clean git archive, lib "
            f"{build['lib_sha256'][:12]}, {archs})"
        )
    lines.append("harness: unmodified bench/manuals from the candidate clean snapshot (run.py, worker.py, metrics.py)")
    lines.append(
        f"pages: {pairing['both_ok']}/{pairing['pages_planned']} ok on both; "
        f"{pairing['baseline_only_ok']} new failure(s), {pairing['both_not_ok']} non-ok on both, "
        f"{pairing['candidate_only_ok']} fixed; plan "
        f"{'identical' if comparison['plan']['identical'] else 'NOT identical'}"
    )

    lines.append("")
    lines.append("latency (ms; paired both-ok pages, open per paired document):")
    lines.append(
        f"  {'phase':<10}{'n':>7}{'p50 base':>11}{'p50 cand':>11}{'p50 delta':>22}"
        f"{'p95 base':>11}{'p95 cand':>11}{'p95 delta':>22}"
    )
    for phase in ("open", "render", "extract", "search", "repeat"):
        block = comparison["latency"].get(phase) or {}
        base = block.get("baseline")
        cand = block.get("candidate")
        cmp = block.get("comparison") or {}
        label = "open/doc" if phase == "open" else phase
        if not base or not cand:
            lines.append(
                f"  {label:<10}{'n/a':>7}{'n/a':>11}{'n/a':>11}{'n/a':>22}"
                f"{'n/a':>11}{'n/a':>11}{'n/a':>22}"
            )
            continue
        count = str(base["n"]) if base["n"] == cand["n"] else f"{base['n']}/{cand['n']}"
        lines.append(
            f"  {label:<10}{count:>7}{_fmt(base['p50'], 3):>11}{_fmt(cand['p50'], 3):>11}"
            f"{_fmt_delta(cmp.get('p50'), 3):>22}{_fmt(base['p95'], 3):>11}"
            f"{_fmt(cand['p95'], 3):>11}{_fmt_delta(cmp.get('p95'), 3):>22}"
        )

    memory = comparison["memory"]["peak_mib"]
    base = memory.get("baseline")
    cand = memory.get("candidate")
    cmp = memory.get("comparison") or {}
    lines.append("")
    lines.append("memory (MiB; per-document worker peak RSS on paired documents):")

    def memory_delta(key: str) -> str:
        change = cmp.get(key)
        if not change:
            return "n/a"
        delta = _fmt_delta(change, 2, False)
        return f"{delta}, {change['pct']:+.1f}%" if is_number(change.get("pct")) else delta

    if base and cand:
        count = str(base["n"]) if base["n"] == cand["n"] else f"{base['n']}/{cand['n']}"
        lines.append(
            f"  n={count} doc(s); p50 {_fmt(base['p50'])} -> {_fmt(cand['p50'])} "
            f"({memory_delta('p50')}); p95 {_fmt(base['p95'])} -> {_fmt(cand['p95'])} "
            f"({memory_delta('p95')}); max {_fmt(base['max'])} -> {_fmt(cand['max'])} "
            f"({memory_delta('max')})"
        )
    else:
        lines.append("  n/a (no paired peak RSS measurements)")

    quality = comparison["quality"]
    lines.append("")
    lines.append(f"quality ({quality['paired_pages']} paired both-ok page(s)):")
    for title, key in (("MAE", "mae"), ("CER", "cer")):
        block = quality[key]
        base = block.get("baseline")
        cand = block.get("candidate")
        cmp = block.get("comparison") or {}
        if base and cand:
            lines.append(
                f"  {title}: mean {_fmt(base['mean'], 4)} -> {_fmt(cand['mean'], 4)} "
                f"({_fmt_delta(cmp.get('mean'), 4, False)}); p95 {_fmt(base['p95'], 4)} -> "
                f"{_fmt(cand['p95'], 4)} ({_fmt_delta(cmp.get('p95'), 4, False)})"
            )
        else:
            lines.append(f"  {title}: n/a")
    glyph = quality["missing_glyphs"]
    if glyph["baseline"]["per_page"] is not None and glyph["candidate"]["per_page"] is not None:
        lines.append(
            f"  missing glyphs: total {glyph['baseline']['sum']} -> {glyph['candidate']['sum']}; "
            f"pages affected {glyph['baseline']['pages_with_missing']} -> "
            f"{glyph['candidate']['pages_with_missing']}"
        )
    else:
        lines.append("  missing glyphs: n/a")
    recall = quality["search_recall"]
    rb = recall["baseline"]
    rc = recall["candidate"]

    def _recall_text(block: Mapping[str, Any]) -> str:
        if block["recall"] is None:
            return "n/a (0/0 queries)"
        return (
            f"{block['recall']:.4f} ({block['queries_found']}/{block['queries_evaluated']} queries, "
            f"page recall {_fmt(block['page_recall'], 4)})"
        )

    if recall["delta"] is not None:
        recall_delta = f"{recall['delta']:+.4f}"
    else:
        recall_delta = "n/a"
    lines.append(
        f"  search recall: {_recall_text(rb)} -> {_recall_text(rc)} (delta {recall_delta})"
    )

    lines.append("")
    lines.append("gates:")
    for check in comparison["gates"]["checks"]:
        lines.append(f"  [{'PASS' if check['passed'] else 'FAIL'}] {check['name']}: {check['detail']}")
    lines.append("")
    lines.append(
        f"result: {comparison['result']} ({comparison['gates']['passed_count']}/"
        f"{comparison['gates']['total']} gates passed)"
    )
    lines.append(f"comparison: {comparison['outputs']['comparison']}")
    lines.append(f"summary: {comparison['outputs']['summary']}")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="mac_pair.py",
        description=(
            "Paired native Apple Silicon benchmark: clean git-archive snapshots of main and "
            "feat/manuals, native builds, unchanged manuals harness, paired latency/memory "
            "summary and quality gates. Full runs require native macOS arm64; Linux supports --smoke only."
        ),
        epilog=(
            "examples:\n"
            "  arch -arm64 python3 bench/manuals/mac_pair.py\n"
            "  arch -arm64 python3 bench/manuals/mac_pair.py --smoke\n"
            "  python3 bench/manuals/mac_pair.py --smoke --out /tmp/bestpdf-mac-smoke\n"
            "Requires Python 3.10 or newer (the same requirement as the manuals harness).\n"
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--repo", default=str(HERE.parents[1]), help="git repository root (default: this checkout)")
    parser.add_argument("--base-ref", default=DEFAULT_BASE_REF, help="baseline git ref (default: main)")
    parser.add_argument("--cand-ref", default=DEFAULT_CAND_REF, help="candidate git ref (default: feat/manuals)")
    parser.add_argument("--out", default=None, help="output directory (default: bench/manuals/results-mac-pair[-smoke])")
    parser.add_argument("--smoke", action="store_true", help="run the full pipeline on a generated 2-document, 5-page fixture")
    parser.add_argument("--force", action="store_true", help="replace a previous output created by this tool")
    parser.add_argument("--corpus", action="append", default=None, metavar="DIR", help="cached corpus directory, repeatable; never downloaded")
    parser.add_argument("--target-docs", type=int, default=None, help="documents to select (default: 100 full, 2 fixed smoke)")
    parser.add_argument("--target-pages", type=int, default=None, help="pages to select (default: 1000 full, 5 fixed smoke)")
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED, help="selection seed (default: 2026)")
    parser.add_argument("--page-allocation", choices=("even", "proportional"), default=DEFAULT_PAGE_ALLOCATION, help="page allocation method")
    parser.add_argument("--jobs", type=int, default=DEFAULT_JOBS, help="measurement workers for both sides (default: 1)")
    parser.add_argument("--metrics-jobs", type=int, default=None, help="quality workers (default: 4 full, 2 smoke)")
    parser.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT_S, help="per-document worker timeout in seconds")
    parser.add_argument("--kill-grace", type=float, default=DEFAULT_KILL_GRACE_S, help="seconds between TERM and KILL on timeout")
    parser.add_argument("--build-jobs", type=int, default=None, help="parallel make jobs (default: min(8, CPU count))")
    parser.add_argument("--mae-tolerance", type=float, default=DEFAULT_MAE_TOLERANCE, help="absolute allowed MAE mean/p95 increase")
    parser.add_argument("--cer-tolerance", type=float, default=DEFAULT_CER_TOLERANCE, help="absolute allowed CER mean/p95 increase")
    parser.add_argument("--missing-glyphs-tolerance", type=int, default=DEFAULT_MISSING_GLYPHS_TOLERANCE, help="allowed increase in missing-glyph total and affected pages")
    parser.add_argument("--recall-tolerance", type=float, default=DEFAULT_RECALL_TOLERANCE, help="allowed absolute drop in paired search recall")
    parser.add_argument("--max-render-p50-regression", type=float, default=DEFAULT_MAX_RENDER_P50_REGRESSION, help="relative render p50 regression allowed (0.10 = 10 percent)")
    parser.add_argument("--max-render-p95-regression", type=float, default=DEFAULT_MAX_RENDER_P95_REGRESSION, help="relative render p95 regression allowed")
    parser.add_argument("--max-rss-p95-regression", type=float, default=DEFAULT_MAX_RSS_P95_REGRESSION, help="relative peak RSS p95 regression allowed")
    return parser


def limits_from_args(args: argparse.Namespace) -> dict[str, Any]:
    return {
        "mae_tolerance": float(args.mae_tolerance),
        "cer_tolerance": float(args.cer_tolerance),
        "missing_glyphs_tolerance": int(args.missing_glyphs_tolerance),
        "recall_tolerance": float(args.recall_tolerance),
        "max_render_p50_regression": float(args.max_render_p50_regression),
        "max_render_p95_regression": float(args.max_render_p95_regression),
        "max_rss_p95_regression": float(args.max_rss_p95_regression),
    }


def _validate_limits(limits: Mapping[str, Any]) -> None:
    non_negative = (
        "mae_tolerance", "cer_tolerance", "missing_glyphs_tolerance", "recall_tolerance",
        "max_render_p50_regression", "max_render_p95_regression", "max_rss_p95_regression",
    )
    for key in non_negative:
        value = limits[key]
        if not is_number(value) or value < 0:
            raise ConfigError(f"{key} must be a finite number zero or positive")


def run_benchmark(args: argparse.Namespace) -> int:
    repo = Path(args.repo).expanduser().resolve()
    if not repo.is_dir():
        raise ConfigError(f"repository root does not exist or is not a directory: {repo}")
    if not shutil.which("git"):
        raise ConfigError("git is required but was not found on PATH")

    if args.jobs < 1:
        raise ConfigError("--jobs must be at least 1")
    if args.build_jobs is not None and args.build_jobs < 1:
        raise ConfigError("--build-jobs must be at least 1")
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        raise ConfigError("--timeout must be a positive finite number")
    if not math.isfinite(args.kill_grace) or args.kill_grace <= 0:
        raise ConfigError("--kill-grace must be a positive finite number")
    limits = limits_from_args(args)
    _validate_limits(limits)

    host = detect_host()
    host["mode"] = "smoke" if args.smoke else "full"
    check_architecture(host, bool(args.smoke))

    if args.smoke:
        if args.corpus:
            raise ConfigError("--corpus cannot be combined with --smoke; smoke uses a generated fixture")
        if args.target_docs not in (None, SMOKE_TARGET_DOCS) or args.target_pages not in (None, SMOKE_TARGET_PAGES):
            raise ConfigError(
                f"--smoke uses its fixed fixture ({SMOKE_TARGET_DOCS} documents, {SMOKE_TARGET_PAGES} pages); "
                "do not override --target-docs or --target-pages"
            )
        target_docs = SMOKE_TARGET_DOCS
        target_pages = SMOKE_TARGET_PAGES
        metrics_jobs = args.metrics_jobs if args.metrics_jobs is not None else SMOKE_METRICS_JOBS
        default_out = repo / "bench" / "manuals" / "results-mac-pair-smoke"
    else:
        target_docs = args.target_docs if args.target_docs is not None else DEFAULT_TARGET_DOCS
        target_pages = args.target_pages if args.target_pages is not None else DEFAULT_TARGET_PAGES
        if target_docs < 1 or target_pages < 1:
            raise ConfigError("--target-docs and --target-pages must be at least 1")
        metrics_jobs = args.metrics_jobs if args.metrics_jobs is not None else DEFAULT_METRICS_JOBS
        default_out = repo / "bench" / "manuals" / "results-mac-pair"
    if metrics_jobs < 1:
        raise ConfigError("--metrics-jobs must be at least 1")

    base_commit = resolve_commit(repo, args.base_ref)
    base_tree = resolve_tree(repo, base_commit)
    cand_commit = resolve_commit(repo, args.cand_ref)
    cand_tree = resolve_tree(repo, cand_commit)

    explicit_corpus = resolve_full_corpus(repo, args.corpus) if not args.smoke else None

    out_dir = Path(args.out).expanduser().resolve() if args.out else default_out.resolve()
    if out_dir == repo or out_dir == Path(out_dir.anchor) or out_dir == Path.home().resolve():
        raise ConfigError(f"refusing to use {out_dir} as the output directory")
    out_dir = prepare_output(out_dir, bool(args.force), bool(args.smoke))

    work_dir = out_dir / "work"
    if args.smoke:
        corpus_roots = [Path(root) for root in write_smoke_corpus(out_dir / "corpus")]
    else:
        assert explicit_corpus is not None
        corpus_roots = explicit_corpus

    log(f"[1/5] clean snapshots: {args.base_ref} {base_commit[:7]} vs {args.cand_ref} {cand_commit[:7]}")
    snapshots = {
        "baseline": make_snapshot(
            repo, args.base_ref, base_commit, base_tree,
            work_dir / "snapshots" / "baseline", work_dir / "archives" / "baseline.tar",
        ),
        "candidate": make_snapshot(
            repo, args.cand_ref, cand_commit, cand_tree,
            work_dir / "snapshots" / "candidate", work_dir / "archives" / "candidate.tar",
        ),
    }
    harness_dir = Path(snapshots["candidate"]["snapshot_dir"]) / "bench" / "manuals"
    missing_harness = [name for name in HARNESS_FILES if not (harness_dir / name).is_file()]
    if missing_harness:
        raise RuntimeError(
            f"candidate ref {args.cand_ref!r} ({cand_commit[:7]}) has no manuals harness "
            f"bench/manuals/{', '.join(missing_harness)}; use a candidate ref that contains "
            "bench/manuals (the default feat/manuals does)"
        )
    expected_harness = harness_hashes(harness_dir)

    build_jobs = args.build_jobs if args.build_jobs is not None else min(8, os.cpu_count() or 4)
    log(f"[2/5] native builds with make shared -j {build_jobs}")
    builds = {
        "baseline": build_snapshot(
            Path(snapshots["baseline"]["snapshot_dir"]), "baseline", host,
            work_dir / "build-baseline.log", build_jobs,
        ),
        "candidate": build_snapshot(
            Path(snapshots["candidate"]["snapshot_dir"]), "candidate", host,
            work_dir / "build-candidate.log", build_jobs,
        ),
    }

    run_config = {
        "target_docs": target_docs,
        "target_pages": target_pages,
        "seed": args.seed,
        "page_allocation": args.page_allocation,
        "jobs": args.jobs,
        "metrics_jobs": metrics_jobs,
        "timeout_s": float(args.timeout),
        "kill_grace_s": float(args.kill_grace),
    }
    runs: dict[str, Any] = {}
    reports: dict[str, Any] = {}
    for index, label in enumerate(("baseline", "candidate"), start=3):
        log(f"[{index}/5] running {label} ({target_docs} docs / {target_pages} pages, jobs {args.jobs})")
        result = run_harness_once(
            label, harness_dir, Path(snapshots[label]["snapshot_dir"]), builds[label],
            corpus_roots, out_dir, run_config, host, out_dir / "logs" / f"run-{label}.log",
        )
        reports[label] = result.pop("report_data")
        runs[label] = result

    log("[5/5] pairing reports and evaluating gates")
    analysis = pair_reports(reports["baseline"], reports["candidate"], limits, expected_harness)

    comparison_path = out_dir / "comparison.json"
    summary_path = out_dir / "summary.txt"
    comparison: dict[str, Any] = {
        "schema": SCHEMA,
        "generated_at": iso_now(),
        "mode": "smoke" if args.smoke else "full",
        "network_used": False,
        "host": host,
        "refs": {"baseline": args.base_ref, "candidate": args.cand_ref},
        "harness": {
            "source": "candidate clean snapshot bench/manuals",
            "dir": str(harness_dir.resolve()),
            **expected_harness,
        },
        "snapshots": snapshots,
        "builds": builds,
        "runs": runs,
        "options": {
            **run_config,
            "build_jobs": build_jobs,
            "corpus_roots": [str(root) for root in corpus_roots],
            "smoke": bool(args.smoke),
        },
        "limits": limits,
        **analysis,
        "outputs": {
            "directory": str(out_dir),
            "comparison": str(comparison_path),
            "summary": str(summary_path),
        },
    }
    comparison_path.write_text(json.dumps(comparison, indent=2, sort_keys=False) + "\n", encoding="utf-8")
    summary_text = format_comparison(comparison)
    summary_path.write_text(summary_text, encoding="utf-8")
    print(summary_text, end="")
    return 0 if analysis["gates"]["passed"] else 1


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return run_benchmark(args)
    except ConfigError as exc:
        print(f"mac_pair.py: error: {exc}", file=sys.stderr)
        return 2
    except RuntimeError as exc:
        print(f"mac_pair.py: error: {exc}", file=sys.stderr)
        return 2
    except KeyboardInterrupt:
        print("mac_pair.py: interrupted", file=sys.stderr)
        return 130


if __name__ == "__main__":
    sys.exit(main())
