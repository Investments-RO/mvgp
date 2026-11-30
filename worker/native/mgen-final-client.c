#define _GNU_SOURCE
#include "mgen-final-client.h"
#include "lab-monte-carlo.h"
#include "executor-ipc.h"

#include <limits.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <math.h>
#include <openssl/sha.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

json_object *mgen_hint_executable(const unsigned char *bytes, size_t size, const LabRisk *risk)
{
    if(!bytes || !size || !risk || size > MAX_PAYLOAD - sizeof(MgenFinalRequest)) return NULL;
    const double values[] = {risk->max_lot, risk->fixed_lot, risk->risk_pct, risk->stop_points, risk->target_points,
                             risk->stop_atr_multiple, risk->target_r_multiple};
    json_object *params = json_object_new_array_ext(7), *object = json_object_new_object();
    char *hex = malloc(size * 2 + 1);
    if(!params || !object || !hex) goto fail;
    for(size_t i = 0; i < 7; ++i) {
        if(!isfinite(values[i]) || values[i] < 0) goto fail;
        json_object *value = json_object_new_double(values[i]);
        if(!value) goto fail;
        if(json_object_array_add(params, value) != 0) { json_object_put(value); goto fail; }
    }
    static const char digits[] = "0123456789abcdef";
    for(size_t i = 0; i < size; ++i) {
        hex[i * 2] = digits[bytes[i] >> 4];
        hex[i * 2 + 1] = digits[bytes[i] & 15];
    }
    hex[size * 2] = 0;
    json_object *program = json_object_new_string_len(hex, (int)(size * 2));
    if(!program) goto fail;
    json_object_object_add(object, "labp_hex", program);
    json_object_object_add(object, "risk", params);
    free(hex);
    return object;
fail:
    free(hex);
    json_object_put(params);
    json_object_put(object);
    return NULL;
}

static int hex_digit(char value)
{
    if(value >= '0' && value <= '9') return value - '0';
    return value >= 'a' && value <= 'f' ? 10 + value - 'a' : -1;
}

bool mgen_hint_decode(json_object *obj, const char *expected_strategy_id, GpFinalPlan *out)
{
    if(!out) return false;
    *out = (GpFinalPlan){0};
    if(!json_object_is_type(obj, json_type_object) || !expected_strategy_id || strlen(expected_strategy_id) != 64) return false;
    json_object *program = json_object_object_get(obj, "labp_hex"), *params = json_object_object_get(obj, "risk");
    if(!json_object_is_type(program, json_type_string) || !json_object_is_type(params, json_type_array) ||
       json_object_array_length(params) != 7) return false;
    size_t length = (size_t)json_object_get_string_len(program);
    if(!length || length % 2 || length / 2 > MAX_PAYLOAD - sizeof(MgenFinalRequest)) return false;
    LabRisk risk = {0};
    double *values[] = {&risk.max_lot, &risk.fixed_lot, &risk.risk_pct, &risk.stop_points, &risk.target_points,
                        &risk.stop_atr_multiple, &risk.target_r_multiple};
    for(size_t i = 0; i < 7; ++i) {
        json_object *value = json_object_array_get_idx(params, i);
        if(!json_object_is_type(value, json_type_double) && !json_object_is_type(value, json_type_int)) return false;
        *values[i] = json_object_get_double(value);
        if(!isfinite(*values[i]) || *values[i] < 0) return false;
    }
    unsigned char *bytes = malloc(length / 2);
    if(!bytes) return false;
    const char *hex = json_object_get_string(program);
    for(size_t i = 0; i < length; i += 2) {
        int hi = hex_digit(hex[i]), lo = hex_digit(hex[i + 1]);
        if(hi < 0 || lo < 0) { free(bytes); return false; }
        bytes[i / 2] = (unsigned char)(hi * 16 + lo);
    }
    char digest[65];
    if(!mgen_final_key(bytes, length / 2, &risk, digest) || strcmp(expected_strategy_id, digest)) {
        free(bytes);
        return false;
    }
    *out = (GpFinalPlan){.bytes = bytes, .size = length / 2, .risk = risk};
    return true;
}

static bool string_equals(json_object *object, const char *key, const char *expected)
{
    json_object *value = json_object_object_get(object, key);
    return json_object_is_type(value, json_type_string) &&
           (size_t)json_object_get_string_len(value) == strlen(expected) &&
           !strcmp(json_object_get_string(value), expected);
}

