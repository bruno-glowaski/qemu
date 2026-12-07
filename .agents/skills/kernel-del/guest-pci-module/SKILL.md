---
name: guest-pci-module
description: Skill for writing/modifying the out-of-tree guest kernel PCI driver that talks to this fork's emulated QEMU device (hc-producer). Use when touching probe/remove, BAR iomaps, MSI-X, the /dev miscdevice + ioctl, the in-caller run loop, or its build. Activates on queries about pcim_iomap_regions, pci_enable_msix, misc_register, HCP_IOCTL_RUN, wait_event_interruptible, "make modules" KDIR, or "why does insmod fail / the run hang".
---

# Out-of-tree guest PCI module (the producer half)

## Purpose

Describe the guest kernel module in
`contrib/producer-consumer/hc-producer/hc-producer.c` — how it binds to the
emulated PCI device, maps the BARs, wires MSI-X, exposes `/dev/hc-producer`,
and runs the producer loop in the calling context — so it can be modified or
rebuilt correctly.

## Triggers

- "Modify / debug the guest kernel module (hc-producer)"
- "How are the BARs mapped and how do they line up with QEMU?"
- "How does the MSI-X vector wake the run loop?"
- "How does `/dev/hc-producer` + `HCP_IOCTL_RUN` start a run?"
- "insmod fails / the run hangs — where do I look?"

## Workflow

### 1. Skeleton

- `Makefile`: standard out-of-tree `obj-m := hc-producer.o`; build with
 `make modules KDIR=<guest-linux-src>`. `KDIR` must match the guest's
 running kernel or `insmod` fails with `Unknown symbol`.
- `struct pci_driver hc_driver = { .probe, .remove, .id_table = hc_ids }`
 with `MODULE_DEVICE_TABLE(pci, hc_ids)` and
 `hc_ids[] = { PCI_DEVICE(HCC_VENDOR_ID, HCC_DEVICE_ID), ... }`.
- `miscdevice` for `/dev/hc-producer`; `wait_queue_head` + `run_lock`
 (mutex) so exactly one run executes at a time.

### 2. Probe (order matters; mirror of the QEMU realize)

`hc_producer_probe` does, in order:

1. `pcim_enable_device(pdev)` — use `pcim_*` so removal is automatic.
2. `pcim_iomap_regions(pdev, bars, name)` for **BAR0 (regs), BAR1 (MSI-X
  table), BAR2 (shared RAM)**; get pointers via `pcim_iomap_table(pdev)[n]`.
3. Read `HC_REG_SHARED_SIZE` (BAR0) to learn the ring size; `spsc_queue_init`
  on the BAR2 pointer.
4. Enable MSI-X: request **one** vector (`pci_alloc_irq_vectors` /
  `pci_enable_msix_range`) and register the handler.
5. Register the `miscdevice`, init the waitqueue and `run_lock`.

The BAR meanings are fixed by `hc-common/abi.h` and must match
`hw/misc/hc-consumer.c` exactly:

| BAR | QEMU region | Guest use |
|---|---|---|
| 0 | `memory_region_init_io` + ioeventfd on `HC_REG_DOORBELL` | register window;
doorbell write |
| 1 | MSI-X table/PBA (`MSI_X_SIZE`) | MSI-X (managed by QEMU `msix_init`) |
| 2 | `memory_region_init_ram` (the ring) | `ioremap` -> `spsc_queue_init` |

### 3. MSI-X -> wake

The single IRQ handler (vector 0) is called by the consumer's
`msix_notify()`. The handler does **only** `wake_up_interruptible()` on the
run waitqueue (and sets the "interrupted/notifier" flag the run loop polls).
No heavy work in the handler; the run loop re-peeks after being woken (see
the peek-then-wait idiom in `c-lowlevel-concurrency`).

### 4. `/dev/hc-producer` + `HCP_IOCTL_RUN`

- `open()` returns an fd; the only meaningful operation is
 `ioctl(fd, HCP_IOCTL_RUN, &struct hcp_run_config)`.
- `hcp_run_config` carries `queue_len` and the `Costs` (yield/resume/work/
 notify) plus an output CSV path.
- The ioctl handler **runs the loop in the calling context** (not a new
 kernel thread): it takes `run_lock`, pins the current task to the chosen
 CPU (`set_cpus_allowed_ptr`), calls `run_producer()`, writes the CSV, and
 returns the `CompResult`. Because it runs in-caller, Ctrl-C (SIGINT) to the
 userspace caller interrupts it and yields `CRINTERRUPTED`.
- Single-run is by design (`run_lock`); a second concurrent `ioctl` blocks
 until the first finishes. That is expected, not a bug.

### 5. Wait/wake inside the run loop

The producer loop blocks on `wait_event_interruptible()` between packets (the
guest-side equivalent of the consumer's `poll()`). Wakers: the MSI-X handler
(a packet was consumed / doorbell) and the status register reaching CLOSED.
`wait_event_interruptible` returns non-zero on signal (Ctrl-C) — map that to
`CRINTERRUPTED`.

### 6. Build / iterate loop

```bash
cd contrib/producer-consumer/hc-producer
make modules KDIR=/path/to/guest/linux-sources
# copy hc-producer.ko into the guest, then:
rmmod hc-producer 2>/dev/null
insmod hc-producer.ko
dmesg | tail                 # probe log, MSI-X line, /dev node
python3 test.py              # or any ioctl(HCP_IOCTL_RUN) caller
```

### 7. Change checklist (guest module)

- Any `hc-common/abi.h` / `core/*.h` change -> rebuild the module **and**
 QEMU (ABI is shared).
- Keep the run loop in the caller context; do not fork a kernel thread.
- Keep `run_lock` + single waitqueue; do not add a second wake path without
 also handling its spurious-wakeup re-peek.
- New BAR/register use must match the QEMU `realize` and the ioeventfd/MSI-X
 wiring (see `qemu-device-model`).

## Common problems

| Symptom | Likely cause / fix |
|---|---|
| `insmod: Unknown symbol` | `KDIR` != guest `uname -r`; rebuild against the right
tree. |
| Probe fails, no `/dev/hc-producer` | A BAR failed to `pcim_iomap_regions` (device
not fully realized in QEMU) or PCI id mismatch. Check `dmesg`. |
| IRQ handler never fires | MSI-X vector not enabled/claimed, or QEMU `msix_notify`
not called (consumer not committing). |
| `ioctl` blocks forever | `run_lock` held by a prior uninterruptible run; kill the
previous caller first. |
| CSV latencies wrong | TSC offset not applied on the QEMU side, or the run thread
not pinned. |
| `rmmod` hangs | A run is still in progress (in-caller loop); interrupt the caller
first. |

## Related skills

- `skills/qemu/qemu-device-model` — the QEMU side the BARs/MSI-X must match.
- `skills/qemu/qemu-kvm-and-tsc` — MSI-X delivery and TSC offset.
- `skills/misc/spsc-shared-memory` — what lives in BAR2.
- `skills/misc/c-lowlevel-concurrency` — wait/wake and
 signal/exit idioms the run loop uses.
