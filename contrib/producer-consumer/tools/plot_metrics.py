#!/usr/bin/env python3
"""
plot_metrics.py: per-run average throughput, energy cost and worst-case
(max) service delay for producer/consumer event CSVs.

Metrics follow Lettieri et al., "A Study of I/O Performance of Virtual
Machines", The Computer Journal 61(6), 2018:

- Average throughput: packets processed per unit time (Mops), reported
  alongside the average per-item time (ns/item), as in the paper's
  Figures 6/8 ("1.81 Mops ... 550 ns per item").
- Energy cost: busy CPU cycles spent per item (producer + consumer),
  converted to ns via the run's cycles_per_ns, as in the paper's
  "895 ns of CPU cycles are spent for each item". Cycles are the
  measured busy intervals (yield + resume + work + notify); sleep
  time is idle and not counted, matching the paper's CPU-busy
  energy accounting.
- Worst-case service delay: per-packet P->C service latency
  consumer.work_start - producer.work_end (from the producer
  finishing/pushing the packet until the consumer starts processing
  it), reported as a percentile of the samples (default 98th, the
  paper's worst-case convention; --percentile 100 gives the true max).

CSV format (one file may hold several appended runs):
- each run starts with a header line:
    #config <run_id>,<wait_mode>,<queue_len>,<event_len>,<yield>,\
<resume>,<work>,<notify>,<sleep>,<cycles_per_ns>
  wait_mode: 0=poll, 1=sleep, 2=notify; costs in TSC cycles;
  cycles_per_ns is fixed-point x1e6 (e.g. 3412345 = 3.412345).
- then one data row per processed packet: 16 u64 columns,
  component-major (producer's 8 then consumer's 8):
  yield_start/end, resume_start/end, work_start/end,
  notify_start/end per side (TSC ticks; 0/0 = not measured).

Files without any #config line (legacy output) are treated as a single
run and require --cycles-per-ns.
"""

import sys
import math
import argparse
import csv
import matplotlib.pyplot as plt
from matplotlib.ticker import FuncFormatter

WAIT_MODE_NAMES = {0: "poll", 1: "sleep", 2: "notify"}

# 16 columns, component-major: producer's 8 then consumer's 8.
# Pairs (yield, resume, work, notify) -> (start_idx, end_idx) per side.
PROD_PAIR = [(0, 1), (2, 3), (4, 5), (6, 7)]
CONS_PAIR = [(8, 9), (10, 11), (12, 13), (14, 15)]

DATA_COLUMNS = 16
CONFIG_FIELDS = 10


class Run:
    def __init__(self, name, wait_mode, queue_len, event_len, costs,
                 cycles_per_ns):
        self.name = name
        self.wait_mode = wait_mode          # int or None (legacy)
        self.queue_len = queue_len          # int or None (legacy)
        self.event_len = event_len          # int or None (legacy)
        self.costs = costs                  # dict or None (legacy)
        self.cycles_per_ns = cycles_per_ns  # float cycles/ns
        self.rows = []

    def label(self):
        if self.wait_mode is None:
            second = "legacy (no config)"
        else:
            c = self.costs
            second = (
                f"{WAIT_MODE_NAMES.get(self.wait_mode, self.wait_mode)} "
                f"y={c['yield']} r={c['resume']} w={c['work']} "
                f"n={c['notify']} s={c['sleep']} q={self.queue_len}")
        return f"{self.name}\n{second}"


def parse_config(line):
    parts = line.split(None, 1)
    if len(parts) != 2:
        raise ValueError(f"malformed #config line: {line!r}")
    fields = parts[1].strip().split(",")
    if len(fields) != CONFIG_FIELDS:
        raise ValueError(
            f"#config line: expected {CONFIG_FIELDS} fields, "
            f"got {len(fields)}: {line!r}")
    values = [f.strip() for f in fields]
    run_id = values[0]
    wait_mode = int(values[1])
    queue_len = int(values[2])
    event_len = int(values[3])
    costs = {
        "yield": int(values[4]),
        "resume": int(values[5]),
        "work": int(values[6]),
        "notify": int(values[7]),
        "sleep": int(values[8]),
    }
    cpns_x1e6 = int(values[9])
    if cpns_x1e6 <= 0:
        raise ValueError(f"#config line: bad cycles_per_ns: {line!r}")
    return Run(run_id, wait_mode, queue_len, event_len, costs,
               cpns_x1e6 / 1e6)


