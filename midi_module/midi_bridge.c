/*
 * midi_bridge.ko - MIDI injection + output capture for Korg Kronos
 *
 * Successor to midi_inject.ko. Same two /proc surfaces, but MIDI-OUT capture no
 * longer patches OA .text:
 *
 *   /proc/.midi_in    - write raw MIDI bytes to inject into OA.ko MIDI IN
 *   /proc/.midi_ring  - read the Kronos MIDI OUT stream (notes, CC, bend, SysEx)
 *   /proc/.midi_ring_sources - source-tagged MIDI OUT records for midi_tcp
 *   /proc/.midi_ports - diagnostic: out-queue tap state
 *
 * MIDI IN (unchanged from midi_inject): resolve sMidiInPorts via the byte pattern
 * in RegisterMidiInPort, then call the real MidiInPortGeneric7Receive on the active
 * port object. No .text patch.
 *
 * MIDI OUT (new, hook-free): each CSTGMidiOutPort transmits the merge of several
 * lock-free multi-reader ring queues (CSTGMidiQueue); a reader is claimed by an
 * atomic increment of the reader-count byte at ringCtl+0x20 (OA's AllocReader).
 * Instead of trampoline-hooking CSTGMidiOutPort::ReadNextMessage, we claim our OWN
 * spare reader slots on OA's source queues and drain them. We tap generically: the
 * SHARED performance queues (notes/CC/PC/combi SysEx - identical across out-ports,
 * tapped once) plus EVERY out-port's per-port queue, where bulk data dumps route
 * per destination (USB ~1 MB/s, DIN ~3.6 KB/s). This gives one destination-agnostic
 * stream: performance appears once (per-port queues don't echo it - verified) and a
 * dump to ANY destination is captured. q0 (active-sensing) is excluded.
 *
 * The tap checks native reader-slot capacity before claiming a queue. Its
 * existing reader lifetime and OA teardown restrictions remain unchanged.
 *
 * The drain runs when /proc/.midi_ring is READ (in the reader's process context),
 * not on a timer or the shared workqueue and with no console output - a read-only
 * predecessor diagnostic froze the front panel by doing exactly those things.
 *
 * Flow control: an added reader participates in the ring's drop-on-full free-space
 * calc, so a slow consumer could otherwise throttle OA's real DIN/USB output. The
 * drain is therefore best-effort: if we fall behind, we skip our cursor forward
 * rather than hold it back, dropping our copy instead of stalling OA.
 *
 * Module params:
 *   receive_fn=0x...   MidiInPortGeneric7Receive (MIDI IN injection)
 *   register_fn=0x...  RegisterMidiInPort (MIDI IN port discovery)
 *   regoutport=0x...   CSTGMidiPortManager::RegisterMidiOutPort (MIDI OUT tap)
 *                      grep RegisterMidiOutPort /proc/kallsyms
 * The tap is generic: it captures the shared performance queues plus every
 * out-port's per-port dump queue, so one destination-agnostic stream carries
 * everything the Kronos transmits (see tap_claim_reader).
 *
 * VM-testing alternative (optional, off by default): find_port_object()'s and
 * resolve_out_ports()'s byte-pattern scans (SIB opcode `0f be 50 04 / 89 04
 * 95 <disp32>`) are calibrated to real OA_real.ko's specific GCC-4.5.0
 * codegen and won't match the from-scratch OA.ko reconstruction under
 * kronosology/reconstructed/OA. That project exposes
 * CSTGMidiPortManager_GetInPortsArrayForTest()/GetOutPortsArrayForTest(),
 * two small non-real accessor functions that return sMidiInPorts/
 * sMidiOutPorts directly. Passing their resolved addresses as the new
 * fn_inports_get/fn_outports_get module params makes both resolvers call
 * them instead of pattern-scanning. Left at their default (0), real-hardware
 * behaviour is unchanged.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "../common/oa_safe.h"
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/workqueue.h>

MODULE_LICENSE("GPL");

/* ------------------------------------------------------------------ */
/*  Module parameters                                                  */
/* ------------------------------------------------------------------ */

static unsigned long receive_fn = 0;
module_param(receive_fn, ulong, 0444);

static unsigned long register_fn = 0;
module_param(register_fn, ulong, 0444);

static unsigned long regoutport = 0;
module_param(regoutport, ulong, 0444);

/* VM-testing only (default 0 = unused on real hardware). Optional accessor
 * functions to skip byte-pattern scanning when testing against reconstruction
 * builds. Not applicable to production hardware. */
static unsigned long fn_inports_get = 0;   /* CSTGMidiPortManager_GetInPortsArrayForTest() */
module_param(fn_inports_get, ulong, 0444);

static unsigned long fn_outports_get = 0;  /* CSTGMidiPortManager_GetOutPortsArrayForTest() */
module_param(fn_outports_get, ulong, 0444);

/* Which sMidiInPorts index to inject into. -1 (default) = auto-select the USB
 * in-port by type (see in_type); >=0 = force that index (diagnostics).
 *
 * OA routes a SysEx reply back to the SOURCE the request arrived on. A dump
 * request injected into the DIN in-port replies on the slow 5-pin path
 * (~3.6 KB/s, ~25 s for a 79 KB Set List); injected into the USB in-port it
 * replies on the fast USB path (~800 KB/s, well under a second). Verified on
 * hardware: the reply is source-routed, NOT broadcast to both. Applied at load. */
static int in_port = -1;
module_param(in_port, int, 0644);

/* Port-id byte (CSTGMidiInPort + inport_id_off) of the USB in-port, used for auto-select.
 * The codec's two inputs are type 0x00 (DIN) and 0x01 (USB), mirroring the two
 * out-ports; 0x01 is USB. Param so it can be retargeted per OS version if needed. */
static int in_type = 0x01;
module_param(in_type, int, 0644);

/* Set by screenremote only when it detected FAMILY=NAUTILUS. Everything that
 * differs between the Kronos and Nautilus OA builds is gated on this, so a
 * Kronos (nautilus=0) takes exactly the Kronos code path. */
static int nautilus = 0;
module_param(nautilus, int, 0444);

/* Offset of CSTGMidiInPort's eSTGMidiPort id byte; the active-flags byte (bit1 =
 * active, tested by CSTGMidiInPortGeneric::Receive) is the byte after it.
 * Kronos: fixed 0x25. Nautilus: the object is laid out differently (0x29 in the
 * current OA.ko), so find_port_object() reads it from RegisterMidiInPort's own
 * `movsx edx, byte [eax+disp8]` operand. Reading the wrong offset picks a port
 * whose active bit is really unrelated data, and OA then silently drops every
 * injection. */
#define KRONOS_INPORT_ID_OFF 0x25
static int inport_id_off = KRONOS_INPORT_ID_OFF;
#define INPORT_FLAGS_OFF (inport_id_off + 1)

/* Tap the SHARED performance queues (q1,q2) in addition to the per-port bulk-dump
 * queues (q3)?  q2 carries live notes/CC/program-change/combi SysEx, so tapping it
 * gives live-performance capture on the stream.  BUT: draining q2 at ~1 kHz while a
 * client streams races with OA reconfiguring MIDI during a Program/Combi *load*
 * (e.g. a Set List program change) and wedges EVA - reproduced on hardware, with
 * inject_ok=0 proving injection was not involved.  Default OFF: capture bulk dumps
 * (the primary feature, per-port q3, untouched by program loads) safely, and leave
 * live-note streaming opt-in until the shared-queue race is understood/fixed. */
static int tap_shared = 0;
module_param(tap_shared, int, 0644);

