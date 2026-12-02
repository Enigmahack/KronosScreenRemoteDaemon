# MIDI capture investigation: restart capsule

Updated: 2026-12-01. This document contains internal engineering context.
Do not publish it or extracted firmware. Credentials are deliberately omitted;
obtain them securely from the owner. Never copy passwords into commands saved in
this repository, documentation, scripts, or commits.

**Latest checkpoint:** OS 3.2.3 and daemon 3.1.5 verified on the authorized unit.
The earlier TCP-only series preserved two corrupt USER-C dumps in five
transfers. Current-source parser replay matches one damaged object **byte for
byte** through cross-queue SysEx interleaving; a separate 4270-byte native
queue-position accounting deficit remains unexplained. The owner then connected
USB: five simultaneous native-USB/TCP bank comparisons all passed, including
four TCP-originated requests and one USB-originated request. No failing
USB/TCP pair has yet been captured; #5 is not fully attributed or resolved.
USB also receives MIDI Clock F8 while TCP does not; the current tap explicitly
excludes q0/realtime. Both batch handoffs and import-only redirection are
verified offline against the exact firmware. No MIDI production fix, observer
deployment, tap-mode change, or reboot occurred. Build-VM scratch is removed.
The deeper design assessment below now adds a 104-function firmware comparison,
a possible pre-constructor registration route, and an exact-machine-code replay
that confirms MIDI WRITE depends incorrectly on TCP chunk boundaries. Native
port 2 is not automatically a complete performance-input path. **Resume first
with "Internal READ/WRITE design assessment (2026-12-01)" at the end**, then use
the earlier failure/USB evidence as needed. Neither replacement is qualified.

## Current request and boundaries

The owner wants reliable TCP MIDI without losing MIDI events or disturbing the
Kronos/Nautilus native MIDI/audio path. USB-host MIDI already exists in the client
and is preferred when connected; proposing an external host does not solve the
remaining TCP requirement.

The immediate work is to:

1. Preserve this investigation in a restartable document.
2. Use the authorized development Kronos to establish an exact-firmware baseline.
3. Investigate copying batches at both `KorgUsbMidiOutput` and
   `KorgUsbRealtimeMidiOutput`, and the native software MIDI client alternative.
4. Assess both internal READ and WRITE implications, preserving evidence and a
   gated next-session plan. Stock client registration/activation assumes
   boot-time setup; no production implementation is authorized by this request.

Earlier requests explicitly prohibited fixing the MIDI implementation. The
current request authorizes development-hardware testing and preparation; it is
not a request to ship a production replacement. Keep experiments isolated from
production code and do not deploy an unverified interception mechanism.

Hardware is unusually sensitive: OA runs through RTAI and interacts with
real-time audio. Read-only polling, ordinary Linux locks, text patching,
instruction-cache/TLB operations, and module teardown have all caused trouble in
previous experiments. "Read-only" is not synonymous with non-interfering.

## Machines and paths

| Resource | Location / notes |
| --- | --- |
| Main checkout | `Z:\KronosScreenRemoteDaemon` |
| Assessment revision | `e9ca2e6`, plus the uncommitted logging change and this capsule |
| GitHub repository | `Enigmahack/KronosScreenRemoteDaemon` |
| Main RE checkout | `Z:\kronosology` |
| Archived sniffer | `Z:\ARCHIVE\midi_sniffer` (not `Z:\ARCHIVED`) |
| Other archives investigated | `F:\KronosDecomp_Dissection`, `F:\KronosLLMLocal` |
| Build VM | `192.168.3.86`, SSH as root; not the synthesizer |
| Canonical shared source on VM | `/home/share/KronosScreenRemoteDaemon` |
| RE checkout on VM | `/home/share/kronosology` |
| Kernel build tree | `/home/build/linux-kronos` |
| Disposable daemon build mirror | `/home/build/KronosScreenRemoteDaemon` |
| Development Kronos | `192.168.100.15`, SSH/SCP as root |
| Development OS | Verified 3.2.3; fingerprint again before deployment |
| Development FTP | Login name `kronos`; root restricted to `/korg/rw/HD/` or `/korg/rw2/HD/`; use SSH/SCP instead |
| Original session artifacts | `C:\Users\Gamer-PC\.copilot\session-state\433a0754-7966-4e08-bd3e-dd97b7c90526\files` |

The owner states that the development unit is backed up and may be manipulated
for testing. **Software reboot is unavailable: recovery/reboots require owner
intervention.** Do not issue reboot commands or deliberately trigger a reboot.
Do not assume the owner is present to power-cycle a hung unit.

The build VM host kernel is not the Kronos target kernel. Successful compilation
or a Linux-host harness does not establish hardware or RTAI safety.

## Changes and dirty-worktree ownership

Only intentional production-source change from this investigation so far:
`source\screenremote.c`, startup network wait near line 8195:

- Added `network_wait_logged`.
- Emit `screenremote: waiting for network...` once on stderr while offline.
- Preserve five-second network polling, mirror checks, and shutdown handling.
- Runtime disconnect logging was already transition-based.

That change passed target-style 32-bit syntax checking, a harness extracting the
actual loop, and `git diff --check`. No MIDI implementation was changed.

Pre-existing dirty files/directories, **do not revert or overwrite**:

```text
 M eva_mode_module/eva_mode.ko
 M eva_mode_module/eva_mode.o
 M source/eva_mode_ko.h
?? TODO.md
?? tools/diagnostic_modules/analog_hook_module/
?? tools/diagnostic_modules/dbg_module/
?? tools/diagnostic_modules/reset_hook_module/
```

`source\screenremote.c` is also dirty because of the intentional logging change.
This capsule is a new requested document. The sibling RE checkout has unrelated
changes too. No commits have been made during this investigation.

## Issue #5 and what is actually established

Issue: <https://github.com/Enigmahack/KronosScreenRemoteDaemon/issues/5>

Reported on Kronos2/D2550, OS 3.1.4, ScreenRemote 3.1.3. Large USB SysEx bank
dumps intermittently lose bytes when the daemon is enabled:

- USER-C Combi bank: 128 objects, about 8937 wire bytes per object, approximately
  1.14 MB in 1.3-1.4 seconds (roughly 800-880 kB/s).
- 8/171 failures enabled, 0/100 disabled with `_nomod`.
- USB and simultaneous TCP captures often contain identical damage, suggesting
  an upstream problem, but not proving which component caused it.
- One missing span was 3072 wire bytes; some damaged objects still terminate F7.
- Stored bank digest did not change.
- `_nomod` disables the whole daemon/modules, not just MIDI capture. A future
  controlled test must isolate capture from framebuffer/other daemon activity.

**The USB-wire failure in #5 has not yet been reproduced/compared independently
in this investigation.** A similar TCP-only failure was subsequently reproduced
on the development unit (see below). Do not report the root cause as conclusively
identified.

### Current tap: confirmed design problems

`midi_module\midi_bridge.c` adds readers to OA's own output queues. The daemon
explicitly loads `tap_shared=1` even though the module parameter defaults to 0.
Slots are then held persistently. `/proc/.midi_ring` reads trigger the drain in
the userspace caller's context; the kernel module does not independently drain
these queues.

Native queue control layout in the inspected OA:

```text
+0x08  capacity mask
+0x0c  write cursor
+0x10  four reader cursors, four bytes each
+0x20  active reader count, one byte
```

Native free space is:
`capacity - max(write_cursor - reader_cursor[i])` across all active readers.
The low-level native writer silently rejects a write that does not fit.
Therefore an extra reader can affect native output, regardless of whether it
only intends to observe.

Important locations:

- `midi_bridge.c:397`: claiming reader slots.
- `midi_bridge.c:553`: `tap_drain_one`.
- `midi_bridge.c:584-626`: private staging capacity and deliberate capture drops.
- `midi_bridge.c:668`: `/proc/.midi_ring` read path.
- `source\midi_tcp.c:385`: adaptive drain scheduling.
- `source\midi_tcp.c:477-505`: input injection and output drain share one loop.

The drain skips its cursor only when it next runs. This cannot retroactively
prevent refusals that occurred while it was unscheduled. `uni_overflow` measures
the tap's own deliberate staging drops, not native writer refusals.

A Linux-host harness used the actual `tap_drain_one` body and reconstructed OA
writer/free-space bodies. It established:

1. A native consumer alone accepted 2048 bytes.
2. A stalled added reader caused 1024 of those bytes to be refused, while the
   tap's overflow counter stayed zero.
3. A capacity-aware sender which retries preserved all 8192 tested bytes despite
   capture stalls.
4. A full private staging ring caused 256 captured bytes to be discarded and
   the tap cursor advanced.

The harness template is `midi_queue_assessment.cpp.in` in the session artifacts.
It substitutes the current source functions at execution time, stubs kernel
memory-copy operations, and runs on the build VM with `MAP_32BIT` allocations.
Its temporary executable was automatically removed. It does not reproduce
hardware scheduling or prove #5.

**Crucial qualification:** the inspected Eva bank-dump path goes through
`CSysExDump::DumpSingleObjectSub` -> `CMIDI::WriteMIDIBytes` ->
`USTGAPIMIDI::Write`, which checks space and retries unsent bytes. Backpressure
can stall this path instead of necessarily dropping its SysEx bytes. The generic
writer-refusal demonstration is not sufficient proof of #5's exact cause.

Other limitations:

- `tap_shared=0` is request-window capture, not a complete passive monitor of
  arbitrary externally requested dumps. It still adds readers during a window.
- The helper is normally connected to by screenremote itself; absence of an
  external TCP client does not mean capture is inactive.
- Current helper cadence: 20 ms idle, 5 ms ordinary-traffic warm, 1 ms SysEx burst.
  At roughly 0.85 MB/s a 1024-byte queue represents about 1.2 ms of traffic.
  Nominal polling periods are not worst-case scheduling guarantees.
- Capture combines shared performance queues once and every destination's dump
  queue. Changing to per-port output requires preserving source identity and
  deciding how to suppress shared-message duplicates.
- q0 is excluded by the current tap. It carries realtime traffic, not just a
  generic regular-MIDI stream. A replacement promising all MIDI must explicitly
  address realtime coverage.
- Fixed-order concatenation of independent queue/port byte streams is not
  generally equivalent to a valid merged MIDI stream. Preserve per-stream
  parsing/order, especially around SysEx.

## Preferred investigation: Linux output batches

The inspected native OA stages MIDI through:

```text
native output queues
  -> CSTGMidiOutPortKorgUsb::ProcessRegularMessage / realtime handling
  -> separate 1024-byte native staging rings
  -> Linux output pump
  -> KorgUsbMidiOutput(port, bytes, count)
     KorgUsbRealtimeMidiOutput(port, bytes, count)
```

The lower handoff is attractive because it already has a stable caller-owned
batch, after the native queue merge. An observer can copy to independent
preallocated storage without becoming another reader in OA's flow control.
This is a candidate, not an already proven safe hook.

Original inspected OA `.text` offsets (not runtime addresses):

| Function / call | Offset |
| --- | --- |
| `CKorgUsbAudioDriverMidiPorts::ProcessOutput` | `0x340260` |
| `STGMidiOutPortKorgUsb_Output` | `0x340300` |
| `CSTGMidiOutPortKorgUsb::ProcessRegularMessage` | `0x340570` |
| `CSTGMidiOutPortKorgUsb::RealtimeOutput` | `0x340770` |
| `CSTGMidiOutPortKorgUsb::Output` | `0x340850` |
| Linux output thread | `0x340970` |
| Realtime driver call instruction | `0x340813` |
| Regular driver call instruction | `0x3408f6` |

The original has `regparm(3)` arguments: EAX=port, EDX=buffer, ECX=count.
The driver handoff returns void. These offsets/signatures must be checked
against the actual OS 3.2.3 unit; never transplant them without fingerprinting.

Both batch paths are reached by the Linux pump in the inspected binary.
The reconstructed file contains contradictory comments about execution context;
trust original call/relocation evidence, not those comments.

Prototype requirements, before considering deployment:

- Interception must be instruction-boundary, relocation, SMP, execution-domain,
  and module-lifetime safe. No generic five-byte patch/trampoline assumption.
- Capture both regular and realtime APIs. Realtime-only explains the old
  sniffer's clock-only observations.
- Copy all supported batch sizes; do not retain the old 32-byte cap.
- Preserve port identity, byte counts, ordering, and sequence/drop diagnostics.
- No allocation, logging, sleeping, or contended cross-domain lock in a hot
  producer callback. Do not retain a caller's stack pointer after returning.
- Preallocate private storage; separate capture from TCP/socket/client stalls.
- Explicitly signal overflow/stream failure. Do not silently skip bytes and
  continue presenting the stream as intact.
- Define a bounded worst-case stall and buffer budget. No finite buffer can
  promise lossless delivery through an indefinitely stalled network/client.
- Capturing a driver handoff observes submitted bytes, not proof of USB wire
  delivery/host acknowledgement.

Per-port vtable replacement at `ProcessRegularMessage` is another possible
observer seam, but it runs on the RT path and can be called around 270k times/s at
bulk rates because the original takes at most three regular bytes per call.
It is a fallback, not an established safe alternative.

## Archived sniffers: what to reuse and what not to reuse

`Z:\ARCHIVE\midi_sniffer\midi_sniffer.c`:

- Path A hooks `KorgUsbRealtimeMidiOutput`, not normal `KorgUsbMidiOutput`.
- Path C hooks `CSTGMidiInPortGeneric::Receive`, not universal generated output.
  Whether local keybed events pass there was explicitly unproven.
- Path B uses `rtf_evdrp` on FIFOs 1/4/5. Its own notes record a MIDI dead end.
- `capture_midi` discards lengths above 32 bytes.
- The 16 KiB capture ring overwrites unread bytes with no full check.
- Capture uses an IRQ-disabling spinlock.
- Live five-byte jump patching and naive trampolines lack a demonstrated safe
  SMP/RT lifecycle; teardown frees trampolines before its later RCU call.
- Its Makefile defaults to vanilla kernel headers. Do not trust the old binary
  or assume its init relocation patch establishes full ABI compatibility.

The main repository's earlier hook is separately archived in
`midi_module\archive\midi_inject.c`. Its README records text-patch/TLB-flush hangs
and cross-domain capture-lock priority inversion. Do not revive it unchanged.

Targeted searches of the two F-drive archives found older stubs and copies of
the same OA and MIDID binaries, not another demonstrated reliable MIDI capture
implementation. Their `chip_sniff` projects concern other hardware, not MIDI.
Do not expand this investigation into unrelated authentication/expansion work.

## Native shared-memory client and software-port alternative

Stock `MIDID` is a userspace TCP-9875 MIDI service using `/proc/.shm`, with
`_korg-oasys-editor._tcp` advertisement. **It was inspected, not started.**
screenremote's helper already uses 9875; do not start a conflicting service.

Shared-memory mapping uses handle 1 -> root -> handle at root+8 -> MIDI header.
`CSTGHandle::Access` uses ioctls 100/101 then mmap. The reconstructed OA `.shm`
implementation is a virtual stand-in, not authoritative production behavior.

