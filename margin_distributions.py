from bisect import bisect_left
from decimal import Decimal
from itertools import accumulate


REASON_LABELS = {
    "holdout.net_profit": "Profit",
    "monte_carlo.shuffle_drawdown": "Shuffle",
    "walk_forward.aggregate.max_drawdown": "Aggregate",
    "walk_forward.stress.max_drawdown": "Stress",
}


def write_margin_distributions(data, write_table):
    profit_quantiles, drawdown_quantiles = [], []
    profit_counts, drawdown_counts, concentrations = [], [], []
    for group in data["groups"]:
        reason = group["assigned_reason"]
        engine = group["engine"]
        n = group["observed_attempts"]
        total = group["archive_attempts"]
        histogram = [(Decimal(value), frequency) for value, frequency in group["margin_frequency"]]
        cumulative = list(accumulate(frequency for _, frequency in histogram))
        percentiles = (10, 25, 50, 75, 90)
        is_profit = reason == "holdout.net_profit"
        divisor = 100 if is_profit else 1
        precision = 2 if is_profit else 3
        quantiles = []
        for percent in percentiles:
            rank = (n * percent + 99) // 100
            value = histogram[bisect_left(cumulative, rank)][0] / divisor
            quantiles.append(f"{value:,.{precision}f}")
        limits = (10, 100, 500, 1000, 5000) if is_profit else (Decimal("0.25"), 1, 2, 5, 10)
        counts = [str(sum(f for margin, f in histogram if margin <= limit * divisor)) for limit in limits]
        label = REASON_LABELS[reason]
        if is_profit:
            profit_quantiles.append((engine, (f"{n}/{total:,}", *quantiles)))
            profit_counts.append((engine, tuple(counts)))
        else:
            drawdown_quantiles.append((engine, (label, f"{n}/{total:,}", *quantiles)))
            drawdown_counts.append((engine, (label, str(n), *counts)))
        profits = group["holdout_profit_summary"]
        equal_pairs = profits["ordered_equal_pairs"]
        collisions = f"{100 * equal_pairs / (n * (n - 1)):.2f}" if n > 1 else "--"
        concentrations.append((
            engine, (label, str(n), str(profits["distinct_values"]),
                     str(profits["largest_multiplicity"]), collisions),
        ))
    quantile_headings = ("10th", "25th", "50th", "75th", "90th")
    write_table("profit-gap-quantiles.tex", "lrrrrrr",
                ("Generator", "Page/archive", *quantile_headings), profit_quantiles)
    write_table("profit-gap-counts.tex", "lrrrrr",
                ("Generator", "10", "100", "500", "1,000", "5,000"), profit_counts)
    write_table("drawdown-gap-quantiles.tex", "llrrrrrr",
                ("Generator", "Check", "Page/archive", *quantile_headings), drawdown_quantiles)
    write_table("drawdown-gap-counts.tex", "llrrrrrr",
                ("Generator", "Check", "Page", "0.25", "1", "2", "5", "10"), drawdown_counts)
    write_table("archived-profit-concentration.tex", "llrrrr",
                ("Generator", "Assigned check", "Page", "Distinct", "Largest tie", r"Equal pairs (\%)"),
                concentrations)
