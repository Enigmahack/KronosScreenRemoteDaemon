#!/usr/bin/env python3
"""Generate docs/architecture.drawio (3-page draw.io diagram) for KronosScreenRemoteDaemon.

Usage:  python3 tools/gen_architecture.py [output.drawio]
        (default output: docs/architecture.drawio, relative to the repo root)

The diagram is hand-described in the page_*() functions below - when a port,
module, /proc node or boot step changes in the code, edit the matching box here
and regenerate; do not hand-edit the .drawio. Coordinates are ABSOLUTE;
children are re-based onto their swimlane. Standard library only.
"""
import os
import re
import sys
from xml.sax.saxutils import escape

_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(_ROOT, "docs", "architecture.drawio")

try:   # keep the diagram's version label in sync with the daemon
    _m = re.search(r'SCREENREMOTE_VERSION\s+"([^"]+)"',
                   open(os.path.join(_ROOT, "source", "screenremote.c"), encoding="utf-8").read())
    VERSION = _m.group(1) if _m else "?"
except OSError:
    VERSION = "?"

# ---------------------------------------------------------------- styles
LANE = ("swimlane;startSize=30;html=1;whiteSpace=wrap;fontStyle=1;fontSize=14;"
        "rounded=1;arcSize=2;collapsible=0;container=1;")
LANE_COL = {
    "client":  ("#dae8fc", "#6c8ebf"),
    "net":     ("#e1d5e7", "#9673a6"),
    "daemon":  ("#d5e8d4", "#82b366"),
    "proc":    ("#d5e8d4", "#82b366"),
    "kmod":    ("#fff2cc", "#d6b656"),
    "korg":    ("#f8cecc", "#b85450"),
    "hw":      ("#eeeeee", "#666666"),
    "fs":      ("#f5f5f5", "#999999"),
    "neutral": ("#ffffff", "#999999"),
}
BOX = ("rounded=1;whiteSpace=wrap;html=1;arcSize=6;align=left;verticalAlign=top;"
       "spacingLeft=6;spacingTop=2;fontSize=11;")
NOTE = ("shape=note;whiteSpace=wrap;html=1;size=14;align=left;verticalAlign=top;"
        "spacingLeft=6;fontSize=11;fillColor=#fffde7;strokeColor=#b0a060;")
DIAMOND = "rhombus;whiteSpace=wrap;html=1;fontSize=11;fillColor=#fff2cc;strokeColor=#d6b656;"

EDGE_BASE = ("edgeStyle=orthogonalEdgeStyle;rounded=1;html=1;fontSize=10;"
             "labelBackgroundColor=#ffffff;endArrow=block;endFill=1;")
EDGE = {
    "net":    "strokeColor=#1f5fbf;strokeWidth=2;fontColor=#1f5fbf;",
    "proc":   "strokeColor=#2e7d32;strokeWidth=1.5;dashed=1;fontColor=#2e7d32;",
    "kcall":  "strokeColor=#c62828;strokeWidth=2;fontColor=#c62828;",
    "mem":    "strokeColor=#7b1fa2;strokeWidth=2;fontColor=#7b1fa2;",
    "file":   "strokeColor=#757575;strokeWidth=1;dashed=1;dashPattern=1 3;fontColor=#555555;",
    "sys":    "strokeColor=#ef6c00;strokeWidth=1.5;dashed=1;dashPattern=8 4;fontColor=#ef6c00;",
    "flow":   "strokeColor=#333333;strokeWidth=1.5;fontColor=#333333;",
    "int":    "strokeColor=#82b366;strokeWidth=1;fontColor=#3d6b2a;",
}


def html_label(title, body=None):
    t = "<b>%s</b>" % escape(title).replace("\n", "<br>")
    if body:
        lines = body.strip("\n").split("\n")
        t += "<br>" + "<br>".join(escape(l) for l in lines)
    return t


class Page:
    def __init__(self, pid, name, w, h):
        self.pid, self.name, self.w, self.h = pid, name, w, h
        self.cells = []          # xml strings
        self.abs = {}            # id -> (x, y)
        self.size = {}           # id -> (w, h)
        self.ids = set()
        self.n = 0

    def _id(self, want=None):
        self.n += 1
        i = want or "%s_e%d" % (self.pid, self.n)
        assert i not in self.ids, i
        self.ids.add(i)
        return i

    def vertex(self, cid, value, x, y, w, h, style, parent="1"):
        cid = self._id("%s_%s" % (self.pid, cid))
        px, py = (0, 0) if parent == "1" else self.abs[parent]
        self.abs[cid] = (x, y)
        self.size[cid] = (w, h)
        self.cells.append(
            '<mxCell id="%s" value="%s" style="%s" vertex="1" parent="%s">'
            '<mxGeometry x="%d" y="%d" width="%d" height="%d" as="geometry"/></mxCell>'
            % (cid, escape(value, {'"': "&quot;"}), style, parent, x - px, y - py, w, h))
        return cid

    def lane(self, cid, title, x, y, w, h, kind, parent="1"):
        f, s = LANE_COL[kind]
        return self.vertex(cid, escape(title), x, y, w, h,
                           LANE + "fillColor=%s;strokeColor=%s;swimlaneFillColor=#ffffff;" % (f, s),
                           parent)

    def box(self, cid, title, body, x, y, w, h, kind, parent="1", extra=""):
        f, s = LANE_COL[kind]
        return self.vertex(cid, html_label(title, body), x, y, w, h,
                           BOX + "fillColor=%s;strokeColor=%s;" % (f, s) + extra, parent)

    def note(self, cid, title, body, x, y, w, h, parent="1"):
        return self.vertex(cid, html_label(title, body), x, y, w, h, NOTE, parent)

    def text(self, cid, value, x, y, w, h, extra="", parent="1"):
        return self.vertex(cid, value, x, y, w, h,
                           "text;html=1;whiteSpace=wrap;align=left;verticalAlign=top;fontSize=11;" + extra,
                           parent)

    def edge(self, src, dst, label="", kind="flow", both=False, extra=""):
        eid = self._id()
        style = EDGE_BASE + EDGE[kind] + extra
        if "edgeStyle=none" not in extra:
            style += self._anchors("%s_%s" % (self.pid, src), "%s_%s" % (self.pid, dst))
        if both:
            style += "startArrow=block;startFill=1;"
        self.cells.append(
            '<mxCell id="%s" value="%s" style="%s" edge="1" parent="1" source="%s" target="%s">'
            '<mxGeometry relative="1" as="geometry"/></mxCell>'
            % (eid, escape(label, {'"': "&quot;"}), style,
               "%s_%s" % (self.pid, src), "%s_%s" % (self.pid, dst)))

    def _anchors(self, a, b):
        """Pin exit/entry to the faces that point at each other so the
        orthogonal router produces predictable lines."""
        (ax, ay), (aw, ah) = self.abs[a], self.size[a]
        (bx, by), (bw, bh) = self.abs[b], self.size[b]
        cl = lambda v: max(0.1, min(0.9, v))
        acx, acy, bcx, bcy = ax + aw / 2, ay + ah / 2, bx + bw / 2, by + bh / 2
        if ax + aw <= bx or bx + bw <= ax:          # side by side -> left/right faces
            ex, nx = (1, 0) if ax + aw <= bx else (0, 1)
            ey = cl((bcy - ay) / ah)
            ny = cl((acy - by) / bh)
        else:                                       # stacked -> top/bottom faces
            ey, ny = (1, 0) if acy < bcy else (0, 1)
            ex = cl((bcx - ax) / aw)
            nx = cl((acx - bx) / bw)
        return ("exitX=%.2f;exitY=%.2f;exitDx=0;exitDy=0;entryX=%.2f;entryY=%.2f;entryDx=0;entryDy=0;"
                % (ex, ey, nx, ny))

    def xml(self):
        return ('<diagram id="%s" name="%s"><mxGraphModel dx="1600" dy="1000" grid="1" gridSize="10" '
                'guides="1" tooltips="1" connect="1" arrows="1" fold="1" page="1" pageScale="1" '
                'pageWidth="%d" pageHeight="%d" math="0" shadow="0"><root>'
                '<mxCell id="0"/><mxCell id="1" parent="0"/>%s</root></mxGraphModel></diagram>'
                % (self.pid, escape(self.name, {'"': "&quot;"}), self.w, self.h, "".join(self.cells)))


