import csv
import json
import math
from collections import Counter, defaultdict
from dataclasses import dataclass
from datetime import datetime
from decimal import Decimal
from itertools import chain
from pathlib import Path

from reportlab.lib.colors import HexColor, white
from reportlab.pdfgen.canvas import Canvas
from observation_bounds import write_identification_exhibits
from margin_distributions import write_margin_distributions
from processor_exhibits import write_processor_exhibits
from round_distributions import write_round_distributions


ROOT = Path(__file__).resolve().parent
DATA = ROOT / "data"
BUILD = ROOT / "build"
PROPOSAL_LANES = ("broad", "medium", "fine")
PROPOSAL_DECISIONS = ("promoted", "retained", "rejected")

ENGINES = ("DRL", "GP", "RS-GPU", "RS-CPU")
PROJECT_ENGINES = ("mGen1", "mGen2", "mGen3", "mGen4")
ENGINE_COLORS = ("#126B6F", "#244C80", "#58488A", "#A85231")
INK = "#182538"
MUTED = "#42536A"
GRID = "#DAE3ED"
PAPER = "#F2F6FA"

REJECTION_GROUPS = ("Development drawdown", "Profit 2020", "Other annual criteria")
REJECTION_COLORS = ("#294F77", "#126B6F", "#DEB565")


@dataclass(frozen=True)
class Snapshot:
    time: datetime
    decisions: dict[str, int]
    passes: dict[str, int]


@dataclass(frozen=True)
class Summary:
    engine: str
    seconds: int
    local_decisions: int
    local_passes: int
    final_decisions: int
    final_acceptances: int
    acceptance_profit_first_failures: int

    @property
    def decisions_per_minute(self):
        return self.local_decisions * 60 / self.seconds

    @property
    def local_pass_percent(self):
        return self.local_passes * 100 / self.local_decisions

    @property
    def final_pass_percent(self):
        if self.final_decisions:
            return self.final_acceptances * 100 / self.final_decisions
        return None


def read_csv(name):
    with (DATA / name).open(encoding="utf-8-sig", newline="") as file:
        return list(csv.DictReader(file))


def read_snapshots():
    return [
        Snapshot(
            time=datetime.fromisoformat(row["timestamp_utc"]),
            decisions={engine: int(row[f"{engine}_local_decisions"]) for engine in ENGINES},
            passes={engine: int(row[f"{engine}_local_passes"]) for engine in ENGINES},
        )
        for row in read_csv("snapshots.csv")
    ]


def summarize(snapshots):
    first, last = snapshots[0], snapshots[-1]
    seconds = int((last.time - first.time).total_seconds())
    final = {row["engine"]: row for row in read_csv("final_verdicts.csv")}
    engines = [
        Summary(
            engine=engine,
            seconds=seconds,
            local_decisions=last.decisions[engine] - first.decisions[engine],
            local_passes=last.passes[engine] - first.passes[engine],
            final_decisions=int(final[engine]["completed_final_decisions"]),
            final_acceptances=int(final[engine]["final_acceptances"]),
            acceptance_profit_first_failures=int(final[engine]["assigned_first_failure_acceptance_profit"]),
        )
        for engine in ENGINES
    ]
    total = Summary(
        engine="Total",
        seconds=seconds,
        local_decisions=sum(engine.local_decisions for engine in engines),
        local_passes=sum(engine.local_passes for engine in engines),
        final_decisions=sum(engine.final_decisions for engine in engines),
        final_acceptances=sum(engine.final_acceptances for engine in engines),
        acceptance_profit_first_failures=sum(engine.acceptance_profit_first_failures for engine in engines),
    )
    return [*engines, total]


def write_summary(summary, snapshots):
    columns = (
        "engine",
        "start_utc",
        "end_utc",
        "duration_seconds",
        "local_decisions",
        "local_decisions_per_minute",
        "local_passes",
        "local_pass_percent",
        "completed_final_decisions",
        "final_acceptances",
        "final_pass_percent",
        "assigned_first_failure_acceptance_profit",
    )
    start_utc = snapshots[0].time.isoformat().replace("+00:00", "Z")
    end_utc = snapshots[-1].time.isoformat().replace("+00:00", "Z")
    with (BUILD / "summary.csv").open("w", encoding="utf-8", newline="") as file:
        writer = csv.writer(file, lineterminator="\n")
        writer.writerow(columns)
        for row in summary:
            final_percent = row.final_pass_percent
            writer.writerow((
                row.engine,
                start_utc,
                end_utc,
                row.seconds,
                row.local_decisions,
                f"{row.decisions_per_minute:.6f}",
                row.local_passes,
                f"{row.local_pass_percent:.6f}",
                row.final_decisions,
                row.final_acceptances,
                "" if final_percent is None else f"{final_percent:.6f}",
                row.acceptance_profit_first_failures,
            ))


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


