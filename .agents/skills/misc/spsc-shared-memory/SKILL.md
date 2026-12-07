---
name: spsc-shared-memory
description: Skill for reasoning about the lock-free single-producer/single-consumer ring in contrib/producer-consumer/core. Use when modifying SPSCQueue or Packet, changing an index or signal field, adding a transport, or debugging cross-process visibility/ordering of the shared ring. Activates on queries about SPSCQueue, spsc_queue_init, peek/commit, au32/au64/ab, the _Static_assert layout, or "how does the producer hand a packet to the consumer without a lock".
---

# Lock-free SPSC ring over shared RAM

## Purpose

Explain the shared-memory ring in `contrib/producer-consumer/core/common.h`
and how it is *meant* to be extended. This is the most fragile part of the
fork: it is compiled independently into two processes (QEMU host userspace
and the guest kernel) and its layout is a frozen ABI pinned by
`_Static_assert`.

## Triggers

- "Add a field to the shared queue / to `Packet`"
- "Why is `head` at offset 0 and `tail` at offset 64?"
- "How does a producer hand a packet to a consumer without a lock?"
- "Why are there `request_signal` / `wait_until` if it is already SPSC?"
- "I changed a struct and now guest and QEMU disagree — what broke?"

## Workflow

### 1. The layout (from `core/common.h`, pinned by `_Static_assert`)

| Offset | Field | Written by | Read by |
|---|---|---|---|
| 0   | `head` (u64) | consumer | producer |
| 64  | `tail` (u64) | producer | consumer |
| 128 | `consumer_needs_signal` | producer | consumer |
| 192 | `producer_needs_signal` | consumer | producer |
| 256 | `len` (u64) | set once at init | both |
| 320 | `buffer[0..]` (`Packet` array) | producer writes, consumer reads | both |

`Packet` is exactly one 64-byte cache line (`_Static_assert(sizeof(Packet)
== 64)`), currently holding a `u32 value` plus padding.

### 2. Ownership is the whole design

Each index is written by **exactly one** side. Each side reads the other's
index **only** through an acquire load (`au64_load_acquire`). The signal
bools are written by the side that is *about to wait* and read by the side
that is *about to commit*. No field is ever written by both sides. If you
find yourself wanting one side to "help" advance the other's index, the SPSC
assumption is broken — you need a different design (MPMC, or a mutex), not a
patch.

### 3. The peek/commit protocol (both sides, mirrored)

Consumer (`core/consumer.h`, `run_consumer`):

```c
for (;;) {
   bool has = spsc_queue_peek_pop(q);            // read tail (acquire)
   if (!has) {
       spsc_queue_request_signal_for_consumer(q);  // set bool (relaxed)
       transport.wait_until(...);                  // poll() / wait_event
       spsc_queue_clear_signal_for_consumer(q);
       continue;                                  // re-peek; may be spurious
   }
   Packet *p = &q->buffer[head % len];
   events.timing = read_tsc();
   u32 value = p->value;
   spsc_queue_commit_pop(q);                    // au64_store_release(head+1)
   if (producer_needed_signal) clear it;        // peer is about to wait
   transport.notify(...);                      // MSI-X
}
```

Producer (`core/producer.h`) is the exact mirror: `peek_push` reads `head`
(acquire); `commit_push` release-stores `tail`; its notify goes through
`HC_REG_DOORBELL` instead of MSI-X.

Invariants:

- **peek never mutates.** Any number of peeks are safe; only commit changes
 state. That is what makes "re-peek after a wait" the universal recovery from
 spurious wakeups.
- **commit is a release store to a single u64.** That store is the
 *publication* event: everything written before it (the packet data) is
 visible to a peer that acquire-loads the new index.
- **one writer per index.** Never let both sides write `head` or both write
 `tail`.

### 4. Memory ordering, precisely

- Producer: plain stores to `Packet` fields -> `au64_store_release(tail)`.
 Consumer: `au64_load_acquire(tail)` -> read `Packet`. This acquire/release
 pair is the **only** ordering that matters on the data path.
- Consumer: `au64_store_release(head)` tells the producer "slot is free";
 producer's `au64_load_acquire(head)` in `peek_push` is the matching pair.
 This is what bounds the ring (you cannot overwrite a slot the consumer has
 not consumed).
