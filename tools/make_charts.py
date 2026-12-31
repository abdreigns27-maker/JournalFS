#!/usr/bin/env python3
"""Draws the report/slide charts from the CSV files written by `jfs_tools`.

    python3 tools/make_charts.py results charts

Needs python3 and matplotlib.  Reads (all in the results folder):
  sweep_summary.csv  sweep_detail.csv  bench_operations.csv  bench_recovery.csv
Writes PNG files into the chart folder.  Static images: one (light) surface,
direct labels on the marks, a legend where there are two or more series.
"""
import csv
import os
import sys
from collections import defaultdict

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import PathPatch, Rectangle
from matplotlib.path import Path

# ---- palette: categorical slots 1..3 (blue, orange, aqua), validated on #ffffff ----
SURFACE = "#ffffff"
INK = "#191919"
INK2 = "#666666"
GRID = "#e7e7e7"
BASELINE = "#c2c2c2"
BLUE, ORANGE, AQUA = "#257de0", "#f47230", "#00b894"
CRITICAL = "#dc3c3d"  # status colour: used only for "damaged", always with a label

DPI = 100  # logical pixels; figures are saved at 2x
plt.rcParams.update({
    "font.family": "DejaVu Sans",
    "font.size": 10,
    "axes.edgecolor": BASELINE,
    "axes.labelcolor": INK2,
    "xtick.color": INK2,
    "ytick.color": INK2,
    "text.color": INK,
    "figure.facecolor": SURFACE,
    "axes.facecolor": SURFACE,
    "savefig.facecolor": SURFACE,
})