def write_tex(summary):
    rows = [
        (
            row.engine,
            (
                f"{row.local_decisions:,}",
                f"{row.decisions_per_minute:,.1f}",
                f"{row.local_passes:,}",
                f"{row.local_pass_percent:.4f}",
                f"{row.final_decisions:,}",
                f"{row.final_acceptances:,}",
            ),
        )
        for row in summary
    ]
    write_table(
        "results.tex",
        "lrrrrrr",
        ("Engine", "Local decisions", "Decisions/min", "Local passes", r"Local pass (\%)", "Final verdicts", "Accepted"),
        rows,
    )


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


def write_proposal_tables():
    journal = read_observation_json(DATA, "paired-rounds.json")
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
    macros.update(write_first_admission_table(journal["intervals"]["interval_ii"]["cutoff_utc"]))
    declarations = [rf"\newcommand{{\{name}}}{{{value}}}" for name, value in macros.items()]
    (BUILD / "mvgp-summary.tex").write_text("\n".join(declarations) + "\n", encoding="utf-8")
    draw_proposal_scale_yield({"admission": lane_totals["admission"], "final": first})
    write_hint_pairs()
    write_register_observation()


def write_first_admission_table(cutoff):
    ledger = read_observation_json(DATA, "ptl-first-admissions.json")
    if ledger["cutoff_inclusive_utc"] != cutoff:
        raise ValueError("Paper-trading and paired observation cutoffs differ")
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


def write_register_observation():
    observation = read_observation_json(DATA, "fleet-observation.json")
    fleet = observation["publication_bucket"]
    archive = observation["terminal_archive"]
    paper = observation["paper_trading"]
    fleet_time = datetime.fromisoformat(fleet["bucket_utc"])
    archive_time = datetime.fromisoformat(archive["observed_at_utc"])
    paper_time = datetime.fromisoformat(paper["received_at_utc"])
    paragraph = (
        f"On {fleet_time:%d %B %Y}, the active generation's status bucket labeled "
        f"{fleet_time:%H:%M:%S} UTC listed {fleet['published']:,} published entries. "
        f"At {paper_time:%H:%M:%S} UTC the paper-trading register listed {paper['strategies']:,} strategies, "
        f"including {paper['running']:,} with a running paper replay. At {archive_time:%H:%M:%S} UTC "
        f"the mvGP archive held {archive['passed']:,} terminal attempts marked passed. "
        r"An attempt is an evaluation record. These three system-wide counts have different units "
        r"and no guided/control assignment \cite{ptlregister}."
    )
    (BUILD / "mvgp-register.tex").write_text(paragraph + "\n", encoding="utf-8")


def write_hint_pairs():
    hint = read_observation_json(DATA, "peer-hints.json")
    both, guided, local, neither = (hint[k] for k in ("both", "guided_only", "local_only", "neither"))
    counts = (both, guided, local, neither, both + guided, both + local)
    write_table("hint-pairs.tex", "rrrrrrr",
                ("Pairs", "Both", "Hint only", "Local only", "Neither", "Hint eligible", "Local eligible"),
                [(str(hint["completed_pairs"]), tuple(str(n) for n in counts))])


def write_project_tables():
    historical = read_observation_json(DATA, "historical-appendix.json")
    reasons = (
        "holdout.net_profit", "walk_forward.stress.max_drawdown",
        "monte_carlo.shuffle_drawdown", "walk_forward.aggregate.max_drawdown",
    )
    archive_rows = []
    for engine in (*PROJECT_ENGINES, "Total"):
        statistics = historical["archive"]["generators"][engine]
        counts = (statistics["terminal"], statistics["accepted"], *(statistics["blockers"][reason] for reason in reasons))
        archive_rows.append((engine, tuple(f"{count:,}" for count in counts)))
    write_table(
        "project-archive.tex",
        "lrrrrrr",
        ("Engine", "Terminal", "Accepted", "Profit", "Stress DD", "Shuffle DD", "Window DD"),
        archive_rows,
    )

    profit_fields = ("total", "negative_2026", "positive_below_2026", "at_or_above_2026", "passed")
    profit_rows = [
        (engine, tuple(f"{historical['profit_bands'][engine][field]:,}" for field in profit_fields))
        for engine in PROJECT_ENGINES
    ]
    write_table(
        "project-profit.tex",
        "lrrrrr",
        ("Engine", "Outcomes", "Negative", "Positive below", "At or above", "Accepted"),
        profit_rows,
    )

    rates = historical["activity"]["rates_per_minute"]
    units = (
        "Completed CPU evaluations",
        "Completed GP scores",
        "Measured ML development evaluations",
        "Measured ML development evaluations",
    )
    status_rows = [
        (engine, (f"{rates[engine]:,.1f}", unit))
        for engine, unit in zip(PROJECT_ENGINES, units)
    ]
    write_table("project-status.tex", "lrl", ("Engine", "Rate per minute", "Reported activity unit"), status_rows)


