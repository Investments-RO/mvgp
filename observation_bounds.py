from collections import Counter, defaultdict


SCALES = ("broad", "medium", "fine")


def credit_bounds(rows, guided_key, control_key):
    counts = Counter()
    for row in rows:
        g, c, n = row[guided_key], row[control_key], row["pairs"]
        counts.update(pairs=n, guided=g, control=c,
                      lower=max(0, g + c - n), upper=min(g, c))
    return counts


def write_identification_exhibits(journal, ledger, write_table):
    bounds_rows, discordant_rows, break_even_rows = [], [], []
    for key, period, g_key, c_key in (
        ("admission", "Early", "c_guided", "c_control"),
        ("interval_i", "I", "local_guided", "local_control"),
        ("interval_ii", "II", "local_guided", "local_control"),
    ):
        rows = journal[key]
        for scale in (*SCALES, "all"):
            subset = rows if scale == "all" else [r for r in rows if r["lane"] == scale]
            counts = credit_bounds(subset, g_key, c_key)
            n, g, c = (counts[k] for k in ("pairs", "guided", "control"))
            lo, hi = counts["lower"], counts["upper"]
            bounds_rows.append((period, (scale.title(), f"{lo:,}", f"{hi:,}", f"{g-hi:,}",
                                         f"{g-lo:,}", f"{c-hi:,}", f"{c-lo:,}")))
            fewest, most = g + c - 2 * hi, g + c - 2 * lo
            if scale == "all":
                discordant_rows.append((period, (f"{fewest:,}", f"{most:,}",
                    f"{100 * fewest / n:.2f}", f"{100 * most / n:.2f}",
                    f"{100 * (g-lo) / most:.2f}", f"{100 * (g-hi) / fewest:.2f}")))
            if key != "admission":
                break_even_rows.append((period, (scale.title(), f"{n:,}", f"{g/c:.3f}",
                                                  f"{100 * (g/c-1):.1f}")))
    write_table("credit-bounds.tex", "llrrrrrr",
                ("Series", "Scale", "Both min", "Both max", "G min", "G max", "C min", "C max"), bounds_rows)
    write_table("discordant-bounds.tex", "lrrrrrr",
                ("Series", "Count min", "Count max", "Rate min", "Rate max", "Share min", "Share max"), discordant_rows)
    write_table("proposal-cost-ratios.tex", "llrrr",
                ("Interval", "Scale", "Pairs", "Break-even cost ratio", r"Cost premium (\%)"), break_even_rows)

    totals = Counter(ledger["origin_counts"])
    known_operators = defaultdict(Counter)
    for row in ledger["groups"]:
        known_operators[row["operator"]][row["origin"]] += row["admissions"]
    classifications = (
        ("Two-period entry", known_operators["approved_entry_period_pair"]),
        ("Neighbor entry", known_operators["approved_entry_neighbor"]),
        ("All operators", totals),
    )
    rows = []
    for label, group in classifications:
        g, c = group["guided"], group["control"]
        rows.append((label, (f"{g:,}", f"{c:,}", f"{g/c:.3f}", f"{100*g/(g+c):.2f}")))
    write_table("origin-break-even.tex", "lrrrr",
                ("Source", "Guided only", "Control only", "Count ratio", r"Equal-yield allocation (\%)"), rows)

    rows = []
    for key in ("guided", "control", "both", "outside"):
        column = totals[key]
        missing = known_operators[None][key]
        coverage = f"{100*(column-missing)/column:.2f}" if column else "--"
        rows.append((key.capitalize(), (f"{column:,}", f"{100*column/ledger['first_admissions']:.2f}",
                                        f"{column-missing:,}", f"{missing:,}", coverage)))
    write_table("origin-coverage.tex", "lrrrrr", ("Origin", "Admitted", r"Share (\%)", "Operator known",
                "Unrecorded", r"Coverage (\%)"), rows)
