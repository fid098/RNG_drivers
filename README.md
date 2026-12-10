# edu-drivers: Linux PCI drivers for an RNG and a DEFLATE accelerator

Three Linux 6.6 PCI device drivers, written in C for the University of
Manchester COMP26020 driver lab, then taken
past the lab requirements with concurrency fixes, a streaming `read()` path,
sysfs observability, a 23-case test suite, a benchmark harness and CI. Every
number below was measured in the course's QEMU VM by the scripts in this repo.

| Device | PCI ID | Driver | Technique |
|---|---|---|---|
| Synchronous RNG | `1234:cafe` | [edu-rng-sync.c](kernel/drivers/misc/edu-rng-sync.c) | MMIO register access, `ioctl` + `read()` |
| Asynchronous RNG | `1234:f00d` | [edu-rng-async.c](kernel/drivers/misc/edu-rng-async.c) | Shared INTx interrupt, `struct completion`, mutex-serialised requests |
| DEFLATE compressor | `1234:beef` | [edu-compressor.c](kernel/drivers/misc/edu-compressor.c) | 32 KiB double-buffered streaming, IRQ masking for level-triggered causes, blocking / `O_NONBLOCK` / `poll()` I/O |

## Results at a glance

Measured in the course's QEMU/KVM VM (Linux 6.6, 1 vCPU). Full tables are in
[results/RESULTS.md](results/RESULTS.md), and the raw data in [results/](results/).

| | |
|---|---|
| Kernel code | ~1,340 lines of C across 3 drivers. **0** `checkpatch` errors/warnings, **0** sparse findings, clean `W=1` |
| Correctness | **23/23** own tests, **20/20** course RNG tests, course compressor test passing at levels 6 and 9 |
| Compression | **144/144** benchmark outputs verified across 4 corpora × 4 sizes (4 KiB–1 MiB) × 3 levels × 3 I/O paths. Ratios match software zlib exactly (e.g. text at level 9: **18.8%** of the original size) |
| Data volume | **129 MB** pushed through the compressor driver in **4,048** 32 KiB submissions and **738** streams, with **0** I/O errors |
| RNG latency | Polled MMIO p50 **9.3 µs** (≈100k ops/s) vs interrupt-driven p50 **1.59 ms**. The driver-measured IRQ round trip is 1.11 ms min and 1.56 ms avg |
| Concurrency | **16,000** async-RNG requests from 8 threads: **0** errors, **0** timeouts. Throughput stays flat at ~620 ops/s from 1 to 8 threads, as the serialised design should |
| Interrupts | **132,015** RNG IRQs and **4,412** compressor IRQs handled. **1,367** interrupts from another device on the shared line were correctly declined (`IRQ_NONE`) |

Caveat: the compressor is a QEMU device *model*, so its emulated throughput
(~0.3 MB/s) is far below software zlib (5–640 MB/s on the host). The numbers
above measure the drivers' correctness, latency and concurrency, not
hardware compression speed.

## What I built beyond the lab

The lab submission is preserved as commit `6bef1d4` (`linux.patch`). On top of it:

**Kernel**
- **Fixed two data races in the compressor.** `read()` and `write()` shared one
  bounce buffer and output cursor with no lock, so a reader and a writer thread
  could corrupt each other's data. A mutex now serialises every operation that
  drives the device. It is never held while sleeping, so a blocked writer cannot
  stop the reader whose progress would unblock it.
- **Exclusive open.** The device has a single stream, and a second `open()` used to
  reset the first owner's stream without warning. It now fails with `-EBUSY`.
- **Fixed a race in the async RNG.** Concurrent `ioctl`s shared one completion and
  one result slot, so a caller could get another caller's number or a spurious
  timeout. Requests are now serialised. Verified with 8 threads × 250 requests,
  0 errors and 0 timeouts.
- **`read()` on both RNGs**: `head -c 1M /dev/edu_rng_sync` works.
  Reads are interruptible and use `cond_resched()` on large requests.
- **sysfs observability** under `/sys/class/<driver>/<dev>/stats/`: bytes in and out,
  compression ratio, IRQs handled or not ours, waits, `EAGAIN`s, open contention,
  plus min, avg and max interrupt round-trip latency, all measured in the driver
  with `ktime`. A `reset` attribute clears the counters.
- A `default_level` module parameter and a bounds check on the device-reported
  output length.
- **0 errors and 0 warnings from `checkpatch.pl`**, clean `W=1` builds, and kernel
  coding style throughout.

**User space** ([user/](user/))
- `libedu`: shared helpers for both I/O strategies on the compressor: a
  single-threaded `O_NONBLOCK` + `poll()` event loop, and a blocking
  writer-thread / reader-thread pipeline. It also has a zlib/gzip/raw-DEFLATE
  auto-detecting verifier and deterministic synthetic corpora.
