#!/usr/bin/env python3
"""Exercise the boot guard with disposable state and mock loaders."""
import os
import fcntl
import pathlib
import subprocess
import tempfile
import unittest

SOURCE = pathlib.Path(__file__).with_name("mbo_boot_guard.c")


class BootGuardTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory(prefix="mbo-guard-build-")
        root = pathlib.Path(cls.build.name)
        production = root / "guard-production"
        subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror",
                        str(SOURCE), "-o", str(production)], check=True)
        shim = root / "shim.c"
        shim.write_text(
            "#define _GNU_SOURCE\n#include <errno.h>\n#include <fcntl.h>\n"
            "#include <stdlib.h>\n#include <string.h>\n#include <sys/stat.h>\n#include <unistd.h>\n"
            "int stat(const char *p, struct stat *s) { "
            "if (strcmp(p, \"/mbo-test-block-device\")) return fstatat(AT_FDCWD,p,s,0); "
            "if (fstatat(AT_FDCWD,getenv(\"FAKE_MOUNT\"),s,0)) return -1; "
            "s->st_mode = S_IFBLK | 0600; s->st_rdev = s->st_dev; "
            "if (getenv(\"WRONG_DEVICE\")) s->st_rdev++; return 0; }\n"
            "int guard_test_fsync(int fd) { static int n; n++; "
            "if (n == atoi(getenv(\"FAIL_FSYNC\") ? getenv(\"FAIL_FSYNC\") : \"0\")) "
            "{ errno=EIO; return -1; } return fsync(fd); }\n"
        )
        obj = root / "guard.o"
        subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-Dfsync=guard_test_fsync", "-c", str(SOURCE),
                        "-o", str(obj)], check=True)
        cls.guard = root / "guard"
        subprocess.run(["gcc", str(obj), str(shim), "-o",
                        str(cls.guard)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="mbo-guard-test-")
        self.root = pathlib.Path(self.tmp.name)
        self.state = self.root / "state"
        self.state.mkdir(mode=0o700)
        (self.state / "guard_lock").touch(mode=0o600)
        self.trace = self.root / "trace"
        self.stock = self.script("stock", "printf 'stock\\n' >> \"$TRACE\"\n")
        self.experiment = self.script(
            "experiment", "printf 'experiment\\n' >> \"$TRACE\"\n"
            "if [ \"${FAIL_EXPERIMENT:-0}\" = 1 ]; then exit 6; fi\n"
        )

    def tearDown(self):
        self.tmp.cleanup()

    def script(self, name, body):
        path = self.root / name
        path.write_text("#!/bin/sh\n" + body)
        path.chmod(0o700)
        return path

    def boot(self, state_name="state", experiment=None, **extra):
        env = os.environ.copy()
        env.update(TRACE=str(self.trace), FAKE_MOUNT=str(self.root), **extra)
        return subprocess.run([str(self.guard), "boot", str(self.root), "/mbo-test-block-device",
                               state_name, str(self.stock), str(experiment or self.experiment)],
                              env=env, capture_output=True, text=True)

    def disarm(self, **extra):
        env = os.environ.copy()
        env.update(FAKE_MOUNT=str(self.root), **extra)
        return subprocess.run([str(self.guard), "disarm", str(self.root),
                               "/mbo-test-block-device", "state"],
                              env=env, capture_output=True, text=True)

    def history(self):
        return self.trace.read_text().splitlines() if self.trace.exists() else []

    def request(self):
        (self.state / "request").touch(mode=0o600)

    def test_default_and_missing_state_use_stock(self):
        self.assertEqual(self.boot().returncode, 0)
        self.assertEqual(self.boot(state_name="missing").returncode, 0)
        self.assertEqual(self.history(), ["stock", "stock"])
        self.assertFalse((self.state / "in_progress").exists())

    def test_one_attempt_then_stock_even_on_success(self):
        self.request()
        self.assertEqual(self.boot().returncode, 0)
        self.assertTrue((self.state / "in_progress").is_file())
        self.assertEqual(self.boot().returncode, 0)
        self.assertEqual(self.history(), ["experiment", "stock"])

    def test_candidate_failure_never_runs_stock_in_same_boot(self):
        self.request()
        self.assertEqual(self.boot(FAIL_EXPERIMENT="1").returncode, 6)
        self.assertEqual(self.history(), ["experiment"])
        self.assertEqual(self.boot().returncode, 0)
        self.assertEqual(self.history(), ["experiment", "stock"])

    def test_fsync_failure_prevents_attempt_and_keeps_marker(self):
        for failure in ("1", "2"):
            with self.subTest(failure=failure):
                (self.state / "in_progress").unlink(missing_ok=True)
                self.request()
                before = self.history()
                self.assertEqual(self.boot(FAIL_FSYNC=failure).returncode, 0)
                self.assertTrue((self.state / "in_progress").exists())
                self.assertEqual(self.history(), before + ["stock"])

    def test_missing_executable_falls_back_and_retains_marker(self):
        self.request()
        self.assertEqual(self.boot(experiment=self.root / "absent").returncode, 0)
        self.assertEqual(self.history(), ["stock"])
        self.assertTrue((self.state / "in_progress").exists())

    def test_unsafe_state_or_request_does_not_attempt(self):
        self.request()
        self.state.chmod(0o777)
        self.assertEqual(self.boot().returncode, 0)
        self.state.chmod(0o700)
        (self.state / "request").unlink()
        (self.state / "request").symlink_to(self.stock)
        self.assertEqual(self.boot().returncode, 0)
        (self.state / "request").unlink()
        self.request()
        (self.state / "in_progress").symlink_to(self.root / "missing")
        self.assertEqual(self.boot().returncode, 0)
        self.assertEqual(self.history(), ["stock", "stock", "stock"])

    def test_wrong_device_fails_closed(self):
        self.request()
        self.assertEqual(self.boot(WRONG_DEVICE="1").returncode, 0)
        self.assertEqual(self.history(), ["stock"])
        self.assertFalse((self.state / "in_progress").exists())

    def test_concurrent_guard_and_disarm_do_not_start_loaders(self):
        self.request()
        with (self.state / "guard_lock").open("r+") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.assertEqual(self.boot().returncode, 1)
            self.assertEqual(self.disarm().returncode, 1)
        self.assertEqual(self.history(), [])
        self.assertTrue((self.state / "request").exists())
        self.assertFalse((self.state / "in_progress").exists())

    def test_missing_lock_defaults_to_stock(self):
        self.request()
        (self.state / "guard_lock").unlink()
        self.assertEqual(self.boot().returncode, 0)
        self.assertEqual(self.history(), ["stock"])
        self.assertFalse((self.state / "in_progress").exists())

    def test_disarm_makes_next_boot_stock(self):
        self.request()
        self.assertEqual(self.boot().returncode, 0)
        self.assertEqual(self.disarm().returncode, 0)
        self.assertFalse((self.state / "request").exists())
        self.assertFalse((self.state / "in_progress").exists())
        self.assertEqual(self.boot().returncode, 0)
        self.assertEqual(self.history(), ["experiment", "stock"])

    def test_disarm_fsync_failure_cannot_rearm_experiment(self):
        for failure in ("1", "2"):
            with self.subTest(failure=failure):
                (self.state / "in_progress").unlink(missing_ok=True)
                self.request()
                self.assertEqual(self.boot().returncode, 0)
                self.assertEqual(self.disarm(FAIL_FSYNC=failure).returncode, 1)
                if failure == "1":
                    self.assertTrue((self.state / "in_progress").exists())
                self.assertEqual(self.boot().returncode, 0)
                self.assertEqual(self.history()[-1], "stock")


if __name__ == "__main__":
    unittest.main()