static bool complete_mc_proof(json_object *mc, const GpContract *contract)
{
    json_object *passed = json_object_object_get(mc, "passed");
    json_object *precision = json_object_object_get(mc, "conditional_precision");
    if(!json_object_is_type(passed, json_type_boolean) || !json_object_get_boolean(passed) ||
       !string_equals(mc, "status", "passed") ||
       !string_equals(precision, "method", "binomial_order_statistics_bonferroni")) return false;
    const unsigned stages[] = {GP_DD_MONTE_CARLO_SHUFFLE, GP_DD_MONTE_CARLO_BLOCKS};
    const char *statuses[] = {"shuffle_status", "blocks_status"}, *bounds[] = {"shuffle_upper", "blocks_upper"};
    for(size_t i = 0; i < 2; ++i) {
        const bool enabled = (contract->drawdown_stages & stages[i]) != 0;
        if(!string_equals(precision, statuses[i], enabled ? "passed" : "disabled")) return false;
        if(!enabled) continue;
        json_object *upper = json_object_object_get(precision, bounds[i]);
        if(!mgen_result_field_valid(upper, result_nonnegative)) return false;
        const double value = json_object_get_double(upper);
        if(i == 1 && contract->mc_block_interval_midpoint) {
            json_object *lower = json_object_object_get(precision, "blocks_lower");
            json_object *declared = json_object_object_get(precision, "blocks_decision_pct");
            if(!string_equals(precision, "blocks_decision_method", LAB_MC_INTERVAL_MIDPOINT) ||
               !mgen_result_field_valid(lower, result_nonnegative) ||
               !mgen_result_field_valid(declared, result_nonnegative)) return false;
            double decision;
            const char *status = lab_mc_block_status(json_object_get_double(lower), value,
                contract->risk.max_drawdown_pct, true, &decision);
            if(strcmp(status, "passed") || decision != json_object_get_double(declared)) return false;
        } else if(!lab_mc_drawdown_passes(value, contract->risk.max_drawdown_pct)) return false;
    }
    return true;
}

static bool complete_final_report(json_object *report, const GpContract *contract, bool scoped)
{
    json_object *dev = json_object_object_get(report, "development"), *folds = json_object_object_get(dev, "folds");
    json_object *history = json_object_object_get(report, "full_history"), *holdout = json_object_object_get(report, "holdout");
    json_object *metrics[] = {history, holdout, json_object_object_get(dev, "aggregate"), json_object_object_get(dev, "stress")};
    json_object *ledger = json_object_object_get(report, "trades"), *reserved = json_object_object_get(holdout, "trades_ledger");
    json_object *points = json_object_object_get(json_object_object_get(report, "equity_curve"), "points");
    json_object *mc = json_object_object_get(report, "monte_carlo");
    if ((contract->walk_forward && (!json_object_is_type(folds, json_type_array) ||
            json_object_array_length(folds) != contract->fold_count)) ||
        !json_object_is_type(reserved, json_type_array) ||
        (mgen_final_mc_enabled(contract) && !complete_mc_proof(mc, contract)))
        return false;
    if(scoped) {
        json_object *marks = json_object_object_get(holdout, "mt5_marks_count");
        if(!mgen_result_field_valid(json_object_object_get(holdout, "mt5_marks_sha256"), result_hash) ||
           !mgen_result_field_valid(marks, result_uint) || json_object_get_int64(marks) == 0) return false;
    } else if(!json_object_is_type(ledger, json_type_array) || !json_object_is_type(points, json_type_array) ||
              !json_object_is_type(json_object_object_get(history, "annual_profit_cents"), json_type_object) ||
              !json_object_is_type(json_object_object_get(history, "recent_period"), json_type_object)) {
        return false;
    }
    if(contract->walk_forward && contract->execution_stress) {
        json_object *scenario = metrics[3], *net = json_object_object_get(scenario, "net_profit_cents");
        if(!json_object_is_type(net, json_type_int) ||
           !string_equals(scenario, "economic_status", contract->stress_profit_gate ? "passed" : "disabled") ||
           (contract->stress_profit_gate && json_object_get_int64(net) < contract->stress_minimum_cents)) return false;
    }
    size_t sections = 2;
    if(contract->walk_forward) sections += contract->execution_stress ? 2 : 1;
    for (size_t i = scoped ? 1 : 0; i < sections; i++) {
        json_object *count = json_object_object_get(metrics[i], "trades");
        if (!json_object_is_type(count, json_type_int) || json_object_get_int64(count) < 0)
            return false;
        static const char *const required[] = {"initial_equity", "final_equity", "net_profit", "return_pct", "max_drawdown_pct"};
        for (size_t k = 0; k < sizeof(required) / sizeof(*required); k++) {
            json_object *metric = json_object_object_get(metrics[i], required[k]);
            if ((!json_object_is_type(metric, json_type_double) && !json_object_is_type(metric, json_type_int)) ||
                !isfinite(json_object_get_double(metric)))
                return false;
        }
    }
    for (size_t i = 0; contract->walk_forward && i < contract->fold_count; i++)
        if (!json_object_is_type(json_object_array_get_idx(folds, i), json_type_object))
            return false;
    return (scoped || (uint64_t)json_object_get_int64(json_object_object_get(history, "trades")) ==
                      json_object_array_length(ledger)) &&
           (uint64_t)json_object_get_int64(json_object_object_get(holdout, "trades")) == json_object_array_length(reserved);
}


