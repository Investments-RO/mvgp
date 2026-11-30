#ifndef MGEN_FINAL_CLIENT_H
#define MGEN_FINAL_CLIENT_H

#include "mgen2.h"
#include <math.h>
#include <string.h>

#define MGEN_VERDICT_SCHEMA "mgen-verdict/2"
#define MGEN_FINAL_EXECUTOR_VERSION "mgen-final/6"
#define MGEN_FINAL_REUSE_SCHEMA "mgen-final-reuse/1"
#define MGEN_RESULT_CONTRACT_SCHEMA "mgen-result-contract/1"
#define MGEN_RESULT_PROJECTION_SCHEMA "mgen-result-projection/1"
#define MGEN_FINAL_HOLDOUT_SCOPE "holdout_and_robustness"
#define MGEN_ACCOUNT_METRICS_SCHEMA "mgen-account-metrics/1"
#define MGEN_ACCOUNT_METRICS_ABSOLUTE 1e-8
#define MGEN_ACCOUNT_METRICS_RELATIVE 2.842170943040401e-14
#define MGEN_ACCOUNT_METRICS_MAX_TRADES 9007199254740991
#define MGEN_ACCOUNT_METRICS_LEDGER_QUANTUM 1e-8
#define MGEN_ACCOUNT_METRIC_FIELDS(APPLY) \
    APPLY(initial_equity, usd, positive) \
    APPLY(final_equity, usd, finite) \
    APPLY(net_profit, usd, finite) \
    APPLY(return_pct, percent, finite) \
    APPLY(max_drawdown_pct, percent, nonnegative) \
    APPLY(trades, closed_trades, count)
#define MGEN_ACCOUNT_METRIC_SCOPES(APPLY_SCOPE) \
    APPLY_SCOPE(full_history, full_history, none) \
    APPLY_SCOPE(holdout, holdout, none) \
    APPLY_SCOPE(walk_forward, development, aggregate) \
    APPLY_SCOPE(stress, development, stress) \
    APPLY_SCOPE(archive_holdout, archive_holdout, none)
#define MGEN_ACCOUNT_TERMINAL_STATES(APPLY_TERMINAL) \
    APPLY_TERMINAL(validated, passed, passed, true, true) \
    APPLY_TERMINAL(rejected, rejected, blocked, true, false) \
    APPLY_TERMINAL(inconclusive, inconclusive, unknown, false, false)
#define MGEN_ACCOUNT_EXECUTION_STATES(APPLY_EXECUTION) \
    APPLY_EXECUTION(insufficient_observations, false, false, "Insufficient observations") \
    APPLY_EXECUTION(precision_inconclusive, false, true, "Insufficient precision") \
    APPLY_EXECUTION(stopped_early, true, false, "Stopped early") \
    APPLY_EXECUTION(completed, true, true, "Completed")

