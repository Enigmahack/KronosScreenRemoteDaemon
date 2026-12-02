/* Userspace test of mbo_ring.h: gcc -O2 -pthread mbo_test.c -o mbo_test */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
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

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static unsigned rd16(const unsigned char *p) { return p[0] | p[1] << 8; }
static unsigned rd32(const unsigned char *p) { return rd16(p) | (unsigned)rd16(p + 2) << 16; }

static unsigned mbo_ring_read(struct mbo_ring *r, unsigned char *out, unsigned max)
{
	unsigned n = mbo_ring_peek(r, out, max);
	mbo_ring_consume(r, n);
	return n;
}

static void test_peek_does_not_consume(void)
{
	unsigned char buf[64], out[32], data[] = {1, 2, 3};
	struct mbo_ring r;

	mbo_ring_init(&r, buf, sizeof buf, 0);
	CHECK(mbo_ring_push(&r, 1, data, sizeof data));
	CHECK(mbo_ring_peek(&r, out, sizeof out) == MBO_HDR_SIZE + sizeof data);
	CHECK(mbo_ring_peek(&r, out, sizeof out) == MBO_HDR_SIZE + sizeof data);
	mbo_ring_consume(&r, 7);
	CHECK(mbo_ring_peek(&r, out, sizeof out) == MBO_HDR_SIZE + sizeof data - 7);
}

static void test_counter_wrap_and_ports(void)
{
	unsigned char buf[64], out[64], first[] = {0xf0, 1}, second[] = {2, 0xf7};
	struct mbo_ring r;
	unsigned n;

	mbo_ring_init(&r, buf, sizeof buf, 0);
	r.head = r.tail = ~0u - 10;
	CHECK(mbo_ring_push(&r, -1, first, sizeof first));
	CHECK(mbo_ring_push(&r, 2, second, sizeof second));
	n = mbo_ring_read(&r, out, sizeof out);
	CHECK(n == 2 * (MBO_HDR_SIZE + 2));
	CHECK((signed char)out[3] == -1 && rd32(out + 12) == 1);
	CHECK(memcmp(out + MBO_HDR_SIZE, first, sizeof first) == 0);
	CHECK((signed char)out[MBO_HDR_SIZE + 2 + 3] == 2);
	CHECK(rd32(out + MBO_HDR_SIZE + 2 + 12) == 2);
	CHECK(memcmp(out + 2 * MBO_HDR_SIZE + 2, second, sizeof second) == 0);
	CHECK(r.head == r.tail);
}

static void test_wrap_and_overflow(void)
{
	static unsigned char buf[256];
	struct mbo_ring r;
	unsigned char data[40], out[512];
	unsigned n, stored = 0, i;

	mbo_ring_init(&r, buf, sizeof buf, 0);
	for (i = 0; i < sizeof data; i++) data[i] = i;
	for (i = 0; i < 10; i++) stored += mbo_ring_push(&r, -1, data, sizeof data);
	CHECK(stored == 4);                 /* 4 * 56 = 224 fit, rest dropped */
	CHECK(r.total_drops == 6 && r.seq == 10);
	n = mbo_ring_read(&r, out, sizeof out);
	CHECK(n == 4 * 56);
	CHECK(mbo_ring_push(&r, 3, data, 5) == 1);
	n = mbo_ring_read(&r, out, sizeof out);
	CHECK(n == MBO_HDR_SIZE + 5);
	CHECK(rd16(out) == MBO_MAGIC && (signed char)out[3] == 3);
	CHECK(rd32(out + 8) == 6 && rd32(out + 12) == 11);
	for (i = 0; i < 200; i++) {
		unsigned len = 1 + i % 37, j;
		for (j = 0; j < len; j++) data[j] = i + j;
		CHECK(mbo_ring_push(&r, 0, data, len));
		n = mbo_ring_read(&r, out, sizeof out);
		CHECK(n == MBO_HDR_SIZE + len && rd16(out + 4) == len);
		CHECK(memcmp(out + MBO_HDR_SIZE, data, len) == 0);
	}
}

