import json
import math
from collections import Counter, defaultdict
from decimal import Decimal, ROUND_HALF_UP
from itertools import chain
from pathlib import Path
from statistics import median

from reportlab.lib.colors import HexColor, white
from reportlab.pdfgen.canvas import Canvas
from stage_yields import write_stage_yields
from observation_bounds import write_identification_exhibits
from round_distributions import write_round_distributions


ROOT = Path(__file__).resolve().parent
DATA = ROOT / "data"
BUILD = ROOT / "build"
PROPOSAL_LANES = ("broad", "medium", "fine")
PROPOSAL_DECISIONS = ("promoted", "retained", "rejected")

INK = "#182538"
MUTED = "#42536A"
GRID = "#DAE3ED"


def write_table(filename, layout, headings, rows):
    lines = [
        rf"\begin{{tabular}}{{@{{}}{layout}@{{}}}}",
        r"\toprule",
        " & ".join(headings) + r" \\",
        r"\midrule",
    ]
    for label, values in rows:
        if label == "Total":
            lines.append(r"\midrule")
        lines.append(" & ".join((label, *values)) + r" \\")
    lines.extend([r"\bottomrule", r"\end{tabular}"])
    (BUILD / filename).write_text("\n".join(lines) + "\n", encoding="utf-8")


def read_observation_json(directory, name):
    return json.loads((directory / name).read_text(encoding="utf-8"))


def summarize_proposal_cohort(rows, admission):
    by_lane = {lane: Counter() for lane in PROPOSAL_LANES}
    totals = Counter()
    for row in rows:
        guided, control = row["local_guided"], row["local_control"]
        counts = Counter(rounds=1, pairs=row["pairs"], local_guided=guided, local_control=control)
        if admission:
            guided, control = row["c_guided"], row["c_control"]
            counts.update(guided=guided, control=control)
        difference = guided - control
        result = "wins" if difference > 0 else "losses" if difference < 0 else "ties"
        counts.update((row["state"], result))
        by_lane[row["lane"]].update(counts)
        totals.update(counts)
    return totals, by_lane


def local_gain(counts):
    return 100 * (counts["local_guided"] - counts["local_control"]) / counts["pairs"]


def historical_profit_macros():
    accounts = read_observation_json(DATA, "historical-net-equity.json")
    holdout = read_observation_json(DATA, "holdout.json")
    fee = accounts["commission_fraction_per_side"]
    if fee != holdout["fee_fraction_of_executed_price_times_volume_per_fill"]:
        raise ValueError("The two historical exhibits require separate commission labels")
    opening = Decimal(accounts["opening_equity_cents"])
    profits = [Decimal(cents) - opening for cents in accounts["terminal_equity_cents_ascending"]]

    def dollars(cents):
        return f"{(Decimal(cents) / 100).quantize(Decimal('0.01'), rounding=ROUND_HALF_UP):,.2f}"

    maximum = holdout["maximum_retained_holdout_net_profit_cents"]
    target = holdout["required_holdout_profit_cents"]
    return {
        "FillFeePercent": format((100 * Decimal(str(fee))).normalize(), "f"),
        "ReplayAccounts": str(len(profits)),
        "ReplayPositive": str(sum(profit > 0 for profit in profits)),
        "ReplayOpening": dollars(opening),
        "ReplayMinimum": dollars(min(profits)),
        "ReplayMedian": dollars(median(profits)),
        "ReplayMaximum": dollars(max(profits)),
        "HoldoutOpening": f"{holdout['initial_deposit_usd']:,}",
        "HoldoutSlots": str(holdout["retained_parent_slots"]),
        "HoldoutMaximum": dollars(maximum),
        "HoldoutTarget": dollars(target),
        "HoldoutExcess": dollars(maximum - target),
    }