#define MGEN_RESULT_FIELDS(APPLY_RESULT) \
    APPLY_RESULT("schema_version", verdict, required, core) \
    APPLY_RESULT("accounting_schema", accounting, required, core) \
    APPLY_RESULT("policy_version", text, required, core) \
    APPLY_RESULT("policy_digest", hash, required, core) \
    APPLY_RESULT("evaluated_at", instant, required, core) \
    APPLY_RESULT("status", text, required, core) \
    APPLY_RESULT("gate", text, required, core) \
    APPLY_RESULT("stage", text, required, core) \
    APPLY_RESULT("evaluation_scope", text, optional, core) \
    APPLY_RESULT("execution_status", text, required, core) \
    APPLY_RESULT("economic_verdict", text, required, core) \
    APPLY_RESULT("decision_is_final", boolean, required, core) \
    APPLY_RESULT("metrics_complete", boolean, required, core) \
    APPLY_RESULT("execution_family", hash, nullable, core) \
    APPLY_RESULT("error", text, nullable, core) \
    APPLY_RESULT("rule_passes", array, required, core) \
    APPLY_RESULT("rejection_rule", text, optional, core) \
    APPLY_RESULT("progress", object, required, full) \
    APPLY_RESULT("progress.years_passed", uint, required, core) \
    APPLY_RESULT("progress.shortfall_cents", uint, required, full) \
    APPLY_RESULT("provenance", object, required, full) \
    APPLY_RESULT("provenance.engine", native, required, core) \
    APPLY_RESULT("provenance.validation_executor", text, required, core) \
    APPLY_RESULT("provenance.rules_sha256", hash, required, core) \
    APPLY_RESULT("provenance.dataset_sha256", hash, required, core) \
    APPLY_RESULT("provenance.source_sha256", hash, required, core) \
    APPLY_RESULT("provenance.file_sha256", hash, required, core) \
    APPLY_RESULT("provenance.payload_sha256", hash, required, core) \
    APPLY_RESULT("provenance.hourly_sha256", hash, required, core) \
    APPLY_RESULT("provenance.hourly_payload_sha256", hash, required, core) \
    APPLY_RESULT("provenance.manifest_digest", hash, required, core) \
    APPLY_RESULT("provenance.evaluation_context_id", hash, required, core) \
    APPLY_RESULT("provenance.evaluation_key", hash, required, core) \
    APPLY_RESULT("provenance.program_sha256", hash, required, core) \
    APPLY_RESULT("provenance.strategy_sha256", hash, required, core) \
    APPLY_RESULT("provenance.worker_binary_sha256", hash, required, core) \
    APPLY_RESULT("provenance.evaluator_binary_sha256", hash, required, core) \
    APPLY_RESULT("provenance.symbol", text, required, core) \
    APPLY_RESULT("provenance.source_timezone", text, required, core) \
    APPLY_RESULT("provenance.time_transform", text, required, core) \
    APPLY_RESULT("provenance.calendar", text, required, core) \
    APPLY_RESULT("provenance.signal_timeframe", signal, required, core) \
    APPLY_RESULT("provenance.execution_timeframe", minute, required, core) \
    APPLY_RESULT("provenance.economic_model", object, required, full) \
    APPLY_RESULT("provenance.economic_model.model", text, required, core) \
    APPLY_RESULT("provenance.economic_model.account_currency", usd, required, core) \
    APPLY_RESULT("provenance.economic_model.price_currency", usd, required, core) \
    APPLY_RESULT("provenance.economic_model.contract_size", positive, required, core) \
    APPLY_RESULT("provenance.economic_model.price_digits", uint, required, core) \
    APPLY_RESULT("provenance.economic_model.price_tick", positive, required, core) \
    APPLY_RESULT("provenance.economic_model.volume_step", positive, required, core) \
    APPLY_RESULT("provenance.economic_model.volume_min", positive, required, core) \
    APPLY_RESULT("provenance.economic_model.volume_max", positive, required, core) \
    APPLY_RESULT("provenance.economic_model.leverage", positive, required, core) \
    APPLY_RESULT("provenance.economic_model.commission_per_side", fraction, required, core) \
    APPLY_RESULT("provenance.economic_model.commission_per_unit", nonnegative, required, core) \
    APPLY_RESULT("provenance.economic_model.spread_points", nonnegative, required, core) \
    APPLY_RESULT("provenance.economic_model.origin", text, required, full) \
    APPLY_RESULT("provenance.economic_model.pnl_year", text, required, full) \
    APPLY_RESULT("provenance.economic_model.spread_application", text, required, full) \
    APPLY_RESULT("provenance.economic_model.commission_basis", text, required, full) \
    APPLY_RESULT("provenance.economic_model.financing", text, required, full) \
    APPLY_RESULT("provenance.economic_model.stress_application", text, required, full) \
    APPLY_RESULT("provenance.economic_model.volume_selection", text, required, full) \
    APPLY_RESULT("provenance.economic_model.drawdown_halt_operator", text, required, full) \
    APPLY_RESULT("provenance.economic_model.drawdown_reject_operator", text, required, full) \
    APPLY_RESULT("provenance.economic_model.capital_scope", text, required, full) \
    APPLY_RESULT("provenance.economic_model.monetary_ties", text, required, full) \
    APPLY_RESULT("provenance.economic_model.ledger_units_per_usd", positive, required, core) \
    APPLY_RESULT("work", object, required, full) \
    APPLY_RESULT("work.work_id", hash, required, core) \
    APPLY_RESULT("work.attempt_id", attempt, required, core) \
    APPLY_RESULT("work.wall_ns", uint, required, full) \
    APPLY_RESULT("work.cpu_ns", uint, required, full) \
    APPLY_RESULT("selection_feedback", object, optional, full) \
    APPLY_RESULT("selection_feedback.net_sign", integer, required, full) \
    APPLY_RESULT("selection_feedback.reward_cents", integer, required, full) \
    APPLY_RESULT("diagnostics", object, required, full) \
    APPLY_RESULT("diagnostics.annual_profit", object, nullable, full) \
    APPLY_RESULT("diagnostics.annual_profit.year", uint, required, full) \
    APPLY_RESULT("diagnostics.annual_profit.actual_cents", integer, required, full) \
    APPLY_RESULT("diagnostics.annual_profit.required_cents", uint, required, full) \
    APPLY_RESULT("diagnostics.annual_profit.shortfall_cents", uint, required, full) \
    APPLY_RESULT("diagnostics.activity", object, nullable, full) \
    APPLY_RESULT("diagnostics.activity.phase", text, required, full) \
    APPLY_RESULT("diagnostics.activity.year", uint, required, full) \
    APPLY_RESULT("diagnostics.activity.trades_actual", uint, required, full) \
    APPLY_RESULT("diagnostics.activity.trades_required", uint, required, full) \
    APPLY_RESULT("diagnostics.drawdown_stop", object, nullable, full) \
    APPLY_RESULT("diagnostics.drawdown_stop.stage", text, required, full) \
    APPLY_RESULT("diagnostics.drawdown_stop.at", instant, required, full) \
    APPLY_RESULT("diagnostics.drawdown_stop.drawdown_pct", nonnegative, required, full) \
    APPLY_RESULT("diagnostics.drawdown_stop.limit_pct", nonnegative, required, full) \
    APPLY_RESULT("stage_observations", object, required, full) \
    APPLY_RESULT("stage_observations.full_history", text, required, core) \
    APPLY_RESULT("stage_observations.holdout", text, required, core) \
    APPLY_RESULT("stage_observations.walk_forward", text, required, core) \
    APPLY_RESULT("stage_observations.monte_carlo", text, required, core) \
    APPLY_RESULT("stage_observations.folds_planned", uint, optional, core) \
    APPLY_RESULT("stage_observations.folds_observed", uint, optional, core) \
    APPLY_RESULT("stage_observations.observed_folds", array, optional, full) \
    APPLY_RESULT("stage_observations.positive_windows", object, optional, full) \
    APPLY_RESULT("stage_observations.positive_windows.observed", uint, required, full) \
    APPLY_RESULT("stage_observations.positive_windows.remaining", uint, required, full) \
    APPLY_RESULT("stage_observations.positive_windows.required", uint, required, full) \
    APPLY_RESULT("full_history", object, nullable, full) \
    APPLY_RESULT("full_history.annual_profit_cents", object, nullable, full) \
    APPLY_RESULT("full_history.annual_trades", object, optional, full) \
    APPLY_RESULT("full_history.recent_period", object, nullable, full) \
    APPLY_RESULT("holdout", object, nullable, full) \
    APPLY_RESULT("holdout.trades_ledger", array, required, full) \
    APPLY_RESULT("archive_holdout", object, optional, full) \
    APPLY_RESULT("development", object, nullable, full) \
    APPLY_RESULT("development.aggregate", object, required, full) \
    APPLY_RESULT("development.folds", array, required, full) \
    APPLY_RESULT("development.stress", object, optional, full) \
    APPLY_RESULT("monte_carlo", object, nullable, full) \
    APPLY_RESULT("monte_carlo.passed", boolean, nullable, full) \
    APPLY_RESULT("monte_carlo.conditional_precision", object, required, full) \
    APPLY_RESULT("monte_carlo.conditional_precision.method", text, required, full) \
    APPLY_RESULT("monte_carlo.conditional_precision.joint_confidence", fraction, required, full) \
    APPLY_RESULT("monte_carlo.conditional_precision.lower_rank", uint, nullable, full) \
    APPLY_RESULT("monte_carlo.conditional_precision.upper_rank", uint, nullable, full) \
    APPLY_RESULT("monte_carlo.conditional_precision.shuffle_status", text, required, full) \
    APPLY_RESULT("monte_carlo.conditional_precision.blocks_status", text, required, full) \
    APPLY_RESULT("monte_carlo.conditional_precision.blocks_decision_method", text, optional, full) \
    APPLY_RESULT("monte_carlo.conditional_precision.blocks_decision_pct", nonnegative, optional, full) \
    APPLY_RESULT("monte_carlo.status", text, required, full) \
    APPLY_RESULT("monte_carlo.runs", uint, required, full) \
    APPLY_RESULT("monte_carlo.source_trades", uint, required, full) \
    APPLY_RESULT("monte_carlo.source_sha256", hash, required, full) \
    APPLY_RESULT("monte_carlo.resampled_quantity", text, required, full) \
    APPLY_RESULT("monte_carlo.resampling_source", text, required, full) \
    APPLY_RESULT("monte_carlo.source_encoding", text, required, full) \
    APPLY_RESULT("monte_carlo.rng", text, required, full) \
    APPLY_RESULT("monte_carlo.seed", text, required, full) \
    APPLY_RESULT("monte_carlo.quantile_method", text, required, full) \
    APPLY_RESULT("monte_carlo.drawdown_percentile", positive, required, full) \
    APPLY_RESULT("equity_curve", object, nullable, full) \
    APPLY_RESULT("equity_curve.currency", usd, required, full) \
    APPLY_RESULT("equity_curve.stage", text, required, full) \
    APPLY_RESULT("equity_curve.points", array, required, full) \
    APPLY_RESULT("trades", array, nullable, full) \
    APPLY_RESULT("sizing_decisions", object, required, core)

