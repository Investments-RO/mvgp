import json
import math
from bisect import bisect_left, bisect_right
from collections import Counter
from pathlib import Path
from statistics import mean, pvariance

from reportlab.lib.colors import HexColor


SCALES = ("broad", "medium", "fine")
BLOCK = 256
INTERVAL_COLORS = ("#126B6F", "#A14A22")
GRID = "#D6E0E5"
INK = "#243D50"


def quantile(ordered, percent):
    return ordered[math.ceil(len(ordered) * percent / 100) - 1]


def gain_per_hundred(values):
    return 100 * mean(values) / BLOCK


def draw_empirical_cdf(deltas, figure, text, line):
    canvas = figure("round-difference-cdf.pdf", 194, "Distribution of local-pass differences by mutation scale")
    text(canvas, 4, 181, "Rounds at or below a given pass difference", 13, True)
    for i, name in enumerate(("Interval I", "Interval II")):
        start = 327 + i * 95
        line(canvas, start, 170, start + 24, 170, INTERVAL_COLORS[i], 1.6, (3, 2) if i else ())
        text(canvas, start + 29, 167, name, 8)
    bottom, height = 38, 103
    for panel, scale in enumerate(SCALES):
        left, width = 30 + 177 * panel, 138
        data = [deltas[name, scale] for name in ("I", "II")]
        low = 16 * math.floor(min(v[0] for v in data) / 16)
        high = 16 * math.ceil(max(v[-1] for v in data) / 16)

        def x(value):
            return left + width * (value - low) / (high - low)

        text(canvas, left, 151, scale.capitalize(), 10, True)
        for percent in (0, 25, 50, 75, 100):
            y = bottom + height * percent / 100
            line(canvas, left, y, left + width, y, GRID)
            if panel == 0:
                text(canvas, left - 4, y - 3, str(percent), 7, align="right")
        for tick in range(low, high + 1, 16):
            text(canvas, x(tick), 26, str(tick), 7, align="center")
        line(canvas, x(0), bottom, x(0), bottom + height, INK, 0.6)
        for i, values in enumerate(data):
            path = canvas.beginPath()
            previous_y = bottom
            path.moveTo(left, previous_y)
            cumulative = 0
            for delta, count in sorted(Counter(values).items()):
                x_value = x(delta)
                path.lineTo(x_value, previous_y)
                cumulative += count
                previous_y = bottom + height * cumulative / len(values)
                path.lineTo(x_value, previous_y)
            path.lineTo(left + width, previous_y)
            canvas.setStrokeColor(HexColor(INTERVAL_COLORS[i]))
            canvas.setLineWidth(1.35)
            canvas.setDash((3, 2) if i else ())
            canvas.drawPath(path)
    text(canvas, 270, 8, "Guided minus control local passes in a 256-pair round", 9, align="center")
    canvas.save()


