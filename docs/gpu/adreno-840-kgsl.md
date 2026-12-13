# Adreno 840 on KGSL

The Xiaomi 25098PN5AC (SM8850, Android 17, OS4.0.8.0.XBLCNXM) uses the bundled Turnip
profile when the APK contains the patched ICD. The build records this capability under
`assets/gpu-profiles/a840`. The app requests the profile and Mesa checks the GPU name
from its device table. Both firmware and package changes invalidate the cached driver choice.

## Display layout

The standalone ICD selected Mesa's fallback gralloc. For the 1170 × 2532 display buffer
it returned a pixel stride of 1216 and `DRM_FORMAT_MOD_INVALID`. The original default
tiled layout produced horizontal stripes, including with UBWC disabled. The display
reader requests CPU-read usage on its RGBA queue, and Turnip respects the linear pitch
when that usage is present and the native buffer has no explicit modifier. On the phone
this changed the usage from `0xb00` to `0xb03` and produced a legible Home Screen and
Settings list. SurfaceFlinger receives the same hardware buffer and acquire fence.
Eligible private render targets keep UBWC.

## Completion waits

The Metal completion thread waits for any of several Vulkan timeline values, including
one that can be signaled from the CPU. Turnip on KGSL implements timelines with binary
points. Without a multi-wait callback Mesa repeatedly probes each timeline with zero
timeout. Waiting for the first GPU fence alone would stall when a different timeline
was signaled first.

The profile polls exported KGSL sync files and a private eventfd. A waiter registers
future values under each timeline's mutex. Installing a GPU point or signaling a host
value wakes each eligible waiter so it can recheck the values and acquire newly available
fences. Absolute deadlines survive interruptions. Zero-time queries return immediately
when the requested point has not been submitted.

Two 12-second scripted Home Screen gestures were traced with Perfetto. The usable
scheduler windows were 11.77 s before and 15.95 s after the change. Normalized to each
window, the main completion thread went from 25,115 to 429 runs per second and from
32.53% to 2.93% of one CPU. In separate 120-second Home Screen runs its wait change
took the 99th-percentile displayed interval from 33.24 to 24.94 ms. Average throughput
was 105.69 and 104.62 FPS respectively.

Forcing the translator onto input attachments for this device was also tried. The
60-second Home Screen run fell to 68.06 FPS. The shipped profile retains the attachment
feedback loop extension. A 120-second vertical drag in Settings on the build with the timeline wait change
averaged 113.86 FPS with a 16.63 ms 99th percentile. The display figures count actual
present timestamps from the iDroid SurfaceFlinger layer within the finger-down interval.


On the same APK with diagnostic logging disabled, the system driver averaged
94.50 FPS on the two-minute Home Screen gesture (P99 72.05 ms), and the
A840 profile averaged 104.62 FPS (P99 24.94 ms). Battery temperature was
37.6–38.4 °C in the system run and 34.2–36.0 °C in the custom run.

## Changes since the phone measurement

In the recorded Turnip trace, 36,225 render passes accounted for 6,006 ms. The
driver attributed 99.9% of their aggregate time to passes forced to system memory
because attachment feedback might involve a sampled texture. The six-draw
1170 × 2532 pass alone accounted for 29.7% and averaged 1.03 ms per occurrence.

Turnip sends small submit dependency lists directly to KGSL. It keeps the newest
timestamp of each GPU context and preserves fence ownership until the ioctl returns.
Signal-only submissions still build an owned dependency. Dynamic rendering with
attachment-only layouts can use GMEM when the pipeline permits it. The Metal
translator sets attachment feedback per draw on devices that expose dynamic
feedback state. Ambiguous aliasing and indirect accesses take the conservative path.

The translator also reuses physical image capability answers for identical queries and
tracks allocation-pool changes so that taking a subrange of a live block need not
schedule the block maker. A 12-second phone trace had 17,866 physical image queries.
In nine alternating release-build runs on a reference Vulkan device, the median
caller time went from 88 to 43 ns per query and from 957 to 266 ns per shared 4 KiB
take/release pair. Seven separate runs with 7,680 pairs inside an already live block
had a median of 3,333 block-maker schedules on the previous code and zero on the new code.

ikernel indexes timers by deadline and read/write/socket registrations by file
descriptor. With 8,192 unrelated registrations, the five-run median time to close a
descriptor in the Android arm64 test binary under QEMU fell from 30.71 to 0.70 µs.
The new input stream preserves contact timestamps and order across packet boundaries.
The display bridge reuses held-buffer slots, wakes the thread waiting for the matching
draw, and keeps Android buffer and release fences through the handoff.

The Metal runtime suite ran in independent processes on a reference Lavapipe build
from the pinned Mesa tree with Khronos validation 1.4.363 available. Of 1,128
entries, 1,122 passed and five were marked ignored. The remaining source-policy
test reports the same ten driver-identity and diagnostic
environment checks as the previous revision. A separate reference build wired the
KGSL timeline wait callback into the device. It completed 100 runs of concurrent
signals, counter queries, interrupted waits, and sync-file import/export with a
transfer readback. An arm64 executable exercised Turnip's dependency packing on
one million randomized lists including repeated contexts and timestamp rollover.
The ikernel timer-queue stress test ran under AddressSanitizer and
UndefinedBehaviorSanitizer for 7,200 seconds. All 91,579 consecutive seeds matched
the ordered-set reference over 22,894,750,000 randomized operations.

## Where the Home Screen waited

A 12-second Home Screen trace on the earlier Turnip build contained 912 consecutive
window submit intervals. In all 198 intervals longer than 12.5 ms, the longest stage
was between returning from the previous Vulkan present and entering the next acquire.
In those gaps the window thread spent 5,801 ms asleep, 13.5 ms runnable and 10.6 ms
running. Perfetto reported one discarded chunk, eight skipped scheduling switches
and five skipped wakeups. These times describe the CPU window thread; a sleeping
thread can be waiting on upstream GPU work as well as a new swap.

| Window stage | Median (ms) | P99 (ms) |
| --- | ---: | ---: |
| Previous present return to acquire entry | 8.103 | 98.523 |
| Acquire call | 0.034 | 0.102 |
| Acquire return to present entry | 0.273 | 1.167 |
| Present call | 0.165 | 1.235 |

In the same 198 intervals the window had a recorded scheduler wake before acquire.
For 158, the uninterrupted chain ran from `kgsl-events` through the Metal completion
thread, the reims runtime, two host threads and two graphics workers. The time from
that KGSL wake to acquire was 0.625 ms median and 2.903 ms P99 on those 158 intervals.
The trace does not identify what delayed the original completion. To reproduce the
walk, add `--wake-chain` to the trace reader. It matches waker thread-state IDs and
stops at missing records, interrupt context, or the preceding frame.

Over the pre-acquire portion of those 198 intervals, the busiest backboardd thread
ran for 1,259 ms and was runnable for another 209 ms. Its median CPU time there
was 5.49 ms, compared with 3.51 ms in the other 714 intervals. It accumulated
over 8.33 ms of CPU time in 43 of the long intervals. The corresponding SpringBoard
thread exceeded 8.33 ms in 47. Threads can overlap. The trace has no guest call
stacks for assigning those times to individual ikernel or iOS functions.

In a separate GPU command trace, 948 single-draw 1170 × 2532 passes on an
uncompressed RGBA8 target took 1,053 ms in aggregate. The driver measured 497 ms
of generic clears within those passes. The trace records neither the source encoder
nor the following draw's pixel coverage, both needed to decide whether a clear can
be elided.

The window sink now supplies the clipped rectangle of its opaque conversion shaders
to the Metal translator. A full draw on a single direct colour attachment can then
discard its previous contents. For a partial draw covering at least half the target,
the translator clears only the exposed borders. A smaller draw retains the hardware
load-op clear. Ordinary guest encoders keep the tile initialization a shader can read
before its first write.

On reference Vulkan, a 1170 × 2532 window was rendered from a 10-bit surface
with plain, table and matrix conversion, and from a scanout with matrix conversion.
Each ran with two previous framebuffer colours. The previous build issued 16
full-target clears. The candidate issued none. Eight draws filled the window and
the other eight cleared a 2 × 2532 border at x = 1168. Full-frame readbacks for
all eight source/layout combinations matched the previous build byte for byte on
both dynamic rendering and render pass objects. A separate first-read test checks
that an ordinary Metal DontCare pass reusing a blue target still reads zero. The
archived phone trace does not attribute its 497 ms of clears to these sink draws.