enum MgenResultFieldType {
    result_object, result_array, result_boolean, result_uint, result_integer, result_nonnegative,
    result_positive, result_fraction, result_text, result_hash, result_attempt, result_instant,
    result_verdict, result_accounting, result_native, result_usd, result_signal, result_minute
};

static inline bool mgen_result_field_valid(json_object *value, enum MgenResultFieldType type)
{
    switch(type) {
        case result_object: return json_object_is_type(value,json_type_object);
        case result_array: return json_object_is_type(value,json_type_array);
        case result_boolean: return json_object_is_type(value,json_type_boolean);
        case result_uint:
            return json_object_is_type(value,json_type_int) && json_object_get_int64(value)>=0 &&
                   json_object_get_uint64(value)<=INT64_MAX;
        case result_integer: return json_object_is_type(value,json_type_int) && json_object_get_uint64(value)<=INT64_MAX;
        case result_nonnegative:
        case result_positive:
        case result_fraction: {
            const double number=json_object_get_double(value);
            return (json_object_is_type(value,json_type_int) || json_object_is_type(value,json_type_double)) &&
                   isfinite(number) && number>=0 && (type!=result_positive || number>0) &&
                   (type!=result_fraction || number<1);
        }
        default: break;
    }
    if(!json_object_is_type(value,json_type_string)) return false;
    const char *string=json_object_get_string(value);
    const size_t length=(size_t)json_object_get_string_len(value);
    if(!length || strlen(string)!=length) return false;
    switch(type) {
        case result_hash: return length==64 && strspn(string,"0123456789abcdef")==64;
        case result_attempt:
            return length>=34 && length<=53 && strspn(string,"0123456789abcdef")==32 && string[32]=='.' &&
                   strspn(string+33,"0123456789")==length-33 && (string[33]!='0' || length==34);
        case result_instant:
            return length==20 && string[4]=='-' && string[7]=='-' && string[10]=='T' &&
                   string[13]==':' && string[16]==':' && string[19]=='Z' &&
                   strspn(string,"0123456789")==4 && strspn(string+5,"0123456789")==2 &&
                   strspn(string+8,"0123456789")==2 && strspn(string+11,"0123456789")==2 &&
                   strspn(string+14,"0123456789")==2 && strspn(string+17,"0123456789")==2;
        case result_verdict: return !strcmp(string,MGEN_VERDICT_SCHEMA);
        case result_accounting: return !strcmp(string,MGEN_ACCOUNT_METRICS_SCHEMA);
        case result_native: return !strcmp(string,"C");
        case result_usd: return !strcmp(string,"USD");
        case result_signal: return !strcmp(string,"M1") || !strcmp(string,"H1");
        case result_minute: return !strcmp(string,"M1");
        default: return type==result_text;
    }
}