Eva implements `USTGAPIMIDI::Register/Read/Write` for four ports. Eva's `Read`
reads incoming queues; a network client reads the opposite, Ethernet OUT queue.
The header names include:

- Eva Legacy MIDI In/Out
- Eva USB-MIDI In/Out
- Eva Ethernet MIDI (SE) In/Out

An Ethernet queue is not an automatic mirror of USB-directed replies. Eva replies
to the originating port. Eligible broadcasts may go to several destinations.
`CanWriteWithoutBlockingToAllPorts` and `WriteBlockedToAllPorts` can couple slow
destinations. An additional reader is not automatically isolated.

There is a further native-client lead: original OA has four `sMidiOutPorts`
entries and its native dispatcher services all four. `RegisterMidiOutPort`
stores an object pointer indexed by the object's port byte. A software sink could
potentially consume shared performance output and its own per-port SysEx replies
without virtual USB or text hooks.

Evidence in inspected OA:

- Register output port: `.text+0xf4f50`.
- Four-slot ordinary dispatcher: `.text+0xf5500`.
- Main MIDI dispatcher: `.text+0xf5590`.
- Activate output port/readers: `.text+0xf7f10`.

Do not blindly call this on a running unit. Registration is not a documented
safe hot-plug API. Activation allocates native readers, assumes initialized
startup cursors, and consumes RT scheduling budget. Reader-slot limits,
initialization/publication, own-SysEx fairness, mode changes, OA teardown, and
module residency must be proven. Stock `ReadNextMessage` can remain on one queue
while its SysEx is active; a new software destination must not thereby hold up
shared performance queues. This route also would not automatically sniff dumps
addressed only to a different physical port.

## Binary identities and build ABI

Previously inspected OA:
`Z:\Decomp\OA.ko_Decomp\OA.ko`
(VM `/home/share/Decomp/OA.ko_Decomp/OA.ko`).

- Size: 14,285,504 bytes.
- MD5: `955636c2b11a70a1dbecefaaa7bd4f80`.
- Same bytes as `DecryptedImages\OA_real.ko` in both F-drive archives.
- Vermagic: `2.6.32.11-korg SMP preempt mod_unload ATOM`.

Previously inspected driver:
`Z:\ARCHIVE\Ignored\DecryptedImages\MOD_Extracted\KorgUsbAudioDriver.ko`
(VM equivalent under `/home/share/ARCHIVE/...`).
MD5: `29fbd20cf729980e1cffd670391256b5`.

Previously inspected MIDID:
`Z:\RestoreDVD_SystemMNT\mnt\sbin\MIDID`.
Same bytes in `Z:\3.2.2 update contents\mnt\sbin\MIDID` and the three located
F-drive filesystem copies.
SHA256: `8699da2d7a91ec4be0d21069a22b878df5cb5bce0c6073698c29707d653aee08`.

MIDID uses queue offsets +0x48 (input to Eva) and +0xd8 (output from Eva),
consistent with 0x24-byte queue descriptors at indexes 2 and 6. Inspected OA/Eva
use 0x64-byte descriptors, including a 64-byte description tail, putting those
queues at +0xc8 and +0x258. This is a structure-stride mismatch, not just a module
load-base difference. Build configuration could be relevant to its origin;
do not assume a generic address adjustment makes the binaries compatible.

Kernel-module build requirements independently verified on the VM:

- Use `/home/build/linux-kronos`, not vanilla `linux-2.6.32.11`.
- Actual compile command includes `-m32 -mregparm=3 -freg-struct-return`,
  `-mpreferred-stack-boundary=2`, `-fno-pic -fno-pie`, and no SSE/MMX.
- `midi_module\Kbuild` also force-includes `source\no_tracepoints.h` because the
  target lacks the referenced kmalloc tracepoint.
- Korg `struct module` init relocation is +0xd4; vanilla headers produced +0xbc.
  `patch_init_offset.py` adjusts that field; it does not repair other structures.
- The inspected built module has init relocation +0xd4 and cleanup +0x138.
- `release.sh` checks init relocations before packaging.
- `/home/share` is CIFS; build on `/home/build` for required symlink semantics.
- `build_via_home_build.sh` mirrors, builds/releases, and syncs artifacts back.
  **Do not run it for read-only inspection or a diagnostic-only experiment.**

The inspected build configuration disables SOUND, USB_MON, KPROBES, and FTRACE.
That is build-tree evidence, not proof for every production firmware.
The owner has ruled out virtual USB and kernel recompilation regardless.

## Useful source and decompilation references

Main repository:

- `midi_module\midi_bridge.c`
- `source\midi_tcp.c`
- `source\screenremote.c` (module loading near 7307, network wait near 8195)
- `midi_module\archive\README.md`
- `midi_module\Makefile.module`, `midi_module\Kbuild`
- `patch_init_offset.py`, `build_via_home_build.sh`, `release.sh`

RE checkout:

- `reconstructed\OA\src\engine\midi_korgusb_port.cpp`
- `reconstructed\OA\src\engine\midi_out_port_serial.cpp`
- `reconstructed\OA\src\engine\midi_port_manager.cpp`
- `reconstructed\OA\src\engine\midi_queue.cpp`
- `reconstructed\OA\src\engine\midi_queue_writer.cpp`
- `reconstructed\OA\src\engine\midi_queue_init.cpp`
- `reconstructed\OA\include\oa_engine_init.h`
- `reconstructed\Eva\src\ipc\stg_handle.cpp`
- `reconstructed\Eva\src\ipc\ustg_user_api.cpp`
- `reconstructed\Eva\include\ustg_api_wrappers.h`
- `docs\modules\OA.ko_hot_swap_bug.md` (stale `.shm` file operations/mappings)

Original Eva decompilations, under
`Z:\Decomp\EVA_Decomp\eva_export\functions`:

- `Register@08e1de90.c`, `Read@08e1eb00.c`, `Write@08e1ea50.c`
- `CanWriteWithoutBlockingToAllPorts@08e1e430.c`
- `WriteAtomicToAllPorts@08e1e5f0.c`
- `WriteBlockedToAllPorts@08e1e960.c`
- `ProcessParser@089e3870.c`
- `WriteMIDIBytes@089e1b30.c`
- `DumpSingleObjectSub@089e9650.c`, `DumpMultiBank@089e9e90.c`

`CESGlobalTask::GetMidi` is a settings getter, not an event-read interface.
Reconstructed comments and decompiler prototypes have known errors. For example,
the reconstructed regular callback passes a seven-byte buffer while the original
loads a three-byte maximum. Confirm ABI and virtual slots in original code.
Some manifests use analysis addresses differing from ELF `.text` offsets.

## Hardware investigation plan and restart checklist

1. Read this capsule and inspect `git status`; preserve unrelated changes.
2. Connect only to the explicitly authorized machines. Obtain credentials
   securely; do not use FTP for privileged inspection.
3. On the development Kronos, read kernel/OS identity, uptime, loaded modules,
   daemon processes/ports, relevant `/proc` surfaces, and existing kernel logs.
   Record the initial state before changing it. Bound output and polling.
4. Fingerprint actual OA, driver, Eva, and relevant build layout. Resolve runtime
   symbols from the development unit itself. Do not assume 3.2.3 matches older
   artifacts just because expansion changes dominate the release.
5. Establish a bounded MIDI baseline using existing facilities and read-only
   requests. Prefer device inquiry/current-state reads over anything writing
   programs, banks, global state, or persistent storage. Do not run broad stress
   or repeated high-rate native-memory polling before understanding the baseline.
6. Design isolated observation of both batch paths with counters/sequence/port
   provenance. Validate any interception mechanism offline first. A generic
   instruction patch is not an acceptable first hardware experiment.
7. Before a potentially hanging experiment, establish recovery arrangements,
   exact rollback, saved original bytes, firmware gates, and a way to retain
   diagnostics. No OA hot swap or unsafe unload with active callbacks/mappings.
8. For #5, compare capture-enabled/disabled while retaining the rest of the
   daemon workload. Correlate source, native USB, raw capture, and TCP lengths/
   digests. Do not attribute a failure solely from `_nomod` comparisons.
9. Include ordinary notes/controllers, realtime, long SysEx, simultaneous
   destinations, client stalls/reconnects, mode changes, and lifetime handling
   in eventual acceptance criteria. Never silently accept a damaged dump.
10. Update this document with exact device fingerprints, commands, results,
    artifacts, and the next gated step before ending a session.

## Current hardware preparation state

Capsule created before the first development-Kronos connection in this phase.
Live inventory, baseline results, artifacts, and next-step status are recorded
below as they become available.

### Device access blocked: host-key identity must be confirmed

The first SSH connection was rejected **before authentication** because the
presented key differs from the saved key. No credentials were sent and no
commands, MIDI probes, module loads, or changes ran on the development Kronos.
The owner's confirmation was requested, but the owner was unavailable.

```text
Host: 192.168.100.15
Algorithm: ecdsa-sha2-nistp521
Saved:     SHA256:pofeJtoiPaU67Ch60Vst6sM2hXFqxLCdX50Wvvr0r4Y
Presented: SHA256:cukb6WnhRSCJW+vEesEL7OtYDLqRhSigeWADB9gdCu4
```

Do not delete the saved key, disable checking, or send credentials to the new
identity without independent confirmation. A changed installation can explain
the change, but is not verification. The fingerprint comparison used an
unauthenticated SSH handshake only. No local known-hosts entry was modified.

The build VM was separately reached with strict existing-host-key verification
and its identity matched the recorded baseline. Offline work can continue without
trusting the changed development-device key.

### Offline preparation: loader-time import shim

A useful alternative to a runtime hook is to redirect just OA's two undefined
output symbols in a **disposable offline copy**, then resolve them to an observer
module during a controlled startup:

```text
KorgUsb driver loaded
  -> observer module imports the original driver functions
  -> diagnostic OA copy imports observer wrappers instead of those two functions
```

Each wrapper would synchronously copy its batch into private bounded storage and
forward the original port/buffer/count to the unmodified driver exactly once.
The observer must not call its own renamed exports recursively. Use separate
original and wrapper names. The driver and OA code sections need no runtime
instruction patch, address-based detour, or native queue reader for this route.

This removes one installation hazard, **not all capture/RT hazards**. A wrapper
still delays the output-pump thread by its work, and its own queue/lifecycle need
validation. Normal module symbol dependencies should prevent unloading an
observer still imported by OA, but this must be verified on the target. No
hot-loading/replacing OA with active Eva handles or callbacks. This route needs
a controlled cold-start/load-order arrangement and owner-assisted recovery; none
has been installed. Do not replace the only bootable OA or change startup scripts
without a tested stock fallback.

Archived-binary proof executed on the build VM:

- OA SHA256:
  `6f67a3de5b06ad238e3dc1c43031aa93d952e40e2422e2fed9a37364eb6b6ca9`.
- Driver SHA256:
  `0d3760c38d671c9425ad8bbc1d268797bb69d141d41adcb52e555f99d8fc6477`.
- Both driver functions are ordinary exported symbols. OA has precisely one
  `R_386_PC32` relocation for each output function:
  `.text+0x340814` realtime and `.text+0x3408f7` regular.
- `CanSend` imports remain unchanged. The two handoffs use EAX=sign-extended
  port byte, EDX=stack staging buffer, ECX=count. The native read cursor advances
  before the call. Both inspected staging rings/buffers are 1024 bytes.
- GNU `objcopy --redefine-sym` redirected the two imports in a temporary copy:
  `ScreenRemoteObserveMidiOutput` and
  `ScreenRemoteObserveRealtimeMidiOutput`.
- All 5977 allocated sections remained byte-identical, including code/data;
  all 76896 symbols and 286324 relocations remained semantically identical
  after normalizing those two names.
- Original OA was rehashed unchanged. The modified copy was deleted
  automatically. No firmware was installed, module built/loaded, or boot changed.
- The inspected build tree has `CONFIG_MODVERSIONS` disabled. Do not assume the
  same of an unverified target firmware.

Reproducible stdlib/binutils-only assessment:

```text
C:\Users\Gamer-PC\.copilot\session-state\433a0754-7966-4e08-bd3e-dd97b7c90526\files\midi_batch_preflight.py
```

It gates on the archived OA hash and runs on the build VM, not the synthesizer.
For example, from Windows PowerShell with authenticated access and a confirmed
saved build-VM key:

```powershell
Get-Content -Raw -LiteralPath 'C:\Users\Gamer-PC\.copilot\session-state\433a0754-7966-4e08-bd3e-dd97b7c90526\files\midi_batch_preflight.py' |
    ssh -o StrictHostKeyChecking=yes root@192.168.3.86 'python3 -'
```

This proves only that the archived object supports this loader-time experiment.
It does not establish OS 3.2.3 equivalence, correct boot ordering, wrapper runtime
safety, lossless performance, USB-wire delivery, or resolution of issue #5.

### Baseline experiment hazards identified during preparation

The current module defaults to selecting an active USB input port for injection
(`in_type=0x01`), so replies normally return through the USB output path rather
than a newly created Ethernet client. There is also a first-active-port fallback
and an `in_port` override. Verify actual routing/coverage on the target; a
physical-output observer cannot automatically observe replies addressed only to
an uninstantiated Ethernet/software destination.

Do not use killing `midi_tcp` as "capture disabled": native reader slots can
remain held with no drainer. Do not attach a second `/proc/.midi_ring` reader to
observe the first; that consumes the same private stream.

`tap_shared` is writable (0644), but **is not a symmetric capture on/off switch**:

- Setting it to 0 selects request-window capture. A helper drain after the window
  expires releases readers. It does not release them immediately on the sysfs
  write.
- Successful injection opens a 3000 ms window. Captured activity can extend it;
  active TCP requests defeat a supposed tap-disabled USB test.
- After release, setting `tap_shared=1` alone makes `tap_drain` take the live
  branch, which calls `tap_drain_one` without reclaiming slots. Capture can remain
  off despite the parameter showing 1. A later injection can claim again; this is
  not a safe automatic rollback plan.
- `/proc/.midi_ports` reports each `readerIdx` and native reader count. Verify
  actual state, not just the parameter. Its snapshot is diagnostic rather than
  a synchronization primitive.
- Claim/release themselves publish intermediate native reader states. Any live
  isolation experiment must account for those races and have recovery arranged.

An extracted-function assessment of this control flow passed on the build VM
using `gcc -m32 -O2 -Wall -Wextra -Werror`. The session artifact is
`midi_tap_mode_assessment.py`; it uses actual `tap_drain` source with mocked native
queue operations, not a hardware model. Assessed source SHA256:
`f7ceace75801fc838be35540c1d083448735e4e819c88806543f77755fb8230b`.

### Host-key confirmation and verified live baseline

**The owner subsequently confirmed that the presented fingerprint belongs to
the correct hardware. The identity blocker above is resolved.** Subsequent
connections explicitly pin that exact SHA256 key before authentication, without
changing the shared Windows known-hosts file.

Read-only inspection verified:

- `/korg/VersionInfo`: OS **3.2.3**, not just an owner-reported assumption.
- Kernel: `2.6.32.11-korg`, build `#31 SMP PREEMPT`, October 10, 2024, i686.
- D2550, four logical CPUs / two physical cores; Linux-visible RAM 384260 KiB.
  Do not size diagnostic buffers from nominal installed RAM.
