---
name: qemu-device-model
description: QEMU device-model skill for writing or modifying in-tree QEMU devices. Use when adding a new device, touching QOM TypeInfo/class_init/realize, memory regions, PCI BARs, ioeventfd, or MSI-X in QEMU. Activates on queries about TypeInfo, class_init, memory_region_init_*, pci_register_bar, msix_init, DEFINE_PROP, realize/unrealize, or "how does a QEMU device register with the system".
---

# QEMU Device Model (QOM / PCI / memory regions)

## Purpose

Describe the anatomy of an in-tree QEMU device — object type registration,
class construction, realize/unrealize lifecycle, properties, memory regions,
PCI BARs, ioeventfd, and MSI-X — using this fork's `hw/misc/hc-consumer.c`
as the canonical worked example, so an agent can modify or add a device
without re-deriving the plumbing.

## Triggers

- "Add / modify a QEMU device (or `hw/misc/...`)"
- "How does `hc-consumer.c` register its PCI BARs?"
- "Where does the doorbell ioeventfd get wired?"
- "How does a QEMU device expose a property via `-device ...,prop=...`?"
- "Why does `realize` run on a QEMU thread, and what must not block there?"

## Workflow

### 1. Anatomy of an in-tree device (`hc-consumer.c` as reference)

A QEMU device is four pieces wired together:

