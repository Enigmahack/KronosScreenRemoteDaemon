#!/usr/bin/env python3
"""Replay the bridge drain and TCP parser with simulated independent OA queues."""
import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(__file__).resolve().parents[2]
bridge = (root / "midi_module" / "midi_bridge.c").read_text()
tcp = (root / "source" / "midi_tcp.c").read_text()


def function(source, name):
    start = source.index("static void " + name + "(")
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


parts = []
for marker in ("static const int chan_msg_len[", "static const int syscom_len[",
               "struct midi_parser {"):
    start = tcp.index(marker)
    parts.append(tcp[start:tcp.index("};", start) + 2])
parts += [function(tcp, "parser_init"), function(tcp, "parser_feed")]

prefix = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "midi_source_merge.h"
#define UNI_RING_SIZE 65536
#define UNI_RING_MASK (UNI_RING_SIZE - 1)
#define RC_WPOS 0x0c
#define RC_RCUR0 0x10
#define RC_RCOUNT 0x20
#define RC_MAXREADERS 4
#define DRAIN_EXTEND_MS 2000
#define SYSEX_BUF_SIZE 4096
#define SYSEX_FLUSH_AT 1024
""" + bridge[bridge.index("struct tapq {"):bridge.index("};", bridge.index("struct tapq {")) + 2] + r"""
static struct tapq taps[6];
static uint8_t uni_ring[UNI_RING_SIZE];
static uint32_t uni_wpos, uni_rpos, uni_overflow;
static int uni_tagged = 1, uni_fault;
static int fail_read;
static int tap_diag, diagnostic_reads, fail_diag;
static unsigned long drain_until, jiffies;
static unsigned long msecs_to_jiffies(unsigned long n) { return n; }
static int time_after(unsigned long a, unsigned long b) { return a > b; }
static int tap_read32(unsigned long addr, uint32_t *value) {
    memcpy(value, (void *)addr, 4); return 1;
}
static int tap_read8(unsigned long addr, uint8_t *value) {
    diagnostic_reads++;
    if (fail_diag) return 0;
    memcpy(value, (void *)addr, 1); return 1;
}
static int tap_readn(unsigned long addr, void *value, size_t n) {
    memcpy(value, (void *)addr, n); return 1;
}
static int probe_kernel_read(void *dst, const void *src, size_t n) {
    if (fail_read) return -1;
    memcpy(dst, src, n); return 0;
}
static int probe_kernel_write(void *dst, const void *src, size_t n) {
    memcpy(dst, src, n); return 0;
}
static int debug;
static FILE *output;
static void broadcast(const uint8_t *bytes, int n) {
    assert(fwrite(bytes, 1, (size_t)n, output) == (size_t)n);
}
"""
suffix = r"""
static struct midi_source_merge merge;
static struct midi_source_records records;
static struct midi_parser parser;
static uint8_t ctl[2][64], queue[2][8192];

static void diagnostic_sample(uint32_t wpos, uint32_t cursor, uint32_t native) {
    taps[0].cursor = cursor;
    memcpy(ctl[0] + RC_WPOS, &wpos, 4);
    memcpy(ctl[0] + RC_RCUR0 + 4, &native, 4);
    uni_wpos = uni_rpos = 0;
    tap_drain_one(&taps[0]);
    assert(!uni_fault);
}