- Existing daemon: `VER=3.1.5 BUILD=20261111-3.1.5`.
  This is not issue #5's reported daemon 3.1.3.
- Read-only control `STATE`: `MODE=1 EDITCTX=0 BOOT=0`.
  `MODEL` identifies Kronos2, IMB-140D-K, 8-bit 800x600 framebuffer.
- Eva PID 1378, screenremote PID 1391, `midi_tcp -s` PID 1599 at observation time.
  Do not reuse PIDs without checking. Paths are `/korg/Eva/Eva` and
  `/korg/rw/screenremote/{screenremote,midi_tcp}`.
- MIDI helper already listens on TCP9875. Existing stream/control ports are
  7373/7374. Only read-only `VERSION`, `STATE`, and `MODEL` were queried so far.
- `midi_bridge` is loaded with `tap_shared=1`, `in_port=-1`, `in_type=1`,
  `eva_ready=1`. Four taps: shared capacities 4096 and 1024, per-port dump
  capacities 128 and 1024. Initial overflow=0, inject_ok=5, inject_bytes=30.
  Tap reader indexes were 2,2,1,1; corresponding native counts 3,3,2,2.
- The target `/korg/rw/screenremote/midi_bridge.ko` SHA256 exactly matches the
  checkout's `midi_module\midi_bridge.ko`. This does not date/fingerprint every
  other component by association.
- `/proc/rtai/scheduler` is readable. `/proc/PID/status` does not expose
  `Cpus_allowed*`, and no `taskset` command was found. Affinity remains unverified;
  absence of these tools/fields is not evidence that affinity was unset.

Runtime symbol/section evidence:

```text
OA .text                                    0x59d5f000
RegisterMidiOutPort                         0x59e53fe0  (.text+0xf4fe0)
ProcessMidiOutPorts                         0x59e54620  (.text+0xf5620)
KorgUsb ProcessRegularMessage               0x5a09f630  (.text+0x340630)
KorgUsb RealtimeOutput                      0x5a09f830  (.text+0x340830)
KorgUsb Output                              0x5a09f910  (.text+0x340910)
STGMidiOutPortKorgUsb_OutputThread           0x5a09fa30  (.text+0x340a30)
KorgUsbAudioDriver .text                     0x58f70000
KorgUsbMidiOutput                           0x58f73020
KorgUsbRealtimeMidiOutput                   0x58f723a0
```

These are transient addresses, not hook constants. OA's function offsets differ
from the previously inspected binary, and not by one uniform adjustment
(examples: +0x90 in the manager, +0xc0 in these USB methods). Exact 3.2.3 code must
be verified before applying the older binary's instruction offsets. The driver
entry offsets match the older artifact, but that alone does not prove identity.

Read-only snapshots are retained **outside Git**:

```text
C:\Users\Gamer-PC\.copilot\session-state\433a0754-7966-4e08-bd3e-dd97b7c90526\files\kronos-3.2.3-baseline
```

`manifest.json` records remote paths, sizes, headers, and SHA256:

| File | SHA256 |
| --- | --- |
| `Mod.img` | `ca87d036c091f7162d893c60ca92d5793a58256e535861200a48a78cd7443549` |
| `Eva` | `a1d0fc6cd42d8a15d711ab36782f007bcbb5010e46eb36972f0b055135bde351` |
| `MIDID` | `8699da2d7a91ec4be0d21069a22b878df5cb5bce0c6073698c29707d653aee08` |
| `midi_bridge.ko` | `3ac44d5e203c197594f29614b404a2bcab1eb5c13ffe4a03d3a7279cb53dcf20` |
| `midi_tcp` | `b10a0edbe659845f77bd2ba2caa720a74df9fab11a07521f88057f3179a00a0b` |

Target MIDID is therefore exactly the older binary already examined, even on
OS 3.2.3; its old queue-stride assumption cannot be dismissed as merely an old
archival copy. Do not start it on this device.

SFTP subsystem negotiation fails on this unit. Files were acquired through
fingerprint-pinned SSH stdout (`cat` explicit file paths), without writing to the
synthesizer. For ordinary SCP use legacy `scp -O`, not the modern SFTP default.

`/korg/Mod` is empty after boot: loadoa mounts the encrypted `Mod.img`, loads the
modules, then unmounts it. `/proc/kcore`, `/dev/kmem`, and `/dev/mem` are absent;
no raw-memory dump or new device node was attempted. The current encrypted image
differs in full SHA256 from the archived 3.2.2 `Mod.img`, despite the same initial
header. Do not substitute that older image based on header similarity.

### Exact OS 3.2.3 extraction and batch-handoff proof

The existing RE checkout already supplies a sector decryptor and ext2 reader in
`Z:\kronosology\offline-patcher\patch_firmware_offline.py`. For this investigation,
only its reviewed image-extraction constants/functions/class were loaded via an
AST allowlist. **Its main, firmware patch routines, licensing operations, and
package generator were not executed.** No keys are copied into this capsule or
the extraction script.

Extraction script: session artifact `extract_mod_baseline.py`.
It gates on the captured `Mod.img` hash, checks ext2 magic, extracted inode
lengths, and ELF32 headers, and saves only the three module binaries under
`kronos-3.2.3-baseline\MOD_Extracted`.

| Exact image member | Bytes | SHA256 |
| --- | --- | --- |
| `OA.ko` | 14285752 | `7062621377bcff5fb16272915a51aedc5be89fb09b514283e09e03f652035724` |
| `KorgUsbAudioDriver.ko` | 33424 | `0d3760c38d671c9425ad8bbc1d268797bb69d141d41adcb52e555f99d8fc6477` |
| `USBMidiAccessory.ko` | 102931 | `4cbe31b34b5ae9e7e8d0ca01b79d72f3a0e6cd83cf7172eb4e684ebfab2fc367` |

Thus the USB driver is **byte-identical**, not merely symbol-offset similar.
OA differs from the older image. `midi_batch_compare.py` compared ten relevant
functions, masking ELF relocation fields and comparing relocation symbol names:
all ten matched, including both batch methods, their output pump/thread,
`ProcessRegularMessage`, `MidiShareHeader::Initialize`, the four-slot dispatcher,
and `RegisterMidiOutPort`. A later eleventh comparison also matched
`CSTGMidiOutPort::ReadNextMessage`: old `.text+0xf84a0`, current
`.text+0xf8530`, both 200 bytes. Its extended report is
`batch_function_comparison_with_native_merge.json`. This is instruction-shape
evidence, not a complete proof that all referenced data, call targets/addends,
or runtime conditions match.

The import-redirection proof also passed against exact 3.2.3 OA:

- Realtime call instruction `.text+0x3408d3`, relocation `+0x3408d4`.
- Regular call instruction `.text+0x3409b6`, relocation `+0x3409b7`.
- All 5977 allocated sections unchanged; normalized 76896 symbols and 286323
  relocations identical after renaming just those two imports.
- Modified copies and per-experiment VM directories were removed. The retained
  device snapshots are unchanged.
- Results: `batch_import_preflight.json`, `batch_function_comparison.json`.
- `midi_batch_preflight.py` now accepts explicit `--source` and `--sha256` for
  exact-firmware checks; its defaults still test the old archived OA.

Current Eva was also inspected directly: `USTGAPIMIDI::Register` at `0x08e1de50`
uses offsets +0x64, +0xc8, +0x190, +0x258. Its `Write` at `0x08e1ea10` still calls
`GetNumWritableBytes`, clamps the requested count, then invokes queue `Write`.
The MIDID stride mismatch therefore remains relevant on the actual 3.2.3 unit.
The native four-slot registration/activation concern has not been removed.
Details: `native_api_and_accessory_assessment.txt`.

The import-shim route is **not deployed**. Stock loader integrity handling,
dependency ordering, safe boot fallback, private-buffer implementation, event
coverage/duplicate policy, RT cost, and supported stalls remain gates. No loader
integrity/security check has been modified.

### Physical-device MIDI baseline and first bulk failure

`midi_small_baseline.py` used the existing TCP9875 helper for one universal device
inquiry and three Korg current-mode reads. Exactly one complete expected reply
arrived per request, in about 12-23 ms. API `STATE` remained
`MODE=1 EDITCTX=0 BOOT=0`. The inquiry itself reports firmware 3.2.3:

```text
F0 7E 00 06 02 42 68 00 17 00 03 02 03 00 F7
```

Result: `small_midi_baseline.json`; post-test counters:
`post_inquiry_state.txt`. Overflow remained zero.

The reporter's public fixture was downloaded from the attachment on #5, reviewed,
and its read-request guard, SysEx splitter, bank digest/dump, and hash helpers were
loaded via an AST allowlist. No attachment main or `python-rtmidi` code executed.
Sources are the session files `issue5_kscr_dump_digest_check.zip` and
`issue5_kscr_dump_digest_check.py`.

`midi_bank_baseline.py` adapted these helpers to the existing TCP service, with
an absolute 45-second watchdog and a stop on the first failure. It sent only:

```text
Bank digest: F0 42 30 68 37 01 42 F7
USER-C dump: F0 42 30 68 77 01 42 F7
```

The stored digest was checked before and after each dump; it stayed identical.
No object/bank write, program/mode change, or persistent device-file write was
performed.

| Run | Outcome |
| --- | --- |
| 1 | 128 objects x 7810 decoded bytes; digest correct; 1143936 object wire bytes in 1.431 s |
| 2 | Same, digest correct; wire capture identical; 1.461 s |
| 3 | 92 objects; object 91 shortened to 5128 decoded bytes, indices 92-127 missing; digest mismatch |

Bad object 91 is 5872 wire bytes instead of 8937, first differs at wire offset
3824, and still ends in F7. It is not simply a clean prefix. Raw splitter reports
no interrupted/unterminated SysEx. The helper can synthesize F7 on an aborting
status byte, so this alone does not prove a valid complete native object.

All three runs also contain one other complete message:
`F0 42 30 68 33 00 06 00 3B F7`.
A separate GUI/stream/MIDI client was active during these tests; this is **not**
an isolated reproduction under the reporter's quiet/no-client conditions.
Native injection counters increased by six extra six-byte requests beyond the
nine requests sent by this bulk script. Do not attribute those requests to a
specific process without observing their source.

Post-bulk counters:

- `overflow=0`; all original tap reader indexes/counts still present.
- USB dump queue `wpos`/tap `cursor` advanced from 84 to 3432078.
- Delta 3431994 equals exactly `3 * 1143936 + 6 * 31`: three full-sized bank
  writes plus six digest replies. This accounts for source byte counts, not
  their actual contents or successful USB delivery.
- Shared queue 1 advanced 60 bytes, consistent with six 10-byte additional
  replies. No new kernel diagnostics appeared; Eva/daemon/helper stayed running.

Artifacts in the baseline folder:

- `bank_baseline_summary.json`
- `combi-user-c-run1.syx`, `combi-user-c-run2.syx`, `combi-user-c-run3.syx`
- `bulk_failure_analysis.json`
- `post_bulk_failure_state.txt`

Do not upload these banks or firmware captures to GitHub/external services.

### Hypotheses after the first failure and experimental cautions

Ranked after the first TCP-only failure; the later experiments below supersede
the then-pending predictions:

1. A different/older installed helper silently drops socket sends.
   **Initial check falsifies this simple form:** actual helper `broadcast` at
   `0x0804a550` compares `send` result with count, closes a short/blocked client's
   socket, and decrements its client count. It matches current source behavior;
   this experiment's TCP connection remained alive for the after-digest.
2. Cross-queue stream merging/parsing or another capture-path skip. Native
   counters account for full banks while TCP is short. Independent shared
   SysEx can interrupt a dump; current helper synthesizes F7 on abort and drops
   unframed data. Need actual raw-stream/replay evidence, not inference.
3. Harness timeout: this first adaptation used 0.8 seconds quiet versus the
   reporter's 3 seconds. Repeat with the original timeout before assigning cause.

Inspect uncounted skips too: `tap_drain_one` clamps `avail > cap` by advancing the
cursor without increasing `uni_overflow`. Zero overflow is not a comprehensive
loss detector. Do not conclude from `wpos` accounting alone that the tap actually
copied every byte.

The USB driver has `/proc/KorgUsbAudio` and internal `ProcRead`/`ProcWrite`.
Its reader has only been partially inspected offline; do not enable debug modes
or write it blindly. Saved actual-helper/driver disassembly:
`installed_helper_and_driver_proc.txt`.

### Original-timeout repeat: second preserved failure

The bulk harness was changed to accept `--label` and `--quiet`, preserve earlier
captures, reject overwrites, and use the reporter's original three-second quiet
timeout by default. It still has the absolute watchdog and stops at the first
failure. The repeat used label `quiet3`; do not rerun with that label.

| Repeat run | Outcome |
| --- | --- |
| 1 | 128 complete objects, digest correct; 1.415 s |
| 2 | 128 indexed objects but objects 0 and 60 truncated; 1.422 s |

Object 0 is 1456 decoded / 1676 wire bytes; object 60 is 4074 decoded / 4667 wire
bytes. Both are clean prefixes followed by F7 instead of the full 8937-wire-byte
object. The other 126 objects match the good reference. Stored bank digests
before and after remain `3165ec9f75e1a58173b7bbb85b967ba7d7237435`.
Thus a short 0.8-second quiet timeout does **not** explain the reproduced failure.
This does not prove every client timeout is safe in every condition.

The additional `F0 42 30 68 33 00 06 00 3B F7` now appears at raw offset 1676,
immediately after the truncated first object, rather than at offset zero. All
received bytes belong to complete F0/F7 frames; the splitter reports no broken
SysEx. The total is 1132415 wire bytes instead of 1143946, a deficit of 11531.
This demonstrates why apparently complete frames and all 128 indexes are
insufficient integrity checks.

The separate GUI/stream/MIDI client remained active. This repeat is not an
isolated recreation of the reporter's setup, nor an independent USB-wire
capture. It confirms corruption through the current TCP path on the development
unit, not the precise cause of every USB/TCP failure in #5.

Artifacts:

- `quiet3_bank_baseline_summary.json`
- `quiet3-combi-user-c-run1.syx`, `quiet3-combi-user-c-run2.syx`
- `quiet3_failure_analysis.json`
- `post_quiet3_failure_state.txt`

### Byte-exact parser reproduction and separate native accounting deficit

`midi_parser_assessment.py` extracts the actual parser implementation from
`source\midi_tcp.c`, compiles a 32-bit offline harness, and replaces socket output
with a file sink. This is a replay of current source, not a recording of the
live stream before parsing. Installed-helper inspection independently confirms
the short-send-close behavior; it does not establish complete source/binary
equivalence for every parser branch.

The valid bank passes through unchanged. Two synthetic upstream interleavings
were then tested:

1. Insert the extra `0x33` reply midway through object 91. The parser emits a
   shortened, F7-terminated object while retaining all 128 object indexes. This
   demonstrates the weakness but does not explain the first live run's missing
   36 objects.
