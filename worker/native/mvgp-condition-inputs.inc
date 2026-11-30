static MvgpConditionVector model_condition_schema(const GpContract *contract)
{
    MvgpConditionVector result = {0};
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) result.margin[i] = NAN;
    for(int i = 0; i < contract->historical_count; i++) {
        if(contract->historical_cents[i] >= 0)
            result.active |= UINT64_C(1) << (MVGP_CONDITION_PROFIT_BASE + i);
        if(contract->historical_min_trades[i] > 0)
            result.active |= UINT64_C(1) << (MVGP_CONDITION_TRADES_BASE + i);
    }
    const struct { unsigned stage, condition; } drawdowns[] = {
        {GP_DD_DEVELOPMENT, MVGP_CONDITION_LOCAL_DRAWDOWN},
        {GP_DD_WALK_FORWARD, MVGP_CONDITION_WF_DRAWDOWN},
        {GP_DD_WALK_FORWARD_STRESS, MVGP_CONDITION_WF_STRESS},
        {GP_DD_MONTE_CARLO_SHUFFLE, MVGP_CONDITION_MC_SHUFFLE},
        {GP_DD_MONTE_CARLO_BLOCKS, MVGP_CONDITION_MC_BLOCKS},
        {GP_DD_HOLDOUT, MVGP_CONDITION_HOLDOUT_DRAWDOWN}
    };
    if(contract->risk.max_drawdown_pct > 0)
        for(size_t i = 0; i < sizeof(drawdowns) / sizeof(drawdowns[0]); i++)
            if(contract->drawdown_stages & drawdowns[i].stage)
                result.active |= UINT64_C(1) << drawdowns[i].condition;
    if(contract->walk_forward && contract->positive_windows > 0)
        result.active |= UINT64_C(1) << MVGP_CONDITION_WF_POSITIVE;
    if(contract->holdout_profit_cents >= 0)
        result.active |= UINT64_C(1) << MVGP_CONDITION_HOLDOUT_PROFIT;
    if(contract->holdout_min_trades > 0)
        result.active |= UINT64_C(1) << MVGP_CONDITION_HOLDOUT_TRADES;
    return result;
}

static bool model_condition_margin(MvgpConditionVector *out, unsigned condition, long double value,
                                    long double threshold, bool upper_bound, bool exact)
{
    const long double margin = (upper_bound ? threshold - value : value - threshold) / fmaxl(1, fabsl(threshold));
    if(condition >= MVGP_CONDITIONS || !isfinite(value) || !isfinite(threshold) || !isfinite((double)margin)) return false;
    const uint64_t bit = UINT64_C(1) << condition;
    if(exact) out->exact |= bit;
    else out->exact &= ~bit;
    out->margin[condition] = (double)margin;
    return true;
}

static void model_condition_value(MvgpConditionVector *out, unsigned condition, long double value,
                                   long double threshold, bool upper_bound, bool passed, bool exact)
{
    if(!model_condition_margin(out, condition, value, threshold, upper_bound, exact)) return;
    const uint64_t bit = UINT64_C(1) << condition;
    out->known |= bit;
    if(passed) out->passed |= bit;
    else out->passed &= ~bit;
}

static void model_conditions_merge(MvgpConditionVector *into, const MvgpConditionVector *from)
{
    into->active = from->active;
    const uint64_t measurement = from->exact | (from->known & ~into->exact);
    const uint64_t verdict = from->known & (measurement | ~into->known);
    into->passed = (into->passed & ~verdict) | (from->passed & verdict);
    into->exact |= from->exact;
    into->known |= from->known;
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++)
        if(measurement & (UINT64_C(1) << i)) into->margin[i] = from->margin[i];
}

static MvgpConditionVector model_local_conditions(const GpContract *contract, const GpLocalMeasurements *values)
{
    MvgpConditionVector result = model_condition_schema(contract);
    GpContract observed = *contract;
    observed.drawdown_stages |= contract->observation_drawdown_stages;
    for(int i = 0; i < observed.historical_count; i++) {
        if(observed.historical_cents[i] < 0)
            observed.historical_cents[i] = contract->observation_historical_cents[i];
        if(observed.historical_min_trades[i] <= 0)
            observed.historical_min_trades[i] = contract->observation_historical_min_trades[i];
    }
    const GpLocalConstraints rules = gp_local_constraints(&observed, values);
    for(int i = 0; i < observed.historical_count; i++) {
        const uint16_t bit = (uint16_t)(1u << i);
        if(rules.profit_known & bit)
            model_condition_value(&result, MVGP_CONDITION_PROFIT_BASE + i, values->cents[i],
                                  observed.historical_cents[i], false, (rules.profit_passed & bit) != 0, true);
        if(rules.trades_known & bit)
            model_condition_value(&result, MVGP_CONDITION_TRADES_BASE + i, values->trades[i],
                                  observed.historical_min_trades[i], false, (rules.trades_passed & bit) != 0, true);
    }
    if(rules.drawdown_known)
        model_condition_value(&result, MVGP_CONDITION_LOCAL_DRAWDOWN, values->drawdown,
                              contract->risk.max_drawdown_pct, true, rules.drawdown_passed,
                              !values->drawdown_stop_at && values->observed_until >= contract->holdout);
    return result;
}

