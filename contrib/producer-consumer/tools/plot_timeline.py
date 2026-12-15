import sys
import csv
import matplotlib.pyplot as plt
from matplotlib.patches import Rectangle
from matplotlib.ticker import FuncFormatter

COMPONENTS = ["producer", "consumer"]
MEASUREMENTS = ["yield", "resume", "work", "notify"]

COLORS = {
    "yield": "tab:blue",
    "resume": "tab:orange",
    "work": "tab:green",
    "notify": "tab:red"
}
TRACK_Y = {"producer": 1.0, "consumer": 0.0}
BOX_HEIGHT = 0.65

U64_MAX = (1 << 64) - 1

COLUMN_COUNT = len(COMPONENTS) * len(MEASUREMENTS) * 2

intervals = []
with open(sys.argv[1]) as f:
    reader = csv.reader(f)

    for p_idx, row in enumerate(reader, start=1):
        if not row or all(not value.strip() for value in row):
            continue

        if row[0].startswith("#"):
            continue  # run header (#config line); no data in it

        if len(row) != COLUMN_COUNT:
            raise ValueError(
                f"Row {row_number}: expected {COLUMN_COUNT} columns, "
                f"got {len(row)}"
            )

        values = [int(value.strip()) for value in row]

        for column, value in enumerate(values):
            if not 0 <= value <= U64_MAX:
                raise ValueError(
                    f"Row {row_number}, column {column + 1}: "
                    f"value outside u64 range: {value}"
                )

        for c_idx, component in enumerate(COMPONENTS):
            offset = c_idx * 8

            for m_idx, measurement in enumerate(MEASUREMENTS):
                start = values[offset + 2 * m_idx]
                end = values[offset + 2 * m_idx + 1]
                length = end - start

                if end < start:
                    raise ValueError(
                        f"Invalid interval in row {row_number}, "
                        f"{track}, interval {i + 1}"
                    )

                if start == 0 or end == 0 or length == 0:
                    print(
                        f"SKIP {component}.{measurement} ({start}-{end} / {length})")
                    continue

                print(
                    f"NEW {component}.{measurement} ({start}-{end} / {length})")
                intervals.append({
                    "component": component,
                    "measurement": measurement,
                    "start": start,
                    "end": end,
                    "length": length,
                    "packet": p_idx,
                })

if not intervals:
    raise ValueError("No intervals found in the CSV.")

# Subtract the origin using integer arithmetic first.
t0 = min(item["start"] for item in intervals)

for item in intervals:
    item["x"] = (item["start"] - t0)

# Plot
fig, ax = plt.subplots(figsize=(14, 4))

for item in intervals:
    y = TRACK_Y[item["component"]]

    print(
        f"VIEW {item["component"]}.{item["measurement"]} ({item["x"]} / {item["length"]})")
    ax.add_patch(Rectangle(
        (item["x"], y),
        item["length"],
        BOX_HEIGHT,
        facecolor=COLORS[item["measurement"]],
        edgecolor="black",
        linewidth=0.6,
        alpha=0.85,
    ))

ax.set_yticks([TRACK_Y[component] + BOX_HEIGHT / 2
               for component in COMPONENTS])
ax.set_yticklabels(["Producer", "Consumer"])
ax.set_ylim(-0.2, 1.9)

xmin = min(item["x"] for item in intervals)
xmax = max(item["x"] + item["length"] for item in intervals)
margin = max((xmax - xmin) * 0.02, 1e-9)
ax.set_xlim(xmin - margin, xmax + margin)

ax.set_xlabel("Elapsed time (TSC cycles)")
ax.xaxis.set_major_formatter(
    FuncFormatter(lambda x, _: f"{x:.6g}")
)
ax.grid(axis="x", linestyle="--", alpha=0.4)
ax.set_axisbelow(True)
ax.set_title("Timeline")

# Legend: colors identify interval positions within each track.
handles = [
    Rectangle((0, 0), 1, 1, facecolor=COLORS[i])
    for i in MEASUREMENTS
]
ax.legend(handles, ["Yield", "Resume", "Work", "Notify"],
          loc="upper right")

plt.tight_layout()
plt.show()