2. Remove the good capture's initial ten-byte `0x33` reply and insert it after
   1675 bytes of object 0. The parser's resulting 1676-byte object 0 is
   **byte-identical to the second live failure**. Of all 128 objects, only
   object 60 still differs from that replay.

Mechanism: `tap_drain` concatenates fragments from independent shared and dump
queues into one private byte stream. It does not preserve per-source SysEx
framing. A regular SysEx reply can therefore enter between fragments of another
SysEx object. The helper treats the new status as an abort, flushes the partial
object, synthesizes F7, and can discard following unframed data. This explains
how capture-path corruption can look like a clean, merely shorter dump.
It is a demonstrated current-code failure mechanism with a byte-exact live
object match, not a capture of the actual pre-parser ordering.

Queue-position arithmetic reveals a second distinction:

```text
USB dump q3 wpos before repeat:                   3432078
USB dump q3 wpos after repeat:                    5715804
Observed increment:                              2283726
Expected: 2 * 1143936 bank bytes + 4 * 31 digests =2287996
Native write-position budget deficit:               4270

Object 0 wire deficit:  8937 - 1676 = 7261
Object 60 wire deficit: 8937 - 4667 = 4270
Whole TCP deficit: 1143946 - 1132415 = 11531 = 7261 + 4270
```

The remaining object's deficit exactly matches the native position-budget
deficit. This supports separating parser/merge loss from an upstream
queue-accounting or production deficit. It does **not** identify a particular
failed write, prove that all counted native bytes were correct, or prove USB
wire corruption. The accounting assumes no unobserved position reset and the
expected reply budget; background activity prevents treating it as a per-event
trace. Do not label all 11531 bytes as TCP/socket loss or claim the merge issue
alone resolves #5.

The first failed capture remains unlocalized: its native counter budget is full
but its TCP data is not a simple clean-prefix truncation. Actual source bytes
must be observed to distinguish queue overwrite/skip, source corruption, and
other capture behavior.

Further relevant checks:

- Installed `broadcast` closes a short/blocked client's socket; both failed
  tests retained their connection through the after-digest. The simple
  silent-send-discard hypothesis is unsupported.
- `uni_overflow` stayed zero. Actual module `.text` confirms the uncounted
  `avail > cap` cursor-clamp path. Zero overflow cannot exonerate capture.
- Current Eva `GetNumWritableBytes` at `0x08e47e30` reads the reader-count byte
  at +0x20, scans reader lag, and returns capacity minus maximum lag.
  `Write` clamps to writable space. Reader-induced backpressure alone is not
  proof of a specific bank-send loss; caller behavior/concurrency still matters.
- A post-test descriptor snapshot found only the existing helper's fd 3 owning
  `/proc/.midi_ring`. That does not exclude transient earlier consumers.
- The installed helper reset-call excerpt was saved, but its complete
  first-client machine-code guard was not fully reconstructed.

New artifacts:

- `parser_interleave_assessment.json`: initial synthetic replay.
- `parser_exact_live_interleave_assessment.json`: byte-exact object-0 comparison
  and reconciliation, including current parser source SHA256.
- `installed_helper_reset_and_capture_clamp.txt`: correctly section-scoped
  module disassembly; prefer it over earlier overlapping-section output.
- `actual_free_space_assessment.txt`, `actual_free_space_tail_and_clamp.txt`:
  actual Eva free-space/write inspection.

### Assessment boundary: fix outline, not an implementation

One necessary correction to the existing design is source-aware MIDI framing:
do not concatenate independent queues' arbitrary byte fragments into one parser.
Keep per-source parser state and arbitrate complete regular messages/SysEx;
ordinary messages from another source must not cut into a SysEx frame. MIDI
realtime bytes are a distinct, permitted interleaving case. Do not mask loss by
fabricating a successful-looking F7 or by time-based duplicate suppression.
Buffering, maximum message size, and explicit failure behavior need definition.
This outline is **not implemented** and is not sufficient to resolve the
unexplained native deficit or the first malformed capture.

The preferred batch-copy investigation avoids adding a native queue reader and
observes the stock output merge, but it cannot repair bytes lost upstream of the
handoff. Nor is it automatically a drop-in generic feed: shared events may be
sent to both physical ports while private dump replies differ. Keep port and
regular/realtime identity; define coverage, ordering, and duplicate policy
before replacing the existing TCP contract. Simply merging both ports' raw
bytes recreates the framing problem and may duplicate legitimate shared events.

The native-software-port alternative remains secondary. Its ABI and four-slot
boot-registration constraints are still unresolved. A read-only mapping via
`/proc/.shm` could inspect handles/control metadata without allocating a reader;
it has **not** been implemented or run here and is not a guaranteed-lossless
capture method. Do not launch the obsolete MIDID binary.

### USB comparison plan (subsequently executed below)

The owner asked whether connecting the Kronos USB audio/MIDI interface would
help compare sanctioned MIDI with the daemon. **Yes: this is the preferred next
hardware diagnostic, before installing a batch observer.** It needs no device
kernel modification or reboot. USB MIDI provides an independent receive path;
it is a reference to validate, not an infallible byte-level USB bus trace.

Connect the unit to the machine collecting the TCP capture. Use only its MIDI
interface; leave USB audio streams unopened to avoid an extra workload/change.
Use dedicated receive captures rather than the normal client's automatic
USB-preference switching. Record whether the existing GUI remains active, and
coordinate any pause/change rather than terminating it silently. Connecting USB
changes device state, so record this as a separate baseline condition.

First confirm a small read-only reply reaches the selected native USB MIDI
endpoint and TCP. Then send **one** bank-read request via TCP while recording
both receives simultaneously. Do not send duplicate requests from the USB
listener. Use sufficient host SysEx buffers and receive-queue capacity for the
8937-byte objects / roughly 1.14 MB bank; host-side truncation would invalidate
the comparison. Preserve received framing/errors, timestamps, and raw MIDI
bytes. Compare corresponding object lengths/contents/digests, not USB packet
boundaries or exact arrival times. Legitimate auxiliary messages may have
different positions in the two merged streams.

- USB correct / TCP corrupt: localize toward the tap/private-ring/parser/TCP
  receive path.
- Matching corruption on both: localize toward native production, queues, or
  native output. This **does not exonerate the daemon**: its extra native reader
  can backpressure a producer and thereby damage what both paths observe.
- TCP correct / USB corrupt: inspect native output/USB delivery and the host
  USB capture buffers/driver.
- Different corruption on both needs both receive paths investigated; do not
  force a single-cause classification.

A second, separately controlled test can originate the same read-only request
through USB while TCP only listens. That separates injection-path influence
from receive-path influence while retaining the same tap. Confirm endpoint and
reply routing first. This was the plan before connection; execution/results
follow.

### USB comparison results

The owner connected the unit to this Windows host. WinMM enumerated one MIDI
input named `KRONOS` (then id 0) and one corresponding output (then id 1).
Re-enumerate rather than reusing ids. No audio interface was opened by the
capture code. Device code, native tap configuration, and existing clients were
left unchanged.

The host initially had neither `rtmidi` nor `mido`. After an actual missing-import
failure, `python-rtmidi` 1.5.8 was installed locally for capture. No repository
dependency manifest or device package was changed. Its WinMM backend has no
exposed buffer-size setter. The harness uses callbacks, a 16384-event queue
setting, a bounded 32 MiB recording budget per transport, and an error callback.
The complete native-digest matches below validate the observed SysEx captures;
they do not prove the host API cannot lose data in other circumstances.

New session script: `midi_usb_tcp_compare.py`. It imports only the already
reviewed fixture helpers, admits the exact previously verified mode read
`F0 42 30 68 12 F7`, and sends no other unreviewed request. It opens native MIDI
input plus TCP9875, with MIDI output opened only for `--via usb`. Both receive
paths record concurrently, with monotonic chunk timestamps and exclusive
artifact creation. All ports/sockets close after each bounded run.

Small routing controls passed in both directions:

- `usb-small-tcp-2`: identity/mode requests originate over TCP.
- `usb-small-usb-1`: the same requests originate over native USB.
- Each expected reply appeared exactly once on each receive path, with
  byte-identical identity/mode payloads after removing realtime interleaving.
- `usb-small-tcp-1` is an excluded setup attempt: the reused fixture guard
  rejected the mode query before transmission because it only listed bank
  requests. Identity had already passed. The local harness then added the
  exact separately reviewed mode request; no unsafe request was sent.

Five simultaneous USER-C bank comparisons passed:

| Artifact subdirectory | Request origin / timing |
| --- | --- |
| `usb-bank-tcp-1` | TCP; relaxed two-second pre-dump digest collection |
| `usb-bank-fast-tcp-1` | TCP; fixture-style early digest return and 0.3-second quiet drain |
| `usb-bank-fast-tcp-2` | Same |
| `usb-bank-fast-tcp-3` | Same |
| `usb-bank-fast-usb-1` | Native USB; fixture-style digest-to-dump timing |

Each receive path had all 128 objects, each 7810 decoded / 8937 wire bytes, with
no duplicate, broken, unterminated, or short object. USB and TCP object contents
were identical. Both matched the unchanged pre/post native digest
`3165ec9f75e1a58173b7bbb85b967ba7d7237435`. No receive error callback or TCP
disconnect was reported. The bank recording window is a fixed eight seconds;
this is not an exact reimplementation of every fixture timeout.

**No corrupt pair was reproduced in these five comparisons.** Successful
controls establish a usable independent reference, not a resolution of the
intermittent problem or proof that daemon injection/extra readers are safe.
USB attachment and timing differ from the earlier TCP-only observation setup;
do not infer causation from success. Earlier physical USB-host state was not
independently recorded. The next comparison needs to capture an actual failure
under the relevant client activity before classifying it as USB-only,
TCP-only, or shared. Do not silently force unrelated device state changes or
guess a SysEx command to manufacture concurrent replies.

There is a definite coverage difference: USB recorded only F8 realtime bytes
in these windows (348-350 during each eight-second bank recording); TCP
recorded none. The identity/mode windows also show USB clock and no TCP clock.
Current `midi_module\midi_bridge.c` explicitly excludes q0/active-sensing/realtime
near lines 486-523, tapping q1/q2 and destination q3 instead.
`source\midi_tcp.c` near lines 175-181 would forward F8 if received, so the
parser is not deliberately filtering it. This is a documented queue-coverage
limitation, not proof of random clock packet loss, and is separate from the
bulk-corruption mechanism. Do not call the current TCP feed a transparent mirror
of every native USB MIDI event. Any replacement must verify realtime coverage
and consider the client implications of intentionally adding those events.

All new captures live under the existing private `kronos-3.2.3-baseline` artifact
folder, not the repository:

- Each subdirectory above contains `summary.json` and per-stage `*-usb.syx` /
  `*-tcp.syx` files. Later harness runs also retain `all-usb.syx` /
  `all-tcp.syx` and full-session chunk metadata.
- `usb_tcp_comparison_summary.json` aggregates the five bank comparisons,
  request origins, unchanged states, native digest, and realtime counts.
- `post_usb_comparison_health.txt` confirms the same Eva/daemon/helper PIDs
  remained running. Its ending USB-network-disconnect/link-up messages already
  appear in `post_quiet3_failure_state.txt`; they are not new test errors.

All successful comparisons retained `MODE=1 EDITCTX=0 BOOT=0`. No native USB
audio stream was opened by this tooling, no software recovery was needed,
and no background MIDI listener remains.

### Subsequent gated experiment: batch-handoff observer

There are already useful real failures; do not continue bulk stress merely to
increase the count. If the USB comparison does not localize the problem enough,
the next missing observation is the exact byte stream at both driver handoffs,
independently of the current tap/parser.

1. Keep exact firmware/hash gates and build only in the matching Korg kernel
   environment. Implement an isolated observer prototype importing both
   original driver functions and exporting the two renamed OA imports.
   The offline import-redirection proof is preparation, not a working module.
2. Preallocate bounded, independent capture storage. Copy each batch
   synchronously, retain port/type/sequence/drop metadata, and forward the
   original call exactly once. Never retain the stack pointer, wait on a
   socket, allocate/log in the callback, or make native progress depend on
   observer/client capacity. Verify producer concurrency before choosing
   SPSC versus another bounded design. Budget against Linux-visible memory,
   not nominal installed RAM.
3. Validate loader dependencies, integrity acceptance, lifetime, and a stock
   fallback **before** device installation. Do not bypass integrity checks,
   hot-patch live code, hot-swap OA, or use archived sniffers. Controlled
   startup needs the owner available for manual recovery; software reboot is
   unsupported.
4. With recovery available, compare destination-tagged observer records,
   existing TCP output, and native queue diagnostics during one bounded bank
   request. Preserve a clear validity/drop signal for the diagnostic recording.
   If handoff bytes are complete but TCP is short, localize downstream capture;
   if the handoff is already short, inspect native production/merge and reader
   effects. Independent host USB capture is needed to locate wire-only damage.
5. Separate the active GUI client's influence in a later controlled comparison,
   changing one variable at a time; do not silently terminate shared clients.
   Do not toggle `tap_shared` as if it were symmetric or stop the helper while
   native reader slots remain held.

No observer has been built/loaded or added to boot configuration. No target
files were deployed, services restarted, module parameters written, native
readers added by diagnostics, or reboot attempted during these experiments.

### Final health, cleanup, and handoff

Final read-only API check remained `MODE=1 EDITCTX=0 BOOT=0`.
`SYSINFO` reports four logical CPUs / two cores / two threads per core, startup
daemon mask `0x3`, and RT mask `0xd`. These are reported startup-placement values,
not independent `sched_getaffinity` results or proof of a placement-related
cause. Details: `final_readonly_health.json`. No software recovery was needed.

The exact build-VM scratch directory
`/tmp/screenremote-midi-diagnosis-O7ncleo9` was removed after the final replay.
Session `vm_midi_diagnosis_location.json` records `cleanup_required=false`.
Other experiment-specific VM temporary directories and compiled harness
directories were also removed. Snapshots, raw captures, and assessment scripts
remain in the session artifacts intentionally; no background helper remains.

Production MIDI remains unchanged and #5 remains open/unresolved. The only
intentional production-source diff is the previously approved one-shot stderr
network-wait message. Final `git diff --check` passed for it; unrelated dirty
files listed above were preserved. Do not commit extracted firmware, bank
captures, credentials, or unrelated existing changes with this capsule.

## Internal READ/WRITE design assessment (2026-12-01)

This is the newest checkpoint, following the owner's request to investigate both
designs before clearing context. Work remained assessment-only. The target was
used only to read existing `/sbin/loadoa`, `/etc/OA.rc`, `/etc/OA.si`, and
`/proc/modules`. No target diagnostic executable, hook, module, port object,
configuration edit, reader registration, parameter change, service restart,
MIDI note/CC test, or reboot was introduced in this phase.

### Conclusions and design comparison