/* Injection gate. MIDI IN injection (midi_write) is BLOCKED until this is set.
 * A client that reconnects and sends SysEx while EVA is still "initializing user
 * interface" injects into the USB codec mid-init and wedges EVA (observed brick).
 * screenremote latches this to 1 once it sees EVA has drawn the UI (framebuffer
 * no longer mostly-black). Injections before that are silently dropped. */
static int eva_ready = 0;
module_param(eva_ready, int, 0644);
static uint32_t inject_gated;   /* count of injections dropped while not ready */
static uint32_t inject_ok;      /* count of injections that reached OA (fn called) */
static uint32_t inject_bytes;   /* total bytes handed to MidiInPortGeneric7Receive */
static uint8_t  inject_first;   /* first byte of the most recent injection */

/* Drain window: poll the codec region ONLY when a dump request opens a window
 * and keep it alive while reply bytes flow. Prevents contention with RT engine
 * during idle polling. Jiffies-based, best-effort, no lock. See TechCodeManual §4. */
static unsigned long drain_until;          /* drain active while time_before(jiffies, this) */
static int slots_held;                      /* 1 while reader slots are claimed (dump window) */
#define DRAIN_OPEN_MS    3000   /* window after a dump request (covers OA reply latency);
                                 * kept short so a non-dump inject (e.g. a connect-time
                                 * Device Inquiry) doesn't hold the reader slot long */
#define DRAIN_EXTEND_MS  2000   /* keep alive this long past the last captured byte */


/* Port layout from CSTGMidiOutPort::Activate: queue ptr @ port+0x08/+0x14/+0x20/
 * +0x2c, data buffer @ port+0x0c/+0x18/+0x24/+0x30 (reader-index bytes at
 * +0x10/+0x1c/+0x28/+0x34 are the PORT's own readers, not ours). */
static const int QUEUE_PTR_OFF[4] = { 0x08, 0x14, 0x20, 0x2c };
static const int QUEUE_BUF_OFF[4] = { 0x0c, 0x18, 0x24, 0x30 };

/* CSTGMidiQueue ringCtl field offsets. */
#define RC_MASK   0x08   /* capacity - 1        */
#define RC_WPOS   0x0c   /* write cursor        */
#define RC_RCUR0  0x10   /* reader cursor[0]    */
#define RC_RCOUNT 0x20   /* active reader count (byte) */
#define RC_MAXREADERS 4
/* Upper bound accepted for a queue capacity (see tap_claim_one's mask check).
 * Far above any plausible real value - observed queues are KB-scale and the
 * largest dump we capture is ~79 KB - but low enough that a wild read is
 * rejected rather than accepted as a "big queue". */
#define MAX_QUEUE_CAP (1u << 20)

/* ------------------------------------------------------------------ */
/*  MIDI IN injection state (unchanged from midi_inject)               */
/* ------------------------------------------------------------------ */

typedef void (*receive_fn_t)(void *, const uint8_t *, uint32_t)
    __attribute__((regparm(3)));

/* VM-testing accessor type - see fn_inports_get/fn_outports_get above. */
typedef void *(*ports_get_t)(void)
    __attribute__((regparm(3)));

static void *port_obj;
static uint32_t *ports_array;
static struct proc_dir_entry *proc_midi_in;
static struct proc_dir_entry *proc_midi_ring;
static struct proc_dir_entry *proc_midi_ring_sources;
static struct proc_dir_entry *proc_midi_ports;

/* Guards the MIDI-IN injection target (port_obj/receive_fn). dead is set by the
 * OA-unload notifier so an in-flight /proc/.midi_in write or a drain can't call
 * into (or read) freed OA memory. */
static DEFINE_SPINLOCK(ring_lock);
static int oa_dead;

/* Held across the actual call into OA (midi_write's fn()), and taken by the
 * OA-unload notifier and our own exit path before they set oa_dead.
 *
 * Why a SECOND lock rather than just holding ring_lock across fn(): checking
 * oa_dead under ring_lock and then dropping it before calling is race-free about
 * the flag but says nothing about the call.  This kernel runs mod->exit() BEFORE
 * the MODULE_STATE_GOING notifier and free_module() AFTER it (kernel/module.c:
 * 871-880), so an injection in flight when OA unloads could previously still be
 * executing inside OA's .text while free_module() vfree'd it.  The notifier now
 * blocks here until that call returns.
 *
 * It does NOT convert ring_lock: screenremote loads this module with
 * tap_shared=1, so ring_fops_read takes ring_lock on every read at ~1 kHz.
 * Folding the drain and the OA call into one lock would couple that hot path to
 * injection latency for no safety gain - the drain never calls into OA.
 *
 * Lock order is oa_call_mutex -> ring_lock, never the reverse.  Nothing that
 * holds ring_lock ever takes this.
 *
 * NOTE this is a smaller umbrella than it looks: OA's own exit() has already run
 * by the time our notifier fires, so a call that overlaps OA teardown still
 * touches torn-down (if mapped) state.  rmmod OA remains unsupported; this only
 * removes the use-after-free. */
static DEFINE_MUTEX(oa_call_mutex);

/* ------------------------------------------------------------------ */
/*  MIDI OUT tap state                                                 */
/* ------------------------------------------------------------------ */

static unsigned long out_ports;   /* resolved sMidiOutPorts (array of 4 ptrs) */

/* One tapped queue. Each queue is an independent MIDI source. */
struct tapq {
    unsigned long ringctl;   /* CSTGMidiQueue ringCtl                    */
    unsigned long buf;       /* its data buffer                         */
    uint32_t      mask;      /* capacity - 1                            */
    uint32_t      cap;       /* capacity                                */
    uint32_t      cursor;    /* our read cursor (mirrors ringCtl slot)  */
    int           reader_idx;/* our reader slot on this queue           */
    uint32_t      diag_samples, diag_peak, diag_full, diag_over;
    uint32_t      diag_native_peak, diag_native_full, diag_invalid;
    uint32_t      diag_tap_worst, diag_native_worst, diag_tied;
};
static struct tapq taps[6];   /* shared q1,q2 + up to 4 per-port q3 */
static int ntaps;             /* number of queues we successfully tapped */
static int tap_diag;
module_param(tap_diag, int, 0644);
MODULE_PARM_DESC(tap_diag, "Sample reader backlog on nonempty drains (cumulative until queue rediscovery)");

/* kptr_ok()/tap_read8/tap_read32/tap_readn from oa_safe.h. Macros over
 * oa_probe_* to avoid renaming every call site. probe_kernel_read/write guard
 * against stale queue pointers (OA can reconfigure MIDI during normal operation).
 * Prevents oops from freed/moved queue control structures. */
#define tap_read32 oa_probe_read32
#define tap_read8  oa_probe_read8
#define tap_readn  oa_probe_readn

/* ------------------------------------------------------------------ */
/*  Unified MIDI OUT ring (one reader, raw or source-tagged)          */
/* ------------------------------------------------------------------ */

#define UNI_RING_BITS  16               /* 65536 bytes - burst headroom for multi-MB dumps */
#define UNI_RING_SIZE  (1 << UNI_RING_BITS)
#define UNI_RING_MASK  (UNI_RING_SIZE - 1)

static uint8_t  uni_ring[UNI_RING_SIZE];
static uint32_t uni_wpos = 0;
static uint32_t uni_rpos = 0;
static uint32_t uni_overflow = 0;
static int uni_tagged;
static int uni_fault;
static int ring_opened;

