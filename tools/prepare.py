#!/usr/bin/env python3
import argparse
from datetime import date, datetime, timedelta, timezone
from hashlib import sha256
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from uuid import uuid4

from market_archive import pack_market_archives


EXECUTOR = "mgen-final/6"
POLICY_VERSION = "mgen-validation/5"
FEEDBACK = ["net_profit_cents"]


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False, allow_nan=False)


def digest(value):
    return sha256(encoded(value).encode()).hexdigest()


def utc_time(seconds):
    return datetime.fromtimestamp(seconds, timezone.utc)


def stamp(seconds):
    return utc_time(seconds).strftime("%Y-%m-%dT%H:%M:%SZ")


def day(value):
    parsed = date.fromisoformat(value)
    if parsed.isoformat() != value:
        raise ValueError(f"Expected a UTC date in YYYY-MM-DD form, got {value!r}")
    return parsed


def split_plan(policy, minutes):
    rules = policy["rules"]
    first, last = utc_time(minutes.first).date(), utc_time(minutes.last).date()
    holdout, through = day(rules["holdout_from"]), day(rules["through"])
    recent = day(policy["recent_from"])
    if not (first <= recent < holdout <= through <= last):
        raise ValueError("Require first data date <= recent_from < holdout_from <= through <= last data date")
    if holdout != date(holdout.year, 1, 1) or holdout.year != through.year:
        raise ValueError("holdout_from must be January 1 and through must fall in the same year")
    years = list(range(first.year, holdout.year + 1))
    if not 2 <= len(years) <= 17 or sorted(period["year"] for period in rules["periods"]) != years:
        raise ValueError("Supply one period for each calendar year, including the holdout year (1–16 development years)")
    windows = policy["windows"]
    if not 1 <= len(windows) <= 8:
        raise ValueError("Supply 1–8 development windows")
    if "walk_forward" in rules and rules["walk_forward"]["windows"] != len(windows):
        raise ValueError("rules.walk_forward.windows must equal the number of development windows")
    previous = None
    for window in windows:
        start, boundary, end = (day(window[key]) for key in ("train_from", "train_to", "oos_to"))
        if not (first <= start < boundary < end <= holdout) or (previous and boundary != previous):
            raise ValueError("Windows must be ordered, stay in development, and have contiguous OOS intervals")
        previous = end
    if previous != holdout:
        raise ValueError("The final oos_to must equal holdout_from")
    return {
        "development_from": first.isoformat(),
        "development_to_exclusive": holdout.isoformat(),
        "holdout_from": holdout.isoformat(),
        "holdout_to_exclusive": (through + timedelta(days=1)).isoformat(),
        "holdout_role": "adaptive_selection",
        "generator_market_bars": "development_only",
        "generator_feedback": FEEDBACK,
        "windows": windows,
    }