static bool utc_timestamp(json_object *value)
{
    if(!json_object_is_type(value, json_type_string) || json_object_get_string_len(value) != 20) return false;
    const char *text = json_object_get_string(value);
    struct tm parsed = {0};
    char canonical[32];
    return strptime(text, "%Y-%m-%dT%H:%M:%SZ", &parsed) == text + 20 &&
           gp_format_time(timegm(&parsed), false, canonical) && !memcmp(text, canonical, 19);
}

static bool integer_field(json_object *object, const char *key, int64_t *number)
{
    json_object *value = json_object_object_get(object, key);
    if(!json_object_is_type(value, json_type_int) || json_object_get_uint64(value) > INT64_MAX) return false;
    *number = json_object_get_int64(value);
    return true;
}

static bool take_selection_feedback(const GpContract *contract, json_object *report, MgenFinalVerdict *verdict)
{
    json_object *feedback = NULL;
    if(!json_object_object_get_ex(report, "selection_feedback", &feedback)) return true;
    int64_t sign, reward, reported;
    if(!mgen_selection_window(contract) || !json_object_is_type(feedback, json_type_object) ||
       json_object_object_length(feedback) != 2 || !integer_field(feedback, "net_sign", &sign) ||
       !integer_field(feedback, "reward_cents", &reward) || sign != (reward > 0) - (reward < 0)) return false;
    json_object *holdout = json_object_object_get(report, "holdout");
    if(holdout && (!integer_field(holdout, "net_profit_cents", &reported) || reward != reported)) return false;
    verdict->selection_measured = true;
    verdict->selection_reward_cents = reward;
    json_object_object_del(report, "selection_feedback");
    return true;
}

static bool valid_annual_miss(json_object *annual)
{
    int64_t year, actual, required;
    json_object *shortfall = json_object_object_get(annual, "shortfall_cents");
    return json_object_is_type(annual, json_type_object) && json_object_object_length(annual) == 4 &&
           integer_field(annual, "year", &year) && year >= 1000 && year <= 9999 &&
           integer_field(annual, "actual_cents", &actual) && integer_field(annual, "required_cents", &required) &&
           required >= 0 && actual < required && json_object_is_type(shortfall, json_type_int) &&
           json_object_get_uint64(shortfall) == (uint64_t)required - (uint64_t)actual;
}

static bool valid_activity_miss(json_object *activity, const GpContract *contract)
{
    int64_t year, actual, required;
    if(!json_object_is_type(activity, json_type_object) || json_object_object_length(activity) != 4 ||
       !integer_field(activity, "year", &year) || !integer_field(activity, "trades_actual", &actual) ||
       !integer_field(activity, "trades_required", &required) || actual < 0 || actual >= required ||
       contract->historical_count < 1) return false;
    if(string_equals(activity, "phase", "validation"))
        return year == contract->historical_years[contract->historical_count - 1] + 1 &&
            required == contract->holdout_min_trades;
    if(!string_equals(activity, "phase", "training")) return false;
    for(int i = 0; i < contract->historical_count; i++)
        if(year == contract->historical_years[i]) return required == contract->historical_min_trades[i];
    return false;
}