def write_proposal_tables(journal, ledger):
    macros, lane_totals = {}, {}
    admission_rows, local_rows = [], []
    for key, prefix in (("admission", "Admission"), ("interval_i", "Final"), ("interval_ii", "Later")):
        admission = key == "admission"
        total, by_lane = summarize_proposal_cohort(journal[key], admission)
        lane_totals[key] = by_lane
        period = "I" if key == "interval_i" else "II"
        for lane, counts in chain(by_lane.items(), [("Total", total)]):
            values = tuple(f"{counts[k]:,}" for k in ("rounds", "pairs", "local_guided", "local_control"))
            if admission:
                decisions = "/".join(f"{counts[state]:,}" for state in PROPOSAL_DECISIONS)
                admission_rows.append((lane.capitalize(), (*values, f"{counts['guided']:,}", f"{counts['control']:,}", decisions)))
            else:
                rates = tuple(f"{100 * counts[k] / counts['pairs']:.2f}" for k in ("local_guided", "local_control"))
                local_rows.append((period, (lane.capitalize(), *values, *rates, f"{local_gain(counts):+.2f}")))
        g, c = (total["guided"], total["control"]) if admission else (total["local_guided"], total["local_control"])
        pairs = total["pairs"]
        outcome = "" if admission else "Local"
        names = {
            "Pairs": f"{pairs:,}", "Rows": f"{total['rounds']:,}",
            "LocalGuided": f"{total['local_guided']:,}", "LocalControl": f"{total['local_control']:,}",
            outcome + "Guided": f"{g:,}", outcome + "Control": f"{c:,}",
            outcome + "GuidedRate": f"{100 * g / pairs:.2f}", outcome + "ControlRate": f"{100 * c / pairs:.2f}",
            outcome + "Difference": f"{100 * (g - c) / pairs:+.2f}", outcome + "Extra": f"{g - c:,}",
            outcome + "Relative": f"{100 * (g - c) / c:.2f}", "MediumGain": f"{local_gain(by_lane['medium']):.2f}",
        }
        names.update({outcome + s.capitalize(): f"{total[s]:,}" for s in ("wins", "ties", "losses")})
        macros.update({f"MvGP{prefix}{name}": value for name, value in names.items()})

    write_table("mvgp-admission-cohort.tex", "lrrrrrrr",
                ("Scale", "Rounds", "Pairs", "Local G", "Local C", "Admit G", "Admit C", "P/R/J"), admission_rows)
    write_table("mvgp-local-scales.tex", "llrrrrrrr",
                ("Interval", "Scale", "Rounds", "Pairs", "Passes G", "Passes C", "G/100", "C/100", r"$\Delta$/100"), local_rows)
    first, second = lane_totals["interval_i"], lane_totals["interval_ii"]
    first_pairs, second_pairs = (sum(c["pairs"] for c in group.values()) for group in (first, second))
    within, composition = 0.0, 0.0
    for lane in PROPOSAL_LANES:
        w1, w2 = first[lane]["pairs"] / first_pairs, second[lane]["pairs"] / second_pairs
        d1, d2 = local_gain(first[lane]), local_gain(second[lane])
        within += (w1 + w2) * (d2 - d1) / 2
        composition += (d1 + d2) * (w2 - w1) / 2
    macros.update(MvGPWithin=f"{within:+.2f}", MvGPMix=f"{composition:+.2f}", MvGPChange=f"{within+composition:+.2f}")
    reference_mixes = {
        "Interval I mix": [first[s]["pairs"] / first_pairs for s in PROPOSAL_LANES],
        "Interval II mix": [second[s]["pairs"] / second_pairs for s in PROPOSAL_LANES],
        "Equal scale weights": [1 / len(PROPOSAL_LANES)] * len(PROPOSAL_LANES),
    }
    common_mix_rows = []
    for name, weights in reference_mixes.items():
        gains = [sum(w * local_gain(cohort[s]) for w, s in zip(weights, PROPOSAL_LANES))
                 for cohort in (first, second)]
        values = [f"{100 * w:.2f}" for w in weights]
        values.extend(f"{d:+.2f}" for d in (*gains, gains[1] - gains[0]))
        common_mix_rows.append((name, values))
    write_table("mvgp-common-mix.tex", "lrrrrrr",
                ("Reference", "Broad", "Medium", "Fine", "Gain I", "Gain II", "Change"), common_mix_rows)
    macros.update(write_first_admission_table(ledger))
    macros.update(historical_profit_macros())
    declarations = [rf"\newcommand{{\{name}}}{{{value}}}" for name, value in macros.items()]
    (BUILD / "mvgp-summary.tex").write_text("\n".join(declarations) + "\n", encoding="utf-8")
    draw_proposal_scale_yield({"admission": lane_totals["admission"], "final": first})
    write_hint_pairs()


def write_first_admission_table(ledger):
    if ledger["comparison_cohort"] != "interval_ii":
        raise ValueError("The first-admission cohort must match the second paired sample")
    origins = ("guided", "control", "both", "outside")
    by_operator, totals = defaultdict(Counter), Counter()
    paired = 0
    for group in ledger["groups"]:
        origin, count = group["origin"], group["admissions"]
        by_operator[group["operator"]][origin] += count
        totals[origin] += count
        if group["paired"]:
            paired += count
    if totals != Counter(ledger["origin_counts"]) or totals.total() != ledger["first_admissions"]:
        raise ValueError("First-admission counts disagree with the recorded total")
    operator_names = {
        "profit_mutation": "Profit mutation", "profit_crossover": "Profit crossover",
        "approved_entry_period_pair": "Approved entry, two periods",
        "approved_entry_neighbor": "Approved entry, neighbor",
        "approved_entry_transition": "Approved entry, transition",
        "broad_neighbor": "Broad neighbor", None: "Operator unrecorded",
    }
    ordered = sorted(by_operator.items(), key=lambda item: -item[1].total())
    rows = [(operator_names[operator], counts) for operator, counts in ordered]
    formatted = [
        (label, tuple(f"{counts[key]:,}" for key in origins) + (f"{counts.total():,}",))
        for label, counts in chain(rows, [("Total", totals)])
    ]
    write_table("mvgp-admission-operators.tex", "lrrrrr",
                ("Generating operator", "Guided only", "Control only", "Both", "Outside", "Total unique"), formatted)
    return {
        "PtlTotal": f"{totals.total():,}", "PtlGuided": f"{totals['guided']:,}",
        "PtlControl": f"{totals['control']:,}", "PtlOutside": f"{totals['outside']:,}", "PtlPaired": f"{paired:,}",
    }