| Question | Batched driver-handoff observer | Native software client |
| --- | --- | --- |
| READ coverage | Actual batches directed to the existing Korg USB-driver destinations, including destination-private replies | Shared performance output plus replies addressed to the software destination; not every physical destination's private replies |
| Added native readers | None | A shared q0/q1/q2 reader and destination q3 reader for each activated output object |
| Capture context | Stock Linux output pump; keep synchronous copy bounded | Native output dispatch, sharing an RT deadline budget |
| TCP stalls | Must affect only private capture, never forwarding/native progress | Must affect only private capture; native draining must continue even with no client |
| Startup lead | Offline OA import redirection plus ordinary module dependencies | Possible preloaded module-notifier registration before OA constructors; not proven safe |
| USB host absent | Still needs explicit qualification of stock driver progress | Could avoid the hardware-output driver, if a software sink is actually activated and continuously serviced |
| WRITE | Unchanged by an output observer; current input path needs separate hardening/isolation | Requires a paired input design; port 2 registration alone does not establish KG note/CC delivery |
| Status | Preferred capture experiment, not an implemented replacement | Plausible research alternative with more lifecycle/RT/routing gates |

Recommendation remains **observer first for preserving existing physical-output
capture**, with a separate WRITE workstream. Do not equate that with a complete
lossless TCP MIDI solution. The native-client alternative may be attractive if
shared events plus its own replies meet the desired contract, but is not yet a
safe drop-in replacement. Neither can guarantee delivery through indefinitely
stalled TCP using finite storage. Overflow must invalidate the affected remote
stream explicitly, not silently emit damaged MIDI.

### Evidence inventory and firmware confidence

New private artifact directory:

```text
C:\Users\Gamer-PC\.copilot\session-state\433a0754-7966-4e08-bd3e-dd97b7c90526\files\midi-design-options
```

Assessment scripts live in its parent `files` directory:

- `midi_design_assessment.py`: ELF symbol/export/reference inventory, masked
  function comparison, and focused original disassembly.
- `midi_receive_binary_assessment.py`: hash-gated replay of the exact native
  Receive function in a private, mocked 32-bit userspace process on the VM.
- Existing `midi_batch_preflight.py`: shared `Elf32` helper and import-only proof.

`native_inventory.json` compares **104** queue, header, port-manager, input,
output, and Korg-driver-port functions against archived OA. All have identical
instruction shapes after relocation operands are masked, with matching
relocation symbol identities. This substantially supports using the earlier RE
for these functions; it is not whole-firmware equivalence or proof that
relocation addends, global layouts, comments, reconstructed C++, or runtime
behavior are identical. Relevant native registration/activation methods are
**not Linux-exported symbols**; ordinary module imports cannot resolve them.

Other evidence:

| Artifact | Purpose |
| --- | --- |
| `boot_manifest.json`, `sbin__loadoa`, `etc__OA.rc`, `etc__OA.si`, `proc__modules` | Exact stock boot files and module-state snapshot |
| `native_selected_disassembly.txt`, `inventory_summary.json` | Native activation, allocator, dispatch, Receive, globals |
| `native_extra_disassembly.txt`, `native_adapter_references.json` | Base output dispatch, accessory constructor, KG input adapters; REL addends decoded |
| `handoff_callers.json`, `handoff_upstream_references.json` | Both driver imports and their upstream references, including section-relative function addresses |
| `driver_midi_disassembly.txt` | Original driver output/CanSend/submit routines |
| `loadoa_disassembly.txt`, `loadoa_path_strings.txt` | Stock module loading through insmod/execvp |
| `kernel_module_lifecycle.txt`, `kernel_preinit_notifier.txt` | Matching build-tree kernel configuration and constructor/notifier order |
| `receive_binary_replay.json` | Six asserted exact-code input-contract cases |
| `vm_scratch.json`, `vm_receive_scratch.json` | Both VM scratch directories removed; `cleanup_required=false` |

All exact OA offsets below are section-relative to the previously recorded
3.2.3 SHA256, not reusable runtime addresses:

```text
MidiShareHeader::Initialize                     .text+0x03fed0
MidiQueue::AllocReader                          .text+0x040120
MidiPortManager::RegisterMidiInPort              .text+0x0f4fd0
MidiPortManager::RegisterMidiOutPort             .text+0x0f4fe0
MidiPortManager::Initialize                     .text+0x0f4ff0
MidiPortManager::ProcessNormalOutPorts           .text+0x0f5590
MidiPortManager::ProcessMidiOutPorts             .text+0x0f5620
MidiInPortGeneric::Receive                      .text+0x0f7aa0
MidiOutPort::Deactivate                         .text+0x0f7e00
MidiOutPort::Activate                           .text+0x0f7fa0
MidiOutPort::ProcessNKS4TestMode                 .text+0x0f8360
MidiOutPort::ProcessNormal                      .text+0x0f83c0
USB accessory input static constructor          .text+0x0fa8d0
CKorgUsbAudioDriverMidiPorts::ProcessOutput      .text+0x340320
STGMidiOutPortKorgUsb_Output                     .text+0x3403c0
MidiOutPortKorgUsb::RealtimeOutput               .text+0x340830
MidiOutPortKorgUsb::Output                       .text+0x340910
STGMidiOutPortKorgUsb_OutputThread               .text+0x340a30
SKSTGGate_ResistReadQueus                        .text+0x348420
```

### Option 1: batched handoff observer, refined

Exact OA contains one relocation to each driver output API:
`KorgUsbRealtimeMidiOutput` at `.text+0x3408d4` and `KorgUsbMidiOutput` at
`.text+0x3409b7`. Calls start one byte before those operand offsets. ABI is
regparm3: EAX sign-extended destination port, EDX bytes pointer, ECX count;
return is void. Both paths stage through separate 1024-byte rings/temporary
buffers and advance the staging read position before calling the driver.
Pointers must therefore be copied synchronously, not retained.

The reference inventory traces both methods through
`STGMidiOutPortKorgUsb_Output` to the Linux output thread; Initialize supplies
that thread entry. A second `CKorgUsbAudioDriverMidiPorts::ProcessOutput`
implementation also references both methods. This supports the stock
Linux-pump interception point, but is not a blanket proof against overlapping
initialization, teardown, indirect, or future callers. Confirm all lifecycle
paths before committing to SPSC storage. Some reconstructed source comments
incorrectly describe these handoffs as RT-side.

The earlier import-only ELF proof remains applicable: rename only OA's two
undefined output imports to observer exports; the observer imports and forwards
to the original driver. Leave CanSend imports untouched. All 5977 allocated
sections were unchanged in that offline proof. This is **not** a built module
or evidence that modified OA will pass the stock firmware's integrity checks.
Do not bypass those checks.

Driver CanSend routines (`.text+0x390` regular, `+0x360` realtime in the driver)
calculate circular-buffer free space minus one. They are not direct
"USB host connected" predicates. Actual output checks per-port initialization
and uses driver-private staging/submission. Thus:

- The observer can see only handoffs that stock CanSend/staging actually allow.
  Prove progress during no-host operation, not just while Windows USB is
  connected. Earlier TCP-only successes are useful but do not fully qualify
  long-idle, saturation, disconnect/reconnect, or every driver state.
- It sees handoff bytes, not confirmed USB-wire delivery. It cannot repair
  upstream omissions, malformed production, or native queue damage.
- Preserve destination and regular/realtime identity, sequence, and explicit
  loss metadata. A global handoff-call order is not proof of final wire
  scheduling order between the driver's regular and realtime paths.
- Shared performance messages can appear at more than one physical destination;
  private replies can differ. Do not concatenate fragments across ports or
  deduplicate by timing/payload guesses. Choose a destination-stream contract or
  an explicitly tagged multi-port interface before implementation.
- Copy into preallocated independent storage, forward the original exactly
  once, and continue forwarding on capture overflow. No allocation, socket
  wait, hot-path logging, or dependency on TCP drain capacity.

This observer avoids *adding* reader-based native backpressure. It does not
make native operations intrinsically nonblocking and does not remove old tap
readers while the current bridge remains active. Removing/replacing the old tap
requires a proven cold-start plan; running both is a diagnostic control, not
proof that reader-induced interference has been eliminated.

### Option 2: native client, corrected ABI and lifecycle

**There are four native port pointers, not eight.** Exact symbols:

```text
sMidiInPorts   .bss+0x9ef44 size 16 bytes
sMidiOutPorts  .bss+0x9ef54 size 16 bytes
```

The arrays are adjacent. Current `midi_bridge.c:889-934` enumerates/selects up
to eight input entries, including forced indices below eight. Entries 4-7
therefore alias output-port pointers, not four more inputs. This is a separate
existing bounds/diagnostic hazard; fault-safe reads do not make those objects
valid inputs. Normal observed injection selected USB index 1, so this finding
does not establish the cause of the bank corruption.

Native input index 3 is accounted for: its static constructor explicitly passes
port 3 to the base input constructor and installs the
`CSTGUSBMidiAccessoryMidiInPort` vtable. Its object is 744 bytes at
`.bss+0x105400`. Do not mistake the observed active index 3 for an Ethernet
client. The 28-byte `sLegacyMidiInPort` and `sUSBMidiInPort` globals elsewhere
are KG gate reader adapters, not additional port objects.

Registration simply stores an object pointer indexed by its signed port byte;
there is no bounds validation, hotplug lock, or safe late-publication protocol.
Manager Initialize checks/activates all four input/output slots through native
vtable methods. Symbol visibility alone does not authorize hot registration.

Output Activate allocates readers on common q0, q1, q2 and destination q3.
Exact AllocReader is only 13 bytes: a locked byte increment at queue+0x20,
returning the prior value. It has **no slot bound or cursor initialization**.
Deactivate clears the active flag but does not release those readers.

Consequences:

- Activate once at a proven boot-time state, with known queue counts and
  initialized cursors. No reconnect-time reactivation.
- Existing observed shared q1/q2 counts were three including the tap. One
  software sink reaches four; repeated activation can exceed the four cursor
  fields and collide with queue-control storage. Verify counts, do not assume.
- A software sink must continue servicing native queues with no TCP client and
  when its private capture overflows. Discard/invalidate only the private
  capture. Merely deactivating or unloading it can strand readers and block
  physical output. Treat residency and native destruction order as first-class
  requirements, not cleanup details.

**Dispatch is not an overridable ProcessNormal callback.** Both manager dispatch
functions call the base `MidiOutPort::ProcessNormal` directly. Its original
instructions then use these vtable offsets relative to the object vptr:

```text
+0x10 CanSendRealTime
+0x14 CanSendRegular
+0x18 ProcessRegularMessage
+0x1c SendRealTime
+0x20 SendSingleByte (also used by the direct base test-mode path)
```

A custom sink must implement the actual native ABI/hooks; adding a virtual
ProcessNormal override would not replace the stock dispatcher. Normal dispatch
uses a TSC-deadline-bounded loop, with deadline checks between dispatch rounds,
not inside a custom callback. The separate test-mode base method loops over
private bytes while CanSendRegular remains true. Neither justifies unbounded
draining, networking, allocation, or a permanently true readiness callback.
Assess bounded progress, SysEx arbitration, active sensing, all modes, and RT
latency before writing a sink. Copying in this path still consumes native RT
budget and is not equivalent to Linux-only observation.

### A possible boot-registration route, not a proven solution

`/sbin/loadoa` is an ELF executable, not a bespoke OA ELF loader. Its saved
disassembly invokes `/sbin/insmod` via an execvp-based helper, loading the
Korg USB driver, USBMidiAccessory, and then OA along the inspected path.
`/proc/modules` shows OA holds driver/accessory dependencies. `loadmod.ko`
provides environment/security setup; it does not replace Linux's normal OA
module loading in this path. Do not use archived security-bypass procedures.

The matching build tree has `CONFIG_CONSTRUCTORS=y`,
`CONFIG_MODULE_UNLOAD=y`, no MODVERSIONS, and the custom 1G split /
`CONFIG_PAGE_OFFSET=0x40000000`. The split explains low kernel/module
addresses; it does not excuse a queue-stride or structure-layout mismatch.
Build-tree evidence is not an independent fingerprint of every target setting.

In that kernel's `kernel/module.c:2662-2668`, the module COMING notifier executes
after `load_module`, **before** `do_mod_ctors` and the module initcall.
`module_kallsyms_lookup_name` at lines 2894-2914 searches module symbols without
a LIVE-only filter; its helper also does not impose one.

Research lead: preload a minimal, firmware-gated Linux helper that observes OA
COMING, finds the already-relocated native tables/functions, and prepares a
software object before the normal constructor/Initialize sequence. This might
avoid runtime text patching and late cursor initialization. **No such helper
exists or has been loaded.** It remains necessary to prove:

1. Stock constructors/init never overwrite the selected slot, and all required
   native/global state exists before any method is called. Named table
   references show registration stores and activation/dispatch reads, but do
   not rule out indirect writes or ordering assumptions.
2. Exact object/vtable layout, ShouldActivate/Activate behavior, cursor setup,
   RT-accessible prefaulted memory, and absence of Linux-only operations in RT.
3. Module lifetime during failed OA initialization, teardown, or attempted
   unload. An unexported-symbol/notifier relationship does **not** create an
   automatic OA-to-helper module dependency. A helper importing OA normally
   also cannot preload before OA. Do not pin a COMING module blindly.
4. An approved early startup location, stock integrity acceptance, and cold
   recovery with the owner present. Current daemon startup is too late to
   assume this ordering.

The appropriate first experiment would be a **logging-only/no-registration**
early notifier after offline lifecycle validation, not a live port insertion.
No force-unload, OA hot-swap, integrity bypass, or software reboot attempt.

### WRITE: exact-code packetization failure and isolation gap

`source\midi_tcp.c:462-500` passes each arbitrary TCP recv chunk directly to a
proc write. `midi_module\midi_bridge.c:944-1010` copies at most 4096 bytes and
calls the selected native Generic Receive once. Its mutex serializes module
writers/teardown, not independent physical USB callbacks using that same object.

The exact 862-byte native Receive body was relocated into a private 32-bit
userspace process on the build VM. Global pointers, queue storage, and called
queue/SysEx methods were replaced with controlled fixtures. No target code was
loaded into the kernel; no MIDI was sent. All six assertions passed:

| Calls offered to original Receive | Observed forwarding |
| --- | --- |
| `90 3C 64` | Three bytes to normal writer |
| `90`, then `3C 64` | Only `90`; idle data-leading continuation ignored |
| `F8 90 3C 64` | One realtime byte; trailing note not forwarded |
| `F8`, then `90 3C 64` | One realtime byte and complete three-byte note |
| `90 3C 64`, then running-status `3C 64` | Initial note only; continuation ignored |
| `F8` with mocked zero writable space | No realtime byte queued; Receive still has void return |

Body SHA256:
`ec6fa82d3444607a3657346f2dbc0d3de02d34629399475e7b94b5d6b17a62f5`.
Reproduction after privately staging the script/helper and exact OA on the VM:
`python3 midi_receive_binary_assessment.py OA.ko` (requires the already-present
32-bit GCC userspace toolchain). The script hash-gates OA and removes its
compiled temporary harness automatically.

This confirms a real **byte-stream versus packetized Receive contract
mismatch**, not merely an inferred ABI mismatch. The current native first-byte
realtime branch returns after one event, and non-SysEx idle data-leading buffers
return without forwarding. TCP does not preserve MIDI-message write boundaries.
Complete F0-started bank requests passing earlier tests did not validate general
note/clock/running-status input. This is separate from the observed READ dump
corruption; do not claim it explains the missing 4270 output bytes.