The scanout colour shader also used to allocate a GPU parameter buffer every
frame for its origin, row stride and first pixel. It now reuses the buffer while
those four words match. A new binding leaves earlier commands' buffers intact.
Across five alternating reference runs per version, the two window layouts each
drew 360 warm frames with three rotating drawables. Parameter allocations fell
from 720 to zero across the two layouts. The median time to record the draw,
excluding submit and completion, went from 311 to 307 µs at full width and from
364 to 274 µs with the two-column border (median of the five run medians).
These times were measured on the Linux host. Of 30 isolated window-sink tests,
29 passed on both builds. The remaining colour-table comparison differed by
one blue-channel level on the reference driver in both builds.

In a separate two-minute Home gesture with ikernel frame logging enabled, SurfaceFlinger
recorded 105.69 FPS. The log covered 13,245 intervals between completed swaps. For
146 of the 147 intervals over 25 ms, waiting for the next SwapEnd took longer than
the work remaining once the swap was available. The longest interval was 126 ms, with
111 ms before the next swap and 15 ms after. Across 118 input log groups, the
longest recorded gap between arriving move samples was 13.4 ms.

The compositor also depends on Mach messages reaching its workloop. For a
receiving Mach-port knote, ikernel now selects a message, dequeues it and checks
the remaining set members under one IPC lock. It writes the message and requested
trailer directly to their final address in the kevent buffer. Each subsequent
message consumes the remaining space, including when filling the buffer forwards.
XNU describes the buffer direction and returned lengths in its
[Mach-port filter](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/ipc/ipc_pset.c).

In an Android arm64 QEMU benchmark using the real kevent entry point, the ready
sender was the last member in sets of 1, 64 and 512 ports. Each version ran seven
times, draining 1,280 queued messages per combination of set size and message size.
The median time per call fell 27–41% across the nine cases. At 4 KiB the medians
were 8.44 to 6.16 µs for a single member and 11.26 to 7.19 µs for 512 members.
The device trace contains scheduling events without sampled guest call stacks;
the share of on-device frame time attributable to this path remains unmeasured.

Mach port sets now index their nonempty member queues under the shared IPC lock.
Sets of up to 64 members store the ready slots in one word. Larger sets also
summarize nonempty words and groups. The lowest ready slot preserves the existing
receive order when several members have messages. Draining a shared member via
one set also clears its ready bit in every other set.

Seven alternating Android arm64 runs under QEMU measured sending and receiving
a 24-byte message with the sole active port at the end of the set. Median time
per message was 4.97 µs on both builds for one member, 5.66 to 4.74 µs for 512,
and 12.50 to 4.68 µs for 4,097. When all 4,097 ports were queued and then drained,
the median went from 8.42 to 4.41 µs per message. In a separate seven-run test
through the kevent entry point, delivering a 4 KiB message took 6.29 to 6.24 µs
for one member, 7.30 to 6.25 µs for 512, and 14.07 to 6.28 µs for 4,097.
Sixteen differential runs over
1.28 million operations matched the previous implementation's results for
selection, message contents, return codes and readiness after membership changes.

The GPU host used to hold the display mutex across a shared-event import reply. A
ready event for another frame could wait for that unrelated reply. The host now
initializes the listen queue once, serializes imports of the same port, and allows
imports of different ports to overlap. Each timeline wakes its own waiters. A late
IRQ stays associated with its object, and unname drains an admitted control write
before destruction.

In a controlled Android arm64 host test under QEMU, the device withheld one
import reply for 16.67 ms. Reading a previously ready event of another port took
16.858 ms median on the original code and 0.008 ms on the candidate, across 99
reads per version. This measures the contention cost under the injected delay.
The GPU host's ring test also completed 100 runs covering out-of-order replies,
early IRQs, a refused import and its retry, and unname during import.

After preparing the GPU sources, build the standalone ring test with the Android
NDK's arm64 C++ compiler. It runs on Android or with QEMU user-mode on Linux.

```sh
RVG=work/src/reims-vgpu
"$CXX_aarch64_linux_android" -std=c++17 -O2 -pthread -static -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -I"$RVG/crates/reims-vgpu-c/include" -I"$RVG/crates/reims-vgpu-graphics/include" \
    -I"$RVG/guest/kext/src" -Ikernel gpu/tests/display-import.cpp -o build/host/display-import
qemu-aarch64-static build/host/display-import
```

### Control-ring backpressure

A display submitter formerly held the window copy mutex while waiting for space
on the control ring. A copy notice and generic completion records could both block
the IRQ thread behind it. Submissions now serialize separately. The host registers
the copy and sequence before publishing the producer index, then routes replies by
sequence. A delayed refusal can only clear the block for its own sequence.

The Android arm64 regression in `gpu/tests/present-completion.cpp` fills the submit
ring and drives the production IRQ thread. It completed 101 runs with a pending
window copy, an unrelated reply, and late and refused presents. In a separate A/B
under QEMU, each version held the next submission for 16.67 ms. Median time from
injecting the copy and completion records to the ordinary caller returning fell
from 19.466 to 2.988 ms across 101 alternating samples per version. P99 went
from 19.877 to 3.737 ms. These timings describe the injected ring stall.

### Retiring IOSurface writes

The two-minute instrumented Home log contained 13,232 surface retirement calls.
The host used to scan every live surface for each call while holding the surface
mutex. Each queue now tracks its pending surfaces and reuses its list across
frames. A CPU download removes only the writes in its snapshot. Surfaces can be
destroyed and their IDs reused while other queues still have pending writes.

On Android arm64 under QEMU, nine alternating runs timed 4,096 pairs of write
registration and retirement through the host method dispatcher. With one write
pending at a time, the median pair took 16.72 µs before and 16.10 µs after among
32 live surfaces. Among 2,048 it took 36.14 and 18.93 µs. A separate dense test
kept two writes per surface pending at once. At 1,024 surfaces and eight queues
its time per surface went from 16.20 to 15.98 µs. With one queue it went from
15.77 to 15.92 µs. These figures include write registration and retirement.

`gpu/tests/surface-writes.cpp` checks the index against the previous scan with
duplicate and out-of-order writes, surface ID reuse, unrelated queues, and writes
arriving during a CPU download. It builds with the same flags as the import test.

### Contention between host calls and the completion thread

The archived Home Screen diagnostic log counted 38,872 completion waits and
24,418 batch submissions from backboardd. Every method used to acquire the
host-wide mutex on entry and return to count calls in flight. The interrupt
thread also needs that mutex to deliver control replies and inspect queues.
Admission and the in-flight count now share one atomic word per client.
Disconnect closes admission and waits for already admitted calls to drain.

An Android arm64 QEMU benchmark compared the host dispatcher against `8f12fd2`.
With the host mutex free, a write registration followed by retirement took
15.86 µs before and 5.50 µs after (60,000 pairs per run, medians of eleven
alternating runs). With a separate thread holding the host mutex for a
requested 8.33 ms, a pair took 8.45 ms before and 9.85 µs after (41 samples
per run, medians of the run medians). The injected hold models contention;
the phone capture did not measure how long this mutex was held.

### Submitting a batch to the control ring

The host validates each record before it publishes any part of a batch. If a run
fits in the contiguous free space, the producer now reads the consumer index once,
stamps sequence numbers in the connection's receive buffer and copies the run
into the ring in one operation. A run that reaches the ring boundary or catches
the consumer still publishes individual records and wrap padding. A tracked
queue's destruction splits a run at its original position.

The table gives microseconds per SubmitBatch call for 32-byte BUFFER_ESCAPED
records, with a simulated consumer acknowledging each batch. Both binaries were
built at -O2 using the Android NDK. Each number is the median of eleven alternating
runs, with 16,000 measured calls per batch size after two warm-up passes. The
comparison starts at `42ecef8`. The final two columns run directly on the x86-64
development machine. Neither workload executes the commands on a GPU.

| Records per call | arm64/QEMU before | arm64/QEMU after | Native x86-64 before | Native x86-64 after |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 3.491 | 3.457 | 0.0412 | 0.0426 |
| 4 | 5.548 | 3.486 | 0.0478 | 0.0455 |
| 16 | 13.754 | 3.638 | 0.1041 | 0.0690 |
| 64 | 46.395 | 4.216 | 0.3237 | 0.2124 |
| 128 | 89.789 | 4.961 | 0.6178 | 0.4157 |

Build `gpu/tests/submit-batch.cpp` with the display-import test's flags above.
It verifies record contents and sequence numbers, ring and counter wraparound,
a partial publication while the consumer stalls, and a tracked queue destroy
between two ordinary records. An invalid trailing record must leave the queue
and ring untouched. Run the binary with `--bench` for the timing workload.