static bool finite_percent(json_object *object, const char *key)
{
    json_object *value = json_object_object_get(object, key);
    return (json_object_is_type(value, json_type_double) || json_object_is_type(value, json_type_int)) &&
           isfinite(json_object_get_double(value)) && json_object_get_double(value) >= 0;
}

static bool valid_diagnostics(json_object *diagnostics, const GpContract *contract, GpValidationGate gate)
{
    json_object *annual, *activity, *stop;
    if(!json_object_is_type(diagnostics, json_type_object) || json_object_object_length(diagnostics) != 3 ||
       !json_object_object_get_ex(diagnostics, "annual_profit", &annual) ||
       !json_object_object_get_ex(diagnostics, "activity", &activity) ||
       !json_object_object_get_ex(diagnostics, "drawdown_stop", &stop) ||
       (gate == GP_GATE_ANNUAL_PROFIT && !annual) || (gate == GP_GATE_ACTIVITY && !activity) ||
       (annual && !valid_annual_miss(annual)) || (activity && !valid_activity_miss(activity, contract))) return false;
    return !stop || (json_object_is_type(stop, json_type_object) && json_object_object_length(stop) == 4 &&
        (string_equals(stop, "stage", "full_history") || string_equals(stop, "stage", "holdout") ||
         string_equals(stop, "stage", "walk_forward")) && utc_timestamp(json_object_object_get(stop, "at")) &&
        finite_percent(stop, "drawdown_pct") && finite_percent(stop, "limit_pct"));
}

static bool has_result_sections(json_object *report, bool passed, const GpContract *contract, bool scoped)
{
    static const struct {
        const char *name;
        enum json_type type;
        bool historical;
    } sections[] = {
        {"full_history", json_type_object, true}, {"trades", json_type_array, true}, {"equity_curve", json_type_object, true},
        {"holdout", json_type_object, false}, {"development", json_type_object, false}, {"monte_carlo", json_type_object, false}
    };
    for(size_t i = 0; i < sizeof(sections) / sizeof(*sections); i++) {
        json_object *value = NULL;
        if(!json_object_object_get_ex(report, sections[i].name, &value)) return false;
        if((scoped && sections[i].historical) ||
           (!strcmp(sections[i].name, "development") && !contract->walk_forward) ||
           (!strcmp(sections[i].name, "monte_carlo") && !mgen_final_mc_enabled(contract))) {
            if(value) return false;
        } else if((passed || value) && !json_object_is_type(value, sections[i].type)) return false;
    }
    return true;
}

static bool valid_reuse(json_object *reuse, json_object *report, const GpContract *contract,
                        const char *evaluation_key, const char *request_work)
{
    json_object *proof = json_object_object_get(report, "provenance");
    json_object *worker = json_object_object_get(proof, "worker_binary_sha256");
    json_object *work = json_object_object_get(report, "work");
    json_object *attempt = json_object_object_get(work, "attempt_id");
    if(!json_object_is_type(reuse, json_type_object) || json_object_object_length(reuse) != 7 ||
       !string_equals(reuse, "schema", MGEN_FINAL_REUSE_SCHEMA) || !string_equals(reuse, "request_work_id", request_work) ||
       !string_equals(reuse, "evaluation_key", evaluation_key) ||
       !string_equals(reuse, "manifest_digest", contract->experiment_manifest_sha) ||
       !string_equals(reuse, "evaluator_binary_sha256", json_object_get_string(json_object_object_get(proof, "evaluator_binary_sha256"))) ||
       !json_object_is_type(worker, json_type_string) || json_object_get_string_len(worker) != 64 ||
       strspn(json_object_get_string(worker), "0123456789abcdef") != 64 ||
       !json_object_is_type(attempt, json_type_string)) return false;

    const char *id = json_object_get_string(attempt);
    const size_t length = (size_t)json_object_get_string_len(attempt);
    if(length < 34 || length > 53 || strlen(id) != length || strspn(id, "0123456789abcdef") != 32 ||
       id[32] != '.' || strspn(id + 33, "0123456789") != length - 33 || (id[33] == '0' && length != 34) ||
       !string_equals(reuse, "origin_attempt_id", id)) return false;

    char origin_work[65];
    mgen_work_id(contract->engine_id, contract->generation, contract->experiment_manifest_sha,
                 evaluation_key, json_object_get_string(worker), origin_work);
    return strcmp(origin_work, request_work) && string_equals(reuse, "origin_work_id", origin_work) &&
           string_equals(work, "work_id", origin_work);
}

