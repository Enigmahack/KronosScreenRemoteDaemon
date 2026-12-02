# Offline capture-validity prototype

The currently loaded hardware module is an older, disarmed load-test build.
This source is not deployed or qualified for interception. Do not arm the
loaded module or redirect OA imports based on these tests.

The revised module permits one capture per module load:

1. Start from `state=0`, with empty rings and zero counters. Writing `1` to the
   stats entry changes it to `state=1`; later starts are rejected.
2. Continuously drain both proc streams into separate raw files. An empty read
   is temporary, not end-of-capture. Preserve every byte in order; reader or
   storage errors invalidate the capture. A capture collector has not yet been
   implemented or qualified.
3. Writing `0` changes the state to `2` and waits, without blocking producers,
   for admitted copy operations to finish. A timeout leaves state `2`; retry
   the stop, and do not treat the recording as final until it reaches `3`.
4. Drain both rings completely after stop, then save the complete stats entry
   alongside the two files. No further capture is permitted in that load.
   Record file-write failures and retain raw data even when invalid.
5. On the analysis host, run:

   ```text
   python mbo_decode.py regular.bin realtime.bin --stats stats.txt
   python mbo_decode.py regular.bin realtime.bin --stats stats.txt --port 0 --tcp tcp.bin
   ```

   Choose the actual destination port; `0` is an example, not a routing claim.
   A TCP comparison checks ordered, complete SysEx objects for that port, not
   all MIDI messages or USB delivery. Collect TCP over the same bounded window.

The validator rejects unfinished/nonquiescent sessions, nonempty rings, any
drop, overlap, truncation or counter wrap, mismatched record totals, malformed
records, invalid sequences, an empty regular capture and incomplete SysEx
framing. Capture validity only means that this observer's output was recorded
without known loss; it cannot detect upstream loss, guarantee USB delivery or
prove that a matching TCP dump contains all expected source objects. Include an
independently established expected object count/digest where available.

Run `make -f Makefile.module test` on the build VM. Tests mock driver and kernel
interfaces and cannot establish target memory ordering, RTAI timing, boot
integrity, or safe module lifetime. The target module build requires the Korg
kernel tree described in `Makefile.module`.

## Boot guard prototype

`mbo_boot_guard.c` is not installed into the boot path. A future integration
must call it **before OA starts**, after the persistent filesystem is mounted,
and must retain the stock firmware and a separately verified recovery path.
Stock OA cannot be intercepted by loading this observer after OA has started.

The guard takes a persistent mountpoint, its expected block device, a
root-owned state-directory name directly beneath the mountpoint, a stock loader
and an experimental loader. The state directory must contain a pre-created,
root-owned regular `guard_lock` file. The guard checks the device and directory,
takes a nonblocking lock, requires a regular `request` file, creates
`in_progress` exclusively, and fsyncs both the marker and directory before
invoking the experimental loader. Any existing marker or state/filesystem
validation failure selects the stock loader. Lock contention or lock errors
return failure without invoking either loader. If the experimental loader has
started and then fails, the guard does not attempt to start stock OA in the
same boot.

The marker remains after successful module loading and throughout the test:
clearing it immediately after `insmod` would miss a later crash. On the next
boot its presence selects stock, even after an apparently successful run.
Explicit `disarm` removes and syncs `request` before removing and syncing the
marker. Do not remove the marker first. A marker cannot protect against a
failure before the guard runs, an unbootable guard or boot script, hardware
storage that does not honor flushes, or loss of the stock loader.
The lock serializes marker creation and disarm, but ends when the selected
loader starts. Integration must guarantee exactly one boot invocation; invoking
the guard again in the same boot could try to start stock OA while the
experimental OA is already running.

The standalone guard was tested with mock loaders on the development Kronos;
no boot scripts or firmware were changed. Those tests are not a power-loss test
or proof that a modified OA passes integrity checks. The experimental loader,
continuous capture collector, actual integration and recovery fallback remain
unimplemented or unverified.

For a target-compatible prototype, build with the build VM's
`/home/build/devroot/musl-i386/bin/musl-gcc -static`; its host glibc static
build requires a newer kernel and is unsuitable for the Kronos.
