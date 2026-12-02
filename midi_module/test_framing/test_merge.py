#!/usr/bin/env python3
import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parent
with tempfile.TemporaryDirectory(prefix="midi-source-merge-") as directory:
    executable = pathlib.Path(directory) / "test"
    subprocess.run(["gcc", "-m32", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(root / "test_merge.c"), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