| Piece | `hc-consumer.c` location | Role |
|---|---|---|
| `struct HCConsumer` | top of file | instance state (RAM region, MSIX region,
`atomic_uint32_t cons_status`, `QemuThread worker_thread`, `EventBuffer events`,
event notifiers `doorbell`/`interrupt` |
| `static const Property hc_consumer_properties[]` | near end | `-device
hc-consumer,<prop>=...` surface; each property is a `DEFINE_PROP_...` entry that
lands in `HCConsumerConfig` |
| `static void hc_consumer_class_init(ObjectClass *oc, const void *data)` | middle
| fills `DeviceClass` (realize/unrealize), `PCIDeviceClass`
(`vendor_id=HCC_VENDOR_ID`, `device_id=HCC_DEVICE_ID`), and registers
`hc_consumer_properties` via `device_class_set_props` |
| `static const TypeInfo hc_consumer_type` + `type_init(hc_consumer_type_init)` |
bottom | publishes `TYPE_HC_CONSUMER` with `.parent = TYPE_PCI_DEVICE`,
`.instance_size = sizeof(HCConsumer)`, `.class_init`, `.instance_init` (zero-fill via
`OBJECT_CHECK`), and `.interfaces = { INTERFACE_CONVENTIONAL_PCI_DEVICE }` |

Rules of thumb:

- **Parent choice determines the base class.** For a PCI device use
 `TYPE_PCI_DEVICE`; for a `sysbus` (non-PCI) device use
 `TYPE_SYS_BUS_DEVICE`. The parent's fields must be the first member of the
 instance struct (`HCConsumer` starts with `PCIDevice parent`).
- **`class_init` vs `instance_init`.** Class-level state (vtable pointers,
 property table) goes in `class_init`; per-instance state goes in
 `instance_init` (called once per device instance before `realize`).
- **`realize` is the constructor.** It runs during machine init on the main
 QEMU thread, after `-machine`/`-device` parsing. Everything the device owns
 (memory regions, RAM, notifiers, threads) must be allocated here.
- **`unrealize` is the destructor.** It must release in reverse order.
 `hc-consumer.c` tears down in this order: thread join → `msix_uninit` →
 `memory_region_del_eventfd` (doorbell) → RAM region → event notifiers →
 `events`.
- **Never block in `realize`.** QEMU's main loop must return to the dispatcher.
 `hc-consumer.c` does not `malloc` lazily; it allocates up front and starts
 the worker thread *last*, after all regions and notifiers exist.

### 2. Memory regions: three flavors, three uses

| API | Backing | Used for |
|---|---|---|
| `memory_region_init_io(&mr, obj, &io_ops, size, name)` | MMIO callback table
(`MemoryRegionIOOps`) | Device **registers** (BAR0 in HC: `hc_reg_read/write`). |
| `memory_region_init_ram(&mr, &mr_ram, ptr, size, name)` | Host RAM buffer
(QEMU-allocated, or `mr->ram_block` if `MemoryRegionInit.with_omitted`) | **Shared
data** the guest mmaps (BAR2 in HC: the `SPSCQueue`). |
| `memory_region_init(&mr, obj, name, size, false)` | none (pure container) |
**MSI-X table** region (BAR1 in HC) — QEMU manages contents via `msix_init`. |

Key invariants:

- `memory_region_init_ram` exposes a host pointer to the guest via KVM
 (rmap in `KVM_MEM_USER`); the guest sees it as *physical* RAM. The pointer
 returned by `memory_region_get_ram_ptr(&shared)` is the same pointer the
 guest kernel's `ioremap(BAR2)` returns. **This is the entire producer↔
 consumer channel — do not copy through it.**
- `memory_region_add_eventfd(&mr, offset, size, write_only, target, &e)`
 turns a write (or read) to `mr` at `offset` of width `size` into an
 `eventfd`-based **ioeventfd**. QEMU passes the eventfd to KVM, and KVM
 injects it into the guest MMIO path so that a guest MMIO write *directly*
 increments the eventfd with zero VM exit. `hc-consumer.c` uses this for
 `HC_REG_DOORBELL`:
 ```
 memory_region_add_eventfd(&regs, HC_REG_DOORBELL, 4, false, 0, &doorbell);
 ```
 (note `write_only=false` here because the producer also *reads* the register
 at reset; in pure doorbell use, `write_only=true` is cheaper).
- `ioeventfd` is one-way: guest → QEMU. The other direction (QEMU → guest
 interrupt) is MSI-X, wired through `msix_notify()`.

### 3. PCI BARs

`pci_register_bar(pdev, n, type, &mr)` attaches memory region `mr` to PCI
BAR `n`. The `type` is built from:

- `PCI_BASE_ADDRESS_SPACE_MEMORY` (vs. `PCI_BASE_ADDRESS_SPACE_IO`),
- `PCI_BASE_ADDRESS_MEM_PREDECODE` (vs. `PCI_BASE_ADDRESS_MEM_PREFETCH`),
- `PCI_BASE_ADDRESS_MEM_TYPE_64` for 64-bit BARs (not used here).

`hc-consumer.c` registers:

| BAR | type | Region | Purpose |
|---|---|---|---|
| 0 | MEM, non-prefetch | `regs` (io) | Register window: `HC_REG_*` |
| 1 | MEM, prefetch | `msix` (init) | MSI-X table + PBA (size `MSI_X_SIZE`) |
| 2 | MEM, prefetch | `shared` (RAM) | `SPSCQueue`
(`calculate_spsc_queue_size(queue_len)`) |

**BAR size rule**: for `memory_region_init_ram`, the size you pass is the
guest-visible size; for the io register window it is the register map span
(`HC_REG_DOORBELL + 4` in this codebase). For MSI-X, the size is
`MSI_X_SIZE` (table + pending-bit-area); QEMU's `msix_init()` owns the
contents, the region is a pure placeholder.

**Prefetchable BAR for RAM**: `PCI_BASE_ADDRESS_MEM_PREFETCH` lets the guest
CPU cache reads of BAR2 — required so the consumer's TSC-measured reads do
not pay an uncached MMIO penalty. Non-prefetchable is correct for MMIO
register BARs.

### 4. MSI-X (device → guest interrupt)

```
msix_init(pdev, nr_vectors, &msix_region, errp);     // allocate region
vector = msix_vector_use(pdev, 0);                   // claim vector 0
msix_notify(pdev, vector);                          // fire it (in consume path)
msix_vector_unuse(pdev, vector);                    // on unrealize
msix_uninit(pdev);                                  // on unrealize
```

`msix_notify` is what `hc-consumer.c` calls from the `consume()` worker to
tell the guest "a packet was committed". It is safe to call from any thread
(QEMU internally routes it to the main loop / KVM). The guest kernel driver
requests the vector with `pci_alloc_irq_vectors`/`pci_enable_msix_range`
and registers a handler that (in `hc-producer.c`) wakes the waitqueue for
the `HCP_IOCTL_RUN` user.

### 5. Properties: the `-device` surface

`hc_consumer_properties[]` uses `DEFINE_PROP_*`. Three rules:

- **Offset must match the struct field** (`offsetof(HCConsumer,
config.queue_len)`).
- The type of the `Property` (`DEFINE_PROP_UINT32`, `_STR`, `_BOOL`, `_U64`)
 is the guest-visible type. There is no automatic conversion: pick the
 C type that matches the on-wire meaning.
- `DEFINE_PROP_LINK` is available but unnecessary here; every field is plain
 value data.

New property recipe: add field to `HCConsumerConfig`, add a `DEFINE_PROP_*`
to `hc_consumer_properties[]`, and (if it influences memory size) recompute
in `realize` *before* any `memory_region_init_*` call.

### 6. Threading model inside a device

QEMU devices may run helper threads, but:

- The thread must be created with `qemu_thread_create(&th, name, fn, arg, errp)`
 (not `pthread_create`) so QEMU can account for it and join on unrealize.
- `hc-consumer.c` names the worker `qemu-runtime-worker` and pins it via
 `qemu_thread_set_affinity` (see the "CPU pinning" invariant in `AGENTS.md`).
- The thread may call `msix_notify` and `atomic_*` primitives on shared
 state; it must **not** call `memory_region_*` mutators or `error_setg`
 after realize completes (those are not thread-safe from a device thread).
- Cross-thread signals: `hc-consumer.c` uses two `EventNotifier`s —
 `doorbell` (ioeventfd-backed, guest writes) and `interrupt` (a QEMU-side
 `event_notifier_set(&interrupt)` on the close path) — and a `poll()` on
 their fds in `wait_until`. This is the QEMU-idiomatic "wait on an fd"
 pattern; prefer it over busy spin on a QEMU thread.

### 7. Realize / unrealize checklist (copy/paste for a new device)

```
realize (ordered):
 1. allocate per-instance struct fields (config copied from props)
 2. build io region + attach ioeventfd (if any)
 3. init RAM region (if any) — compute size from props
 4. msix_init + msix_vector_use (if any)
 5. pci_register_bar(0..N) in the same order as BAR numbers
 6. allocate notifiers/threads
 7. start worker thread last
unrealize (reverse):
 1. join thread
 2. msix_vector_unuse + msix_uninit
 3. memory_region_del_eventfd (if any)
 4. free RAM region / regions
 5. free notifiers / buffers
```

## Common problems

| Symptom | Likely cause |
|---|---|
| Guest reads BAR2 as zeros even though `memory_region_init_ram` succeeded | BAR2
registered after the guest probed the BAR, or size mismatch with
`calculate_spsc_queue_size` — re-check BAR registration order in `realize`. |
| `ioeventfd` never fires | `memory_region_add_eventfd` offset/size disagrees with
the guest write, or the eventfd was not created with `event_notifier_init` before
being passed in. |
| MSI-X vector never observed in guest | Guest driver did not claim vector 0
(`msix_vector_use`), or driver enabled MSI-X with `nvec=0`. |
| `hc-consumer` does not appear in guest `lspci` | You added the source to
`system_ss` instead of `i386_ss`; the device is only built into x86 targets. See
`hw/misc/meson.build:45`. |
| Realize aborts mid-way, device half-constructed | An `error_setg` path skipped a
later `goto out_N` label; ensure every allocated resource has a matching cleanup
label. |

## Related skills

- `skills/qemu/qemu-build-and-run` — build, boot, and run this device.
- `skills/qemu/qemu-kvm-and-tsc` — the KVM-side of ioeventfd / MSI-X / TSC.
- `skills/misc/spsc-shared-memory` — what lives in BAR2.
- Upstream QEMU docs: `docs/system/pci/`, `docs/system/memory-regions`,
 `hw/pci/`, `include/hw/pci/msi.h` (MSI-X), `include/exec/memory.h`
 (memory regions), `docs/interop/ioeventfd.rst`.
