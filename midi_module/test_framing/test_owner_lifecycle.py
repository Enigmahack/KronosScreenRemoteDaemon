#!/usr/bin/env python3
"""Exercise the daemon's real helper fork, owner pipe and respawn functions."""
import ast
import os
import pathlib
import socket
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[2]
source = (root / "source" / "screenremote.c").read_text()
test_source = pathlib.Path(__file__).with_name("test_tcp_integration.py").read_text()
mock = next(ast.literal_eval(node.value) for node in ast.parse(test_source).body
            if isinstance(node, ast.Assign) and any(
                isinstance(target, ast.Name) and target.id == "mock" for target in node.targets))


def function(ret, name):
    start = source.index("static " + ret + " " + name + "(")
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


wrapper = r"""
#define main helper_main
#include "midi_tcp.c"
#undef main
int main(int argc, char **argv) {
    char *args[16];
    int i;
    for (i = 0; i < argc; ++i) args[i] = argv[i];
    args[argc++] = "-p";
    args[argc++] = getenv("MIDI_TEST_PORT");
    args[argc] = NULL;
    return helper_main(argc, args);
}
"""

prefix = r"""
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define MIDI_TCP_BIN getenv("MIDI_TEST_BINARY")
#define MIDI_TCP_PORT atoi(getenv("MIDI_TEST_PORT"))
static unsigned char midi_tcp_bin[1];
static int midi_tcp_bin_len;
static int midi_cap_fd = -1, midi_owner_fd = -1, midi_owner_dirty, sysex_pending;
static pid_t midi_cap_pid = -1;
static uint32_t g_ctrl_allowed_ip;
static void extract_ko(const char *p, const unsigned char *b, int n) { (void)p; (void)b; (void)n; }
static void bring_up_loopback(void) {}
static void sysex_capture_failed(void) { assert(0); }
"""

suffix = r"""
static int connect_from(uint32_t source) {
    struct sockaddr_in local, remote;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval timeout = {3, 0};
    assert(fd >= 0);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(source);
    assert(bind(fd, (struct sockaddr *)&local, sizeof(local)) == 0);
    memset(&remote, 0, sizeof(remote));
    remote.sin_family = AF_INET;
    remote.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    remote.sin_port = htons(MIDI_TCP_PORT);
    assert(connect(fd, (struct sockaddr *)&remote, sizeof(remote)) == 0);
    return fd;
}
static void must_close(int fd) {
    char b;
    errno = 0;
    assert(recv(fd, &b, 1, 0) <= 0);
    assert(errno != EAGAIN && errno != EWOULDBLOCK);
    close(fd);
}
static void check_forwarding(int writer, int external) {
    const unsigned char record[] = {0, 3, 0, 0xf0, 1, 0xf7};
    unsigned char received[3];
    int clients[] = {midi_cap_fd, external};
    assert(write(writer, record, sizeof(record)) == sizeof(record));
    for (int i = 0; i < 2; ++i) {
        size_t used = 0;
        while (used < sizeof(received)) {
            fd_set rfds;
            struct timeval timeout = {3, 0};
            FD_ZERO(&rfds);
            FD_SET(clients[i], &rfds);
            assert(select(clients[i] + 1, &rfds, NULL, NULL, &timeout) == 1);
            ssize_t n = recv(clients[i], received + used, sizeof(received) - used, 0);
            assert(n > 0);
            used += n;
        }
        assert(memcmp(received, record + 3, sizeof(received)) == 0);
    }
}
int main(void) {
    int a, b, writer;
    signal(SIGPIPE, SIG_IGN);
    set_control_owner(htonl(0x7f000002));
    start_midi_capture(20);
    assert(midi_cap_fd >= 0 && midi_cap_pid > 0 && midi_owner_fd >= 0);
    a = connect_from(0x7f000002);
    usleep(100000);
    must_close(connect_from(0x7f000003));
    set_control_owner(htonl(0x7f000003));
    errno = 0;
    must_close(a);
    b = connect_from(0x7f000003);
    usleep(100000);
    writer = open(getenv("MIDI_TEST_FIFO"), O_WRONLY | O_NONBLOCK);
    assert(writer >= 0);
    check_forwarding(writer, b);
    midi_capture_down();
    assert(midi_cap_fd == -1 && midi_owner_fd == -1 && midi_cap_pid == -1);
    close(b);

    start_midi_capture(20);
    assert(midi_cap_fd >= 0 && midi_cap_pid > 0 && midi_owner_fd >= 0);
    must_close(connect_from(0x7f000002));
    b = connect_from(0x7f000003);
    usleep(100000);
    check_forwarding(writer, b);
    midi_capture_down();
    close(writer);
    close(b);
    puts("helper fork, owner transfer and respawn PASS");
    return 0;
}
"""

pieces = [function("void", "midi_publish_owner"), function("void", "set_control_owner"),
          function("void", "set_cloexec"), function("int", "midi_capture_reap_exited"),
          function("void", "start_midi_capture"), function("void", "midi_capture_down")]

with tempfile.TemporaryDirectory(prefix="midi-owner-lifecycle-") as directory:
    directory = pathlib.Path(directory)
    fifo = directory / "ring"
    mock_file, library = directory / "mock.c", directory / "mock.so"
    helper_src, helper = directory / "helper.c", directory / "midi_tcp"
    test_src, test = directory / "test.c", directory / "test"
    os.mkfifo(fifo)
    mock_file.write_text(mock)
    helper_src.write_text(wrapper)
    test_src.write_text(prefix + "\n".join(pieces) + suffix)
    subprocess.run(["gcc", "-m32", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror",
                    str(mock_file), "-ldl", "-o", str(library)], check=True)
    subprocess.run(["gcc", "-m32", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-I", str(root / "source"),
                    str(helper_src), "-o", str(helper)], check=True)
    subprocess.run(["gcc", "-m32", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(test_src), "-o", str(test)], check=True)
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    env = dict(os.environ, LD_PRELOAD=str(library), MIDI_TEST_FIFO=str(fifo),
               MIDI_TEST_PORT=str(port), MIDI_TEST_BINARY=str(helper))
    subprocess.run([str(test)], env=env, check=True, timeout=15)