def write_margin_tables():
    margins = read_observation_json(DATA, "historical-appendix.json")["margins"]["generators"]
    profit_rows = []
    blocker_rows = []
    drawdown_labels = {
        "walk_forward.stress.max_drawdown": "Execution stress",
        "monte_carlo.shuffle_drawdown": "Shuffle Monte Carlo",
        "walk_forward.aggregate.max_drawdown": "Windowed aggregate",
    }
    for engine in PROJECT_ENGINES:
        best = margins[engine]["highest_profit_rejection"]
        actual = Decimal(best["net_profit_usd_cents"]) / 100
        threshold = Decimal(best["threshold_usd_cents"]) / 100
        profit_rows.append((engine, (
            f"{actual:,.2f}", f"{threshold - actual:,.2f}",
            str(best["trades"]), f"{best['drawdown_percent']:.3f}",
        )))
        for reason, sample in margins[engine]["blockers"].items():
            blocker_rows.append((engine, (
                drawdown_labels[reason], f"{sample['archive_count']:,}", str(sample["sample_size"]),
                f"{sample['min_excess_pp']:.4f}", f"{sample['max_excess_pp']:.4f}",
            )))
    write_table(
        "profit-shortfalls.tex",
        "lrrrr",
        ("Engine", "Net profit (USD)", "Shortfall (USD)", "Trades", r"Drawdown (\%)"),
        profit_rows,
    )
    write_table(
        "post-profit-margins.tex",
        "llrrrr",
        ("Engine", "Drawdown check", "Archive count", "Measured", "Min excess", "Max excess"),
        blocker_rows,
    )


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


def vertical_scale(peak):
    step = 10 ** math.floor(math.log10(peak / 3))
    for multiple in (1, 2, 2.5, 5, 10):
        interval = step * multiple
        if interval * 4 >= peak:
            return interval
    raise ValueError("Unable to scale the observed decision rates")


def throughput_panel(canvas, x, y, widths, times, rates, mean, name, color):
    width, height = widths
    step = vertical_scale(max(rates))
    y_max = step * 4

    def graph_x(minutes):
        return x + width * minutes / 25

    def graph_y(rate):
        return y + height * rate / y_max

    text(canvas, x, y + height + 12, name, 10, bold=True)
    text(canvas, x + width, y + height + 12, f"Window mean {mean:.2f}", color=MUTED, align="right")
    for level in range(5):
        rate = level * step
        draw_y = graph_y(rate)
        line(canvas, x, draw_y, x + width, draw_y, GRID)
        text(canvas, x - 6, draw_y - 3, f"{rate:g}", size=8, color=MUTED, align="right")
    for minute in range(0, 26, 5):
        draw_x = graph_x(minute)
        line(canvas, draw_x, y, draw_x, y - 3, MUTED)
        text(canvas, draw_x, y - 13, str(minute), size=8, color=MUTED, align="center")
    line(canvas, x, graph_y(mean), graph_x(times[-1]), graph_y(mean), MUTED, 0.9, (4, 3))
    for index, rate in enumerate(rates):
        left = graph_x(times[index])
        right = graph_x(times[index + 1])
        level = graph_y(rate)
        line(canvas, left, level, right, level, color, width=2)
        if index + 1 < len(rates):
            line(canvas, right, level, right, graph_y(rates[index + 1]), color, width=1)