def read_csv(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def rounded_bar(ax, x0, y0, x1, y1, color, tip, r_px=4):
    """Bar from (x0,y0) to (x1,y1) in data units, 4 px rounded at the data end
    (`tip` = 'top' or 'right'), square at the baseline end."""
    fig = ax.figure
    bbox = ax.get_window_extent()
    xl, yl = ax.get_xlim(), ax.get_ylim()
    sx = (xl[1] - xl[0]) / bbox.width * (fig.dpi / DPI) if bbox.width else 1
    sy = (yl[1] - yl[0]) / bbox.height * (fig.dpi / DPI) if bbox.height else 1
    rx, ry = r_px * sx, r_px * sy
    k = 0.5523
    if tip == "top":
        rx = min(rx, (x1 - x0) / 2)
        ry = min(ry, (y1 - y0) / 2)
        verts = [(x0, y0), (x1, y0), (x1, y1 - ry),
                 (x1, y1 - ry + k * ry), (x1 - rx + k * rx, y1), (x1 - rx, y1),
                 (x0 + rx, y1),
                 (x0 + rx - k * rx, y1), (x0, y1 - ry + k * ry), (x0, y1 - ry),
                 (x0, y0)]
        codes = [Path.MOVETO, Path.LINETO, Path.LINETO,
                 Path.CURVE4, Path.CURVE4, Path.CURVE4,
                 Path.LINETO,
                 Path.CURVE4, Path.CURVE4, Path.CURVE4,
                 Path.CLOSEPOLY]
    else:  # right
        rx = min(rx, (x1 - x0))
        ry = min(ry, (y1 - y0) / 2)
        verts = [(x0, y0), (x1 - rx, y0),
                 (x1 - rx + k * rx, y0), (x1, y0 + ry - k * ry), (x1, y0 + ry),
                 (x1, y1 - ry),
                 (x1, y1 - ry + k * ry), (x1 - rx + k * rx, y1), (x1 - rx, y1),
                 (x0, y1), (x0, y0)]
        codes = [Path.MOVETO, Path.LINETO,
                 Path.CURVE4, Path.CURVE4, Path.CURVE4,
                 Path.LINETO,
                 Path.CURVE4, Path.CURVE4, Path.CURVE4,
                 Path.LINETO, Path.CLOSEPOLY]
    ax.add_patch(PathPatch(Path(verts, codes), facecolor=color, edgecolor="none", zorder=3))


def clean_axes(ax, grid_axis="y"):
    for s in ("top", "right"):
        ax.spines[s].set_visible(False)
    ax.spines["left"].set_color(BASELINE)
    ax.spines["bottom"].set_color(BASELINE)
    ax.spines["left"].set_linewidth(1)
    ax.spines["bottom"].set_linewidth(1)
    ax.grid(axis=grid_axis, color=GRID, linewidth=1, linestyle="-", zorder=0)
    ax.set_axisbelow(True)
    ax.tick_params(length=0)


def legend_row(fig, items, y):
    """Colour key above the plot: a swatch plus text in the ink colour."""
    x = 0.075
    for color, label in items:
        fig.patches.append(Rectangle((x, y - 0.012), 0.014, 0.028, transform=fig.transFigure,
                                     facecolor=color, edgecolor="none"))
        t = fig.text(x + 0.02, y + 0.002, label, color=INK2, fontsize=9.5, va="center", ha="left")
        fig.canvas.draw()
        w = t.get_window_extent().width / (fig.get_figwidth() * fig.dpi)
        x += 0.02 + w + 0.03


def save(fig, outdir, name):
    path = os.path.join(outdir, name)
    fig.savefig(path, dpi=2 * DPI)
    plt.close(fig)
    print("wrote", path)


# ----------------------------------------------------------------------------------
def chart_crash_outcomes(res, outdir):
    rows = read_csv(os.path.join(res, "sweep_summary.csv"))
    models = ["crash-before-write-k", "torn-write-k", "named-crash-point", "reorder-subsets"]
    labels = ["Power cut before\nblock write k", "One block write\ntorn in pieces", "Cut at a named\nprotocol point",
              "Disk cache reorders\nwrites, then power cut"]
    variants = [("journal", BLUE, "With journal (barriers on)"),
                ("no-journal", ORANGE, "Without journal"),
                ("journal, barriers OFF (negative control)", AQUA, "Journal, barriers off (control)")]
    tot = defaultdict(lambda: [0, 0])
    for r in rows:
        key = (r["variant"], r["model"])
        tot[key][0] += int(r["consistent_and_atomic"])
        tot[key][1] += int(r["scenarios"])

    fig, ax = plt.subplots(figsize=(8.2, 4.6), dpi=DPI)
    fig.subplots_adjust(left=0.115, right=0.985, top=0.83, bottom=0.17)
    ax.set_xlim(-0.6, len(models) - 0.4)
    ax.set_ylim(0, 112)
    clean_axes(ax, "y")
    ax.set_yticks([0, 25, 50, 75, 100])
    ax.set_yticklabels(["0%", "25%", "50%", "75%", "100%"])
    ax.set_xticks(range(len(models)))
    ax.set_xticklabels(labels, fontsize=9.5)
    fig.canvas.draw()

    bw_px, gap_px = 24, 10
    unit = (ax.get_xlim()[1] - ax.get_xlim()[0]) / (ax.get_window_extent().width / (fig.dpi / DPI))  # data per px
    for gi, m in enumerate(models):
        present = [(c, lab, tot[(v, m)]) for v, c, lab in variants if (v, m) in tot]
        n = len(present)
        total_w = (n * bw_px + (n - 1) * gap_px) * unit
        x = gi - total_w / 2
        for c, lab, (ok, n_all) in present:
            pct = 100.0 * ok / n_all
            rounded_bar(ax, x, 0, x + bw_px * unit, pct, c, "top")
            ax.text(x + bw_px * unit / 2, pct + 2.2, f"{pct:.0f}%", ha="center", va="bottom", fontsize=9,
                    color=INK, fontweight="bold")
            x += (bw_px + gap_px) * unit
    ax.set_ylabel("Failures leaving a consistent,\nall-or-nothing file system", fontsize=9.5)
    legend_row(fig, [(c, lab) for _, c, lab in variants], 0.935)
    save(fig, outdir, "fig2_crash_outcomes.png")


# ----------------------------------------------------------------------------------
def chart_timeline(res, outdir):
    rows = [r for r in read_csv(os.path.join(res, "sweep_detail.csv"))
            if r["workload"] == "main" and r["op"] == "write /docs/a.txt (23 B)"]
    jr = sorted([r for r in rows if r["variant"] == "journal"], key=lambda r: int(r["k"]))
    nj = sorted([r for r in rows if r["variant"] == "no-journal"], key=lambda r: int(r["k"]))

    def cell(r):
        if r["consistent"] != "yes":
            return CRITICAL, "damaged", "#ffffff"
        if r["outcome"].startswith("new"):
            return AQUA, "new", "#0b0b0b"
        return BLUE, "old", "#ffffff"

    fig, ax = plt.subplots(figsize=(10.4, 5.0), dpi=DPI)
    fig.subplots_adjust(left=0.02, right=0.99, top=0.97, bottom=0.03)
    ax.set_xlim(-2.9, 12.1)
    ax.set_ylim(-5.2, 4.2)
    ax.axis("off")
    cw, ch = 0.94, 1.0

    def row(y, data, kind_labels):
        for r in data:
            k = int(r["k"])
            color, word, tcol = cell(r)
            ax.add_patch(Rectangle((k + (1 - cw) / 2, y), cw, ch, facecolor=color, edgecolor="none", zorder=3))
            if word == "damaged":
                ax.text(k + 0.5, y + ch * 0.66, "✕", ha="center", va="center", color=tcol, fontsize=10, fontweight="bold", zorder=4)
                ax.text(k + 0.5, y + ch * 0.30, "damaged", ha="center", va="center", color=tcol, fontsize=7.4, fontweight="bold", zorder=4)
            else:
                ax.text(k + 0.5, y + ch / 2, word, ha="center", va="center", color=tcol, fontsize=8.6, fontweight="bold", zorder=4)
            ax.text(k + 0.5, y - 0.25, str(k), ha="center", va="top", color=INK2, fontsize=8.5)
        return

    # ---- journal row
    ax.text(-2.8, 3.05, "With journal", fontsize=11, fontweight="bold", va="center")
    ax.text(-2.8, 2.55, "12 block writes", fontsize=9, color=INK2, va="center")
    groups = [(0, 0, "file data"), (1, 5, "journal: descriptor +\n4 block copies"), (6, 6, "commit\nrecord"),
              (7, 10, "real blocks\n(checkpoint)"), (11, 11, "journal\nsuperblock")]
    for a, b, lab in groups:
        ax.plot([a + 0.06, b + 0.94], [3.0, 3.0], color=BASELINE, linewidth=1.5, solid_capstyle="butt", zorder=2)
        ax.text((a + b) / 2 + 0.5, 3.15, lab, ha="center", va="bottom", fontsize=8.3, color=INK2, linespacing=1.1)
    row(1.35, jr, None)
    ax.annotate("", xy=(6.5, 0.72), xytext=(6.5, 0.1), arrowprops=dict(arrowstyle="-|>", color=INK, linewidth=1.3, mutation_scale=9))
    ax.text(6.5, 0.0, "the commit record decides:\nbefore it, the old state; from it on, the new state",
            ha="center", va="top", fontsize=8.8, color=INK, linespacing=1.25)

    # ---- no-journal row
    ax.text(-2.8, -2.45, "Without journal", fontsize=11, fontweight="bold", va="center")
    ax.text(-2.8, -2.95, "5 block writes", fontsize=9, color=INK2, va="center")
    kinds = {0: "file data", 1: "inode", 2: "inode\nbitmap", 3: "block\nbitmap", 4: "directory\nblock"}
    for r in nj:
        k = int(r["k"])
        ax.text(k + 0.5, -1.55 + 0.0, kinds.get(k, ""), ha="center", va="bottom", fontsize=8.3, color=INK2, linespacing=1.1)
    row(-3.0, nj, None)
    ax.text(5.35, -2.5, "Power cut before write 2, 3 or 4:\nan inode or block is on disk that no\ndirectory entry points to (orphan, leak)",
            ha="left", va="center", fontsize=8.8, color=INK, linespacing=1.25)

    ax.text(-2.8, -4.55, "Each box is one moment: the power fails just before block write k (the number under the box).\n"
            "Colour and word give the state after the next mount: old file system, new file system, or damaged (fsck finds errors).",
            fontsize=8.6, color=INK2, va="top", linespacing=1.3)
    save(fig, outdir, "fig1_crash_timeline.png")


# ----------------------------------------------------------------------------------
def chart_write_cost(res, outdir):
    rows = read_csv(os.path.join(res, "bench_operations.csv"))
    by = {}
    for r in rows:
        by[(r["variant"], r["phase"])] = r
    ops = [p for (v, p) in by if v == "journal" and float(by[(v, p)]["block_writes_per_op"]) > 0]
    ops.sort(key=lambda p: float(by[("journal", p)]["block_writes_per_op"]))  # ascending: largest ends up on top
    n = len(ops)

    fig, ax = plt.subplots(figsize=(8.2, 4.8), dpi=DPI)
    fig.subplots_adjust(left=0.23, right=0.93, top=0.86, bottom=0.12)
    ax.set_xlim(0, 36)
    ax.set_ylim(-0.6, n - 0.4)
    clean_axes(ax, "x")
    ax.set_xticks([0, 10, 20, 30])
    ax.set_yticks(range(n))
    ax.set_yticklabels(ops, fontsize=9.5)
    ax.set_xlabel("Block writes to the disk per operation (average)", fontsize=9.5)
    fig.canvas.draw()
    unit_y = (ax.get_ylim()[1] - ax.get_ylim()[0]) / (ax.get_window_extent().height / (fig.dpi / DPI))
    bh, gap = 18, 2
    for i, p in enumerate(ops):
        vj = float(by[("journal", p)]["block_writes_per_op"])
        vn = float(by[("no-journal", p)]["block_writes_per_op"])
        yc = i
        # no-journal below, journal above (journal first in reading order)
        yj0 = yc + gap / 2 * unit_y
        yn0 = yc - (gap / 2 + bh) * unit_y
        rounded_bar(ax, 0, yj0, vj, yj0 + bh * unit_y, BLUE, "right")
        rounded_bar(ax, 0, yn0, vn, yn0 + bh * unit_y, ORANGE, "right")
        ax.text(vj + 0.35, yj0 + bh * unit_y / 2, f"{vj:.1f}", va="center", fontsize=9, color=INK)
        ax.text(vn + 0.35, yn0 + bh * unit_y / 2, f"{vn:.1f}", va="center", fontsize=9, color=INK)
    legend_row(fig, [(BLUE, "With journal (commit protocol, 4 barriers)"), (ORANGE, "Without journal (1 barrier)")], 0.935)
    save(fig, outdir, "fig3_write_cost.png")


# ----------------------------------------------------------------------------------
def chart_recovery(res, outdir):
    rows = read_csv(os.path.join(res, "bench_recovery.csv"))
    xs = [int(float(r["size_mb"])) for r in rows]
    series = [("Journal replay", "journal_recovery_ms", BLUE),
              ("fsck (check only)", "fsck_check_ms", ORANGE),
              ("fsck -r (check and repair)", "fsck_repair_ms", AQUA)]
    fig, ax = plt.subplots(figsize=(8.2, 4.6), dpi=DPI)
    fig.subplots_adjust(left=0.09, right=0.78, top=0.93, bottom=0.14)
    clean_axes(ax, "y")
    ax.set_xlim(0, 270)
    ax.set_ylim(0, 18)
    ax.set_yticks([0, 5, 10, 15])
    ax.set_xticks([0, 64, 128, 192, 256])
    ax.set_xlabel("File system size (MB)", fontsize=9.5)
    ax.set_ylabel("Time to make the disk usable after a crash (ms)", fontsize=9.5)
    for name, col, c in series:
        ys = [float(r[col]) for r in rows]
        ax.plot(xs, ys, color=c, linewidth=2, solid_capstyle="round", solid_joinstyle="round", zorder=3)
        ax.scatter(xs, ys, s=36, color=c, edgecolor=SURFACE, linewidth=2, zorder=4)
        lab = f"{name}\n{ys[-1]:.2f} ms" if ys[-1] < 1 else f"{name}\n{ys[-1]:.1f} ms"
        ax.annotate(lab, xy=(xs[-1], ys[-1]), xytext=(12, 14 if ys[-1] < 1 else 0), textcoords="offset points",
                    va="center", ha="left", fontsize=9.3, color=INK, annotation_clip=False, linespacing=1.2)
    save(fig, outdir, "fig4_recovery_time.png")


def main():
    res = sys.argv[1] if len(sys.argv) > 1 else "results"
    out = sys.argv[2] if len(sys.argv) > 2 else "charts"
    os.makedirs(out, exist_ok=True)
    chart_timeline(res, out)
    chart_crash_outcomes(res, out)
    chart_write_cost(res, out)
    chart_recovery(res, out)


if __name__ == "__main__":
    main()
