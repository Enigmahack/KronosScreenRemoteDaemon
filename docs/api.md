# KronosScreenRemoteDaemon - API Reference

**Applies to screenremote 3.1.3.** This document describes every network interface exposed by the `screenremote` daemon: the stream port, the control port, and the UDP discovery probe. All multi-byte integer fields are **little-endian** unless otherwise noted. Client-visible changes per release are listed in [Section 15](#15-changes-by-release); a client being written today should implement stream protocol **v3** ([3.0](#30-choosing-a-protocol-version), [4.5](#45-protocol-v3---native-pixel-stream-302)).

---

## Table of contents

1. [Ports and addressing](#1-ports-and-addressing)
2. [UDP discovery](#2-udp-discovery)
3. [Stream port - connection and handshake](#3-stream-port---connection-and-handshake)
4. [Stream port - frame formats](#4-stream-port---frame-formats)
5. [Control port - overview and access control](#5-control-port---overview-and-access-control)
6. [Control port - session modes](#6-control-port---session-modes)
7. [Control port - command reference](#7-control-port---command-reference)
8. [MIDI bridge - port 9875](#8-midi-bridge---port-9875)
9. [Button name reference](#9-button-name-reference)
10. [Analog device code reference](#10-analog-device-code-reference)
11. [SYSINFO field reference](#11-sysinfo-field-reference)
12. [Authentication internals](#12-authentication-internals)
13. [Error handling and disconnection](#13-error-handling-and-disconnection)
14. [Implementation limits](#14-implementation-limits)
15. [Changes by release](#15-changes-by-release)

---

## 1. Ports and addressing

| Transport | Default port | Configurable | Purpose |
|-----------|-------------|--------------|---------|
| TCP | 7373 | Yes (`stream_port` in config) | Framebuffer stream |
| TCP | 7374 | Yes (`ctrl_port` in config) | Remote control |
| UDP | 7372 | No | LAN discovery |
| TCP | 9875 | No | MIDI bridge; one external client, no auth required; see [Section 8](#8-midi-bridge---port-9875) |

The daemon binds the stream and control ports to the first usable LAN IPv4 address it finds (skipping loopback; a link-local 169.254.x.x address is used only when no other address is available, e.g. a direct cable to a host with no DHCP). If no LAN interface is up, it waits and retries every 5 seconds. The UDP discovery socket always binds to `INADDR_ANY`.

The daemon accepts only **one stream client at a time**. A new stream connection replaces the existing one.

---

## 2. UDP discovery

Used to locate the daemon on the local network without prior knowledge of its stream and control port numbers.

### Request

Send the 5-byte ASCII string `KSCR?` to UDP port 7372 (broadcast or unicast).

```
Offset  Size  Value
0       5     "KSCR?" (ASCII, no null terminator required)
```

Any payload longer than 5 bytes is accepted as long as the first 5 bytes match.

### Response

The daemon replies to the sender's address and port with a newline-terminated ASCII string.

```
KSCR SP=<stream_port> CP=<ctrl_port> MIDI=<0|1> FAMILY=<KRONOS|NAUTILUS> PROTO=3 FMT=<INDEX8|RGB565LE> GEOM=<w>x<h>\n
```

Examples:

```
KSCR SP=7373 CP=7374 MIDI=1 FAMILY=KRONOS PROTO=3 FMT=INDEX8 GEOM=800x600\n
KSCR SP=7373 CP=7374 MIDI=1 FAMILY=NAUTILUS PROTO=3 FMT=RGB565LE GEOM=800x480\n
```

`PROTO`, `FMT` and `GEOM` were added in 3.0.2 (older daemons omit them). `FMT` is the
native pixel format the v3 stream will deliver and `GEOM` its visible geometry - a
client can tell from discovery alone whether it needs the v3 handshake (any daemon
reporting `FMT=RGB565LE` refuses v2 clients, see 3.4).

Port numbers are decimal ASCII. `MIDI=1` indicates the MIDI injection module loaded successfully; `MIDI=0` means MIDI functionality is unavailable. `FAMILY` identifies the device family (see the [`MODEL`](#model) command for the finer-grained model code and CPU string, not worth the extra bytes on a LAN broadcast) - lets a client branch on device family before it even opens the stream or control socket. There is no authentication on discovery; the daemon always responds.

---

## 3. Stream port - connection and handshake

### 3.1 TCP connection

Connect to the stream port (default 7373). The daemon applies a **5-second receive timeout** for the duration of the handshake. After a successful handshake the timeout is cleared.

The daemon sets `TCP_NODELAY` and enlarges the send buffer to 512 KB (using `SO_SNDBUFFORCE`, which requires the daemon to run as root) to avoid write-stall fragmentation on 480 KB frames.

### 3.0 Choosing a protocol version

The hello's version byte selects one of two stream protocols. Everything else about the connection (ports, authentication, control port, MIDI) is identical.

| | v2 (`0x02`) | v3 (`0x03`, 3.0.2+) |
|---|---|---|
| Pixel data | 8-bit palette indices + a 256-entry palette | The hardware's native format: `INDEX8` + palette on Kronos, `RGB565LE` on Nautilus |
| Geometry | The framebuffer's (800x600 on both) | The **visible panel** (800x600 Kronos, 800x480 Nautilus) |
| Frame unit | Full frame, or a band of whole rows | Any rectangle; a full frame is the rect (0,0,w,h) |
| Compression | PackBits | raw / PackBits / zlib-deflate, per frame |
| Works on Kronos | yes | yes |
| Works on Nautilus | **no** - refused with status `0x03` | yes |
| Daemons | all | 3.0.2+ (older daemons answer a v3 hello with status `0x01`) |

**New clients should implement v3 only.** It is a superset: on a Kronos it delivers the same `INDEX8` pixels and palette as v2, just as rects. Keep v2 only if you must talk to a pre-3.0.2 daemon. A client can learn which it needs before connecting from the [UDP discovery](#2-udp-discovery) reply (`PROTO=3 FMT=... GEOM=...` present = 3.0.2+), and the daemon's failure statuses `0x03`/`0x04` say exactly which direction a mismatch is in.

### 3.2 Client hello

Send immediately after the TCP connection is established.

```
Offset  Size  Field
0       4     Magic: ASCII "KSCR"  (0x4B 0x53 0x43 0x52)
4       1     Protocol version: 0x02 (legacy, section 3.3/4) or 0x03 (native, section 4.5)
5       1     Stream mode (see below)
6       1     Requested FPS (1-15; 0 = use server maximum)
7       1     ulen: username length in bytes (1-64)
8       1     plen: password length in bytes (0-128)
9       ulen  Username (UTF-8, not null-terminated)
9+ulen  plen  Password (UTF-8, not null-terminated)
```

**Stream mode values:**

| Value | Name | Description |
|-------|------|-------------|
| `0x01` | Pull | Client requests each frame explicitly by sending `0xFF` |
| `0x02` | Change | Server pushes frames at the negotiated rate when the display changes |

The server clamps FPS to a maximum of 15. If `fps` is 0 the server uses 15.

### 3.3 Server response - success

```
Offset  Size  Field
0       4     Magic: "KSCR"
4       1     Status: 0x00 (OK)
5       2     Display width in pixels, little-endian (typically 800)
7       2     Display height in pixels, little-endian (typically 600)
9       768   Palette: 256 entries x 3 bytes each (R, G, B), 8 bits per channel
```

Total success response: **777 bytes**.

The palette is the Kronos hardware palette and does not change at runtime. It must be applied by the client to decode 8bpp pixel values to RGB.

**v2 is only offered on hardware whose framebuffer really is 8-bit indexed** (Kronos
1/X/2). The Nautilus framebuffer is RGB565 truecolor with no palette at all (see
`kronosology/docs/hardware/nautilus_color_palette.md`, "Round 6"); a v2 hello there
is refused with status `0x03`. Use v3 (section 4.5) - it is the same handshake with
version byte `0x03` and works on every model.

### 3.4 Server response - failure

```
Offset  Size  Field
0       4     Magic: "KSCR"
4       1     Status code (see below)
```

**Status codes:**

| Code | Meaning |
|------|---------|
| `0x00` | OK (success path) |
| `0x01` | Generic handshake rejection: failed authentication, bad magic, bad username/password lengths, an invalid stream-mode byte, or (pre-3.0.2 daemons) an unsupported version. The daemon has no account lockout and no auth rate limit - a client may retry immediately. |
| `0x02` | User not found (no authentication backend recognised the username) |
| `0x03` | `FORMAT_NEEDS_NEWER_VERSION` - the version was accepted but this hardware's pixel format cannot be carried in it (v2 hello on RGB565 hardware). Reconnect with `ver_max`. |
| `0x04` | `VERSION_MISMATCH` - the hello's version byte is outside the range this daemon supports. |

Statuses `0x03` and `0x04` are followed by two more bytes so a client can tell whether it
is too old or too new, and say so:

```
Offset  Size  Field
0       4     Magic: "KSCR"
4       1     Status: 0x03 or 0x04
5       1     ver_min: lowest hello version this daemon accepts (0x02)
6       1     ver_max: highest hello version this daemon accepts (0x03)
```

(3.0.1 and earlier answered an unknown version with plain `0x01`, indistinguishable from
an authentication failure; a bad magic still does.)

On any failure the server closes the connection immediately after sending the 5-byte error response.

---

## 4. Stream port - frame formats

After a successful handshake the server begins sending frames. All frames, in both protocol versions, start with a 4-byte little-endian length prefix covering everything after it.

Sections 4.1-4.4 describe the **v2** frame formats (index8 only; the client uses the length value to tell a full frame from a dirty-rect update). Section 4.5 describes **v3**, where every frame is self-describing.

Let `F = width * height` (v2 frame size in bytes, e.g. 480000 for 800x600).

### 4.1 Full frame

Sent when:
- The stream is in Pull mode and the client sends `0xFF`.
- Change mode and no prior frame has been sent yet (first frame after connect).
- Change mode and the PackBits-encoded dirty region would be >= `F` bytes (degenerate case).
- The client sends `REFRESH` on the control port.

```
Offset  Size      Field
0       4         len = F (little-endian)
4       F         Pixel data: raw 8bpp, row-major, left-to-right top-to-bottom
```

Each byte is an index (0-255) into the palette received during the handshake.

### 4.2 Dirty-rect update (Change mode only)

Sent when Change mode detects that only a contiguous band of rows has changed and the compressed payload is smaller than a full frame.

```
Offset  Size      Field
0       4         len = 4 + rle_bytes (little-endian); always < F
4       2         first_row: index of the first changed row (little-endian)
6       2         row_count: number of consecutive changed rows (little-endian)
8       rle_bytes PackBits-compressed pixel data for rows [first_row, first_row+row_count)
```

The client can distinguish a dirty-rect update from a full frame because `len < F`. A full frame always has `len == F`.

**Dirty-rect decoding steps:**

1. Read `first_row` and `row_count`.
2. Decompress `rle_bytes` of PackBits data to obtain `row_count * width` raw bytes.
3. Write those bytes into the client's framebuffer starting at `first_row * width`.
4. Rows outside the updated band are unchanged from the previous frame.

### 4.3 PackBits encoding

The encoding follows standard PackBits (Apple/TIFF variant):

| Header byte range | Meaning |
|-------------------|---------|
| `0x00` - `0x7F` | Literal run: the next `header + 1` bytes are literal pixel values |
| `0x81` - `0xFF` | Repeat run: repeat the next byte `257 - header` times |
| `0x80` | NOP - never emitted by this implementation |

Worst-case expansion is approximately 1/128 overhead (one extra header byte per 128 literal bytes), so the compressed output is at most `n + ceil(n/128)` bytes for input of `n` bytes.

### 4.4 Pull mode frame request (v2)

In Pull mode the client controls frame delivery by sending single-byte commands on the stream socket.

```
0xFF  - request one full frame
```

Any other byte, or a closed connection, causes the server to drop the client. (v3 adds `0xFE`, see 4.5.)

### 4.5 Protocol v3 - native pixel stream (3.0.2+)

v3 exists because the Nautilus framebuffer is **RGB565 little-endian truecolor**: Eva
renders its UI in RGB888 and converts to RGB565 in-process, and never programs a
palette into the display driver, so there is nothing an 8-bit index stream could
carry. v3 ships the framebuffer exactly as the hardware holds it and leaves all
conversion to the client; the daemon only crops to the visible panel, finds the
changed rectangle and compresses it. v3 works on every model (on a Kronos it
delivers the same INDEX8 pixels + palette as v2, just in rect form).

**Hello**: identical to 3.2 with version byte `0x03`.

**Success response**:

```
Offset  Size  Field
0       4     Magic: "KSCR"
4       1     Status: 0x00
5       2     Visible width, LE16   (800)
7       2     Visible height, LE16  (600 on Kronos, 480 on Nautilus - the physical panel;
              the Nautilus driver's 600-row buffer is never drawn below row 480)
9       1     fmt:   0 = INDEX8 (1 byte/pixel palette index)
                     1 = RGB565LE (2 bytes/pixel, little-endian, RRRRRGGGGGGBBBBB)
10      1     bpp:   8 or 16 (bits per pixel of fmt)
11      1     enc:   the encoder this daemon uses for rect data (informational - a
                     client must still switch on each frame's own enc byte):
                     1 = PackBits (Kronos), 2 = deflate (Nautilus)
12      1     flags: reserved, 0
13      768   Palette 256 x RGB8 - PRESENT ONLY IF fmt == 0
```

Failure responses are as in 3.4.

**Frames** (both modes). Every v3 frame is one rectangle:

```
Offset  Size  Field
0       4     payload_len, LE32 (everything after this field)
4       1     enc: 0 = raw, 1 = PackBits (byte-wise, section 4.3), 2 = zlib/deflate
              (RFC 1950 stream: zlib header + deflate + adler32 - `zlib.decompress()`
              in Python, `InflaterInputStream`/`ZLibStream` elsewhere)
5       2     x0, LE16
7       2     y0, LE16
9       2     w,  LE16
11      2     h,  LE16
13      ...   data: w*h*bpp/8 bytes after decoding, row-major, rows of w pixels,
              no padding. The client copies it into its own w x h canvas at (x0,y0).
```

A full frame is the rect `(0, 0, width, height)`. The daemon promotes any update
covering more than 75% of the screen to a full frame; an encoder that would expand
the data falls back to `enc=0`. `w = h = 0` is an explicit "nothing changed" reply
(only ever sent in response to a pull-mode `0xFE`).

**Pull mode requests** (v3):

```
0xFF  - send a full frame
0xFE  - send the delta since the last frame this client received (empty rect if unchanged)
```

Every request receives exactly one reply; the daemon never coalesces or drops one.

**Byte-rate cap.** On the Nautilus the only network path is a USB2 ethernet adapter
that shares the single xHCI bus (and its interrupt core) with the NKS4 front-panel
link carrying every panel video flush and all USB-MIDI. The daemon therefore rate-
limits v3 output with a token bucket (default 24000 kbps on Nautilus, unlimited on
Kronos; `stream_max_kbps=` in `screenremote.cfg`). Under the cap a change-mode
client simply sees a lower frame rate - nothing is dropped, an undelivered change
stays pending and is re-diffed next tick - and a pull request is answered as soon
as tokens accrue. The first frame after connect is a full frame.

**Measured on a real Nautilus (3.0.2, 2026-09-20)**: raw 800x480 RGB565 = 768000
bytes; a full frame deflates to 47-210 KB depending on the page (photo-heavy PROGRAM
pages are the worst case); UI-only rect updates are 40 bytes (cursor blink, sent raw)
to ~40 KB. 36 s of continuous page switching averaged ~246 kbps. Daemon CPU on the
N3160: 0.1% idle, ~2% with an idle change-mode client at 15 fps (the Nautilus UI
repaints a small cursor every tick), ~6% during page switching; ~29 ms to deflate a
worst-case full frame. Rects of <= 512 bytes are always sent raw (`enc=0`).

Reference implementation: `tools/kscr_v3_client.py` (stdlib only).

#### 4.5.1 Worked example

A Nautilus, change mode. Handshake success response (13 bytes, no palette because `fmt=1`):

```
4B 53 43 52  00  20 03  E0 01  01  10  02  00
K  S  C  R   ok  w=800  h=480  fmt bpp enc flags
                                RGB565LE 16 deflate
```

First frame - a full 800x480 RGB565 rect, deflated (209882 payload bytes on a PROGRAM page):

```
DA 33 03 00        len = 0x000333DA = 209882 (the 9-byte rect header + 209873 data bytes)
02                 enc = 2 (zlib)
00 00  00 00       x0 = 0, y0 = 0
20 03  E0 01       w = 800, h = 480
78 01 ...          data: zlib stream; inflates to exactly 800*480*2 = 768000 bytes
```

A later delta - the UI's 2x48 px cursor blink, sent raw because it is under 512 bytes:

```
C9 00 00 00        len = 201
00                 enc = 0 (raw)
31 00  42 00       x0 = 49, y0 = 66
02 00  30 00       w = 2, h = 48
xx xx xx xx ...    192 bytes: 48 rows x 2 px x 2 bytes, no padding
```

A `0xFE` poll with nothing changed: `09 00 00 00  00  00 00 00 00  00 00 00 00` (len 9, raw, empty rect).

#### 4.5.2 Client implementation outline

```
hello(ver=3, mode, fps, user, pass)
rsp = read(5); if rsp[4] != 0: (if 3 or 4: read(2) -> ver_min, ver_max) -> report and stop
w, h, fmt, bpp, enc, flags = read(8)
palette = read(768) if fmt == 0 else None
canvas = bytearray(w * h * bpp/8)          # native pixels, client-side composite

loop:
    if pull mode: send(0xFF first time, then 0xFE or 0xFF as you like)
    len = read_u32(); pl = read(len)
    enc, x0, y0, rw, rh = pl[0], u16(pl[1]), u16(pl[3]), u16(pl[5]), u16(pl[7])
    data = pl[9:]
    if rw == 0 or rh == 0: continue         # explicit "unchanged" (0xFE reply only)
    if enc == 2: data = inflate(data)       # zlib/RFC 1950
    if enc == 1: data = packbits_decode(data, rw*rh*bpp/8)
    copy data row by row into canvas at (x0, y0), row pitch rw*bpp/8
    present(canvas):
        fmt 0: rgb = palette[index]
        fmt 1: v = u16le; r = v>>11; g = (v>>5)&63; b = v&31
               R = (r<<3)|(r>>2); G = (g<<2)|(g>>4); B = (b<<3)|(b>>2)   # replicate high bits, don't just shift
```

Notes for implementers:

- The first frame after a successful handshake is always a full-canvas rect, so `canvas` never needs a "valid" flag. If you ever see a partial rect before any full one (should not happen), request `REFRESH` on the control port or send `0xFF`.
- Rects never overlap the previous frame's content incorrectly - each one is a complete replacement of its area, in the same coordinate system as the canvas. Apply them in order.
- Rect bounds are always within `(w, h)`; a defensive client should still clip.
- `len` in the frame prefix is the total payload including the 9-byte rect header - read `len` bytes, then parse.
- `enc` in the handshake is what the daemon *prefers*; individual frames can still arrive as `enc=0` (tiny rects, or when compression would expand). Always switch on the frame's own byte.
- Change mode at 15 fps with the byte-rate cap engaged simply delivers fewer frames; there is no "dropped frame" signal because nothing is dropped - the next rect covers everything that changed since the last one you received.
- Change mode backs off on a static screen (both protocol versions): after 30 consecutive unchanged diffs (2 s at 15 fps) the daemon compares the screen 5 times a second instead of at the session's fps. Any detected change, and any mutating control command, restores the full rate immediately. The only visible effect is that the first frame of a change made on the unit's own panel after a quiet period can arrive up to 200 ms late.
- `REFRESH` on the control port forces the next change-mode tick to send a full-canvas rect (both protocol versions).

---

## 5. Control port - overview and access control

### 5.1 Purpose

The control port accepts text-line commands (newline-terminated, `\n`) that inject touch events, button presses, wheel ticks, key events, and query daemon state.

### 5.2 Access control

The daemon enforces a strict IP-based access control rule for commands that mutate state or inject input:

- After a stream client successfully authenticates, **only connections from that client's IP address** are accepted for these commands on the control port.
- If no stream client is connected, these commands are rejected from every IP (there is no owner to match against).
- A rejected connection is immediately closed with no response.

A client must authenticate on the stream port before it can use ownership-gated control commands.

**Read-only allowlist exception.** A short list of read-only, informational commands - `LASTTOUCH`, `PADMAP_LIST`, `PADMAP_STATE`, `PIXEL`, `REGION`, `PALETTE`, `STATE`, `MODE_DETAIL`, `VERSION`, `MODEL`, `SYSINFO` - is answered from **any** IP, regardless of whether a stream client is connected or who owns it, and never upgrades to a persistent (`CTRL_PERSIST`) session. This lets a diagnostic/calibration tool (or a second observer) read live state concurrently with the owning client's own session. Every other command - anything that touches touch/button/wheel/slider/knob/MIDI injection, or `CTRL_PERSIST` itself - remains ownership-gated as above. Ownership-exemption and boot-time behavior are two separate things, though - see "Boot gate" below for which of these keep answering (and how) while the Kronos is still booting.

### 5.3 Command format

Commands are plain ASCII, newline-terminated (`\n`). Carriage returns are not stripped but should not be sent. Command names are case-sensitive (uppercase). Arguments are separated by single spaces.

---

## 6. Control port - session modes

### 6.1 One-shot mode (default)

Connect, send one command line, read the response, and the server closes the connection. This is the normal mode for individual commands.

### 6.2 Persistent mode

Send `CTRL_PERSIST\n` as the very first line after connecting. The server keeps the connection open and you may send further commands, one per line, receiving responses inline. A new `CTRL_PERSIST` connection replaces any previously open persistent connection.

In persistent mode the server reads commands with `O_NONBLOCK` and never blocks on the control socket, so slow or stalled clients do not affect stream delivery.

**Ownership is re-checked continuously, not just at connect time** - see Section 13's "Persistent-session ownership is re-validated continuously" note. A session can be closed by the server mid-use if the client that established it stops being the stream owner.

**TOUCH_MOVE coalescing.** Each touch injection is paced ~30ms apart (see `TOUCH`'s section below), so a fast drag gesture can enqueue `TOUCH_MOVE` commands faster than the daemon can pace them through `/proc/.nks4inject`. Processing every buffered move sequentially would delay the trailing `TOUCH_UP` (release) by the full backlog, producing a perceptible lag letting go of a note - live-confirmed 2026-07-14. To keep releases responsive, the persistent-mode reader coalesces `TOUCH_MOVE` into a single pending slot: consecutive `TOUCH_MOVE` lines overwrite the same slot instead of queuing, and the slot flushes (actually injects) as soon as a different command type arrives or the socket's read buffer is fully drained. Only `TOUCH_MOVE` is coalesced this way - every other command (including `TOUCH_UP`) is still processed in full, in order, one per line. A `TOUCH_MOVE` that gets overwritten before it flushes never gets its own `OK\n` reply (the flush that supersedes it runs with no reply socket); the move that does flush - whether because a later command interrupted it or because the buffer drained - gets a normal reply.

---

## 7. Control port - command reference

All commands respond with `OK\n` on success or `ERR\n` on invalid arguments, except where noted.

### 7.0 Front-panel injection architecture (as of 1.10.0)

`TOUCH*`, `BUTTON`, `CHORD`, `WHEEL`, `SLIDER`, `KNOB`, and `VSLIDER` no longer write raw packets to `/dev/rtf5`. Prior versions of this daemon injected events by writing directly to `/dev/rtf5`, the RTAI FIFO Eva reads front-panel events from. That worked well for touch and mode-select buttons but never reliably drove sequencer transport, tempo, or some MIDI-triggering touch actions - because `/dev/rtf5` is actually OA.ko's own **outbound** notification channel to Eva, not an input path. Genuine hardware events reach OA through a separate, internal route (`CSTGOmapNKSMsgHandler::ProcessNextNKSEvent()` pulling raw NKS4 commands and dispatching straight to `CSTGFrontPanel::Handle*`), so a synthetic rtf5 packet only ever fooled Eva's own UI-mirroring logic - it never touched the real OA-side action that channel was originally logging.

As of 1.10.0, these commands write to `/proc/.nks4inject`, exposed by a small companion kernel module (`nks4_inject.ko`, extracted from an embedded buffer and loaded early at startup) that calls OA's real `CSTGFrontPanel::HandleSwitchEvent` / `HandleTouchPanel` / `HandleRotary` / `HandleAnalogController` directly - the exact functions a physical press/touch/turn dispatches through. Injected events get the same response as hardware, independent of whatever mode Eva is currently in.

**If `nks4_inject.ko` is permanently given up on for this boot** (symbol resolution failure against `/proc/kallsyms`, the boot-safety kill-switch present, or OA never reaching the Live module state within the retry deadline), the daemon falls back to writing raw packets to `/dev/rtf5` - the old pre-1.10.0 path - for `TOUCH*`, `BUTTON`, `CHORD`, `WHEEL`, `SLIDER`, and `VSLIDER` only. This is a **degraded** fallback, not a substitute: it inherits every limitation described above (sequencer transport, `TAP_TEMPO`, `SMPL_REC`/`SMPL_START`, and some MIDI-triggering touch actions silently do nothing even though the daemon still replies `OK\n`, because rtf5 only reaches Eva's UI-mirroring code, never the real OA-side action). `KNOB`, `JOYSTICK`, `VECTOR`, `RIBBON`, `AFTERTOUCH`, `PEDAL`, `FOOTSWITCH`, `DAMPER`, `TEMPO`, `PADCHORD`, and `BTN`/`BTN_DOWN`/`BTN_UP` have no rtf5 equivalent (added after rtf5 was retired) and always return `ERR NKS4_NOT_LOADED\n` in fallback mode; a `BUTTON`/`CHORD` name with no historical rtf5 mapping returns `ERR RTF5_UNSUPPORTED\n` instead. Entering fallback is logged to stderr and appended to `/korg/rw/HD/ScreenRemote/rtf5_fallback.log` (FTP-visible) so a degraded boot is never silent - check that log (or watch for `ERR RTF5_UNSUPPORTED\n`/dead transport buttons) if front-panel control seems partially broken.

**Input validation policy.** Every numeric argument below is either **snapped** into its valid range or the request is **rejected outright** - never silently passed through out-of-range or forwarded to the kernel unchecked:
- A value with a natural nearest-valid interpretation (a slider/knob index, a 0-127 magnitude, a touch coordinate, a chord hold duration) is **clamped** to the nearest in-range value. `SLIDER 99 500` is accepted as `SLIDER 8 127`, not rejected.
- A value with no sensible "nearest" (an unrecognised button name, a `WHEEL` direction that isn't `CW`/`CCW`, a line that doesn't parse at all) is **rejected** with `ERR\n`.

---

### CTRL_PERSIST

Open a persistent control session.

```
Request:  CTRL_PERSIST\n
Response: (none - connection stays open)
```

Send this as the first and only command in the connection. The server does not reply; subsequent commands on the same connection are processed normally.

---

### MIRROR_ON

**Nautilus: unsupported.** Its motherboard video output has no display behind it, and the mirror's 15 Hz writes into uncached VESA memory measured 5.5% of a core for nothing, so on `FAMILY=NAUTILUS` `MIRROR_ON` replies `ERR MIRROR_UNSUPPORTED` and a stale `.mirror_enable` flag file is ignored (logged once at startup). Kronos units are unaffected (3.0.2+).

Enable the VGA mirror. Creates the flag file `/korg/rw/screenremote/.mirror_enable` and opens `/dev/fb0`. The daemon begins copying fb1 to fb0 on every main loop tick.

```
Request:  MIRROR_ON\n
Response: OK\n
```

---

### MIRROR_OFF

Disable the VGA mirror. Removes the flag file and closes `/dev/fb0` (zeroing it first so fbcon can resume).

```
Request:  MIRROR_OFF\n
Response: OK\n
```

---

### TOUCH

Simulate a complete touchscreen tap (pen-down then pen-up) at pixel coordinates.

```
Request:  TOUCH <x> <y>\n
Response: OK\n
          ERR\n                 (line does not parse as two integers)
          ERR NKS4_NOT_LOADED\n (nks4_inject.ko not loaded)
```

| Argument | Type | Range | Description |
|----------|------|-------|-------------|
| x | integer | 0 to width-1 | Horizontal pixel coordinate |
| y | integer | 0 to height-1 | Vertical pixel coordinate |

`width`/`height` are the **visible frame** the client was given in the handshake (`STREAM_GEOM`) - 800x600 on a Kronos, 800x480 on a Nautilus, whose framebuffer is still 800x600 but is never drawn below row 480. Coordinates outside that frame are **snapped** to the nearest edge, not rejected. This is the only place the two families differ for touch: the pixel-to-ADC mapping itself is identical on both (see TOUCH_DOWN/TOUCH_UP), so `TOUCH 400 200` means the same screen position on either machine. Before 3.0.3 the clamp used the raw framebuffer height, so a Nautilus accepted `y` up to 599 and answered `OK` for taps that landed off the physical panel. The resulting ADC-space event is delivered via `/proc/.nks4inject` straight into `CSTGFrontPanel::HandleTouchPanel` (see TOUCH_DOWN/TOUCH_UP for the ADC encoding) - the same function a physical finger dispatches through, so any conditional side effect a real touch has (including ones that trigger MIDI output) fires the same way here.

**Why every touch injection is paced ~30ms apart.** A zero-delay pen-down immediately followed by pen-up (or a burst of TOUCH_MOVE steps with no gap) reaches `HandleTouchPanel` only microseconds apart - two back-to-back `write()`s to `/proc/.nks4inject` - versus the tens of milliseconds a real finger's contact/scan naturally spans. Confirmed on hardware: a zero-delay drag across an on-screen knob collapsed into a single tap (the field got selected, but the value never changed) instead of scrubbing the value; the identical sequence paced ~30ms apart worked correctly end to end. This is the same behaviour class as `DAMPER`/`TEMPO` needing a real-time ramp instead of an instant jump (Section 7) - the touch/gesture state machine on the other end needs real elapsed time between samples, not just correct coordinates. The daemon now enforces a minimum ~30ms gap between every touch injection (`TOUCH`'s internal down+up pair, and each `TOUCH_DOWN`/`TOUCH_MOVE`/`TOUCH_UP` a client sends) regardless of how fast the client requests them, so `TOUCH` and multi-step drags both take slightly longer than before but land correctly. This pacing is also the suspected fix for touch-driven "Pads" chord widgets not triggering from injected taps - not yet hardware-confirmed for that specific case.

---

### TOUCH_DOWN

Send a pen-down event only.

```
Request:  TOUCH_DOWN <x> <y>\n
Response: OK\n
          ERR\n                 (line does not parse as two integers)
          ERR NKS4_NOT_LOADED\n
```

Arguments are the same as `TOUCH`. Use `TOUCH_DOWN` followed by zero or more `TOUCH_MOVE` calls and then `TOUCH_UP` to simulate a drag gesture.

---

### TOUCH_MOVE

Send a pen-move (drag) event.

```
Request:  TOUCH_MOVE <x> <y>\n
Response: OK\n
          ERR\n                 (line does not parse as two integers)
          ERR NKS4_NOT_LOADED\n
```

Arguments are the same as `TOUCH`. Should be sent between a `TOUCH_DOWN` and `TOUCH_UP`.

---

### TOUCH_UP

Send a pen-up event.

```
Request:  TOUCH_UP <x> <y>\n
Response: OK\n
          ERR\n                 (line does not parse as two integers)
          ERR NKS4_NOT_LOADED\n
```

Arguments are the same as `TOUCH`.

#### Touch event encoding (internal, `/proc/.nks4inject`)

```
TOUCH <event_type> <coord>\n
  event_type: 1 = pen-down, 2 = pen-up, 3 = pen-move
  coord:      v_adc | (h_adc << 8)
```

ADC values are computed from pixel coordinates using configurable touch calibration parameters (see [Section 14](#14-implementation-limits) for config keys):

```
cx = x + touch_x_offset          (default: 10)
cy = y + touch_y_offset          (default: 20)
h_adc = clamp(round(cx * 255 / touch_x_range), 0, 255)
v_adc = clamp(round(cy * 255 / touch_y_range), 0, 255)
```

With defaults (`touch_x_offset=10`, `touch_x_range=813`, `touch_y_offset=20`, `touch_y_range=638`), pixel (0,0) maps to approximately ADC (3,8) and pixel (799,599) maps to approximately ADC (254,247). The calibration parameters can be adjusted in `screenremote.cfg` if the touch response is misaligned on a particular unit.

**Horizontal is device-independent; vertical is not.** Eva converts ADC back to pixels in an 800x600 logical canvas on the Nautilus exactly as on a Kronos (both builds hardcode `/800` and `/600` in `CFormDlogGlobalCalibTouchPanel::ProcessLeftTop`/`ProcessRightBottom`, and `ScreenManager::GetScreenXMax`/`GetScreenYMax` return 799/599 on both), and horizontally that canvas reaches the panel 1:1 - so `touch_x_range`/`touch_x_offset` are the same on both families. Vertically the canvas is compressed by a display scaler (`ScreenManager::CreateScreens` maps it onto `PegRect{0,0,799,521}`) before it reaches the rows this daemon streams, so the vertical pair has to absorb that.

On a Nautilus the daemon substitutes all four values at startup, logging the substitution:

| key | Kronos | Nautilus |
|---|---|---|
| `touch_x_range` | 813 | **857** |
| `touch_x_offset` | 10 | **24** |
| `touch_y_range` | 638 | **570** |
| `touch_y_offset` | 20 | **29** |

All four are derived from hand calibrations on a live unit (2026-09-21), not from geometry ratios. Horizontal: `landed = 1.05418*x - 13.67`, and 857/24 holds to under 2 px over 0-799 - at the old 813/10 an `x` of 799 landed at 829, i.e. 30 px off the right edge of the panel. Vertical took three passes, converging on `landed = 1.04802*y - 10` measured against 544/18, giving 570/29, which holds to 1.35 px over 0-479. Setting any of these keys in `screenremote.cfg` suppresses that one substitution, so a per-unit override always wins.

**These values describe the daemon *and* Eva's own ADC-to-pixel step**, and Eva's half depends on `sm_aucTouchPanelMargin`, which the on-device **Global > Touch Panel Calibration** page rewrites. Re-running that calibration changes the mapping and invalidates these defaults - use the config overrides to re-tune if that happens.

History, vertical at y=479: 510 (3.0.2's 480/600 guess) landed ~37 px low; 638 (3.0.3's no-scaling cut) ~72 px high; 544 (first measured pass) ~13 px low; 570 lands it. The horizontal error was present throughout but masked by the much larger vertical one - a first calibration pass appeared to show x needing no correction, but those grid nodes had simply never been adjusted.

The Kronos values are deliberately left alone: they are long-standing, and this was measured on a Nautilus. They may carry the same horizontal error and are worth re-checking on a real Kronos.

`nks4_inject.ko` calls `CSTGFrontPanel::HandleTouchPanel(this, event_type, coord)` with these exact values - `this` resolved from OA's own `CSTGFrontPanel::sInstance`, `event_type`/`coord` passed through unmodified from the values above.

---

### PADCHORD

Play or release one of the 8 "Pads (touch to play)" chords, by pad index rather than by simulating a touch.

```
Request:  PADCHORD <pad_index> <velocity>\n
Response: OK\n
          ERR\n                 (line does not parse as two integers)
          ERR NKS4_NOT_LOADED\n (nks4_inject.ko not loaded)
```

| Argument | Type | Range | Description |
|----------|------|-------|-------------|
| pad_index | integer | 0-7 | 0-indexed; pad_index 0 is on-screen "Pad 1", pad_index 7 is "Pad 8" |
| velocity | integer | 0-127 | 0 releases the chord (Note-Off for every voice); 1-127 plays it at that velocity |

Out-of-range values are **clamped**, not rejected, matching this API's usual convention.

**Why this exists instead of just simulating a touch.** Tapping the on-screen Pads grid does *not* go through `CSTGFrontPanel::HandleTouchPanel` the way every other touch-driven widget does - Eva's `CFormOmnimodePads::OnShow()` only arms `CSTGFrontPanel::sInstance`'s on-screen-touch-pad flag when the page is shown with "Enable Pad Play" on, and even then the touch-coordinate math in `HandleTouchPanel` turns out to feed a *different*, single shared KARMA CC trigger - not the per-pad chord table shown on screen. The real per-pad mechanism is `RT_chord_trigger(pad_index, velocity, param3, param4)`, a plain OA.ko function that reads directly from KARMA's own chord-memory tables and calls `Do_KM_note_out_chord_trig()` once per chord voice - confirmed hardware-verified against the on-screen NOTE/VEL grid for all 8 pads. `PADCHORD` calls it directly, bypassing touch/Eva entirely. `param3` is fixed at `1`, which enables `ScaleByte()` proportional velocity rescaling (the incoming velocity becomes the chord's new "max" reference note, with the other voices scaled to preserve their relative balance) - confirmed correct on hardware. `param4` is fixed at `1` - not yet shown to need to vary.

**Address resolution.** `RT_chord_trigger` *is* kallsyms-visible, as the mangled `_Z16RT_chord_triggerhhhh` (FUNC GLOBAL in `OA.ko`'s `.text`) - corrected 2026-08-09; this section previously claimed the opposite. screenremote probes that symbol directly, and the full mangled name is required rather than an `RT_chord_trigger` substring, which would also match `_Z20RT_chord_trigger_ntehhc`, `_Z20RT_chord_trigger_velhhh` and `_Z21RT_chord_trigger_chanhh`.

A fixed file-offset delta against `Do_KM_note_out_chord_trig` (`RT_CHORD_TRIGGER_DELTA`, `0x4bbb8`) is retained only as a cross-check - both functions live in the same `OA.ko`, so the delta survives relocation, and a disagreement between the two is logged loudly. The delta is not safe as a primary source: its only guard is against underflow, so any future OS build that moves the two functions relative to each other would yield a wrong but plausible kernel address.

If the direct symbol is absent *and* the delta anchor is gone, `PADCHORD` fails gracefully with `ERR NKS4_NOT_LOADED`-style unavailability (screenremote logs `fn_chord not resolved` at startup) while every other command keeps working - re-derive with `nm` against the current `OA.ko` if that happens (see `resolve_nks4_kallsyms()`'s own comment in `screenremote.c`).

---

### PADMAP / PADMAP_LIST / PADMAP_ON / PADMAP_OFF / LASTTOUCH

Bridges real taps on the on-screen "Pads (touch to play)" grid straight to `PADCHORD`, so a client doesn't need to know about `PADCHORD` at all - tapping the grid through any existing touch client (`TOUCH`, `TOUCH_DOWN`/`TOUCH_UP`) just plays the right chord. Detection stays off by default (`PADMAP_OFF`) even though the regions below are calibrated - flip `PADMAP_ON` once ready.

**Region calibration (2026-07-14).** All 8 pads sit in a single row spanning the full width of the screen, calibrated from 32 real corner taps (4 per pad, captured live via `LASTTOUCH` through `tools/pad_calibration_monitor.py`) then quantized to uniform 94x335 boxes by linear regression on the pad centers (raw click widths varied 88-97px purely from click imprecision - centers fit a clean line, ~99.8px spacing, ~6px gaps):

| pad_index | x0 | y0 | x1 | y1 |
|---|---|---|---|---|
| 0 | 3 | 144 | 96 | 478 |
| 1 | 103 | 144 | 196 | 478 |
| 2 | 203 | 144 | 296 | 478 |
| 3 | 303 | 144 | 396 | 478 |
| 4 | 402 | 144 | 495 | 478 |
| 5 | 502 | 144 | 595 | 478 |
| 6 | 602 | 144 | 695 | 478 |
| 7 | 702 | 144 | 795 | 478 |

```
Request:  PADMAP <pad_index> <x0> <y0> <x1> <y1>\n
Response: OK\n
          ERR\n   (line doesn't parse as 5 integers, or pad_index out of 0-7)
```
Live-sets `pad_index`'s rectangular hit box (inclusive, framebuffer pixel space) in memory - no daemon restart needed.

```
Request:  PADMAP_LIST\n
Response: <idx> <x0> <y0> <x1> <y1>\n   (one line per pad, 8 lines)
```

```
Request:  PADMAP_ON\n / PADMAP_OFF\n
Response: OK\n
```
Toggles auto-detection. `PADMAP_OFF` also releases whatever pad is currently held (if any) - sends the chord's Note-Off before dropping the internal held-pad state, not after (fixed 1.11.2; earlier versions could strand a sounding chord with no release here). The same release-before-reassign fix applies to a `TOUCH_DOWN` landing on a different pad than the one currently held while no `TOUCH_UP` was ever sent for the first - the daemon releases the previous pad before starting the new one instead of overwriting the tracked state out from under a still-sounding chord. See Section 13's stuck-chord watchdog note for the backstop case (client disconnects mid-hold with no further command at all).

```
Request:  LASTTOUCH\n
Response: X=<x> Y=<y>\n
```
Returns the most recent touch's raw framebuffer pixel coordinates (updated by every `TOUCH`/`TOUCH_DOWN`/`TOUCH_MOVE`/`TOUCH_UP`, regardless of `PADMAP_ON`/`OFF`) - the calibration primitive: tap a real on-screen pad through any client, then read back where that tap actually landed to narrow down its true box with `PADMAP`.

---

### PADMAP_STATE

Diagnostic dump of the internal state `pad_hit_test()`/`inject_touch()` actually use, for debugging why `PADMAP_ON` isn't firing `PADCHORD`. See "How detection works" and "Debugging a tap that doesn't fire" below for how to read the fields.

```
Request:  PADMAP_STATE\n
Response: ENABLED=<0|1> ACTIVE_PAD=<n> NKS4_LOADED=<0|1> PAD_PLAY_ACTIVE=<0|1> ON_PADS_PAGE=<0|1>
          ENABLE_PAD_PLAY=<0|1> CHORD_ASSIGN=<0|1> FIXED_VELOCITY=<0|1>
          LAST_TOUCH_TYPE=<0-3> LAST_GATE_PADS_PAGE=<0|1> LAST_GATE_PAD_PLAY=<0|1>
          LAST_GATE_CHORD_ASSIGN=<0|1> LAST_GATE_HIT=<0|1>\n
```

| Field | Description |
|-------|-------------|
| `ENABLED` | Current `PADMAP_ON`/`PADMAP_OFF` state |
| `ACTIVE_PAD` | Index of the pad currently held via detected-tap bridging, or -1 if none |
| `NKS4_LOADED` | 1 if `nks4_inject.ko` loaded successfully |
| `PAD_PLAY_ACTIVE` | `pad_play_active()` - retained for reference; does **not** gate firing (see prose above) |
| `ON_PADS_PAGE` | Live result of the `on_pads_page()` framebuffer pixel fingerprint |
| `ENABLE_PAD_PLAY` | Live state of the "Enable Pad Play" on-screen toggle |
| `CHORD_ASSIGN` | Live state of the "Chord Assign" on-screen toggle |
| `FIXED_VELOCITY` | Live state of the "Fixed Velocity" on-screen toggle |
| `LAST_TOUCH_TYPE` | Most recent touch event type: 1=down, 2=up, 3=move |
| `LAST_GATE_PADS_PAGE` | `on_pads_page()` result at the most recent pen-down gate evaluation |
| `LAST_GATE_PAD_PLAY` | `enable_pad_play_on()` result at the most recent pen-down gate evaluation |
| `LAST_GATE_CHORD_ASSIGN` | `chord_assign_on()` result at the most recent pen-down gate evaluation |
| `LAST_GATE_HIT` | Whether `(x, y)` fell inside a configured pad box at the most recent pen-down |

Each `LAST_GATE_*` field is captured independently rather than short-circuited, so a failed tap can be diagnosed by seeing exactly which condition blocked it.

---

### PALETTE

Dump the full 256-entry RGB palette (the same table sent to stream clients at handshake) as a single hex string - a calibration aid for translating a raw `fb1` palette index (from `PIXEL`/`REGION`) into an actual color, e.g. to confirm a toggle indicator is really "red" and find its on/off palette indices.

```
Request:  PALETTE\n
Response: <1536 hex chars>\n   (256 entries x 3 bytes = 768 bytes RGB, two hex chars per byte, no separators)
```

Byte `3*i`..`3*i+2` of the decoded response is the `(R, G, B)` triple for palette index `i` - the same layout and values as the 768-byte palette block in the stream handshake (Section 3.3).

---

### REGION

Hex-dump a rectangle of raw `fb1` palette-index bytes in one round trip - for diffing a before/after snapshot around a UI change (e.g. a toggle) to find exactly which pixels changed, since per-pixel `PIXEL` queries are too slow for a wide-area scan.

```
Request:  REGION <x0> <y0> <x1> <y1>\n
Response: W=<w> H=<h> <hex bytes>\n
          ERR\n   (line doesn't parse as 4 integers, or the rectangle exceeds 8192 pixels)
```

| Argument | Type | Description |
|----------|------|-------------|
| x0, y0 | integer | One corner of the rectangle, **clamped** into the framebuffer bounds |
| x1, y1 | integer | The opposite corner, **clamped** into the framebuffer bounds; corners are normalised (swapped if given in the wrong order) |

`w = x1 - x0 + 1`, `h = y1 - y0 + 1` after clamping/normalising. The response body is `w * h` hex-encoded bytes (2 hex chars per pixel), row-major starting at `(x0, y0)`, each byte a raw palette index into the table returned by `PALETTE`. Capped at 8192 pixels total (see [Section 14](#14-implementation-limits)) to keep the response buffer bounded; a request exceeding that returns `ERR\n` rather than truncating.

---

### PIXEL

Read the raw `fb1` palette-index byte at a single pixel - a calibration aid for finding a page-identifying pixel (e.g. something unique to one Kronos screen) the same way `PADMAP`'s regions and the on-screen toggle indicators were calibrated.

```
Request:  PIXEL <x> <y>\n
Response: V=<n>\n
          ERR\n   (line doesn't parse as two integers, or (x, y) is outside the framebuffer)
```

| Argument | Type | Range | Description |
|----------|------|-------|-------------|
| x | integer | 0 to width-1 | Horizontal pixel coordinate; out-of-range is **rejected**, not clamped |
| y | integer | 0 to height-1 | Vertical pixel coordinate; out-of-range is **rejected**, not clamped |

`n` is the same raw palette index space as `REGION` and the stream's pixel data - look it up in `PALETTE`'s response to get an actual RGB color.

---

**How detection works.** On pen-down (`TOUCH`'s implicit down, or `TOUCH_DOWN`), if `PADMAP_ON`, `(x, y)` falls inside a configured pad's box, AND the live gate passes - `on_pads_page()` (framebuffer fingerprint) && `enable_pad_play_on()` && !`chord_assign_on()` (toggle indicators, also framebuffer-sampled; see below) - that pad's index is remembered and `PADCHORD <pad> <velocity>` fires immediately. On the matching pen-up, `PADCHORD <pad> 0` releases it unconditionally (not re-gated - if a chord was started, it always gets cleanly released even if the page/mode changed mid-hold). The underlying `TOUCH` event is still forwarded to Eva as normal either way - this is additive, not a replacement, since Eva's own touch handling is otherwise unaffected by any of this.

**Page/mode gating.** The Pads page has real modal state that changes what a tap even means: "Enable Pad Play" must be on for taps to produce sound at all, and while "Chord Assign" is active a tap instead *assigns* whatever chord is currently held on the keybed to that pad rather than playing it - firing `PADCHORD` in either wrong state would be surprising or actively disruptive.

The first approach tried - reading `onscreen_touch_pad_mode` from `/proc/.nks4inject_status` (`CSTGFrontPanel::sInstance[0x104]`, already exposed by `nks4_inject.c`) - looked promising statically (`CFormOmnimodePads::OnHide()` unconditionally clears it on navigating away, `OnShow()` only sets it with Enable Pad Play on) but was **live-tested and disproved** (2026-07-14): the flag read 0 while a physical tap was actively producing sound. It most likely gates the separate, already-confirmed-unrelated single-shared-KARMA-CC touch path (see `PADCHORD`'s "why this exists" note above), not per-pad triggering or page state. `pad_play_active()` and `PADMAP_STATE`'s `PAD_PLAY_ACTIVE` field still exist for reference but do **not** gate firing.

What actually gates firing now is `on_pads_page()`, a **framebuffer pixel fingerprint**: a point 5px inset from each of the 8 pad boxes' top-left corners (`fb1_map`, a direct `mmap()` onto the hardware framebuffer, so always live with zero staleness) all read the same uniform pad-box-background palette value (`219`) while confirmed on the Pads page, and none of the 8 read that value on a different tab (live-tested, mostly `15` with a couple outliers) - requiring all 8 to match is a strong discriminator, since another page coincidentally matching all 8 specific coordinates is very unlikely. `PADMAP_STATE`'s `ON_PADS_PAGE` field reports this live.

**Enable Pad Play / Chord Assign / Fixed Velocity - calibrated (2026-07-14).** All three have a dedicated on-screen LED-style toggle indicator: a small red dot, bright red (palette index ~50, R≈246) when ON, dark/muted red (index ~59-61, R≈105-129) when OFF - found by capturing a `REGION` snapshot before and after the user toggled each one live and diffing to find exactly which pixels changed (the click coordinate itself is offset from the actual indicator - `PIXEL` sampling at the click point alone showed no change). `toggle_is_on(x, y)` checks the palette's R channel against a threshold (200) rather than requiring an exact index match, for tolerance to minor rendering variance. Calibrated pixel coordinates, remarkably evenly spaced (340px apart, likely one shared widget template repeated along the row):

| Toggle | Pixel (x, y) |
|---|---|
| Chord Assign | (59, 102) |
| Enable Pad Play | (399, 103) |
| Fixed Velocity | (739, 102) |

`PADCHORD` now only fires when `on_pads_page() && enable_pad_play_on() && !chord_assign_on()`. `PADMAP_STATE` reports all three (`ENABLE_PAD_PLAY`, `CHORD_ASSIGN`, `FIXED_VELOCITY`).

**Fixed Velocity - resolved (2026-07-14).** Confirmed by physically tapping the real Kronos with Fixed Velocity on: the hardware fires every chord at velocity 127 regardless of tap force or position, ignoring the Y-based curve entirely - not a separately-configured number as originally assumed. `pad_hit_test()` now sends 127 whenever `fixed_velocity_on()` is true, bypassing `velocity_for_touch_y()` for that tap.

**Fragility note.** All of this (pad regions, page fingerprint, toggle indicators) is calibrated against exact pixel coordinates and colors on the current Kronos OS version's rendering of this page. A Korg firmware update that changes this page's layout, colors, or widget positions would silently break some or all of it - there's no way to detect that from here short of noticing PADCHORD stops firing (or fires on the wrong page/pad). Re-run the same before/after `REGION`-diff calibration process if that ever happens.

**Minimum hold duration.** A near-instantaneous tap (pen-down immediately followed by pen-up - e.g. `TOUCH`'s own single-shot down+up pair with no delay) passed every gate condition (confirmed via `PADMAP_STATE`'s `LAST_GATE_*` fields) yet produced no MIDI at all, live-tested 2026-07-14, while a manually-paced test (200ms between down and up) worked correctly - `RT_chord_trigger`'s Note-On apparently needs more processing time than a zero-delay down+up pair gives it before the Note-Off cancels it. `inject_touch()`'s pen-up handler now enforces `PADCHORD_MIN_HOLD_MS` (80ms) between trigger and release, blocking the daemon's main loop briefly if needed (same accepted pattern as `touch_pace()`'s existing `TOUCH_MIN_INTERVAL_MS` sleep) - acceptable for a rare, user-initiated tap.

**Debugging a tap that doesn't fire.** `PADMAP_STATE`'s `LAST_TOUCH_TYPE` (1=down, 2=up, 3=move) and `LAST_GATE_*` fields (`PADS_PAGE`, `PAD_PLAY`, `CHORD_ASSIGN`, `HIT`) record the most recent pen-down's gate evaluation, each condition captured separately rather than short-circuited - read it right after a failed tap to see exactly which condition blocked it (or confirm they all passed, pointing at a downstream/timing issue instead).

**Velocity curve - calibrated against real hardware (2026-07-14).** `velocity = clamp(round(-0.35148 * touch_y + 163.771), 1, 127)` - a **global** linear function of absolute framebuffer Y, independent of which pad or that pad's own box bounds (not relative to each pad's own top/bottom as an earlier version guessed). Derived from 10 paired (touch_y, resulting MIDI velocity) samples captured live with `tools/pad_calibration_monitor.py`: a 7-pad diagonal sweep plus 4 repeated taps on one single pad at different heights (same X, to isolate Y from pad identity) - both datasets agree, R²=0.99. Method: click through a client *and* physically touch the same on-screen spot within ~1s (client-only clicks don't produce MIDI - confirming that gap is exactly why this bridge exists), and watch `LASTTOUCH` alongside the live MIDI-out feed. Pad hit-box boundaries (the `PADMAP` X/Y ranges themselves) are still uncalibrated placeholders - the diagonal sweep hints pads are ordered left-to-right by X (spanning most/all of the screen height each), but a horizontal sweep at fixed Y is needed to pin down real X boundaries.

---

### BTN / BTN_DOWN / BTN_UP

Press and/or release a front-panel button by its raw NKS4 button code. This is the model-agnostic way to drive buttons, and replaces `BUTTON` and `CHORD`.

```
Request:  BTN <code>\n         press + release
          BTN_DOWN <code>\n    press only
          BTN_UP <code>\n      release only
Response: OK\n
          ERR\n                 (code is not a plain decimal integer 0-127)
          ERR INJECT_FAILED\n
          ERR NKS4_NOT_LOADED\n
```

| Argument | Type | Description |
|----------|------|-------------|
| code | integer | Raw button code, 0-127, decimal digits only. Anything else is rejected, not clamped: a clamped code would be a different button. |

The code goes straight to `CSTGFrontPanel::HandleSwitchEvent(this, code, pressed)`, the function the NKS4 panel controller's own button events reach (the controller's 7-bit button field is passed through unchanged). The daemon does no name lookup and gives the code no meaning: what a code does depends on the unit's OS. For example codes 1 and 2 are COMBI and PROGRAM on a Kronos but MODE and PAGE on a Nautilus. Clients choose codes per `FAMILY`/`MODEL` (from [UDP discovery](#2-udp-discovery) or [`MODEL`](#model)). The Kronos codes are listed in [Section 9](#9-button-name-reference); every value 0-127 is accepted, including codes no physical button produces.

Unlike `BUTTON`, these commands do not update the daemon's fallback mode tracking; `STATE`'s `MODE` comes from mode detection as usual.

**Holding a button.** After `BTN_DOWN` the daemon treats the button as held until the client sends `BTN_UP`, so a client can hold one button while pressing others (a chord or a shifted press). Sending `BTN_DOWN` again for a button that is already held restarts its hold timer. As a safety net the daemon sends the release itself when:

- the control owner changes or disconnects (the stream client that pressed it is gone),
- the persistent control session (`CTRL_PERSIST`) closes,
- 15 seconds pass since the last `BTN_DOWN` for that code,
- the daemon shuts down.

`BTN` (press + release) or `BTN_UP` on a held code clears it. Holds survive one-shot control connections closing, so `BTN_DOWN` and `BTN_UP` can arrive on separate connections.

There is no `/dev/rtf5` fallback for these commands (see [Section 7.0](#70-front-panel-injection-architecture-as-of-1100)); they reply `ERR NKS4_NOT_LOADED` whenever `nks4_inject.ko` is not in use.

---

### BUTTON

> **Deprecated.** Use [`BTN`](#btn--btn_down--btn_up). Button names describe Kronos buttons only: on a Nautilus, `BUTTON COMBI` and `BUTTON PROGRAM` send codes 1 and 2, which open the MODE and PAGE popups. `BUTTON` keeps working until it is removed in a later release.

Press and release a named front-panel button. See [Section 9](#9-button-name-reference) for the full list of button names.

```
Request:  BUTTON <name>\n
Response: OK\n                  (button found)
          ERR\n                 (button name not recognised - no valid "nearest" to snap to)
          ERR NKS4_NOT_LOADED\n
```

| Argument | Type | Description |
|----------|------|-------------|
| name | string | Button name from the button table (case-sensitive, uppercase) |

The event is delivered as two commands on `/proc/.nks4inject` - `BTN <code>` implies a press then release internally (see below). This calls `CSTGFrontPanel::HandleSwitchEvent(this, code, pressed)` directly, the same function a physical press dispatches through, so the full real action fires (including RT-domain effects rtf5 injection never reached - sequencer transport, KARMA control-surface state changes, etc.). Mode-select buttons (SETLIST, COMBI, etc.) also update the daemon's internal mode state so `STATE` queries reflect the change immediately.

#### Button event encoding (internal, `/proc/.nks4inject`)

```
BTN <code>\n        press + release
BTN_DOWN <code>\n   press only (used by CHORD)
BTN_UP <code>\n     release only (used by CHORD)
```

`code` is the button's flat NKS4 hardware scan code (0-127) - see [Section 9](#9-button-name-reference). This is a single value, not the `(dev, code)` pair earlier versions of this document described; that pairing was specific to the old `/dev/rtf5` packet format and does not apply here.

---

### CHORD

> **Deprecated.** Use [`BTN_DOWN` / `BTN_UP`](#btn--btn_down--btn_up), which also allow holds longer than `CHORD`'s 5 s and don't block the daemon while held. `CHORD` keeps working until it is removed in a later release.

Press two or more buttons as a chord: buttons are pressed left-to-right, then released right-to-left, so all buttons are held simultaneously at the midpoint.

```
Request:  CHORD [<hold_ms>] <name1> <name2> [<name3> ... <name8>]\n
Response: OK\n                  (all buttons found)
          ERR\n                 (fewer than 2 names, or any button name not recognised)
          ERR NKS4_NOT_LOADED\n
```

| Argument | Type | Description |
|----------|------|-------------|
| hold_ms | integer | Optional hold duration in milliseconds, **snapped** into [0, 5000] (a negative value snaps to 0, anything above 5000 snaps to 5000). If omitted, buttons are released immediately after all are pressed. |
| name1 | string | First button (held down first, released last) |
| name2 | string | Second button |
| name3..name8 | string | Optional additional buttons (up to 8 total) |

For N buttons, 2xN `/proc/.nks4inject` commands are sent: N `BTN_DOWN` in order, then N `BTN_UP` in reverse order. If `hold_ms` is specified, the daemon sleeps that duration between the press and release phases (blocks the main loop for the duration). Unlike button *names* (which have no sensible fallback and are rejected), `hold_ms` is a plain magnitude and is snapped rather than rejected.

---

### WHEEL

Send one data wheel tick.

```
Request:  WHEEL CW\n
          WHEEL CCW\n
Response: OK\n
          ERR\n                 (direction not CW or CCW - no numeric value to snap)
          ERR NKS4_NOT_LOADED\n
```

| Argument | Value | Description |
|----------|-------|-------------|
| CW | clockwise | Increment (positive direction) |
| CCW | counter-clockwise | Decrement (negative direction) |

#### Wheel event encoding (internal, `/proc/.nks4inject`)

```
ROT <delta>\n
  delta: 256 (0x00000100) for CW, 65280 (0x0000FF00) for CCW
```

Calls `CSTGFrontPanel::HandleRotary(this, delta)` directly. These exact 32-bit values are ground-truthed from a real hardware capture - `HandleRotary`'s delta argument is zero-extended from the raw 16-bit NKS4 field, **not** a signed `-256` for CCW; sending a signed negative value here would not reproduce real hardware behaviour.

---

### SLIDER

Set the position of physical Slider n (1-8) - the linear faders, e.g. the ones used for track/timbre volume.

```
Request:  SLIDER <n> <value>\n
Response: OK\n
          ERR\n                 (line does not parse as two integers)
          ERR NKS4_NOT_LOADED\n
```

| Argument | Type | Range | Description |
|----------|------|-------|-------------|
| n | integer | 1-8 | Slider index (1 = leftmost), **snapped** into range |
| value | integer | 0-127 | Absolute position, **snapped** into range |

The physical effect (which parameter each slider controls) depends on the active Control Assign page on the Kronos - this is genuine hardware behaviour identical to moving the physical slider, not a quirk of injection.

#### Encoding (internal, `/proc/.nks4inject`)

```
ANALOG <device_code> <byte0> <byte1>\n
  device_code: 16 + (n - 1)     (physical sliders occupy device codes 16-23)
  byte0:       value * 2
  byte1:       0
```

Calls `ShortInvertNkS4AnalogValue(byte0, byte1, &out_hi, &out_lo)` (OA's own raw-ADC transform) followed by `CSTGFrontPanel::HandleAnalogController(this, device_code, out_hi, out_lo)`. With `byte1=0`, the transform simplifies to `out_hi = byte0 >> 1`, which is what the consuming Slider handler reads as the 0-127 display value - hence `byte0 = value * 2` reproduces `value` exactly. Confirmed empirically on hardware: a `byte0` sweep from 0 to 224 in steps of 32 moved the on-screen value in a clean, exact staircase (steps of 16).

---

### KNOB

Set the position of physical RT Knob n (1-8) - the rotary Realtime Controls / KARMA knob row, addressed separately from the sliders above.

```
Request:  KNOB <n> <value>\n
Response: OK\n
          ERR\n                 (line does not parse as two integers)
          ERR NKS4_NOT_LOADED\n
```

| Argument | Type | Range | Description |
|----------|------|-------|-------------|
| n | integer | 1-8 | Knob index (1 = leftmost), **snapped** into range |
| value | integer | 0-127 | Absolute position, **snapped** into range |

#### Encoding (internal, `/proc/.nks4inject`)

Identical to `SLIDER` above except `device_code = 8 + (n - 1)` (RT knobs occupy device codes 8-15, a completely separate range from sliders - they are two distinct physical control rows on the Kronos, not the same controls in a different mode).

---

### VSLIDER

Set the value slider position - the single slider that edits whatever field is currently highlighted/selected on screen. On real hardware this control does nothing when nothing is selected; the same is true here.

```
Request:  VSLIDER <value>\n
Response: OK\n
          ERR\n                 (line does not parse as an integer)
          ERR NKS4_NOT_LOADED\n
```

| Argument | Type | Range | Description |
|----------|------|-------|-------------|
| value | integer | 0-127 | Absolute slider position, **snapped** into range |

The value slider changes the currently selected on-screen parameter proportionally. Moving to 0 sets the parameter minimum; 127 sets the maximum. If nothing is currently highlighted for value-slider editing, the call still succeeds (`OK\n`) but has no visible effect - matching real hardware.

#### Encoding (internal, `/proc/.nks4inject`)

Identical to `SLIDER`/`KNOB` above with `device_code = 25` (a single fixed value slider control, not an 8-wide indexed group). **Device code 24 is a different, context-dependent effects-rack parameter edit control, not the value slider** - an easy mistake to make since it sits directly adjacent; it is not exposed by any command in this daemon.

---

### JOYSTICK, VECTOR, RIBBON, AFTERTOUCH, PEDAL, FOOTSWITCH, DAMPER

All seven of these commands are **hardware-confirmed** against a real unit (`RIBBON`'s `Z` axis is the one remaining untested exception - its device code is real, but no test has verified what its value means).

```
Request:  JOYSTICK <X|Y> <value>\n
          VECTOR <X|Y> <value>\n
          RIBBON <X|Z> <value>\n
          AFTERTOUCH <value>\n
          PEDAL <value>\n
          FOOTSWITCH <value>\n
          DAMPER <value>\n
Response: OK\n
          ERR\n                 (bad axis letter, or line does not parse)
          ERR NKS4_NOT_LOADED\n
```

| Command | Argument | Range | device_code | Description |
|---------|----------|-------|-------------|-------------|
| `JOYSTICK` | axis `X` or `Y` | - | 1 (X) / 2 (Y) | Standard Joystick (Kronos manual item 12) - pitch bend / vibrato-wah. Confirmed via a full-radius clockwise circular sweep then a half-radius counter-clockwise sweep. Axis letter is rejected outright if not `X`/`Y` (no numeric fallback to snap to); `value` is snapped into [0,127] |
| `VECTOR` | axis `X` or `Y` | - | 5 (X) / 6 (Y) | **Vector Joystick** (item 9) - a separate physical control from `JOYSTICK`, used for Vector Synthesis blending, not pitch/mod. Confirmed the same way as `JOYSTICK` |
| `RIBBON` | axis `X` or `Z` | - | 3 (X) / 4 (Z) | Ribbon controller (item 13) touch strip. `X` (finger position) confirmed via a center/max/center/min/center sweep. `Z` axis meaning (commonly touch pressure) is real but **not** hardware-verified |
| `AFTERTOUCH` | value | 0-127 | 7 | Keybed channel aftertouch. Confirmed via a 0/half/full/half/0 sweep |
| `PEDAL` | value | 0-127 | 27 | Rear-panel assignable PEDAL jack. Confirmed via a 0/half/full/half/0 sweep - large single-step jumps work fine |
| `FOOTSWITCH` | value | 0-127 | 28 | Rear-panel assignable foot SWITCH jack. Confirmed via a single on(127)/off(0) tap, including that polarity (normally-open/closed) doesn't affect this injection path - it's resolved at the physical ADC layer, before the byte reaches this pipeline. Any value in range is accepted and forwarded rather than restricted to 0/127 |
| `DAMPER` | value | 0-127 | 29 | Rear-panel DAMPER jack - sustain, or half-damper position if the current Program/Combi has half-damper response configured. Ramped internally (see below) - send a target value like any other command here |

All seven `value` arguments are **snapped** into [0,127], matching `SLIDER`/`KNOB`/`VSLIDER`. `JOYSTICK`/`VECTOR`/`RIBBON`'s axis letter has no numeric "nearest" to snap to, so an unrecognised axis is **rejected** with `ERR\n`, the same policy as `WHEEL`'s direction argument.

**Why `DAMPER` ramps internally.** The jack accepts either a simple on/off footswitch (Korg PS-1) or a continuous half-damper pedal (Korg DS-1H), and `AnalogDamperHandler` evidently uses rate-of-change to tell them apart - this is *not* a polarity-setting effect (a polarity change was tried first, based on the odd initial symptoms, and made no difference). A direct jump to a target value produced inconsistent, non-repeatable results on real hardware across two otherwise-identical test runs; a gradual ramp through every intermediate value did not - confirmed via a 256-step sweep (1 unit per step, ~40ms/step, full `0`-`127`-`0` sweep), smooth and repeatable in both directions. `DAMPER` therefore steps to its target internally rather than jumping - see [Section 7.0](#70-front-panel-injection-architecture-as-of-1100)'s `nks4_analog_ramp_start()` reference and `screenremote.c`'s own comment for the implementation.

> **Changed in 2.0.11 - `OK` now means "accepted", not "finished".** The ramp used to run inline, blocking the daemon's entire single-threaded main loop for its whole duration (measured on hardware: `DAMPER 0`->`127` took 3.190 s, during which a concurrent `STATE` query was stalled 2.940 s - no frames, no ctrl, no MIDI drain, no stuck-note watchdog). It is now stepped from the main loop instead, so the reply returns immediately and the ramp completes in the background at the same ~25 ms/step pace. A client that needs to know the ramp has landed must poll rather than rely on the reply's timing. Sending a new `DAMPER`/`TEMPO` value while a ramp is in flight retargets it smoothly from wherever it has reached; it does not restart or queue.

#### Encoding (internal, `/proc/.nks4inject`)

Identical to `SLIDER`/`KNOB`/`VSLIDER`: `ANALOG <device_code> <value*2> 0`. See [Section 10](#10-analog-device-code-reference) for the full device code table and confidence level of each.

---

### TEMPO

Set the song/pattern tempo. **Hardware-confirmed**, including a full sweep verified identical in both directions.

```
Request:  TEMPO <value>\n
Response: OK\n
          ERR\n                 (line does not parse as an integer)
          ERR NKS4_NOT_LOADED\n
```

| Argument | Type | Range | Description |
|----------|------|-------|--------------|
| value | integer | 0-127 | **Not** a direct BPM number - snapped into [0,127] like every other analog command, then mapped onto tempo through the confirmed curve below |

`TEMPO` is device code 26, and - like `DAMPER` - ramps internally rather than jumping directly to the target, for the same reason: a direct jump to a target value produces inconsistent, non-repeatable results on real hardware, while a smooth monotonic ramp through every intermediate value is precisely reproducible. This was confirmed with a full `0`-`127` sweep in both directions, landing on **identical BPM values ascending and descending**:

| value | 0 | 16 | 32 | 48 | 64 | 80 | 96 | 112 | 127 |
|-------|---|----|----|----|----|----|----|----|-----|
| bpm | 40.00 | 51.00 | 68.00 | 92.00 | 120.00 | 154.00 | 196.00 | 245.00 | 297.00 |

`value=0` lands almost exactly on the documented minimum (40bpm) and `value=127` almost exactly on the documented maximum (300bpm - measured 297). The curve is **not linear** - the BPM gap between consecutive sample points grows steadily (11, 17, 24, 28, 34, 42, 49, 52), meaning `TEMPO` has more resolution at low tempos than high ones. No closed-form formula is exposed here; interpolate between these nine confirmed points if a client needs a specific intermediate BPM, since the measured data is the more reliable source than a guessed curve fit.

#### Encoding (internal, `/proc/.nks4inject`)

Same `ANALOG <device_code> <value*2> 0` encoding as every other analog command, with `device_code = 26`, but sent as a ramp (one `ANALOG` call per intermediate value, ~25ms apart) from the last value this daemon commanded rather than a single jump - see `nks4_analog_ramp_start()`/`nks4_analog_ramp_pump()` in `screenremote.c`. As of 2.0.11 the ramp is stepped from the main loop rather than run inline, so `TEMPO` replies `OK` immediately (see the `DAMPER` note above). The first `TEMPO` call after daemon startup has no known starting point to ramp from and jumps directly as a best-effort default; every call after that ramps from the previous `TEMPO` call's target. A physical hand on the front-panel tempo control between `TEMPO` calls would desync this tracking, the same caveat any absolute-position software control over a real analog input has.

---

### KEY

Inject a raw Linux key event by keycode.

```
Request:  KEY <code> <val>\n
Response: OK\n
          ERR\n (out-of-range or invalid arguments)
```

| Argument | Type | Range | Description |
|----------|------|-------|-------------|
| code | integer | 1-511 | Linux input keycode (`KEY_*` constants from `<linux/input.h>`) |
| val | integer | 0 or 1 | 0 = key release, 1 = key press |

Events are delivered to `/proc/.vkbd` (vkbd.ko virtual keyboard) if available, otherwise via a `/dev/uinput` virtual device.

---

### REFRESH

Force the Change-mode stream to send a full frame on the next tick, regardless of whether the framebuffer has changed. Applies to both protocol versions (in v3 the full frame arrives as the rect `(0,0,w,h)`).

```
Request:  REFRESH\n
Response: OK\n
```

Has no effect in Pull mode (the client already controls frame requests with `0xFF`).

---

### SS_TIMEOUT

Change the VGA screensaver timeout at runtime without restarting the daemon.

```
Request:  SS_TIMEOUT <n>\n
Response: OK\n
          ERR\n (not a non-negative integer)
```

| Argument | Type | Description |
|----------|------|-------------|
| n | integer | Seconds of no fb1 change before blanking fb0; 0 = disable |

Setting a new timeout also resets the idle timer.

---

### STATE

Query the current Kronos operating mode.

```
Request:  STATE\n
Response: MODE=<n> EDITCTX=<e> BOOT=<0|1>\n
          MODE=<n> EDITCTX=<e> BOOT=<0|1> MODE_LIT=<0|1> PAGE_LIT=<0|1>\n   (Nautilus only)
```

| Value | Mode |
|-------|------|
| 0 | Init / unknown |
| 1 | Setlist |
| 2 | Combi |
| 3 | Program |
| 4 | Sequence |
| 5 | Sampling |
| 6 | Global |
| 7 | Disk |

`MODE` and `EDITCTX` are read live via a two-source priority order (see `get_mode_state()` in `screenremote.c`):

1. **Primary: `eva_mode.ko`.** A small kernel module (`eva_mode_module/eva_mode.c`), loaded at startup alongside `vkbd.ko`, that reads Eva's own live `CModeManager` object directly out of its process memory (the same singleton chain the front-panel UI itself uses: `sm_poMMI -> CMMI::modeManager -> CModeManager`). This is exact - no color thresholds, no reference bitmaps, and it's the only source that can report `EDITCTX=2`. Every `SYS_MODE`/`EDITCTX_RAW` value was independently confirmed live against pixel ground truth on 2026-07-17 (see `docs/EVA_ModeManager_probe.md` for the full calibration session) before this was wired in as the primary source.
2. **Fallback: framebuffer pixel detection.** Used only when `eva_mode.ko` isn't loaded or hasn't resolved yet (e.g. early boot, before Eva has started, or the module kill-switch prevented it loading at all) - a server-side port of the C# client's `Detection/ModeDetector.cs`/`Detection/CombiProgramEditDetector.cs` (see `mode_detect_refs.h`/`detect_ui_mode()`/`detect_program_edit_context()`), scoring the top-left 140x55 mode banner and the (696,39) tempo-area widget against reference pixel sets extracted from the same PNGs the client embeds (±30-per-channel tolerance, 85%/98% match thresholds). In this path, `MODE` additionally falls back to the last mode set via a `BUTTON` mode-select command if detection is inconclusive for a given frame.

Either way, this makes the daemon itself the source of truth for mode state - no client-side screen comparison, no MIDI/SysEx dependency, and it reflects mode changes made directly on the physical hardware, not just ones issued through this control port. `MODE` only reports 0 if no source has a value yet (fresh boot, both paths not yet resolved).

| Value | EDITCTX |
|-------|---------|
| 0 | None |
| 1 | Program-edit-from-Combi |
| 2 | Program-edit-from-Sequence |

`EDITCTX` flags the case where `MODE=3` (Program) but the top-right tempo-area widget is showing "COMBI" or "SEQ" instead of a tempo value, meaning the Program being edited was reached from inside a Combi or a Song, not selected standalone. `EDITCTX=2` (Sequence) is fully supported via the `eva_mode.ko` primary path (confirmed live 2026-07-17) - it's only the pixel *fallback* path that can't detect it (the client never captured a reference bitmap for that case either), so `EDITCTX=2` is only unreachable if `eva_mode.ko` isn't loaded/resolved.

`BOOT` is the server-side boot gate (see "Boot gate" below) - `1` means the daemon does not yet consider the OS/UI genuinely up, and every mutating command is being rejected with `ERR BOOTING`. **While `BOOT=1`, `MODE` and `EDITCTX` are always forced to `0`** (their own pre-existing "unknown"/"none" values), regardless of what `eva_mode.ko`/the pixel fallback actually read - both can report confident-looking but wrong values during this window (that's the whole reason the gate exists), so the daemon never hands that reading to a caller at all rather than trusting the caller to notice `BOOT=1` and discard it itself. Poll `STATE` again once `BOOT` reads `0` for the real value.

**`MODE_LIT`/`PAGE_LIT` (3.1.0+, Nautilus only).** The Nautilus replaces Kronos's row of discrete mode-select buttons with two popup-toggle buttons, MODE and PAGE, each with its own front-panel LED that is lit while its popup is open. There is no host-readable copy of that LED's state on this hardware, so the daemon reads it off the screen (3.1.1+): both popups have a close **X** at the top right, and only the MODE popup's title starts with the word **Mode** (the PAGE popup is titled "`<mode name>` Page Select").

| Close X | "Mode" title | `MODE_LIT` | `PAGE_LIT` |
|---|---|---|---|
| yes | yes | 1 | 0 |
| yes | no | 0 | 1 |
| no | yes | 0 | 0 |
| no | no | 0 | 0 |

Each check samples about 90 points and matches at 95% agreement or better. It compares the sampled pixels with each other, not with stored colours. The check re-runs only when the streamed frame's dirty rectangle touches one of the two regions (x 0-79 or 722-799, rows 0-55), when `mode_page_hook.ko` sees a MODE/PAGE press, or on every `STATE` while no change-mode v3 client is streaming. Omitted entirely on Kronos (those buttons don't exist there).

---

### MODE_DETAIL

Richer counterpart to `STATE` - same relationship as `PADMAP_STATE` to `PADMAP_*`.

```
Request:  MODE_DETAIL\n
Response: SOURCE=<eva|pixel|none> MODE=<n> EDITCTX=<e> EDITSLOT=<s> EVA_LOADED=<0|1> EVA_RESOLVED=<0|1> EVA_STAGE=<stage|-> SM_POMMI_AUTO=<status> BOOT=<0|1>\n
```

| Field | Meaning |
|-------|---------|
| `SOURCE` | Which path actually answered `MODE`/`EDITCTX` this call - `eva` (the `eva_mode.ko` primary source), `pixel` (the framebuffer fallback), or `none` while `BOOT=1` (see below - neither source is trusted yet, so neither gets to claim credit for the forced `0` values) |
| `MODE` | Same values/meaning as `STATE`'s `MODE` - forced to `0` while `BOOT=1`, same as `STATE` |
| `EDITCTX` | Same values/meaning as `STATE`'s `EDITCTX` - forced to `0` while `BOOT=1`, same as `STATE` |
| `EDITSLOT` | Timbre/track index being Program-edited (0-based), or `-1` if `EDITCTX=0`, `eva_mode.ko` hasn't resolved, or `BOOT=1` - only ever meaningful when `SOURCE=eva` |
| `EVA_LOADED` | `1` if `eva_mode.ko` is loaded (regardless of whether it's currently resolved) - real value even while `BOOT=1`, see below |
| `EVA_RESOLVED` | `1` if `eva_mode.ko` is loaded *and* successfully read Eva's mode state on this call (a single snapshot - NOT the same as `BOOT` clearing, which additionally requires that reading to hold stable for `EVA_DEBOUNCE_MS` plus survive a further confirmation check, see "Boot gate" below) - real value even while `BOOT=1`, see below |
| `EVA_STAGE` | Only meaningful while `EVA_RESOLVED=0` (otherwise `-`) - which hop into Eva's memory failed: `find_task` (no process named `Eva` exists right now - note this is the SAME condition `update_boot_state()`'s independent uptime-override fallback needs to see Eva to ever force `BOOT` open, so this staying `find_task` for minutes past boot means `BOOT` will not self-clear either), `read_sm_pommi`/`read_modemgr_ptr` (Eva is running, but the calibrated pointer-chain address doesn't hold what's expected for this Eva build - needs recalibration, not just more waiting) |
| `SM_POMMI_AUTO` | A separate, independent process from the three above - this daemon's own attempt to autodetect `sm_pommi_addr` for `eva_mode.ko` from Eva's on-disk ELF `.symtab` and push it live via sysfs, with a readback to confirm the kernel actually took it (see `resolve_eva_sm_pommi_addr()`/`write_eva_sm_pommi_addr()`, `source/screenremote.c`). `pending` before the first attempt; a bare reason (still retrying, NOT terminal) is `elf32_find_symbol()`'s own failure string, now with concrete numbers where one exists - `not_mounted_yet`, `open_failed_errno_<n>`, `too_small_size_<n>`, `bad_elf_magic_or_class_...`, `no_symtab_section_of_<n>`, `symbol_not_found_of_<n>`, etc.; `write_failed:<reason>` (resolved fine, but the sysfs write or its readback verification didn't stick - also still retrying, NOT terminal, e.g. `wr_open_errno_<n>` if `/sys` wasn't mounted yet at that moment); `gave_up:<last-reason>` once the retry deadline elapses with no successful+verified write, `<last-reason>` being whatever the field held the instant before giving up (not just a bare `gave_up` - an earlier version of this field threw that information away). The deadline clock only starts counting once a probe first gets past "the file doesn't exist yet" (not from boot) - a slow-to-mount `Eva.img` doesn't eat into the window this has to actually resolve/write once the file exists. Useful specifically when `EVA_STAGE` stays `read_sm_pommi` and this field explains why the correction never applied. |
| `BOOT` | Same server-side boot gate `STATE` reports |

Use this instead of `STATE` when a caller needs to know whether it's getting the exact `eva_mode.ko` reading or the pixel-fallback approximation - e.g. diagnosing why `EDITCTX` never shows `2`, or confirming `eva_mode.ko` came up successfully after a boot.

Unlike `MODE`/`EDITCTX`/`EDITSLOT`/`SOURCE` (forced to safe values while `BOOT=1` - see "Boot gate" below), `EVA_LOADED`/`EVA_RESOLVED` are deliberately left as real live values during boot: they describe the gate's *own* progress (has the module loaded, has it managed a reading at all) rather than synth state a caller could mistakenly act on, and watching them is exactly how you'd debug the gate itself failing to clear.

---

### Boot gate

The daemon itself decides whether the Kronos OS/UI is genuinely up, rather than leaving that determination to each client - a freshly-connected client has no way to distinguish "still booting" from "genuinely idle" on its own, and inferring it independently from `MODE`/`EDITCTX` is actively unsafe during the boot window (see below). While the gate is closed (`BOOT=1`), `process_ctrl_cmd()` rejects every command that is not on the read-only allowlist (the same list "Read-only allowlist exception" above describes) with:

```
Response: ERR BOOTING\n
```

Within the read-only allowlist itself, only `STATE`/`MODE_DETAIL`/`SYSINFO` (and `PALETTE`/`VERSION`/`MODEL`, which aren't synth state at all - `PALETTE` in particular is what a client needs just to decode the video stream, boot splash included, and `MODEL` is fixed device identity a client may well want to check before the UI is even up) stay answerable during boot - `LASTTOUCH`/`PADMAP_LIST`/`PADMAP_STATE`/`PIXEL`/`REGION` also get `ERR BOOTING` while `BOOT=1`, since none of them need to stay pollable for boot-completion detection the way `STATE` does, and PIXEL/REGION in particular could otherwise be read as a claim about live UI content that isn't trustworthy yet. One command outside the allowlist is also answered during boot: `CAL_GET`, which still requires ownership. `STATE`/`MODE_DETAIL`/`SYSINFO` keep answering, but with `MODE`/`EDITCTX` (and `MODE_DETAIL`'s `EDITSLOT`/`SOURCE`) forced to safe values rather than whatever was actually read - see each command's own doc above. The screen stream and these three queries are how a client discovers the moment `BOOT` clears.

**Why this exists.** `eva_mode.ko`'s `RESOLVED=1` only means the `sm_poMMI->CMMI::modeManager` pointer chain didn't hit NULL/out-of-bounds - it does not mean the `CModeManager` object has finished constructing. Freshly-allocated-but-not-yet-constructed heap memory reads back as small integers, and `SYS_MODE=0`/`EDITCTX_RAW=1` decode to exactly `MODE=3 EDITCTX=1` ("Program edit while in Combi") - a false-confident reading that looks identical to a real one from the wire format alone. `BOOT` exists specifically to keep that window from ever reaching a client as if it were real state, and to keep it from accepting interactive commands (touch/button/wheel/MIDI/etc.) while nothing meaningful exists yet to receive them.

**How the gate clears** (`update_boot_state()` in `screenremote.c`, polled once/sec while `BOOT=1`, not called at all once cleared - it's a one-way latch for the life of the process):

1. **Debounced `eva_mode.ko` reading, plus a confirmation re-check.** `RESOLVED=1` with the same `(SYS_MODE, EDITCTX_RAW)` pair held continuously for `EVA_DEBOUNCE_MS` (600ms) - any change restarts the streak, which filters out most construction-in-progress churn. The moment that debounce window is first satisfied, the daemon doesn't clear the gate immediately: it logs the detection, sleeps `EVA_CONFIRM_DELAY_MS` (500ms - a deliberate, one-time block of the main loop, safe here since nothing interactive is being served yet anyway), then re-reads `eva_mode.ko` exactly once more. Only if that single re-check still shows the same `RESOLVED=1`/`(SYS_MODE, EDITCTX_RAW)` does the gate actually clear; otherwise the streak resets and debouncing starts over. Typically clears within a couple of seconds of Eva actually finishing initialization. Depends on `sm_pommi_addr` being correct for the Eva build actually running - see `MODE_DETAIL`'s `EVA_STAGE=read_sm_pommi` above for when it isn't.
2. **Eva process-age override.** Independent of `eva_mode.ko` entirely - a plain `/proc` scan for the lowest-PID process named `Eva` (the same tie-break `eva_mode.ko`'s own `find_eva_mm()` uses, to dodge the transient-same-named-process bug documented in `docs/EVA_ModeManager_probe.md`), checked against `/proc/<pid>/stat`'s `starttime`. Once that process has been alive for `EVA_BOOT_UPTIME_OVERRIDE_S` (180s), the gate opens unconditionally regardless of (1). This is also the *only* path that can clear the gate when `eva_mode.ko` isn't loaded at all (kill-switch, or a load failure) - without it, a unit missing that module would stay permanently read-only.
3. **EVA UI rendering (added 2026-07-25).** Reuses, verbatim, the same framebuffer nonblack%/distinct-palette-index signal (and its debounce) already trusted elsewhere in this daemon to time `midi_bridge`'s deferred load - the boot/loading screen is a dead-flat 0%/2-index frame for its entire ~67s duration, even the darkest real UI screen (Set List) is 21%/17, "a single-second snap with an enormous margin." Entirely independent of `eva_mode.ko` and of (1)/(2) - added after a real console-less unit was observed with `EVA_STAGE=read_sm_pommi` (Eva genuinely running, `sm_pommi_addr` wrong for that build) for minutes on end while this exact signal was already firing correctly (that same boot's `midi_bridge` load succeeded on schedule). As fast as (1) normally is, and no less trustworthy than what this daemon already lets gate a live kernel-level tap into Eva's own MIDI queues - a strictly more delicate operation than accepting a `BUTTON`/`TOUCH` command. Confirms Eva is past its loading screen, not that `MODE`/`EDITCTX` are readable - `EVA_STAGE` on `MODE_DETAIL` still separately reports whether (1)'s pointer chain works.

Any of the three signals is sufficient. All are heuristics, not a true "construction complete" signal from Eva itself (no such signal exists anywhere in the driver/OS stack - see `docs/EVA_ModeManager_probe.md` and the OmapNKS4 driver research it links) - but layering a fast content-based check, a slow content-independent wall-clock backstop, and a second, differently-sourced content-based check keeps the window where all three could be fooled at once very small.

---

### Boot splash

Purely cosmetic, and entirely separate from the safety-critical `BOOT` gate above (this affects only what the video stream *looks like* while `BOOT=1`; it has no bearing on which commands are accepted).

Kronos and Nautilus have **completely separate boot-screen paths**, and they need opposite things from this daemon: the Kronos needs its splash substituted in (the panel MCU draws it, so fb1 never sees it), while the Nautilus draws its own boot artwork into fb1 and needs nothing but the progress bar. They share no asset, no geometry and no colour - only the `BOOT=1` gate that turns both on. The Kronos path is described first; [the Nautilus path](#boot-splash-nautilus) follows.

#### Kronos

**The problem.** `/dev/fb1` genuinely doesn't contain the boot background during boot - only the green footer band's loading text (rows ~527-540). The KORG wordmark, engine badges, and "KRONOS / MUSIC WORKSTATION" title lockup - and the progress bar itself - are rendered by the touch panel's own separate firmware/MCU directly onto the physical LCD, never written to fb1 at all - confirmed against the reconstructed `OmapNKS4Module` driver (`kronosology/reconstructed/OmapNKS4Module/video.cpp`): the panel-local progress-bar opcode (`SendFillData`) never carries pixel data, and the only opcode that does (`SendPixelDataRegion`) only ever forwards whatever fb1 actually contains. So a client watching the raw stream during boot would otherwise see scattered text on an otherwise-black frame, nothing like the real screen.

**The fix.** `screenremote.c` composites a static copy of that background under the live fb1 capture's top rows (`apply_boot_splash()`, called from `capture_to_staging()`, and the equivalent row substitution inline in `send_frame()` for pull mode) whenever `BOOT=1` and the asset is loaded - every row from there down (the footer band and anything else) is left exactly as fb1 itself reports it, so the real live loading text still comes through correctly. On top of that, `apply_boot_progress_bar()` (same two call sites) paints the front panel's own live progress bar directly into the outgoing frame - real-time `/proc/OmapNKS4ProgressBar` percent, reconstructed geometry/colours (see that function's own header comment for the kronosology sources), entirely server-side. A client needs no special handling at all: it just displays whatever frame it receives, exactly as it always has. None of this touches `fb1_map` itself, only the outgoing copy - `eva_mode.ko`/pixel-based mode detection keep reading the real, unmodified capture regardless.

**The asset is never committed to git**, matching `kronosology`'s own stance on this bitmap (see `kronosology/docs/modules/KRONOS_V06R06.VSB.md`'s "Boot splash resource" section) - it's Korg's copyrighted artwork, not a protocol fact. The daemon reads it at startup from a file the user deploys onto the Kronos's own filesystem by hand:

| | |
|---|---|
| Path | `/korg/rw/HD/ScreenRemote/boot_splash.bin` (FTP-visible, same directory as the other user-managed files like `.boot`) |
| Format | 9-byte header (`"KSPL"` magic, 1-byte version, width/height as LE u16) followed by raw 8bpp palette-index pixel bytes, width×height of them, indexed against this daemon's own live-captured palette (`source/palette_data.h`) - no separate palette ships with it |
| Generated by | `tools/extract_boot_splash.py <path-to-VSB> <output.bin> [rows]` - run by hand against your own local `KRONOS_Vxxxxx.VSB` firmware image, not part of the build |
| Missing/invalid file | Not an error - `load_boot_splash()`/`parse_boot_splash_buf()` log to stderr and compositing simply stays off; the client sees the plain live fb1 capture during boot, same as before this feature existed |

**Interim compile-time embedded fallback.** While the extraction offset/alignment is still being calibrated (see the correction history below - it took two rounds to get right), re-deploying a separate `boot_splash.bin` after every tweak is slower than it needs to be. `tools/extract_boot_splash.py --header <path>` emits the identical bytes as a plain C byte array instead (or as well - `--bmp`/`--header` both stack with the required `.bin` output), for `#include`-ing directly into `screenremote.c` as `source/boot_splash_data.h` - same `xxd -i`-style embedding convention as this project's other generated headers (`vkbd_ko.h`, `midi_bridge_ko.h`, etc), and still gitignored, still never committed, for the same copyright reason as the on-device file. `load_boot_splash()` tries the on-device file first (so a quick recalibration only needs a file swap, no rebuild) and falls back to this embedded copy only if that file is missing or fails validation - so a build with `source/boot_splash_data.h` present composites correctly straight out of a single `scp screenremote` deploy, with no separate asset file needed at all. Guarded by `__has_include("boot_splash_data.h")` (a GCC extension, available since GCC 5), so a fresh checkout with no generated header builds identically to before this feature existed. Once the offset is fully settled this fallback can be dropped again in favor of the on-device file exclusively.

`extract_boot_splash.py` also remaps the source firmware's own embedded palette (a 768-byte table sitting immediately before the bitmap in the VSB) onto `kronos_palette`'s indices via nearest-RGB matching, so the composited region renders correctly through the exact same `PALETTE`-derived LUT every client already uses - no client-side changes needed. The two palettes are 229/256 byte-identical in practice (per `KRONOS_V06R06.VSB.md`'s own cross-check), so only a couple dozen indices ever need real remapping.

**A note on the VSB's splash offset.** `KRONOS_V06R06.VSB.md` originally documented the splash bitmap at payload offset `0x32800`. That offset renders as a horizontally-rolled image - every row starts partway into its true content and wraps, so the badge row and title lockup each appear as two swapped half-width copies side by side (e.g. `AL-1` wrapping around to sit next to `MS-20ex` instead of ending against a black margin). Fixing that (checking that the KORG wordmark and the KRONOS/MUSIC WORKSTATION title lockup both land within a pixel of dead-center against a real device photo, `BootScreen/Main.png`) landed on `0x326b5` (`0x32800 - 331`) - correct horizontally, but it placed the top of the KORG lettering flush against row 0, when on the real screen it sits 68px down. Row alignment is independent of column alignment for a flat row-major image (a shift of a whole number of rows, i.e. a multiple of 800 bytes, only changes which row content lands in), so shifting 68 more rows earlier fixes that without disturbing the horizontal centering already confirmed: `0x326b5 - 68*800 = 0x25235`, the final correct offset - the KORG glyph's first non-black row lands at exactly row 68 of the result. `extract_boot_splash.py` uses this value; `kronosology`'s `KRONOS_V06R06.VSB.md` has been corrected too (2026-07-19).

<a id="boot-splash-nautilus"></a>
#### Nautilus

**Nothing is composited, and nothing needs to be.** The Kronos needs a substitute because its splash lives in the panel MCU and never reaches fb1. The Nautilus works the other way round: its panel firmware (`NAUTILUS_V01R10.VSB`) contains no boot bitmap at all - a hard negative result, not an unfinished search: the firmware's `Main` chunk is fully accounted for (code, palette table, dispatch tables, ~75 KB of zero padding) with no room for one, and there is no zlib/gzip/BMP/PNG signature anywhere in the file (see `Nautilus Research/MAIN/05_ui_eva/nautilus_boot_splash_search.md`). The machine instead draws its own near-full-screen NAUTILUS boot artwork straight into fb1, so the live capture already shows the real screen.

That was confirmed the hard way on real hardware (2026-09-22): a 3.1.0 prerelease composited the `MainLogo` wordmark from Eva's `EXBITMAPS.PEG` here, and the result showed a visible **second** logo sitting over the machine's own. The overlay was dropped; there is no Nautilus equivalent of `boot_splash.bin`, no `KNLG` asset, and no extraction tool for one.

What the Nautilus branch *does* need is to be kept away from the Kronos asset. The Kronos splash is explicitly **refused** on a Nautilus panel (`boot_splash_active_rows()` / `is_nautilus_boot_screen()`): it validates there by accident - same 800-pixel width, 526 rows fitting inside that fb's 600 - which is exactly how a `boot_splash_data.h` built for a Kronos ended up compositing the KORG/KRONOS artwork onto a Nautilus before 3.1.0.

**Progress bar.** The bar *is* panel-drawn on Nautilus, exactly as on Kronos, so it still has to be composited - and now is. Before 3.1.0 `boot_progress_bar_state()` returned "this hw rev draws no bar at all" for panel hwver 2, which is what the *Kronos* `OmapNKS4Module.ko` does at that hwver - but the Nautilus ships a differently-built module that takes its own branch there. Constants read out of that module (`/sbin/OmapNKS4Module.ko` from a real Nautilus, `HWVER=02`, disassembled 2026-09-22):

| | Kronos 1 | Kronos 2 | Nautilus |
|---|---|---|---|
| Panel `hwver` | (default) | 1 / 3 | 2 |
| Row / col / width | 348 / 146 / 512 | 433 / 78 / 650 | 329 / 153 / 501 |
| Filled, top row | index 9 (bright red) | index 9 | RGB565 `0xfaf4` = **(255, 93, 165)** pink |
| Filled, bottom row | index 1 (dim red) | index 1 | same pink - one colour, not a pair |
| Remainder | index `0xC0` (dark grey) | index `0xC0` | RGB565 `0x4228` = (66, 69, 66) |

The colour difference is structural, not a tweak: the Kronos branches emit four 8bpp `SendFillData` opcodes (two rows x filled/remainder) with a bright/dim red pair, while the Nautilus branch emits two 16bpp `SendFillData16` opcodes, each covering both rows at once, so both rows necessarily carry the same colour. Its pink comes from a named constant in that module, `progressBarFgColor16bpp`. Row 329 is in panel coordinates - the 800x480 the LCD actually shows - which is exactly the crop the v3 stream carries, so no rebasing is needed. Confirmed correct on real hardware 2026-09-22 with no empirical nudge needed, unlike the Kronos 2 numbers. Also confirmed *necessary*: muting this compositing for one boot left the bar missing from the stream entirely, so - unlike the boot logo, which the machine does put in fb1 - the bar really is panel-drawn on Nautilus exactly as it is on Kronos.

Because the Nautilus streams RGB565 natively and v2 clients are refused on that hardware (status `0x03 FORMAT_NEEDS_NEWER_VERSION`), the bar reaches it through the v3 compositor only. Each bar colour still carries both a palette index and an RGB565 word (`struct boot_bar_color`), so the INDEX8 and RGB565 painters can never disagree about what they are drawing.

---

### VERSION

Query the daemon version and build ID.

```
Request:  VERSION\n
Response: VER=<version> BUILD=<build_id>\n
```

Example:

```
VER=3.1.3 BUILD=20261104-3.1.3\n
```

`BUILD` is set at compile time from the date and version string.

---

### CAL_GET / CAL_SET

Store and read back the client's touch calibration mesh on the unit itself, so the calibration follows the instrument rather than the PC that made it.

```
Request:  CAL_GET\n
Response: CAL <text>\n
          CAL NONE\n            (no calibration stored, or the file is not valid)

Request:  CAL_SET <text>\n
Response: OK\n
          ERR INVALID\n         (empty, over 4096 bytes, or a character outside the set below)
          ERR WRITE_FAILED\n
```

`<text>` is opaque to the daemon: it stores and returns it unchanged. The Windows client uses `G=<grid> M=<col,row,dx,dy;...> D=<x,y;...>` (grid size, non-zero mesh node offsets, bias dots). The daemon only accepts the characters `0-9 - , ; = G M D` and space, up to 4096 bytes.

The text is kept in `/korg/rw/HD/ScreenRemote/calibration.txt` (FTP: `SSD1/ScreenRemote/calibration.txt`). Deleting that file returns the unit to an uncalibrated mapping on the next connect. Writes go to a temp file in the same folder and are renamed into place, so a power loss never leaves a truncated file.

Both commands require ownership. `CAL_GET` is also answered while `BOOT=1`, so a client can read it right after connecting. `CAL_SET` is rejected during boot like any other mutating command (3.1.2+).

### MODEL

Query which physical device family/model this daemon is running on.

```
Request:  MODEL\n
Response: FAMILY=<KRONOS|NAUTILUS> MODEL=<code> FB_BPP=<8|16> BOARD=<name> PANEL_HWVER=<n> CPUS=<n> CORES=<n> THREADS=<n> STREAM_FMT=<INDEX8|RGB565LE> STREAM_GEOM=<w>x<h>\n
```

Examples:

```
FAMILY=KRONOS MODEL=KRONOS2 FB_BPP=8 BOARD=IMB-140D PANEL_HWVER=1 CPUS=4 CORES=2 THREADS=2 STREAM_FMT=INDEX8 STREAM_GEOM=800x600\n
FAMILY=NAUTILUS MODEL=NAUTILUS FB_BPP=16 BOARD=IMB-140D PANEL_HWVER=2 CPUS=4 CORES=4 THREADS=1 STREAM_FMT=RGB565LE STREAM_GEOM=800x480\n
```

| Field | Values | Description |
|-------|--------|--------------|
| `FAMILY` | `KRONOS`, `NAUTILUS` | The panel / OS family. Derived from `/dev/fb1`'s native bits-per-pixel (8 = the indexed 800x600 Kronos panel path, 16 = the RGB565 800x480 Nautilus panel path - see section 4.5), corroborated by the front-panel subsystem's own hardware revision (`PANEL_HWVER`, 2 on Nautilus). A disagreement between the two is logged (`screenremote: FAMILY CONFLICT`) and fb1 bpp wins, since that is what the stream geometry must follow. Independent of the motherboard: both Nautilus generations report `NAUTILUS`. |
| `MODEL` | `KRONOS1`, `KRONOSX`, `KRONOS2`, `KRONOS3`, `KRONOS_UNKNOWN`, `NAUTILUS`, `NAUTILUS_AT`, `NAUTILUS_UNKNOWN` | The board generation within `FAMILY`. Since 3.0.2 derived from the DMI motherboard name (`/sys/class/dmi/id/board_name`) first, `/proc/cpuinfo`'s `model name` only as a fallback: Intel `D510MO` → `KRONOS1`, `D525MW` → `KRONOSX`, ASRock `IMB-140D` → `KRONOS2` (Kronos OS) or `NAUTILUS` (the original Nautilus, which shipped on the Kronos 2 board), ASRock `N3160TM-ITX-K` / J3160-class → `KRONOS3` (Kronos OS) or `NAUTILUS_AT` (Nautilus OS - the later Nautilus / Nautilus AT generation; `AT` is a board-generation label, the daemon cannot see whether the keybed has aftertouch). Board-vs-CPU disagreements and unrecognised boards are logged server-side (`screenremote: MODEL CONFLICT` / `unrecognised board`). `*_UNKNOWN` means `FAMILY` was determined but neither the board nor the CPU matched a known part - still safe to trust `FAMILY`. `KRONOS3` remains unverified against a real unit. |
| `FB_BPP` | `8`, `16` | The raw framebuffer bpp `FAMILY` was derived from, for a caller that wants the underlying signal directly. |
| `BOARD` | string | DMI motherboard name with spaces replaced by `_` (`N3160TM-ITX-K`, `IMB-140D`, ...), or `UNKNOWN` (3.0.2+). `SYSINFO` carries the vendor and BIOS version too. |
| `PANEL_HWVER` | integer | `/proc/OmapNKS4HardwareVersion` - the NKS4 front-panel subsystem's hardware revision (2 = Nautilus WVGA panel; 0/1/3 = Kronos 1/2 panels), -1 if unreadable (3.0.2+). |
| `CPUS` / `CORES` / `THREADS` | integers | Online logical CPUs, distinct physical cores, and logical CPUs per core, read from `/sys/devices/system/cpu/*/topology` at startup (3.0.2+). Kronos 1/X/2: `4 / 2 / 2` (two hyperthreaded Atom cores). Nautilus and Kronos 3: `4 / 4 / 1` (four real Celeron cores, no HT). Use these; never derive a core count from `FAMILY`. |
| `STREAM_FMT` / `STREAM_GEOM` | | The v3 stream's native pixel format and visible geometry (section 4.5), for a control-port caller that has not opened the stream (3.0.2+). |

All fields are computed once at startup (right after the framebuffer is opened) and cached for the life of the process - safe to poll cheaply, or just read once per connection. The same three facts (plus the raw, unparsed CPU string) are also available via `SYSINFO`'s `MODEL_FAMILY`/`MODEL`/`MODEL_CPU` fields, and a coarser `FAMILY` is broadcast in the [UDP discovery](#2-udp-discovery) reply before a client even opens a socket to this port.

---

### SYSINFO

Query a snapshot of system metrics. The response is a multi-line block terminated by `OK\n`.

```
Request:  SYSINFO\n
Response: <key>=<value>\n ... OK\n
```

See [Section 11](#11-sysinfo-field-reference) for the full field reference.

Note: CPU percentage fields require two successive `SYSINFO` calls to be meaningful. The first call will report `-1` for all `CPU*_PCT` fields because there is no prior sample to compute a delta from. The second and subsequent calls report the average CPU utilisation since the previous call.

---

### MIDI_SEND

Inject raw MIDI bytes into the Kronos MIDI engine. Requires the MIDI injection module to be loaded.

```
Request:  MIDI_SEND <hex>\n
Response: OK\n                    (bytes injected)
          ERR MIDI_NOT_LOADED\n   (midi_bridge.ko not loaded)
          ERR BAD_HEX\n           (hex decode failed)
```

| Argument | Type | Description |
|----------|------|-------------|
| hex | string | Hex-encoded MIDI bytes (pairs, spaces allowed). Example: `90 3C 7F` (Note On, middle C, velocity 127) |

The hex string is decoded and written to `/proc/.midi_in` which passes the bytes directly to the Kronos MIDI receive function. Any valid MIDI message can be sent: note on/off, CC, program change, SysEx, etc. Maximum message size is 4096 bytes. Always send complete hex pairs - an odd-length trailing nibble is decoded safely as of 1.11.2 (previously undefined behavior at the string boundary) but is still not a well-formed byte, so the resulting message content is unspecified; malformed hex should be avoided rather than relied on for any particular truncation behavior.

**Continuous Controller throttling.** If `hex` decodes to exactly one 3-byte Control Change message (status `0xBn`), the daemon rate-limits it per `(status, controller)` pair to at most one injection every 7 ms, keeping only the latest value seen; the final value is always delivered once the controller stops moving. This prevents a fast controller sweep (e.g. many rapid `MIDI_SEND` calls moving mod wheel or breath CC) from flooding OA's MIDI queue and delaying other MIDI stuck behind it. The daemon still replies `OK\n` immediately regardless of whether the byte was injected immediately or held for coalescing. Notes, pitch bend, SysEx, and any multi-byte message are never throttled and are injected as sent.

---

### SYSEX

Send a SysEx message and capture the response. The daemon injects the SysEx via the `midi_tcp` subprocess and monitors the MIDI output stream for the reply.

```
Request:  SYSEX <hex>\n
Response: SYSEX_RESP <hex>\n      (captured response as hex)
          ERR MIDI_NOT_LOADED\n   (midi_bridge.ko not loaded or capture unavailable)
          ERR BAD_SYSEX\n         (hex decode failed or first byte is not F0)
          ERR TIMEOUT\n           (no response received within timeout)
```

| Argument | Type | Description |
|----------|------|-------------|
| hex | string | Hex-encoded SysEx message (must start with `F0`, should end with `F7`). Spaces allowed between hex pairs. |

The capture timeout is approximately 5 seconds. The response includes the first complete F0...F7 SysEx message received from the Kronos after the request is sent, up to 65536 bytes. For SysEx request/response to work, **Global > MIDI > "Enable Exclusive" must be ON** on the Kronos, or SysEx messages are silently ignored.

**Small exchanges only.** `SYSEX` captures a *single* `F0...F7` block and caps at 65536 bytes, so it suits short request/response exchanges (mode request, current performance id, a name dump). To retrieve a **large** object (a full Set List is ~79 KB) or a multi-object bank dump, do **not** use `SYSEX` - send the request with `MIDI_SEND` and collect the resulting `0x73` Object Dump reply off the MIDI bridge stream (port 9875; see [Section 8](#8-midi-bridge---port-9875)), which streams SysEx incrementally with no size cap.

**Asynchronous delivery.** The `midi_tcp` subprocess forwards all MIDI output from the Kronos (note events, CC, SysEx, real-time bytes) as a continuous stream without buffering or request/response pairing. Non-SysEx MIDI events such as note-on/note-off may arrive interleaved with the SysEx response. Delivery order within the stream is preserved (TCP guarantees this), but clients must be prepared to discard or buffer non-SysEx messages that arrive while waiting for a response. Response correlation is by payload content: Korg SysEx messages carry a manufacturer ID (0x42), model ID (0x68 for Kronos), and a function code that identifies the message type - match on those rather than on timing or position in the stream.

---

### MIDI_STATUS

Query the state of the MIDI injection subsystem.

```
Request:  MIDI_STATUS\n
Response: MIDI_LOADED=<0|1>\n
          MIDI_IN=<0|1>\n
          MIDI_CAPTURE=<0|1>\n
          OK\n
```

| Field | Description |
|-------|-------------|
| `MIDI_LOADED` | 1 if `midi_bridge.ko` was loaded successfully |
| `MIDI_IN` | 1 if `/proc/.midi_in` is open and writable |
| `MIDI_CAPTURE` | 1 if `/proc/.midi_ring` is available and MIDI output capture is active (channel messages and SysEx) |

---

## 8. MIDI bridge - port 9875

The MIDI bridge is a standalone TCP service (`midi_tcp` subprocess) that runs alongside the main daemon. Unlike the stream and control ports it requires **no authentication**; admission is subject to the connection and IP restrictions below.

### 8.1 Connection

Connect to TCP port 9875. The port is not configurable. One external MIDI connection is allowed; another is rejected without disturbing the existing connection. One separate connection from `127.0.0.1` is reserved for the daemon's own capture. `TCP_NODELAY` is set on accepted sockets.

While a screen stream is connected, the external MIDI peer must have the same IP address as that stream's owner. When a different screen owner takes over, an external MIDI connection from another IP is closed. Owner changes propagate asynchronously to the MIDI subprocess, so enforcement is not instantaneous. Without a screen stream, one standalone MIDI connection is allowed. IP matching is not authentication and cannot distinguish applications behind the same IP.

**Diagnostic logging.** `midi_tcp` records socket-close reasons in `/korg/rw/tmp/midi_tcp.log`, rotating to `.log.1` at 1 MiB per file. Entries contain wall/monotonic timestamps, PID, peer address/port, reason, operation result/errno, queued outbound bytes (`outq`) and actual send-buffer size (`sndbuf`). `-1` for either socket metric means unavailable. Payloads and credentials are not logged. The helper's `-l <path>` overrides the path; `-l ""` disables logging. An unavailable log never prevents a connection from closing. Logging occurs only on close/rejection, not per packet; regular-file writes can still incur filesystem latency.

**Capture pressure diagnostics.** The module parameter `tap_diag` defaults to `0`. For an instrumented module, root can write `1` to `/sys/module/midi_bridge/parameters/tap_diag`, then read `/proc/.midi_ports` before/after a read-only dump. No capture reader is opened by reading this status file. Each tap appends `samples`, `peak`, `full`, `over`, `native_peak`, `native_full`, `tap_worst`, `native_worst`, `tied`, and `diag_invalid` alongside its existing `cap` and `readerIdx`. Counters accumulate across ring resets and diagnostic enable/disable until the queue is rediscovered or the module is reloaded; disabling sampling does not clear them.

Samples cover nonempty drains only. `peak` is our tap's largest observed unread-byte backlog; `full`/`over` count samples at/above or strictly above capacity. Native-reader fields summarize the other readers, excluding our tap; `*_worst` and `tied` compare their sampled maximum with our backlog. `diag_invalid` counts failed or inconsistent native snapshots, which are excluded from native comparisons. Snapshots are concurrent, approximate observations, not OA write-rejection counters; a write can fail before the queue is full, and pressure between samples can be missed. Sampling adds fault-safe codec-memory reads only on nonempty drains and may perturb timing. Compare runs with sampling off/on; do not infer causation from a peak alone.

### 8.2 Outbound - Kronos MIDI output -> client

Once connected the server streams raw MIDI bytes captured from the Kronos MIDI output engine. There is no framing or length prefix - the byte stream follows the standard MIDI byte protocol and clients are responsible for parsing it into complete messages.

**Captured message types:**

| Type | Status byte | Notes |
|------|-------------|-------|
| Note Off | `0x8n` | |
| Note On | `0x9n` | |
| Polyphonic Aftertouch | `0xAn` | |
| Control Change | `0xBn` | |
| Program Change | `0xCn` | |
| Channel Aftertouch | `0xDn` | |
| Pitch Bend | `0xEn` | |
| System Common | `0xF1`-`0xF6` | MTC, Song Position, Song Select, Tune Request |
| SysEx | `0xF0` ... `0xF7` | Korg SysEx: responses, and bulk data dumps (Set List / All Data / Object Dumps) |
| Real-time | `0xF8`-`0xFF` | Clock, Start, Continue, Stop, Active Sensing - only if MIDI clock output is enabled on the Kronos |

**What is NOT captured:**

Internal Korg STG message-bus traffic (e.g. patch-name parameter broadcasts) never reaches the physical MIDI output layer and will not appear in the stream. These were incorrectly captured in versions prior to 1.7.4.

**Generic, destination-agnostic capture.**

The stream is a **single generic MIDI-out feed**: it carries everything the Kronos transmits - live performance (notes, CC, program/combi change, aftertouch, pitch bend, system-common) **and** SysEx responses and bulk data dumps - regardless of which physical destination (DIN or USB) a message is bound for, and the client never has to know or choose. Concretely, the kernel module taps OA's shared performance queue **once** plus every out-port's per-destination dump queue, and merges them into this one stream.

- **No duplication.** Each performance message appears **exactly once**, even when both DIN and USB outputs are enabled - they share one source queue, read once.
- **Bulk data dumps are captured** to any destination. A dump sent to **USB** streams at memory speed (~800 KB/s+); one sent to **DIN** arrives at 5-pin MIDI speed (~3.6 KB/s) - the same bytes, just slower off the wire. Either way it lands on this one stream with no size cap.
- OA may still emit its own genuine copies of some messages (e.g. a program change echoed per active timbre). Those are real MIDI from the Kronos, not a capture artifact, and are passed through unchanged.

*(Real-time footprint, since 1.9.2: this continuous tap accesses the codec's real-time-critical memory, so it depends on the daemon being pinned off the audio engine's CPU core - see "Ring buffer and backpressure" below. The daemon always loads `midi_bridge.ko` with `tap_shared=1`. The module's own compiled-in default is 0; that `tap_shared=0` mode drops live-performance capture and reads the codec queues only inside a request-scoped dump window, for a minimal-footprint dump-only build, and is never selected by the daemon.)*

**Migration note (pre-1.9.0):** early revisions captured per physical port and doubled every event, and this doc once told clients to deduplicate consecutive identical messages within ~5 ms. **That dedup logic must be removed** - treat every message as a distinct event.

**Running status:**

Channel and system-common messages are reassembled by the `midi_tcp` parser and broadcast as complete, fully-formed messages (each with an explicit status byte), so clients do not need to implement running-status tracking for those.

**SysEx streaming:**

SysEx is the exception. Rather than buffer a whole `F0...F7` block and broadcast it at once, `midi_tcp` **streams SysEx bytes to clients incrementally, in chunks of up to 1 KB** (and flushes again at `F7`). This lets an arbitrarily large object - a full Set List dump is ~79 KB - traverse the bridge with **no size cap**, and keeps a client's activity/keepalive logic fed throughout a multi-second transfer. Only the first chunk carries the `F0` and only the last carries the `F7`; clients reassemble the message across chunk (and TCP) boundaries exactly as they already parse the raw byte stream (Section 8.2). *(Before this change SysEx was buffered whole and capped at 64 KB, which silently truncated any larger object and dropped its trailing `F7`, so a Set List dump never completed on the client.)*

**Ring buffer and backpressure:**

The kernel module (`midi_bridge.ko`) captures MIDI out by attaching as an additional reader on OA's own transmit queues - it does **not** patch OA code. Captured bytes are staged in a 64 KB circular ring and drained to `midi_tcp` when it reads. Data written to the ring before any client is connected is discarded when the first client connects (the read cursor is reset). Draining is **best-effort**: if the client falls behind, the module skips its own copy forward rather than hold OA's transmit queue back - so a slow or stalled client can **never** throttle or corrupt the Kronos's real MIDI output; the only casualty is the client's own captured copy of the bytes it was too slow to read. Dropped bytes are counted in `overflow` in `/proc/.midi_ports` and should read `0` in normal use. A full USB Set List / All Data dump (multiple MB) has been verified to capture losslessly (`overflow=0`) at ~800 KB/s.

**Real-time safety (1.9.2).** OA's transmit queues live in the codec's real-time-critical memory, so continuously tapping them is safe only because the daemon and its `midi_tcp` subprocess are pinned to a CPU core away from the audio engine's core (`sched_setaffinity`). Two related operational notes for host software:
- **MIDI is unavailable for roughly the first minute after power-on.** `midi_bridge` is loaded only after the Kronos UI has finished initializing (the port `9875` listener does not exist before then); a connection attempt before that simply fails and should be retried. `MIDI_STATUS` (Section 7) reports readiness.
- The core-pinning is internal and needs no client action, but it is why streaming + continuous MIDI capture can run together without disturbing the synth. *(Earlier builds let the OS schedule streaming onto the audio core; during the boot-settling window that starved the real-time engine and froze the UI - the whole reason capture is gated on both the core pinning and the deferred, post-UI load.)*

*(Pre-1.9.0 revisions inline-hooked OA's output drain and used a shared spin-trylock that dropped a whole batch whenever the reader held the lock; under a dense bulk dump this punched holes into the SysEx byte stream and corrupted large objects. The current reader-tap design has neither hazard.)*

### 8.3 Inbound - client MIDI -> Kronos

Write raw MIDI bytes to the TCP connection to inject them into the Kronos MIDI receive engine (`MidiInPortGeneric7Receive`). Any valid MIDI message type is accepted: note on/off, CC, program change, pitch bend, SysEx, real-time, etc.

Requests are injected into the Kronos's **USB** input port, so the Kronos routes its reply back out the fast USB path - a Set List dump returns in well under a second rather than the ~25 s a DIN-routed reply would take. The reply appears on the port-9875 outbound stream (Section 8.2); the normal dump workflow is *inject the request, then collect the reply off that stream*. (In the non-default `tap_shared=0` dump-only build, injecting is also what opens the outbound capture window.)

Maximum single write: 4096 bytes (kernel module buffer limit). Larger payloads must be split across multiple writes.

### 8.4 Single-client semantics

The external client and daemon's internal loopback capture share one input and output channel:

- MIDI output is forwarded to both connections with `send(..., MSG_DONTWAIT)`. Each socket requests a **256 KB send buffer**. A short or failed send closes that connection rather than silently dropping bytes from a SysEx stream.
- MIDI injected by either connection is delivered to the instrument. Injected data is echoed only if the instrument itself emits it as MIDI output.

### 8.5 Ring cursor reset

The ring cursor is reset (pre-connection buffered data discarded) when the **first** connection arrives. An external client connecting while the daemon's internal capture is already active begins at the current write position and may receive mid-message data if it arrives during a capture burst. Clients should implement standard MIDI re-sync logic (scan forward for the next status byte with bit 7 set if the first byte received is a data byte).

### 8.6 Retrieving program & combi names (Kronos SysEx notes)

Pulling the names of every program/combi in a bank is a common tooling task, and the Kronos firmware has a **non-obvious asymmetry** that is easy to misdiagnose. These notes apply to any client (this daemon or otherwise) that requests Object Dumps over MIDI; they are properties of the **Kronos**, not of the bridge. All are hardware-verified (2026-07-08). Names are carried in Object Dump replies (`0x73`) at data offset 0 (24 bytes, 8->7 packed) for both the full object (`0x00` Program / `0x01` Combi) and the name-only object (`0x13` Program Name / `0x12` Combi Name).

**Bank numbers** (KRONOS MIDI Implementation, *2 bank map):

| Object | Preset / read-only banks | USER-writable banks |
|--------|--------------------------|---------------------|
| Program / Program Name (`0x00`/`0x13`) | `0x00`-`0x05` (INT-A...F), `0x10`-`0x1A` (GM, g(1)-g(9), g(d)) | `0x40`-`0x4D` (USER-A...G, AA...GG) |
| Combi / Combi Name (`0x01`/`0x12`) | `0x00`-`0x06` (INT-A...G) | `0x40`-`0x46` (USER-A...G) |

**The asymmetry - the whole-bank name enum is preset-only.** The **Dump Bank Request** (`func 0x77`, e.g. `F0 42 3g 68 77 13 <bank> F7`) works for the **preset** banks (INT, GM/g) and streams all 128 names in ~20 ms, but for every **USER-writable** bank it returns a **Reply (`func 0x24`) with code 4 "target object not found"** - even when the bank is fully populated. This is a firmware limitation of the name-only enum, not an empty bank and not a permissions issue.

- There is **no** "banks per session" throttle. A persistent belief that the Kronos rejects everything after ~13 banks was a misreading of *this* preset-only reject (preset banks dump, USER banks reject). Preset `0x77` enums and USER per-object fetches (below) both stream reliably with no session cap.

**The workaround - request each object individually with `func 0x72`.** The single **Object Dump Request** (`func 0x72`) works for **every** bank, including USER:

```
Request (one name):  F0 42 3g 68 72 <obj> <bank> <idH> <idL> F7
   obj  = 0x13 (Program Name) or 0x12 (Combi Name)
   idH  = (index >> 7) & 0x7F,  idL = index & 0x7F     (index 0..127)
Reply:               F0 42 3g 68 73 <obj> <bank> <idH> <idL> <version> <name...> F7
```

Loop `index` 0...127 to pull a whole USER bank. Empty slots reply with a **blank-named** object (not a reject), so all 128 indices respond for a bank that exists.

**Pacing is mandatory - never burst.** Injecting a bank's worth of requests back-to-back **overruns the Kronos MIDI-in**: it drops *every* reply and can corrupt a request in flight (a lost `F7`), which makes the Kronos pop a user-facing **"MIDI Receiving Error"** dialog. Two safe patterns, both verified at a clean 128/128:

- **Batched (recommended):** concatenate ~32 `0x72` requests into one injection (keep it under the ctrl port's ~2 KB line limit if using `MIDI_SEND`; the bridge's inbound path caps a single write at 4096 bytes - see Section 8.3), then **wait for that batch's `0x73` replies to go idle (~350 ms) before sending the next batch**. ~4 batches pull a 128-object bank in ~2 s.
- **Paced singles:** one `0x72` request every ~10 ms.

Also avoid **connection churn**: if you inject via the one-shot control port (`MIDI_SEND`, one TCP connection per command - Section 6.1), one-connection-per-request is ~2688 connections for a full 21-bank user sweep and can overwhelm the daemon. Batching (~4 injections/bank) or a persistent control session (Section 6.2) avoids this.

**Absent vs. empty vs. rejected** when driving a sweep: match replies by content (Section 7 `SYSEX` note) - a `0x73` with the requested `obj`/`bank` is a name (blank or not); a `0x24` code 4 with no `0x73` for that bank means the whole-bank enum was refused (you asked with `0x77` on a USER bank - switch to `0x72`). A bank that yields no reply to a full first batch of `0x72` requests (after a generous wait) is genuinely absent/nonexistent.

---

## 9. Button name reference

The names below are used only by the deprecated `BUTTON` and `CHORD` commands and describe the **Kronos** panel. The codes are what [`BTN`](#btn--btn_down--btn_up) takes on a Kronos; other models (Nautilus) assign different buttons to some codes.

Button names are case-sensitive and must be uppercase. The `code` column is the button's flat NKS4 hardware scan code (0-127) - see [Section 7.0](#70-front-panel-injection-architecture-as-of-1100) for what that means and how it was obtained. Every code below was captured directly off a real unit's NKS4 test/calibration mode (one physical press per button) and independently cross-checked against `OA.ko`'s own `ButtonPressHandler` disassembly.

**`INC`/`DEC`** (front-panel value +/-, codes 51/52) were captured in a dedicated follow-up pass after the main table, independently of the "PanelSW+/-" label an earlier capture pass used for the same two codes - two captures agreeing on the same codes for what both the C# and Python clients already call `INC`/`DEC` confirms it's one physical button pair with one correct name, not two.

See [`nks4_firmware_crossref.md`](nks4_firmware_crossref.md) for a cross-check of this table against the panel controller's own firmware — including a naming curiosity (`SETLIST` is internally called `"Live"`), confirmed bi-color LEDs on the Sampling and Seq transport buttons, and an unconfirmed possible gap around KARMA module selection.

### Navigation

| Name | code | Description |
|------|------|-------------|
| `EXIT` | 8 | Exit button |
| `ENTER` | 23 | Enter / confirm button |

### Value control

| Name | code | Description |
|------|------|-------------|
| `INC` | 51 | Increment the currently selected value |
| `DEC` | 52 | Decrement the currently selected value |

### Mode select

| Name | code | Description |
|------|------|-------------|
| `SETLIST` | 7 | Setlist mode |
| `COMBI` | 1 | Combi mode |
| `PROGRAM` | 2 | Program mode |
| `SEQUENCE` | 3 | Sequence mode |
| `SAMPLING` | 4 | Sampling mode |
| `GLOBAL` | 5 | Global mode |
| `DISK` | 6 | Disk mode |

### Utility

| Name | code | Description |
|------|------|-------------|
| `HELP` | 9 | Help button |
| `COMPARE` | 10 | Compare button |
| `RESET` | 75 | Reset Controls button |

### Numeric pad

| Name | code | Description |
|------|------|-------------|
| `NUM0` - `NUM9` | 11, 12-20 | Numeric keys 0-9 (0 is code 11, then 1-9 are codes 12-20 in order) |
| `NUM_DASH` | 21 | Numeric dash / minus |
| `NUM_DOT` | 22 | Numeric dot / decimal |

### Mix Play buttons

`MP1` through `MP8` = codes 58-65 in order.

### Mix Select buttons

`MS1` through `MS8` = codes 66-73 in order.

### Bank buttons

| Name | code | Description |
|------|------|-------------|
| `BANK_IA` - `BANK_IG` | 24-30 | Internal banks A through G, in order |
| `BANK_UA` - `BANK_UG` | 31-37 | User banks A through G, in order |

### Sequencer

| Name | code | Description |
|------|------|-------------|
| `SEQ_PAUSE` | 38 | Pause |
| `SEQ_REW` | 39 | Rewind |
| `SEQ_FF` | 40 | Fast forward |
| `SEQ_LOCATE` | 41 | Locate / return to start |
| `SEQ_REC` | 42 | Sequencer record |
| `SEQ_START` | 43 | Sequencer start / stop (same physical button drives both) |
| `TAP_TEMPO` | 44 | Tap tempo |

### Sampling

| Name | code | Description |
|------|------|-------------|
| `SMPL_REC` | 45 | Sampling record |
| `SMPL_START` | 46 | Sampling start |

### Channel strip / control surface

| Name | code | Description |
|------|------|-------------|
| `MIX_KNOBS` | 74 | Mixer Knobs selector |
| `SOLO` | 76 | Solo (fires on release; the daemon sends press+release so the release event triggers it) |
| `MODULE_CONTROL` | 47 | Module Control |
| `KARMA_ONOFF` | 48 | Karma On/Off |
| `KARMA_LATCH` | 49 | Karma Latch |
| `DRUM_TRACK` | 50 | Drum Track select |
| `TIMBRE_TRACK` | 53 | Timbre/Track select |
| `AUDIO_TRACK` | 54 | Audio select |
| `EXT_TRACK` | 55 | Ext select |
| `RTKNOBS_KARMA` | 56 | "RT Knobs/Karma" control-surface page select |
| `TONE_ADJUST` | 57 | Tone Adjust |
| `SW1` | 77 | Front-panel switch 1 |
| `SW2` | 78 | Front-panel switch 2 |

---

## 10. Analog device code reference

The `SLIDER`, `KNOB`, `VSLIDER`, `JOYSTICK`, `VECTOR`, `RIBBON` (X axis), `AFTERTOUCH`, `PEDAL`, and `FOOTSWITCH` commands (Section 7) are all hardware-confirmed against a real unit and accept a direct jump to any target value. `DAMPER` and `TEMPO` are also hardware-confirmed, and take the same `byte0 = value * 2` input, but neither can be jumped to directly - a large single-step change produces inconsistent, non-repeatable results, while a smooth monotonic ramp through every intermediate value is clean and precisely reproducible (confirmed both ways for `TEMPO`: identical results ascending and descending). Both commands ramp internally now, so this is handled for the caller - see their own sections below. `RIBBON`'s Z axis remains the one untested exception - its device code is real (a confirmed dispatch entry), but no command has verified how its value is interpreted. Static analysis of `OA.ko`'s own `AnalogControllerHandler` dispatch tables (three separate jump tables, each entry a real relocation to a named `CSTGControllerInfo::Analog*Handler` method) identified the **full** `eSTGAnalogDeviceCode` range with high confidence, and every one of these was independently cross-checked against the official Kronos Operation Guide's front-panel control list to confirm it's a real, standard control - not inert code shared from another product in the same codebase with no hardware behind it on this unit. Device code 24 remains deliberately unexposed - a context-dependent effects-rack edit, not a fixed control.

| Code | Handler | Control | Status |
|------|---------|---------|--------|
| 1 | `AnalogJoystickXHandler` | Joystick (item 12 in the Kronos manual), left/right - pitch bend | **Hardware-confirmed** - circular sweep test |
| 2 | `AnalogJoystickYHandler` | Joystick (item 12), forward/back - vibrato/wah | **Hardware-confirmed** - circular sweep test |
| 3 | `AnalogRibbonXHandler` | Ribbon controller (item 13), finger position | **Hardware-confirmed** - center/max/min sweep |
| 4 | `AnalogRibbonZHandler` | Ribbon controller (item 13), second axis - real dispatch entry confirmed, but which physical property it reads is not verified (a ribbon's "Z" axis commonly means touch pressure, unconfirmed here) | Command implemented, scaling unverified |
| 5 | `AnalogVectorXHandler` | **Vector Joystick** (item 9) - Vector Synthesis. A genuinely separate physical joystick from codes 1/2, not a duplicate | **Hardware-confirmed** - circular sweep test |
| 6 | `AnalogVectorYHandler` | Vector Joystick (item 9), other axis | **Hardware-confirmed** - circular sweep test |
| 7 | `AnalogAftertouchHandler` | Keybed channel aftertouch | **Hardware-confirmed** - 0/half/full/half/0 sweep |
| 8-15 | (per-page `knobHandlers`) | RT Knobs 1-8 | **Hardware-confirmed** - see `KNOB` |
| 16-23 | (per-page `sliderHandlers`) | Sliders 1-8 | **Hardware-confirmed** - see `SLIDER` |
| 24 | (context handler) | Effects-rack parameter edit - only reachable in an effects-editing UI context, not a fixed physical control; do not treat as a stable device | Identified, not hardware-tested |
| 25 | `AnalogValueSliderHandler` | Value Slider | **Hardware-confirmed** - see `VSLIDER` |
| 26 | `AnalogTempoHandler` | Tempo - non-linear 0-127 to ~40-300bpm curve, requires a gradual ramp (same behaviour class as `DAMPER`) | **Hardware-confirmed** - see `TEMPO` |
| 27 | `AnalogFootPedalHandler` | Rear-panel assignable PEDAL jack | **Hardware-confirmed** - 0/half/full/half/0 sweep, large jumps fine |
| 28 | `AnalogFootSwitchHandler` | Rear-panel assignable foot SWITCH jack | **Hardware-confirmed** - on/off tap |
| 29 | `AnalogDamperHandler` | Rear-panel DAMPER jack (sustain / half-damper) | **Hardware-confirmed**, but requires a gradual ramp - see `DAMPER` command notes |
| 30 | `SetControllerAssignment` | **Not a physical control** - assigns what a controller maps to, a system action rather than a value reading. Out of scope for this table | Identified, different kind of action |

"Identified" means: a real, named dispatch table entry in `OA.ko` reaching a plausible handler for a control confirmed to physically exist on this hardware by the Kronos manual - high confidence, but no injected value has been confirmed to produce the expected on-screen/audible result the way the hardware-confirmed group has.

---

## 11. SYSINFO field reference

All fields are plain ASCII decimal unless otherwise noted. Fields that cannot be read from the system are omitted from the response.

| Field | Type | Description |
|-------|------|-------------|
| `MODEL_FAMILY` | string | Same as the [`MODEL`](#model) command's `FAMILY` field: `KRONOS` or `NAUTILUS` |
| `MODEL` | string | Same as the [`MODEL`](#model) command's `MODEL` field - see that section for the full code list, including the unconfirmed `KRONOS3`/conflict-case `NAUTILUS_UNKNOWN` values |
| `MODEL_CPU` | string | Raw `/proc/cpuinfo` `model name` string this was derived from, e.g. `Intel(R) Atom(TM) CPU D2550 @ 1.86GHz` |
| `UPTIME` | integer | System uptime in seconds (from `/proc/uptime`) |
| `LOAD` | `f f f` | 1, 5, and 15-minute load averages, two decimal places (from `/proc/loadavg`) |
| `MEM_TOTAL_KB` | integer | Total RAM in kilobytes |
| `MEM_FREE_KB` | integer | Free RAM in kilobytes |
| `MEM_AVAIL_KB` | integer | Estimated available RAM (free + buffers + cached) in kilobytes |
| `CPU_PCT` | integer | Aggregate CPU utilisation percentage since last SYSINFO call; -1 on first call |
| `CPU_COUNT` | integer | Online logical CPUs (3.0.2+; same as `MODEL`'s `CPUS`) |
| `CPU_CORES` | integer | Physical cores (3.0.2+; same as `MODEL`'s `CORES`) |
| `CPU_THREADS_PER_CORE` | integer | Logical CPUs per core - 2 on hyperthreaded Kronos 1/X/2, 1 on Nautilus / Kronos 3 (3.0.2+) |
| `CPU_DAEMON_MASK` | hex bitmask | The CPUs this daemon (and its `midi_tcp` child) are pinned to - `0x8` (CPU3) on Nautilus, `0x3` (core 0) on Kronos (3.0.2+; see `pick_cpu_affinity()` in the source) |
| `CPU_RT_MASK` | hex bitmask | CPUs hosting at least one RTAI real-time task per `/proc/rtai/scheduler` (`0xf` on Nautilus: OA runs a worker on every core; `0x0` if RTAI isn't readable) (3.0.2+) |
| `CPU0_PCT` - `CPU<n>_PCT` | integer | Per-logical-CPU utilisation percentage, one line per online CPU (`CPU_COUNT` of them); -1 on first call |
| `AUDIO_SR` | integer | Audio sample rate in Hz |
| `AUDIO_OUT_CH` | integer | Number of audio output channels |
| `AUDIO_RTO` | integer | Audio round-trip overrun count (from `/proc/KorgUsbAudio`) |
| `AUDIO_MIDI_RT` | integer | MIDI output real-time call count |
| `DISK_FREE_MB` | integer | Free space on `/korg/rw` in megabytes |
| `DISK_TOTAL_MB` | integer | Total size of `/korg/rw` in megabytes |
| `RW2_FREE_MB` | integer | Free space on `/korg/rw2` (second internal SSD) in megabytes. **Both RW2 fields are omitted entirely unless a second SSD is really mounted there** (3.1.0+) - see the note below the table |
| `RW2_TOTAL_MB` | integer | Total size of `/korg/rw2` in megabytes |
| `USB0_MNT` | string | Mount point of first USB drive |
| `USB0_FREE_MB` | integer | Free space on first USB drive in megabytes |
| `USB0_TOTAL_MB` | integer | Total size of first USB drive in megabytes |
| `USB1_MNT` | string | Mount point of second USB drive (if present) |
| `USB1_FREE_MB` | integer | Free space on second USB drive in megabytes |
| `USB1_TOTAL_MB` | integer | Total size of second USB drive in megabytes |
| `USB_COUNT` | integer | Number of mounted USB drives detected (0-2) |
| `BOARD_VENDOR` / `BOARD_NAME` / `BIOS_VERSION` | string | DMI motherboard identity (`ASRock` / `N3160TM-ITX-K` / `L0.07E` on the Nautilus AT board), `UNKNOWN` if the kernel exposes no DMI (3.0.2+) |
| `PANEL_HWVER` / `FB_BPP` | integer | Same as the `MODEL` command's fields (3.0.2+) |
| `SENSOR<n>` | string | Every temperature input found, on every hwmon chip, unfiltered and in discovery order: `<chip> <label> <celsius>` (label `-` if the chip publishes none). Diagnostics - includes the implausible readings that `TEMP<n>` filters out (3.1.0+) |
| `HWMON` | string | Driver name of the chip the selected CPU probe came from (`nct6793` on the N3160TM-ITX-K) (3.0.2+) |
| `TEMP<n>` | integer | The **selected** temperature probes in degrees Celsius, CPU first, implausible readings excluded - so `TEMP1` is always the one worth displaying (3.1.0+). Before 3.1.0 these were raw `temp<n>_input` in chip order, which put an unconnected 113-117 °C input in `TEMP1` on the N3160TM-ITX-K. The raw inputs are still reported, as `SENSOR<n>`. |
| `TEMP<n>_LABEL` | string | The chip's label for `TEMP<n>` (`CPUTIN`, `SYSTIN`, `AUXTIN0`, ...) when it provides one (3.0.2+) |
| `TEMP_CPU` | integer | The CPU temperature - the highest-scoring probe across every chip (see the selection note below), always equal to `TEMP1` when one was identified (3.0.2+; 35 on the Nautilus AT at idle) |
| `TEMP_CPU_SRC` | string | Which probe `TEMP_CPU` came from, as `<chip> <label>` - e.g. `nct6793 CPUTIN`, or `coretemp Package_id_0` on a board with a working `coretemp` (3.1.0+) |
| `TEMP_ACPI` | integer | `/sys/class/thermal/thermal_zone0` (ACPI), when present (3.0.2+) |
| `FAN<n>_RPM` | integer | Every fan header the first fan-capable chip exposes. `FAN1_RPM` keeps its pre-3.0.2 meaning - but on the N3160TM-ITX-K the only populated header is `FAN2` (~400 RPM); `FAN1` is unused and reads 0. |
| `FAN_RPM` | integer | The first fan header that is actually spinning (3.0.2+) - the value to display |
| `MODE` | integer | Current Kronos mode (same values as STATE command) |
| `EDITCTX` | integer | Program-edit-in-context sub-state (same values as STATE command) |

**Second SSD (`RW2_*`).** `/korg/rw2` is an ordinary empty directory present on the root filesystem of every unit, whether or not a second SSD exists - so `statvfs()` on it always succeeds and, with no second disk, reports the *root* filesystem. That is why a single-SSD unit used to advertise a phantom ~1 GB "SSD 2". Since 3.1.0 the daemon applies the standard mount-point test (`/korg/rw2` must sit on a different `st_dev` from its parent `/korg`) and omits both fields otherwise. The test deliberately uses `st_dev` rather than a `/proc/mounts` path match, because it also rejects a bind mount of the root filesystem, which a path match would accept. Clients that hide their SSD-2 panel when `RW2_TOTAL_MB` is absent or zero need no change.

**Temperature probe selection (3.1.0+).** Two things are board-dependent and neither can be assumed: *which* hwmon chip, and *which* probe on it. Before 3.1.0 the daemon took the first of `hwmon0..4` that answered `temp1_input` and reported its inputs in raw order. Both halves of that could be wrong - on a board that enumerates a Super-IO chip ahead of `coretemp`, the only true CPU-die sensor was never examined; and on the N3160TM-ITX-K the chip's *first* input is an unconnected `SYSTIN` pin reading 117 °C while the real CPU sensor is `CPUTIN` at 35 °C.

The daemon now scans `hwmon0..9` (both the direct and this kernel-era's `/device/` sysfs layouts, one per device so probes are never double-counted), collects every input with its chip name and label, and scores each as a CPU candidate: `coretemp` package > `coretemp` core > `CPUTIN` > any other `CPU`-named label that isn't a `PCH_*` register > `acpitz` > unlabelled. Probes reading `<= 0 °C` or `>= 100 °C` are excluded from selection - the first is the "input present, nothing connected" case, the second the floating-analog-pin case (110-127 °C, physically impossible on a board that is still running). If no probe is plausible the daemon falls back to reporting them all in raw order, so a genuinely overheating unit can never be silenced. On a chip that publishes no labels at all, every probe scores equally and the first plausible one wins - the pre-3.1.0 behaviour, unchanged.

Worth noting for this board specifically: it has no `coretemp` at all. This kernel's `coretemp` rejects the N3160 outright (`coretemp: Unknown CPU model 4c` in `dmesg`), so the Super-IO chip is the only temperature source and picking the right probe on it is the whole job.

The response is terminated with:

```
OK\n
```

---

## 12. Authentication internals

Authentication is attempted in priority order. The first backend that recognises the username determines the result.

### 12.1 KronosNet.conf

File: `/korg/rw/Startup/KronosNet.conf`

Line 1: username (plain text)
Line 2: password (plain text)

This is the credential store managed by the Kronos UI (the network/FTP user). If the submitted username matches line 1, authentication either succeeds (passwords match) or fails (passwords differ) and no further backends are tried.

### 12.2 PublicID fallback

If `KronosNet.conf` is missing or does not contain the submitted username, the daemon accepts username `kronos` with the device's PublicID as the password. The PublicID is the dashed form shown in the Kronos UI (Global > Basic, Menu > Display Public ID), e.g. `AA-BB-CC-DD-EE-FF-00-11`. Dashes are optional - the daemon strips them before comparing, so both `AA-BB-CC-DD-EE-FF-00-11` and `AABBCCDDEEFF0011` are accepted. Any other username or password is rejected.

The PublicID is read from `/proc/id` (created by `GetPubIdMod.ko` at boot) and is unique per device. It is visible to the device owner but not guessable by an external attacker.

This fallback is intended as an emergency recovery path for screen connect only. It does not grant FTP access. It covers cases where `KronosNet.conf` is absent - for example on a Nautilus where the file may not exist or may be named differently. No directory flag or configuration is required to enable it.

### 12.3 Access log

Every authentication attempt (success or failure) is appended to `/korg/rw/screenremote/access.log` with a timestamp, client IP, and outcome:

```
2024-09-01 12:34:56  192.168.1.42   ACCEPTED
2024-09-01 12:35:01  192.168.1.99   REJECTED  user=unknown: user not found
```

---

## 13. Error handling and disconnection

### Stream port

- If any `write` on the stream socket fails, the client is dropped silently and the daemon returns to listening for new connections.
- On client drop: `client_fd` is closed, shadow frame is invalidated, and the allowed control IP is cleared to zero - this **fails closed**, not open: with no IP set, every ownership-gated control command is rejected (see Section 5.2's read-only allowlist for the commands that remain reachable regardless).
- **Write-stall drop policy.** The stream socket stays `O_NONBLOCK` for the whole session and every write is time-bounded: **1500 ms** for framebuffer payloads, **250 ms** for everything else. A client that cannot drain a frame is therefore dropped after 1.5 s of continuous backpressure. The frame budget is deliberately larger because a full 480 KB frame is ~190 ms of wire time at 20 Mbit/s, so a healthy Wi-Fi client must not be killed mid-frame. A client author should drain the socket continuously rather than pausing reads while decoding or rendering.
- There is no keepalive or ping mechanism. A stale client is only detected when a write fails.
- **v3 byte-rate cap is not an error condition.** When `stream_max_kbps` throttles a change-mode session the daemon just sends the next rect later; a pull-mode poll is answered as soon as the cap allows, never dropped. A client should not time out a pull reply in under a couple of seconds on Nautilus.

### Control port

- Invalid command arguments **and unrecognised command names** both return a bare `ERR\n`, in one-shot and persistent mode alike. The reply is deliberately not a descriptive `ERR UNKNOWN_CMD`: clients key their read terminator on `OK\n`/`ERR\n`, and a silent drop would leave them blocked until their own timeout. A one-shot connection is closed after its reply; a persistent one stays open.
- A persistent control connection that closes or errors is detected on the next `select` readable event; the daemon clears `ctrl_fd` and the CPU delta baseline (`g_si_prev_valid`) is reset.
- **First line deadline (1.11.2).** A freshly-accepted control connection must complete its first newline-terminated line within **1 second of connecting** (wall-clock, `CLOCK_MONOTONIC`), checked before every byte read - so a client trickling bytes slowly with no newline cannot hold a slot. Pending connections are parked on non-blocking slots (the read timeout, `SO_RCVTIMEO`, is explicitly zero) and consumed in bulk with `MSG_PEEK`; the 1 s deadline is the only bound. A connection that doesn't finish its first line in time is closed with no response.
- **Reply send timeout (1.11.2).** The daemon sets a 2 second `SO_SNDTIMEO` on every accepted control connection. If a client stops reading and the daemon can't complete a `write()` (e.g. a large `REGION` response) within that window, the connection is closed. This timeout is not reset for a connection that upgrades to `CTRL_PERSIST` (only the read timeout is relaxed to blocking-free `O_NONBLOCK` for the persistent data path).
- **Persistent-session ownership is re-validated continuously (1.11.2).** Previously a `CTRL_PERSIST` session's IP was checked once, at the moment `CTRL_PERSIST` was accepted; if a different stream client later took ownership (or the original client's stream connection dropped), the old persistent session kept being serviced until it happened to error out on its own. As of 1.11.2 the daemon re-checks the persistent session's owning IP against the current stream-client IP on every main-loop iteration and proactively closes it the moment they diverge - a client relying on a long-lived `CTRL_PERSIST` connection should treat an unexpected close as "ownership was superseded," not necessarily a network error, and reconnect only after re-authenticating on the stream port if it still wants control.
- **Stuck-chord watchdog (1.11.2).** If `PADMAP_ON` bridging plays a chord via `TOUCH_DOWN` and the matching `TOUCH_UP` never arrives (client bug, or the client simply disconnects mid-hold), the daemon force-releases it (sends the chord's Note-Off) after **10 seconds** with no matching release - see Section 7's `PADMAP_OFF` note. A well-behaved client does not need to do anything differently; this is a safety backstop, not a new requirement.

### Signal handling

`SIGTERM` and `SIGINT` set a flag that causes the main loop to exit cleanly after the current iteration. On exit the daemon closes all sockets, zeros `/dev/fb0` if the mirror is active, and restores the fbcon text cursor.

`SIGPIPE` is ignored; write errors on network sockets are detected by the return value instead.

---

## 14. Implementation limits

| Limit | Value | Notes |
|-------|-------|-------|
| Maximum FPS | 15 | Hard-coded; client requests above this are clamped |
| Maximum username length | 64 bytes | Enforced during handshake |
| Maximum password length | 128 bytes | Enforced during handshake; buffer is zeroed after auth |
| Maximum concurrent stream clients | 1 | New connection replaces existing client |
| Maximum concurrent control connections | 1 persistent + transient one-shots | New CTRL_PERSIST replaces previous persistent session |
| Maximum pending control connections (`CTRL_PEND_MAX`) | 8 | Connections whose first line is still incomplete. While all 8 slots are in use the daemon stops accepting on the control port (further connections wait in the kernel backlog) until one completes or hits the 1 s deadline |
| Control line buffer | 8320 bytes | Persistent mode; lines longer than this are rejected with `ERR LINE_TOO_LONG\n` rather than silently truncated |
| Control port first-line deadline | 1 second | Wall-clock, from accept to a complete newline-terminated line; see Section 13 (1.11.2) |
| Control port reply send timeout | 2 seconds | `SO_SNDTIMEO`; see Section 13 (1.11.2) |
| Held-pad watchdog | 10 seconds | Force-releases a `TOUCH_DOWN`-triggered chord with no matching `TOUCH_UP`; see Section 7 `PADMAP_OFF` note (1.11.2) |
| Handshake timeout | 5 seconds | Applied to the full client hello read |
| Stream protocol versions | 2-3 | Hello version byte; `0x04 VERSION_MISMATCH` otherwise (3.0.2) |
| v3 byte-rate cap | 24000 kbps Nautilus / unlimited Kronos | `stream_max_kbps` in config; token bucket with a 1 s burst (3.0.2) |
| v3 full-frame promotion | > 75% of the canvas dirty | Such an update is sent as the full rect `(0,0,w,h)` (3.0.2) |
| v3 raw-rect threshold | <= 512 bytes | Rects this small are always `enc=0` (3.0.2) |
| v3 rect header | 9 bytes | `enc(1) + x0,y0,w,h (4 x LE16)`; `len` includes it (3.0.2) |
| Screensaver sample interval (`SS_CHECK_S`) | 5 seconds | How often fb1 is sampled for change detection |
| Screensaver digests | 16 horizontal bands | Each digest byte hashes a whole band of the visible framebuffer, so every pixel contributes to change detection (an earlier 16-lone-pixel scheme missed real changes) |
| Screensaver default timeout (`SS_TIMEOUT_DEF`) | 300 seconds | Idle time before blanking; `0` disables; override with `screensaver_timeout` or `SS_TIMEOUT` |
| PackBits RLE literal run max | 128 bytes | Standard PackBits limit |
| PackBits RLE repeat run max | 128 repetitions | Standard PackBits limit |
| fb0 poll for `/dev/fb1` at startup | 30 seconds | 300 x 100 ms; daemon exits if fb1 never appears |
| vkbd.ko open poll at startup | 2 seconds | 20 x 100 ms; falls back to uinput if /proc/.vkbd never appears |
| midi_bridge.ko open poll at startup | 2 seconds | 20 x 100 ms; MIDI disabled if /proc/.midi_in never appears |
| nks4_inject.ko open poll at startup | 2 seconds | 20 x 100 ms; front-panel injection (BUTTON/CHORD/TOUCH*/WHEEL/SLIDER/KNOB/VSLIDER) unavailable if /proc/.nks4inject never appears |
| midi_tcp connect poll at startup | 6 seconds | 30 x 200 ms; SysEx capture unavailable if connection fails |
| BTN_DOWN hold limit | 15 s | `BTN_HOLD_MAX_S`; a held button is released automatically this long after its last `BTN_DOWN` |
| CHORD max buttons | 8 | `name1`..`name8`; a 9th name is silently ignored (parser stops filling the array) |
| CHORD hold_ms range | 0 - 5000 ms | Snapped, not rejected - see Section 7.0 |
| SLIDER / KNOB index range | 1 - 8 | Snapped, not rejected |
| SLIDER / KNOB / VSLIDER value range | 0 - 127 | Snapped, not rejected |
| Touch injection minimum spacing | 30 ms | `TOUCH_MIN_INTERVAL_MS`; enforced between every `TOUCH`/`TOUCH_DOWN`/`TOUCH_MOVE`/`TOUCH_UP` injection - see `TOUCH`'s pacing note in Section 7 |
| PADCHORD minimum hold duration | 80 ms | `PADCHORD_MIN_HOLD_MS`; minimum time between a bridged pad trigger and its release - see `PADMAP`'s "Minimum hold duration" note in Section 7 |
| PADMAP pad count | 8 | `pad_index` 0-7; `PADMAP`/`PADCHORD` reject/clamp outside this range |
| REGION rectangle size | 8192 pixels | `(x1-x0+1) * (y1-y0+1)`; larger requests return `ERR\n` rather than truncating - see `REGION` in Section 7 |
| PALETTE response size | 768 bytes decoded (1536 hex chars) | 256 palette entries x 3 bytes RGB |
| MIDI_SEND max message size | 4096 bytes | Limited by the kernel module's static buffer |
| MIDI_SEND CC throttle interval | 7 ms | Minimum spacing between injected Control Change messages sharing the same (status, controller) |
| MIDI_SEND CC throttle tracked controllers | 32 | Concurrent (status, controller) pairs tracked; a 33rd distinct controller bypasses throttling |
| SysEx capture buffer (`SYSEX` command) | 65536 bytes | Max response for a single `SYSEX` command; larger objects must be collected off the MIDI bridge stream (Section 8), which has no cap |
| SysEx capture timeout | ~5 seconds | Initial 5 s recv timeout, then 1 s for trailing data |
| MIDI bridge max clients | 1 external + 1 internal loopback | Additional connections are rejected; an active stream owner restricts external MIDI by peer IP |
| MIDI bridge SysEx stream chunk | 1024 bytes | SysEx is flushed to clients in <=1 KB chunks; large objects (e.g. a ~79 KB Set List) stream with no total size cap |
| MIDI bridge output ring | 65536 bytes | Kernel ring buffer guarded by a spinlock (`ring_lock`, taken on every read at ~1 kHz in the default `tap_shared=1` mode) plus a mutex (`ring_io_mutex`) that serialises concurrent readers so they cannot corrupt the cursor; drops only on genuine overflow (unread data preserved); the overflow byte count is the `overflow` field of `/proc/.midi_ports` |
| MIDI bridge client send buffer | 262144 bytes | `SO_SNDBUF` per client socket, so a stalled client can't drop a chunk mid-dump |
| MIDI bridge inbound buffer | 4096 bytes | Per-write maximum for MIDI injection; split larger payloads across writes |
| Touch calibration: `touch_x_offset` | 10 | Pixels added to x before ADC scaling |
| Touch calibration: `touch_x_range` | 813 | Pixel span mapped to ADC 0-255 (horizontal) |
| Touch calibration: `touch_y_offset` | 20 | Pixels added to y before ADC scaling |
| Touch calibration: `touch_y_range` | 638 | Pixel span mapped to ADC 0-255 (vertical) |

---

## 15. Changes by release

Client-visible changes only. Internal changes are in the git history. This list covers 3.0.1 onward; earlier history (1.x-2.x: `BTN*`, `nks4_inject.ko`, the MIDI bridge rework, DAMPER/TEMPO ramp retargeting, `SM_POMMI_AUTO`, ...) is narrated in the relevant sections above and in the README's history sections.

### 3.1.3

- **Link-local binding**: stream and control now bind to a 169.254.x.x address when no other LAN address exists (direct cable to a host with no DHCP, or a self-assigned IP). A routable address is always preferred ([1](#1-ports-and-addressing)).

### 3.1.2

- **`BTN` / `BTN_DOWN` / `BTN_UP`**: drive buttons by raw NKS4 button code (0-127) instead of by name, so the same command works on any model. Held buttons are released automatically if the owner disconnects, the persistent control session closes, or after 15 s ([BTN / BTN_DOWN / BTN_UP](#btn--btn_down--btn_up)).
- **`BUTTON` and `CHORD` are deprecated** and will be removed in a later release. They keep working unchanged.
- **`CAL_GET` / `CAL_SET`**: the client's touch calibration mesh is stored on the unit (`/korg/rw/HD/ScreenRemote/calibration.txt`, deletable over FTP) instead of on the PC ([CAL_GET / CAL_SET](#cal_get--cal_set)).

### 3.1.1

- **`STATE` `MODE_LIT`/`PAGE_LIT` (Nautilus)** are now detected from the MODE/PAGE popup on screen instead of counting button presses, so they no longer drift when a popup is closed by touch or a press is ignored. They are also reported when `mode_page_hook.ko` failed to load ([STATE](#state)).

### 3.1.0

- **`SYSINFO` temperature probes**: `TEMP<n>` now holds the *selected* probes (CPU first, implausible readings such as an unconnected 113-117 C input excluded); every raw input is exposed as `SENSOR<n>`, and `TEMP_CPU_SRC` names the probe `TEMP_CPU` came from ([SYSINFO](#sysinfo)).
- **`SYSINFO` `RW2_*`** fields are omitted entirely unless a second SSD is really mounted on `/korg/rw2` (previously a single-SSD unit advertised a phantom second disk).
- **`STATE` `MODE_LIT` / `PAGE_LIT`** (Nautilus only), the MODE and PAGE popup-button LED states ([STATE](#state)).
- **Nautilus boot progress bar** is now composited during boot, as on Kronos ([Boot splash](#boot-splash)).

### 3.0.2

- **Stream protocol v3** ([3.0](#30-choosing-a-protocol-version), [4.5](#45-protocol-v3---native-pixel-stream-302)): native pixel format negotiated in the handshake, rectangle updates, per-frame `raw`/`PackBits`/`deflate` encoding, pull-mode `0xFE` delta poll. Required for Nautilus.
- **Handshake status `0x03` FORMAT_NEEDS_NEWER_VERSION** (v2 hello on RGB565 hardware) and **`0x04` VERSION_MISMATCH** (unsupported version byte), both followed by `ver_min`/`ver_max` ([3.4](#34-server-response---failure)). Previously an unsupported version got `0x01`, indistinguishable from an auth failure.
- **Nautilus colours are correct.** 3.0.1 streamed Nautilus frames through the v2 index/palette path, which cannot represent an RGB565 buffer; the "wrong palette" symptoms were that, not a palette problem. There is no palette on Nautilus and no client-side palette fix-up is needed or possible - decode `RGB565LE`.
- **Discovery** reply gained `PROTO=3 FMT=<INDEX8|RGB565LE> GEOM=<w>x<h>` ([2](#2-udp-discovery)).
- **`MODEL`** gained `BOARD`, `PANEL_HWVER`, `CPUS`/`CORES`/`THREADS`, `STREAM_FMT`/`STREAM_GEOM`; `MODEL` codes are now board-derived and include `NAUTILUS_AT`; `NAUTILUS` now correctly identifies the original Nautilus on the Kronos 2 board ([MODEL](#model)).
- **`SYSINFO`** gained `BOARD_VENDOR`/`BOARD_NAME`/`BIOS_VERSION`/`PANEL_HWVER`/`FB_BPP`, `CPU_COUNT`/`CPU_CORES`/`CPU_THREADS_PER_CORE`/`CPU_DAEMON_MASK`/`CPU_RT_MASK`, `HWMON`, `TEMP<n>_LABEL` for every sensor input (not just 1-3), `FAN<n>_RPM` for every header, and the display-ready `TEMP_CPU`/`TEMP_ACPI`/`FAN_RPM`. Clients showing a temperature or fan should switch to those three ([11](#11-sysinfo-field-reference)). Existing fields keep their names and positions. **Superseded in 3.1.0**: `TEMP<n>` is now the *selected* probe list rather than the raw chip order, so `TEMP1` is the CPU wherever one can be identified and a client reading it is no longer showing an unconnected 117 °C input; the raw inputs moved to `SENSOR<n>`. `FAN1_RPM` is unchanged and can still be an empty header - `FAN_RPM` remains the one to display.
- **`MIRROR_ON`** replies `ERR MIRROR_UNSUPPORTED` on Nautilus ([MIRROR_ON](#mirror_on)).
- `REFRESH` applies to v3 sessions too.
- Config keys `stream_max_kbps`, `stream_height`, `cpu_affinity` (server-side; `source/screenremote.cfg.example`).

### 3.0.1

- First release with Nautilus support (fb1 16bpp accepted). Palette handling on Nautilus was incorrect - superseded by 3.0.2's v3 stream.

