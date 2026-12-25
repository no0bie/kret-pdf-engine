#!/usr/bin/env python3
"""Tests for mac_pair.py: architecture policy, clean snapshots, gates, CLI and smoke.

Run with:  python3 bench/manuals/test_mac_pair.py
The end-to-end smoke test needs git, make, a C compiler and ar; it is skipped
when the tool's own architecture policy refuses to run a smoke benchmark.
"""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mac_pair  # noqa: E402

GATE_NAMES = [
    "plan_identical",
    "no_new_failures",
    "mae_non_regression",
    "cer_non_regression",
    "missing_glyphs_non_regression",
    "search_recall_non_regression",
    "render_p50_non_regression",
    "render_p95_non_regression",
    "peak_rss_p95_non_regression",
]
RUNNER_HASHES = {
    "coordinator": "c" * 64,
    "worker": "w" * 64,
    "metrics": "m" * 64,
}


# ---------------------------------------------------------------------------
# Binary header helpers
# ---------------------------------------------------------------------------

def macho_thin(cputype: int) -> bytes:
    return bytes.fromhex("cffaedfe") + struct.pack("<II", cputype, 0) + b"\x00" * 32


def macho_universal(*cputypes: int) -> bytes:
    data = bytes.fromhex("cafebabe") + struct.pack(">I", len(cputypes))
    for cputype in cputypes:
        data += struct.pack(">IIIII", cputype, 0, 0, 0, 0)
    return data


def elf_header(machine: int) -> bytes:
    data = bytearray(64)
    data[:4] = b"\x7fELF"
    data[4] = 2
    data[5] = 1
    data[18:20] = struct.pack("<H", machine)
    return bytes(data)


ARM64 = 0x0100000C
X86_64 = 0x01000007


def fake_host_machine(tmp: Path, exe_bytes: bytes, name: str = "python3") -> str:
    exe = tmp / name
    exe.write_bytes(exe_bytes)
    return str(exe)


def apple_sysctls(**overrides: str | None) -> dict[str, str | None]:
    values: dict[str, str | None] = {
        "hw.optional.arm64": "1",
        "sysctl.proc_translated": "0",
        "hw.memsize": str(32 * 1024 ** 3),
        "machdep.cpu.brand_string": "Apple Test Silicon",
    }
    values.update(overrides)
    return values


def fake_detect(exe: str, sysctls: dict[str, str | None], machine: str, platform_name: str = "Darwin") -> dict:
    return mac_pair.detect_host(
        read_sysctl=lambda key: sysctls.get(key),
        platform_name=platform_name,
        machine=machine,
        python_executable=exe,
    )


# ---------------------------------------------------------------------------
# Tiny git repository helper
# ---------------------------------------------------------------------------