def draw_round_counts(journal, figure, text, line):
    canvas = figure("round-joint-counts.pdf", 280, "Distribution of round credit totals")
    text(canvas, 4, 264, "Where the two selectors accumulated local passes", 13, True)
    colors = ("#F2F6F7", "#D7E7E7", "#B3D2D2", "#82B9B8", "#4A9996", "#257874", "#145B5A", "#0E4147")
    cutoffs = (0.25, 0.5, 1, 2, 4, 8, 16)
    for panel, key in enumerate(("interval_i", "interval_ii")):
        rows = journal[key]
        left, bottom, side = 48 + 261 * panel, 71, 160
        cells = Counter((min(15, r["local_control"] // 16), min(15, r["local_guided"] // 16)) for r in rows)
        text(canvas, left, 244, ("Interval I", "Interval II")[panel], 10, True)
        canvas.setFillColor(HexColor("#FFFFFF"))
        canvas.rect(left, bottom, side, side, fill=1, stroke=0)
        for (column, row), count in cells.items():
            color = colors[bisect_right(cutoffs, 100 * count / len(rows))]
            canvas.setFillColor(HexColor(color))
            canvas.rect(left + 10 * column, bottom + 10 * row, 10, 10, fill=1, stroke=0)
        line(canvas, left, bottom, left + side, bottom, INK)
        line(canvas, left, bottom, left, bottom + side, INK)
        line(canvas, left, bottom, left + side, bottom + side, "#535D65", 0.65, (3, 2))
        for tick in (0, 64, 128, 192, 256):
            distance = side * tick / BLOCK
            text(canvas, left + distance, bottom - 12, str(tick), 8, align="center")
            text(canvas, left - 4, bottom + distance - 3, str(tick), 8, align="right")
        text(canvas, left + side / 2, bottom - 26, "Control passes", 9, align="center")
        canvas.saveState()
        canvas.translate(left - 27, bottom + side / 2)
        canvas.rotate(90)
        text(canvas, 0, 0, "Guided passes", 9, align="center")
        canvas.restoreState()
    text(canvas, 15, 18, "Percent of rounds", 8, True)
    scale_labels = ("<0.25", "0.25+", "0.5+", "1+", "2+", "4+", "8+", "16+")
    for index, (color, label) in enumerate(zip(colors, scale_labels)):
        x = 104 + 53 * index
        canvas.setFillColor(HexColor(color))
        canvas.rect(x, 17, 12, 9, fill=1, stroke=0)
        text(canvas, x + 15, 17, label, 7)
    canvas.save()


def write_pooled_credit_bands(journal, write_table):
    rows = []
    labels = ("Below 12.5", "12.5 to below 37.5", "37.5 to below 62.5", "62.5 and above")
    for period, key in (("I", "interval_i"), ("II", "interval_ii")):
        bands = [Counter() for _ in labels]
        for row in journal[key]:
            guided, control, pairs = row["local_guided"], row["local_control"], row["pairs"]
            # With two choices per pair, the cutoffs are 1/8, 3/8 and 5/8 of 2 * pairs.
            band = sum(4 * (guided + control) >= pairs * t for t in (1, 3, 5))
            bands[band].update(rounds=1, pairs=pairs, guided=guided, control=control)
        total_gain = sum(b["guided"] - b["control"] for b in bands)
        for label, b in zip(labels, bands):
            diff = b["guided"] - b["control"]
            rows.append((period, (label, f"{b['rounds']:,}", f"{b['guided']:,}", f"{b['control']:,}",
                                  f"{100 * diff / b['pairs']:.2f}", f"{100 * diff / total_gain:.2f}")))
    write_table("pooled-credit-bands.tex", "llrrrrr",
                ("Interval", "Pooled credits (\\%)", "Rounds", "Guided", "Control", "Gain/100", "Gain share (\\%)"),
                rows)


def write_round_distributions(write_table, figure, text, line):
    source = Path(__file__).resolve().parent / "data" / "paired-rounds.json"
    journal = json.loads(source.read_text(encoding="utf-8"))
    write_pooled_credit_bands(journal, write_table)
    deltas = {}
    quantiles, burden, thresholds, deletion, scales, states = [], [], [], [], [], []
    for period, key in (("Early", "admission"), ("I", "interval_i"), ("II", "interval_ii")):
        rows = journal[key]
        g, c = ("c_guided", "c_control") if key == "admission" else ("local_guided", "local_control")
        pooled = sorted(row[g] - row[c] for row in rows)
        total_variance = pvariance(pooled)
        within = 0
        for lane in (*SCALES, "all"):
            subset = rows if lane == "all" else [row for row in rows if row["lane"] == lane]
            values = sorted(row[g] - row[c] for row in subset)
            n, total = len(values), sum(values)
            deltas[period, lane] = values
            quantiles.append((period, (lane.capitalize(), f"{n:,}", str(values[0]),
                                      *(str(quantile(values, q)) for q in (10, 25, 50, 75, 90)), str(values[-1]))))
            positives = sum(max(0, d) for d in values)
            losses = sum(max(0, -d) for d in values)
            burden.append((period, (lane.capitalize(), f"{positives:,}", f"{losses:,}", f"{total:,}",
                                    f"{100 * losses / positives:.1f}")))
            thresholds.append((period, (lane.capitalize(), *(f"{100 * (n - bisect_left(values, t)) / n:.1f}"
                                                               for t in (1, 8, 16, 32)))))
            if lane != "all":
                within += n * pvariance(values) / len(rows)
        scales.append((period, (f"{total_variance**0.5:.2f}", f"{within:.2f}", f"{total_variance-within:.2f}",
                                f"{100 * (total_variance-within) / total_variance:.1f}")))
        for percent in (1, 5, 10, 20):
            n = len(pooled)
            k = n * percent // 100
            kept = pooled[:n - k]
            central = pooled[k:n - k]
            deletion.append((period, (str(percent), f"{k:,}", f"{gain_per_hundred(kept):.2f}",
                                      f"{gain_per_hundred(central):.2f}", f"{100 * (sum(pooled) - sum(kept)) / sum(pooled):.1f}")))
        for state in ("promoted", "retained", "rejected"):
            counts = [r[g] - r[c] for r in rows if r["state"] == state]
            if counts:
                states.append((period, (state.capitalize(), f"{len(counts):,}", str(sum(d < 0 for d in counts)),
                                        str(counts.count(0)), str(sum(d > 0 for d in counts)), f"{gain_per_hundred(counts):.2f}")))

    write_table("round-quantiles.tex", "llrrrrrrrr",
                ("Series", "Scale", "Rounds", "Min", r"$Q_{.10}$", r"$Q_{.25}$", r"$Q_{.50}$", r"$Q_{.75}$",
                 r"$Q_{.90}$", "Max"), quantiles)
    write_table("round-burden.tex", "llrrrr", ("Series", "Scale", "Gains", "Losses", "Net", r"Loss/gain (\%)"), burden)
    write_table("round-thresholds.tex", "llrrrr", ("Series", "Scale", r"$D\ge1$", r"$D\ge8$", r"$D\ge16$", r"$D\ge32$"), thresholds)
    write_table("round-scale-variance.tex", "lrrrr",
                ("Series", "SD", "Within-scale variance", "Between-scale variance", r"Between (\%)"), scales)
    write_table("round-deletion.tex", "lrrrrr", ("Series", r"Tail (\%)", "$k$", "Upper deleted", "Both deleted", r"Top share (\%)"), deletion)
    write_table("round-state.tex", "llrrrrr", ("Series", "Decision", "Rounds", "$D<0$", "$D=0$", "$D>0$", "Gain/100"), states)
    draw_empirical_cdf(deltas, figure, text, line)
    draw_round_counts(journal, figure, text, line)
