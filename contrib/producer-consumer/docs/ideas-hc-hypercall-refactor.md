# Idea (deferred): HC host/guest integration via real hypercalls / VT-x/AMD-V / KVM

Status: **deferred — recorded on request, not approved for implementation.**
Pick this up in a future planning round. The shipping design stays the
emulated MMIO register doorbell in `hc-common/abi.h`.

## What was proposed

Refactor the hypercall (HC) transport so the host↔guest link uses real
virtualization mechanisms instead of the emulated MMIO register doorbell:

- **Real hypercalls** — replace guest `writel`/`readl` doorbell and status
  writes with VMCALL-based hypercalls delivered to the host (KVM).
- **VT-x/AMD-V hardware extensions** — use the hardware virtualization
  interface (VMCS/VMCB, VMEXIT) for the fast path rather than QEMU's
  emulated register file.
- **KVM integration** — extend the KVM path this fork already uses
  (ioeventfd, MSI-X delivery through KVM, vCPU TSC offset, vCPU threading)
  so the doorbell/notify crosses the host/guest boundary through KVM
  primitives rather than QEMU's device model.

## Why it was considered

The current HC transport crosses the host/guest boundary through QEMU's
emulated PCI register file (BAR0 MMIO) + ioeventfd + MSI-X. A
hypercall/VMX-based path would move the fast path onto the hardware
virtualization extension and KVM, cut the emulated-register hop, and make
the "host/guest" split explicit (producer = guest, consumer = host).

## Rough scope if picked up

- `hc-common/abi.h` — register map becomes hypercall ids / VMCS fields.
- `hc-producer/hc-producer.c` (guest) — `writel`/`readl` → VMCALL
  hypercall invocations; doorbell → hypercall.
- `hw/misc/hc-consumer.c` (host) — QOM/PCI memory regions → KVM hypercall
  handler / vCPU run-loop integration.
- Larger ABI change than the current register map; `HC_ABI_VERSION` moves
  beyond 1.x.
- New coverage under `skills/qemu/qemu-kvm-and-tsc` for the hypercall path.

## Constraints to respect

- `core/` stays header-only and ABI-pinned; `TransportOps`/`RuntimeOps`
  trait pattern unchanged.
- TSC remains the only clock; the KVM TSC offset keeps host/guest TSCs
  aligned before the CSV is written.
- The bidirectional `exchange_handshake` (as in SC/IPC) must survive the
  refactor.
- `hc-producer.c` kernel build rules: `READ_ONCE`/`WRITE_ONCE`/`smp_*`,
  `pcim_*`, `misc_register_*`, no C11 atomics or userspace libc idioms.
- Upstream policy: this is a QEMU-fork surface, not upstream.