/* Serializes everything that touches uni_rpos/uni_wpos: ring_fops_read (which
 * both drains the taps into the ring AND consumes from it) and ring_fops_write
 * (which resets the read cursor).
 *
 * A mutex rather than ring_lock, for two reasons: the consumer's critical
 * section spans copy_to_user(), which can sleep and therefore cannot run under a
 * spinlock; and both fops are only ever called from process context on a read()/
 * write() syscall, where sleeping is fine.
 *
 * This used to rely on "the consumer is single-threaded (midi_tcp)" as an
 * unenforced assumption, leaving `uni_rpos += take` as a non-atomic
 * read-modify-write outside any lock while ring_fops_write assigned uni_rpos
 * under ring_lock.  Two concurrent readers would double-advance the cursor
 * (losing and duplicating bytes), and a reader racing a writer would clobber the
 * reset.  Nothing but convention stopped a second opener - and /proc/.midi_ring
 * was mode 0666 at the time, so "convention" meant any local user.
 *
 * The codec side keeps ring_lock: tap_claim_slots/tap_release_slots are also
 * reached from the module notifier and the inject path, which must not sleep.
 * uni_wpos is written only by tap_drain_one(), reachable only via tap_drain(),
 * which is called from exactly one place - ring_fops_read() - i.e. only ever
 * with this mutex already held. */
static DEFINE_MUTEX(ring_io_mutex);

/* ------------------------------------------------------------------ */
/*  Out-queue tap: resolve, claim a reader, drain, release            */
/* ------------------------------------------------------------------ */

/* RegisterMidiOutPort: 0f be 50 04 / 89 04 95 <disp32=&sMidiOutPorts> / c3
 *
 * VM-testing path: if fn_outports_get is set, call it directly instead of
 * pattern-scanning `fn`'s compiled bytes - see fn_outports_get above. */
static unsigned long resolve_out_ports(unsigned long fn)
{
    uint8_t  op[7];
    uint32_t disp;

    if (fn_outports_get) {
        ports_get_t g = (ports_get_t)fn_outports_get;
        return (unsigned long)g();
    }

    if (!fn) return 0;
    /* Fault-safe even though OA was just confirmed Live - same class as every
     * other OA-memory read in this module (see tap_read32's comment). */
    if (!tap_readn(fn, op, sizeof(op)))
        return 0;
    if (op[0] != 0x0f || op[1] != 0xbe || op[2] != 0x50 || op[3] != 0x04 ||
        op[4] != 0x89 || op[5] != 0x04 || op[6] != 0x95)
        return 0;
    if (!tap_readn(fn + 7, &disp, sizeof(disp)))
        return 0;
    return (unsigned long)disp;
}

/* Resolve one queue slot of the given out-port object into a tapq entry WITHOUT
 * claiming a reader slot (reader_idx=-1).  We claim on demand per dump window (see
 * tap_claim_slots) rather than persistently: a persistent AllocReader slot in the
 * codec's ioremapped queue memory collides with OA's codec-MIDI reconfiguration on
 * a Program/Combi load and stalls the RT engine (observed EVA freeze). Returns 0 on
 * success (appends a tapq), -1 if the queue pointers are invalid. */
static int tap_claim_one(unsigned long portp, int qslot)
{
    unsigned long qptr, qbuf;
    struct tapq *t;
    uint32_t v, mask;

    /* taps[] holds 6 (2 shared + 4 per-port) and tap_claim_reader() never asks
     * for more - but that is an invariant of the caller, not of this function. */
    if (ntaps >= (int)(sizeof(taps) / sizeof(taps[0])))
        return -1;

    if (!tap_readn(portp + QUEUE_PTR_OFF[qslot], &v, sizeof(v)))
        return -1;
    qptr = v;
    if (!tap_readn(portp + QUEUE_BUF_OFF[qslot], &v, sizeof(v)))
        return -1;
    qbuf = v;
    if (!kptr_ok(qptr) || !kptr_ok(qbuf))
        return -1;
    /* Refuse duplicate queue taps (aliased ringctl). Prevents permanent reader
     * slot leak when lower-index tap releases first, fails top-reader check, and
     * retires while the actual top reader keeps its slot forever. */
    {
        int j;
        for (j = 0; j < ntaps; j++)
            if (taps[j].ringctl == qptr)
                return -1;
    }
    if (!tap_read32(qptr + RC_MASK, &mask))
        return -1;
    /* mask is capacity-1, so a valid one is nonzero and 2^n - 1.
     *
     * This is NOT about out-of-bounds access: every use of mask is `& mask`,
     * comparison, or subtraction, and x & m <= m for any m, so even a wild value
     * keeps the cursor arithmetic inside the buffer it describes.  The two real
     * failure modes are both silent:
     *
     *   mask = 0xffffffff -> cap = 0 -> the `avail > t->cap` resync in
     *   tap_drain_one() fires on every call, take is always 0, and the tap
     *   no-ops forever while still holding a reader slot on OA's queue.
     *
     *   A plausible-but-wrong mask is worse: the cursor stays in bounds but
     *   indexes the WRONG positions, so we broadcast corrupted MIDI to every
     *   hub client with no fault and nothing in the log.
     *
     * Refuse the queue instead, loudly - a future OS build that changes this
     * field's offset should show up as a missing tap in the setup log, not as
     * garbage on the wire. */
    if (mask == 0 || (mask & (mask + 1)) != 0 || mask + 1 > MAX_QUEUE_CAP) {
        printk(KERN_WARNING "midi_bridge: queue at 0x%lx has implausible mask "
               "0x%08x - not tapping (offset drift?)\n", qptr, mask);
        return -1;
    }

    t = &taps[ntaps++];
    memset(t, 0, sizeof(*t));
    t->ringctl    = qptr;
    t->buf        = qbuf;
    t->mask       = mask;
    t->cap        = mask + 1;
    t->reader_idx = -1;   /* unclaimed - claimed on demand while a dump window is open */
    t->cursor     = 0;
    return 0;
}

/* Claim a spare reader slot on every resolved queue (OA's AllocReader = lock xadd on
 * the count byte).  Called when a dump window opens; the slots are released again the
 * moment it closes (tap_release_slots) so nothing is held during idle or mode changes.
 * Skips a queue whose 4 slots are all in use (refuse rather than corrupt). */
static void tap_claim_slots(void)
{
    int i;
    for (i = 0; i < ntaps; i++) {
        struct tapq *t = &taps[i];
        volatile uint8_t *rcount;
        uint8_t cur_count, idx;
        uint32_t wpos;
        if (!t->ringctl) {
            if (uni_tagged) uni_fault = 1;
            continue;
        }
        if (t->reader_idx >= 0)
            continue;
        rcount = (volatile uint8_t *)(t->ringctl + RC_RCOUNT);
        if (!tap_read8(t->ringctl + RC_RCOUNT, &cur_count)) {
            t->ringctl = 0;   /* confirmed gone - stop touching this tap entirely */
            if (uni_tagged) uni_fault = 1;
            continue;
        }
        if (cur_count >= RC_MAXREADERS) {
            if (uni_tagged) uni_fault = 1;
            continue;
        }
        /* The one deliberately-accepted raw (non-fault-safe) access in this
         * file: there is no fault-safe atomic RMW primitive, so this can't be
         * routed through probe_kernel_* the way every other touch of
         * OA-owned memory here is. The tap_read8() just above narrows the
         * window (confirms the region is still mapped a moment earlier) but
         * doesn't close it - accepted as-is rather than left looking like an
         * oversight, since the alternative (skip tapping entirely) costs the
         * whole feature for a hazard that has not been observed in practice. */
        idx = __sync_fetch_and_add(rcount, 1);
        if (idx >= RC_MAXREADERS) {
            __sync_fetch_and_sub(rcount, 1);
            if (uni_tagged) uni_fault = 1;
            continue;
        }
        if (!tap_read32(t->ringctl + RC_WPOS, &wpos)) {
            __sync_fetch_and_sub(rcount, 1);
            if (uni_tagged) uni_fault = 1;
            continue;
        }
        t->reader_idx = idx;
        t->cursor     = wpos;   /* start from now */
        if (probe_kernel_write((void *)(t->ringctl + RC_RCUR0 + idx * 4), &t->cursor, sizeof(t->cursor)) != 0) {
            /* The ioremapped control region is gone — the cursor write failed.
             * Do NOT call __sync_fetch_and_sub(rcount) here: rcount itself
             * lives in the same unmapped region and would fault too.  Accept
             * the inflated reader count and just retire the tap. */
            t->ringctl = 0;
            t->reader_idx = -1;
            if (uni_tagged) uni_fault = 1;
        }
    }
}