def build_bundle(policy, dataset_id, generation, minutes, signal):
    symbol, digits = policy["symbol"], policy["digits"]
    rules = policy["rules"].copy()
    rules["schema"] = "mgen-rules/2"
    rules["market"] = {"symbol": symbol, "signal_timeframe": "H1", "execution_timeframe": "M1"}
    execution = rules["execution"]
    domain = execution["risk_domain"]
    stop = domain["with_stop"]
    low, high = stop["min_bp"], stop["max_bp"]
    if not (type(low) is int and type(high) is int and 1 <= low <= high <= 65535):
        raise ValueError("With-stop risk bounds must be integers in [1, 65535]")
    if "reference_bp" in stop and not (type(stop["reference_bp"]) is int and low <= stop["reference_bp"] <= high):
        raise ValueError("reference_bp must lie within the risk bounds")
    with_stop = {**stop, "basis": "equity_at_entry", "step_bp": 1}
    risk_domain = {"schema": "mgen-risk-domain/1", "with_stop": with_stop, "without_stop": "fixed_lots"}
    rules["execution"] = {**execution, "risk_domain": risk_domain}
    if rules["execution"].get("require_mt5_parity"):
        raise ValueError("This evaluator runs simulations on MT5 history and requires require_mt5_parity to be false")
    if policy["account"]["currency"] != "USD":
        raise ValueError("The simulator requires a USD account")
    split = split_plan(policy, minutes)
    rules_json = encoded(rules)
    if len(rules_json.encode()) > 65536:
        raise ValueError("Rules exceed the native 65536-byte limit")
    rules_sha = sha256(rules_json.encode()).hexdigest()
    profile = {
        "policy_version": POLICY_VERSION,
        "rules": rules,
        "rules_json": rules_json,
        "rules_sha256": rules_sha,
        "account": policy["account"],
        "simulation_risk": policy["simulation_risk"],
        "recent_from": policy["recent_from"],
        "holdout_from": split["holdout_from"],
        "windows": split["windows"],
    }
    profile["policy_digest"] = digest(profile)
    profile["dataset"] = {
        "id": dataset_id,
        "symbol": symbol,
        "timeframe": "M1",
        "time_zone": "UTC",
        "source_provenance": {"timezone": "UTC"},
        "source_sha256": minutes.source_sha256,
        "digits": digits,
        "rows_count": minutes.rows,
        "starts_at": stamp(minutes.first),
        "ends_at": stamp(minutes.last),
    }
    data = {
        "schema_version": "mgen-market/2",
        "symbol": symbol,
        "clock_schema": "market-clock/1",
        "source_timezone": "UTC",
        "canonical_timezone": "UTC",
        "time_transform": "identity_utc",
        "calendar": "fixed_3600s_hour_buckets/1",
        "missing_bars": "observed_bars_only",
        "source_price_basis": "bid",
        "source_volume_kind": "tick_count",
        "price_basis": "bid",
        "volume_kind": "tick_count",
        "signal_period": "H1",
        "execution_period": "M1",
        "resampling": "utc-hour-open-left-closed",
        "signal_available_at": "closed-h1",
        "price_digits": digits,
        "rows": minutes.rows,
        "first_m1_open": stamp(minutes.first),
        "last_m1_open": stamp(minutes.last),
        "payload_sha256": minutes.payload_sha256,
    }
    data["semantic_digest"] = digest(data)
    data.update(dataset_id=dataset_id, source_sha256=minutes.source_sha256,
                file_sha256=minutes.sha256, hourly_sha256=signal.sha256)
    context = ":".join(("mgen-evaluation-context/1", EXECUTOR, profile["policy_digest"], minutes.sha256, signal.sha256))
    method = "mvgp.model-guided-variation"
    manifest = {
        "schema_version": "mgen-experiment/1",
        "engine_id": "mvgp",
        "experiment_id": generation,
        "method_id": method,
        "research_pipeline": {
            "schema": "research-pipeline/1",
            "pipeline_id": "mgen.native",
            "task_type": "strategy_search",
            "method_id": method,
            "stage_id": "search",
            "protocol_id": EXECUTOR,
        },
        "policy_digest": profile["policy_digest"],
        "rules_sha256": rules_sha,
        "validation_executor": EXECUTOR,
        "evaluation_context_id": sha256(context.encode()).hexdigest(),
        "data_manifest": data,
        "risk_domain": risk_domain,
        "split_plan": split,
        "selection_policy": {
            "id": "adaptive-selection-net-profit/1",
            "refit_inner_feedback": "optional_matured_net_profit",
            "feedback": FEEDBACK,
        },
    }
    manifest["manifest_digest"] = digest(manifest)
    return {
        "source": {"file_sha256": minutes.sha256, "payload_sha256": minutes.payload_sha256, "bytes": minutes.bytes},
        "contract": {
            "generator": "mvgp",
            "generation": generation,
            "profile": profile,
            "experiment_manifest": manifest,
            "final_validation": {"hourly_sha256": signal.sha256, "executor": EXECUTOR},
        },
    }


def main():
    parser = argparse.ArgumentParser(description="Prepare native mvGP archives and a pinned experiment contract")
    parser.add_argument("policy", type=Path)
    parser.add_argument("minutes", type=Path)
    parser.add_argument("signal", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        policy = json.loads(args.policy.read_text(encoding="utf-8"))
        symbol, digits = policy["symbol"], policy["digits"]
        if not isinstance(symbol, str) or not symbol or len(symbol.encode()) > 63 or "\x00" in symbol:
            raise ValueError("symbol must be a nonempty string of at most 63 bytes")
        if type(digits) is not int or not 0 <= digits <= 6:
            raise ValueError("digits must be an integer in [0, 6]")
        if args.output.exists():
            raise ValueError(f"Output already exists: {args.output}")
        dataset_id, generation = str(uuid4()), str(uuid4())
        with TemporaryDirectory(dir=args.output.parent, prefix=".mvgp-inputs-") as temporary:
            stage = Path(temporary) / "inputs"
            stage.mkdir(mode=0o700)
            minutes_path, signal_path = stage / "m1.bin", stage / "h1.bin"
            minutes, signal = pack_market_archives(args.minutes, minutes_path, signal_path,
                                                   signal_source=args.signal, dataset_id=dataset_id, digits=digits)
            bundle = build_bundle(policy, dataset_id, generation, minutes, signal)
            minutes_path.rename(stage / f"{minutes.sha256}.bin")
            signal_path.rename(stage / f"{signal.sha256}.bin")
            (stage / "contract.json").write_text(encoded(bundle) + "\n", encoding="utf-8")
            stage.rename(args.output)
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"mvGP input preparation failed: {error}\n")
    print(args.output)


if __name__ == "__main__":
    main()
