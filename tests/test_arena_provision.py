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
        def fake_generate(cmd, cwd, **kwargs):
            if "generar.py" in cmd:
                out = cwd / "out"
                (out / "medidas").mkdir(parents=True)
                (out / "singularidad_x.pdf").write_bytes(b"pdf")
                (out / "medidas/referencia_x.ppm").write_bytes(b"ppm")
                (out / "other.pdf").touch()

        run.side_effect = fake_generate
        arena = provision.arena
        manifest = (f"{arena.sha256_bytes(b'pdf')}  pdf-arena/out/singularidad_x.pdf\n"
                    f"{arena.sha256_bytes(b'ppm')}  pdf-arena/out/medidas/referencia_x.ppm\n")
        pin = arena.sha256_bytes(manifest.encode())
        local = ["--from-clone", str(self.clone)]
        with self.assertRaises(arena.IntegrityError):
            self.invoke(*local)  # synthetic files cannot match the production pin
        self.assertFalse(self.target.exists())
        with patch.object(provision, "INPUT_SHA256", pin):
            commands = self.invoke(*local)
        self.assertEqual((self.target / "MANIFEST.sha256").read_text(), manifest)
        self.assertEqual(commands, [[sys.executable, str(Path(arena.__file__).resolve()), action,
                                     "--inputs", str(self.target), "--expected-manifest-sha", pin]
                                    for action in ("verify", "run")])


if __name__ == "__main__":
    unittest.main()
