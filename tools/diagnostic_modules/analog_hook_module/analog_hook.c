/*
 * analog_hook.c - ONE-SHOT diagnostic, READ-ONLY inline hook on
 * CSTGFrontPanel::HandleAnalogController(eSTGAnalogDeviceCode, uchar, ushort)
 * in OA.ko. Sibling of switch_hook.c: identifies which analog device code each
 * physical Nautilus knob/joystick/pedal produces by counting calls per code and
 * recording the last parameters. Turn one control, `cat` twice, diff.
 *
 * Static prediction (kronosology/docs/hardware/nautilus_scan_tables.md): 7 knobs
 * = codes 8-14, joystick 1/2, aftertouch 7, pedal 27, footswitch 28, plus an
 * unidentified code 29.
 *
 * ABI (regparm(3)): EAX=this (unused), EDX=device code, ECX=param2 (uchar),
 * [esp+4 at entry]=param3 (ushort). Prologue on the Nautilus OA.ko (decrypted,
 * symbol offset 0xc290) is 55 89 e5 83 e4 f0 - verified live before patching.
 * NOTE: nks4_inject's own injected events also pass through this function and
 * are counted; do not inject while capturing.
 *
 * Usage:
 *   insmod analog_hook.ko target=0x<VA>
 *     (grep HandleAnalogControllerE20eSTGAnalogDeviceCodeht /proc/kallsyms)
 *   cat /proc/.analog_hook
 *   rmmod analog_hook      (restores the original 6 bytes)
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/proc_fs.h>
#include <asm/cacheflush.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ONE-SHOT diagnostic: read-only inline hook on CSTGFrontPanel::HandleAnalogController, counts calls per device code");

static unsigned long target = 0;
module_param(target, ulong, 0444);
MODULE_PARM_DESC(target, "Live VA of CSTGFrontPanel::HandleAnalogController");

#define SLOTS 256
static u32 counts[SLOTS];
static u32 last2[SLOTS];   /* ECX: param2 (uchar) */
static u32 last3[SLOTS];   /* stack param3 (ushort in low 16 bits) */
static volatile u32 total_calls;

#define PROLOGUE_LEN 6
static unsigned char saved_bytes[PROLOGUE_LEN];
static unsigned char *tramp;
static int installed;
static unsigned long hooked_addr;

/*
 * Trampoline (54 bytes). After pushfd+pushad the entry-time stack argument is
 * at [esp+40] (32 pushad + 4 pushfd + 4 return address). pushad/popad restore
 * every register, so EBX/EAX are free scratch.
 *   total_calls++; ebx = edx & 0xFF
 *   counts[ebx]++; last2[ebx] = ecx; last3[ebx] = [esp+40]
 */
#define OFF_TOTAL_IMM  4
#define OFF_CNT_IMM    19
#define OFF_L2_IMM     26
#define OFF_L3_IMM     37
#define OFF_PROLOGUE   43
#define OFF_JMP_REL    50
#define TRAMP_SIZE     54

static const unsigned char TRAMP_TEMPLATE[TRAMP_SIZE] = {
    0x9C,                               /* pushfd */
    0x60,                               /* pushad */
    0xFF, 0x05, 0,0,0,0,                /* inc dword [total_calls] */
    0x89, 0xD3,                         /* mov ebx, edx */
    0x81, 0xE3, 0xFF, 0x00, 0x00, 0x00, /* and ebx, 0xFF */
    0xFF, 0x04, 0x9D, 0,0,0,0,          /* inc dword [ebx*4+counts] */
    0x89, 0x0C, 0x9D, 0,0,0,0,          /* mov [ebx*4+last2], ecx */
    0x8B, 0x44, 0x24, 0x28,             /* mov eax, [esp+40] */
    0x89, 0x04, 0x9D, 0,0,0,0,          /* mov [ebx*4+last3], eax */
    0x61,                               /* popad */
    0x9D,                               /* popfd */
    0,0,0,0,0,0,                        /* saved original prologue */
    0xE9, 0,0,0,0,                      /* jmp rel32 back */
};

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

