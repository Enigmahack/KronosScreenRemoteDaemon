#!/usr/bin/env python3
"""Compile the actual wrapper definitions with mocked capture and drivers."""
import pathlib
import re
import subprocess
import tempfile

source = pathlib.Path(__file__).with_name("midi_batch_observer.c").read_text()
wrappers = []
for name in ("ScreenRemoteObserveMidiOutput", "ScreenRemoteObserveRealtimeMidiOutput"):
    match = re.search(
        r"void\s+__attribute__\(\(regparm\(3\)\)\)\s+" + name +
        r"\([^{}]*\)\s*\{[^{}]*\}", source
    )
    if not match:
        raise SystemExit(f"cannot extract {name}")
    wrappers.append(match.group())

harness = r"""
#include <assert.h>
#include <stdio.h>
static volatile int armed;
static int pushes, forwards, expected_kind, expected_port, expected_count;
static const unsigned char *expected_buf;
static int drop_capture;
static void capture_batch(int kind, int port, const unsigned char *buf, int count)
{
    assert(kind == expected_kind && port == expected_port);
    assert(buf == expected_buf && count == expected_count);
    assert(forwards == 0);
    if (armed && count > 0) pushes++;
    (void)drop_capture;
}
static void forward(int kind, int port, const unsigned char *buf, int count)
{
    assert(kind == expected_kind && port == expected_port);
    assert(buf == expected_buf && count == expected_count);
    forwards++;
}
static void __attribute__((regparm(3))) KorgUsbMidiOutput(int port, const unsigned char *buf, int count)
{ forward(0, port, buf, count); }
static void __attribute__((regparm(3))) KorgUsbRealtimeMidiOutput(int port, const unsigned char *buf, int count)
{ forward(1, port, buf, count); }
""" + "\n".join(wrappers) + r"""
int main(void)
{
    unsigned char data[1024] = {0};
    int kind, enabled, count, drop;
    for (kind = 0; kind < 2; kind++)
        for (enabled = 0; enabled < 2; enabled++)
            for (count = -1; count <= 1024; count += (count < 1 ? 1 : 1023))
                for (drop = 0; drop < 2; drop++) {
                    expected_kind = kind; expected_port = -3; expected_buf = data;
                    expected_count = count; armed = enabled; drop_capture = drop;
                    pushes = forwards = 0;
                    if (kind) ScreenRemoteObserveRealtimeMidiOutput(-3, data, count);
                    else ScreenRemoteObserveMidiOutput(-3, data, count);
                    assert(forwards == 1);
                    assert(pushes == (enabled && count > 0));
                }
    puts("wrapper forwarding PASS");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="mbo-wrappers-") as directory:
    directory = pathlib.Path(directory)
    test = directory / "test.c"
    test.write_text(harness)
    executable = directory / "test"
    subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(test), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