static bool valid_report(const GpContract *contract, const MgenFinalResult *result, json_object *report,
                         const char strategy_sha[65], json_object *reuse, bool reused)
{
    const GpGateDefinition *definition = gp_gate_definition(result->gate);
    const MgenAccountTerminal *terminal = mgen_account_terminal(definition);
    if(!terminal) return false;
    const bool passed = result->gate == GP_GATE_PASSED;
    const bool scoped = mgen_final_holdout_report(report);
    const GpDevelopment measured = {.years_passed = result->years_passed, .shortfall_cents = result->shortfall_cents};
    json_object *progress = json_object_object_get(report, "progress");
    json_object *years = json_object_object_get(progress, "years_passed");
    json_object *shortfall = json_object_object_get(progress, "shortfall_cents");
    json_object *provenance = json_object_object_get(report, "provenance");
    char evaluation_key[65], work_id[65];
    mgen_evaluation_key(contract, strategy_sha, evaluation_key);
    mgen_work_id(contract->engine_id, contract->generation, contract->experiment_manifest_sha,
                 evaluation_key, mgen_runtime_binary(), work_id);
    json_object *binary = json_object_object_get(provenance, "evaluator_binary_sha256");
    json_object *stamp = json_object_object_get(report, "evaluated_at");
    if(!mgen_result_contract_valid(report) ||
       (json_object_object_get_ex(report, "evaluation_scope", NULL) &&
        (!scoped || strcmp(contract->engine_id, "mvgp") || !string_equals(report, "accounting_schema", MGEN_ACCOUNT_METRICS_SCHEMA))) ||
       (json_object_object_get_ex(report,"accounting_schema",NULL) &&
       (!string_equals(report,"accounting_schema",MGEN_ACCOUNT_METRICS_SCHEMA) || !mgen_account_report_valid(report))))
        return false;
    if(!string_equals(report, "schema_version", MGEN_VERDICT_SCHEMA) || !has_result_sections(report, passed, contract, scoped) ||
       !valid_diagnostics(json_object_object_get(report, "diagnostics"), contract, result->gate) || !utc_timestamp(stamp) ||
       !string_equals(report, "stage", mgen_verdict_stage(result->gate, &measured)) ||
       !string_equals(report, "status", terminal->status) ||
       !string_equals(report, "gate", definition->wire) ||
       !string_equals(report, "policy_digest", contract->policy_digest) ||
       !string_equals(report, "policy_version", contract->policy_version) ||
       !string_equals(provenance, "rules_sha256", contract->rules_sha256) ||
       !string_equals(provenance, "engine", "C") || !string_equals(provenance, "validation_executor", MGEN_FINAL_EXECUTOR_VERSION) ||
       !string_equals(provenance, "dataset_sha256", contract->source_sha) ||
       !string_equals(provenance, "source_sha256", contract->source_sha) ||
       !string_equals(provenance, "file_sha256", contract->file_sha) ||
       !string_equals(provenance, "payload_sha256", contract->payload_sha) ||
       !string_equals(provenance, "hourly_sha256", contract->hourly_sha) ||
       !string_equals(provenance, "evaluation_context_id", contract->evaluation_context_sha) ||
       !string_equals(provenance, "strategy_sha256", strategy_sha) ||
       !string_equals(provenance, "evaluation_key", evaluation_key) ||
       !string_equals(provenance, "manifest_digest", contract->experiment_manifest_sha) ||
       !json_object_is_type(binary, json_type_string) || json_object_get_string_len(binary) != 64 ||
       strspn(json_object_get_string(binary), "0123456789abcdef") != 64 ||
       (reused ? !valid_reuse(reuse, report, contract, evaluation_key, work_id) :
        (!string_equals(provenance, "worker_binary_sha256", mgen_runtime_binary()) ||
         !string_equals(json_object_object_get(report, "work"), "work_id", work_id))) ||
       !json_object_is_type(years, json_type_int) || json_object_get_int64(years) != result->years_passed ||
       !json_object_is_type(shortfall, json_type_int) || json_object_get_int64(shortfall) < 0 ||
       json_object_get_uint64(shortfall) != result->shortfall_cents) return false;
    json_object *reason = NULL, *family = NULL;
    if(!json_object_object_get_ex(report, "error", &reason) ||
       !json_object_object_get_ex(report, "execution_family", &family)) return false;
    if(passed) return !reason && string_equals(report, "execution_family", result->family) &&
                      complete_final_report(report, contract, scoped);
    return !family && json_object_is_type(reason, json_type_string) && json_object_get_string_len(reason) > 0;
}