static inline bool mgen_result_payload_valid(json_object *report)
{
    enum { presence_required, presence_nullable, presence_optional };
    static const struct { const char *path; enum MgenResultFieldType type; unsigned int presence; } fields[] = {
#define RESULT_FIELD(path, type, presence, projection) {path,result_##type,presence_##presence},
        MGEN_RESULT_FIELDS(RESULT_FIELD)
#undef RESULT_FIELD
    };
    if(!json_object_is_type(report,json_type_object)) return false;
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);i++) {
        json_object *parent=report, *value=NULL;
        const char *path=fields[i].path, *dot;
        while((dot=strchr(path,'.')) && parent) {
            char name[64];
            const size_t length=(size_t)(dot-path);
            if(length>=sizeof(name)) return false;
            memcpy(name,path,length);
            name[length]='\0';
            parent=json_object_object_get(parent,name);
            path=dot+1;
        }
        if(!parent) continue;
        const bool exists=json_object_object_get_ex(parent,path,&value);
        if(!exists) {
            if(fields[i].presence!=presence_optional) return false;
        } else if(value ? !mgen_result_field_valid(value,fields[i].type) : fields[i].presence!=presence_nullable)
            return false;
    }
    return true;
}

static inline bool mgen_result_contract_valid(json_object *report)
{
    json_object *version=NULL;
    if(!json_object_object_get_ex(report,"result_contract",&version)) return true;
    return mgen_result_field_valid(version,result_text) &&
           !strcmp(json_object_get_string(version),MGEN_RESULT_CONTRACT_SCHEMA) &&
           mgen_result_payload_valid(report);
}