/* Give back every currently-claimed slot but KEEP the resolved queue info so the next
 * dump window can re-claim.  Safe because OA never grows a queue's reader count at
 * runtime, so we are always the top reader (count == reader_idx+1). */
static void tap_release_slots(void)
{
    int i;
    /* Descending release order enforces stack discipline (last claimed, first
     * released), matching the "top reader" invariant. Reader indices are handed
     * out in ascending order, so releasing in ascending order is backwards. */
    for (i = ntaps - 1; i >= 0; i--) {
        struct tapq *t = &taps[i];
        volatile uint8_t *rcount;
        uint8_t cur_count;
        if (!t->ringctl || t->reader_idx < 0)
            continue;
        rcount = (volatile uint8_t *)(t->ringctl + RC_RCOUNT);
        if (!tap_read8(t->ringctl + RC_RCOUNT, &cur_count)) {
            t->ringctl = 0;
            t->reader_idx = -1;
            continue;
        }
        if (cur_count == (uint8_t)(t->reader_idx + 1)) {
            uint32_t zero = 0;
            if (probe_kernel_write((void *)(t->ringctl + RC_RCUR0 + t->reader_idx * 4), &zero, sizeof(zero)) == 0) {
                /* Cursor cleared cleanly - safe to give the slot back. */
                __sync_fetch_and_sub(rcount, 1);
            } else {
                /* The ioremapped region is gone — the cursor clear failed.
                 * Do NOT decrement rcount (it lives in the same unmapped
                 * region).  Retire the tap completely so a later dump window
                 * can never attempt to touch it again. */
                t->ringctl = 0;
            }
            /* If the write failed the ioremapped region is gone; leaving
             * the count inflated is the least-bad option (the queue is dead
             * either way). */
        }
        t->reader_idx = -1;
    }
}

/* Generic capture: tap the SHARED performance queues (q1,q2 - identical across
 * all out-ports, so tapped once) plus EVERY out-port's per-port queue (q3 - where
 * bulk data dumps route, per destination). This yields one destination-agnostic
 * MIDI-out stream: performance appears once (no duplication - verified on hardware,
 * per-port queues don't echo the shared stream), and a dump sent to ANY
 * destination (USB or DIN) is captured. q0 (active-sensing/realtime) is excluded.
 * This only RESOLVES the queues (pointers into tapq[]); reader slots are claimed on
 * demand per dump window (tap_claim_slots), never held persistently.
 * Returns the number of queues resolved. */
static int tap_claim_reader(void)
{
    unsigned long p0 = 0;
    int i;

    ntaps = 0;
    if (!out_ports)
        return 0;

    /* Single pass over the 4 out-ports (was two - an identical re-read of
     * the same 4 entries, once just to find the first valid one for p0, once
     * to claim q3 on every valid one including that same port again).
     * First out-port carries shared queue pointers (q1/q2, claimed once).
     * Every valid out-port also gets its own per-port q3 claimed. */
    for (i = 0; i < 4; i++) {
        uint32_t v;
        if (!tap_read32(out_ports + i * 4, &v) || !kptr_ok(v))
            continue;
        if (!p0) {
            p0 = v;
            /* Shared queues carry live performance BUT draining them races with
             * OA's MIDI reconfiguration on a Program/Combi load and wedges EVA -
             * opt-in via param. */
            if (tap_shared) {
                tap_claim_one(p0, 1);   /* q1 shared (misc)                    */
                tap_claim_one(p0, 2);   /* q2 shared (performance: notes/CC/PC/combi SysEx) */
            }
        }
        tap_claim_one(v, 3);   /* per-port bulk-dump queue */
    }
    if (!p0)
        return 0;
    /* Close the drain window NOW.  drain_until must not stay 0: on this kernel
     * jiffies boots negative-as-signed, so time_after(jiffies, 0) is FALSE and the
     * drain would poll the codec region at idle from boot until the first dump -
     * exactly the RT-stall we are avoiding.  Seed it to the current jiffies so the
     * gate is shut until a real injection opens it (one tick in the past so
     * time_after() is already true on the very first drain check). */
    drain_until = jiffies - 1;
    return ntaps;
}

/* Give every claimed reader slot back on unload. Safe only because OA never grows
 * a queue's reader count at runtime (proven): we are the top reader on each, so
 * decrement + clear our cursor. */
static void tap_release_reader(void)
{
    int i;
    tap_release_slots();      /* give back any slot still held by an open dump window */
    slots_held = 0;
    for (i = 0; i < ntaps; i++)
        taps[i].ringctl = 0;
    ntaps = 0;
}

/* Drain newly-transmitted bytes from one tapped queue into uni_ring. Best-effort:
 * if we lag we skip our cursor forward rather than hold it back, so we can never
 * throttle OA's real output. */
