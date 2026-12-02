/*
 * nks4_dbg - generic kernel call/peek console for investigation (NOT shipped).
 *
 * Replaces one-off "call X once" modules.  Load once, then drive from userland:
 *
 *   echo 'CALL 0x59c49850 0x11'        > /proc/.nks4dbg    ResetLED(0x11)
 *   echo 'CALL <addr> a b c d'         > /proc/.nks4dbg    up to 4 args
 *   echo 'PEEK <addr> <len>'           > /proc/.nks4dbg    len <= 256
 *   echo 'HOOK <addr> <len> <hexbytes>' > /proc/.nks4dbg   logging inline hook
 *   echo 'UNHOOK <addr>|ALL'           > /proc/.nks4dbg
 *   echo 'LOG <seq>'                   > /proc/.nks4dbg    set log cursor (decimal, 0 = oldest)
 *   cat /proc/.nks4dbg                                     last result + hooks + new log
 *
 * HOOK: <len> (hex, 5..16) and <hexbytes> are the target's prologue, chosen by the
 * host tool on instruction boundaries with no relative branches in it.  The module
 * refuses unless the live bytes equal <hexbytes>, so a wrong address or build fails
 * instead of patching unknown code.  Every call is logged to a 512-entry ring
 * (EAX, EDX, ECX, two stack args, return address) and then runs unchanged.
 * Trampolines are never freed (an in-flight caller could still be inside one);
 * the cost is a page per HOOK, fine for diagnostics.
 *
 * Numbers are hex (0x optional).  CALL uses the kernel's regparm(3) ABI, which
 * is what OA.ko uses: arg1=EAX, arg2=EDX, arg3=ECX, arg4=stack.  For a C++
 * member function arg1 is `this`; for the CSTGFrontPanel LED setters `this` is
 * unused, so CALL <SetLED> 0 <code> hits the thunk with EDX=code.  NOTE the
 * shift: for those, EAX=arg1 (ignored), EDX=arg2=code.
 *
 * Guards: root-only (0600); CALL target must lie in a module's text (random
 * addresses and kernel text refused) and that module is pinned for the duration
 * of the call; PEEK uses probe_kernel_read so a bad address returns -EFAULT
 * instead of oopsing.  A bad *argument* to a valid function can still crash
 * the unit - that is inherent.
 *
 * create_proc_entry() is deferred to a work item (fails from init_module on
 * this RTAI kernel).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/delay.h>
#include <asm/cacheflush.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("diagnostic: generic CALL/PEEK/HOOK console");

typedef unsigned long (__attribute__((regparm(3))) *call4_t)(unsigned long, unsigned long,
                                                              unsigned long, unsigned long);

#define PEEK_MAX 256

static DEFINE_MUTEX(dbg_lock);
static struct proc_dir_entry *proc_dbg;
static struct work_struct setup_work;

static char last_cmd[128];
static int  last_rc = -2;              /* errno-style status of the last command */
static unsigned long last_ret;         /* CALL return value (EAX) */
static unsigned long last_addr;
static unsigned char peek_buf[PEEK_MAX];
static int  peek_len;
static const char *last_mod = "";

/* Is addr inside a module's text (core_kernel_text is not exported here, so
 * kernel text is refused)?  On success returns 1 and pins it (module_put). */
static int pin_text(unsigned long addr, struct module **pinned)
{
    struct module *m;
    int ok = 0;

    *pinned = NULL;
    preempt_disable();
    m = __module_text_address(addr);
    if (m && try_module_get(m)) {
        *pinned = m;
        last_mod = m->name;
        ok = 1;
    }
    preempt_enable();
    return ok;
}

/* ---- HOOK ------------------------------------------------------------- */
#define MAX_HOOKS 8
#define MAX_PRO   16
#define RING      512

struct hook {
    unsigned long addr;
    int len;                           /* 0 = slot free */
    unsigned char saved[MAX_PRO];
    struct module *mod;
    atomic_t hits;
};
static struct hook hooks[MAX_HOOKS];

struct log_ent { u32 seq, id, eax, edx, ecx, s0, s1, ret; };
static struct log_ent ring[RING];
static atomic_t ring_head = ATOMIC_INIT(0);
static u32 log_cursor;

static inline unsigned long disable_wp(void)
{
    unsigned long flags, cr0;
    local_irq_save(flags);
    asm volatile("mov %%cr0,%0" : "=r"(cr0));
    asm volatile("mov %0,%%cr0" :: "r"(cr0 & ~0x10000UL));
    return flags;
}

static inline void enable_wp(unsigned long flags)
{
    unsigned long cr0;
    asm volatile("mov %%cr0,%0" : "=r"(cr0));
    asm volatile("mov %0,%%cr0" :: "r"(cr0 | 0x10000UL));
    local_irq_restore(flags);
}

/* Called from the trampoline with EAX = &saved regs, EDX = slot.  Lock-free:
 * may run in any context, on any CPU.  Saved layout (pushf; pusha), as u32:
 * 0 edi 1 esi 2 ebp 3 esp 4 ebx 5 edx 6 ecx 7 eax 8 eflags 9 ret 10.. stack args */
