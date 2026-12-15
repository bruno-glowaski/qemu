# `Costs.sleep` default is below the sleep floor

Status: **documented, default intentionally left unchanged.** The per-side
`Costs.sleep` default stays as-is. Read this before trusting any SLEEP-mode
result: a `Costs.sleep` below the floor makes the `sleep` op behave like busy
waiting, which defeats the whole point of SLEEP mode (a real, non-busy-wait
sleep).

This only matters when a transport is compiled with `WAIT_MODE_SLEEP`. In
POLL and NOTIFY modes `Costs.sleep` is present in the struct but never read.

## What the issue is

`Costs.sleep` (`core/common.h`) is the per-side sleep interval, in **TSC
cycles**, consumed by `TransportOps->sleep` in the SLEEP run-loop branch
(`core/consumer.h` / `core/producer.h`). The op's contract
(`core/common.h`, "Sleeps for approximately `duration_in_cycles` TSC
cycles") promises a *real* sleep for that long — the thread is descheduled,
not spinning.

The transports default `Costs.sleep` to **1000 cycles**
(`sc-producer/main.c`, `sc-consumer/sc-consumer.c` module param,
`ipc-common/runtime.h`). At the reference clock (~3.5 GHz) that is

```
1000 cycles × (1 / 3.5e9 s) ≈ 286 ns ≈ 0.29 µs
```

## The floor

The Linux scheduler cannot honor a short sleep below a floor set by timer
programming plus the user/kernel context switch. On the reference testbed
(i7-3770K @ 3.5 GHz, Linux 4.6.4) the measured minimum effective sleep is
**≈ 2.5 µs** (per-sleep cost YE); the study's SLEEP-mode runs used a common
interval from **4 µs to 3 ms**. Below that floor the kernel "sleeps" by
spinning in the timer path — the study's own words: sleeping shorter than the
floor "would just be a convoluted and unreliable way of doing busy waiting."

So a 1000-cycle (`≈ 0.29 µs`) `Costs.sleep` is *below* the floor: the op will
not actually deschedule for 0.29 µs. It either spins (effectively busy
wait) or comes back at the floor (~2.5 µs), never at the requested 0.29 µs.
Either way it is not "sleep for exactly `Costs.sleep`."

The floor itself is a property of the OS/timer stack, so the exact µs is
environment-dependent (and will shift on modern kernels/hardware), but the
existence of a floor and the "sub-floor ⇒ busy-wait" consequence are stable.

## What a genuine SLEEP needs

For the op to be a real sleep and `Costs.sleep` to be a meaningful knob, the
interval must be **at or above the floor** — in practice **≥ ~4 µs**.
`Costs.sleep` is in TSC cycles, so express the floor in the same units the
`sleep` op already measures (`cycles_per_ns`):

```
~4 µs  =  4000 ns
floor_cycles ≈ 4000 × cycles_per_ns        (≈ 14000 at 3.5 GHz)
```

i.e. set `Costs.sleep` to roughly `4000 × cycles_per_ns` (≈ 14000 at
3.5 GHz), scaled to the actual clock — not 1000.

## Related: userspace `timer_slack_ns`

The **userspace** sleep (`clock_nanosleep` — SC producer, IPC transports)
additionally has the thread's `timer_slack_ns` **added** to the interval
(50 µs by default). The study set it to 0 for the whole run, via
`prctl(PR_SET_TIMERSLACK, 0)`; without that, a short sleep is padded to
~50 µs regardless of `Costs.sleep`. The **kernel** sleep
(`schedule_hrtimeout_range_k(&expires, 0, …)` — SC consumer, HC producer)
passes a zero range, so it has no such slack and is unaffected.

## Where the default lives

- `sc-producer/main.c` — `.sleep = 1000`
- `sc-consumer/sc-consumer.c` — `module_param(sleep, …)` default 1000
- `ipc-common/runtime.h` — `costs->sleep = 1000`
- HC transports carry `Costs.sleep = 0` (the HC producer costs literal omits
  `.sleep`; the HC consumer has no `sleep-cost` prop) — also below the floor.

Decision (this delivery): leave the default at 1000. Before running SLEEP mode
and reading the numbers, bump `Costs.sleep` to `≈ 4000 × cycles_per_ns`
(≥ ~4 µs).