static void tap_drain_one(struct tapq *t)
{
    uint32_t wpos, avail, space, used, take, done, header;
    uint32_t readers[RC_MAXREADERS], sample_wpos, backlog, native_peak = 0;
    uint8_t reader_count = 0;
    int diagnostic = tap_diag, snapshot_ok = 0, i;

    if (!t->ringctl || t->reader_idx < 0 || !t->buf)
        return;

    if (!tap_read32(t->ringctl + RC_WPOS, &wpos)) {
        /* Queue control memory is gone (see tap_read32's comment) - drop this tap
         * so nothing else touches it again. */
        t->ringctl = 0;
        t->reader_idx = -1;
        if (uni_tagged) uni_fault = 1;
        return;
    }
    /* Idle fast-path: nothing new transmitted.  Return WITHOUT writing our cursor
     * back - the per-port queues live in the codec's ioremapped region, and a
     * cursor writeback on every 1 kHz poll (even when idle) hammers that region in
     * parallel with the framebuffer stream and stalls the RT engine (observed EVA
     * freeze).  When idle our cursor already equals wpos, so the writeback was a
     * no-op semantically anyway; skipping it means idle costs one ioremapped READ
     * of wpos and nothing else. */
    if (wpos == t->cursor)
        return;
    avail = wpos - t->cursor;
    if (diagnostic) {
        /* Idle adds no codec reads. Read cursors BEFORE a fresh wpos to avoid
         * unsigned underflow from advancing native readers. This is not an
         * atomic snapshot, nor a writer-rejection counter. */
        snapshot_ok = tap_read8(t->ringctl + RC_RCOUNT, &reader_count) &&
            reader_count <= RC_MAXREADERS && reader_count > t->reader_idx &&
            tap_readn(t->ringctl + RC_RCUR0, readers, reader_count * sizeof(readers[0])) &&
            tap_read32(t->ringctl + RC_WPOS, &sample_wpos);
        backlog = snapshot_ok ? sample_wpos - t->cursor : avail;
        t->diag_samples++;
        if (backlog > t->diag_peak) t->diag_peak = backlog;
        if (backlog >= t->cap) t->diag_full++;
        if (backlog > t->cap) t->diag_over++;
        if (snapshot_ok) {
            for (i = 0; i < reader_count; i++) {
                uint32_t native_backlog;
                if (i == t->reader_idx) continue;
                native_backlog = sample_wpos - readers[i];
                if (native_backlog > t->cap) { snapshot_ok = 0; break; }
                if (native_backlog > native_peak) native_peak = native_backlog;
            }
        }
        if (!snapshot_ok) {
            t->diag_invalid++;
        } else {
            if (native_peak > t->diag_native_peak) t->diag_native_peak = native_peak;
            if (native_peak >= t->cap) t->diag_native_full++;
            if (backlog > native_peak) t->diag_tap_worst++;
            else if (backlog < native_peak) t->diag_native_worst++;
            else t->diag_tied++;
        }
    }
    /* If we fell more than a full buffer behind, those bytes were already refused
     * by the writer; resync to the oldest still-valid data. */
    if (avail > t->cap) {
        if (uni_tagged) uni_fault = 1;
        t->cursor = wpos - t->cap;
        avail = t->cap;
    }

    /* Bound by uni_ring free space FIRST so we never clobber unread bytes. */
    used  = uni_wpos - uni_rpos;
    space = (used < UNI_RING_SIZE) ? (UNI_RING_SIZE - used) : 0;
    header = uni_tagged ? 3 : 0;
    space = space > header ? space - header : 0;
    take  = (avail < space) ? avail : space;
    if (uni_tagged && take > 65535)
        take = 65535;

    /* Fault-safe, wrap-split copy.  t->buf points into the codec's ioremapped
     * region and is captured once at setup. A plain C load has no exception-table
     * entry, so unmapped regions between wpos read and copy cause oops. Split both
     * wraps: uni_ring is fixed 64 KB, copy oversizes against queue-only wrap.
     * Keep bytes already copied before fault (uni_wpos/cursor advance by done). */
    done = 0;
    while (done < take) {
        uint32_t soff = (t->cursor + done) & t->mask;
        uint32_t doff = (uni_wpos + header + done) & UNI_RING_MASK;
        uint32_t n    = take - done;
        if (n > t->cap - soff)        n = t->cap - soff;
        if (n > UNI_RING_SIZE - doff) n = UNI_RING_SIZE - doff;
        if (probe_kernel_read(uni_ring + doff, (void *)(t->buf + soff), n) != 0) {
            if (uni_tagged)
                uni_fault = 1;
            else
                uni_wpos += done;
            t->cursor += done;
            t->ringctl = 0;   /* data region gone - retire the tap */
            t->reader_idx = -1;
            return;
        }
        done += n;
    }
    /* Tagged records are source byte, little-endian 16-bit length, then data.
     * The TCP helper handles records split across reads and ring wraps. */
    if (uni_tagged && take) {
        uni_ring[uni_wpos & UNI_RING_MASK] = (uint8_t)(t - taps);
        uni_ring[(uni_wpos + 1) & UNI_RING_MASK] = (uint8_t)take;
        uni_ring[(uni_wpos + 2) & UNI_RING_MASK] = (uint8_t)(take >> 8);
    }
    uni_wpos += take + (take ? header : 0);
    t->cursor += take;

    /* Reply bytes are still arriving - keep the drain window open so a long dump
     * (which can outlast the initial DRAIN_OPEN_MS) isn't cut off.  Only ever push
     * the deadline forward, never shorten a still-open window. */
    if (take) {
        unsigned long e = jiffies + msecs_to_jiffies(DRAIN_EXTEND_MS);
        if (time_after(e, drain_until))
            drain_until = e;
    }

    /* Best-effort: drop our copy (not OA's) rather than let our backlog grow. */
    if (wpos != t->cursor) {
        uni_overflow += wpos - t->cursor;
        if (uni_tagged) uni_fault = 1;
        t->cursor = wpos;
    }
    if (probe_kernel_write((void *)(t->ringctl + RC_RCUR0 + t->reader_idx * 4), &t->cursor, sizeof(t->cursor)) != 0) {
        /* Cursor writeback failed - the control region is gone.  Retire this
         * tap so the next drain check doesn't touch it again. */
        t->ringctl = 0;
        t->reader_idx = -1;
        if (uni_tagged) uni_fault = 1;
    }
}

/* Drain all tapped queues; tagged mode retains their individual identities. */
static void tap_drain(void)
{
    int i;
    /* tap_shared = live-capture mode: the shared performance queue carries a
     * continuous stream (notes/CC/PC/...), not request-driven traffic, so the slots
     * are claimed persistently (at setup) and we drain EVERY read.  This was unsafe
     * before the CPU-affinity fix (streaming crowded the RT core); with the daemon
     * pinned off that core it is being re-validated. */
    if (tap_shared) {
        for (i = 0; i < ntaps; i++) {
            if (uni_tagged && (!taps[i].ringctl || taps[i].reader_idx < 0))
                uni_fault = 1;
            tap_drain_one(&taps[i]);
        }
        return;
    }
    /* Default (dump-only) mode: outside a dump window hold NO reader slot and touch
     * NO codec memory (a persistent slot collides with OA's codec-MIDI reconfig on a
     * mode change; idle ioremapped polling stalls the RT engine).  Release on close,
     * claim on open, entirely in this (drain) context under ring_lock. */
    if (time_after(jiffies, drain_until)) {
        if (slots_held) { tap_release_slots(); slots_held = 0; }
        return;
    }
    if (!slots_held) { tap_claim_slots(); slots_held = 1; }
    for (i = 0; i < ntaps; i++)
        tap_drain_one(&taps[i]);
}

/* ------------------------------------------------------------------ */
/*  /proc/.midi_ring - MIDI out (drain-on-read)                        */
/* ------------------------------------------------------------------ */