The fixtures deliberately replace downstream writers/SysEx processing: they
prove this function's dispatch/forwarding behavior, not full KG acceptance,
native full-queue semantics for every message, or hardware timing safety.
Similarly, a successful proc write is not an end-to-end acceptance guarantee:
native Receive is void, and the existing `eva_ready=0` path explicitly
accepts/drops offered input. Preserve boot safety; do not remove that gate.

Both proposed designs need a separately specified WRITE path:

- Parse MIDI as a per-client byte stream, preserving state across recv calls,
  expanding running status as required, extracting realtime anywhere, and
  handling bounded SysEx fragments/abort conditions. Serialize ownership of a
  SysEx transaction; do not interleave unrelated clients into one parser.
- Do not assume a second injection mutex protects a physical native parser.
  Prove a single native-owner execution context or a genuinely separate parser
  and safe queue-production path. Concurrent producers on the same native
  queue are a separate issue even if parser state is separated.
- Specify bounded ingress, capacity/overflow errors, readiness, disconnect
  behavior, OA lifetime, and the meaning of "accepted." Do not silently report
  successful delivery for bytes rejected downstream.

There is an additional native-client routing gate:
`SKSTGGate_ResistReadQueus` explicitly tests input slots **0, 1, and 3**, building
the corresponding KG performance readers. No slot-2 setup appears in that
function. Input 3 is the accessory path described above. Therefore a newly
registered port-2 parser/queue is **not established to feed notes/CC into KG**.
Trace the whole KG consumer route before claiming that Ethernet queues or a
paired software port provide a complete READ/WRITE MIDI client. Eva-directed
SysEx/control queues and the KG performance-input route are different concerns.

RE correction: the reconstructed `midi_in_port.cpp` comment claiming Receive
tests the low byte of singleton-pointer storage is wrong for this firmware.
Original instructions load the singleton pointer, then test its pointed-to
first byte. Do not preserve that claimed anomaly or compile reconstructed OA
as a substitute for testing the original function.

### Next-session sequence and stop gates

1. Read this section first; recover private artifacts from the absolute path
   above. Verify current worktree/firmware and hardware availability before
   acting. Prior corrupted captures, parser replay, and five successful USB
   controls are already sufficient to motivate a bounded diagnostic; do not
   restart undirected stress testing.
2. For the observer, settle destination/framing and explicit-overflow contracts
   offline. Build a minimal isolated shim in the matching kernel environment,
   with mocked driver tests for exact-once forwarding, per-port ordering,
   saturation, wrap, shutdown, and producer assumptions. Test original OA
   import relocation/dependencies and preserve integrity checks. No target
   installation until the owner can recover a failed cold start.
3. At a controlled start, compare observer records against the existing TCP
   capture and native USB where available. Keeping the old tap initially is a
   comparison control, not the final zero-added-reader architecture. Then
   qualify an observer-only cold configuration; never casually release live
   native readers. Preserve complete raw data and validity/drop counters.
4. Qualify USB-host-disconnected operation explicitly with an owner-assisted
   cable test, including bounded requests and reconnect. Do not disable shared
   Windows PnP/audio devices or assume CanSend itself proves host independence.
   Include idle/client absence, a stalled TCP reader, event bursts, realtime
   during SysEx, and audio/RT health. Finite-buffer overflow must be visible.
5. In parallel as a separate offline design, retain the exact-code WRITE replay
   as the failing baseline and define parser/ownership/capacity semantics.
   Trace port-2 KG routing and physical-parser concurrency before selecting a
   full native input alternative. No audible/state-changing hardware tests
   without a bounded, reviewed procedure.
6. Only if the native-client contract is still desired, resolve constructor
   ordering, module residency, and all reader/scheduling gates offline. The
   first hardware lifecycle experiment should observe early startup without
   registration. A new read-only metadata mapper is **not** required for
   this assessment and has not been implemented/deployed: if later needed,
   validate `/proc/.shm` integer ioctl/mmap semantics, map PROT_READ with size
   bounds, and never allocate a reader or write a cursor. Avoid ptrace and raw
   kernel-memory access.

Assessment is complete, implementation is not authorized by this checkpoint.
The unknown 4270-byte native deficit and full attribution of #5 remain open.
No observer/native-client module has been built or deployed. New VM scratch
`/tmp/screenremote-midi-design-yvj1r1dd` and
`/tmp/screenremote-midi-receive-lsx003sr` were removed; private evidence is
retained intentionally. The only intentional production-source change remains
the earlier approved one-shot startup network-wait stderr message.

## Observer prototype scaffold (2026-12-01, offline only)

**Do not enable capture or redirect OA imports yet.** The observer has since
been loaded disarmed for a standalone load test, but its capture path is not
qualified on hardware. Producer-overlap losses are counted atomically in stats,
not encoded in the record stream. A trustworthy recording requires a defined
quiescence and final-counter protocol, including terminal drops, before the
decoder can assert validity. Loader integrity acceptance for modified OA,
producer execution context and RT cost remain unproven.

Added `tools/diagnostic_modules/midi_batch_observer/` (not deployed, not built into the daemon):

- `mbo_ring.h`: experimental non-blocking record ring (16-byte header: kind, port, len, flags, drops-before, per-ring seq). Ring-full drops are reported in the next record; overlap drops are separately counted in stats.
- `mbo_test.c`: userspace ring tests cover saturation, truncation, port ordering, index wrap, peek/consume, concurrent producer/consumer and atomic contention counting.
- `midi_batch_observer.c`: module exporting `ScreenRemoteObserveMidiOutput` / `ScreenRemoteObserveRealtimeMidiOutput`; each wrapper forwards to the original driver. Exclusive-open `/proc/midi_batch_observer_{regular,realtime}` streams and `_stats` (write `1`/`0` to arm/disarm; ring size via `ring_kb`). Consumer reads are serialized and consume only bytes copied to userspace. Proc-entry creation failures unwind initialization.
- `test_wrappers.py` and `test_lifecycle.py`: mocked tests for actual wrapper forwarding and module initialization/failure/exit control flow. They do not prove kernel execution or RTAI safety. `make -f Makefile.module test` passed on the build VM, and the module compiled against `/home/build/linux-kronos`.
- `mbo_decode.py`: per-port SysEx framing/seq/drop checker; `--tcp` compares observer objects to a TCP capture. Incomplete trailing headers and payloads now fail closed, covered by `test_mbo_decode.py`; other validity and comparison semantics still require review.

Still open: producer concurrency, OA integrity/load-order acceptance and an
owner-assisted cold-start recovery plan. The exact 3.2.3 OA import-redirection
preflight was repeated successfully against SHA256 `7062621377bcff5fb16272915a51aedc5be89fb09b514283e09e03f652035724`;
it proves offline ELF equivalence, not loader acceptance or module safety.

The previously confirmed device host key remains unchanged (the shared Windows
known-hosts entry is stale). On the authenticated pre-load check, OS, kernel,
`Mod.img`, Eva and `midi_bridge.ko` matched the above baseline; both driver
output symbols were present.

The observer was then copied to
`/tmp/midi_batch_observer-d423bd35-30dfaa75.ko`, verified as SHA256
`de479207dca666c4f232c18361443b5e0ee88f7baa7ae322ee975955cc56c377`,
and loaded with `ring_kb=4`. `insmod` succeeded; both 4096-byte rings were
empty, `armed=0`, and all counters zero. OA was not modified and does not
import the observer, so this is a **load-only test**, not a MIDI capture.
OA, driver, midi_bridge, Eva, screenremote and midi_tcp remained present;
control `VERSION` and `STATE` responded normally. No service was stopped,
no capture was armed, and no module was unloaded. MemFree before load was
5436 KiB with substantial page cache. Leave the observer disarmed and loaded;
do not assume live teardown is harmless.

## Capture-validity work and cold-start gate

The source now has a single-use capture state machine: idle (0), active (1),
stopping (2), and finalized (3). Stop excludes new capture work, waits for
admitted producers, and leaves state 2 on timeout. Drop, producer-overlap,
truncation, and sticky counter-wrap indicators survive until final stats.
Captured bytes are retained until copied to userspace. The decoder requires a
finalized, quiescent, fully drained session with zero loss counters and matching
record totals, and compares ordered SysEx objects for one explicitly selected
destination. See `tools/diagnostic_modules/midi_batch_observer/README.md` for
the contract and its limits.

The build VM passed ring, wrapper, stop-race, partial-copy, lifecycle and
decoder tests and compiled the revised module. These are offline mock tests,
not evidence of target RT safety. The revised module SHA256 is
`481f7304cadd0f3b32a5d624a981becb7aabd76c793e7928e6a13329ed5a49cd`;
it remains on the analysis host only. The older `de479207...` module remains
loaded and disarmed on the Kronos. A collector that continuously preserves both
proc streams and final stats has not been implemented or qualified.

An authenticated read-only recheck confirmed the same 3.2.3 kernel, `Mod.img`,
`/sbin/loadoa`, `/etc/OA.rc` and `/etc/OA.si` fingerprints, and the previous
observer remained disarmed. `loadoa` loads OA from the encrypted `Mod.img`;
the inspected startup scripts start normal `loadoa` and only later run
`kronosmods_init`. Thus the current disarmed observer and ordinary daemon
startup cannot intercept OA on a cold boot. The exact active init configuration,
safe pre-OA observer ordering, stock integrity acceptance, and a tested recovery
route for a modified boot are not established. `/etc/OA.clonos.rc` is present,
but its presence alone does not establish that it is the active boot script.
No boot image, init file, service, or module was changed in this recheck.
Do not cold-start a modified OA or replace the only bootable image until those
gates and an independently usable stock fallback are established.

## Standalone boot-guard prototype

The owner requested a persistent crash marker for an observer-enabled boot.
In-place `insmod` does not redirect an already loaded OA: this experiment needs
the observer before OA imports resolve. `mbo_boot_guard.c` implements an
offline prototype for a future pre-OA launcher, not a boot-path modification.
It checks the persistent mount against its expected block device, requires an
explicit request, creates and syncs `in_progress` before launching an
experiment, and selects stock on later invocations while the marker exists.
`disarm` durably removes the request before removing the marker. The marker is
deliberately retained even after successful module load so later crashes also
select stock on the next boot. It cannot protect against failure before the
guard runs, an unbootable guard or boot script, storage that fails to honor
flushes, or loss of the stock loader.

Eleven offline mock/fault tests passed. The final i386 musl-static executable SHA256
`95622aec7430fba827720b83bce97ca8706a41556b793cc86f79ab4721118009`
was temporarily copied to the development Kronos. A private, temporary
directory on `/korg/rw` and harmless mock loaders exercised the sequence
stock, experiment, marker-driven stock, disarm, stock. All temporary files
were removed; daemon `VERSION` and `STATE` still responded. No boot files,
firmware, loaded modules, or OA imports were changed. This was not a crash,
power-loss or cold-start test. A glibc-static build was also produced offline,
but has a 3.2 minimum-kernel ABI and must not be used on this 2.6.32 target.
The experimental OA loader, stock integrity acceptance, boot integration,
capture collector and independently usable recovery remain unproven.

## Boot-integrity cross-check (read-only)

The owner emphasized that checked paths and contents must remain unchanged.
Before any integration, both `Z:\kronosology` and `Z:\Good Info` were reviewed.
The historical material describes filesystem **MD5** checks, not a proven CRC
for this boot path. Do not equate that with the full set of possible integrity
checks or infer that unlisted paths are safe.

On the live OS 3.2.3 unit, read-only hashes were:

| File | MD5 | SHA256 |
| --- | --- | --- |
| `/sbin/loadoa` | `8a3d61f3332d7bcf694e8c05845b4754` | `92cb349f3d9105d8803f9b4f05bbcbc28d2e9df9b5a2200dfb81bcf24ece94aa` |
| `/sbin/loadmod.ko` | `978154267019b63cb57d78dd9686a58d` | `536af95ff7acbdbcbf386ada7c813270ac0e4d621ee108bc3d61f51a047e06d0` |

These match the 3.2.x stock loadoa and 3.2.3 stock loadmod identifiers in
`kronosology\offline-patcher\patch_firmware_offline.py`. No patcher or bypass
was run. `/tmp/stgStatus` currently reports 0, evidence of this running boot
only; it does not verify a future boot.

An SSH read-only snapshot of that exact `loadmod.ko` was fingerprinted and
inspected offline. Its `.data` symbol `eeeeeeeea25` decodes to 446 distinct
absolute path entries. The exact module's path-processing code feeds decoded
names to MD5, opens listed paths, skips directory contents, and reads file data
into the hash path. `/sbin/loadoa`, `/sbin/loadmod.ko`, `/etc/inittab`,
`/etc/OA.rc` and `/etc/OA.si` are explicitly in that list. In particular,
the claim in `kronosology\docs\modules\loadmod.ko_md5_check_files.md` that
the last two are safe to edit conflicts with the exact 3.2.3 list; treat them
as protected. `loadmod.ko_analysis.md` also reports 32 entries rather than
the 446 found in this unit. Do not generalize either older list to other OS
versions.

`/etc/inittab.busybox`, `/etc/OA.clonos.rc`, `/korg/ro/Mod.img`, and
`/korg/Mod/OA.ko` are not individually named in that list. That observation
does **not** prove they can be changed safely: other checks, mounted-image
behavior, startup ordering, recovery and hardware-specific conditions remain.
The older material's documented OA-substitution procedure changes protected
boot components and disables checks; it is **not authorized** here and must
not be followed.

Read-only inspection shows PID 1 uses BusyBox; its binary contains the
`/etc/inittab.busybox` path, and that file selects `/etc/OA.clonos.rc`, whose
`loadoa` call precedes `kronosmods_init`. This supports the parallel-init route
described in the historical research, but is not a controlled boot trace or a
validated experimental loader. The `::wait` action precedes Dropbear startup,
so a hang in the experimental loader may prevent SSH during that boot. The
guard can only help on a subsequent boot if its own integration runs correctly,
the marker survives, and the stock loader remains reachable.

No boot, module, firmware, or startup-file modification was made during this
cross-check. The earlier guard mock created and removed a temporary directory
under `/korg/rw`; it did not alter firmware or boot files. Directory timestamps
can have changed. The current observer remains disarmed and its counters are
zero. Do not claim a 100% boot guarantee: retain an independently usable
recovery path, and do not install or cold-start the experimental path until
stock integrity acceptance and that recovery path are actually established.

### PackageMaker hook on the development unit

Read-only inspection confirmed `/proc/cmdline` selects `init=/bin/init`. The
installed `/etc/OA.clonos.rc` calls stock `/sbin/loadoa` and only then calls
`/korg/rw/kronosmods_init`; the latter starts the working screenremote daemon
after OA. PackageMaker's rooted installer injects that same post-loader hook.
It is therefore not a pre-OA observer-loading mechanism and cannot redirect
OA's imports. Its `/korg/rw/HD/_nomod` kill switch controls the later
`kronosmods_init` commands, not a failing or hung pre-OA loader. Its existence
does not validate the boot guard or guarantee SSH recovery.