def parse_file(path, legacy_cycles_per_ns):
    """Returns a list of Run objects in file order."""
    runs = []
    current = None
    empty_id = 0
    with open(path) as f:
        for line_no, raw in enumerate(f, start=1):
            line = raw.strip()
            if not line:
                continue
            if line.startswith("#config"):
                current = parse_config(line)
                if not current.name:
                    current.name = f"{path}#{empty_id}"
                    empty_id += 1
                runs.append(current)
                continue
            values = [int(v) for v in next(csv.reader([line]))]
            if len(values) != DATA_COLUMNS:
                raise ValueError(
                    f"{path}:{line_no}: expected {DATA_COLUMNS} columns, "
                    f"got {len(values)}")
            if current is None:
                if legacy_cycles_per_ns is None:
                    raise ValueError(
                        f"{path}: legacy file without #config lines; "
                        f"pass --cycles-per-ns")
                current = Run(f"{path}#0", None, None, None, None,
                              legacy_cycles_per_ns)
                runs.append(current)
            current.rows.append(values)
    return runs


def percentile(values, p):
    """Nearest-rank percentile of a sorted list (p in (0, 100])."""
    if not values:
        return 0.0
    rank = max(1, math.ceil(p / 100.0 * len(values)))
    return values[rank - 1]


def compute_metrics(run, percentile_p):
    """Returns dict of metric values in SI-ish units (ns, Mops), or None."""
    rows = run.rows
    if not rows:
        print(f"WARN: run '{run.name}' has no rows; skipping")
        return None
    cpns = run.cycles_per_ns

    # Wall span: first start .. last end across both sides.
    min_start = None
    max_end = None
    for row in rows:
        for pairs in (PROD_PAIR, CONS_PAIR):
            for s, e in pairs:
                start, end = row[s], row[e]
                if start == 0 or end == 0:
                    continue
                if min_start is None or start < min_start:
                    min_start = start
                if max_end is None or end > max_end:
                    max_end = end
    if min_start is None or max_end is None or max_end <= min_start:
        print(f"WARN: run '{run.name}' has no valid intervals; skipping")
        return None
    elapsed_ns = (max_end - min_start) / cpns

    # Average throughput.
    n = len(rows)
    elapsed_s = elapsed_ns * 1e-9
    mops = (n / elapsed_s) / 1e6
    ns_per_item = elapsed_ns / n

    # Energy cost: busy cycles per item (yield+resume+work+notify,
    # both sides); sleep is idle and not counted.
    busy_cycles = 0
    for row in rows:
        for pairs in (PROD_PAIR, CONS_PAIR):
            for s, e in pairs:
                start, end = row[s], row[e]
                if start > 0 and end > start:
                    busy_cycles += end - start
    cycles_per_item = busy_cycles / n
    ns_cycles_per_item = cycles_per_item / cpns

    # Worst-case service delay: consumer.work_start - producer.work_end.
    delays_ns = []
    for row in rows:
        pwe = row[5]   # producer.work_end
        cws = row[12]  # consumer.work_start
        if pwe > 0 and cws >= pwe:
            delays_ns.append((cws - pwe) / cpns)
    max_delay_ns = percentile(sorted(delays_ns), percentile_p)

    return {
        "packets": n,
        "elapsed_ns": elapsed_ns,
        "mops": mops,
        "ns_per_item": ns_per_item,
        "cycles_per_item": cycles_per_item,
        "ns_cycles_per_item": ns_cycles_per_item,
        "max_delay_ns": max_delay_ns,
    }