static ssize_t ring_fops_read(struct file *file, char __user *buf,
                              size_t count, loff_t *ppos)
{
    uint32_t avail, take, off, first;
    ssize_t  ret;

    /* Whole operation under ring_io_mutex - see its definition.  The cursor
     * update at the bottom is a read-modify-write that must not interleave with
     * another reader or with ring_fops_write's reset.
     *
     * mutex_lock(), NOT mutex_lock_interruptible(): an interruptible acquire
     * would hand callers a brand-new -EINTR failure mode, and midi_tcp re-arms
     * its 1 kHz burst cadence only when read() returns > 0 (see fast_polls in
     * midi_tcp.c's main loop).  A signal-interrupted read during a SysEx dump
     * would therefore drop the poller back to the idle cadence mid-burst -
     * exactly when latency matters.  Nothing here justifies that: the critical
     * section is bounded (one tap_drain plus at most two copy_to_user chunks),
     * the uncontended acquire never blocks, and the only contention is the
     * second-reader case this mutex was added to make safe. */
    mutex_lock(&ring_io_mutex);

    /* Drain the tapped queues into uni_ring first, in this reader's context.
     * ring_lock + oa_dead guard against OA teardown mid-drain.
     *
     * midi_tcp polls this at ~1 kHz.  spin_lock_irqsave disables interrupts, and
     * doing that 1000x/sec disrupts the RTAI real-time engine under load (confirmed
     * on hardware: killing the poller un-froze EVA).  So take the IRQ-off lock ONLY
     * when there is real work - a dump window is open, or a slot is still held and
     * needs releasing now that the window closed.  At idle this stays an
     * interrupt-safe "ring is empty -> return 0", with no RT impact: the only
     * lock taken on that path is ring_io_mutex above, whose uncontended fast
     * path is a plain atomic op and never disables interrupts - the property
     * this comment exists to protect is about spin_lock_irqsave specifically. */
    if (tap_shared || time_before(jiffies, drain_until) || slots_held) {
        spin_lock(&ring_lock);
        if (!oa_dead)
            tap_drain();
        spin_unlock(&ring_lock);
    }

    if (uni_tagged && uni_fault) {
        ret = -EOVERFLOW;
        goto out;
    }
    avail = uni_wpos - uni_rpos;
    if (avail == 0) {
        ret = 0;
        goto out;
    }

    /* Serve up to `count` bytes straight from uni_ring (no bounce buffer, so the
     * per-read size isn't capped - the daemon can drain multi-MB dumps fast).
     * Copy in at most two chunks to span the ring wrap. */
    take = (avail < count) ? avail : count;
    off  = uni_rpos & UNI_RING_MASK;
    first = UNI_RING_SIZE - off;
    if (first > take) first = take;
    if (copy_to_user(buf, uni_ring + off, first)) {
        ret = -EFAULT;
        goto out;
    }
    if (take > first && copy_to_user(buf + first, uni_ring, take - first)) {
        ret = -EFAULT;
        goto out;
    }
    uni_rpos += take;
    ret = (ssize_t)take;
out:
    mutex_unlock(&ring_io_mutex);
    return ret;
}

/* A write means "reset my read cursor" - midi_tcp does this on a new client so it
 * starts from live output. Drop any uni_ring backlog and resync the tap cursor to
 * live. */
static ssize_t ring_fops_write(struct file *file, const char __user *buf,
                               size_t count, loff_t *ppos)
{
    int i, failed = 0;

    /* Same mutex as the reader (and, per its comment there, uninterruptibly):
     * this assignment to uni_rpos would otherwise be clobbered by a concurrent
     * reader's `uni_rpos += take`. */
    mutex_lock(&ring_io_mutex);

    spin_lock(&ring_lock);
    uni_rpos = uni_wpos;
    uni_fault = 0;
    /* Only resync queues we currently hold a slot on.  When no dump window is open
     * reader_idx is -1 (unclaimed) and we must NOT touch the codec memory - writing
     * at RC_RCUR0 + (-1)*4 would clobber RC_WPOS, and any access here is exactly the
     * idle codec traffic that stalls the RT engine. */
    if (!oa_dead)
        for (i = 0; i < ntaps; i++) {
            struct tapq *t = &taps[i];
            uint32_t wpos;
            if (!t->ringctl || t->reader_idx < 0)
                continue;
            /* Safe read/write - protects against stale t->ringctl. */
            if (!tap_read32(t->ringctl + RC_WPOS, &wpos)) {
                t->ringctl = 0;
                t->reader_idx = -1;
                failed = 1;
                continue;
            }
            t->cursor = wpos;
            if (probe_kernel_write((void *)(t->ringctl + RC_RCUR0 + t->reader_idx * 4), &t->cursor, sizeof(t->cursor)))
                failed = 1;
        }
    if (uni_tagged && failed)
        uni_fault = 1;
    spin_unlock(&ring_lock);
    mutex_unlock(&ring_io_mutex);
    return (uni_tagged && failed) ? -EIO : (ssize_t)count;
}

static int ring_open_mode(int tagged)
{
    int ret = 0;
    mutex_lock(&ring_io_mutex);
    if (ring_opened)
        ret = -EBUSY;
    else {
        ring_opened = 1;
        uni_tagged = tagged;
        uni_fault = 0;
        uni_rpos = uni_wpos;
    }
    mutex_unlock(&ring_io_mutex);
    return ret;
}

static int ring_open(struct inode *inode, struct file *file)
{
    return ring_open_mode(0);
}

static int tagged_ring_open(struct inode *inode, struct file *file)
{
    return ring_open_mode(1);
}

static int ring_release(struct inode *inode, struct file *file)
{
    mutex_lock(&ring_io_mutex);
    ring_opened = 0;
    mutex_unlock(&ring_io_mutex);
    return 0;
}

static const struct file_operations ring_fops = {
    .owner = THIS_MODULE,
    .open = ring_open,
    .release = ring_release,
    .read  = ring_fops_read,
    .write = ring_fops_write,
};

static const struct file_operations tagged_ring_fops = {
    .owner = THIS_MODULE,
    .open = tagged_ring_open,
    .release = ring_release,
    .read = ring_fops_read,
    .write = ring_fops_write,
};
/* ------------------------------------------------------------------ */
/*  /proc/.midi_ports - diagnostic                                     */
/* ------------------------------------------------------------------ */

static int ports_read_proc(char *page, char **start, off_t off,
                           int count, int *eof, void *data)
{
    int len = 0, i;
    len += sprintf(page + len, "out_ports=0x%lx ntaps=%d overflow=%u eva_ready=%d "
                   "inject_gated=%u inject_ok=%u inject_bytes=%u inject_first=0x%02x "
                   "drain_open=%d tap_diag=%d\n",
                   out_ports, ntaps, uni_overflow, eva_ready,
                   inject_gated, inject_ok, inject_bytes, inject_first,
                   time_before(jiffies, drain_until) ? 1 : 0, tap_diag);
    for (i = 0; i < ntaps; i++) {
        struct tapq *t = &taps[i];
        uint8_t rc = 0;
        uint32_t wpos = 0;
        /* t->ringctl can be 0 after safe-read faults. Don't unconditionally deref.
         * Missing/faulted reads just show 0. */
        if (t->ringctl) {
            tap_read8(t->ringctl + RC_RCOUNT, &rc);
            tap_read32(t->ringctl + RC_WPOS, &wpos);
        }
        len += sprintf(page + len,
                       "tap[%d] ringctl=0x%lx buf=0x%lx cap=%u readerIdx=%d wpos=%u cursor=%u readers=%u "
                       "samples=%u peak=%u full=%u over=%u native_peak=%u native_full=%u "
                       "tap_worst=%u native_worst=%u tied=%u diag_invalid=%u\n",
                       i, t->ringctl, t->buf, t->cap, t->reader_idx, wpos, t->cursor, rc,
                       t->diag_samples, t->diag_peak, t->diag_full, t->diag_over,
                       t->diag_native_peak, t->diag_native_full, t->diag_tap_worst,
                       t->diag_native_worst, t->diag_tied, t->diag_invalid);
    }
    if (ntaps == 0)
        len += sprintf(page + len, "(no tap active - port unresolved or all queues full)\n");
    *eof = 1;
    return len;
}

/* ------------------------------------------------------------------ */
/*  MIDI IN: port discovery + injection (unchanged from midi_inject)   */
/* ------------------------------------------------------------------ */

/* Read sMidiInPorts[idx] fault-safely.  Returns 0 (never a valid port) both for
 * an absent entry and an unreadable one - callers already treat 0 as "skip". */
static uint32_t inport_at(int idx)
{
    uint32_t addr;
    if (!ports_array || !tap_read32((unsigned long)&ports_array[idx], &addr))
        return 0;
    return addr;
}