The generator demonstrates an existing parallel init route that might host a
carefully designed pre-OA guard, but changing it is not sufficient: stock
`loadoa` still loads OA from the encrypted image, and a way to load the
instrumented OA while preserving all stock integrity checks has not been
established. The documented alternative modifies checked loader files and
bypasses checks and is out of scope. An independently verified recovery path
and continuous collector are also still required. No package or boot change
was made during this inspection.

## Source-aware TCP framing work

The known source-interleaving failure was reproduced offline with the real
`midi_tcp.c` parser and the captured bank: a synthetic interleaved reply
recreated the previously observed short object byte-for-byte. This reproduces
the mechanism, not the actual unrecorded pre-parser queue order or the separate
4270-byte native accounting deficit.

The source implementation now offers `/proc/.midi_ring_sources` alongside the
legacy byte stream. Its records contain a queue index, a little-endian 16-bit
length, and the queue bytes. Only one reader may open either interface at a
time. `midi_tcp` prefers the tagged interface and retains separate source
state, arbitrating whole ordinary messages and streaming one SysEx at a time.
Per-source running status is preserved when sources switch. Each source has a
bounded 128 KiB userspace backlog; backlog overflow (including behind a stalled
source), malformed source SysEx, or reported kernel capture loss disconnects
clients rather than
synthesizing a successful-looking F7. `screenremote` reports
`ERR MIDI_CAPTURE_LOST` for an in-flight control SysEx if that happens.

If paired with an older module lacking the tagged interface, the helper falls
back to the legacy stream and logs that it lacks source framing; that fallback
does **not** fix the old merge defect. The new implementation has been tested
offline against simulated queues, the actual bridge drain and parser, a
captured 128-object bank, TCP clients, record fragmentation and failure
recovery. Run the checked-in suite on the build VM with
`make -C midi_module -f Makefile.module test`. Those tests do not establish
live RTAI timing, physical-output
safety, or that upstream loss is resolved. The subsequent live trial is
described below. Do not casually unload the live tap or deploy without a
separate safe test and recovery plan.

### Hardware staging (before live trial)

The target was still on OS 3.2.3 with stock `loadoa` and `loadmod.ko`, the
existing bridge and screenremote processes running, and the old observer
disarmed. A standalone 32-bit source-merge regression passed on the target
without opening MIDI or loading a module. A candidate was staged, but not
started, at `/tmp/screenremote-framing-d423bd35/screenremote`; the same
directory contains the separately hashed candidate `midi_bridge.ko` and
`midi_tcp`. The staged daemon contains the same vkbd, nks4 and eva modules as
the running daemon and the new MIDI components.

| Staged artifact | SHA256 |
| --- | --- |
| `screenremote` | `156878be4c221dbc43e3c674a385c5b681c29f76a432041f3afd86ffd769c9c6` |
| `midi_bridge.ko` | `4ab9222cc924d868e83a59c1a3cb7d050e7d3ebe80f45dbfee270b7fbb0d5866` |
| `midi_tcp` | `0f324edfab9297922cbfae30809edb0eefe52ffe9cd1b41040143642afbf0212` |

The installed `/korg/rw/screenremote/screenremote` remains the known original
(`282d5315cec4a640787289bb51fc3db8295114cf4ed5a361b185fdc74d386ab4`).
No startup files or installed binaries were replaced. Both the installed daemon
and staged daemon advertise a Linux 3.2.0 glibc ABI despite the 2.6.32 target;
the installed daemon and standalone smoke test do run here, but the complete
candidate has not been exercised on the target.

An in-place trial would stop the live daemon, release its native readers and
load the staged candidate. A hang can require a physical power cycle; reboot
would select the unchanged installed daemon, not the staged one. Do not perform
that transition until the owner confirms they are physically available for
recovery. The staged files may be cleared by a reboot and must be reverified.

### Live candidate trial and integration

With the owner's authorization and physical recovery available, the original
daemon was stopped cleanly, its bridge unloaded, and the staged candidate
started in place. The candidate extracted its MIDI module and helper to
`/korg/rw/screenremote/`; backups of the original extracted files are in the
staging directory. The installed boot executable was **not** replaced, so a
power cycle selects the original daemon. No OA, firmware, protected boot files,
or startup scripts were modified.

The candidate passed TCP identity and three current-mode reads, plus a
simultaneous USB/TCP small-query comparison. Three USER-C Combi bank captures
(two TCP-initiated, one USB-initiated) each delivered 128 complete 8937-byte
SysEx objects on both transports, with no broken, duplicate or short objects.
Decoded objects matched native digest
`3165ec9f75e1a58173b7bbb85b967ba7d7237435`; the TCP object stream SHA256 was
`5b3ad1997153781d9ccca0738b66060068afe527ffb63c5bc1eda1b4a77fd44b`.
USB realtime bytes make whole-stream hashes unsuitable for this comparison.
Fifteen further TCP-initiated bank dumps also passed object and native-digest
checks; these were not simultaneous USB captures.

At the subsequent health check the candidate daemon was PID 27654, its MIDI
helper PID 27694, all four tap cursors were caught up, reported overflow was
zero, and `/tmp/stgStatus` was 0. PIDs and temporary files are boot-specific;
verify them rather than assuming they persist. The installed executable retained
SHA256 `282d5315cec4a640787289bb51fc3db8295114cf4ed5a361b185fdc74d386ab4`;
the live candidate retained the staged SHA256 listed above.

The checked-in source is assigned version 3.1.6 for this integration. The live
candidate was built before the version bump and is not the 3.1.6 binary. These
results are encouraging but do not deliberately exercise cross-source SysEx
interleaving on hardware, prove sustained real-time safety, or explain the
separate 4270-byte native accounting deficit. Prior baseline runs often passed;
do not treat this trial as proof that all intermittent MIDI loss is resolved.
Do not inject concurrent USB and TCP requests without first assessing their
potentially shared native parser.

The 3.1.6 source and framing regression suite were built and tested in the
isolated VM directory `/home/build/screenremote-316-framing-VplZsfLY`. The
resulting daemon SHA256 is
`7a44bf315c79325f36615dafae86645e69781c706ebef2dc24ce4dc1e56f1b3e`.
It embeds byte-identical MIDI bridge and helper binaries, as well as the same
vkbd, nks4, eva and mode-page modules, as the live-tested candidate. It has not
itself been run on the Kronos. The build issued kernel-header and pre-existing
compiler warnings; its static glibc ABI advertises Linux 3.2.0. No installer
or release was generated at that point, and existing payload and distribution
artifacts were not overwritten. A copy of the binary is retained in this session's
`files\screenremote-3.1.6-framing-experimental`.

### Version 3.1.6 installer and further live testing

The current source was rebuilt independently in
`/home/build/screenremote-316-installer-fD0g5nwu`; the four framing regression
tests passed, and all five freshly built kernel modules reported `init_module`
at the expected 0xd4 offset. The daemon hash matches the earlier 3.1.6 build.
The standard PackageMaker installer and uninstaller were generated in that
isolated tree, without running `release.sh` or publishing a release. The archive
is `tools\PackageMaker\dist\ScreenRemoteDaemon_3.1.6.zip` (SHA256
`bc7e23c99b061736d3a44fb1c725441138a67de2fe3076cd23f4df8c39dc7c1e`).
Archive integrity, both package script signatures and tarball MD5s were checked;
the installation payload contains only the expected daemon and two boot scripts.
The embedded daemon matches the independently built 3.1.6 binary and contains
the exact live-tested MIDI bridge and helper. Packaging was checked offline,
not by installing or booting this package on the Kronos.

Five additional read-only TCP bank requests were each captured by two TCP
clients, with a second client sending a mode read after the bank stream began.
Both clients received 128 complete matching objects and the expected mode reply;
all bank digests matched. Each mode reply arrived after all 128 bank objects,
so these trials do **not** show actual cross-source frame interleaving. The
requests were serialized through the TCP helper; no concurrent USB injection
was attempted. Captures and the trial script are retained as session artifacts
under `files\overlap-trial-20261201` and `files\midi_overlap_trial.py`.

Four further USER-C Combi dumps were captured simultaneously over USB and TCP,
alternating the request transport (two each). All 128 decoded objects were
byte-identical across transports on each run and matched the before/after
native digest. Three TCP-only internal-A Program dumps also passed: each
contained 128 objects of 4960 decoded bytes, matching native digest
`1ef79b8ccf9c766e5a877d5f535f6a118ea2d803`. These are read-only requests.
Their evidence is in `kronos-3.2.3-baseline\more-20261201-*` in the previous
session's files and `files\program-trial-20261201` in this session.

Across these 12 additional dumps, q3's write position advanced by exactly
12,477,343 bytes, matching nine Combi banks, three Program banks, 24 digest
replies and five mode replies. The other three tap positions did not advance;
this is not evidence that the cross-queue bug was exercised. Afterward the
candidate and helper remained responsive, all cursors were caught up,
`overflow=0`, `/tmp/stgStatus=0`, and the installed original executable's hash
was unchanged. The running process remains the temporary 3.1.5/dev candidate,
not the packaged 3.1.6 binary. Installation and reboot have not been tested;
the separate native accounting deficit and sustained real-time safety remain
unresolved.

### Installed 3.1.6, TCP-only after reboot

The owner unplugged USB and booted the updated installation. Read-only checks
confirmed `VER=3.1.6 BUILD=20261201-3.1.6`, `/tmp/stgStatus=0`, and the
installed daemon SHA256 `7a44bf315c79325f36615dafae86645e69781c706ebef2dc24ce4dc1e56f1b3e`;
the extracted bridge and helper matched the live-tested hashes above. The
helper had `/proc/.midi_ring_sources` open. No USB MIDI input or output was
opened during this test.

One identity query and three mode queries passed. Eleven sequential batches
of three USER-C Combi dumps then passed with the original three-second quiet
timeout: all 33 dumps had 128 indexed objects, no duplicate, broken or
unterminated messages, and matched the before/after native digest. Three
internal-A Program dumps likewise passed, with 128 decoded 4960-byte objects
and matching native digests. Only read requests were sent.

Other client activity was present: each Combi dump also contained one
`F0 42 30 68 33 01 1B 00 2A F7` reply. Of those 33 replies, 24 occurred
before the first complete bank object and nine after the first complete
object. The observed tap[0] shared-queue position advanced by 720 bytes over
the whole test, while tap[3] per-port queue advanced by 39,933,288 bytes:
exactly the expected 33 Combi dumps, three Program dumps, 72 digest replies
and four small-query replies. These counters and message order show shared
queue activity in the same experiment, not actual fragment-level interleaving
or an independent USB-wire comparison.

After testing, daemon and helper remained responsive, all tap cursors were
caught up, `overflow=0` and `/tmp/stgStatus=0`. These successful runs do not
explain the earlier native accounting deficit or guarantee that intermittent
loss and real-time hazards are eliminated. Reports and raw captures are stored
outside Git under the prior session's `kronos-3.2.3-baseline` as
`postboot-tcp-only-20261201-*`; small and Program results are in this session's
`files\postboot-tcp-only-small.json` and
`files\postboot-tcp-only-program-20261201`.

### Slower TCP-only interface

The owner switched the same running 3.1.6 device to a slower network interface
with USB MIDI still unplugged. The active network was `eth1`, an ASIX AX88772
USB Ethernet device. The kernel reported a 100 Mbps full-duplex Ethernet link
but enumerated the adapter as USB full-speed, not high-speed; Ethernet link
speed alone does not establish end-to-end throughput. The same read-only
USER-C Combi harness and three-second quiet timeout were used.

Nine dumps passed with 128 complete objects and matching native digests. Their
measured object throughput was 505.4-575.7 kB/s, median 570.2 kB/s, compared
with a 756.4 kB/s median for the 33 prior TCP-only dumps. On the tenth dump the
test TCP connection closed; its preserved capture has 114 complete objects and
1501 bytes of an unfinished next object. An immediate bounded retry also
disconnected, after 112 complete objects and 8719 bytes of the next. Neither
failure completed the after-digest. Both report a closed TCP connection followed
by a digest timeout; this is not a successful short SysEx frame.

Native q3 write-position deltas account exactly for a complete bank in both
failed attempts and the expected digest replies produced before disconnect.
This is byte-count evidence, not proof of the contents or a USB-wire capture.
The helper's existing nonblocking broadcast deliberately closes an individual
client when its send is short or would block. The slow path and isolated client
disconnects are consistent with send backpressure, but the code currently logs
neither the send result nor `errno`, so the precise cause is unconfirmed.
The helper's established loopback client remained on the same socket across the
second failure, arguing against the capture-fault path that disconnects all
clients. The Ethernet counters reported no driver errors or drops and no
subsequent link-down event was logged; this does not exclude other network loss.
After both failures the daemon and helper remained responsive, tap cursors were
caught up, `overflow=0`, and `/tmp/stgStatus=0`.

The nine successful reports and the two partial captures/reports are retained
outside Git in the prior session's `kronos-3.2.3-baseline` as
`slower-tcp-only-20261201-{1,2,3,4,5}*`. Further tests were stopped after the
second disconnect. Do not equate this slow-client failure with the earlier
unexplained native accounting deficit or silently present partial captures as
complete.

### Slower interface with external client disconnected

The owner disconnected the external ScreenRemote client. Before testing, the
only established MIDI connection was the daemon's own loopback capture client;
no external stream or MIDI connection remained established. The scripts
connected directly to TCP9875, which does not require authentication. SSH
health checks used the authorized account; no authenticated screen stream was
opened. USB MIDI remained disconnected.

Thirty-three USER-C Combi dumps then passed on the same slower interface:
each delivered 128 complete objects, matched the unchanged native digest, and
had the same TCP object-stream SHA256
`5b3ad1997153781d9ccca0738b66060068afe527ffb63c5bc1eda1b4a77fd44b`.
There were no other MIDI messages, broken or unterminated SysEx, or transport
errors. Measured object throughput was 746.1-758.8 kB/s, median 754.3 kB/s,
versus 570.2 kB/s for the nine successful runs while the external client was
connected. The 33-bank q3 position delta exactly matched all bank and digest
reply bytes, and the shared queue positions did not advance.

At the end the daemon and helper were responsive, all cursors caught up,
`overflow=0`, interface counters showed no errors or drops, and
`/tmp/stgStatus=0`. This comparison is consistent with client-related traffic
or competing load affecting the slower path; it does not identify a client bug
or prove the precise cause of the earlier disconnects. The same-path runs with
the external client present failed twice; no-client runs did not. Reports and
captures are retained outside Git under the prior session's
`kronos-3.2.3-baseline\slower-no-client-20261201-*`.

### Optimized Python client open

The Python client's optimized receive and rendering code had been written
before its process started; the running process was confirmed to have the
updated checkout as its working directory. With that client connected, the
same TCP USER-C Combi harness completed two batches: all six independent test
connection captures had 128 objects, no duplicate, broken or unterminated
messages, and matched native digests. Throughput was 510.7-580.0 kB/s, median
573.6 kB/s. One capture included an unrelated complete MIDI message.

