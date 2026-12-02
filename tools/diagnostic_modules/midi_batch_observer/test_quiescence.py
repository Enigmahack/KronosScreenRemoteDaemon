#!/usr/bin/env python3
"""Exercise the actual capture admission and stop code under controlled races."""
import pathlib
import subprocess
import tempfile

source = pathlib.Path(__file__).with_name("midi_batch_observer.c").read_text()


def definition(name):
    start = source.index(name)
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
        end += 1
    return source[start:end]


capture = definition("static void capture_batch(")
stop = definition("static ssize_t stats_write(").replace("loff_t *p", "long long *p")
harness = r"""
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/types.h>
#include <unistd.h>
#define __user
#define ERESTARTSYS 512
#define smp_mb() atomic_thread_fence(memory_order_seq_cst)
#define get_user(c, p) ((c) = *(p), 0)
typedef _Atomic int atomic_t;
enum { CAP_IDLE, CAP_ACTIVE, CAP_STOPPING, CAP_DONE };
static atomic_t capture_state, capture_active;
static atomic_t hold_push, push_entered, pause_inc, inc_entered, pushes, stop_done;
static pthread_mutex_t control_lock = PTHREAD_MUTEX_INITIALIZER;
struct file { int unused; };
struct mbo_ring { int unused; };
static struct mbo_ring rings[2];
static int atomic_read(atomic_t *v) { return atomic_load(v); }
static void atomic_set(atomic_t *v, int n) { atomic_store(v, n); }
static void atomic_inc(atomic_t *v)
{
    if (v == &capture_active && atomic_load(&pause_inc)) {
        atomic_store(&inc_entered, 1);
        while (atomic_load(&pause_inc)) usleep(100);
    }
    atomic_fetch_add(v, 1);
}
static void atomic_dec(atomic_t *v) { atomic_fetch_sub(v, 1); }
static int mutex_lock_interruptible(pthread_mutex_t *m) { return pthread_mutex_lock(m); }
static void mutex_unlock(pthread_mutex_t *m) { assert(pthread_mutex_unlock(m) == 0); }
static void msleep(int n) { usleep(n * 1000); }
static void mbo_ring_push(struct mbo_ring *r, int port, const unsigned char *buf, int n)
{
    (void)r; (void)port; (void)buf; (void)n;
    atomic_fetch_add(&pushes, 1);
    atomic_store(&push_entered, 1);
    while (atomic_load(&hold_push)) usleep(100);
}
""" + capture + "\n" + stop + r"""
static void wait_for(atomic_t *value, int expected)
{
    int i;
    for (i = 0; i < 10000 && atomic_load(value) != expected; i++) usleep(100);
    assert(atomic_load(value) == expected);
}
static void *producer(void *unused)
{
    unsigned char b = 1; (void)unused;
    capture_batch(0, 0, &b, 1); return NULL;
}
static void *stopper(void *unused)
{
    (void)unused;
    assert(stats_write(NULL, "0", 1, NULL) == 1);
    atomic_store(&stop_done, 1); return NULL;
}
static void reset(void)
{
    atomic_store(&capture_state, CAP_IDLE); atomic_store(&capture_active, 0);
    atomic_store(&hold_push, 0); atomic_store(&push_entered, 0);
    atomic_store(&pause_inc, 0); atomic_store(&inc_entered, 0);
    atomic_store(&pushes, 0); atomic_store(&stop_done, 0);
}
int main(void)
{
    pthread_t p, s;
    unsigned char b = 1;
    reset();
    assert(stats_write(NULL, "1", 1, NULL) == 1);
    atomic_store(&hold_push, 1);
    assert(pthread_create(&p, NULL, producer, NULL) == 0);
    wait_for(&push_entered, 1);
    assert(pthread_create(&s, NULL, stopper, NULL) == 0);
    wait_for(&capture_state, CAP_STOPPING);
    assert(!atomic_load(&stop_done));
    capture_batch(0, 0, &b, 1);
    assert(atomic_load(&pushes) == 1);
    atomic_store(&hold_push, 0);
    assert(pthread_join(p, NULL) == 0 && pthread_join(s, NULL) == 0);
    assert(atomic_load(&capture_state) == CAP_DONE);
    assert(stats_write(NULL, "1", 1, NULL) == -EBUSY);

    reset();
    assert(stats_write(NULL, "1", 1, NULL) == 1);
    atomic_store(&pause_inc, 1);
    assert(pthread_create(&p, NULL, producer, NULL) == 0);
    wait_for(&inc_entered, 1);
    assert(stats_write(NULL, "0", 1, NULL) == 1);
    assert(atomic_load(&capture_state) == CAP_DONE);
    atomic_store(&pause_inc, 0);
    assert(pthread_join(p, NULL) == 0);
    assert(!atomic_load(&pushes));

    reset();
    assert(stats_write(NULL, "1", 1, NULL) == 1);
    atomic_store(&capture_active, 1);
    assert(stats_write(NULL, "0", 1, NULL) == -ETIMEDOUT);
    assert(atomic_load(&capture_state) == CAP_STOPPING);
    atomic_store(&capture_active, 0);
    assert(stats_write(NULL, "0", 1, NULL) == 1);
    assert(atomic_load(&capture_state) == CAP_DONE);
    puts("capture quiescence PASS");
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="mbo-quiescence-") as directory:
    directory = pathlib.Path(directory)
    test = directory / "test.c"
    test.write_text(harness)
    executable = directory / "test"
    subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-pthread", str(test),
                    "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
