---
name: qemu-build-and-run
description: Build/run skill for this QEMU fork and its producer-consumer harness. Use when building QEMU with the hc-consumer device, building the out-of-tree guest module, booting the VM, running the experiment, or collecting/plotting the latency CSVs. Activates on queries about meson/ninja rebuilds, "make modules" KDIR, test.py, HCP_IOCTL_RUN, output.csv, plot_timeline.py, or "how do I run an experiment end to end".
---

# QEMU build & end-to-end run (hyperpipe harness)

## Purpose

Give the agent the exact loop for this fork: rebuild the in-tree QEMU device,
build the out-of-tree guest module, boot the guest, run one producer/consumer
experiment, and collect + plot the two CSVs. Everything is x86-64 host /
x86-64 guest in this tree.

## Triggers

- "How do I rebuild QEMU after touching `hc-consumer.c`?"
- "How is the guest module built? What is `KDIR`?"
- "How do I run the experiment and where do the CSVs go?"
- "How do I plot the results?"
- "The guest does not see the device / module fails to load — what now?"

## Workflow

### 1. Rebuild QEMU (in-tree device)

The build directory is `build/` at the repo root (meson + ninja), target
`qemu-system-x86_64`. `hc-consumer.c` is pulled in via the **x86 source
set**:

```
hw/misc/meson.build:45:  i386_ss.add(files('hc-consumer.c'))
```

So it is compiled into the i386/x86_64 system emulators only — not into
`qemu-system-aarch64` etc.

```bash
ninja -C build                      # incremental
# or, from scratch:
meson setup build && ninja -C build
ls -l build/qemu-system-x86_64
```

Notes:

- There is no Kconfig option for this device; presence in `i386_ss` is
 unconditional. Adding a `CONFIG_...` guard is a design change, not a fix.
- If you move or rename `hc-consumer.c`, update `hw/misc/meson.build` in the
 same commit; the build fails otherwise with an obvious "file not found".
- QEMU's own `make check`/`test-qemu` suites are not meaningful for this
 device (no QTest coverage exists for it).

### 2. Build the guest module (out-of-tree)

```bash
cd contrib/producer-consumer/hc-producer
make modules KDIR=/path/to/guest/linux-sources
# output: hc-producer.ko  (and build/ artifacts)
```

`KDIR` **must** be the exact kernel tree that matches the guest's running
`uname -r`. The module uses only stable kernel APIs (`pcim_*`,
`misc_register*`, `wait_event_interruptible`, `READ_ONCE/WRITE_ONCE`); if
`uname -r` and `KDIR` disagree you get `Unknown symbol` at insmod time, not
at build time.

`hc-producer/Makefile` is a standard out-of-tree `obj-m` Makefile; do not add
`ccflags` that disable `-O2` or the frame-pointer-less assumptions the
latency numbers depend on.

### 3. Boot the guest

The exact VM command line is environment-specific (image, `-enable-kvm`,
net, disk). The only requirement from this fork is that the guest kernel:

- is built with PCI + MSI-X support (standard),
- has the `hc-producer.ko` available (copy in, or build inside the guest),
- pins are possible (the run loop pins itself; the host must allow
 `CAP_SYS_NICE`/isolated CPUs for meaningful numbers).

A minimal reproducible invocation (adjust image path):

```bash
build/qemu-system-x86_64 \
 -enable-kvm -machine q35 -cpu host -smp 4 -m 4G \
 -drive file=guest.qcow2,if=virtio \
 -serial mon:stdio
```

(The device needs no `-device` flag; it is always present in x86 builds of
this tree.)

### 4. Run one experiment

In the guest:

```bash
insmod hc-producer.ko          # creates /dev/hc-producer
ls -l /dev/hc-producer
python3 test.py               # in contrib/producer-consumer/hc-producer/
# or any userspace tool that does:
#   int fd = open("/dev/hc-producer", O_RDWR);
#   struct hcp_run_config cfg = { .queue_len = 1024, .costs = {3000,0,0,0} };
#   ioctl(fd, HCP_IOCTL_RUN, &cfg);
```

`test.py` issues `HCP_IOCTL_RUN` with `yield_cost = 3000` (and 0 for the
other costs). The run loop executes **in the calling context** of the ioctl
(until the peer closes, or until you interrupt). Ctrl-C in the guest sends
SIGINT to the caller; the run loop maps that to `CRINTERRUPTED` and returns.

### 5. Collect the two CSVs

- **Consumer (QEMU)**: written to the `output-path` device property (default
 `./output.csv` on the host). One row per completed packet: per-packet
 `PerPacketEvents` + the consumer-side `PerSideEvents`.
- **Producer (guest)**: written by the run loop to the path in
 `hcp_run_config` (see `test.py`). Same column meaning, producer side.

TSC values in both files are on the **same timeline** only because the
consumer applied `KVM_VCPU_TSC_OFFSET` (see
`skills/qemu/qemu-kvm-and-tsc`). If you add a new consumer-side output
writer, replicate that subtraction.

### 6. Plot

```bash
python3 contrib/producer-consumer/tools/plot_timeline.py \
   --consumer ./output.csv \
   --producer guest_run.csv
```

The plot is a timeline (x = TSC ticks from run start, y = side/packet id);
the interesting quantity is the **gap** between a producer commit and the
matching consumer commit, which is the handoff latency. To isolate a single
component, ablate one cost at a time via the `costs` field (e.g. only
`yield_cost` non-zero) — this is the documented experiment pattern.

### 7. Debug loop

- Host side: `dmesg`-equivalent is QEMU stderr; add `-D qemu.log -d guest_errors`
 if a device misbehaves. `strace -e ioctl,eventfd` on QEMU shows ioeventfd
 activity.
- Guest side: `dmesg | tail` after `insmod` (probe log, MSI-X line);
 `perf record -g -p <pid>` around the run; `ftrace` on the IRQ handler.
- If numbers look wrong, first suspect (in order): pinning, TSC offset,
 stale `.ko` against a new QEMU (ABI mismatch), wrong `queue_len`.

## Common problems

| Symptom | Likely cause / fix |
|---|---|
| Device absent in guest `lspci` | QEMU not rebuilt after `hw/misc/meson.build`
change; run `ninja -C build`. |
| `insmod: Unknown symbol` | `KDIR` does not match guest `uname -r`. Rebuild module
against the right tree. |
| `ioctl` returns immediately, no data | Peer never reached READY: check both
status registers; one side likely failed realize/probe. |
| CSV latencies all ~0 | TSC offset not applied (consumer) or both sides on the
same core with a broken busy-wait. |
| `ioctl` blocks forever | `run_lock` held by a previous uninterruptible run; kill
the previous caller first (single-run-by-design). |

## Related skills

- `skills/qemu/qemu-device-model` — what the rebuilt device exposes.
- `skills/qemu/qemu-kvm-and-tsc` — why the CSVs are comparable.
- `skills/misc/spsc-shared-memory` — what the CSV rows encode.
- `skills/kernel-dev/guest-pci-driver` — the module you are `make modules`-ing.