### Synchronous Mach replies to the compositor

The archived Home log contains 101,142 accelerator methods from backboardd.
Each GPU method uses the IOKit Mach interface. For a synchronous call on an
empty private reply port, ikernel can now copy a simple MIG reply directly
from the service buffer into the caller's buffer. It checks the receive right,
sequence number and context under the IPC lock. Port sets, competing receivers,
readiness hooks, complex replies and short receives use the ordinary queue.
Queued kernel replies also avoid looking up the guest's audit identity.

In a controlled Android arm64 test under QEMU, four calling threads each made
4,096 synchronous requests through the Mach dispatcher for a 52-byte reply.
Across nine alternating runs against `e665e4c`, the median per-call latency
fell from 22.47 to 3.92 µs and P99 from 151.55 to 6.13 µs. With each reply
port in a set, forcing queued delivery, P99 went from 154.55 to 121.06 µs.
With four separate processes sharing the arena and a 4 KiB reply on every
eighth call, P99 went from 152.16 to 6.20 µs. The fixture uses a stand-in
MIG service and the production IPC, allocator and audit lookup.

`tests/host/msgtest.cpp` compares all eight trailer formats with queued replies
and checks FIFO order, port sets, descriptor transfer and audit identities.
The guest benchmark times 20,000 `host_info` calls through the firmware's Mach
client on the native arm64 CI runner.

## Touch and IOSurface contention

The Android phone panel previously queried the GPU layer's frame count on every
touch to decide whether a watch face could be tilted. It also acquired the
canvas lock for each pointer sample's coordinates and to check the boot splash.
The phone now takes one snapshot of the panel bounds per motion event. The
watch still checks the frame count, which the display bridge publishes atomically.
The active splash continues to process touch under the canvas lock.

A desktop JVM fixture ran the panel's touch handler and outgoing stream while a
renderer held the canvas lock for a requested 16.67 ms. It checked both fingers'
historical and current coordinates, phases and timestamps on the wire. Across 150
two-finger MOVE events per version, median handler time fell from 17.725 to
0.020 ms and P99 from 21.386 to 0.342 ms. The timings end at queuing for the writer.

In ikernel, each process looks up its mapped IOSurfaces by ID. Creating or
releasing the last mapping leaves the index accessible to work on other IDs.
Concurrent callers for the same ID share the result of a successful first map.
Fork waits for mapping changes to finish before taking its copy of the index.
The arm64 host regression uses surfaces created in a second process and checks
an allocation failure followed by a retry, concurrent holds, last-reference
release, and a fork requested during a first mapping.

An Android arm64 benchmark under QEMU paused one allocation for a requested
16.67 ms and timed an operation on a different surface. Each row has 69 samples
per version. The fixture uses a shared file for the GPU memory and Linux mmap.

| Concurrent operation | Previous median | Candidate median |
| --- | ---: | ---: |
| Retain, look up and release a mapped surface | 16.967 ms | 0.011 ms |
| First map of a different surface | 16.973 ms | 0.049 ms |

Without an imposed stall, each run performed 32,768 retain/lookup/release cycles
on pseudorandom live IDs. Across seven alternating runs, the median time per
cycle with 1,024 surfaces fell from 10.881 to 7.944 µs. With one surface it
was 7.885 and 7.947 µs. The prior phone capture did not record map counts
or time spent contending for this lock.

## Cost of rearming Mach timers

The per-process timer worker keeps a heap of armed ports. Rearming a port wakes
the worker only when its current wait would miss the new deadline. The shared
IPC lock arbitrates expiration, cancellation and receive-right handoff.

An Android arm64 benchmark under QEMU set up 1, 256 or 4,096 timers with a
deadline five minutes ahead. It then rearmed the timers round-robin 16,000
times, varying the deadline by up to three ticks. The table gives the median
across seven alternating runs against upstream `bb5e85d`. Process CPU time
includes the caller and the worker.

| Armed timers | Upstream time/call | Candidate time/call | Upstream CPU/call | Candidate CPU/call |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 1.03 µs | 0.79 µs | 2.02 µs | 0.79 µs |
| 256 | 2.14 µs | 0.78 µs | 4.17 µs | 0.78 µs |
| 4,096 | 10.87 µs | 0.81 µs | 12.05 µs | 0.81 µs |

## SpringBoard stalls on the packaged driver

Two-minute continuous drags used the panel's actual present timestamps. The
first Home Screen contained Weather and Calendar widgets. Both builds used
the same phone and guest resolution. Battery temperatures differed between runs.

| Package and scene | FPS | P99 interval | Battery temperature (C) |
| --- | ---: | ---: | ---: |
| Previously installed package, first Home Screen | 90.52 | 66.58 ms | 36-37 |
| Live VM region lookup and bounded timeline waits, first Home Screen | 94.88 | 74.85 ms | 38.8-39.5 |
| Same candidate, Settings | 110.14 | 16.64 ms | 38.6-39.3 |

The candidate's Home Screen had 86 intervals longer than 100 ms. Its slowest
full second contained 76 presents. In a separate diagnostic run, all 1,917
MOVE events reached the guest HID queue, with a mean age of 1.56 ms and a
maximum of 5.88 ms. Of a 125 ms present gap, 108 ms elapsed before the guest
submitted the next picture.

A second capture sampled SpringBoard CPU cycles and aligned main-thread stacks
with displayed intervals. ImageIO appeared in 752 of 1,431 main-thread samples
inside the selected stalls and 153 of 5,953 outside them. The stacks include
icon and widget visibility changes, QuartzCore layer copying and synchronous
PNG inflation. A diagnostic run allowing compressed CG images still produced
84 gaps longer than 100 ms. The candidate retains the normal compression setting.

The profile also exposed VM region queries parsing earlier mappings. The guest
kernel now shares one live mapping reader between Mach region queries and
memory objects. On this phone the app UID receives EACCES for PROCMAP_QUERY,
so it uses the text fallback. In a controlled workload with 6,144 mapped pages,
the median lookup time fell from 2.70 to 1.36 ms. All 1,980 result comparisons
and all 26 on-device memobj checks passed. This workload measures lookup cost
separately from frame pacing.

The emulated timeline waiter stops examining points once it can answer the
requested value. In a controlled blocking-ready case this reduced underlying
queries from five to two. The on-device Vulkan timeline regression passed ten
consecutive runs with the packaged Turnip driver.

### Repeated widget images and page transitions

SpringBoard rereads keyed archives when Home Screen pages change visibility.
An optional guest-side cache lets the normal secure decoder construct the layer
and reuses its static CGImage when the complete PNG, image format and mask
polarity match a previous decode. Live layers keep their images across eviction.
The cache holds up to 12 images and 24 MiB of estimated image and encoded data.
It clears its entries on a memory warning or before protected data locks.
Set `--guest-env IDROID_WIDGET_IMAGE_CACHE=1` for the guest to enable it.

In an isolated guest, drawing both images from a Maps widget archive took
8.07 ms without reuse and 1.92 ms with reuse (median of six warm-run medians
per setting). The pixel buffers compared equal. A separate 8-second Home
Screen drag counted 42 calls to the cache on the SpringBoard main thread and
42 hits. These images were stencils. An earlier RGB-only build had zero hits
in 178 calls. The included regression generates its own layer archives and
checks changed pixels, mask polarity, palette transparency, eviction and
live images under memory pressure.

On the same APK with and without the cache, two-minute first-page drags
produced the following actual display intervals. The P99 was essentially
unchanged. The slower tail varied between runs.

| Cache | Actual FPS | P99 | Longest interval | Intervals over 100 ms | Battery °C |
| --- | ---: | ---: | ---: | ---: | ---: |
| Enabled | 101.46 | 24.94 ms | 124.71 ms | 2 | 37.0–38.1 |
| Disabled | 101.29 | 24.95 ms | 199.55 ms | 4 | 38.2–39.0 |
| Enabled again | 101.72 | 24.95 ms | 133.05 ms | 1 | 38.5–39.3 |

With reuse enabled, the second page of icons averaged 106.13 FPS over two
minutes (P99 41.58 ms, maximum 66.53 ms). Settings averaged 112.84 FPS over
two minutes of vertical scrolling (P99 16.64 ms, maximum 33.27 ms). The
median ready-to-present delay was 13.45 ms on the first page, 13.40 ms on
the second page and 13.59 ms in Settings.

All 12,207 adjacent pairs on the repeated first-page run had buffer-ready
timestamps. All 86 displayed intervals over 45 ms also had more than 45 ms
between their buffers becoming ready. Across the longest displayed interval
(133.05 ms), the ready timestamps were 133.83 ms apart and the respective
buffers waited 10.99 and 10.21 ms to appear. The icon page had 63 such
displayed intervals and all 63 also exceeded 45 ms between ready buffers.

