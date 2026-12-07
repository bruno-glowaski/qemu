# QEMU "hyperpipe" fork (producer/consumer latency harness)

Guidelines for AI agents working in this repository.

## What this repo is

A QEMU **11.0.1** fork (`bruno-glowaski/qemu`, branch `hyperpipe`) that adds a
producer/consumer **latency-measurement harness** on top of standard QEMU. The
work under test is a **single-producer / single-consumer (SPSC) handoff loop**
whose two sides live in *different processes on the same host*, connected through
a QEMU emulated PCI device and a guest kernel module:

```
QEMU process                          guest Linux (KVM)
┌──────────────────────────┐          ┌──────────────────────────────┐
│ hw/misc/hc-consumer.c    │  shared  │ contrib/producer-consumer/   │
│  (consumer, C QOM/PCI)   │◄────────►│  hc-producer/hc-producer.c   │
│  QEMU worker thread      │  BAR2    │  (producer, out-of-tree kmod)│
└──────────────────────────┘          └──────────────────────────────┘
       shared RAM ring  +  doorbell (ioeventfd)  +  MSI-X
```

All timing is **`rdtsc`-based**; each side records per-packet and per-side
events and writes a CSV, plotted by
`contrib/producer-consumer/tools/plot_timeline.py`.

There is a second, in-tree alternative transport: **SC** (ioctl + mmap,
`sc-common/abi.h`, `sc-producer/main.c`). It shares the same `core/` runtime;
treat it as the reference for "how a non-PCI transport is plugged in".

## Repository map

```
hw/misc/hc-consumer.c           QEMU-side consumer device (QOM + PCI + memory
regions)
hw/misc/meson.build:45          adds hc-consumer.c to the i386 (x86) source set
contrib/producer-consumer/
 core/core.h                   arch types (tsc_t, au32/au64/ab atomics), trait
macros, rdtsc
 core/common.h                 SPSCQueue layout, Costs/PerSideEvents/Packet,
                               Runtime/Transport traits, packet structs
 core/consumer.h               run_consumer() generic loop, EventBuffer
 core/producer.h               run_producer() generic loop
 hc-common/abi.h               HC register map, PCI ids, status enum, ABI version
 hc-producer/hc-producer.c     guest kernel module (producer) + /dev/hc-producer
 hc-producer/Makefile          out-of-tree module build (make modules, KDIR=...)
 hc-producer/test.py           drives the producer via ioctl on /dev/hc-producer
 linux-kernel/common.h         LinuxRuntime impl (kernel): signal + CPU pinning
 linux-user/common.h           LinuxUserRuntime impl (userspace): same, pthread
affinity
 sc-common/abi.h               SC ioctl ABI + shared-memory control layout
 sc-producer/                  userspace producer for the SC transport (meson)
 tools/plot_timeline.py        CSV → timeline plot (matplotlib)
```

## Build & run

1. **QEMU** (this tree): the build directory is `build/` (meson+ninja,
  `qemu-system-x86_64`). `hc-consumer.c` is compiled into the x86 targets via
  `i386_ss` (`hw/misc/meson.build:45`). Rebuild with `ninja -C build`.
  The device only exists if the guest boots with it — it is not selected by
  `-machine` options; it is always registered for x86 targets.
2. **Guest module**: build out-of-tree against the *guest kernel source*:
  `make -C contrib/producer-consumer/hc-producer KDIR=/path/to/linux modules`.
  Load it in the guest; it creates `/dev/hc-producer`.
3. **Run**: in the guest, `python3 test.py` (or any `ioctl(fd, HCP_IOCTL_RUN, cfg)`
  from a userspace tool) launches `run_producer()` in-process on the calling
  thread. QEMU's `consume()` worker runs `run_consumer()` on the QEMU side.
4. **Output**: consumer writes `<output-path>` CSV (default `./output.csv`);
  guest writes its own CSV via `LinuxRuntime`/fd. Plot both with
  `tools/plot_timeline.py`.

## Conventions and invariants (do not break)

- **`core/` is header-only and ABI-pinned.** `SPSCQueue`, `Costs`,
 `PerSideEvents`, `Packet`, `HandshakeInfo` layouts are frozen by
 `_Static_assert` in `core/common.h`. The producer (guest kernel) and
 consumer (QEMU) are compiled *independently* against these headers. Any
 layout change is an ABI change: bump `HC_ABI_VERSION` in `hc-common/abi.h`
 and both sides must be rebuilt together.
