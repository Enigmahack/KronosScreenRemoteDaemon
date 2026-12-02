/*
 * midi_batch_observer - diagnostic prototype; not qualified for capture.
 *
 * Exports ScreenRemoteObserveMidiOutput / ScreenRemoteObserveRealtimeMidiOutput,
 * intended to replace OA's two undefined imports of KorgUsbMidiOutput /
 * KorgUsbRealtimeMidiOutput in a *disposable* OA copy (objcopy --redefine-sym;
 * see docs/MIDI_CAPTURE_CONTEXT.md). Each wrapper copies the batch into a
 * preallocated ring and forwards the original call exactly once, always, even
 * when capture drops. No allocation, logging, or waiting in the wrappers.
 *
 * Consumers: exclusive-open read-only /proc/midi_batch_observer_regular and
 * _realtime (record stream, see mbo_ring.h), and /proc/midi_batch_observer_stats.
 * Never unload while OA imports this module (module refcount should prevent it).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/seq_file.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <asm/system.h>
#include <asm/atomic.h>

#define MBO_WMB() smp_wmb()
#define MBO_RMB() smp_rmb()
#define MBO_MB() smp_mb()
#define MBO_CAS(p, o, n) cmpxchg((p), (o), (n))
#define MBO_COUNTER_TYPE atomic_t
#define MBO_COUNTER_INIT(p) atomic_set((p), 0)
#define MBO_COUNTER_INC_RETURN(p) ((unsigned int)atomic_inc_return(p))
#define MBO_COUNTER_READ(p) ((unsigned int)atomic_read(p))
#define MBO_COUNTER_MARK(p) atomic_set((p), 1)
#define MBO_MEMCPY memcpy
#include "mbo_ring.h"

static int ring_kb = 256;
module_param(ring_kb, int, 0444);
MODULE_PARM_DESC(ring_kb, "Capture ring size per kind in KiB (power of two)");

/* Original driver exports; regparm(3): EAX port, EDX buffer, ECX count. */
extern void KorgUsbMidiOutput(int port, const unsigned char *buf, int count)
	__attribute__((regparm(3)));
extern void KorgUsbRealtimeMidiOutput(int port, const unsigned char *buf, int count)
	__attribute__((regparm(3)));

static struct mbo_ring rings[2];
static atomic_t open_flag[2];
static struct mutex read_lock[2];
static DEFINE_MUTEX(control_lock);
enum { CAP_IDLE, CAP_ACTIVE, CAP_STOPPING, CAP_DONE };
static atomic_t capture_state = ATOMIC_INIT(CAP_IDLE);
static atomic_t capture_active = ATOMIC_INIT(0);

static void capture_batch(int kind, int port, const unsigned char *buf, int count)
{
	if (count <= 0 || atomic_read(&capture_state) != CAP_ACTIVE)
		return;
	atomic_inc(&capture_active);
	smp_mb();
	if (atomic_read(&capture_state) == CAP_ACTIVE)
		mbo_ring_push(&rings[kind], port, buf, count);
	smp_mb();
	atomic_dec(&capture_active);
}

void __attribute__((regparm(3)))
ScreenRemoteObserveMidiOutput(int port, const unsigned char *buf, int count)
{
	capture_batch(0, port, buf, count);
	KorgUsbMidiOutput(port, buf, count);
}
EXPORT_SYMBOL(ScreenRemoteObserveMidiOutput);

void __attribute__((regparm(3)))
ScreenRemoteObserveRealtimeMidiOutput(int port, const unsigned char *buf, int count)
{
	capture_batch(1, port, buf, count);
	KorgUsbRealtimeMidiOutput(port, buf, count);
}
EXPORT_SYMBOL(ScreenRemoteObserveRealtimeMidiOutput);

static int stream_open(struct inode *inode, struct file *f)
{
	int k = (int)(long)PDE(inode)->data;

	if (atomic_cmpxchg(&open_flag[k], 0, 1) != 0)
		return -EBUSY;
	f->private_data = (void *)(long)k;
	return 0;
}

static int stream_release(struct inode *inode, struct file *f)
{
	atomic_set(&open_flag[(int)(long)f->private_data], 0);
	return 0;
}

/* Non-blocking: returns 0 (EOF) when empty; poll by re-reading. */
static ssize_t stream_read(struct file *f, char __user *ubuf, size_t n, loff_t *pos)
{
	struct mbo_ring *r = &rings[(int)(long)f->private_data];
	unsigned char tmp[512];
	size_t done = 0;
	int k = (int)(long)f->private_data;
	unsigned int got = 0;

	if (mutex_lock_interruptible(&read_lock[k]))
		return -ERESTARTSYS;
	while (done < n) {
		unsigned int want = n - done < sizeof tmp ? n - done : sizeof tmp;
		unsigned int copied;

		got = mbo_ring_peek(r, tmp, want);
		if (!got)
			break;
		copied = got - copy_to_user(ubuf + done, tmp, got);
		mbo_ring_consume(r, copied);
		done += copied;
		if (copied != got)
			break;
	}
	mutex_unlock(&read_lock[k]);
	if (done)
		return done;
	return n && got ? -EFAULT : 0;
}