```sh
mkdir -p build/guest
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -Os -fno-objc-arc \
    -framework Foundation -framework QuartzCore -framework ImageIO -framework CoreGraphics \
    -framework CoreFoundation gpu/tests/widget-image-cache.m -o build/guest/widget-image-cache
codesign -f -s - build/guest/widget-image-cache
IDROID_TARGET=app scripts/run.sh /usr/local/bin/widget-image-cache
```

Three 24-second Home Screen runs in one process moved 56% of the screen width
in each direction in 700 ms. At 15% inset the finger first travels 15% of
the width, then oscillates at the same speed and distance. The page never
returns to its touch-down position during those oscillations.

| Inset | Actual FPS | P99 | Longest interval | Intervals over 45 ms |
| ---: | ---: | ---: | ---: | ---: |
| 0% | 102.61 | 24.94 ms | 108.09 ms | 18 |
| 15% | 108.22 | 16.63 ms | 24.94 ms | 0 |
| 0% | 103.61 | 24.94 ms | 91.46 ms | 18 |

Battery temperature stayed between 37.6 and 38.2 °C across the three runs.
The long intervals recurred at the return to the page boundary. A separate
SpringBoard main-thread profile during intervals over 45 ms showed page
appearance transitions, icon-cell visibility changes and Chrono presentation
updates. The inset run still missed refreshes between page boundaries.

Three 32-second first-page runs in one SpringBoard process tested Android
surface transaction backpressure. Each run used the same widget cache and
gesture. Enabling backpressure increased throughput and increased the
delay after the buffer was ready. The installed build retains the default
queue behavior.

| Backpressure | Actual FPS | P99 display interval | Median ready to present | P95 ready to present |
| --- | ---: | ---: | ---: | ---: |
| Default | 102.87 | 33.27 ms | 13.63 ms | 17.27 ms |
| Enabled | 107.12 | 24.95 ms | 15.53 ms | 22.40 ms |
| Default again | 102.06 | 24.95 ms | 13.41 ms | 17.18 ms |

In an earlier 16-second Home Screen trace, SurfaceFlinger applied 1,699
panel buffer updates during the contact. It applied one update in each of
1,494 commits, two in each of 101 commits and three in one commit. That
puts 103 additional updates into commits already updating the same layer.
The panel's display history recorded 1,594 distinct presents over the contact.
The commit and present counts use the same time window at different stages.

### Ten minutes on the first Home Screen

With the cache enabled, one uninterrupted 600.01-second horizontal drag
delivered 71,997 MOVE injections and 59,097 actual panel presents. The
SurfaceFlinger histories overlapped throughout the gesture. Battery
temperature rose from 37.9 to 42.0 °C.

| Window | Actual FPS | P99 interval | Longest interval | Intervals over 100 ms | Fewest presents in a full second |
| --- | ---: | ---: | ---: | ---: | ---: |
| First 120 seconds | 101.02 | 24.95 ms | 124.73 ms | 7 | 83 |
| Last 120 seconds | 95.91 | 41.59 ms | 149.73 ms | 86 | 76 |
| Entire gesture | 98.49 | 24.95 ms | 149.73 ms | 201 | 76 |

All 201 intervals over 100 ms also exceeded 100 ms between the two
buffers becoming ready. The median ready interval for these pairs was
123.86 ms. The longest displayed interval had a ready interval of 144.25 ms.

An independent 16-second trace immediately afterwards had 11 intervals
over 100 ms, totaling 1,389.04 ms. In these intervals the reconstructed
SpringBoard main-thread schedule spent 1,370.63 ms running, 6.56 ms runnable
and 11.84 ms asleep. Perfetto reported four discarded chunks, eight
skipped scheduler switches and three skipped wakeups in the whole trace.
Together with the page-boundary experiment and main-thread stacks above,
this localizes the recurring long stalls to synchronous Home Screen work
during page transitions. Rendering and display still missed refreshes
between these transitions.

To reproduce the scheduler attribution, pass the panel capture from the same
trace to the window pipeline tool. It intersects the main thread's scheduler
states with actual display intervals over 45 and 100 ms. Uncovered time is
reported separately. The input needs overlapping SurfaceFlinger history and
the trace must contain a single live main thread with the supplied name.

```sh
python3 gpu/perf/window-pipeline.py home.pftrace home.json --main-thread SpringBoard
```

### Widget controller and snapshot controls

A diagnostic SpringBoard run observed 197 requests to keep a recent widget
controller. Its delegate accepted all 197 and the requests named six distinct
controller objects. Another 18-second drag spent 423 ms across 1,387 scene
settings modifications and 139 ms in 49 snapshot-view decodes.

In three 36-second drags, wrapping eligible presentation changes in the
framework's batch-update API produced 100.27 / 100.84 / 99.56 FPS (off / on /
off). The enabled run performed 251 such changes synchronously and read back
the requested mode each time.

A second experiment prepared an independent Core Animation package for the
next request with the same archive bytes. The caller took each prepared
package at most once. In an isolated guest, four real widget archives decoded
on the main and worker threads produced separate layer trees. Each pair
rendered identical, non-uniform 512 × 256 RGBA pixels. Three two-minute
first-page runs in one SpringBoard process measured the following results.

| Preparation | Prepared hits / requests | Foreground factory time | Actual FPS | P99 interval | Max interval |
| --- | ---: | ---: | ---: | ---: | ---: |
| On | 236 / 239 | 7.38 ms | 74.10 | 41.57 ms | 94.24 ms |
| Off | 0 / 332 | 1,041.20 ms | 99.74 | 41.58 ms | 108.11 ms |
| On again | 211 / 214 | 10.32 ms | 98.42 | 24.95 ms | 133.08 ms |

Factory time is cumulative across the measurement. The final enabled run
had 41 intervals above 100 ms. The tested package retains synchronous package
construction and the original scene batch behavior.

### Page visibility during a Home Screen drag

One main-thread call chain accounted for 168 of the 1,088 CPU samples in
displayed intervals over 45 ms. At the end of a page transition SpringBoard
enumerated the icon views, notified a widget controller that its view had
disappeared and updated its presentation mode.

A 24-second guest-side trace counted 14,303 list visibility calls. Only 104
changed the requested state. Calls repeating the existing state spent
2.45 ms in the original setters combined. One of four lists spent 794.3 ms
in 34 state changes, switching from hidden to visible during a transition
and back 17 times. Its transitional state lasted a median of 81.71 ms.
In a separate geometry trace the left-hand list entered that state with
2.67–5.33 points of its 390-point width inside the viewport.

The guest bundle has an optional SpringBoard-only policy for this transition.
Set `--guest-env IDROID_WIDGET_LIST_VISIBILITY=1` to try it. While a finger
tracks a horizontal page, a hidden full-width list may wait to activate
until it exposes more than half of its outer layout margin or 10 points,
whichever comes first. A display link checks pending lists each refresh. A
subsequent hidden request cancels the transition. The timeout is 150 ms
and the hook leaves VoiceOver and Switch Control on the usual path.

A switchable build in one SpringBoard process produced the following
two-minute first-page results. After each switch the test opened the Today
page and compared the widget area with the reference image.

| Edge deferral | FPS | P99 | Maximum | Intervals over 100 ms | Battery °C |
| --- | ---: | ---: | ---: | ---: | ---: |
| Off | 99.65 | 24.95 ms | 133.09 ms | 31 | 39.9–40.4 |
| On | 97.56 | 33.27 ms | 116.43 ms | 1 | 40.8–41.0 |
| Off again | 97.04 | 24.96 ms | 133.09 ms | 81 | 41.0–41.2 |

Of 162 delayed transitions in the enabled run, 56 were canceled and 106
were delivered. The widget-area pixels matched in the first off/on pair.
In a separate 24-second trace, the left-hand list also received 17 requests
to display 28 cells while the list transition was pending. These calls
spent a cumulative 419 ms in the original cell setter. The list itself
exposed only 2.33–7.67 points when entering the transition, inside a
28-point outer layout margin.

The packaged implementation with the image cache and visibility option
enabled sustained 58,815 actual presents in 600.005 seconds on the first
page (98.02 FPS, P99 24.96 ms, maximum 124.79 ms). Six intervals exceeded
100 ms, all after the sixth minute, and each had a buffer-ready gap over
100 ms. The previous ten-minute run with the image cache alone recorded
98.49 FPS and 201 such stalls. The new run's battery temperature rose
from 40.7 to 42.7 °C. SurfaceFlinger retained the complete display history.
The same package's two-minute Settings scroll reached 113.79 FPS, P99
16.64 ms and maximum 24.96 ms.