static inline const char *mgen_account_execution_state(bool final, bool complete, bool has_estimate)
{
    static const char *const states[2][2] = {
#define ACCOUNT_EXECUTION(status, is_final, measured, label) [is_final][measured]=#status,
        MGEN_ACCOUNT_EXECUTION_STATES(ACCOUNT_EXECUTION)
#undef ACCOUNT_EXECUTION
    };
    return states[final][final ? complete : has_estimate];
}

typedef struct {
    const char *status, *category, *economic;
    bool final, requires_complete_metrics;
} MgenAccountTerminal;

static inline const MgenAccountTerminal *mgen_account_terminal(const GpGateDefinition *gate)
{
    static const MgenAccountTerminal states[] = {
#define ACCOUNT_TERMINAL(status, category, economic, final, complete) {#status,#category,#economic,final,complete},
        MGEN_ACCOUNT_TERMINAL_STATES(ACCOUNT_TERMINAL)
#undef ACCOUNT_TERMINAL
    };
    if(!gate) return NULL;
    for(size_t i=0;i<sizeof(states)/sizeof(*states);i++)
        if(!strcmp(gate->terminal,states[i].category)) return &states[i];
    return NULL;
}

static inline bool mgen_account_metrics_valid(json_object *metrics)
{
    enum { range_positive, range_finite, range_nonnegative, range_count };
    if(!json_object_is_type(metrics,json_type_object)) return false;
#define LOAD_ACCOUNT_METRIC(key, unit, range) \
    json_object *key##_field=json_object_object_get(metrics,#key); \
    double key=json_object_get_double(key##_field); \
    if((!json_object_is_type(key##_field,json_type_int) && !json_object_is_type(key##_field,json_type_double)) || \
       !isfinite(key) || (range_##range==range_positive && key<=0) || \
       ((range_##range==range_nonnegative || range_##range==range_count) && key<0) || \
       (range_##range==range_count && (!json_object_is_type(key##_field,json_type_int) || key>MGEN_ACCOUNT_METRICS_MAX_TRADES))) return false;
    MGEN_ACCOUNT_METRIC_FIELDS(LOAD_ACCOUNT_METRIC)
#undef LOAD_ACCOUNT_METRIC
    const double scale=fmax(1,fmax(fabs(initial_equity),fmax(fabs(final_equity),fabs(net_profit))));
    const double cash_error=(final_equity-initial_equity)-net_profit;
    const double cash_tolerance=MGEN_ACCOUNT_METRICS_ABSOLUTE+
        (MGEN_ACCOUNT_METRICS_RELATIVE*scale+0.5*MGEN_ACCOUNT_METRICS_LEDGER_QUANTUM)*fmax(1,trades);
    const double expected_return=(final_equity/initial_equity-1)*100;
    const double return_tolerance=MGEN_ACCOUNT_METRICS_ABSOLUTE+
        MGEN_ACCOUNT_METRICS_RELATIVE*fmax(1,fmax(fabs(expected_return),fabs(return_pct)));
    json_object *cents=NULL;
    if(json_object_object_get_ex(metrics,"net_profit_cents",&cents) &&
       (!json_object_is_type(cents,json_type_int) || json_object_get_uint64(cents)>INT64_MAX ||
        fabs(json_object_get_int64(cents)/100.0-net_profit)>0.005+cash_tolerance))
        return false;
    return isfinite(cash_error) && isfinite(cash_tolerance) && fabs(cash_error)<=cash_tolerance &&
           isfinite(expected_return) && fabs(expected_return-return_pct)<=return_tolerance;
}

static inline bool mgen_account_string_is(json_object *field, const char *value)
{
    return json_object_is_type(field,json_type_string) && (size_t)json_object_get_string_len(field)==strlen(value) &&
           !strcmp(json_object_get_string(field),value);
}

static inline bool mgen_final_holdout_report(json_object *report)
{
    return mgen_account_string_is(json_object_object_get(report,"evaluation_scope"),MGEN_FINAL_HOLDOUT_SCOPE);
}

static inline bool mgen_account_walk_coverage_valid(json_object *report, json_object *coverage, bool complete)
{
    json_object *state=json_object_object_get(coverage,"walk_forward");
    json_object *observed_field=json_object_object_get(coverage,"folds_observed");
    json_object *planned_field=json_object_object_get(coverage,"folds_planned");
    json_object *partial_folds=json_object_object_get(coverage,"observed_folds");
    json_object *development=json_object_object_get(report,"development");
    if(mgen_account_string_is(state,"disabled"))
        return !observed_field && !planned_field && !partial_folds && !development;
    if(!json_object_is_type(observed_field,json_type_int) || !json_object_is_type(planned_field,json_type_int) ||
       json_object_get_int64(observed_field)<0 || json_object_get_int64(planned_field)<=0) return false;
    const uint64_t observed=json_object_get_uint64(observed_field), planned=json_object_get_uint64(planned_field);
    if(planned>INT64_MAX || observed>planned) return false;

    json_object *folds=partial_folds;
    if(observed==planned) {
        if(!mgen_account_string_is(state,"observed") || partial_folds ||
           !json_object_is_type(development,json_type_object) ||
           !json_object_is_type(json_object_object_get(development,"aggregate"),json_type_object)) return false;
        folds=json_object_object_get(development,"folds");
    } else if(complete || development || !mgen_account_string_is(state,observed ? "partial" : "unobserved")) {
        return false;
    }
    if(!observed) return !folds;
    if(!json_object_is_type(folds,json_type_array) || json_object_array_length(folds)!=observed) return false;
    int64_t previous_end=0;
    for(size_t i=0;i<json_object_array_length(folds);i++) {
        GpFold fold;
        if(!gp_fold_dates(json_object_array_get_idx(folds,i),&fold) || (i && fold.train_to!=previous_end)) return false;
        previous_end=fold.oos_to;
    }
    return true;
}

static inline bool mgen_account_monte_carlo_coverage_valid(json_object *report, json_object *coverage, bool complete)
{
    json_object *state=json_object_object_get(coverage,"monte_carlo");
    json_object *monte_carlo=json_object_object_get(report,"monte_carlo");
    if(mgen_account_string_is(state,"observed") || mgen_account_string_is(state,"precision_inconclusive"))
        return json_object_is_type(monte_carlo,json_type_object);
    return !monte_carlo && (mgen_account_string_is(state,"disabled") ||
        (!complete && (mgen_account_string_is(state,"unobserved") || mgen_account_string_is(state,"insufficient_observations"))));
}

static inline bool mgen_account_report_valid(json_object *report)
{
    if(!json_object_is_type(report,json_type_object)) return false;
    json_object *status_field=json_object_object_get(report,"status"), *gate_field=json_object_object_get(report,"gate");
    json_object *passed=json_object_object_get(report,"rule_passes"), *blocked=json_object_object_get(report,"rejection_rule");
    if(!json_object_is_type(status_field,json_type_string) || !json_object_is_type(gate_field,json_type_string) ||
       !json_object_is_type(passed,json_type_array) || (blocked && !json_object_is_type(blocked,json_type_string)))
        return false;
    const GpGateDefinition *definition=NULL;
    for(unsigned gate=0;gate<GP_GATE_COUNT;gate++) {
        const GpGateDefinition *candidate=gp_gate_definition((GpValidationGate)gate);
        if(mgen_account_string_is(gate_field,candidate->wire)) {definition=candidate;break;}
    }
    const MgenAccountTerminal *terminal=mgen_account_terminal(definition);
    if(!terminal || !mgen_account_string_is(status_field,terminal->status) ||
       (blocked && (strcmp(terminal->category,"rejected") || !json_object_get_string_len(blocked) ||
                    strlen(json_object_get_string(blocked))!=(size_t)json_object_get_string_len(blocked))) ||
       !mgen_account_string_is(json_object_object_get(report,"economic_verdict"),terminal->economic))
        return false;
    const bool inconclusive=!terminal->final;
    json_object *decision=json_object_object_get(report,"decision_is_final");
    json_object *complete=json_object_object_get(report,"metrics_complete");
    json_object *coverage=json_object_object_get(report,"stage_observations");
    const bool full=json_object_is_type(json_object_object_get(report,"full_history"),json_type_object);
    const bool holdout=json_object_is_type(json_object_object_get(report,"holdout"),json_type_object);
    const bool scoped=mgen_final_holdout_report(report);
    if(json_object_object_get_ex(report,"evaluation_scope",NULL) && !scoped) return false;
    if(scoped && (json_object_object_get(report,"full_history") || json_object_object_get(report,"trades") ||
                 json_object_object_get(report,"equity_curve") ||
                 (!mgen_account_string_is(gate_field,"passed") && !mgen_account_string_is(gate_field,"holdout") &&
                  !mgen_account_string_is(gate_field,"walk_forward") && !mgen_account_string_is(gate_field,"monte_carlo") &&
                  !inconclusive) || (!strcmp(terminal->category,"rejected") && !blocked))) return false;
    if(!json_object_is_type(decision,json_type_boolean) || (bool)json_object_get_boolean(decision)!=terminal->final ||
       !json_object_is_type(complete,json_type_boolean) || (terminal->requires_complete_metrics && !json_object_get_boolean(complete)) ||
       (json_object_get_boolean(complete) && ((!scoped && !full) || !holdout)) || !json_object_is_type(coverage,json_type_object) ||
       !mgen_account_string_is(json_object_object_get(coverage,"full_history"),scoped ? "disabled" : full ? "observed" : "partial") ||
       !mgen_account_string_is(json_object_object_get(coverage,"holdout"),holdout ? "observed" : "unobserved")) return false;
    if(!mgen_account_walk_coverage_valid(report,coverage,json_object_get_boolean(complete)) ||
       !mgen_account_monte_carlo_coverage_valid(report,coverage,json_object_get_boolean(complete))) return false;
    const char *execution_status=mgen_account_execution_state(terminal->final,json_object_get_boolean(complete),
        json_object_object_get(report,"monte_carlo")!=NULL);
    if(!mgen_account_string_is(json_object_object_get(report,"execution_status"),execution_status) ||
       (inconclusive && !mgen_account_string_is(json_object_object_get(coverage,"monte_carlo"),execution_status))) return false;
    for(size_t i=0;i<json_object_array_length(passed);i++) {
        json_object *rule=json_object_array_get_idx(passed,i);
        if(!json_object_is_type(rule,json_type_string) || !json_object_get_string_len(rule) ||
           strlen(json_object_get_string(rule))!=(size_t)json_object_get_string_len(rule) ||
           (blocked && json_object_equal(rule,blocked))) return false;
        for(size_t previous=0;previous<i;previous++)
            if(json_object_equal(rule,json_object_array_get_idx(passed,previous))) return false;
    }
    static const struct { const char *root,*nested; } scopes[] = {
#define ACCOUNT_SCOPE(name, root, nested) {#root,#nested},
        MGEN_ACCOUNT_METRIC_SCOPES(ACCOUNT_SCOPE)
#undef ACCOUNT_SCOPE
    };
    for(size_t i=0;i<sizeof(scopes)/sizeof(*scopes);i++) {
        json_object *metrics=json_object_object_get(report,scopes[i].root);
        if(!metrics) continue;
        if(strcmp(scopes[i].nested,"none")) {
            if(!json_object_is_type(metrics,json_type_object)) return false;
            metrics=json_object_object_get(metrics,scopes[i].nested);
        }
        if(metrics && !mgen_account_metrics_valid(metrics)) return false;
    }
    return true;
}

enum { MGEN_FINAL_PROTOCOL_WITHOUT_SELECTION = 3, MGEN_FINAL_PROTOCOL_SELECTION = 4, MGEN_FINAL_PROTOCOL = 5 };

typedef struct {
    GpValidationGate gate;
    GpDevelopment progress;
    json_object *report;
#ifdef MVGP_EMBEDDED_FINAL
    json_object *publication_event;
#endif
    bool reused;
    bool selection_measured;
    int64_t selection_reward_cents;
} MgenFinalVerdict;

bool mgen_final_key(const void *plan_bytes, size_t plan_size, const LabRisk *risk, char digest[65]);
json_object *mgen_hint_executable(const unsigned char *bytes, size_t size, const LabRisk *risk);
bool mgen_hint_decode(json_object *obj, const char *expected_strategy_id, GpFinalPlan *out);
void mgen_evaluation_key(const GpContract *contract, const char strategy_sha[65], char digest[65]);
const char *mgen_runtime_binary(void);
json_object *mgen_pinned_manifest(const GpContract *contract);
bool mgen_attested_manifest(json_object *manifest, const char *expected, const char *engine,
                            const char *generation, const char *context);
bool mgen_pin_search_profile(const GpContract *contract, json_object *profile);
json_object *mgen_search_profile(const GpContract *contract);
json_object *mgen_build_profile(void);
void mgen_work_id(const char *engine, const char *generation, const char *manifest,
                  const char *evaluation_key, const char *worker_binary, char digest[65]);
bool mgen_final_validate(const GpContract *contract, const void *plan_bytes, size_t plan_size, const LabRisk *risk,
                         json_object *source, MgenFinalVerdict *verdict, const volatile sig_atomic_t *stopping);
typedef struct {
    struct MvgpLedgerTrade *ledger;
    size_t count;
    unsigned int reached;
    bool ledger_incomplete;
} MvgpDrawdownObservation;
json_object *mvgp_validate_plan(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                               const LabRisk *strategy_risk, GpValidationGate *gate,
                               GpDevelopment *progress, char execution_family[65], bool (*still_connected)(void),
                               MvgpDrawdownObservation *observation);
void mvgp_observe_drawdown(const GpContract *contract, const GpMarket *market, LabPlan *plan, const LabRisk *risk,
                           const MvgpDrawdownObservation *observation, json_object *report, bool (*proceed)(void));
bool gp_validate_final(const GpContract *contract, const GpGenome *genome, MgenFinalVerdict *verdict);
#ifdef MGEN_FINAL_EXECUTOR
json_object *mgen_archive_holdout(const GpContract *contract, const GpMarket *market, LabPlan *plan, const LabRisk *candidate, bool (*alive)(void));
json_object *mgen_score_frozen_fold(const GpContract *contract, const GpMarket *market, size_t index,
                                    const void *bytes, size_t size, const LabRisk *candidate);
#endif

static inline const char *mgen_verdict_stage(GpValidationGate gate, const GpDevelopment *progress)
{
    if(gate == GP_GATE_ANNUAL_PROFIT && progress->shortfall_cents) return "full_history_early_stop";
    if(gate == GP_GATE_HOLDOUT) return "holdout";
    if(gate == GP_GATE_INCONCLUSIVE) return "monte_carlo";
    if(gate == GP_GATE_WALK_FORWARD || gate == GP_GATE_MONTE_CARLO) return "development";
    return "full_history";
}

static inline bool mgen_final_mc_enabled(const GpContract *contract)
{
    return contract->mc_runs > 0 && (contract->drawdown_stages & (GP_DD_MONTE_CARLO_SHUFFLE | GP_DD_MONTE_CARLO_BLOCKS));
}

static inline bool mgen_selection_window(const GpContract *contract)
{
    return contract->holdout > 0 && contract->holdout < contract->to;
}

static inline bool mgen_candidate_risk(const GpContract *contract, const LabRisk *strategy, LabRisk *risk)
{
    const LabRisk *baseline=&contract->risk;
    if(!isfinite(strategy->max_lot) || strategy->max_lot < 0 || !isfinite(strategy->risk_pct) ||
       strategy->risk_pct < 0 || !isfinite(strategy->fixed_lot) || strategy->fixed_lot < 0 ||
       strategy->fixed_lot > strategy->max_lot ||
       !isfinite(strategy->stop_points) || strategy->stop_points < 0 ||
       !isfinite(strategy->target_points) || strategy->target_points < 0 ||
       !isfinite(strategy->stop_atr_multiple) || strategy->stop_atr_multiple < 0 ||
       !isfinite(strategy->target_r_multiple) || strategy->target_r_multiple < 0) return false;
    if(strategy->stop_points > 0 || strategy->stop_atr_multiple > 0) {
        const double bp = round(strategy->risk_pct * 100.0);
        if(bp < contract->risk_domain.min_bp || bp > contract->risk_domain.max_bp || strategy->risk_pct != bp / 100.0) return false;
    } else if(baseline->fixed_lots_without_stop <= 0 || strategy->target_r_multiple > 0 ||
              strategy->risk_pct != 0 || strategy->max_lot != 0 || strategy->fixed_lot != 0) return false;
    *risk = *baseline;
    risk->max_lot = strategy->max_lot;
    risk->fixed_lot = strategy->fixed_lot;
    risk->risk_pct = strategy->risk_pct;
    risk->stop_points = strategy->stop_points;
    risk->target_points = strategy->target_points;
    risk->stop_atr_multiple = strategy->stop_atr_multiple;
    risk->target_r_multiple = strategy->target_r_multiple;
    return true;
}

typedef struct {
    char policy_digest[64], file_sha[64];
    double max_lot, fixed_lot, risk_pct, stop_points, target_points, stop_atr_multiple, target_r_multiple;
    uint64_t protocol_version;
    char context[64], manifest[64], generation[37], engine_id[8];
} MgenFinalRequest;

typedef struct {
    uint64_t shortfall_cents;
    uint32_t gate, years_passed;
    char family[65], reserved[7];
} MgenFinalResult;

_Static_assert(sizeof(MgenFinalRequest) == 368, "Invalid final validation request ABI");
_Static_assert(sizeof(MgenFinalResult) == 88, "Invalid final validation response ABI");

MgenFinalRequest mgen_final_request(const GpContract *contract, const LabRisk *risk);
#ifdef MVGP_EMBEDDED_FINAL
bool mgen_final_embedded_verdict(const GpContract *contract, const MgenFinalResult *result,
                                json_object *report, MgenFinalVerdict *verdict);
#endif

#endif
