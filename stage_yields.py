from collections import Counter


def write_stage_yields(journal, write_table):
    records = journal["admission"]
    scales = ("broad", "medium", "fine")
    transition_rows = []
    decomposition_rows = []
    for scale in (*scales, "all"):
        rows = records if scale == "all" else [r for r in records if r["lane"] == scale]
        pairs = sum(r["pairs"] for r in rows)
        local, fresh = {}, {}
        for arm in ("guided", "control"):
            local[arm] = sum(r[f"local_{arm}"] for r in rows)
            fresh[arm] = sum(r[f"c_{arm}"] for r in rows)
            transition_rows.append((scale.title(), (
                arm.title(), f"{local[arm]:,}", f"{fresh[arm]:,}",
                f"{local[arm] - fresh[arm]:,}", f"{100 * fresh[arm] / local[arm]:.2f}",
            )))
        pg, pc = (local[arm] / pairs for arm in ("guided", "control"))
        qg, qc = (fresh[arm] / local[arm] for arm in ("guided", "control"))
        availability = 100 * (pg - pc) * (qg + qc) / 2
        disposition = 100 * (qg - qc) * (pg + pc) / 2
        decomposition_rows.append((scale.title(), (
            f"{100 * (pg - pc):+.2f}", f"{availability:+.2f}", f"{disposition:+.2f}",
            f"{100 * (fresh['guided'] - fresh['control']) / pairs:+.2f}",
        )))
    write_table("stage-transitions.tex", "llrrrr", (
        "Scale", "Arm", "Local", "Fresh", "Local only", "Fresh per 100 local",
    ), transition_rows)
    write_table("stage-decomposition.tex", "lrrrr", (
        "Scale", "Local gap", "Passage term", "Disposition term", "Fresh gap",
    ), decomposition_rows)
    signs = ("Guided lower", "Tie", "Guided higher")
    def direction(diff):
        return signs[0] if diff < 0 else signs[2] if diff > 0 else signs[1]
    cross = Counter((direction(r["local_guided"] - r["local_control"]),
                     direction(r["c_guided"] - r["c_control"])) for r in records)
    sign_rows = [(local, tuple(str(cross[local, fresh]) for fresh in signs)) for local in signs]
    write_table("stage-directions.tex", "lrrr", ("Local result", *signs), sign_rows)
