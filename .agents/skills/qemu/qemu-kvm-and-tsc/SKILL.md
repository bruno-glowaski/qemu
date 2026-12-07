---
name: qemu-kvm-and-tsc
description: "QEMU/KVM integration skill for the paths this fork actually uses: KVM ioeventfd, MSI-X delivery through KVM, vCPU TSC offset, and QEMU helper-thread scheduling. Use when reasoning about guest-to-QEMU or QEMU-to-guest notification, TSC-based timing that crosses the host/guest boundary, or what a QEMU device worker thread may call. Activates on queries about ioeventfd, msix_notify, KVM_GET_DEVICE_ATTR, KVM_VCPU_TSC_OFFSET, rdtsc, or \"how does a guest MMIO write reach QEMU without a VM exit\"."
---

# QEMU <-> KVM: ioeventfd, MSI-X, TSC, and helper threads

## Purpose

Explain the four KVM-facing mechanisms this fork depends on, with
`hw/misc/hc-consumer.c` and
`contrib/producer-consumer/hc-producer/hc-producer.c` as the worked example:
**ioeventfd** (guest MMIO write -> eventfd, no VM exit), **MSI-X** (QEMU ->
guest interrupt through KVM), **TSC offset** (host/guest `rdtsc` alignment),
and **QEMU helper-thread scheduling** (what a device worker thread may and
may not call).

## Triggers

- "How does the guest doorbell reach the QEMU consumer thread?"
- "Why is `msix_notify` the only QEMU->guest interrupt path here?"
- "How do host and guest TSCs get aligned for cross-VM timing?"
- "What is a QEMU helper thread allowed to call?"
- "Where does `KVM_GET_DEVICE_ATTR` / `KVM_VCPU_TSC_OFFSET` come from?"

## Workflow

### 1. Two notification channels, one direction each

```
guest --(MMIO write to HC_REG_DOORBELL)--> ioeventfd --> consumer thread
guest <-(LAPIC IRQ, MSI-X vector 0)----------------- msix_notify()
```

- **Guest -> QEMU** is an `eventfd`. `memory_region_add_eventfd()` in QEMU
 installs a KVM irqfd/fast-path so that a matching guest MMIO write
 increments the eventfd inside the KVM MMIO path, **without a VM exit to
 userspace**. The consumer thread is blocked in `poll()` on that eventfd;
 the write wakes it.
- **QEMU -> guest** is MSI-X vector 0. `msix_notify(pdev, 0)` posts the
 interrupt into the in-kernel LAPIC via KVM; no userspace involvement. The
 guest handler in `hc-producer.c` calls `wake_up_interruptible()` on the
 run waitqueue.

Both directions are **edge-triggered** (one eventfd increment per doorbell
write; one MSI-X delivery per `msix_notify`). That is why both `core`
run loops use the "peek; if none, wait" structure, and why a missed wakeup
is recoverable by re-peeking after any wait returns.

### 2. TSC alignment: why `KVM_VCPU_TSC_OFFSET` exists here

`rdtsc` is monotonic per physical core but not synchronized between the QEMU
process (host userspace) and the guest vCPU unless the TSC offset is applied.
QEMU exposes it as a KVM device attribute; `hc-consumer.c` reads it once:

```c
struct kvm_vcpu_tsc_offset off = { .offset = 0 };
kvm_vcpu_ioctl(first_cpu, KVM_GET_DEVICE_ATTR,
              KVM_VCPU_TSC_OFFSET, &off);
```

The consumer subtracts (or adds, per KVM sign convention) this offset before
writing the CSV so that host-side and guest-side `rdtsc` samples land on the
same timeline. Without it, every consumer timestamp is off by the guest's
boot-time TSC offset (typically seconds to minutes).

Rules:

- `KVM_GET_DEVICE_ATTR` here is **read-only**; do not write the offset from a
 device thread.
- The offset is per-vCPU. This fork pins both sides to CPU 0 (see
 `AGENTS.md` invariants), so `first_cpu` is correct. If you ever pin the two
 sides to different vCPUs, you must read both vCPUs' offsets.