The same opt-in also coalesces complete cell visibility requests while the
finger exposes only the outer margin. In indexed mode, the list can read
back its last supplied non-nil index sets before the views are constructed.
The bundle snapshots mutable index sets. An unknown request, or a read
whose answer the guest derives from a nil argument, delivers pending work
before invoking the native method. Replacing a request keeps its original
150 ms deadline. All pending pages share one display callback.

In three 48-second runs in one SpringBoard process, coalescing off/on/off
gave 97.49 / 101.09 / 95.08 FPS. The longest intervals were 133.10 /
58.24 / 141.42 ms, with 31 / 0 / 32 intervals over 100 ms. In another
three 24-second runs, enabling indexed readback reduced cell setter
requests from 27,636 to 16,521 and back to 30,066 when disabled again.
The original setters took 1,654 / 770 / 1,682 ms in total. These were
switchable diagnostic builds.

With both changes packaged, the first page displayed 60,277 frames in
600.004 seconds (100.46 FPS) while the fixture injected 71,997 moves. The
slowest full second contained 81 presents. The single interval above
100 ms occurred 218.65 seconds into the drag. It lasted 149.70 ms, and
the two buffers became ready 151.90 ms apart. P99 increased from 24.96
to 41.58 ms versus delaying the list transition alone. Intervals above
45 ms numbered 453 with list deferral alone and 448 with cell coalescing.
Their cumulative duration fell from 37.55 to 27.66 seconds, and intervals
over 75 ms fell from 372 to four. The image-cache-only run had 420
intervals over 75 ms.
P95 was 16.64 ms and P99.9 was 66.55 ms on the latter. The battery
warmed from 39.2 to 42.0 °C. The same SpringBoard process survived the
whole run, with overlapping SurfaceFlinger histories. On the same APK,
the two-minute Settings scroll measured 113.90 FPS, P99 16.63 ms and
maximum 33.26 ms. The two-minute horizontal drag on the icon page
displayed 12,965 frames (108.03 FPS, P99 33.27 ms, maximum 66.55 ms).
All 586 SurfaceFlinger reads that advanced during that gesture reported
an 8.33 ms refresh period.

In three separate taps from the stationary Home Screen, the first recorded
change at the Settings, Clock and Calendar icons came 63.89, 40.56 and
73.12 ms after the fixture began injecting DOWN. The preceding video
samples were at 26.15, 19.28 and 27.53 ms. Settings and Clock showed a
change in the page body at 270.92 and 240.04 ms. Calendar opened its
first-use permission sheet.

The folder view also prefetches icons during its idle callback, which
receives a Mach deadline. In one 24-second control, 22 prefetch calls
individually exceeded 8.33 ms. Reserving the final 1.5 ms of the deadline
while tracking affected 2,459 callbacks in another 24-second run. It
reached 99.50 FPS between controls of 99.63 and 100.67 FPS.

In a separate 36-second off/on/off test, returning no prefetched icon
during the active folder's idle callback skipped 3,833 requests. Total
time inside the original prefetch method was 2,467 / 80 / 2,862 ms.
Displayed FPS was 99.50 / 80.56 / 79.54. The final control still showed
the lower throughput after native prefetch resumed. The Today view
matched the reference, and four fixed drag positions differed by less
than 0.09 out of 255 per channel on average. The packaged build keeps
the original idle deadline and prefetch result.

Back on the packaged build, a separate 16-second Home Screen profile had
15 intervals above 45 ms. Of 756 SpringBoard main-thread CPU samples
inside those intervals, 487 included the visible-cell update and 423
included its cell visibility setter. Only 143 included the folder's idle
prefetch callback. These are inclusive stack counts and can overlap.
The capture recorded 10,579 CPU samples across SpringBoard with zero
samples lost. All 79 advancing panel reads during the gesture reported
an 8.33 ms refresh period.

The standalone guest regression exercises cancellation and delivery when
the list enters the viewport, tracking ends, the timeout expires, or a
pending list is released. It checks mutable index sets, native readback
and reentry while applying requests. Build on a Mac and run against the guest:

```sh
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -Os -fno-objc-arc \
    -framework Foundation -framework CoreGraphics gpu/tests/widget-list-visibility.m \
    -o build/guest/widget-list-visibility
codesign -s - build/guest/widget-list-visibility
IDROID_TARGET=app scripts/run.sh /usr/local/bin/widget-list-visibility
```

### Rebuilding widgets outside the window

A 16-second first-page drag traced native cell visibility requests and
the icon identities configured inside each call. The same 390-point-wide
list requested 30 prefetched grid cells with zero visible cells. The list
was horizontally outside the window. On twelve such requests the setter
configured the same five widget icons, taking 502.7 ms in total and
60.26 ms at its slowest. Each request followed a native mode-2 clear.
These are inclusive setter times in the diagnostic build.

In a separate iOS Simulator fixture, mode 2 with nil arguments returned two
non-nil empty index sets and removed every displayed icon view in all
24 combinations of content state, page position and prior icon population.
The guest bundle learns those answers independently on each real list after
a native clear. While a clear is pending outside the content margin, a
getter can then return its requested state. A later prefetch can supersede
the clear before the guest removes the views. The timeout remains 150 ms.
An unrecognized readback takes the native path.

In three 22-second first-page drags in one SpringBoard process, switching
this readback off/on/off produced the following SurfaceFlinger results.
The enabled run served 324 reads of the pending clear. A newer request
replaced it 14 times before delivery.

| Clear readback | FPS | P99 | Maximum | Intervals over 45 ms |
| --- | ---: | ---: | ---: | ---: |
| Off | 101.82 | 33.26 ms | 49.89 ms | 11 |
| On | 105.09 | 24.95 ms | 41.58 ms | 0 |
| Off again | 102.70 | 33.26 ms | 66.52 ms | 13 |

An independent experiment admitted one more prefetched index per display
callback while the entire list was outside the window. Its off/on/off
runs reached 101.14 / 103.22 / 100.57 FPS, with 12 / 0 / 14 intervals
over 45 ms. The enabled run spent 977 ms across 492 incremental updates.
The packaged implementation uses the per-list clear readback.

On the packaged build, a 120.008-second first-page drag displayed 12,692
frames (105.76 FPS, P99 24.95 ms, maximum 41.58 ms). The slowest full
second contained 89 presents. A 60-second icon-page drag reached 108.73 FPS
(P99 33.27 ms, maximum 49.90 ms) and a 60-second Settings scroll reached
113.94 FPS (P99 16.64 ms, maximum 33.26 ms). The three runs had zero,
four and zero intervals above 45 ms. All panel histories retained overlap,
and the guest stayed at 1170 × 2532. The full Today view matched the
reference. At four fixed drag positions, the mean per-channel difference
in the page region was at most 0.13 out of 255.

In the two-minute first-page run, 1,236 intervals missed one refresh and
203 missed multiple refreshes, using the nearest multiple of the 120 Hz
target period. All 1,439 of those intervals had two usable buffer-ready
timestamps. For 968, the ready timestamps were already at least 12.5 ms
apart. A separate 16-second CPU profile found list visibility setters in
146 of 559 main-thread samples during 12.5–21 ms intervals around the
return to the starting edge, versus 28 of 411 during intervals below
12.5 ms at that edge. The profiled run captured 9,102 SpringBoard CPU samples
without loss and averaged 81.58 displayed FPS with sampling active.

The subsequent uninterrupted 600.009-second first-page drag displayed
61,758 frames. SpringBoard kept its PID, all adjacent ready times were
available, and the display histories retained overlap.

| Ten-minute first-page drag | FPS | P99 | P99.9 | Maximum | Intervals over 45 / 75 / 100 ms | Slowest full second |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Previous packaged build | 100.46 | 41.58 ms | 66.55 ms | 149.70 ms | 448 / 4 / 1 | 81 frames |
| Per-list clear readback | 102.93 | 33.28 ms | 49.92 ms | 58.24 ms | 148 / 0 / 0 | 80 frames |

The battery warmed from 40.9 to 43.0 °C in the newer run, compared with
39.2 to 42.0 °C previously. The first full minute averaged 104.37 FPS and
the last averaged 101.68 FPS. Of 7,688 intervals that missed a refresh,
5,861 also had at least 12.5 ms between ready buffers.