static bool take_verdict(const GpContract *contract, const MgenFinalResult *result,
                         json_object *report, json_object *reuse, bool reused, MgenFinalVerdict *verdict)
{
    json_object *provenance = json_object_object_get(report, "provenance");
    const char *keys[] = {"engine_id", "experiment_id"};
    const char *values[] = {contract->engine_id, contract->generation};
    for(size_t i = 0; i < sizeof(keys)/sizeof(*keys); i++) {
        if(json_object_object_get_ex(provenance, keys[i], NULL)) {
            if(!string_equals(provenance, keys[i], values[i])) return false;
            continue;
        }
        json_object *field = json_object_new_string(values[i]);
        if(field && json_object_object_add(provenance, keys[i], field) == 0) continue;
        json_object_put(field);
        return false;
    }
    if(!take_selection_feedback(contract, report, verdict)) return false;
    if(reused) {
        json_object *receipt = json_object_get(reuse);
        if(json_object_object_add(report, "outcome_reuse", receipt) != 0) {
            json_object_put(receipt);
            return false;
        }
        verdict->selection_measured = false;
        verdict->selection_reward_cents = 0;
    }
    verdict->gate = result->gate;
    verdict->progress = (GpDevelopment){.years_passed = result->years_passed, .shortfall_cents = result->shortfall_cents};
    verdict->reused = reused;
    verdict->report = json_object_get(report);
    return true;
}

#ifdef MVGP_EMBEDDED_FINAL
bool mgen_final_embedded_verdict(const GpContract *contract, const MgenFinalResult *result,
                                json_object *report, MgenFinalVerdict *verdict)
{
    return take_verdict(contract, result, report, NULL, false, verdict);
}
#endif

static bool read_verdict(int fd, const GpContract *contract, MgenFinalVerdict *verdict,
                         const volatile sig_atomic_t *stopping, const char strategy_sha[65])
{
    Frame frame;
    MgenFinalResult result;
    if(!receive_interruptible(fd, &frame, sizeof(frame), stopping)) return false;
    const bool reused = frame.command == RESPONSE_REUSED;
    if(memcmp(frame.magic, "LAB1", 4) || (frame.command != RESPONSE_OK && !reused) || frame.size <= sizeof(result) ||
       frame.size - sizeof(result) >= INT_MAX) {
        errno = EPROTO;
        return false;
    }
    if(!receive_interruptible(fd, &result, sizeof(result), stopping)) return false;
    if(result.gate >= GP_GATE_COUNT || result.years_passed > GP_HISTORICAL_YEARS ||
       (result.gate == GP_GATE_PASSED && (result.family[64] || strspn(result.family, "0123456789abcdef") != 64))) {
        errno = EPROTO;
        return false;
    }
    size_t size = frame.size - sizeof(result);
    char *json = malloc(size + 1);
    if(!json) return false;
    bool ok = receive_interruptible(fd, json, size, stopping);
    if(ok) {
        json[size] = '\0';
        json_object *packet = json_tokener_parse(json);
        json_object *report = reused ? json_object_object_get(packet, "report") : packet;
        json_object *reuse = reused ? json_object_object_get(packet, "reuse") : NULL;
        ok = (!reused || (json_object_is_type(packet, json_type_object) && json_object_object_length(packet) == 2)) &&
             !json_object_object_get_ex(report, "outcome_reuse", NULL) &&
             valid_report(contract, &result, report, strategy_sha, reuse, reused) &&
             take_verdict(contract, &result, report, reuse, reused, verdict);
        if(!ok) errno = EPROTO;
        json_object_put(packet);
    }
    free(json);
    return ok;
}

