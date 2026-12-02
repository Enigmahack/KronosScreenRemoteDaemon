#!/usr/bin/env python3
"""Exercise real TCP clients against the helper with a mocked tagged proc stream."""
import os
import errno
import pathlib
import socket
import subprocess
import tempfile
import time

root = pathlib.Path(__file__).resolve().parents[2]
mock = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
static int ring_fd = -1;
int fstat(int fd, struct stat *st) {
    static int (*real_fstat)(int, struct stat *);
    if (getenv("MIDI_TEST_OLD_STAT")) { errno = EINVAL; return -1; }
    if (!real_fstat) real_fstat = dlsym(RTLD_NEXT, "fstat");
    return real_fstat(fd, st);
}
int fstat64(int fd, struct stat64 *st) {
    static int (*real_fstat64)(int, struct stat64 *);
    if (getenv("MIDI_TEST_OLD_STAT")) { errno = EINVAL; return -1; }
    if (!real_fstat64) real_fstat64 = dlsym(RTLD_NEXT, "fstat64");
    return real_fstat64(fd, st);
}
int open(const char *path, int flags, ...) {
    static int (*real_open)(const char *, int, ...);
    if (!real_open) real_open = dlsym(RTLD_NEXT, "open");
    if (!strcmp(path, "/proc/.midi_ring_sources")) {
        ring_fd = real_open(getenv("MIDI_TEST_FIFO"), O_RDWR | O_NONBLOCK);
        return ring_fd;
    }
    if (!strcmp(path, "/proc/.midi_in"))
        return real_open("/dev/null", O_WRONLY);
    if (flags & O_CREAT) {
        va_list ap;
        int mode;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        return real_open(path, flags, mode);
    }
    return real_open(path, flags);
}
ssize_t write(int fd, const void *buf, size_t count) {
    static ssize_t (*real_write)(int, const void *, size_t);
    if (!real_write) real_write = dlsym(RTLD_NEXT, "write");
    if (fd == ring_fd) return (ssize_t)count;
    return real_write(fd, buf, count);
}
ssize_t read(int fd, void *buf, size_t count) {
    static ssize_t (*real_read)(int, void *, size_t);
    ssize_t n;
    if (!real_read) real_read = dlsym(RTLD_NEXT, "read");
    n = real_read(fd, buf, count);
    if (fd == ring_fd && n == 1 && *(unsigned char *)buf == 0xff) {
        errno = EOVERFLOW;
        return -1;
    }
    return n;
}
"""


def recv_exact(client, count):
    data = b""
    while len(data) < count:
        part = client.recv(count - len(data))
        assert part, "unexpected TCP close"
        data += part
    return data


def record(source, payload):
    return bytes((source, len(payload) & 255, len(payload) >> 8)) + payload


with tempfile.TemporaryDirectory(prefix="midi-tcp-integration-") as directory:
    directory = pathlib.Path(directory)
    fifo = directory / "ring"
    os.mkfifo(fifo)
    mock_file, library, binary = directory / "mock.c", directory / "mock.so", directory / "midi_tcp"
    mock_file.write_text(mock)
    subprocess.run(["gcc", "-m32", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror",
                    str(mock_file), "-ldl", "-o", str(library)], check=True)
    subprocess.run(["gcc", "-m32", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", str(root / "source" / "midi_tcp.c"),
                    "-o", str(binary)], check=True)
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    env = dict(os.environ, LD_PRELOAD=str(library), MIDI_TEST_FIFO=str(fifo),
               MIDI_TEST_OLD_STAT="1")
    log = directory / "close.log"
    process = subprocess.Popen([str(binary), "-s", "-p", str(port), "-l", str(log)], env=env,
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    writer = None
    try:
        for attempt in range(100):
            try:
                client = socket.create_connection(("127.0.0.1", port), timeout=1)
                break
            except OSError:
                assert process.poll() is None, process.stderr.read().decode()
                time.sleep(0.02)
        else:
            raise AssertionError("midi_tcp did not listen")
        client.settimeout(3)
        writer = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
        a = b"\xf0\x42\x01"
        b = b"\xf0\x7d\x01\xf7"
        end = b"\x02\xf7"
        os.write(writer, record(0, a) + record(1, b) + record(0, end))
        assert recv_exact(client, len(a + end + b)) == a + end + b
        os.write(writer, record(6, b"\x00"))
        assert client.recv(1) == b"", "capture fault must close client"
        client.close()

        client = socket.create_connection(("127.0.0.1", port), timeout=3)
        client.settimeout(3)
        time.sleep(0.05)
        fresh = b"\xf0\x01\xf7"
        os.write(writer, record(0, fresh))
        assert recv_exact(client, len(fresh)) == fresh
        os.write(writer, b"\xff")
        assert client.recv(1) == b"", "kernel capture loss must close client"
        client.close()
        entries = log.read_text()
        assert "reason=capture_framing" in entries
        assert "reason=capture_read_error" in entries and f"errno={errno.EOVERFLOW}" in entries
        print("TCP source framing and failure recovery PASS")
    finally:
        if writer is not None:
            os.close(writer)
        process.terminate()
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        if process.returncode not in (0, -15):
            raise RuntimeError(process.stderr.read().decode())