- **Atomics are wrapped.** Never write raw `stdatomic.h`/`atomic_*` in code
 that may also compile for the kernel. Use `au32_*`/`au64_*`/`ab_*` and
 `KERNEL`-conditional paths in `core/core.h`. In kernel build,
 "atomics" are `READ_ONCE`/`WRITE_ONCE` + `smp_*` barriers — the C11
 memory model is emulated, not provided.
- **TSC is the only clock.** `read_tsc()` is the timing primitive; no
 `clock_gettime` on the hot path. QEMU applies the KVM TSC offset
 (`KVM_GET_DEVICE_ATTR`/`KVM_VCPU_TSC_OFFSET`) so host and guest TSCs agree
 before writing the CSV.
- **Register map is shared ABI.** `HC_REG_*` offsets in `hc-common/abi.h`
 are the single source of truth for both `hc-consumer.c` (QEMU, via
 `memory_region_init_io` + `ioeventfd` on the doorbell) and `hc-producer.c`
 (guest, via `pcim_iomap_regions` on BAR0/BAR1/BAR2). Keep them in lockstep.
- **MSI-X vector 0** is the producer→consumer doorbell; `HC_REG_DOORBELL`
 (BAR0, offset `0x20`) is the consumer→producer doorbell *and* is wired as a
 QEMU **ioeventfd** (eventfd) so the guest write wakes the consumer thread
 with zero exit overhead.
- **Status handshake**: producer writes `HC_REG_PROD_STATUS`, consumer writes
 `HC_REG_CONS_STATUS` (both `u32`, values from `hc_side_status` in
 `hc-common/abi.h`: PENDING→READY→CLOSED). The `run_*` loops block on the
 peer's READY before sending, and observe CLOSED to exit.
- **CPU pinning**: both sides pin to one CPU before the loop
 (`LinuxRuntime.pin_cpu` / `hc_consumer` uses `qemu_thread_set_affinity`),
 then never migrate. Preserve that; moving a side to another CPU invalidates
 the latency data.
- **Kernel build**: `hc-producer.c` uses `READ_ONCE/WRITE_ONCE/smp_*`,
 `pcim_*`, `misc_register_*`, `wait_event_interruptible`. Do not pull in
 C11 atomics, `malloc`-style APIs, or userspace libc idioms there.
- **QOM/PCI**: `hc-consumer.c` registers `TYPE_HC_CONSUMER` with
 `TYPE_PCI_DEVICE` parent and `INTERFACE_CONVENTIONAL_PCI_DEVICE`. New
 `-prop`s go in `hc_consumer_properties[]` and in `HCConsumerConfig`.

## Skills

See `skills/` in this repository. Relevant ones for this fork:

- `skills/qemu/qemu-device-model` — QOM/PCI/memory-region anatomy, with
 `hc-consumer.c` as the worked example.
- `skills/qemu/qemu-build-and-run` — meson+ninja in-tree, out-of-tree module,
 and how to boot + run + collect the two CSVs.
- `skills/qemu/qemu-kvm-and-tsc` — KVM integration, TSC offset, vCPU
 threading, ioeventfd/MSI-X path through KVM.
- `skills/misc/spsc-shared-memory` — the lock-free SPSC
 ring, cache-line layout, memory ordering, and the kernel/userspace atomic
 duality.
- `skills/misc/c-lowlevel-concurrency` — general C
 low-level concurrency patterns used throughout this tree (volatile vs
 atomics, barrier placement, signal-vs-waitqueue, pinning, busy-wait cost
 measurement with TSC).
- `skills/kernel-dev/guest-pci-driver` — out-of-tree guest PCI driver +
 miscdevice + ioeventfd-visible BAR layout + ioctl-to-kernel-run-loop.

## Upstream policy

If a change is intended to be upstreamed to `qemu/qemu`, follow upstream's
`AGENTS.md`: human-authored commit messages and cover letters, no AI-authored
review responses, no AI-driven design choices in the public record. Nothing
in `contrib/producer-consumer/` is upstream; the only plausible upstream
surface is `hw/misc/hc-consumer.c` and the `hw/misc/meson.build` line, and
even those are experimental.