def draw_throughput(snapshots, summary):
    canvas = figure("throughput.pdf", 318, "Observed rates of local decisions")
    text(canvas, 12, 303, "Local decisions per minute", 14, bold=True)
    text(canvas, 12, 288, "Thousands of decisions per minute. Vertical scales differ by panel.", color=MUTED)
    first_time = snapshots[0].time
    times = [(entry.time - first_time).total_seconds() / 60 for entry in snapshots]
    for index, row in enumerate(summary[:-1]):
        rates = [
            (end.decisions[row.engine] - start.decisions[row.engine]) * 0.06
            / (end.time - start.time).total_seconds()
            for start, end in zip(snapshots, snapshots[1:])
        ]
        x = 38 + (index % 2) * 264
        y = 174 - (index // 2) * 122
        throughput_panel(canvas, x, y, (216, 84), times, rates, row.decisions_per_minute / 1000, row.engine, ENGINE_COLORS[index])
    text(canvas, 270, 25, "Elapsed minutes from first counter snapshot", align="center")
    text(canvas, 270, 10, "Solid: interval rate     Dashed: full-window rate", size=8, color=MUTED, align="center")
    canvas.save()


def card(canvas, x, y, width, title, value, detail):
    canvas.setFillColor(HexColor(PAPER))
    canvas.rect(x, y, width, 75, fill=1, stroke=0)
    text(canvas, x + 10, y + 55, title, size=9, bold=True)
    text(canvas, x + 10, y + 29, f"{value:,}", size=22, bold=True)
    text(canvas, x + 10, y + 11, detail, size=8, color=MUTED)


def draw_stages(total):
    canvas = figure("stages.pdf", 173, "Recorded local decisions, final verdicts and later gate exposures")
    text(canvas, 12, 156, "Recorded decisions by stage", 14, bold=True)
    text(canvas, 12, 140, "Event counts over the same 1,496-second observation window", color=MUTED)
    cards = (
        ("Local decisions", total.local_decisions, "Passes and rejections"),
        ("Local passes", total.local_passes, "Reported local events"),
        ("Final verdicts", total.final_decisions, "Completed evaluations"),
        ("Final acceptances", total.final_acceptances, "Passed all enabled gates"),
    )
    for index, (title, value, detail) in enumerate(cards):
        card(canvas, 12 + index * 130, 54, 126, title, value, detail)
    text(canvas, 12, 31, f"{total.acceptance_profit_first_failures:,} first failures at the acceptance-period net-profit requirement", bold=True)
    text(canvas, 12, 15, "Later final gates received zero observed exposure. Totals do not establish candidate pairing.", color=MUTED)
    canvas.save()


def read_local_rejections():
    groups = {engine: [0] * len(REJECTION_GROUPS) for engine in ENGINES}
    for row in read_csv("local_rejections.csv"):
        rule = row["assigned_local_rule"]
        group = REJECTION_GROUPS.index(rule) if rule in REJECTION_GROUPS else 2
        for engine in ENGINES:
            groups[engine][group] += int(row[engine])
    return groups


def draw_rejections(groups):
    canvas = figure("local-rejections.pdf", 212, "Composition of assigned local rejections")
    text(canvas, 12, 196, "Where local evaluations stopped", 14, bold=True)
    text(canvas, 12, 180, "Share of additional assigned local rejections within each configuration", color=MUTED)
    plot_x, plot_width = 67, 390
    for index, (engine, counts) in enumerate(groups.items()):
        y = 145 - index * 26
        text(canvas, 12, y + 3, engine, bold=True)
        total = sum(counts)
        x = plot_x
        for count, color in zip(counts, REJECTION_COLORS):
            width = count / total * plot_width
            canvas.setFillColor(HexColor(color))
            canvas.rect(x, y, width, 15, fill=1, stroke=0)
            if width >= 35:
                label_color = INK if color == REJECTION_COLORS[2] else "#FFFFFF"
                text(canvas, x + width / 2, y + 4, f"{count / total:.1%}", size=8, color=label_color, align="center")
            x += width
        text(canvas, 529, y + 3, f"{total:,}", color=MUTED, align="right")
    for percent in (0, 25, 50, 75, 100):
        x = plot_x + plot_width * percent / 100
        line(canvas, x, 61, x, 57, MUTED)
        text(canvas, x, 44, f"{percent}%", size=8, color=MUTED, align="center")
    for index, (group, color) in enumerate(zip(REJECTION_GROUPS, REJECTION_COLORS)):
        x = 12 + index * 167
        canvas.setFillColor(HexColor(color))
        canvas.rect(x, 15, 9, 9, fill=1, stroke=0)
        text(canvas, x + 14, 15, group, size=8)
    canvas.save()


def main():
    BUILD.mkdir(exist_ok=True)
    snapshots = read_snapshots()
    summary = summarize(snapshots)
    write_summary(summary, snapshots)
    write_tex(summary)
    write_project_tables()
    write_margin_tables()
    write_margin_distributions(read_observation_json(DATA, "threshold-distributions.json"), write_table)
    write_proposal_tables()
    write_identification_exhibits(read_observation_json(DATA, "paired-rounds.json"),
                                  read_observation_json(DATA, "ptl-first-admissions.json"), write_table)
    write_processor_exhibits(snapshots, read_csv("local_rejections.csv"), BUILD, write_table)
    write_round_distributions(write_table, figure, text, line)
    draw_throughput(snapshots, summary)
    draw_stages(summary[-1])
    draw_rejections(read_local_rejections())


if __name__ == "__main__":
    main()

