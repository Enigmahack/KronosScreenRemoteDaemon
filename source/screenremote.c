/*
 * screenremote.c  - Kronos/Nautilus framebuffer streaming daemon
 *
 * Streams /dev/fb1 over TCP port 7373 (default; set by config):
 *   Kronos 1/X/2 : 800x600, 8bpp palette-indexed
 *   Nautilus     : 800x480 visible rows of an 800x600 RGB565 little-endian
 *                  truecolor buffer. Eva renders RGB888 -> RGB565 directly.
 *                  See TechCodeManual §1 for the 16bpp architecture.
 * Mirrors fb1 to /dev/fb0 (VGA out) when /korg/rw/screenremote/.mirror_enable exists.
 *
 * Stream handshake (TCP port 7373) - two protocol versions, selected by the
 * client's hello version byte (docs/api.md is the normative description):
 *   Client -> Server: MAGIC[4]="KSCR" + ver(1) + mode(1) + fps(1) + ulen(1) + plen(1)
 *                    + username[ulen] + password[plen]
 *     ver:  0x02 = legacy (index8 + palette only; refused on RGB565 hardware)
 *           0x03 = native (pixel format negotiated, rect updates, deflate)
 *     mode: 0x01=Pull (client polls), 0x02=Change (server sends on fb change)
 *   Server -> Client (v2): MAGIC[4] + status(1) [+ w_LE16 + h_LE16 + 256xRGB8 if ok]
 *   Server -> Client (v3): MAGIC[4] + status(1) [+ w_LE16 + h_LE16 + fmt(1) + bpp(1)
 *                          + enc(1) + flags(1) + (256xRGB8 only if fmt==0) if ok]
 *     status: 0x00=ok  0x01=auth_fail/bad magic  0x02=user_not_found
 *             0x03=FORMAT_NEEDS_NEWER_VERSION  0x04=VERSION_MISMATCH
 *             (0x03/0x04 are followed by ver_min, ver_max = 0x02, 0x03)
 *   Frames (v2): [len_LE32][pixel_data] (full) or dirty-rect PackBits RLE
 *   Frames (v3): [len_LE32][enc(1)][x0_LE16][y0_LE16][w_LE16][h_LE16][data]
 *     enc: 0=raw  1=PackBits(byte-wise)  2=zlib/deflate (RFC 1950 stream)
 *     A full frame is simply the rect (0,0,w,h). Pull mode: 0xFF = full frame,
 *     0xFE = delta since last sent frame (w=h=0 rect if nothing changed).
 *
 * Control port 7374 (text line commands, newline-terminated):
 *   CTRL_PERSIST            - open a persistent session; server keeps the connection open
 *   MIRROR_ON / MIRROR_OFF  - enable / disable VGA mirror output
 *   TOUCH nx ny             - tap at normalised float coords (press + release)
 *   TOUCH_DOWN nx ny        - pen-down only
 *   TOUCH_MOVE nx ny        - pen-move (client coalesces consecutive moves)
 *   TOUCH_UP nx ny          - pen-up only
 *   BTN code                - press + release raw NKS4 button code 0-127 (no name lookup)
 *   BTN_DOWN code           - press only; held until BTN_UP, owner loss, ctrl session
 *                              close, or BTN_HOLD_MAX_S (see g_btn_held)
 *   BTN_UP code             - release only
 *   BUTTON name             - DEPRECATED: press + release a named Kronos button (btn_table[])
 *   CHORD [hold_ms] name1 name2 ...  - DEPRECATED: press left-to-right, release right-to-left
 *   WHEEL CW|CCW            - one data-wheel tick clockwise or counter-clockwise
 *   SLIDER n value          - set physical Slider n (1 - 8) to value (0 - 127)
 *   KNOB n value            - set physical RT Knob n (1 - 8) to value (0 - 127)
 *   VSLIDER value           - set value slider position (0 - 127)
 *   JOYSTICK X|Y value      - set Joystick axis to value (0 - 127)
 *   VECTOR X|Y value        - set Vector Joystick axis (0 - 127)
 *   RIBBON X|Z value        - set Ribbon controller axis (0 - 127) - Z axis unverified
 *   AFTERTOUCH value        - set keybed aftertouch (0 - 127)
 *   PEDAL value             - set assignable PEDAL jack (0 - 127)
 *   FOOTSWITCH value        - set assignable foot SWITCH jack (0 - 127)
 *   DAMPER value            - set DAMPER jack (0 - 127), ramped internally
 *   TEMPO value             - set tempo (0 - 127, maps to ~40-300bpm, non-linear), ramped internally
 *   KEY code val            - raw key inject: code 1 - 511, val 0=release 1=press
 *   REFRESH                 - force full-frame resend (clears shadow_valid)
 *   MIDI_SEND hex           - inject raw MIDI bytes (hex pairs, spaces allowed)
 *   SYSEX hex               - send SysEx (must start F0), capture response (up to 5 s)
 *                           -> SYSEX_RESP hex\n  or  ERR TIMEOUT\n
 *   MIDI_STATUS             -> MIDI_LOADED=n\nMIDI_IN=n\nMIDI_CAPTURE=n\nOK\n
 *   SS_TIMEOUT n            - set screensaver timeout at runtime (seconds; 0 = disable)
 *   STATE                   -> MODE=N EDITCTX=E BOOT=B\n
 *                            Live mode and edit context (see TechCodeManual §9).
 *                            Nautilus appends MODE_LIT=0|1 PAGE_LIT=0|1: the MODE/PAGE
 *                              button LEDs, detected from on-screen popups (lit_detect_refs.h).
 *   MODE_DETAIL             -> SOURCE=eva|pixel MODE=N EDITCTX=E EDITSLOT=S EVA_LOADED=0|1
 *                              EVA_RESOLVED=0|1\n
 *                            Richer version of STATE with source info and edit slot index.
 *   VERSION                 -> VER=x.x.x BUILD=xxx\n
 *   CAL_GET                 -> CAL <text>\n | CAL NONE\n  (owner only; touch calibration stored on unit)
 *   CAL_SET <text>          -> OK\n | ERR INVALID\n | ERR WRITE_FAILED\n
 *   MODEL                   -> FAMILY=KRONOS|NAUTILUS MODEL=<code> FB_BPP=8|16\n
 *                            Physical unit identification (see TechCodeManual §6).
 *   SYSINFO                 -> multi-line key=value block terminated by OK\n
 *                            (UPTIME, LOAD, MEM_*, CPU_*, AUDIO_*, DISK_*, USB_*, TEMP*, FAN*,
 *                              MODE, EDITCTX, MODEL_FAMILY, MODEL, MODEL_CPU)
 *
 * UDP discovery port 7372 (fixed, never configurable):
 *   Client sends: "KSCR?" (5+ bytes)
 *   Daemon replies: "KSCR SP=<stream_port> CP=<ctrl_port> MIDI=<0|1> FAMILY=<KRONOS|NAUTILUS> PROTO=3 FMT=<INDEX8|RGB565LE> GEOM=<w>x<h>\n"
 *
 * Access control: ctrl commands are only accepted from the authenticated stream client's IP.
 *   Control connections are rejected if no authenticated stream client is connected.
 *
 * Startup: /korg/rw/kronosmods_init launches this via OA.clonos.rc (rooted) or inittab/clontab.
 * Config: /korg/rw/screenremote/screenremote.cfg  (stream_port, ctrl_port, screensaver_timeout)
 * All runtime files live under /korg/rw/screenremote/ (binary, extracted .ko modules, config, flag files).
 *
 * Boot-safety: /korg/rw/HD/ScreenRemote/.boot is written at startup and deleted only once the
 * framebuffer, network, and listeners are all up AND every deferred module load has reached a
 * terminal state.  If it exists on entry the previous boot did not complete cleanly, so the
 * kernel modules are skipped for that boot and the unit comes up module-free.
 *
 * The flag is CLEARED on any successful startup, including that module-free recovery boot - this
 * is deliberate, not an oversight.  It means a module bug that only bites intermittently costs one
 * degraded boot and then self-heals, rather than latching the unit into module-free mode until
 * someone notices and intervenes over FTP.  The trade-off is that a DETERMINISTIC boot-hang (say
 * an OA build midi_bridge can never tap) produces an alternating brick -> recovery -> brick ->
 * recovery cycle.  That is the intended failure mode: every other boot is a working, FTP-reachable
 * unit, which is what makes the escape hatch below usable at all.
 *
 * To break out of that cycle permanently, create the /korg/rw/HD/_nomod folder over FTP on one of
 * the recovery boots (see the kill-switch in main()) - that disables module loading on EVERY boot
 * until the folder is removed.  Deleting .boot by hand only skips the current boot's guard; it is
 * not the way to make a fix stick.
 *
 * Front-panel injection uses nks4_inject.ko, which calls OA's real CSTGFrontPanel handlers
 * (HandleSwitchEvent, HandleTouchPanel, HandleRotary, HandleAnalogController) via /proc/.nks4inject,
 * delivering bit-for-bit hardware-equivalent behavior. See TechCodeManual §3 for the injection
 * architecture and rtf5 fallback behavior.
 */

#define _GNU_SOURCE   /* for sched_setaffinity / CPU_SET */
#include <sched.h>
#include <sys/resource.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>
#include <stdarg.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/mount.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <sys/wait.h>
#include <dirent.h>
#include <linux/fb.h>
#include <linux/uinput.h>
#include <sys/syscall.h>
#include <elf.h>
#include "palette_data.h"
#include "miniz.h"          /* zlib-format deflate for the v3 RGB565 stream (MIT, miniz.LICENSE) */
#include "mode_detect_refs.h"
#include "lit_detect_refs.h"
#include "vkbd_ko.h"
#include "midi_bridge_ko.h"
#include "midi_tcp_bin.h"
#include "nks4_inject_ko.h"
#include "eva_mode_ko.h"
#include "mode_page_hook_ko.h"

/* Optional, interim compile-time boot-splash fallback - see
 * tools/extract_boot_splash.py's --header option and load_boot_splash()
 * below. Unlike the other embedded-header includes above, this one is
 * genuinely optional: a fresh checkout with no generated
 * boot_splash_data.h (the normal case - it's gitignored, see .gitignore)
 * builds identically to before this feature existed, just without the
 * fallback. __has_include is a GCC extension available since GCC 5; this
 * project already requires GCC. */
#if __has_include("boot_splash_data.h")
#include "boot_splash_data.h"
#define HAVE_EMBEDDED_BOOT_SPLASH 1
#endif

/*  Keyboard injection (uinput fallback) */
#define KBD_EV_SYN  0
#define KBD_EV_KEY  1

/*  Version */
#define SCREENREMOTE_VERSION "3.1.6"
#ifndef BUILD_ID
#define BUILD_ID "dev"
#endif

/* Config */
#define SCREENREMOTE_DIR  "/korg/rw/screenremote"
#define VKBD_KO           SCREENREMOTE_DIR "/vkbd.ko"
#define MIDI_BRIDGE_KO    SCREENREMOTE_DIR "/midi_bridge.ko"
#define MIDI_TCP_BIN      SCREENREMOTE_DIR "/midi_tcp"
#define NKS4_INJECT_KO    SCREENREMOTE_DIR "/nks4_inject.ko"
#define EVA_MODE_KO       SCREENREMOTE_DIR "/eva_mode.ko"
#define MODE_PAGE_HOOK_KO SCREENREMOTE_DIR "/mode_page_hook.ko"

#define FB_SRC       "/dev/fb1"
#define FB_DST       "/dev/fb0"
#define STREAM_PORT  7373       /* default; overridden by config file */
#define CTRL_PORT    7374       /* default; overridden by config file */
#define DISC_PORT    7372       /* fixed UDP discovery port - never configurable */
#define CFG_PATH     SCREENREMOTE_DIR "/screenremote.cfg"
#define MIRROR_FLAG  SCREENREMOTE_DIR "/.mirror_enable"

/* FTP-visible log/diagnostic folder.  /korg/rw/HD maps to the FTP root on an
 * unrooted Kronos, and this is the official ScreenRemote log folder (matches the
 * install scripts' diag_dir).  Created and chowned to the Kronos user (uid/gid
 * 500) at startup so files we drop here - notably the .boot self-recovery flag -
 * can be deleted over FTP without shell access. */
#define LOG_DIR      "/korg/rw/HD/ScreenRemote"
#define BOOT_FLAG    LOG_DIR "/.boot"
#define RTF5_FALLBACK_LOG  LOG_DIR "/rtf5_fallback.log"

/* Kronos FTP/user account owns the log folder so its contents are FTP-deletable. */
#define KRONOS_UID   500
#define KRONOS_GID   500

static int  g_stream_port = STREAM_PORT;
static int  g_ctrl_port   = CTRL_PORT;
#define PAL_ENTRIES  256
#define FPS_MAX      15
#define MODE_PULL    0x01
#define MODE_CHANGE  0x02

static const uint8_t MAGIC[4] = {'K','S','C','R'};

/*  Framebuffer state */
static int       fb1_fd = -1,  fb0_fd = -1;
static uint8_t  *fb1_map = NULL, *fb0_map = NULL;
static uint32_t  fb1_stride, fb0_stride;
static uint32_t  fb_w, fb_h;           /* 800, 600 */
static uint32_t  frame_bytes;          /* fb_w * fb_h */

/* Nautilus fb1 architecture: See TechCodeManual §1 for the Nautilus/Kronos
 * framebuffer differences and the two-buffer approach (fb1_hw_map vs. fb1_shadow). */
static int       fb1_native_bpp = 8;
static uint8_t  *fb1_hw_map = NULL;
static uint32_t  fb1_hw_stride = 0;
static uint8_t  *fb1_shadow = NULL;

/*  Native (v3) stream state - see the "Native (v3) stream" block after send_frame()
 * for the code. The stream geometry is the VISIBLE panel, which on the Nautilus
 * is 800x480 out of an 800x600 buffer (rows >= 480 are never drawn - the
 * physical panel is WVGA; the existing touch_y_range scaling below already
 * assumes the same 480). stream_height= in screenremote.cfg overrides. */
#define STREAM_FMT_INDEX8    0   /* 1 byte/pixel palette index + 256xRGB8 palette */
#define STREAM_FMT_RGB565LE  1   /* 2 bytes/pixel, little-endian RRRRRGGGGGGBBBBB */
#define STREAM_ENC_RAW       0
#define STREAM_ENC_PACKBITS  1
#define STREAM_ENC_DEFLATE   2   /* zlib/RFC 1950 stream, miniz level 1 */
#define STREAM_V3_HDR        9   /* enc(1) + x0,y0,w,h (4 x LE16) */
#define NAUTILUS_VISIBLE_ROWS 480
static uint8_t   g_stream_fmt = STREAM_FMT_INDEX8;
static uint8_t   g_stream_enc = STREAM_ENC_PACKBITS;
static uint32_t  g_stream_w = 0, g_stream_h = 0;   /* visible geometry sent to v3 clients */
static uint32_t  g_stream_bpp = 8;
static uint32_t  g_stream_pitch = 0;               /* bytes per stream row = w*bpp/8 */
static uint32_t  g_stream_frame_bytes = 0;
static int       g_stream_height_cfg = 0;          /* stream_height= override, 0 = auto */
static int       g_cpu_affinity_cfg  = 0;          /* cpu_affinity= bitmask override, 0 = auto */
static uint8_t  *v3_shadow  = NULL;   /* last frame sent to the v3 client, native pitch */
static uint8_t  *v3_staging = NULL;   /* this tick's capture (+ boot compositing) */
static uint8_t  *v3_enc     = NULL;   /* encode scratch: STREAM_V3_HDR + compressBound */
static size_t    v3_enc_cap = 0;
static int       v3_shadow_valid = 0;
static uint8_t   client_ver = 2;      /* hello version byte of the connected stream client */
static int       v3_pull_pending = 0; /* pull request deferred by the byte-rate cap: 0/0xFF/0xFE */

/* Byte-rate cap (token bucket). On Nautilus, prevents streaming bursts from
 * crowding the front-panel link (see TechCodeManual §10). Default on Nautilus is
 * 24 Mbps; Kronos default is unlimited. Overridable via stream_max_kbps= in config. */
#define NAUTILUS_DEFAULT_MAX_KBPS 24000
static int       g_stream_max_kbps = -1;          /* -1 = not configured, pick per hardware */
static double    g_bucket_bytes = 0;              /* tokens available right now, in bytes */
static struct timespec g_bucket_t;                /* last refill time */

/* Device identity - see detect_device_model()'s own header comment (right
 * after fb1_open() below) for how these are derived and cached. g_model_cpu
 * holds the raw /proc/cpuinfo "model name" string (may contain spaces); the
 * other two are fixed, space-free tokens safe to embed in a single-line
 * space-separated ctrl reply. */
static char      g_model_family[16] = "UNKNOWN";
static char      g_model_code[24]   = "UNKNOWN";
static char      g_model_cpu[64]    = "";
static char      g_board_vendor[32] = "";   /* /sys/class/dmi/id/board_vendor, "" if unavailable */
static char      g_board_name[48]   = "";   /* /sys/class/dmi/id/board_name */
static char      g_bios_version[32] = "";   /* /sys/class/dmi/id/bios_version */
static int       g_panel_hwver      = -1;   /* /proc/OmapNKS4HardwareVersion (panel subsystem), -1 unknown */

/* CPU topology from /sys/devices/system/cpuN/topology, cached for affinity
 * assignment (see TechCodeManual §8). Reported in MODEL/SYSINFO. */
static int           g_cpu_logical = 0;    /* online logical CPUs */
static int           g_cpu_cores   = 0;    /* distinct physical core ids */
static int           g_cpu_threads = 0;    /* logical per core (1 = no HT) */
static unsigned long g_cpu_daemon_mask = 0;/* affinity this daemon settled on */
static unsigned long g_cpu_rt_mask = 0;    /* CPUs hosting RTAI tasks (from /proc/rtai/scheduler) */

/* Boot-splash compositing state (see apply_boot_splash()/load_boot_splash()/
 * send_frame(), all further down) - declared up here alongside the other
 * framebuffer state since send_frame() (pull mode's direct sender, defined
 * not far below) needs g_boot_splash directly, ahead of where the rest of
 * the boot-gate machinery is declared. update_boot_state() frees
 * g_boot_splash the moment the gate clears. */
static uint8_t  *g_boot_splash      = NULL;
static uint32_t  g_boot_splash_w    = 0;
static uint32_t  g_boot_splash_rows = 0;


static uint16_t  pal_r[PAL_ENTRIES];   /* raw palette - used for streaming handshake */
static uint16_t  pal_g[PAL_ENTRIES];
static uint16_t  pal_b[PAL_ENTRIES];
static uint16_t  pal_t[PAL_ENTRIES];

static uint8_t  *shadow  = NULL;       /* last-sent frame, fb_w*fb_h bytes */
static uint8_t  *staging = NULL;       /* current-tick capture of fb1, fb_w*fb_h bytes */
static uint8_t  *rle_buf = NULL;       /* PackBits encode scratch, 2*frame_bytes */
static int       shadow_valid = 0;

/* Mirror state */
static int       mirror_on = 0;
/* Dirty-row tracking for do_mirror() - see its header comment.  Declared up
 * here, not next to do_mirror(), because ss_reset() and fb0_open()/fb0_close()
 * all sit earlier in the file and every one of them has to be able to
 * invalidate the shadow. */
static uint8_t  *mirror_shadow = NULL;   /* last frame written to fb0 (frame_bytes) */
static int       mirror_shadow_valid = 0;/* 0 = repaint every row unconditionally */

/* Screensaver (VGA/fb0 only) */
#define SS_TIMEOUT_DEF  300   /* seconds idle before blanking; 0=disabled */
#define SS_CHECK_S        5   /* how often to sample fb1 for changes */
#define SS_SAMPLE_N      16   /* pixel positions sampled per check */

static int      g_ss_timeout  = SS_TIMEOUT_DEF;
static int      ss_active     = 0;    /* 1 = fb0 is currently blanked */
static time_t   ss_last_chg   = 0;   /* last time fb1 pixels changed */
static time_t   last_ss_chk   = 0;
static uint8_t  ss_prev[SS_SAMPLE_N];
static int      ss_prev_valid = 0;

/* Touch calibration: pixel -> 8-bit ADC per axis. Kronos defaults below.
 * Nautilus HORIZONTAL pair shared; VERTICAL pair differs due to display scaling.
 * See TechCodeManual §2 for why and how. Overridable via screenremote.cfg. */
static int g_touch_x_offset = 10;   /* pixels added to x before ADC scaling      */
static int g_touch_x_range  = 813;  /* total pixel span -> ADC 0-255             */
static int g_touch_y_offset = 20;   /* pixels added to y before ADC scaling      */
static int g_touch_y_range  = 638;  /* total pixel span -> ADC 0-255             */

/* Nautilus HORIZONTAL touch constants. See TechCodeManual §2 for calibration
 * methodology and why these differ from Kronos values. NOT applied to Kronos. */
#define NAUTILUS_TOUCH_X_RANGE   857
#define NAUTILUS_TOUCH_X_OFFSET   24
static int g_touch_x_range_from_config  = 0;
static int g_touch_x_offset_from_config = 0;

/* Nautilus VERTICAL touch constants. See TechCodeManual §2 for calibration
 * methodology, physical mismatch reasons, and caveats about Eva's calibration
 * affecting these values. Overridable via screenremote.cfg on per-unit basis. */
#define NAUTILUS_TOUCH_Y_RANGE   570
#define NAUTILUS_TOUCH_Y_OFFSET   29
/* Set once read_config() has seen an explicit touch_y_range= / touch_y_offset=
 * line, so the Nautilus defaults above never override a per-unit config value
 * (digitizers vary, and Eva's margins are themselves user-writable from
 * Global > Touch Panel Calibration). */
static int g_touch_y_range_from_config  = 0;
static int g_touch_y_offset_from_config = 0;

/* Pad-tap detection: touch (x,y) in framebuffer pixel space -> PADCHORD.
 * Regions derived via linear regression on calibration data, quantized to
 * 8 uniform boxes. All 8 pads share one row (Y constant, X varies) in
 * left-to-right order matching PADCHORD's pad_index. Detection defaults off. */
#define NUM_PAD_REGIONS 8
struct pad_region { int x0, y0, x1, y1; };
static struct pad_region g_pad_regions[NUM_PAD_REGIONS] = {
    {   3, 144,  96, 478 }, { 103, 144, 196, 478 },
    { 203, 144, 296, 478 }, { 303, 144, 396, 478 },
    { 402, 144, 495, 478 }, { 502, 144, 595, 478 },
    { 602, 144, 695, 478 }, { 702, 144, 795, 478 },
};
static int g_padmap_enabled = 0;
static int g_active_pad = -1;          /* pad currently held down, or -1 */
static struct timespec g_chord_down_time;  /* when g_active_pad's trigger was sent */
/* Minimum time (ms) a PADCHORD trigger must be held before its release is
 * sent - see inject_touch()'s pen-up handler for why this exists. */
#define PADCHORD_MIN_HOLD_MS 80
/* Backstop (s): force-release a held pad if nothing has released it by hand
 * (overlapping TOUCH_DOWN and PADMAP_OFF already do). Prevents stranding a
 * chord indefinitely when a client disconnects between TOUCH_DOWN and TOUCH_UP. */
#define PADCHORD_MAX_HOLD_S 10
static int g_last_touch_x = -1, g_last_touch_y = -1;   /* for LASTTOUCH calibration query */
/* Diagnostic trail of the last type==1 (pen-down) gate evaluation, for
 * debugging why a real client's tap doesn't fire PADCHORD when our own
 * synthetic TOUCH_DOWN/TOUCH_UP tests do - -1 for each means "no pen-down
 * has been evaluated yet since this daemon started". */
static int g_last_touch_type = -1;
static int g_last_gate_pads_page = -1, g_last_gate_pad_play = -1;
static int g_last_gate_chord_assign = -1, g_last_gate_hit = -1;

/* Minimum real wall-clock gap enforced between successive touch injections
 * (TOUCH's own down+up pair, and each TOUCH_DOWN/TOUCH_MOVE/TOUCH_UP from a
 * client-driven drag) - see touch_pace()'s own comment by inject_touch(). */
#define TOUCH_MIN_INTERVAL_MS 30

/* Mode state */
static uint32_t g_mode        = 0;   /* 0=init 1=Setlist 2=Combi 3=Program
                                         4=Sequence 5=Sampling 6=Global 7=Disk */
static int g_eva_mode_loaded  = 0;   /* 1 once eva_mode.ko is loaded (see load_eva_mode_module()) */
static int g_sm_pommi_resolve_pending = 0;  /* 1 = still trying to autodetect sm_pommi_addr; retry from main loop - see resolve_eva_sm_pommi_addr() */

/* Sysinfo CPU snapshot (populated on-demand, only while connected) */
typedef struct {
    unsigned long user, nice, sys, idle, iowait, irq, softirq;
} cpu_snap_t;
#define SI_NCPU 8
static cpu_snap_t g_si_prev[SI_NCPU + 1]; /* [0]=aggregate  [1..SI_NCPU]=per-cpu  */
static int        g_si_prev_valid = 0;

/* Front-panel injection: nks4_inject.ko calls OA's real CSTGFrontPanel::Handle*
 * methods directly (see header comment above) - this replaces the old /dev/rtf5
 * packet-write approach entirely, not just for touch. */
static int nks4_fd      = -1;  /* fd to /proc/.nks4inject O_WRONLY */
static int g_nks4_loaded = 0;  /* 1 once nks4_inject.ko is loaded and nks4_fd is open */
static int g_nks4_load_pending = 0;  /* 1 = early load found OA not-yet-Live; retry from main loop */

/* mode_page_hook.ko: permanent read-only HandleSwitchEvent hook counting
 * MODE/PAGE button presses - lit_state()'s press trigger. NAUTILUS ONLY -
 * those popup-toggle buttons don't exist on Kronos, which has discrete
 * mode-select buttons and its own eva_mode.ko-based mode-state monitoring
 * instead; those buttons happen to share the same eSTGButtonCode numbers
 * this hook watches (COMBI=1, PROGRAM=2). Loaded once from the main loop,
 * gated on g_model_family=="NAUTILUS" && g_nks4_loaded (see the check right
 * before the sm_pommi_addr retry block). Left 0 forever on Kronos. */
static int g_mode_page_hook_loaded = 0;
/* Set on the first try_load_mode_page_hook() call, success or not: the load
 * is attempted exactly once per daemon run, so a permanent failure can't
 * turn into a per-tick extract/fsync/init_module/log loop. */
static int g_mode_page_hook_attempted = 0;

/* lit_state()'s cache of the screen-detected Nautilus MODE/PAGE LED state.
 * g_lit_dirty: a v3 dirty rect touched a template region since the last
 * detection (set in v3_update()). g_lit_tracked: a change-mode v3 client is
 * diffing every frame, so g_lit_dirty can be trusted; set per main-loop
 * tick. g_lit_presses: last MODE_PRESSES+PAGE_PRESSES seen from the hook. */
static int      g_lit_dirty   = 1;
static int      g_lit_tracked = 0;
static int      g_lit_mode    = 0;
static int      g_lit_page    = 0;
static unsigned g_lit_presses = 0;

/* rtf5 degraded fallback - see header comment above for what this is and its known
 * limitations.  Only entered once nks4_inject.ko has been permanently given up on for
 * this boot (see nks4_give_up() / the main loop's retry block). */
static int touch_fd = -1;              /* fd to /dev/rtf5 O_WRONLY, opened on first use */
static int g_rtf5_fallback_active = 0; /* 1 once nks4_inject has been given up on and rtf5 is in use */
static int g_tempo_value = -1;   /* last value TEMPO commanded, -1 = unknown (see nks4_analog_ramp) */
static int g_damper_value = -1;  /* last value DAMPER commanded, -1 = unknown */
static int vkbd_fd  = -1;  /* fd to /proc/.vkbd (vkbd.ko virtual keyboard) */
static int kbd_fd   = -1;  /* fd to physical USB keyboard evdev node (fallback) */
static int midi_in_fd    = -1;  /* fd to /proc/.midi_in (MIDI injection) */
static int midi_cap_fd   = -1;  /* TCP socket to midi_tcp child on localhost */
static pid_t midi_cap_pid = -1;
static int midi_owner_fd = -1;
static int midi_owner_dirty = 0;
static int g_midi_loaded = 0;
static int g_midi_load_pending = 0;  /* 1 = load midi_bridge once EVA UI is up */
/* Calibration mode: if /korg/rw/screenremote/.fbcurve exists at startup, log the
 * framebuffer non-black% + distinct-color count every second to fbcurve.log and
 * NEVER load midi_bridge.  A totally brick-safe reboot (the hazardous tap never
 * fires) that captures the real loading->UI transition, so the EVA-ready threshold
 * can be set from data instead of a guess.  Remove the flag file to go live. */
static int g_fbcurve_cal = 0;
#define FBCURVE_FLAG SCREENREMOTE_DIR "/.fbcurve"
#define FBCURVE_LOG  SCREENREMOTE_DIR "/fbcurve.log"
#define MIDI_TCP_PORT 9875

/* Button table - flat NKS4 hardware scan code (0-127), NOT the old rtf5 (dev,code)
 * pair.  This is the exact eSTGButtonCode value CSTGFrontPanel::HandleSwitchEvent
 * dispatches on - ground-truthed two independent ways that agree exactly:
 *   1. Live capture via the Kronos's own NKS4 test/calibration mode (every code
 *      below was read directly off the front panel by pressing each physical
 *      button once with test mode active).
 *   2. Cross-checked against OA.ko's own ButtonPressHandler disassembly - e.g.
 *      codes 53/54 (Timbre Track / Audio) land on the two ChangeControlSurfaceMode
 *      switch cases, code 9 (Help) sets a status flag bit, code 44 (Tap Tempo)
 *      calls SendKarmaCCToKG - all consistent with the physical function.
 * INC/DEC codes were captured separately (see their own entry below) after the
 * main pass, not reused from the old, unrelated rtf5 dev/code guess. */
struct btn_def { const char *name; uint32_t code; };
static const struct btn_def btn_table[] = {
    /* Exit / Enter */
    { "EXIT",           8 },
    { "ENTER",          23 },
    /* Mode select (Radio group) */
    { "SETLIST",        7 },
    { "COMBI",          1 },
    { "PROGRAM",        2 },
    { "SEQUENCE",       3 },
    { "SAMPLING",       4 },
    { "GLOBAL",         5 },
    { "DISK",           6 },
    /* Utility */
    { "HELP",           9 },
    { "COMPARE",        10 },
    { "RESET",          75 },   /* ResetControls */
    /* Number pad */
    { "NUM0",           11 },
    { "NUM1",           12 },
    { "NUM2",           13 },
    { "NUM3",           14 },
    { "NUM4",           15 },
    { "NUM5",           16 },
    { "NUM6",           17 },
    { "NUM7",           18 },
    { "NUM8",           19 },
    { "NUM9",           20 },
    { "NUM_DASH",       21 },
    { "NUM_DOT",        22 },
    /* Mix Play buttons (PlayMute 1-8) */
    { "MP1",            58 },
    { "MP2",            59 },
    { "MP3",            60 },
    { "MP4",            61 },
    { "MP5",            62 },
    { "MP6",            63 },
    { "MP7",            64 },
    { "MP8",            65 },
    /* Mix Select buttons */
    { "MS1",            66 },
    { "MS2",            67 },
    { "MS3",            68 },
    { "MS4",            69 },
    { "MS5",            70 },
    { "MS6",            71 },
    { "MS7",            72 },
    { "MS8",            73 },
    /* Bank buttons */
    { "BANK_IA",        24 },
    { "BANK_IB",        25 },
    { "BANK_IC",        26 },
    { "BANK_ID",        27 },
    { "BANK_IE",        28 },
    { "BANK_IF",        29 },
    { "BANK_IG",        30 },
    { "BANK_UA",        31 },
    { "BANK_UB",        32 },
    { "BANK_UC",        33 },
    { "BANK_UD",        34 },
    { "BANK_UE",        35 },
    { "BANK_UF",        36 },
    { "BANK_UG",        37 },
    /* Sequencer controls */
    { "SEQ_PAUSE",      38 },
    { "SEQ_REW",        39 },
    { "SEQ_FF",         40 },
    { "SEQ_LOCATE",     41 },
    { "SEQ_REC",        42 },
    { "SEQ_START",      43 },   /* also STOP - same physical button */
    { "TAP_TEMPO",      44 },
    /* Sampling controls */
    { "SMPL_REC",       45 },
    { "SMPL_START",     46 },
    /* Channel strip / control surface */
    { "MIX_KNOBS",      74 },   /* MixerKnobs */
    /* SOLO fires on release; daemon sends press+release so release triggers it */
    { "SOLO",           76 },
    { "MODULE_CONTROL", 47 },
    { "KARMA_ONOFF",    48 },
    { "KARMA_LATCH",    49 },
    { "DRUM_TRACK",     50 },
    /* Captured twice under two different labels ("PanelSW+/-" in the first pass,
     * "INC/DEC" in a dedicated follow-up capture) - same codes both times, so
     * this is one physical button pair, not two.  INC/DEC is the name both the
     * C# and Python clients already send (BTN_Inc/BTN_Dec, left-panel INC/DEC),
     * so that's the name that ships. */
    { "INC",            51 },
    { "DEC",            52 },
    { "TIMBRE_TRACK",   53 },
    { "AUDIO_TRACK",    54 },
    { "EXT_TRACK",      55 },
    { "RTKNOBS_KARMA",  56 },   /* "RT Knobs/Karma" control-surface page select */
    { "TONE_ADJUST",    57 },
    { "SW1",            77 },
    { "SW2",            78 },
    { NULL, 0u }
};

/* rtf5 fallback button table - the pre-1.10.0 (dev,code) pairs written straight into
 * OA's rtf5 packet, from the last commit before rtf5 removal (904531c).  This is a
 * COMPLETELY SEPARATE code space from btn_table[]'s flat NKS4 scan codes above - do not
 * cross-reference the two.  Only names that existed before nks4_inject replaced rtf5 are
 * here; buttons added afterwards (MODULE_CONTROL, KARMA_ONOFF, KARMA_LATCH, DRUM_TRACK,
 * TIMBRE_TRACK, AUDIO_TRACK, EXT_TRACK, RTKNOBS_KARMA, TONE_ADJUST, SW1, SW2) have no rtf5
 * equivalent and fall through to "ERR RTF5_UNSUPPORTED\n" in fallback mode - see
 * rtf5_find_btn(). */
struct rtf5_btn_def { const char *name; uint32_t dev; uint32_t code; };
static const struct rtf5_btn_def rtf5_btn_table[] = {
    { "EXIT",       0x06u, 0x02u },
    { "ENTER",      0x06u, 0x10u },
    { "SETLIST",    0x07u, 0x0eu },
    { "COMBI",      0x07u, 0x08u },
    { "PROGRAM",    0x07u, 0x09u },
    { "SEQUENCE",   0x07u, 0x0au },
    { "SAMPLING",   0x07u, 0x0bu },
    { "GLOBAL",     0x07u, 0x0cu },
    { "DISK",       0x07u, 0x0du },
    { "HELP",       0x08u, 0x00u },
    { "COMPARE",    0x08u, 0x01u },
    { "RESET",      0x08u, 0x02u },
    { "NUM_DASH",   0x06u, 0x05u },
    { "NUM0",       0x06u, 0x06u },
    { "NUM_DOT",    0x06u, 0x04u },
    { "NUM1",       0x06u, 0x07u },
    { "NUM2",       0x06u, 0x08u },
    { "NUM3",       0x06u, 0x09u },
    { "NUM4",       0x06u, 0x0au },
    { "NUM5",       0x06u, 0x0bu },
    { "NUM6",       0x06u, 0x0cu },
    { "NUM7",       0x06u, 0x0du },
    { "NUM8",       0x06u, 0x0eu },
    { "NUM9",       0x06u, 0x0fu },
    { "INC",        0x06u, 0x00u },
    { "DEC",        0x06u, 0x01u },
    { "MP1",        0x04u, 0x00u },
    { "MP2",        0x04u, 0x01u },
    { "MP3",        0x04u, 0x02u },
    { "MP4",        0x04u, 0x03u },
    { "MP5",        0x04u, 0x04u },
    { "MP6",        0x04u, 0x05u },
    { "MP7",        0x04u, 0x06u },
    { "MP8",        0x04u, 0x07u },
    { "MS1",        0x05u, 0x00u },
    { "MS2",        0x05u, 0x01u },
    { "MS3",        0x05u, 0x02u },
    { "MS4",        0x05u, 0x03u },
    { "MS5",        0x05u, 0x04u },
    { "MS6",        0x05u, 0x05u },
    { "MS7",        0x05u, 0x06u },
    { "MS8",        0x05u, 0x07u },
    { "BANK_IA",    0x09u, 0x00u },
    { "BANK_IB",    0x09u, 0x01u },
    { "BANK_IC",    0x09u, 0x02u },
    { "BANK_ID",    0x09u, 0x03u },
    { "BANK_IE",    0x09u, 0x04u },
    { "BANK_IF",    0x09u, 0x05u },
    { "BANK_IG",    0x09u, 0x06u },
    { "BANK_UA",    0x09u, 0x07u },
    { "BANK_UB",    0x09u, 0x08u },
    { "BANK_UC",    0x09u, 0x09u },
    { "BANK_UD",    0x09u, 0x0au },
    { "BANK_UE",    0x09u, 0x0bu },
    { "BANK_UF",    0x09u, 0x0cu },
    { "BANK_UG",    0x09u, 0x0du },
    { "SEQ_START",  0x0bu, 0x00u },
    { "SEQ_REC",    0x0bu, 0x01u },
    { "SEQ_LOCATE", 0x0bu, 0x02u },
    { "SEQ_FF",     0x0bu, 0x03u },
    { "SEQ_REW",    0x0bu, 0x04u },
    { "SEQ_PAUSE",  0x0bu, 0x05u },
    { "TAP_TEMPO",  0x0bu, 0x06u },
    { "SMPL_REC",   0x0au, 0x00u },
    { "SMPL_START", 0x0au, 0x01u },
    { "MIX_KNOBS",  0x07u, 0x05u },
    { "SOLO",       0x07u, 0x06u },
    { NULL, 0u, 0u }
};

static const struct rtf5_btn_def *rtf5_find_btn(const char *name)
{
    const struct rtf5_btn_def *b;
    for (b = rtf5_btn_table; b->name; b++)
        if (strcmp(name, b->name) == 0) return b;
    return NULL;
}

/* Access control */
/* IP (network byte order) of the current stream client - the only host allowed
 * to send mutating control commands (read-only diagnostic queries are exempt,
 * see the ctrl accept path).  0 = no stream client connected (all ownership
 * checks fail closed). */
static uint32_t g_ctrl_allowed_ip = 0;

static void midi_publish_owner(void)
{
    ssize_t n;
    if (midi_owner_fd < 0 || !midi_owner_dirty)
        return;
    n = write(midi_owner_fd, &g_ctrl_allowed_ip, sizeof(g_ctrl_allowed_ip));
    if (n == (ssize_t)sizeof(g_ctrl_allowed_ip)) {
        midi_owner_dirty = 0;
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return;
    } else {
        fprintf(stderr, "screenremote: MIDI owner pipe failed\n");
        close(midi_owner_fd);
        midi_owner_fd = -1;
        midi_owner_dirty = 0;
        if (midi_cap_pid > 0) kill(midi_cap_pid, SIGTERM);
    }
}

static void set_control_owner(uint32_t ip)
{
    if (g_ctrl_allowed_ip == ip)
        return;
    if (midi_owner_fd >= 0 && midi_owner_dirty) {
        midi_publish_owner();
        if (midi_owner_dirty) {
            fprintf(stderr, "screenremote: MIDI owner pipe stalled\n");
            close(midi_owner_fd);
            midi_owner_fd = -1;
            midi_owner_dirty = 0;
            if (midi_cap_pid > 0) kill(midi_cap_pid, SIGTERM);
        }
    }
    g_ctrl_allowed_ip = ip;
    midi_owner_dirty = 1;
    midi_publish_owner();
}

/* IP that established the current persistent ctrl_fd (CTRL_PERSIST), captured
 * once at accept time. handle_ctrl_persistent_data() services ctrl_fd on every
 * select() wakeup without re-checking who owns it, so without comparing this
 * against the (possibly since-changed) g_ctrl_allowed_ip before each service
 * call, a client that loses ownership - superseded by a new stream client,
 * disconnected, or bumped by an IP rebind - keeps injecting BUTTON/TOUCH/etc.
 * through its still-open persistent session indefinitely (found 2026-07-16). */
static uint32_t g_ctrl_persist_ip = 0;

/* Currently bound listen address (network byte order). Tracked so we can
 * detect IP changes and rebind the stream/ctrl listeners. */
static uint32_t g_bound_ip = INADDR_ANY;

/* Largest control line we accept.  Sized to hold the biggest legitimate command
 * as contiguous hex: MIDI_SEND / SYSEX carry up to a 4096-byte payload (the cap
 * their decode buffers mb[]/sb[] enforce), i.e. "MIDI_SEND " + 4096*2 hex chars,
 * plus slack for the command word and a few spaces.  A line longer than this is
 * rejected with "ERR LINE_TOO_LONG\n" rather than silently truncated - the old
 * 2048-byte buffers quietly dispatched a corrupted command for any large
 * payload, which the mb[4096]/sb[4096] decode buffers implied was supported. */
#define CTRL_LINE_MAX 8320

/* Persistent control connection */
static int  ctrl_fd     = -1;   /* accepted persistent ctrl socket, -1 if none */
static char ctrl_lb[CTRL_LINE_MAX]; /* partial line accumulation buffer */
static int  ctrl_lb_n   = 0;    /* bytes in ctrl_lb (excludes the newline) */
static int  ctrl_lb_overflow = 0;   /* 1 = current line exceeded ctrl_lb; reject at newline */

/* TOUCH_MOVE coalescing for handle_ctrl_persistent_data() - see its own
 * comment for why this exists (a drag's queued TOUCH_MOVE backlog was
 * delaying the release that follows it, each one paying touch_pace()'s
 * blocking 30ms minimum gap before the release even got its turn). Only
 * ever holds ONE line (not a general command queue/buffer) - every other
 * command type still processes immediately in strict order, so nothing
 * that can be long (MIDI_SEND's SysEx payload, CHORD's button list) or
 * order-sensitive is ever deferred or size-truncated. */
static char ctrl_pending_move[96];
static int  ctrl_has_pending_move = 0;

/* Signal flag */
static volatile sig_atomic_t g_exit = 0;

static void sig_exit(int sig) { (void)sig; g_exit = 1; }

/* Mark an fd close-on-exec. The daemon is single-threaded and forks+execs exactly
 * once (start_midi_capture()'s midi_tcp child), so calling this right after every
 * fd-creating call - rather than O_CLOEXEC/SOCK_CLOEXEC flags, which depend on
 * toolchain/kernel flag support this static -m32 build shouldn't have to assume -
 * is race-free in practice: no other thread can fork+exec between fd creation and
 * this call.  Without it, every listener/proc/device fd open at that moment
 * (stream_listen, ctrl_listen, disc_fd, any connected client_fd/ctrl_fd, vkbd_fd,
 * nks4_fd, midi_in_fd, fb1_fd/fb0_fd, kbd_fd, touch_fd) leaks into midi_tcp for its
 * entire life: a crashed/killed screenremote leaves that orphan still holding the
 * listen ports, so a restart's bind() fails EADDRINUSE (SO_REUSEADDR does not
 * override an actively-bound listener) and the daemon can't come back up; a client
 * connected at fork time also has its socket held open (CLOSE_WAIT) after it
 * disconnects, since midi_tcp still references it. */
static void set_cloexec(int fd)
{
    if (fd >= 0)
        fcntl(fd, F_SETFD, FD_CLOEXEC);
}

/* Kernel message log (dmesg) */
/* I/O helper */
/* Total wall-clock budget for "peer isn't taking bytes right now" inside ONE
 * write_all() call - covers both the EAGAIN leg and the partial-write leg. */
#define WRITE_ALL_STALL_MS 250

/* Larger budget for frame payloads specifically.
 *
 * The stream socket now stays O_NONBLOCK for the whole session (it used to be
 * flipped back to blocking after the handshake, which made the budget below
 * unreachable and let one wedged client freeze the daemon for a full
 * SO_SNDTIMEO - measured at 4.811 s on hardware 2026-08-17).  With a
 * non-blocking fd the EAGAIN leg becomes the normal path for a peer that is
 * merely slow rather than dead, so the budget stops being a "peer is wedged"
 * guard and starts being a "drop the client" threshold.
 *
 * 250 ms is too tight for that on a real link: a full 480 KB frame is ~190 ms
 * of wire time at 20 Mbit/s, so a perfectly healthy Wi-Fi client could be
 * dropped mid-frame.  Frame sends therefore get a budget with real headroom;
 * everything else (ctrl replies, injection writes) keeps the tighter one, since
 * those are small enough that a peer which cannot take them promptly is gone. */
#define WRITE_ALL_FRAME_STALL_MS 1500

static int write_all_budget(int fd, const void *buf, size_t n, long budget_ms);

/* Frame-payload writes.  Used by every sender that puts framebuffer bytes on
 * the wire (send_frame_buf / send_row_range / send_frame / send_dirty_rect) and
 * nowhere else. */
#define write_all_f(fd, buf, n) write_all_budget((fd), (buf), (n), WRITE_ALL_FRAME_STALL_MS)

static int write_all(int fd, const void *buf, size_t n)
{
    return write_all_budget(fd, buf, n, WRITE_ALL_STALL_MS);
}

static int write_all_budget(int fd, const void *buf, size_t n, long budget_ms)
{
    const uint8_t *p = buf;
    struct timespec t0, tn;
    /* Taken BEFORE the loop, deliberately.  A budget measured from the first
     * EAGAIN is wrong on a *blocking* fd: EAGAIN there means SO_SNDTIMEO has
     * ALREADY expired (5 s on the stream socket, 2 s on a one-shot ctrl
     * socket), so a lazily-started clock reads 0 ms at that point, sleeps, and
     * lets write() burn a second full timeout before giving up.  Anchored at
     * entry, the first EAGAIN on a blocking fd already reads >= the socket
     * timeout and returns immediately - i.e. exactly the pre-retry behaviour. */
    clock_gettime(CLOCK_MONOTONIC, &t0);
#define WRITE_ALL_STALLED() \
    (clock_gettime(CLOCK_MONOTONIC, &tn), \
     (tn.tv_sec - t0.tv_sec) * 1000L + (tn.tv_nsec - t0.tv_nsec) / 1000000L \
        >= budget_ms)

    while (n > 0) {
        ssize_t r = write(fd, p, n);
        if (r < 0 && errno == EINTR)
            continue;   /* signal mid-write is not a dead peer */
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            /* Intended case: an O_NONBLOCK fd (the persistent ctrl socket) where
             * a large response (SYSEX_RESP can reach ~131 KB) exceeds the socket
             * send buffer.  Wait for drain room rather than truncate the reply.
             *
             * A *blocking* fd with SO_SNDTIMEO also lands here, but only after
             * having already blocked for its whole timeout - the entry-anchored
             * deadline above means it fails out on this first check instead of
             * multiplying that timeout by the retry count.  Without that, a
             * client that stops draining (sleeping laptop, Wi-Fi drop with no
             * RST -> TCP zero-window) froze this single-threaded loop for
             * ~125 s: no frames, no ctrl, no MIDI drain, and no stuck-pad
             * watchdog either. */
            if (WRITE_ALL_STALLED()) return -1;
            usleep(10000);
            continue;
        }
        if (r <= 0) return -1;
        p += r; n -= (size_t)r;
        /* Partial-write leg needs the same bound: SO_SNDTIMEO reports a short
         * count (NOT EAGAIN) whenever some bytes made it out, so a peer holding
         * a tiny receive window keeps this loop making one-byte progress with
         * every write() blocking the full timeout - unbounded without this. */
        if (n > 0 && WRITE_ALL_STALLED()) return -1;
    }
#undef WRITE_ALL_STALLED
    return 0;
}

/* Emergency fallback authentication
 * When KronosNet.conf does not recognise the user, username "kronos" with the
 * device's PublicID (read from /proc/id, dashes optional) is accepted for
 * screen connect only (not FTP).  No directory flag required. */
static char g_pubid[17]; /* 16 hex chars + NUL, populated at startup */

static void read_pubid(void)
{
    FILE *f = fopen("/proc/id", "r");
    char raw[32];
    int i, o = 0;
    g_pubid[0] = '\0';
    if (!f) return;
    if (!fgets(raw, sizeof(raw), f)) { fclose(f); return; }
    fclose(f);
    for (i = 0; raw[i] && o < 16; i++)
        if (raw[i] != '-' && raw[i] != '\n' && raw[i] != '\r')
            g_pubid[o++] = raw[i];
    g_pubid[o] = '\0';
}

static void strip_dashes(const char *in, char *out, int outsz)
{
    int o = 0;
    while (*in && o < outsz - 1) {
        if (*in != '-') out[o++] = *in;
        in++;
    }
    out[o] = '\0';
}

/* Check /korg/rw/Startup/KronosNet.conf - Korg's UI-managed credential store.
 * Format: line 1 = username, line 2 = password (plain text, updated by the UI).
 * Returns 0=match, 1=username matched but wrong password, -1=not this user/unavailable. */
static int kronosnet_auth(const char *user, const char *pass)
{
    char stored_user[128] = "", stored_pass[256] = "";
    FILE *f = fopen("/korg/rw/Startup/KronosNet.conf", "r");
    if (!f) return -1;
    if (fgets(stored_user, sizeof(stored_user), f))
        fgets(stored_pass, sizeof(stored_pass), f);
    fclose(f);
    stored_user[strcspn(stored_user, "\r\n")] = '\0';
    stored_pass[strcspn(stored_pass, "\r\n")] = '\0';
    if (stored_user[0] == '\0') return -1;
    if (strcmp(stored_user, user) != 0) return -1;  /* not the KronosNet user */
    return (strcmp(stored_pass, pass) == 0) ? 0 : 1;
}

/* Validate credentials.  Priority:
 *   1. KronosNet.conf  (Korg UI-managed, covers the 'kronos' / network user)
 *   2. PublicID fallback  (emergency recovery for screenconnect)
 * Returns 0=ok, -1=wrong password, -2=lookup error.
 * *out_reason describes the failure (never NULL on error). */
static int check_auth(const char *user, const char *pass, const char **out_reason)
{
    /* KronosNet.conf */
    int kr = kronosnet_auth(user, pass);
    if (kr == 0) { *out_reason = NULL; return 0; }
    if (kr == 1) { *out_reason = "wrong password"; return -1; }

    /* PublicID fallback */
    if (strcmp(user, "kronos") == 0 && g_pubid[0]) {
        char pass_stripped[17];
        strip_dashes(pass, pass_stripped, sizeof(pass_stripped));
        if (strcmp(pass_stripped, g_pubid) == 0) {
            *out_reason = NULL;
            return 0;
        }
        *out_reason = "wrong password";
        return -1;
    }

    *out_reason = "user not found";
    return -2;
}

/* Copy src into dst (always NUL-terminated, at most cap bytes), replacing every
 * byte that isn't printable ASCII with '.'.
 *
 * The log is one record per line, and reason strings can carry attacker-chosen
 * bytes: do_handshake() builds its failure reason around `user`, which is up to
 * 64 raw bytes taken straight off the wire and NUL-terminated without any
 * validation - read BEFORE authentication. Without this, an unauthenticated
 * remote peer could embed a newline in the username and append arbitrary forged
 * records to access.log, including plausible ACCEPTED ones, making the log
 * useless as evidence. Sanitizing here rather than at the call site keeps that
 * true for every current and future caller. */
static void log_sanitize(char *dst, size_t cap, const char *src)
{
    size_t i;

    if (cap == 0) return;
    for (i = 0; i + 1 < cap && src[i]; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
    }
    dst[i] = '\0';
}

static void log_access(const char *ip, int accepted, const char *reason)
{
    time_t t = time(NULL);
    char ts[32];
    char safe[256];       /* >= the 192-byte logbuf do_handshake() passes in */
    struct tm *ti = localtime(&t);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", ti);
    FILE *f = fopen(SCREENREMOTE_DIR "/access.log", "a");
    if (!f) return;
    if (reason)
        log_sanitize(safe, sizeof(safe), reason);
    /* ip is always inet_ntoa() output, so it needs no sanitizing. */
    fprintf(f, "%s  %-15s  %s%s%s\n", ts, ip,
            accepted ? "ACCEPTED" : "REJECTED",
            reason   ? "  "       : "",
            reason   ? safe       : "");
    fclose(f);
}

/* Apply palette to fb0 */
static void apply_palette_to_fb0(void)
{
    struct fb_cmap cmap;
    if (fb0_fd < 0) return;
    cmap.start  = 0;
    cmap.len    = PAL_ENTRIES;
    cmap.red    = pal_r;
    cmap.green  = pal_g;
    cmap.blue   = pal_b;
    cmap.transp = pal_t;
    ioctl(fb0_fd, FBIOPUTCMAP, &cmap);
}

/* De-interleaves fb1_hw_map (real device memory, 2 bytes/pixel, index in the
 * low byte - see the fb1_native_bpp block comment up top) into fb1_shadow (a
 * plain contiguous byte-per-pixel buffer) so every other fb1_map reader in
 * this file keeps working unchanged. Called once from fb1_open() to seed the
 * buffer; after that only through fb1_shadow_sync() below, by whichever
 * reader is about to look at fb1_map. No-op on Kronos (fb1_native_bpp==8). */
static struct timespec fb1_shadow_t;   /* last refresh, for fb1_shadow_sync() */
static unsigned fb1_shadow_epoch;      /* bumped once per ctrl command */
static unsigned fb1_shadow_epoch_done; /* epoch the shadow was last refreshed in */

/* Change-mode idle backoff. A static screen used to be compared in full at
 * the client's frame rate forever - 15 times a second, ~1.5 MB a second pulled
 * through the L2 that the daemon's core shares with an RT worker on Nautilus,
 * to learn that nothing moved. After DIFF_IDLE_AFTER consecutive unchanged
 * diffs the cadence drops to DIFF_IDLE_HZ; any detected change, and any
 * mutating ctrl command (the client is about to cause one), restores the full
 * rate at once. Cost: a change that originates on the unit itself after the
 * screen has sat still can reach the client up to 1/DIFF_IDLE_HZ s late,
 * once - the diff that sees it also ends the backoff.
 * See diff_interval_ns(). */
#define DIFF_IDLE_AFTER 30   /* unchanged diffs before backing off (2 s at 15 fps) */
#define DIFF_IDLE_HZ    5
static int g_diff_idle;      /* consecutive unchanged change-mode diffs, saturating */
static void fb1_refresh_shadow(void);

/* Nautilus only: bring the 8-bit shadow up to date for a reader of fb1_map.
 * EVERY reader of fb1_map calls this first - there is no periodic refresh.
 * The refresh is a full-frame de-interleave (~1.2 ms on the N3160), and it
 * used to run at the top of every main-loop tick or at 5 Hz, plus once per
 * ctrl command whether or not that command looked at the screen (a 100 Hz CC
 * stream alone cost 12% of a core). Pulling it from the readers instead makes
 * an idle daemon, and every command that never touches fb1_map, pay nothing.
 *
 * Refreshes when a new ctrl command has started since the last refresh (so a
 * command's first read is always current, as before), or when the shadow is
 * older than FB1_SHADOW_MAX_AGE_MS - which covers the main-loop readers and a
 * command that sleeps between injecting input and reading the result. Reads
 * closer together than that share one refresh. No-op on Kronos, where
 * fb1_map is the device mapping itself. */
#define FB1_SHADOW_MAX_AGE_MS 10
static void fb1_shadow_sync(void)
{
    struct timespec now;
    if (fb1_native_bpp != 16) return;
    if (fb1_shadow_epoch_done == fb1_shadow_epoch) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - fb1_shadow_t.tv_sec) * 1000L +
            (now.tv_nsec - fb1_shadow_t.tv_nsec) / 1000000L < FB1_SHADOW_MAX_AGE_MS)
            return;
    }
    fb1_refresh_shadow();
    fb1_shadow_epoch_done = fb1_shadow_epoch;
}
static void fb1_refresh_shadow(void)
{
    uint32_t y, x;
    if (!fb1_hw_map || !fb1_shadow) return;
    clock_gettime(CLOCK_MONOTONIC, &fb1_shadow_t);
    for (y = 0; y < fb_h; y++) {
        const uint8_t *src = fb1_hw_map + (size_t)y * fb1_hw_stride;
        uint8_t *dst = fb1_shadow + (size_t)y * fb_w;
        for (x = 0; x < fb_w; x++)
            dst[x] = src[x * 2];
    }
}

/* Framebuffer open/close */
static int fb1_open(void)
{
    struct fb_fix_screeninfo ffix;
    struct fb_var_screeninfo fvar;

    fb1_fd = open(FB_SRC, O_RDONLY);
    if (fb1_fd < 0) { perror("open " FB_SRC); return -1; }
    set_cloexec(fb1_fd);

    if (ioctl(fb1_fd, FBIOGET_FSCREENINFO, &ffix) < 0 ||
        ioctl(fb1_fd, FBIOGET_VSCREENINFO, &fvar) < 0) {
        perror("fb1 ioctl"); return -1;
    }
    if (fvar.bits_per_pixel != 8 && fvar.bits_per_pixel != 16) {
        fprintf(stderr, "screenremote: fb1 bpp=%u, expected 8 or 16\n",
                fvar.bits_per_pixel);
        return -1;
    }
    /* 16bpp: the Nautilus OmapVideoModule reports the stale 8/8/8@offset-0
     * channel descriptors of its Kronos-era 8bpp default even though the
     * buffer is RGB565 (measured on real hardware and confirmed against Eva's
     * own Convert24bppTo16bppRGB - see the fb1_native_bpp comment up top). A
     * genuine 5/6/5 descriptor set is ALSO RGB565 and equally fine. Anything
     * else (5/5/5, BGR, 4/4/4/4) is a layout this daemon has never seen -
     * refuse rather than mislabel it to clients as RGB565. */
    if (fvar.bits_per_pixel == 16) {
        int stale_888 = fvar.red.offset == 0 && fvar.red.length == 8 &&
                        fvar.green.offset == 0 && fvar.green.length == 8 &&
                        fvar.blue.offset == 0 && fvar.blue.length == 8;
        int real_565  = fvar.red.offset == 11 && fvar.red.length == 5 &&
                        fvar.green.offset == 5 && fvar.green.length == 6 &&
                        fvar.blue.offset == 0 && fvar.blue.length == 5;
        if (!stale_888 && !real_565) {
            fprintf(stderr, "screenremote: fb1 bpp=16 with an unknown channel layout "
                    "(red off=%u len=%u, green off=%u len=%u, blue off=%u len=%u) - "
                    "refusing rather than guessing\n",
                    fvar.red.offset, fvar.red.length, fvar.green.offset,
                    fvar.green.length, fvar.blue.offset, fvar.blue.length);
            return -1;
        }
    }
    fb_w = fvar.xres;
    fb_h = fvar.yres;
    if (fb_w == 0 || fb_h == 0) {
        fprintf(stderr, "screenremote: fb1 bad geometry %ux%u\n", fb_w, fb_h);
        return -1;
    }
    frame_bytes = fb_w * fb_h;

    {
        int pi;
        for (pi = 0; pi < PAL_ENTRIES; pi++) {
            pal_r[pi] = (uint16_t)kronos_palette[pi][0] << 8;
            pal_g[pi] = (uint16_t)kronos_palette[pi][1] << 8;
            pal_b[pi] = (uint16_t)kronos_palette[pi][2] << 8;
            pal_t[pi] = 0;
        }
    }

    if (fvar.bits_per_pixel == 8) {
        fb1_native_bpp = 8;
        fb1_stride = ffix.line_length;
        if (fb1_stride < fb_w) {
            fprintf(stderr, "screenremote: fb1 bad stride=%u for width=%u\n",
                    fb1_stride, fb_w);
            return -1;
        }
        fb1_map = mmap(NULL, fb1_stride * fb_h,
                       PROT_READ, MAP_SHARED, fb1_fd, 0);
        if (fb1_map == MAP_FAILED) { perror("mmap fb1"); return -1; }

        g_stream_fmt   = STREAM_FMT_INDEX8;
        g_stream_enc   = STREAM_ENC_PACKBITS;
        g_stream_bpp   = 8;
        g_stream_w     = fb_w;
        g_stream_h     = (g_stream_height_cfg > 0 && (uint32_t)g_stream_height_cfg <= fb_h)
                         ? (uint32_t)g_stream_height_cfg : fb_h;
        g_stream_pitch = g_stream_w;
        g_stream_frame_bytes = g_stream_pitch * g_stream_h;
        fprintf(stderr, "screenremote: fb1 %ux%u bpp=8 stride=%u (stream: %ux%u INDEX8/PackBits)\n",
                fb_w, fb_h, fb1_stride, g_stream_w, g_stream_h);
        return 0;
    }

    /* bpp == 16: ffix.line_length is unreliable (observed reporting fb_w, the
     * old 8bpp pixel count, instead of the real 2-bytes/pixel byte stride) -
     * trust it only if it's already at least wide enough for 16bpp, else
     * compute the real stride ourselves. */
    fb1_native_bpp = 16;
    fb1_hw_stride = (ffix.line_length >= fb_w * 2) ? ffix.line_length : fb_w * 2;
    {
        size_t hw_size = (size_t)fb1_hw_stride * fb_h;
        /* fb1_refresh_shadow() always reads the full fb1_hw_stride*fb_h range -
         * a short mmap here (e.g. if smem_len is ALSO stale 8bpp-era metadata,
         * same as line_length above) would make that an out-of-bounds mmap
         * read (SIGBUS) on the very first refresh. Refuse rather than
         * silently truncating the mapping to something the refresh can't
         * honor - same "refuse rather than guess" policy as the bpp/line_length
         * checks above (found 2026-09-19). */
        if (ffix.smem_len && ffix.smem_len < hw_size) {
            fprintf(stderr, "screenremote: fb1 smem_len=%u < required %zu for "
                    "16bpp %ux%u stride=%u - refusing rather than mapping short\n",
                    ffix.smem_len, hw_size, fb_w, fb_h, fb1_hw_stride);
            return -1;
        }
        fb1_hw_map = mmap(NULL, hw_size, PROT_READ, MAP_SHARED, fb1_fd, 0);
    }
    if (fb1_hw_map == MAP_FAILED) { perror("mmap fb1 (16bpp)"); fb1_hw_map = NULL; return -1; }

    fb1_shadow = malloc(frame_bytes);
    if (!fb1_shadow) { perror("malloc fb1_shadow"); return -1; }
    fb1_map    = fb1_shadow;
    fb1_stride = fb_w;   /* fb1_map is always a contiguous byte-per-pixel buffer */
    fb1_refresh_shadow();

    g_stream_fmt   = STREAM_FMT_RGB565LE;
    g_stream_enc   = STREAM_ENC_DEFLATE;
    g_stream_bpp   = 16;
    g_stream_w     = fb_w;
    if (g_stream_height_cfg > 0 && (uint32_t)g_stream_height_cfg <= fb_h)
        g_stream_h = (uint32_t)g_stream_height_cfg;
    else
        g_stream_h = (fb_h > NAUTILUS_VISIBLE_ROWS) ? NAUTILUS_VISIBLE_ROWS : fb_h;
    g_stream_pitch = g_stream_w * 2;
    g_stream_frame_bytes = g_stream_pitch * g_stream_h;

    fprintf(stderr, "screenremote: fb1 %ux%u native bpp=16 RGB565LE, hw_stride=%u "
            "(stream: %ux%u RGB565/deflate; 8-bit shadow kept for heuristics only)\n",
            fb_w, fb_h, fb1_hw_stride, g_stream_w, g_stream_h);
    return 0;
}

/* Identifies which physical unit this daemon is running on, for clients that
 * need to branch on device family/model (e.g. a UI that shows different
 * touch calibration hints, or just labels the connection) - not needed by
 * anything inside this daemon itself, which already handles every hardware
 * fork (palette fixes, fb1 bpp, touch scaling) internally regardless of what
 * a client thinks the device is.
 *
 * FAMILY comes from fb1's native bpp, not the CPU string - that's the one
 * signal in this function that's actually been confirmed on real hardware
 * end to end (8bpp on every Kronos-family board tested; 16bpp-indexed on a
 * real Nautilus, see kronosology/docs/hardware/nautilus_fb1_16bpp.md). It
 * must run after fb1_open() has set fb1_native_bpp.
 *
 * MODEL narrows within FAMILY using /proc/cpuinfo's "model name": Atom
 * D510/D525/D2550 identify the three Kronos-family boards per
 * /home/share/CLAUDE.md's hardware table; Celeron/Pentium N3160 identifies
 * Nautilus-class silicon (confirmed live on real Nautilus hardware, see the
 * same nautilus_fb1_16bpp.md doc; CLAUDE.md's table names this part "J3160",
 * which that doc flags as a documentation error, so J3160 is matched too).
 * Ordinarily FAMILY (from bpp) and the CPU-string class agree, and MODEL is
 * just the obvious combination (NAUTILUS, or one of the three Kronos codes).
 * A CPU string that matches neither known list still gets a FAMILY (from bpp,
 * always trusted) with an "unknown submodel" MODEL code rather than failing
 * closed.
 *
 * The interesting case is when they DISAGREE: fb1 bpp reflects which video
 * DRIVER is running (tied to a specific OmapVideoModule build - see
 * fb1_native_bpp's own comment), not which BOARD the CPU string reports, so
 * they are not actually guaranteed to move together just because every real
 * unit seen so far has agreed. Nautilus-class silicon (N3160/J3160) paired
 * with 8bpp fb1 is exactly the shape a genuine separate "Kronos 3" board
 * would have if it exists as real hardware distinct from Nautilus - per
 * CLAUDE.md's own hardware table and kronosology's firmware analysis (the
 * "ForKRONOS3" branch lineage, see
 * kronosology/docs/hardware/nautilus_color_palette.md) it shares Nautilus's
 * CPU class but could plausibly run an older/different video driver. That
 * combination reports MODEL=KRONOS3 (FAMILY stays KRONOS, since fb1 bpp is
 * what the rest of this daemon's own hardware handling - palette fixes,
 * touch scaling - actually keys off) with a loud stderr log, since this
 * mapping is INFERRED, not verified against a real Kronos 3 unit the way
 * every other mapping in this function is. The mirror-image conflict (Atom
 * CPU string with 16bpp fb1) is guarded the same way, logged and reported as
 * NAUTILUS_UNKNOWN, even though nothing suggests that combination is
 * physically possible - better to surface an unexpected reading loudly than
 * silently misreport it as an ordinary Nautilus. Runs once; the result is
 * fixed for the life of the process, same caching rationale as
 * nks4_progress_read()'s hwver_cached. */
static void read_sys_string(const char *path, char *out, size_t outsz)
{
    FILE *f = fopen(path, "r");
    size_t l;
    out[0] = '\0';
    if (!f) return;
    if (!fgets(out, (int)outsz, f)) out[0] = '\0';
    fclose(f);
    l = strlen(out);
    while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == '\r' || out[l - 1] == ' ')) out[--l] = '\0';
    /* Single-line space-separated replies (MODEL) embed these - keep them token-safe. */
    for (l = 0; out[l]; l++) if (out[l] == ' ' || out[l] == '\t') out[l] = '_';
}

/* Identity is built from FOUR independent signals, reported raw alongside the
 * derived codes so a client can always see the evidence:
 *   1. fb1 bpp (8/16)          - the video driver build = which OS family is
 *                                running; 16 is the RGB565 800x480 Nautilus
 *                                panel path, 8 the indexed 800x600 Kronos one.
 *   2. /proc/OmapNKS4HardwareVersion - the front-panel subsystem's own hardware
 *                                revision (2 = the Nautilus WVGA panel; 0/1/3 =
 *                                Kronos 1/2 SVGA panels, per the boot-progress-
 *                                bar reconstruction in boot_progress_bar_state()).
 *   3. DMI board_vendor/board_name - the motherboard. Two Nautilus generations
 *                                exist: the original on the Kronos 2 board
 *                                (ASRock IMB-140D, Atom D2550) and the later one
 *                                (Kronos 3 / Nautilus AT) on the ASRock
 *                                N3160TM-ITX-K / J3160 Celeron board.
 *   4. /proc/cpuinfo model name - fallback for 3 on a kernel without DMI sysfs.
 * FAMILY (the panel/OS) comes from 1, corroborated by 2. MODEL (the board
 * generation within the family) comes from 3, else 4. Disagreements are
 * logged, never silently collapsed. */
static void detect_device_model(void)
{
    FILE *f;
    char  line[256];
    char  cpu[64] = "";
    char  tmp[16];
    int   board_atom_k1 = 0, board_atom_kx = 0, board_atom_k2 = 0, board_celeron = 0;
    int   cpu_is_celeron, cpu_is_atom;
    int   panel_says_nautilus;

    f = fopen("/proc/cpuinfo", "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "model name", 10) == 0) {
                char  *p = strchr(line, ':');
                size_t l;
                if (!p) continue;
                p++;
                while (*p == ' ' || *p == '\t') p++;
                l = strlen(p);
                while (l > 0 && (p[l - 1] == '\n' || p[l - 1] == '\r')) p[--l] = '\0';
                snprintf(cpu, sizeof(cpu), "%s", p);
                break;
            }
        }
        fclose(f);
    }
    snprintf(g_model_cpu, sizeof(g_model_cpu), "%s", cpu);

    read_sys_string("/sys/class/dmi/id/board_vendor", g_board_vendor, sizeof(g_board_vendor));
    read_sys_string("/sys/class/dmi/id/board_name",   g_board_name,   sizeof(g_board_name));
    read_sys_string("/sys/class/dmi/id/bios_version", g_bios_version, sizeof(g_bios_version));
    read_sys_string("/proc/OmapNKS4HardwareVersion",  tmp,            sizeof(tmp));
    if (tmp[0]) g_panel_hwver = (int)strtol(tmp, NULL, 10);

    board_atom_k1 = strstr(g_board_name, "D510") != NULL;
    board_atom_kx = strstr(g_board_name, "D525") != NULL;
    board_atom_k2 = strstr(g_board_name, "IMB-140") != NULL;
    board_celeron = strstr(g_board_name, "3160") != NULL;
    cpu_is_celeron = strstr(cpu, "N3160") || strstr(cpu, "J3160");
    cpu_is_atom    = strstr(cpu, "D510") || strstr(cpu, "D525") || strstr(cpu, "D2550");
    panel_says_nautilus = (g_panel_hwver == 2);

    /* FAMILY: the panel. fb1 bpp is what we can prove on both families and is
     * what the stream geometry must follow; the NKS4 hardware version is the
     * panel subsystem's own word and should agree. */
    if (fb1_native_bpp == 16) {
        snprintf(g_model_family, sizeof(g_model_family), "NAUTILUS");
        if (g_panel_hwver >= 0 && !panel_says_nautilus)
            fprintf(stderr, "screenremote: FAMILY CONFLICT - fb1 16bpp (Nautilus video driver) "
                    "but panel hwver=%d (Kronos-class) - trusting fb1 bpp\n", g_panel_hwver);
    } else {
        snprintf(g_model_family, sizeof(g_model_family), "KRONOS");
        if (panel_says_nautilus)
            fprintf(stderr, "screenremote: FAMILY CONFLICT - fb1 8bpp (Kronos video driver) "
                    "but panel hwver=2 (Nautilus-class) - trusting fb1 bpp\n");
    }

    /* MODEL: the board generation within the family. DMI first, CPU fallback. */
    {
        int is_nautilus = fb1_native_bpp == 16;
        const char *code;
        if (board_atom_k1)      code = is_nautilus ? "NAUTILUS_UNKNOWN" : "KRONOS1";
        else if (board_atom_kx) code = is_nautilus ? "NAUTILUS_UNKNOWN" : "KRONOSX";
        else if (board_atom_k2) code = is_nautilus ? "NAUTILUS"         : "KRONOS2";
        else if (board_celeron) code = is_nautilus ? "NAUTILUS_AT"      : "KRONOS3";
        else if (strstr(cpu, "D510"))  code = is_nautilus ? "NAUTILUS_UNKNOWN" : "KRONOS1";
        else if (strstr(cpu, "D525"))  code = is_nautilus ? "NAUTILUS_UNKNOWN" : "KRONOSX";
        else if (strstr(cpu, "D2550")) code = is_nautilus ? "NAUTILUS"         : "KRONOS2";
        else if (cpu_is_celeron)       code = is_nautilus ? "NAUTILUS_AT"      : "KRONOS3";
        else                           code = is_nautilus ? "NAUTILUS_UNKNOWN" : "KRONOS_UNKNOWN";
        snprintf(g_model_code, sizeof(g_model_code), "%s", code);

        if (g_board_name[0] && !(board_atom_k1 || board_atom_kx || board_atom_k2 || board_celeron))
            fprintf(stderr, "screenremote: MODEL - unrecognised board \"%s %s\", fell back to CPU string\n",
                    g_board_vendor, g_board_name);
        if ((board_celeron && cpu_is_atom) || (cpu_is_celeron && (board_atom_k1 || board_atom_kx || board_atom_k2)))
            fprintf(stderr, "screenremote: MODEL CONFLICT - board \"%s\" vs CPU \"%s\" disagree, trusting the board\n",
                    g_board_name, cpu);
    }
    fprintf(stderr, "screenremote: device model FAMILY=%s MODEL=%s BOARD=\"%s %s\" BIOS=%s CPU=\"%s\" FB_BPP=%d PANEL_HWVER=%d\n",
            g_model_family, g_model_code, g_board_vendor, g_board_name, g_bios_version, cpu,
            fb1_native_bpp, g_panel_hwver);
}

static int fb0_open(void)
{
    struct fb_fix_screeninfo ffix;
    struct fb_var_screeninfo fvar;

    if (fb0_fd >= 0) return 0;

    fb0_fd = open(FB_DST, O_RDWR);
    if (fb0_fd < 0) { perror("open " FB_DST); return -1; }
    set_cloexec(fb0_fd);

    if (ioctl(fb0_fd, FBIOGET_FSCREENINFO, &ffix) < 0) {
        perror("fb0 FBIOGET_FSCREENINFO"); goto fail;
    }
    fb0_stride = ffix.line_length;

    /* do_mirror()/the screensaver blank write fb_w bytes/row for fb_h rows -
     * fb1's geometry, assumed to also hold for fb0 (VGA out) without ever
     * checking. If VGA is ever in a mode smaller than 800x600, fb0_stride*fb_h
     * exceeds what the device actually has mapped: an out-of-bounds mmap
     * write / SIGBUS the moment MIRROR_ON is enabled (found 2026-07-16). */
    if (ioctl(fb0_fd, FBIOGET_VSCREENINFO, &fvar) < 0) {
        perror("fb0 FBIOGET_VSCREENINFO"); goto fail;
    }
    if (fvar.xres < fb_w || fvar.yres < fb_h) {
        fprintf(stderr, "screenremote: fb0 is %ux%u, smaller than fb1's %ux%u - "
                "refusing to mirror (would write out of bounds)\n",
                fvar.xres, fvar.yres, fb_w, fb_h);
        goto fail;
    }
    /* fb1 is validated as 8bpp at open; do_mirror() copies its bytes across
     * verbatim and apply_palette_to_fb0() installs a matching 256-entry LUT, so
     * both only make sense against an 8bpp fb0.  The geometry check above stops
     * the out-of-bounds write; without this one a fb0 in any other depth still
     * gets palette-index bytes mirrored into it as garbage. */
    if (fvar.bits_per_pixel != 8) {
        fprintf(stderr, "screenremote: fb0 bpp=%u, expected 8 - refusing to mirror\n",
                fvar.bits_per_pixel);
        goto fail;
    }

    fb0_map = mmap(NULL, fb0_stride * fb_h,
                   PROT_WRITE, MAP_SHARED, fb0_fd, 0);
    if (fb0_map == MAP_FAILED) { perror("mmap fb0"); goto fail; }

    apply_palette_to_fb0();

    /* Freshly mapped fb0 holds whatever fbcon left behind, not our last frame -
     * force do_mirror()'s next pass to repaint every row. */
    mirror_shadow_valid = 0;

    /* Hide the fbcon text cursor so it doesn't blink over the mirrored frame */
    { int t = open("/dev/tty0", O_WRONLY); if (t >= 0) { write(t, "\033[?25l", 6); close(t); } }

    fprintf(stderr, "screenremote: fb0 mirror enabled (stride=%u)\n", fb0_stride);
    return 0;

fail:
    close(fb0_fd); fb0_fd = -1; fb0_map = NULL;
    return -1;
}

static void fb0_close(void)
{
    if (fb0_map) {
        /* Zero the framebuffer before releasing so fbcon can resume drawing
         * dmesg output on a clean slate rather than leaving the last frame
         * frozen on screen. */
        memset(fb0_map, 0, fb0_stride * fb_h);
        munmap(fb0_map, fb0_stride * fb_h);
        fb0_map = NULL;
    }
    /* Release the dirty-row shadow with the mapping it describes. */
    free(mirror_shadow);
    mirror_shadow = NULL;
    mirror_shadow_valid = 0;
    if (fb0_fd >= 0) { close(fb0_fd); fb0_fd = -1; }
    /* Restore the fbcon text cursor now that we've released the framebuffer */
    { int t = open("/dev/tty0", O_WRONLY); if (t >= 0) { write(t, "\033[?25h", 6); close(t); } }
    fprintf(stderr, "screenremote: fb0 mirror disabled\n");
}

/* Screensaver helpers */
static void ss_sample(uint8_t *out)
{
    uint32_t band = (fb_h + SS_SAMPLE_N - 1) / SS_SAMPLE_N;  /* rows per digest byte */
    uint32_t i, row, col;

    fb1_shadow_sync();
    /* Each output byte digests a horizontal BAND of the visible image, so EVERY
     * pixel contributes to the comparison.  This used to read SS_SAMPLE_N lone
     * pixels - 16 points out of ~480,000 - which is why the screensaver stayed
     * blanked through real work on the panel: a value field, a page change or a
     * meter moving essentially never lands on one of 16 fixed points, so the
     * 5 s change check saw "still idle" forever.  Reading the whole visible
     * image once every SS_CHECK_S is cheap next to do_mirror(), which already
     * reads all of fb1 on every mirrored frame - and while the screensaver is
     * blanked do_mirror() isn't running at all.
     *
     * Addresses are built as (row, col) and only then scaled by fb1_stride: the
     * stride applies to the padding, not to the visible width, and conflating
     * them silently sampled padding bytes on any framebuffer where the two
     * differ.  fb1_open() enforces fb1_stride >= fb_w. */
    for (i = 0; i < SS_SAMPLE_N; i++) {
        uint32_t acc = (uint32_t)i * 2654435761u;   /* keep band index in the hash */
        for (row = i * band; row < (i + 1) * band && row < fb_h; row++) {
            const uint8_t *p = fb1_map + (size_t)row * fb1_stride;
            for (col = 0; col < fb_w; col++)
                acc = acc * 31u + p[col];
        }
        out[i] = (uint8_t)(acc ^ (acc >> 8) ^ (acc >> 16) ^ (acc >> 24));
    }
}

static void ss_reset(time_t now)
{
    ss_last_chg   = now;
    ss_prev_valid = 0;
    ss_active     = 0;
    /* Whatever is on fb0 is no longer something do_mirror() put there. */
    mirror_shadow_valid = 0;
}

/* Report a discrete activity EVENT (MIDI traffic in either direction, an EVA
 * mode/edit-context change) so the screensaver wakes on it instead of waiting
 * up to SS_CHECK_S for ss_sample() to notice the screen moved.
 *
 * Deliberately NOT ss_reset() in the common case.  ss_reset() clears
 * mirror_shadow_valid, which forces do_mirror() to repaint all of fb0 on its
 * next pass; calling it on every MIDI burst would defeat the dirty-row check
 * that do_mirror()'s header documents as worth 6.8 CPU points.  While the
 * screen is already awake there is nothing to repaint, so pushing the idle
 * deadline out is the whole job.  The full reset happens only on an actual
 * wake from a blanked panel, where the repaint is exactly what's wanted.
 *
 * Callers must be EVENTS, never polls: anything that runs every main-loop
 * iteration would hold ss_last_chg at "now" forever and the screensaver would
 * never blank at all. */
static void ss_activity(void)
{
    if (!mirror_on || g_ss_timeout <= 0) return;
    if (ss_active) ss_reset(time(NULL));
    else           ss_last_chg = time(NULL);
}

/* EVA activity, expressed as a CHANGE rather than a poll.  get_mode_state() is
 * the single place MODE/EDITCTX are read, but it runs on every client STATE
 * poll - calling ss_activity() from there unconditionally would pin the idle
 * clock and the screensaver would never blank.  Only a transition counts.
 * Seeded from the first reading (last_mode < 0), so daemon startup is not
 * itself treated as activity. */
static int ss_last_mode = -1, ss_last_editctx = -1;

static void ss_note_mode_state(int mode, int editctx)
{
    if (ss_last_mode < 0) { ss_last_mode = mode; ss_last_editctx = editctx; return; }
    if (mode == ss_last_mode && editctx == ss_last_editctx) return;
    ss_last_mode    = mode;
    ss_last_editctx = editctx;
    ss_activity();
}

/* Mirror
 *
 * Measured on hardware 2026-08-17: with a 15 fps change-mode client attached and
 * a completely STATIC screen, turning the mirror on took the daemon from 1.42%
 * to 8.25% CPU - 6.8 points, a 5.8x increase, to repaint a picture that had not
 * changed.  The old version copied all 480 KB every time it was called, with no
 * dirty check at all, straight from uncached fb1 into uncached fb0.
 *
 * mirror_shadow holds the last frame actually written to fb0.  Rows that match
 * it are skipped, which drops the expensive half of the work (the uncached fb0
 * write) to zero on an idle screen; the surviving fb1 read is unavoidable
 * because it is the only way to know whether anything moved.  The fb0 write is
 * fed from the shadow (normal cached RAM) rather than a second pass over fb1.
 *
 * Anything that writes fb0 behind this function's back MUST clear
 * mirror_shadow_valid, or the shadow will claim rows are already correct when
 * they are not and the mirror will stay stale.  There are three such places -
 * the screensaver blank, fb0_close()'s zeroing, and a freshly-mapped fb0 in
 * fb0_open() - and all three do so.  The screensaver one is the dangerous one:
 * it only bites after g_ss_timeout has elapsed, so a missing invalidation there
 * ships as "VGA output stays black after the screensaver wakes up". */
static void do_mirror(void)
{
    uint32_t y;
    if (!fb0_map || !fb1_map) return;
    fb1_shadow_sync();

    if (!mirror_shadow) {
        mirror_shadow = malloc(frame_bytes);
        mirror_shadow_valid = 0;
    }
    if (!mirror_shadow) {
        /* Out of memory - fall back to the old unconditional copy.  Still
         * throttled by the caller, so this is the pre-2026-08-17 behaviour and
         * not a regression past it. */
        for (y = 0; y < fb_h; y++)
            memcpy(fb0_map + (size_t)y * fb0_stride,
                   fb1_map + (size_t)y * fb1_stride, fb_w);
        return;
    }

    for (y = 0; y < fb_h; y++) {
        const uint8_t *src = fb1_map        + (size_t)y * fb1_stride;
        uint8_t       *shd = mirror_shadow  + (size_t)y * fb_w;
        if (mirror_shadow_valid && memcmp(shd, src, fb_w) == 0)
            continue;                       /* unchanged - skip the fb0 write */
        memcpy(shd, src, fb_w);
        memcpy(fb0_map + (size_t)y * fb0_stride, shd, fb_w);
    }
    mirror_shadow_valid = 1;
}

/* The Nautilus board's video output has no panel behind it, and the mirror's
 * 15 Hz writes into uncached VESA memory cost ~5.5% of a core on that unit for
 * nothing (measured 2026-09-20) - so on FAMILY=NAUTILUS the flag is ignored.
 * Kronos units drive a real VGA monitor with it and are untouched. */
static int mirror_supported(void)
{
    return fb1_native_bpp != 16;
}

static void check_mirror_flag(void)
{
    struct stat st;
    int want = (stat(MIRROR_FLAG, &st) == 0);
    if (want && !mirror_supported()) {
        static int warned = 0;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "screenremote: %s present but the VGA mirror is not supported on "
                    "this hardware (Nautilus: no video output) - ignoring\n", MIRROR_FLAG);
        }
        want = 0;
    }
    if (want == mirror_on) return;
    if (want) { if (fb0_open() == 0) { mirror_on = 1; ss_reset(time(NULL)); } }
    else      { fb0_close(); mirror_on = 0; ss_active = 0; }
}

/* Network */
static uint32_t find_lan_ip(void);   /* defined immediately below */

static int network_ok(void)
{
    /* Exactly "a usable LAN IPv4 address exists" - the same predicate
     * find_lan_ip() uses to pick the bind address, so the network-up wait and
     * the bind can never disagree about what "up" means. */
    return find_lan_ip() != INADDR_ANY;
}

/* Returns the first usable LAN IPv4 address in network byte order, or INADDR_ANY.
 * A non-link-local address always wins; a link-local (169.254/16) address is used
 * only when nothing else is available, so a direct cable to a host with no DHCP
 * still works. */
static uint32_t find_lan_ip(void)
{
    struct ifaddrs *ifa, *p;
    uint32_t found = INADDR_ANY, link_local = INADDR_ANY;
    if (getifaddrs(&ifa) < 0) return INADDR_ANY;
    for (p = ifa; p; p = p->ifa_next) {
        struct sockaddr_in *sin;
        uint32_t a;
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        sin = (struct sockaddr_in *)p->ifa_addr;
        a   = ntohl(sin->sin_addr.s_addr);
        if ((a >> 24) == 127)    continue;
        if ((a >> 16) == 0xA9FE) {
            if (link_local == INADDR_ANY) link_local = sin->sin_addr.s_addr;
            continue;
        }
        found = sin->sin_addr.s_addr;   /* already network byte order */
        break;
    }
    freeifaddrs(ifa);
    return found != INADDR_ANY ? found : link_local;
}

/* Config */
static void read_config(void)
{
    FILE *f = fopen(CFG_PATH, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, "stream_port=%d", &v) == 1 && v > 0 && v <= 65535)
           g_stream_port = v;
        else if (sscanf(line, "ctrl_port=%d",   &v) == 1 && v > 0 && v <= 65535)
           g_ctrl_port = v;
        else if (sscanf(line, "screensaver_timeout=%d", &v) == 1 && v >= 0)
           g_ss_timeout = v;
        else if (sscanf(line, "touch_x_offset=%d", &v) == 1) {
           g_touch_x_offset = v;
           g_touch_x_offset_from_config = 1;
        }
        else if (sscanf(line, "touch_x_range=%d", &v) == 1 && v > 0) {
           g_touch_x_range = v;
           g_touch_x_range_from_config = 1;
        }
        else if (sscanf(line, "touch_y_offset=%d", &v) == 1) {
           g_touch_y_offset = v;
           g_touch_y_offset_from_config = 1;
        }
        else if (sscanf(line, "touch_y_range=%d", &v) == 1 && v > 0) {
           g_touch_y_range = v;
           g_touch_y_range_from_config = 1;
        }
        else if (sscanf(line, "stream_max_kbps=%d", &v) == 1 && v >= 0)
           g_stream_max_kbps = v;
        else if (sscanf(line, "stream_height=%d", &v) == 1 && v > 0)
           g_stream_height_cfg = v;
        else if (sscanf(line, "cpu_affinity=%i", &v) == 1 && v > 0)
           g_cpu_affinity_cfg = v;
    }
    fclose(f);
    /* stream and ctrl are both TCP listeners, so equal ports make the second
     * bind() fail and the daemon exit at startup with a config error.  Catch the
     * misconfiguration here and fall back to defaults so the unit still comes up.
     * (DISC_PORT is UDP, so it never collides with these TCP ports.) */
    if (g_ctrl_port == g_stream_port) {
        fprintf(stderr, "screenremote: ctrl_port == stream_port (%d) in config - "
                "invalid, reverting both to defaults %d/%d\n",
                g_stream_port, STREAM_PORT, CTRL_PORT);
        g_stream_port = STREAM_PORT;
        g_ctrl_port   = CTRL_PORT;
    }
    fprintf(stderr, "screenremote: config loaded: stream=%d ctrl=%d\n",
            g_stream_port, g_ctrl_port);
}

/* bind_ip: network-byte-order address to bind to (INADDR_ANY = 0 = all interfaces) */
static int make_listen(int port, uint32_t bind_ip)
{
    int fd, yes = 1;
    struct sockaddr_in a;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_port        = htons((uint16_t)port);
    a.sin_addr.s_addr = bind_ip;
    /* Backlog >1: a burst of one-shot ctrl connections (the client opens a fresh
     * connection per MIDI_SEND) must not be refused while the loop services the
     * previous one. */
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
        listen(fd, 16) < 0) {
        close(fd); return -1;
    }
    set_cloexec(fd);
    return fd;
}

static int make_udp_disc(void)
{
    int fd, yes = 1;
    struct sockaddr_in a;
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_port        = htons(DISC_PORT);
    a.sin_addr.s_addr = INADDR_ANY;
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(fd); return -1;
    }
    set_cloexec(fd);
    return fd;
}

/* Protocol */
/* Cork/uncork helper: batches header + body into one TCP burst. */
#define TCP_CORK_ON(fd)  do { int _c=1; setsockopt((fd),IPPROTO_TCP,TCP_CORK,&_c,sizeof(_c)); } while(0)
#define TCP_CORK_OFF(fd) do { int _c=0; setsockopt((fd),IPPROTO_TCP,TCP_CORK,&_c,sizeof(_c)); } while(0)

/* Little-endian header packing - the on-wire byte order for every length/geometry
 * field the streaming protocol emits.  Factored out so the three frame senders
 * below don't each open-code the same byte splat. */
static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = v         & 0xFF;
    p[1] = (v >>  8) & 0xFF;
    p[2] = (v >> 16) & 0xFF;
    p[3] = (v >> 24) & 0xFF;
}
static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = v        & 0xFF;
    p[1] = (v >> 8) & 0xFF;
}

/* Send a flat frame_bytes buffer preceded by a 4-byte LE length header.
 * Reads only from RAM (buf), not from device memory. */
static int send_frame_buf(int fd, const uint8_t *buf)
{
    uint8_t hdr[4];
    put_le32(hdr, frame_bytes);
    TCP_CORK_ON(fd);
    if (write_all_f(fd, hdr, 4) < 0 || write_all_f(fd, buf, frame_bytes) < 0) {
        TCP_CORK_OFF(fd);
        return -1;
    }
    TCP_CORK_OFF(fd);
    return 0;
}

/* Forward decl - defined near the boot-splash compositing code further
 * down (needs g_boot_active/g_boot_splash, declared later in the file);
 * send_frame() below is this file's other frame-send path and needs the
 * same "how many rows are splash right now" answer apply_boot_splash()
 * uses, so the two can't disagree. */
static uint32_t boot_splash_active_rows(void);

/* Forward decl, same reasoning as boot_splash_active_rows() above - the
 * boot-progress-bar's own geometry+percent state, shared by
 * capture_to_staging()'s apply_boot_progress_bar() and send_frame()'s own
 * inline compositing below so the two can't disagree either. Defined near
 * apply_boot_splash() further down (needs nks4_progress_read(), declared
 * earlier in the file, plus g_boot_active/fb_w/fb_h). */
/* One bar colour in both of the stream formats this daemon can emit, so the
 * INDEX8 (v2/Kronos) and RGB565 (v3/Nautilus) compositors never have to
 * re-derive each other's answer. Kronos's colours are natively palette
 * indices; the Nautilus's are natively RGB565 words out of its own panel
 * driver - each fills in the other side once, in boot_progress_bar_state(). */
struct boot_bar_color { uint8_t idx; uint16_t rgb565; };
struct boot_bar_geom {
    uint32_t row, col, max_width;
    struct boot_bar_color top, bottom, bg;
};
static int boot_progress_bar_state(struct boot_bar_geom *g, int *out_filled);

/* Boot curve, measured on hardware (fb1, 8 bpp, sampled every 37th byte):
 *   loading:  nonblack=0,  distinct=2   (67 s, dead flat - pure black + text)
 *   UI drawn: nonblack>=21, distinct>=17 (Set List, the darkest default screen)
 * "a single-second snap with an enormous margin" - see fb_metrics()'s own
 * definition further down (needs fb1_map/fb1_stride/fb_h, established later
 * in the file) for the full calibration writeup. Defined this early because
 * both update_boot_state() (signal 3 of its boot-gate comment) and the
 * deferred-midi_bridge-load code further down need them, and
 * update_boot_state() comes first. */
#define EVA_UI_NONBLACK_PCT 10   /* loading=0,  darkest UI=21 */
#define EVA_UI_DISTINCT_MIN 8    /* loading=2,  darkest UI=17 */
#define EVA_UI_READY_CHECKS 2    /* consecutive 1 s passes before loading */

/* Forward decl - defined near the #defines just above, further down in the
 * file. update_boot_state() below reuses this exact signal+thresholds as a
 * third, independent boot-gate-clearing path - see its own comment for why. */
static void fb_metrics(int *pct, int *distinct);

/* Widest real fb_w this daemon has ever seen (800, the Kronos's native
 * panel width) - generously doubled as a sanity cap for send_frame()'s
 * stack-allocated bar-row scratch buffers below, so a corrupt/future
 * resolution can't blow the stack instead of just skipping the bar (see
 * boot_progress_bar_state()'s own "doesn't fit this resolution" bounds
 * check, which this cap backs up defensively). */
#define BOOT_BAR_MAX_FB_W 1600

/* Pull mode: send directly from device memory fb1_map (no staging/shadow) -
 * this is KronosScreenRemote's own DEFAULT connection mode (AppSettings.cs
 * PullMode=true), so unlike capture_to_staging()'s change-mode path, this
 * one is what most clients actually see. While the boot gate is active and
 * a splash is loaded, its rows are written from g_boot_splash instead of
 * fb1_map - everything from there down is still a direct, uncopied read
 * from fb1_map, so this stays zero-copy for the overwhelmingly common case
 * (BOOT=0, splash_rows=0) and only pays an extra small write while the
 * gate is closed. Found missing 2026-07-19: an earlier version of the
 * splash compositing feature only patched capture_to_staging(), so change
 * mode composited correctly but pull mode - live-tested during a real
 * boot - still showed a plain black-and-text frame with no logo, since it
 * never went through staging/apply_boot_splash() at all. */
/* Writes rows [start, end) of an outgoing pull-mode frame, splitting at the same
 * splash/fb1 boundary boot_splash_active_rows() itself defines - shared by
 * send_frame()'s no-bar fast path (as [splash_rows, fb_h), same as before this
 * function existed) and its bar-compositing path below (as the two sub-ranges
 * either side of the bar's own two rows), so neither can disagree about where
 * that boundary falls. */
static int send_row_range(int fd, uint32_t start, uint32_t end, uint32_t splash_rows)
{
    uint32_t split = splash_rows;
    uint32_t y;
    if (split < start) split = start;
    if (split > end)   split = end;

    if (split > start &&
            write_all_f(fd, g_boot_splash + (size_t)start * fb_w,
                       (size_t)(split - start) * fb_w) < 0)
        return -1;
    if (end > split) {
        if (fb1_stride == fb_w) {
            if (write_all_f(fd, fb1_map + (size_t)split * fb1_stride,
                           (size_t)(end - split) * fb_w) < 0)
                return -1;
        } else {
            for (y = split; y < end; y++)
                if (write_all_f(fd, fb1_map + (size_t)y * fb1_stride, fb_w) < 0)
                    return -1;
        }
    }
    return 0;
}

static int send_frame(int fd)
{
    uint8_t  hdr[4];
    uint32_t y, splash_rows = boot_splash_active_rows();
    struct boot_bar_geom bg;
    int      filled = 0;
    int      have_bar = fb_w <= BOOT_BAR_MAX_FB_W && boot_progress_bar_state(&bg, &filled);
    uint8_t  bar_row0[BOOT_BAR_MAX_FB_W], bar_row1[BOOT_BAR_MAX_FB_W];

    /* Nautilus only: this reads fb1_map, so sync the 8-bit shadow first (see
     * fb1_shadow_sync()). MODE_PULL calls straight into this function from
     * inside select()'s idle wait, so nothing else has refreshed it. */
    fb1_shadow_sync();

    put_le32(hdr, frame_bytes);
    TCP_CORK_ON(fd);
    if (write_all_f(fd, hdr, 4) < 0) goto fail;

    if (!have_bar) {
        /* Unchanged fast path - see this function's own header comment for why
         * it stays a plain splash-block + fb1-block send in the overwhelmingly
         * common case (BOOT=0, splash_rows=0: this is a single zero-copy write
         * straight from fb1_map). */
        if (splash_rows > 0 &&
                write_all_f(fd, g_boot_splash, (size_t)fb_w * splash_rows) < 0)
            goto fail;
        if (fb1_stride == fb_w) {
            if (write_all_f(fd, fb1_map + splash_rows * fb1_stride,
                           frame_bytes - splash_rows * fb_w) < 0)
                goto fail;
        } else {
            for (y = splash_rows; y < fb_h; y++)
                if (write_all_f(fd, fb1_map + y * fb1_stride, fb_w) < 0) goto fail;
        }
    } else {
        /* Boot progress bar active - see apply_boot_progress_bar()'s own header
         * comment for the geometry/colour reconstruction this mirrors. Seed the
         * two affected rows from whatever would normally be sent for them
         * (splash if it reaches this far, else live fb1) so the columns either
         * side of the bar still show correct content, THEN paint the bar over
         * just its own [col, col+max_width) column range. Only pays for two
         * extra row-sized copies + a handful of extra write()s, and only while
         * BOOT=1 - the no-bar branch above is completely untouched. */
        uint32_t row1 = bg.row + 1;
        memcpy(bar_row0,
               bg.row < splash_rows ? g_boot_splash + (size_t)bg.row * fb_w
                                     : fb1_map       + (size_t)bg.row * fb1_stride,
               fb_w);
        memcpy(bar_row1,
               row1 < splash_rows ? g_boot_splash + (size_t)row1 * fb_w
                                   : fb1_map       + (size_t)row1 * fb1_stride,
               fb_w);
        memset(bar_row0 + bg.col,          bg.top.idx,    (size_t)filled);
        memset(bar_row0 + bg.col + filled, bg.bg.idx,     (size_t)(bg.max_width - filled));
        memset(bar_row1 + bg.col,          bg.bottom.idx, (size_t)filled);
        memset(bar_row1 + bg.col + filled, bg.bg.idx,     (size_t)(bg.max_width - filled));

        if (send_row_range(fd, 0, bg.row, splash_rows) < 0) goto fail;
        if (write_all_f(fd, bar_row0, fb_w) < 0) goto fail;
        if (write_all_f(fd, bar_row1, fb_w) < 0) goto fail;
        if (send_row_range(fd, row1 + 1, fb_h, splash_rows) < 0) goto fail;
    }

    TCP_CORK_OFF(fd);
    return 0;

    fail:
    TCP_CORK_OFF(fd);
    return -1;
}


/* ======================================================================
 *  Native (v3) stream
 *
 * The v2 protocol above is 8-bit palette indices + a 256-entry palette, which
 * cannot carry the Nautilus's RGB565 framebuffer (kronosology/docs/hardware/
 * nautilus_color_palette.md "Round 6"). v3 ships whatever the hardware has,
 * unconverted: INDEX8+palette on Kronos, RGB565LE on Nautilus. The client
 * decodes; the daemon only crops to the visible panel, finds the changed
 * rectangle, and compresses it.
 *
 * Every frame is one rectangle: [len_LE32][enc][x0][y0][w][h][data]. The
 * encoder per hardware is chosen once (g_stream_enc): PackBits on Kronos so
 * its validated CPU profile is untouched, zlib/deflate level 1 (miniz) on
 * Nautilus - measured on the real N3160: ~29 ms for a worst-case full 800x480
 * photo frame (768000 -> ~140-200 KB), ~10x less for typical UI rects, on a
 * core RTAI does not use (see pick_cpu_affinity()). Either encoder falls back
 * to raw if it would expand.
 *
 * Working buffers use the stream pitch (w*bpp/8), not the device stride, so
 * the 600-row Nautilus buffer is cropped to its 480 visible rows on capture.
 * ====================================================================== */

static uint32_t packbits_encode(const uint8_t *src, uint32_t n, uint8_t *dst);   /* defined further down */

static int v3_init(void)
{
    size_t bound = (size_t)mz_compressBound((mz_ulong)g_stream_frame_bytes);
    v3_enc_cap = STREAM_V3_HDR + (bound > (size_t)g_stream_frame_bytes * 2
                                  ? bound : (size_t)g_stream_frame_bytes * 2);
    v3_shadow  = malloc(g_stream_frame_bytes);
    v3_staging = malloc(g_stream_frame_bytes);
    v3_enc     = malloc(v3_enc_cap);
    if (!v3_shadow || !v3_staging || !v3_enc) {
        perror("malloc v3 stream buffers");
        return -1;
    }
    v3_shadow_valid = 0;
    if (g_stream_max_kbps < 0)
        g_stream_max_kbps = (fb1_native_bpp == 16) ? NAUTILUS_DEFAULT_MAX_KBPS : 0;
    clock_gettime(CLOCK_MONOTONIC, &g_bucket_t);
    g_bucket_bytes = (double)g_stream_max_kbps * 125.0;   /* start with 1 s of credit */
    fprintf(stderr, "screenremote: v3 stream %ux%u fmt=%s enc=%s cap=%d kbps\n",
            g_stream_w, g_stream_h,
            g_stream_fmt == STREAM_FMT_RGB565LE ? "RGB565LE" : "INDEX8",
            g_stream_enc == STREAM_ENC_DEFLATE ? "deflate" : "packbits",
            g_stream_max_kbps);
    return 0;
}

/* Token bucket: refill at g_stream_max_kbps, burst up to one second's worth.
 * Returns 1 and debits if `bytes` may be sent now, else 0 (caller retries next
 * tick - the pending change is not lost, it simply stays undiffed in the shadow). */
static int v3_bucket_take(size_t bytes)
{
    struct timespec now;
    double cap;
    if (g_stream_max_kbps <= 0) return 1;
    cap = (double)g_stream_max_kbps * 125.0;              /* bytes per second */
    clock_gettime(CLOCK_MONOTONIC, &now);
    g_bucket_bytes += cap * ((now.tv_sec - g_bucket_t.tv_sec) +
                             (now.tv_nsec - g_bucket_t.tv_nsec) / 1e9);
    g_bucket_t = now;
    if (g_bucket_bytes > cap) g_bucket_bytes = cap;
    /* A single frame bigger than a whole second's budget must still be able to
     * go out (once the bucket is full), or a large full-frame update would
     * starve forever behind the cap. */
    if (g_bucket_bytes >= (double)bytes || g_bucket_bytes >= cap - 1.0) {
        g_bucket_bytes -= (double)bytes;
        if (g_bucket_bytes < -cap) g_bucket_bytes = -cap;   /* bounded debt */
        return 1;
    }
    return 0;
}

/* RGB565 of a kronos_palette[] index - the boot splash resource and the
 * boot-progress-bar colours are defined as Kronos palette indices (they
 * predate the Nautilus); on RGB565 hardware they're converted through the
 * same table Kronos would display them with. */
static uint16_t v3_index_to_565(uint8_t idx)
{
    uint16_t r = kronos_palette[idx][0], g = kronos_palette[idx][1], b = kronos_palette[idx][2];
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

/* The inverse, for colours that are natively RGB (the Nautilus panel
 * driver's progress-bar constants) but still have to be expressible as a
 * kronos_palette[] index for the INDEX8 stream. Plain nearest-squared-
 * distance, the same approach tools/extract_boot_splash.py uses to remap the
 * Kronos firmware's own palette. Called a handful of times per process, not
 * per frame. */
static uint8_t palette_nearest_index(uint8_t r, uint8_t g, uint8_t b)
{
    int best = 0, best_d = 1 << 30, i;
    for (i = 0; i < PAL_ENTRIES; i++) {
        int dr = (int)kronos_palette[i][0] - r;
        int dg = (int)kronos_palette[i][1] - g;
        int db = (int)kronos_palette[i][2] - b;
        int d  = dr * dr + dg * dg + db * db;
        if (d < best_d) { best_d = d; best = i; }
    }
    return (uint8_t)best;
}

/* A boot-bar colour given natively as an RGB565 word (the Nautilus case). */
static struct boot_bar_color bar_color_565(uint16_t c)
{
    struct boot_bar_color out;
    uint8_t r = (uint8_t)(((c >> 11) & 0x1F) * 255 / 31);
    uint8_t g = (uint8_t)(((c >>  5) & 0x3F) * 255 / 63);
    uint8_t b = (uint8_t)(( c        & 0x1F) * 255 / 31);
    out.rgb565 = c;
    out.idx    = palette_nearest_index(r, g, b);
    return out;
}

/* A boot-bar colour given natively as a palette index (the Kronos case). */
static struct boot_bar_color bar_color_idx(uint8_t idx)
{
    struct boot_bar_color out;
    out.idx    = idx;
    out.rgb565 = v3_index_to_565(idx);
    return out;
}

/* Fill n pixels of one stream row with a boot-bar colour, in whichever
 * format this stream is carrying - see struct boot_bar_color for why each
 * colour already carries both representations. */
static void v3_fill_px(uint8_t *row, uint32_t x, uint32_t n, struct boot_bar_color c)
{
    if (g_stream_bpp == 8) {
        memset(row + x, c.idx, n);
    } else {
        uint32_t i;
        for (i = 0; i < n; i++) {
            row[(x + i) * 2]     = (uint8_t)(c.rgb565 & 0xFF);
            row[(x + i) * 2 + 1] = (uint8_t)(c.rgb565 >> 8);
        }
    }
}

/* Boot-gate compositing for a v3 staging frame - the same splash rows and
 * 2-row progress bar apply_boot_splash()/apply_boot_progress_bar() paint for
 * v2, expressed in the stream's pixel format. */
static void v3_composite_boot(uint8_t *buf)
{
    uint32_t rows = boot_splash_active_rows();
    struct boot_bar_geom g;
    int filled;
    if (rows > g_stream_h) rows = g_stream_h;
    if (rows) {
        if (g_stream_bpp == 8) {
            memcpy(buf, g_boot_splash, (size_t)g_stream_w * rows);
        } else {
            uint32_t y, x;
            for (y = 0; y < rows; y++) {
                const uint8_t *src = g_boot_splash + (size_t)y * g_boot_splash_w;
                uint8_t *dst = buf + (size_t)y * g_stream_pitch;
                for (x = 0; x < g_stream_w; x++) {
                    uint16_t v = v3_index_to_565(src[x]);
                    dst[x * 2] = (uint8_t)(v & 0xFF); dst[x * 2 + 1] = (uint8_t)(v >> 8);
                }
            }
        }
    }
    if (boot_progress_bar_state(&g, &filled) && g.row + 1 < g_stream_h) {
        uint8_t *r0 = buf + (size_t)g.row * g_stream_pitch;
        uint8_t *r1 = r0 + g_stream_pitch;
        v3_fill_px(r0, g.col,          (uint32_t)filled,               g.top);
        v3_fill_px(r0, g.col + filled, g.max_width - (uint32_t)filled, g.bg);
        v3_fill_px(r1, g.col,          (uint32_t)filled,               g.bottom);
        v3_fill_px(r1, g.col + filled, g.max_width - (uint32_t)filled, g.bg);
    }
}

/* Capture the visible panel into v3_staging (native pixels, stream pitch).
 * Reads from the device mapping - fb1_hw_map on 16bpp, fb1_map on 8bpp - so
 * the Nautilus path never goes through the 8-bit shadow. ~0.5 ms for the full
 * 768 KB Nautilus frame (cached system RAM, measured on the unit). */
static void v3_capture(void)
{
    uint32_t y;
    const uint8_t *src    = (fb1_native_bpp == 16) ? fb1_hw_map   : fb1_map;
    uint32_t       stride = (fb1_native_bpp == 16) ? fb1_hw_stride : fb1_stride;
    if (stride == g_stream_pitch) {
        memcpy(v3_staging, src, (size_t)g_stream_pitch * g_stream_h);
    } else {
        for (y = 0; y < g_stream_h; y++)
            memcpy(v3_staging + (size_t)y * g_stream_pitch,
                   src + (size_t)y * stride, g_stream_pitch);
    }
    v3_composite_boot(v3_staging);   /* no-op once the boot gate clears */
}

/* Steady-state (no boot compositing, shadow valid) capture: compare the
 * device mapping row-by-row against what the client already has and copy
 * ONLY the dirty rows into v3_staging. An idle tick then costs one
 * row-compare pass (~0.4 ms for a full Nautilus frame, measured) and no
 * full-frame copy. Rows outside [first,last] in v3_staging are left stale -
 * the caller must not read them and must not swap staging/shadow wholesale
 * (see v3_update). Returns 0 if nothing differs. */
static int v3_capture_dirty_rows(uint32_t *first_out, uint32_t *last_out)
{
    uint32_t y, first = g_stream_h, last = 0;
    const uint8_t *src    = (fb1_native_bpp == 16) ? fb1_hw_map   : fb1_map;
    uint32_t       stride = (fb1_native_bpp == 16) ? fb1_hw_stride : fb1_stride;
    for (y = 0; y < g_stream_h; y++) {
        if (memcmp(src + (size_t)y * stride,
                   v3_shadow + (size_t)y * g_stream_pitch, g_stream_pitch) != 0) {
            if (y < first) first = y;
            last = y;
        }
    }
    if (first > last) return 0;
    for (y = first; y <= last; y++)
        memcpy(v3_staging + (size_t)y * g_stream_pitch, src + (size_t)y * stride, g_stream_pitch);
    *first_out = first; *last_out = last;
    return 1;
}

/* Bounding rectangle of everything that differs between v3_staging and
 * v3_shadow. Rows first (one memcmp per row, ~0.4 ms for a full Nautilus
 * frame), then columns only over the dirty rows. Returns 0 if nothing changed. */
static int v3_find_dirty_rect(uint32_t row_lo, uint32_t row_hi,
                              uint32_t *x0, uint32_t *y0, uint32_t *w, uint32_t *h)
{
    uint32_t first = g_stream_h, last = 0, y;
    uint32_t bpp = g_stream_bpp / 8;
    uint32_t minx = g_stream_w, maxx = 0;

    for (y = row_lo; y <= row_hi && y < g_stream_h; y++) {
        if (memcmp(v3_staging + (size_t)y * g_stream_pitch,
                   v3_shadow  + (size_t)y * g_stream_pitch, g_stream_pitch) != 0) {
            if (y < first) first = y;
            last = y;
        }
    }
    if (first > last) return 0;

    for (y = first; y <= last; y++) {
        const uint8_t *a = v3_staging + (size_t)y * g_stream_pitch;
        const uint8_t *b = v3_shadow  + (size_t)y * g_stream_pitch;
        /* Word-wise scan from each end (rows are malloc-aligned and the pitch
         * is a multiple of 4), narrowed to the byte, then to the pixel. */
        uint32_t lim = minx * bpp, i = 0;
        const uint32_t *A = (const uint32_t *)a, *B = (const uint32_t *)b;
        while (i + 4 <= lim && A[i / 4] == B[i / 4]) i += 4;
        while (i < lim && a[i] == b[i]) i++;
        if (i < lim) minx = i / bpp;
        i = g_stream_pitch; lim = maxx * bpp;
        while (i >= lim + 4 && A[i / 4 - 1] == B[i / 4 - 1]) i -= 4;
        while (i > lim && a[i - 1] == b[i - 1]) i--;
        if (i > lim) maxx = (i + bpp - 1) / bpp;
        if (minx == 0 && maxx == g_stream_w) break;
    }
    if (maxx <= minx) { minx = 0; maxx = g_stream_w; }   /* defensive: can't happen once a row differs */
    *x0 = minx; *y0 = first; *w = maxx - minx; *h = last - first + 1;
    return 1;
}

/* Encode rect (x0,y0,w,h) of `src` into v3_enc as a complete v3 frame
 * (9-byte header + payload). Returns the total byte count. */
static size_t v3_encode_rect(const uint8_t *src, uint32_t x0, uint32_t y0,
                             uint32_t w, uint32_t h)
{
    uint32_t bpp   = g_stream_bpp / 8;
    uint32_t pitch = w * bpp;
    size_t   raw   = (size_t)pitch * h;
    uint8_t *payload = v3_enc + STREAM_V3_HDR;
    uint8_t  enc = STREAM_ENC_RAW;
    size_t   n = 0;
    uint32_t y;

    /* Gather the rect contiguously. For a full-width rect this is the frame
     * itself, so encode straight from src. Otherwise use the tail of v3_enc
     * (past any possible encoded output) as the gather area. */
    const uint8_t *rect;
    size_t gathered = 0;
    if (x0 == 0 && w == g_stream_w) {
        rect = src + (size_t)y0 * g_stream_pitch;
    } else {
        uint8_t *g = v3_enc + v3_enc_cap - raw;   /* tail of v3_enc, never overlaps payload */
        for (y = 0; y < h; y++)
            memcpy(g + (size_t)y * pitch,
                   src + (size_t)(y0 + y) * g_stream_pitch + (size_t)x0 * bpp, pitch);
        rect = g;
        gathered = raw;
    }

    /* Tiny rects (cursor blinks, LED-style indicators: a few hundred bytes)
     * go raw - deflate can't win much on them, and miniz's per-call
     * compressor setup costs far more than the bytes it would save. */
    if (raw <= 512) {
        /* fall through to raw */
    } else if (g_stream_enc == STREAM_ENC_DEFLATE) {
        mz_ulong out = (mz_ulong)(v3_enc_cap - STREAM_V3_HDR - gathered);
        if (mz_compress2(payload, &out, rect, (mz_ulong)raw, 1) == MZ_OK && out < raw) {
            enc = STREAM_ENC_DEFLATE; n = (size_t)out;
        }
    } else if (g_stream_enc == STREAM_ENC_PACKBITS) {
        /* packbits_encode() is defined further down; worst case 2x expansion,
         * which v3_enc_cap covers. Only worth it if it actually shrinks. */
        uint32_t out = packbits_encode(rect, (uint32_t)raw, payload);
        if (out < raw) { enc = STREAM_ENC_PACKBITS; n = out; }
    }
    if (enc == STREAM_ENC_RAW) {
        memmove(payload, rect, raw);
        n = raw;
    }
    v3_enc[0] = enc;
    put_le16(v3_enc + 1, (uint16_t)x0);
    put_le16(v3_enc + 3, (uint16_t)y0);
    put_le16(v3_enc + 5, (uint16_t)w);
    put_le16(v3_enc + 7, (uint16_t)h);
    return STREAM_V3_HDR + n;
}

static int v3_send_encoded(int fd, size_t total)
{
    uint8_t hdr[4];
    put_le32(hdr, (uint32_t)total);
    TCP_CORK_ON(fd);
    if (write_all_f(fd, hdr, 4) < 0 || write_all_f(fd, v3_enc, total) < 0) {
        TCP_CORK_OFF(fd);
        return -1;
    }
    TCP_CORK_OFF(fd);
    return 0;
}

/* One v3 update: capture, diff against what the client already has, encode
 * the changed rect (or the whole frame when `force_full` / no valid shadow),
 * apply the byte-rate cap, send, and on success promote staging to shadow.
 * Returns 1 sent, 0 nothing sent (unchanged, or deferred by the cap - the
 * caller may retry next tick), -1 socket error. `want_empty` makes an
 * unchanged frame answer with an explicit empty rect (pull-mode 0xFE). */
static int v3_update(int fd, int force_full, int want_empty)
{
    uint32_t x0 = 0, y0 = 0, w = g_stream_w, h = g_stream_h;
    uint32_t rlo = 0, rhi = g_stream_h - 1;
    size_t total;
    int changed, partial_staging = 0;
    struct boot_bar_geom bg; int bar_filled;
    /* Boot-gate compositing (splash rows / progress bar) needs the full-copy
     * path so v3_composite_boot() has a whole frame to paint into. Both
     * helpers short-circuit to 0 once the gate clears. */
    int compositing = boot_splash_active_rows() > 0 || boot_progress_bar_state(&bg, &bar_filled);

    if (force_full || !v3_shadow_valid || compositing) {
        v3_capture();                    /* full copy (+ boot compositing) */
        if (force_full || !v3_shadow_valid) {
            changed = 1;
        } else {
            changed = v3_find_dirty_rect(0, g_stream_h - 1, &x0, &y0, &w, &h);
        }
    } else {
        changed = v3_capture_dirty_rows(&rlo, &rhi);
        partial_staging = 1;             /* only rows [rlo,rhi] of v3_staging are fresh */
        if (changed)
            changed = v3_find_dirty_rect(rlo, rhi, &x0, &y0, &w, &h);
    }
    if (changed)
        g_diff_idle = 0;   /* also when the byte-rate cap defers the send below */
    if (changed && (size_t)w * h * 4 >= (size_t)g_stream_w * g_stream_h * 3) {
        if (partial_staging) { v3_capture(); partial_staging = 0; }
        x0 = 0; y0 = 0; w = g_stream_w; h = g_stream_h;   /* >75% dirty: just send it all */
    }
    /* Nautilus MODE/PAGE popup detection only needs re-running when the
     * change reaches one of its two template regions (see lit_state()). */
    if (changed && y0 <= LIT_BAND_Y1 &&
        ((x0 <= LIT_MODE_UL_X1) || (x0 + w - 1 >= LIT_CLOSE_X_X0)))
        g_lit_dirty = 1;
    if (!changed) {
        if (!want_empty) return 0;
        total = v3_encode_rect(v3_staging, 0, 0, 0, 0);
        return v3_send_encoded(fd, total) < 0 ? -1 : 1;
    }
    total = v3_encode_rect(v3_staging, x0, y0, w, h);
    if (!v3_bucket_take(total + 4))
        return 0;
    if (v3_send_encoded(fd, total) < 0) return -1;
    if (partial_staging) {
        /* Only the sent rows are fresh in staging: fold them into the shadow. */
        uint32_t y;
        for (y = y0; y < y0 + h; y++)
            memcpy(v3_shadow + (size_t)y * g_stream_pitch,
                   v3_staging + (size_t)y * g_stream_pitch, g_stream_pitch);
    } else {
        uint8_t *t = v3_shadow; v3_shadow = v3_staging; v3_staging = t;
    }
    v3_shadow_valid = 1;
    return 1;
}

#define STREAM_HELLO_SIZE 9
#define STREAM_HELLO_MAX  (STREAM_HELLO_SIZE + 64 + 128)

struct stream_handshake {
    int                fd;
    size_t             have, need;
    uint8_t            hello[STREAM_HELLO_MAX];
    struct sockaddr_in peer;
    struct timespec    deadline;
};

static void stream_handshake_close(struct stream_handshake *hs, const char *reason)
{
    if (hs->fd >= 0) {
        log_access(inet_ntoa(hs->peer.sin_addr), 0, reason);
        close(hs->fd);
        hs->fd = -1;
    }
}

#define STREAM_VER_MIN 0x02
#define STREAM_VER_MAX 0x03

static int stream_handshake_reject(struct stream_handshake *hs, const char *reason)
{
    uint8_t fail[5];
    memcpy(fail, MAGIC, 4);
    fail[4] = 0x01;
    (void)write_all(hs->fd, fail, sizeof(fail));
    stream_handshake_close(hs, reason);
    return -1;
}

/* Version-related refusals carry the daemon's supported range after the
 * status byte so a client can tell "I'm too old" from "I'm too new" and say
 * so: KSCR + status + ver_min + ver_max (7 bytes). status 0x04 =
 * VERSION_MISMATCH (hello version byte outside [ver_min, ver_max]); status
 * 0x03 = FORMAT_NEEDS_NEWER_VERSION (version accepted, but this hardware's
 * pixel format can't be carried in it - reconnect with ver_max). */
static void stream_reply_version_status(int fd, uint8_t status)
{
    uint8_t rsp[7];
    memcpy(rsp, MAGIC, 4);
    rsp[4] = status;
    rsp[5] = STREAM_VER_MIN;
    rsp[6] = STREAM_VER_MAX;
    (void)write_all(fd, rsp, sizeof(rsp));
}

/* Read one bounded stream hello without ever waiting for the peer. */
static int stream_handshake_read(struct stream_handshake *hs)
{
    for (;;) {
        ssize_t n;
        size_t want;

        if (hs->need == 0 && hs->have == STREAM_HELLO_SIZE) {
            const uint8_t *hdr = hs->hello;
            if (memcmp(hdr, MAGIC, 4) != 0)
                return stream_handshake_reject(hs, "bad magic");
            if (hdr[4] < STREAM_VER_MIN || hdr[4] > STREAM_VER_MAX) {
                char why[64];
                snprintf(why, sizeof(why), "VERSION_MISMATCH: client v%u, daemon supports v%u-v%u",
                         hdr[4], STREAM_VER_MIN, STREAM_VER_MAX);
                stream_reply_version_status(hs->fd, 0x04);
                stream_handshake_close(hs, why);
                return -1;
            }
            if (hdr[7] == 0 || hdr[7] > 64 || hdr[8] > 128)
                return stream_handshake_reject(hs, "bad credential lengths");
            hs->need = STREAM_HELLO_SIZE + hdr[7] + hdr[8];
        }
        if (hs->need && hs->have == hs->need)
            return 1;

        want = hs->need ? hs->need - hs->have : STREAM_HELLO_SIZE - hs->have;
        n = recv(hs->fd, hs->hello + hs->have, want, 0);
        if (n > 0) {
            hs->have += (size_t)n;
            continue;
        }
        if (n == 0) {
            stream_handshake_close(hs, hs->need ? "credential read error" : "incomplete hello");
            return -1;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
        if (errno == EINTR)
            continue;
        stream_handshake_close(hs, hs->need ? "credential read error" : "incomplete hello");
        return -1;
    }
}

static int do_handshake(int fd, uint8_t *mode_out, uint8_t *fps_out, uint8_t *ver_out,
                        const struct sockaddr_in *peer, const uint8_t *hello)
{
    const uint8_t *hdr = hello;  /* KSCR(4) + ver(1) + mode(1) + fps(1) + ulen(1) + plen(1) */
    uint8_t  rsp[4 + 1 + 2 + 2 + 4 + PAL_ENTRIES * 3];
    char     user[65], pass[129];
    uint8_t  fail[5];
    uint8_t  ulen, plen;
    int      i, j, auth;
    const char *peer_ip = inet_ntoa(peer->sin_addr);

    memcpy(fail, MAGIC, 4);

    /* Magic/version and credential-length are NOT re-checked here: do_handshake()
     * has exactly one caller, and it's only ever reached with a `hello` that
     * stream_handshake_read() already validated on both counts (its own
     * "bad magic/version"/"bad credential lengths" rejects, right above)
     * before returning 1 - re-checking here would be dead code (confirmed
     * unreachable, not just unlikely; removed 2026-09-19). ulen/plen are
     * still trusted from hdr since that's exactly what stream_handshake_read()
     * already bounded to [1,64]/[0,128] before sizing hs->need. */
    ulen = hdr[7];
    plen = hdr[8];

    memcpy(user, hdr + STREAM_HELLO_SIZE, ulen);
    if (plen)
        memcpy(pass, hdr + STREAM_HELLO_SIZE + ulen, plen);
    user[ulen] = '\0';
    pass[plen] = '\0';

    const char *auth_reason = NULL;
    auth = check_auth(user, pass, &auth_reason);
    memset(pass, 0, sizeof(pass));

    if (auth != 0) {
        char logbuf[192];
        snprintf(logbuf, sizeof(logbuf), "user=%s: %s", user,
                 auth_reason ? auth_reason : "wrong password");
        fail[4] = (auth == -2) ? 0x02 : 0x01;
        write_all(fd, fail, 5);
        log_access(peer_ip, 0, logbuf);
        return -1;
    }

    *mode_out = hdr[5];
    if (*mode_out != MODE_PULL && *mode_out != MODE_CHANGE) {
        fail[4] = 0x01;
        write_all(fd, fail, 5);
        log_access(peer_ip, 0, "invalid stream mode");
        return -1;
    }
    *fps_out  = hdr[6] ? hdr[6] : FPS_MAX;
    if (*fps_out > FPS_MAX) *fps_out = FPS_MAX;
    *ver_out  = hdr[4];

    /* A v2 client can only render index8+palette. On RGB565 hardware there is
     * no palette - 3.0.1 fed such clients the low byte of each RGB565 word as
     * an "index", which is where the wrong Nautilus colours came from. Refuse
     * with a distinct status so the client can say "update me" instead of
     * showing garbage. */
    if (*ver_out == 0x02 && g_stream_fmt != STREAM_FMT_INDEX8) {
        stream_reply_version_status(fd, 0x03);
        log_access(peer_ip, 0, "FORMAT_NEEDS_NEWER_VERSION: v2 client on RGB565 hardware - needs protocol v3");
        return -1;
    }

    i = 0;
    memcpy(rsp + i, MAGIC, 4);              i += 4;
    rsp[i++] = 0x00;                       /* status ok */
    if (*ver_out == 0x02) {
        rsp[i++] = (uint8_t)(fb_w & 0xFF);     /* width LE16 */
        rsp[i++] = (uint8_t)(fb_w >> 8);
        rsp[i++] = (uint8_t)(fb_h & 0xFF);     /* height LE16 */
        rsp[i++] = (uint8_t)(fb_h >> 8);
    } else {
        put_le16(rsp + i, (uint16_t)g_stream_w); i += 2;   /* VISIBLE geometry */
        put_le16(rsp + i, (uint16_t)g_stream_h); i += 2;
        rsp[i++] = g_stream_fmt;
        rsp[i++] = (uint8_t)g_stream_bpp;
        rsp[i++] = g_stream_enc;               /* the encoder this daemon will use */
        rsp[i++] = 0x00;                       /* flags - reserved, always 0 */
    }
    if (*ver_out == 0x02 || g_stream_fmt == STREAM_FMT_INDEX8) {
        for (j = 0; j < PAL_ENTRIES; j++) {    /* palette: 256  x RGB8 */
            rsp[i++] = (uint8_t)(pal_r[j] >> 8);
            rsp[i++] = (uint8_t)(pal_g[j] >> 8);
            rsp[i++] = (uint8_t)(pal_b[j] >> 8);
        }
    }
    log_access(peer_ip, 1, NULL);
    return write_all(fd, rsp, i);
}

static void inject_key(int code, int val)
{
    /* struct input_event on 32-bit Linux: { long tv_sec(4); long tv_usec(4);
     * unsigned short type(2); unsigned short code(2); int value(4); } = 16 bytes.
     * Using explicit long so the layout stays correct if built on 64-bit. */
    struct { long tv_sec; long tv_usec; unsigned short type; unsigned short code; int value; } ev;
    char buf[16];
    int n;

    /* Primary: vkbd.ko proc interface - loaded at startup, reopen if stale */
    if (vkbd_fd < 0)
        vkbd_fd = open("/proc/.vkbd", O_WRONLY);
    set_cloexec(vkbd_fd);
    if (vkbd_fd >= 0) {
        n = snprintf(buf, sizeof(buf), "%d %d\n", code, val);
        /* snprintf returns the would-be length; clamp to what actually fits so a
         * truncated format can never make write() read past buf.  (Callers bound
         * code/val today, but this keeps inject_key safe if reused.) */
        if (n < 0) return;
        if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
        if (write(vkbd_fd, buf, n) >= 0) return;
        close(vkbd_fd); vkbd_fd = -1;
    }

    /* Fallback: /dev/uinput virtual device.  Writing to /dev/input/eventX does NOT
     * inject events - that requires uinput.  Open and configure on first use. */
    if (kbd_fd < 0) {
        struct uinput_user_dev uidev;
        int i;
        kbd_fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
        if (kbd_fd < 0) return;
        set_cloexec(kbd_fd);

        ioctl(kbd_fd, UI_SET_EVBIT,  EV_KEY);
        ioctl(kbd_fd, UI_SET_EVBIT,  EV_SYN);
        for (i = 1; i < KEY_CNT; i++)
            ioctl(kbd_fd, UI_SET_KEYBIT, i);

        memset(&uidev, 0, sizeof(uidev));
        snprintf(uidev.name, UINPUT_MAX_NAME_SIZE, "Kronos SR Fallback");
        uidev.id.bustype = BUS_USB;
        uidev.id.vendor  = 0x0001;
        uidev.id.product = 0x0002;
        uidev.id.version = 0x0001;
        if (write(kbd_fd, &uidev, sizeof(uidev)) < 0 ||
            ioctl(kbd_fd, UI_DEV_CREATE) < 0) {
            close(kbd_fd); kbd_fd = -1; return;
        }
        usleep(100000);   /* allow kernel to register the device */
    }

    memset(&ev, 0, sizeof(ev));
    ev.type  = KBD_EV_KEY;
    ev.code  = (unsigned short)code;
    ev.value = val;
    if (write(kbd_fd, &ev, sizeof(ev)) < 0) {
        ioctl(kbd_fd, UI_DEV_DESTROY);
        close(kbd_fd); kbd_fd = -1;
        return;
    }
    ev.type = KBD_EV_SYN; ev.code = 0; ev.value = 0;
    (void)write(kbd_fd, &ev, sizeof(ev));
}

/* Clamp v into [lo,hi].  Used everywhere a client-supplied numeric value feeds
 * into an nks4_inject command: we never want to forward an out-of-range value
 * to the kernel module (which has its own defense-in-depth bounds checks, but
 * a client should always see its input snapped to something valid, not ERR'd
 * for a merely-out-of-range-but-otherwise-well-formed request). */
static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Write one command line to /proc/.nks4inject (BTN/BTN_DOWN/BTN_UP/TOUCH/ROT/ANALOG
 * - see nks4_inject.c's own header comment for the grammar).  Returns 0 on success,
 * -1 if the module isn't loaded or the write failed.  All callers below are
 * responsible for clamping/validating their arguments BEFORE calling this - this
 * function only formats and writes, it does not re-validate. */
static int nks4_write(const char *fmt, ...)
{
    char buf[80];
    va_list ap;
    int n;

    if (!g_nks4_loaded || nks4_fd < 0)
        return -1;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof(buf))
        return -1;
    return write_all(nks4_fd, buf, (size_t)n) == 0 ? 0 : -1;
}

/* Raw button codes held by BTN_DOWN and not yet released.  A client that sends
 * BTN_DOWN is assumed to still be holding the button until it sends BTN_UP, so
 * the daemon never releases one on its own except as a safety net:
 *   - the owner that pressed it is no longer the control owner (stream client
 *     disconnected, replaced, or the listen IP was rebound),
 *   - the persistent ctrl session closed (see ctrl_fd_close()),
 *   - BTN_HOLD_MAX_S passed since the last BTN_DOWN for that code,
 *   - the daemon is shutting down.
 * Indexed by the raw code (0-127), so a repeated BTN_DOWN for a held code just
 * refreshes its owner and timer. */
#define BTN_CODE_MAX   127
#define BTN_HOLD_MAX_S 15
static struct {
    unsigned char   held;
    uint32_t        owner;
    struct timespec since;
} g_btn_held[BTN_CODE_MAX + 1];

/* Strict decimal 0-127 with nothing trailing; -1 otherwise.  Out-of-range codes
 * are rejected rather than clamped: a clamped code is a different button. */
static int btn_parse_code(const char *s)
{
    int v = 0, digits = 0;

    for (; *s >= '0' && *s <= '9'; s++) {
        v = v * 10 + (*s - '0');
        if (++digits > 3) return -1;
    }
    if (digits == 0 || *s != '\0' || v > BTN_CODE_MAX) return -1;
    return v;
}

static void btn_held_set(int code)
{
    g_btn_held[code].held  = 1;
    g_btn_held[code].owner = g_ctrl_allowed_ip;
    clock_gettime(CLOCK_MONOTONIC, &g_btn_held[code].since);
}

static void btn_held_release(int code, const char *why)
{
    if (!g_btn_held[code].held) return;
    g_btn_held[code].held = 0;
    nks4_write("BTN_UP %d\n", code);
    fprintf(stderr, "screenremote: released held button %d (%s)\n", code, why);
}

static void btn_held_release_all(const char *why)
{
    int c;
    for (c = 0; c <= BTN_CODE_MAX; c++)
        btn_held_release(c, why);
}

/* Main-loop safety net: release anything whose owner lost control or whose
 * hold outlived BTN_HOLD_MAX_S.  Resolution is the main loop's select()
 * timeout (at most 1 s), which is fine against a 15 s limit. */
static void btn_held_pump(void)
{
    struct timespec now;
    int c;

    clock_gettime(CLOCK_MONOTONIC, &now);
    for (c = 0; c <= BTN_CODE_MAX; c++) {
        if (!g_btn_held[c].held) continue;
        if (g_btn_held[c].owner != g_ctrl_allowed_ip)
            btn_held_release(c, "owner gone");
        else if (now.tv_sec - g_btn_held[c].since.tv_sec >= BTN_HOLD_MAX_S)
            btn_held_release(c, "hold timeout");
    }
}

/* Reads onscreen_touch_pad_mode from /proc/.nks4inject_status - this is
 * CSTGFrontPanel::sInstance[0x104], which nks4_inject.c already exposes
 * read-only (see its own touch_pad_mode_read()). Confirmed (2026-07-14, via
 * Eva decompilation) to be a COMBINED signal, not just "Enable Pad Play":
 * CFormOmnimodePads::OnHide() unconditionally clears it on navigating away
 * from the page, and OnShow() only sets it when the page is shown AND Enable
 * Pad Play is on - so nonzero means both "on the Pads page" and "pad play
 * enabled" at once, and zero safely covers every case PADMAP should NOT
 * fire in (wrong page, pads disabled, or Chord Assign active - OnShow()
 * doesn't arm the flag in that mode either). Read fresh on every touch
 * rather than cached - this is normal-context proc I/O, not RT-context, and
 * the flag can change between taps (mode switches, page navigation). */
static int pad_play_active(void)
{
    int fd;
    char buf[256];
    ssize_t n;
    const char *p;

    fd = open("/proc/.nks4inject_status", O_RDONLY);
    if (fd < 0)
        return 0;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    p = strstr(buf, "onscreen_touch_pad_mode=");
    if (!p)
        return 0;
    return atoi(p + strlen("onscreen_touch_pad_mode=")) != 0;
}

/* Framebuffer pixel fingerprint for "are we on the Pads (touch to play)
 * page" - added after sInstance[0x104]/pad_play_active() was live-tested
 * and disproved as a page/mode signal (2026-07-14). fb1_map is a direct
 * mmap() onto the hardware framebuffer (see fb1 init), so this is always
 * live with zero staleness, no polling delay. Calibrated the same way as
 * PADMAP's regions: sampled a point 5px inset from each pad box's top-left
 * corner while confirmed on the Pads page (all 8 read the same uniform
 * pad-box-background value, 219) and confirmed none of the 8 read that
 * value on a different tab (mostly 15, a couple outliers) - requiring ALL
 * 8 to match is a strong discriminator, since another page coincidentally
 * matching all 8 specific coordinates is very unlikely. */
#define PAD_FINGERPRINT_VALUE 219
#define PAD_FINGERPRINT_INSET 5

static int on_pads_page(void)
{
    int i, matches = 0;
    if (!fb1_map)
        return 0;
    fb1_shadow_sync();
    for (i = 0; i < NUM_PAD_REGIONS; i++) {
        struct pad_region *r = &g_pad_regions[i];
        int x = r->x0 + PAD_FINGERPRINT_INSET;
        int y = r->y0 + PAD_FINGERPRINT_INSET;
        if (x < 0 || x >= (int)fb_w || y < 0 || y >= (int)fb_h)
            continue;
        if (fb1_map[y * (int)fb1_stride + x] == PAD_FINGERPRINT_VALUE)
            matches++;
    }
    return matches == NUM_PAD_REGIONS;
}

/* Chord Assign / Enable Pad Play / Fixed Velocity toggle indicators -
 * calibrated 2026-07-14 by before/after REGION diffs around each click
 * (bulk pixel dump, since per-pixel PIXEL queries were too slow for a wide
 * scan and the exact click coordinate turned out to be offset from the
 * actual colored indicator). All three are a small red LED-style dot:
 * bright red (palette idx ~50, R~246) when ON, dark/muted red (idx ~59-61,
 * R~105-129) when OFF - confirmed against the user's live toggling of all
 * three, both directions. Checking the palette's R channel at a threshold
 * (not an exact index match) is more robust to minor anti-aliasing/
 * rendering variance than requiring one specific index. Remarkably evenly
 * spaced (399-59=340, 739-399=340) - all three are likely one shared
 * widget template repeated at fixed intervals along the same row. */
#define TOGGLE_BRIGHT_R_THRESHOLD 200
#define CHORD_ASSIGN_PX      59
#define CHORD_ASSIGN_PY     102
#define ENABLE_PAD_PLAY_PX  399
#define ENABLE_PAD_PLAY_PY  103
#define FIXED_VELOCITY_PX   739
#define FIXED_VELOCITY_PY   102

static int toggle_is_on(int x, int y)
{
    unsigned char idx;
    if (!fb1_map || x < 0 || x >= (int)fb_w || y < 0 || y >= (int)fb_h)
        return 0;
    fb1_shadow_sync();
    idx = fb1_map[y * (int)fb1_stride + x];
    return (pal_r[idx] >> 8) > TOGGLE_BRIGHT_R_THRESHOLD;
}

static int chord_assign_on(void)    { return toggle_is_on(CHORD_ASSIGN_PX, CHORD_ASSIGN_PY); }
static int enable_pad_play_on(void) { return toggle_is_on(ENABLE_PAD_PLAY_PX, ENABLE_PAD_PLAY_PY); }
static int fixed_velocity_on(void)  { return toggle_is_on(FIXED_VELOCITY_PX, FIXED_VELOCITY_PY); }

/* UI mode detection - server-side port of KronosScreenRemote's
 * Detection/ModeDetector.cs and Detection/CombiProgramEditDetector.cs, so the
 * daemon becomes the source of truth for MODE/EDITCTX instead of every client
 * re-deriving it from the streamed pixels on its own. Same reference pixel
 * sets (mode_detect_refs.h, extracted from the client's own embedded PNGs),
 * same per-channel tolerance and match-fraction thresholds - kept in lockstep
 * deliberately so daemon and client never disagree about what "Combi mode"
 * looks like.
 *
 * One deviation from the client: the client's LUT bakes in the user's
 * brightness/contrast/gamma tone curve (MainWindow.Streaming.cs RebuildLut),
 * which the daemon has no equivalent of. We score directly against pal_r/g/b
 * - the raw hardware palette also used by toggle_is_on() above - i.e. the
 * client's un-adjusted case. If a firmware/panel revision's native palette
 * drifts enough to matter, widen MODE_MATCH_TOLERANCE rather than trying to
 * reproduce the client's tone curve here. */
#define MODE_MATCH_TOLERANCE   30      /* +/- per channel, matches client's ColorTolerance */
#define MODE_MATCH_THRESHOLD   0.85    /* matches client's ModeDetector.ModeThreshold */
#define EDIT_MATCH_THRESHOLD   0.98    /* matches client's CombiProgramEditDetector.MatchThreshold */

static double mode_ref_score(const struct mode_px_ref *refs, int count)
{
    int i, matches = 0;
    if (!fb1_map || !refs || count <= 0)
        return 0.0;
    fb1_shadow_sync();
    for (i = 0; i < count; i++) {
        const struct mode_px_ref *p = &refs[i];
        unsigned char idx;
        int lr, lg, lb;
        if (p->x >= fb_w || p->y >= fb_h)
            continue;
        idx = fb1_map[(int)p->y * (int)fb1_stride + (int)p->x];
        lr = pal_r[idx] >> 8;
        lg = pal_g[idx] >> 8;
        lb = pal_b[idx] >> 8;
        if (abs(lr - p->r) <= MODE_MATCH_TOLERANCE &&
                abs(lg - p->g) <= MODE_MATCH_TOLERANCE &&
                abs(lb - p->b) <= MODE_MATCH_TOLERANCE)
            matches++;
    }
    return (double)matches / (double)count;
}

/* Returns 1-7 (Setlist..Disk) for a confidently-matched mode banner, or 0 if
 * none scores above threshold (e.g. mid-transition, or a dialog covers the
 * top-left corner). Picks the single highest-scoring mode, same as the
 * client's ModeDetector.Identify(). */
static int detect_ui_mode(void)
{
    int m, best_mode = 0;
    double best_score = MODE_MATCH_THRESHOLD;
    for (m = 1; m <= 7; m++) {
        double s = mode_ref_score(g_mode_refs[m], g_mode_ref_counts[m]);
        if (s > best_score) { best_score = s; best_mode = m; }
    }
    return best_mode;
}

#define EDITCTX_NONE     0
#define EDITCTX_COMBI    1
#define EDITCTX_SEQUENCE 2

/* Program-edit-in-context sub-state: MODE=3 (Program) but the top-right
 * tempo-area widget at (696,39) is showing "COMBI" or "SEQ" instead of a
 * tempo, meaning this Program is being edited from within a Combi/Song
 * rather than standalone. See mode_detect_refs.h for why the Sequence case
 * has no reference data yet (client-side never implemented it either) - it
 * is wired up here so filling in g_seq_edit_ref later is a data-only change. */
static int detect_program_edit_context(void)
{
    if (mode_ref_score(g_combi_edit_ref, g_combi_edit_ref_count) >= EDIT_MATCH_THRESHOLD)
        return EDITCTX_COMBI;
    if (g_seq_edit_ref_count > 0 &&
            mode_ref_score(g_seq_edit_ref, g_seq_edit_ref_count) >= EDIT_MATCH_THRESHOLD)
        return EDITCTX_SEQUENCE;
    return EDITCTX_NONE;
}

/* Authoritative MODE= value: screen detection first, falling back to the
 * last BUTTON-commanded mode (g_mode) only while detection is inconclusive.
 * Keeps STATE/SYSINFO answering something sane through a brief transition
 * frame instead of dropping back to 0/init every time the banner redraws.
 *
 * This is now the FALLBACK path, used only when eva_mode.ko isn't loaded or
 * hasn't resolved yet - see get_mode_state() below, which prefers the
 * eva_mode.ko reading (exact, no thresholds) and only calls this when that
 * source is unavailable (e.g. early boot, before Eva has started). */
static int current_ui_mode(void)
{
    int m = detect_ui_mode();
    return m ? m : (int)g_mode;
}

/* eva_mode.ko's raw Eva ESysMode ordinal (0-6, Eva's own arbitrary C++ enum
 * declaration order - see docs/EVA_ModeManager_probe.md) translated to this
 * daemon's public MODE=1..7 wire numbering (see STATE's doc comment above
 * and docs/api.md). Calibrated live against pixel ground truth 2026-07-17,
 * every one of the 7 values independently confirmed. Index = raw SYS_MODE. */
static const int g_eva_sysmode_to_pub[7] = {
    3, /* 0 = Program  */
    2, /* 1 = Combi    */
    6, /* 2 = Global   */
    7, /* 3 = Disk     */
    4, /* 4 = Sequence */
    5, /* 5 = Sampling */
    1, /* 6 = Setlist  */
};

/* Shared by eva_mode_read()/eva_mode_stage() below - both used to carry an
 * identical copy of this open+read+NUL-terminate sequence. Returns 1 with
 * buf NUL-terminated on a successful (nonempty) read, 0 (buf untouched) if
 * eva_mode.ko isn't loaded, its /proc node isn't there, or the read failed -
 * callers already treat all of those the same way (return 0, don't touch
 * *out_*).
 *
 * A successful read is reused for EVA_MODE_CACHE_MS. One MODE_DETAIL used to
 * cost up to three separate reads of the node, and a client polling STATE and
 * SYSINFO back to back two more - each one a trip into eva_mode.ko, which
 * takes Eva's mmap_sem. The cache is dropped by every mutating ctrl command
 * (see process_ctrl_cmd()), so a reply to "BTN ... then STATE" is never served
 * from before the button press; the only staleness left is up to
 * EVA_MODE_CACHE_MS after a change made on the unit's own panel. Failed reads
 * are not cached. Well under EVA_CONFIRM_DELAY_MS, so the boot gate's
 * confirm-after-delay re-read is always a fresh one. */
#define EVA_MODE_CACHE_MS 100
static char            g_eva_cache[256];
static int             g_eva_cache_valid;
static struct timespec g_eva_cache_t;

static int eva_mode_slurp(char *buf, size_t cap)
{
    int fd;
    ssize_t n;
    struct timespec now;

    if (!g_eva_mode_loaded || cap == 0)
        return 0;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (!g_eva_cache_valid ||
        (now.tv_sec - g_eva_cache_t.tv_sec) * 1000L +
        (now.tv_nsec - g_eva_cache_t.tv_nsec) / 1000000L >= EVA_MODE_CACHE_MS) {
        g_eva_cache_valid = 0;
        fd = open("/proc/.eva_mode", O_RDONLY);
        if (fd < 0)
            return 0;
        n = read(fd, g_eva_cache, sizeof(g_eva_cache) - 1);
        close(fd);
        if (n <= 0)
            return 0;
        g_eva_cache[n] = '\0';
        g_eva_cache_valid = 1;
        g_eva_cache_t = now;
    }
    snprintf(buf, cap, "%s", g_eva_cache);
    return 1;
}

/* Reads eva_mode.ko's /proc/.eva_mode - a single line, at most
 * EVA_MODE_CACHE_MS old (see eva_mode_slurp()). Returns 1 and fills *out_mode (public
 * 1-7 numbering, already translated) / *out_editctx (0-2, no translation
 * needed - eva_mode.ko's EDITCTX_RAW already matches this daemon's
 * EDITCTX_NONE/COMBI/SEQUENCE numbering) on a resolved reading; returns 0
 * (leaving both untouched) if eva_mode.ko isn't loaded, hasn't resolved yet
 * (Eva not up), or reports a raw SYS_MODE outside the calibrated 0-6 range.
 * out_slot is optional (pass NULL if the caller doesn't need it) - the
 * timbre/track index being Program-edited, -1 when EDITCTX is none.
 * out_pid is likewise optional - eva_mode.ko's EVA_PID, for callers that
 * want to check Eva's process age (see eva_uptime_seconds()) without a
 * second independent /proc scan. */
static int eva_mode_read(int *out_mode, int *out_editctx, int *out_slot, int *out_pid)
{
    int resolved = 0, sysmode = -1, editctx = 0, slot = -1, pid = -1;
    char buf[128];

    if (!eva_mode_slurp(buf, sizeof(buf)))
        return 0;

    if (sscanf(buf, "RESOLVED=%d EVA_PID=%d SYS_MODE=%d EDITCTX_RAW=%d EDITCTX_SLOT=%d",
               &resolved, &pid, &sysmode, &editctx, &slot) != 5 || !resolved)
        return 0;
    if (sysmode < 0 || sysmode >= (int)(sizeof(g_eva_sysmode_to_pub) / sizeof(g_eva_sysmode_to_pub[0])))
        return 0;
    /* editctx gets the same treatment as sysmode above: out-of-range means
     * something about the pointer chain read garbage, so treat the WHOLE
     * reading as unresolved (both fields fall back to pixel detection
     * together in get_mode_state()) rather than passing through a half-
     * trusted value alongside a validated mode - "only lever pixel
     * detection as a fallback if EVA fails for any reason" applies to a bad
     * editctx exactly as much as a bad sysmode. */
    if (editctx < EDITCTX_NONE || editctx > EDITCTX_SEQUENCE)
        return 0;

    *out_mode    = g_eva_sysmode_to_pub[sysmode];
    *out_editctx = editctx;
    if (out_slot)
        *out_slot = slot;
    if (out_pid)
        *out_pid = pid;
    return 1;
}

/* Reads mode_page_hook.ko's /proc/.mode_page_hook - read fresh every call
 * (no caching), same live-read philosophy as eva_mode_read() above. Returns
 * 1 and fills *out_presses with MODE_PRESSES + PAGE_PRESSES on success;
 * returns 0 if the module isn't loaded or the read/parse failed. Only the
 * press count is used: it is lit_state()'s "a MODE/PAGE button was pressed"
 * trigger. The module's own MODE_LIT/PAGE_LIT parity is not reported - a
 * press the popup ignores, or a popup closed by touch, leaves it wrong. */
static int mode_page_hook_presses(unsigned *out_presses)
{
    char buf[160];
    int fd, installed = 0;
    unsigned mode_presses = 0, page_presses = 0;
    ssize_t n;

    if (!g_mode_page_hook_loaded)
        return 0;
    fd = open("/proc/.mode_page_hook", O_RDONLY);
    if (fd < 0)
        return 0;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';

    if (sscanf(buf, "INSTALLED=%d TARGET=%*x TOTAL_CALLS=%*u MODE_LIT=%*u PAGE_LIT=%*u "
                    "MODE_PRESSES=%u PAGE_PRESSES=%u",
               &installed, &mode_presses, &page_presses) != 3 || !installed)
        return 0;

    *out_presses = mode_presses + page_presses;
    return 1;
}

/* Nautilus MODE/PAGE LED state, read off the screen. Both buttons open a
 * full-screen popup with a close X at the top right (lit_detect_refs.h
 * g_lit_close_x); only the MODE popup's title starts with the word "Mode"
 * (g_lit_mode_ul) - the PAGE popup's title is "<mode name> Page Select".
 * That gives the four cases, which are the sole source of MODE_LIT/PAGE_LIT:
 *   X + Mode      -> MODE_LIT=1 PAGE_LIT=0
 *   X, no Mode    -> MODE_LIT=0 PAGE_LIT=1
 *   Mode, no X    -> 0 0 (not a real screen state)
 *   neither       -> 0 0
 *
 * A template matches when at least LIT_MATCH_PCT% of its points agree. Pixel
 * values are only compared with each other, never with stored colours: each
 * class's value is taken from its first three points (majority of three),
 * the classes must differ, and every point must equal its class's value.
 * One match is ~90 uncached 16-bit reads from fb1_hw_map and stops at the
 * first miss past the 5% budget, so a non-popup screen costs a handful. */
#define LIT_MATCH_PCT 95

static uint16_t lit_px_at(const struct lit_px *p)
{
    uint16_t v;
    memcpy(&v, fb1_hw_map + (size_t)p->y * fb1_hw_stride + (size_t)p->x * 2, 2);
    return v;
}

/* pts[] is grouped by class (generator order), each class >= 3 points. */
static int lit_match(const struct lit_px *pts, int n, int nclasses)
{
    uint16_t ref[LIT_MAX_CLASSES];
    int c, i, start = 0, misses = 0, budget = n * (100 - LIT_MATCH_PCT) / 100;

    for (c = 0; c < nclasses; c++) {
        uint16_t a, b, d;
        while (start < n && pts[start].cls != c) start++;
        if (start + 2 >= n || pts[start + 2].cls != c)
            return 0;
        a = lit_px_at(&pts[start]);
        b = lit_px_at(&pts[start + 1]);
        d = lit_px_at(&pts[start + 2]);
        ref[c] = (a == b || a == d) ? a : b;
        for (i = 0; i < c; i++)
            if (ref[i] == ref[c])
                return 0;
    }
    for (i = 0; i < n; i++)
        if (lit_px_at(&pts[i]) != ref[pts[i].cls] && ++misses > budget)
            return 0;
    return 1;
}

/* Current MODE_LIT/PAGE_LIT. Re-runs the detection only when something
 * could have changed it: the stream's dirty rect touched either template
 * region (g_lit_dirty, set in v3_update()), the hook saw a MODE/PAGE press,
 * or no change-mode stream is diffing the screen for us (g_lit_tracked==0),
 * in which case there is no cheaper change signal than the detection
 * itself. Returns 0 if there is no 16bpp framebuffer to read. */
static int lit_state(int *out_mode_lit, int *out_page_lit)
{
    unsigned presses;

    if (!fb1_hw_map || fb_w < 800 || fb_h <= LIT_BAND_Y1)
        return 0;
    if (mode_page_hook_presses(&presses) && presses != g_lit_presses) {
        g_lit_presses = presses;
        g_lit_dirty = 1;
    }
    if (g_lit_dirty || !g_lit_tracked) {
        int x = lit_match(g_lit_close_x, (int)(sizeof(g_lit_close_x) / sizeof(g_lit_close_x[0])),
                          LIT_CLOSE_X_CLASSES);
        int m = x && lit_match(g_lit_mode_ul, (int)(sizeof(g_lit_mode_ul) / sizeof(g_lit_mode_ul[0])),
                               LIT_MODE_UL_CLASSES);
        g_lit_mode = m;
        g_lit_page = x && !m;
        g_lit_dirty = 0;
    }
    *out_mode_lit = g_lit_mode;
    *out_page_lit = g_lit_page;
    return 1;
}

/* Separate, deliberately independent of eva_mode_read() above: that function
 * already throws away everything but RESOLVED/EVA_PID/SYS_MODE/EDITCTX_RAW/
 * EDITCTX_SLOT (and returns 0 for every unresolved case alike), which is
 * exactly the collapse that left a console-less production unit stuck on
 * RESOLVED=0 for 30+ minutes with no way to tell why (see
 * docs/EVA_ModeManager_probe.md). eva_mode.ko's /proc/.eva_mode now also
 * emits STAGE= on any RESOLVED=0 line - find_task (no process named
 * eva_comm was found at all - the SAME condition that starves
 * update_boot_state()'s own independent find_eva_pid()/
 * eva_uptime_seconds() fallback, so BOOT will never clear via the 180s
 * override either), read_sm_pommi, or read_modemgr_ptr (Eva IS running,
 * but the calibrated address doesn't hold what's expected for this Eva
 * build). This is that field's only consumer - MODE_DETAIL - so a caller
 * without any console/dropbear access still has a way to see it. Returns
 * 0 (out_stage untouched) if eva_mode.ko isn't loaded, its /proc node
 * isn't there, or the reading is actually RESOLVED=1 (nothing to report -
 * callers should gate on eva_resolved instead, same as MODE_DETAIL does). */
static int eva_mode_stage(char *out_stage, size_t cap)
{
    int resolved = 0;
    char buf[128], stage[32];

    if (!eva_mode_slurp(buf, sizeof(buf)))
        return 0;

    if (sscanf(buf, "RESOLVED=%d", &resolved) != 1 || resolved)
        return 0;
    if (sscanf(buf, "RESOLVED=%*d\nSTAGE=%31s", stage) != 1)
        return 0;
    snprintf(out_stage, cap, "%s", stage);
    return 1;
}

/* Autodetecting sm_pommi_addr instead of trusting eva_mode.ko's compiled-in
 * default (a single VA calibrated against one specific Eva build - see
 * docs/EVA_ModeManager_probe.md) - added after a real console-less
 * production unit turned out to be running an Eva build whose sm_poMMI
 * sits at a different address (STAGE=read_sm_pommi on MODE_DETAIL) than the
 * dev unit this was calibrated against. The shipped Eva binary is NOT
 * stripped (confirmed on two real extracted copies, 3.2.2 and 3.2.3 -
 * readelf -s finds 60k+ named symbols in both), so the address doesn't
 * need re-deriving from a decompile every time Korg ships a new Eva build:
 * it can be read directly out of Eva's own on-disk ELF .symtab, the same
 * way `nm`/`readelf -s` do it, entirely mechanically.
 *
 * EVA_SM_POMMI_SYMBOL is the Itanium-mangled name of `CMMI::sm_poMMI`
 * (demangles via c++filt) - confirmed present, at the address that matches
 * eva_mode.ko's own hardcoded default, in the real 3.2.2 Eva binary
 * (/home/share/Decomp/EVA_Decomp/Eva); confirmed present at a DIFFERENT
 * address (0x0ae43190 vs the hardcoded 0x0ae431b0 - a 0x20 byte shift) in
 * the real 3.2.3 Eva binary extracted from KRONOS_Update_3_2_3/mnt/korg/ro/
 * Eva.img, 2026-07-25 - the confirmed root cause of that unit's
 * STAGE=read_sm_pommi. */
#define EVA_BINARY_PATH     "/korg/Eva/Eva"
#define EVA_SM_POMMI_SYMBOL "_ZN4CMMI8sm_poMMIE"   /* CMMI::sm_poMMI */
#define SM_POMMI_RESOLVE_DEADLINE_S 120   /* give up retrying this many s after retries begin */

/* Reads `path`'s ELF32 .symtab (via its owning section's sh_link to find the
 * matching .strtab, not by section name - the SHT_SYMTAB/SHT_STRTAB sh_type
 * fields are what actually define the relationship) looking for `symbol`.
 * Every offset/size pulled from the file is bounds-checked against the
 * actual file size before being used for a read - a truncated, corrupt, or
 * unexpectedly-shaped file just fails closed (returns 0) rather than
 * reading out of bounds or trusting attacker-shaped values; the path itself
 * is a fixed constant, never derived from network/client input, but Eva.img
 * being remounted mid-read (OS update, corruption) is a real possibility
 * this guards against regardless. Returns 1 and fills *out_addr on a
 * successful match, 0 otherwise.
 *
 * out_reason/reason_cap (if out_reason non-NULL): always filled with exactly
 * which check failed, INCLUDING the concrete number behind it (errno, actual
 * size, actual read() return value) wherever one exists - a first version of
 * this just used a fixed string per checkpoint (e.g. a single
 * "stat_or_too_small" covering both "fstat() itself failed" AND "file exists
 * but is suspiciously small", with no size shown) and that collapsed two
 * very different real answers into one useless bucket on the very first live
 * deploy, costing a whole redeploy-and-check cycle to even notice. Takes a
 * caller-owned buffer (not a `const char **` to a string literal) precisely
 * so it can snprintf() live numbers in, not just point at static text.
 *
 * Deliberately uses lseek(SEEK_END)+lseek(SEEK_SET) for the file size,
 * NEVER fstat() - root-caused live 2026-07-25 (see git history/session
 * notes around this date): this binary is built with a modern glibc
 * (>= 2.33) via `-static -m32` against the Kronos's real 2.6.32.11-korg
 * kernel. Modern glibc's fstat() is no longer a direct syscall - it calls
 * fstatat(fd, "", buf, AT_EMPTY_PATH) instead (confirmed by disassembling
 * this project's own build/screenremote binary: `push $0x1000` before the
 * call). This kernel's vfs_fstatat() (fs/stat.c) rejects ANY flag bit
 * outside AT_SYMLINK_NOFOLLOW with -EINVAL, and doesn't even define
 * AT_EMPTY_PATH (added to Linux well after 2.6.32) - so fstat() fails with
 * EINVAL for EVERY file, unconditionally, on this exact target. stat()
 * (used elsewhere in this file) is unaffected - glibc compiles it as
 * fstatat(AT_FDCWD, path, buf, 0), and flag 0 passes the kernel's check -
 * which is exactly why this bug was invisible everywhere except the two
 * fstat() call sites in this file (this one, and load_boot_splash()'s,
 * fixed the same way and at the same time). lseek() is unaffected either
 * way - it's a plain syscall, no fstat-family involvement. */
static int elf32_find_symbol(const char *path, const char *symbol,
                              unsigned long *out_addr, char *out_reason, size_t reason_cap)
{
    int fd, ok = 0;
    Elf32_Ehdr eh;
    Elf32_Shdr *shdrs = NULL;
    Elf32_Sym  *syms  = NULL;
    char       *strtab = NULL;
    off_t fsize;
    int i;
#define SETREASON(...) do { if (out_reason) snprintf(out_reason, reason_cap, __VA_ARGS__); } while (0)

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT)
            SETREASON("not_mounted_yet");
        else
            SETREASON("open_failed_errno_%d", errno);
        return 0;
    }
    fsize = lseek(fd, 0, SEEK_END);
    if (fsize < 0) {
        SETREASON("lseek_end_failed_errno_%d", errno);
        goto out;
    }
    if (lseek(fd, 0, SEEK_SET) != 0) {
        SETREASON("lseek_rewind_failed_errno_%d", errno);
        goto out;
    }
    if (fsize < (off_t)sizeof(eh)) {
        SETREASON("too_small_size_%lld", (long long)fsize);
        goto out;
    }
    {
        ssize_t n;
        errno = 0;
        n = read(fd, &eh, sizeof(eh));
        if (n != (ssize_t)sizeof(eh)) {
            SETREASON("ehdr_read_ret_%zd_errno_%d", n, errno);
            goto out;
        }
    }
    if (memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS32) {
        SETREASON("bad_elf_magic_or_class_%02x%02x%02x%02x_%d",
                   eh.e_ident[0], eh.e_ident[1], eh.e_ident[2], eh.e_ident[3], eh.e_ident[EI_CLASS]);
        goto out;
    }
    if (eh.e_shoff == 0 || eh.e_shnum == 0 || eh.e_shentsize != sizeof(Elf32_Shdr)) {
        SETREASON("bad_shtab_header_off_%u_num_%u_entsz_%u",
                   (unsigned)eh.e_shoff, (unsigned)eh.e_shnum, (unsigned)eh.e_shentsize);
        goto out;
    }
    if ((unsigned long long)eh.e_shoff +
        (unsigned long long)eh.e_shnum * sizeof(Elf32_Shdr) > (unsigned long long)fsize) {
        SETREASON("shtab_out_of_bounds");
        goto out;
    }

    shdrs = malloc((size_t)eh.e_shnum * sizeof(Elf32_Shdr));
    if (!shdrs) {
        SETREASON("alloc_failed_shdrs");
        goto out;
    }
    if (lseek(fd, (off_t)eh.e_shoff, SEEK_SET) < 0) {
        SETREASON("shtab_lseek_errno_%d", errno);
        goto out;
    }
    {
        size_t want = (size_t)eh.e_shnum * sizeof(Elf32_Shdr);
        ssize_t n;
        errno = 0;
        n = read(fd, shdrs, want);
        if (n != (ssize_t)want) {
            SETREASON("shtab_read_ret_%zd_of_%zu_errno_%d", n, want, errno);
            goto out;
        }
    }

    SETREASON("no_symtab_section_of_%u", (unsigned)eh.e_shnum);
    for (i = 0; i < eh.e_shnum; i++) {
        Elf32_Shdr *symtab_sh = &shdrs[i];
        Elf32_Shdr *strtab_sh;
        uint32_t nsyms, j;

        if (symtab_sh->sh_type != SHT_SYMTAB)
            continue;
        if (symtab_sh->sh_link >= (Elf32_Word)eh.e_shnum) {
            SETREASON("symtab_bad_sh_link_%u", (unsigned)symtab_sh->sh_link);
            break;
        }
        strtab_sh = &shdrs[symtab_sh->sh_link];
        if (strtab_sh->sh_type != SHT_STRTAB ||
            symtab_sh->sh_entsize != sizeof(Elf32_Sym) || symtab_sh->sh_size == 0 ||
            strtab_sh->sh_size == 0) {
            SETREASON("symtab_shape_mismatch");
            break;
        }
        if ((unsigned long long)symtab_sh->sh_offset + symtab_sh->sh_size > (unsigned long long)fsize ||
            (unsigned long long)strtab_sh->sh_offset + strtab_sh->sh_size > (unsigned long long)fsize) {
            SETREASON("symtab_or_strtab_out_of_bounds");
            break;
        }

        nsyms = symtab_sh->sh_size / sizeof(Elf32_Sym);
        syms   = malloc((size_t)nsyms * sizeof(Elf32_Sym));
        strtab = malloc((size_t)strtab_sh->sh_size);
        if (!syms || !strtab) {
            SETREASON("alloc_failed_symtab_n_%u", (unsigned)nsyms);
            break;
        }
        if (lseek(fd, (off_t)symtab_sh->sh_offset, SEEK_SET) < 0) {
            SETREASON("symtab_lseek_errno_%d", errno);
            break;
        }
        {
            size_t want = (size_t)nsyms * sizeof(Elf32_Sym);
            ssize_t n;
            errno = 0;
            n = read(fd, syms, want);
            if (n != (ssize_t)want) {
                SETREASON("symtab_read_ret_%zd_of_%zu_errno_%d", n, want, errno);
                break;
            }
        }
        if (lseek(fd, (off_t)strtab_sh->sh_offset, SEEK_SET) < 0) {
            SETREASON("strtab_lseek_errno_%d", errno);
            break;
        }
        errno = 0;
        if (read(fd, strtab, (size_t)strtab_sh->sh_size) != (ssize_t)strtab_sh->sh_size) {
            SETREASON("strtab_read_failed_errno_%d", errno);
            break;
        }
        strtab[strtab_sh->sh_size - 1] = '\0';   /* guard strcmp() below against a truncated last name */

        SETREASON("symbol_not_found_of_%u", (unsigned)nsyms);
        for (j = 0; j < nsyms; j++) {
            if (syms[j].st_name == 0 || syms[j].st_name >= strtab_sh->sh_size)
                continue;
            if (strcmp(strtab + syms[j].st_name, symbol) == 0) {
                *out_addr = (unsigned long)syms[j].st_value;
                ok = 1;
                SETREASON("ok");
                break;
            }
        }
        break;   /* a normal ELF exec has exactly one SHT_SYMTAB */
    }

out:
#undef SETREASON
    free(shdrs);
    free(syms);
    free(strtab);
    close(fd);
    return ok;
}

#define EVA_SM_POMMI_SYSFS_PATH "/sys/module/eva_mode/parameters/sm_pommi_addr"

/* Live-overrides eva_mode.ko's sm_pommi_addr module param via sysfs
 * (module_param(sm_pommi_addr, ulong, 0644) - see eva_mode.c) rather than
 * needing a module reload: eva_mode_read_proc() re-reads the global fresh
 * on every /proc/.eva_mode call, so this takes effect on the very next
 * read. Returns 1 on success. out_reason/reason_cap (if out_reason
 * non-NULL) get a specific failure string, same rationale as
 * elf32_find_symbol()'s identical parameters - this used to just return 0
 * with no way to tell "couldn't open the sysfs file at all" (e.g. /sys not
 * mounted yet, or this kernel/build somehow not exposing per-module
 * parameter sysfs files) apart from "wrote it, but the kernel rejected the
 * value", which are very different problems. Also reads the value straight
 * back after writing and confirms it round-trips - turns "I assume the
 * kernel took it" into a verified fact for the caller, cheap since it's a
 * handful of bytes on an already-open-able sysfs file. */
static int write_eva_sm_pommi_addr(unsigned long addr, char *out_reason, size_t reason_cap)
{
    char buf[32];
    int fd, len;
    ssize_t n;
#define SETWREASON(...) do { if (out_reason) snprintf(out_reason, reason_cap, __VA_ARGS__); } while (0)

    fd = open(EVA_SM_POMMI_SYSFS_PATH, O_WRONLY);
    if (fd < 0) {
        SETWREASON("wr_open_errno_%d", errno);
        return 0;
    }
    len = snprintf(buf, sizeof(buf), "%lu\n", addr);
    errno = 0;
    n = write(fd, buf, (size_t)len);
    close(fd);
    if (n != len) {
        SETWREASON("wr_ret_%zd_of_%d_errno_%d", n, len, errno);
        return 0;
    }

    /* Read back and confirm - a successful write() only proves the kernel
     * accepted the bytes, not that param_set_ulong() parsed them the way
     * we expect (see eva_mode.c: strict_strtoul(), base 0). */
    fd = open(EVA_SM_POMMI_SYSFS_PATH, O_RDONLY);
    if (fd < 0) {
        SETWREASON("wr_readback_open_errno_%d", errno);
        return 0;
    }
    {
        char rbuf[32];
        unsigned long readback = 0;
        n = read(fd, rbuf, sizeof(rbuf) - 1);
        close(fd);
        if (n <= 0) {
            SETWREASON("wr_readback_read_ret_%zd_errno_%d", n, errno);
            return 0;
        }
        rbuf[n] = '\0';
        if (sscanf(rbuf, "%lu", &readback) != 1 || readback != addr) {
            SETWREASON("wr_readback_mismatch_got_%lu", readback);
            return 0;
        }
    }
    SETWREASON("ok");
#undef SETWREASON
    return 1;
}

/* Last known state of the autodetect attempt below - not just a bool,
 * because "it isn't working" needs to be diagnosable on a unit with no
 * console (see elf32_find_symbol()'s *out_reason and MODE_DETAIL's
 * SM_POMMI_AUTO field, its only consumer). Values: "pending" (initial,
 * before the first attempt); any of elf32_find_symbol()'s SETREASON()
 * strings while still retrying (a lookup failure, e.g. "not_mounted_yet" or
 * "too_small_size_4096"); "write_failed:<reason>" (resolved fine, sysfs
 * write/readback didn't stick - see write_eva_sm_pommi_addr(), still
 * retrying, NOT terminal); "ok" is never actually stored here (a
 * successful write logs and clears g_sm_pommi_resolve_pending without
 * touching this string, so it's left holding elf32_find_symbol()'s last
 * "ok" from the resolve step - harmless, MODE_DETAIL callers should gate on
 * EVA_RESOLVED/EVA_STAGE for "did it actually work", not this field once
 * pending goes to 0); or "gave_up:<last-reason>" once the retry deadline
 * hits with no successful+verified write - still on eva_mode.ko's
 * compiled-in default at that point. */
static char g_sm_pommi_status[80] = "pending";   /* sized for the worst-case formatted reason string, see elf32_find_symbol()'s SETREASON() calls */

/* Thin, named wrapper around elf32_find_symbol() for the one symbol this
 * daemon actually needs - see its own header comment above (and
 * EVA_BINARY_PATH/EVA_SM_POMMI_SYMBOL) for the full "why". Called from the
 * main loop's deferred retry (arms on g_sm_pommi_resolve_pending, set
 * alongside eva_mode.ko's load) - each attempt is a single open()+couple of
 * read()s, cheap enough to poll once/sec same as the other deferred
 * loads. Fails silently (returns 0) until EVA_BINARY_PATH's cryptoloop
 * mount actually exists - not an error, just "not there yet" - but always
 * updates g_sm_pommi_status with the specific reason either way. */
static int resolve_eva_sm_pommi_addr(unsigned long *out_addr)
{
    return elf32_find_symbol(EVA_BINARY_PATH, EVA_SM_POMMI_SYMBOL, out_addr,
                              g_sm_pommi_status, sizeof(g_sm_pommi_status));
}

/* Single source of truth for MODE=/EDITCTX= everywhere they're reported
 * (STATE, SYSINFO, MODE_DETAIL): prefers eva_mode.ko's direct memory read
 * (exact - no color thresholds, and the only source that can ever report
 * EDITCTX_SEQUENCE, since no pixel reference bitmap exists for it - see
 * mode_detect_refs.h), falling back to framebuffer pixel detection when
 * eva_mode.ko isn't loaded or hasn't resolved (e.g. early boot before Eva
 * has started, or the kill-switch at /korg/rw/HD/_nomod prevented it from
 * loading at all). *out_source is "eva" or "pixel", for MODE_DETAIL. */
static void get_mode_state(int *out_mode, int *out_editctx, const char **out_source)
{
    if (eva_mode_read(out_mode, out_editctx, NULL, NULL)) {
        *out_source = "eva";
        ss_note_mode_state(*out_mode, *out_editctx);
        return;
    }
    *out_mode    = current_ui_mode();
    *out_editctx = detect_program_edit_context();
    *out_source  = "pixel";
    ss_note_mode_state(*out_mode, *out_editctx);
}

/* Reads the front-panel NKS4 driver's own live boot-progress-bar percentage from
 * /proc/OmapNKS4ProgressBar (format "%3d", see kronosology's
 * reconstructed/OmapNKS4Module/procfs.cpp) and its hardware-version byte from
 * /proc/OmapNKS4HardwareVersion (format "%02u"). This is the state a client needs
 * to redraw that bar itself: the panel board draws it directly over USB to its own
 * LCD, so - same underlying fact apply_boot_splash() documents above - it never
 * touches /dev/fb1 and can never be captured from this daemon's own video stream.
 *
 * Percent is cached for NKS4_PROGRESS_CACHE_MS (see the comment in the body); left
 * at -1 if the file is missing/unreadable (module not loaded, or not real
 * hardware) or reports something outside 0-100. Hardware version IS cached after
 * the first successful read - it's a fixed board-identification byte for the life
 * of the process, not live state - so a caller can poll this every tick without
 * paying for the extra open()/read() once it's known. Returns 1 if pct was read
 * successfully, 0 otherwise (pct is still set to -1 either way, so a caller can
 * always format it directly). */
#define NKS4_PROGRESS_CACHE_MS 250
static int nks4_progress_read(int *out_pct, int *out_hwver)
{
    static int hwver_cached = -1;
    static int pct_cached = -1, pct_cache_valid;
    static struct timespec pct_cache_t;
    struct timespec now;
    FILE *f;
    int   pct = -1;

    /* The percent is reused for NKS4_PROGRESS_CACHE_MS. While the boot gate
     * is closed every streamed frame asks for it at least twice (once to
     * decide whether to composite, once to draw), so at 15 fps this was 30+
     * fopen/fscanf/fclose round trips a second on a value the panel driver
     * moves a few times a second at most - during the boot window, when the
     * rest of the system is busiest. A bar that lags by a quarter second is
     * not visible. Failed reads are cached too: a missing node stays missing. */
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (pct_cache_valid &&
        (now.tv_sec - pct_cache_t.tv_sec) * 1000L +
        (now.tv_nsec - pct_cache_t.tv_nsec) / 1000000L < NKS4_PROGRESS_CACHE_MS) {
        pct = pct_cached;
    } else {
        f = fopen("/proc/OmapNKS4ProgressBar", "r");
        if (f) {
            if (fscanf(f, "%d", &pct) != 1)
                pct = -1;
            fclose(f);
        }
        if (pct < 0 || pct > 100)
            pct = -1;
        pct_cached      = pct;
        pct_cache_t     = now;
        pct_cache_valid = 1;
    }

    if (hwver_cached < 0) {
        f = fopen("/proc/OmapNKS4HardwareVersion", "r");
        if (f) {
            int v;
            if (fscanf(f, "%d", &v) == 1 && v >= 0)
                hwver_cached = v;
            fclose(f);
        }
    }

    *out_pct   = pct;
    *out_hwver = hwver_cached;
    return pct >= 0;
}

/* ── Boot-state gate ──────────────────────────────────────────────────────
 * Goal: never let a client send an interactive command (touch/button/wheel/
 * MIDI/etc.) while the Kronos OS is still booting - only the read-only
 * allowlist (see cmd_class()) is answered during that window, and the
 * decision is made entirely server-side (a client, especially one that just
 * connected, has no way to tell "still booting" from "genuinely idle" on its
 * own - that determination belongs to the daemon, not something every client
 * has to re-derive).
 *
 * Root cause this defends against: eva_mode.ko's RESOLVED=1 only means the
 * sm_poMMI->CMMI::modeManager pointer chain didn't hit NULL/out-of-bounds -
 * it does NOT mean the CModeManager C++ object has finished constructing.
 * Freshly-allocated-but-not-yet-constructed heap memory reads back as small
 * ints, and SYS_MODE=0/EDITCTX_RAW=1 (-> MODE=3 EDITCTX=1, "Program edit
 * while in Combi") is exactly what that looks like - a false-confident
 * reading, not a real one. See docs/EVA_ModeManager_probe.md.
 *
 * Three independent, layered signals clear the gate; any one is sufficient:
 *
 *   1. Debounced EVA_RESOLVED - eva_mode.ko must report RESOLVED=1 with the
 *      SAME (SYS_MODE, EDITCTX_RAW) pair continuously for EVA_DEBOUNCE_MS.
 *      A transient/garbage reading restarts the streak on every value
 *      change, so real construction-in-progress churn is filtered before
 *      the gate trusts it. Fast (typically clears within a second or two of
 *      Eva actually finishing init) but not airtight - see the header
 *      comment for the residual risk (static garbage that happens to read
 *      the same value across the whole window).
 *
 *   2. Eva process-age override - independent of eva_mode.ko entirely (a
 *      pure /proc scan, same "lowest PID" tie-break eva_mode.ko itself uses
 *      to dodge the documented transient-same-named-process bug - see
 *      docs/EVA_ModeManager_probe.md's "gotcha" section). Once the real Eva
 *      process has been alive for EVA_BOOT_UPTIME_OVERRIDE_S, force the gate
 *      open regardless of (1) - by then any construction-in-progress window
 *      is certainly long past. Also the ONLY path that can ever clear the
 *      gate when eva_mode.ko isn't loaded at all (kill-switch, or a load
 *      failure) - without it, a unit missing eva_mode.ko would stay
 *      permanently read-only, which would be a regression, not a safety
 *      win.
 *
 *   3. EVA UI rendering (fb_metrics(), added 2026-07-25) - reuses, verbatim,
 *      the exact same nonblack%/distinct-palette-index signal and
 *      EVA_UI_NONBLACK_PCT/EVA_UI_DISTINCT_MIN/EVA_UI_READY_CHECKS this file
 *      already trusts to time midi_bridge's load (see its own header
 *      comment further down for the calibration: loading is 0%/2 indices,
 *      even the darkest real UI is 21%/17 - "a single-second snap with an
 *      enormous margin"). Exists because (1) depends on eva_mode.ko
 *      resolving a specific hardcoded Eva-process VA (sm_pommi_addr) that
 *      is calibrated per Eva build and can legitimately be wrong for a
 *      build/OS revision it wasn't calibrated against (see EVA_STAGE=
 *      read_sm_pommi on MODE_DETAIL) - live-confirmed on real hardware
 *      2026-07-25: EVA_STAGE stuck at read_sm_pommi (Eva running, address
 *      wrong for this build) while this exact fb_metrics() signal was
 *      already firing correctly (midi_bridge loaded fine same boot). (2)
 *      is a safety net for that case too via the 180s timer, but a slow
 *      one; this is as fast as (1) normally is, entirely independent of
 *      eva_mode.ko, and no less trustworthy than what this file already
 *      lets gate a live kernel-level queue tap into Eva's own MIDI I/O -
 *      a strictly more delicate operation than accepting a BUTTON/TOUCH
 *      command. Does NOT by itself prove EDITCTX/SYS_MODE are readable
 *      (that's what STAGE=read_sm_pommi/read_modemgr_ptr on MODE_DETAIL is
 *      for) - only that Eva is unambiguously past its loading screen and
 *      normal command handling is safe, which is all this gate promises.
 *
 * g_boot_active is a one-way latch: once cleared it stays cleared for the
 * rest of this process's life. The OS doesn't "re-boot" without restarting
 * screenremote itself (which resets every global fresh), so there is no
 * legitimate reason for a mode/page change during normal operation to ever
 * re-arm it. */
#define EVA_DEBOUNCE_MS            600   /* min continuous stable RESOLVED=1 streak before trusted */
#define EVA_CONFIRM_DELAY_MS       500   /* extra settle time + single re-check once debounce first passes */
#define EVA_BOOT_UPTIME_OVERRIDE_S 180   /* Eva alive this long => gate opens unconditionally */

static int g_boot_active = 1;   /* fail-safe: read-only until proven otherwise */

/* Debounce streak state for signal (1) above. */
static int             g_eva_streak_mode    = -1;
static int             g_eva_streak_editctx = -1;
static int             g_eva_streak_active  = 0;
static struct timespec g_eva_streak_since;

/* Debounce streak state for signal (3) above - deliberately separate from
 * main()'s own eva_ready_streak (which gates midi_bridge's load and stops
 * being read once that one-shot fires) since this needs to keep counting
 * for the life of g_boot_active regardless of midi_bridge's own state
 * (kill-switched, already loaded, or a .boot-flag-skipped boot entirely). */
static int g_eva_ui_streak = 0;

/* Scans /proc for the lowest-PID process with comm=="Eva" - same tie-break
 * eva_mode.ko's find_eva_mm() uses, for the same reason (a transient
 * same-named forked child, e.g. from a failed execl() in one of Eva's own
 * USB/disk housekeeping helpers, always has a strictly higher PID than the
 * real long-lived UI process - see docs/EVA_ModeManager_probe.md). Returns
 * -1 if no such process exists yet (Eva hasn't been exec'd, i.e. very early
 * boot). Deliberately independent of eva_mode.ko - this is the fallback
 * path used when that module isn't loaded at all.
 *
 * Reads comm out of /proc/<pid>/stat's parenthesized field 2, NOT
 * /proc/<pid>/comm - that file doesn't exist on this kernel (added in
 * Linux 2.6.33; the Kronos runs 2.6.32.11-korg, see CLAUDE.md). Matches
 * the FIRST '(' to the LAST ')' rather than splitting on whitespace, since
 * comm can itself contain spaces/parens - same technique eva_uptime_seconds()
 * below uses for the fields *after* comm, and what proc(5) itself
 * recommends. */
static int find_eva_pid(void)
{
    DIR *d = opendir("/proc");
    struct dirent *de;
    int best = -1;

    if (!d)
        return -1;
    while ((de = readdir(d)) != NULL) {
        int pid;
        char path[64], buf[256], *lp, *rp;
        FILE *f;

        if (de->d_name[0] < '0' || de->d_name[0] > '9')
            continue;
        pid = atoi(de->d_name);
        if (best >= 0 && pid >= best)
            continue;   /* already have a lower candidate */
        snprintf(path, sizeof(path), "/proc/%d/stat", pid);
        f = fopen(path, "r");
        if (!f)
            continue;
        buf[0] = '\0';
        fgets(buf, sizeof(buf), f);
        fclose(f);
        lp = strchr(buf, '(');
        rp = strrchr(buf, ')');
        if (!lp || !rp || rp <= lp)
            continue;
        if ((size_t)(rp - lp - 1) == 3 && strncmp(lp + 1, "Eva", 3) == 0)
            best = pid;
    }
    closedir(d);
    return best;
}

/* Seconds the given pid has been alive, via /proc/<pid>/stat field 22
 * (starttime, in USER_HZ ticks since boot per proc(5) - sysconf(_SC_CLK_TCK)
 * is always 100 on Linux regardless of the kernel's internal HZ, so no
 * kernel-version-specific constant is needed) against /proc/uptime. Returns
 * -1 if the process doesn't exist or either file can't be read/parsed. */
static long eva_uptime_seconds(int pid)
{
    char path[64], buf[512];
    FILE *f;
    ssize_t n;
    int fd;
    char *rparen;
    unsigned long long starttime = 0;
    double sys_uptime = 0;
    long clk_tck;
    int i;
    char *p;

    if (pid <= 0)
        return -1;

    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';

    /* comm (field 2) is inside parens and may itself contain spaces/parens -
     * skip to the LAST ')' before splitting on whitespace, same technique
     * proc(5) itself recommends. */
    rparen = strrchr(buf, ')');
    if (!rparen)
        return -1;
    p = rparen + 1;
    /* Fields after comm: starttime is field 22, i.e. the 20th whitespace-
     * separated token after comm (field 3 is token 1), so advance exactly 20
     * tokens.  The previous bound (i < 22) stopped one token early and read
     * field 21 (itrealvalue, hardcoded 0 since Linux 2.6.17), making Eva's
     * age equal to the full system uptime - the boot-gate override fired at
     * 180 s of UPTIME regardless of when Eva actually started. */
    for (i = 0; i < 20; i++) {
        p = strchr(p, ' ');
        if (!p)
            return -1;
        p++;
    }
    if (sscanf(p, "%llu", &starttime) != 1)
        return -1;

    f = fopen("/proc/uptime", "r");
    if (!f)
        return -1;
    if (fscanf(f, "%lf", &sys_uptime) != 1) {
        fclose(f);
        return -1;
    }
    fclose(f);

    clk_tck = sysconf(_SC_CLK_TCK);
    if (clk_tck <= 0)
        clk_tck = 100;

    {
        double eva_start_s = (double)starttime / (double)clk_tck;
        double up = sys_uptime - eva_start_s;
        return (up < 0) ? 0 : (long)up;
    }
}

/* One-way gate clear, shared by all three independent clearing signals in
 * update_boot_state() below - frees the boot splash (never needed again once
 * the gate is open) exactly once, whichever signal fires first. */
static void pick_cpu_affinity(const char *when);   /* defined near main() */
static void boot_gate_clear(void)
{
    g_boot_active = 0;
    free(g_boot_splash);
    g_boot_splash = NULL;
    pick_cpu_affinity("boot gate clear");   /* OA.ko's RT task map is complete now */
}

/* Called once per main-loop iteration (see main()) - cheap once latched
 * (g_boot_active == 0 short-circuits immediately), so no throttling needed
 * even though this runs far more often than eva_mode.ko's own /proc/.eva_mode
 * changes. See the block comment above for the signals and why any one of
 * them clears the gate. */
static void update_boot_state(void)
{
    int mode = 0, editctx = 0, pid = -1, resolved;
    struct timespec now;

    if (!g_boot_active)
        return;   /* one-way latch - nothing left to do */

    resolved = eva_mode_read(&mode, &editctx, NULL, &pid);
    clock_gettime(CLOCK_MONOTONIC, &now);

    if (resolved) {
        if (!g_eva_streak_active || mode != g_eva_streak_mode || editctx != g_eva_streak_editctx) {
            g_eva_streak_active  = 1;
            g_eva_streak_mode    = mode;
            g_eva_streak_editctx = editctx;
            g_eva_streak_since   = now;
        } else {
            long elapsed_ms = (now.tv_sec  - g_eva_streak_since.tv_sec)  * 1000 +
                               (now.tv_nsec - g_eva_streak_since.tv_nsec) / 1000000;
            if (elapsed_ms >= EVA_DEBOUNCE_MS) {
                /* Debounce just passed - one more deliberate pause-and-recheck
                 * before committing, on top of the debounce window itself.
                 * Blocks the main loop for EVA_CONFIRM_DELAY_MS, but this
                 * fires exactly once per boot and nothing interactive is
                 * being served yet anyway (that's the whole point of the
                 * gate still being closed) - a one-time, boot-only stall,
                 * not a recurring cost. */
                int cmode = 0, ceditctx = 0, cresolved;
                fprintf(stderr, "screenremote: boot gate: eva_mode.ko debounced stable "
                                 "(MODE=%d EDITCTX=%d), confirming after %dms...\n",
                                 mode, editctx, EVA_CONFIRM_DELAY_MS);
                usleep(EVA_CONFIRM_DELAY_MS * 1000);
                cresolved = eva_mode_read(&cmode, &ceditctx, NULL, NULL);
                if (cresolved && cmode == mode && ceditctx == editctx) {
                    boot_gate_clear();
                    fprintf(stderr, "screenremote: boot gate cleared (eva_mode.ko confirmed stable, "
                                     "MODE=%d EDITCTX=%d)\n", mode, editctx);
                    return;
                }
                fprintf(stderr, "screenremote: boot gate: confirmation check failed (RESOLVED=%d "
                                 "MODE=%d EDITCTX=%d) - resetting streak\n", cresolved, cmode, ceditctx);
                g_eva_streak_active = 0;
            }
        }
    } else {
        g_eva_streak_active = 0;
    }

    /* Fallback/safety-net signal - independent of eva_mode.ko and of the
     * debounce state above. */
    if (pid < 0)
        pid = find_eva_pid();
    if (pid > 0) {
        long up = eva_uptime_seconds(pid);
        if (up >= EVA_BOOT_UPTIME_OVERRIDE_S) {
            boot_gate_clear();
            fprintf(stderr, "screenremote: boot gate cleared (Eva pid=%d alive %lds)\n", pid, up);
        }
    }

    /* Signal (3) - see the block comment above for the full "why" (reuses
     * midi_bridge's own proven EVA-UI-rendering signal). Guarded on
     * g_boot_active still being set so a clear from (1) or (2) above this
     * same call doesn't pay for an extra fb_metrics() sample or double-log. */
    if (g_boot_active) {
        int pct = 0, dist = 0;
        fb_metrics(&pct, &dist);
        if (pct >= EVA_UI_NONBLACK_PCT && dist >= EVA_UI_DISTINCT_MIN) {
            if (++g_eva_ui_streak >= EVA_UI_READY_CHECKS) {
                boot_gate_clear();
                fprintf(stderr, "screenremote: boot gate cleared (EVA UI rendering: "
                                 "nonblack=%d distinct=%d)\n", pct, dist);
            }
        } else {
            g_eva_ui_streak = 0;
        }
    }
}

/* Touch calibration storage.
 *
 * The client's calibration mesh describes this unit's touch panel, so it lives
 * on the unit rather than on whichever PC happens to connect: one file,
 * LOG_DIR/calibration.txt, reachable over FTP so a user can delete it to go
 * back to an uncalibrated mapping. The daemon never interprets the text, it
 * only stores and returns it; the format belongs to the client ("G=<n>
 * M=<c,r,dx,dy;...> D=<x,y;...>"). cal_text_valid() limits it to that
 * character set and length so the file can't hold anything else. */
#define CAL_FILE     LOG_DIR "/calibration.txt"
#define CAL_TEXT_MAX 4096

static int cal_text_valid(const char *t)
{
    size_t n = 0;
    for (; t[n]; n++) {
        if (n >= CAL_TEXT_MAX) return 0;
        if (!strchr("0123456789-,;= GMD", t[n])) return 0;
    }
    return n > 0;
}

/* Same-directory temp file + rename, so a power loss mid-write leaves either
 * the old file or the new one, never a truncated one. */
static int cal_store(const char *text)
{
    const char *tmp = CAL_FILE ".tmp";
    size_t len = strlen(text);
    int fd, ok;

    mkdir(LOG_DIR, 0775);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    set_cloexec(fd);
    ok = write_all(fd, text, len) == 0 && write_all(fd, "\n", 1) == 0 && fsync(fd) == 0;
    close(fd);
    if (!ok || rename(tmp, CAL_FILE) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* 0 and the stored text (trailing newline stripped) if a valid calibration
 * file exists; -1 if it is missing, unreadable or not valid calibration text. */
static int cal_load(char *out, size_t outsz)
{
    FILE *f = fopen(CAL_FILE, "r");
    size_t n;

    if (!f) return -1;
    set_cloexec(fileno(f));
    n = fread(out, 1, outsz - 1, f);
    fclose(f);
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
        out[--n] = '\0';
    return cal_text_valid(out) ? 0 : -1;
}

/* Command classes for access control and the boot gate (see docs/api.md's
 * "Read-only allowlist exception" and update_boot_state()'s block comment):
 *   CMD_RO_ALWAYS    - read-only AND answered even during boot: STATE/
 *                      MODE_DETAIL/SYSINFO are how a client polls for BOOT to
 *                      clear, PALETTE is the fixed lookup table needed to
 *                      decode the video stream at all (boot splash included),
 *                      VERSION is static build metadata - none are synth state.
 *   CMD_RO_BOOTGATED - read-only (any IP may ask, no ownership needed) but
 *                      rejected while BOOT=1: these report touch/pad/pixel
 *                      activity that is meaningless (no legitimate touch input
 *                      exists while BOOT=1) or, for PIXEL/REGION, could be read
 *                      as a claim about live UI content that isn't trustworthy
 *                      yet.
 *   CMD_OWNER_ALWAYS - ownership required but answered even during boot:
 *                      CAL_GET, which a client reads once right after
 *                      connecting (often while the unit is still booting).
 *   CMD_MUTATING     - everything else: ownership required, rejected in boot.
 * Shared by the ctrl-accept path (ownership bypass) and process_ctrl_cmd()
 * (boot-gate enforcement) so the two can never drift apart. */
#define CMD_MUTATING      0
#define CMD_RO_BOOTGATED  1
#define CMD_RO_ALWAYS     2
#define CMD_OWNER_ALWAYS  3
static int cmd_class(const char *line)
{
    if (strcmp(line, "PALETTE") == 0 ||
        strcmp(line, "STATE") == 0 ||
        strcmp(line, "MODE_DETAIL") == 0 ||
        strcmp(line, "VERSION") == 0 ||
        strcmp(line, "MODEL") == 0 ||
        strcmp(line, "SYSINFO") == 0)
        return CMD_RO_ALWAYS;
    if (strcmp(line, "LASTTOUCH") == 0 ||
        strcmp(line, "PADMAP_LIST") == 0 ||
        strcmp(line, "PADMAP_STATE") == 0 ||
        strncmp(line, "PIXEL ", 6) == 0 ||
        strncmp(line, "REGION ", 7) == 0)
        return CMD_RO_BOOTGATED;
    if (strcmp(line, "CAL_GET") == 0)
        return CMD_OWNER_ALWAYS;
    return CMD_MUTATING;
}

/* ── Boot splash compositing ──────────────────────────────────────────────
 * During boot, /dev/fb1 itself only ever contains the green footer band's
 * loading text (rows ~527-540) - the KORG wordmark, engine badges, and
 * "KRONOS / MUSIC WORKSTATION" title lockup above it are rendered by the
 * touch panel's OWN separate firmware/MCU directly onto the LCD, never
 * written to fb1 at all (confirmed against OmapNKS4Module's video.cpp -
 * SendFillData, the panel-local progress-bar opcode, never carries pixel
 * data, and SendPixelDataRegion, the only opcode that does, only ever
 * forwards whatever fb1 actually contains). So a client watching the raw
 * fb1 stream during boot sees only scattered text on an otherwise-black
 * frame - nothing like what's really on the physical screen.
 *
 * This composites a static copy of that background (extracted once, by
 * hand, from a local KRONOS_Vxxxxx.VSB firmware image via
 * tools/extract_boot_splash.py - see that script's own header for why it's
 * neither run at build time nor committed anywhere: the bitmap is Korg's
 * copyrighted artwork, not a protocol fact, matching kronosology's own
 * stance in docs/modules/KRONOS_V06R06.VSB.md) under the live fb1 capture's
 * top rows (row count comes from the asset file's own header, extracted as
 * ~526 - up to but not including the green footer band), leaving every row
 * from there down (the footer band and anything else) exactly as fb1
 * itself reports it. Purely
 * cosmetic - has no bearing on the BOOT= gate itself (see
 * update_boot_state() above), which is what actually decides whether
 * commands are accepted; this only affects what the video stream looks
 * like while that gate is closed. */
/* Whether this unit shows a NAUTILUS boot screen rather than a Kronos one.
 * The two are completely different mechanisms, and only the Kronos one needs
 * anything composited at all:
 *
 *   Kronos 1/2 - the panel MCU renders the whole splash (KORG wordmark,
 *     engine badges, "KRONOS / MUSIC WORKSTATION" title lockup) from a bitmap
 *     baked into its own firmware, straight onto the LCD. It never reaches
 *     fb1, so a client watching the stream would otherwise see an almost
 *     black frame - hence the KSPL asset and apply_boot_splash().
 *   Nautilus - its panel firmware contains no boot bitmap at all (a hard
 *     negative result, see `Nautilus Research/MAIN/05_ui_eva/
 *     nautilus_boot_splash_search.md`). The machine draws its own
 *     near-full-screen NAUTILUS boot artwork into fb1 instead, so the live
 *     capture already shows the real thing and there is nothing to
 *     substitute - confirmed on real hardware 2026-09-22, when compositing a
 *     wordmark here produced a visible SECOND logo over the machine's own.
 *
 * So this exists only to keep the Kronos asset off a Nautilus. Keyed on the
 * panel subsystem's own hardware-version byte (/proc/OmapNKS4HardwareVersion;
 * 2 = the Nautilus AM335x panel), because it is the PANEL that decides
 * whether any boot artwork reaches fb1, with the framebuffer's native depth
 * as a fallback for a unit whose panel byte is unreadable - exactly the same
 * two signals, in the same priority order, detect_device_model() already
 * reconciles for FAMILY=NAUTILUS. */
static int is_nautilus_boot_screen(void)
{
    if (g_panel_hwver >= 0)
        return g_panel_hwver == 2;
    return fb1_native_bpp == 16;
}

#define BOOT_SPLASH_PATH  LOG_DIR "/boot_splash.bin"   /* FTP-visible - user deploys by hand, see docs/api.md */
#define BOOT_SPLASH_MAGIC "KSPL"
#define BOOT_SPLASH_VERSION 1
#define BOOT_SPLASH_MAX_ROWS 600   /* sanity cap - never more than a full frame */

/* Validates a complete in-memory boot-splash asset - KSPL header followed
 * immediately by its pixel bytes, exactly BOOT_SPLASH_PATH's own on-disk
 * layout (see docs/api.md's "Boot splash" section) - and, if it checks
 * out, mallocs a copy of just the pixel portion into g_boot_splash/_w/
 * _rows. Shared by both sources load_boot_splash() below tries (the
 * on-device file, and the optional compile-time embedded fallback) so
 * validation can never drift between the two - a caller only needs to
 * hand it bytes+length, regardless of where they came from. `source` is
 * just for the log line. Returns 1 on success, 0 on any rejection
 * (already logged to stderr). */
static int parse_boot_splash_buf(const uint8_t *buf, size_t len, const char *source)
{
    uint32_t w, rows, pixels;
    uint8_t *copy;

    if (len < 9) {
        fprintf(stderr, "screenremote: %s too short for a boot-splash header, ignoring\n", source);
        return 0;
    }
    if (memcmp(buf, BOOT_SPLASH_MAGIC, 4) != 0 || buf[4] != BOOT_SPLASH_VERSION) {
        fprintf(stderr, "screenremote: %s has wrong magic/version, ignoring\n", source);
        return 0;
    }
    w    = buf[5] | (buf[6] << 8);
    rows = buf[7] | (buf[8] << 8);
    if (w != fb_w || rows == 0 || rows > BOOT_SPLASH_MAX_ROWS || rows > fb_h) {
        fprintf(stderr, "screenremote: %s dimensions %ux%u don't match fb1 %ux%u, ignoring\n",
                source, w, rows, fb_w, fb_h);
        return 0;
    }
    pixels = w * rows;
    if (len != 9 + (size_t)pixels) {
        fprintf(stderr, "screenremote: %s size doesn't match its own header, ignoring\n", source);
        return 0;
    }
    copy = malloc(pixels);
    if (!copy)
        return 0;
    memcpy(copy, buf + 9, pixels);

    g_boot_splash      = copy;
    g_boot_splash_w    = w;
    g_boot_splash_rows = rows;
    fprintf(stderr, "screenremote: boot splash loaded from %s (%ux%u)\n", source, w, rows);
    return 1;
}

/* Called once at startup, after fb1_open() has established fb_w/fb_h.
 * Prefers the on-device file (BOOT_SPLASH_PATH) so it can be swapped out
 * live during calibration without a daemon rebuild; falls back to the
 * compile-time embedded copy (if this build has one - see
 * HAVE_EMBEDDED_BOOT_SPLASH above) when that file is missing or fails
 * validation. Neither source available is not an error - compositing
 * simply stays off and the client sees the plain (mostly-black) live fb1
 * capture during boot, same as before this feature existed.
 *
 * Sizes via lseek(SEEK_END)+lseek(SEEK_SET), NEVER fstat() - this daemon's
 * fstat() calls fail unconditionally on real hardware (modern glibc's
 * fstat() compiles to fstatat(fd,"",buf,AT_EMPTY_PATH); this kernel's
 * vfs_fstatat() rejects any flag outside AT_SYMLINK_NOFOLLOW with -EINVAL
 * and predates AT_EMPTY_PATH entirely - root-caused 2026-07-25, see
 * elf32_find_symbol()'s identical fix and header comment for the full
 * writeup). Before this fix, this function's on-device override path was
 * silently DEAD on every real unit - fstat() always failed, so this always
 * fell straight through to the embedded copy (or nothing) regardless of
 * whether BOOT_SPLASH_PATH actually existed - the same bug, independently
 * discovered here while fixing it for sm_pommi_addr autodetection. */
static void load_boot_splash(void)
{
    int fd;
    off_t fsize;
    uint8_t *filebuf;

    fd = open(BOOT_SPLASH_PATH, O_RDONLY);
    if (fd >= 0) {
        fsize = lseek(fd, 0, SEEK_END);
        if (fsize > 0 && fsize <= 8 * 1024 * 1024 && lseek(fd, 0, SEEK_SET) == 0) {
            filebuf = malloc((size_t)fsize);
            if (filebuf) {
                if (read(fd, filebuf, (size_t)fsize) == fsize &&
                        parse_boot_splash_buf(filebuf, (size_t)fsize, BOOT_SPLASH_PATH)) {
                    free(filebuf);
                    close(fd);
                    return;
                }
                free(filebuf);
            }
        }
        close(fd);
    }

#ifdef HAVE_EMBEDDED_BOOT_SPLASH
    parse_boot_splash_buf(boot_splash_data, boot_splash_data_len, "<embedded boot_splash_data.h>");
#endif
}

/* How many leading rows of an outgoing frame should come from the boot
 * splash instead of live fb1 right now - shared by every frame-send path
 * (capture_to_staging()'s change-mode compositor below, AND send_frame()'s
 * pull-mode direct sender - see its own comment for why it needs this too)
 * so none of them can independently disagree about whether/how much to
 * substitute. 0 means "use fb1 for every row", the steady-state case once
 * the boot gate clears. Never touches fb1_map itself - eva_mode.ko/
 * pixel-based mode detection (both of which read fb1_map directly) keep
 * seeing the real, truthful capture regardless of what any outgoing
 * stream shows. */
static uint32_t boot_splash_active_rows(void)
{
    if (!g_boot_active || !g_boot_splash || g_boot_splash_w != fb_w)
        return 0;
    /* Kronos-class panels only. The KSPL asset IS the Kronos panel firmware's
     * own splash - KORG wordmark, engine badges, "KRONOS / MUSIC WORKSTATION"
     * title lockup - and a Nautilus shows none of that on its real screen, so
     * substituting it there would be actively wrong rather than merely
     * imprecise. It also happens to validate on a Nautilus (same 800-pixel
     * width, 526 rows <= this fb's 600), which is exactly how a stray
     * boot_splash.bin/boot_splash_data.h built for a Kronos ended up being
     * composited on one. A Nautilus needs no substitute - it puts its own
     * boot artwork in fb1, which the live capture already carries. */
    if (is_nautilus_boot_screen())
        return 0;
    return g_boot_splash_rows;
}

/* Composites the loaded splash (if any) into the top rows of an already-
 * fb1-filled staging buffer. Called from capture_to_staging() only. */
static void apply_boot_splash(uint8_t *buf)
{
    uint32_t rows = boot_splash_active_rows();
    if (rows)
        memcpy(buf, g_boot_splash, (size_t)g_boot_splash_w * rows);
}

/* Real definition - see the forward decl (near send_frame(), earlier in this
 * file) for the full contract. Fills *g with this hardware's boot-bar geometry
 * and *out_filled with the live fill width in pixels (already reduced from the
 * raw 0-100 percent to a [0, g->max_width] pixel count) if the front panel's
 * boot progress bar should be composited into the outgoing frame right now.
 * Returns 0 (nothing to draw, *g / *out_filled untouched) if the boot gate is
 * closed, OmapNKS4Module.ko's own /proc interface is unavailable, this
 * hardware revision draws no bar at all, or the reconstructed geometry
 * doesn't fit the live framebuffer's resolution.
 *
 * Everything forks on the panel subsystem's own hardware-version byte, which
 * identifies the panel that draws the bar rather than the host board - see
 * nks4_progress_read()'s own header comment for where that byte comes from.
 * Each branch below carries its own source citation; in outline:
 *
 *   hwver 1 / 3 (Kronos 2) and the default branch (Kronos 1) - geometry and
 *     colours reconstructed from two independent disassemblies that land on
 *     the same numbers: the host driver
 *     (kronosology/reconstructed/OmapNKS4Module/driver.cpp,
 *     COmapNKS4Driver::SetProgressBarPercent) and the panel firmware itself
 *     (kronosology/reconstructed/K1_V06R06/clcdc.c, clcdc_progress_bar). Two
 *     scanlines tall, palette index 9 (bright red "highlight") on the top row
 *     and index 1 (dim red "base") on the bottom for the filled portion, with
 *     index 0xC0 (dark neutral grey) as the unfilled remainder on both rows.
 *   hwver 2 (Nautilus) - same two scanlines, but ONE pink (RGB565 0xfaf4 =
 *     255,93,165) for both filled rows and RGB565 0x4228 for the remainder,
 *     at its own geometry, taken from that machine's own differently-built
 *     OmapNKS4Module.ko. Before 3.1.0 this returned 0 here ("this hw rev
 *     draws no bar at all"), read from the KRONOS module's hwver==2 early
 *     return - true of that build, not of the Nautilus's own.
 *
 * apply_boot_progress_bar() / v3_composite_boot() / send_frame() are where
 * the resulting colours actually get written; none of them knows which
 * machine it is on. */
static int boot_progress_bar_state(struct boot_bar_geom *g, int *out_filled)
{
    int pct, hwver;

    if (!g_boot_active)
        return 0;
    if (!nks4_progress_read(&pct, &hwver))
        return 0;

    if (hwver == 2) {
        /* Nautilus / AM335x panel subsystem. Its OmapNKS4Module.ko is a
         * DIFFERENT build from the Kronos one and takes its own branch in
         * COmapNKS4Driver::SetProgressBarPercent - where the Kronos branches
         * emit four 8bpp SendFillData opcodes (two rows x fill/remainder),
         * this one emits two 16bpp SendFillData16 opcodes, each covering both
         * rows at once, so both rows are ONE colour here rather than the
         * Kronos's bright/dim red pair.
         *
         * Constants read straight out of that module's own hwver==2 path
         * (/sbin/OmapNKS4Module.ko on a real Nautilus, HWVER=02, disassembled
         * 2026-09-22):
         *     mov  esi, 0x1f5                  ; bar width   = 501 px
         *     imul eax, [screenWidth], 0x149   ; row         = 329
         *     add  eax, 0x99                   ; col         = 153
         *     mov  edx, 0x4228                 ; remainder   = RGB565 0x4228
         *     movzx edi, word [progressBarFgColor16bpp]  ; = RGB565 0xfaf4
         * 0xfaf4 expands to (255, 93, 165) - the pink the real unit shows,
         * matching the colour reported from hardware; 0x4228 to (66, 69, 66),
         * a dark neutral grey, the same role index 0xC0 plays on Kronos.
         *
         * Row 329 is in PANEL coordinates, i.e. the 800x480 the Nautilus LCD
         * actually shows, which is exactly the crop the v3 stream carries -
         * no rebasing needed. Confirmed correct on a real Nautilus boot
         * 2026-09-22 - unlike the Kronos 2 numbers below, these needed no
         * empirical nudge on top of the disassembly.
         *
         * Also confirmed NECESSARY, the same day, by muting this branch for
         * one boot: the bar then vanished from the stream entirely. So the
         * Nautilus splits the two - it draws its boot LOGO into fb1 (which
         * is why nothing is composited for that, see
         * is_nautilus_boot_screen()) but draws its progress BAR panel-side
         * over USB, exactly as Kronos does, where fb1 never sees it. */
        g->row = 329; g->col = 153; g->max_width = 501;
        g->top = g->bottom = bar_color_565(0xfaf4);
        g->bg  = bar_color_565(0x4228);
    } else if (hwver == 1 || hwver == 3) {
        /* Kronos 2 / D2550. row=434/col=75 are the raw reconstructed constants
         * (driver.cpp's SetProgressBarPercent); EMPIRICALLY CORRECTED 2026-07-19
         * against a real D2550 unit (HWVER=01) - the raw constants rendered 3px
         * too far left and 1px too far down versus the real physical bar, so
         * col is nudged +3 and row -1 here. Not re-derived from a fresh
         * disassembly - this is a live-hardware fix layered on top of the
         * reconstruction, kept as an explicit offset from the documented raw
         * values rather than silently overwriting them, so the discrepancy
         * stays visible. The Kronos 1 branch below has NOT been verified
         * against real hardware and may need the same kind of correction. */
        g->row = 433; g->col = 78;  g->max_width = 650;   /* Kronos 2 / D2550 */
        g->top = bar_color_idx(9); g->bottom = bar_color_idx(1); g->bg = bar_color_idx(0xC0);
    } else {
        g->row = 348; g->col = 146; g->max_width = 512;   /* Kronos 1 (v06R06) and unknown/default - UNVERIFIED against real hardware */
        g->top = bar_color_idx(9); g->bottom = bar_color_idx(1); g->bg = bar_color_idx(0xC0);
    }
    if (g->row + 1 >= fb_h || g->col + g->max_width > fb_w)
        return 0;   /* doesn't fit this resolution - skip rather than write out of bounds */

    if (pct < 0) pct = 0; else if (pct > 100) pct = 100;
    *out_filled = (int)((uint32_t)pct * g->max_width / 100);
    return 1;
}

/* Paints the boot progress bar into an already-fb1-filled (and boot-splash-
 * composited) staging buffer - called from capture_to_staging() only, AFTER
 * apply_boot_splash() so the bar overrides whatever the static splash bitmap
 * has at those two rows (that resource predates any live percent - see
 * KRONOS_V06R06.VSB.md's "Boot splash resource" section, which documents no
 * such line as part of its own content). send_frame()'s pull-mode path can't
 * reuse this directly (no full-frame buffer to write into - see that
 * function's own header comment on why), so it composites the same two rows
 * inline instead, sharing boot_progress_bar_state() for the geometry/percent
 * so the two paths can't disagree. */
static void apply_boot_progress_bar(uint8_t *buf)
{
    struct boot_bar_geom g;
    int filled;
    if (!boot_progress_bar_state(&g, &filled))
        return;
    memset(buf + g.row       * fb_w + g.col,          g.top.idx,    (size_t)filled);
    memset(buf + g.row       * fb_w + g.col + filled, g.bg.idx,     (size_t)(g.max_width - filled));
    memset(buf + (g.row + 1) * fb_w + g.col,          g.bottom.idx, (size_t)filled);
    memset(buf + (g.row + 1) * fb_w + g.col + filled, g.bg.idx,     (size_t)(g.max_width - filled));
}

/* eSTGAnalogDeviceCode raw byte packing, derived from ShortInvertNkS4AnalogValue's
 * own disassembly: with byte1=0, ebx = byte0*4 exactly (the AND-0x3f8-then-
 * conditionally-OR-4 sequence cancels out for every byte0 parity), and the
 * consuming Handle-, Slider-, and Knob- code reads ebx>>3 as its 0-127 display value.
 * So byte0>>1 == displayed value, i.e. to reach display value V (0-127) send
 * byte0 = V*2.  Confirmed empirically on hardware for knobs, sliders, and the
 * value slider (all three read cleanly, exactly matching this formula).
 *
 * Tempo (device code 26) and Damper (29) DO take the same byte0 = V*2 input,
 * but neither can be jumped to directly the way the others can: a large
 * single-step change produces inconsistent, non-repeatable results, while a
 * smooth monotonic ramp through intermediate values is clean and precisely
 * reproducible (confirmed identical ascending and descending for Tempo -
 * value 0=40bpm ... 127=297bpm, non-linear). See TEMPO's own comment below
 * for the ramping this requires; nks4_analog_write() itself stays a single
 * fire-and-forget call for the other commands, which do not need ramping.
 *
 * Full eSTGAnalogDeviceCode table (0-30, joystick/vector/ribbon/aftertouch/
 * pedal/switch/damper included) lives in nks4_inject.c's own header comment.
 * JOYSTICK/VECTOR/RIBBON/AFTERTOUCH/PEDAL/FOOTSWITCH/DAMPER below all reuse
 * this same helper and formula and are now hardware-confirmed (see each
 * command's own comment below for what was tested) - RIBBON's Z axis is the
 * one remaining untested exception. */
static int nks4_analog_write(int device_code, int value_0_127)
{
    int byte0 = clampi(value_0_127, 0, 127) * 2;
    return nks4_write("ANALOG %d %d 0\n", device_code, byte0);
}

/* Tempo (device code 26) and Damper (29) tolerate the identical byte0 = V*2
 * input every other analog control does, but a direct jump to a target value
 * produces inconsistent, non-repeatable results on real hardware - a smooth
 * monotonic ramp through every intermediate value does not.  Confirmed for
 * Tempo with a full 0-127 sweep in both directions (identical BPM ascending
 * and descending); confirmed for Damper with a 256-step ramp.  This wraps
 * nks4_analog_write() in a step loop, 1 unit per call, so callers of TEMPO/
 * DAMPER get the reliable behaviour without needing to know why.
 *
 * *state tracks the value THIS DAEMON last commanded (init -1 = unknown).  On
 * the first call there is no known starting point to ramp from, so it jumps
 * directly (best effort, same as before this existed).  Every call after
 * that ramps from the last commanded value - a physical hand on the same
 * control between calls would desync this tracking, the same caveat any
 * absolute-position software control over a real analog input has.
 *
 * Blocks the calling thread for the ramp's duration (worst case ~127 steps),
 * same tradeoff CHORD's hold_ms already makes elsewhere in this file. */
/* DEFERRED, not blocking.  The old version ran the whole ramp inline with
 * usleep(25000) between steps, so a single TEMPO or DAMPER command stopped the
 * entire single-threaded daemon for up to 127 * 25 ms.  Measured on hardware
 * 2026-08-17: DAMPER 0->127 took 3.190 s and a concurrent STATE query was
 * stalled 2.940 s - no frames, no ctrl, no MIDI drain and no stuck-note
 * watchdog for three seconds, from one client command that could be repeated
 * back-to-back indefinitely.
 *
 * Now a start/pump pair: _start() records the target and returns immediately,
 * and _pump() emits at most one step per main-loop iteration.  The pacing is
 * unchanged (RAMP_STEP_MS between steps, every intermediate value visited in
 * order), so the hardware behaviour this ramp exists for is preserved exactly -
 * only the waiting moved off the main thread.  The main loop clamps its
 * select() timeout while a ramp is pending, the same way it already does for a
 * held CC (see cc_flush/cc_pending). */
#define RAMP_STEP_MS  25   /* the proven-smooth Damper ramp pace */
#define RAMP_SLOTS     2   /* TEMPO (dev 26) and DAMPER (dev 29) are the only users */

struct analog_ramp {
    int              active;       /* slot in use - device_code 0 is a VALID
                                    * eSTGAnalogDeviceCode, so it can never be
                                    * the "unused" sentinel */
    int              device_code;
    int              target;
    int             *state;        /* &g_tempo_value / &g_damper_value */
    struct timespec  next;         /* when this slot's next step is due */
};
static struct analog_ramp g_ramps[RAMP_SLOTS];

static void nks4_analog_ramp_start(int device_code, int target_0_127, int *state)
{
    int target = clampi(target_0_127, 0, 127);
    int i, free_i = -1;

    /* No known starting point - jump directly, identical to the old first-call
     * behaviour.  A ramp needs somewhere to ramp *from*. */
    if (*state < 0) {
        nks4_analog_write(device_code, target);
        *state = target;
        return;
    }
    for (i = 0; i < RAMP_SLOTS; i++) {
        if (g_ramps[i].active && g_ramps[i].device_code == device_code) {
            /* Retarget a ramp already in flight: update where it is heading,
             * leave *state alone so it continues smoothly from where it got to
             * rather than restarting. */
            g_ramps[i].target = target;
            return;
        }
        if (!g_ramps[i].active && free_i < 0)
            free_i = i;
    }
    if (*state == target)
        return;                    /* already there */
    if (free_i < 0) {              /* can't happen with 2 devices and 2 slots */
        nks4_analog_write(device_code, target);
        *state = target;
        return;
    }
    g_ramps[free_i].active      = 1;
    g_ramps[free_i].device_code = device_code;
    g_ramps[free_i].target      = target;
    g_ramps[free_i].state       = state;
    clock_gettime(CLOCK_MONOTONIC, &g_ramps[free_i].next);   /* first step now */
}

/* One step per active ramp, at most, per call.  Returns 1 while any ramp is
 * still running so the caller can shorten its select() timeout. */
static int nks4_analog_ramp_pump(void)
{
    struct timespec now;
    int i, pending = 0;

    clock_gettime(CLOCK_MONOTONIC, &now);
    for (i = 0; i < RAMP_SLOTS; i++) {
        struct analog_ramp *r = &g_ramps[i];
        if (!r->active)
            continue;
        if (*r->state == r->target) { r->active = 0; continue; }
        if (now.tv_sec > r->next.tv_sec ||
                (now.tv_sec == r->next.tv_sec && now.tv_nsec >= r->next.tv_nsec)) {
            *r->state += (r->target > *r->state) ? 1 : -1;
            nks4_analog_write(r->device_code, *r->state);
            r->next = now;
            r->next.tv_nsec += RAMP_STEP_MS * 1000000L;
            if (r->next.tv_nsec >= 1000000000L) {
                r->next.tv_nsec -= 1000000000L;
                r->next.tv_sec++;
            }
            if (*r->state == r->target) { r->active = 0; continue; }
        }
        pending = 1;
    }
    return pending;
}

/* Shutdown: land every in-flight ramp on its commanded target immediately.
 * Without this, exiting mid-ramp leaves the control physically parked at
 * whatever intermediate value the last step happened to write - a half-pressed
 * damper pedal, say - which the blocking version could never do because it
 * always ran to completion.  Writes the target directly rather than continuing
 * to pace: at shutdown the final position matters, smoothness does not.  Safe
 * to call when nks4_inject never loaded (nks4_write() checks g_nks4_loaded). */
static void nks4_analog_ramp_finish_all(void)
{
    int i;
    for (i = 0; i < RAMP_SLOTS; i++) {
        struct analog_ramp *r = &g_ramps[i];
        if (!r->active)
            continue;
        if (*r->state != r->target) {
            *r->state = r->target;
            nks4_analog_write(r->device_code, r->target);
        }
        r->active = 0;
    }
}

/* A synthetic TOUCH_DOWN immediately followed by TOUCH_UP (or a burst of
 * TOUCH_MOVE steps) reaches HandleTouchPanel only microseconds apart - two
 * back-to-back write()s to /proc/.nks4inject, versus the tens-of-milliseconds
 * a real finger's contact/scan naturally spans. Confirmed on hardware
 * (2026-07-14): a zero-delay TOUCH_DOWN + 13x TOUCH_MOVE + TOUCH_UP dragged
 * across the on-screen Pan knob collapsed into a single tap (selected the
 * field, value unchanged) instead of a drag; the identical sequence paced
 * ~30ms apart correctly scrubbed the value end to end. Same root cause class
 * as DAMPER/TEMPO needing a real-time ramp instead of an instant jump (see
 * nks4_analog_ramp() above) - the touch/gesture state machine on the other
 * end evidently needs real elapsed time between samples, not just correct
 * coordinates. This pacing is the suspected fix for Pads' chord-on-tap too
 * (untested directly - no confirmed Pads screen coordinates yet), since a
 * zero-dwell down+up is exactly the kind of input a debounce/contact-time
 * filter on a small touch target would discard. */
static void touch_pace(void)
{
    static struct timespec last;
    static int have_last;
    struct timespec now;
    long elapsed_ms;

    clock_gettime(CLOCK_MONOTONIC, &now);
    if (have_last) {
        elapsed_ms = (now.tv_sec - last.tv_sec) * 1000L
                   + (now.tv_nsec - last.tv_nsec) / 1000000L;
        if (elapsed_ms < TOUCH_MIN_INTERVAL_MS) {
            usleep((useconds_t)(TOUCH_MIN_INTERVAL_MS - elapsed_ms) * 1000);
            clock_gettime(CLOCK_MONOTONIC, &now);
        }
    }
    last = now;
    have_last = 1;
}

/* Touch-Y -> velocity, calibrated 2026-07-14 against real hardware: 10
 * paired (touch_y, resulting MIDI velocity) samples, gathered by clicking
 * through a client and physically touching the same on-screen spot within
 * ~1s (client-only clicks don't produce MIDI - that's the whole reason this
 * bridge exists), captured live via pad_calibration_monitor.py. Includes
 * both a 7-pad diagonal sweep AND 4 repeated taps on one single pad at
 * different heights (same X) to isolate the effect - both datasets agree:
 * velocity is a GLOBAL linear function of absolute screen Y, independent of
 * which pad or its own box bounds (NOT relative to each pad's own y0/y1 as
 * originally guessed). Linear regression over all 10 points: R^2=0.99. */
#define PAD_VEL_SLOPE     -0.35148
#define PAD_VEL_INTERCEPT  163.771

static int velocity_for_touch_y(int y)
{
    double v = PAD_VEL_SLOPE * (double)y + PAD_VEL_INTERCEPT;
    return clampi((int)(v + (v >= 0.0 ? 0.5 : -0.5)), 1, 127);
}

/* pad_index/vel out params only valid (and only written) when this returns 1. */
static int pad_hit_test(int x, int y, int *pad_index, int *vel)
{
    int i;
    for (i = 0; i < NUM_PAD_REGIONS; i++) {
        struct pad_region *r = &g_pad_regions[i];
        if (x >= r->x0 && x <= r->x1 && y >= r->y0 && y <= r->y1) {
            /* Fixed Velocity mode (toggle-gated, see fixed_velocity_on()):
             * confirmed 2026-07-14 by physically tapping the real Kronos
             * with Fixed Velocity on - the hardware fires every chord at
             * 127 regardless of tap force/position, ignoring the Y-based
             * curve entirely. */
            *vel = fixed_velocity_on() ? 127 : velocity_for_touch_y(y);
            *pad_index = i;
            return 1;
        }
    }
    return 0;
}

/* Returns 0 if the injection reached OA, -1 if it did not.  nks4_inject answers
 * a refused injection with -EINVAL/-ENODEV (fn_chord unresolved, oa_dead, a
 * frontpanel_this() that won't resolve), so "the module is loaded but the event
 * never fired" is knowable here rather than something the client has to infer.
 * The note-off/release call sites deliberately ignore it - they are best-effort
 * cleanup with nothing useful to do about a failure. */
static int send_padchord(int pad, int vel)
{
    pad = clampi(pad, 0, 7);
    vel = clampi(vel, 0, 127);
    return nks4_write("PADCHORD %d %d %d %d\n", pad, vel, 1, 1);
}

/* rtf5 fallback wire writers - see the header comment's "rtf5 fallback" section and
 * rtf5_btn_table[] above.  Only ever called once g_rtf5_fallback_active is set; touch_fd
 * is opened lazily on first use (mirrors nks4_fd's own open-on-demand pattern) and left
 * open across calls, since /dev/rtf5 may not exist yet the first time this fires. */
/* /dev/rtf5 is opened lazily (it may not exist yet the first time a fallback
 * event fires) and left open across calls - mirrors nks4_fd's open-on-demand
 * pattern. */
static int rtf5_fd(void)
{
    if (touch_fd < 0) {
        touch_fd = open("/dev/rtf5", O_WRONLY);
        set_cloexec(touch_fd);
    }
    return touch_fd;
}

/* One writer for every rtf5 packet shape: the open-check and the write live in a
 * single place, and the length comes from the caller's own array instead of a
 * repeated literal that has to be kept in step with it by hand. */
static void send_rtf5_packet(const uint32_t *pkt, size_t len)
{
    if (rtf5_fd() >= 0)
        (void)write(touch_fd, pkt, len);
}

static void send_rtf5_event(uint32_t dev, uint32_t code, uint32_t value)
{
    uint32_t pkt[5] = { 0x00010014u, 0u, dev, code, value };
    send_rtf5_packet(pkt, sizeof(pkt));
}

/* WHEEL's rtf5 packet is a distinct 16-byte/4-field shape (device fixed at 0x0d, no
 * separate value field) - not expressible through send_rtf5_event()'s 5-field layout,
 * hence its own builder over the shared writer. */
static void send_rtf5_wheel(uint32_t field3)
{
    uint32_t pkt[4] = { 0x00010010u, 0u, 0x0000000du, field3 };
    send_rtf5_packet(pkt, sizeof(pkt));
}

/* Throttle helper for main()'s periodic work.  Nine blocks in the select loop
 * were the same three lines - compare elapsed, stamp the timestamp, do the work -
 * against nine different timestamp variables, which made the interval easy to
 * read and the stamping easy to forget.  Returns 1 and stamps when the interval
 * has elapsed, so a caller reads `if (due(&last_x, now, N))`.
 *
 * Deliberately NOT the larger "struct retry { last, t0, backoff }" the review
 * floated.  The four retrying blocks agree on the throttle and on nothing else:
 * nks4_inject anchors its give-up clock on its first ATTEMPT, sm_pommi on the
 * first SIGHTING of the Eva binary (an attempt before the cryptoloop mount
 * exists must not start the clock), midi_tcp respawn has a geometric backoff and
 * no deadline at all, and the midi_bridge load has no deadline and a readiness
 * STREAK rather than a retry count.  Those differences are the load-bearing part
 * of each block; folding them into one struct would bury them.  So this factors
 * out only the part that is genuinely identical. */
static int due(time_t *last, time_t now, time_t interval)
{
    if (now - *last < interval)
        return 0;
    *last = now;
    return 1;
}

/* Called once, the moment nks4_inject.ko is permanently given up on for this boot (see
 * try_load_nks4_inject()'s -1 return and the main loop's retry give-up paths).  Flips on
 * the rtf5 fallback and makes the degradation impossible to miss: logged to stderr AND to
 * an FTP-visible, append-across-boots log file, since a silently-degraded unit (buttons
 * appear to work but sequencer transport/tempo quietly don't - see header comment) is far
 * worse than a loud one. */
/* Counterpart to nks4_give_up(): called when nks4_inject loads successfully
 * on a LATER retry after an earlier one already gave up and latched
 * g_rtf5_fallback_active for this boot (possible via the IP-rebind path,
 * which re-arms g_nks4_load_pending). Without this, the FTP-visible
 * rtf5_fallback.log - the only evidence a console-less operator has - keeps
 * asserting a DEGRADED state that no longer applies once the real path is
 * back (found 2026-09-19). No-op if the flag was never set. */
static void nks4_recovered(void)
{
    time_t t;
    char ts[32];
    struct tm *ti;
    FILE *f;

    if (!g_rtf5_fallback_active) return;
    g_rtf5_fallback_active = 0;

    t = time(NULL);
    ti = localtime(&t);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", ti);
    f = fopen(RTF5_FALLBACK_LOG, "a");
    if (f) {
        fprintf(f, "%s  nks4_inject loaded - RECOVERED: rtf5 fallback no longer "
                "in use for this boot\n", ts);
        fclose(f);
    }
    fprintf(stderr, "screenremote: nks4_inject loaded - rtf5 fallback recovered\n");
}

static void nks4_give_up(const char *reason)
{
    time_t t = time(NULL);
    char ts[32];
    struct tm *ti = localtime(&t);
    FILE *f;

    if (g_rtf5_fallback_active) return;   /* already logged/active - don't double-log */
    g_rtf5_fallback_active = 1;

    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", ti);
    f = fopen(RTF5_FALLBACK_LOG, "a");
    if (f) {
        fprintf(f, "%s  nks4_inject unavailable (%s) - DEGRADED: falling back to rtf5 "
                "front-panel injection for this boot (BUTTON/CHORD/TOUCH/WHEEL/SLIDER/"
                "VSLIDER only; sequencer transport, TAP_TEMPO, and sampling triggers will "
                "silently no-op - see screenremote.c header comment)\n", ts, reason);
        fclose(f);
    }
    fprintf(stderr, "screenremote: nks4_inject unavailable (%s) - DEGRADED: falling back "
            "to rtf5 injection for this boot (see %s)\n", reason, RTF5_FALLBACK_LOG);
}

/* Returns 0 if the touch event reached its injection path, -1 if it did not.
 * The PADCHORD side effects above are not part of that verdict - a pad chord
 * that fails to fire is reported through PADMAP_STATE, whereas this return
 * describes the TOUCH itself.  The rtf5 fallback returns 0: it is a documented
 * degraded path whose no-ops are not individually knowable (see the header). */
static int inject_touch(int type, int x, int y)
{
    /* Clamp to the device's REAL usable input zone, which is the streamed frame
     * (g_stream_w x g_stream_h) - not the raw framebuffer. On a Kronos the two
     * are the same 800x600. On a Nautilus the fb is still 800x600 but only
     * NAUTILUS_VISIBLE_ROWS of it reach the physical panel, so y=550 is a
     * coordinate a Kronos client may legitimately send and a Nautilus one may
     * not: clamping against fb_h (as this did before) accepted it and returned
     * OK for a tap that landed off-panel where nothing could ever respond.
     * g_stream_h is already this daemon's own notion of the visible height and
     * is exactly what the client is told the frame is, so a coordinate inside
     * the frame the client was given is always accepted and one outside it is
     * snapped to the nearest edge. Falls back to fb_w/fb_h if fb1_open() hasn't
     * populated the stream geometry yet. */
    int max_x = (g_stream_w ? (int)g_stream_w : (int)fb_w) - 1;
    int max_y = (g_stream_h ? (int)g_stream_h : (int)fb_h) - 1;

    x = clampi(x, 0, max_x > 0 ? max_x : 0);
    y = clampi(y, 0, max_y > 0 ? max_y : 0);
    g_last_touch_x = x;
    g_last_touch_y = y;
    g_last_touch_type = type;
    if (g_padmap_enabled) {
        if (type == 1) {                       /* pen-down */
            int pad, vel;
            /* Gated on on_pads_page() (framebuffer pixel fingerprint) plus
             * the Enable Pad Play / Chord Assign toggle indicators (also
             * framebuffer-sampled, calibrated 2026-07-14) - NOT
             * pad_play_active() (the sInstance[0x104] flag), which was
             * live-tested and disproved as a page/mode signal: it read 0
             * while a physical tap was actively producing sound. Still
             * reported via PADMAP_STATE for reference only. Fixed Velocity
             * is honoured: when it is on, pad_hit_test() reports velocity 127.
             * Each condition recorded separately (not short-circuited) so
             * PADMAP_STATE can show exactly which one blocked a given tap. */
            g_last_gate_pads_page    = on_pads_page();
            g_last_gate_pad_play     = enable_pad_play_on();
            g_last_gate_chord_assign = chord_assign_on();
            g_last_gate_hit = (g_last_gate_pads_page && g_last_gate_pad_play &&
                                !g_last_gate_chord_assign)
                              ? pad_hit_test(x, y, &pad, &vel) : 0;
            if (g_last_gate_hit) {
                /* A second pen-down landing on a different pad before the
                 * matching pen-up for the first one (no TOUCH_UP in between)
                 * used to overwrite g_active_pad here, stranding the first
                 * pad's chord with no Note-Off - an audible stuck chord
                 * recoverable only by a panic/power-cycle (found 2026-07-16).
                 * Release whatever's already held before starting the new one. */
                if (g_active_pad != -1 && g_active_pad != pad)
                    send_padchord(g_active_pad, 0);
                g_active_pad = pad;
                send_padchord(pad, vel);
                clock_gettime(CLOCK_MONOTONIC, &g_chord_down_time);
            }
        } else if (type == 2 && g_active_pad != -1) {   /* pen-up */
            /* Enforce a minimum hold before releasing - live-tested
             * 2026-07-14: a real client's near-instantaneous tap (pen-down
             * immediately followed by pen-up, as sent by TOUCH's own
             * single-shot down+up pair) reached inject_touch() and passed
             * every gate condition (confirmed via PADMAP_STATE) yet
             * produced no MIDI at all, while our own manually-paced test
             * (200ms between down and up) worked correctly - RT_chord_
             * trigger's Note-On apparently needs more processing time than
             * a zero-delay down+up pair gives it before the Note-Off
             * cancels it. This blocks the daemon's main loop briefly
             * (same accepted pattern as touch_pace()'s TOUCH_MIN_INTERVAL_MS
             * sleep below) - acceptable for a rare, user-initiated tap. */
            struct timespec now;
            long held_ms;
            clock_gettime(CLOCK_MONOTONIC, &now);
            held_ms = (now.tv_sec - g_chord_down_time.tv_sec) * 1000L
                    + (now.tv_nsec - g_chord_down_time.tv_nsec) / 1000000L;
            if (held_ms < PADCHORD_MIN_HOLD_MS)
                usleep((useconds_t)(PADCHORD_MIN_HOLD_MS - held_ms) * 1000);
            send_padchord(g_active_pad, 0);
            g_active_pad = -1;
        }
    }
    int x_range = g_touch_x_range;
    int y_range = g_touch_y_range;
    int cx = x + g_touch_x_offset;
    int cy = y + g_touch_y_offset;
    uint32_t h_adc = cx <= 0 ? 0u : (cx >= x_range ? 255u
                   : (uint32_t)(cx * 255 + x_range / 2) / (uint32_t)x_range);
    uint32_t v_adc = cy <= 0 ? 0u : (cy >= y_range ? 255u
                   : (uint32_t)(cy * 255 + y_range / 2) / (uint32_t)y_range);
    touch_pace();
    if (g_nks4_loaded)
        return nks4_write("TOUCH %d %u\n", type, v_adc | (h_adc << 8u));
    if (g_rtf5_fallback_active) {
        send_rtf5_event(0x11u, (uint32_t)type, v_adc | (h_adc << 8u));
        return 0;
    }
    return -1;   /* neither path available - NKS4_GUARD() already rejects this */
}

/* Embedded .ko / binary extraction - atomic same-dir temp + rename.
 *
 * Write the payload to "<path>.tmp", verify the FULL write, fsync, then rename() it
 * onto <path>.  rename(2) is atomic and gives the target a fresh inode, so:
 *   - a failed or short write NEVER destroys the existing good file (it stays intact
 *     until the rename succeeds) - unlike unlink-then-write, which left a truncated
 *     binary if the write failed, and this file is execl()'d (midi_tcp) / init_module'd;
 *   - it still dodges ETXTBSY exactly as the old unlink-first did: an orphaned child
 *     still exec'ing the old inode keeps it alive; rename only repoints the directory
 *     entry onto the new inode.
 * We always rewrite (never skip on a size match): a rebuild can change behaviour
 * without changing the -static binary's byte count. */
static void extract_ko(const char *path, const unsigned char *data, unsigned int len)
{
    char tmp[512];
    int fd, ok = 0;

    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
        return;
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        unsigned int off = 0;
        ok = 1;
        while (off < len) {
            ssize_t w = write(fd, data + off, len - off);
            if (w <= 0) { ok = 0; break; }   /* short/failed write -> abandon */
            off += (unsigned int)w;
        }
        if (ok && fsync(fd) != 0) ok = 0;
        close(fd);
    }
    if (ok && rename(tmp, path) == 0)
        return;
    unlink(tmp);   /* leave the existing good file in place on any failure */
}

/* Mode button flat scan code -> g_mode.  Codes match btn_table[]'s mode-select
 * group (SETLIST/COMBI/PROGRAM/SEQUENCE/SAMPLING/GLOBAL/DISK). */
static void mode_from_btn(uint32_t code)
{
    switch (code) {
        case 7: g_mode = 1; break;  /* Setlist  */
        case 1: g_mode = 2; break;  /* Combi    */
        case 2: g_mode = 3; break;  /* Program  */
        case 3: g_mode = 4; break;  /* Sequence */
        case 4: g_mode = 5; break;  /* Sampling */
        case 5: g_mode = 6; break;  /* Global   */
        case 6: g_mode = 7; break;  /* Disk     */
    }
}

/* Parse a "cpu ..." or "cpuN ..." line from /proc/stat into a cpu_snap_t. */
static void si_parse_cpu(const char *line, cpu_snap_t *s)
{
    memset(s, 0, sizeof(*s));
    sscanf(line, "%*s %lu %lu %lu %lu %lu %lu %lu",
           &s->user, &s->nice, &s->sys, &s->idle,
           &s->iowait, &s->irq, &s->softirq);
}

/* statvfs(path) -> free/total MB, shared by sysinfo_collect()'s /korg/rw,
 * /korg/rw2, and per-USB-drive fields below (previously the same 3-line
 * conversion copy-pasted at each site). Returns 0 and leaves *free_mb/
 * *total_mb untouched on a failed statvfs (caller already treats that as
 * "omit this field"). */
static int disk_mb(const char *path, unsigned long *free_mb, unsigned long *total_mb)
{
    struct statvfs sv;

    if (statvfs(path, &sv) != 0)
        return 0;
    *free_mb  = (unsigned long)((unsigned long long)sv.f_bavail * sv.f_bsize >> 20);
    *total_mb = (unsigned long)((unsigned long long)sv.f_blocks * sv.f_bsize >> 20);
    return 1;
}

/* Hardware-monitor probe discovery limits. Ten hwmon devices and twelve
 * temperature inputs each covers every board this project has seen with
 * room to spare (the widest, nct6793, exposes ten), and the combined cap
 * bounds the on-stack probe table. */
#define SI_HWMON_MAX    10
#define SI_HWMON_TEMPS  12
#define SI_PROBE_MAX    24

/* Is this reading worth putting in front of a user at all?
 *
 * Both bounds exclude readings that cannot be a real temperature rather
 * than merely a surprising one. <= 0 is the "input present but nothing
 * connected/enabled" case (the nct6793's PECI and PCH_* inputs all read
 * exactly 0 on a Nautilus). >= 100 C is the unconnected-analog-input case:
 * a floating AUXTIN/SYSTIN pin reads 110-127 C, which is both physically
 * impossible for a board that is still running and well above the point any
 * of these CPUs would have thermal-throttled or shut down. A genuinely hot
 * unit is not silenced by this - implausible readings are still reported
 * verbatim as SENSORn, and if EVERY probe fails this test the caller falls
 * back to reporting them all. */
static int si_temp_plausible(int milli)
{
    return milli > 0 && milli < 100000;
}

/* How good a CPU-temperature candidate this probe is; higher wins, and the
 * first probe at the winning score is kept. Scores are ordered by how
 * directly the sensor measures the CPU:
 *
 *   coretemp    - Intel's on-die DTS. The only sensor that is definitively
 *                 the CPU, so it outranks everything. Within it, a
 *                 package-wide reading beats an individual core.
 *   CPUTIN      - the Winbond/Nuvoton super-I/O convention for the header
 *                 wired to the CPU thermal diode. The right answer on the
 *                 Nautilus / Kronos 3 board.
 *   *CPU*       - any other label naming the CPU, except the PCH's own
 *                 CPU-related registers (PCH_CPU_TEMP,
 *                 PCH_CHIP_CPU_MAX_TEMP) - those are chipset readings that
 *                 merely have "CPU" in the name, and read 0 on hardware here.
 *   acpitz      - the ACPI thermal zone: real and board-independent, but
 *                 coarse and often tracking the board rather than the die.
 *                 A fallback, not a choice.
 *   everything else scores 0, so on a board whose chip publishes no labels
 *   at all (older super-I/O drivers on this kernel) the first plausible
 *   probe wins - i.e. exactly the pre-selection behaviour, unchanged.
 *
 * Labels arrive via read_sys_string(), which maps spaces to underscores -
 * hence "Package_id_0"/"Core_0" rather than the sysfs spelling. */
static int si_cpu_probe_score(const char *chip, const char *label)
{
    if (strcmp(chip, "coretemp") == 0) {
        if (strncmp(label, "Package_id", 10) == 0 ||
            strncmp(label, "Physical_id", 11) == 0) return 100;
        if (strncmp(label, "Core_", 5) == 0)        return 90;
        return 80;
    }
    if (strcmp(label, "CPUTIN") == 0)                          return 70;
    if (strstr(label, "CPU") && !strstr(label, "PCH"))         return 60;
    if (strcmp(chip, "acpitz") == 0)                           return 20;
    return 0;
}

/* Build a SYSINFO response into out[outsz].  Returns bytes written.
 * Updates g_si_prev so successive calls yield accurate CPU deltas.
 * Must only be called when a client is connected (no background polling). */
static int sysinfo_collect(char *out, int outsz)
{
    cpu_snap_t  cur[SI_NCPU + 1];
    int         cpu_pct[SI_NCPU + 1];
    int         ncpu = 0, i, n = 0;
    FILE       *f;
    char        line[256];
    /* Every field below is budgeted against outsz-4, not outsz: 4 bytes
     * ("OK\n" + snprintf's own NUL) are reserved so the terminal OK\n below
     * always fits even if every field above it truncates. Without this, a
     * SYSINFO reply that happened to fill the buffer would silently drop its
     * OK\n - the client reads until OK\n (the same convention the ctrl ERR\n
     * path exists to preserve), so a truncated-with-no-terminator reply
     * would just hang the caller until their own timeout rather than
     * anything visibly wrong on this end (found 2026-09-19; not reachable at
     * today's ~700-byte typical output, but the field list only grows). */
#define SI_APPEND(...) do { \
    if (n < outsz - 4) n += snprintf(out + n, (outsz - 4) - n, __VA_ARGS__); \
    if (n >= outsz - 4) n = outsz - 4; \
} while (0)

    /*  /proc/stat - CPU delta */
    memset(cur, 0, sizeof(cur));
    f = fopen("/proc/stat", "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            int idx;
            if (strncmp(line, "cpu ", 4) == 0) {
                si_parse_cpu(line, &cur[0]);
            } else if (sscanf(line, "cpu%d ", &idx) == 1 &&
                       idx >= 0 && idx < SI_NCPU) {
                si_parse_cpu(line, &cur[idx + 1]);
                if (idx + 1 > ncpu) ncpu = idx + 1;
            }
        }
        fclose(f);
    }
    for (i = 0; i <= ncpu; i++) {
        if (!g_si_prev_valid) {
            cpu_pct[i] = -1;
        } else {
            unsigned long busy =
                (cur[i].user    - g_si_prev[i].user)    +
                (cur[i].nice    - g_si_prev[i].nice)    +
                (cur[i].sys     - g_si_prev[i].sys)     +
                (cur[i].irq     - g_si_prev[i].irq)     +
                (cur[i].softirq - g_si_prev[i].softirq);
            unsigned long idle =
                (cur[i].idle    - g_si_prev[i].idle)    +
                (cur[i].iowait  - g_si_prev[i].iowait);
            unsigned long tot = busy + idle;
            cpu_pct[i] = (tot > 0) ? (int)(busy * 100UL / tot) : 0;
        }
    }
    memcpy(g_si_prev, cur, sizeof(g_si_prev));
    g_si_prev_valid = 1;

    /*  Device identity - see detect_device_model(), called once at startup.
     *  Same FAMILY/MODEL as the standalone MODEL command; MODEL_CPU is the
     *  raw /proc/cpuinfo string, safe here (own line, terminated by \n) even
     *  though it can contain spaces - unlike MODEL's single-line reply. */
    SI_APPEND("MODEL_FAMILY=%s\nMODEL=%s\nMODEL_CPU=%s\n",
              g_model_family, g_model_code, g_model_cpu);
    SI_APPEND("BOARD_VENDOR=%s\nBOARD_NAME=%s\nBIOS_VERSION=%s\nPANEL_HWVER=%d\nFB_BPP=%d\n",
              g_board_vendor[0] ? g_board_vendor : "UNKNOWN",
              g_board_name[0]   ? g_board_name   : "UNKNOWN",
              g_bios_version[0] ? g_bios_version : "UNKNOWN",
              g_panel_hwver, fb1_native_bpp);

    /*  /proc/uptime */
    {
        unsigned long up = 0;
        f = fopen("/proc/uptime", "r");
        if (f) { fscanf(f, "%lu", &up); fclose(f); }
        SI_APPEND("UPTIME=%lu\n", up);
    }

    /*  /proc/loadavg */
    {
        float l1 = 0, l5 = 0, l15 = 0;
        f = fopen("/proc/loadavg", "r");
        if (f) { fscanf(f, "%f %f %f", &l1, &l5, &l15); fclose(f); }
        SI_APPEND("LOAD=%.2f %.2f %.2f\n", l1, l5, l15);
    }

    /*  /proc/meminfo */
    {
        unsigned long total = 0, mem_free = 0, bufs = 0, cached = 0;
        f = fopen("/proc/meminfo", "r");
        if (f) {
            while (fgets(line, sizeof(line), f)) {
                unsigned long v = 0;
                if      (sscanf(line, "MemTotal: %lu",  &v) == 1) total    = v;
                else if (sscanf(line, "MemFree: %lu",   &v) == 1) mem_free = v;
                else if (sscanf(line, "Buffers: %lu",   &v) == 1) bufs     = v;
                else if (sscanf(line, "Cached: %lu",    &v) == 1) cached   = v;
            }
            fclose(f);
        }
        SI_APPEND("MEM_TOTAL_KB=%lu\nMEM_FREE_KB=%lu\nMEM_AVAIL_KB=%lu\n",
            total, mem_free, mem_free + bufs + cached);
    }

    /*  CPU topology + placement (static after startup) and percentages */
    SI_APPEND("CPU_COUNT=%d\nCPU_CORES=%d\nCPU_THREADS_PER_CORE=%d\n"
              "CPU_DAEMON_MASK=0x%lx\nCPU_RT_MASK=0x%lx\n",
              g_cpu_logical, g_cpu_cores, g_cpu_threads, g_cpu_daemon_mask, g_cpu_rt_mask);
    SI_APPEND("CPU_PCT=%d\n", cpu_pct[0]);
    for (i = 0; i < ncpu; i++)
        SI_APPEND("CPU%d_PCT=%d\n", i, cpu_pct[i + 1]);

    /*  /proc/KorgUsbAudio */
    {
        unsigned int  sr = 0, ich = 0, och = 0;
        unsigned long rto = 0, midi_rt = 0;
        const char   *p;
        f = fopen("/proc/KorgUsbAudio", "r");
        if (f) {
            while (fgets(line, sizeof(line), f)) {
                if (sscanf(line, "audio sr=%u ich=%u och=%u", &sr, &ich, &och) == 3)
                    ;
                else if ((p = strstr(line, "rto=")) != NULL)
                    sscanf(p + 4, "%lu", &rto);
                if ((p = strstr(line, "midi output called rt=")) != NULL)
                    sscanf(p + 22, "%lu", &midi_rt);
            }
            fclose(f);
        }
        SI_APPEND("AUDIO_SR=%u\nAUDIO_OUT_CH=%u\nAUDIO_RTO=%lu\nAUDIO_MIDI_RT=%lu\n",
            sr, och, rto, midi_rt);
    }

    /*  /korg/rw disk space (SSD 1) */
    {
        unsigned long free_mb, total_mb;
        if (disk_mb("/korg/rw", &free_mb, &total_mb))
            SI_APPEND("DISK_FREE_MB=%lu\nDISK_TOTAL_MB=%lu\n", free_mb, total_mb);
    }

    /*  /korg/rw2 disk space (SSD 2) - reported ONLY when a second SSD is
     * actually mounted there.
     *
     * /korg/rw2 is an ordinary empty directory that ships on the root
     * filesystem of every unit, second SSD or not (confirmed on a real
     * Nautilus 2026-09-22: mode 755, owner pocky, dated 2014, and absent
     * from /proc/mounts entirely). statvfs() on it therefore always
     * succeeds and reports the ROOT filesystem - which is how a unit with
     * one SSD ended up advertising a ~1 GB "SSD 2" to the client, being the
     * free space on /dev/root rather than any second disk at all.
     *
     * The test is the standard mount-point check: a directory that is a
     * mount lives on a different st_dev from its parent. That is stronger
     * than scanning /proc/mounts for the path, because it also rejects a
     * bind mount of the root filesystem (same st_dev, so still not a second
     * disk) which a /proc/mounts match would happily accept. stat() is used
     * rather than fstat() - see load_boot_splash()'s header comment for why
     * fstat() is unconditionally broken on this kernel.
     *
     * Emitting nothing is exactly what the client wants: it hides its whole
     * RW2 section when RW2_TOTAL_MB is absent/zero, so no client change is
     * needed for a single-SSD unit to stop showing a phantom volume. */
    {
        unsigned long free_mb, total_mb;
        struct stat st_rw2, st_parent;
        if (stat("/korg/rw2", &st_rw2) == 0 && stat("/korg", &st_parent) == 0 &&
                st_rw2.st_dev != st_parent.st_dev &&
                disk_mb("/korg/rw2", &free_mb, &total_mb))
            SI_APPEND("RW2_FREE_MB=%lu\nRW2_TOTAL_MB=%lu\n", free_mb, total_mb);
    }

    /* USB drives (/proc/mounts - /dev/sdc+ are USB storage) */
    /* sda=SSD1, sdb=SSD2 are internal; sdc and above are external */
    {
        FILE *mf = fopen("/proc/mounts", "r");
        int usb_n = 0;
        if (mf) {
            char mline[512];
            while (usb_n < 2 && fgets(mline, sizeof(mline), mf)) {
                char dev[64], mnt[128], fst[32];
                if (sscanf(mline, "%63s %127s %31s", dev, mnt, fst) != 3) continue;
                if (strncmp(dev, "/dev/sd", 7) != 0 || dev[7] < 'c' || dev[7] > 'z') continue;
                unsigned long free_mb, total_mb;
                if (!disk_mb(mnt, &free_mb, &total_mb)) continue;
                SI_APPEND("USB%d_MNT=%s\nUSB%d_FREE_MB=%lu\nUSB%d_TOTAL_MB=%lu\n",
                    usb_n, mnt, usb_n, free_mb, usb_n, total_mb);
                usb_n++;
            }
            fclose(mf);
        }
        SI_APPEND("USB_COUNT=%d\n", usb_n);
    }

    /* Hardware monitor - probe discovery and CPU-sensor selection.
     *
     * Two things here are board-dependent and must NOT be assumed:
     *
     *   1. WHICH hwmon device. The index is non-deterministic across boots
     *      and module loads, and a board can expose more than one chip at
     *      once (typically a super-I/O monitor AND Intel's coretemp). The
     *      old code took the first hwmon0..4 that answered temp1_input and
     *      stopped, so on a board where the super-I/O enumerates first,
     *      coretemp - the only true CPU-die sensor - was never even looked
     *      at. Both sysfs layouts are still tried per device: the modern
     *      direct one and this kernel-era's /device/ sub-path.
     *
     *   2. WHICH probe on that chip is the CPU. Super-I/O chips expose
     *      every input they physically have, wired or not, and an
     *      unconnected input does not read as an error - it reads as a
     *      plausible-looking number. On the Nautilus / Kronos 3 board
     *      (ASRock N3160TM-ITX-K, nct6793, measured 2026-09-22) temp1
     *      SYSTIN reads 117 C and temp4-6 AUXTIN1-3 read 110 C, all
     *      unconnected, while the REAL CPU sensor is temp2 CPUTIN at 35 C.
     *      Reporting temp1 as "the" temperature is what put a 113 C CPU in
     *      front of the user. (That board has no coretemp at all, by the
     *      way: this kernel's coretemp rejects the N3160 outright -
     *      "coretemp: Unknown CPU model 4c" in dmesg - so the super-I/O is
     *      the only source there, and picking the right probe on it is the
     *      whole game.)
     *
     * So: collect every temperature input on every chip, score each one as
     * a CPU-temperature candidate, and let the best score win. TEMP1..TEMPn
     * are then the SELECTED, plausible probes with the CPU first - TEMP1 is
     * what the client displays, so it has to be the one worth displaying.
     * Every raw input stays available unfiltered as SENSORn for
     * diagnostics, so nothing that used to be visible has been lost, and an
     * implausible reading is still reportable without being promoted to the
     * headline number. */
    {
        char tpath[96];
        int  tv;

        struct si_probe { char chip[24]; char label[32]; int milli; };
        struct si_probe probes[SI_PROBE_MAX];
        int  np = 0;
        int  sel[SI_PROBE_MAX];      /* indices into probes[], selected order */
        int  nsel = 0;
        int  best = -1, best_score = -1;
        int  fan_dev = -1, fan_use_device = 0;

        for (int hi = 0; hi < SI_HWMON_MAX && np < SI_PROBE_MAX; hi++) {
            char chip[24] = "";
            const char *sub = NULL;

            /* Pick ONE layout per device, direct first. Testing both and
             * keeping both would double-count every probe, because
             * hwmonN/device/ is frequently a valid path to the same chip. */
            for (int dv = 0; dv < 2 && !sub; dv++) {
                const char *try_sub = dv ? "/device" : "";
                snprintf(tpath, sizeof(tpath),
                         "/sys/class/hwmon/hwmon%d%s/temp1_input", hi, try_sub);
                f = fopen(tpath, "r");
                if (!f) {
                    snprintf(tpath, sizeof(tpath),
                             "/sys/class/hwmon/hwmon%d%s/fan1_input", hi, try_sub);
                    f = fopen(tpath, "r");
                }
                if (f) { fclose(f); sub = try_sub; }
            }
            if (!sub)
                continue;

            snprintf(tpath, sizeof(tpath), "/sys/class/hwmon/hwmon%d%s/name", hi, sub);
            read_sys_string(tpath, chip, sizeof(chip));

            for (int i = 1; i <= SI_HWMON_TEMPS && np < SI_PROBE_MAX; i++) {
                snprintf(tpath, sizeof(tpath),
                         "/sys/class/hwmon/hwmon%d%s/temp%d_input", hi, sub, i);
                f = fopen(tpath, "r");
                if (!f) continue;
                tv = 0;
                if (fscanf(f, "%d", &tv) != 1) tv = 0;
                fclose(f);

                snprintf(probes[np].chip, sizeof(probes[np].chip), "%s",
                         chip[0] ? chip : "unknown");
                probes[np].label[0] = '\0';
                snprintf(tpath, sizeof(tpath),
                         "/sys/class/hwmon/hwmon%d%s/temp%d_label", hi, sub, i);
                read_sys_string(tpath, probes[np].label, sizeof(probes[np].label));
                probes[np].milli = tv;
                np++;
            }

            if (fan_dev < 0) {
                snprintf(tpath, sizeof(tpath),
                         "/sys/class/hwmon/hwmon%d%s/fan1_input", hi, sub);
                f = fopen(tpath, "r");
                if (f) { fclose(f); fan_dev = hi; fan_use_device = (sub[0] != '\0'); }
            }
        }

        /* The ACPI thermal zone is a last-resort CPU candidate and a useful
         * extra reading in its own right - it is a real, board-independent
         * sensor, just a coarse one. Kept in the same pool so it can fill a
         * TEMPn slot on a board whose super-I/O has almost nothing wired. */
        f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
        if (f) {
            tv = 0;
            if (fscanf(f, "%d", &tv) != 1) tv = 0;
            fclose(f);
            SI_APPEND("TEMP_ACPI=%d\n", tv / 1000);
            if (np < SI_PROBE_MAX) {
                snprintf(probes[np].chip,  sizeof(probes[np].chip),  "acpitz");
                snprintf(probes[np].label, sizeof(probes[np].label), "acpitz");
                probes[np].milli = tv;
                np++;
            }
        }
        for (int i = 0; i < np; i++) {
            SI_APPEND("SENSOR%d=%s %s %d\n", i + 1, probes[i].chip,
                      probes[i].label[0] ? probes[i].label : "-",
                      probes[i].milli / 1000);
            if (!si_temp_plausible(probes[i].milli))
                continue;
            int sc = si_cpu_probe_score(probes[i].chip, probes[i].label);
            if (sc > best_score) { best_score = sc; best = i; }
        }

        if (best >= 0) {
            sel[nsel++] = best;
            for (int i = 0; i < np && nsel < SI_PROBE_MAX; i++)
                if (i != best && si_temp_plausible(probes[i].milli))
                    sel[nsel++] = i;
        } else {
            /* Nothing looked plausible - report the raw order rather than
             * nothing at all, which is exactly what this block did before
             * any selection existed. A unit genuinely running hot must
             * still be able to say so. */
            for (int i = 0; i < np && nsel < SI_PROBE_MAX; i++)
                sel[nsel++] = i;
        }

        if (nsel > 0) {
            SI_APPEND("HWMON=%s\n", probes[sel[0]].chip);
            for (int i = 0; i < nsel; i++) {
                struct si_probe *pr = &probes[sel[i]];
                SI_APPEND("TEMP%d=%d\n", i + 1, pr->milli / 1000);
                if (pr->label[0]) SI_APPEND("TEMP%d_LABEL=%s\n", i + 1, pr->label);
            }
            if (best >= 0) {
                SI_APPEND("TEMP_CPU=%d\n", probes[best].milli / 1000);
                SI_APPEND("TEMP_CPU_SRC=%s %s\n", probes[best].chip,
                          probes[best].label[0] ? probes[best].label : "-");
            }
        }

        if (fan_dev >= 0) {
            const char *sub = fan_use_device ? "/device" : "";
            int fan_rpm = -1;
            for (int i = 1; i <= 5; i++) {
                snprintf(tpath, sizeof(tpath),
                         "/sys/class/hwmon/hwmon%d%s/fan%d_input", fan_dev, sub, i);
                f = fopen(tpath, "r");
                if (!f) continue;
                tv = 0;
                if (fscanf(f, "%d", &tv) != 1) tv = 0;
                fclose(f);
                SI_APPEND("FAN%d_RPM=%d\n", i, tv);
                if (fan_rpm < 0 && tv > 0) fan_rpm = tv;
            }
            if (fan_rpm >= 0) SI_APPEND("FAN_RPM=%d\n", fan_rpm);
        }
    }

    /* Mode - forced to the safe 0/0 "unknown"/"none" sentinels during boot,
     * same reasoning as STATE/MODE_DETAIL's own boot handling. */
    {
        int _mode, _editctx; const char *_src;
        get_mode_state(&_mode, &_editctx, &_src);
        if (g_boot_active) { _mode = 0; _editctx = 0; }
        SI_APPEND("MODE=%u\n", (unsigned)_mode);
        SI_APPEND("EDITCTX=%d\n", _editctx);
    }

    /* Boot gate - see update_boot_state() */
    SI_APPEND("BOOT=%d\n", g_boot_active);

    /* Not SI_APPEND: n is guaranteed <= outsz-4 here, so outsz-n >= 4 always
     * has room for "OK\n" + NUL, unconditionally - see the reservation
     * comment on SI_APPEND's definition above. */
    n += snprintf(out + n, outsz - n, "OK\n");
#undef SI_APPEND
    return n;
}

/* MIDI helpers */

/* Generic /proc/kallsyms substring resolver - one scanner shared by the MIDI
 * and NKS4 OA-symbol lookups below.  Each probe is {unique name substring,
 * out-pointer}; *out gets the address from the first kallsyms line whose
 * symbol name contains the substring.  Every substring used below is a unique
 * fragment of one specific mangled OA symbol (none appears inside any other
 * symbol), so substring-first-match is exact.  Stops early once every probe
 * has resolved. */
struct sym_probe { const char *substr; unsigned long *out; };

/* GCC emits cloned variants of a function under the original name plus one of
 * these suffixes when it partially inlines / specialises it (-O2 does this
 * routinely).  A clone is a DIFFERENT function with a DIFFERENT signature - it
 * assumes the caller already performed whatever checks it was split out of -
 * so binding a probe to one and then calling it through the real function's
 * prototype is a wrong-ABI call into the kernel.
 *
 * They matter here because every probe below is a substring match, and a clone
 * contains its parent's whole name.  They are also emitted as LOCAL symbols
 * ('t'), so the type filter alone does not exclude them, and ELF requires
 * LOCALs to precede GLOBALs in .symtab - which is the order /proc/kallsyms
 * emits a module's symbols in - so a clone reliably WINS a first-match race
 * against the function it was cloned from.
 *
 * Not hypothetical: the from-scratch OA.ko reconstruction used in the QEMU VM
 * carries _ZN21CSTGMidiInPortGeneric7ReceiveEPKhj.part.0 at symtab index 678
 * versus index 5887 for the real function, so the pre-filter resolver bound
 * midi_bridge's receive_fn to the clone there.  The real Kronos OA.ko has no
 * clones for any probed symbol (checked: all 9 live probes match exactly one
 * symbol each), so this is hardening on real hardware and a fix in the VM. */
static int is_gcc_clone(const char *name)
{
    return strstr(name, ".part.")     || strstr(name, ".isra.") ||
           strstr(name, ".constprop.") || strstr(name, ".cold");
}

/* Resolve every probe from ONE read of /proc/kallsyms, applying a two-tier
 * preference per probe.
 *
 * Tier 1 (preferred) requires the symbol type to be text (t/T/w/W).  Every
 * probe here targets a function, and honouring the type char closes a whole
 * class of mis-binding: /proc/kallsyms also carries __kstrtab_/__ksymtab_/
 * __kcrctab_ DATA entries that embed an exported function's name verbatim, so
 * if any probed symbol ever became EXPORT_SYMBOL'd those would otherwise match
 * a .rodata address before the function itself.
 *
 * Tier 2 (fallback) is the first match of ANY type, used only for a probe
 * that found no text match by the end of the file.  It exists because the
 * type filter must NOT be able to make things worse: both callers treat an
 * unresolved probe as terminal and non-retryable for the whole boot
 * (try_load_nks4_inject() returns -1 = "front-panel injection disabled";
 * load_midi_bridge() gives up on MIDI entirely).  On 2.6.32 s_show() renders
 * a module symbol's type as `exported ? toupper : tolower`, where `exported`
 * means __ksymtab membership rather than STB_GLOBAL - so these
 * non-EXPORT_SYMBOL'd symbols should all render as lowercase 't', which tier
 * 1 accepts.  "Should" is not good enough to gate MIDI and front-panel
 * injection on, hence the fallback.
 *
 * This used to be two literal passes over the file: pass 1 with the type
 * filter, then rewind and pass 2 without it for whatever was left.  The
 * result is identical - a probe unresolved after pass 1 has no text match
 * anywhere, so pass 2's first match was always the first non-text match,
 * which is exactly what fallback[] records here on the way through.  The
 * difference is cost: the VM-only *ForTest probes never resolve on real
 * hardware, so `unresolved` never reached 0 and BOTH passes always ran to the
 * end of the file - tens of thousands of lines, each formatted by the kernel
 * and sscanf'd here, twice, on every call, during the boot window.
 *
 * The clone rejection applies to both tiers - it is the part that actually
 * fixes a live mis-binding (see is_gcc_clone), and unlike the type filter it
 * cannot cost us a legitimate symbol. */
#define KALLSYMS_MAX_PROBES 16
static void kallsyms_resolve(struct sym_probe *probes, int nprobes)
{
    FILE *f;
    char line[256];
    unsigned long fallback[KALLSYMS_MAX_PROBES];
    int i, unresolved = nprobes;

    for (i = 0; i < nprobes; i++)
        *probes[i].out = 0;
    if (nprobes > KALLSYMS_MAX_PROBES)
        return;   /* a new caller outgrew fallback[] - everything stays unresolved */
    memset(fallback, 0, sizeof(fallback));
    f = fopen("/proc/kallsyms", "r");
    if (!f) return;
    while (unresolved > 0 && fgets(line, sizeof(line), f)) {
        unsigned long addr; char type, name[256];
        int is_text;
        if (sscanf(line, "%lx %c %255s", &addr, &type, name) != 3) continue;
        /* A zero address is never a usable symbol here, and it is also this
         * function's own "not found yet" marker in both *probes[i].out and
         * fallback[], so it must never be stored as a result. kallsyms renders
         * 0 for restricted reads (kptr_restrict), which this 2.6.32-as-root
         * context does not produce - belt-and-braces, kept because both
         * callers treat an unresolved probe as terminal for the whole boot. */
        if (addr == 0) continue;
        if (is_gcc_clone(name)) continue;
        is_text = type == 't' || type == 'T' || type == 'w' || type == 'W';
        for (i = 0; i < nprobes; i++) {
            if (*probes[i].out || !strstr(name, probes[i].substr)) continue;
            if (is_text) {
                *probes[i].out = addr;
                unresolved--;
            } else if (!fallback[i]) {
                fallback[i] = addr;
            }
        }
    }
    fclose(f);
    for (i = 0; i < nprobes; i++)
        if (!*probes[i].out)
            *probes[i].out = fallback[i];
}

static void resolve_kallsyms(unsigned long *recv_fn,    unsigned long *reg_fn,
                              unsigned long *outport_fn, unsigned long *inports_get,
                              unsigned long *outports_get)
{
    /* VM-testing-only: the two *ForTest accessors only exist in the
     * from-scratch reconstructed OA.ko used in the QEMU VM (real Kronos OA.ko
     * never exports them), so on real hardware those probes never match and
     * stay 0 - a safe no-op by construction. */
    struct sym_probe probes[] = {
        { "MidiInPortGeneric7Receive", recv_fn },
        { "RegisterMidiInPort", reg_fn },
        { "RegisterMidiOutPort", outport_fn },
        { "CSTGMidiPortManager_GetInPortsArrayForTest", inports_get },
        { "CSTGMidiPortManager_GetOutPortsArrayForTest", outports_get },
    };
    kallsyms_resolve(probes, (int)(sizeof(probes) / sizeof(probes[0])));
}

/* Resolve the 5 OA.ko-internal symbols nks4_inject.ko calls directly (see that
 * module's own header comment for the full ABI/offset derivation).  None of
 * these are EXPORT_SYMBOL'd, so - same convention as resolve_kallsyms() above -
 * the operator (this daemon) resolves them from /proc/kallsyms and passes the
 * live addresses in as insmod params, rather than the module trying
 * kallsyms_lookup_name() itself (not confirmed exported on this kernel). */
/* RT_chord_trigger(uchar,uchar,uchar,uchar) is the real per-pad "Pads (touch to
 * play)" trigger: reads KARMA's own chord-memory tables and calls
 * Do_KM_note_out_chord_trig() per voice - confirmed hardware-verified, matching
 * the on-screen NOTE/VEL grid exactly for all 8 pads (0-indexed: pad_index N =
 * on-screen "Pad N+1").
 *
 * CORRECTED 2026-08-09: this used to say RT_chord_trigger was "NOT kallsyms-
 * visible (no standalone symbol - internal linkage)".  It is.  In OA_real.ko it
 * is `_Z16RT_chord_triggerhhhh`, FUNC GLOBAL in .text, 1688 bytes - the exact
 * same symbol class as HandleSwitchEvent and every other symbol resolved here.
 * So we now probe for it DIRECTLY, and keep the delta below only as a fallback.
 *
 * The full mangled name is required, not a "RT_chord_trigger" substring: that
 * substring also matches _Z20RT_chord_trigger_ntehhc (0x513003),
 * _Z20RT_chord_trigger_velhhh (0x513038) and _Z21RT_chord_trigger_chanhh
 * (0x51306d) - three different functions with three different signatures.
 *
 * Fallback: Do_KM_note_out_chord_trig IS also kallsyms-visible, and the two sit
 * at a fixed distance in the same .ko, so the delta survives relocation.
 * Ground-truthed against OA_real.ko: RT_chord_trigger=0x00512842,
 * Do_KM_note_out_chord_trig=0x0055e3fa -> delta=0x4bbb8 (re-verified against
 * the real binary's symbol table 2026-08-09, still exact).
 *
 * The delta path is inherently unsafe on its own: its only guard is against
 * underflow, and module .text always lands far above 0x4bbb8, so ANY future OS
 * build that moves these two functions relative to each other yields a wrong
 * but plausible address that nks4_inject would then call in kernel context.
 * That is exactly why the direct probe is now primary and a disagreement
 * between the two is logged loudly. */
#define RT_CHORD_TRIGGER_DELTA  0x4bbb8UL

static void resolve_nks4_kallsyms(unsigned long *fn_switch, unsigned long *fn_touch,
                                   unsigned long *fn_rotary, unsigned long *fn_analog,
                                   unsigned long *fn_invert, unsigned long *fn_chord,
                                   unsigned long *fn_setled,
                                   unsigned long *fn_sinstance_get,
                                   unsigned long *fn_recv_trigger)
{
    unsigned long km_note_out = 0, chord_direct = 0, chord_delta = 0;
    /* "ShortInvertNkS4AnalogValue" must NOT match ShortInvertNkS4RawAnalogValue
     * (a different, unrelated function) - the "Raw" variant breaks this exact
     * substring, so plain strstr is already safe without a suffix check.
     * CSTGFrontPanel_GetInstanceForTest is VM-testing-only (only exists in the
     * QEMU OA.ko reconstruction; never matches on real hardware, stays 0).
     *
     * fn_setled is CSTGFrontPanelMsgHandler::SetLED - NOT called by anything
     * here.  It is resolved purely as an address ANCHOR: its second and third
     * instructions are `push ebp; mov eax, ds:CSTGFrontPanel::sInstance`, so
     * the 4 bytes at its entry+0x2 are the relocated address of
     * CSTGFrontPanel::sInstance, which nks4_inject needs and cannot get any
     * other way (kallsyms on this kernel does not expose .bss data symbols).
     * See nks4_inject.c's SETLED_SINSTANCE_OFFSET for the full derivation and
     * why the offset it used before pointed at the wrong singleton. */
    struct sym_probe probes[] = {
        { "HandleSwitchEventE14eSTGButtonCodeb", fn_switch },
        { "HandleTouchPanelE24eNKS4TouchPanelEventTypei", fn_touch },
        { "CSTGFrontPanel12HandleRotaryEi", fn_rotary },
        { "HandleAnalogControllerE20eSTGAnalogDeviceCodeht", fn_analog },
        { "ShortInvertNkS4AnalogValue", fn_invert },
        { "_Z16RT_chord_triggerhhhh", &chord_direct },
        { "Do_KM_note_out_chord_trig", &km_note_out },
        { "CSTGFrontPanelMsgHandler6SetLED", fn_setled },
        { "CSTGFrontPanel_GetInstanceForTest", fn_sinstance_get },
        /* ALTERNATE PADCHORD path for an OA.ko build with no RT_chord_trigger
         * at all (confirmed on a real Nautilus, 2026-09-18 - neither
         * _Z16RT_chord_triggerhhhh nor Do_KM_note_out_chord_trig appear
         * anywhere in that unit's kallsyms). CSTGDrumPadInterface::
         * ReceiveTriggerEvent is the real, multi-caller public entry point
         * the KARMA pad-trigger path is routed through on that build instead -
         * see nks4_inject.c's fn_recv_trigger comment and
         * kronosology/docs/hardware/nautilus_padchord.md. Harmless to always
         * probe for on Kronos too (just resolves to a spare, unused pointer
         * there since fn_chord already works). */
        { "_ZN20CSTGDrumPadInterface19ReceiveTriggerEventE22STGDrumPadTriggerEvent",
          fn_recv_trigger },
    };
    kallsyms_resolve(probes, (int)(sizeof(probes) / sizeof(probes[0])));

    if (km_note_out > RT_CHORD_TRIGGER_DELTA)
        chord_delta = km_note_out - RT_CHORD_TRIGGER_DELTA;

    if (chord_direct) {
        *fn_chord = chord_direct;
        if (chord_delta && chord_delta != chord_direct)
            fprintf(stderr, "screenremote: RT_chord_trigger delta stale - direct symbol "
                    "0x%lx vs Do_KM_note_out_chord_trig-0x%lx = 0x%lx; using the direct "
                    "symbol. Re-derive RT_CHORD_TRIGGER_DELTA against this OA.ko.\n",
                    chord_direct, RT_CHORD_TRIGGER_DELTA, chord_delta);
    } else {
        /* No direct symbol (older/stripped OA.ko). Fall back, but say so - the
         * delta is only as good as the OS build it was derived against. */
        *fn_chord = chord_delta;
        if (chord_delta)
            fprintf(stderr, "screenremote: RT_chord_trigger symbol absent - falling back "
                    "to the 0x%lx delta from Do_KM_note_out_chord_trig (0x%lx -> 0x%lx), "
                    "UNVERIFIED against this OA.ko\n",
                    RT_CHORD_TRIGGER_DELTA, km_note_out, chord_delta);
    }
}


/* Private mountpoint used to reach sysfs when the system /sys isn't mounted
 * yet (GRUB-hook boot path runs screenremote concurrently with /sbin/init). */
#define OA_SYS_PRIV  SCREENREMOTE_DIR "/.sysfs"

/* Persists across wait_for_oa_live() calls so a multi-second retry loop (nks4_inject's
 * deferred retry - see main()) mounts this AT MOST ONCE per boot, not once per poll.
 * wait_for_oa_live() used to mount+umount unconditionally on every single call; that was
 * harmless when it was only ever called once (the old fixed 5 s wait), but became up to
 * ~120 mount()+umount()+mkdir()+rmdir() cycles - real syscall/mount-table churn during the
 * most fragile part of boot - once the deferred retry started calling it every second for
 * up to NKS4_LOAD_DEADLINE_S.  See oa_sys_priv_cleanup(). */
static int g_oa_sys_priv_mounted = 0;

/* Unmount/remove the private sysfs mount, if one of ours is active.  Called from
 * wait_for_oa_live() itself the moment the real /sys shows up (self-heal - typically once
 * /sbin/init finishes its own mounts) and once more from main()'s shutdown path as a
 * backstop.  Never called from inside the retry hot path. */
static void oa_sys_priv_cleanup(void)
{
    if (!g_oa_sys_priv_mounted) return;
    umount(OA_SYS_PRIV);
    rmdir(OA_SYS_PRIV);
    g_oa_sys_priv_mounted = 0;
}

/* Wait until OA reaches MODULE_STATE_LIVE, read via /sys/module/OA/initstate.
 *
 * midi_bridge reads OA symbol addresses and OA in-memory objects (the MIDI
 * in-port array and the out-queue it taps).  Unlike its predecessor it does not
 * patch OA .text, but it must still only load once OA is fully initialised, or
 * those objects aren't built yet.  Loading while OA is still COMING - shown as
 * "OA(P+)" in the oops "Modules linked in" list - reads half-built state.
 * /proc/.oacmd appears while OA is still COMING, so it is NOT a sufficient gate.
 *
 * CRUCIAL: we must NOT probe module state via /proc/modules on this kernel.
 * Reading it makes m_show() call module_refcount() on every module, which
 * dereferences the per-cpu refptr of a COMING module whose per-cpu area isn't
 * mapped yet - an instant kernel oops (troubleshooting/boot_kmsg.log:
 * "module_refcount+0x25").  sysfs initstate is refcount-safe: the kernel's
 * show_initstate() reads only mod->state ("live"/"coming"/"going").
 *
 * On the GRUB-hook path /sys may not be mounted, so fall back to mounting a
 * private sysfs at OA_SYS_PRIV (a mountpoint we own - neither depends on nor
 * collides with the system /sys mount) - mounted at most once per boot and left
 * mounted across calls (see g_oa_sys_priv_mounted above), not remounted per poll.
 * Returns 1 once OA is live, 0 on timeout.  Polls in 100 ms steps. */
static int wait_for_oa_live(int max_deciseconds)
{
    const char *path = "/sys/module/OA/initstate";
    char privpath[256];
    int i, result = 0;

    /* Prefer the system /sys the moment it's available - self-heals off the private
     * mount (cheap access() check every call; the mount/unmount itself only ever runs
     * once, on the actual transition). Otherwise reuse our own if already mounted, or
     * mount it once if this is the first call to ever need it. */
    if (access("/sys/module", F_OK) == 0) {
        oa_sys_priv_cleanup();
    } else if (!g_oa_sys_priv_mounted) {
        mkdir(OA_SYS_PRIV, 0700);
        if (mount("sysfs", OA_SYS_PRIV, "sysfs", 0, NULL) == 0)
            g_oa_sys_priv_mounted = 1;
    }
    if (g_oa_sys_priv_mounted) {
        snprintf(privpath, sizeof(privpath), "%s/module/OA/initstate", OA_SYS_PRIV);
        path = privpath;
    }

    for (i = 0; i < max_deciseconds; i++) {
        int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            char buf[16];
            int n = (int)read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) {
                buf[n] = '\0';
                if (strncmp(buf, "live", 4) == 0) { result = 1; break; }
            }
        }
        usleep(100000);
    }

    return result;
}


static int hex_decode(const char *hex, uint8_t *out, int maxlen)
{
    int len = 0;
    while (*hex && len < maxlen) {
        while (isspace((unsigned char)*hex)) hex++;
        if (!*hex) break;
        unsigned int b;
        int consumed = 0;
        /* %2x inherits strtoul(base 16)'s sign/prefix leniency: "-1"/"+7F"
         * parse as 0xFFFFFFFF/0x7F (rejected by the isxdigit check below),
         * but a leading "0x"/"0X" is worse than either - it's a *documented*
         * part of %x's own grammar (C99 7.19.6.2p10: an optional 0x/0X
         * prefix is recognized for the x conversion), not implementation
         * looseness, so isxdigit(*hex) alone doesn't catch it: '0' IS a
         * valid hex digit, so the guard passes, and %2x then consumes "0x"
         * as its (empty) prefix - "success", 2 chars consumed, b=0 - rather
         * than failing or reading "0" as a lone nibble. "0x90 40" therefore
         * silently decoded to three bytes {0x00, 0x90, 0x40} instead of
         * either the two the client meant or a clean BAD_HEX (found
         * 2026-09-19 while verifying the isxdigit fix above on real
         * hardware - the fix above alone was insufficient). Reject the
         * two-character "0x"/"0X" prefix explicitly, on top of the
         * plain-hex-digit check. */
        if (!isxdigit((unsigned char)*hex))
            return -1;
        if (hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X'))
            return -1;
        /* %n records how many chars %2x actually consumed (1 for a lone final
         * hex nibble, 2 normally) - advancing by a hardcoded 2 regardless steps
         * past the string's NUL on an odd-length tail, reading whatever
         * garbage/stale bytes follow in the caller's buffer (network-reachable
         * via MIDI_SEND/SYSEX) and feeding them into the decoded MIDI output;
         * at a buffer's exact end this is a one-past-the-end OOB read
         * (found 2026-07-16). */
        if (sscanf(hex, "%2x%n", &b, &consumed) != 1 || consumed <= 0)
            return -1;
        out[len++] = (uint8_t)b;
        hex += consumed;
    }
    while (isspace((unsigned char)*hex)) hex++;
    if (*hex)
        return -1;   /* never acknowledge a silently truncated MIDI/SysEx message */
    return len;
}

/* ---- CC injection throttle ----------------------------------------------
 * Continuous controllers can be moved fast enough to flood OA.ko's MIDI-in
 * queue.  Mod (CC#1) and breath (CC#2) are typically routed as AMS sources to
 * many engine parameters, so OA spends real CPU per change and its *in-order*
 * queue backs up - delaying other MIDI (e.g. pitch bend) stuck behind it.
 *
 * For a continuous controller only the latest value matters, so we rate-limit
 * per (status,controller): inject at most once per CC_MIN_INTERVAL_MS, keep
 * only the most recent value, and always deliver the final position via the
 * flush in the main loop.  Notes, pitch bend and SysEx are never throttled. */
#define CC_SLOTS            32
#define CC_MIN_INTERVAL_MS  7

struct cc_slot {
    int             key;        /* (status<<8)|controller; 0 = free slot      */
    uint8_t         val;        /* latest value seen                          */
    int             pending;    /* 1 = val not yet injected                   */
    struct timespec last;       /* time of last actual injection              */
};
static struct cc_slot cc_tab[CC_SLOTS];   /* zero-init: all slots free (key 0)*/

static long ts_ms_diff(const struct timespec *a, const struct timespec *b)
{
    return (a->tv_sec - b->tv_sec) * 1000L + (a->tv_nsec - b->tv_nsec) / 1000000L;
}

static void cc_inject(int status, int ctrl, uint8_t val)
{
    uint8_t mb[3] = { (uint8_t)status, (uint8_t)ctrl, val };
    if (midi_in_fd >= 0) { (void)write(midi_in_fd, mb, 3); ss_activity(); }
}

/* If `mb` is a 3-byte Control Change, rate-limit it and return 1 (handled,
 * possibly deferred).  Returns 0 for anything else so the caller injects it
 * normally and immediately. */
static int cc_throttle(const uint8_t *mb, int mlen)
{
    int key, i, slot = -1, free_i = -1;
    struct timespec now;

    if (mlen != 3 || (mb[0] & 0xF0) != 0xB0) return 0;
    key = ((int)mb[0] << 8) | mb[1];          /* always >= 0xB000, never 0 */

    clock_gettime(CLOCK_MONOTONIC, &now);
    for (i = 0; i < CC_SLOTS; i++) {
        if (cc_tab[i].key == key) { slot = i; break; }
        if (cc_tab[i].key == 0 && free_i < 0) free_i = i;
    }
    if (slot < 0) {
        if (free_i < 0) return 0;             /* table full: inject normally */
        slot = free_i;
        cc_tab[slot].key  = key;
        cc_tab[slot].last = now;
        cc_tab[slot].last.tv_sec -= 1;        /* force first message to inject */
        cc_tab[slot].pending = 0;
    }

    cc_tab[slot].val = mb[2];
    if (ts_ms_diff(&now, &cc_tab[slot].last) >= CC_MIN_INTERVAL_MS) {
        cc_inject(mb[0], mb[1], mb[2]);
        cc_tab[slot].last    = now;
        cc_tab[slot].pending = 0;
    } else {
        cc_tab[slot].pending = 1;             /* hold; landed by cc_flush() */
    }
    return 1;
}

/* Inject any held CC whose hold interval has elapsed.  Called once per main
 * loop iteration.  Returns 1 if a value is still being held (so the caller can
 * shorten its select() timeout and land the final position promptly). */
static int cc_flush(void)
{
    struct timespec now;
    int i, still_pending = 0;

    clock_gettime(CLOCK_MONOTONIC, &now);
    for (i = 0; i < CC_SLOTS; i++) {
        if (cc_tab[i].key == 0 || !cc_tab[i].pending) continue;
        if (ts_ms_diff(&now, &cc_tab[i].last) >= CC_MIN_INTERVAL_MS) {
            cc_inject(cc_tab[i].key >> 8, cc_tab[i].key & 0xFF, cc_tab[i].val);
            cc_tab[i].last    = now;
            cc_tab[i].pending = 0;
        } else {
            still_pending = 1;
        }
    }
    return still_pending;
}

#define SYSEX_CAP_SIZE 65536
static uint8_t sysex_capbuf[SYSEX_CAP_SIZE];
static char    sysex_hexbuf[SYSEX_CAP_SIZE * 2 + 32];

/* Async SysEx capture state
 * Instead of blocking the main select() loop while waiting for a
 * MIDI response (up to 5 s), we send the SysEx, add midi_cap_fd
 * to the select set, and collect the response across iterations.
 * Touch/button/frame processing continues uninterrupted. */
static int            sysex_pending     = 0;    /* 1 = capture in progress          */
static int            sysex_resp_fd     = -1;   /* fd to send response to when done */
static int            sysex_cap_offset  = 0;    /* bytes captured so far            */
static int            sysex_got_first   = 0;    /* received at least one byte       */
static int            sysex_in_f0       = 0;    /* inside F0...F7 block             */
static struct timespec sysex_t0;                /* capture start time               */
#define SYSEX_INITIAL_TIMEOUT_MS  5000
#define SYSEX_TAIL_TIMEOUT_MS     1000

static void sysex_finish(void);
static void sysex_capture_failed(void);

/* Bring up the loopback interface via ioctl.  midi_tcp listens on 127.0.0.1,
 * which the Kronos does not configure by default.  Done with ioctl rather than
 * system("ifconfig ...") because non-rooted units have no /bin/sh - the same
 * reason module loading uses init_module(2) directly. */
static void bring_up_loopback(void)
{
    struct ifreq ifr;
    struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return;

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);

    sin->sin_family      = AF_INET;
    sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ioctl(s, SIOCSIFADDR, &ifr);

    if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
        ioctl(s, SIOCSIFFLAGS, &ifr);
    }
    close(s);
}

static int midi_capture_reap_exited(void)
{
    int status;
    pid_t r;

    if (midi_cap_pid <= 0)
        return 0;
    r = waitpid(midi_cap_pid, &status, WNOHANG);
    if (r == midi_cap_pid || (r < 0 && errno == ECHILD)) {
        midi_cap_pid = -1;
        if (midi_owner_fd >= 0) { close(midi_owner_fd); midi_owner_fd = -1; }
        midi_owner_dirty = 0;
        return 1;
    }
    return 0;
}

/* wait_iters bounds the child-startup connect loop (200 ms per iteration):
 * 30 at the boot-time load (midi_tcp may take a moment to exec+bind), shorter
 * on a main-loop respawn so a repeatedly-failing helper can't stall the loop. */
static void start_midi_capture(int wait_iters)
{
    pid_t pid;
    int i;

    /* Close a stale capture socket whenever the helper is gone - whether this
     * call's own reap noticed, or the pid was already -1 (midi_capture_down(),
     * or the main loop's respawn check reaping first). */
    if ((midi_capture_reap_exited() || midi_cap_pid <= 0) && midi_cap_fd >= 0) {
        if (sysex_pending)
            sysex_capture_failed();
        close(midi_cap_fd);
        midi_cap_fd = -1;
    }
    if (midi_cap_fd >= 0)
        return;   /* helper alive AND connected - nothing to do */

    /* Fork a fresh helper only when none is running; if one IS running but we
     * never connected (e.g. the boot-time connect loop lost a slow exec),
     * skip straight to the connect retry below. */
    if (midi_cap_pid <= 0) {
        int owner_pipe[2], flags;
        extract_ko(MIDI_TCP_BIN, midi_tcp_bin, midi_tcp_bin_len);
        chmod(MIDI_TCP_BIN, 0755);

        /* Ensure loopback is up - Kronos doesn't configure it by default */
        bring_up_loopback();

        if (pipe(owner_pipe) < 0)
            return;
        flags = fcntl(owner_pipe[1], F_GETFL, 0);
        if (owner_pipe[0] >= FD_SETSIZE || flags < 0 ||
                fcntl(owner_pipe[1], F_SETFL, flags | O_NONBLOCK) < 0) {
            close(owner_pipe[0]);
            close(owner_pipe[1]);
            return;
        }
        set_cloexec(owner_pipe[1]);
        pid = fork();
        if (pid < 0) {
            close(owner_pipe[0]);
            close(owner_pipe[1]);
            return;
        }

        if (pid == 0) {
            char owner_arg[16];
            close(owner_pipe[1]);
            snprintf(owner_arg, sizeof(owner_arg), "%d", owner_pipe[0]);
            /* Inherit the CPU affinity (off the RT cores) but NOT the daemon's
             * nice 10 - the MIDI relay should win scheduling ties against our
             * own frame-encode bursts on the shared core, not lose them. */
            setpriority(PRIO_PROCESS, 0, 0);
            execl(MIDI_TCP_BIN, "midi_tcp", "-s", "-o", owner_arg, NULL);
            _exit(127);
        }

        close(owner_pipe[0]);
        midi_cap_pid = pid;
        midi_owner_fd = owner_pipe[1];
        midi_owner_dirty = 1;
        midi_publish_owner();
        fprintf(stderr, "screenremote: midi_tcp pid=%d port=%d\n",
                (int)pid, MIDI_TCP_PORT);
    }

    for (i = 0; i < wait_iters && midi_cap_fd < 0; i++) {
        struct sockaddr_in sa;
        int fd;
        usleep(200000);
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) continue;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(MIDI_TCP_PORT);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
            int nd = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
            set_cloexec(fd);
            midi_cap_fd = fd;
        } else {
            close(fd);
        }
    }
    if (midi_cap_fd < 0)
        (void)midi_capture_reap_exited();
}


/* Start an async SysEx capture: send the message and let the main loop
 * collect the response via sysex_poll().  Returns 1 if started, 0 on error. */
static int sysex_start_async(const uint8_t *sysex, int sysex_len, int resp_fd)
{
    if (midi_cap_fd < 0 || sysex_pending)
        return 0;

    /* Arming the capture after a failed or short send leaves the client waiting
     * out the full SYSEX_INITIAL_TIMEOUT_MS (5 s) for a reply to a request that
     * was never delivered.  Fail immediately instead - the caller answers
     * ERR SYSEX_FAIL. */
    if (send(midi_cap_fd, sysex, sysex_len, 0) != sysex_len)
        return 0;

    sysex_pending    = 1;
    sysex_resp_fd    = resp_fd;
    sysex_cap_offset = 0;
    sysex_got_first  = 0;
    sysex_in_f0      = 0;
    clock_gettime(CLOCK_MONOTONIC, &sysex_t0);
    return 1;
}

static void sysex_send_response(void)
{
    if (sysex_resp_fd >= 0 && sysex_cap_offset > 0) {
        int rlen = sprintf(sysex_hexbuf, "SYSEX_RESP ");
        int i;
        for (i = 0; i < sysex_cap_offset; i++)
            rlen += sprintf(sysex_hexbuf + rlen, "%02X", sysex_capbuf[i]);
        sysex_hexbuf[rlen++] = '\n';
        write_all(sysex_resp_fd, sysex_hexbuf, rlen);
    } else if (sysex_resp_fd >= 0) {
        write_all(sysex_resp_fd, "ERR TIMEOUT\n", sizeof("ERR TIMEOUT\n") - 1);
    }
}

static void sysex_cleanup(void)
{
    /* Close one-shot fd; persistent ctrl_fd stays open */
    if (sysex_resp_fd >= 0 && sysex_resp_fd != ctrl_fd)
        close(sysex_resp_fd);
    sysex_resp_fd    = -1;
    sysex_pending    = 0;
    sysex_cap_offset = 0;
    sysex_in_f0      = 0;
}

static void sysex_finish(void)
{
    sysex_send_response();
    sysex_cleanup();
}

static void sysex_capture_failed(void)
{
    if (sysex_resp_fd >= 0)
        write_all(sysex_resp_fd, "ERR MIDI_CAPTURE_LOST\n",
                  sizeof("ERR MIDI_CAPTURE_LOST\n") - 1);
    sysex_cleanup();
}

/* The ONE way to close the persistent ctrl socket.  A SYSEX issued over a
 * CTRL_PERSIST session parks sysex_resp_fd == ctrl_fd for up to
 * SYSEX_INITIAL_TIMEOUT_MS (5 s); if ctrl_fd is closed inside that window and
 * the SysEx state isn't cleared with it, sysex_resp_fd is left holding a closed
 * fd NUMBER.  The kernel hands that number to the very next accept()/open(), so
 * sysex_finish() then writes "SYSEX_RESP <hex>\n" into whatever now owns it -
 * the video stream socket is the realistic victim, which desyncs the client
 * mid-frame - and, since sysex_resp_fd != ctrl_fd is true again by then, closes
 * that unrelated live connection too.
 *
 * Only the peer-disconnect path used to do this; the rebind / ownership-revoked
 * / CTRL_PERSIST-replaced paths all didn't.  Routing every close through here is
 * what keeps them from drifting apart again. */
static void ctrl_fd_close(void)
{
    if (ctrl_fd < 0)
        return;
    if (sysex_pending && sysex_resp_fd == ctrl_fd) {
        sysex_resp_fd    = -1;
        sysex_pending    = 0;
        sysex_cap_offset = 0;
        sysex_in_f0      = 0;
    }
    btn_held_release_all("ctrl session closed");
    close(ctrl_fd);
    ctrl_fd          = -1;
    ctrl_lb_n        = 0;
    ctrl_lb_overflow = 0;
}

/* The midi_tcp helper (our MIDI-capture side) has gone away - EOF or a hard
 * error on midi_cap_fd.  Tear the capture side down cleanly:
 *   - a permanently-readable dead fd left in the select set spins the main loop
 *     at 100% CPU (select() returns immediately on EOF every iteration), so the
 *     fd MUST leave the set - close it and drop midi_cap_fd to -1;
 *   - an in-flight SysEx capture must fail rather than return partial bytes;
 *   - reap the child so it doesn't linger as a zombie.
 * MIDI *injection* (midi_in_fd -> /proc/.midi_in) is a wholly separate path and
 * keeps working; SYSEX/capture just report unavailable (ERR SYSEX_FAIL, and
 * MIDI_STATUS's MIDI_CAPTURE=0) until the main loop's helper-respawn check
 * brings midi_tcp back (see main()). */
static void midi_capture_down(void)
{
    if (sysex_pending)
        sysex_capture_failed();
    if (midi_cap_fd >= 0) { close(midi_cap_fd); midi_cap_fd = -1; }
    if (midi_owner_fd >= 0) { close(midi_owner_fd); midi_owner_fd = -1; }
    midi_owner_dirty = 0;
    if (midi_cap_pid > 0) {
        kill(midi_cap_pid, SIGTERM);
        waitpid(midi_cap_pid, NULL, 0);
        midi_cap_pid = -1;
    }
}

/* Called from the main loop when select() reports midi_cap_fd readable,
 * or on each iteration to check the timeout.  Non-blocking.
 *
 * midi_tcp now forwards all parsed MIDI messages (not only SysEx responses),
 * so this function always drains midi_cap_fd to prevent socket-buffer buildup.
 * When a SysEx capture is pending it filters for F0...F7 blocks only;
 * interleaved channel messages and real-time bytes are discarded. */
static void sysex_poll(int readable)
{
    if (midi_cap_fd < 0)
        (void)midi_capture_reap_exited();

    if (readable && midi_cap_fd >= 0) {
        uint8_t tmp[4096];
        int n;
        /* Drain the whole socket buffer each call: midi_tcp forwards all MIDI
         * out, so a burst could exceed one 4 KB read and stall midi_tcp if we
         * consumed only one chunk per iteration. */
        for (;;) {
            n = recv(midi_cap_fd, tmp, sizeof(tmp), MSG_DONTWAIT);
            if (n == 0) {
                /* midi_tcp closed the socket - the helper died.  Without this,
                 * the dead fd stays select()-readable forever and spins the
                 * main loop at 100% CPU.  Tear capture down and stop here. */
                midi_capture_down();
                return;
            }
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;                 /* nothing left to read this pass */
                if (errno == EINTR)
                    continue;              /* transient - retry the read */
                midi_capture_down();       /* real error - treat as helper gone */
                return;
            }
            /* midi_tcp forwards ALL MIDI the Kronos emits, not just SysEx
             * replies, so bytes arriving here mean someone is playing the
             * keyboard or moving a controller - wake the VGA screensaver now
             * rather than waiting for ss_sample()'s next 5 s pass. */
            ss_activity();
            if (sysex_pending) {
                int j, captured = 0;
                for (j = 0; j < n; j++) {
                    uint8_t b = tmp[j];
                    /* Real-time bytes may appear anywhere; skip without
                     * affecting the SysEx parse state. */
                    if (b >= 0xF8) continue;
                    /* SysEx start: begin capturing; discard any partial
                     * previous attempt if responses were back-to-back. */
                    if (b == 0xF0) {
                        sysex_in_f0      = 1;
                        sysex_cap_offset = 0;
                    }
                    if (sysex_in_f0 && sysex_cap_offset < SYSEX_CAP_SIZE) {
                        sysex_capbuf[sysex_cap_offset++] = b;
                        captured = 1;
                    }
                    /* SysEx end: deliver the captured response, then keep
                     * draining the rest of the buffer (now discarded). */
                    if (b == 0xF7 && sysex_in_f0) {
                        sysex_finish();
                        break;
                    }
                    /* Any other status byte that isn't a real-time or SysEx
                     * byte resets SysEx tracking (stray non-SysEx MIDI). */
                    if ((b & 0x80) && b != 0xF0)
                        sysex_in_f0 = 0;
                }
                /* Re-arm the tail timeout whenever this pass captured anything,
                 * not just on the first byte ever seen.  sysex_t0 anchors the
                 * timeout; leaving it at the first byte turns
                 * SYSEX_TAIL_TIMEOUT_MS into a hard cap on the TOTAL reply, so
                 * anything still streaming after 1 s is cut mid-dump and
                 * delivered as a normal SYSEX_RESP the client cannot tell from
                 * a complete one.  USB in-port routing (~800 KB/s) hides this
                 * today; a DIN-routed reply (~3.6 KB/s) or a congested USB path
                 * would truncate any large dump.
                 *
                 * Once per read(), not once per byte: a 79 KB dump is ~20 passes
                 * of this loop but ~79000 bytes, and clock_gettime() on this
                 * static 32-bit build is not guaranteed to be a vDSO call.  A
                 * 4 KB granularity on a 1 s timeout is far finer than it needs.
                 *
                 * Guarded on sysex_pending because an F7 in this pass already
                 * called sysex_finish() - re-arming after that would stamp state
                 * belonging to the next capture.  The SYSEX_CAP_SIZE guard above
                 * means a full buffer stops re-arming, so a runaway stream still
                 * terminates on the tail timeout. */
                if (captured && sysex_pending) {
                    sysex_got_first = 1;
                    clock_gettime(CLOCK_MONOTONIC, &sysex_t0);
                }
            }
            if (n < (int)sizeof(tmp))
                break;   /* socket buffer drained */
        }
    }

    if (!sysex_pending) return;

    /* Timeout check */
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long ms = (now.tv_sec - sysex_t0.tv_sec) * 1000
            + (now.tv_nsec - sysex_t0.tv_nsec) / 1000000;
    long limit = sysex_got_first ? SYSEX_TAIL_TIMEOUT_MS : SYSEX_INITIAL_TIMEOUT_MS;
    if (ms >= limit)
        sysex_finish();
}

/* Process one already-parsed command line.
 * fd >= 0: write response to fd.  fd == -1: fire-and-forget, no response. */
static void process_ctrl_cmd(const char *line, int fd)
{
    /* Nautilus: mark the 8-bit shadow of fb1 as needing a refresh before this
     * command's first read of fb1_map (PIXEL/REGION/mode detection/...). The
     * refresh itself happens in fb1_shadow_sync(), and only if the command
     * actually reads the screen. */
    fb1_shadow_epoch++;
    /* A mutating command is about to change what the synth shows and reports:
     * end the stream's idle backoff so the result is diffed at the full frame
     * rate, and drop the cached /proc/.eva_mode line so a STATE that follows
     * cannot be answered from before this command. Read-only polls (STATE,
     * SYSINFO, ...) deliberately do neither - a client polling once a second
     * must not keep the diff at full rate or defeat the cache. */
    if (cmd_class(line) == CMD_MUTATING) {
        g_diff_idle = 0;
        g_eva_cache_valid = 0;
    }
#define REPLY(msg, len) do { if (fd >= 0) write_all(fd, (msg), (len)); } while (0)
/* For a string-literal reply, sizeof(s)-1 computes the length at compile
 * time instead of it being hand-counted at every call site - every such
 * count in this function was independently verified correct as of
 * 2026-09-19, but a hand count is a fresh opportunity to get it wrong on
 * every new reply added, and a wrong one fails silently (short = a
 * truncated reply the client waits out; long = a stray byte of adjacent
 * stack on the wire). REPLY(msg, len) itself stays available for the
 * handful of call sites building a reply into a local buffer at runtime. */
#define REPLY_S(s) REPLY((s), sizeof(s) - 1)

/* Front-panel-injection availability guards.  NKS4_GUARD also allows the
 * degraded rtf5 fallback; NKS4_GUARD_STRICT is for commands that have no
 * rtf5 equivalent at all (added after rtf5 was retired - see header comment). */
#define NKS4_GUARD() do { \
    if (!g_nks4_loaded && !g_rtf5_fallback_active) { REPLY_S("ERR NKS4_NOT_LOADED\n"); return; } \
} while (0)
#define NKS4_GUARD_STRICT() do { \
    if (!g_nks4_loaded) { REPLY_S("ERR NKS4_NOT_LOADED\n"); return; } \
} while (0)

    /* Hard read-only enforcement during boot (see update_boot_state()'s block
     * comment): everything except CMD_RO_ALWAYS/CMD_OWNER_ALWAYS is rejected here, uniformly,
     * whether it arrived through the one-shot accept path or an established
     * CTRL_PERSIST session.  See cmd_class() for why each class is what it is. */
    if (g_boot_active && cmd_class(line) != CMD_RO_ALWAYS &&
        cmd_class(line) != CMD_OWNER_ALWAYS) {
        REPLY_S("ERR BOOTING\n");
        return;
    }

    if (strcmp(line, "MIRROR_ON") == 0) {
        if (!mirror_supported()) {
            REPLY_S("ERR MIRROR_UNSUPPORTED\n");   /* Nautilus: no video output - see mirror_supported() */
        } else {
            int f = open(MIRROR_FLAG, O_CREAT | O_WRONLY, 0644);
            if (f >= 0) close(f);
            check_mirror_flag();
            REPLY_S("OK\n");
        }

    } else if (strcmp(line, "MIRROR_OFF") == 0) {
        unlink(MIRROR_FLAG);
        check_mirror_flag();
        REPLY_S("OK\n");

    } else if (strncmp(line, "TOUCH", 5) == 0) {
        /* All four touch forms share one parse+inject path - the command word
         * only selects which event type(s) fire (1=down 2=up 3=move; type2=0
         * means single-event).  x/y out of framebuffer bounds are snapped to
         * the nearest edge inside inject_touch() itself; only an unparsable
         * line is rejected. */
        static const struct { const char *pfx; int type1, type2; } touch_cmds[] = {
            { "TOUCH ",      1, 2 },   /* tap: pen-down + pen-up */
            { "TOUCH_DOWN ", 1, 0 },
            { "TOUCH_MOVE ", 3, 0 },
            { "TOUCH_UP ",   2, 0 },
        };
        int x = 0, y = 0, ti;
        for (ti = 0; ti < 4; ti++) {
            size_t pl = strlen(touch_cmds[ti].pfx);
            if (strncmp(line, touch_cmds[ti].pfx, pl) != 0)
                continue;
            /* Guard INSIDE the matched branch, not at the top: this arm is
             * entered on the 5-char "TOUCH" prefix, so a non-command like
             * "TOUCHX 1 2" or a bare "TOUCH" reaches it too - guarding up
             * there answered those with a confidently wrong
             * "ERR NKS4_NOT_LOADED" instead of falling through as the
             * unrecognised command it is. */
            NKS4_GUARD();
            if (sscanf(line + pl, "%d %d", &x, &y) == 2) {
                int irc = inject_touch(touch_cmds[ti].type1, x, y);
                if (touch_cmds[ti].type2 &&
                    inject_touch(touch_cmds[ti].type2, x, y) != 0)
                    irc = -1;
                /* Don't answer OK for an event that never fired - see
                 * send_padchord()'s comment. */
                if (irc == 0) REPLY_S("OK\n");
                else          REPLY_S("ERR INJECT_FAILED\n");
            } else {
                REPLY_S("ERR\n");
            }
            break;
        }
        /* "TOUCH"-prefixed but not one of the four real commands (e.g.
         * "TOUCHX 1 2", or a bare "TOUCH"): the loop above falls through with
         * no reply at all.  See the terminal else at the end of this chain. */
        if (ti == 4)
            REPLY_S("ERR\n");

    } else if (strncmp(line, "PADCHORD ", 9) == 0) {
        /* Triggers the real per-pad KARMA chord (RT_chord_trigger), the
         * confirmed hardware-verified mechanism behind "Pads (touch to
         * play)" - pad_index 0-7 is 0-indexed, matching on-screen "Pad N+1".
         * velocity 0 releases the chord (Note-Off for every voice);
         * velocity 1-127 plays it. param3=1 enables ScaleByte() proportional
         * velocity rescaling (the incoming velocity becomes the chord's new
         * "max" reference note, with the other voices' velocities scaled to
         * preserve their relative balance) - confirmed correct on hardware;
         * param4 is fixed at 1, not yet shown to need to vary. */
        int pad = 0, vel = 0;
        NKS4_GUARD_STRICT();
        if (sscanf(line + 9, "%d %d", &pad, &vel) == 2) {
            if (send_padchord(pad, vel) == 0) REPLY_S("OK\n");
            else                              REPLY_S("ERR INJECT_FAILED\n");
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strncmp(line, "PADMAP ", 7) == 0) {
        /* Live-set one pad's rectangular hit region in framebuffer pixel
         * space, for calibrating against the real on-screen "Pads (touch to
         * play)" layout without rebuilding/redeploying the daemon - tap
         * around with any client, read back raw coordinates via LASTTOUCH,
         * and narrow each box down interactively. */
        int pad = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        if (sscanf(line + 7, "%d %d %d %d %d", &pad, &x0, &y0, &x1, &y1) == 5 &&
            pad >= 0 && pad < NUM_PAD_REGIONS) {
            g_pad_regions[pad].x0 = x0;
            g_pad_regions[pad].y0 = y0;
            g_pad_regions[pad].x1 = x1;
            g_pad_regions[pad].y1 = y1;
            REPLY_S("OK\n");
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strcmp(line, "PADMAP_LIST") == 0) {
        char resp[512];
        int i, rlen = 0;
        for (i = 0; i < NUM_PAD_REGIONS && rlen < (int)sizeof(resp) - 64; i++) {
            struct pad_region *r = &g_pad_regions[i];
            rlen += snprintf(resp + rlen, sizeof(resp) - (size_t)rlen,
                              "%d %d %d %d %d\n", i, r->x0, r->y0, r->x1, r->y1);
        }
        REPLY(resp, (size_t)rlen);

    } else if (strcmp(line, "PADMAP_ON") == 0) {
        g_padmap_enabled = 1;
        REPLY_S("OK\n");

    } else if (strcmp(line, "PADMAP_OFF") == 0) {
        g_padmap_enabled = 0;
        /* Release a held chord before dropping it, not after - clearing
         * g_active_pad here without a Note-Off used to strand a sounding
         * chord with no way to recover it (found 2026-07-16). */
        if (g_active_pad != -1) {
            send_padchord(g_active_pad, 0);
            g_active_pad = -1;
        }
        REPLY_S("OK\n");

    } else if (strcmp(line, "LASTTOUCH") == 0) {
        char resp[48];
        int  rlen = snprintf(resp, sizeof(resp), "X=%d Y=%d\n", g_last_touch_x, g_last_touch_y);
        REPLY(resp, (size_t)rlen);

    } else if (strcmp(line, "PADMAP_STATE") == 0) {
        /* Diagnostic: dumps the internal state pad_hit_test()/inject_touch()
         * actually use, for debugging why PADMAP_ON isn't firing PADCHORD. */
        char resp[320];
        int  rlen = snprintf(resp, sizeof(resp),
                              "ENABLED=%d ACTIVE_PAD=%d NKS4_LOADED=%d PAD_PLAY_ACTIVE=%d ON_PADS_PAGE=%d "
                              "ENABLE_PAD_PLAY=%d CHORD_ASSIGN=%d FIXED_VELOCITY=%d "
                              "LAST_TOUCH_TYPE=%d LAST_GATE_PADS_PAGE=%d LAST_GATE_PAD_PLAY=%d "
                              "LAST_GATE_CHORD_ASSIGN=%d LAST_GATE_HIT=%d\n",
                              g_padmap_enabled, g_active_pad, g_nks4_loaded, pad_play_active(),
                              on_pads_page(), enable_pad_play_on(), chord_assign_on(),
                              fixed_velocity_on(), g_last_touch_type, g_last_gate_pads_page,
                              g_last_gate_pad_play, g_last_gate_chord_assign, g_last_gate_hit);
        REPLY(resp, (size_t)rlen);

    } else if (strcmp(line, "PALETTE") == 0) {
        /* Diagnostic: dumps the full 256-entry RGB palette (same table sent
         * to stream clients at handshake) so a raw fb1 index found via
         * PIXEL/REGION can be translated to an actual color - e.g. to
         * confirm a toggle indicator is really "red" and find its on/off
         * palette indices without guessing. */
        static char resp[256 * 6 + 16];
        int i, rlen = 0;
        for (i = 0; i < PAL_ENTRIES; i++) {
            rlen += snprintf(resp + rlen, sizeof(resp) - (size_t)rlen, "%02x%02x%02x",
                              (unsigned)(pal_r[i] >> 8), (unsigned)(pal_g[i] >> 8),
                              (unsigned)(pal_b[i] >> 8));
        }
        rlen += snprintf(resp + rlen, sizeof(resp) - (size_t)rlen, "\n");
        REPLY(resp, (size_t)rlen);

    } else if (strncmp(line, "REGION ", 7) == 0) {
        /* Diagnostic/calibration: hex-dump of a rectangle of raw fb1
         * palette-index bytes in one round trip - for diffing a before/
         * after snapshot around a UI toggle to find exactly which pixels
         * change color, since per-pixel PIXEL queries are too slow for a
         * wide-area scan (one round trip per pixel). Capped at 8192 pixels
         * total to keep the response buffer bounded. */
        int rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0;
        if (sscanf(line + 7, "%d %d %d %d", &rx0, &ry0, &rx1, &ry1) == 4) {
            int rw, rh, x, y;
            rx0 = clampi(rx0, 0, (int)fb_w - 1);
            rx1 = clampi(rx1, 0, (int)fb_w - 1);
            ry0 = clampi(ry0, 0, (int)fb_h - 1);
            ry1 = clampi(ry1, 0, (int)fb_h - 1);
            if (rx1 < rx0) { int t = rx0; rx0 = rx1; rx1 = t; }
            if (ry1 < ry0) { int t = ry0; ry0 = ry1; ry1 = t; }
            rw = rx1 - rx0 + 1;
            rh = ry1 - ry0 + 1;
            if (fb1_map && (long)rw * (long)rh <= 8192) {
                static char resp[8192 * 2 + 64];
                fb1_shadow_sync();
                int rlen = snprintf(resp, sizeof(resp), "W=%d H=%d ", rw, rh);
                for (y = 0; y < rh; y++) {
                    for (x = 0; x < rw; x++) {
                        rlen += snprintf(resp + rlen, sizeof(resp) - (size_t)rlen, "%02x",
                                          (unsigned)fb1_map[(ry0 + y) * (int)fb1_stride + (rx0 + x)]);
                    }
                }
                rlen += snprintf(resp + rlen, sizeof(resp) - (size_t)rlen, "\n");
                REPLY(resp, (size_t)rlen);
            } else {
                REPLY_S("ERR\n");
            }
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strncmp(line, "PIXEL ", 6) == 0) {
        /* Diagnostic/calibration: raw palette-index byte at (x,y) in the
         * current fb1 capture - for finding a page-identifying pixel (e.g.
         * something unique to the Pads (touch to play) screen) the same way
         * PADMAP's regions were calibrated, since the sInstance[0x104] flag
         * approach was live-tested and disproved (2026-07-14) - it doesn't
         * track page/mode the way the OnShow/OnHide call pattern suggested. */
        int px = 0, py = 0;
        if (sscanf(line + 6, "%d %d", &px, &py) == 2 &&
            px >= 0 && px < (int)fb_w && py >= 0 && py < (int)fb_h && fb1_map) {
            char resp[24];
            int rlen;
            fb1_shadow_sync();
            rlen = snprintf(resp, sizeof(resp), "V=%u\n",
                                 (unsigned)fb1_map[py * (int)fb1_stride + px]);
            REPLY(resp, (size_t)rlen);
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strncmp(line, "BTN ", 4) == 0 ||
               strncmp(line, "BTN_DOWN ", 9) == 0 ||
               strncmp(line, "BTN_UP ", 7) == 0) {
        /* Raw NKS4 button code, passed straight to HandleSwitchEvent with no name
         * lookup and no per-model meaning: the client decides which code is which
         * button on its FAMILY/MODEL.  No rtf5 fallback - that path uses an
         * unrelated (dev,code) space and only exists for the named commands. */
        int down = line[4] == 'D';
        int up   = line[4] == 'U';
        int code = btn_parse_code(line + (down ? 9 : up ? 7 : 4));
        int rc;
        NKS4_GUARD_STRICT();
        if (code < 0) { REPLY_S("ERR\n"); return; }
        if (down) {
            rc = nks4_write("BTN_DOWN %d\n", code);
            if (rc == 0) btn_held_set(code);
        } else {
            rc = nks4_write(up ? "BTN_UP %d\n" : "BTN %d\n", code);
            g_btn_held[code].held = 0;
        }
        if (rc != 0) REPLY_S("ERR INJECT_FAILED\n");
        else         REPLY_S("OK\n");

    } else if (strncmp(line, "BUTTON ", 7) == 0) {
        /* Deprecated: named buttons are Kronos-specific (codes 1/2 are MODE/PAGE on
         * Nautilus, not COMBI/PROGRAM).  New clients use BTN/BTN_DOWN/BTN_UP. */
        const char *bname = line + 7;
        const struct btn_def *b;
        NKS4_GUARD();
        for (b = btn_table; b->name; b++) {
            if (strcmp(bname, b->name) == 0) break;
        }
        /* Unknown button name: nothing sensible to snap to, so reject outright
         * rather than silently pick some other button. */
        if (!b->name) {
            REPLY_S("ERR\n");
        } else if (g_nks4_loaded) {
            if (nks4_write("BTN %u\n", b->code) != 0) {
                REPLY_S("ERR INJECT_FAILED\n");
            } else {
                mode_from_btn(b->code);
                REPLY_S("OK\n");
            }
        } else {
            /* rtf5 fallback: the name exists in btn_table[] (current NKS4 code
             * space) but may not exist in rtf5_btn_table[] (older, smaller code
             * space) - see the header comment and rtf5_btn_table's own comment. */
            const struct rtf5_btn_def *rb = rtf5_find_btn(bname);
            if (!rb) {
                REPLY_S("ERR RTF5_UNSUPPORTED\n");
            } else {
                send_rtf5_event(rb->dev, rb->code, 0x7fu);
                send_rtf5_event(rb->dev, rb->code, 0x00u);
                mode_from_btn(b->code);
                REPLY_S("OK\n");
            }
        }

    } else if (strncmp(line, "CHORD ", 6) == 0) {
        /* Deprecated alongside BUTTON: clients build chords from BTN_DOWN/BTN_UP. */
        char names[8][16];
        const struct btn_def *btns[8];
        const struct rtf5_btn_def *rbtns[8];
        int count = 0, hold_ms = 0;
        const char *p = line + 6;
        NKS4_GUARD();
        while (*p == ' ') p++;
        /* Optional leading number = hold duration in ms; clamp into [0,5000]
         * rather than reject (a client sending "-50" or "999999" almost
         * certainly means "as short/long as allowed", not a malformed request). */
        if (*p >= '0' && *p <= '9') {
            hold_ms = clampi(atoi(p), 0, 5000);
            while (*p && *p != ' ') p++;
        }
        while (count < 8) {
            while (*p == ' ') p++;
            if (*p == '\0') break;
            int i = 0;
            while (*p && *p != ' ' && i < 15) names[count][i++] = *p++;
            names[count][i] = '\0';
            btns[count] = NULL;
            const struct btn_def *b;
            for (b = btn_table; b->name; b++) {
                if (strcmp(names[count], b->name) == 0) { btns[count] = b; break; }
            }
            rbtns[count] = rtf5_find_btn(names[count]);
            count++;
        }
        if (count >= 2) {
            int ok = 1;
            for (int i = 0; i < count; i++) {
                if (g_nks4_loaded ? !btns[i] : !rbtns[i]) { ok = 0; break; }
            }
            if (ok) {
                if (g_nks4_loaded) {
                    for (int i = 0; i < count; i++)
                        nks4_write("BTN_DOWN %u\n", btns[i]->code);
                    if (hold_ms > 0) usleep(hold_ms * 1000);
                    for (int i = count - 1; i >= 0; i--)
                        nks4_write("BTN_UP %u\n", btns[i]->code);
                } else {
                    for (int i = 0; i < count; i++)
                        send_rtf5_event(rbtns[i]->dev, rbtns[i]->code, 0x7fu);
                    if (hold_ms > 0) usleep(hold_ms * 1000);
                    for (int i = count - 1; i >= 0; i--)
                        send_rtf5_event(rbtns[i]->dev, rbtns[i]->code, 0x00u);
                }
                REPLY_S("OK\n");
            } else {
                REPLY_S("ERR\n");   /* one or more unknown/unsupported button names */
            }
        } else {
            REPLY_S("ERR\n");       /* fewer than 2 buttons is not a chord */
        }

    } else if (strncmp(line, "WHEEL ", 6) == 0) {
        /* CW/CCW are the only two valid directions - no numeric value to snap,
         * so anything else is rejected outright.  Delta is the exact 32-bit
         * value ground-truthed from a real hardware capture (HandleRotary's
         * EDX is zero-extended from the raw 16-bit NKS4 field, NOT a signed
         * -256 - that distinction is load-bearing, do not "simplify" this to
         * a negative literal). */
        const char *dir = line + 6;
        int delta;
        NKS4_GUARD();
        if (strcmp(dir, "CW") == 0)       delta = 0x00000100;
        else if (strcmp(dir, "CCW") == 0) delta = 0x0000FF00;
        else { REPLY_S("ERR\n"); return; }
        if (g_nks4_loaded)
            nks4_write("ROT %d\n", delta);
        else
            send_rtf5_wheel((uint32_t)delta);   /* rtf5's field3 uses the identical encoding */
        REPLY_S("OK\n");

    } else if (strncmp(line, "SLIDER ", 7) == 0) {
        /* Physical Slider n, device code 16 + (n-1).  idx and val are each
         * snapped into their valid range rather than rejected - only a
         * genuinely malformed line (sscanf fails to find two integers at
         * all) is treated as an error. */
        int idx = 0, val = 0;
        NKS4_GUARD();
        if (sscanf(line + 7, "%d %d", &idx, &val) == 2) {
            idx = clampi(idx, 1, 8);
            val = clampi(val, 0, 127);
            if (g_nks4_loaded)
                nks4_analog_write(16 + (idx - 1), val);
            else
                /* rtf5's SLIDER packet takes the raw 0-127 value directly - unlike
                 * nks4_analog_write()'s byte0=val*2 transform, which is specific to
                 * ShortInvertNkS4AnalogValue on the nks4_inject path. */
                send_rtf5_event(0x0eu, (uint32_t)(idx - 1), (uint32_t)val);
            REPLY_S("OK\n");
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strncmp(line, "KNOB ", 5) == 0) {
        /* Physical RT Knob n, device code 8 + (n-1). Same snap-not-reject
         * policy as SLIDER. */
        int idx = 0, val = 0;
        NKS4_GUARD_STRICT();
        if (sscanf(line + 5, "%d %d", &idx, &val) == 2) {
            idx = clampi(idx, 1, 8);
            nks4_analog_write(8 + (idx - 1), val);
            REPLY_S("OK\n");
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strncmp(line, "VSLIDER ", 8) == 0) {
        /* Value slider, device code 25.  val is snapped into [0,127]; only a
         * line with no parsable integer at all is rejected. */
        int val = 0;
        NKS4_GUARD();
        if (sscanf(line + 8, "%d", &val) == 1) {
            val = clampi(val, 0, 127);
            if (g_nks4_loaded)
                nks4_analog_write(25, val);
            else
                /* rtf5's VSLIDER packet, like SLIDER, takes the raw 0-127 value directly. */
                send_rtf5_event(0x0fu, 0x09u, (uint32_t)val);
            REPLY_S("OK\n");
        } else {
            REPLY_S("ERR\n");
        }

    /* --- JOYSTICK / VECTOR / RIBBON / AFTERTOUCH / PEDAL / FOOTSWITCH / DAMPER ---
     * Device codes identified from OA.ko's own AnalogControllerHandler dispatch
     * tables and cross-checked against the Kronos Operation Guide's front-panel
     * control list (see docs/api.md Section 10) - all real, standard controls.
     * Wired through the SAME validated call path as SLIDER/KNOB/VSLIDER
     * (ShortInvertNkS4AnalogValue -> HandleAnalogController, byte0 = value*2).
     * Hardware-confirmed by live testing: JOYSTICK and VECTOR (full-radius CW
     * circular sweep, then half-radius CCW), RIBBON X axis (center/max/min
     * sweep - Z axis untested), AFTERTOUCH, PEDAL, and FOOTSWITCH all track
     * large single-step jumps correctly, same as the knob/slider group.
     * DAMPER also confirmed working but is a real, documented exception: large
     * jumps produced inconsistent results across otherwise-identical runs; a
     * slow many-step ramp was smooth and repeatable. Send DAMPER as a gradual
     * ramp only - see that command's own comment below. */

    } else if (strncmp(line, "JOYSTICK ", 9) == 0 ||
               strncmp(line, "VECTOR ", 7) == 0 ||
               strncmp(line, "RIBBON ", 7) == 0) {
        /* Two-axis analog controls over one shared parse+dispatch path.
         * JOYSTICK = standard pitch/mod joystick (manual item 12);
         * VECTOR = Vector Synthesis joystick (manual item 9), a separate
         * physical control; RIBBON = ribbon controller, X = finger position
         * (Z is a structurally-confirmed dispatch entry but untested -
         * docs/api.md Section 10).  JOYSTICK/VECTOR hardware-confirmed via
         * full/half-radius circular sweeps, RIBBON X via center/max/min.
         * An unrecognised axis is rejected - no sensible value to snap to. */
        static const struct { const char *pfx; char a1; int c1; char a2; int c2; } axis_cmds[] = {
            { "JOYSTICK ", 'X', 1, 'Y', 2 },
            { "VECTOR ",   'X', 5, 'Y', 6 },
            { "RIBBON ",   'X', 3, 'Z', 4 },
        };
        char axis = 0;
        int val = 0, ai, dev = -1;
        NKS4_GUARD_STRICT();
        for (ai = 0; ai < 3; ai++) {
            size_t pl = strlen(axis_cmds[ai].pfx);
            if (strncmp(line, axis_cmds[ai].pfx, pl) != 0)
                continue;
            if (sscanf(line + pl, "%c %d", &axis, &val) == 2) {
                if      (axis == axis_cmds[ai].a1) dev = axis_cmds[ai].c1;
                else if (axis == axis_cmds[ai].a2) dev = axis_cmds[ai].c2;
            }
            break;
        }
        if (dev >= 0) {
            nks4_analog_write(dev, val);
            REPLY_S("OK\n");
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strncmp(line, "AFTERTOUCH ", 11) == 0 ||
               strncmp(line, "PEDAL ", 6) == 0 ||
               strncmp(line, "FOOTSWITCH ", 11) == 0) {
        /* Single-value analog controls over one shared parse+dispatch path -
         * keybed channel aftertouch (7), rear-panel assignable PEDAL jack
         * (27), rear-panel assignable foot SWITCH jack (28).  All
         * hardware-confirmed (0/half/full sweeps; large single-step jumps
         * work, unlike the ramped controls below).  FOOTSWITCH is a switch,
         * but its value is still snapped into [0,127] rather than restricted
         * to 0/127 - the daemon does not assume the assigned function only
         * cares about on/off. */
        static const struct { const char *pfx; int dev; } sv_cmds[] = {
            { "AFTERTOUCH ", 7  },
            { "PEDAL ",      27 },
            { "FOOTSWITCH ", 28 },
        };
        int val = 0, si, dev = -1;
        NKS4_GUARD_STRICT();
        for (si = 0; si < 3; si++) {
            size_t pl = strlen(sv_cmds[si].pfx);
            if (strncmp(line, sv_cmds[si].pfx, pl) != 0)
                continue;
            if (sscanf(line + pl, "%d", &val) == 1)
                dev = sv_cmds[si].dev;
            break;
        }
        if (dev >= 0) {
            nks4_analog_write(dev, val);
            REPLY_S("OK\n");
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strncmp(line, "DAMPER ", 7) == 0 || strncmp(line, "TEMPO ", 6) == 0) {
        /* Ramped controls - a direct jump to a target value produces
         * inconsistent, non-repeatable results on real hardware; a smooth
         * monotonic ramp through every intermediate value does not.  See
         * nks4_analog_ramp()'s header comment for the full evidence (DAMPER:
         * AnalogDamperHandler evidently uses rate-of-change to tell an on/off
         * footswitch from a continuous half-damper pedal; TEMPO: confirmed
         * identical ascending/descending).  Routed through nks4_analog_ramp()
         * so callers never have to think about this.
         *
         * TEMPO's value is 0-127 like every other analog command, NOT a BPM
         * number - it maps onto the documented ~40-300bpm range through a
         * confirmed non-linear curve (more resolution at low tempos):
         *   value:  0   16   32   48   64   80   96  112  127
         *   bpm:   40   51   68   92  120  154  196  245  297
         * Interpolate between these points for a specific BPM. */
        int val = 0, dev, *state;
        NKS4_GUARD_STRICT();
        if (line[0] == 'D') { dev = 29; state = &g_damper_value; }
        else                { dev = 26; state = &g_tempo_value; }
        if (sscanf(line + (line[0] == 'D' ? 7 : 6), "%d", &val) == 1) {
            /* Returns immediately; the ramp is stepped from the main loop.
             * OK therefore means "accepted", not "finished" - see docs/api.md. */
            nks4_analog_ramp_start(dev, val, state);
            REPLY_S("OK\n");
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strncmp(line, "KEY ", 4) == 0) {
        int code = 0, val = 0;
        if (sscanf(line + 4, "%d %d", &code, &val) == 2 &&
                code > 0 && code < 512 && (val == 0 || val == 1)) {
            inject_key(code, val);
            REPLY_S("OK\n");
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strcmp(line, "REFRESH") == 0) {
        /* Force change-driven mode to resend the current frame on the next tick
         * (both protocol versions - the v3 path keys off v3_shadow_valid). */
        shadow_valid = 0;
        v3_shadow_valid = 0;
        REPLY_S("OK\n");

    } else if (strcmp(line, "STATE") == 0) {
        char resp[96];
        int  rlen, mode, editctx; const char *src;
        int  mode_lit = 0, page_lit = 0, have_lit;
        get_mode_state(&mode, &editctx, &src);
        /* Don't report synth state we don't trust yet - see update_boot_state()'s
         * block comment for exactly why a raw eva_mode.ko/pixel reading can look
         * confidently wrong during this window (this is the false MODE=3
         * EDITCTX=1 "Program edit while in Combi" a client would otherwise see
         * on every boot). MODE=0/EDITCTX=0 reuse this wire format's own
         * pre-existing "unknown"/"none" sentinels - not new values, just forced
         * regardless of what was actually read. BOOT itself always stays
         * accurate - it's how a client knows to stop trusting 0/0 as a real
         * reading and start polling again. */
        if (g_boot_active) { mode = 0; editctx = 0; }
        /* MODE_LIT/PAGE_LIT: Nautilus-only front-panel LED state for the MODE/
         * PAGE popup-toggle buttons, detected from the popup on screen (see
         * lit_state()). Omitted entirely on Kronos, same conditional-omission
         * convention as RW2_* in SYSINFO - those buttons don't exist there. */
        have_lit = strcmp(g_model_family, "NAUTILUS") == 0 &&
                   lit_state(&mode_lit, &page_lit);
        rlen = snprintf(resp, sizeof(resp),
                         have_lit ? "MODE=%u EDITCTX=%d BOOT=%d MODE_LIT=%d PAGE_LIT=%d\n"
                                        : "MODE=%u EDITCTX=%d BOOT=%d\n",
                         (unsigned)mode, editctx, g_boot_active, mode_lit, page_lit);
        REPLY(resp, (size_t)rlen);

    } else if (strcmp(line, "MODE_DETAIL") == 0) {
        /* Richer counterpart to STATE, same spirit as PADMAP_STATE alongside
         * PADMAP_* - exposes which source answered (eva_mode.ko's direct
         * memory read vs. framebuffer pixel fallback) and the edit-context
         * timbre/track slot, for callers that want to know more than just
         * the two STATE fields, or want to confirm eva_mode.ko is actually
         * in play rather than the pixel fallback. BOOT is the same
         * server-side boot gate STATE reports - see update_boot_state(). */
        char resp[320];   /* generous margin over the longest realistic EVA_STAGE/SM_POMMI_AUTO combination - rlen is still clamped below regardless */
        char stage[32] = "";
        int  rlen, mode, editctx, eva_mode2 = 0, eva_editctx2 = 0, eva_slot = -1;
        const char *src;
        int eva_resolved = eva_mode_read(&eva_mode2, &eva_editctx2, &eva_slot, NULL);
        get_mode_state(&mode, &editctx, &src);
        /* Same reasoning as STATE above - MODE/EDITCTX/EDITSLOT/SOURCE are
         * the fields that describe synth state a client could act on, so
         * they're forced to safe values during boot. EVA_LOADED/EVA_RESOLVED
         * are left as real live values on purpose - they describe the boot
         * gate's OWN progress (is eva_mode.ko loaded, has it resolved a
         * reading at all), which is exactly what this command exists to let
         * a caller watch, not synth state the client could mistakenly act on.
         * EVA_STAGE is the same idea one level deeper - see eva_mode_stage()'s
         * own header comment - only meaningful (non-empty) while
         * EVA_RESOLVED=0, so it's simply omitted otherwise rather than
         * printed as a confusing empty field. SM_POMMI_AUTO is a DIFFERENT
         * process entirely - not eva_mode.ko reading Eva, but this daemon's
         * own attempt to autodetect/correct sm_pommi_addr for eva_mode.ko to
         * use (see resolve_eva_sm_pommi_addr()) - always shown regardless of
         * EVA_RESOLVED, since a stuck "pending"/failure-reason state is
         * exactly the thing to check when EVA_STAGE=read_sm_pommi never
         * clears despite this having supposedly run. */
        if (g_boot_active) { mode = 0; editctx = 0; src = "none"; eva_slot = -1; }
        if (!eva_resolved)
            eva_mode_stage(stage, sizeof(stage));
        rlen = snprintf(resp, sizeof(resp),
                         "SOURCE=%s MODE=%u EDITCTX=%d EDITSLOT=%d EVA_LOADED=%d EVA_RESOLVED=%d "
                         "EVA_STAGE=%s SM_POMMI_AUTO=%s BOOT=%d\n",
                         src, (unsigned)mode, editctx,
                         eva_resolved ? eva_slot : -1, g_eva_mode_loaded, eva_resolved,
                         stage[0] ? stage : "-", g_sm_pommi_status, g_boot_active);
        /* snprintf() returns the would-be length, not the truncated one - clamp
         * to the bytes actually present (sizeof-1 max) before handing it to
         * REPLY()/write_all(), so a truncated response doesn't ship its NUL
         * terminator as an extra on-wire byte. */
        if (rlen >= (int)sizeof(resp))
            rlen = (int)sizeof(resp) - 1;
        REPLY(resp, (size_t)rlen);

    } else if (strcmp(line, "VERSION") == 0) {
        char resp[64];
        int  rlen = snprintf(resp, sizeof(resp), "VER=%s BUILD=%s\n",
                             SCREENREMOTE_VERSION, BUILD_ID);
        REPLY(resp, (size_t)rlen);

    } else if (strcmp(line, "MODEL") == 0) {
        /* FAMILY/MODEL are fixed, space-free tokens set once by
         * detect_device_model() - see that function's header comment for how
         * they're derived and what MODEL codes exist. CPU is the raw
         * /proc/cpuinfo string, which can contain spaces, so it's kept out of
         * this single-line space-separated reply on purpose (that's what
         * SYSINFO's MODEL_CPU field is for). */
        char resp[224];
        int  rlen = snprintf(resp, sizeof(resp),
                             "FAMILY=%s MODEL=%s FB_BPP=%d BOARD=%s PANEL_HWVER=%d CPUS=%d CORES=%d THREADS=%d STREAM_FMT=%s STREAM_GEOM=%ux%u\n",
                             g_model_family, g_model_code, fb1_native_bpp,
                             g_board_name[0] ? g_board_name : "UNKNOWN", g_panel_hwver,
                             g_cpu_logical, g_cpu_cores, g_cpu_threads,
                             g_stream_fmt == STREAM_FMT_RGB565LE ? "RGB565LE" : "INDEX8",
                             g_stream_w, g_stream_h);
        REPLY(resp, (size_t)rlen);

    } else if (strcmp(line, "CAL_GET") == 0) {
        char resp[CAL_TEXT_MAX + 8];
        char text[CAL_TEXT_MAX + 1];
        int  rlen;
        if (cal_load(text, sizeof(text)) == 0)
            rlen = snprintf(resp, sizeof(resp), "CAL %s\n", text);
        else
            rlen = snprintf(resp, sizeof(resp), "CAL NONE\n");
        REPLY(resp, (size_t)rlen);

    } else if (strncmp(line, "CAL_SET ", 8) == 0) {
        const char *text = line + 8;
        if (!cal_text_valid(text))       REPLY_S("ERR INVALID\n");
        else if (cal_store(text) != 0)   REPLY_S("ERR WRITE_FAILED\n");
        else                             REPLY_S("OK\n");

    } else if (strcmp(line, "SYSINFO") == 0) {
        char si[4096];
        int  silen = sysinfo_collect(si, (int)sizeof(si));
        REPLY(si, (size_t)silen);

    } else if (strncmp(line, "SS_TIMEOUT ", 11) == 0) {
        int v;
        if (sscanf(line + 11, "%d", &v) == 1 && v >= 0) {
            g_ss_timeout = v;
            ss_reset(time(NULL));
            REPLY_S("OK\n");
        } else {
            REPLY_S("ERR\n");
        }

    } else if (strncmp(line, "MIDI_SEND ", 10) == 0) {
        if (midi_in_fd < 0) { REPLY_S("ERR MIDI_NOT_LOADED\n"); }
        else {
            uint8_t mb[4096];
            int mlen = hex_decode(line + 10, mb, sizeof(mb));
            if (mlen > 0) {
                /* Continuous CC is rate-limited/coalesced so a fast controller
                 * sweep can't flood OA's MIDI queue and stall other messages.
                 * Everything else (notes, bend, multi-byte) injects as-is. */
                if (!cc_throttle(mb, mlen))
                    (void)write(midi_in_fd, mb, mlen);
                ss_activity();   /* injected MIDI is activity too - wake the mirror */
                REPLY_S("OK\n");
            } else {
                REPLY_S("ERR BAD_HEX\n");
            }
        }

    } else if (strncmp(line, "SYSEX ", 6) == 0) {
        if (midi_in_fd < 0 || midi_cap_fd < 0) {
            REPLY_S("ERR MIDI_NOT_LOADED\n");
        } else if (sysex_pending) {
            REPLY_S("ERR SYSEX_BUSY\n");
        } else {
            uint8_t sb[4096];
            int slen = hex_decode(line + 6, sb, sizeof(sb));
            if (slen <= 0 || sb[0] != 0xF0) {
                REPLY_S("ERR BAD_SYSEX\n");
            } else {
                /* Start async capture - response sent by sysex_poll/sysex_finish
                 * in a later select iteration.  fd is kept open until then. */
                if (!sysex_start_async(sb, slen, fd))
                    REPLY_S("ERR SYSEX_FAIL\n");
                /* Caller must NOT close fd if sysex_pending && sysex_resp_fd == fd */
            }
        }

    } else if (strcmp(line, "MIDI_STATUS") == 0) {
        char resp[256];
        int rlen = snprintf(resp, sizeof(resp),
            "MIDI_LOADED=%d\nMIDI_IN=%d\nMIDI_CAPTURE=%d\nOK\n",
            g_midi_loaded, midi_in_fd >= 0 ? 1 : 0, midi_cap_fd >= 0 ? 1 : 0);
        REPLY(resp, rlen);

    } else {
        /* Terminal arm - nothing matched.  Without it an unrecognised command
         * got no reply at all: a one-shot ctrl connection saw a bare EOF and a
         * persistent one blocked until its own timeout.  A typo, or a command
         * from a client newer than this daemon, now gets a deterministic
         * answer instead of silence.
         *
         * Bare "ERR\n", not a more descriptive "ERR UNKNOWN_CMD\n": clients
         * (tools/kscr_client.py's send_cmd among them) treat "OK\n" and "ERR\n"
         * as the terminators that end a response read.  A longer string would
         * technically be more informative and practically leave those clients
         * blocked until their own timeout - which is the exact failure this
         * arm exists to remove.  It also matches the plain "ERR\n" the argument
         * -parse failures in this same function already return. */
        REPLY_S("ERR\n");
    }

#undef REPLY
#undef NKS4_GUARD
#undef NKS4_GUARD_STRICT
}

/* Called when ctrl_fd (O_NONBLOCK) has data.  Reads available bytes, processes
 * complete lines.  Returns -1 if the connection closed.
 *
 * TOUCH_MOVE coalescing: a queued backlog of TOUCH_MOVE commands from a fast
 * drag was delaying the release that follows it - each queued move pays
 * touch_pace()'s blocking 30ms minimum gap before the release even gets its
 * turn, so a 20-move backlog meant ~600ms before the note actually let go
 * (confirmed 2026-07-14). A completed TOUCH_MOVE line is held in
 * ctrl_pending_move instead of processed immediately; any other command
 * (including a later TOUCH_MOVE, which simply overwrites the pending one)
 * flushes it first. This drops stale intermediate positions during a fast
 * drag but never reorders or delays anything else, and TOUCH_DOWN/TOUCH_UP
 * always process immediately in full - only same-type backlog is collapsed. */
static int handle_ctrl_persistent_data(void)
{
    char buf[2048];
    ssize_t n;

    /* Drain everything currently buffered.  ctrl_fd is O_NONBLOCK, so a burst of
     * commands (e.g. rapid MIDI_SEND) is consumed in one iteration instead of
     * 128 bytes at a time - otherwise latency accumulates across select loops. */
    for (;;) {
        n = recv(ctrl_fd, buf, sizeof(buf), 0);
        if (n > 0) {
            int i;
            for (i = 0; i < (int)n; i++) {
                char c = buf[i];
                if (c == '\n') {
                    if (ctrl_lb_overflow) {
                        /* Line exceeded ctrl_lb - reject explicitly rather than
                         * dispatch a silently-truncated (corrupt) command. */
                        write_all(ctrl_fd, "ERR LINE_TOO_LONG\n", sizeof("ERR LINE_TOO_LONG\n") - 1);
                    } else if (ctrl_lb_n > 0) {
                        ctrl_lb[ctrl_lb_n] = '\0';
                        if (strncmp(ctrl_lb, "TOUCH_MOVE ", 11) == 0 &&
                            ctrl_lb_n < (int)sizeof(ctrl_pending_move)) {
                            memcpy(ctrl_pending_move, ctrl_lb, (size_t)ctrl_lb_n + 1);
                            ctrl_has_pending_move = 1;
                        } else {
                            if (ctrl_has_pending_move) {
                                process_ctrl_cmd(ctrl_pending_move, -1);
                                ctrl_has_pending_move = 0;
                            }
                            process_ctrl_cmd(ctrl_lb, ctrl_fd);
                        }
                    }
                    ctrl_lb_n = 0;
                    ctrl_lb_overflow = 0;
                } else if (ctrl_lb_n < (int)sizeof(ctrl_lb) - 1) {
                    ctrl_lb[ctrl_lb_n++] = c;
                } else {
                    ctrl_lb_overflow = 1;   /* consume to newline, then reject */
                }
            }
            if (n < (ssize_t)sizeof(buf))
                break;                      /* socket buffer drained */
        } else if (n == 0) {
            return -1;                      /* peer closed */
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;                      /* nothing left to read */
            if (errno == EINTR)
                continue;                   /* transient - retry, don't drop the session */
            return -1;                      /* real error */
        }
    }
    /* Flush a still-pending move once the socket is fully drained - it's
     * the latest known position and there's nothing newer to supersede it. */
    if (ctrl_has_pending_move) {
        process_ctrl_cmd(ctrl_pending_move, ctrl_fd);
        ctrl_has_pending_move = 0;
    }
    return 0;
}

/* PackBits RLE encoder
 * Standard PackBits (Apple/TIFF variant):
 *   header 0x00-0x7F -> n+1 literal bytes follow
 *   header 0x81-0xFF -> repeat next byte (257-n) times
 *   header 0x80      -> NOP (never emitted here)
 * Literal scan breaks on runs of 3+ identical bytes.
 * Worst-case output: n + ceil(n/128) bytes (~1.008 x input). */
/* ── Deferred ctrl accept ───────────────────────────────────────────────────
 *
 * The ctrl listener used to accept() and then read the entire first line
 * INLINE, one byte at a time, with a 200 ms per-byte recv timeout and a 1 s
 * wall-clock deadline.  That bounded the damage but left the waiting on the
 * main thread, and connections are serviced one at a time out of a 16-deep
 * backlog - so any peer that does not promptly send a newline stops the whole
 * single-threaded daemon.  No credentials required: the accept path runs before
 * any ownership check.
 *
 * Measured on hardware 2026-08-17, STATE round-trip from a second connection:
 *   baseline                                    0.012 s
 *   16 connections that connect and send nothing 2.98 s
 *   4 connections trickling a byte every 150 ms  3.81 s
 *   16 trickling                                 5.64 s
 * and it recovers cleanly afterwards, so nothing in the logs records it.
 *
 * This is now the same shape the stream listener has always used (see struct
 * stream_handshake): park the accepted fd non-blocking with a deadline, put it
 * in the select() set, consume whatever has arrived on each pass, and dispatch
 * only once a full line is present.  A connection that never completes a line
 * costs a slot and nothing else. */
#define CTRL_PEND_MAX        8   /* concurrent half-open ctrl connections */
#define CTRL_PEND_DEADLINE_S 1   /* unchanged from the old inline deadline */

struct ctrl_pending {
    int                fd;          /* -1 = free slot */
    struct sockaddr_in peer;
    int                len;
    int                overflow;    /* line exceeded CTRL_LINE_MAX */
    struct timespec    deadline;
    char               line[CTRL_LINE_MAX];
};
static struct ctrl_pending g_ctrl_pend[CTRL_PEND_MAX];

static void ctrl_pending_init(void)
{
    int i;
    for (i = 0; i < CTRL_PEND_MAX; i++)
        g_ctrl_pend[i].fd = -1;
}

/* Free a slot.  close_fd == 0 means the descriptor has been handed to someone
 * else - CTRL_PERSIST adopts it as ctrl_fd, SYSEX parks it as sysex_resp_fd -
 * and the slot must forget it WITHOUT closing, or the deadline sweep below
 * would later close a descriptor that is now a live session. */
static void ctrl_pending_release(struct ctrl_pending *p, int close_fd)
{
    if (p->fd >= 0 && close_fd)
        close(p->fd);
    p->fd = -1;
}

static int ctrl_pending_have_free_slot(void)
{
    int i;
    for (i = 0; i < CTRL_PEND_MAX; i++)
        if (g_ctrl_pend[i].fd < 0)
            return 1;
    return 0;
}

/* The ownership/allowlist decision, lifted unchanged from the old inline block.
 * Returns 1 if the fd was handed off (caller must NOT close it), 0 otherwise. */
static int ctrl_dispatch_line(int cfd, const struct sockaddr_in *cpeer,
                               const char *firstline, int fl_overflow)
{
    struct timeval zero = {0, 0};
    int is_readonly, owned;

    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &zero, sizeof(zero));

    if (fl_overflow) {
        /* Over-length first line - reject explicitly instead of acting on a
         * silently-truncated command. */
        write_all(cfd, "ERR LINE_TOO_LONG\n", sizeof("ERR LINE_TOO_LONG\n") - 1);
        return 0;
    }

    is_readonly = cmd_class(firstline) == CMD_RO_ALWAYS ||
                  cmd_class(firstline) == CMD_RO_BOOTGATED;
    owned = (g_ctrl_allowed_ip != 0 &&
             cpeer->sin_addr.s_addr == g_ctrl_allowed_ip);

    if (is_readonly) {
        /* Always one-shot regardless of ownership - never upgrades to
         * CTRL_PERSIST, so it can't steal ctrl_fd from the owning client. */
        process_ctrl_cmd(firstline, cfd);
        return 0;
    }
    if (owned) {
        if (strcmp(firstline, "CTRL_PERSIST") == 0) {
            int flags;
            /* Replace any previous ctrl_fd via ctrl_fd_close() so a SysEx still
             * parked on the OLD session can't outlive it holding a stale fd. */
            ctrl_fd_close();
            ctrl_fd = cfd;
            g_ctrl_persist_ip = cpeer->sin_addr.s_addr;
            ctrl_lb_n = 0;
            ctrl_lb_overflow = 0;
            flags = fcntl(ctrl_fd, F_GETFL, 0);
            fcntl(ctrl_fd, F_SETFL, flags | O_NONBLOCK);
            fprintf(stderr, "screenremote: persistent ctrl from %s\n",
                    inet_ntoa(cpeer->sin_addr));
            return 1;                 /* fd now owned by ctrl_fd */
        }
        process_ctrl_cmd(firstline, cfd);
        /* SYSEX starts an async capture - the fd stays open until
         * sysex_finish() sends the response and closes it. */
        if (sysex_pending && sysex_resp_fd == cfd)
            return 1;
        return 0;
    }
    fprintf(stderr, "screenremote: ctrl rejected from %s\n",
            inet_ntoa(cpeer->sin_addr));
    return 0;
}

/* Consume whatever this connection has sent so far.  Never blocks: the fd is
 * O_NONBLOCK/MSG_DONTWAIT throughout and we stop at EAGAIN, leaving the slot
 * for the next pass.
 *
 * Bulk peek-then-consume instead of one recv() per byte: MSG_PEEK finds the
 * next newline (or confirms there isn't one yet) without consuming, then a
 * second recv() consumes exactly what was found - either the whole line
 * (peek hit a newline) or everything peeked so far (no newline yet - loop
 * and peek more). This never reads past a line's terminating newline, so -
 * unlike a naive "drain everything, THEN scan" rewrite - there is no
 * leftover-bytes-past-the-newline case to rehome when the fd changes hands
 * right after (CTRL_PERSIST adopts it as ctrl_fd, SYSEX parks it as
 * sysex_resp_fd): any bytes still sitting in the kernel socket buffer just
 * stay there for whichever function reads that fd next, exactly as before.
 * Was 1 recv() per byte - up to ~8200 for one large MIDI_SEND/SYSEX line -
 * now O(line_length / 512) (found 2026-09-19; this is the same cost class
 * the deferred-accept rework this function is part of already fixed one
 * layer up - see that rework's own 2026-08-17 header comment/measurements). */
static void ctrl_pending_service(struct ctrl_pending *p)
{
    for (;;) {
        char peek[512];
        ssize_t pn, cn;
        char *nl;
        int take, has_nl, i, n;

        pn = recv(p->fd, peek, sizeof(peek), MSG_DONTWAIT | MSG_PEEK);
        if (pn < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;                       /* partial line - wait for more */
            ctrl_pending_release(p, 1);
            return;
        }
        if (pn == 0) {                        /* peer closed before a newline */
            ctrl_pending_release(p, 1);
            return;
        }

        nl = memchr(peek, '\n', (size_t)pn);
        take = nl ? (int)(nl - peek) + 1 : (int)pn;

        /* Actually consume (not MSG_PEEK) exactly what was just found. Known
         * available a moment ago and nothing else touches this fd (single-
         * threaded), so a short/empty read here isn't expected - handled
         * defensively (treat as closed) rather than assumed away. */
        cn = recv(p->fd, peek, (size_t)take, MSG_DONTWAIT);
        if (cn <= 0) {
            ctrl_pending_release(p, 1);
            return;
        }

        has_nl = nl && cn == take;
        n = has_nl ? (int)cn - 1 : (int)cn;   /* exclude the newline itself */
        for (i = 0; i < n; i++) {
            if (p->len < (int)sizeof(p->line) - 1)
                p->line[p->len++] = peek[i];
            else
                p->overflow = 1;              /* consume to newline, then reject */
        }
        if (has_nl) {
            int handed;
            p->line[p->len] = '\0';
            handed = ctrl_dispatch_line(p->fd, &p->peer, p->line, p->overflow);
            ctrl_pending_release(p, !handed);
            return;
        }
    }
}

static uint32_t packbits_encode(const uint8_t *src, uint32_t n, uint8_t *dst)
{
    uint32_t si = 0, di = 0;
    while (si < n) {
        uint32_t run = 1;
        while (si + run < n && run < 128 && src[si + run] == src[si])
            run++;

        if (run >= 2) {
            /* Run token: header = 257-run (range 0xFF down to 0x81) */
            dst[di++] = (uint8_t)(257u - run);
            dst[di++] = src[si];
            si += run;
        } else {
            /* Literal run: gather bytes until a 3+ run begins */
            uint32_t lit = 1;
            while (si + lit < n && lit < 128) {
                uint32_t r2 = 1;
                while (si + lit + r2 < n && r2 < 3 &&
                       src[si + lit + r2] == src[si + lit])
                    r2++;
                if (r2 >= 3) break;
                lit++;
            }
            /* Literal token: header = lit-1 (range 0x00 to 0x7F) */
            dst[di++] = (uint8_t)(lit - 1u);
            memcpy(dst + di, src + si, lit);
            di += lit;
            si += lit;
        }
    }
    return di;
}

/* Dirty row scan
 * Find the first and last changed row by comparing staging vs shadow
 * line by line.  Both buffers must be valid before calling this. */
static void find_dirty_rows(uint32_t *first_out, uint32_t *count_out)
{
    uint32_t first = fb_h, last = 0, y;
    for (y = 0; y < fb_h; y++) {
        if (memcmp(staging + y * fb_w, shadow + y * fb_w, fb_w) != 0) {
            if (y < first) first = y;
            last = y;
        }
    }
    if (first > last) { *first_out = 0; *count_out = 0; return; }
    *first_out = first;
    *count_out = last - first + 1;
}

/* Send a dirty-rect update with PackBits RLE payload.
 * Wire format: [payload_len LE32][first_row LE16][row_count LE16][rle_bytes]
 * Invariant: payload_len < frame_bytes so clients can discriminate by len.
 * Falls back to send_frame_buf() if RLE expands to >= frame_bytes (degenerate). */
static int send_dirty_rect(int fd, uint32_t first_row, uint32_t row_count)
{
    uint32_t raw_size = row_count * fb_w;
    uint32_t enc_size = packbits_encode(staging + first_row * fb_w, raw_size, rle_buf);
    uint32_t payload  = 4u + enc_size;

    if (payload >= frame_bytes)
        return send_frame_buf(fd, staging);

    uint8_t hdr[8];
    put_le32(hdr,     payload);
    put_le16(hdr + 4, (uint16_t)first_row);
    put_le16(hdr + 6, (uint16_t)row_count);
    TCP_CORK_ON(fd);
    if (write_all_f(fd, hdr, 8) < 0 ||
        write_all_f(fd, rle_buf, enc_size) < 0) {
        TCP_CORK_OFF(fd);
        return -1;
    }
    TCP_CORK_OFF(fd);
    return 0;
}

/* Frame capture + change detection
 * Copies fb1 -> staging in one device-memory pass, then compares
 * staging (RAM) against shadow (RAM).  Returns 1 if the frame
 * changed or shadow is not yet valid.
 *
 * After a successful send, swap staging -> shadow so shadow holds
 * the just-sent frame without an extra copy. */
static int capture_to_staging(void)
{
    fb1_shadow_sync();   /* Nautilus: this reads fb1_map */
    if (fb1_stride == fb_w) {
        memcpy(staging, fb1_map, frame_bytes);
    } else {
        uint32_t y;
        for (y = 0; y < fb_h; y++)
            memcpy(staging + y * fb_w,
                   fb1_map + y * fb1_stride, fb_w);
    }
    apply_boot_splash(staging);         /* no-op once BOOT= clears or nothing loaded */
    apply_boot_progress_bar(staging);   /* no-op once BOOT= clears or the proc interface is unavailable */
    if (!shadow_valid) return 1;
    return memcmp(staging, shadow, frame_bytes) != 0;
}

/* Steady-state v2 change-mode capture: the client already has a full frame
 * (shadow_valid) and nothing is being composited (boot gate cleared), so only
 * the rows that differ are worth touching.
 *
 * capture_to_staging() + find_dirty_rows() cost, on EVERY tick: one read of
 * the whole framebuffer, a 480 KB write into staging, a full compare against
 * shadow, and - when anything had changed - a second full compare to find
 * which rows. Here each row is read from the framebuffer exactly once, into
 * a row-sized scratch buffer that never leaves L1, and compared there. An
 * unchanged screen writes nothing at all and is compared once; a changed one
 * is compared once and copied only from its first dirty row down.
 *
 * (Reading each row once matters on Kronos, where fb1_map is uncached device
 * memory: comparing against the mapping and then copying the dirty rows out
 * of it would read those rows twice at device speed.)
 *
 * Returns 0 if nothing differs. Otherwise rows [*first_out, +*count_out) are
 * the dirty span and staging rows from *first_out to the bottom of the frame
 * are fresh. Rows above the span are NOT, with one exception: when the span
 * is big enough that send_dirty_rect() could fall back to sending all of
 * staging (its RLE no longer beats a raw frame), they are filled in from
 * shadow - which those rows were just proven equal to - so that fallback
 * always has a complete frame. The caller folds the sent rows into shadow
 * rather than swapping the two buffers. */
static int capture_dirty_rows(uint32_t *first_out, uint32_t *count_out)
{
    static uint8_t rowbuf[BOOT_BAR_MAX_FB_W];   /* caller checks fb_w fits */
    uint32_t y, first = fb_h, last = 0, raw;

    fb1_shadow_sync();   /* Nautilus: this reads fb1_map */
    for (y = 0; y < fb_h; y++) {
        memcpy(rowbuf, fb1_map + (size_t)y * fb1_stride, fb_w);
        if (memcmp(rowbuf, shadow + (size_t)y * fb_w, fb_w) != 0) {
            if (first == fb_h) first = y;
            last = y;
        }
        if (first != fb_h)
            memcpy(staging + (size_t)y * fb_w, rowbuf, fb_w);
    }
    if (first == fb_h) return 0;

    /* PackBits expands incompressible data by at most 1 byte in 128. */
    raw = (last - first + 1) * fb_w;
    if (first > 0 && raw + raw / 64 + 16 >= frame_bytes)
        memcpy(staging, shadow, (size_t)first * fb_w);

    *first_out = first;
    *count_out = last - first + 1;
    return 1;
}

/* EVA-ready gate for the DEFERRED midi_bridge load.  midi_bridge's tap does a
 * lock-xadd on OA's transmit-queue reader count; doing that while EVA is still
 * bringing up the USB codec (the ~67 s "initializing user interface" window)
 * wedges EVA - the observed brick.  So we hold the load until EVA has drawn its
 * UI, detected from the framebuffer.
 *
 * Boot curve, measured on hardware (fb1, 8 bpp, sampled every 37th byte):
 *   loading:  nonblack=0,  distinct=2   (67 s, dead flat - pure black + text)
 *   UI drawn: nonblack>=21, distinct>=17 (Set List, the darkest default screen)
 * The transition is a single-second snap with an enormous margin, so we AND two
 * signals - non-black% (brightness) AND distinct palette-index count
 * (colorfulness, immune to a dark UI) - and require both held for a couple of
 * seconds so no one-frame anomaly can trip it.  Loading fails both by a mile.
 * EVA_UI_NONBLACK_PCT/EVA_UI_DISTINCT_MIN/EVA_UI_READY_CHECKS themselves are
 * defined earlier in the file, alongside fb_metrics()'s forward decl - both
 * update_boot_state() (signal 3, see its own block comment) and this deferred
 * midi_bridge load need them, and update_boot_state() is defined first. */
/* Sample fb1 sparsely and report two independent "is EVA's UI up?" measures:
 *   *pct      = percent of sampled pixels that are non-black (brightness)
 *   *distinct = number of distinct 8-bpp palette indices seen (colorfulness)
 * The loading/update screen is >90% black AND uses only a handful of indices
 * (black + progress text/bar); even the darkest real UI (Set List, ~21-32%
 * non-black) uses many indices.  distinct is therefore the sturdier signal - it
 * doesn't collapse when the UI happens to be dark.  Either pointer may be NULL. */
static void fb_metrics(int *pct, int *distinct)
{
    uint32_t i, n = 0, nb = 0, total = fb1_stride * fb_h;
    uint8_t seen[256];
    int d = 0;
    if (pct) *pct = 0;
    if (distinct) *distinct = 0;
    if (!fb1_map || total == 0) return;
    fb1_shadow_sync();
    memset(seen, 0, sizeof(seen));
    for (i = 0; i < total; i += 37) {
        uint8_t v = fb1_map[i];
        n++;
        if (v) nb++;
        if (!seen[v]) { seen[v] = 1; d++; }
    }
    if (pct)      *pct = n ? (int)((100u * nb) / n) : 0;
    if (distinct) *distinct = d;
}

/* Load midi_bridge + open its /proc surfaces + start MIDI capture.  Called ONLY
 * after EVA has drawn its UI (see the main loop).  midi_bridge taps OA's transmit
 * queues (AllocReader) and reads the in-port objects at load; doing that while EVA
 * is still initializing the USB codec wedges EVA (observed brick).  Loading it only
 * after the UI is up removes it from that window entirely.  eva_ready=1 is passed
 * because EVA is already up, so injection is enabled immediately (the in-module
 * gate stays as defense-in-depth). */
static void load_midi_bridge(void)
{
    unsigned long recv_fn = 0, reg_fn = 0, outport_fn = 0;
    /* VM-testing-only (see resolve_kallsyms()): 0/unset on real hardware. */
    unsigned long inports_get = 0, outports_get = 0;
    char params[512];
    long ret;

    /* EVA having drawn its UI implies OA is Live, so this returns at once - but
     * assert it anyway before reading OA's in-memory objects. */
    if (!wait_for_oa_live(50)) {
        fprintf(stderr, "screenremote: OA not Live at midi_bridge load - MIDI disabled\n");
        return;
    }
    resolve_kallsyms(&recv_fn, &reg_fn, &outport_fn, &inports_get, &outports_get);
    if (!outport_fn) {
        fprintf(stderr, "screenremote: no usable MIDI symbols in kallsyms - MIDI disabled\n");
        return;
    }
    snprintf(params, sizeof(params),
             "receive_fn=0x%lx register_fn=0x%lx regoutport=0x%lx eva_ready=1 tap_shared=1 "
             "fn_inports_get=0x%lx fn_outports_get=0x%lx%s",
             recv_fn, reg_fn, outport_fn, inports_get, outports_get,
             strcmp(g_model_family, "NAUTILUS") == 0 ? " nautilus=1" : "");
    extract_ko(MIDI_BRIDGE_KO, midi_bridge_ko, midi_bridge_ko_len);
    ret = syscall(SYS_init_module, (void *)midi_bridge_ko,
                  (unsigned long)midi_bridge_ko_len, params);
    if (ret == 0 || errno == EEXIST) {
        int _mi;
        fprintf(stderr, "screenremote: midi_bridge %s (recv=%s reg=%s outport=%s)\n",
                ret == 0 ? "loaded" : "already loaded",
                recv_fn ? "ok" : "none", reg_fn ? "ok" : "none",
                outport_fn ? "ok" : "none");
        for (_mi = 0; _mi < 20 && midi_in_fd < 0; _mi++) {
            usleep(100000);
            midi_in_fd = open("/proc/.midi_in", O_WRONLY);
        }
        set_cloexec(midi_in_fd);
        g_midi_loaded = (midi_in_fd >= 0);
        start_midi_capture(30);   /* boot-time load: generous exec+bind window */
        fprintf(stderr, "screenremote: midi_in=%d capture=%d\n",
                midi_in_fd >= 0 ? 1 : 0, midi_cap_fd >= 0 ? 1 : 0);
    } else {
        fprintf(stderr, "screenremote: midi_bridge failed (%ld)\n", ret);
    }
}

/* Deferred-retry tuning for nks4_inject (see try_load_nks4_inject / main()).
 * The early attempt polls OA-Live only briefly so it fails fast and defers on
 * non-rooted units where OA.ko loads after screenremote starts; the main-loop
 * retry then keeps trying until OA comes up or the give-up deadline elapses. */
#define NKS4_EARLY_WAIT_DS      1   /* early attempt: 1 poll (~100 ms) then defer */
#define NKS4_LOAD_DEADLINE_S  120   /* give up retrying this many s after retries begin */

/* Attempt to load nks4_inject.ko once - see its own header comment for what it
 * does and why.  Unlike midi_bridge this makes pure additive calls into OA's
 * own CSTGFrontPanel::Handle* methods; it never claims a reader slot on a live
 * queue or touches anything EVA's USB-codec init could still be mutating, so it
 * only needs OA to be Live (kallsyms resolvable, .text relocated) - NOT EVA's
 * UI to be up.  Tried early (right after vkbd, see main()), well before
 * midi_bridge's EVA-ready gate.
 *
 * live_wait_ds bounds how long THIS attempt polls for OA-Live (deciseconds,
 * 100 ms each).  Returns a tri-state so the caller can retry - on a non-rooted
 * Kronos OA.ko is often not yet Live at the early attempt, and screenremote's
 * old fixed 5 s wait then disabled front-panel injection for the whole boot:
 *    1  loaded (or already loaded) and /proc/.nks4inject open   - done
 *    0  OA not Live yet                                         - retry later
 *   -1  OA Live but the load can't succeed (symbols missing, init_module
 *       error, or the proc node never opened)                   - permanent
 * Idempotent: a prior load returns EEXIST, which we treat as success and just
 * (re)open the fd.  The not-Live path is silent by design - the caller logs. */
static int try_load_nks4_inject(int live_wait_ds)
{
    unsigned long fn_switch = 0, fn_touch = 0, fn_rotary = 0, fn_analog = 0, fn_invert = 0;
    unsigned long fn_chord = 0, fn_setled = 0;
    /* VM-testing-only (see resolve_nks4_kallsyms()): 0/unset on real hardware. */
    unsigned long fn_sinstance_get = 0;
    /* ALTERNATE PADCHORD path - see resolve_nks4_kallsyms()'s comment on this
     * probe. Only used by nks4_inject.c when fn_chord is 0. */
    unsigned long fn_recv_trigger = 0;
    char params[448];
    long ret;

    if (g_nks4_loaded)
        return 1;                            /* already loaded on an earlier try */
    if (!wait_for_oa_live(live_wait_ds))
        return 0;                            /* OA not Live yet - caller may retry */

    resolve_nks4_kallsyms(&fn_switch, &fn_touch, &fn_rotary, &fn_analog, &fn_invert, &fn_chord,
                           &fn_setled, &fn_sinstance_get, &fn_recv_trigger);
    if (!fn_switch || !fn_touch || !fn_rotary || !fn_analog || !fn_invert) {
        fprintf(stderr, "screenremote: missing NKS4 symbols in kallsyms "
                "(switch=%s touch=%s rotary=%s analog=%s invert=%s) - "
                "front-panel injection disabled\n",
                fn_switch ? "ok" : "none", fn_touch ? "ok" : "none",
                fn_rotary ? "ok" : "none", fn_analog ? "ok" : "none",
                fn_invert ? "ok" : "none");
        return -1;   /* OA is Live so its kallsyms are populated - retrying won't heal this */
    }
    /* fn_chord (PADCHORD/RT_chord_trigger) is best-effort: derived via a
     * fixed-offset delta from Do_KM_note_out_chord_trig rather than a direct
     * kallsyms symbol, so it can legitimately come back 0 if that anchor
     * symbol is ever renamed/missing. PADCHORD just won't work in that case
     * (inject_chord() checks fn_chord itself) - doesn't block the other 5. */
    snprintf(params, sizeof(params),
             "fn_switch=0x%lx fn_touch=0x%lx fn_rotary=0x%lx fn_analog=0x%lx fn_invert=0x%lx "
             "fn_chord=0x%lx fn_setled=0x%lx fn_sinstance_get=0x%lx fn_recv_trigger=0x%lx",
             fn_switch, fn_touch, fn_rotary, fn_analog, fn_invert, fn_chord, fn_setled,
             fn_sinstance_get, fn_recv_trigger);
    if (!fn_chord && !fn_recv_trigger)
        fprintf(stderr, "screenremote: neither fn_chord nor fn_recv_trigger resolved - "
                "PADCHORD will be unavailable\n");
    else if (!fn_chord)
        fprintf(stderr, "screenremote: fn_chord not resolved, using fn_recv_trigger "
                "fallback for PADCHORD (see nks4_inject.c)\n");
    /* Not fatal: nks4_inject falls back to deriving CSTGFrontPanel::sInstance from
     * fn_switch's own relocated .text, and BUTTON/WHEEL/analog never need it at all
     * (only the TOUCH commands dereference `this`). See nks4_inject.c. */
    if (!fn_setled)
        fprintf(stderr, "screenremote: SetLED anchor not resolved - nks4_inject will use "
                "its fn_switch-derived sInstance fallback (TOUCH only)\n");
    extract_ko(NKS4_INJECT_KO, nks4_inject_ko, nks4_inject_ko_len);
    ret = syscall(SYS_init_module, (void *)nks4_inject_ko,
                  (unsigned long)nks4_inject_ko_len, params);
    if (ret == 0 || errno == EEXIST) {
        int _ni;
        for (_ni = 0; _ni < 20 && nks4_fd < 0; _ni++) {
            usleep(100000);
            nks4_fd = open("/proc/.nks4inject", O_WRONLY);
        }
        set_cloexec(nks4_fd);
        g_nks4_loaded = (nks4_fd >= 0);
        fprintf(stderr, "screenremote: nks4_inject %s (fd=%s)\n",
                ret == 0 ? "loaded" : "already loaded",
                nks4_fd >= 0 ? "ok" : "open failed");
        return g_nks4_loaded ? 1 : -1;   /* node is created in module_init; open-fail is permanent */
    }
    fprintf(stderr, "screenremote: nks4_inject failed (%ld)\n", ret);
    return -1;
}

/* Loads mode_page_hook.ko - see its own header comment for why this is
 * safe, and g_mode_page_hook_loaded's own comment for why this is
 * NAUTILUS-ONLY. Callers gate on g_nks4_loaded (HandleSwitchEvent's
 * kallsyms entry only exists once OA is Live) and
 * g_model_family=="NAUTILUS". Not retried if it fails: MODE_LIT/PAGE_LIT
 * come from the screen, the hook only makes lit_state() re-check sooner
 * after a press, so a permanent failure is logged and left at that.
 *
 * Resolves HandleSwitchEvent's address via its own single-symbol
 * kallsyms_resolve() probe rather than reusing nks4_inject's fn_switch (a
 * local variable inside try_load_nks4_inject(), not exposed) - keeps the
 * two features decoupled. */
static void try_load_mode_page_hook(void)
{
    unsigned long fn_switch = 0;
    char params[64];
    long ret;
    int fd, i;

    if (g_mode_page_hook_loaded || g_mode_page_hook_attempted)
        return;
    g_mode_page_hook_attempted = 1;

    {
        struct sym_probe probes[] = {
            { "HandleSwitchEventE14eSTGButtonCodeb", &fn_switch },
        };
        kallsyms_resolve(probes, (int)(sizeof(probes) / sizeof(probes[0])));
    }
    if (!fn_switch) {
        fprintf(stderr, "screenremote: mode_page_hook: HandleSwitchEvent not in "
                "kallsyms - MODE/PAGE LED tracking unavailable\n");
        return;
    }

    snprintf(params, sizeof(params), "target=0x%lx", fn_switch);
    extract_ko(MODE_PAGE_HOOK_KO, mode_page_hook_ko, mode_page_hook_ko_len);
    ret = syscall(SYS_init_module, (void *)mode_page_hook_ko,
                  (unsigned long)mode_page_hook_ko_len, params);
    if (ret != 0 && errno != EEXIST) {
        fprintf(stderr, "screenremote: mode_page_hook load failed (%ld) - "
                "MODE/PAGE LED tracking unavailable\n", ret);
        return;
    }

    fd = -1;
    for (i = 0; i < 20 && fd < 0; i++) {
        usleep(100000);
        fd = open("/proc/.mode_page_hook", O_RDONLY);
    }
    if (fd < 0) {
        fprintf(stderr, "screenremote: mode_page_hook loaded but /proc/.mode_page_hook "
                "never appeared - MODE/PAGE LED tracking unavailable\n");
        return;
    }
    close(fd);
    g_mode_page_hook_loaded = 1;
    fprintf(stderr, "screenremote: mode_page_hook loaded\n");
}

/* ---- Boot kernel-log capture (stock non-rooted diagnosis) ---------------
 * Stock (non-rooted) Kronos units have no dmesg/klogd, so a freeze during
 * early-boot module loading normally leaves no retrievable evidence - and
 * rooting the unit to get logs makes the modules load late enough that the
 * freeze no longer reproduces (it masks the very bug we're chasing).
 *
 * syslog(2)/klogctl action 3 (SYSLOG_ACTION_READ_ALL) reads the ENTIRE kernel
 * ring buffer non-destructively; it works for root with no dmesg_restrict on
 * 2.6.32 and is independent of console `loglevel` (loglevel only gates what
 * reaches the console, never what the ring stores).  We snapshot the ring to
 * the FTP-visible HD partition and fsync it.  A forked drainer re-snapshots
 * every 150 ms across the risky init_module() calls: if one wedges the box,
 * the last fsync'd snapshot still holds the printks up to the hang - e.g.
 * whether midi_bridge printed "out tap ..." / "ready" or a warning before a
 * freeze, to localise any regression during the risky module-load window. */
#define BOOT_KMSG_DIR  LOG_DIR
#define BOOT_KMSG_LOG  BOOT_KMSG_DIR "/boot_kmsg.log"

/* Create the FTP-visible log folder and hand it to the Kronos user (uid/gid
 * 500) so everything we write there - the .boot flag, boot_kmsg.log - can be
 * read and deleted over FTP on an unrooted unit (no shell access).  Deleting a
 * file needs write+exec on the containing directory, so the directory ownership
 * is what matters; we chown it to 500:500 with mode 0775. */
static void ensure_log_dir(void)
{
    mkdir("/korg/rw/HD", 0755);
    mkdir(LOG_DIR, 0775);
    chmod(LOG_DIR, 0775);
    chown(LOG_DIR, KRONOS_UID, KRONOS_GID);
}

static int write_boot_marker(void)
{
    int fd, saved_errno = 0;

    fd = open(BOOT_FLAG, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        perror("screenremote: .boot");
        return 0;
    }
    if (fchown(fd, KRONOS_UID, KRONOS_GID) < 0)
        saved_errno = errno;
    if (fsync(fd) < 0 && !saved_errno)
        saved_errno = errno;
    if (close(fd) < 0 && !saved_errno)
        saved_errno = errno;
    if (syscall(SYS_sync) < 0 && !saved_errno)
        saved_errno = errno;
    if (saved_errno) {
        errno = saved_errno;
        perror("screenremote: .boot");
        return 0;
    }
    return 1;
}

static void dump_kmsg(void)
{
    static char kbuf[131072];
    static long last_n = -1;
    static uint32_t last_hash;
    uint32_t h = 2166136261u;   /* FNV-1a */
    long i;
    long n = syscall(SYS_syslog, 3 /*READ_ALL*/, kbuf, (long)sizeof(kbuf));
    if (n <= 0) return;
    /* Skip the write+fsync+rename when the ring is unchanged since the last
     * snapshot THIS process wrote.  The drainer calls this every 150 ms; without
     * the check a quiet ring still cost a full rewrite and journal commit each
     * time, on the drive the synth streams samples from.  A changed ring always
     * differs here (new bytes, or the same length with different content once
     * it has wrapped), so no message is ever left unwritten. */
    for (i = 0; i < n; i++)
        h = (h ^ (uint8_t)kbuf[i]) * 16777619u;
    if (n == last_n && h == last_hash) return;
    /* Write-then-rename so the live log is always a COMPLETE snapshot: if the box
     * freezes mid-write, BOOT_KMSG_LOG still holds the previous full snapshot
     * rather than a truncated one. */
    int fd = open(BOOT_KMSG_LOG ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    if (write_all(fd, kbuf, (size_t)n) == 0) {
        fsync(fd);
        close(fd);
        if (rename(BOOT_KMSG_LOG ".tmp", BOOT_KMSG_LOG) == 0) {
            last_n = n;
            last_hash = h;
        }
    } else {
        close(fd);
    }
}

/* Fork a child that keeps BOOT_KMSG_LOG current until the parent kills it or
 * KMSG_DRAIN_MAX_S elapses, whichever comes first.  Returns the child pid, or
 * -1 on error.
 *
 * The self-limit exists because the parent only stops the drainer once its
 * listeners are bound, i.e. AFTER main()'s unbounded wait for a network.  Every
 * init_module() this drainer covers (vkbd, eva_mode, the early nks4_inject
 * attempt) happens in the first seconds, before that wait; the deferred loads
 * run from the main loop, after the drainer is already stopped.  So on a unit
 * with no cable or a slow DHCP lease the child used to poll for nothing,
 * indefinitely.  The parent's later kill()+waitpid() is still correct after a
 * self-exit: the child stays a zombie until reaped, so its pid cannot be
 * reused, and the parent takes its own final snapshot regardless. */
#define KMSG_DRAIN_MAX_S 60

static pid_t start_kmsg_drainer(void)
{
    pid_t pid;
    int i;
    ensure_log_dir();
    dump_kmsg();                 /* one snapshot up front in case fork fails */
    pid = fork();
    if (pid != 0) return pid;    /* parent (pid>0) or error (-1) */
    signal(SIGTERM, SIG_DFL);    /* parent's handler would not exit our loop */
    for (i = 0; i < KMSG_DRAIN_MAX_S * 1000 / 150; i++) { dump_kmsg(); usleep(150000); }
    dump_kmsg();
    _exit(0);
}

/* Unload every kernel module this daemon owns.  Single source of truth for
 * "which modules are ours" - called both from the normal end-of-main shutdown
 * and from graceful_shutdown() below, so an early exit can't skip a module an
 * on-time exit would have unloaded (or vice versa).  Safe to call unconditionally:
 * g_midi_loaded/g_nks4_loaded guard the conditionally-loaded ones, and
 * delete_module on a not-currently-loaded "vkbd" just fails silently (ENOENT). */
static void unload_our_modules(void)
{
    /* Unconditional by name, like vkbd always was - NOT gated on
     * g_midi_loaded/g_nks4_loaded. Those flags track "the /proc node opened",
     * not "init_module succeeded"; under RTAI workqueue starvation the proc
     * node can fail to appear in the retry window even though the module IS
     * resident, which left the flag at 0 and this function skipping the
     * delete_module call entirely - orphaning a module with a live OA-unload
     * notifier still registered, the exact hazard this function exists to
     * prevent (found on review 2026-07-16). delete_module on an unloaded name
     * just fails silently (ENOENT), same as vkbd's call already relied on. */
    syscall(__NR_delete_module, "midi_bridge", O_NONBLOCK);
    g_midi_loaded = 0;
    syscall(__NR_delete_module, "nks4_inject", O_NONBLOCK);
    g_nks4_loaded = 0;
    syscall(__NR_delete_module, "vkbd", O_NONBLOCK);
    /* Read-only and notifier-free, so leaving it resident would be safe - but
     * unloading keeps "no modules of ours left behind after exit" uniform. */
    syscall(__NR_delete_module, "eva_mode", O_NONBLOCK);
}

/* Reap the forked helper children (kmsg drainer + midi_tcp capture) AND unload
 * our kernel modules, before an EARLY exit from main().  The normal shutdown
 * path at the bottom of main does the same two things; the early "return 0/1"
 * paths (SIGTERM during the fb1/network wait, fb1 never appears, malloc
 * failure, bind failure) run after modules are already loaded (vkbd/nks4_inject
 * load early, well before this point) and would otherwise orphan both the
 * helper children AND the modules: the drainer rewrites boot_kmsg.log every
 * 150 ms forever, a stray midi_tcp keeps port 9875 and a /proc/.midi_ring
 * reader open (a second reader would steal the first's MIDI bytes), and an
 * orphaned nks4_inject/vkbd stays resident with a live OA-unload notifier
 * registered through whatever comes next (e.g. a Korg OS update's OA teardown).
 * kmsg_pid is main-local so it is passed in; midi_cap_pid and the module-load
 * flags are file-scope globals. */
static void graceful_shutdown(pid_t kmsg_pid)
{
    if (kmsg_pid > 0) {
        kill(kmsg_pid, SIGTERM);
        waitpid(kmsg_pid, NULL, 0);
    }
    if (midi_cap_pid > 0) {
        kill(midi_cap_pid, SIGTERM);
        waitpid(midi_cap_pid, NULL, 0);
        midi_cap_pid = -1;
    }
    unload_our_modules();
}

/* midi_tcp respawn pacing (see the respawn block in main()).  start_midi_capture()
 * blocks the main loop 200 ms per connect attempt, so a helper that can NEVER come
 * up (port 9875 already bound, /proc/.midi_ring missing, extracted binary won't
 * exec) must not be retried on a fixed short interval - at the original 10 s / 5
 * attempts that was a full second of frozen main loop every 10 s, forever, plus a
 * fresh fork+extract each time.  Back off geometrically instead and reset on
 * success, so a transient crash still recovers within ~10 s while a permanent
 * failure settles at one cheap attempt every 2 minutes. */
#define MIDI_RESPAWN_MIN_S   10
#define MIDI_RESPAWN_MAX_S  120

/* Frame pacing interval for the current stream client - the single divisor
 * shared by the change-mode sender and the select() timeout computation in
 * main().  do_handshake() already clamps fps into [1,FPS_MAX]; the guard here
 * keeps the division safe even if that ever changes. */
static long frame_interval_ns(int fps)
{
    if (fps <= 0 || fps > FPS_MAX) fps = FPS_MAX;
    return 1000000000L / fps;
}

/* Interval between change-mode diffs: the client's frame interval, stretched
 * to 1/DIFF_IDLE_HZ once the screen has been unchanged for DIFF_IDLE_AFTER
 * diffs in a row (see g_diff_idle). Never shortens a client's own slower fps. */
static long diff_interval_ns(int fps)
{
    long ns = frame_interval_ns(fps);
    if (g_diff_idle >= DIFF_IDLE_AFTER && ns < 1000000000L / DIFF_IDLE_HZ)
        ns = 1000000000L / DIFF_IDLE_HZ;
    return ns;
}

/* Shrink *tv so it represents at most max_us, leaving it alone if it already
 * does - the main loop's select() timeout is computed once from the frame/
 * mirror cadence, then narrowed by up to four independent deadlines (a held
 * CC, a ramp step, an in-progress handshake, a parked ctrl connection) that
 * must each fire on time even when the screen is otherwise idle and select()
 * would happily park for a full second. All four narrowings were the same
 * three-line "if bigger, overwrite" shape with a different bound; factored
 * 2026-09-19 so a future fifth deadline is one call instead of another copy. */
static void tv_clamp_us(struct timeval *tv, long max_us)
{
    long cur_us = tv->tv_sec * 1000000L + tv->tv_usec;
    if (cur_us > max_us) {
        tv->tv_sec  = max_us / 1000000L;
        tv->tv_usec = max_us % 1000000L;
    }
}

/* CPU placement - keep our load off the cores the real-time engine lives on.
 *
 * History: 3.0.1 hard-pinned to CPUs 0,1 ("physical core 0") because on the
 * Kronos (Atom, 2 cores + HT: core0=CPU0,1 / core1=CPU2,3) the RT audio
 * engine, EVA and boot-time PCM loading all run on core 1, and streaming load
 * landing there during the ~4 s boot-settling window starved the RT engine
 * (rtf0 backed up, EVA froze - confirmed on hardware). That fixed pin is the
 * WRONG answer on the Nautilus / Kronos 3 (Celeron N3160, 4 real cores, no HT):
 * /proc/rtai/scheduler on a live Nautilus shows OA's three control tasks (prio
 * 10/4/1 - the most important ones) on CPU0 and one prio-2 periodic worker on
 * EACH of CPUs 1, 2 and 3 - so "CPUs 0,1" put us on the control-task core and
 * in the L2 it shares with CPU1 (Braswell pairs L2 per core pair: 0-1, 2-3).
 * CPU3 also takes every xHCI interrupt (panel + USB-ethernet), but IRQ
 * handlers preempt us regardless of where we run.
 *
 * So derive it from the running system instead of a table:
 *   1. Parse the CPU column and priority of every task in /proc/rtai/scheduler
 *      (RTAI tasks are pinned at creation and never migrate).
 *   2. Exclude every CPU hosting the most-important task or more tasks than
 *      the minimum, plus their hyperthread siblings
 *      (/sys/devices/system/cpu/cpuN/topology/thread_siblings_list).
 *   3. Pin to ONE remaining core (highest-numbered, plus its HT siblings).
 *      Nautilus: CPU3. Kronos: the core the engine doesn't live on.
 * Fallbacks when /proc/rtai isn't readable or nothing remains: with HT present
 * use the validated Kronos answer {0,1}; without HT use the last CPU.
 * cpu_affinity=<mask> in screenremote.cfg overrides everything. Best-effort
 * throughout - any failure just leaves default scheduling, as before.
 *
 * RTAI preempts all of Linux unconditionally, so our CPU time can never starve
 * the audio engine directly - what this protects is cache/L2 sharing and the
 * Linux-side threads (Eva) that live on the RT cores. nice 10 on top so any
 * Linux-side work Korg's own processes (or our own midi_tcp child, which
 * resets itself to nice 0) do on our core wins ties against frame encoding.
 *
 * Called at startup (before any fork, so midi_tcp/children inherit it) and
 * again once the boot gate clears, by which time OA.ko has created all its RT
 * tasks and the map is complete. */
static int cpu_sibling_mask(int cpu, unsigned long *mask)
{
    char path[96], buf[64];
    FILE *f;
    *mask = 0;
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
    f = fopen(path, "r");
    if (!f) return -1;
    if (fgets(buf, sizeof(buf), f)) {
        /* "0,2" or "0-1" or "3" */
        char *p = buf;
        while (*p) {
            int a = (int)strtol(p, &p, 10), b = a;
            if (*p == '-') b = (int)strtol(p + 1, &p, 10);
            for (; a <= b && a >= 0; a++)
                if (a < (int)(8 * sizeof(unsigned long))) *mask |= 1UL << a;
            if (*p == ',') p++; else break;
        }
    }
    fclose(f);
    return 0;
}

static void cpu_topology_probe(void)
{
    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN), c, ncore = 0;
    int core_ids[32];
    if (ncpu < 1) ncpu = 1;
    if (ncpu > 32) ncpu = 32;
    for (c = 0; c < ncpu; c++) {
        char path[96];
        FILE *f;
        int id = -1, k, seen = 0;
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/core_id", c);
        f = fopen(path, "r");
        if (f) { if (fscanf(f, "%d", &id) != 1) id = -1; fclose(f); }
        if (id < 0) id = c;                 /* no topology info: assume distinct cores */
        for (k = 0; k < ncore; k++) if (core_ids[k] == id) { seen = 1; break; }
        if (!seen) core_ids[ncore++] = id;
    }
    g_cpu_logical = ncpu;
    g_cpu_cores   = ncore;
    g_cpu_threads = ncore ? ncpu / ncore : 1;
    fprintf(stderr, "screenremote: cpu topology %d logical, %d cores, %d thread(s)/core\n",
            g_cpu_logical, g_cpu_cores, g_cpu_threads);
}

static void pick_cpu_affinity(const char *when)
{
    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    unsigned long all, use = 0, ht = 0, excl = 0, cand;
    int rt_count[32], rt_best[32];   /* per CPU: number of RT tasks, best (lowest) priority number */
    int have_rtai = 0, c, min_count = 0, best_prio = 0x7fffffff;
    FILE *f;
    cpu_set_t set;

    if (ncpu <= 1) return;
    if (ncpu > 31) ncpu = 31;
    all = (1UL << ncpu) - 1;
    for (c = 0; c < ncpu; c++) { rt_count[c] = 0; rt_best[c] = 0x7fffffff; }

    if (g_cpu_affinity_cfg > 0) {
        use = (unsigned long)g_cpu_affinity_cfg & all;
        if (!use) use = all;
        goto apply;
    }

    f = fopen("/proc/rtai/scheduler", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            /* Task rows look like:
             *   "10         0           Yes  No  0x5    0:1   1      1    0     58b02240   0"
             * i.e. prio period fpu sig state CPU:mask ... - match that shape only.
             * RTAI: lower priority NUMBER = more important. */
            int prio, cpu, mask; long period; char fpu[8], sig[8]; unsigned st;
            if (sscanf(line, "%d %ld %7s %7s 0x%x %d:%d", &prio, &period, fpu, sig, &st, &cpu, &mask) == 7 &&
                (strcmp(fpu, "Yes") == 0 || strcmp(fpu, "No") == 0) &&
                cpu >= 0 && cpu < ncpu) {
                have_rtai = 1;
                rt_count[cpu]++;
                if (prio < rt_best[cpu]) rt_best[cpu] = prio;
                if (prio < best_prio) best_prio = prio;
            }
        }
        fclose(f);
    }
    for (c = 0; c < ncpu; c++) {
        unsigned long m;
        if (cpu_sibling_mask(c, &m) == 0 && (m & ~(1UL << c)))
            ht |= m;                                   /* CPUs that have an HT sibling */
    }

    if (have_rtai) {
        /* Exclude: every CPU hosting the most-important RT task, and every CPU
         * hosting more RT tasks than the minimum - on the Nautilus that is CPU0
         * (3 control tasks incl. prio 1) vs one prio-2 worker on each of 1/2/3;
         * on a Kronos it is whichever core the engine lives on. Then exclude
         * their HT siblings (shared execution units and L2). */
        min_count = 0x7fffffff;
        for (c = 0; c < ncpu; c++) if (rt_count[c] < min_count) min_count = rt_count[c];
        for (c = 0; c < ncpu; c++)
            if (rt_best[c] == best_prio || rt_count[c] > min_count)
                excl |= 1UL << c;
        for (c = 0; c < ncpu; c++) {
            unsigned long m;
            if ((excl & (1UL << c)) && cpu_sibling_mask(c, &m) == 0) excl |= m;
        }
        cand = all & ~excl;
        if (cand) {
            /* Deterministic single choice: the highest-numbered candidate (and
             * its HT siblings, which share its L2 anyway). One core, not the
             * whole candidate set, so we pollute exactly one L2. On the
             * Nautilus this is CPU3 - the core with the least Linux-side work
             * (/proc/stat) and the one that is NOT in CPU0's L2 pair. */
            for (c = ncpu - 1; c >= 0; c--)
                if (cand & (1UL << c)) {
                    unsigned long m = 0;
                    use = 1UL << c;
                    if (cpu_sibling_mask(c, &m) == 0) use |= (m & cand);
                    break;
                }
        }
    }
    if (!use)
        use = ht ? (0x3UL & all)            /* validated Kronos answer (core 0 = CPUs 0,1) */
                 : (1UL << (ncpu - 1));

apply:
    g_cpu_rt_mask = 0;
    for (c = 0; c < ncpu; c++) if (rt_count[c]) g_cpu_rt_mask |= 1UL << c;
    CPU_ZERO(&set);
    for (c = 0; c < ncpu; c++)
        if (use & (1UL << c)) CPU_SET(c, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        fprintf(stderr, "screenremote: sched_setaffinity(0x%lx) failed: %s\n", use, strerror(errno));
    } else {
        g_cpu_daemon_mask = use;
        fprintf(stderr, "screenremote: cpu affinity 0x%lx (%s; rtai=%s excluded=0x%lx ht=%s ncpu=%d",
                use, when, have_rtai ? "yes" : "no", excl, ht ? "yes" : "no", ncpu);
        if (have_rtai) {
            fprintf(stderr, "; rt tasks/best-prio per cpu:");
            for (c = 0; c < ncpu; c++)
                fprintf(stderr, " %d/%d", rt_count[c], rt_best[c] == 0x7fffffff ? -1 : rt_best[c]);
        }
        fprintf(stderr, ")\n");
    }
    if (setpriority(PRIO_PROCESS, 0, 10) != 0)
        fprintf(stderr, "screenremote: setpriority(10) failed: %s\n", strerror(errno));
}

/*  Main */
/* Guarantee file descriptors 0, 1 and 2 are open before this process opens
 * ANYTHING else.  This must run before the first open()/fopen()/socket() call.
 *
 * WHY THIS IS LOAD-BEARING ON A PRODUCTION BOARD:
 * A production Kronos has no terminal of any kind - no serial console broken
 * out, no keyboard/VT.  The daemon is started from the GRUB boot path as
 *     kernel -> init=/korg/kronos_init (PID 1)
 *            -> /korg/rw/kronosmods_init &
 *            -> pidof screenremote >/dev/null 2>&1 || .../screenremote &
 * and, unlike a debug build (which wraps the whole block in
 * `exec >> <debug_log> 2>&1`), a RELEASE build redirects nothing.  So this
 * process inherits whatever fds PID 1 got, and PID 1's fds 0/1/2 come from the
 * kernel's own `sys_open("/dev/console")` + two dups in kernel_init().  If no
 * console driver is registered - exactly the "no terminal at all" case - that
 * open FAILS and the kernel merely prints "Warning: unable to open an initial
 * console".  fds 0/1/2 are then CLOSED for PID 1 and everything it spawns.
 *
 * open() always returns the lowest free descriptor, so with 0/1/2 closed the
 * first three opens in main() (read_config(), read_pubid(), ...) would silently
 * BECOME stdin/stdout/stderr.  Every one of this file's 65 fprintf(stderr,...)
 * and 14 perror() calls would then write plain log text straight into whatever
 * landed on fd 2 - the framebuffer mapping, a client socket, or /proc/.nks4inject.
 * Corruption, not a missing log line.
 *
 * Parking /dev/null on any closed slot costs one syscall at startup and makes
 * the release build behave identically with and without a console.  Fallback to
 * a read-only directory fd if /dev/null isn't there yet (very early boot, before
 * /dev is populated): writes to it fail harmlessly with EBADF, which is exactly
 * the no-op we want out of stderr. */
static void ensure_std_fds(void)
{
    int fd;

    for (;;) {
        fd = open("/dev/null", O_RDWR);
        if (fd < 0)
            fd = open("/", O_RDONLY);   /* last resort - unwritable, harmless */
        if (fd < 0)
            return;                     /* nothing available; nothing we can do */
        if (fd > 2) {                   /* 0,1,2 were all already open - done */
            close(fd);
            return;
        }
        /* fd is 0, 1 or 2: that slot was closed. Leave it occupied and loop to
         * fill the next lowest free one. */
    }
}

int main(void)
{
    pid_t kmsg_pid = -1;
    /* MUST be first - before any open()/fopen()/socket() in this process. */
    ensure_std_fds();
    cpu_topology_probe();
    pick_cpu_affinity("startup");   /* keep our load off the RT cores - before any fork
                                     * so children inherit it; re-run at boot-gate clear */
    int stream_listen, ctrl_listen, disc_fd = -1, client_fd = -1;
    /* ctrl_fd and ctrl_lb* are file-scope globals (see top of file) */
    uint8_t client_mode = MODE_CHANGE, client_fps = FPS_MAX;
    time_t last_mirror_chk = 0, last_net_chk = 0, last_eva_chk = 0, last_boot_chk = 0;
    time_t last_nks4_chk = 0;          /* throttle deferred nks4_inject retry (1/s) */
    time_t nks4_retry_t0 = 0;          /* when deferred retry began - give-up anchor */
    time_t last_sm_pommi_chk = 0;      /* throttle deferred sm_pommi_addr autodetect retry (1/s) */
    time_t sm_pommi_retry_t0 = 0;      /* when that retry began - give-up anchor */
    time_t last_midi_respawn_chk = 0;  /* throttle midi_tcp helper respawn check */
    int midi_respawn_backoff_s = MIDI_RESPAWN_MIN_S;  /* grows while respawn keeps failing */
    time_t g_start_time = time(NULL);  /* for FBCURVE relative timestamps */
    int eva_ready_streak = 0;          /* consecutive EVA-UI-detected checks */
    int rebind_module_load = 0;        /* durable .boot guard covers rebind retries */
    struct timespec last_frame = {0, 0};
    struct timespec last_mirror = {0, 0};   /* frame-cadence throttle for do_mirror() */
    struct stream_handshake handshake = { .fd = -1 };
    ss_last_chg = time(NULL);

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, sig_exit);
    signal(SIGINT,  sig_exit);

    ctrl_pending_init();   /* all slots free - MUST run before the select loop */

    read_config();
    read_pubid();

    /* Ensure runtime directory exists (binary lives here, so it always should) */
    mkdir(SCREENREMOTE_DIR, 0755);

    /* Ensure the FTP-visible log folder exists and is owned by the Kronos user
     * BEFORE writing the .boot flag there - on an unrooted unit this is the only
     * way the user can delete .boot (over FTP) to re-enable MIDI after a failed
     * boot. */
    ensure_log_dir();

    /* Truncate access log on each boot to avoid filling /korg/rw over time */
    { FILE *lf = fopen(SCREENREMOTE_DIR "/access.log", "w"); if (lf) fclose(lf); }

    /* Boot-safety flag: write .boot at startup; delete it only after full successful
     * startup (listeners bound, OS confirmed operational).  If .boot already exists
     * on entry the previous boot did not complete cleanly - skip midi_bridge
     * so the unit can recover.  Lives in the FTP-visible log folder
     * (/korg/rw/HD/ScreenRemote/.boot) so the user can remove it over FTP - no
     * shell access needed on an unrooted Kronos - to re-enable MIDI next boot. */
    int boot_flag_found = 0, boot_marker_ready;
    {
        struct stat _bf;
        if (stat(BOOT_FLAG, &_bf) == 0) {
            boot_flag_found = 1;
            fprintf(stderr, "screenremote: .boot flag present from failed previous boot - "
                    "MIDI hooks disabled for safe recovery (remove %s to re-enable)\n",
                    BOOT_FLAG);
        }
        /* The marker MUST be durable on disk BEFORE any init_module() call: if a
         * module load freezes the RTAI box, the next boot has to see .boot to skip
         * the dangerous loads and self-recover.  open()+close() alone leaves it in
         * the page cache (ext3 commit interval up to seconds), so a hard freeze can
         * lose it -> permanent boot loop.  sync() forces it out now. */
        boot_marker_ready = write_boot_marker();
    }

    /* Kill-switch: if the folder /korg/rw/HD/_nomod exists, load NO kernel modules.
     * FTP reaches only /korg/rw/HD, so this folder can be created over FTP
     * (mkdir _nomod) + reboot to bring a unit up with no kernel hooks.  Required to
     * run a Korg OS update or the cleaner safely (bring the unit up with no kernel
     * modules at all), and to recover a wedged unit.  midi_bridge no longer patches
     * OA .text - its OA-unload notifier just releases its queue reader slot - so
     * the old "Preparing to Install" teardown freeze is gone; this kill-switch
     * remains as defense-in-depth.  Checked here because this daemon is what loads
     * the modules (init_module(2) from embedded buffers); a kernel-side FS check is
     * unreliable in init_module context on the RTAI kernel. */
    int load_mods = boot_marker_ready;
    if (!load_mods)
        fprintf(stderr, "screenremote: .boot marker was not made durable - "
                "not loading any kernel modules\n");
    {
        struct stat _ns;
        if (stat("/korg/rw/HD/_nomod", &_ns) == 0 && S_ISDIR(_ns.st_mode)) {
            load_mods = 0;
            fprintf(stderr, "screenremote: kill-switch /korg/rw/HD/_nomod present - "
                    "not loading any kernel modules (vkbd, midi_bridge)\n");
        }
    }

    /* Capture the kernel ring buffer across the risky init_module() window so a
     * freeze on a stock non-rooted unit still leaves retrievable evidence at
     * /korg/rw/HD/screenremote/boot_kmsg.log.  Started before any module load;
     * stopped once startup succeeds (see below). */
    if (load_mods && !boot_flag_found)
        kmsg_pid = start_kmsg_drainer();

    /* Extract and load virtual keyboard early so Eva discovers it before any client connects.
     * Use init_module(2) directly - system() needs /bin/sh which does not exist on non-rooted
     * Kronos units. Loading from the embedded buffer avoids any shell or external binary.
     *
     * Gated by !boot_flag_found: if the previous boot didn't complete cleanly we
     * load NO kernel modules at all this boot (not vkbd, not midi_bridge), so the
     * unit is guaranteed to reach a usable state.  Remove /korg/rw/screenremote/.boot
     * (or fix the cause) to re-enable module loading on the next boot. */
    if (load_mods && !boot_flag_found) {
        extract_ko(VKBD_KO, vkbd_ko, vkbd_ko_len);
        syscall(SYS_init_module, (void *)vkbd_ko, (unsigned long)vkbd_ko_len, "");

        for (int _vi = 0; _vi < 20 && vkbd_fd < 0; _vi++) {
            usleep(100000);
            vkbd_fd = open("/proc/.vkbd", O_WRONLY);
        }
        set_cloexec(vkbd_fd);

        /* Eva mode-state module: safe to load this early, unlike nks4_inject/
         * midi_bridge below it - it has no dependency on OA.ko being Live and
         * no dependency on Eva having started either. It resolves lazily on
         * every /proc/.eva_mode read (find_eva_mm() re-scans the process list
         * each time - see eva_mode.c), so loading it before Eva exists just
         * means early STATE/SYSINFO/MODE_DETAIL queries see EVA_RESOLVED=0
         * and fall back to pixel detection (get_mode_state()) until Eva comes
         * up - no retry/deferred-load plumbing needed here at all. */
        {
            extract_ko(EVA_MODE_KO, eva_mode_ko, eva_mode_ko_len);
            long _emret = syscall(SYS_init_module, (void *)eva_mode_ko,
                                   (unsigned long)eva_mode_ko_len, "");
            g_eva_mode_loaded = (_emret == 0 || errno == EEXIST);
            fprintf(stderr, "screenremote: eva_mode %s\n",
                    g_eva_mode_loaded ? "loaded" : "load failed - falling back to pixel mode detection");
            /* Loaded with sm_pommi_addr at its compiled-in default (params="" above) -
             * accurate only for whatever Eva build that default was calibrated
             * against. Arm the deferred autodetect retry (main loop) to correct it
             * live via sysfs the moment EVA_BINARY_PATH's ELF symbol table becomes
             * readable - see resolve_eva_sm_pommi_addr()'s own header comment. No
             * point arming it if the module itself didn't load. */
            g_sm_pommi_resolve_pending = g_eva_mode_loaded;
        }

        /* Front-panel injection module: safe to load this early too (see
         * try_load_nks4_inject()'s own comment for why it doesn't need to wait
         * for EVA like midi_bridge does) - BUTTON/TOUCH/WHEEL/SLIDER/KNOB/
         * VSLIDER are unavailable (ERR NKS4_NOT_LOADED) until it succeeds.
         *
         * On a non-rooted Kronos OA.ko is loaded after screenremote starts, so
         * this early attempt frequently finds OA not-yet-Live.  We poll only
         * briefly (NKS4_EARLY_WAIT_DS) and, on a not-Live result, arm a deferred
         * retry in the main loop rather than disabling injection for the whole
         * boot the way the old fixed 5 s wait did.  On a rooted unit OA is
         * already Live, so this succeeds on the first poll and nothing defers. */
        {
            int _nks4_early = try_load_nks4_inject(NKS4_EARLY_WAIT_DS);
            if (_nks4_early == 0) {
                g_nks4_load_pending = 1;
                fprintf(stderr, "screenremote: OA not Live yet at early nks4_inject "
                        "load - will retry from main loop\n");
            } else if (_nks4_early < 0) {
                nks4_give_up("permanent load failure at early boot");
            }
        }
    }

    /* MIDI injection module: DEFERRED, not loaded here.
     *
     * midi_bridge taps OA's transmit queues (AllocReader) and reads the in-port
     * objects at load time.  Doing that while EVA is still "initializing user
     * interface" - i.e. mid-init of the USB codec whose queues midi_bridge taps -
     * wedges EVA (observed brick: EVA blocks and never reaches the UI, even with
     * MIDI injection fully gated, so the load itself is the hazard, not injection).
     *
     * So we only flag it here and let the main loop load it once EVA has drawn its
     * UI (framebuffer no longer mostly-black - see load_midi_bridge / EVA-ready
     * latch).  vkbd above is safe to load now: it registers a uinput device and
     * never touches OA.  OA-Live is implied by EVA having drawn its UI, so no
     * separate wait_for_oa_live is needed on this path. */
    if (access(FBCURVE_FLAG, F_OK) == 0) {
        g_fbcurve_cal = 1;
        FILE *cf = fopen(FBCURVE_LOG, "w");  /* fresh log per boot */
        if (cf) fclose(cf);
        fprintf(stderr, "screenremote: FBCURVE calibration mode - logging "
                "framebuffer curve, midi_bridge will NOT load\n");
    } else if (load_mods && !boot_flag_found) {
        g_midi_load_pending = 1;
    }

    /* On the non-rooted boot path, screenremote starts before /sbin/init via the
     * init=/korg/kronos_init GRUB hook, so OmapVideoModule.ko (which creates /dev/fb1)
     * may not be loaded yet.  Poll until the device node appears (up to 30 s). */
    {
        int _probe, _fi;
        for (_fi = 0; _fi < 300; _fi++) {
            /* Honor a shutdown request during this up-to-30 s wait - otherwise a
             * SIGTERM early in boot is ignored until /dev/fb1 appears. */
            if (g_exit) { graceful_shutdown(kmsg_pid); return 0; }
            _probe = open(FB_SRC, O_RDONLY);
            if (_probe >= 0) { close(_probe); break; }
            usleep(100000);
        }
    }
    if (fb1_open() < 0) { graceful_shutdown(kmsg_pid); return 1; }
    detect_device_model();

    /* Nautilus touch constants - both axes, each measured on real hardware. See
     * NAUTILUS_TOUCH_X_RANGE / NAUTILUS_TOUCH_Y_RANGE for the calibrations these
     * came from. Each value is applied only if the operator hasn't set it in
     * screenremote.cfg, so a per-unit override always wins. */
    if (fb1_native_bpp == 16) {
        int xr = g_touch_x_range, xo = g_touch_x_offset;
        int yr = g_touch_y_range, yo = g_touch_y_offset;

        if (!g_touch_x_range_from_config)  g_touch_x_range  = NAUTILUS_TOUCH_X_RANGE;
        if (!g_touch_x_offset_from_config) g_touch_x_offset = NAUTILUS_TOUCH_X_OFFSET;
        if (!g_touch_y_range_from_config)  g_touch_y_range  = NAUTILUS_TOUCH_Y_RANGE;
        if (!g_touch_y_offset_from_config) g_touch_y_offset = NAUTILUS_TOUCH_Y_OFFSET;

        fprintf(stderr, "screenremote: Nautilus touch calibration: "
                "x_range %d -> %d%s, x_offset %d -> %d%s, "
                "y_range %d -> %d%s, y_offset %d -> %d%s\n",
                xr, g_touch_x_range,
                g_touch_x_range_from_config  ? " (kept: set in config)" : "",
                xo, g_touch_x_offset,
                g_touch_x_offset_from_config ? " (kept: set in config)" : "",
                yr, g_touch_y_range,
                g_touch_y_range_from_config  ? " (kept: set in config)" : "",
                yo, g_touch_y_offset,
                g_touch_y_offset_from_config ? " (kept: set in config)" : "");
    }

    load_boot_splash();   /* optional - missing/invalid file just leaves compositing off */

    shadow = malloc(frame_bytes);
    if (!shadow) { perror("malloc shadow"); graceful_shutdown(kmsg_pid); return 1; }
    staging = malloc(frame_bytes);
    if (!staging) { perror("malloc staging"); graceful_shutdown(kmsg_pid); return 1; }
    rle_buf = malloc(frame_bytes * 2);
    if (!rle_buf) { perror("malloc rle_buf"); graceful_shutdown(kmsg_pid); return 1; }
    if (v3_init() < 0) { graceful_shutdown(kmsg_pid); return 1; }

    check_mirror_flag();

    /* Wait for usable network.  This wait is unbounded (a unit with no link can
     * sit here indefinitely), so it MUST honor a shutdown request - otherwise
     * SIGTERM can't stop the daemon until the network comes up. */
    int network_wait_logged = 0;
    while (!network_ok()) {
        if (g_exit) { graceful_shutdown(kmsg_pid); return 0; }
        if (!network_wait_logged) {
            fprintf(stderr, "screenremote: waiting for network...\n");
            network_wait_logged = 1;
        }
        check_mirror_flag();
        sleep(5);
    }

    {
        uint32_t lan_ip = find_lan_ip();
        stream_listen = make_listen(g_stream_port, lan_ip);
        ctrl_listen   = make_listen(g_ctrl_port,   lan_ip);
        if (stream_listen < 0 || ctrl_listen < 0) {
            fprintf(stderr, "screenremote: failed to bind stream=%d ctrl=%d - change ports in %s\n",
                    g_stream_port, g_ctrl_port, CFG_PATH);
            graceful_shutdown(kmsg_pid);
            return 1;
        }
        g_bound_ip = lan_ip;
        if (lan_ip != INADDR_ANY) {
            struct in_addr ia; ia.s_addr = lan_ip;
            fprintf(stderr, "screenremote: bound to %s\n", inet_ntoa(ia));
        }
        if (load_mods && !boot_flag_found && !g_nks4_loaded) {
            g_nks4_load_pending = 1;
            nks4_retry_t0 = 0;
            rebind_module_load = 1;
            fprintf(stderr, "screenremote: network ready - retrying unavailable nks4_inject\n");
        }
    }
    disc_fd = make_udp_disc();
    fprintf(stderr, "screenremote: listening on %d (stream) %d (ctrl) %d (discovery)\n",
            g_stream_port, g_ctrl_port, DISC_PORT);

    /* Startup complete: framebuffer open, network up, listeners bound.
     * OS is fully operational - clear the boot flag so the next boot
     * knows this one succeeded and loads MIDI normally.
     *
     * EXCEPT: retain it until every deferred kernel-module load has reached
     * its terminal state. This covers MIDI and an NKS4 retry independently,
     * including calibration mode where MIDI is intentionally never pending. */
    if (boot_marker_ready && !g_midi_load_pending && !g_nks4_load_pending)
        unlink(BOOT_FLAG);

    /* Startup survived the module-load window: take a final ring-buffer snapshot
     * (captures the successful "hooked 0x..."/"ready" lines) and stop the drainer
     * so boot_kmsg.log reflects the boot window, not runtime churn. */
    if (kmsg_pid > 0) {
        kill(kmsg_pid, SIGTERM);
        waitpid(kmsg_pid, NULL, 0);
        kmsg_pid = -1;
        dump_kmsg();
    }

    for (;;) {
        fd_set rfds;
        struct timeval tv;
        time_t now = time(NULL);
        int maxfd, r, client_just_connected = 0;

        if (g_exit) break;
        midi_publish_owner();

        /* No per-tick refresh of the Nautilus 8-bit shadow here: every reader
         * of fb1_map pulls its own through fb1_shadow_sync(). */

        /* lit_state() may trust g_lit_dirty only while a change-mode v3
         * client has a valid shadow, i.e. every screen change is diffed. */
        g_lit_tracked = client_fd >= 0 && client_ver >= 3 &&
                        client_mode == MODE_CHANGE && v3_shadow_valid;

        if (handshake.fd >= 0) {
            struct timespec hs_now;
            clock_gettime(CLOCK_MONOTONIC, &hs_now);
            if (hs_now.tv_sec > handshake.deadline.tv_sec ||
                    (hs_now.tv_sec == handshake.deadline.tv_sec &&
                     hs_now.tv_nsec >= handshake.deadline.tv_nsec))
                stream_handshake_close(&handshake,
                        handshake.need ? "credential read error" : "incomplete hello");
        }

        /* Land any rate-limited CC whose hold interval elapsed.  cc_pending stays
         * set while a controller's final value is still held, so we shorten the
         * select() timeout below to deliver it promptly. */
        int cc_pending = cc_flush();

        /* Advance any deferred TEMPO/DAMPER ramp by at most one step.  Same
         * shape as cc_flush() above: the work is paced by the main loop rather
         * than by sleeping inside the command handler. */
        int ramp_pending = nks4_analog_ramp_pump();

        btn_held_pump();

        /* Boot-state gate - see update_boot_state()'s block comment. Throttled
         * to 1/s (plenty for its 600ms debounce window - the streak clock is
         * wall-clock-driven via clock_gettime(), not tied to poll cadence) and
         * self-disables once latched (g_boot_active goes 0 and this whole
         * block stops firing). */
        if (g_boot_active && due(&last_boot_chk, now, 1)) {
            update_boot_state();
        }

        /* Periodic mirror flag check */
        if (due(&last_mirror_chk, now, 1)) {
            check_mirror_flag();

            /* Stuck-chord watchdog: overlapping TOUCH_DOWNs and PADMAP_OFF
             * already release a held pad by hand, but a client that simply
             * disconnects mid-hold with no further command has nothing to
             * trigger either path - force it after PADCHORD_MAX_HOLD_S. */
            if (g_active_pad != -1) {
                struct timespec pnow;
                clock_gettime(CLOCK_MONOTONIC, &pnow);
                if (pnow.tv_sec - g_chord_down_time.tv_sec >= PADCHORD_MAX_HOLD_S) {
                    fprintf(stderr, "screenremote: pad %d held past %ds with no "
                            "release - forcing note-off\n", g_active_pad,
                            PADCHORD_MAX_HOLD_S);
                    send_padchord(g_active_pad, 0);
                    g_active_pad = -1;
                }
            }
        }

        /* Deferred midi_bridge load: hold the load until EVA has finished the
         * ~67 s "initializing user interface" window (its tap wedges EVA if it
         * fires mid codec-init).  EVA-done is signalled by the framebuffer both
         * brightening AND gaining colors; require both for EVA_UI_READY_CHECKS
         * consecutive seconds.  One-shot: cleared after the first load attempt.
         * Runs regardless of client connections.  In calibration mode we only
         * log the curve and never load (a brick-safe reboot for tuning). */
        if (g_fbcurve_cal && due(&last_eva_chk, now, 1)) {
            int pct = 0, dist = 0;
            fb_metrics(&pct, &dist);
            FILE *cf = fopen(FBCURVE_LOG, "a");
            if (cf) {
                fprintf(cf, "t=%ld nonblack=%d distinct=%d\n",
                        (long)(now - g_start_time), pct, dist);
                fclose(cf);
            }
        } else if (g_midi_load_pending && !g_midi_loaded && due(&last_eva_chk, now, 1)) {
            int pct = 0, dist = 0;
            fb_metrics(&pct, &dist);
            if (pct >= EVA_UI_NONBLACK_PCT && dist >= EVA_UI_DISTINCT_MIN) {
                if (++eva_ready_streak >= EVA_UI_READY_CHECKS) {
                    fprintf(stderr, "screenremote: EVA UI up (nonblack=%d distinct=%d) "
                                    "- loading midi_bridge\n", pct, dist);
                    load_midi_bridge();
                    g_midi_load_pending = 0;
                    if (!g_nks4_load_pending) {
                        unlink(BOOT_FLAG);   /* deferred from startup - see the comment there */
                        rebind_module_load = 0;
                    }
                }
            } else {
                eva_ready_streak = 0;
            }
        }

        /* Deferred nks4_inject retry - its OWN block, deliberately not folded
         * into the FBCURVE/midi else-if chain above (that chain would starve it
         * in calibration mode or while a midi load is pending).  On non-rooted
         * units OA.ko becomes Live after the early attempt, so keep retrying
         * with a cheap ~100 ms OA-Live probe once a second until it loads or we
         * give up gracefully.  The give-up clock (NKS4_LOAD_DEADLINE_S) is
         * anchored to the FIRST retry here, NOT to boot: the network wait before
         * this loop is unbounded, so a boot-anchored deadline could expire
         * before we ever retry against a live OA - the exact failure we're
         * fixing.  g_nks4_load_pending is only ever set inside the brick-safe
         * load_mods && !boot_flag_found guard, so this inherits that gating. */
        if (g_nks4_load_pending && !g_nks4_loaded && due(&last_nks4_chk, now, 1)) {
            if (nks4_retry_t0 == 0)
                nks4_retry_t0 = now;
            int st = try_load_nks4_inject(1);   /* quick probe: ~100 ms if not Live */
            if (st == 1) {
                fprintf(stderr, "screenremote: nks4_inject loaded on retry "
                        "(%lds after retries began)\n", (long)(now - nks4_retry_t0));
                g_nks4_load_pending = 0;
                nks4_recovered();
            } else if (st < 0) {
                g_nks4_load_pending = 0;   /* permanent failure - already logged the cause */
                nks4_give_up("permanent load failure on retry");
            } else if (now - nks4_retry_t0 >= NKS4_LOAD_DEADLINE_S) {
                fprintf(stderr, "screenremote: OA never went Live within %ds of "
                        "retrying - front-panel injection disabled\n",
                        NKS4_LOAD_DEADLINE_S);
                g_nks4_load_pending = 0;   /* give up gracefully */
                nks4_give_up("OA never went Live within the retry deadline");
            }
            if (!g_nks4_load_pending && !g_midi_load_pending) {
                unlink(BOOT_FLAG);
                rebind_module_load = 0;
            }
        }

        /* mode_page_hook.ko: Nautilus only - see g_mode_page_hook_loaded's
         * own comment for why. Checked every tick; fires at most once
         * (g_mode_page_hook_attempted latches, whether or not it succeeds). Placed in the main loop rather
         * than at either try_load_nks4_inject() call site because
         * detect_device_model() (which sets g_model_family) is a one-time
         * synchronous call in main() before the loop starts, so every loop
         * iteration is guaranteed to see it populated regardless of when
         * nks4_inject itself finished loading. */
        if (g_nks4_loaded && !g_mode_page_hook_attempted &&
            strcmp(g_model_family, "NAUTILUS") == 0)
            try_load_mode_page_hook();

        /* Deferred sm_pommi_addr autodetect retry - own block, same shape as
         * nks4_inject's above (own throttle/give-up-anchor vars, doesn't share
         * last_eva_chk with the FBCURVE/midi chain so it can't be starved by
         * either). EVA_BINARY_PATH lives inside the Eva.img cryptoloop mount,
         * which may not exist yet this early - keep probing once/sec until it
         * does or we give up and just keep eva_mode.ko's compiled-in default
         * (unchanged behavior from before this existed - never worse than
         * today). See resolve_eva_sm_pommi_addr()'s own header comment for
         * why this is possible at all (the shipped Eva binary isn't
         * stripped) and write_eva_sm_pommi_addr() for how the correction is
         * applied without a module reload.
         *
         * Two things this deliberately does NOT do, both fixed after the
         * first live deploy of this feature:
         *
         *   1. Does NOT give up on the first write failure. A resolved-but-
         *      unwritten address (e.g. /sys not mounted yet at that exact
         *      moment) used to permanently clear g_sm_pommi_resolve_pending
         *      even though the very next second's retry might succeed -
         *      only a successful WRITE clears it now; a resolve success
         *      with a write failure just retries again next second, same as
         *      any other kind of failure.
         *
         *   2. Does NOT anchor the give-up deadline to when this loop first
         *      started (which is very early - right after eva_mode.ko
         *      loads, well before Eva.img's cryptoloop mount can possibly
         *      exist). sm_pommi_retry_t0 is now set the first time a probe
         *      gets PAST "the file doesn't exist yet" - i.e. the clock only
         *      starts once there's actually something to fail at, so a slow
         *      but otherwise-working mount can't eat into the window this
         *      loop gets to actually resolve/write once the file exists. */
        if (g_sm_pommi_resolve_pending && due(&last_sm_pommi_chk, now, 1)) {
            unsigned long addr = 0;
            int resolved = resolve_eva_sm_pommi_addr(&addr);   /* sets g_sm_pommi_status internally */
            int file_seen = strcmp(g_sm_pommi_status, "not_mounted_yet") != 0;

            if (resolved) {
                char wreason[sizeof(g_sm_pommi_status)];
                if (write_eva_sm_pommi_addr(addr, wreason, sizeof(wreason))) {
                    fprintf(stderr, "screenremote: sm_pommi_addr autodetected as 0x%lx "
                            "(%lds after first seeing %s) - eva_mode.ko updated live, verified via readback\n",
                            addr, (long)(sm_pommi_retry_t0 ? now - sm_pommi_retry_t0 : 0), EVA_BINARY_PATH);
                    g_sm_pommi_resolve_pending = 0;   /* only a VERIFIED write ends the retry loop */
                } else {
                    snprintf(g_sm_pommi_status, sizeof(g_sm_pommi_status), "write_failed:%s", wreason);
                    fprintf(stderr, "screenremote: sm_pommi_addr autodetected as 0x%lx "
                            "but applying it to eva_mode.ko failed (%s) - will retry\n", addr, wreason);
                }
            }

            if (g_sm_pommi_resolve_pending) {   /* still pending after the above - not resolved, or resolved but not yet written */
                if (file_seen && sm_pommi_retry_t0 == 0)
                    sm_pommi_retry_t0 = now;
                if (sm_pommi_retry_t0 != 0 && now - sm_pommi_retry_t0 >= SM_POMMI_RESOLVE_DEADLINE_S) {
                    /* Preserve the LAST attempt's actual failure reason
                     * (already sitting in g_sm_pommi_status) instead of
                     * clobbering it with a bare "gave_up" - a first deploy
                     * of this same diagnostic did exactly that and threw
                     * away the one piece of information this whole field
                     * exists to capture. snprintf() can't safely read and
                     * write the same buffer, hence the copy. */
                    char last_reason[sizeof(g_sm_pommi_status)];
                    snprintf(last_reason, sizeof(last_reason), "%s", g_sm_pommi_status);
                    snprintf(g_sm_pommi_status, sizeof(g_sm_pommi_status), "gave_up:%s", last_reason);
                    fprintf(stderr, "screenremote: sm_pommi_addr autodetect gave up %ds after first "
                            "seeing %s (last reason: %s) - keeping eva_mode.ko's compiled-in default\n",
                            SM_POMMI_RESOLVE_DEADLINE_S, EVA_BINARY_PATH, last_reason);
                    g_sm_pommi_resolve_pending = 0;   /* give up gracefully */
                }
            }
        }

        /* midi_tcp helper respawn: if the capture subprocess died (crash or
         * kill), MIDI injection still works but capture/SYSEX don't - bring
         * the helper back rather than leaving capture down until a daemon
         * restart.  start_midi_capture() is a no-op while the helper is alive
         * AND connected.
         *
         * Only ONE connect attempt per pass (200 ms of blocked main loop, not
         * 1 s): if the fork succeeded but the connect lost the race, the next
         * pass skips the fork entirely (midi_cap_pid > 0) and just retries the
         * connect, so a slow exec still gets picked up - it just costs a
         * backoff interval instead of stalling the loop here.  See
         * MIDI_RESPAWN_MIN_S/MAX_S for why the interval has to grow. */
        if (g_midi_loaded && midi_cap_fd < 0 &&
                due(&last_midi_respawn_chk, now, midi_respawn_backoff_s)) {
            start_midi_capture(1);
            if (midi_cap_fd >= 0) {
                midi_respawn_backoff_s = MIDI_RESPAWN_MIN_S;   /* recovered - re-arm fast retries */
            } else if (midi_respawn_backoff_s < MIDI_RESPAWN_MAX_S) {
                midi_respawn_backoff_s *= 3;
                if (midi_respawn_backoff_s > MIDI_RESPAWN_MAX_S)
                    midi_respawn_backoff_s = MIDI_RESPAWN_MAX_S;
            }
        }

        /* Periodic network check - re-bind if IP changed (DHCP, link down/up) */
        if (due(&last_net_chk, now, 10)) {
            uint32_t cur_ip = find_lan_ip();
            if (cur_ip != g_bound_ip) {
                if (client_fd >= 0) { close(client_fd); client_fd = -1; }
                if (handshake.fd >= 0) stream_handshake_close(&handshake, "incomplete hello");
                ctrl_fd_close();
                shadow_valid      = 0;
                set_control_owner(0);
                g_si_prev_valid   = 0;

                if (stream_listen >= 0) { close(stream_listen); stream_listen = -1; }
                if (ctrl_listen   >= 0) { close(ctrl_listen);   ctrl_listen   = -1; }

                if (cur_ip == INADDR_ANY) {
                    g_bound_ip = INADDR_ANY;
                    fprintf(stderr, "screenremote: network down, listeners closed\n");
                } else {
                    struct in_addr dbg;
                    dbg.s_addr = cur_ip;
                    fprintf(stderr, "screenremote: IP changed -> %s, rebinding\n",
                            inet_ntoa(dbg));
                    stream_listen = make_listen(g_stream_port, cur_ip);
                    ctrl_listen   = make_listen(g_ctrl_port,   cur_ip);
                    if (stream_listen >= 0 && ctrl_listen >= 0) {
                        g_bound_ip = cur_ip;
                        fprintf(stderr, "screenremote: rebound to %s\n", inet_ntoa(dbg));
                        if (!rebind_module_load && load_mods && !boot_flag_found &&
                            (!g_nks4_loaded || (!g_fbcurve_cal && !g_midi_loaded))) {
                            if (write_boot_marker()) {
                                rebind_module_load = 1;
                                if (!g_nks4_loaded) {
                                    g_nks4_load_pending = 1;
                                    nks4_retry_t0 = 0;
                                }
                                if (!g_fbcurve_cal && !g_midi_loaded) {
                                    g_midi_load_pending = 1;
                                    eva_ready_streak = 0;
                                }
                                fprintf(stderr, "screenremote: retrying unavailable kernel modules after IP rebind\n");
                            } else {
                                fprintf(stderr, "screenremote: rebind marker not durable - "
                                        "module retries skipped\n");
                            }
                        }
                    } else {
                        if (stream_listen >= 0) { close(stream_listen); stream_listen = -1; }
                        if (ctrl_listen   >= 0) { close(ctrl_listen);   ctrl_listen   = -1; }
                        g_bound_ip = INADDR_ANY;
                        fprintf(stderr, "screenremote: rebind failed, retry next tick\n");
                    }
                }
            }
        }

        /* Mirror update (screensaver blanks fb0 after idle timeout) */
        if (mirror_on) {
            if (g_ss_timeout > 0 && due(&last_ss_chk, now, SS_CHECK_S)) {
                uint8_t cur[SS_SAMPLE_N];
                ss_sample(cur);
                if (!ss_prev_valid || memcmp(cur, ss_prev, SS_SAMPLE_N) != 0) {
                    ss_last_chg = now;
                    ss_active   = 0;
                    memcpy(ss_prev, cur, SS_SAMPLE_N);
                    ss_prev_valid = 1;
                }
            }
            if (g_ss_timeout > 0 && (now - ss_last_chg) >= g_ss_timeout) {
                if (!ss_active && fb0_map) {
                    memset(fb0_map, 0, fb0_stride * fb_h);
                    /* fb0 was just painted black behind do_mirror()'s back.  If
                     * the shadow stayed "valid", every row would compare equal
                     * on wake and the VGA output would stay black until
                     * something on screen happened to change - a bug that only
                     * appears after g_ss_timeout has elapsed. */
                    mirror_shadow_valid = 0;
                    ss_active = 1;
                }
            } else {
                struct timespec mnow;
                long mel;
                ss_active = 0;
                /* Throttle to the frame cadence.  This used to run once per
                 * main-loop iteration with no rate limit and no dirty check.
                 * The loop deliberately free-runs (tv=0) whenever frame work
                 * overruns its budget, and a held CC shortens the timeout to
                 * CC_MIN_INTERVAL_MS (7 ms) - so the mirror could fire far
                 * faster than any display could use.  Measured cost of the
                 * unthrottled, always-copy version: +6.8 CPU points on a
                 * static screen (see do_mirror's header). */
                clock_gettime(CLOCK_MONOTONIC, &mnow);
                mel = (mnow.tv_sec  - last_mirror.tv_sec)  * 1000000000L
                    + (mnow.tv_nsec - last_mirror.tv_nsec);
                if (mel >= frame_interval_ns(client_fps)) {
                    do_mirror();
                    last_mirror = mnow;
                }
            }
        }

        /* v3 pull request deferred by the byte-rate cap - retry each tick. */
        if (client_fd >= 0 && client_ver == 0x03 && v3_pull_pending) {
            int r = v3_update(client_fd, v3_pull_pending == 0xFF, v3_pull_pending == 0xFE);
            if (r < 0) {
                close(client_fd); client_fd = -1; v3_pull_pending = 0;
                set_control_owner(0);
            } else if (r == 1) {
                v3_pull_pending = 0;
            }
        }

        /* Change-driven frame send */
        if (client_fd >= 0 && client_mode == MODE_CHANGE) {
            struct timespec ts;
            long frame_ns = diff_interval_ns(client_fps);   /* backs off on a static screen */
            clock_gettime(CLOCK_MONOTONIC, &ts);
            long elapsed = (ts.tv_sec  - last_frame.tv_sec)  * 1000000000L
                         + (ts.tv_nsec - last_frame.tv_nsec);
            if (elapsed >= frame_ns) {
                last_frame = ts;
                /* Count this diff as unchanged up front; whichever path below
                 * finds a change puts the counter back to 0. */
                if (g_diff_idle < DIFF_IDLE_AFTER) g_diff_idle++;

                if (client_ver == 0x03) {
                    /* Native stream: one rect per tick, byte-rate capped. A
                     * deferral (0) leaves the change pending for the next tick. */
                    if (v3_update(client_fd, 0, 0) < 0) {
                        close(client_fd); client_fd = -1; v3_shadow_valid = 0;
                        set_control_owner(0);
                    }
                } else if (shadow_valid && !g_boot_active && fb_w <= BOOT_BAR_MAX_FB_W) {
                    /* Steady state: diff row by row, touch only what changed
                     * (see capture_dirty_rows()). */
                    uint32_t first_row, row_count;
                    if (capture_dirty_rows(&first_row, &row_count)) {
                        int send_ok = row_count >= fb_h
                            ? send_frame_buf(client_fd, staging) == 0
                            : send_dirty_rect(client_fd, first_row, row_count) == 0;
                        g_diff_idle = 0;
                        if (!send_ok) {
                            close(client_fd); client_fd = -1; shadow_valid = 0;
                            set_control_owner(0);
                        } else {
                            /* Only the dirty span was sent: fold it into shadow. */
                            memcpy(shadow  + (size_t)first_row * fb_w,
                                   staging + (size_t)first_row * fb_w,
                                   (size_t)row_count * fb_w);
                        }
                    }
                } else if (capture_to_staging()) {
                    /* No frame sent yet, or boot compositing active: whole-frame path. */
                    int send_ok;
                    g_diff_idle = 0;
                    if (!shadow_valid) {
                        send_ok = send_frame_buf(client_fd, staging) == 0;
                    } else {
                        uint32_t first_row, row_count;
                        find_dirty_rows(&first_row, &row_count);
                        if (row_count == 0 || row_count >= fb_h) {
                            send_ok = send_frame_buf(client_fd, staging) == 0;
                        } else {
                            send_ok = send_dirty_rect(client_fd, first_row, row_count) == 0;
                        }
                    }
                    if (!send_ok) {
                        close(client_fd); client_fd = -1; shadow_valid = 0;
                        set_control_owner(0);
                    } else {
                        /* Swap staging -> shadow: shadow now holds the sent frame. */
                        uint8_t *tmp = shadow; shadow = staging; staging = tmp;
                        shadow_valid = 1;
                    }
                }
            }
        }

        /* Build select set - listeners may be -1 during rebind */
        FD_ZERO(&rfds);
        maxfd = -1;
        if (handshake.fd < 0 && stream_listen >= 0) {
            FD_SET(stream_listen, &rfds);
            if (stream_listen > maxfd) maxfd = stream_listen;
        }
        /* Only advertise the ctrl listener while there is somewhere to park the
         * result.  Accepting with every slot full would mean closing the
         * connection immediately and leaving the listener readable, which spins
         * this loop at 100% CPU - the same reason the stream listener above is
         * gated on handshake.fd < 0. */
        if (ctrl_listen >= 0 && ctrl_pending_have_free_slot()) {
            FD_SET(ctrl_listen, &rfds);
            if (ctrl_listen > maxfd) maxfd = ctrl_listen;
        }
        {
            int i;
            for (i = 0; i < CTRL_PEND_MAX; i++) {
                if (g_ctrl_pend[i].fd < 0) continue;
                FD_SET(g_ctrl_pend[i].fd, &rfds);
                if (g_ctrl_pend[i].fd > maxfd) maxfd = g_ctrl_pend[i].fd;
            }
        }
        if (disc_fd >= 0) {
            FD_SET(disc_fd, &rfds);
            if (disc_fd > maxfd) maxfd = disc_fd;
        }
        if (client_fd >= 0 && client_mode == MODE_PULL) {
            FD_SET(client_fd, &rfds);
            if (client_fd > maxfd) maxfd = client_fd;
        }
        if (ctrl_fd >= 0) {
            FD_SET(ctrl_fd, &rfds);
            if (ctrl_fd > maxfd) maxfd = ctrl_fd;
        }
        if (midi_cap_fd >= 0) {
            FD_SET(midi_cap_fd, &rfds);
            if (midi_cap_fd > maxfd) maxfd = midi_cap_fd;
        }
        if (handshake.fd >= 0) {
            FD_SET(handshake.fd, &rfds);
            if (handshake.fd > maxfd) maxfd = handshake.fd;
        }

        /* Adaptive timeout: wait only until the next frame is due.
         * If we're already behind (frame work exceeded the budget),
         * use tv=0 so select returns immediately instead of adding
         * an extra 1/fps delay on top of every slow frame. */
        if ((client_fd >= 0 && client_mode == MODE_CHANGE) || mirror_on) {
            long us;
            if (client_fd >= 0 && client_mode == MODE_CHANGE) {
                struct timespec ts_now;
                clock_gettime(CLOCK_MONOTONIC, &ts_now);
                long ns_since  = (ts_now.tv_sec  - last_frame.tv_sec)  * 1000000000L
                               + (ts_now.tv_nsec - last_frame.tv_nsec);
                long ns_remain = diff_interval_ns(client_fps) - ns_since;
                us = ns_remain > 0 ? ns_remain / 1000 : 0;
                /* The VGA mirror keeps its own frame cadence while the diff is
                 * backed off. */
                if (mirror_on && us > frame_interval_ns(client_fps) / 1000)
                    us = frame_interval_ns(client_fps) / 1000;
            } else {
                us = frame_interval_ns(client_fps) / 1000;
            }
            tv.tv_sec  = 0;
            tv.tv_usec = us;
        } else {
            tv.tv_sec  = 1;
            tv.tv_usec = 0;
        }

        /* A held CC must land within the throttle interval even when the screen
         * is idle (MODE_PULL parks select() for up to 1 s). */
        if (cc_pending)
            tv_clamp_us(&tv, CC_MIN_INTERVAL_MS * 1000L);
        /* A ramp step must land on time even when nothing else is happening,
         * otherwise select() parks for up to 1 s and the ramp crawls. */
        if (ramp_pending)
            tv_clamp_us(&tv, RAMP_STEP_MS * 1000L);
        if (handshake.fd >= 0) {
            struct timespec hs_now;
            long remaining_us;
            clock_gettime(CLOCK_MONOTONIC, &hs_now);
            remaining_us = (handshake.deadline.tv_sec - hs_now.tv_sec) * 1000000L +
                           (handshake.deadline.tv_nsec - hs_now.tv_nsec) / 1000L;
            if (remaining_us < 0) remaining_us = 0;
            tv_clamp_us(&tv, remaining_us);
        }

        /* A parked ctrl connection must be able to hit its deadline even when
         * nothing else is due - otherwise MODE_PULL parks select() for a full
         * second and a half-open connection outlives CTRL_PEND_DEADLINE_S. */
        {
            struct timespec cnow;
            long min_rem = tv.tv_sec * 1000000L + tv.tv_usec;
            int i, any = 0;
            clock_gettime(CLOCK_MONOTONIC, &cnow);
            for (i = 0; i < CTRL_PEND_MAX; i++) {
                long rem;
                if (g_ctrl_pend[i].fd < 0) continue;
                any = 1;
                rem = (g_ctrl_pend[i].deadline.tv_sec  - cnow.tv_sec)  * 1000000L
                    + (g_ctrl_pend[i].deadline.tv_nsec - cnow.tv_nsec) / 1000L;
                if (rem < 0) rem = 0;
                if (rem < min_rem) min_rem = rem;
            }
            if (any)
                tv_clamp_us(&tv, min_rem);
        }

        if (maxfd < 0) { usleep(500000); continue; }
        r = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (r < 0) {
            /* EINTR is routine (SIGTERM/SIGINT land here) - just re-loop.
             * Anything else is not: select() failing persistently (a stale fd
             * in the set -> EBADF, a bad nfds/timeout -> EINVAL) would spin
             * this loop at 100 % CPU with nothing in the log to say why, which
             * on a fanless synth presents as "it got hot and went sluggish".
             * No such path is reachable today (the fd set is rebuilt from
             * scratch every iteration) - this is here so it stays that way. */
            if (errno != EINTR) {
                perror("screenremote: select");
                usleep(100000);
            }
            continue;
        }

        /* Drain midi_tcp output every iteration: collects SysEx responses
         * when a capture is pending, discards other MIDI bytes otherwise.
         * Always non-blocking (MSG_DONTWAIT inside sysex_poll). */
        sysex_poll(midi_cap_fd >= 0 && FD_ISSET(midi_cap_fd, &rfds));

        if (handshake.fd >= 0 && FD_ISSET(handshake.fd, &rfds)) {
            if (stream_handshake_read(&handshake) > 0) {
                int new_fd = handshake.fd;
                if (do_handshake(new_fd, &client_mode, &client_fps, &client_ver, &handshake.peer,
                                 handshake.hello) < 0) {
                    close(new_fd);
                } else {
                    /* Deliberately NOT restoring the pre-handshake flags: the
                     * stream socket stays O_NONBLOCK for the whole session.
                     * Restoring them put it back into blocking mode with
                     * SO_SNDTIMEO=5 s, which made write_all()'s stall budget
                     * unreachable - write() had already burned the full socket
                     * timeout before the budget could ever be evaluated - so a
                     * single client that stopped reading froze the entire
                     * single-threaded daemon for ~5 s (measured 4.811 s on
                     * hardware 2026-08-17, pull mode).  Non-blocking makes the
                     * EAGAIN leg the normal path, which is what that retry loop
                     * was written for; see WRITE_ALL_FRAME_STALL_MS for why
                     * frame writes get a roomier budget than everything else. */
                    if (client_fd >= 0) close(client_fd);
                    shadow_valid = 0;
                    v3_shadow_valid = 0;
                    v3_pull_pending = 0;
                    client_fd = new_fd;
                    set_control_owner(handshake.peer.sin_addr.s_addr);
                    clock_gettime(CLOCK_MONOTONIC, &last_frame);
                    client_just_connected = 1;
                    g_diff_idle = 0;   /* a new session starts at the full diff rate */
                    fprintf(stderr, "screenremote: client connected proto=v%u mode=%u fps=%u from %s\n",
                            client_ver, client_mode, client_fps, inet_ntoa(handshake.peer.sin_addr));
                    if (client_ver == 0x03) {
                        /* First frame is a full one. If the byte-rate cap defers it
                         * (bucket drained by a previous session), v3_shadow_valid is
                         * still 0, so the tick loop below sends a full frame as soon
                         * as tokens accrue - nothing is lost. */
                        if (client_mode == MODE_CHANGE && v3_update(client_fd, 1, 0) < 0) {
                            close(client_fd); client_fd = -1;
                            set_control_owner(0);
                        }
                    } else if (client_mode == MODE_CHANGE) {
                        capture_to_staging();
                        if (send_frame_buf(client_fd, staging) < 0) {
                            close(client_fd); client_fd = -1;
                            set_control_owner(0);
                        } else {
                            uint8_t *tmp = shadow; shadow = staging; staging = tmp;
                            shadow_valid = 1;
                        }
                    }
                }
                handshake.fd = -1;
            }
        }

        /* New streaming client: one incomplete hello is retained at a time. */
        if (handshake.fd < 0 && stream_listen >= 0 && FD_ISSET(stream_listen, &rfds)) {
            struct timeval send_to = {5, 0};
            struct sockaddr_in peer;
            socklen_t plen = sizeof(peer);
            int new_fd = accept(stream_listen, (struct sockaddr *)&peer, &plen);
            if (new_fd >= 0) {
                set_cloexec(new_fd);
                setsockopt(new_fd, SOL_SOCKET, SO_SNDTIMEO,
                           &send_to, sizeof(send_to));
                { int nd = 1; setsockopt(new_fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd)); }
#ifndef SO_SNDBUFFORCE
#define SO_SNDBUFFORCE 32
#endif
                { int sb = 512 * 1024; setsockopt(new_fd, SOL_SOCKET, SO_SNDBUFFORCE, &sb, sizeof(sb)); }
                {
                    int flags = fcntl(new_fd, F_GETFL, 0);
                    if (flags < 0 || fcntl(new_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
                        close(new_fd);
                    } else {
                        handshake.fd = new_fd;
                        handshake.have = handshake.need = 0;
                        handshake.peer = peer;
                        clock_gettime(CLOCK_MONOTONIC, &handshake.deadline);
                        handshake.deadline.tv_sec += 5;
                    }
                }
            }
        }

        /* Control command - normally only accepted from the authenticated stream
         * client's IP (g_ctrl_allowed_ip is a single global "owner" slot: a new
         * stream connection replaces the old one and reassigns it, which silently
         * invalidates any other ctrl session - by design, so only whoever is
         * currently watching the mirror can also control it). A short allowlist
         * of read-only, one-shot diagnostic queries is exempted from that check
         * (accepted from any IP, regardless of who currently owns ctrl) so a
         * separate observer (e.g. a calibration monitor) can read live state
         * concurrently with the owning client's own session - mutating commands
         * (TOUCH, PADMAP, BUTTON, etc.) still require ownership as before. */
        if (ctrl_listen >= 0 && FD_ISSET(ctrl_listen, &rfds)) {
            struct sockaddr_in cpeer;
            socklen_t cplen = sizeof(cpeer);
            int cfd = accept(ctrl_listen, (struct sockaddr *)&cpeer, &cplen);
            if (cfd >= 0) {
                struct timeval sto = {2, 0};   /* 2 s send timeout - an unauth
                                                * reply must not block forever */
                int i, cflags;
                for (i = 0; i < CTRL_PEND_MAX && g_ctrl_pend[i].fd >= 0; i++)
                    ;
                if (i >= CTRL_PEND_MAX) {
                    /* Unreachable: the listener is only in the select set while
                     * a slot is free.  Closing here rather than parking keeps
                     * that invariant from becoming a silent fd leak. */
                    close(cfd);
                } else {
                    set_cloexec(cfd);
                    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &sto, sizeof(sto));
                    cflags = fcntl(cfd, F_GETFL, 0);
                    if (cflags < 0 || fcntl(cfd, F_SETFL, cflags | O_NONBLOCK) < 0) {
                        close(cfd);
                    } else {
                        g_ctrl_pend[i].fd       = cfd;
                        g_ctrl_pend[i].peer     = cpeer;
                        g_ctrl_pend[i].len      = 0;
                        g_ctrl_pend[i].overflow = 0;
                        clock_gettime(CLOCK_MONOTONIC, &g_ctrl_pend[i].deadline);
                        g_ctrl_pend[i].deadline.tv_sec += CTRL_PEND_DEADLINE_S;
                    }
                }
            }
        }

        /* Service parked ctrl connections, then expire any that never completed
         * a line inside CTRL_PEND_DEADLINE_S. */
        {
            struct timespec cnow;
            int i;
            clock_gettime(CLOCK_MONOTONIC, &cnow);
            for (i = 0; i < CTRL_PEND_MAX; i++) {
                struct ctrl_pending *p = &g_ctrl_pend[i];
                if (p->fd < 0)
                    continue;
                if (FD_ISSET(p->fd, &rfds))
                    ctrl_pending_service(p);
                if (p->fd < 0)
                    continue;              /* released by the service call */
                if (cnow.tv_sec > p->deadline.tv_sec ||
                        (cnow.tv_sec == p->deadline.tv_sec &&
                         cnow.tv_nsec >= p->deadline.tv_nsec))
                    ctrl_pending_release(p, 1);
            }
        }


        /* Ownership may have changed since this persistent session was
         * established (a new stream client took over, the owner disconnected,
         * or the bound IP was rebound) - see g_ctrl_persist_ip's comment. */
        if (ctrl_fd >= 0 && g_ctrl_persist_ip != g_ctrl_allowed_ip) {
            fprintf(stderr, "screenremote: persistent ctrl ownership revoked, closing\n");
            ctrl_fd_close();
        }

        /* Persistent ctrl connection: process any available command lines */
        if (ctrl_fd >= 0 && FD_ISSET(ctrl_fd, &rfds)) {
            if (handle_ctrl_persistent_data() < 0) {
                fprintf(stderr, "screenremote: persistent ctrl disconnected\n");
                ctrl_fd_close();
                g_si_prev_valid = 0;
            }
        }

        /* Discovery probe */
        if (disc_fd >= 0 && FD_ISSET(disc_fd, &rfds)) {
            char buf[16];
            struct sockaddr_in from;
            socklen_t fromlen = sizeof(from);
            ssize_t n = recvfrom(disc_fd, buf, sizeof(buf) - 1, 0,
                                 (struct sockaddr *)&from, &fromlen);
            if (n >= 5 && memcmp(buf, "KSCR?", 5) == 0) {
                /* FAMILY lets a client pick the right stream decoding/UI hints
                 * before it even opens the stream socket - see MODEL's own
                 * ctrl command for the finer-grained MODEL code and raw CPU
                 * string, not worth this LAN broadcast's extra bytes. */
                char resp[160];
                int rlen = snprintf(resp, sizeof(resp),
                                    "KSCR SP=%d CP=%d MIDI=%d FAMILY=%s PROTO=3 FMT=%s GEOM=%ux%u\n",
                                    g_stream_port, g_ctrl_port, g_midi_loaded, g_model_family,
                                    g_stream_fmt == STREAM_FMT_RGB565LE ? "RGB565LE" : "INDEX8",
                                    g_stream_w, g_stream_h);
                sendto(disc_fd, resp, rlen, 0, (struct sockaddr *)&from, fromlen);
            }
        }

        /* Pull mode: client requests a frame */
        if (!client_just_connected && client_fd >= 0 && client_mode == MODE_PULL &&
            FD_ISSET(client_fd, &rfds)) {
            uint8_t cmd;
            ssize_t n = recv(client_fd, &cmd, 1, 0);
            if (n == 1 && client_ver == 0x03 && (cmd == 0xFF || cmd == 0xFE)) {
                /* v3 pull: 0xFF = full frame, 0xFE = delta (empty rect if unchanged).
                 * If the byte-rate cap defers it, remember the request and answer
                 * it from the tick below once tokens accrue - a poll is never
                 * silently dropped, the client always gets exactly one reply. */
                int r = v3_update(client_fd, cmd == 0xFF, cmd == 0xFE);
                if (r < 0) {
                    close(client_fd); client_fd = -1;
                    set_control_owner(0);
                } else if (r == 0) {
                    v3_pull_pending = cmd;
                }
            } else if (n == 1 && cmd == 0xFF) {
                if (send_frame(client_fd) < 0) {
                    close(client_fd); client_fd = -1;
                    set_control_owner(0);
                }
            } else {
                close(client_fd); client_fd = -1;
                set_control_owner(0);
                fprintf(stderr, "screenremote: client disconnected\n");
            }
        }
    }

    /* Clean shutdown: clear fb0 so fbcon can resume, close sockets. */
    /* Land any in-flight TEMPO/DAMPER ramp on its commanded target first, while
     * nks4_inject is still loaded - see nks4_analog_ramp_finish_all(). */
    nks4_analog_ramp_finish_all();
    btn_held_release_all("shutdown");
    if (kmsg_pid > 0) { kill(kmsg_pid, SIGTERM); waitpid(kmsg_pid, NULL, 0); kmsg_pid = -1; }
    if (client_fd >= 0) close(client_fd);
    if (handshake.fd >= 0) close(handshake.fd);
    /* Half-open ctrl connections that never completed a line. */
    { int i; for (i = 0; i < CTRL_PEND_MAX; i++) ctrl_pending_release(&g_ctrl_pend[i], 1); }
    /* Deliver a still-pending SysEx (captured-so-far, or ERR TIMEOUT) before
     * tearing the socket down, so a waiting client gets an answer instead of a
     * bare EOF - and so a one-shot SysEx fd, which nothing else tracks, is
     * closed rather than left to process exit.  Must run BEFORE ctrl_fd_close(),
     * which discards pending SysEx state by design. */
    if (sysex_pending) sysex_finish();
    ctrl_fd_close();   /* the one way to close it - see the helper's comment */
    if (stream_listen >= 0) close(stream_listen);
    if (ctrl_listen   >= 0) close(ctrl_listen);
    if (disc_fd >= 0) close(disc_fd);
    if (nks4_fd >= 0) { close(nks4_fd); nks4_fd = -1; }
    if (touch_fd >= 0) { close(touch_fd); touch_fd = -1; }
    oa_sys_priv_cleanup();
    if (vkbd_fd  >= 0) { close(vkbd_fd);  vkbd_fd  = -1; }
    if (kbd_fd   >= 0) { ioctl(kbd_fd, UI_DEV_DESTROY); close(kbd_fd); kbd_fd = -1; }
    if (midi_in_fd  >= 0) { close(midi_in_fd);  midi_in_fd = -1; }
    if (midi_cap_fd >= 0) { close(midi_cap_fd); midi_cap_fd = -1; }
    if (midi_owner_fd >= 0) { close(midi_owner_fd); midi_owner_fd = -1; }
    if (midi_cap_pid > 0) { kill(midi_cap_pid, SIGTERM); waitpid(midi_cap_pid, NULL, 0); }
    unload_our_modules();
    fb0_close();
    fprintf(stderr, "screenremote: exited cleanly\n");
    return 0;
}
