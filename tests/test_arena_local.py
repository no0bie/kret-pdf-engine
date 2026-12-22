#!/usr/bin/env python3
"""Tests for tools/arena_local.py (the local five-axis pdf-arena evaluation CLI).

Run everything (unit tests + one slow end-to-end partial run, about 30 s and a CMake build):
    python3 tests/test_arena_local.py -v

Skip the slow end-to-end run:
    ARENA_LOCAL_SLOW=0 python3 tests/test_arena_local.py -v

Tests that need the read-only pinned inputs (.tmp/latest-arena) skip themselves when those are absent.
The end-to-end test needs cmake, a C compiler, git and numpy, like the CLI itself.
"""
from __future__ import annotations

import contextlib
import getpass
import importlib.util
import io
import json
import math
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import types
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL = os.path.join(ROOT, "tools", "arena_local.py")
INPUTS = os.path.join(ROOT, ".tmp", "latest-arena")
HARNESS = os.path.join(INPUTS, "pdf-arena")
HAVE_INPUTS = os.path.isdir(HARNESS) and os.path.isfile(os.path.join(INPUTS, "MANIFEST.sha256"))
SLOW = os.environ.get("ARENA_LOCAL_SLOW", "1") != "0"
needs_inputs = unittest.skipUnless(HAVE_INPUTS, "pinned .tmp/latest-arena inputs not present")


def load_tool():
    spec = importlib.util.spec_from_file_location("arena_local_tool", TOOL)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


al = load_tool()


