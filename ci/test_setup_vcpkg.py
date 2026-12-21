"""Exercise native dependency installation without requiring a remote feed."""
import contextlib
import io
import os
from pathlib import Path
import unittest
from unittest.mock import patch

import setup_vcpkg


class InstallManifestTest(unittest.TestCase):
    def setUp(self):
        self.root = Path.cwd()
        self.env = {
            "VCPKG_ROOT": str(self.root / "shared tool"),
            "VCPKG_CACHE_REPOSITORY_ROOT": str(self.root / "master"),
            "VCPKG_BINARY_SOURCES": "clear;files,local-cache,readwrite",
        }
        self.options = ["--install-root", "build/install tree", "--triplet", "arm64-android",
                        "--host-triplet", "x64-linux"]

    @patch("setup_vcpkg.subprocess.run")
    def test_cross_install_keeps_host_target_and_cache(self, run):
        run.return_value.returncode = 0
        with patch.dict(os.environ, self.env):
            self.assertEqual(setup_vcpkg.main(self.options), 0)
        command, = run.call_args.args
        self.assertEqual(command[0], str(self.root / "shared tool" /
                                        ("vcpkg.exe" if os.name == "nt" else "vcpkg")))
        self.assertIn(f"--x-install-root={self.root / 'build/install tree'}", command)
        self.assertIn("--triplet=arm64-android", command)
        self.assertIn("--host-triplet=x64-linux", command)
        self.assertNotIn("--only-binarycaching", command)
        self.assertEqual(run.call_args.kwargs["cwd"], self.root)
        env = run.call_args.kwargs["env"]
        self.assertEqual(env["VCPKG_OVERLAY_PORTS"], str(self.root / "master/ports"))
        self.assertEqual(env["VCPKG_OVERLAY_TRIPLETS"], str(self.root / "master/triplets"))
        self.assertEqual(env["VCPKG_BINARY_SOURCES"], self.env["VCPKG_BINARY_SOURCES"])

    @patch("setup_vcpkg.subprocess.run")
    def test_foundation_failure_propagates_without_retry(self, run):
        run.return_value.returncode = 29
        with patch.dict(os.environ, self.env):
            self.assertEqual(setup_vcpkg.main([*self.options, "--manifest-root", "master"]), 29)
        run.assert_called_once()
        self.assertEqual(run.call_args.kwargs["cwd"], self.root / "master")
        self.assertIn(f"--x-manifest-root={self.root / 'master'}", run.call_args.args[0])

    @patch("setup_vcpkg.subprocess.run")
    def test_missing_tool_or_overlay_root_stops_before_install(self, run):
        for name in ("VCPKG_ROOT", "VCPKG_CACHE_REPOSITORY_ROOT"):
            with self.subTest(name=name), patch.dict(os.environ, {**self.env, name: ""}):
                error = io.StringIO()
                with contextlib.redirect_stderr(error), self.assertRaises(SystemExit) as result:
                    setup_vcpkg.main(self.options)
                self.assertEqual(result.exception.code, 2)
                self.assertIn(name, error.getvalue())
        run.assert_not_called()
