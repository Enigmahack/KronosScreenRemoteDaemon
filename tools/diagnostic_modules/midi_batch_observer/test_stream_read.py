#!/usr/bin/env python3
"""Exercise the actual stream_read code with simulated copy_to_user failures."""
import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).parent
source = (root / "midi_batch_observer.c").read_text()
start = source.index("static ssize_t stream_read(")
opening = source.index("{", start)
depth, end = 1, opening + 1
while depth:
    if source[end] == "{":
        depth += 1
    elif source[end] == "}":
        depth -= 1
    end += 1
stream_read = source[start:end].replace("loff_t *pos", "long long *pos")
harness = r"""
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#define __user
#define ERESTARTSYS 512
#define MBO_WMB() __sync_synchronize()
#define MBO_RMB() __sync_synchronize()
#define MBO_MB() __sync_synchronize()
#define MBO_CAS(p, o, n) __sync_val_compare_and_swap((p), (o), (n))
#define MBO_COUNTER_TYPE unsigned int
#define MBO_COUNTER_INIT(p) (*(p) = 0)
#define MBO_COUNTER_INC_RETURN(p) __sync_add_and_fetch((p), 1)
#define MBO_COUNTER_READ(p) __sync_fetch_and_add((p), 0)
#define MBO_COUNTER_MARK(p) __sync_lock_test_and_set((p), 1)
#define MBO_MEMCPY memcpy
#include "mbo_ring.h"
struct file { void *private_data; };
static struct mbo_ring rings[2];
static pthread_mutex_t read_lock[2] = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER};
static unsigned int copy_limit;
static int mutex_lock_interruptible(pthread_mutex_t *m) { return pthread_mutex_lock(m); }
static void mutex_unlock(pthread_mutex_t *m) { assert(pthread_mutex_unlock(m) == 0); }
static unsigned int copy_to_user(void *out, const void *in, unsigned int n)
{
    unsigned copied = n < copy_limit ? n : copy_limit;
    memcpy(out, in, copied);
    return n - copied;
}
""" + stream_read + r"""
int main(void)
{
    unsigned char buf[64], input[] = {1, 2, 3}, expected[32], output[32];
    struct file file = {NULL};
    unsigned int length;
    mbo_ring_init(&rings[0], buf, sizeof(buf), 0);
    assert(mbo_ring_push(&rings[0], 1, input, sizeof(input)));
    length = mbo_ring_peek(&rings[0], expected, sizeof(expected));
    copy_limit = 0;
    assert(stream_read(&file, (char *)output, length, NULL) == -EFAULT);
    assert(rings[0].tail == 0);
    copy_limit = 7;
    assert(stream_read(&file, (char *)output, length, NULL) == 7);
    assert(rings[0].tail == 7);
    copy_limit = 100;
    assert(stream_read(&file, (char *)output + 7, length - 7, NULL) == length - 7);
    assert(memcmp(expected, output, length) == 0);
    assert(stream_read(&file, (char *)output, 1, NULL) == 0);
    puts("stream partial-copy PASS");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="mbo-read-") as directory:
    directory = pathlib.Path(directory)
    test = directory / "test.c"
    test.write_text(harness)
    executable = directory / "test"
    subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-pthread", "-I", str(root),
                    str(test), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