static void __attribute__((regparm(3), used)) hook_log(const u32 *r, u32 id)
{
    u32 seq = atomic_inc_return(&ring_head);
    struct log_ent *e = &ring[seq % RING];

    atomic_inc(&hooks[id].hits);
    e->seq = 0;
    e->id = id; e->eax = r[7]; e->edx = r[5]; e->ecx = r[6];
    e->s0 = r[10]; e->s1 = r[11]; e->ret = r[9];
    wmb();
    e->seq = seq;
}

/* pushf; pusha; cld; mov eax,esp; mov edx,id; call hook_log; popa; popf;
 * <prologue>; jmp back */
#define T_ID    6
#define T_CALL  11
#define T_PRO   17

static int do_hook(const char *args)
{
    unsigned long addr, flags;
    unsigned long len;
    unsigned char want[MAX_PRO], live[MAX_PRO], patch[MAX_PRO], *t;
    struct module *m;
    char *end;
    int i, slot = -1;

    addr = simple_strtoul(args, &end, 16);
    if (end == args)
        return -EINVAL;
    args = end;
    while (*args == ' ')
        args++;
    len = simple_strtoul(args, &end, 16);
    if (end == args || len < 5 || len > MAX_PRO)
        return -EINVAL;
    args = end;
    while (*args == ' ')
        args++;
    for (i = 0; i < len; i++) {
        char b[3] = { args[0], args[0] ? args[1] : 0, 0 };
        want[i] = simple_strtoul(b, &end, 16);
        if (end != b + 2)
            return -EINVAL;
        args += 2;
    }
    last_addr = addr;

    for (i = 0; i < MAX_HOOKS; i++) {
        if (!hooks[i].len) {
            if (slot < 0)
                slot = i;
        } else if (addr + MAX_PRO > hooks[i].addr && hooks[i].addr + MAX_PRO > addr) {
            return -EEXIST;
        }
    }
    if (slot < 0)
        return -ENOSPC;
    if (!pin_text(addr, &m))
        return -EACCES;
    if (probe_kernel_read(live, (void *)addr, len)) {
        module_put(m);
        return -EFAULT;
    }
    if (memcmp(live, want, len)) {
        module_put(m);
        return -EILSEQ;
    }
    t = __vmalloc(T_PRO + len + 5, GFP_KERNEL, PAGE_KERNEL_EXEC);
    if (!t) {
        module_put(m);
        return -ENOMEM;
    }
    t[0] = 0x9C; t[1] = 0x60; t[2] = 0xFC;
    t[3] = 0x89; t[4] = 0xE0;
    t[5] = 0xBA; *(u32 *)(t + T_ID) = slot;
    t[10] = 0xE8;
    *(s32 *)(t + T_CALL) = (s32)((unsigned long)hook_log - ((unsigned long)t + T_CALL + 4));
    t[15] = 0x61; t[16] = 0x9D;
    memcpy(t + T_PRO, want, len);
    t[T_PRO + len] = 0xE9;
    *(s32 *)(t + T_PRO + len + 1) =
        (s32)((addr + len) - ((unsigned long)t + T_PRO + len + 5));
    flush_icache_range((unsigned long)t, (unsigned long)t + T_PRO + len + 5);

    memset(patch, 0x90, len);
    patch[0] = 0xE9;
    *(s32 *)(patch + 1) = (s32)((unsigned long)t - (addr + 5));

    hooks[slot].addr = addr;
    hooks[slot].len = len;
    memcpy(hooks[slot].saved, want, len);
    hooks[slot].mod = m;
    atomic_set(&hooks[slot].hits, 0);

    flags = disable_wp();
    memcpy((void *)addr, patch, len);
    enable_wp(flags);
    flush_icache_range(addr, addr + len);
    return 0;
}

static void unhook_slot(int i)
{
    unsigned long flags;

    if (!hooks[i].len)
        return;
    flags = disable_wp();
    memcpy((void *)hooks[i].addr, hooks[i].saved, hooks[i].len);
    enable_wp(flags);
    flush_icache_range(hooks[i].addr, hooks[i].addr + hooks[i].len);
    module_put(hooks[i].mod);
    hooks[i].len = 0;
}

static int do_unhook(const char *args)
{
    int i, found = 0;
    unsigned long addr = 0;

    if (strncmp(args, "ALL", 3)) {
        char *end;
        addr = simple_strtoul(args, &end, 16);
        if (end == args)
            return -EINVAL;
    }
    for (i = 0; i < MAX_HOOKS; i++)
        if (hooks[i].len && (!addr || hooks[i].addr == addr)) {
            unhook_slot(i);
            found = 1;
        }
    return found ? 0 : -ENOENT;
}

static int do_call(const char *args)
{
    unsigned long a[5] = {0, 0, 0, 0, 0};   /* a[0]=addr, a[1..4]=args */
    int n = 0;
    char *end;
    struct module *m;
    call4_t f;

    while (*args && n < 5) {
        while (*args == ' ')
            args++;
        if (!*args)
            break;
        a[n++] = simple_strtoul(args, &end, 16);
        if (end == args)
            return -EINVAL;
        args = end;
    }
    if (n < 1)
        return -EINVAL;
    if (!pin_text(a[0], &m))
        return -EACCES;

    last_addr = a[0];
    f = (call4_t)a[0];
    last_ret = f(a[1], a[2], a[3], a[4]);
    if (m)
        module_put(m);
    return 0;
}