The GUI's original MIDI connection (local port 18785) was replaced by a new
connection (18820) sometime between the initial connection snapshot and the
end of the second batch; the original GUI screen connection remained open.
Testing stopped on detection of that change. The harness independently
verified its own connection, not the GUI's received bytes. The GUI MIDI
reconnection's cause and precise timing are unknown; neither a short send nor
EAGAIN was observed directly. The short sample cannot establish an improvement
over the previous runs, and the active Kronos interface was not reverified.

`STATE` remained responsive with `BOOT=0`. Noninteractive SSH authentication was
unavailable, so no post-test tap overflow, interface or boot-status checks were
performed. The existing separately pinned host key matched the fingerprint
previously confirmed by the owner; the shared Windows known-hosts entry was not
modified. Reports and captures are retained outside Git under
`kronos-3.2.3-baseline\optimized-client-20261201-{1,2}*`.

### GUI disconnect trace

The owner requested a trace with the optimized Python GUI open. A scoped
Windows packet capture, limited to TCP control headers on port 9875, showed
the Kronos sending FIN to the GUI during each of three bank dumps. The GUI
acknowledged, then reconnected approximately two seconds later. The separate
test socket stayed connected and all three dumps matched native digests. A
fourth dump reproduced the GUI close: about 839,848 server-to-GUI payload
bytes were observed before FIN, versus 1,143,936 bytes of bank objects received
on the test socket. The GUI's advertised receive window did not reach zero,
and no GUI-stream retransmissions were observed in that trace.

For comparison, four further USER-C dumps were requested using short-lived
request sockets rather than a second persistent MIDI receiver. An in-memory
packet capture of the GUI's existing socket reconstructed all 128 objects of
each dump; all four matched the before/after native digests, with no GUI TCP
close, broken SysEx or observed retransmission. The GUI screen remained
connected. These captures demonstrate delivery on the GUI TCP stream, not
proof that the application processed each object. MIDI payloads from this
comparison were not written to disk.

The server-initiated per-client FIN and surviving test socket are consistent
with `midi_tcp` dropping a backed-up client in `broadcast()` on a short or
failed nonblocking send. The code does not log the return value or errno, so
this branch and its exact cause remain unconfirmed. The comparison implicates
concurrent traffic, but four passing single-receiver trials cannot prove
reliability or distinguish a saturated link from server-side socket buffering.
The three captured two-receiver reports are retained as
`kronos-3.2.3-baseline\trace-client-20261201-1*`.

### Extended single-receiver testing

With the GUI screen and its original MIDI socket continuously connected, the
test harness used only short-lived MIDI request connections and captured the
GUI's TCP stream in memory. Thirty-four USER-C Combi dumps and three Program
bank `00:40` dumps each yielded 128 complete objects, matched native digests,
and matched an offline replay through the optimized Python MIDI parser. The
last Combi and all three Program dumps also checked the exact indices 0-127.
No GUI MIDI close, broken message, duplicate object, TCP retransmission or
out-of-order packet was observed. The GUI screen and MIDI sockets remained
connected; `STATE` reported `BOOT=0` afterward.

These are stream-capture and parser-replay checks, not instrumentation inside
the running GUI. They strengthen the case for avoiding a second persistent
receiver during client tests but do not prove the multi-client failure's
underlying cause or establish that arbitrary real-world MIDI is reliable.
No device files or boot paths were changed. Metadata-only summaries and the
reusable harness are in the current session's `files` directory; captured MIDI
payloads were not saved.

## 2026-12-02 GUI-connected soak: silent truncation reproduced (daemon 3.1.7)

- 55 Combi 01/42 dumps with GUI holding the MIDI slot (pcap `gui_close_repro3.pcapng`): 54 match the
  Kronos SHA1 digest; 1 (run 15, object 59) arrived as a well-formed SysEx truncated to its first 5197 of
  8937 bytes, then F7; object 60 follows immediately. Wire clean (0 retrans / 0 OOO / no gaps), no client
  close, bank digest unchanged before/after -> loss happened inside the Kronos before send().
- Not our capture path: tagged mode turns any tap skip into uni_fault -> EOVERFLOW -> client disconnect;
  none occurred. /proc/.midi_ports overflow=0. tap_shared=1, so the drain-window release theory is out.
- OA `CSTGMidiQueueWriter::Write` (kronosology reconstructed/OA/src/engine/midi_queue_writer.cpp) silently
  drops the WHOLE write if it doesn't fit (cap - worst reader backlog). Dump queue tap[3] cap=1024 bytes,
  readers=2 (port + our tap). At ~550 kB/s that's ~2 ms of slack. Leading hypothesis: a reader (likely our
  tap, drained only when midi_tcp reads at ~1 kHz under load avg ~13) lagged >1 KB, OA dropped the tail
  chunks, final F7 chunk fit. Dump sender lives in Eva (USTGAPIMIDI, uses GetNumWritableBytes) - not
  reconstructed yet. This loss would affect the physical port too (single shared queue).
- Network: Kronos uses eth1 = ASIX AX88772 USB adapter 100 Mbps (onboard eth0 no link), 0 NIC errors.
  PC reaches it via NAT (Kronos sees 192.168.100.10). The earlier GUI close was a Kronos FIN = daemon close()
  (broadcast() EAGAIN drop-on-stall most likely), triggered by a lossy period (103 retrans); network can
  trigger but not cause it. Socket monitor over 40 runs: max tx_queue 7.9 KB, 0 retrans.
- Next (needs approval): module counter of max tap backlog per drain + log close reasons to a file.

## Diagnostic-only build prepared (2026-12-02)

The previous entry's "not our capture path" and network exclusion are too
absolute: observations narrow the fault to before delivery on the captured TCP
stream but do not prove which internal stage lost bytes. Reader backlog is a
hypothesis, not a confirmed cause. A sampled peak cannot prove an OA write was
rejected, and a writer can reject a chunk before the queue reaches capacity.

Implemented, without faster draining, new reader slots, writer hooks, client
retries or changed polling/affinity:

- `midi_bridge` optional `tap_diag` parameter (off by default), with per-tap
  samples/peak/full/over, native-reader peak/full, tap/native worst and tied
  observations, and invalid-snapshot counts appended to `/proc/.midi_ports`.
  Counters span ring resets and enable/disable, reset on queue rediscovery.
  Extra safe codec reads occur only on nonempty drains when enabled; they
  may perturb timing. Native cursor snapshot precedes fresh wpos to avoid
  falsely interpreting an advancing reader as a 4 GB backlog.
- `midi_tcp` socket-close/rejection reasons go to
  `/korg/rw/tmp/midi_tcp.log` (1 MiB plus one rotated `.1` file); wall/monotonic
  time, PID, peer, result/errno, TIOCOUTQ and actual SO_SNDBUF. No payloads or
  credentials. `-l path` overrides; `-l ""` disables. Logging failures do not
  stop MIDI. Regular-file writes may still incur filesystem latency, but
  there are no per-packet writes.
- All eight framing/ownership/diagnostic regression files pass on build VM.
  Tests cover full tap vs full native queue, cursor wrap, idle/disabled
  diagnostics, invalid/faulted snapshots, capture-fault/owner/EOF close
  reasons, forced short/EAGAIN/EPIPE sends, rotation and bad log paths.

Build scratch: `/home/build/midi-diag-d423bd35-ukVgxa`.
Matching kernel vermagic `2.6.32.11-korg SMP preempt mod_unload ATOM`;
init relocation already correct at 0xd4. Final userspace artifacts use the
same static i386 glibc family as installed (not the exploratory musl build),
with build label `20261202-3.1.7-midi-diag1`. Existing kernel/compiler and
screenremote format-truncation warnings remain; no new MIDI warnings.
Other four embedded modules were byte-checked against the installed daemon.

Hash-verified staging only at `/tmp/screenremote-midi-diag-d423bd35`:

| Artifact | SHA256 |
| --- | --- |
| screenremote | `2aad75cb44945ca53bfc2f9ed06cdba5bd3431874efa814bce54cdfe0058e5dd` |
| midi_tcp | `970185c8414bed9674f64d137b7aea5a424ce73e572541ad2b7514789647d896` |
| midi_bridge.ko | `4f2fa2f5e2702f4cb2d9bdac228834b954161aead80a3409e28af8e2d3064298` |

Installed daemon remains SHA256
`ef20cb5c47bd4c23865ae96e8e878eaed4b9c207183a9d2c4bf46771fcf042e7`;
the installed bridge/helper remain unchanged. Backups and final candidates
are in this session's `files\midi-diag1`. No daemon stop, module unload/load,
boot change, reboot, or live activation occurred. The current GUI is still
connected; `/tmp/stgStatus` is 0, module overflow 0.

Activation still requires the owner physically available for recovery, as
documented in the earlier hardware gate. Once confirmed, controlled runtime
transition only; do not overwrite the installed boot executable. It may
extract candidate MIDI files into the daemon directory, so preserve the
backups. Check module holders and reader release; never force unload.

Planned test: identical GUI-connected read-only Combi and Program dumps,
sampling disabled vs enabled, one MIDI external client only. Updated session
`gui_ctrl_stress.py` with optional `MIDI_DIAG=1` records `/proc/.midi_ports`,
TCP/NIC counters and last close-log entries before/after each run via pinned
SSH (password comes only from environment). It refuses the diagnostic run
if the instrumented module parameter is absent. Keep packet capture and
native digest checks. Rank: tap lag; native reader/producer-side loss;
socket backpressure as a separate close mechanism. Only consider faster
draining and client digest/retry fallback after evidence; neither is
implemented in this diagnostic build.

The final staged helper executed on the target with `-s -o 1024` and reached
its expected invalid-owner guard before any MIDI/proc capture or socket open.
Both MIDI components were byte-checked inside the staged daemon. The owner
was unavailable when asked to confirm physical recovery availability, so
live activation and the sampling-off/on comparison remain blocked; leave
the current GUI, daemon, loaded modules and installed files untouched.

## Approved live diagnostic trial (2026-12-02)

Owner subsequently confirmed physical recovery availability. Both runtime
transitions used graceful SIGTERM and verified helper exit, removal of
`/proc/.midi_ports`, and unloading of the daemon's modules before starting
the candidate. No forced unload, OA replacement, boot edit or reboot.
`/tmp` resolves to `/korg/rw/tmp`; `/proc/<pid>/exe` reports the latter path.

### Diagnostic logger compatibility correction

The first candidate created an empty close-log file on a deliberately rejected
second MIDI connection. A separate no-MIDI probe reproduced `fstat=-1,
errno=EINVAL` with the release libc on this 2.6.32 target; the same file's
`write()` succeeded. The logger was safely skipping the failed stat check.
The i386 logger now uses the native `SYS_fstat64` syscall with `struct stat64`
instead of libc's newer-kernel emulation. The integration mock forces both
libc stat functions to fail with EINVAL; file-close diagnostics still pass.
All eight regression files pass, including rotation and log-error isolation.
This fixes the new diagnostic logger only, not MIDI truncation or drain timing.

Rebuilt and activated `20261202-3.1.7-midi-diag2`:

| Artifact | SHA256 |
| --- | --- |
| screenremote-diag2 | `3587ea7d9fe46a3a64d1faed8effcd65f10ef672539568ea0f1c943008524576` |
| midi_tcp-diag2 | `d745d0658288d7888b3bdad51fa0d88c86f69f795cc7434d20c2b465e0bfd2de` |
| midi_bridge.ko (unchanged from diag1) | `4f2fa2f5e2702f4cb2d9bdac228834b954161aead80a3409e28af8e2d3064298` |

Target close-log entries are now confirmed readable: `reject_occupied` for
the admission probe and one `recv_eof` during initial GUI reconnection before
the soak. No client close occurred during any bank test.

### Read-only GUI A/B results

Requests went through control MIDI_SEND while the GUI retained the sole
external MIDI connection. No second MIDI receiver or USB was used.

| Batch | Sampling | Dumps | Result |
| --- | --- | --- | --- |
| Combi 01:42 baseline | off | 20 | all passed |
| Combi 01:42 | on | 20 | all passed |
| Program 00:40 | on | 10 | all passed |
| Combi 01:42 extended | on | 60 | all passed |

110/110 dumps contained all 128 indices, no duplicate/broken/unterminated
SysEx, matched unchanged before/after native digests and client parser replay.
No observed capture gaps, TCP retransmissions, out-of-order traffic, or closes.
Independent pcap analysis likewise found no MIDI TCP FIN/RST/retransmission/
out-of-order event. The 139 MB pcap is readable (187k packets, 826.854 s).

Sampled dump tap[3], cap=1024, readerIdx=1:

- samples=96720; full=96459 (99.73%); over=0.
- peak=1024; native_peak=1024; native_full=12.
- tap_worst=96702; native_worst=0; tied=18; diag_invalid=0.
- module overflow=0. Other queue traffic was tiny; shared tap[0] peak=10.

Our tap is the sampled slowest reader almost throughout these transfers.
Queue saturation is demonstrably common during *successful* dumps, so a full
sample is NOT evidence that OA rejected a write, and does not establish the
earlier truncation's exact cause. Baseline Combi median 558.55 kB/s versus
sampling-on 558.3 kB/s (extended 559.4); this is not proof of no timing effect.
The rare original truncation and the earlier server-side disconnect did not
reproduce. Do not mark either original issue fixed or add a faster polling
policy on this evidence alone. Writer-side loss accounting would be needed
to attribute an actual rejected write; intercepting OA remains a separate
safety-gated experiment.

### End state and evidence

Diagnostic daemon remains running from
`/tmp/screenremote-midi-diag-d423bd35/screenremote-diag2` (PID5074), helper
PID5104. GUI PID17980 remains connected to all three ports; MIDI local
port21632. These PIDs/ports are boot-specific. `STATE` reports BOOT=0,
`/tmp/stgStatus`=0, NIC counters show no errors/drops.

Sampling was explicitly disabled (`tap_diag=0`) after the test; counters
remain readable and file close-reason logging remains enabled. The installed
boot executable retains its original hash
`ef20cb5c47bd4c23865ae96e8e878eaed4b9c207183a9d2c4bf46771fcf042e7`.
Runtime extraction did replace `/korg/rw/screenremote/midi_tcp` and
`midi_bridge.ko` with the diagnostic versions; original backups exist in the
staging folder and session `files\midi-diag1`. No installed boot executable
or startup configuration was changed. A subsequent boot uses the installed
original daemon and re-extracts its embedded components.

Session evidence:

- `files\midi-diag2\gui-diag-ab.pcapng`, `results-summary.json`,
  `hardware-postflight.txt`, final binaries.
- `gui_ctrl_stress_104321_01_42.json` (baseline20),
  `gui_ctrl_stress_104548_01_42.json` (sampled20),
  `gui_ctrl_stress_104812_00_40.json` (Program10),
  `gui_ctrl_stress_104931_01_42.json` (extended60).
- `diag_file_probe.c` reproduces the old-kernel libc stat failure without
  MIDI; its temporary data file was removed by the probe.

All bounded capture helpers were stopped after use. No commit was made.
Faster queue draining and client digest/retry fallback remain intentionally
unimplemented until the diagnostic phase supplies stronger causal evidence.