After the long drag, individual taps on Settings, Clock and Calendar
first changed the recorded icon region at 46.92, 67.28 and 57.27 ms
after DOWN injection began. The preceding video frames were at 9.94,
29.57 and 20.31 ms. The page body first changed at 262.94, 283.07 and
256.15 ms, respectively. Calendar displayed its location permission sheet.

In a subsequent 16-second trace of native visibility transitions, the
widget list activated eleven times with 10.3 points of the page inside
the window. These activations took 268.64 ms cumulatively. The eleven
returns to hidden, at zero visible width, took another 356.45 ms.
The layout's outer inset was 28 points. The finger was tracking during
each call.

Of the ten-minute run's 148 intervals above 45 ms, 140 had their midpoint
100–150 ms after the finger returned to its starting position in the
1.4-second cycle. All 148 together accounted for 763 of 10,366 estimated
missed refreshes. Another 6,320 intervals missed exactly one refresh.
In 2,022 of those, the next buffer's ready timestamp preceded or equaled
the previous buffer's actual present timestamp. The compositor's latch
deadline and the time it received the transaction are separate events.

A switchable guest bundle tested using half the layout's actual edge inset
for page activation. Three 14-second drags began on the same first Home
Screen, checked against a screenshot before each DOWN. With the option
on/off/on, the panel displayed 108.63 / 105.82 / 107.08 FPS. In the off run
the widget page activated nine times (177.06 ms in total) and hid nine
times (212.67 ms). Neither transition occurred in the two on runs.
In a separate first-page trace the native transitions overlapped ten of
ten buffer-ready intervals whose corresponding presents were more than
29.17 ms apart. Five also overlapped the longest period without a guest
SwapEnd inside that ready interval by at least 1 ms.

Two builds without tracing then ran the same first-page gesture for one
minute each. The existing policy reached 106.01 FPS and the inset candidate
105.79 FPS. Both had a 24.94 ms P99 and zero intervals above 45 ms. Battery
temperatures were 37.0–37.1 °C and 38.3–38.0 °C respectively. The build
keeps the 10-point cap. Eleven fixed drag offsets were also captured on
each build. The page did not always occupy the same position for the same
injected offset. At two matched positions the leftmost 100 pixels of the
page region were identical across builds.

### Guest framebuffer timing during page transitions

On this guest, backboardd called `IOMobileFramebufferSwapSetTimestamps`.
Matching the call arguments with 70 subsequent SwapEnd messages located the
five Mach-tick fields at the start of the swap state. Tag 3 was optional.
In a separate 45-second first-page drag, ikernel recorded 4,754 consecutive
swaps with Android monotonic reads bracketing the guest clock. The median
bracket width was 0.156 µs and the largest was 33.073 µs. Tag 1 lay in the
future at 4,639 submissions, with a median lead of 3.61 ms across all
submissions. Tags 2, 4 and 5 were already in the past at every submission.

The panel recorded 4,528 actual presents (100.61 FPS). All 32 displayed
intervals over 45 ms had a continuous gap of at least 61.60 ms without a
SwapEnd between the two buffers becoming ready. For the 15 intervals over
100 ms, the longest such gap per interval ranged from 67.33 to 81.29 ms.
The largest interval between consecutive SwapEnd calls anywhere in the drag
was 90.41 ms. The longest displayed interval was 119.18 ms. This comparison
uses clock windows across the two stages and does not require matching a
swap ID to a particular SurfaceFlinger buffer.

With clock logging disabled, two-minute drags on the same APK reached
100.94 FPS on the first page and 105.59 FPS on the icon page. The first
page's two displayed intervals above 100 ms were 182.95 and 133.05 ms,
with buffer-ready gaps of 182.90 and 134.36 ms. The longest interval
on the icon page was 66.53 ms. Both panel histories retained overlap.

Record the same gesture with `--log swapclock --only backboardd,SpringBoard`
and replay the saved panel history against the kernel log. Including
SpringBoard lets it receive the same `--guest-env` settings as the control.

```sh
python3 gpu/perf/sustained.py --replay home.json --swap-clock-log ikernel.log
```

### Android window refresh and compositor submissions

The Android window is an AImageReader. Its backend reported a 60 Hz
screen even when ikernel selected 120 Hz. The window could draw both
incoming frames, but the virtual display acknowledged them on its own
60 Hz clock. The Android launcher and shell GPU boot now pass the guest
rate to reims. Its Android screen uses that rate for its timing and its
offered mode. A host supplying no rate keeps the 60 Hz default.

Two 21-second first-page traces used `reims_vgpu::graphics::present_timing`.
For a present answered on a later refresh, add its age since the previous
refresh to its time awaiting an answer, then divide by the number of
refreshes crossed. Across 2,477 old and 2,461 new records the median
period changed from 16.666 to 8.333 ms. Median time from taking a present
to answering it fell from 8.397 to 3.795 ms, and P95 from 16.328 to
6.245 ms. These timestamps describe the virtual display's reply.

With logging off, one minute per scene at 1170 × 2532 gave:

| Scene | Actual FPS | P99 interval | Maximum | Slowest full second |
| --- | ---: | ---: | ---: | ---: |
| First Home Screen | 105.25 | 24.93 ms | 44.32 ms | 94 |
| Icon page | 109.40 | 24.93 ms | 49.86 ms | 88 |
| Settings list | 113.35 | 16.62 ms | 24.94 ms | 100 |

The preceding clock's one-minute first-page run reached 106.01 FPS,
P99 24.94 ms. The clock correction improved acknowledgement latency
without a measurable first-page throughput gain in this comparison.

A 600.011-second first-page drag delivered 71,999 MOVE events from
the fixture. The SurfaceFlinger history lost overlap from before DOWN
through the first 82.8 ms. Excluding the first second leaves 62,496
presents in 599.011 continuously covered seconds (104.33 FPS). P95
was 16.63 ms, P99 33.26 ms and P99.9 41.58 ms. The slowest full second
had 85 frames. The battery warmed from 37.8 to 40.8 °C during the gesture.
There were six intervals over 45 ms. Two reached 133.02 and 124.73 ms,
at 127.50 and 330.51 seconds after DOWN. The corresponding buffer-ready
gaps were 134.14 and 125.88 ms. Across the host's 670 display reports
spanning this session there were zero dropped buffers and zero waits
for their release. The earlier ten-minute build measured 102.93 FPS
with a 58.24 ms maximum, at 40.9–43.0 °C.

In separate recordings of taps on Settings, Clock and Calendar, the
first changed frame in the icon region was 69.69, 65.41 and 61.23 ms
after the start of DOWN injection. The first changed page-body frames
were at 310.17, 239.30 and 219.13 ms. These are sampled video frames,
so the onset of the change lies between two recorded frames.

In an earlier trace, 1,511 actual panel presents matched SurfaceFlinger
commit tokens within 0.11 µs. Of 212 intervals missing a single refresh,
117 had one buffer at each commit and a unique intervening Vulkan present.
In those 117 the median gap from the previous present's return to the
next acquire's entry was 14.693 ms. The acquire itself took 0.048 ms and
the work from acquire return to present entry took 0.297 ms. For 1,140
matched one-refresh intervals the corresponding medians were 7.789,
0.041 and 0.280 ms.

### CPU work before the compositor submits a frame

A 17-second first-page drag produced 1,819 panel presents. Of 3,295
on-CPU samples on the busiest backboardd thread between the first and
last present, 1,511 landed in QuartzCore. Another 929 unwound from the
same platform routine through the open-source driver's
`RgfxMemoryShadow::syncIn`, `rgfxShadowsSyncIn` and Metal command-buffer
commit. This path compares the application's writable buffer with the
last agreed copy. A command that only reads the buffer still needs to
observe writes the CPU made since its previous use.

Grouping samples between consecutive SurfaceFlinger buffer-ready times
shows how this work overlaps missed refreshes. Group each pair by the
interval between its actual presents. The counts below are samples per
100 intervals on that thread. Work for adjacent frames can overlap.

| Display interval | Count | QuartzCore leaf | Shadow sync on stack |
| --- | ---: | ---: | ---: |
| One refresh | 1,635 | 76.5 | 48.2 |
| Two refreshes | 159 | 136.5 | 79.9 |
| Three or more | 24 | 175.0 | 83.3 |

For each QuartzCore leaf, count how often the most repeated QuartzCore
function appears in its stack. The median count was 21, 21 and 18 in
the three groups. The two-refresh intervals spent more samples per frame
in these traversals at a similar recursion depth.

An instrumented guest sampled 2,557 syncs, covering 338 MiB of buffer
comparisons. The 288 and 96 KiB buffer sizes accounted for 40.75 of
43.73 ms spent in those sampled syncs. Two replacement paths were
tested against the existing comparison:

* A vectorized page comparison reached 106.68 FPS on the first page.
  Repeated production controls reached 105.25 and 105.08 FPS. All
  three had a 24.93 ms P99.
* A prototype asked ikernel which private pages had been written since
  the last comparison. Checking each buffer separately reached 91.00
  FPS. Batching checks per command buffer passed an independent byte
  comparison on 71,681 reported-clean buffers with zero mismatches.
  Four 30-second drags, all starting on the same page in one guest
  session, reached 84.55 / 107.37 / 104.69 / 83.51 FPS with batching
  off / on / off / on. P99 was 33.24 / 24.94 / 24.94 / 33.25 ms.
  In the two slower runs, 836 of 914 and 794 of 883 missed intervals
  already had at least 12.5 ms between the two buffers becoming ready.
  Neither prototype produced a repeatable improvement in frame pacing.

### A 141 ms Home Screen stall

A separate 65-second instrumented first-page drag kept a rolling Perfetto
scheduler trace and sampled the SpringBoard main thread's user stacks with
frame pointers. A 141.31 ms interval started 1.52 s after DOWN. Both
presents appeared together in one SurfaceFlinger history read and the
completed gesture had continuous coverage. The corresponding buffer-ready
interval was 142.98 ms. The trace covered that whole interval.

The SpringBoard main thread ran for 50.08 ms, was runnable for 8.64 ms,
and slept for 84.26 ms. The sleep time was spread over 100 scheduler
slices, the longest 6.32 ms. Joining each sleep to the recorded waker
of its next state associated 83.36 ms with other threads of the same
SpringBoard process, outside interrupt context. Three of those threads
accounted for 33.31, 30.62 and 13.72 ms. The busiest backboardd thread
ran for 14.70 ms in the same window.

Of 27 on-CPU main-thread samples between those ready timestamps, ten
included the visible-cell update and eight included next-icon prefetch.
The stacks overlap. These samples locate CPU work. The scheduling
events identify the waking threads but do not identify the resource
each sleep waited for. In seven separately traced 41–50 ms intervals,
only four of 43 same-process wake edges had a user sample on the waker
in the same running slice within 2 ms before the wake.

### What the SpringBoard main thread slept on

An instrumented ikernel recorded the main thread's BSD and Mach calls
and the nested shared-futex waits in a memory ring. A 34-second drag
produced 17,672 records of 30 µs or longer without wrapping the ring.
The 49.88 and 58.19 ms display intervals had 16.01 and 18.18 ms of
main-thread sleep between their buffer-ready timestamps. Of those,
15.59 and 18.18 ms respectively were spent in `mach_msg2_trap` receiving
on the same port name, inside `ipc::receive`'s wait for a message.

In a second diagnostic build, each queued message carried its enqueue
time and sender thread. Seven separate 41–83 ms intervals had 77.62 ms
of main-thread sleep in total. Intersecting the sleeps with receive
calls ending in an identified message accounted for 72.12 ms. Of that
sleep, 71.88 ms preceded message enqueue and 0.24 ms followed it.
Mach timer expiry messages accounted for 41.48 ms of the matched
sleep. In the 83.11 ms interval the main thread ran for 70.93 ms and
slept for 7.67 ms.

A third capture compared 2,729 Mach timer expirations received by the
main thread with their guest-requested deadlines during a 26-second
drag. The timer worker was 0.078 ms late at the median, 0.263 ms at
P95 and 0.896 ms at P99. The largest delay was 3.125 ms. Of the 20
expirations in ready intervals corresponding to displayed gaps over
40 ms, the largest delay was 1.603 ms. These measurements distinguish
waiting until the requested deadline from delivering the timer late.

### Repeated icon grid queries

A main-thread probe around the native bulk lookup recorded 12,792 calls
in 18.91 seconds of counter samples on the first page. Of these, 11,306
repeated the model, grid object and exact set of cell indexes within one
8.33 ms period. Calls with repeated keys spent 291 ms inside the native
implementation, including nested probes. In a second run, 10,243 repeat
lookups matched a saved snapshot in both icon identity and order.

A switchable prototype reused the result only with matching model
mutation and layout-generation counts, grid identity and indexes, and
expired entries after one period. Four 18-second first-page drags in
one guest process reached 101.08 / 105.77 / 105.60 / 104.34 FPS with
reuse off / on / on / off. P99 was 33.24 / 24.93 / 24.93 / 33.25 ms.
This experiment covered swiping. Individual grid objects also support
in-place edits. The packaged build keeps the native lookup.

### Metal resource binding with a live no-copy buffer

The command encoder had a cache for the ids of resources it already
kept. One live no-copy shadow anywhere in the process prevented even
ordinary resources from entering this cache. The guest driver now marks
a buffer with a shadow at creation and propagates that mark to its buffer
textures and their views. Shadow-backed resources still register every
required access. IOSurface-backed resources retain their separate tracking.

On the phone, each independent guest benchmark held a writable no-copy
buffer alive and bound a separate ordinary buffer 2,048 times per trial.
Across 25 trials per launch, the median time per binding was 100.4 and
109.1 ns on the previous build, and 31.0, 30.4 and 29.8 ns on the new
build. These measurements time the public encoder call only. A second
part made two nested views of a buffer texture and checked CPU-to-GPU
and GPU-to-CPU transfers for eight rounds, including untouched bytes.
Both builds passed. Seven macOS wrapper regression cases passed on the
new code. The complete wrapper suite stopped at the same
`encoder-no-buffer` assertion on both builds.

Four 28-second first-page drags used signed packages without instrumentation,
in control / candidate / candidate / control order. Each started from the
same screenshot and had complete SurfaceFlinger coverage. The four runs
reached 102.01 / 103.88 / 103.65 / 104.16 FPS. P99 was 33.24 / 24.93 /
33.24 / 33.24 ms and the maxima were 108.00 / 91.39 / 58.16 / 66.47 ms.
The encoder improvement was repeatable in isolation. Home Screen
throughput overlapped the controls.

On the packaged candidate, separate one-minute icon-page and Settings
drags reached 108.12 and 108.15 FPS. Their P99 intervals were 33.25 and
16.63 ms and their maxima were 58.18 and 66.47 ms. A recorded tap on
Settings first changed the icon region at 60.58 ms and the page body
at 342.88 ms. The preceding recorded frames were at 22.69 and 301.40 ms.

The independent transfer fixture also exposed a second copy in the host
runtime. The host reported a refused 128 KiB region import and a copied
import. Device enumeration in the app UID found no
`VK_EXT_external_memory_host` on either bundled Turnip or the system
driver. Both advertised importable storage/transfer buffers for DMA-BUF
and Android hardware buffer handles. In a separate two-process test, a CPU
producer sent an Android BLOB hardware buffer to a Vulkan consumer.
After each CPU pattern change the GPU copied its first half to its second
half and the producer checked every byte. Both 96 and 288 KiB passed all
16 rounds on bundled Turnip. This path requires a shareable allocation at
the producer. The guest compositor buffers sampled at those sizes
were already backed by private writable mappings.

In a diagnostic build all 53 observed 96 or 288 KiB buffers came from
the same QuartzCore call path in backboardd. That caller can also upload
pixels directly to a texture. A stricter read-only linear alignment in
the diagnostic bundle exercised its upload path. During two 21-second
drags from matching Home Screens, the number of new large shadows fell
from 24 to zero. P99 remained 33.24 ms, with 102.96 and 102.01 displayed
FPS respectively. The packaged driver retains its alignment settings.

### Guest clock reads during Home Screen interaction

The architectural counter on this device runs at 19.2 MHz. The iOS clock
runs at 24 MHz. In a 12.11-second part of a first-page drag, SpringBoard's
main thread read absolute time 231,333 times and its other threads did so
15,806 times. The corresponding counts in backboardd were 69 and 465,586.
All those calls used the ordinary userspace syscall dispatcher.

ikernel now places a read-only clock routine in its existing guest RX
trampoline for the absolute and continuous time calls. Both use the same
counter origin and integer conversion as the dispatcher. The routine
checks the selector on entry and preserves the guest flags. With debugger
probes configured, the calls still pass through the trap counter.

On two launches per build, the median time per public absolute-time read
in batches of 100,000 was 141.4 and 142.6 ns on the control and 78.3
and 72.0 ns on the candidate. The on-device guest timebase test compared
both public clocks with direct traps, wall time and timer deadlines. A
separate fixture checked clock continuity across fork and monotonic reads
on two threads during signal delivery. A native fixture ran the assembled
reader against a 128-bit reference across seven counter rates and four
elapsed-tick ranges. All 4,480 clock brackets and alternate-selector
checks passed, including preservation of x16 and condition flags.