static void *find_port_object(void)
{
    uint8_t fn_bytes[11];
    int i;

    /* VM-testing path: skip the RegisterMidiInPort byte-pattern scan entirely
     * and call the accessor directly - see fn_inports_get above. */
    if (fn_inports_get) {
        ports_get_t g = (ports_get_t)fn_inports_get;
        ports_array = (uint32_t *)g();
        printk(KERN_INFO "midi_bridge: sMidiInPorts at %p (VM-testing accessor)\n", ports_array);
    } else {
        if (!register_fn) return NULL;

        /* Fault-safe read of the opcode bytes AND the disp32 that follows -
         * see tap_read32's comment for why nothing here dereferences raw. */
        if (!tap_readn(register_fn, fn_bytes, sizeof(fn_bytes))) {
            printk(KERN_ERR "midi_bridge: RegisterMidiInPort unreadable\n");
            return NULL;
        }
        /* NOT the same check as resolve_out_ports() - tried making these
         * match exactly on 2026-09-19 (reasoning that both read a `movsx
         * edx, byte[eax+disp8]` / `mov [disp32+edx*4], eax` pair and should
         * therefore share one pattern) and broke MIDI-in discovery on real
         * Nautilus hardware: fn_bytes[3] is the disp8 OPERAND of the first
         * instruction (which field of the port object gets read), not a
         * fixed opcode byte - RegisterMidiInPort's real disp8 there is 0x29
         * on that unit's OA.ko (confirmed via live memory dump), not
         * resolve_out_ports()'s 0x04. fn_bytes[2]=0x50 matching in both is
         * because both instructions happen to share the same `[eax+disp8]`
         * ModRM addressing mode and edx destination, not because the two
         * checks are required to agree - they resolve two different fields
         * on two different object types. Reverted to only checking the
         * bytes that really are fixed opcode/ModRM/SIB (0,1,4,5,6); disp8
         * at [3] and the disp32 at [7..10] are data, not signature. */
        if (fn_bytes[0] != 0x0f || fn_bytes[1] != 0xbe ||
            fn_bytes[4] != 0x89 || fn_bytes[5] != 0x04 || fn_bytes[6] != 0x95) {
            printk(KERN_ERR "midi_bridge: RegisterMidiInPort pattern mismatch\n");
            return NULL;
        }

        ports_array = (uint32_t *)(unsigned long)
                      *(uint32_t *)(fn_bytes + 7);   /* local copy - safe */
        if (nautilus) {
            /* disp8 is signed and the id byte lives past the vtable/queue
             * header, so anything outside this window means the pattern
             * matched something else - refuse rather than read an arbitrary
             * field as "active". */
            if (fn_bytes[3] < 0x08 || fn_bytes[3] > 0x7e) {
                printk(KERN_ERR "midi_bridge: RegisterMidiInPort id offset 0x%02x implausible\n",
                       fn_bytes[3]);
                return NULL;
            }
            inport_id_off = fn_bytes[3];
        }
        printk(KERN_INFO "midi_bridge: sMidiInPorts at %p (%s, port id @+0x%02x, flags @+0x%02x)\n",
               ports_array, nautilus ? "nautilus" : "kronos", inport_id_off, INPORT_FLAGS_OFF);
    }

    /* Enumerate for diagnosis: port id, active-flag (bit1), vtable. */
    for (i = 0; i < 8; i++) {
        uint32_t addr = inport_at(i), vtbl;
        uint8_t type, flags;
        if (addr > 0x40000000 &&
            tap_read8(addr + inport_id_off, &type) && tap_read8(addr + INPORT_FLAGS_OFF, &flags) &&
            tap_read32(addr, &vtbl))
            printk(KERN_INFO "midi_bridge:   inport[%d]=%08x type=0x%02x flags=0x%02x vtbl=%08x\n",
                   i, addr, type, flags, vtbl);
    }

    /* Explicit index override (diagnostics). */
    if (in_port >= 0 && in_port < 8) {
        uint32_t addr = inport_at(in_port);
        if (addr > 0x40000000) {
            printk(KERN_INFO "midi_bridge: injecting into sMidiInPorts[%d]=%08x (forced)\n",
                   in_port, addr);
            return (void *)(unsigned long)addr;
        }
        printk(KERN_WARNING "midi_bridge: in_port=%d not present, falling back\n", in_port);
    }

    /* Default: auto-select the active USB in-port (type == in_type) so injected
     * requests get fast USB-routed replies.
     * SAFETY TODO (not yet implemented): gate injection (midi_write) until EVA has
     * finished "initializing user interface" - a client that reconnects and sends
     * SysEx DURING boot injects into the USB codec mid-init and wedges EVA - so
     * injection is gated by eva_ready (set by screenremote once the UI is drawn). */
    for (i = 0; i < 8; i++) {
        uint32_t addr = inport_at(i);
        uint8_t type, flags;
        if (addr > 0x40000000 &&
            tap_read8(addr + inport_id_off, &type) && tap_read8(addr + INPORT_FLAGS_OFF, &flags)) {
            if ((flags & 0x02) && type == (uint8_t)in_type) {
                printk(KERN_INFO "midi_bridge: injecting into USB in-port sMidiInPorts[%d]=%08x (type=0x%02x)\n",
                       i, addr, type);
                return (void *)(unsigned long)addr;
            }
        }
    }

    /* Fallback: first active in-port (legacy behaviour, e.g. DIN). */
    for (i = 0; i < 8; i++) {
        uint32_t addr = inport_at(i);
        uint8_t flags;
        if (addr > 0x40000000 && tap_read8(addr + INPORT_FLAGS_OFF, &flags)) {
            if (flags & 0x02) {
                printk(KERN_INFO "midi_bridge: no USB in-port (type 0x%02x); "
                       "falling back to first active sMidiInPorts[%d]=%08x\n", in_type, i, addr);
                return (void *)(unsigned long)addr;
            }
        }
    }
    return NULL;
}

#define MIDI_INJECT_MAX 4096

static int midi_write(struct file *f, const char __user *buf,
                      unsigned long count, void *data)
{
    receive_fn_t fn;
    void *obj;
    uint8_t *kbuf;
    int len = count > MIDI_INJECT_MAX ? MIDI_INJECT_MAX : count;

    /* Gate: block ALL injection until EVA has finished booting. Injecting into
     * the USB codec while EVA is initializing wedges it - screenremote latches
     * eva_ready once the UI is drawn. Accept-and-drop (return count) so callers
     * (MIDI_SEND / raw 9875) don't error; nothing reaches OA. */
    if (!eva_ready) {
        inject_gated++;
        return count;
    }

    if (len <= 0)
        return count;
    /* Per-call buffer: concurrent writers must not share one buffer (would tear a
     * multi-byte MIDI/SysEx frame).  Allocated and filled BEFORE oa_call_mutex -
     * both can sleep, and neither needs to be serialized against OA teardown. */
    kbuf = kmalloc(len, GFP_KERNEL);
    if (!kbuf)
        return -ENOMEM;
    if (copy_from_user(kbuf, buf, len)) {
        kfree(kbuf);
        return -EFAULT;
    }

    /* Everything from the oa_dead check through the call itself is one critical
     * section - see oa_call_mutex's comment.  This also merges what used to be
     * two separate ring_lock sections (the target snapshot and the drain-window
     * open), closing the gap where oa_dead could be set between them. */
    mutex_lock(&oa_call_mutex);
    spin_lock(&ring_lock);
    if (oa_dead || !port_obj || !receive_fn) {
        spin_unlock(&ring_lock);
        mutex_unlock(&oa_call_mutex);
        kfree(kbuf);
        return -ENODEV;
    }
    fn  = (receive_fn_t)receive_fn;
    obj = port_obj;
    inject_first = kbuf[0];
    inject_ok++;
    inject_bytes += len;
    /* Open the drain window AND claim our reader slots NOW, before injecting the
     * request - so the slot is held from before OA starts replying and the whole
     * dump is captured losslessly even though the drainer may poll slowly (20 ms)
     * at idle.  Claiming here (not lazily in the drain) avoids missing the reply's
     * first bytes. */
    drain_until = jiffies + msecs_to_jiffies(DRAIN_OPEN_MS);
    if (!slots_held) { tap_claim_slots(); slots_held = 1; }
    spin_unlock(&ring_lock);

    fn(obj, kbuf, len);
    mutex_unlock(&oa_call_mutex);

    kfree(kbuf);
    /* Report what was actually injected, not what was offered.  A write larger
     * than MIDI_INJECT_MAX is clamped to `len` above, and returning `count`
     * told the caller the whole thing went through while silently dropping the
     * tail.  A short write is the correct write(2) answer - callers that use
     * write_all() (screenremote, midi_tcp) then send the remainder.  Neither
     * currently exceeds the cap, so this changes no existing behaviour; it stops
     * a direct writer from losing bytes with no indication. */
    return len;
}