- Signal bools are **relaxed** on both ends. They carry no data dependency;
 their only job is "wake the waiter". A torn or late observation is harmless
 because the post-wait re-peek re-checks the index.

### 5. Signal/wait handshake

`request_signal_for_X` is a relaxed store of `true`; `wait_until` blocks
until the eventfd/waitqueue is serviced; `clear_signal_for_X` is a relaxed
store of `false`. The correct sequence on the waiting side is:
request_signal -> wait -> clear -> **re-peek**. The re-peek is mandatory; the
signal is only a hint that *someone* committed, not a guarantee that *this*
slot is ready.

### 6. Userspace/kernel duality (do not break)

`core/core.h` provides `au32_*`/`au64_*`/`ab_*` that map to:

| Wrapper | Userspace (`!KERNEL`) | Kernel (`KERNEL`) |
|---|---|---|
| `au64_load_relaxed` | `atomic_load_explicit` (relaxed) | `READ_ONCE` |
| `au64_load_acquire` | `atomic_load_explicit` (acquire) | `smp_load_acquire` |
| `au64_store_release` | `atomic_store_explicit` (release) | `smp_store_release` |
| `ab_*` | `stdatomic.h` `_Bool` | `READ_ONCE`/`WRITE_ONCE` on `bool` |

In the kernel build there are **no C11 atomics**; ordering is emulated with
`READ_ONCE`/`WRITE_ONCE` (tearing) plus `smp_*` barriers (ordering). If you
write raw `stdatomic.h` in a `core/` header it will not compile for the guest
module. Keep all shared access behind the wrappers.

### 7. Cache-line design (why the offsets are what they are)

- `head` (0) and `tail` (64) are on **separate** lines: they are written by
 different cores on every iteration; sharing a line would cause false
 sharing and kill the whole experiment.
- The two signal bools are on separate lines (128 / 192) for the same reason.
- `buffer` is 64-byte aligned (offset 320) and each `Packet` is one line, so a
 single packet read/write touches exactly one cache line — no partial-line
 prefetch noise in the TSC sample.
- Do not "compact" the struct. The `_Static_assert`s exist to catch anyone
 who does.

### 8. Timing primitives

- `read_tsc()` is the only clock on the hot path (`lfence; rdtsc` userspace,
 kernel `rdtsc()`).
- `mbarrier()` (`__asm__ volatile("" ::: "memory")`) is a **compiler**
 barrier used around `read_tsc()` so the compiler cannot move the TSC read
 across the measured section.
- Cost busy-waits (`yield/resume/work/notify`) are measured as
 `read_tsc()` deltas and stored in `Costs` (all `tsc_t`, i.e. 64-bit on
 x86-64).

### 9. How to extend safely

1. Add the field in `Packet` or `SPSCQueue` in `core/common.h`.
2. If it changes any size/offset, update the `_Static_assert`s (or add new
  ones) and **bump `HC_ABI_VERSION`** in `hc-common/abi.h`.
3. Rebuild **both** the QEMU tree and the guest module; a one-sided rebuild
  silently desynchronizes the two.
4. If the new field is read by one side and written by the other, access it
  only through the `au*` wrappers with at least acquire/release on the
  index commit.

## Common problems

| Symptom | Likely cause |
|---|---|
| Consumer sees garbage/zero `value` | Producer wrote the data *after* the release
store, or a raw (non-wrapped) access is tearing. |
| Consumer spins forever, no packets | `queue_len`/`len` mismatch between the two
builds (stale `.ko` or stale QEMU). |
| Duplicated or skipped packets | A second writer advanced an index, or commit
order changed. |
| Numbers jump after a "harmless" struct edit | ABI drifted between the two
processes; you rebuilt only one side. |
| High but constant latency | False sharing (someone put two hot fields on one
line) or both sides not pinned. |

## Related skills

- `skills/misc/c-lowlevel-concurrency` — the ordering/volatile
 vocabulary this ring is built from.
- `skills/qemu/qemu-device-model` — how the ring's RAM region is exposed (BAR2).
- `skills/kernel-dev/guest-pci-driver` — the guest side that mmaps BAR2.
- `skills/qemu/qemu-build-and-run` — rebuilding both sides together.