def run_cmd(args: list[str], cwd: Path | None = None, check: bool = True) -> subprocess.CompletedProcess:
    proc = subprocess.run(args, cwd=str(cwd) if cwd else None, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if check and proc.returncode != 0:
        raise AssertionError(f"command failed ({proc.returncode}): {args}\n{proc.stdout}\n{proc.stderr}")
    return proc


def init_git_repo(repo: Path) -> None:
    repo.mkdir(parents=True, exist_ok=True)
    run_cmd(["git", "init", "-q"], cwd=repo)
    run_cmd(["git", "config", "user.email", "scratch@example.invalid"], cwd=repo)
    run_cmd(["git", "config", "user.name", "Scratch"], cwd=repo)


def commit_all(repo: Path, message: str) -> str:
    run_cmd(["git", "add", "-A"], cwd=repo)
    run_cmd(["git", "commit", "-qm", message], cwd=repo)
    return run_cmd(["git", "rev-parse", "HEAD"], cwd=repo).stdout.strip()


# ---------------------------------------------------------------------------
# Raw benchmark report fixtures (in-memory, no PDFs involved)
# ---------------------------------------------------------------------------

def make_page(status: str = "ok", **overrides) -> dict:
    if status != "ok":
        page = {"status": status, "stage": "render", "reason": "injected failure"}
        page.update(overrides)
        return page
    page = {
        "status": "ok",
        "render_ms": 10.0,
        "extract_ms": 1.0,
        "search_ms": 0.5,
        "repeat_ms": 0.2,
        "mae": 1.0,
        "cer": 0.0,
        "missing_glyphs": 0,
        "ref_excluded": None,
        "ref_queries": 4,
        "ref_found": 4,
        "ref_missed": 0,
        "ref_inconclusive": 0,
        "ref_errors": 0,
    }
    page.update(overrides)
    return page


def make_doc(doc_id: str, pages: dict[int, dict], open_ms: float = 1.0, peak_mib: float = 20.0) -> dict:
    return {
        "id": doc_id,
        "relpath": f"corpus/{doc_id}.pdf",
        "sha256": hashlib.sha256(doc_id.encode()).hexdigest(),
        "pages_planned": len(pages),
        "worker_status": "ok",
        "open_ms": open_ms,
        "peak_mib": peak_mib,
        "pages": [{"page": number, **page} for number, page in sorted(pages.items())],
    }


def default_docs(candidate: bool = False) -> list[dict]:
    if not candidate:
        return [
            make_doc("doc-a", {1: make_page(render_ms=10.0), 2: make_page(render_ms=11.0)}, open_ms=1.0, peak_mib=20.0),
            make_doc("doc-b", {1: make_page(render_ms=12.0), 2: make_page(render_ms=13.0)}, open_ms=2.0, peak_mib=21.0),
        ]
    return [
        make_doc("doc-a", {1: make_page(render_ms=8.0), 2: make_page(render_ms=8.5)}, open_ms=0.9, peak_mib=20.5),
        make_doc("doc-b", {1: make_page(render_ms=8.8), 2: make_page(render_ms=9.0)}, open_ms=0.95, peak_mib=21.5),
    ]


def replace_page(docs: list[dict], doc_index: int, page_index: int, page: dict) -> None:
    original = docs[doc_index]["pages"][page_index]
    replacement = {"page": original["page"]}
    replacement.update(page)
    docs[doc_index]["pages"][page_index] = replacement


def make_report(
    docs: list[dict],
    *,
    lib_sha: str = "a" * 64,
    selection: str = "selection-sha",
    content: str = "content-sha",
    plan_complete: bool = True,
    complete: bool = True,
    runner_hashes: dict[str, str] | None = None,
    mutate_config=None,
) -> dict:
    hashes = runner_hashes or RUNNER_HASHES
    config: dict = {
        "coordinator": {"sha256": hashes["coordinator"]},
        "worker": {"sha256": hashes["worker"]},
        "metrics": {"sha256": hashes["metrics"]},
        "corpus": {"roots": ["/cache/electronics", "/cache/equipment", "/cache/technical"]},
        "target_docs": 2,
        "target_pages": 4,
        "seed": 2026,
        "page_allocation": "even",
        "jobs": 1,
        "metrics_jobs": 2,
        "python": "/fake/python3",
        "output": f"/tmp/run-{lib_sha[:6]}",
        "argv": ["run.py", "--lib", f"/tmp/lib-{lib_sha[:6]}.so", "--output", f"/tmp/run-{lib_sha[:6]}"],
        "lib": {"sha256": lib_sha, "path": f"/tmp/lib-{lib_sha[:6]}.so"},
    }
    if mutate_config:
        mutate_config(config)
    pages_total = sum(len(doc["pages"]) for doc in docs)
    return {
        "schema": mac_pair.REPORT_SCHEMA,
        "complete": complete,
        "all_pages_ok": all(page.get("status") == "ok" for doc in docs for page in doc["pages"]),
        "config": config,
        "corpus": {"content_sha256": content},
        "plan": {
            "complete": plan_complete,
            "selection_sha256": selection,
            "docs_selected": len(docs),
            "pages_selected": pages_total,
        },
        "docs": docs,
        "environment": {"system": "Darwin", "machine": "arm64"},
        "manifest": {"inputs": {"lib_sha256": lib_sha}},
        "summary": {
            "docs_planned": len(docs), "pages_planned": pages_total,
            "pages_ok": sum(1 for doc in docs for page in doc["pages"] if page.get("status") == "ok"),
            "pages_failed": sum(1 for doc in docs for page in doc["pages"] if page.get("status") != "ok"),
            "pages_metrics_failed": 0,
        },
    }


def gate_map(analysis: dict) -> dict[str, dict]:
    return {check["name"]: check for check in analysis["gates"]["checks"]}


def pair_default(base: dict | None = None, cand: dict | None = None, **limits) -> dict:
    base = base if base is not None else make_report(default_docs(False), lib_sha="a" * 64)
    cand = cand if cand is not None else make_report(default_docs(True), lib_sha="b" * 64)
    merged = mac_pair.default_limits()
    merged.update(limits)
    return mac_pair.pair_reports(base, cand, merged)


def comparison_stub(analysis: dict, base: dict, cand: dict) -> dict:
    return {
        "mode": "smoke",
        "network_used": False,
        "host": {
            "system": "Linux", "release": "test", "machine": "x86_64", "cpu_brand": "Test CPU",
            "ram_mib": 1024.0, "python_version": "3.12.0",
        },
        "snapshots": {
            "baseline": {"ref": "main", "commit": "1" * 40},
            "candidate": {"ref": "feat/manuals", "commit": "2" * 40},
        },
        "builds": {
            "baseline": {"lib_sha256": base["config"]["lib"]["sha256"], "lib_archs": ["x86_64"]},
            "candidate": {"lib_sha256": cand["config"]["lib"]["sha256"], "lib_archs": ["x86_64"]},
        },
        "outputs": {"comparison": "/tmp/mac-pair-test/comparison.json", "summary": "/tmp/mac-pair-test/summary.txt"},
        **analysis,
    }


# ---------------------------------------------------------------------------
# Architecture detection and policy
# ---------------------------------------------------------------------------

class ArchitectureTests(unittest.TestCase):
    def test_macho_headers_are_parsed(self):
        self.assertEqual(mac_pair.macho_archs_bytes(macho_thin(ARM64)), ["arm64"])
        self.assertEqual(mac_pair.macho_archs_bytes(macho_thin(X86_64)), ["x86_64"])
        self.assertEqual(mac_pair.macho_archs_bytes(macho_universal(X86_64, ARM64)), ["arm64", "x86_64"])
        self.assertEqual(mac_pair.macho_archs_bytes(macho_thin(0x12345678)), [])
        self.assertEqual(mac_pair.macho_archs_bytes(b"not a binary"), [])

    def test_elf_headers_are_parsed(self):
        self.assertEqual(mac_pair.elf_archs_bytes(elf_header(0xB7)), ["aarch64"])
        self.assertEqual(mac_pair.elf_archs_bytes(elf_header(0x3E)), ["x86_64"])
        self.assertEqual(mac_pair.elf_archs_bytes(elf_header(0x9999)), [])

    def test_fake_m3_is_detected_as_native_arm64(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = fake_host_machine(Path(tmp), macho_thin(ARM64))
            host = fake_detect(exe, apple_sysctls(), "arm64")
            self.assertTrue(host["apple_silicon"])
            self.assertTrue(host["native_arm64"])
            self.assertFalse(host["rosetta_translated"])
            self.assertEqual(host["ram_mib"], 32768.0)
            self.assertEqual(host["hw_optional_arm64"], "1")
            self.assertEqual(host["proc_translated_raw"], "0")
            mac_pair.check_architecture(host, False)
            mac_pair.check_architecture(host, True)
            text = mac_pair.format_host(host)
            self.assertIn("not Rosetta", text)
            self.assertIn("Apple Test Silicon", text)

    def test_rosetta_is_rejected_for_full_and_smoke(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = fake_host_machine(Path(tmp), macho_universal(X86_64, ARM64))
            host = fake_detect(exe, apple_sysctls(**{"sysctl.proc_translated": "1"}), "x86_64")
            self.assertTrue(host["rosetta_translated"])
            self.assertFalse(host["native_arm64"])
            for smoke in (False, True):
                with self.assertRaises(mac_pair.ConfigError) as ctx:
                    mac_pair.check_architecture(host, smoke)
                self.assertIn("Rosetta", str(ctx.exception))

    def test_missing_translated_sysctl_falls_back_to_conservative_guess(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = fake_host_machine(Path(tmp), macho_thin(X86_64))
            host = fake_detect(exe, apple_sysctls(**{"sysctl.proc_translated": None}), "x86_64")
            self.assertIsNone(host["proc_translated_raw"])
            self.assertTrue(host["rosetta_translated"])
            self.assertFalse(host["native_arm64"])
            with self.assertRaises(mac_pair.ConfigError) as ctx:
                mac_pair.check_architecture(host, False)
            self.assertIn("Rosetta", str(ctx.exception))

    def test_x86_machine_on_apple_silicon_is_rosetta_even_if_flag_reads_zero(self):
        # A child `sysctl -n sysctl.proc_translated` reports its own native state (0),
        # so an x86_64 machine string on Apple Silicon must be refused regardless of it.
        with tempfile.TemporaryDirectory() as tmp:
            exe = fake_host_machine(Path(tmp), macho_universal(X86_64, ARM64))
            host = fake_detect(exe, apple_sysctls(), "x86_64")
            self.assertEqual(host["proc_translated_raw"], "0")
            self.assertTrue(host["rosetta_translated"])
            self.assertFalse(host["native_arm64"])
            with self.assertRaises(mac_pair.ConfigError) as ctx:
                mac_pair.check_architecture(host, True)
            self.assertIn("Rosetta", str(ctx.exception))

    def test_rosetta_flag_is_refused_even_if_machine_looks_arm64(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = fake_host_machine(Path(tmp), macho_universal(X86_64, ARM64))
            host = fake_detect(exe, apple_sysctls(**{"sysctl.proc_translated": "1"}), "arm64")
            self.assertEqual(host["proc_translated_raw"], "1")
            self.assertTrue(host["rosetta_translated"])
            self.assertFalse(host["native_arm64"])
            with self.assertRaises(mac_pair.ConfigError) as ctx:
                mac_pair.check_architecture(host, False)
            self.assertIn("Rosetta", str(ctx.exception))

    def test_sysctlbyname_values_are_decoded(self):
        self.assertEqual(mac_pair._decode_sysctl_value("hw.memsize", (32 * 1024 ** 3).to_bytes(8, "little")), str(32 * 1024 ** 3))
        self.assertEqual(mac_pair._decode_sysctl_value("hw.optional.arm64", b"\x01\x00\x00\x00"), "1")
        self.assertEqual(mac_pair._decode_sysctl_value("sysctl.proc_translated", b"\x00\x00\x00\x00"), "0")
        self.assertEqual(mac_pair._decode_sysctl_value("machdep.cpu.brand_string", b"Apple Test Silicon\x00\x00\x00"), "Apple Test Silicon")
        self.assertIsNone(mac_pair._decode_sysctl_value("hw.memsize", b""))
        self.assertIsNone(mac_pair._decode_sysctl_value("machdep.cpu.brand_string", b"\x00"))
        # Reading integers as text is deliberately not supported: this is what separates a
        # real sysctlbyname reader from parsing `sysctl -n` output.
        self.assertNotEqual(mac_pair._decode_sysctl_value("hw.optional.arm64", b"1\x00\x00\x00"), "1")

    def test_cli_fallback_never_trusts_a_childs_proc_translated(self):
        completed = subprocess.CompletedProcess(["sysctl"], 0, stdout="0\n", stderr="")
        with mock.patch.object(mac_pair.shutil, "which", return_value="/usr/sbin/sysctl") as which, \
                mock.patch.object(mac_pair.subprocess, "run", return_value=completed) as run:
            read = mac_pair._cli_sysctl_reader()
            self.assertIsNone(read("sysctl.proc_translated"))
            run.assert_not_called()
            self.assertEqual(read("hw.optional.arm64"), "0")
            self.assertEqual(run.call_count, 1)
            which.assert_called_once_with("sysctl")

    def test_real_reader_falls_back_to_cli_when_ctypes_fails(self):
        sentinel = lambda name: None
        with mock.patch.object(mac_pair, "_ctypes_sysctl_reader", side_effect=OSError("no libc")), \
                mock.patch.object(mac_pair, "_cli_sysctl_reader", return_value=sentinel) as cli:
            reader = mac_pair._real_sysctl_reader()
        self.assertIs(reader, sentinel)
        cli.assert_called_once_with()

    def test_cli_fallback_reports_none_on_error_output(self):
        completed = subprocess.CompletedProcess(["sysctl"], 1, stdout="", stderr="unknown oid")
        with mock.patch.object(mac_pair.shutil, "which", return_value="/usr/sbin/sysctl"), \
                mock.patch.object(mac_pair.subprocess, "run", return_value=completed):
            self.assertIsNone(mac_pair._cli_sysctl_reader()("hw.memsize"))

    def test_injected_reader_avoids_real_sysctl(self):
        reads: list[str] = []

        def reader(name: str):
            reads.append(name)
            return {"hw.optional.arm64": "1", "sysctl.proc_translated": "0",
                    "machdep.cpu.brand_string": "Apple Test Silicon", "hw.memsize": str(16 * 1024 ** 3)}.get(name)

        with tempfile.TemporaryDirectory() as tmp:
            exe = fake_host_machine(Path(tmp), macho_thin(ARM64))
            host = mac_pair.detect_host(reader, "Darwin", "arm64", exe)
        self.assertEqual(reads, ["hw.optional.arm64", "sysctl.proc_translated", "machdep.cpu.brand_string", "hw.memsize"])
        self.assertTrue(host["native_arm64"])
        self.assertEqual(host["ram_mib"], 16384.0)

    def test_intel_mac_is_rejected(self):
        sysctls = apple_sysctls(**{
            "hw.optional.arm64": "0", "sysctl.proc_translated": None,
            "machdep.cpu.brand_string": "Intel Test CPU",
        })
        with tempfile.TemporaryDirectory() as tmp:
            exe = fake_host_machine(Path(tmp), macho_thin(X86_64))
            host = fake_detect(exe, sysctls, "x86_64")
            self.assertFalse(host["apple_silicon"])
            self.assertFalse(host["rosetta_translated"])
            self.assertFalse(host["native_arm64"])
            for smoke in (False, True):
                with self.assertRaises(mac_pair.ConfigError) as ctx:
                    mac_pair.check_architecture(host, smoke)
                self.assertIn("native Apple Silicon", str(ctx.exception))

    def test_x86_python_binary_on_apple_silicon_is_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = fake_host_machine(Path(tmp), macho_thin(X86_64))
            host = fake_detect(exe, apple_sysctls(), "arm64")
            self.assertEqual(host["python_archs"], ["x86_64"])
            self.assertFalse(host["rosetta_translated"])
            self.assertFalse(host["native_arm64"])
            with self.assertRaises(mac_pair.ConfigError) as ctx:
                mac_pair.check_architecture(host, False)
            self.assertIn("arm64 Python", str(ctx.exception))

    def test_linux_allows_smoke_only_without_reading_mac_sysctls(self):
        def forbidden(_key: str):
            raise AssertionError("sysctl must not be consulted on Linux")

        with tempfile.TemporaryDirectory() as tmp:
            exe = fake_host_machine(Path(tmp), elf_header(0x3E))
            host = mac_pair.detect_host(
                read_sysctl=forbidden, platform_name="Linux", machine="x86_64", python_executable=exe,
            )
            self.assertEqual(host["python_archs"], ["x86_64"])
            self.assertFalse(host["rosetta_translated"])
            self.assertFalse(host["native_arm64"])
            mac_pair.check_architecture(host, True)
            with self.assertRaises(mac_pair.ConfigError) as ctx:
                mac_pair.check_architecture(host, False)
            self.assertIn("--smoke", str(ctx.exception))
            self.assertIn("smoke only", mac_pair.format_host(host))

    def test_other_platforms_are_rejected_even_for_smoke(self):
        host = {"system": "Windows", "machine": "AMD64", "native_arm64": False, "rosetta_translated": False}
        with self.assertRaises(mac_pair.ConfigError):
            mac_pair.check_architecture(host, True)
        with self.assertRaises(mac_pair.ConfigError):
            mac_pair.check_architecture(host, False)


class EnvironmentTests(unittest.TestCase):
    def test_build_environment_drops_compiler_overrides(self):
        env = {
            "PATH": "/usr/bin", "HOME": "/home/tester", "CC": "x86_64-apple-darwin-clang",
            "CFLAGS": "-O0", "ARCH_FLAGS": "-arch x86_64", "LDFLAGS": "-m32", "BUILD_DIR": "/tmp/elsewhere",
            "MAKEFLAGS": "-f nope", "MAKELEVEL": "1", "LD_PRELOAD": "/tmp/hook.so", "DYLD_LIBRARY_PATH": "/x",
            "DYLD_INSERT_LIBRARIES": "/tmp/inject.dylib", "BP_MANUAL_RENDER_ONLY": "1", "KEEP_ME": "yes",
        }
        cleaned = mac_pair.clean_build_env(env)
        self.assertEqual(cleaned, {"PATH": "/usr/bin", "HOME": "/home/tester", "KEEP_ME": "yes"})
        self.assertIn("CC", env)

    def test_run_environment_drops_harness_hooks_only(self):
        env = {
            "PATH": "/usr/bin", "CC": "cc", "LD_PRELOAD": "/tmp/hook.so", "BP_MANUAL_RENDER_ONLY": "1",
            "DYLD_INSERT_LIBRARIES": "/tmp/inject.dylib", "DYLD_FORCE_FLAT_NAMESPACE": "1",
        }
        cleaned = mac_pair.clean_run_env(env)
        self.assertEqual(cleaned, {"PATH": "/usr/bin", "CC": "cc", "PYTHONDONTWRITEBYTECODE": "1"})


# ---------------------------------------------------------------------------
# Clean snapshots, output safety and corpus resolution
# ---------------------------------------------------------------------------

class SnapshotTests(unittest.TestCase):
    def test_clean_snapshot_uses_only_the_commit(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            repo = root / "repo"
            init_git_repo(repo)
            (repo / "tracked.txt").write_text("committed\n")
            commit = commit_all(repo, "base")
            (repo / "tracked.txt").write_text("DIRTY WORKTREE\n")
            (repo / "staged.txt").write_text("STAGED ONLY\n")
            run_cmd(["git", "add", "staged.txt"], cwd=repo)
            (repo / "untracked.txt").write_text("UNTRACKED\n")

            info = mac_pair.create_clean_snapshot(repo, commit, root / "snap", root / "snap.tar")
            self.assertTrue(info["clean_git_archive"])
            self.assertEqual((root / "snap" / "tracked.txt").read_text(), "committed\n")
            self.assertFalse((root / "snap" / "staged.txt").exists())
            self.assertFalse((root / "snap" / "untracked.txt").exists())
            self.assertFalse((root / "snap" / ".git").exists())
            self.assertEqual(info["archive_sha256"], mac_pair.sha256_file(root / "snap.tar"))
            self.assertEqual(info["archive_bytes"], (root / "snap.tar").stat().st_size)

    def test_clean_snapshot_rejects_symlinks_in_archive(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            repo = root / "repo"
            init_git_repo(repo)
            (repo / "target.txt").write_text("target\n")
            (repo / "link.txt").symlink_to("target.txt")
            commit = commit_all(repo, "with symlink")
            with self.assertRaises(RuntimeError) as ctx:
                mac_pair.create_clean_snapshot(repo, commit, root / "snap", root / "snap.tar")
            self.assertIn("unsupported special file", str(ctx.exception))

    def test_invalid_refs_are_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            init_git_repo(repo)
            (repo / "a.txt").write_text("a\n")
            commit_all(repo, "base")
            self.assertEqual(len(mac_pair.resolve_commit(repo, "HEAD")), 40)
            for bad in ("does-not-exist", "--help", "-n", "bad ref"):
                with self.assertRaises(mac_pair.ConfigError):
                    mac_pair.resolve_commit(repo, bad)


class OutputSafetyTests(unittest.TestCase):
    def test_fresh_and_owned_outputs_are_managed_safely(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "out"
            mac_pair.prepare_output(out, force=False, smoke=True)
            self.assertTrue((out / mac_pair.MARKER_NAME).is_file())
            (out / "old.txt").write_text("old\n")
            with self.assertRaises(mac_pair.ConfigError) as ctx:
                mac_pair.prepare_output(out, force=False, smoke=True)
            self.assertIn("--force", str(ctx.exception))
            mac_pair.prepare_output(out, force=True, smoke=False)
            self.assertFalse((out / "old.txt").exists())
            self.assertTrue((out / mac_pair.MARKER_NAME).is_file())

    def test_foreign_non_empty_directory_is_never_replaced(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "precious"
            out.mkdir()
            (out / "notes.txt").write_text("do not delete\n")
            with self.assertRaises(mac_pair.ConfigError) as ctx:
                mac_pair.prepare_output(out, force=True, smoke=True)
            self.assertIn("refusing to replace", str(ctx.exception))
            self.assertEqual((out / "notes.txt").read_text(), "do not delete\n")

    def test_empty_existing_directory_is_accepted(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "empty"
            out.mkdir()
            mac_pair.prepare_output(out, force=False, smoke=True)
            self.assertTrue((out / mac_pair.MARKER_NAME).is_file())


class CorpusTests(unittest.TestCase):
    def test_cached_corpus_defaults_require_all_three_categories(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            base = repo / "bench" / "manuals" / "corpus"
            with self.assertRaises(mac_pair.ConfigError):
                mac_pair.resolve_full_corpus(repo, None)
            for name in ("electronics", "equipment", "technical"):
                (base / name).mkdir(parents=True)
            roots = mac_pair.resolve_full_corpus(repo, None)
            self.assertEqual(roots, [base / name for name in ("electronics", "equipment", "technical")])
            shutil.rmtree(base / "technical")
            with self.assertRaises(mac_pair.ConfigError) as ctx:
                mac_pair.resolve_full_corpus(repo, None)
            self.assertIn("incomplete (missing technical)", str(ctx.exception))
            (base / "technical").mkdir()
            shutil.rmtree(base / "electronics")
            (base / "disc").mkdir()
            custom = mac_pair.resolve_full_corpus(repo, [str(base / "disc")])
            self.assertEqual(custom, [(base / "disc").resolve()])

    def test_explicit_corpus_must_exist(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            repo.mkdir()
            with self.assertRaises(mac_pair.ConfigError) as ctx:
                mac_pair.resolve_full_corpus(repo, [str(repo / "missing")])
            self.assertIn("does not exist", str(ctx.exception))

    def test_smoke_corpus_is_deterministic_and_has_expected_pages(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            first = mac_pair.write_smoke_corpus(root / "one")
            second = mac_pair.write_smoke_corpus(root / "two")
            self.assertEqual(first, [str((root / "one").resolve())])
            self.assertEqual(second, [str((root / "two").resolve())])
            alpha_one = (root / "one" / "alpha_manual.pdf").read_bytes()
            alpha_two = (root / "two" / "alpha_manual.pdf").read_bytes()
            beta_one = (root / "one" / "beta_guide.pdf").read_bytes()
            self.assertEqual(alpha_one, alpha_two)
            self.assertTrue(alpha_one.startswith(b"%PDF-1.4"))
            self.assertIn(b"/Count 3", alpha_one)
            self.assertIn(b"/Count 2", beta_one)
            self.assertEqual(len(list((root / "one").glob("*.pdf"))), 2)


# ---------------------------------------------------------------------------
# Pairing, summary statistics and gates
# ---------------------------------------------------------------------------

class PairingTests(unittest.TestCase):
    def test_clean_pair_passes_all_gates(self):
        base = make_report(default_docs(False), lib_sha="a" * 64)
        cand = make_report(default_docs(True), lib_sha="b" * 64)
        analysis = pair_default(base, cand)
        gates = gate_map(analysis)
        self.assertEqual([check["name"] for check in analysis["gates"]["checks"]], GATE_NAMES)
        self.assertEqual(analysis["result"], "PASS", msg=[c for c in gates.values() if not c["passed"]])
        self.assertEqual(analysis["gates"]["passed_count"], 9)
        self.assertEqual(analysis["gates"]["total"], 9)
        self.assertTrue(analysis["plan"]["identical"])
        self.assertEqual(analysis["plan"]["problems"], [])
        self.assertEqual(analysis["pairing"]["both_ok"], 4)
        self.assertEqual(analysis["pairing"]["paired_docs"], 2)
        self.assertEqual(analysis["latency"]["open"]["baseline"]["n"], 2)
        self.assertEqual(analysis["latency"]["render"]["baseline"]["n"], 4)
        self.assertAlmostEqual(analysis["latency"]["render"]["baseline"]["p50"], 11.5, places=4)
        self.assertAlmostEqual(analysis["latency"]["render"]["candidate"]["p50"], 8.65, places=4)
        self.assertLess(analysis["latency"]["render"]["comparison"]["p50"]["pct"], 0)
        self.assertEqual(analysis["memory"]["peak_mib"]["baseline"]["p50"], 20.5)
        self.assertEqual(analysis["quality"]["paired_pages"], 4)
        self.assertEqual(analysis["quality"]["search_recall"]["baseline"]["queries_evaluated"], 16)
        self.assertEqual(analysis["quality"]["search_recall"]["candidate"]["queries_found"], 16)
        self.assertEqual(analysis["quality"]["search_recall"]["delta"], 0.0)

    def test_memory_regression_fails_its_gate(self):
        docs = default_docs(True)
        docs[0]["peak_mib"] = 26.0
        docs[1]["peak_mib"] = 27.0
        analysis = pair_default(cand=make_report(docs, lib_sha="b" * 64))
        gates = gate_map(analysis)
        self.assertFalse(gates["peak_rss_p95_non_regression"]["passed"])
        self.assertEqual(analysis["result"], "FAIL")
        failed = [name for name, gate in gates.items() if not gate["passed"]]
        self.assertEqual(failed, ["peak_rss_p95_non_regression"])
        self.assertIn("allowed regression +10%", gates["peak_rss_p95_non_regression"]["detail"])

    def test_memory_within_tolerance_passes(self):
        docs = default_docs(True)
        docs[0]["peak_mib"] = 22.0
        docs[1]["peak_mib"] = 23.1  # p95 21.0 -> 23.1 is exactly +10 percent
        analysis = pair_default(cand=make_report(docs, lib_sha="b" * 64))
        self.assertTrue(gate_map(analysis)["peak_rss_p95_non_regression"]["passed"])

    def test_render_p95_regression_fails_but_p50_improvement_passes(self):
        docs = default_docs(True)
        docs[0]["pages"][0]["render_ms"] = 9.0
        docs[0]["pages"][1]["render_ms"] = 9.0
        docs[1]["pages"][0]["render_ms"] = 9.0
        docs[1]["pages"][1]["render_ms"] = 20.0
        analysis = pair_default(cand=make_report(docs, lib_sha="b" * 64))
        gates = gate_map(analysis)
        self.assertTrue(gates["render_p50_non_regression"]["passed"])
        self.assertFalse(gates["render_p95_non_regression"]["passed"])
        self.assertEqual(analysis["result"], "FAIL")
        self.assertEqual([name for name, gate in gates.items() if not gate["passed"]], ["render_p95_non_regression"])

    def test_quality_regressions_fail_their_own_gates(self):
        def set_mae(docs):
            for page in docs[1]["pages"]:
                page["mae"] = 1.2  # baseline mean 1.0, allowed increase 0.05

        def set_base_cer(docs):
            for doc in docs:
                for page in doc["pages"]:
                    page["cer"] = 0.001

        def set_cer(docs):
            for doc in docs:
                for page in doc["pages"]:
                    page["cer"] = 0.002  # baseline 0.001, allowed increase 0.0005

        def set_glyphs(docs):
            docs[0]["pages"][0]["missing_glyphs"] = 1

        def drop_recall(docs):
            docs[0]["pages"][0].update(ref_found=3, ref_missed=1)  # 15/16 instead of 16/16

        scenarios = {
            "mae_non_regression": (None, set_mae),
            "cer_non_regression": (set_base_cer, set_cer),
            "missing_glyphs_non_regression": (None, set_glyphs),
            "search_recall_non_regression": (None, drop_recall),
        }
        for expected_gate, (mutate_base, mutate_cand) in scenarios.items():
            with self.subTest(gate=expected_gate):
                base_docs = default_docs(False)
                if mutate_base:
                    mutate_base(base_docs)
                cand_docs = default_docs(True)
                mutate_cand(cand_docs)
                analysis = pair_default(
                    make_report(base_docs, lib_sha="a" * 64),
                    make_report(cand_docs, lib_sha="b" * 64),
                )
                gates = gate_map(analysis)
                self.assertFalse(gates[expected_gate]["passed"], msg=gates[expected_gate])
                self.assertEqual(
                    [name for name, gate in gates.items() if not gate["passed"]], [expected_gate],
                    msg={name: gate for name, gate in gates.items() if not gate["passed"]},
                )
                self.assertEqual(analysis["result"], "FAIL")

    def test_quality_tolerances_are_inclusive(self):
        docs = default_docs(True)
        for doc in docs:
            for page in doc["pages"]:
                page["mae"] = 1.05
                page["cer"] = 0.0005
                page["missing_glyphs"] = 0
        base = make_report(default_docs(False), lib_sha="a" * 64)
        analysis = pair_default(base, make_report(docs, lib_sha="b" * 64), mae_tolerance=0.05, cer_tolerance=0.0005)
        gates = gate_map(analysis)
        self.assertTrue(gates["mae_non_regression"]["passed"], msg=gates["mae_non_regression"])
        self.assertTrue(gates["cer_non_regression"]["passed"], msg=gates["cer_non_regression"])
        self.assertEqual(analysis["result"], "PASS")

    def test_recall_tolerance_allows_small_drops(self):
        docs = default_docs(True)
        docs[0]["pages"][0].update(ref_found=3, ref_missed=1)  # 15/16 = 0.9375
        cand = make_report(docs, lib_sha="b" * 64)
        strict = pair_default(cand=cand)
        self.assertFalse(gate_map(strict)["search_recall_non_regression"]["passed"])
        self.assertEqual(strict["quality"]["search_recall"]["candidate"]["recall"], 0.9375)
        tolerant = pair_default(cand=cand, recall_tolerance=0.0625)
        self.assertTrue(gate_map(tolerant)["search_recall_non_regression"]["passed"], msg=gate_map(tolerant)["search_recall_non_regression"])
        self.assertEqual(tolerant["result"], "PASS")

    def test_recall_unavailable_when_no_evaluated_queries(self):
        docs = default_docs(True)
        for doc in docs:
            for page in doc["pages"]:
                page.update(ref_inconclusive=4, ref_found=0, ref_missed=0)
        analysis = pair_default(cand=make_report(docs, lib_sha="b" * 64))
        gate = gate_map(analysis)["search_recall_non_regression"]
        self.assertFalse(gate["passed"])
        self.assertIn("unavailable", gate["detail"])
        self.assertIsNone(analysis["quality"]["search_recall"]["candidate"]["recall"])

    def test_search_recall_uses_found_over_found_plus_missed(self):
        base_docs = default_docs(False)
        cand_docs = default_docs(True)
        base_docs[0]["pages"][0].update(ref_found=2, ref_missed=0, ref_inconclusive=2, ref_queries=4)
        cand_docs[0]["pages"][0].update(ref_found=2, ref_missed=0, ref_inconclusive=2, ref_queries=4)
        base_docs[0]["pages"][1].update(ref_queries=5, ref_found=4, ref_missed=1, ref_inconclusive=0)
        cand_docs[0]["pages"][1].update(ref_queries=5, ref_found=4, ref_missed=1, ref_inconclusive=0)
        analysis = pair_default(make_report(base_docs, lib_sha="a" * 64), make_report(cand_docs, lib_sha="b" * 64))
        rb = analysis["quality"]["search_recall"]["baseline"]
        rc = analysis["quality"]["search_recall"]["candidate"]
        self.assertEqual(rb["queries_issued"], 17)
        self.assertEqual(rb["queries_evaluated"], 15)
        self.assertEqual(rb["queries_found"], 14)
        self.assertEqual(rb["queries_inconclusive"], 2)
        self.assertEqual(rb["recall"], round(14 / 15, 4))
        self.assertEqual(rc["queries_found"], 14)
        self.assertTrue(gate_map(analysis)["search_recall_non_regression"]["passed"])

    def test_new_failure_fails_pairing_and_excludes_failed_page_from_metrics(self):
        docs = default_docs(True)
        replace_page(docs, 1, 1, make_page("error"))
        analysis = pair_default(cand=make_report(docs, lib_sha="b" * 64))
        gates = gate_map(analysis)
        self.assertFalse(gates["no_new_failures"]["passed"])
        self.assertTrue(gates["plan_identical"]["passed"])
        self.assertEqual(analysis["pairing"]["both_ok"], 3)
        self.assertEqual(analysis["pairing"]["new_failures"][0]["doc"], "doc-b")
        self.assertEqual(analysis["pairing"]["new_failures"][0]["page"], 2)
        self.assertEqual(analysis["pairing"]["new_failures"][0]["candidate_stage"], "render")
        self.assertEqual(analysis["quality"]["paired_pages"], 3)
        self.assertEqual(analysis["latency"]["render"]["candidate"]["n"], 3)
        self.assertEqual(analysis["result"], "FAIL")
        self.assertEqual([name for name, gate in gates.items() if not gate["passed"]], ["no_new_failures"])

    def test_same_pages_failing_on_both_sides_do_not_fail_no_new_failures(self):
        base_docs = default_docs(False)
        cand_docs = default_docs(True)
        replace_page(base_docs, 1, 1, make_page("error"))
        replace_page(cand_docs, 1, 1, make_page("error"))
        analysis = pair_default(make_report(base_docs, lib_sha="a" * 64), make_report(cand_docs, lib_sha="b" * 64))
        gates = gate_map(analysis)
        self.assertTrue(gates["no_new_failures"]["passed"], msg=gates["no_new_failures"])
        self.assertEqual(analysis["pairing"]["both_not_ok"], 1)
        self.assertEqual(analysis["pairing"]["both_ok"], 3)
        self.assertEqual(analysis["result"], "PASS", msg=[c for c in gates.values() if not c["passed"]])

    def test_fixed_page_is_reported_and_passes(self):
        base_docs = default_docs(False)
        replace_page(base_docs, 0, 1, make_page("error"))
        analysis = pair_default(make_report(base_docs, lib_sha="a" * 64))
        gates = gate_map(analysis)
        self.assertEqual(analysis["pairing"]["candidate_only_ok"], 1)
        self.assertEqual(analysis["pairing"]["fixed_pages"][0]["doc"], "doc-a")
        self.assertEqual(analysis["pairing"]["fixed_pages"][0]["page"], 2)
        self.assertTrue(gates["no_new_failures"]["passed"])
        self.assertEqual(analysis["result"], "PASS")

    def test_unpaired_planned_page_fails_plan_and_failure_gate(self):
        docs = default_docs(True)
        docs[1]["pages"] = docs[1]["pages"][:1]
        docs[1]["pages_planned"] = 2
        analysis = pair_default(cand=make_report(docs, lib_sha="b" * 64))
        gates = gate_map(analysis)
        self.assertFalse(gates["plan_identical"]["passed"])
        self.assertIn("planned page sets differ", gates["plan_identical"]["detail"])
        self.assertFalse(gates["no_new_failures"]["passed"])
        self.assertIn("cannot verify", gates["no_new_failures"]["detail"])
        self.assertEqual(analysis["pairing"]["unpaired_baseline_only"], 1)
        self.assertEqual(analysis["result"], "FAIL")

    def test_selection_mismatch_fails_only_plan_gate(self):
        cand = make_report(default_docs(True), lib_sha="b" * 64, selection="other-selection")
        analysis = pair_default(cand=cand)
        gates = gate_map(analysis)
        self.assertFalse(gates["plan_identical"]["passed"])
        self.assertIn("selection_sha256 differs", gates["plan_identical"]["detail"])
        self.assertEqual([name for name, gate in gates.items() if not gate["passed"]], ["plan_identical"])

    def test_incomplete_plan_fails_plan_gate(self):
        cand = make_report(default_docs(True), lib_sha="b" * 64, plan_complete=False)
        analysis = pair_default(cand=cand)
        gates = gate_map(analysis)
        self.assertFalse(gates["plan_identical"]["passed"])
        self.assertIn("selection plan is incomplete", gates["plan_identical"]["detail"])

    def test_content_hash_mismatch_fails_plan_gate(self):
        cand = make_report(default_docs(True), lib_sha="b" * 64, content="other-content")
        analysis = pair_default(cand=cand)
        gate = gate_map(analysis)["plan_identical"]
        self.assertFalse(gate["passed"])
        self.assertIn("corpus content_sha256 differs", gate["detail"])

    def test_shared_config_mismatch_fails_plan_gate(self):
        cand = make_report(
            default_docs(True), lib_sha="b" * 64, mutate_config=lambda cfg: cfg.update(seed=7),
        )
        analysis = pair_default(cand=cand)
        gate = gate_map(analysis)["plan_identical"]
        self.assertFalse(gate["passed"])
        self.assertIn("shared config differs: seed", gate["detail"])

    def test_harness_mismatch_and_expected_harness_check(self):
        other_hashes = dict(RUNNER_HASHES, coordinator="x" * 64)
        cand = make_report(default_docs(True), lib_sha="b" * 64, runner_hashes=other_hashes)
        analysis = pair_default(cand=cand)
        gate = gate_map(analysis)["plan_identical"]
        self.assertFalse(gate["passed"])
        self.assertIn("harness hashes differ between reports", gate["detail"])

        # Both reports carry the same non-snapshot hashes, which the snapshot check must catch.
        base = make_report(default_docs(False), lib_sha="a" * 64, runner_hashes=other_hashes)
        cand = make_report(default_docs(True), lib_sha="b" * 64, runner_hashes=other_hashes)
        expected = {
            "coordinator_sha256": RUNNER_HASHES["coordinator"],
            "worker_sha256": RUNNER_HASHES["worker"],
            "metrics_sha256": RUNNER_HASHES["metrics"],
        }
        analysis = mac_pair.pair_reports(base, cand, mac_pair.default_limits(), expected_harness=expected)
        gate = gate_map(analysis)["plan_identical"]
        self.assertFalse(gate["passed"])
        self.assertIn("do not match the snapshot harness", gate["detail"])
        self.assertFalse(analysis["gates"]["passed"])

    def test_only_output_lib_and_argv_may_differ(self):
        base = make_report(default_docs(False), lib_sha="a" * 64)
        cand = make_report(default_docs(True), lib_sha="b" * 64)
        analysis = mac_pair.pair_reports(base, cand, mac_pair.default_limits())
        self.assertTrue(analysis["plan"]["identical"], msg=analysis["plan"]["problems"])
        # Doing the same structural check on reports whose worker path differs in a plan field must fail.
        other = make_report(default_docs(True), lib_sha="b" * 64)
        other["config"]["corpus"] = {"roots": ["/elsewhere"]}
        analysis = mac_pair.pair_reports(base, other, mac_pair.default_limits())
        self.assertFalse(analysis["plan"]["identical"])
        self.assertIn("corpus", " ".join(analysis["plan"]["problems"]))

    def test_missing_latency_or_memory_measurements_fail_gates(self):
        docs = default_docs(True)
        for doc in docs:
            for page in doc["pages"]:
                page["render_ms"] = None
            doc["peak_mib"] = None
        analysis = pair_default(cand=make_report(docs, lib_sha="b" * 64))
        gates = gate_map(analysis)
        self.assertFalse(gates["render_p50_non_regression"]["passed"])
        self.assertFalse(gates["render_p95_non_regression"]["passed"])
        self.assertFalse(gates["peak_rss_p95_non_regression"]["passed"])
        self.assertEqual(analysis["result"], "FAIL")

    def test_summary_rendering_contains_all_sections(self):
        base = make_report(default_docs(False), lib_sha="a" * 64)
        cand = make_report(default_docs(True), lib_sha="b" * 64)
        analysis = pair_default(base, cand)
        text = mac_pair.format_comparison(comparison_stub(analysis, base, cand))
        for needle in (
            "BestPDF manuals paired benchmark [smoke]", "host:", "baseline: main", "candidate: feat/manuals",
            "latency (ms", "render", "extract", "search", "repeat", "memory (MiB",
            "quality (4 paired both-ok page(s))", "MAE:", "CER:", "missing glyphs:",
            "search recall:", "gates:", "[PASS] plan_identical:", "[PASS] render_p50_non_regression:",
            "result: PASS (9/9 gates passed)", "comparison: /tmp/mac-pair-test/comparison.json",
        ):
            self.assertIn(needle, text, msg=needle)
        self.assertNotIn("[FAIL]", text)

    def test_failed_summary_marks_failed_gate(self):
        cand_docs = default_docs(True)
        cand_docs[0]["peak_mib"] = 30.0
        cand = make_report(cand_docs, lib_sha="b" * 64)
        base = make_report(default_docs(False), lib_sha="a" * 64)
        analysis = pair_default(base, cand)
        text = mac_pair.format_comparison(comparison_stub(analysis, base, cand))
        self.assertIn("[FAIL] peak_rss_p95_non_regression:", text)
        self.assertIn("result: FAIL (8/9 gates passed)", text)


# ---------------------------------------------------------------------------
# Parser and CLI error handling
# ---------------------------------------------------------------------------

class CliTests(unittest.TestCase):
    def test_parser_defaults(self):
        args = mac_pair.build_parser().parse_args([])
        self.assertEqual(args.base_ref, "main")
        self.assertEqual(args.cand_ref, "feat/manuals")
        self.assertFalse(args.smoke)
        self.assertFalse(args.force)
        self.assertIsNone(args.out)
        self.assertIsNone(args.target_docs)
        self.assertIsNone(args.target_pages)
        self.assertEqual(args.seed, 2026)
        self.assertEqual(args.page_allocation, "even")
        self.assertEqual(args.jobs, 1)
        self.assertEqual(args.timeout, 300.0)
        self.assertEqual(mac_pair.limits_from_args(args), mac_pair.default_limits())

    def test_repository_default_is_project_root(self):
        args = mac_pair.build_parser().parse_args([])
        self.assertEqual(Path(args.repo).resolve(), mac_pair.HERE.parents[1].resolve())

    def test_limit_validation_rejects_negative_and_non_finite(self):
        for key, bad in (
            ("mae_tolerance", -0.01), ("cer_tolerance", float("nan")), ("missing_glyphs_tolerance", -1),
            ("recall_tolerance", float("inf")), ("max_render_p50_regression", -0.1),
            ("max_render_p95_regression", float("nan")), ("max_rss_p95_regression", -0.2),
        ):
            with self.subTest(key=key):
                limits = mac_pair.default_limits()
                limits[key] = bad
                with self.assertRaises(mac_pair.ConfigError):
                    mac_pair._validate_limits(limits)

    def test_runtime_errors_return_two(self):
        with tempfile.TemporaryDirectory() as tmp:
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                code = mac_pair.main(["--repo", str(Path(tmp) / "missing")])
            self.assertEqual(code, 2)
            self.assertIn("mac_pair.py: error:", stderr.getvalue())

    def test_negative_timeout_is_rejected_before_any_work(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "out"
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                code = mac_pair.main(["--repo", str(project_root()), "--out", str(out), "--timeout", "-1"])
            self.assertEqual(code, 2)
            self.assertIn("--timeout must be a positive finite number", stderr.getvalue())
            self.assertFalse(out.exists())


# ---------------------------------------------------------------------------
# End-to-end Linux / native Apple Silicon smoke
# ---------------------------------------------------------------------------

def project_root() -> Path:
    return mac_pair.HERE.parents[1]


def build_temp_git_repo(dest: Path) -> tuple[str, str]:
    """Create a scratch repo with clean main and feat/manuals commits from this project's HEAD tree."""
    root = project_root()
    archive_ref = None
    for ref in ("feat/manuals", "HEAD"):
        probe = run_cmd(
            ["git", "-C", str(root), "rev-parse", "--verify", "--quiet", f"{ref}^{{commit}}"], check=False,
        )
        if probe.returncode == 0:
            archive_ref = probe.stdout.strip()
            break
    if archive_ref is None:
        raise unittest.SkipTest("project git commit not available for the smoke fixture")
    archive = subprocess.run(
        ["git", "-C", str(root), "archive", "--format=tar", archive_ref],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    if archive.returncode != 0:
        raise unittest.SkipTest("git archive of the project failed: " + archive.stderr.decode(errors="replace")[:200])
    init_git_repo(dest)
    with tarfile.open(fileobj=io.BytesIO(archive.stdout)) as bundle:
        bundle.extractall(dest)
    for required in ("Makefile", "bench/manuals/run.py", "bench/manuals/worker.py", "bench/manuals/metrics.py", "src/bp_cff.c"):
        if not (dest / required).is_file():
            raise unittest.SkipTest(f"project HEAD tree lacks {required}")
    main_commit = commit_all(dest, "mac_pair test baseline")
    run_cmd(["git", "branch", "-M", "main"], cwd=dest)
    run_cmd(["git", "checkout", "-qb", "feat/manuals"], cwd=dest)
    source = dest / "src" / "bp_cff.c"
    source.write_bytes(
        source.read_bytes().rstrip() + b'\n\nconst char *bp_mac_pair_e2e_marker(void) { return "mac-pair-e2e"; }\n'
    )
    cand_commit = commit_all(dest, "mac_pair test candidate")
    # Dirty the working tree after committing: the tool must benchmark commits, not this.
    readme = dest / "README.md"
    readme.write_text(readme.read_text(encoding="utf-8") + "\nUNCOMMITTED_LEAK_SENTINEL\n", encoding="utf-8")
    (dest / "bench" / "manuals" / "leak_marker.txt").write_text("UNCOMMITTED_LEAK_SENTINEL\n", encoding="utf-8")
    return main_commit, cand_commit


@unittest.skipUnless(shutil.which("git") and shutil.which("make") and shutil.which("ar")
                     and (shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")),
                     "git, make, ar and a C compiler are required for the end-to-end smoke")
class SmokeEndToEndTests(unittest.TestCase):
    def test_smoke_pipeline_on_clean_snapshots(self):
        host = mac_pair.detect_host()
        try:
            mac_pair.check_architecture(host, True)
        except mac_pair.ConfigError as exc:
            raise unittest.SkipTest(f"smoke not allowed on this host/interpreter: {exc}")
        with tempfile.TemporaryDirectory(prefix="mac-pair-e2e-") as tmp:
            root = Path(tmp)
            repo = root / "repo"
            main_commit, cand_commit = build_temp_git_repo(repo)
            out = root / "out"
            proc = subprocess.run(
                [
                    sys.executable, str(Path(mac_pair.__file__).resolve()), "--repo", str(repo),
                    "--smoke", "--out", str(out), "--build-jobs", "4",
                ],
                cwd=str(repo), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=600,
            )
            self.assertEqual(proc.returncode, 0, msg=f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")
            self.assertIn("result: PASS (9/9 gates passed)", proc.stdout)
            comparison = json.loads((out / "comparison.json").read_text(encoding="utf-8"))
            summary = (out / "summary.txt").read_text(encoding="utf-8")
            self.assertEqual(proc.stdout, summary)
            self.assertEqual(comparison["schema"], "bestpdf-manuals-mac-pair/v1")
            self.assertEqual(comparison["mode"], "smoke")
            self.assertFalse(comparison["network_used"])
            self.assertEqual(comparison["result"], "PASS")
            self.assertTrue(comparison["plan"]["identical"])
            self.assertEqual(comparison["plan"]["problems"], [])
            self.assertEqual([c["name"] for c in comparison["gates"]["checks"]], GATE_NAMES)
            self.assertTrue(all(c["passed"] for c in comparison["gates"]["checks"]))
            self.assertEqual(comparison["snapshots"]["baseline"]["commit"], main_commit)
            self.assertEqual(comparison["snapshots"]["candidate"]["commit"], cand_commit)
            self.assertEqual(comparison["snapshots"]["baseline"]["ref"], "main")
            self.assertEqual(comparison["snapshots"]["candidate"]["ref"], "feat/manuals")
            if host["system"] == "Darwin":
                self.assertTrue(comparison["host"]["native_arm64"])
                self.assertFalse(comparison["host"]["rosetta_translated"])
            else:
                self.assertEqual(comparison["host"]["system"], "Linux")
            corpus = out / "corpus"
            self.assertEqual(sorted(p.name for p in corpus.glob("*.pdf")), ["alpha_manual.pdf", "beta_guide.pdf"])
            self.assertEqual(comparison["options"]["corpus_roots"], [str(corpus.resolve())])

            for label in ("baseline", "candidate"):
                snapshot = Path(comparison["snapshots"][label]["snapshot_dir"])
                self.assertTrue(snapshot.is_dir())
                self.assertFalse((snapshot / ".git").exists())
                for leaked in (snapshot / "README.md", snapshot / "bench" / "manuals" / "leak_marker.txt"):
                    if leaked.exists():
                        self.assertNotIn("UNCOMMITTED_LEAK_SENTINEL", leaked.read_text(encoding="utf-8"))
                self.assertFalse((snapshot / "bench" / "manuals" / "leak_marker.txt").exists())
                self.assertEqual(comparison["snapshots"][label]["archive_sha256"], mac_pair.sha256_file(comparison["snapshots"][label]["archive"]))
                build = comparison["builds"][label]
                self.assertEqual(build["lib_sha256"], mac_pair.sha256_file(build["lib_path"]))
                self.assertTrue(Path(build["lib_path"]).resolve().is_relative_to(snapshot.resolve()))
                if host["system"] == "Darwin":
                    self.assertIn("arm64", build["lib_archs"])
                run = comparison["runs"][label]
                self.assertEqual(Path(run["cwd"]).resolve(), snapshot.resolve())
                self.assertIn(str(Path(comparison["harness"]["dir"]).resolve()), " ".join(run["command"]))
                self.assertEqual(run["report_sha256"], mac_pair.sha256_file(run["report"]))
                self.assertTrue((out / "runs" / label / "report.json").is_file())
            self.assertIn("bp_mac_pair_e2e_marker", (Path(comparison["snapshots"]["candidate"]["snapshot_dir"]) / "src" / "bp_cff.c").read_text())
            self.assertNotIn("bp_mac_pair_e2e_marker", (Path(comparison["snapshots"]["baseline"]["snapshot_dir"]) / "src" / "bp_cff.c").read_text())
            self.assertNotEqual(comparison["builds"]["baseline"]["lib_sha256"], comparison["builds"]["candidate"]["lib_sha256"])
            self.assertTrue((out / mac_pair.MARKER_NAME).is_file())
            # A second run without --force must refuse to overwrite the tool-owned output.
            again = subprocess.run(
                [sys.executable, str(Path(mac_pair.__file__).resolve()), "--repo", str(repo), "--smoke", "--out", str(out)],
                cwd=str(repo), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60,
            )
            self.assertEqual(again.returncode, 2)
            self.assertIn("--force", again.stderr)
            self.assertEqual((out / "summary.txt").read_text(encoding="utf-8"), summary)


if __name__ == "__main__":
    unittest.main()