/* ------------------------------------------------------------------ */
/*  OA-unload notifier                                                 */
/* ------------------------------------------------------------------ */

static int midi_module_notify(struct notifier_block *nb,
                              unsigned long action, void *data)
{
    struct module *mod = data;
    if (action == MODULE_STATE_GOING &&
        (strcmp(mod->name, "OA") == 0 || strcmp(mod->name, "loadmod") == 0)) {
        /* OA is being torn down ("Preparing to Install"). Stop touching OA memory:
         * disable injection and the tap. No .text to restore, no trampoline to
         * leak - the hook-free design has nothing to undo here beyond releasing
         * our reader slot while OA memory is still valid. */
        /* oa_call_mutex first: blocks until any injection already inside OA's
         * .text has returned, so free_module() (which runs after this notifier)
         * cannot vfree code we are still executing. */
        mutex_lock(&oa_call_mutex);
        spin_lock(&ring_lock);
        oa_dead   = 1;
        port_obj  = NULL;
        tap_release_reader();
        spin_unlock(&ring_lock);
        mutex_unlock(&oa_call_mutex);
        printk(KERN_INFO "midi_bridge: %s unloading, MIDI disabled\n", mod->name);
    }
    return NOTIFY_OK;
}

static struct notifier_block midi_nb = {
    .notifier_call = midi_module_notify,
};

/* ------------------------------------------------------------------ */
/*  Deferred setup worker (RTAI: create_proc_entry etc. off init_module)*/
/* ------------------------------------------------------------------ */

static struct work_struct midi_work;

static void midi_setup(struct work_struct *work)
{
    int have_out = 0;

    if (receive_fn && (register_fn || fn_inports_get)) {
        port_obj = find_port_object();
        if (!port_obj)
            printk(KERN_WARNING "midi_bridge: MIDI IN port discovery failed "
                   "(pattern mismatch?) - IN injection unavailable\n");
    } else {
        printk(KERN_WARNING "midi_bridge: receive_fn/register_fn not set - MIDI IN unavailable\n");
    }

    if (regoutport || fn_outports_get) {
        out_ports = resolve_out_ports(regoutport);
        if (out_ports && tap_claim_reader() > 0) {
            int i;
            have_out = 1;
            /* tap_shared live-capture mode holds the slots persistently; default
             * dump-only mode claims them on demand per dump window. */
            if (tap_shared) {
                spin_lock(&ring_lock);
                tap_claim_slots();
                slots_held = 1;
                spin_unlock(&ring_lock);
            }
            printk(KERN_INFO "midi_bridge: generic out tap, %d queue(s) resolved "
                   "(%s):\n", ntaps,
                   tap_shared ? "shared+per-port, slots held (live-capture mode)"
                              : "slots claimed on demand per dump");
            for (i = 0; i < ntaps; i++)
                printk(KERN_INFO "midi_bridge:   tap[%d] ringctl=0x%lx cap=%u readerIdx=%d\n",
                       i, taps[i].ringctl, taps[i].cap, taps[i].reader_idx);
        } else {
            printk(KERN_WARNING "midi_bridge: out-queue tap unavailable "
                   "(unresolved or no free reader slot)\n");
        }
    } else {
        printk(KERN_WARNING "midi_bridge: regoutport not set - MIDI OUT capture unavailable\n");
    }

    /* 0600, not 0666: writing here injects arbitrary MIDI into the running synth
     * engine, so it must not be world-writable.  The only openers are the two
     * root-spawned daemons (midi_tcp.c's "/proc/.midi_in" open and
     * screenremote.c's midi_in_fd), so nothing legitimate loses access.  Matches
     * the 0200/0444 convention every other node in this project already uses. */
    proc_midi_in = create_proc_entry(".midi_in", 0600, NULL);
    if (proc_midi_in)
        proc_midi_in->write_proc = midi_write;
    else
        printk(KERN_ERR "midi_bridge: create_proc_entry(.midi_in) failed\n");

    if (have_out) {
        /* 0600, not 0666: reads are destructive (they advance the shared read
         * cursor) and a write resets it, so an unprivileged opener could starve
         * or desync midi_tcp's stream.  ring_io_mutex now makes a second reader
         * safe rather than corrupting, but "safe" still means midi_tcp silently
         * loses bytes - keep the node to root. */
        proc_midi_ring = create_proc_entry(".midi_ring", 0600, NULL);
        if (proc_midi_ring)
            proc_midi_ring->proc_fops = &ring_fops;

        proc_midi_ring_sources = create_proc_entry(".midi_ring_sources", 0600, NULL);
        if (proc_midi_ring_sources)
            proc_midi_ring_sources->proc_fops = &tagged_ring_fops;

        proc_midi_ports = create_proc_entry(".midi_ports", 0444, NULL);
        if (proc_midi_ports)
            proc_midi_ports->read_proc = ports_read_proc;
    }

    /* Arm the OA-unload notifier only after tap state is established. */
    register_module_notifier(&midi_nb);

    printk(KERN_INFO "midi_bridge: ready - in=%s out=%s\n",
           port_obj ? "ok" : "none",
           have_out ? "ok" : "none");
}

static int __init midi_bridge_init(void)
{
    printk(KERN_INFO "midi_bridge: queue-tap build\n");
    printk(KERN_INFO "midi_bridge: receive=0x%lx register=0x%lx regoutport=0x%lx\n",
           receive_fn, register_fn, regoutport);
    INIT_WORK(&midi_work, midi_setup);
    schedule_work(&midi_work);
    return 0;
}

static void __exit midi_bridge_exit(void)
{
    flush_scheduled_work();
    unregister_module_notifier(&midi_nb);

    /* Release our reader slot while OA memory is still valid (unless OA already
     * went away, in which case the notifier already released it). */
    mutex_lock(&oa_call_mutex);   /* wait out any in-flight injection - see its comment */
    spin_lock(&ring_lock);
    if (!oa_dead)
        tap_release_reader();
    oa_dead  = 1;
    port_obj = NULL;
    spin_unlock(&ring_lock);
    mutex_unlock(&oa_call_mutex);

    if (proc_midi_ports)
        remove_proc_entry(".midi_ports", NULL);
    if (proc_midi_ring)
        remove_proc_entry(".midi_ring", NULL);
    if (proc_midi_ring_sources)
        remove_proc_entry(".midi_ring_sources", NULL);
    if (proc_midi_in)
        remove_proc_entry(".midi_in", NULL);

    printk(KERN_INFO "midi_bridge: unloaded\n");
}

module_init(midi_bridge_init);
module_exit(midi_bridge_exit);
