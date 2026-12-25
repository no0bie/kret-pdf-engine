"""Offline CLI and manifest tests for tools/arena_provision.py."""
import contextlib
import io
from pathlib import Path
import shlex
import sys
import tempfile
import unittest
from unittest.mock import patch

with patch.object(sys, 'path', [str(Path(__file__).resolve().parents[1] / 'tools'), *sys.path]):
    import arena_provision as provision


class TestProvision(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.clone = Path(tmp.name).resolve()
        self.target = self.clone / "new inputs"

    def invoke(self, *args):
        argv = ["arena_provision.py", "--inputs", str(self.target), *args]
        with patch.object(sys, "argv", argv), contextlib.redirect_stdout(io.StringIO()) as out:
            provision.main()
        return [shlex.split(line) for line in out.getvalue().splitlines()]

    @patch("subprocess.run")
    def test_requires_exactly_one_explicit_source(self, run):
        local = ["--from-clone", str(self.clone)]
        for args in ([], ["--fet"], ["--fetch", *local], ["--from-clone", "https://example.invalid"]):
            with self.subTest(args=args), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as exc:
                    self.invoke(*args)
                self.assertEqual(exc.exception.code, 2)
                self.assertFalse(self.target.exists())
        run.assert_not_called()

    @patch("subprocess.run")
    def test_git_transport_and_pin(self, run):
        run.side_effect = [None, None, OSError("stop at fetch")] * 2
        for args, protocol, remote in ((["--from-clone", str(self.clone)], "file", self.clone.as_uri()),
                                       (["--fetch"], "https", "origin")):
            with self.subTest(args=args), self.assertRaisesRegex(OSError, "stop at fetch"):
                self.invoke(*args)
            self.assertEqual(run.call_args.args[0], ["git", "fetch", "--no-tags", "--depth=1",
                                                    remote, provision.arena.PIN_COMMIT])
            self.assertEqual(run.call_args.kwargs["env"]["GIT_ALLOW_PROTOCOL"], protocol)
            self.assertFalse(self.target.exists())

    @patch.object(provision.arena, "verify_harness")
    @patch("subprocess.run")
    def test_manifest_and_printed_commands(self, run, verify_harness):
        ref_names = sorted(f"r{i}" for i in range(14))

        def fake_generate(cmd, cwd, **kwargs):
            if "generar.py" in cmd:
                out = cwd / "out"
                refs = out / "medidas" / "referencias" / str(provision.arena.SEED)
                refs.mkdir(parents=True)
                for i in range(14):
                    (out / f"singularidad_{i:02d}.pdf").write_bytes(f"pdf{i}".encode())
                (out / "rondas.json").write_text('{"rid": 186718383}', encoding="utf-8")
                for name in ref_names:
                    (refs / f"referencia_{name}.ppm").write_bytes(f"ppm{name}".encode())
                (out / "other.pdf").touch()
                (out / ".clave_ronda").write_bytes(b"secret")

        run.side_effect = fake_generate
        arena = provision.arena
        lines = [(arena.sha256_bytes(f"pdf{i}".encode()), f"pdf-arena/out/singularidad_{i:02d}.pdf")
                 for i in range(14)]
        lines.append((arena.sha256_bytes(b'{"rid": 186718383}'), "pdf-arena/out/rondas.json"))
        lines.extend((arena.sha256_bytes(f"ppm{name}".encode()),
                      f"pdf-arena/out/medidas/referencias/{arena.SEED}/referencia_{name}.ppm")
                     for name in ref_names)
        manifest = "".join(f"{h}  {rel}\n" for h, rel in lines)
        pin = arena.sha256_bytes(manifest.encode())
        local = ["--from-clone", str(self.clone)]
        commands = self.invoke(*local)
        self.assertEqual((self.target / "MANIFEST.sha256").read_text(), manifest)
        self.assertNotIn(".clave_ronda", manifest)
        self.assertEqual(commands, [[sys.executable, str(Path(arena.__file__).resolve()), action,
                                     "--inputs", str(self.target), "--expected-manifest-sha", pin]
                                    for action in ("verify", "run")])
        # --expected-manifest-sha pins a previously recorded manifest; a mismatch leaves no target.
        bad = self.clone / "bad inputs"
        argv = ["arena_provision.py", "--inputs", str(bad), "--from-clone", str(self.clone),
                "--expected-manifest-sha", "0" * 64]
        with patch.object(sys, "argv", argv), contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(arena.IntegrityError):
                provision.main()
        self.assertFalse(bad.exists())
        good = self.clone / "good inputs"
        argv = ["arena_provision.py", "--inputs", str(good), "--from-clone", str(self.clone),
                "--expected-manifest-sha", pin]
        with patch.object(sys, "argv", argv), contextlib.redirect_stdout(io.StringIO()) as out:
            provision.main()
        self.assertTrue((good / "MANIFEST.sha256").is_file())
        self.assertIn("--expected-manifest-sha " + pin, out.getvalue())


if __name__ == "__main__":
    unittest.main()
