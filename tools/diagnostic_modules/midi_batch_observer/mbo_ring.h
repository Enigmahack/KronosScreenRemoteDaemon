/* Portable SPSC record ring for the MIDI batch-handoff observer.
 * No allocation, no blocking: a full ring or contended producer drops the
 * record. Ring-full drops appear in the next record; overlap drops are
 * reported separately by the atomic contention counter.
 * Platform glue (barriers, CAS, memcpy) is supplied by the includer:
 *   MBO_WMB() MBO_RMB() MBO_MB() MBO_CAS(ptr, old, new)
 *   MBO_COUNTER_TYPE MBO_COUNTER_INIT(p) MBO_COUNTER_INC_RETURN(p)
 *   MBO_COUNTER_READ(p) MBO_COUNTER_MARK(p) MBO_MEMCPY(d, s, n)
 */
#ifndef MBO_RING_H
#define MBO_RING_H

#define MBO_MAGIC       0xB0A7u
#define MBO_HDR_SIZE    16u
#define MBO_MAX_PAYLOAD 1024u   /* native staging rings are 1024 bytes */
#define MBO_F_TRUNC     0x0001u /* count exceeded MBO_MAX_PAYLOAD */

/* Serialised little endian, 16 bytes:
 *   u16 magic, u8 kind (0 regular, 1 realtime), s8 port, u16 len, u16 flags,
 *   u32 drops (calls dropped since previous stored record),
 *   u32 seq (per-ring call counter, includes dropped calls)
 */
struct mbo_ring {
	unsigned char *buf;
	unsigned int   size;            /* power of two */
	volatile unsigned int head;     /* producer-owned, monotonic */
	volatile unsigned int tail;     /* consumer-owned, monotonic */
	volatile int   busy;            /* producer CAS guard */
	unsigned int   kind;
	unsigned int   seq;             /* guarded by busy */
	unsigned int   pending_drops;   /* guarded by busy */
	volatile unsigned int total_calls;
	volatile unsigned int total_drops;      /* ring full */
	MBO_COUNTER_TYPE total_contended;       /* producer overlap */
	MBO_COUNTER_TYPE contended_wrap;
	volatile unsigned int total_trunc;
	unsigned int counter_wrap;             /* guarded by busy */
};

static void mbo_ring_init(struct mbo_ring *r, unsigned char *buf,
			  unsigned int size, unsigned int kind)
{
	r->buf = buf; r->size = size; r->kind = kind;
	r->head = r->tail = 0; r->busy = 0; r->seq = 0; r->pending_drops = 0;
	r->total_calls = r->total_drops = r->total_trunc = 0;
	MBO_COUNTER_INIT(&r->total_contended);
	MBO_COUNTER_INIT(&r->contended_wrap);
	r->counter_wrap = 0;
}

static void mbo_put_u16(struct mbo_ring *r, unsigned int pos, unsigned int v)
{
	r->buf[pos & (r->size - 1)] = v & 0xff;
	r->buf[(pos + 1) & (r->size - 1)] = (v >> 8) & 0xff;
}

static void mbo_put_u32(struct mbo_ring *r, unsigned int pos, unsigned int v)
{
	mbo_put_u16(r, pos, v & 0xffff);
	mbo_put_u16(r, pos + 2, v >> 16);
}

/* Never blocks. Returns 1 if stored, 0 if dropped. */
static int mbo_ring_push(struct mbo_ring *r, int port,
			 const unsigned char *data, unsigned int count)
{
	unsigned int len = count, flags = 0, need, pos, free_, i, first;

	if (MBO_CAS(&r->busy, 0, 1) != 0) {
		if (MBO_COUNTER_INC_RETURN(&r->total_contended) == 0)
			MBO_COUNTER_MARK(&r->contended_wrap);
		return 0;
	}
	r->total_calls++;
	if (!r->total_calls)
		r->counter_wrap = 1;
	r->seq++;
	if (len > MBO_MAX_PAYLOAD) {
		len = MBO_MAX_PAYLOAD; flags |= MBO_F_TRUNC; r->total_trunc++;
	}
	need = MBO_HDR_SIZE + len;
	free_ = r->size - (r->head - r->tail);
	MBO_MB();
	if (need > free_) {
		r->pending_drops++;
		r->total_drops++;
		MBO_WMB();
		r->busy = 0;
		return 0;
	}
	pos = r->head;
	mbo_put_u16(r, pos, MBO_MAGIC);
	r->buf[(pos + 2) & (r->size - 1)] = r->kind;
	r->buf[(pos + 3) & (r->size - 1)] = (unsigned char)port;
	mbo_put_u16(r, pos + 4, len);
	mbo_put_u16(r, pos + 6, flags);
	mbo_put_u32(r, pos + 8, r->pending_drops);
	mbo_put_u32(r, pos + 12, r->seq);
	pos += MBO_HDR_SIZE;
	first = r->size - (pos & (r->size - 1));
	if (first > len) first = len;
	MBO_MEMCPY(r->buf + (pos & (r->size - 1)), data, first);
	for (i = first; i < len; i++)
		r->buf[(pos + i) & (r->size - 1)] = data[i];
	r->pending_drops = 0;
	MBO_WMB();
	r->head = r->head + need;
	MBO_WMB();
	r->busy = 0;
	return 1;
}

/* Single consumer: do not advance tail until the destination accepted data. */
static unsigned int mbo_ring_peek(struct mbo_ring *r, unsigned char *out,
				  unsigned int max)
{
	unsigned int avail = r->head, n, i;

	MBO_RMB();
	avail -= r->tail;
	n = avail < max ? avail : max;
	for (i = 0; i < n; i++)
		out[i] = r->buf[(r->tail + i) & (r->size - 1)];
	return n;
}

static void mbo_ring_consume(struct mbo_ring *r, unsigned int n)
{
	MBO_MB();
	r->tail += n;
}

#endif
