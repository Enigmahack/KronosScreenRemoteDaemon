#!/usr/bin/env python3
"""Validate a completed, drained one-shot observer capture.

The stats file must be read after disarm reports state=3 and both rings are
drained. Capture files must contain every byte read from their respective rings.
A valid recording is not proof of USB-wire delivery or upstream completeness.
"""
import argparse
import collections
import pathlib
import struct
import sys

HDR = struct.Struct("<HBbHHII")
MAGIC = 0xB0A7
MAX_PAYLOAD = 1024
UINT32_MAX = (1 << 32) - 1


def records(data):
    pos = 0
    while pos < len(data):
        if len(data) - pos < HDR.size:
            raise ValueError(f"incomplete record header at {pos}")
        magic, kind, port, length, flags, drops, seq = HDR.unpack_from(data, pos)
        if magic != MAGIC:
            raise ValueError(f"bad magic at {pos}")
        if not 0 < length <= MAX_PAYLOAD:
            raise ValueError(f"invalid payload length at {pos}")
        if pos + HDR.size + length > len(data):
            raise ValueError(f"incomplete record payload at {pos}")
        yield kind, port, flags, drops, seq, data[pos + HDR.size:pos + HDR.size + length]
        pos += HDR.size + length


def _fields(text):
    fields = {}
    for token in text.split():
        key, sep, value = token.partition("=")
        if not sep or key in fields:
            raise ValueError(f"invalid stats field: {token}")
        fields[key] = value
    return fields


def _number(value):
    if not value.isascii() or not value.isdecimal():
        raise ValueError(f"invalid stats number: {value}")
    number = int(value)
    if number > UINT32_MAX:
        raise ValueError(f"stats number exceeds u32: {value}")
    return number


def parse_stats(text):
    lines = text.splitlines()
    if len(lines) != 3:
        raise ValueError("expected state and two ring statistics lines")
    state = _fields(lines[0])
    if set(state) != {"state", "active"}:
        raise ValueError("invalid state fields")
    if _number(state["state"]) != 3 or _number(state["active"]) != 0:
        raise ValueError("capture is not quiescent and finalized")
    result = {}
    for line in lines[1:]:
        kind, sep, rest = line.partition(" ")
        if not sep or kind not in ("regular", "realtime") or kind in result:
            raise ValueError("invalid or duplicate ring statistics")
        fields = _fields(rest)
        if set(fields) != {"calls", "drops", "contended", "trunc", "wrap", "used"}:
            raise ValueError(f"invalid {kind} statistics fields")
        used, sep, size = fields.pop("used").partition("/")
        if not sep:
            raise ValueError(f"invalid {kind} ring size")
        used, size = _number(used), _number(size)
        if size < 4096 or size > 4194304 or size & (size - 1) or used != 0:
            raise ValueError(f"{kind} ring is not drained or has invalid size")
        result[kind] = {key: _number(value) for key, value in fields.items()}
        for key in ("drops", "contended", "trunc", "wrap"):
            if result[kind][key]:
                raise ValueError(f"{kind} {key}={result[kind][key]}")
    if set(result) != {"regular", "realtime"}:
        raise ValueError("missing ring statistics")
    return result


def analyze(data, expected_kind, calls):
    per_port = collections.defaultdict(bytearray)
    count = 0
    for kind, port, flags, drops, seq, payload in records(data):
        count += 1
        if kind != expected_kind or flags or drops or seq != (count & UINT32_MAX):
            raise ValueError(f"invalid record kind, flags, loss or sequence at record {count}")
        per_port[port].extend(payload)
    if count != calls:
        raise ValueError(f"record count {count} does not match final calls {calls}")
    return per_port


def sysex_objects(stream):
    objects, current = [], None
    for offset, byte in enumerate(stream):
        if byte >= 0xF8:
            continue
        if byte == 0xF0:
            if current is not None:
                raise ValueError(f"nested SysEx at byte {offset}")
            current = bytearray([byte])
        elif byte == 0xF7:
            if current is None:
                raise ValueError(f"unexpected SysEx end at byte {offset}")
            current.append(byte)
            objects.append(bytes(current))
            current = None
        elif byte & 0x80:
            if current is not None:
                raise ValueError(f"status inside SysEx at byte {offset}")
        elif current is not None:
            current.append(byte)
    if current is not None:
        raise ValueError("unterminated SysEx")
    return objects


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("regular", type=pathlib.Path)
    parser.add_argument("realtime", type=pathlib.Path)
    parser.add_argument("--stats", required=True, type=pathlib.Path)
    parser.add_argument("--tcp", type=pathlib.Path)
    parser.add_argument("--port", type=int, help="observer destination for TCP comparison")
    args = parser.parse_args(argv)
    if (args.tcp is None) != (args.port is None):
        parser.error("--tcp and --port must be supplied together")
    try:
        stats = parse_stats(args.stats.read_text(encoding="ascii"))
        regular = analyze(args.regular.read_bytes(), 0, stats["regular"]["calls"])
        realtime = analyze(args.realtime.read_bytes(), 1, stats["realtime"]["calls"])
        if not regular:
            raise ValueError("empty regular capture")
        objects_by_port = {port: sysex_objects(data) for port, data in regular.items()}
        for kind, ports in (("regular", regular), ("realtime", realtime)):
            for port, data in sorted(ports.items()):
                print(f"{kind} port {port}: {len(data)} bytes")
        if args.tcp is not None:
            if args.port not in regular:
                raise ValueError(f"observer port {args.port} absent")
            observed = objects_by_port[args.port]
            tcp = sysex_objects(args.tcp.read_bytes())
            if not observed or not tcp:
                raise ValueError("no complete SysEx objects to compare")
            if observed != tcp:
                raise ValueError(f"ordered SysEx mismatch: observer={len(observed)} TCP={len(tcp)}")
            print(f"port {args.port}: {len(observed)} ordered SysEx objects match TCP")
        print("capture counters and framing valid; USB-wire delivery not verified")
        return 0
    except (OSError, UnicodeError, ValueError) as exc:
        print(f"INVALID: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