MgenFinalRequest mgen_final_request(const GpContract *contract, const LabRisk *risk)
{
    MgenFinalRequest request = {
        .max_lot = risk->max_lot, .fixed_lot = risk->fixed_lot, .risk_pct = risk->risk_pct,
        .stop_points = risk->stop_points, .target_points = risk->target_points,
        .stop_atr_multiple = risk->stop_atr_multiple, .target_r_multiple = risk->target_r_multiple,
        .protocol_version = MGEN_FINAL_PROTOCOL
    };
    memcpy(request.policy_digest, contract->policy_digest, sizeof(request.policy_digest));
    memcpy(request.file_sha, contract->file_sha, sizeof(request.file_sha));
    memcpy(request.context, contract->evaluation_context_sha, sizeof(request.context));
    memcpy(request.manifest, contract->experiment_manifest_sha, sizeof(request.manifest));
    memcpy(request.generation, contract->generation, sizeof(request.generation));
    memcpy(request.engine_id, contract->engine_id, sizeof(request.engine_id));
    return request;
}

bool mgen_final_validate(const GpContract *contract, const void *plan_bytes, size_t plan_size, const LabRisk *risk,
                         json_object *source, MgenFinalVerdict *verdict, const volatile sig_atomic_t *stopping)
{
    const char *path = "/run/mvgp/executor.sock";
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if(verdict) *verdict = (MgenFinalVerdict){.gate = GP_GATE_ERROR};
    size_t source_size = 0;
    if(!json_object_is_type(source, json_type_object) || !verdict || !risk || !contract || !plan_bytes || !plan_size ||
       plan_size > MAX_PAYLOAD - sizeof(MgenFinalRequest) || strlen(path) >= sizeof(address.sun_path)) {
        errno = EINVAL;
        return false;
    }
    if(stopping && *stopping) {
        errno = ECANCELED;
        return false;
    }
    strcpy(address.sun_path, path);
    char strategy_sha[65];
    if(!mgen_final_key(plan_bytes, plan_size, risk, strategy_sha)) { errno = EINVAL; return false; }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if(fd < 0) return false;
    char key[65], work_id[65];
    mgen_evaluation_key(contract, strategy_sha, key);
    mgen_work_id(contract->engine_id, contract->generation, contract->experiment_manifest_sha, key, mgen_runtime_binary(), work_id);
    json_object *message = json_object_new_object(), *attestation = json_object_new_object();
    json_object *manifest = mgen_pinned_manifest(contract), *build = mgen_build_profile();
    if(!message || !attestation || !manifest || !build) {
        json_object_put(message); json_object_put(attestation); json_object_put(manifest); json_object_put(build);
        close(fd); return false;
    }
    json_object_object_add(attestation, "effective_search", mgen_search_profile(contract));
    json_object_object_add(attestation, "study_replica_id", json_object_new_string(contract->generation));
    json_object_object_add(attestation, "experiment_manifest", manifest);
    json_object_object_add(attestation, "worker", build);
    json_object_object_add(attestation, "worker_binary_sha256", json_object_new_string(mgen_runtime_binary()));
    json_object_object_add(attestation, "outcome_reuse", json_object_new_string(MGEN_FINAL_REUSE_SCHEMA));
    json_object_object_add(message, "attestation", attestation);
    json_object_object_add(message, "work_id", json_object_new_string(work_id));
    json_object_object_add(message, "source", json_object_get(source));
    const char *description = json_object_to_json_string_length(message, JSON_C_TO_STRING_PLAIN, &source_size);
    if(!description || !source_size || source_size > MAX_SOURCE_JSON) {
        json_object_put(message); close(fd); errno = EINVAL; return false;
    }
    MgenFinalRequest request = mgen_final_request(contract, risk);
    struct timeval interval = { .tv_usec = 250000 };
    bool ok = (!stopping || (!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &interval, sizeof(interval)) &&
                             !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &interval, sizeof(interval)))) &&
        !connect(fd, (struct sockaddr *)&address, sizeof(address)) &&
        send_frame(fd, COMMAND_FINAL_SOURCE, (uint32_t)source_size) &&
        send_interruptible(fd, description, source_size, stopping) &&
        send_frame(fd, COMMAND_FINAL, sizeof(request) + plan_size) &&
        send_interruptible(fd, &request, sizeof(request), stopping) &&
        send_interruptible(fd, plan_bytes, plan_size, stopping) &&
        read_verdict(fd, contract, verdict, stopping, strategy_sha);
    int status = errno;
    json_object_put(message);
    close(fd);
    errno = status;
    return ok;
}