static int do_peek(const char *args)
{
    char *end;
    unsigned long addr = simple_strtoul(args, &end, 16);
    unsigned long len;

    if (end == args)
        return -EINVAL;
    args = end;
    while (*args == ' ')
        args++;
    len = simple_strtoul(args, &end, 16);
    if (end == args || len == 0 || len > PEEK_MAX)
        return -EINVAL;
    last_addr = addr;
    peek_len = 0;
    if (probe_kernel_read(peek_buf, (void *)addr, len))
        return -EFAULT;
    peek_len = len;
    return 0;
}

static int dbg_write_proc(struct file *file, const char __user *buf,
                          unsigned long count, void *data)
{
    char kbuf[128];
    size_t n = count < sizeof(kbuf) - 1 ? count : sizeof(kbuf) - 1;
    int rc = -EINVAL;
    char *p;

    if (copy_from_user(kbuf, buf, n))
        return -EFAULT;
    kbuf[n] = '\0';
    p = strchr(kbuf, '\n');
    if (p)
        *p = '\0';

    mutex_lock(&dbg_lock);
    strlcpy(last_cmd, kbuf, sizeof(last_cmd));
    last_mod = "";
    if (!strncmp(kbuf, "CALL ", 5))
        rc = do_call(kbuf + 5);
    else if (!strncmp(kbuf, "PEEK ", 5))
        rc = do_peek(kbuf + 5);
    else if (!strncmp(kbuf, "HOOK ", 5))
        rc = do_hook(kbuf + 5);
    else if (!strncmp(kbuf, "UNHOOK ", 7))
        rc = do_unhook(kbuf + 7);
    else if (!strncmp(kbuf, "LOG ", 4)) {
        log_cursor = simple_strtoul(kbuf + 4, NULL, 10);
        rc = 0;
    }
    last_rc = rc;
    mutex_unlock(&dbg_lock);
    return count;                       /* errors are reported via read, not write(2) */
}

static int dbg_read_proc(char *page, char **start, off_t off, int count, int *eof, void *data)
{
    int len = 0, i;

    mutex_lock(&dbg_lock);
    len += snprintf(page + len, count - len,
                    "CMD=%s\nRC=%d ADDR=0x%lx MOD=%s RET=0x%lx\n",
                    last_cmd, last_rc, last_addr, last_mod, last_ret);
    for (i = 0; i < peek_len && len + 4 < count; i++)
        len += snprintf(page + len, count - len, "%02x%s", peek_buf[i],
                        (i & 15) == 15 || i == peek_len - 1 ? "\n" : " ");
    for (i = 0; i < MAX_HOOKS; i++)
        if (hooks[i].len)
            len += snprintf(page + len, count - len, "HOOK%d addr=0x%lx len=%d mod=%s hits=%d\n",
                            i, hooks[i].addr, hooks[i].len, hooks[i].mod->name,
                            atomic_read(&hooks[i].hits));
    {
        u32 head = atomic_read(&ring_head), s, start = log_cursor, last;

        if (head - start >= RING) {
            len += snprintf(page + len, count - len, "LOST %u entries\n", head - start - RING);
            start = head - RING;
        }
        last = start;
        for (s = start + 1; s <= head && len + 100 < count; s++) {
            struct log_ent *e = &ring[s % RING];
            if (e->seq != s)
                break;
            len += snprintf(page + len, count - len,
                            "#%u H%u eax=%08x edx=%08x ecx=%08x s0=%08x s1=%08x ret=%08x\n",
                            s, e->id, e->eax, e->edx, e->ecx, e->s0, e->s1, e->ret);
            last = s;
        }
        len += snprintf(page + len, count - len, "NEXT=%u HEAD=%u\n", last, head);
    }
    mutex_unlock(&dbg_lock);
    *eof = 1;
    return len;
}

static void dbg_setup(struct work_struct *w)
{
    proc_dbg = create_proc_entry(".nks4dbg", 0600, NULL);
    if (proc_dbg) {
        proc_dbg->read_proc = dbg_read_proc;
        proc_dbg->write_proc = dbg_write_proc;
    }
    printk(KERN_INFO "nks4_dbg: /proc/.nks4dbg %s\n", proc_dbg ? "ready" : "FAILED");
}

static int __init dbg_init(void)
{
    INIT_WORK(&setup_work, dbg_setup);
    schedule_work(&setup_work);
    return 0;
}

static void __exit dbg_exit(void)
{
    flush_scheduled_work();
    if (proc_dbg)
        remove_proc_entry(".nks4dbg", NULL);
    mutex_lock(&dbg_lock);
    do_unhook("ALL");
    mutex_unlock(&dbg_lock);
    msleep(200);                       /* let any in-flight trampoline caller drain */
}

module_init(dbg_init);
module_exit(dbg_exit);