static int install_hook(unsigned long addr)
{
    unsigned long flags;
    unsigned char patch[PROLOGUE_LEN];
    s32 rel_back;

    memcpy(saved_bytes, (const void *)addr, PROLOGUE_LEN);

    if (saved_bytes[0] != 0x55 || saved_bytes[1] != 0x89 || saved_bytes[2] != 0xe5 ||
        saved_bytes[3] != 0x83 || saved_bytes[4] != 0xe4 || saved_bytes[5] != 0xf0) {
        printk(KERN_ERR "analog_hook: prologue mismatch at 0x%lx: "
               "%02x %02x %02x %02x %02x %02x (expected 55 89 e5 83 e4 f0) - "
               "wrong VA or wrong OA.ko build, refusing to hook\n",
               addr, saved_bytes[0], saved_bytes[1], saved_bytes[2],
               saved_bytes[3], saved_bytes[4], saved_bytes[5]);
        return -EINVAL;
    }

    tramp = __vmalloc(TRAMP_SIZE, GFP_KERNEL, PAGE_KERNEL_EXEC);
    if (!tramp)
        return -ENOMEM;

    memcpy(tramp, TRAMP_TEMPLATE, TRAMP_SIZE);
    *(u32 *)(tramp + OFF_TOTAL_IMM) = (u32)(unsigned long)&total_calls;
    *(u32 *)(tramp + OFF_CNT_IMM)   = (u32)(unsigned long)counts;
    *(u32 *)(tramp + OFF_L2_IMM)    = (u32)(unsigned long)last2;
    *(u32 *)(tramp + OFF_L3_IMM)    = (u32)(unsigned long)last3;
    memcpy(tramp + OFF_PROLOGUE, saved_bytes, PROLOGUE_LEN);

    rel_back = (s32)((addr + PROLOGUE_LEN) -
                     ((unsigned long)tramp + OFF_JMP_REL + 4));
    *(s32 *)(tramp + OFF_JMP_REL) = rel_back;
    flush_icache_range((unsigned long)tramp, (unsigned long)tramp + TRAMP_SIZE);

    patch[0] = 0xE9;
    *(s32 *)&patch[1] = (s32)((unsigned long)tramp - (addr + 5));
    patch[5] = 0x90;

    flags = disable_wp();
    memcpy((void *)addr, patch, PROLOGUE_LEN);
    enable_wp(flags);
    flush_icache_range(addr, addr + PROLOGUE_LEN);

    hooked_addr = addr;
    installed = 1;
    printk(KERN_INFO "analog_hook: hooked at 0x%lx\n", addr);
    return 0;
}

static void remove_hook(void)
{
    unsigned long flags;
    if (!installed)
        return;
    flags = disable_wp();
    memcpy((void *)hooked_addr, saved_bytes, PROLOGUE_LEN);
    enable_wp(flags);
    flush_icache_range(hooked_addr, hooked_addr + PROLOGUE_LEN);
    installed = 0;
    printk(KERN_INFO "analog_hook: unhooked, original bytes restored\n");
}

static struct proc_dir_entry *proc_hook;
static struct work_struct setup_work;

static int analog_hook_read_proc(char *page, char **start, off_t off,
                                 int count, int *eof, void *data)
{
    int len = 0;
    unsigned int i;

    len += snprintf(page + len, count - len,
                    "INSTALLED=%d TARGET=0x%lx TOTAL_CALLS=%u\n",
                    installed, hooked_addr, total_calls);
    for (i = 0; i < SLOTS && len + 64 < count; i++) {
        if (counts[i])
            len += snprintf(page + len, count - len,
                            "CODE=%u COUNT=%u LAST_P2=0x%02x LAST_P3=0x%04x\n",
                            i, counts[i], last2[i] & 0xff, last3[i] & 0xffff);
    }
    len += snprintf(page + len, count - len, "OK\n");

    *eof = 1;
    return len;
}

static void analog_hook_setup(struct work_struct *work)
{
    proc_hook = create_proc_entry(".analog_hook", 0444, NULL);
    if (proc_hook)
        proc_hook->read_proc = analog_hook_read_proc;
    printk(KERN_INFO "analog_hook: /proc/.analog_hook ready\n");
}

static int __init analog_hook_init(void)
{
    if (!target) {
        printk(KERN_ERR "analog_hook: target= required "
               "(grep HandleAnalogControllerE20eSTGAnalogDeviceCodeht /proc/kallsyms)\n");
        return -EINVAL;
    }
    if (install_hook(target) != 0)
        return -EINVAL;

    INIT_WORK(&setup_work, analog_hook_setup);
    schedule_work(&setup_work);
    return 0;
}

static void __exit analog_hook_exit(void)
{
    flush_scheduled_work();
    if (proc_hook)
        remove_proc_entry(".analog_hook", NULL);
    remove_hook();
    if (tramp)
        vfree(tramp);
}

module_init(analog_hook_init);
module_exit(analog_hook_exit);