def legend(p, x, y):
    p.vertex("legend", "", x, y, 300, 230,
             "rounded=1;whiteSpace=wrap;html=1;fillColor=#ffffff;strokeColor=#999999;")
    p.text("legend_t", "<b>Edge legend</b>", x + 10, y + 5, 280, 20)
    rows = [("net", "TCP / UDP network traffic"),
            ("proc", "/proc or sysfs read / write"),
            ("kcall", "direct in-kernel call / hook into OA.ko"),
            ("mem", "mmap / process-memory read"),
            ("file", "filesystem file / flag"),
            ("sys", "syscall: init_module(2), fork/execl"),
            ("int", "in-process call inside screenremote")]
    for i, (k, t) in enumerate(rows):
        yy = y + 35 + i * 27
        a = p.vertex("lg_a%d" % i, "", x + 10, yy + 6, 4, 4, "ellipse;fillColor=none;strokeColor=none;")
        b = p.vertex("lg_b%d" % i, "", x + 80, yy + 6, 4, 4, "ellipse;fillColor=none;strokeColor=none;")
        p.edge("lg_a%d" % i, "lg_b%d" % i, "", k)
        p.text("lg_t%d" % i, escape(t), x + 95, yy - 2, 200, 20)


# ===================================================================== PAGE 1
def page_components():
    p = Page("p1", "1. Components & data flow", 2400, 1500)
    p.text("title", "<b style='font-size:18px'>KronosScreenRemoteDaemon " + VERSION + " - runtime components &amp; data flow</b>"
           "<br>Korg Kronos 1/X/2/3 and Nautilus (i686, RTAI 2.6.32 kernel). One static binary carries "
           "every kernel module and the midi_tcp helper as embedded byte arrays.",
           20, 0, 1500, 50)
    TOP, H = 60, 1060

    # ---- lanes
    p.lane("L_cli", "LAN clients", 20, TOP, 260, H, "client")
    p.lane("L_net", "Network surfaces (ports)", 310, TOP, 300, H, "net")
    p.lane("L_dmn", "screenremote daemon - user space, single-threaded select() loop", 640, TOP, 660, 880, "daemon")
    p.lane("L_mtc", "midi_tcp - forked child process", 640, TOP + 900, 660, 160, "proc")
    p.lane("L_km", "Project kernel modules (embedded .ko, loaded by daemon)", 1330, TOP, 360, H, "kmod")
    p.lane("L_korg", "Korg platform (stock OS)", 1720, TOP, 360, H, "korg")
    p.lane("L_hw", "Hardware", 2110, TOP, 260, H, "hw")

    # ---- clients
    p.box("c_gui", "Screen-remote clients",
          "KronosScreenRemote (C#, Windows)\nKronosScreenRemotePy (Python)\n"
          "tools/kscr_client.py, kscr_v3_client.py\n(sibling repos + reference clients)\n\n"
          "discover -> stream (auth) -> control\n-> optional MIDI hub",
          30, 180, 240, 170, "client", "p1_L_cli")
    p.box("c_obs", "Observers / calibration tools",
          "pad_calibration_monitor.py\ntoggle_calibration_monitor.py\nany host: read-only allowlist only",
          30, 440, 240, 90, "client", "p1_L_cli")
    p.box("c_daw", "DAW / MIDI tools",
          "any LAN host, raw MIDI bytes\n(SysEx dumps, live performance)",
          30, 965, 240, 70, "client", "p1_L_cli")
    p.box("c_ftp", "FTP client (Korg built-in FTP)",
          "reaches /korg/rw/HD only (SSD1/)\nrecovery: delete .boot, mkdir _nomod,\nread boot_kmsg.log",
          30, 1040, 240, 78, "client", "p1_L_cli")
    p.note("c_mock", "Test only",
           "tools/mock_kscr_server.py - host-side mock\ntests/network_fuzz - protocol fuzzer\ntests/kernel_safety - module safety",
           30, 600, 240, 75, "p1_L_cli")

    # ---- ports
    p.box("n_udp", "UDP 7372 - Discovery (fixed)",
          "bind INADDR_ANY, no auth\nreq  \"KSCR?\"\nresp \"KSCR SP= CP= MIDI=0|1 FAMILY=\n  PROTO=3 FMT=INDEX8|RGB565LE GEOM=wxh\"",
          320, 100, 280, 90, "net", "p1_L_net")
    p.box("n_stream", "TCP 7373 - Frame stream (cfg stream_port)",
          "bind first LAN IPv4 (169.254 only as last resort)\n"
          "hello: KSCR, ver 2|3, mode Pull/Change,\n  fps<=15, user, pass  (5 s timeout)\n"
          "auth: KronosNet.conf -> kronos+PublicID\n"
          "1 client - newest replaces; its IP = ctrl owner\n"
          "v2: 8bpp + palette, full / row-band PackBits\n"
          "v3: native rects, raw/PackBits/deflate\n"
          "pull: 0xFF full, 0xFE delta (v3)",
          320, 205, 280, 180, "net", "p1_L_net")
    p.box("n_ctrl", "TCP 7374 - Control (cfg ctrl_port)",
          "bind LAN IPv4; ASCII lines ending \\n\n"
          "one-shot, or CTRL_PERSIST session\n"
          "mutating cmds: owner IP only\n"
          "any IP: PALETTE STATE MODE_DETAIL\n  VERSION MODEL SYSINFO\n"
          "any IP, after boot: LASTTOUCH PADMAP_LIST\n  PADMAP_STATE PIXEL REGION\n"
          "ERR BOOTING while BOOT=1\n"
          "1 s first-line deadline, 2 s send timeout",
          320, 400, 280, 200, "net", "p1_L_net")
    p.box("n_midi", "TCP 9875 - MIDI hub (fixed)",
          "bind INADDR_ANY, no auth, <=8 clients\n"
          "raw MIDI both ways, SysEx in <=1 KB chunks\n"
          "exists only after midi_bridge loads\n(~1 min after power-on)",
          320, 965, 280, 90, "net", "p1_L_net")
    p.note("n_nic", "Physical path",
           "Kronos: PCIe NIC.\nNautilus: USB2 ethernet dongle sharing the\n"
           "xHCI bus with the NKS4 panel link, hence the\n24 Mbps v3 byte-rate cap there.",
           320, 620, 280, 95, "p1_L_net")

    # ---- daemon, left column (network-facing)
    D = "p1_L_dmn"
    p.box("d_disc", "Discovery responder", "recvfrom 'KSCR?' -> sendto reply", 660, 100, 300, 50, "daemon", D)
    p.box("d_auth", "Handshake + auth",
          "stream_handshake_read() / do_handshake()\ncheck_auth(): KronosNet.conf, then PublicID\n"
          "logs every attempt to access.log\nsets g_ctrl_allowed_ip = client IP",
          660, 165, 300, 85, "daemon", D)
    p.box("d_stream", "Frame pipeline",
          "v2: capture_to_staging, find_dirty_rows,\n  PackBits row band or full frame\n"
          "v3: v3_capture, dirty rect, >75% -> full;\n  raw<=512 B | PackBits (Kronos) | deflate (miniz)\n"
          "token bucket: stream_max_kbps\n  (24000 Nautilus / unlimited Kronos)\n"
          "BOOT=1: boot splash + progress bar composited",
          660, 265, 300, 140, "daemon", D)
    p.box("d_ctrl", "Control dispatcher  process_ctrl_cmd()",
          "cmd_class(): RO_ALWAYS / RO_BOOTGATED /\n  OWNER_ALWAYS (CAL_GET) / MUTATING\n"
          "ctrl_pending slots, persistent reader,\nTOUCH_MOVE coalescing, 30 ms touch pacing\n"
          "input validation: snap or reject",
          660, 420, 300, 105, "daemon", D)
    p.box("d_cmds", "Command families -> backend",
          "TOUCH* BTN* BUTTON CHORD WHEEL SLIDER KNOB\n VSLIDER JOYSTICK VECTOR RIBBON AFTERTOUCH\n"
          " PEDAL FOOTSWITCH DAMPER TEMPO PADCHORD\n   -> nks4_inject (degraded: /dev/rtf5 subset)\n"
          "PADMAP* LASTTOUCH -> pad bridge (pixel-gated)\n"
          "KEY -> vkbd (fallback /dev/uinput)\n"
          "MIDI_SEND SYSEX MIDI_STATUS -> MIDI client\n"
          "STATE MODE_DETAIL -> mode/boot-gate\n"
          "PIXEL REGION PALETTE REFRESH -> fb/stream\n"
          "MIRROR_ON/OFF SS_TIMEOUT -> mirror\n"
          "SYSINFO MODEL VERSION -> sysinfo\n"
          "CAL_GET CAL_SET -> calibration.txt",
          660, 540, 300, 205, "daemon", D)
    p.box("d_midi", "MIDI client side",
          "MIDI_SEND -> /proc/.midi_in (CC throttle 7 ms)\n"
          "SYSEX -> via midi_tcp, 5 s capture, 64 KB max\n"
          "midi_tcp respawn with backoff",
          660, 760, 300, 80, "daemon", D)

    # ---- daemon, right column (backend-facing)
    p.box("d_loop", "Main loop + scheduling",
          "select() on all fds; timeout = next frame due\n"
          "pinned off RTAI cores: sched_setaffinity\n  (cpu_affinity= in cfg, 0 = auto)\n"
          "IP re-check every 10 s -> rebind",
          990, 100, 290, 94, "daemon", D)
    p.box("d_fb", "Framebuffer capture",
          "mmap /dev/fb1 read-only\nKronos: 8bpp index, 800x600\n"
          "Nautilus: RGB565 hw map (800x480 visible)\n  + 8-bit shadow for heuristics only",
          990, 200, 290, 80, "daemon", D)
    p.box("d_mode", "Boot gate + mode state",
          "update_boot_state(), any 1 of 3 clears BOOT:\n"
          " a) eva_mode stable 600 ms + re-check\n b) Eva process age >= 180 s\n"
          " c) UI rendered (nonblack% + colours)\n"
          "get_mode_state(): eva_mode.ko, else pixel\n  refs (mode_detect_refs.h), else last BUTTON\n"
          "lit_state(): MODE_LIT/PAGE_LIT (Nautilus)",
          990, 295, 290, 140, "daemon", D)
    p.box("d_mod", "Module supervisor",
          "extract embedded .ko -> init_module(2)\n"
          "kallsyms_resolve() -> module params\n"
          "wait_for_oa_live(): /sys/module/OA/initstate\n"
          "deferred loads + retries (see page 2)\n"
          "sm_poMMI autodetect: Eva ELF .symtab -> sysfs",
          990, 450, 290, 105, "daemon", D)
    p.box("d_mirror", "VGA mirror + screensaver",
          "fb1 -> fb0 copy (Kronos only, .mirror_enable)\nblank fb0 after SS timeout (default 300 s)",
          990, 570, 290, 60, "daemon", D)
    p.box("d_sys", "SYSINFO / MODEL",
          "/proc (stat, meminfo, cpuinfo), /sys (DMI,\nhwmon, cpu topology), disk, USB, temps, fans",
          990, 645, 290, 60, "daemon", D)
    p.box("d_safety", "Boot safety",
          ".boot marker (sync) - skip modules next boot\n_nomod kill-switch, .fbcurve calibration\n"
          "kmsg drainer: ring snapshot every 150 ms",
          990, 720, 290, 75, "daemon", D)

    # ---- midi_tcp
    p.box("m_tcp", "midi_tcp  (fork + execl of embedded binary, '-s')",
          "single-threaded hub, CPU-pinned like the daemon; listens INADDR_ANY:9875 (<=8 clients)\n"
          "inbound : TCP bytes -> write /proc/.midi_in\n"
          "outbound: read /proc/.midi_ring (adaptive: slow idle poll, 1 ms bursts while data flows)\n"
          "  channel/system msgs re-assembled whole; SysEx streamed in <=1 KB chunks, no size cap\n"
          "  broadcast send(MSG_DONTWAIT), 256 KB SO_SNDBUF per client\n"
          "daemon itself is a client on 127.0.0.1:9875 (for SYSEX capture)",
          660, 990, 620, 115, "proc", "p1_L_mtc")

    # ---- kernel modules
    K = "p1_L_km"
    p.box("k_mph", "mode_page_hook.ko  (Nautilus only, after nks4)",
          "param target = HandleSwitchEvent VA\n"
          "read-only inline hook @ +0x0a\n  (one 5-byte insn, lock cmpxchg8b)\n"
          "R /proc/.mode_page_hook\n  INSTALLED= TARGET= TOTAL_CALLS= MODE_LIT= PAGE_LIT= MODE_PRESSES= PAGE_PRESSES= OK (daemon ignores the LIT parity)",
          1340, 100, 340, 110, "kmod", K)
    p.box("k_eva", "eva_mode.ko  (early, no OA dependency)",
          "param sm_pommi_addr (sysfs 0644, live-corrected)\n"
          "for_each_process -> lowest-PID 'Eva'\nget_user_pages: sm_poMMI -> CMMI::modeManager\n  -> CModeManager\n"
          "R /proc/.eva_mode  RESOLVED SYS_MODE\n  EDITCTX_RAW EDITCTX_SLOT | STAGE=",
          1340, 225, 340, 125, "kmod", K)
    p.box("k_nks4", "nks4_inject.ko  (needs OA Live)",
          "params fn_switch fn_touch fn_rotary fn_analog\n  fn_invert fn_chord fn_setled fn_recv_trigger\n"
          "W /proc/.nks4inject  (BTN/TOUCH/ROT/ANALOG/CHORD)\n"
          "R /proc/.nks4inject_status (pad mode, counters)\n"
          "calls OA handlers directly - no hook, no .text write",
          1340, 365, 340, 120, "kmod", K)
    p.box("k_vkbd", "vkbd.ko  (first module loaded)",
          "W /proc/.vkbd  \"code value\\n\"\n"
          "registers BUS_USB virtual keyboard; an input_handler\n relays into a real USB keyboard if one is present\n"
          "fallback when absent: daemon uses /dev/uinput",
          1340, 500, 340, 95, "kmod", K)
    p.box("k_midi", "midi_bridge.ko  (deferred until EVA UI drawn)",
          "params receive_fn register_fn regoutport\n  eva_ready=1 tap_shared=1 [nautilus=1]\n"
          "W /proc/.midi_in   -> MidiInPortGeneric7Receive\n  on the USB in-port\n"
          "R /proc/.midi_ring (64 KB SPSC ring)\n"
          "R /proc/.midi_ports (tap state, overflow)\n"
          "OUT: claims spare reader slot on each CSTGMidiQueue\n  (shared perf queues + per-port dump queues)\n"
          "no .text patch; probe_kernel_read/write; best-effort\n  (skips forward rather than stall OA)",
          1340, 610, 340, 195, "kmod", K)
    p.note("k_build", "Build note",
           "built vs cgudrian/linux-kronos 2.6.32.11;\npatch_init_offset.py fixes init @0xd4;\nxxd -i -> source/*_ko.h embedded",
           1340, 830, 340, 70, K)

    # ---- Korg platform
    O = "p1_L_korg"
    p.box("o_video", "OmapVideoModule.ko",
          "/dev/fb1 - panel framebuffer\n/dev/fb0 - VGA output (Kronos)", 1730, 100, 340, 55, "korg", O)
    p.box("o_eva", "Eva  (UI process, /korg/Eva/Eva in Eva.img)",
          "renders the UI into fb1; owns CModeManager\n"
          "keyboard: first BUS_USB of input event0..3\n"
          "receives OA notifications on /dev/rtf5\n"
          "on-disk ELF is not stripped -> sm_poMMI symbol",
          1730, 170, 340, 95, "korg", O)
    p.box("o_rtf5", "/dev/rtf5  (RTAI FIFO, OA -> Eva)",
          "outbound notification channel; only a DEGRADED\ninjection target (UI mirroring, no OA action)",
          1730, 280, 340, 55, "korg", O)
    p.box("o_oa", "OA.ko  (RTAI real-time synth engine)",
          "CSTGFrontPanel::HandleSwitchEvent / HandleTouchPanel\n  / HandleRotary / HandleAnalogController\n"
          "RT_chord_trigger, ShortInvertNkS4AnalogValue\n"
          "CSTGMidiPortManager, MidiInPortGeneric7Receive,\n  CSTGMidiQueue (lock-free multi-reader rings)\n"
          "/sys/module/OA/initstate  (coming | live)",
          1730, 350, 340, 130, "korg", O)
    p.box("o_input", "Linux input subsystem", "/dev/input/event*  (+ /dev/uinput)", 1730, 500, 340, 45, "korg", O)
    p.box("o_nks4", "OmapNKS4Module.ko  (front-panel link)",
          "NKS4 events -> CSTGOmapNKSMsgHandler -> OA Handle*\n"
          "/proc/OmapNKS4ProgressBar (boot %)\n/proc/OmapNKS4HardwareVersion (2 = Nautilus)",
          1730, 610, 340, 75, "korg", O)
    p.box("o_ksvc", "Kernel services",
          "/proc/kallsyms (OA symbol addresses)\n/proc/id  (GetPubIdMod.ko, PublicID)\n"
          "init_module(2), sysfs, klogctl ring buffer",
          1730, 700, 340, 70, "korg", O)

    # ---- hardware
    Hh = "p1_L_hw"
    p.box("h_lcd", "Touch LCD", "800x600 Kronos\n800x480 Nautilus (RGB565)", 2120, 100, 240, 55, "hw", Hh)
    p.box("h_vga", "VGA out", "fb0 mirror - Kronos only", 2120, 170, 240, 45, "hw", Hh)
    p.box("h_midi", "MIDI ports", "USB-MIDI (fast, ~1 MB/s)\n5-pin DIN (~3.6 KB/s)", 2120, 380, 240, 55, "hw", Hh)
    p.box("h_panel", "Front panel (NKS4)",
          "buttons, LEDs, RT knobs, sliders,\nwheel, joystick, ribbon, pedals", 2120, 610, 240, 60, "hw", Hh)

    # ---- filesystem strip
    FSY = TOP + H + 30
    p.lane("L_fs", "On-device filesystem (persistent state, flags, logs)", 640, FSY, 1730, 150, "fs")
    F = "p1_L_fs"
    p.box("f_rw", "/korg/rw/screenremote/  (daemon dir)",
          "screenremote.cfg  (ports, touch_*, ss timeout,\n  stream_max_kbps, cpu_affinity, stream_height)\n"
          ".mirror_enable   .fbcurve -> fbcurve.log\naccess.log   extracted *.ko",
          650, FSY + 40, 400, 100, "fs", F)
    p.box("f_hd", "/korg/rw/HD/ScreenRemote/  (FTP: SSD1/ScreenRemote)",
          ".boot (boot-safety marker)   boot_kmsg.log\nrtf5_fallback.log   calibration.txt (CAL_SET)\n"
          "boot_splash.bin (user-supplied, Kronos only)",
          1070, FSY + 40, 400, 100, "fs", F)
    p.box("f_nomod", "/korg/rw/HD/_nomod/", "kill-switch dir: load NO kernel modules", 1490, FSY + 40, 260, 60, "fs", F)
    p.box("f_conf", "/korg/rw/Startup/KronosNet.conf", "line 1 user, line 2 password\n(Korg UI-managed)",
          1770, FSY + 40, 260, 60, "fs", F)
    p.box("f_eva", "/korg/Eva/Eva", "Eva ELF (.symtab read for\nsm_poMMI autodetect)", 2050, FSY + 40, 300, 60, "fs", F)

    legend(p, 20, FSY + 10)

    # ================= edges
    # clients -> ports
    p.edge("c_gui", "n_udp", "KSCR? broadcast", "net", both=True)
    p.edge("c_gui", "n_stream", "hello / frames", "net", both=True)
    p.edge("c_gui", "n_ctrl", "commands / replies", "net", both=True)
    p.edge("c_gui", "n_midi", "optional", "net", both=True)
    p.edge("c_obs", "n_ctrl", "RO queries", "net", both=True)
    p.edge("c_daw", "n_midi", "raw MIDI", "net", both=True)
    p.edge("c_ftp", "f_hd", "FTP", "file", both=True)
    # ports -> daemon
    p.edge("n_udp", "d_disc", "", "net", both=True)
    p.edge("n_stream", "d_auth", "accept", "net")
    p.edge("d_stream", "n_stream", "frames", "net")
    p.edge("n_ctrl", "d_ctrl", "", "net", both=True)
    p.edge("n_midi", "m_tcp", "", "net", both=True)
    # daemon internals
    p.edge("d_auth", "d_stream", "session", "int")
    p.edge("d_fb", "d_stream", "pixels", "int")
    p.edge("d_ctrl", "d_cmds", "", "int")
    p.edge("d_cmds", "d_midi", "", "int")
    p.edge("d_cmds", "d_mode", "STATE", "int")
    p.edge("d_mode", "d_fb", "pixel fallback", "int")
    p.edge("d_midi", "m_tcp", "loopback 127.0.0.1:9875", "net", both=True)
    # daemon -> kernel modules
    p.edge("d_mod", "L_km", "init_module(2) + kallsyms params", "sys")
    p.edge("d_mod", "m_tcp", "fork/execl", "sys")
    p.edge("d_cmds", "k_nks4", "W /proc/.nks4inject", "proc")
    p.edge("d_cmds", "k_vkbd", "W /proc/.vkbd", "proc")
    p.edge("d_midi", "k_midi", "W /proc/.midi_in", "proc")
    p.edge("d_mode", "k_eva", "R /proc/.eva_mode", "proc")
    p.edge("d_mode", "k_mph", "R /proc/.mode_page_hook", "proc")
    p.edge("m_tcp", "k_midi", "W .midi_in / R .midi_ring", "proc", both=True)
    p.edge("d_mod", "k_eva", "sysfs sm_pommi_addr", "proc")
    # daemon -> platform
    p.edge("d_fb", "o_video", "mmap /dev/fb1 (RO)", "mem")
    p.edge("d_mirror", "o_video", "write /dev/fb0", "mem")
    p.edge("d_cmds", "o_rtf5", "degraded fallback", "proc")
    p.edge("d_mod", "o_ksvc", "R /proc/kallsyms", "proc")
    p.edge("d_mod", "o_oa", "R OA initstate", "proc")
    p.edge("d_stream", "o_nks4", "R ProgressBar / HwVer", "proc")
    p.edge("d_auth", "o_ksvc", "R /proc/id", "proc")
    # kernel modules -> platform
    p.edge("k_mph", "o_oa", "inline hook (counts presses)", "kcall")
    p.edge("k_eva", "o_eva", "get_user_pages", "mem")
    p.edge("k_nks4", "o_oa", "CSTGFrontPanel::Handle*, RT_chord_trigger", "kcall")
    p.edge("k_vkbd", "o_input", "input_event()", "kcall")
    p.edge("k_midi", "o_oa", "Receive() / reader slot", "kcall", both=True)
    # platform internals + hardware
    p.edge("o_input", "o_eva", "event0..3", "kcall")
    p.edge("o_oa", "o_rtf5", "", "kcall")
    p.edge("o_rtf5", "o_eva", "", "kcall")
    p.edge("o_eva", "o_video", "renders UI", "mem")
    p.edge("o_video", "h_lcd", "", "flow")
    p.edge("o_video", "h_vga", "", "flow")
    p.edge("o_oa", "h_midi", "", "flow", both=True)
    p.edge("o_nks4", "h_panel", "", "flow", both=True)
    p.edge("o_nks4", "o_oa", "real panel events", "kcall")
    # files
    p.edge("d_safety", "f_hd", ".boot / kmsg log", "file")
    p.edge("d_safety", "f_nomod", "stat", "file")
    p.edge("d_loop", "f_rw", "cfg, flags, access.log", "file")
    p.edge("d_auth", "f_conf", "read creds", "file")
    p.edge("d_mod", "f_eva", "ELF .symtab", "file")
    return p