- Do not "resync" TSC by sampling host and guest at the same wall-clock
 moment. The offset is a constant; applying it at write time is the only
 correct approach.

### 3. QEMU helper-thread contract

A thread created with `qemu_thread_create()` (this fork: `qemu-runtime-worker`)
is:

- **May call**: `atomic_*` wrappers on shared state, `msix_notify()`,
 `event_notifier_init/set/test_and_clear/cleanup`, `poll()`/`select()` on
 notifiers, `qemu_mutex_*` on locks it owns, `error_setg` **only before**
 the thread is joined.
- **Must not call**: `memory_region_*` mutators or `pci_*` mutators after
 realize (not thread-safe), anything that requires the main-loop AIO context
 (`qemu_bh_schedule`, `aio_poll`, ...).
- **Must be joined** in unrealize via `qemu_thread_join()`. Leaking the join
 frees the RAM region and MSI-X state out from under a live thread.
- **Must not hold the BQL** (big QEMU lock) across `poll()`/`read()` on a
 device fd. `hc-consumer.c`'s `wait_until` path never takes the BQL, which
 is what keeps the rest of QEMU running while the consumer waits.

### 4. Scheduling / pinning

QEMU exposes `qemu_thread_set_affinity()`; the guest pins via
`sched_setaffinity()` inside `LinuxRuntime::pin_cpu`
(`contrib/producer-consumer/linux-kernel/common.h`). Both sides must be
pinned **before** the first timed section. Changing one side's affinity after
timing has started makes the paired CSV rows incomparable (different core =>
different TSC phase and frequency).

### 5. What `ioeventfd` is not

- It is **not an interrupt**; it is an eventfd. The guest performs a normal
 MMIO write; KVM increments the count in the MMIO fast path.
- It is **one-way** (guest -> QEMU). The reverse direction is MSI-X here.
- `write_only=false` (as used for `HC_REG_DOORBELL`) still only accelerates
 **writes**; reads of that register still exit. The flag is false here
 because the guest driver also reads the register back at init.

### 6. Failure modes and how to observe them

| Symptom | Check |
|---|---|
| Guest doorbell write, consumer never wakes | `perf kvm stat` / KVM debug: is the
MMIO write on the fast path? If not, the ioeventfd was registered at the wrong offset
or on the wrong region, or the eventfd was created after `memory_region_add_eventfd`.
|
| `msix_notify` fires, guest IRQ handler not called | Guest driver enabled MSI-X
with 0 vectors, or vector 0 was already claimed by another driver. |
| Host and guest TSC differ by ~guest boot offset | The CSV writer skipped the
`KVM_VCPU_TSC_OFFSET` subtraction. |
| Consumer thread appears to hang at boot | It is usually waiting on the ready
barrier: producer not yet READY. Confirm both sides' status registers in the guest
(`devmem` on BAR0 or the module's debugfs/`dmesg`). |
| Latency numbers have a constant ~ms floor | Producer/consumer not pinned, or
pinned to different cores. |

Observation tooling:

- `perf kvm stat record/report` on the host for exit counts; a healthy run
 has **no** exits attributable to the doorbell MMIO.
- In the guest: `perf record` around the ioctl run, `ftrace` on the
 `hc-producer` IRQ handler, `dmesg` for probe/MSI-X lines.
- TSC-offset sanity: one `rdtsc` pair straddling a known `msleep(1)` in the
 guest, compared to the CSV's `wait` deltas, should differ only by the
 measured sleep.

## Related skills

- `skills/qemu/qemu-device-model` — the QEMU side of the same device.
- `skills/qemu/qemu-build-and-run` — how to build, boot, and run.
- `skills/misc/spsc-shared-memory` — the data shared over BAR2.
- `skills/misc/c-lowlevel-concurrency` — the wait/signal
 idiom on both sides.
- Upstream docs: `docs/interop/ioeventfd.rst`, `hw/intc/` (in-kernel
 interrupt controllers), `include/standard-headers/linux/kvm.h` (attr ids).