static const struct file_operations stream_fops = {
	.owner = THIS_MODULE, .open = stream_open, .read = stream_read,
	.release = stream_release,
};

static int stats_show(struct seq_file *s, void *v)
{
	int k, state = atomic_read(&capture_state);

	smp_rmb();
	seq_printf(s, "state=%d active=%d\n",
		   state, atomic_read(&capture_active));
	for (k = 0; k < 2; k++)
		seq_printf(s, "%s calls=%u drops=%u contended=%u trunc=%u wrap=%u used=%u/%u\n",
			   k ? "realtime" : "regular", rings[k].total_calls,
			   rings[k].total_drops, MBO_COUNTER_READ(&rings[k].total_contended),
			   rings[k].total_trunc,
			   rings[k].counter_wrap || MBO_COUNTER_READ(&rings[k].contended_wrap),
			   rings[k].head - rings[k].tail,
			   rings[k].size);
	return 0;
}

static int stats_open(struct inode *i, struct file *f)
{
	return single_open(f, stats_show, NULL);
}

static ssize_t stats_write(struct file *f, const char __user *u, size_t n, loff_t *p)
{
	char c;
	int state, i, result = 0;

	if (!n)
		return 0;
	if (get_user(c, u))
		return -EFAULT;
	if (c != '0' && c != '1')
		return -EINVAL;
	if (mutex_lock_interruptible(&control_lock))
		return -ERESTARTSYS;
	state = atomic_read(&capture_state);
	if (c == '1') {
		if (state != CAP_IDLE)
			result = -EBUSY;
		else
			atomic_set(&capture_state, CAP_ACTIVE);
	} else if (state == CAP_IDLE) {
		result = -EINVAL;
	} else if (state != CAP_DONE) {
		atomic_set(&capture_state, CAP_STOPPING);
		/* Pair with the producer barrier after incrementing capture_active. */
		smp_mb();
		for (i = 0; i < 100 && atomic_read(&capture_active); i++)
			msleep(1);
		if (atomic_read(&capture_active))
			result = -ETIMEDOUT;
		else {
			smp_mb();
			atomic_set(&capture_state, CAP_DONE);
		}
	}
	mutex_unlock(&control_lock);
	if (result)
		return result;
	return n;
}

static const struct file_operations stats_fops = {
	.owner = THIS_MODULE, .open = stats_open, .read = seq_read,
	.write = stats_write, .llseek = seq_lseek, .release = single_release,
};

static int mkproc(const char *name, const struct file_operations *fops, void *data, int mode)
{
	struct proc_dir_entry *e = create_proc_entry(name, mode, NULL);

	if (!e)
		return -ENOMEM;
	e->proc_fops = fops;
	e->data = data;
	return 0;
}

static int __init mbo_init(void)
{
	unsigned int size = (unsigned int)ring_kb * 1024, k;
	unsigned char *mem;

	if (ring_kb < 4 || ring_kb > 4096 || (size & (size - 1)))
		return -EINVAL;
	for (k = 0; k < 2; k++) {
		mem = vmalloc(size);
		if (!mem) {
			if (k) vfree(rings[0].buf);
			return -ENOMEM;
		}
		mbo_ring_init(&rings[k], mem, size, k);
		mutex_init(&read_lock[k]);
	}
	if (mkproc("midi_batch_observer_regular", &stream_fops, (void *)0, 0400))
		goto free_rings;
	if (mkproc("midi_batch_observer_realtime", &stream_fops, (void *)1, 0400))
		goto remove_regular;
	if (mkproc("midi_batch_observer_stats", &stats_fops, NULL, 0600))
		goto remove_realtime;
	return 0;

remove_realtime:
	remove_proc_entry("midi_batch_observer_realtime", NULL);
remove_regular:
	remove_proc_entry("midi_batch_observer_regular", NULL);
free_rings:
	vfree(rings[0].buf);
	vfree(rings[1].buf);
	return -ENOMEM;
}

static void __exit mbo_exit(void)
{
	remove_proc_entry("midi_batch_observer_regular", NULL);
	remove_proc_entry("midi_batch_observer_realtime", NULL);
	remove_proc_entry("midi_batch_observer_stats", NULL);
	vfree(rings[0].buf);
	vfree(rings[1].buf);
}

module_init(mbo_init);
module_exit(mbo_exit);
MODULE_LICENSE("GPL");
