#!/usr/bin/env python3
"""Exercise the actual module init/exit control flow with mocked kernel APIs."""
import pathlib
import subprocess
import tempfile

source = pathlib.Path(__file__).with_name("midi_batch_observer.c").read_text()


def definition(name):
    start = source.index(name)
    opening = source.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
        end += 1
    return source[start:end]


init = definition("static int __init mbo_init(void)")
exit_ = definition("static void __exit mbo_exit(void)")
harness = r"""
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define __init
#define __exit
#define EINVAL 22
#define ENOMEM 12
static int ring_kb = 4;
static int allocation_attempt, fail_allocation, allocated;
static int proc_attempt, fail_proc, proc_count;
struct mbo_ring { unsigned char *buf; };
static struct mbo_ring rings[2];
static int read_lock[2];
static const int stream_fops, stats_fops;
static void *vmalloc(unsigned n)
{
    void *p;
    if (++allocation_attempt == fail_allocation) return NULL;
    p = malloc(n); assert(p); allocated++; return p;
}
static void vfree(void *p) { assert(p); free(p); allocated--; }
static void mbo_ring_init(struct mbo_ring *r, unsigned char *p, unsigned n, unsigned k)
{ (void)n; (void)k; r->buf = p; }
static void mutex_init(int *p) { *p = 0; }
static int mkproc(const char *n, const int *f, void *d, int mode)
{
    (void)n; (void)f; (void)d; (void)mode;
    if (++proc_attempt == fail_proc) return -ENOMEM;
    proc_count++; return 0;
}
static void remove_proc_entry(const char *n, void *parent)
{ (void)n; (void)parent; assert(proc_count > 0); proc_count--; }
""" + init + "\n" + exit_ + r"""
static void reset(void)
{
    allocation_attempt = fail_allocation = allocated = 0;
    proc_attempt = fail_proc = proc_count = 0;
}
int main(void)
{
    int i;
    reset(); ring_kb = 3; assert(mbo_init() == -EINVAL);
    assert(!allocated && !proc_count);
    ring_kb = 4;
    for (i = 1; i <= 2; i++) {
        reset(); fail_allocation = i;
        assert(mbo_init() == -ENOMEM);
        assert(!allocated && !proc_count);
    }
    for (i = 1; i <= 3; i++) {
        reset(); fail_proc = i;
        assert(mbo_init() == -ENOMEM);
        assert(!allocated && !proc_count);
    }
    reset(); assert(mbo_init() == 0);
    assert(allocated == 2 && proc_count == 3);
    mbo_exit(); assert(!allocated && !proc_count);
    puts("module lifecycle control flow PASS");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="mbo-lifecycle-") as directory:
    directory = pathlib.Path(directory)
    test = directory / "test.c"
    test.write_text(harness)
    executable = directory / "test"
    subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(test), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
