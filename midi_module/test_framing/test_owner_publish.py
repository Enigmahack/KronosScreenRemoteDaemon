#!/usr/bin/env python3
"""Verify stream-owner notifications use a nonblocking, retryable pipe."""
import pathlib
import re
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[2]
source = (root / "source" / "screenremote.c").read_text()


def function(name):
    start = source.index("static void " + name + "(")
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


# Every owner update must go through the publisher, except its own assignment.
assert len(re.findall(r"\bg_ctrl_allowed_ip\s*=(?!=)", source)) == 2

harness = r"""
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <unistd.h>
static int midi_owner_fd = -1, midi_owner_dirty;
static pid_t midi_cap_pid = -1;
static uint32_t g_ctrl_allowed_ip;
""" + function("midi_publish_owner") + "\n" + function("set_control_owner") + r"""
int main(void) {
    int p[2];
    uint32_t ip;
    char filler[4096] = {0};
    signal(SIGPIPE, SIG_IGN);
    assert(pipe(p) == 0);
    assert(fcntl(p[0], F_SETFL, O_NONBLOCK) == 0);
    assert(fcntl(p[1], F_SETFL, O_NONBLOCK) == 0);
    midi_owner_fd = p[1];
    set_control_owner(123);
    assert(read(p[0], &ip, sizeof(ip)) == sizeof(ip) && ip == 123);
    set_control_owner(123);
    assert(read(p[0], &ip, sizeof(ip)) == -1 && errno == EAGAIN);

    while (write(p[1], filler, sizeof(filler)) > 0) {}
    assert(errno == EAGAIN);
    set_control_owner(456);
    assert(midi_owner_dirty && g_ctrl_allowed_ip == 456);
    while (read(p[0], filler, sizeof(filler)) > 0) {}
    assert(errno == EAGAIN);
    midi_publish_owner();
    assert(!midi_owner_dirty);
    assert(read(p[0], &ip, sizeof(ip)) == sizeof(ip) && ip == 456);

    close(p[0]);
    set_control_owner(789);
    assert(midi_owner_fd == -1 && !midi_owner_dirty);

    assert(pipe(p) == 0);
    assert(fcntl(p[1], F_SETFL, O_NONBLOCK) == 0);
    midi_owner_fd = p[1];
    while (write(p[1], filler, sizeof(filler)) > 0) {}
    assert(errno == EAGAIN);
    set_control_owner(111);
    assert(midi_owner_dirty);
    set_control_owner(789);
    assert(midi_owner_fd == -1 && g_ctrl_allowed_ip == 789);
    close(p[0]);
    puts("nonblocking owner publication and retry PASS");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="midi-owner-publish-") as directory:
    directory = pathlib.Path(directory)
    test, executable = directory / "test.c", directory / "test"
    test.write_text(harness)
    subprocess.run(["gcc", "-m32", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(test), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