def main():
    ap = argparse.ArgumentParser(
        description="Per-run average throughput, energy cost and "
        "worst-case service delay (Lettieri et al., The Computer "
        "Journal 61(6), 2018).")
    ap.add_argument("files", nargs="+",
                    help="event CSV file(s); each may hold several "
                    "appended runs (separated by #config lines)")
    ap.add_argument("--percentile", type=float, default=98.0,
                    help="percentile used as worst-case delay "
                    "(default 98, the paper's convention; 100 = true "
                    "max)")
    ap.add_argument("--cycles-per-ns", type=float, default=None,
                    help="TSC cycles/ns for legacy files without "
                    "#config lines")
    ap.add_argument("-o", "--output", default=None,
                    help="save the plot to this PNG path")
    args = ap.parse_args()

    if not 0 < args.percentile <= 100:
        ap.error("--percentile must be in (0, 100]")

    runs = []
    for path in args.files:
        file_runs = parse_file(path, args.cycles_per_ns)
        if not file_runs:
            raise ValueError(f"{path}: no runs found")
        runs.extend(file_runs)

    results = []
    for run in runs:
        m = compute_metrics(run, args.percentile)
        if m is not None:
            results.append((run, m))

    if not results:
        raise ValueError("no runs with valid data found")

    # Summary table.
    print(f"{'run':<30} {'packets':>8} {'Mops':>10} {'ns/item':>12} "
          f"{'cyc/item':>12} {'ns-cyc/item':>12} "
          f"{'P{p} delay (ns)':>15}".format(
              args.percentile, p=args.percentile))
    for run, m in results:
        first_line = run.name
        print(f"{first_line:<30} {m['packets']:>8} {m['mops']:>10.3f} "
              f"{m['ns_per_item']:>12.1f} {m['cycles_per_item']:>12.1f} "
              f"{m['ns_cycles_per_item']:>12.1f} "
              f"{m['max_delay_ns']:>15.1f}")

    # Plots: one subplot per metric, x = run index.
    names = [run.name for run, _ in results]
    mops = [m["mops"] for _, m in results]
    energy = [m["ns_cycles_per_item"] for _, m in results]
    delay = [m["max_delay_ns"] for _, m in results]
    x = list(range(len(results)))

    fig, axes = plt.subplots(1, 3, figsize=(18, 5))

    ax = axes[0]
    ax.bar(x, mops, color="tab:blue", alpha=0.85)
    ax.set_title("Average throughput (Mops)")
    ax.set_xlabel("Run")
    ax.set_ylabel("Mops")
    ax.set_xticks(x)
    ax.set_xticklabels(names, rotation=30, ha="right")
    ax.grid(axis="y", linestyle="--", alpha=0.4)
    ax.set_axisbelow(True)
    for xi, v in zip(x, mops):
        ax.text(xi, v, f"{v:.2f}", ha="center", va="bottom",
                fontsize=8)

    ax = axes[1]
    ax.bar(x, energy, color="tab:green", alpha=0.85)
    ax.set_title("Energy cost (busy CPU ns per item)")
    ax.set_xlabel("Run")
    ax.set_ylabel("ns CPU per item")
    ax.set_xticks(x)
    ax.set_xticklabels(names, rotation=30, ha="right")
    ax.grid(axis="y", linestyle="--", alpha=0.4)
    ax.set_axisbelow(True)
    for xi, v in zip(x, energy):
        ax.text(xi, v, f"{v:.1f}", ha="center", va="bottom",
                fontsize=8)

    ax = axes[2]
    ax.bar(x, delay, color="tab:red", alpha=0.85)
    ax.set_title(f"Worst-case delay, P{args.percentile:g} (ns)")
    ax.set_xlabel("Run")
    ax.set_ylabel("ns")
    ax.set_xticks(x)
    ax.set_xticklabels(names, rotation=30, ha="right")
    ax.yaxis.set_major_formatter(FuncFormatter(lambda v, _: f"{v:.6g}"))
    ax.grid(axis="y", linestyle="--", alpha=0.4)
    ax.set_axisbelow(True)
    for xi, v in zip(x, delay):
        ax.text(xi, v, f"{v:.1f}", ha="center", va="bottom",
                fontsize=8)

    plt.tight_layout()
    if args.output:
        fig.savefig(args.output)
        print(f"saved plot to {args.output}")
    plt.show()


if __name__ == "__main__":
    main()
