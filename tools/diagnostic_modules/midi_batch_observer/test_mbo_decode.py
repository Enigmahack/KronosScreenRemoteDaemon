import contextlib
import io
import tempfile
import unittest
from pathlib import Path

import mbo_decode as decoder


def record(kind, port, seq, payload, flags=0, drops=0):
    return decoder.HDR.pack(decoder.MAGIC, kind, port, len(payload),
                            flags, drops, seq) + payload


def stats(calls=1, realtime=0, state=3, active=0, drops=0, contended=0,
          trunc=0, wrap=0, used=0):
    return (f"state={state} active={active}\n"
            f"regular calls={calls} drops={drops} contended={contended} "
            f"trunc={trunc} wrap={wrap} used={used}/4096\n"
            f"realtime calls={realtime} drops=0 contended=0 trunc=0 wrap=0 used=0/4096\n")


class ValidationTest(unittest.TestCase):
    def test_partial_record_fails(self):
        complete = record(0, 3, 1, b"\xf0\xf7")
        for data in (complete[:2], complete[:-1]):
            with self.subTest(data=data), self.assertRaises(ValueError):
                list(decoder.records(data))

    def test_final_stats_fail_closed(self):
        for values in ({"state": 1}, {"state": 2}, {"active": 1},
                       {"drops": 1}, {"contended": 1}, {"trunc": 1},
                       {"wrap": 1}, {"used": 1}):
            with self.subTest(values=values), self.assertRaises(ValueError):
                decoder.parse_stats(stats(**values))

    def test_invalid_or_inconsistent_records_fail(self):
        samples = (record(1, 0, 1, b"\xf0\xf7"),
                   record(0, 0, 2, b"\xf0\xf7"),
                   record(0, 0, 1, b"\xf0\xf7", flags=2),
                   record(0, 0, 1, b"\xf0\xf7", drops=1),
                   record(0, 0, 1, b""))
        for data in samples:
            with self.subTest(data=data), self.assertRaises(ValueError):
                decoder.analyze(data, 0, 1)
        with self.assertRaises(ValueError):
            decoder.analyze(record(0, 0, 1, b"\xf0\xf7"), 0, 2)

    def test_destination_separation(self):
        data = (record(0, 1, 1, b"\xf0\x01") +
                record(0, 2, 2, b"\xf0\x02\xf7") +
                record(0, 1, 3, b"\xf7"))
        ports = decoder.analyze(data, 0, 3)
        self.assertEqual(decoder.sysex_objects(ports[1]), [b"\xf0\x01\xf7"])
        self.assertEqual(decoder.sysex_objects(ports[2]), [b"\xf0\x02\xf7"])

    def run_capture(self, regular, final_stats, tcp=None, port=1):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "regular").write_bytes(regular)
            (root / "realtime").write_bytes(b"")
            (root / "stats").write_text(final_stats, encoding="ascii")
            args = [str(root / "regular"), str(root / "realtime"),
                    "--stats", str(root / "stats")]
            if tcp is not None:
                (root / "tcp").write_bytes(tcp)
                args += ["--port", str(port), "--tcp", str(root / "tcp")]
            with contextlib.redirect_stderr(io.StringIO()), contextlib.redirect_stdout(io.StringIO()):
                return decoder.main(args)

    def test_ordered_comparison_and_missing_port(self):
        a, b = b"\xf0\x01\xf7", b"\xf0\x02\xf7"
        data = record(0, 1, 1, a + b) + record(0, 2, 2, b)
        self.assertEqual(self.run_capture(data, stats(calls=2), a + b), 0)
        for tcp, port in ((b + a, 1), (a, 1), (a + b + a, 1), (a + b, 3)):
            with self.subTest(tcp=tcp, port=port):
                self.assertEqual(self.run_capture(data, stats(calls=2), tcp, port), 1)

    def test_empty_or_terminal_loss_invalid(self):
        self.assertEqual(self.run_capture(b"", stats(calls=0)), 1)
        data = record(0, 1, 1, b"\xf0\xf7")
        self.assertEqual(self.run_capture(data, stats(drops=1)), 1)
        self.assertEqual(self.run_capture(data, stats(contended=1)), 1)
        self.assertEqual(self.run_capture(data[:-1], stats()), 1)


if __name__ == "__main__":
    unittest.main()