Four 24-second first-page drags, in control / candidate / candidate /
control order, reached 103.69 / 102.67 / 101.21 / 101.08 displayed FPS.
P99 was 33.23 ms in all four. Each panel history was continuous. A
separate 23-second control with CPU policy sampling reached 101.90 FPS.
The two clusters advertised hardware maxima of 3.63 and 4.61 GHz. Across
all 36 one-second samples bracketing that drag their policy ceilings were
1.79 and 1.27 GHz, respectively, with battery temperature at 34.4–34.3 °C.

The packaged clock build delivered 62,007 distinct panel presents during
a 600.006-second first-page drag with 71,997 MOVE events and continuous
display history. Throughput was 103.34 FPS. P95/P99/P99.9 were
16.63/33.25/44.32 ms, with 77 frames in the slowest full second. The two
longest intervals were 141.24 and 141.33 ms. Their buffers became ready
141.54 and 145.10 ms apart. Of 34 displayed intervals over 45 ms, 31
also exceeded 45 ms between ready buffers.

From a stationary Home Screen, the first recorded change at the tapped
icon appeared at 86 ms for Settings, 47 ms for Clock and 45 ms for
Calendar. The corresponding first changes to the page body appeared at
344, 263 and 269 ms. Each app was measured once.

### SpringBoard timer delivery through Mach port sets

In a continuous ten-second instrumented drag, SpringBoard's main thread
received 1,096 expirations from one timer with an 8.33 ms cadence. There
were 26 gaps of two or more periods between scheduled deadlines. For
those gaps the median expiry lateness was 0.20 ms. The previous message
then spent a median of 28.12 ms queued. After receiving it, the main
thread took a median of 5.06 microseconds to arm the next timer. In 24
of the 26 gaps, the main thread received other messages through the
same port set while that timer message was queued, up to 26 per gap.

Of the 784.62 ms of queue time across the 26 gaps, 732.05 ms (93.3%)
elapsed before the main thread first dequeued any message from the set
that eventually delivered the timer. In that first part of the wait it
received 178 messages on individual ports. Of these, 110 had ID 11702,
the asynchronous firehose drain notification. A separate trace identified
logd as the sender of that ID. The timer trace did not record CPU stacks
or scheduling states during these waits.

In the same capture, 16 of the 19 displayed intervals over 40 ms had a
buffer-ready interval overlapping one of those queued timer messages.
The longest display interval was 74.79 ms. Of the 72.34 ms between its
buffers becoming ready, 53.12 ms preceded the first receive from the set
and 1.00 ms followed that receive while the timer was still queued.

The old set selected the lowest ready membership slot on every receive.
With two backlogged ports, XNU alternated between them in all twelve
trials, starting with whichever port became ready first. A receive
buffer size query also advanced the turn. The guest kernel now keeps
that ready order independently per set. The same arm64e ABI fixture
matched the macOS reference on the phone after the change.

One completed 12-second first-page drag per version reached 99.61 FPS
before and 100.82 FPS after the change, with P99 at 41.56 and 33.25 ms.
The guest exited before another candidate drag at low charge. These short
runs leave the sustained effect of the change open.

Queued Mach messages now carry up to 28 bytes of payload within their
existing 128-byte shared arena block. A timer expiry uses 24 bytes. The
main thread received 449 asynchronous firehose notifications on an
individual port during this drag. A sender generated with MIG on arm64
macOS from the public notification signature delivered a 52-byte Mach
message with a 28-byte body.
[Firehose reply interface](https://github.com/apple-oss-distributions/libdispatch/blob/main/src/firehose/firehose_reply.defs)

In an Android arm64 regression run under QEMU, 1,024 send/receive pairs
at each of 24 and 28 bytes went from 2,048 arena allocations and 2,048
frees to 1,024 of each. Header-only and 32-byte messages kept their old counts.
This measures allocator work; phone display timing for this change is pending.

## Repeating the display measurement

Build the input fixture with a JDK and Android SDK, then install it on the test phone.
The fixture injects a continuous 120 Hz triangular drag into the foreground app.
Open the iDroid Home Screen for horizontal motion or a scrollable Settings page for
vertical motion. The guest panel here is 1170 × 2532 on a 1220 × 2656 Android display.

```sh
python3 gpu/perf/framebench/build.py "$ANDROID_HOME/platforms/android-36/android.jar" \
    "$ANDROID_HOME/build-tools/36.0.0" build/gpu/framebench/framebench.apk
adb install -r build/gpu/framebench/framebench.apk
python3 gpu/perf/sustained.py --package dev.idroid.perf --axis horizontal --seconds 120 --output home.json
python3 gpu/perf/sustained.py --package dev.idroid.perf --axis horizontal --inset-percent 15 --seconds 24 --output inset.json
python3 gpu/perf/sustained.py --package dev.idroid.perf --axis vertical --seconds 120 --output settings.json
python3 gpu/perf/sustained.py --replay home.json
```

For repeated runs, save a reference PNG of the intended page before the
first gesture. Releasing a horizontal drag can leave Today or the icon
page visible while the Android package still has focus. With Pillow
installed, `--start-screen home.png` compares the central page region
before injecting input and records the reference hash and mean RGB
difference. The comparison allows a mean difference of 12/255. On a
multi-display phone, use the same physical display ID for both screenshots.

```sh
adb exec-out screencap -d "$DISPLAY_ID" -p > home.png
python3 gpu/perf/sustained.py --package dev.idroid.perf --start-screen home.png \
    --screen-id "$DISPLAY_ID" --seconds 120 --output home.json
```

For a run with ikernel frame logging, pass its log with
`--replay home.json --swap-log ikernel.log`. New fixture captures save the
Android DOWN and UP event timestamps. The replay matches both to a completed
guest HID contact and reports how many MOVE samples arrived, how many had valid
times, and how many reached the queue more than one guest refresh period late.
The age runs from the Android sample timestamp through HID enqueue and any
queue notification. A full queue counts as a rejected contact sample. Old
captures retain their display results. For a simultaneous Perfetto trace with
Vulkan acquire/present slices and scheduler events, run
`python3 gpu/perf/window-pipeline.py home.pftrace home.json --trace-processor trace_processor_shell`.
The trace reader aligns Android monotonic time to the trace clock and reports loss counters.
On builds that trace SurfaceFlinger's per-layer buffer updates, it also reports
how many commits applied one, two or more buffers to each iDroid panel.

The sampler records actual present times from the panel layer across the complete
finger-down interval. It checks the overlapping SurfaceFlinger history for lost
samples and retains long gaps. The output includes the slowest full second,
P95/P99/P99.9, the longest interval and the temperatures at both ends.
With continuous coverage, `longest_without_new_present` also compares the
time from DOWN to the first present and from the last present to UP. A
one-minute icon-page run ended with 17.32 seconds without a new frame
when the guest stopped. Its longest closed interval was only 74.82 ms.
For each actual present it also saves the frame-ready timestamp when SurfaceFlinger
provides a unique one. The replay reports the median, P95 and maximum time from
ready to present and the number of frames with usable pairs. An older capture
can still be replayed.
The `present_intervals` counts use the requested refresh rate. For intervals
spanning at least 1.5 target periods, the replay also counts how many have
ordered ready timestamps on both buffers and how many ready pairs span at
least 1.5 periods. A ready timestamp can include work on both sides of the
guest-to-host graphics interface.
The first present after DOWN can contain a picture already in flight. Measuring
touch-to-visible-motion requires identifying the first frame showing the response.
Compare at similar temperatures and repeat the gesture for ten minutes after warm-up
to expose sustained clock limits.

To measure a tap on a stationary screen, install PyAV and Pillow, rebuild
framebench, and run the following command with the control's Android screen
coordinates. The tool checks the foreground package, injects a tap, and compares
a small region around it and the body of the page against the pre-tap frame.
It reports the previous recorded frame and the first of two consecutive
changed frames. The threshold is 4% of pixels changing by more than 18
grayscale levels. The clock starts when the fixture begins injecting DOWN.
The recording is discarded after measurement. This measures the recorded
screen response, whose sampling interval can vary. Android supplies the frame
timestamps in [screenrecord's Winscope metadata](https://android.googlesource.com/platform/frameworks/av/+/refs/heads/main/cmds/screenrecord/screenrecord.cpp).

```sh
python3 gpu/perf/tap.py 749 1857 --package dev.idroid.perf --output tap-settings.json
```