# ===================================================================== PAGE 2
def page_boot():
    p = Page("p2", "2. Boot sequence & lifecycle", 2000, 1600)
    p.text("title", "<b style='font-size:18px'>Startup sequence, deferred module loads and runtime housekeeping</b>"
           "<br>Why deferred: on non-rooted units the daemon starts BEFORE OA.ko/Eva, and loading midi_bridge "
           "during EVA's ~67 s 'initializing user interface' window wedges EVA.", 20, 0, 1800, 50)

    p.lane("L_launch", "Launch paths (installed by PackageMaker posttar.sh)", 20, 60, 560, 250, "neutral")
    p.box("l_nr", "Non-rooted (factory) Kronos/Nautilus",
          "grub.conf kernel line += init=/korg/kronos_init\n-> mount /korg/rw -> kronosmods_init\n"
          "-> start screenremote & -> exec /sbin/init\nscreenremote runs BEFORE OA.ko / Eva exist\n"
          "(reset by every Korg OS update - re-run package)",
          30, 100, 260, 150, "client", "p2_L_launch")
    p.box("l_r", "Rooted Kronos (busybox present)",
          "/etc/OA.clonos.rc: call kronosmods_init\nimmediately after loadoa (STATUS=$?)\n"
          "OA.ko already Live at start\n(survives Korg OS updates)",
          310, 100, 260, 150, "client", "p2_L_launch")
    p.note("l_term", "No terminal", "stdin/stdout/stderr may be closed at launch;\nensure_std_fds() runs first.", 30, 258, 540, 45, "p2_L_launch")

    # ---- startup flow (left column, top-down)
    p.lane("L_start", "main() startup  (sequential)", 20, 330, 560, 1240, "daemon")
    S = "p2_L_start"
    X, W = 40, 520
    steps = [
        ("s1", "1. ensure_std_fds, cpu_topology_probe, pick_cpu_affinity", "pin off RTAI cores before any fork", 45),
        ("s2", "2. read_config, read_pubid (/proc/id), mkdir dirs", "truncate access.log; chown HD/ScreenRemote to 500:500 for FTP", 45),
    ]
    y = 370
    for cid, t, b, h in steps:
        p.box(cid, t, b, X, y, W, h, "daemon", S)
        y += h + 15
    p.vertex("q_boot", ".boot present?<br>(previous boot<br>did not finish)", X + 20, y, 200, 90, DIAMOND, S)
    p.box("r_boot", "Recovery boot", "steps 4-8 load nothing this boot\n(.boot is cleared if this boot succeeds\n -> self-heals after one degraded boot)",
          X + 260, y + 10, 260, 70, "korg", S)
    y += 105
    p.box("s3", "3. write_boot_marker()  - .boot + sync()", "must be durable BEFORE any init_module(2)", X, y, W, 45, "daemon", S)
    y += 60
    p.vertex("q_nomod", "/korg/rw/HD/_nomod<br>exists?", X + 20, y, 200, 80, DIAMOND, S)
    p.box("r_nomod", "Kill-switch", "load NO modules on every boot\nuntil folder removed over FTP", X + 260, y + 10, 260, 60, "korg", S)
    y += 95
    p.box("s4", "4. start_kmsg_drainer()", "fork: klogctl ring -> HD/ScreenRemote/boot_kmsg.log every 150 ms (fsync)", X, y, W, 45, "daemon", S)
    y += 60
    p.box("s5", "5. vkbd.ko -> init_module(2)", "poll /proc/.vkbd 2 s; if absent KEY falls back to /dev/uinput", X, y, W, 45, "kmod", S)
    y += 60
    p.box("s6", "6. eva_mode.ko -> init_module(2)", "no OA/Eva dependency (resolves lazily on read); arm sm_poMMI autodetect", X, y, W, 45, "kmod", S)
    y += 60
    p.box("s7", "7. try_load_nks4_inject(100 ms OA-Live probe)",
          "OA Live -> kallsyms -> init_module -> /proc/.nks4inject\nnot Live -> arm deferred retry;  symbols missing -> give up", X, y, W, 60, "kmod", S)
    y += 75
    p.vertex("q_fbc", ".fbcurve flag?", X + 20, y, 200, 70, DIAMOND, S)
    p.box("r_fbc", "Calibration mode", "log nonblack%/distinct per second to\nfbcurve.log; midi_bridge NEVER loads", X + 260, y + 5, 260, 60, "korg", S)
    y += 85
    p.box("s8", "8. mark midi_bridge load PENDING (deferred)", "loaded from main loop once EVA UI is drawn", X, y, W, 45, "kmod", S)
    y += 60
    p.box("s9", "9. wait /dev/fb1 (<= 30 s) -> fb1_open, detect_device_model",
          "FAMILY from fb1 bpp (8 KRONOS / 16 NAUTILUS), MODEL from DMI board / cpuinfo,\n"
          "PANEL_HWVER; Nautilus touch constants; load_boot_splash; buffers; v3_init", X, y, W, 60, "daemon", S)
    y += 75
    p.box("s10", "10. wait for network (retry 5 s, unbounded, SIGTERM-aware)",
          "bind 7373 + 7374 on first LAN IPv4 (169.254 last), UDP 7372 on INADDR_ANY\n"
          "re-arm nks4 retry if still not loaded", X, y, W, 60, "net", S)
    y += 75
    p.box("s11", "11. startup complete",
          "unlink .boot if no deferred load pending; stop kmsg drainer + final snapshot", X, y, W, 45, "daemon", S)
    y += 60
    p.box("s12", "12. enter main select() loop  ->", "see right-hand lanes", X, y, W, 40, "daemon", S)

    chain = ["s1", "s2", "q_boot", "s3", "q_nomod", "s4", "s5", "s6", "s7", "q_fbc", "s8", "s9", "s10", "s11", "s12"]
    for a, b in zip(chain, chain[1:]):
        p.edge(a, b, "no" if a.startswith("q_") else "", "flow")
    p.edge("q_boot", "r_boot", "yes", "flow")
    p.edge("q_nomod", "r_nomod", "yes", "flow")
    p.edge("q_fbc", "r_fbc", "yes", "flow")
    p.edge("r_boot", "s3", "continue", "flow", extra="dashed=1;")
    p.edge("r_nomod", "q_fbc", "modules skipped", "flow", extra="dashed=1;")
    p.edge("l_nr", "s1", "", "flow")
    p.edge("l_r", "s1", "", "flow")

    # ---- main loop deferred tasks (right)
    p.lane("L_def", "Main loop - deferred module work", 620, 60, 660, 760, "kmod")
    Dd = "p2_L_def"
    p.box("t_gate", "Boot gate  (update_boot_state, 1/s, one-way latch)",
          "BOOT=1: mutating cmds -> ERR BOOTING; STATE MODE/EDITCTX forced 0;\nstream shows boot splash + progress bar\n"
          "clears on ANY of:  (a) eva_mode reading stable 600 ms + 500 ms re-check\n"
          "  (b) lowest-PID Eva alive >= 180 s   (c) UI rendered: nonblack% + distinct colours\n"
          "on clear: re-run pick_cpu_affinity",
          640, 100, 620, 105, "daemon", Dd)
    p.box("t_nks4", "nks4_inject retry  (1/s, deadline 120 s from FIRST retry)",
          "OA Live (sysfs initstate, private sysfs mount if /sys absent) -> load -> nks4_recovered()\n"
          "permanent failure or deadline -> nks4_give_up(): /dev/rtf5 degraded fallback\n"
          "  + append HD/ScreenRemote/rtf5_fallback.log",
          640, 220, 620, 80, "kmod", Dd)
    p.box("t_mph", "mode_page_hook.ko  (once, Nautilus only, after nks4 loaded)",
          "kallsyms HandleSwitchEvent -> target= ; failure is logged, MODE_LIT/PAGE_LIT stay screen-derived",
          640, 315, 620, 55, "kmod", Dd)
    p.box("t_pommi", "sm_poMMI autodetect  (1/s until verified write or deadline)",
          "elf32_find_symbol(/korg/Eva/Eva .symtab) -> write /sys/module/eva_mode/parameters/sm_pommi_addr\n"
          "-> read back to verify. Deadline clock starts when the file first exists. Status in MODE_DETAIL.",
          640, 385, 620, 70, "kmod", Dd)
    p.box("t_midi", "midi_bridge load  (once EVA UI ready)",
          "fb_metrics(): nonblack% >= threshold AND distinct colours >= min for N consecutive seconds\n"
          "-> wait_for_oa_live -> kallsyms (MidiInPortGeneric7Receive, RegisterMidiInPort, RegisterMidiOutPort)\n"
          "-> init_module(tap_shared=1 ...) -> open /proc/.midi_in -> fork/execl midi_tcp -> connect loopback\n"
          "-> unlink .boot when nothing else is pending.  Failure: MIDI=0 in discovery, ERR MIDI_NOT_LOADED",
          640, 470, 620, 100, "kmod", Dd)
    p.box("t_resp", "midi_tcp respawn", "if helper died: re-fork + one 200 ms connect per pass, backoff x3 up to max",
          640, 585, 620, 50, "proc", Dd)
    p.box("t_ip", "IP change  (every 10 s)",
          "drop stream client + ctrl, close listeners, rebind on new IP (or close if link down)\n"
          "rewrite durable .boot, then retry any module that is still unavailable",
          640, 650, 620, 65, "net", Dd)
    p.edge("t_nks4", "t_mph", "loaded + NAUTILUS", "flow")
    p.edge("t_midi", "t_resp", "", "flow")

    p.lane("L_house", "Main loop - per-tick housekeeping", 620, 840, 660, 420, "daemon")
    Hh = "p2_L_house"
    p.box("h_frame", "Frame tick", "Change mode: send at negotiated fps if changed (v2 rows / v3 rect,\nbyte-rate capped). Pull mode: answer 0xFF / 0xFE; deferred pull retried each tick.",
          640, 880, 620, 60, "daemon", Hh)
    p.box("h_ctrl", "Control I/O", "accept into ctrl_pending slots (1 s line deadline); persistent session\nre-validated every iteration against current owner IP",
          640, 955, 620, 55, "daemon", Hh)
    p.box("h_pump", "Pumps", "cc_flush (7 ms CC throttle), nks4_analog_ramp_pump (TEMPO/DAMPER),\nbtn_held_pump (BTN_DOWN auto-release 15 s), sysex_poll",
          640, 1025, 620, 55, "daemon", Hh)
    p.box("h_wd", "1 s timers", "check_mirror_flag, stuck-chord watchdog (pad held 10 s -> note-off),\nscreensaver sampling (5 s), Nautilus shadow refresh 5 Hz",
          640, 1095, 620, 55, "daemon", Hh)
    p.box("h_exit", "SIGTERM / SIGINT -> graceful shutdown",
          "finish ramps, release held buttons, deliver pending SYSEX, close sockets,\nkill midi_tcp, unload our modules, zero fb0, restore fbcon cursor",
          640, 1165, 620, 60, "korg", Hh)

    p.edge("s12", "L_def", "", "flow")
    p.edge("s12", "L_house", "", "flow")

    # ---- client session sequence (far right)
    p.lane("L_seq", "Typical client session", 1310, 60, 670, 1200, "client")
    Q = "p2_L_seq"
    lifelines = [("Client", 1330), ("UDP 7372", 1440), ("TCP 7373", 1550), ("TCP 7374", 1660),
                 ("midi_tcp 9875", 1770), ("kernel / OA", 1880)]
    for i, (n, x) in enumerate(lifelines):
        p.vertex("ll%d" % i, "<b>%s</b>" % escape(n), x, 100, 95, 35,
                 "rounded=1;whiteSpace=wrap;html=1;fillColor=#dae8fc;strokeColor=#6c8ebf;fontSize=11;", Q)
        p.vertex("lb%d" % i, "", x + 46, 135, 2, 1100,
                 "line;direction=south;html=1;strokeColor=#999999;dashed=1;", Q)
    msgs = [
        (0, 1, "KSCR?"), (1, 0, "SP CP MIDI FAMILY PROTO FMT GEOM"),
        (0, 2, "hello v3, mode, fps, user, pass"), (2, 0, "KSCR 00 w h fmt bpp enc [palette]"),
        (2, 0, "first full rect, then deltas"),
        (0, 3, "CTRL_PERSIST (owner IP)"), (0, 3, "STATE / MODE_DETAIL (poll until BOOT=0)"),
        (3, 5, "TOUCH/BTN -> /proc/.nks4inject"), (5, 2, "UI changes -> next rect"),
        (0, 3, "MIDI_SEND / SYSEX"), (3, 5, "/proc/.midi_in"),
        (0, 4, "raw MIDI (no auth)"), (4, 5, "/proc/.midi_in"), (5, 4, "/proc/.midi_ring"), (4, 0, "MIDI out + SysEx chunks"),
        (0, 2, "new client connects"), (2, 3, "old owner revoked -> persistent ctrl closed"),
    ]
    yy = 160
    for i, (a, b, lbl) in enumerate(msgs):
        xa = lifelines[a][1] + 47
        xb = lifelines[b][1] + 47
        sa = p.vertex("ma%d" % i, "", xa, yy, 1, 1, "point;html=1;", Q)
        sb = p.vertex("mb%d" % i, "", xb, yy, 1, 1, "point;html=1;", Q)
        kind = "net" if 5 not in (a, b) else "proc"
        p.edge("ma%d" % i, "mb%d" % i, lbl, kind, extra="edgeStyle=none;verticalAlign=bottom;labelPosition=center;")
        yy += 62 if i in (4, 6, 8, 10, 14) else 55
    return p


