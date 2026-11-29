from typing import NamedTuple


class RecurrentCounts(NamedTuple):
    decisions: int
    passes: int

    @property
    def yield_per_decision(self):
        return self.passes / self.decisions


def write_processor_exhibits(snapshots, rejections, build, write_table):
    arms = ("RS-CPU", "RS-GPU")
    intervals = []
    rows = []
    for start, end in zip(snapshots, snapshots[1:]):
        seconds = int((end.time - start.time).total_seconds())
        counts = {
            arm: RecurrentCounts(
                end.decisions[arm] - start.decisions[arm],
                end.passes[arm] - start.passes[arm],
            )
            for arm in arms
        }
        if seconds <= 0 or any(c.decisions <= 0 or not 0 <= c.passes <= c.decisions for c in counts.values()):
            raise ValueError("The recurrent interval comparison requires positive time and decisions in both arms")
        intervals.append((seconds, counts))
        values = [f"{seconds}"]
        for arm in arms:
            count = counts[arm]
            values.extend((f"{count.decisions:,}", f"{count.passes}", f"{10_000 * count.yield_per_decision:.2f}"))
        rows.append((end.time.strftime("%H:%M:%S"), values))
    seconds_total = sum(seconds for seconds, _ in intervals)
    totals = {
        arm: RecurrentCounts(
            sum(counts[arm].decisions for _, counts in intervals),
            sum(counts[arm].passes for _, counts in intervals),
        )
        for arm in arms
    }
    total_values = [f"{seconds_total:,}"]
    for arm in arms:
        count = totals[arm]
        total_values.extend((f"{count.decisions:,}", f"{count.passes}", f"{10_000 * count.yield_per_decision:.2f}"))
    rows.append(("Total", total_values))
    write_table(
        "processor-intervals.tex", "lrrrrrrr",
        ("UTC end", "Seconds", "CPU decisions", "Pass", "Per 10k", "GPU decisions", "Pass", "Per 10k"), rows,
    )

    cpu, gpu = (totals[arm] for arm in arms)
    combined_decisions = cpu.decisions + gpu.decisions
    yield_rows = []
    for population in ("As observed", "Common elapsed time", "Common decision mix"):
        yields = []
        for arm in arms:
            if population == "As observed":
                rate = totals[arm].yield_per_decision
            elif population == "Common elapsed time":
                rate = sum(seconds * counts[arm].yield_per_decision for seconds, counts in intervals) / seconds_total
            else:
                rate = sum(
                    (counts["RS-CPU"].decisions + counts["RS-GPU"].decisions) * counts[arm].yield_per_decision
                    for _, counts in intervals
                ) / combined_decisions
            yields.append(10_000 * rate)
        c, g = yields
        yield_rows.append((population, (f"{c:.2f}", f"{g:.2f}", f"{c-g:+.2f}", f"{c/g:.2f}")))
    write_table("processor-standardization.tex", "lrrrr",
                ("Interval weighting", "CPU", "GPU", "Difference", "CPU/GPU"), yield_rows)

    stops = {row["assigned_local_rule"]: row for row in rejections}
    categories = ["Profit 2020", "Development drawdown", "Other annual requirements", "Development pass"]
    rows = []
    for category in categories:
        values = []
        for arm in arms:
            if category in stops:
                count = int(stops[category][arm])
            elif category == "Other annual requirements":
                count = sum(int(row[arm]) for reason, row in stops.items() if reason not in categories)
            else:
                count = totals[arm].passes
            values.extend((f"{count:,}", f"{100 * count / totals[arm].decisions:.3f}"))
        rows.append((category, values))
    write_table("processor-assigned-stops.tex", "lrrrr",
                ("Recorded local outcome", "CPU count", r"CPU (\%)", "GPU count", r"GPU (\%)"), rows)

    q_cpu, q_gpu = cpu.yield_per_decision, gpu.yield_per_decision
    factor_volume = cpu.decisions / gpu.decisions
    factor_yield = q_cpu / q_gpu
    volume_component = (cpu.decisions - gpu.decisions) * (q_cpu + q_gpu) / 2
    yield_component = (q_cpu - q_gpu) * combined_decisions / 2
    macros = {
        "WindowSeconds": f"{seconds_total:,}",
        "CpuPerMinute": f"{60 * cpu.decisions / seconds_total:,.1f}",
        "GpuPerMinute": f"{60 * gpu.decisions / seconds_total:,.1f}",
        "CpuPassPerMinute": f"{60 * cpu.passes / seconds_total:.2f}",
        "GpuPassPerMinute": f"{60 * gpu.passes / seconds_total:.2f}",
        "CountRatio": f"{cpu.passes / gpu.passes:.3f}",
        "VolumeRatio": f"{factor_volume:.2f}",
        "YieldRatio": f"{factor_yield:.2f}",
        "PassDifference": f"{cpu.passes-gpu.passes:,}",
        "VolumeComponent": f"{volume_component:.2f}",
        "YieldComponent": f"{yield_component:.2f}",
    }
    declarations = [rf"\newcommand{{\RS{name}}}{{{value}}}" for name, value in macros.items()]
    (build / "processor-summary.tex").write_text("\n".join(declarations) + "\n", encoding="utf-8")