def read_text(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def git(cwd, *args):
    subprocess.run(["git", "-C", cwd, *args], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def make_repo(path):
    os.makedirs(path)
    git(path, "init", "-q")
    git(path, "config", "user.email", "test@example.invalid")
    git(path, "config", "user.name", "Test")
    for name, text in (("a.txt", "one\n"), ("dir/b.txt", "two\n")):
        os.makedirs(os.path.dirname(os.path.join(path, name)), exist_ok=True)
        with open(os.path.join(path, name), "w") as f:
            f.write(text)
    git(path, "add", "a.txt", "dir/b.txt")
    git(path, "commit", "-q", "-m", "initial")
    return path


# --------------------------------------------------------------------------------------------- redaction

class TestRedaction(unittest.TestCase):
    def test_paths_longest_first_and_boundary(self):
        redact = al.build_redactor([("/home/alice/proj/out", "<out>")])
        self.assertEqual(redact("see /home/alice/proj/out/work/x.py here"), "see <out>/work/x.py here")
        # "/out2" is a different directory: the /out mapping must not eat its prefix.
        self.assertEqual(redact("/home/alice/proj/out2/y"), "~/proj/out2/y")
        # trailing punctuation is not part of the path
        self.assertEqual(redact("(in /home/alice/proj/out)"), "(in <out>)")
        # longest mapping wins when one root contains another
        both = al.build_redactor([("/home/alice/proj", "."), ("/home/alice/proj/out", "<out>")])
        self.assertEqual(both("file /home/alice/proj/src/a.c:12"), "file ./src/a.c:12")
        self.assertEqual(both("dir /home/alice/proj/out/x"), "dir <out>/x")

    def test_other_home_paths_become_tilde(self):
        redact = al.build_redactor([])
        self.assertEqual(redact("/home/bob/secret/report.txt and /Users/carol/Library/x"),
                         "~/secret/report.txt and ~/Library/x")

    def test_user_and_host_only_as_tokens(self):
        redact = al.build_redactor([], user="alice", hosts=["buildbox.lab", "buildbox"])
        out = redact("alice@buildbox.lab wrote alicex and malicious and login:alice / /home/alice/x")
        self.assertEqual(out, "<user>@<host> wrote alicex and malicious and login:<user> / ~/x")
        self.assertIn("alicex", out)            # ordinary words containing the name stay intact
        self.assertIn("malicious", out)
        self.assertNotIn("buildbox", out)       # the host name itself is gone

    def test_short_user_and_localhost_untouched(self):
        redact = al.build_redactor([], user="ab", hosts=["localhost"])
        self.assertEqual(redact("ab localhost abc"), "ab localhost abc")

    def test_real_identity_never_leaks(self):
        tmp = tempfile.mkdtemp(prefix="arena-local-redact-")
        self.addCleanup(shutil.rmtree, tmp, True)
        out = os.path.join(tmp, "out")
        os.makedirs(out)
        user = getpass.getuser()
        host = socket.gethostname()
        redact = al.build_redactor([(out, "<out>"), (os.path.expanduser("~"), "~")], user=user,
                                   hosts=[host, socket.getfqdn()])
        text = f"{out}/work/eval/x.py {os.path.expanduser('~')}/notes.txt by {user} on {host} ({socket.getfqdn()})"
        redacted = redact(text)
        self.assertIn("<out>/work/eval/x.py", redacted)
        self.assertIn("~/notes.txt", redacted)
        self.assertNotIn(out, redacted)
        if len(user) >= 3:
            self.assertNotIn(user, redacted)
        self.assertNotIn(host, redacted)

    def test_redact_obj_nested(self):
        redact = al.build_redactor([("/x/out", "<out>")])
        data = {"a": ["/x/out/f", 1, None], "b": {"c": "/x/out/g"}, "n": 2.5}
        self.assertEqual(al.redact_obj(data, redact), {"a": ["<out>/f", 1, None], "b": {"c": "<out>/g"}, "n": 2.5})


# --------------------------------------------------------------------------------------------- linux metrics

def spawn_child(code):
    """Start a child in its own process group, wait for its 'ready' line, return (proc, proc)."""
    proc = subprocess.Popen([sys.executable, "-c", code], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                            text=True, start_new_session=True)
    line = proc.stdout.readline().strip()
    if line != "ready":
        proc.kill()
        raise AssertionError(f"child did not become ready: {line!r}")
    return proc


TOUCH_ALLOC = ("b = bytearray({mb} * 1024 * 1024)\n"
               "for i in range(0, len(b), 4096): b[i] = 1\n"
               "print('ready', flush=True)\n"
               "import time; time.sleep({sleep})\n")


@unittest.skipUnless(sys.platform.startswith("linux"), "Linux metrics tests")
class TestLinuxMetrics(unittest.TestCase):
    def test_rusage_factor_by_platform(self):
        self.assertEqual(al.wait4_factor("linux"), 1024)
        self.assertEqual(al.wait4_factor("linux2"), 1024)
        self.assertEqual(al.wait4_factor("darwin"), 1)

    def test_rusage_bytes_proxy(self):
        usage = types.SimpleNamespace(ru_maxrss=2048, ru_utime=0.5, ru_stime=0.25)
        wrapped = al.RusageBytes(usage, 1024)
        self.assertEqual(wrapped.ru_maxrss, 2048 * 1024)       # 2 MiB in bytes, official / 2**20 -> 2.0 MB
        self.assertEqual(round(wrapped.ru_maxrss / 2 ** 20, 1), 2.0)
        self.assertEqual(wrapped.ru_utime, 0.5)                # every other field passes through
        self.assertEqual(wrapped.ru_stime, 0.25)

    def test_install_wait4_bytes_idempotent_and_restores(self):
        original = os.wait4
        self.addCleanup(setattr, os, "wait4", original)
        first = al.install_wait4_bytes(os, "linux")
        second = al.install_wait4_bytes(os, "linux")
        self.assertIs(first, second)
        self.assertTrue(os.wait4._arena_local_bytes)

    def test_wait4_reports_bytes_not_kib(self):
        original = os.wait4
        self.addCleanup(setattr, os, "wait4", original)
        al.install_wait4_bytes(os, "linux")
        proc = spawn_child(TOUCH_ALLOC.format(mb=48, sleep=3.0))
        try:
            hwm_kb = None
            with open(f"/proc/{proc.pid}/status") as f:
                for line in f:
                    if line.startswith("VmHWM:"):
                        hwm_kb = int(line.split()[1])
            self.assertIsNotNone(hwm_kb)
            self.assertGreater(hwm_kb, 40 * 1024)
            _, status, usage = os.wait4(proc.pid, 0)
            self.assertGreater(usage.ru_maxrss, hwm_kb * 1024 * 0.5)   # bytes: same order as VmHWM * 1024
            self.assertLess(usage.ru_maxrss, hwm_kb * 1024 * 2.0)
            # The unfixed Linux value would be 1024x smaller than bytes; make sure we are not reporting that.
            self.assertGreater(usage.ru_maxrss, hwm_kb * 8)
        finally:
            proc.kill()
            proc.wait()

    def test_huella_grupo_counts_only_its_group(self):
        small = spawn_child(TOUCH_ALLOC.format(mb=24, sleep=5.0))
        big = spawn_child(TOUCH_ALLOC.format(mb=72, sleep=5.0))
        self.addCleanup(lambda: [p.kill() or p.wait() for p in (small, big)])
        home_small = al.huella_grupo_linux(small.pid)
        home_big = al.huella_grupo_linux(big.pid)
        self.assertGreater(home_small, 20 * 2 ** 20)
        self.assertLess(home_small, 60 * 2 ** 20)      # big's 72 MiB is not in small's group total
        self.assertGreater(home_big, 60 * 2 ** 20)
        self.assertGreater(home_big, home_small + 30 * 2 ** 20)
        self.assertEqual(al.huella_grupo_linux(2 ** 22 + 12345), 0)

    def test_machine_string_real_proc(self):
        text = al.machine_string()
        self.assertNotEqual(text.split(",")[0], "?")
        self.assertRegex(text, r", \d+ GB \(Linux .+\)$")

    def test_machine_string_fake_proc(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "cpuinfo"), "w") as f:
                f.write("processor\t: 0\nmodel name\t: Fake CPU 9000\n")
            with open(os.path.join(d, "meminfo"), "w") as f:
                f.write("MemTotal:        8388608 kB\n")
            self.assertEqual(al.machine_string(d, release="6.1"), "Fake CPU 9000, 8 GB (Linux 6.1)")

    def test_report_names_the_three_fixes(self):
        rep = al.linux_metrics_report()
        self.assertIn("wait4", rep["rusage"])
        self.assertIn("/proc", rep["footprint"])
        self.assertIn("/proc", rep["machine"])


# --------------------------------------------------------------------------------------------- manifest / integrity

class TestManifest(unittest.TestCase):
    def test_parse_manifest(self):
        h = "ab" * 32
        entries = al.parse_manifest(f"# comment\n\n{h}  pdf-arena/out/a.pdf\n{h} b.ppm\n")
        self.assertEqual(entries, [("pdf-arena/out/a.pdf", h), ("b.ppm", h)])
        with self.assertRaises(al.IntegrityError):
            al.parse_manifest("nothex a.pdf\n")
        with self.assertRaises(al.IntegrityError):
            al.parse_manifest(f"{h}  ../escape\n")
        with self.assertRaises(al.IntegrityError):
            al.parse_manifest(f"{h}  /abs/path\n")

    def test_verify_manifest_detects_tamper_and_missing(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, "sub"))
            with open(os.path.join(d, "sub", "a.bin"), "wb") as f:
                f.write(b"hello")
            with open(os.path.join(d, "b.bin"), "wb") as f:
                f.write(b"world")
            good = [("sub/a.bin", al.sha256_bytes(b"hello")), ("b.bin", al.sha256_bytes(b"world"))]
            checked, errors = al.verify_manifest(d, good)
            self.assertEqual((checked, errors), (2, []))
            with open(os.path.join(d, "b.bin"), "wb") as f:
                f.write(b"tampered")
            checked, errors = al.verify_manifest(d, good)
            self.assertEqual(len(errors), 1)
            self.assertEqual(errors[0]["path"], "b.bin")
            _, errors = al.verify_manifest(d, good + [("missing.bin", "0" * 64)])
            self.assertEqual(errors[-1]["problem"], "missing")

    def test_verify_inputs_meta(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "x.bin"), "wb") as f:
                f.write(b"data")
            manifest = f"{al.sha256_bytes(b'data')}  x.bin\n"
            with open(os.path.join(d, "MANIFEST.sha256"), "w") as f:
                f.write(manifest)
            info = al.verify_inputs(d, expected_manifest_sha=None)
            self.assertEqual(info["files"], 1)
            info = al.verify_inputs(d, expected_manifest_sha=al.sha256_bytes(manifest.encode()))
            self.assertEqual(info["files"], 1)
            with self.assertRaises(al.IntegrityError):
                al.verify_inputs(d, expected_manifest_sha="0" * 64)
            with open(os.path.join(d, "x.bin"), "wb") as f:
                f.write(b"changed")
            with self.assertRaises(al.IntegrityError):
                al.verify_inputs(d, expected_manifest_sha=None)

    def test_snapshot_digest_matches_documented_shell_recipe(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, "src"))
            with open(os.path.join(d, "a.txt"), "w") as f:
                f.write("alpha\n")
            with open(os.path.join(d, "src", "b.c"), "w") as f:
                f.write("int b;\n")
            shell = ("find . -type f | sort | xargs sha256sum | sha256sum | cut -d' ' -f1")
            expected = subprocess.run(["sh", "-c", shell], cwd=d, stdout=subprocess.PIPE, text=True,
                                      check=True).stdout.strip()
            self.assertEqual(al.snapshot_digest(d), expected)

    def test_ronda_headers_and_seed_resolution(self):
        with tempfile.TemporaryDirectory() as d:
            rid = "a" * 20
            pdf = os.path.join(d, "singularidad_x.pdf")
            with open(pdf, "wb") as f:
                f.write(b"%PDF-1.5\n%ronda " + rid.encode() + b"\n")
            with self.assertRaises(al.IntegrityError):
                al.pdf_seed_from_header(pdf, {})
            self.assertEqual(al.pdf_seed_from_header(pdf, {rid: 186718383}), 186718383)
            with open(pdf, "wb") as f:
                f.write(b"%PDF-1.5\n%semilla 42\n")
            self.assertEqual(al.pdf_seed_from_header(pdf, {}), 42)
            with open(os.path.join(d, "rondas.json"), "w") as f:
                json.dump({rid: 123}, f)
            self.assertEqual(al.load_rondas(d), {rid: 123})
            with open(os.path.join(d, "rondas.json"), "w") as f:
                f.write("[]")
            with self.assertRaises(al.IntegrityError):
                al.load_rondas(d)

    def test_prepare_eval_links_ronda_map_and_seed_reference_dir(self):
        with tempfile.TemporaryDirectory() as d:
            harness = make_repo(os.path.join(d, "harness"))
            os.makedirs(os.path.join(harness, "medir"))
            with open(os.path.join(harness, "medir", "resultados.jsonl"), "w") as f:
                f.write("[]\n")
            git(harness, "add", "medir/resultados.jsonl")
            git(harness, "commit", "-q", "-m", "harness")
            commit = subprocess.run(["git", "-C", harness, "rev-parse", "HEAD"], check=True,
                                    stdout=subprocess.PIPE, text=True).stdout.strip()
            inputs = os.path.join(d, "inputs")
            out = os.path.join(inputs, "out")
            refs = os.path.join(out, "medidas", "referencias", str(al.SEED))
            os.makedirs(refs)
            rid = "b" * 20
            with open(os.path.join(out, "singularidad_x.pdf"), "wb") as f:
                f.write(b"%PDF-1.5\n%ronda " + rid.encode() + b"\n")
            with open(os.path.join(out, "rondas.json"), "w") as f:
                json.dump({rid: al.SEED}, f)
            with open(os.path.join(refs, "referencia_x_p1.ppm"), "wb") as f:
                f.write(b"P6\n1 1\n255\n\x00\x00\x00")
            eval_dir = os.path.join(d, "eval")
            with mock.patch.object(al, "PIN_COMMIT", commit):
                info = al.prepare_eval(harness, eval_dir, {}, inputs_out=out)
            self.assertEqual(info["linked"], {"pdfs": 1, "references": 1, "rondas": 1})
            self.assertTrue(os.path.islink(os.path.join(eval_dir, "out", "singularidad_x.pdf")))
            self.assertTrue(os.path.islink(os.path.join(eval_dir, "out", "rondas.json")))
            self.assertTrue(os.path.islink(os.path.join(eval_dir, "out", "medidas", "referencias",
                                                         str(al.SEED), "referencia_x_p1.ppm")))
            self.assertEqual(al.read_rows(os.path.join(eval_dir, "medir", "resultados.jsonl")), [])

    @needs_inputs
    def test_pinned_inputs_verify(self):
        info = al.verify_inputs(INPUTS)
        self.assertEqual(info["manifest_sha256"], al.MANIFEST_SHA256)
        self.assertEqual(info["files"], 29)

    @needs_inputs
    def test_harness_pin_and_cleanliness(self):
        info = al.verify_harness(HARNESS)
        self.assertEqual(info["commit"], al.PIN_COMMIT)
        self.assertEqual(info["tree"], al.PIN_TREE)
        self.assertTrue(info["tracked_clean"])
        with self.assertRaises(al.IntegrityError):
            al.verify_harness(HARNESS, expected_commit="0" * 40)
        with self.assertRaises(al.IntegrityError):
            al.verify_harness(HARNESS, expected_tree="0" * 40)
        with self.assertRaises(al.IntegrityError):
            al.verify_harness(HARNESS, upstream="https://example.invalid/other")
        with self.assertRaises(al.IntegrityError):
            al.verify_harness(os.path.join(ROOT, "docs"))

    def test_fingerprint_detects_change(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, ".git"))
            with open(os.path.join(d, ".git", "HEAD"), "w") as f:
                f.write("ref: refs/heads/main\n")
            with open(os.path.join(d, "f.txt"), "w") as f:
                f.write("one")
            before = al.fingerprint_tree(d)
            self.assertNotIn(".git/HEAD", before)
            self.assertEqual(al.fingerprint_diff(before, al.fingerprint_tree(d)), [])
            time.sleep(0.01)
            with open(os.path.join(d, "f.txt"), "w") as f:
                f.write("two")
            self.assertEqual(al.fingerprint_diff(before, al.fingerprint_tree(d)), ["changed: f.txt"])
            with open(os.path.join(d, "new.txt"), "w") as f:
                f.write("x")
            self.assertIn("new: new.txt", al.fingerprint_diff(before, al.fingerprint_tree(d)))
            os.remove(os.path.join(d, "f.txt"))
            self.assertIn("removed: f.txt", al.fingerprint_diff(before, al.fingerprint_tree(d)))

    def test_parse_cmake_cache(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "CMakeCache.txt")
            with open(p, "w") as f:
                f.write("# comment\n//doc\nKRET_PDF_FREETYPE:BOOL=OFF\nFOO:STRING=a=b\n")
            cache = al.parse_cmake_cache(p)
            self.assertEqual(cache["KRET_PDF_FREETYPE"], "OFF")
            self.assertEqual(cache["FOO"], "a=b")


