#!/usr/bin/env python3
"""Verify capture disconnect cannot report an incomplete SysEx as success."""
import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[2]
source = (root / "source" / "screenremote.c").read_text()


def function(name):
    start = source.index("static void " + name + "(void)\n{")
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


harness = r"""
#include <assert.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
static int sysex_pending, sysex_resp_fd, sysex_cap_offset, sysex_in_f0;
static int ctrl_fd, midi_cap_fd, midi_cap_pid;
static int midi_owner_fd = -1, midi_owner_dirty;
static void write_all(int fd, const char *s, size_t n) {
    assert(write(fd, s, n) == (ssize_t)n);
}
""" + function("sysex_cleanup") + "\n" + function("sysex_capture_failed") + "\n" + function("midi_capture_down") + r"""
int main(void) {
    int fds[2];
    char buf[64];
    const char expected[] = "ERR MIDI_CAPTURE_LOST\n";
    assert(pipe(fds) == 0);
    ctrl_fd = fds[1];
    sysex_resp_fd = ctrl_fd;
    midi_cap_fd = -1;
    midi_cap_pid = 0;
    sysex_pending = 1;
    sysex_cap_offset = 100;
    sysex_in_f0 = 1;
    midi_capture_down();
    assert(read(fds[0], buf, sizeof(expected) - 1) == sizeof(expected) - 1);
    assert(!memcmp(buf, expected, sizeof(expected) - 1));
    assert(!sysex_pending && sysex_resp_fd == -1 && !sysex_cap_offset && !sysex_in_f0);
    assert(write(fds[1], "x", 1) == 1);
    close(fds[0]);
    close(fds[1]);
    puts("capture failure response PASS");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="midi-capture-failure-") as directory:
    directory = pathlib.Path(directory)
    test, executable = directory / "test.c", directory / "test"
    test.write_text(harness)
    subprocess.run(["gcc", "-m32", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(test), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