- `edu-compress`: a gzip-like CLI (`-l 0-9`, `-m poll|threads`, `-c` to verify).
- `edu-test`: **23 functional and stress tests** with TAP output. They cover
  round-trips across the 32 KiB buffer boundary (0 B to 1 MiB), every level 0-9,
  4 corpora, poll-vs-threads output equivalence, exclusive open, `EINVAL` /
  `ENOTTY` / `EAGAIN` / `EINTR` semantics, ioctl and sysfs counter accounting,
  and an 8-thread contention test.
- `edu-bench`: latency percentiles (p50/p90/p99/p99.9), throughput, a contention
  sweep, and device vs software zlib across corpus × size × level. Output is
  JSON Lines; [bench/report.py](bench/report.py) renders
  [results/RESULTS.md](results/RESULTS.md) from it.

**Tooling**
- [scripts/docker-run.sh](scripts/docker-run.sh): one command runs the whole
  pipeline in the official lab image. It installs the drivers into Linux 6.6,
  builds the kernel, builds static tools, boots QEMU (with KVM when available),
  then runs the course's own test suites, `edu-test` and `edu-bench`.
- [GitHub Actions](.github/workflows/ci.yml): builds the drivers against
  Linux 6.6 with `-Werror`, runs sparse and `W=1` static analysis, enforces
  `checkpatch`, builds the user tools with both gcc and clang, and checks that
  the committed results still regenerate.

## Repository layout

```
kernel/
  drivers/misc/edu-*.c          the three drivers
  include/uapi/misc/edu-*.h     user/kernel ABI (ioctl numbers, stats struct)
  patches/                      early-boot MMIO smoke test for init/main.c
  Kbuild, Makefile              out-of-tree module build (make KDIR=...)
user/                           libedu, edu-compress, edu-test, edu-bench
bench/report.py                 results/*.jsonl|tap -> results/RESULTS.md
scripts/
  apply-to-tree.sh              install the drivers into a linux-6.6 tree
  lab-run.sh                    full pipeline (runs inside the lab container)
  docker-run.sh                 host-side wrapper for lab-run.sh
results/                        raw measurements + generated RESULTS.md
linux.patch                     git diff v6.6 of the drivers in a kernel tree
```

## Running it

Requirements: Docker. KVM is optional but strongly recommended: Linux,
or Windows with WSL2.

```bash
scripts/docker-run.sh test     # build kernel + tools, boot VM, run all test suites
scripts/docker-run.sh bench    # benchmarks (tens of minutes: the emulated compressor is slow)
python3 bench/report.py        # regenerate results/RESULTS.md
```

Inside the VM:

```bash
./edu-compress -l 9 -c big.log            # -> big.log.z, verified with zlib
head -c 64 /dev/edu_rng_sync | xxd        # random bytes via read()
cat /sys/class/edu_compressor/edu-compressor/stats/ratio_permille
grep -H . /sys/class/edu_rng_async/edu_rng_async/stats/*
```

Build only the modules, against any configured 6.6 tree:

```bash
make -C kernel KDIR=/path/to/linux-6.6          # modules
make -C kernel KDIR=/path/to/linux-6.6 check    # + W=1 and sparse
```

## Design notes

**Compressor state machine.** The device has a 32 KiB input buffer and a 32 KiB
output buffer. `write()` submits at most one buffer when STATUS allows it
(`ACTIVE` and not `INPUT_BUSY`, `OUTPUT_READY`, `FINISHING` or `ERROR`).
`read()` hands out the output buffer in as many pieces as the user's buffer
size needs, and issues `OUTPUT_CONSUMED` once it is drained. `FINISH` waits
until the input is idle and the output is drained, so that no data is lost.

**Interrupts.** The line is shared (`IRQF_SHARED`), so the handler returns
`IRQ_NONE` unless an enabled cause is pending. `OUTPUT_READY`, `DONE` and
`ERROR` are *level* conditions that stay asserted until user space acts, so
the handler masks them (under a spinlock shared with process context) and acks
them. Otherwise it would re-enter forever. `read()` unmasks `OUTPUT_READY`
after consuming, and `START` re-enables all causes.

**Locking.** The mutex `edu_lock` guards device commands, the bounce buffer and
the output cursor. The spinlock `irq_lock` guards the IRQ-enable mask (shared
with hard-IRQ context). Wait loops drop the mutex before
`wait_event_interruptible()` and re-check STATUS after re-taking it.

## Acknowledgements

The device models, the original lab specification and the lab's own test
programs are by Pierre Olivier (University of Manchester, COMP26020). They are
not included in this repo.
