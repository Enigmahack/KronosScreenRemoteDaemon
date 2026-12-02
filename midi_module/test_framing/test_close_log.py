#!/usr/bin/env python3
"""Exercise send-close diagnostics, rotation and log failures in the real helper."""
import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[2]
code = r"""
#define _LARGEFILE64_SOURCE
#include <assert.h>
#include <sys/socket.h>
#include <errno.h>
static int send_error;
static ssize_t test_send(int fd, const void *buf, size_t len, int flags) {
    (void)fd; (void)buf; (void)flags;
    if (send_error) { errno = send_error; return -1; }
    errno = EIO; /* stale errno must not be reported for a short send */
    return (ssize_t)len - 1;
}
#define send test_send
#define main midi_tcp_main
#include "midi_tcp.c"
#undef main
#undef send

static void attach(void) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int peer = socket(AF_INET, SOCK_STREAM, 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(listener, (struct sockaddr *)&addr, &len) == 0);
    assert(listen(listener, 1) == 0);
    assert(connect(peer, (struct sockaddr *)&addr, len) == 0);
    client_fds[0] = accept(listener, NULL, NULL);
    assert(client_fds[0] >= 0);
    client_fds[1] = -1;
    num_clients = 1;
    close(peer);
    close(listener);
}

static void send_failure(int error) {
    const uint8_t payload[] = {0xf0, 1, 0xf7};
    send_error = error;
    attach();
    broadcast(payload, sizeof(payload));
    assert(client_fds[0] == -1 && num_clients == 0);
}

int main(int argc, char **argv) {
    char content[4096], backup[4096];
    FILE *f;
    int n, fd;
    struct stat st;
    assert(argc == 2);
    close_log_path = argv[1];
    send_failure(EAGAIN);
    send_failure(EPIPE);
    send_failure(0);
    f = fopen(close_log_path, "r");
    assert(f);
    n = (int)fread(content, 1, sizeof(content) - 1, f);
    content[n] = 0;
    fclose(f);
    assert(strstr(content, "reason=send_error requested=3 result=-1 errno=11"));
    assert(strstr(content, "reason=send_error requested=3 result=-1 errno=32"));
    assert(strstr(content, "reason=send_short requested=3 result=2 errno=0"));
    assert(strstr(content, "peer=127.0.0.1:"));
    assert(!strstr(content, "outq=-1") && !strstr(content, "sndbuf=-1"));
    assert(strstr(content, "mono=") && strstr(content, "pid="));
    assert(stat(close_log_path, &st) == 0 && (st.st_mode & 0777) == 0600);

    fd = open(close_log_path, O_WRONLY);
    assert(fd >= 0 && ftruncate(fd, CLOSE_LOG_LIMIT) == 0);
    close(fd);
    send_failure(EAGAIN);
    snprintf(backup, sizeof(backup), "%s.1", close_log_path);
    assert(stat(backup, &st) == 0 && st.st_size == CLOSE_LOG_LIMIT);
    assert(stat(close_log_path, &st) == 0 && st.st_size < 384);

    assert(unlink(close_log_path) == 0);
    assert(symlink(backup, close_log_path) == 0);
    send_failure(EAGAIN); /* no symlink following */
    assert(stat(backup, &st) == 0 && st.st_size == CLOSE_LOG_LIMIT);
    assert(unlink(close_log_path) == 0);
    assert(mkfifo(close_log_path, 0600) == 0);
    send_failure(EAGAIN); /* no blocking on FIFO with no reader */
    assert(unlink(close_log_path) == 0);
    close_log_path = "";
    send_failure(EAGAIN);
    close_log_path = "/nonexistent-midi-log-directory/close.log";
    send_failure(EAGAIN);
    puts("send close reasons, bounded rotation and log failure isolation PASS");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="midi-close-log-") as directory:
    directory = pathlib.Path(directory)
    test, binary = directory / "test.c", directory / "test"
    test.write_text(code)
    subprocess.run(["gcc", "-m32", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-I", str(root / "source"),
                    str(test), "-o", str(binary)], check=True)
    subprocess.run([str(binary), str(directory / "close.log")], check=True, timeout=10)
