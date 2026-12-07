---
name: c-lowlevel-concurrency
description: "General low-level C concurrency skill for the patterns this tree is built on: volatile vs atomics, memory-ordering vocabulary, compiler vs CPU barriers, the peek-then-wait idiom, TSC busy-wait cost measurement, CPU pinning, and signal-driven exit. Use when writing or reviewing any shared-memory or cross-thread code in the repo, not just the SPSC ring. Activates on queries about volatile, stdatomic vs READ_ONCE/smp, acquire/release, mbarrier/lfence, spin-wait loops, rdtsc timing, or \"is this access safe across threads/processes\"."
---

# Low-level C concurrency patterns

## Purpose

Give a shared reference for the concurrency idioms used throughout this fork
(the SPSC ring, the QEMU worker thread, the guest run loop, and any new
code). The goal is a single vocabulary so a review can say "this needs an
acquire" and both sides mean the same thing.

## Triggers

- "Is this variable safe to read from another thread/process?"
- "Do I need `volatile`, an atomic, or a barrier here?"
- "Why is there a `mbarrier()` around `read_tsc()`?"
- "How do I measure a busy-wait cost in cycles?"
- "How does the run loop exit cleanly on Ctrl-C / peer close?"

## Workflow

### 1. `volatile` vs atomics vs plain

- **`volatile`** only tells the *compiler* "do not optimize away this
 access". It says nothing about ordering, tearing, or other CPUs. Never use
 it as a synchronization primitive.
- **`stdatomic.h`** (userspace C11) gives ordered, tear-free accesses. This is
 what `au*`/`ab*` wrap when `!KERNEL`.
- **Kernel** has no `stdatomic.h`: use `READ_ONCE`/`WRITE_ONCE` (tearing) and
 `smp_rmb/smp_wmb/smp_mb` (ordering). The `au*`/`ab*` wrappers in
 `core/core.h` are the only place this fork picks between the two.
- **Plain** (non-volatile, non-atomic) access is fine *inside* a single
 thread, or for data published only by a properly ordered index commit.

Rule of thumb: if two threads (or two processes) can observe the same object,
route the access through the `au*`/`ab*` wrappers and reason about the
order, not about `volatile`.

### 2. Memory-ordering vocabulary

| Order | Meaning | Used for here |
|---|---|---|
| `relaxed` | No ordering vs other atomics | signal bools, "read my own" stats |
| `acquire` (on load) | Loads/stores after it are not reordered before it | reading
`head`/`tail` and then the `Packet` |
| `release` (on store) | Loads/stores before it are not reordered after it |
committing `head`/`tail` after writing the `Packet` |
| `seq_cst` | Total order, strongest | avoided on the hot path (slower) |

The data path uses exactly one acquire/release pair per direction (see the
SPSC skill). Everything else on the hot path is `relaxed`.

### 3. Compiler barrier vs CPU barrier

- `mbarrier()` = `__asm__ volatile("" ::: "memory")` — **compiler-only**
 barrier. It stops the compiler reordering `read_tsc()` across the measured
 section; it emits no instruction.
- `lfence` (in userspace `read_tsc()`) — a **CPU** instruction that stops
 x86 out-of-order execution around the TSC read so the timestamp is honest.
- `smp_rmb/smp_wmb/smp_mb` (kernel) — CPU barriers for ordering across
 CPUs.
- You need the compiler barrier *and* (for TSC honesty) the CPU instruction;
 neither alone is enough.

### 4. The peek-then-wait idiom (the shape of every wait in this tree)

```
peek; if not-ready:
   set "needs_signal" (relaxed)
   wait (poll / wait_event_interruptible)
   clear "needs_signal"
   re-peek            <-- mandatory; the wake is a hint, not a guarantee
```

"Re-peek after wait" is what makes spurious wakeups harmless. Do not replace
it with "trust the wake". This same shape appears in the SPSC loop, the
consumer `poll()`, and the guest `wait_event_interruptible`.

### 5. Measuring a busy-wait cost in cycles

```c
tsc_t t0 = read_tsc();
for (i = 0; i < N; ++i) { /* the thing, e.g. pause/yield loop */ }
mbarrier();
tsc_t t1 = read_tsc();
cost = t1 - t0;                 /* store into Costs (tsc_t fields) */
```

`mbarrier()` before `t1` is required (see §3). The `yield/resume/work/notify`
costs in `common.h` are exactly this, parameterized by the `costs` field in
the run config. To isolate one cost, zero the others in the config — that is
the experiment pattern, not a code change.

### 6. CPU pinning

Pin **before** the first timed section, then never migrate:

- QEMU: `qemu_thread_set_affinity()`.
- Guest kernel: `set_cpus_allowed_ptr()` / `sched_setaffinity()` (see
 `LinuxRuntime::pin_cpu`).
- Userspace: `pthread_setaffinity_np()`.

Timing taken on a migrating or unpinned thread is not comparable; treat
pinning as part of the measurement, not setup trivia.

### 7. Signals and clean exit

- A signal handler does the minimum: set a flag (atomic / `sig_atomic_t`).
 No allocation, no `printf`, no blocking calls in the handler.
- The run loop polls that flag (via the Runtime trait's `interrupted()` /
 `signal_pending`) and maps it to `CompResult::CRINTERRUPTED`.
- Exit codes: `CREND` (clean end), `CRCLOSED` (peer closed via status
 register), `CRINTERRUPTED` (signal). Always return one; the caller (ioctl /
 QEMU thread) depends on it.

### 8. The trait / fat-pointer pattern (`declare_trait` / `declare_impl`)

`core/core.h` defines a small C macro-based "trait" system:

- `declare_trait(Trait, OpsStruct)` creates the vtable-ish ops struct.
- `declare_impl(ImplName, Trait, ops_instance)` creates `ImplName` plus
 `ImplNameAs##Trait##Const` / `...##Mut` accessor types.
- Only the **Mut** pointer may call mutating ops; the **Const** pointer may
 not. `data` must be the first field of the impl struct (the cast assumes
 it).
- This is how `TransportOps` / `RuntimeOps` let the same `run_consumer` /
 `run_producer` loop work for HC (PCI/MSI-X) and SC (ioctl/mmap) transports.
 Adding a transport = a new `declare_impl`, not a new loop.

### 9. Cross-process shared memory: the ABI header rule

The header both sides include (`hc-common/abi.h`, `core/*.h`) **is** the
contract. Consequences:

- Any layout/offset/enum change is an ABI change: bump the version constant
 and rebuild both sides.
- Keep the header free of any process-specific state; only types, constants,
 and `_Static_assert`s.
- If the two sides start disagreeing at runtime, the first suspect is a
 one-sided rebuild against a changed header.

## Common problems

| Symptom | Likely cause |
|---|---|
| Torn 64-bit read (half-old/half-new) | Raw 64-bit access where a `au64` wrapper
was needed (especially on 32-bit). |
| Wakeup loop spins but state never changes | Trusting the wake instead of
re-peeking (violates §4). |
| Consumer sees new index but stale data | A release store is missing on the commit
(§2 in the SPSC skill). |
| TSC deltas negative or wildly inconsistent | Missing `mbarrier()`/`lfence`, or
the thread migrated cores. |
| Run loop never exits on Ctrl-C | Signal handler not setting the flag the loop
polls, or polling the wrong flag. |

## Related skills

- `skills/misc/spsc-shared-memory` — the flagship user of
 every pattern above.
- `skills/qemu/qemu-kvm-and-tsc` — the QEMU-side helper-thread and TSC rules.
- `skills/kernel-dev/guest-pci-driver` — the guest-side run loop and signals.