static void test_truncate(void)
{
	static unsigned char buf[8192], big[2000], out[8192];
	struct mbo_ring r;
	mbo_ring_init(&r, buf, sizeof buf, 1);
	CHECK(mbo_ring_push(&r, 0, big, sizeof big));
	CHECK(mbo_ring_read(&r, out, sizeof out) == MBO_HDR_SIZE + MBO_MAX_PAYLOAD);
	CHECK(rd16(out + 6) == MBO_F_TRUNC && r.total_trunc == 1);
}

#define N 200000
static struct mbo_ring g;
static unsigned char gbuf[1 << 12];
static volatile int producer_done;

static void *contending_producer(void *unused)
{
	unsigned i;
	unsigned char data = 1;
	(void)unused;
	for (i = 0; i < 10000; i++)
		CHECK(!mbo_ring_push(&g, 0, &data, 1));
	return NULL;
}

static void test_overlap_count(void)
{
	pthread_t threads[4];
	unsigned i;

	mbo_ring_init(&g, gbuf, sizeof gbuf, 0);
	g.busy = 1;
	for (i = 0; i < 4; i++)
		CHECK(pthread_create(&threads[i], NULL, contending_producer, NULL) == 0);
	for (i = 0; i < 4; i++)
		CHECK(pthread_join(threads[i], NULL) == 0);
	CHECK(MBO_COUNTER_READ(&g.total_contended) == 40000);
	g.busy = 0;
	g.total_calls = ~0u;
	CHECK(mbo_ring_push(&g, 0, gbuf, 1));
	CHECK(g.counter_wrap == 1);
	g.busy = 1;
	g.total_contended = ~0u;
	CHECK(!mbo_ring_push(&g, 0, gbuf, 1));
	CHECK(MBO_COUNTER_READ(&g.contended_wrap) == 1);
	g.busy = 0;
}

static void *producer(void *a)
{
	unsigned i; unsigned char d[8];
	(void)a;
	for (i = 0; i < N; i++) {
		unsigned v = i + 1;
		memcpy(d, &v, 4); memcpy(d + 4, &v, 4);
		mbo_ring_push(&g, 0, d, 8);
	}
	producer_done = 1;
	return NULL;
}

/* Consumer must see intact, in-order records; loss only as reported drops. */
static void test_concurrent(void)
{
	pthread_t t; unsigned char chunk[512], acc[2048];
	unsigned have = 0, n, last_seq = 0, seen = 0;

	mbo_ring_init(&g, gbuf, sizeof gbuf, 0);
	pthread_create(&t, NULL, producer, NULL);
	for (;;) {
		int fin = producer_done;
		n = mbo_ring_read(&g, chunk, sizeof chunk);
		CHECK(have + n <= sizeof acc);
		memcpy(acc + have, chunk, n); have += n;
		while (have >= MBO_HDR_SIZE) {
			unsigned len = rd16(acc + 4), tot = MBO_HDR_SIZE + len, seq, v;
			if (have < tot) break;
			CHECK(rd16(acc) == MBO_MAGIC && len == 8);
			seq = rd32(acc + 12);
			CHECK(seq - last_seq - 1 == rd32(acc + 8));
			memcpy(&v, acc + MBO_HDR_SIZE, 4);
			CHECK(v == seq);
			last_seq = seq; seen++;
			memmove(acc, acc + tot, have - tot); have -= tot;
		}
		if (fin && n == 0 && have == 0) break;
	}
	pthread_join(t, NULL);
	CHECK(seen + g.total_drops == N);
	printf("concurrent: stored=%u dropped=%u\n", seen, g.total_drops);
}

int main(void)
{
	test_wrap_and_overflow();
	test_truncate();
	test_peek_does_not_consume();
	test_counter_wrap_and_ports();
	test_overlap_count();
	test_concurrent();
	puts("ALL PASS");
	return 0;
}