# --------------------------------------------------------------------------------------------- source snapshot

class TestSnapshot(unittest.TestCase):
    def test_snapshot_uses_committed_tree_not_worktree(self):
        with tempfile.TemporaryDirectory() as d:
            repo = make_repo(os.path.join(d, "repo"))
            # Dirty the worktree in every way: edit, delete, untracked, staged change.
            with open(os.path.join(repo, "a.txt"), "w") as f:
                f.write("dirty edit\n")
            os.remove(os.path.join(repo, "dir", "b.txt"))
            with open(os.path.join(repo, "untracked.txt"), "w") as f:
                f.write("not committed\n")
            with open(os.path.join(repo, "staged.txt"), "w") as f:
                f.write("staged only\n")
            git(repo, "add", "staged.txt")
            head = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"], stdout=subprocess.PIPE, text=True,
                                  check=True).stdout.strip()
            info = al.prepare_snapshot(repo, "HEAD", os.path.join(d, "snap1"))
            self.assertEqual(info["commit"], head)
            self.assertEqual(info["short"], head[:7])
            self.assertEqual(info["files"], 2)
            self.assertEqual(read_text(os.path.join(d, "snap1", "a.txt")), "one\n")
            self.assertEqual(read_text(os.path.join(d, "snap1", "dir", "b.txt")), "two\n")
            self.assertFalse(os.path.exists(os.path.join(d, "snap1", "untracked.txt")))
            self.assertFalse(os.path.exists(os.path.join(d, "snap1", "staged.txt")))
            self.assertEqual(info["digest"], al.snapshot_digest(os.path.join(d, "snap1")))
            # Same commit -> same snapshot digest, regardless of the dirty worktree.
            info2 = al.prepare_snapshot(repo, "HEAD", os.path.join(d, "snap2"))
            self.assertEqual(info["digest"], info2["digest"])
            # A new commit changes the digest.
            git(repo, "add", "-A")
            git(repo, "commit", "-q", "-m", "second")
            info3 = al.prepare_snapshot(repo, "HEAD", os.path.join(d, "snap3"))
            self.assertNotEqual(info["digest"], info3["digest"])
            self.assertEqual(read_text(os.path.join(d, "snap3", "untracked.txt")), "not committed\n")

    def test_snapshot_refuses_non_empty_destination(self):
        with tempfile.TemporaryDirectory() as d:
            repo = make_repo(os.path.join(d, "repo"))
            dest = os.path.join(d, "snap")
            os.makedirs(dest)
            with open(os.path.join(dest, "junk"), "w") as f:
                f.write("x")
            with self.assertRaises(RuntimeError):
                al.prepare_snapshot(repo, "HEAD", dest)

    def test_snapshot_of_this_repo_is_clean_committed_source(self):
        if subprocess.run(["git", "-C", ROOT, "rev-parse", "HEAD"], stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode != 0:
            self.skipTest("not a git checkout")
        with tempfile.TemporaryDirectory() as d:
            info = al.prepare_snapshot(ROOT, "HEAD", os.path.join(d, "snap"))
            head = subprocess.run(["git", "-C", ROOT, "rev-parse", "HEAD"], stdout=subprocess.PIPE, text=True,
                                  check=True).stdout.strip()
            self.assertEqual(info["commit"], head)
            for name in ("README.md", "CMakeLists.txt", "src/bp_pdf.c"):
                committed = subprocess.run(["git", "-C", ROOT, "show", f"HEAD:{name}"], stdout=subprocess.PIPE,
                                           check=True).stdout
                self.assertEqual(open(os.path.join(d, "snap", name), "rb").read(), committed)


# --------------------------------------------------------------------------------------------- scoring

class TestScoring(unittest.TestCase):
    def test_fidelity_rule(self):
        self.assertAlmostEqual(al.fidelity_score([0, 8, 16, 32]), (1 + 0.5 + 0 + 0) / 4)
        self.assertEqual(al.fidelity_score([]), None)
        self.assertEqual(al.fidelity_score([None, None]), None)
        self.assertAlmostEqual(al.fidelity_score([None, 4, 12]), (0.75 + 0.25) / 2)
        self.assertAlmostEqual(al.fidelity_score([0]), 1.0)

    def test_stability_effective_rule(self):
        ok = {"estado": "aguanta", "sanitizer": False}
        self.assertEqual(al.stability_effective(ok, ok), {"state": "aguanta", "sanitizer_report": False, "stable": True})
        # a sanitizer report on either run fails the case
        eff = al.stability_effective(ok, {"estado": "aguanta", "sanitizer": True})
        self.assertFalse(eff["stable"])
        self.assertTrue(eff["sanitizer_report"])
        self.assertEqual(eff["state"], "cierre")
        eff = al.stability_effective({"estado": "aguanta", "sanitizer": True}, None)
        self.assertFalse(eff["stable"])
        # worst state wins with official weights: cierre > cuelgue > memoria > aguanta
        self.assertEqual(al.stability_effective({"estado": "cuelgue"}, {"estado": "memoria"})["state"], "cuelgue")
        self.assertEqual(al.stability_effective({"estado": "aguanta"}, {"estado": "cierre"})["state"], "cierre")
        # official rule: a sanitizer report only upgrades "aguanta" to "cierre"; another worse state stays
        mem_san = al.stability_effective({"estado": "memoria", "sanitizer": True}, ok)
        self.assertEqual(mem_san["state"], "memoria")
        self.assertFalse(mem_san["stable"])
        self.assertFalse(al.stability_effective({"estado": "cuelgue"}, ok)["stable"])
        self.assertIsNone(al.stability_effective(None, None))

    def test_axis_overall_requires_all_five_complete(self):
        axes = {name: {"ratio": 0.5, "partial": False} for name in al.AXES}
        self.assertAlmostEqual(al.axis_overall(axes, True), 0.5)
        self.assertIsNone(al.axis_overall(axes, False))
        axes["stability"] = {"ratio": 0.5, "partial": True}
        self.assertIsNone(al.axis_overall(axes, True))
        del axes["interactivity"]
        self.assertIsNone(al.axis_overall(axes, True))

    def test_build_axes_full_five_axis_math(self):
        args = types.SimpleNamespace(pruebas=None, casos=None, no_fuzz=False)
        sessions = {}
        for i in range(16):
            sessions[f"s{i}"] = {"class": "ok", "state": "ok", "real_s": 1.0, "page_s": 0.5, "open_s": 0.0,
                                 "cpu_s": 1.0, "rss_mb": 10.0, "dif": 0.0 if i < 14 else None,
                                 "exact_pixel_fraction": 1.0 if i < 14 else None, "has_reference": i < 14,
                                 "ppm_sha256": None, "uniform": False}
        conformance = {f"t{i}": {"class": "bien"} for i in range(56)}
        interactivity = {"score": 0.5, "notes": {}, "ms": {}, "states": {}}
        stability = {f"c{i}": {"effective": {"stable": True}} for i in range(26)}
        axes, overall = al.build_axes(args, sessions, conformance, interactivity, stability, {}, True, True)
        self.assertEqual((axes["performance"]["ok"], axes["performance"]["total"]), (16, 16))
        self.assertEqual(axes["performance"]["ratio"], 1.0)
        self.assertEqual(axes["fidelity"]["ratio"], 1.0)
        self.assertEqual((axes["conformance"]["passed"], axes["conformance"]["total"]), (56, 56))
        self.assertEqual(axes["interactivity"]["ratio"], 0.5)
        self.assertEqual((axes["stability"]["stable"], axes["stability"]["total"]), (26, 26))
        self.assertTrue(overall["official"])
        self.assertAlmostEqual(overall["ratio"], (1 + 1 + 1 + 0.5 + 1) / 5)
        self.assertEqual(overall["pct"], 90.0)
        # Any shortfall in the counts, a subset flag or no sanitizer makes the run partial.
        args2 = types.SimpleNamespace(pruebas=None, casos=None, no_fuzz=False)
        axes2, overall2 = al.build_axes(args2, sessions, conformance, interactivity, stability, {}, True, False)
        self.assertTrue(axes2["stability"]["partial"])
        self.assertFalse(overall2["official"])
        partial_sessions = {k: v for k, v in sessions.items() if k != "s0"}
        axes3, _ = al.build_axes(args2, partial_sessions, conformance, interactivity, stability, {}, True, True)
        self.assertTrue(axes3["performance"]["partial"])
        self.assertEqual(axes3["performance"]["total"], 15)
        axes4, _ = al.build_axes(args2, sessions, conformance, None, stability, {}, True, True)
        self.assertIsNone(axes4["interactivity"])
        axes5, _ = al.build_axes(args2, sessions, conformance, interactivity, stability, {}, False, True)
        self.assertIsNone(axes5["performance"])
        self.assertIsNone(axes5["fidelity"])

    def test_reference_difference_tolerates_one_pixel_rounding(self):
        import numpy as np
        a = np.zeros((4, 5, 3), dtype=np.int16)
        b = np.full((5, 5, 3), 2, dtype=np.int16)
        self.assertEqual(al.reference_difference(a, b), (2.0, 0.0))
        c = np.zeros((4, 4, 3), dtype=np.int16)
        d = np.zeros((4, 5, 3), dtype=np.int16)
        self.assertEqual(al.reference_difference(c, d), (0.0, 1.0))
        e = np.zeros((4, 4, 3), dtype=np.int16)
        f = np.zeros((4, 6, 3), dtype=np.int16)
        self.assertEqual(al.reference_difference(e, f), (None, None))

    @needs_inputs
    def test_official_round_data_reads_all_axes(self):
        off = al.load_official(HARNESS)
        self.assertIsNotNone(off)
        self.assertIn("kret-pdf-engine", off["engine"])
        self.assertEqual(len(off["sessions"]), 16)
        refs = [s for s in off["sessions"].values() if s["dif"] is not None]
        self.assertEqual(len(refs), 9)
        self.assertAlmostEqual(off["axes"]["fidelity"]["ratio"], al.fidelity_score([s["dif"] for s in refs]))
        self.assertEqual(off["seed"], 3943216)
        self.assertEqual(off["axes"]["conformance"]["total"], 56)
        self.assertEqual(off["axes"]["fidelity"]["of"], 9)
        self.assertEqual(off["axes"]["stability"]["total"], 26)
        self.assertGreater(off["axes"]["interactivity"]["score"], 0.0)
        self.assertGreater(off["axes"]["performance"]["ok"], 0)
        perf = off["axes"]["performance"]
        self.assertAlmostEqual(perf["ratio"], perf["ok"] / perf["total"])
        self.assertEqual(perf["total"], 16)


# --------------------------------------------------------------------------------------------- interactivity runs

class FakeInteractivity:
    """Official interactividad.py surface used by arena_local: medir(ns) appends a raw row; puntuar(row)."""
    BUDGETS = {"scroll": (2.0, 50.0), "salto": (10.0, 300.0), "zoom": (15.0, 500.0),
               "gigante": (300.0, 15000.0)}
    # The three runs recorded in the prior aba77a0 report.
    ROWS = (
        {"fecha": "2026-12-21T10:19:56", "scroll_ms": 2.6, "salto_ms": 6.56, "zoom_ms": 14.75,
         "gigante_ms": 362.08, "abrir": 0.18, "zoom1000_ms": 6.73, "scroll_estado": "ok",
         "zoom_estado": "ok", "gigante_estado": "ok"},
        {"fecha": "2026-12-21T10:19:56", "scroll_ms": 2.57, "salto_ms": 7.44, "zoom_ms": 14.33,
         "gigante_ms": 363.35, "abrir": 0.2, "zoom1000_ms": 6.6, "scroll_estado": "ok",
         "zoom_estado": "ok", "gigante_estado": "ok"},
        {"fecha": "2026-12-21T10:19:57", "scroll_ms": 2.4, "salto_ms": 6.64, "zoom_ms": 15.42,
         "gigante_ms": 366.44, "abrir": 0.22, "zoom1000_ms": 6.73, "scroll_estado": "ok",
         "zoom_estado": "ok", "gigante_estado": "ok"},
    )

    def __init__(self, path, rows):
        self.RESULTADOS = path
        self.pending = [dict(r) for r in rows]
        self.calls = []

    def medir(self, ns):
        self.calls.append(ns)
        if not self.pending:
            return
        row = self.pending.pop(0)
        row.setdefault("lector", al.READER)
        row.setdefault("limite", ns.limite)
        with open(self.RESULTADOS, "a", encoding="utf-8") as f:
            f.write(json.dumps(row, ensure_ascii=False) + "\n")

    @classmethod
    def puntuar(cls, row):
        notes = {}
        for k, (good, bad) in cls.BUDGETS.items():
            ms = row.get(f"{k}_ms")
            if ms is None:
                n = 0.0
            elif ms <= good:
                n = 1.0
            elif ms >= bad:
                n = 0.0
            else:
                n = (math.log(bad) - math.log(ms)) / (math.log(bad) - math.log(good))
            notes[k] = n
        return notes, sum(notes.values()) / len(notes)


class TestInteractivityRuns(unittest.TestCase):
    def _harness(self, rows):
        d = tempfile.mkdtemp(prefix="arena-local-inter-")
        self.addCleanup(shutil.rmtree, d, True)
        path = os.path.join(d, "interactividad.jsonl")
        inter = FakeInteractivity(path, rows)
        return {"interactividad": inter}, path, inter

    def test_cli_option_default_and_choices(self):
        parser = al.build_parser()
        self.assertEqual(parser.parse_args([]).interactivity_runs, 1)
        self.assertEqual(parser.parse_args(["--interactivity-runs", "3"]).interactivity_runs, 3)
        for bad in ("0", "2", "4", "x"):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                parser.parse_args(["--interactivity-runs", bad])

    def test_default_single_run_preserves_official_schema(self):
        h, path, inter = self._harness(FakeInteractivity.ROWS[:1])
        # No interactivity_runs attribute (old callers) must behave as the default single run.
        res = al.measure_interactivity(h, types.SimpleNamespace(interactivity_timeout=120))
        self.assertEqual(len(inter.calls), 1)
        self.assertEqual(inter.calls[0].limite, 120)
        self.assertEqual(inter.calls[0].lectores, [al.READER])
        self.assertEqual(len(al.read_rows(path)), 1)
        notes, score = FakeInteractivity.puntuar(FakeInteractivity.ROWS[0])
        self.assertEqual(set(res), {"score", "notes", "ms", "open_ms", "zoom1000_ms", "states", "limit_s"})
        self.assertEqual(res["score"], round(score, 4))
        self.assertEqual(res["notes"], {k: round(v, 4) for k, v in notes.items()})
        self.assertEqual(res["ms"], {"scroll": 2.6, "salto": 6.56, "zoom": 14.75, "gigante": 362.08})
        self.assertEqual(res["open_ms"], 0.18)
        self.assertEqual(res["zoom1000_ms"], 6.73)
        self.assertEqual(res["states"], {"scroll": "ok", "zoom": "ok", "gigante": "ok"})
        self.assertEqual(res["limit_s"], 120)

    def test_median_of_three_mirrors_aba77a0_aggregation(self):
        h, path, inter = self._harness(FakeInteractivity.ROWS)
        args = types.SimpleNamespace(interactivity_timeout=120, interactivity_runs=3)
        res = al.measure_interactivity(h, args)
        self.assertEqual(len(inter.calls), 3)
        raw = al.read_rows(path)
        self.assertEqual(len(raw), 3)                      # all raw official rows kept in the file
        full = [FakeInteractivity.puntuar(r)[1] for r in raw]
        self.assertEqual(res["run_scores"], [round(s, 12) for s in full])
        self.assertEqual(res["run_scores"], [0.967603459886, 0.968281068968, 0.971086378324])
        self.assertEqual(res["median_run_score"], 0.968281068968)
        self.assertEqual(res["median_run_score_percent"], 96.828107)
        self.assertEqual(res["mean_run_score"], round(sum(full) / 3, 15))
        self.assertEqual(res["mean_run_score"], 0.968990302392617)
        self.assertEqual(res["mean_run_score_percent"], 96.89903)
        self.assertEqual(res["median_latencies_ms"],
                         {"scroll": 2.57, "salto": 6.64, "zoom": 14.75, "gigante": 363.35})
        med_notes, med_score = FakeInteractivity.puntuar(
            {f"{k}_ms": v for k, v in res["median_latencies_ms"].items()})
        self.assertEqual(res["median_latency_notas"], {k: round(v, 9) for k, v in med_notes.items()})
        self.assertEqual(res["score_from_median_latencies"], round(med_score, 12))
        self.assertEqual(res["score_from_median_latencies_percent"], 96.828107)
        self.assertEqual(res["aggregation"],
                         "axis value = median of the 3 independent official run scores (sorted "
                         "0.967603459886, 0.968281068968, 0.971086378324 -> 0.968281068968); all 3 runs kept, "
                         "each scored by official interactividad.py puntuar()")
        self.assertEqual(res["axis_fraction"], res["median_run_score"])
        self.assertEqual(res["axis_percent"], res["median_run_score_percent"])
        # The local report's usual fields carry the median run score and the median latencies.
        self.assertEqual(res["score"], res["median_run_score"])
        self.assertEqual(res["ms"], res["median_latencies_ms"])
        self.assertEqual(res["notes"], res["median_latency_notas"])
        # Per-run records have the fields of the prior report's `runs` entries.
        self.assertEqual(len(res["runs"]), 3)
        expected_keys = {"run", "fecha", "inter", "inter_pct", "notas", "ms", "estados", "abrir_ms",
                         "zoom1000_ms"}
        for i, run in enumerate(res["runs"], 1):
            self.assertEqual(set(run), expected_keys)
            self.assertEqual(run["run"], i)
            self.assertEqual(run["inter"], res["run_scores"][i - 1])
            self.assertEqual(run["estados"], ["ok", "ok", "ok"])
            self.assertEqual(run["fecha"], raw[i - 1]["fecha"])
            self.assertEqual(run["abrir_ms"], raw[i - 1]["abrir"])
            self.assertEqual(run["zoom1000_ms"], raw[i - 1]["zoom1000_ms"])
            self.assertEqual(set(run["notas"]), set(al.INTERACTIVITY_SUBTESTS))
            self.assertEqual(run["notas"], {k: round(v, 9) for k, v in
                                            FakeInteractivity.puntuar(raw[i - 1])[0].items()})

    def test_missing_row_never_reuses_a_stale_one(self):
        # Default single run: no appended row behaves as before (axis not available).
        h, path, inter = self._harness([])
        res = al.measure_interactivity(h, types.SimpleNamespace(interactivity_timeout=120))
        self.assertIsNone(res)
        self.assertEqual(len(inter.calls), 1)
        # Median-of-three: every run must produce its own row; one short is an explicit error.
        h, path, inter = self._harness(FakeInteractivity.ROWS[:1])
        args = types.SimpleNamespace(interactivity_timeout=120, interactivity_runs=3)
        with self.assertRaises(RuntimeError) as ctx:
            al.measure_interactivity(h, args)
        self.assertIn("run 2 of 3", str(ctx.exception))
        self.assertEqual(len(inter.calls), 2)
        self.assertEqual(len(al.read_rows(path)), 1)       # the raw row already written is preserved
        with self.assertRaises(ValueError):
            al.measure_interactivity(h, types.SimpleNamespace(interactivity_timeout=120, interactivity_runs=2))

    def test_build_axes_carries_median_block_and_uses_median_run_score(self):
        h, _, inter = self._harness(FakeInteractivity.ROWS)
        args = types.SimpleNamespace(interactivity_timeout=120, interactivity_runs=3)
        inter_block = al.measure_interactivity(h, args)
        axes, _ = al.build_axes(types.SimpleNamespace(pruebas=None, casos=None, no_fuzz=False), {}, None,
                                inter_block, None, {}, False, True)
        a = axes["interactivity"]
        self.assertEqual(a["ratio"], a["median_run_score"])
        self.assertEqual(a["score"], a["median_run_score"])
        self.assertFalse(a["partial"])
        self.assertEqual(len(a["runs"]), 3)
        self.assertEqual(a["aggregation"], inter_block["aggregation"])
        self.assertEqual(a["axis_percent"], 96.828107)


# --------------------------------------------------------------------------------------------- build / output

class TestBuildVerify(unittest.TestCase):
    def _cache(self, d, snapshot, **changes):
        values = {"KRET_PDF_FREETYPE": "OFF", "KRET_PDF_OPENJPEG": "OFF", "KRET_PDF_JBIG2DEC": "OFF",
                  "KRET_PDF_LCMS2": "OFF", "FETCHCONTENT_FULLY_DISCONNECTED": "ON",
                  "FETCHCONTENT_SOURCE_DIR_KRET_PDF_ENGINE": snapshot, "kret_pdf_engine_SOURCE_DIR": snapshot}
        values.update(changes)
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "CMakeCache.txt"), "w") as f:
            for k, v in values.items():
                f.write(f"{k}:{'STRING' if 'SOURCE' in k else 'BOOL'}={v}\n")

    def test_verify_build_requires_optional_off_and_snapshot(self):
        with tempfile.TemporaryDirectory() as d:
            snapshot = os.path.join(d, "snapshot")
            os.makedirs(snapshot)
            binary = os.path.join(d, "engine")
            with open(binary, "wb") as f:
                f.write(b"not an elf")
            bdir = os.path.join(d, "build")
            self._cache(bdir, snapshot)
            info = al.verify_build(bdir, binary, snapshot, "abc1234", False, probe_version="0.1.0 (abc1234)")
            self.assertEqual(info["reported_version"], "0.1.0 (abc1234)")
            self.assertEqual(len(info["optional_libraries_off"]), 4)
            self.assertTrue(info["fetchcontent_disconnected"])

            for key, value in (("KRET_PDF_FREETYPE", "ON"), ("KRET_PDF_OPENJPEG", "ON"), ("KRET_PDF_JBIG2DEC", "ON"),
                               ("KRET_PDF_LCMS2", "ON"), ("FETCHCONTENT_FULLY_DISCONNECTED", "OFF"),
                               ("FETCHCONTENT_SOURCE_DIR_KRET_PDF_ENGINE", "/somewhere/else"),
                               ("kret_pdf_engine_SOURCE_DIR", "/somewhere/else")):
                self._cache(bdir, snapshot, **{key: value})
                with self.assertRaises(al.IntegrityError, msg=key):
                    al.verify_build(bdir, binary, snapshot, "abc1234", False)

    def test_verify_build_allows_required_libcrypto_and_rejects_other_libs(self):
        # The engine links OpenSSL libcrypto unconditionally for PDF decryption, so
        # the release allowlist must accept it (libcrypto.so.3, libcrypto.so.4, ...)
        # without opening the door to libssl, optional or unknown libraries.
        with tempfile.TemporaryDirectory() as d:
            snapshot = os.path.join(d, "snapshot")
            os.makedirs(snapshot)
            binary = os.path.join(d, "engine")
            with open(binary, "wb") as f:
                f.write(b"ELF")
            bdir = os.path.join(d, "build")
            self._cache(bdir, snapshot)
            base = ["linux-vdso.so.1", "libm.so.6", "libz.so.1", "libc.so.6", "libpthread.so.0",
                    "ld-linux-x86-64.so.2"]
            for crypto in ("libcrypto.so.3", "libcrypto.so.4"):
                with self.subTest(crypto=crypto):
                    libs = base + [crypto]
                    with mock.patch.object(al, "shared_libraries", return_value=list(libs)):
                        info = al.verify_build(bdir, binary, snapshot, "abc1234", False)
                    self.assertIn(crypto, info["shared_libraries"])
            # ldd reports transitive dependencies too: OpenSSL 4.x libcrypto links
            # libbrotli*/libzstd on some distributions. Those are accounted for,
            # while an unknown library next to them is still rejected.
            transitive = base + ["libcrypto.so.4", "libbrotlienc.so.1", "libbrotlidec.so.1",
                                 "libzstd.so.1", "libbrotlicommon.so.1"]
            with mock.patch.object(al, "shared_libraries", return_value=list(transitive)):
                info = al.verify_build(bdir, binary, snapshot, "abc1234", False)
            self.assertIn("libcrypto.so.4", info["shared_libraries"])
            self.assertIn("libbrotlienc.so.1", info["shared_libraries"])
            for bad, pattern in (("libssl.so.3", "unexpected shared library"),
                                 ("libcrypto_extra.so.1", "unexpected shared library"),
                                 ("libfreetype.so.6", "optional libraries linked")):
                with self.subTest(bad=bad):
                    with mock.patch.object(al, "shared_libraries", return_value=base + ["libcrypto.so.3", bad]):
                        with self.assertRaisesRegex(al.IntegrityError, pattern):
                            al.verify_build(bdir, binary, snapshot, "abc1234", False)

    def test_verify_build_checks_reported_version(self):
        with tempfile.TemporaryDirectory() as d:
            snapshot = os.path.join(d, "snapshot")
            os.makedirs(snapshot)
            binary = os.path.join(d, "engine")
            with open(binary, "wb") as f:
                f.write(b"x")
            bdir = os.path.join(d, "build")
            self._cache(bdir, snapshot)
            with self.assertRaises(al.IntegrityError):
                al.verify_build(bdir, binary, snapshot, "abc1234", False, probe_version="0.1.0 (other)")
            with self.assertRaises(al.IntegrityError):
                al.verify_build(bdir, binary, snapshot, "abc1234", False, probe_version=None)

    def test_prepare_out_refuses_foreign_directory(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "out")
            os.makedirs(out)
            with open(os.path.join(out, "precious.txt"), "w") as f:
                f.write("keep me")
            with self.assertRaises(SystemExit):
                al.prepare_out(out, force=False)
            with self.assertRaises(SystemExit):
                al.prepare_out(out, force=True)           # no marker: still refuses
            self.assertTrue(os.path.exists(os.path.join(out, "precious.txt")))
            # An output directory created by this tool can be cleared with --force.
            with open(os.path.join(out, ".arena-local"), "w") as f:
                f.write("arena_local test\n")
            al.prepare_out(out, force=True)
            self.assertTrue(os.path.isfile(os.path.join(out, ".arena-local")))
            self.assertFalse(os.path.exists(os.path.join(out, "precious.txt")))
            fresh = os.path.join(d, "fresh")
            al.prepare_out(fresh, force=False)
            self.assertTrue(os.path.isdir(fresh))

    def test_read_rows(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "rows.jsonl")
            with open(p, "w") as f:
                f.write('{"a": 1}\n\n{"b": 2}\n')
            self.assertEqual(al.read_rows(p), [{"a": 1}, {"b": 2}])
            self.assertEqual(al.read_rows(os.path.join(d, "missing.jsonl")), [])