def write_hint_pairs():
    hint = read_observation_json(DATA, "peer-hints.json")
    both, guided, local, neither = (hint[k] for k in ("both", "guided_only", "local_only", "neither"))
    rows = [
        ("Peer eligible", (str(both), str(guided), str(both + guided))),
        ("Peer ineligible", (str(local), str(neither), str(local + neither))),
        ("Total", (str(both + local), str(guided + neither), str(hint["completed_pairs"]))),
    ]
    write_table("hint-pairs.tex", "lrrr", ("", "Local eligible", "Local ineligible", "Total"), rows)


def text(canvas, x, y, value, size=9, bold=False, color=INK, align="left"):
    canvas.setFillColor(HexColor(color))
    canvas.setFont("Helvetica-Bold" if bold else "Helvetica", size)
    if align == "right":
        canvas.drawRightString(x, y, value)
    elif align == "center":
        canvas.drawCentredString(x, y, value)
    else:
        canvas.drawString(x, y, value)


def line(canvas, x1, y1, x2, y2, color, width=0.7, dash=()):
    canvas.setStrokeColor(HexColor(color))
    canvas.setLineWidth(width)
    canvas.setDash(dash)
    canvas.line(x1, y1, x2, y2)


def figure(filename, height, title):
    canvas = Canvas(str(BUILD / filename), pagesize=(540, height), invariant=True)
    canvas.setTitle(title)
    canvas.setFillColor(white)
    canvas.rect(0, 0, 540, height, fill=1, stroke=0)
    return canvas


def draw_proposal_scale_yield(scale_totals):
    endpoint_groups = (
        ("Admissions to the final evaluator", "admission", "guided", "control"),
        ("Local development passes", "final", "local_guided", "local_control"),
    )
    panels = []
    for title, schema, guided, control in endpoint_groups:
        rows = []
        for lane in PROPOSAL_LANES:
            counts = scale_totals[schema][lane]
            pairs = counts["pairs"]
            rates = tuple(100 * counts[arm] / pairs for arm in (guided, control)) if pairs else ()
            rows.append((lane.capitalize(), pairs, rates))
        panels.append((title, rows))

    peak = max((rate for _, rows in panels for _, _, rates in rows for rate in rates), default=0)
    step = max(5, 5 * math.ceil(peak / 20))
    plot_max = 4 * step
    canvas = figure("mvgp-scale-yield.pdf", 190, "mvGP recorded event yield by search scale")
    text(canvas, 12, 174, "Recorded event yield by search scale", 14, bold=True)
    text(canvas, 12, 159, "Completed journal rounds pooled by search scale", color=MUTED)
    colors = ("#126B6F", "#A0B3C2")
    for x, color, label in zip((391, 466), colors, ("Guided", "Control")):
        canvas.setFillColor(HexColor(color))
        canvas.rect(x, 156, 9, 7, fill=1, stroke=0)
        text(canvas, x + 13, 156, label, size=8)

    for x, (title, rows) in zip((12, 279), panels):
        text(canvas, x, 139, title, 10, bold=True)
        plot_x, plot_width = x + 65, 140
        for tick in range(5):
            tick_x = plot_x + plot_width * tick / 4
            line(canvas, tick_x, 28, tick_x, 130, MUTED if tick == 0 else GRID)
            text(canvas, tick_x, 16, str(tick * step), size=8, color=MUTED, align="center")
        for idx, (lane, pairs, rates) in enumerate(rows):
            y = 115 - 33 * idx
            text(canvas, x, y + 2, lane, size=9, bold=True)
            text(canvas, x, y - 9, f"n = {pairs:,}" if pairs else "No rounds", size=8, color=MUTED)
            for rate, offset, color in zip(rates, (2, -9), colors):
                bar_width = plot_width * rate / plot_max
                canvas.setFillColor(HexColor(color))
                canvas.rect(plot_x, y + offset, bar_width, 8, fill=1, stroke=0)
                text(canvas, plot_x + bar_width + 4, y + offset + 1, f"{rate:.2f}", size=8)

    text(canvas, 270, 4, "Events per 100 enrolled pairs in each arm", size=8, color=MUTED, align="center")
    canvas.save()


def main():
    BUILD.mkdir(exist_ok=True)
    journal = read_observation_json(DATA, "paired-rounds.json")
    ledger = read_observation_json(DATA, "ptl-first-admissions.json")
    write_proposal_tables(journal, ledger)
    write_stage_yields(journal, write_table)
    write_identification_exhibits(journal, ledger, write_table)
    write_round_distributions(write_table, figure, text, line)


if __name__ == "__main__":
    main()