static void emit(void *opaque, uint8_t byte) {
    parser_feed((struct midi_parser *)opaque, byte);
}
static void feed(unsigned source, const uint8_t *bytes, size_t length) {
    struct tapq *t = &taps[source];
    uint32_t wpos;
    size_t i;
    assert(length <= t->cap);
    memcpy(&wpos, ctl[source] + RC_WPOS, 4);
    for (i = 0; i < length; i++)
        queue[source][(wpos + i) & t->mask] = bytes[i];
    wpos += (uint32_t)length;
    memcpy(ctl[source] + RC_WPOS, &wpos, 4);
    tap_drain_one(t);
    assert(!uni_fault);
    while (uni_rpos != uni_wpos) {
        uint8_t byte = uni_ring[uni_rpos++ & UNI_RING_MASK];
        assert(midi_source_records_feed(&records, &merge, &byte, 1,
                                        emit, &parser) == 0);
    }
}
int main(int argc, char **argv) {
    FILE *input;
    uint8_t *data;
    size_t length, pos;
    int i;
    assert(argc == 3);
    input = fopen(argv[1], "rb");
    output = fopen(argv[2], "wb");
    assert(input && output);
    assert(fseek(input, 0, SEEK_END) == 0);
    length = (size_t)ftell(input);
    assert(length > 1700);
    rewind(input);
    data = malloc(length);
    assert(data && fread(data, 1, length, input) == length);
    for (i = 0; i < 2; i++) {
        taps[i].ringctl = (unsigned long)ctl[i];
        taps[i].buf = (unsigned long)queue[i];
        taps[i].cap = sizeof(queue[i]);
        taps[i].mask = sizeof(queue[i]) - 1;
        taps[i].reader_idx = 0;
    }
    midi_source_merge_init(&merge);
    parser_init(&parser);
    uni_wpos = uni_rpos = UNI_RING_SIZE - 2;
    feed(0, data + 10, 1675);
    feed(1, data, 10);
    for (pos = 10 + 1675; pos < length;) {
        size_t n = length - pos;
        if (n > 4096) n = 4096;
        feed(0, data + pos, n);
        pos += n;
    }
    assert(!records.header_len && !records.remaining && !merge.sysex);
    assert(fclose(input) == 0 && fclose(output) == 0);

    uni_wpos = uni_rpos = 0;
    uni_fault = 0;
    taps[0].cursor = 0;
    {
        uint32_t wpos = sizeof(queue[0]) + 1;
        memcpy(ctl[0] + RC_WPOS, &wpos, 4);
        tap_drain_one(&taps[0]);
        assert(uni_fault);
    }

    uni_wpos = UNI_RING_SIZE;
    uni_rpos = 0;
    uni_fault = 0;
    taps[0].cursor = 0;
    {
        uint32_t wpos = 2;
        memcpy(ctl[0] + RC_WPOS, &wpos, 4);
        tap_drain_one(&taps[0]);
        assert(uni_fault && uni_overflow == 2 && taps[0].cursor == 2);
    }

    uni_wpos = uni_rpos = 0;
    uni_fault = 0;
    taps[0].cursor = 0;
    fail_read = 1;
    {
        uint32_t wpos = 2;
        memcpy(ctl[0] + RC_WPOS, &wpos, 4);
        tap_drain_one(&taps[0]);
        assert(uni_fault && uni_wpos == 0);
    }
    fail_read = uni_fault = 0;
    memset(&taps[0], 0, sizeof(taps[0]));
    taps[0].ringctl = (unsigned long)ctl[0];
    taps[0].buf = (unsigned long)queue[0];
    taps[0].cap = 1024;
    taps[0].mask = 1023;
    ctl[0][RC_RCOUNT] = 2;
    diagnostic_sample(512, 0, 512);
    assert(!taps[0].diag_samples && !diagnostic_reads);
    tap_diag = 1;
    diagnostic_sample(512, 512, 512);
    assert(!taps[0].diag_samples && !diagnostic_reads); /* idle stays cheap */
    diagnostic_sample(1024, 0, 1024); /* tap holds full queue */
    assert(taps[0].diag_peak == 1024 && taps[0].diag_full == 1);
    assert(taps[0].diag_tap_worst == 1 && !taps[0].diag_native_peak);
    diagnostic_sample(2048, 2000, 1024); /* native reader holds full queue */
    assert(taps[0].diag_native_peak == 1024 && taps[0].diag_native_full == 1);
    assert(taps[0].diag_native_worst == 1);
    diagnostic_sample(4096, 4000, 4000);
    assert(taps[0].diag_tied == 1 && taps[0].diag_samples == 3);
    diagnostic_sample(32, UINT32_MAX - 31, UINT32_MAX - 15);
    assert(taps[0].diag_samples == 4 && !taps[0].diag_invalid); /* wrap */
    fail_diag = 1;
    diagnostic_sample(128, 64, 128); /* diagnostics must not break capture */
    assert(taps[0].diag_invalid == 1 && taps[0].cursor == 128);
    fail_diag = 0;
    diagnostic_sample(256, 128, 257); /* stale/reset native cursor */
    assert(taps[0].diag_invalid == 2 && taps[0].diag_native_peak == 1024);
    ctl[0][RC_RCOUNT] = 5; /* never probe past the native reader array */
    diagnostic_sample(512, 256, 512);
    assert(taps[0].diag_invalid == 3);
    tap_diag = 0;
    diagnostic_sample(768, 512, 768);
    assert(taps[0].diag_samples == 7); /* disabling preserves counters */
    free(data);
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="midi-source-replay-") as directory:
    directory = pathlib.Path(directory)
    code = directory / "replay.c"
    executable = directory / "replay"
    code.write_text(prefix + function(bridge, "tap_drain_one") +
                    "\n".join(parts) + suffix)
    subprocess.run(["gcc", "-m32", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "source"), str(code), "-o", str(executable)],
                   check=True)
    if len(sys.argv) > 1:
        reference = pathlib.Path(sys.argv[1]).read_bytes()
    else:
        reference = (bytes.fromhex("f0 42 30 68 33 00 06 00 3b f7") +
                     bytes([0xf0]) + bytes([0x42]) * 8935 + bytes([0xf7]))
    assert reference[:10] == bytes.fromhex("f0 42 30 68 33 00 06 00 3b f7")
    input_file, output_file = directory / "input", directory / "output"
    input_file.write_bytes(reference)
    subprocess.run([str(executable), str(input_file), str(output_file)], check=True)
    assert output_file.read_bytes() == reference[10:8947] + reference[:10] + reference[8947:]
    print("bridge-to-TCP source replay PASS")
