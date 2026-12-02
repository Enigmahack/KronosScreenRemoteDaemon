#!/usr/bin/env python3
"""MIDI admission, stream-owner changes and internal capture over real sockets."""
import ast
import os
import pathlib
import socket
import subprocess
import tempfile
import time

root = pathlib.Path(__file__).resolve().parents[2]
test_source = pathlib.Path(__file__).with_name("test_tcp_integration.py").read_text()
mock = next(ast.literal_eval(node.value) for node in ast.parse(test_source).body
            if isinstance(node, ast.Assign) and any(
                isinstance(target, ast.Name) and target.id == "mock" for target in node.targets))


def connect(port, source):
    sock = socket.socket()
    sock.settimeout(3)
    sock.bind((source, 0))
    sock.connect(("127.0.0.1", port))
    return sock


def closed(sock):
    try:
        assert sock.recv(1) == b"", "connection should be rejected or revoked"
    except ConnectionResetError:
        pass
    finally:
        sock.close()


def exact(sock, payload):
    received = b""
    while len(received) < len(payload):
        data = sock.recv(len(payload) - len(received))
        assert data, "accepted client unexpectedly closed"
        received += data
    assert received == payload


def emit(fd, payload):
    os.write(fd, bytes((0, len(payload) & 255, len(payload) >> 8)) + payload)


with tempfile.TemporaryDirectory(prefix="midi-single-client-") as directory:
    directory = pathlib.Path(directory)
    fifo, mock_file = directory / "ring", directory / "mock.c"
    library, binary = directory / "mock.so", directory / "midi_tcp"
    os.mkfifo(fifo)
    mock_file.write_text(mock)
    subprocess.run(["gcc", "-m32", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror",
                    str(mock_file), "-ldl", "-o", str(library)], check=True)
    subprocess.run(["gcc", "-m32", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", str(root / "source" / "midi_tcp.c"),
                    "-o", str(binary)], check=True)
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    owner_r, owner_w = os.pipe()
    os.write(owner_w, b"\x00" * 4)
    env = dict(os.environ, LD_PRELOAD=str(library), MIDI_TEST_FIFO=str(fifo))
    log = directory / "close.log"
    process = subprocess.Popen([str(binary), "-s", "-p", str(port), "-o", str(owner_r),
                                "-l", str(log)],
                               env=env, pass_fds=(owner_r,), stdout=subprocess.DEVNULL,
                               stderr=subprocess.PIPE)
    os.close(owner_r)
    writer = None
    sockets = []
    try:
        for _ in range(100):
            try:
                external = connect(port, "127.0.0.2")
                sockets.append(external)
                break
            except OSError:
                assert process.poll() is None, process.stderr.read().decode()
                time.sleep(0.02)
        else:
            raise AssertionError("midi_tcp did not listen")
        internal = connect(port, "127.0.0.1")
        sockets.append(internal)
        writer = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
        time.sleep(0.05)

        closed(connect(port, "127.0.0.2"))
        closed(connect(port, "127.0.0.3"))
        closed(connect(port, "127.0.0.1"))
        payload = b"\xf0\x01\xf7"
        emit(writer, payload)
        exact(external, payload)
        exact(internal, payload)

        os.write(owner_w, socket.inet_aton("127.0.0.3") + socket.inet_aton("127.0.0.2"))
        closed(external)
        external = connect(port, "127.0.0.2")
        sockets.append(external)
        time.sleep(0.05)
        emit(writer, payload)
        exact(external, payload)
        exact(internal, payload)

        os.write(owner_w, socket.inet_aton("127.0.0.3"))
        closed(external)
        closed(connect(port, "127.0.0.2"))
        replacement = connect(port, "127.0.0.3")
        sockets.append(replacement)
        time.sleep(0.05)
        emit(writer, payload)
        exact(replacement, payload)
        exact(internal, payload)

        os.write(owner_w, socket.inet_aton("127.0.0.2"))
        closed(replacement)
        replacement = connect(port, "127.0.0.2")
        sockets.append(replacement)
        time.sleep(0.05)
        emit(writer, payload)
        exact(replacement, payload)
        exact(internal, payload)

        os.write(owner_w, b"\x00" * 4)
        replacement.close()
        time.sleep(0.1)
        standalone = connect(port, "127.0.0.3")
        sockets.append(standalone)
        time.sleep(0.05)
        emit(writer, payload)
        exact(standalone, payload)
        exact(internal, payload)
        os.close(owner_w)
        owner_w = -1
        closed(standalone)
        closed(internal)
        assert process.wait(timeout=3) == 0, "helper must stop if its owner pipe closes"
        entries = log.read_text()
        for reason in ("reject_occupied", "reject_owner", "owner_revoke",
                       "recv_eof", "owner_pipe_invalid"):
            assert f"reason={reason}" in entries, entries
        assert "peer=127.0.0.2:" in entries and "sndbuf=" in entries and "outq=" in entries
        print("single MIDI client, internal capture and ownership transitions PASS")
    finally:
        for sock in sockets:
            sock.close()
        if writer is not None:
            os.close(writer)
        if owner_w >= 0:
            os.close(owner_w)
        if process.poll() is None:
            process.terminate()
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        if process.returncode not in (0, -15):
            raise RuntimeError(process.stderr.read().decode())