# ===================================================================== PAGE 3
def table(p, cid, title, x, y, cols, rows, colw, rowh, hdr_kind):
    f, s = LANE_COL[hdr_kind]
    p.text(cid + "_t", "<b style='font-size:14px'>%s</b>" % escape(title), x, y, sum(colw), 24)
    y += 28
    cx = x
    for j, c in enumerate(cols):
        p.vertex("%s_h%d" % (cid, j), "<b>%s</b>" % escape(c), cx, y, colw[j], 30,
                 "whiteSpace=wrap;html=1;fontSize=11;fillColor=%s;strokeColor=%s;" % (f, s))
        cx += colw[j]
    y += 30
    for i, r in enumerate(rows):
        h = rowh[i] if isinstance(rowh, list) else rowh
        cx = x
        for j, c in enumerate(r):
            fill = "#ffffff" if i % 2 == 0 else "#f7f7f7"
            p.vertex("%s_r%dc%d" % (cid, i, j), escape(c).replace("\n", "<br>"), cx, y, colw[j], h,
                     "whiteSpace=wrap;html=1;fontSize=11;align=left;verticalAlign=top;spacingLeft=4;"
                     "fillColor=%s;strokeColor=#bbbbbb;%s" % (fill, "fontStyle=1;" if j == 0 else ""))
            cx += colw[j]
        y += h
    return y