# --------------------------------------------------------------------------------------------- end to end

@unittest.skipUnless(SLOW, "ARENA_LOCAL_SLOW=0")
@needs_inputs
class TestEndToEnd(unittest.TestCase):
    """One real partial evaluation through the CLI: build from clean committed source, pin checks,
    harness copy, redaction, optional sanitizer OFF, official comparison OFF, report files."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="arena-local-e2e-")
        cls.out = os.path.join(cls.tmp, "out")
        cls.cmd = [sys.executable, TOOL, "--axes", "conformance", "--pruebas", "capa_oculta",
                   "--no-sanitizer", "--no-official", "--keep-work", "--out", cls.out]
        cls.proc = subprocess.run(cls.cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                  timeout=900)
        cls.report = None
        p = os.path.join(cls.out, "informe.json")
        if os.path.isfile(p):
            with open(p, encoding="utf-8") as f:
                cls.report = json.load(f)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_exit_code_and_reports_exist(self):
        self.assertEqual(self.proc.returncode, 0, msg=self.proc.stderr[-2000:])
        self.assertIsNotNone(self.report)
        for rel in ("informe.json", "informe.md", "logs/build-release.log", "logs/corpora.log",
                    "evidence/conformidad.jsonl", "work/eval/medir/resultados.jsonl"):
            self.assertTrue(os.path.isfile(os.path.join(self.out, rel)), msg=rel)

    def test_report_content(self):
        r = self.report
        self.assertEqual(r["reader"], "kret-pdf-engine")
        self.assertEqual(r["seed"], 186718383)
        self.assertEqual(r["harness"]["commit"], al.PIN_COMMIT)
        head = subprocess.run(["git", "-C", ROOT, "rev-parse", "HEAD"], stdout=subprocess.PIPE, text=True,
                              check=True).stdout.strip()
        self.assertEqual(r["source"]["commit"], head)
        self.assertEqual(r["source"]["digest"], r["source"]["digest"].lower())
        self.assertEqual(len(r["source"]["digest"]), 64)
        a = r["axes"]["conformance"]
        self.assertEqual((a["passed"], a["total"]), (1, 1))
        self.assertTrue(a["partial"])
        self.assertIsNone(r["axes"]["performance"])
        self.assertIsNone(r["axes"]["fidelity"])
        self.assertIsNone(r["axes"]["interactivity"])
        self.assertIsNone(r["axes"]["stability"])
        self.assertFalse(r["overall"]["official"])
        self.assertIsNone(r["overall"]["ratio"])
        # optional stages can be switched OFF, and the report says so
        self.assertEqual(r["options"]["sanitizer"], "OFF")
        self.assertEqual(r["limits"]["interactivity_runs"], 1)   # default stays the single official run
        self.assertIsNone(r["build"]["sanitizer"])
        self.assertIsNone(r["official"])
        md = read_text(os.path.join(self.out, "informe.md"))
        self.assertIn("Sanitizer: OFF", md)
        self.assertIn("Published: no", md)
        # build provenance
        rel = r["build"]["release"]
        self.assertEqual(len(rel["optional_libraries_off"]), 4)
        self.assertEqual(rel["reported_version"], f"0.1.0 ({r['source']['short']})")
        if rel["shared_libraries"]:
            self.assertFalse(any("freetype" in l or "openjp" in l or "asan" in l for l in rel["shared_libraries"]))
        # integrity block
        self.assertTrue(r["integrity"]["inputs_intact"])
        self.assertTrue(r["integrity"]["harness_intact"])
        self.assertFalse(r["integrity"]["published"])
        self.assertFalse(r["integrity"]["network_used"])
        self.assertEqual(r["integrity"]["manifest_sha256"], al.MANIFEST_SHA256)

    def test_evidence_rows_are_harness_format_and_redacted(self):
        rows = al.read_rows(os.path.join(self.out, "evidence", "conformidad.jsonl"))
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]["lector"], "kret-pdf-engine")
        self.assertEqual(rows[0]["prueba"], "capa_oculta")
        self.assertEqual(rows[0]["clase"], "bien")
        self.assertNotIn("/home/", rows[0]["maquina"])

    def test_no_local_paths_or_identity_leak_in_any_output(self):
        needles = {self.tmp, ROOT, os.path.expanduser("~")}
        user = getpass.getuser()
        if len(user) >= 3:
            needles.add(user)
        for h in {socket.gethostname(), socket.getfqdn()}:
            if len(h) >= 3:
                needles.add(h)
        offenders = []
        published = [os.path.join(self.out, "informe.json"), os.path.join(self.out, "informe.md")]
        for sub in ("evidence", "logs"):
            for base, _, files in os.walk(os.path.join(self.out, sub)):
                published.extend(os.path.join(base, name) for name in files
                                 if not name.endswith((".ppm", ".pdf")))
        for path in published:
            if not os.path.isfile(path):
                continue
            text = read_text(path)
            for needle in needles:
                if needle in text:
                    offenders.append((os.path.relpath(path, self.out), needle))
        self.assertEqual(offenders, [])

    def test_harness_clone_untouched_by_run(self):
        self.assertTrue(al.verify_harness(HARNESS)["tracked_clean"])
        status = subprocess.run(["git", "-C", HARNESS, "status", "--porcelain", "--untracked-files=no"],
                                stdout=subprocess.PIPE, text=True, check=True).stdout.strip()
        self.assertEqual(status, "")
        # inputs are still verified against the pinned manifest after the run
        self.assertEqual(al.verify_inputs(INPUTS)["files"], 29)

    def test_verify_subcommand(self):
        proc = subprocess.run([sys.executable, TOOL, "verify"], cwd=ROOT, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True, timeout=300)
        self.assertEqual(proc.returncode, 0, msg=proc.stderr)
        data = json.loads(proc.stdout)
        self.assertEqual(data["harness"]["commit"], al.PIN_COMMIT)
        self.assertEqual(data["harness"]["tree"], al.PIN_TREE)
        self.assertEqual(data["inputs"]["manifest_sha256"], al.MANIFEST_SHA256)
        self.assertEqual(data["inputs"]["files"], 29)

    def test_unknown_axis_is_rejected(self):
        proc = subprocess.run([sys.executable, TOOL, "--axes", "nope", "--out", os.path.join(self.tmp, "bad")],
                              cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=120)
        self.assertNotEqual(proc.returncode, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