static bool model_json_is(const json_object *object, const char *field, const char *text)
{
    json_object *value = json_object_object_get(object, field);
    return json_object_is_type(value, json_type_string) && !strcmp(json_object_get_string(value), text);
}

static bool model_json_number(const json_object *object, const char *field, long double *value)
{
    json_object *item = json_object_object_get(object, field);
    if(json_object_is_type(item, json_type_int)) *value = json_object_get_int64(item);
    else if(json_object_is_type(item, json_type_double)) *value = json_object_get_double(item);
    else return false;
    return isfinite(*value);
}

static void model_report_drawdown(MvgpConditionVector *out, unsigned condition, const json_object *metrics,
                                   double limit, bool complete)
{
    long double value;
    if(limit <= 0 || !model_json_number(metrics, "max_drawdown_pct", &value) || value < 0) return;
    const bool passed = gp_drawdown_passes((double)value, limit);
    if(complete || !passed) model_condition_value(out, condition, value, limit, true, passed, complete);
}

static MvgpConditionVector model_final_conditions(const GpContract *contract, const json_object *report)
{
    MvgpConditionVector result = model_condition_schema(contract);
    json_object *coverage = json_object_object_get(report, "stage_observations");
    json_object *stop = json_object_object_get(json_object_object_get(report, "diagnostics"), "drawdown_stop");
    const bool holdout_stopped = model_json_is(stop, "stage", "holdout");
    const bool wf_stopped = model_json_is(stop, "stage", "walk_forward");
    const bool holdout_complete = model_json_is(coverage, "holdout", "observed") && !holdout_stopped;
    const bool wf_complete = model_json_is(coverage, "walk_forward", "observed") && !wf_stopped;
    json_object *holdout = json_object_object_get(report, "holdout");
    long double value;
    const int64_t profit_threshold = contract->holdout_profit_cents >= 0 ? contract->holdout_profit_cents :
                                       contract->observation_holdout_profit_cents;
    const int trades_threshold = contract->holdout_min_trades > 0 ? contract->holdout_min_trades :
                                 contract->observation_holdout_min_trades;
    if(holdout_complete && profit_threshold >= 0 && model_json_number(holdout, "net_profit_cents", &value))
        model_condition_value(&result, MVGP_CONDITION_HOLDOUT_PROFIT, value, profit_threshold, false,
                              value >= profit_threshold, true);
    if(holdout_complete && trades_threshold > 0 && model_json_number(holdout, "trades", &value) && value >= 0)
        model_condition_value(&result, MVGP_CONDITION_HOLDOUT_TRADES, value, trades_threshold, false,
                              value >= trades_threshold, true);
    const unsigned measured_drawdowns = contract->drawdown_stages | contract->observation_drawdown_stages;
    if(measured_drawdowns & GP_DD_HOLDOUT)
        model_report_drawdown(&result, MVGP_CONDITION_HOLDOUT_DRAWDOWN, holdout,
                              contract->risk.max_drawdown_pct, holdout_complete);
    if(holdout_stopped && (measured_drawdowns & GP_DD_HOLDOUT) &&
       model_json_number(stop, "drawdown_pct", &value) && value > contract->risk.max_drawdown_pct)
        model_condition_value(&result, MVGP_CONDITION_HOLDOUT_DRAWDOWN, value,
                              contract->risk.max_drawdown_pct, true, false, false);

    json_object *windows = json_object_object_get(report, "development");
    const int positive_threshold = contract->positive_windows > 0 ? contract->positive_windows :
                                   contract->observation_positive_windows;
    if(contract->walk_forward && positive_threshold > 0) {
        if(wf_complete && model_json_number(windows, "positive_windows", &value) && value >= 0)
            model_condition_value(&result, MVGP_CONDITION_WF_POSITIVE, value, positive_threshold, false,
                                  value >= positive_threshold, true);
        else {
            json_object *partial = json_object_object_get(coverage, "positive_windows");
            long double remaining;
            if(model_json_number(partial, "observed", &value) && value >= 0 &&
               model_json_number(partial, "remaining", &remaining) && remaining >= 0) {
                if(value >= positive_threshold)
                    model_condition_value(&result, MVGP_CONDITION_WF_POSITIVE, value, positive_threshold,
                                          false, true, false);
                else if(value + remaining < positive_threshold)
                    model_condition_value(&result, MVGP_CONDITION_WF_POSITIVE, value + remaining, positive_threshold,
                                          false, false, false);
            }
        }
    }
    if(contract->walk_forward && (measured_drawdowns & GP_DD_WALK_FORWARD))
        model_report_drawdown(&result, MVGP_CONDITION_WF_DRAWDOWN, json_object_object_get(windows, "aggregate"),
                              contract->risk.max_drawdown_pct, wf_complete);
    if(contract->walk_forward && (measured_drawdowns & GP_DD_WALK_FORWARD_STRESS))
        model_report_drawdown(&result, MVGP_CONDITION_WF_STRESS, json_object_object_get(windows, "stress"),
                              contract->risk.max_drawdown_pct, wf_complete);

    json_object *mc = json_object_object_get(report, "monte_carlo");
    json_object *precision = json_object_object_get(mc, "conditional_precision");
    const struct { unsigned stage, condition; const char *status, *high; } rounds[] = {
        {GP_DD_MONTE_CARLO_SHUFFLE, MVGP_CONDITION_MC_SHUFFLE, "shuffle_status", "shuffle_upper"},
        {GP_DD_MONTE_CARLO_BLOCKS, MVGP_CONDITION_MC_BLOCKS, "blocks_status", "blocks_upper"}
    };
    for(size_t i = 0; i < sizeof(rounds) / sizeof(rounds[0]); i++) {
        if(!(measured_drawdowns & rounds[i].stage) || contract->risk.max_drawdown_pct <= 0) continue;
        const bool passed = model_json_is(precision, rounds[i].status, "passed");
        const bool blocked = model_json_is(precision, rounds[i].status, "blocked");
        const uint64_t bit = UINT64_C(1) << rounds[i].condition;
        if(passed || blocked) {
            result.known |= bit;
            if(passed) result.passed |= bit;
        }
        const char *measurement = rounds[i].condition == MVGP_CONDITION_MC_BLOCKS &&
            contract->mc_block_interval_midpoint ? "blocks_decision_pct" : rounds[i].high;
        if((passed || blocked || model_json_is(precision, rounds[i].status, "precision_inconclusive")) &&
           model_json_number(precision, measurement, &value) && value >= 0)
            model_condition_margin(&result, rounds[i].condition, value, contract->risk.max_drawdown_pct, true, true);
    }
    json_object *shadow = json_object_object_get(report, "shadow_drawdown");
    const struct { unsigned condition; const char *name; } observed_only[] = {
        {MVGP_CONDITION_HOLDOUT_PROFIT, "final.holdout.net_profit"},
        {MVGP_CONDITION_HOLDOUT_TRADES, "final.holdout.trades"},
        {MVGP_CONDITION_HOLDOUT_DRAWDOWN, "final.holdout.max_drawdown"},
        {MVGP_CONDITION_WF_POSITIVE, "final.walk_forward.positive_windows"},
        {MVGP_CONDITION_WF_DRAWDOWN, "final.walk_forward.aggregate.max_drawdown"},
        {MVGP_CONDITION_WF_STRESS, "final.walk_forward.stress.max_drawdown"},
        {MVGP_CONDITION_MC_SHUFFLE, "final.monte_carlo.shuffle_drawdown"},
        {MVGP_CONDITION_MC_BLOCKS, "final.monte_carlo.block_bootstrap_drawdown"}
    };
    for(size_t i = 0; i < sizeof(observed_only) / sizeof(observed_only[0]); i++) {
        const uint64_t bit = UINT64_C(1) << observed_only[i].condition;
        if((result.active | result.known) & bit) continue;
        const bool passed = model_json_is(shadow, observed_only[i].name, "passed");
        if((observed_only[i].condition == MVGP_CONDITION_HOLDOUT_PROFIT ||
            observed_only[i].condition == MVGP_CONDITION_HOLDOUT_TRADES ||
            (passed && observed_only[i].condition == MVGP_CONDITION_HOLDOUT_DRAWDOWN)) && !holdout_complete) continue;
        if((observed_only[i].condition == MVGP_CONDITION_WF_POSITIVE ||
            (passed && (observed_only[i].condition == MVGP_CONDITION_WF_DRAWDOWN ||
                        observed_only[i].condition == MVGP_CONDITION_WF_STRESS))) && !wf_complete) continue;
        if(passed || model_json_is(shadow, observed_only[i].name, "blocked")) {
            result.known |= bit;
            if(passed) result.passed |= bit;
        }
    }
    return result;
}