def page_scenarios():
    p = Page("p3", "3. Scenarios, degraded modes & models", 2000, 1500)
    p.text("title", "<b style='font-size:18px'>Operating scenarios: degraded/recovery modes and Kronos vs Nautilus</b>",
           20, 0, 1500, 30)
    y = table(p, "deg", "Degraded / recovery modes (what fails -> what still works)", 20, 50,
              ["Condition", "Detected by", "Effect", "Client-visible result"],
              [
                  [".boot present at start", "stat(.boot) - previous boot never reached 'startup complete'",
                   "no kernel modules this boot; .boot cleared if this boot succeeds", "stream + RO ctrl work; front panel, KEY, MIDI unavailable; next boot retries"],
                  ["_nomod kill-switch", "dir /korg/rw/HD/_nomod exists (created over FTP)",
                   "no kernel modules on any boot", "as above, permanently; use before Korg OS update / Factory Restore"],
                  [".fbcurve calibration", "file /korg/rw/screenremote/.fbcurve",
                   "logs fb curve to fbcurve.log; midi_bridge never loads", "MIDI=0; everything else normal"],
                  ["nks4_inject given up", "kallsyms miss, init_module error, OA not Live in 120 s",
                   "TOUCH*/BUTTON/CHORD/WHEEL/SLIDER/VSLIDER -> /dev/rtf5 (UI-mirror only); logged to rtf5_fallback.log",
                   "transport/TAP_TEMPO/SMPL silently no-op; KNOB JOYSTICK VECTOR RIBBON AFTERTOUCH PEDAL FOOTSWITCH DAMPER TEMPO PADCHORD BTN* -> ERR NKS4_NOT_LOADED; unmapped names -> ERR RTF5_UNSUPPORTED"],
                  ["vkbd.ko unavailable", "/proc/.vkbd never appears (2 s)",
                   "KEY uses /dev/uinput virtual device", "KEY works unless a real USB keyboard already holds EVA's slot"],
                  ["eva_mode unresolved", "/proc/.eva_mode RESOLVED=0 (STAGE=find_task | read_sm_pommi | read_modemgr_ptr)",
                   "pixel mode detection (mode_detect_refs.h), then last BUTTON mode", "STATE works; EDITCTX=2 impossible; MODE_DETAIL SOURCE=pixel"],
                  ["midi_bridge not loaded", "symbols missing / OA not Live / load error / still booting",
                   "no /proc/.midi_in, no midi_tcp, port 9875 absent", "discovery MIDI=0; ERR MIDI_NOT_LOADED; MIDI_STATUS MIDI_LOADED=0"],
                  ["midi_tcp died", "midi_cap_fd lost", "respawn with growing backoff", "MIDI_SEND still works; SYSEX/hub down until respawn"],
                  ["mode_page_hook failed (Nautilus)", "load/kallsyms failure", "MODE_LIT/PAGE_LIT still from on-screen popup detection", "slower LIT refresh only"],
                  ["Boot gate open (BOOT=1)", "none of the 3 clear signals yet", "mutating cmds rejected; MODE/EDITCTX forced 0; boot splash composited",
                   "ERR BOOTING; poll STATE until BOOT=0"],
                  ["IP changed / link down", "find_lan_ip() every 10 s", "listeners closed + rebound; client and owner dropped", "reconnect + re-authenticate"],
              ],
              [230, 380, 480, 700], [45, 45, 45, 75, 45, 50, 45, 45, 45, 45, 45], "korg")

    y = table(p, "mdl", "Kronos vs Nautilus (FAMILY from fb1 bpp, MODEL from DMI board)", 20, y + 40,
              ["Aspect", "Kronos (1 / X / 2 / 3)", "Nautilus (/ Nautilus AT)"],
              [
                  ["Framebuffer", "/dev/fb1 8bpp palette index, 800x600", "/dev/fb1 RGB565LE, 800x480 visible (600-row buffer); 8-bit shadow for heuristics"],
                  ["Stream protocol", "v2 and v3 (v3: INDEX8 + palette, PackBits)", "v3 only (v2 hello -> status 0x03), deflate via miniz"],
                  ["Byte-rate cap", "unlimited (PCIe NIC)", "24000 kbps token bucket (USB2 NIC shares xHCI with NKS4 link)"],
                  ["VGA mirror", "MIRROR_ON copies fb1 -> fb0 + screensaver", "ERR MIRROR_UNSUPPORTED"],
                  ["Boot screen", "composite boot_splash.bin + progress bar (panel MCU draws it, not fb1)", "Eva draws own artwork into fb1; only the progress bar is composited"],
                  ["MODE / PAGE LEDs", "n/a (discrete mode buttons)", "STATE MODE_LIT/PAGE_LIT from popup pixels (lit_detect_refs.h) + mode_page_hook.ko"],
                  ["Touch mapping", "touch_x 10/813, touch_y 20/638", "touch_x 24/857, touch_y 29/570 (unless set in cfg)"],
                  ["midi_bridge", "default params", "nautilus=1 param"],
                  ["CPU topology", "4 CPUs / 2 cores / 2 threads (Atom); Kronos 3: 4/4/1", "4 / 4 / 1 (Celeron); daemon pinned off RTAI cores"],
              ],
              [230, 700, 860], 40, "net")

    # build pipeline
    by = y + 50
    p.text("bp_t", "<b style='font-size:14px'>Build &amp; packaging pipeline (build host, not the Windows dev box)</b>", 20, by, 1700, 24)
    by += 35
    nodes = [
        ("b1", "Kernel module sources", "vkbd / nks4_inject / midi_bridge /\neva_mode / mode_page_hook .c", "kmod"),
        ("b2", "make -f Makefile.module", "against linux-kronos 2.6.32.11\n(korg_kronos_defconfig)", "kmod"),
        ("b3", "patch_init_offset.py", "struct module init @0xd4\n(no-op on correct tree)", "kmod"),
        ("b4", "xxd -i", "source/*_ko.h, midi_tcp_bin.h\n(+ optional boot_splash_data.h)", "fs"),
        ("b5", "make -C source", "gcc -m32 -static + miniz.o\n-> build/screenremote", "daemon"),
        ("b6", "PackageMaker", "build_package.py / build_auto.py\n-> signed USB package -> Kronos installer", "client"),
    ]
    bx = 20
    for cid, t, b, k in nodes:
        p.box(cid, t, b, bx, by, 260, 70, k)
        bx += 300
    for a, b in zip(nodes, nodes[1:]):
        p.edge(a[0], b[0], "", "flow")
    p.note("bp_n", "Related tools",
           "build_cleaner.py (Factory State Restore), build_unroot.py, sign_package.py, kronos_doctor.sh;\n"
           "tools/gen_lit_refs.py -> lit_detect_refs.h; tools/extract_boot_splash.py -> boot_splash.bin (user's own VSB)",
           20, by + 90, 1100, 50)
    return p


pages = [page_components(), page_boot(), page_scenarios()]
xml = ('<?xml version="1.0" encoding="UTF-8"?>\n<mxfile host="app.diagrams.net" type="device" version="24.0.0">'
       + "".join(pg.xml() for pg in pages) + "</mxfile>\n")
with open(OUT, "w", encoding="utf-8") as fh:
    fh.write(xml)
print("wrote", OUT, len(xml), "bytes")
