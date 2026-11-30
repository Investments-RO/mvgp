#define _GNU_SOURCE
#include "mgen-final-client.h"
#include "lab-monte-carlo.h"
#include "mgen-rejection-rule.h"

#include <float.h>
#include <math.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    bool profit[GP_HISTORICAL_YEARS], trades[GP_HISTORICAL_YEARS];
} AnnualPasses;

typedef struct {
    LabCutoff cutoffs[GP_HISTORICAL_YEARS];
    int64_t minimum[GP_HISTORICAL_YEARS];
    int minimum_trades[GP_HISTORICAL_YEARS];
    const LabCutoff *first;
    size_t trade, year;
    int64_t holdout;
    int first_year;
    json_object *diagnostics;
    AnnualPasses *passed;
    GpDevelopment development;
    GpValidationGate failure;
} AnnualCheck;

static _Thread_local AnnualCheck *checking_years;
typedef struct {
    const GpContract *contract;
    size_t trades[GP_HISTORICAL_YEARS];
    void (*observe_trade)(const LabTrade *);
    int year;
} FoldActivity;

static _Thread_local FoldActivity *scoring_activity;

static void count_fold_close(const LabTrade *trade)
{
    FoldActivity *activity = scoring_activity;
    if(!activity) return;
    if(activity->observe_trade) activity->observe_trade(trade);
    const int64_t timestamp = trade->exit_at;
    const GpContract *contract = activity->contract;
    while(activity->year < contract->historical_count && timestamp >= contract->historical_start[activity->year + 1])
        activity->year++;
    if(activity->year < contract->historical_count && timestamp >= contract->historical_start[activity->year])
        activity->trades[activity->year]++;
}

#define LAB_REPORT_HASH_CLOSE(trade) count_fold_close(trade)
#define LAB_REPORT_CUTOFF (checking_years ? checking_years->first : NULL)
#include "lab-report.inc"

static _Thread_local bool (*connected)(void);
static _Thread_local unsigned int connection_checks;

static bool continue_validation(void)
{
    return continue_evaluation() && ((++connection_checks % 1024) || connected());
}

static bool evaluate(const GpMarket *market, LabPlan *plan, const GpWindow *window,
                     LabRisk risk, unsigned int flags, Evaluation *result)
{
    unsigned int optimizations = LAB_USE_GP_CACHE | LAB_SCAN_OBSERVED_HOUR | LAB_USE_CLOSE_SMOOTHERS;
    if(flags == HASH_TRADES) optimizations |= LAB_FINISH_HALTED_SCORE;
    if(connected && !connected()) return false;
    LabPreLiquidationMark mark = {0}, *previous = NULL;
    const bool keep_mark = (flags & KEEP_PRE_LIQUIDATION) != 0;
    if(keep_mark) previous = lab_set_pre_liquidation_mark(&mark);
    bool ok = evaluate_cached(market, plan, window, risk, flags, optimizations,
                               connected ? continue_validation : continue_evaluation, result);
    if(keep_mark) {
        lab_set_pre_liquidation_mark(previous);
        if(ok) result->pre_liquidation = mark;
    }
    return ok;
}

typedef struct {
    Measures *aggregate;
    int64_t trough;
    double limit;
} FoldEquity;

static void mark_fold_equity(void *context, int64_t at, int64_t equity)
{
    (void)at;
    FoldEquity *curve = context;
    Measures *aggregate = curve->aggregate;
    if(equity > aggregate->peak_units) {
        aggregate->peak_units = curve->trough = equity;
        aggregate->peak = (double)equity / LEDGER_UNITS_PER_DOLLAR;
    } else if(equity < curve->trough) {
        curve->trough = equity;
        if(lab_drawdown_record(&aggregate->worst, aggregate->peak_units, equity))
            aggregate->max_drawdown = lab_drawdown_from_units(aggregate->peak_units, equity, curve->limit);
    }
}

static bool evaluate_oos_fold(const GpMarket *market, LabPlan *plan, const GpWindow *window,
                              LabRisk risk, Measures *aggregate, unsigned int flags, Evaluation *part)
{
    risk.deposit = aggregate->final;
    if(!aggregate->worst.peak_units) {
        if(!lab_money_units(risk.deposit, &aggregate->final_units) || aggregate->final_units <= 0) return false;
        aggregate->peak_units = aggregate->final_units;
        aggregate->worst = (LabDrawdownWitness){aggregate->peak_units, aggregate->peak_units};
    }
    FoldEquity curve = {.aggregate = aggregate, .trough = aggregate->final_units, .limit = risk.max_drawdown_pct};
    const LabRunObserver observer = {.context = &curve, .mark_money = mark_fold_equity,
        .allow_certified_ranges = true, .include_liquidation = true, .initial_money = &aggregate->final_units};
    const LabRunObserver *previous = lab_set_run_observer(&observer);
    const bool ok = evaluate(market, plan, window, risk, flags, part);
    lab_set_run_observer(previous);
    if(ok) {
        aggregate->final = part->measures.final;
        aggregate->final_units = part->measures.final_units;
        aggregate->net += part->measures.net;
        aggregate->count += part->measures.count;
    }
    return ok;
}

void gp_score_fold(const GpContract *contract, const GpMarket *market, LabPlan *plan, const GpGenome *genome,
                   size_t index, GpScoreFold *fold, void (*observe_trade)(const LabTrade *))
{
    Evaluation result;
    fold->attempted = true;
    lab_plan_set_commission_per_side(plan, contract->commission_per_side);
    FoldActivity activity = {.contract = contract, .observe_trade = observe_trade};
    scoring_activity = &activity;
    LabRisk risk = gp_strategy_risk(contract, genome);
    if(!(contract->drawdown_stages & GP_DD_DEVELOPMENT)) risk.max_drawdown_pct = 0;
    bool evaluated = evaluate(market, plan, &market->training[index], risk, HASH_TRADES, &result);
    scoring_activity = NULL;
    if(!evaluated) return;
    fold->valid = true;
    fold->profit = result.measures.net;
    fold->drawdown = result.measures.max_drawdown;
    fold->family = family_word(result.family, result.measures.count);
    const GpFold *window = &contract->folds[index];
    fold->activity_coverage = 1;
    for(int i = 0; i < contract->historical_count; i++) {
        if(!contract->historical_min_trades[i]) continue;
        int64_t start = contract->historical_start[i], end = contract->historical_start[i + 1];
        int64_t left = window->train_from > start ? window->train_from : start;
        int64_t right = window->train_to < end ? window->train_to : end;
        if(right > left) {
            double expected = contract->historical_min_trades[i] * ((double)(right - left) / (end - start));
            fold->activity_coverage = fmin(fold->activity_coverage, activity.trades[i] / expected);
        }
    }
    dispose(&result);
}

#ifdef MGEN_FINAL_EXECUTOR
json_object *mgen_score_frozen_fold(const GpContract *contract, const GpMarket *market, size_t index,
                                    const void *bytes, size_t size, const LabRisk *candidate)
{
    LabRisk risk;
    char strategy[65], program[65];
    if(index >= contract->fold_count || !mgen_candidate_risk(contract, candidate, &risk) ||
       !mgen_final_key(bytes, size, candidate, strategy)) return NULL;
    const GpFold *fold = &contract->folds[index];
    if(fold->oos_to > contract->holdout) return NULL;
    LabPlan *plan = lab_plan_prepare(bytes, size);
    if(!plan) return NULL;
    Evaluation measured = {0};
    risk.max_drawdown_pct = (contract->drawdown_stages & GP_DD_WALK_FORWARD) ? contract->risk.max_drawdown_pct : 0;
    lab_plan_set_commission_per_side(plan, contract->commission_per_side);
    bool ok = !lab_plan_external_slots(plan) && !lab_plan_orders(plan).builder_execution &&
        evaluate(market, plan, &market->oos[index], risk, KEEP_TRADES, &measured);
    lab_plan_free(plan);
    if(!ok) return NULL;
    json_object *report = metric_json(&measured.measures, fold->train_to, fold->oos_to);
    gp_sha256(bytes, size, program);
    json_text(report, "schema", "mgen-refit-oos/1");
    json_text(report, "strategy_sha256", strategy);
    json_text(report, "program_sha256", program);
    json_text(report, "manifest_digest", contract->experiment_manifest_sha);
    json_text(report, "evaluator_binary_sha256", mgen_runtime_binary());
    json_integer(report, "fold", (int64_t)index);
    json_time(report, "warmup_from", fold->train_from, false);
    json_time(report, "execution_from", measured.execution_at, false);
    json_object_object_add(report, "trades_ledger", ledger_json(&measured));
    dispose(&measured);
    return report;
}
#endif

void gp_finish_score(GpIndividual *item, GpTrainingGates *training, const GpScoreFold folds[], size_t count)
{
    *training = (GpTrainingGates){0};
    item->drawdown = 0;
    item->profit = 0;
    item->complexity = folds[0].complexity;
    item->scored = false;
    uint64_t family = family_seed;
    double activity = 1;
    for(size_t i = 0; i < count; i++) {
        const GpScoreFold *fold = &folds[i];
        if(!fold->valid) return;
        item->profit += fold->profit;
        item->drawdown = fmax(item->drawdown, fold->drawdown);
        family = family_word(family, fold->family);
        activity = fmin(activity, fold->activity_coverage);
    }
    item->profit /= count;
    item->scored = isfinite(item->profit) && isfinite(item->drawdown);
    training->known = item->scored;
    if(item->scored) {
        training->family = family ? family : 1;
        training->activity_known = true;
        training->activity_coverage = (float)activity;
    }
}

static bool ledger_reconciles(const Measures *measures, int64_t units)
{
    const long double net = (long double)units / LEDGER_UNITS_PER_DOLLAR;
    const long double cash = (long double)measures->final - measures->initial;
    const long double scale = fmaxl(fabsl(measures->initial), fmaxl(fabsl(measures->final), fabsl(measures->peak)));
    const long double roundoff = measures->count * (0.5L / LEDGER_UNITS_PER_DOLLAR + 8 * DBL_EPSILON * scale);
    if(fabsl(net - cash) <= roundoff) return true;
    fprintf(stderr, "Final trade ledger does not reconcile with balance: ledger=%.8Lf balance_change=%.8Lf\n", net, cash);
    return false;
}

static bool holdout_profit(const Evaluation *holdout, int64_t *cents)
{
    int64_t units = 0;
    for(size_t i = 0; i < holdout->measures.count; i++)
        if(!lab_money_add(&units, holdout->trades[i].net_units)) return false;
    if(!ledger_reconciles(&holdout->measures, units)) return false;
    *cents = lab_money_cents(units);
    return true;
}

#ifdef MGEN_FINAL_EXECUTOR
json_object *mgen_archive_holdout(const GpContract *contract, const GpMarket *market, LabPlan *plan, const LabRisk *candidate, bool (*alive)(void))
{
    LabRisk risk;
    if(!mgen_candidate_risk(contract, candidate, &risk)) return NULL;
    risk.max_drawdown_pct = (contract->drawdown_stages & GP_DD_HOLDOUT) ? contract->risk.max_drawdown_pct : 0;
    Evaluation holdout = {0};
    int64_t cents;
    json_object *record = NULL;
    bool (*saved)(void) = connected;
    connected = alive;
    bool measured = evaluate(market, plan, &market->holdout, risk, KEEP_TRADES, &holdout);
    connected = saved;
    if(measured && holdout_profit(&holdout, &cents)) {
        record = metric_json(&holdout.measures, contract->holdout, contract->to);
        if(record) {
            json_time(record, "execution_from", holdout.execution_at, false);
            json_integer(record, "net_profit_cents", cents);
            if(!mgen_account_metrics_valid(record)) {
                json_object_put(record);
                record=NULL;
            }
        }
    }
    dispose(&holdout);
    return record;
}
#endif

static void record_annual_miss(json_object *diagnostics, int year, int64_t actual, int64_t required)
{
    json_object *miss = json_object_new_object();
    json_integer(miss, "year", year);
    json_integer(miss, "actual_cents", actual);
    json_integer(miss, "required_cents", required);
    json_object_object_add(miss, "shortfall_cents", json_object_new_uint64((uint64_t)required - (uint64_t)actual));
    json_object_object_add(diagnostics, "annual_profit", miss);
}

static void record_trade_miss(json_object *diagnostics, int year, size_t actual, int required, bool holdout)
{
    json_object *miss = json_object_new_object();
    json_text(miss, "phase", holdout ? "validation" : "training");
    json_integer(miss, "year", year);
    json_integer(miss, "trades_actual", (int64_t)actual);
    json_integer(miss, "trades_required", required);
    json_object_object_add(diagnostics, "activity", miss);
}

static bool reject_closed_year(void)
{
    AnnualCheck *check = checking_years;
    size_t year = check->year++;
    int64_t total = 0;
    const size_t first_trade = check->trade;
    while(check->trade < observed->measures.count) {
        const LedgerTrade *trade = &observed->trades[check->trade];
        if(trade->execution.exit_at >= check->cutoffs[year].time) break;
        if(!lab_money_add(&total, trade->net_units)) {
            check->failure = GP_GATE_ERROR;
            return true;
        }
        check->trade++;
    }
    const int64_t net_cents = lab_money_cents(total);
    const bool development_year = check->cutoffs[year].time <= check->holdout;
    if(check->minimum[year] < 0 || net_cents >= check->minimum[year]) {
        check->passed->profit[year] = check->minimum[year] >= 0;
        if(check->trade - first_trade < (size_t)check->minimum_trades[year]) {
            record_trade_miss(check->diagnostics, check->first_year + (int)year,
                              check->trade - first_trade, check->minimum_trades[year], false);
            check->failure = GP_GATE_ACTIVITY;
            return true;
        }
        check->passed->trades[year] = check->minimum_trades[year] > 0;
        if(development_year) check->development.years_passed++;
        return false;
    }
    if(development_year) check->development.shortfall_cents = (uint64_t)check->minimum[year] - (uint64_t)net_cents;
    record_annual_miss(check->diagnostics, check->first_year + (int)year, net_cents, check->minimum[year]);
    check->failure = GP_GATE_ANNUAL_PROFIT;
    return true;
}

static bool evaluate_history(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                             LabRisk risk, Evaluation *history, GpValidationGate *gate,
                             GpDevelopment *development, json_object *diagnostics, AnnualPasses *passed)
{
    AnnualCheck years = {.holdout = contract->holdout, .diagnostics = diagnostics, .passed = passed};
    int first_year = contract->historical_count ? contract->historical_years[0] : 0;
    for(int i = 1; i < contract->historical_count; i++)
        if(contract->historical_years[i] < first_year) first_year = contract->historical_years[i];
    years.first_year = first_year;
    for(int i = 0; i < contract->historical_count; i++) {
        int year = contract->historical_years[i], index = year - first_year;
        struct tm january = {.tm_year = year + 1 - 1900, .tm_mday = 1};
        years.cutoffs[index] = (LabCutoff){.time = timegm(&january), .reject = reject_closed_year,
                                          .preserve_halted_bars = true};
        years.minimum[index] = contract->historical_cents[i];
        years.minimum_trades[index] = contract->historical_min_trades[i];
    }
    const LabCutoff **next = &years.first;
    for(int i = 0; i < contract->historical_count; i++) {
        LabCutoff *cutoff = &years.cutoffs[i];
        if(cutoff->time <= market->history.start) {
            if(years.minimum[i] > 0) {
                if(cutoff->time <= contract->holdout) development->shortfall_cents = years.minimum[i];
                record_annual_miss(diagnostics, first_year + i, 0, years.minimum[i]);
                *gate = GP_GATE_ANNUAL_PROFIT;
                return false;
            }
            passed->profit[i] = years.minimum[i] == 0;
            if(years.minimum_trades[i] > 0) {
                record_trade_miss(diagnostics, first_year + i, 0, years.minimum_trades[i], false);
                *gate = GP_GATE_ACTIVITY;
                return false;
            }
            years.year++;
        } else if(cutoff->time < market->history.end) {
            *next = cutoff;
            next = &cutoff->next;
        }
    }
    checking_years = &years;
    bool ok = evaluate(market, plan, &market->history, risk, KEEP_EQUITY | KEEP_TRADES, history);
    checking_years = NULL;
    *development = years.development;
    if(years.failure != GP_GATE_PASSED) *gate = years.failure;
    else if(!ok) *gate = GP_GATE_ERROR;
    return years.failure == GP_GATE_PASSED && ok;
}

static json_object *period_json(Activity activity, int64_t from, int64_t to)
{
    json_object *output = json_object_new_object();
    json_time(output, "from", from, true);
    json_time(output, "to", to - DAY_SECONDS, true);
    json_number(output, "net_profit", lab_money_cents(activity.net) / 100.0);
    json_integer(output, "trades", (int64_t)activity.trades);
    return output;
}

static GpValidationGate evaluate_profit_policy(const GpContract *contract,
                                              const Evaluation *history, json_object *report, json_object *diagnostics,
                                              AnnualPasses *annual_passes, FinalRulePasses *passes, const char **rejection_rule,
                                              bool report_counts)
{
    json_object_object_add(report, "annual_profit_cents", NULL);
    json_object_object_add(report, "recent_period", NULL);
    char from[32], to[32];
    if(!gp_format_time(contract->from, true, from) || !gp_format_time(contract->to - 1, true, to)) return GP_GATE_ERROR;
    const int first = atoi(from), last = atoi(to);
    int64_t annual[20] = {0}, total = 0, recent_total = 0;
    Activity phases[2] = {0};
    size_t annual_trades[20] = {0};
    if(last < first || last - first >= 20) return GP_GATE_ERROR;
    for(size_t i = 0; i < history->measures.count; i++) {
        const LedgerTrade *item = &history->trades[i];
        const LabTrade *trade = &item->execution;
        char closed[32];
        if(!gp_format_time(trade->exit_at, true, closed) ||
            trade->exit_at < contract->from || trade->exit_at >= contract->to) return GP_GATE_ERROR;
        const int year = atoi(closed);
        if(year < first || year > last || !lab_money_add(&total, item->net_units) ||
           !lab_money_add(&annual[year - first], item->net_units)) return GP_GATE_ERROR;
        annual_trades[year - first]++;
        if(trade->exit_at >= contract->recent && trade->exit_at < contract->recent_end) {
            Activity *phase = &phases[trade->exit_at >= contract->validation];
            if(!lab_money_add(&recent_total, item->net_units) ||
               !lab_money_add(&phase->net, item->net_units)) return GP_GATE_ERROR;
            phase->trades++;
        }
    }
    if(!ledger_reconciles(&history->measures, total)) return GP_GATE_ERROR;
    json_number(report, "net_profit", (double)total / LEDGER_UNITS_PER_DOLLAR);
    json_object *years = json_object_new_object();
    json_object *counts = report_counts ? json_object_new_object() : NULL;
    for(int year = first; year <= last; year++) {
        char index[16];
        snprintf(index, sizeof(index), "%d", year);
        json_integer(years, index, lab_money_cents(annual[year - first]));
        if(counts) json_integer(counts, index, (int64_t)annual_trades[year - first]);
    }
    json_object_object_add(report, "annual_profit_cents", years);
    if(counts) json_object_object_add(report, "annual_trades", counts);
    const Activity combined = {.trades = phases[0].trades + phases[1].trades, .net = recent_total};
    json_object *period = period_json(combined, contract->recent, contract->recent_end);
    json_object_object_add(period, "training", period_json(phases[0], contract->recent, contract->validation));
    json_object_object_add(period, "validation", period_json(phases[1], contract->validation, contract->recent_end));
    json_object_object_add(report, "recent_period", period);
    int first_miss = -1;
    for(int i = 0; i < contract->historical_count; i++) {
        const int year = contract->historical_years[i];
        if(contract->historical_cents[i] >= 0) {
            annual_passes->profit[i] = gp_annual_profit_passes(lab_money_cents(annual[year - first]), contract->historical_cents[i]);
            if(!annual_passes->profit[i] && (first_miss < 0 || year < contract->historical_years[first_miss])) first_miss = i;
        }
    }
    if(first_miss >= 0) {
        const int year = contract->historical_years[first_miss];
        record_annual_miss(diagnostics, year, lab_money_cents(annual[year - first]), contract->historical_cents[first_miss]);
    }
    if((contract->drawdown_stages & GP_DD_FULL_HISTORY) && rule_blocks(passes, "full_history.max_drawdown",
            gp_drawdown_blocks(history->measures.max_drawdown, contract->risk.max_drawdown_pct), rejection_rule))
        return GP_GATE_FULL_HISTORY;
    if(first_miss >= 0) return GP_GATE_ANNUAL_PROFIT;
    for(int i = 0; i < contract->historical_count; i++) {
        const int year = contract->historical_years[i];
        if(gp_annual_trades_blocks((int64_t)annual_trades[year - first], contract->historical_min_trades[i])) {
            annual_passes->trades[i] = false;
            record_trade_miss(diagnostics, year, annual_trades[year - first], contract->historical_min_trades[i], false);
            return GP_GATE_ACTIVITY;
        }
        annual_passes->trades[i] = contract->historical_min_trades[i] > 0;
    }
    return GP_GATE_PASSED;
}

static bool mt5_mark_receipt(const Evaluation *observed_period,json_object *metrics)
{
    if(!metrics || !observed_period->equity || !observed_period->equity_length)return false;
    EVP_MD_CTX *hash=EVP_MD_CTX_new();
    const char schema[]="mgen-marks/1\n";
    char previous[128]={0};
    bool ok=hash && EVP_DigestInit_ex(hash,EVP_sha256(),NULL)==1 &&
        EVP_DigestUpdate(hash,schema,sizeof schema-1)==1;
    size_t count=0;
    for(size_t i=0;ok && i<observed_period->equity_length;i++){
        const LabEquity *p=&observed_period->equity[i];
        char line[128];
        int bytes=snprintf(line,sizeof line,"%lld,%.2f,%.6f\n",(long long)p->time,p->equity==0?0:p->equity,p->drawdown==0?0:p->drawdown);
        if(bytes<=0 || (size_t)bytes>=sizeof line){ok=false;break;}
        if(!strcmp(previous,line))continue;
        memcpy(previous,line,(size_t)bytes+1);
        count++;
        ok=EVP_DigestUpdate(hash,line,(size_t)bytes)==1;
    }
    unsigned char digest[32];unsigned size=0;
    ok=ok && EVP_DigestFinal_ex(hash,digest,&size)==1 && size==sizeof digest;
    EVP_MD_CTX_free(hash);
    if(!ok)return false;
    char hex[65];
    for(size_t i=0;i<sizeof digest;i++)snprintf(hex+2*i,3,"%02x",digest[i]);
    json_text(metrics,"mt5_marks_sha256",hex);
    json_integer(metrics,"mt5_marks_count",(int64_t)count);
    return true;
}

static void hash_word(unsigned char bytes[8], uint64_t word)
{
    for(unsigned int i = 0; i < 8; i++) bytes[i] = (unsigned char)(word >> (8 * i));
}

static uint64_t economic_bits(double value)
{
    uint64_t bits;
    _Static_assert(sizeof(value) == sizeof(bits), "The economic ledger requires binary64");
    if(value == 0) return 0;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static bool add_observed_hash(const Evaluation *evaluation, json_object *record, bool equity)
{
    const size_t count = equity ? evaluation->equity_length : evaluation->measures.count;
    const char *format = equity ? "mgen-equity-observations/1" : "mgen-closed-trades/1";
    EVP_MD_CTX *hash = EVP_MD_CTX_new();
    unsigned char buffer[8192], digest[32];
    unsigned int size = 0;
    hash_word(buffer, count);
    size_t used = 8;
    bool ok = hash && EVP_DigestInit_ex(hash, EVP_sha256(), NULL) == 1 &&
              EVP_DigestUpdate(hash, format, strlen(format)) == 1;
    for(size_t i = 0; ok && i < count; i++) {
        uint64_t fields[11];
        size_t length;
        if(equity) {
            const LabEquity *p = &evaluation->equity[i];
            fields[0] = (uint64_t)p->time;
            fields[1] = economic_bits(p->equity);
            fields[2] = economic_bits(p->drawdown);
            length = 3;
        } else {
            const LedgerTrade *t = &evaluation->trades[i];
            const LabTrade *p = &t->execution;
            fields[0] = (uint64_t)p->entry_at;
            fields[1] = (uint64_t)p->exit_at;
            fields[2] = (uint64_t)p->side;
            fields[3] = (uint64_t)p->reason;
            fields[4] = economic_bits(p->entry_price);
            fields[5] = economic_bits(p->exit_price);
            fields[6] = economic_bits(p->volume);
            fields[7] = economic_bits(p->gross);
            fields[8] = economic_bits(p->entry_fee);
            fields[9] = economic_bits(p->exit_fee);
            fields[10] = (uint64_t)t->net_units;
            length = 11;
        }
        if(used + length * 8 > sizeof(buffer)) {
            ok = EVP_DigestUpdate(hash, buffer, used) == 1;
            used = 0;
        }
        for(size_t field = 0; field < length; field++, used += 8) hash_word(buffer + used, fields[field]);
    }
    ok = ok && EVP_DigestUpdate(hash, buffer, used) == 1 && EVP_DigestFinal_ex(hash, digest, &size) == 1 && size == 32;
    EVP_MD_CTX_free(hash);
    if(!ok) return false;
    char sha[65];
    for(size_t i = 0; i < sizeof(digest); i++) snprintf(sha + 2*i, 3, "%02x", (unsigned)digest[i]);
    json_text(record, equity ? "observed_equity_sha256" : "trades_ledger_sha256", sha);
    return true;
}

#ifdef MGEN_FINAL_EXECUTOR
static _Thread_local uint64_t witness_rows;
static _Thread_local int64_t witness_first_tick;
static _Thread_local bool witness_has_mark;

static void witness_csv(const LabWitnessEvent *e)
{
    int64_t at = e->at;
    if(!strcmp(e->kind,"mark") && !witness_has_mark) {at=witness_first_tick; witness_has_mark=true;}
    printf("%s,%lld,%lld,%d",e->kind,(long long)at,(long long)e->order_at,e->side);
    const double v[]={e->price,e->volume,e->stop,e->target,e->fee,e->gross,e->financing,e->balance,e->equity,e->margin};
    for(size_t i=0;i<sizeof(v)/sizeof(v[0]);i++) {
        putchar(',');
        if(isfinite(v[i])) printf("%.8f",v[i] == 0 ? 0 : v[i]);
    }
    printf(",%d,%d,%s,,,,",e->day_halted,e->drawdown_halted,e->reason);
    if(e->request) printf("%llu",(unsigned long long)e->request);
    const double detail[] = {e->margin_delta,e->margin_required,e->risk_budget,e->loss_at_stop};
    for(size_t i=0;i<sizeof(detail)/sizeof(detail[0]);i++) {
        putchar(',');
        if(isfinite(detail[i])) printf("%.8f",detail[i] == 0 ? 0 : detail[i]);
    }
    printf(",%s\n",e->sizing_limit ? e->sizing_limit : "");
    witness_rows++;
}

bool mgen_write_execution_witness(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                                  const LabRisk *candidate, bool holdout)
{
    LabRisk risk;
    if(!mgen_candidate_risk(contract,candidate,&risk) || lab_plan_external_slots(plan) || lab_plan_orders(plan).builder_execution)
        return false;
    risk.max_drawdown_pct=(contract->drawdown_stages & (holdout ? GP_DD_HOLDOUT : GP_DD_FULL_HISTORY)) ? contract->risk.max_drawdown_pct : 0;
    const GpWindow *period=holdout ? &market->holdout : &market->history;
    witness_rows=0;
    witness_first_tick=period->first_tick;
    witness_has_mark=false;
    puts("kind,at,order_at,side,price,volume,stop,target,fee,gross,financing,balance,equity,margin,day_halted,drawdown_halted,reason,broker_order,broker_deal,broker_position,request,margin_delta,margin_required,risk_budget,loss_at_stop,sizing_limit");
    lab_plan_set_commission_per_side(plan,contract->commission_per_side);
    lab_set_witness_sink(witness_csv);
    Evaluation run={0};
    bool ok=evaluate(market,plan,period,risk,KEEP_TRADES,&run);
    lab_set_witness_sink(NULL);
    json_object *receipt=json_object_new_object();
    if(ok && receipt && add_observed_hash(&run,receipt,false))
        printf("end,%llu,%s\n",(unsigned long long)witness_rows,json_object_get_string(json_object_object_get(receipt,"trades_ledger_sha256")));
    else ok=false;
    json_object_put(receipt);
    dispose(&run);
    return ok && !ferror(stdout);
}
#endif

static bool timed_trade_family(const Evaluation *history, char family[65], uint64_t bin)
{
    const char *version=bin?"mgen-execution-time-grid/1":"mgen3-execution/1";
    static const char hex[] = "0123456789abcdef";
    EVP_MD_CTX *hash = EVP_MD_CTX_new();
    unsigned char row[17], digest[32];
    unsigned int size = 0;
    hash_word(row, history->measures.count);
    bool valid = hash && EVP_DigestInit_ex(hash, EVP_sha256(), NULL) == 1 &&
                 EVP_DigestUpdate(hash, version, strlen(version)) == 1 &&
                 EVP_DigestUpdate(hash, row, 8) == 1;
    if(bin && valid) {hash_word(row,bin);valid=EVP_DigestUpdate(hash,row,8)==1;}
    for(size_t i = 0; valid && i < history->measures.count; i++) {
        const LabTrade *trade = &history->trades[i].execution;
        uint64_t divisor=bin?bin:1;
        hash_word(row, (uint64_t)trade->entry_at/divisor);
        hash_word(row + 8, (uint64_t)trade->exit_at/divisor);
        row[16] = trade->side > 0 ? 1 : 2;
        valid = EVP_DigestUpdate(hash, row, sizeof(row)) == 1;
    }
    valid = valid && EVP_DigestFinal_ex(hash, digest, &size) == 1 && size == sizeof(digest);
    EVP_MD_CTX_free(hash);
    if(!valid) return false;
    for(size_t i = 0; i < sizeof(digest); i++) {
        family[2 * i] = hex[digest[i] >> 4];
        family[2 * i + 1] = hex[digest[i] & 15];
    }
    family[64] = '\0';
    return true;
}

typedef struct { int64_t entry, exit; } PositionInterval;

static int interval_order(const void *left, const void *right)
{
    const PositionInterval *a=left, *b=right;
    return (a->entry>b->entry)-(a->entry<b->entry);
}

static bool add_activity(const Evaluation *run, json_object *metrics, double capital)
{
    const size_t count=run->measures.count;
    PositionInterval *intervals=count ? calloc(count,sizeof(*intervals)) : NULL;
    json_object *activity=json_object_new_object();
    if((count && !intervals) || !activity) {
        free(intervals);
        json_object_put(activity);
        return false;
    }
    double duration=0, turnover=0, position_lot_seconds=0, realized=0;
    double x_mean=0, y_mean=0, cross=0, x_square=0, y_square=0, previous=0;
    size_t pairs=0, daily_count=0, peak_count=0, days=0, long_count=0;
    int64_t day=0;
    for(size_t i=0;i<count;++i) {
        const LabTrade *trade=&run->trades[i].execution;
        const int64_t seconds=trade->exit_at-trade->entry_at;
        intervals[i]=(PositionInterval){trade->entry_at,trade->exit_at};
        duration+=(double)seconds;
        position_lot_seconds+=(double)seconds*trade->volume;
        turnover+=(trade->entry_price+trade->exit_price)*trade->volume;
        realized+=trade->net;
        long_count+=trade->side>0;
        const int64_t close_day=trade->exit_at/86400;
        if(!daily_count || day!=close_day) {
            daily_count=0;
            day=close_day;
            ++days;
        }
        if(++daily_count>peak_count) peak_count=daily_count;
        if(i) {
            const double x=previous-x_mean, y=trade->net-y_mean;
            ++pairs;
            x_mean+=x/(double)pairs;
            y_mean+=y/(double)pairs;
            x_square+=x*(previous-x_mean);
            y_square+=y*(trade->net-y_mean);
            cross+=x*(trade->net-y_mean);
        }
        previous=trade->net;
    }
    double exposure=0;
    if(count) {
        qsort(intervals,count,sizeof(*intervals),interval_order);
        int64_t closed=intervals[0].entry;
        for(size_t i=0;i<count;++i) {
            const int64_t start=intervals[i].entry>closed ? intervals[i].entry : closed;
            if(intervals[i].exit>start) exposure+=(double)(intervals[i].exit-start);
            if(intervals[i].exit>closed) closed=intervals[i].exit;
        }
    }
    free(intervals);
    json_object *equity=json_object_object_get(metrics,"final_equity");
    json_integer(activity,"positions",(int64_t)count);
    json_integer(activity,"long_positions",(int64_t)long_count);
    json_integer(activity,"observed_close_days",(int64_t)days);
    json_integer(activity,"peak_daily_closed_positions",(int64_t)peak_count);
    json_number(activity,"entry_exit_notional_usd",turnover);
    json_number(activity,"entry_exit_turnover",turnover/capital);
    json_number(activity,"realized_net_usd",realized);
    json_number(activity,"realized_return_pct",100*realized/capital);
    json_object_object_add(activity,"equity_return_pct",equity ? json_object_new_double(100*(json_object_get_double(equity)-capital)/capital) : NULL);
    const LabPreLiquidationMark *mark = &run->pre_liquidation;
    if(mark->observed && isfinite(mark->balance) && isfinite(mark->equity)) {
        json_object *valuation = json_object_new_object();
        if(!valuation) {
            json_object_put(activity);
            return false;
        }
        json_time(valuation, "mark_at", mark->at, false);
        json_integer(valuation, "open_positions", (int64_t)mark->open_positions);
        json_number(valuation, "balance_usd", mark->balance);
        json_number(valuation, "equity_usd", mark->equity);
        json_number(valuation, "unrealized_usd", mark->equity - mark->balance);
        json_number(valuation, "return_pct", 100 * (mark->equity / capital - 1));
        json_object_object_add(activity, "pre_liquidation_valuation", valuation);
    }
    json_object_object_add(activity,"mean_duration_seconds",count ? json_object_new_double(duration/(double)count) : NULL);
    json_object_object_add(activity,"peak_close_day_share",count ? json_object_new_double((double)peak_count/(double)count) : NULL);
    json_integer(activity,"lag_one_pairs",(int64_t)pairs);
    const double scale=sqrt(x_square)*sqrt(y_square);
    json_object_object_add(activity,"lag_one_net_correlation",pairs>=2 && scale>0 ? json_object_new_double(cross/scale) : NULL);
    json_number(activity,"position_time_seconds",exposure);
    json_number(activity,"position_lot_seconds",position_lot_seconds);
    json_object_object_add(metrics,"activity_metrics",activity);
    return true;
}

static bool trade_family(const Evaluation *history,char family[65])
{
    return timed_trade_family(history,family,0);
}

static json_object *verdict_report(const GpContract *contract, GpValidationGate gate,
                                   const GpDevelopment *progress, const char *execution_family)
{
    static const char *const reasons[GP_GATE_COUNT] = {
        [GP_GATE_FULL_HISTORY] = "Full-history drawdown exceeds the policy limit.",
        [GP_GATE_ANNUAL_PROFIT] = "Annual profit is below the policy threshold.",
        [GP_GATE_ACTIVITY] = "The closed trade count is below the annual minimum.",
        [GP_GATE_HOLDOUT] = "The holdout period fails the profit, trade count, or drawdown threshold.",
        [GP_GATE_WALK_FORWARD] = "Walk-forward validation fails the policy thresholds.",
        [GP_GATE_MONTE_CARLO] = "Monte Carlo validation fails the policy thresholds.",
        [GP_GATE_INCONCLUSIVE] = "Monte Carlo cannot estimate drawdown without trades in the development sample."
    };
    const GpGateDefinition *definition = gp_gate_definition(gate);
    const MgenAccountTerminal *terminal = mgen_account_terminal(definition);
    if(!terminal) return NULL;
    char utc[32];
    if(!gp_format_time(time(NULL), false, utc)) return NULL;
    strcat(utc, "Z");
    json_object *report = json_object_new_object();
    if(!report) return NULL;
    json_text(report, "schema_version", MGEN_VERDICT_SCHEMA);
    json_text(report, "accounting_schema", MGEN_ACCOUNT_METRICS_SCHEMA);
    json_text(report, "evaluated_at", utc);
    json_text(report, "gate", definition->wire);
    json_text(report, "stage", mgen_verdict_stage(gate, progress));
    json_object *details = json_object_new_object();
    json_integer(details, "years_passed", progress->years_passed);
    json_object_object_add(details, "shortfall_cents", json_object_new_uint64(progress->shortfall_cents));
    json_object_object_add(report, "progress", details);
    json_object_object_add(report, "execution_family", gate == GP_GATE_PASSED ? json_object_new_string(execution_family) : NULL);
    json_object_object_add(report, "error", gate == GP_GATE_PASSED ? NULL : json_object_new_string(reasons[gate]));
    json_text(report, "policy_version", contract->policy_version);
    json_text(report, "policy_digest", contract->policy_digest);
    json_text(report, "status", terminal->status);
    json_text(report, "economic_verdict", terminal->economic);
    json_object_object_add(report, "decision_is_final", json_object_new_boolean(terminal->final));
    json_object *provenance = json_object_new_object();
    json_text(provenance, "engine", "C");
    json_text(provenance, "rules_sha256", contract->rules_sha256);
    json_text(provenance, "dataset_sha256", contract->source_sha);
    json_text(provenance, "source_sha256", contract->source_sha);
    json_text(provenance, "validation_executor", MGEN_FINAL_EXECUTOR_VERSION);
    json_text(provenance, "file_sha256", contract->file_sha);
    json_text(provenance, "payload_sha256", contract->payload_sha);
    json_text(provenance, "source_timezone", contract->source_zone);
    json_text(provenance, "time_transform", contract->time_transform);
    json_text(provenance, "calendar", gp_signal_calendar(contract));
    gp_add_market_fields(provenance, contract);
    json_object *economics = json_object_new_object();
    json_text(economics, "model", "linear-usd-cfd/1");
    json_text(economics, "price_currency", "USD");
    json_text(economics, "account_currency", "USD");
    json_integer(economics, "contract_size", 1);
    json_integer(economics, "price_digits", contract->risk.digits);
    json_number(economics, "price_tick", pow(10, -contract->risk.digits));
    json_number(economics, "volume_step", .01);
    json_number(economics, "volume_min", .01);
    json_integer(economics, "volume_max", 1000000);
    json_text(economics, "origin", "research_simulation");
    json_text(economics, "pnl_year", "exit_utc");
    json_text(economics, "spread_application", "bid_ask_fill");
    json_text(economics, "commission_basis", "executed_price_times_volume_per_fill");
    json_text(economics, "financing", "excluded");
    json_text(economics, "stress_application", "cash_debit_per_fill");
    json_text(economics, "volume_selection", "maximum_affordable_centilots_or_fixed");
    json_text(economics, "drawdown_halt_operator", ">=");
    json_text(economics, "drawdown_reject_operator", ">");
    json_text(economics, "capital_scope", "isolated_candidate");
    json_text(economics, "monetary_ties", "away_from_zero");
    json_integer(economics, "ledger_units_per_usd", LEDGER_UNITS_PER_DOLLAR);
    json_number(economics, "commission_per_side", contract->commission_per_side);
    json_number(economics, "commission_per_unit", contract->risk.commission_per_unit);
    json_number(economics, "spread_points", contract->risk.spread_points);
    json_integer(economics, "leverage", contract->risk.leverage);
    json_object_object_add(provenance, "economic_model", economics);
    json_object_object_add(report, "provenance", provenance);
    return report;
}

enum PlanEvaluation {
    FINAL_VERDICT, FINAL_VERDICT_SUMMARY, FINAL_HOLDOUT_AND_ROBUSTNESS,
    OBSERVE_FULL, OBSERVE_DEVELOPMENT, OBSERVE_ROBUSTNESS, OBSERVE_MVGP_SIZING
};

enum { SHADOW_STRESS_PROFIT = 1u << 8 };

static void shadow_verdict(json_object **observed, const char *rule, const char *status)
{
    if(!*observed) *observed = json_object_new_object();
    if(*observed) json_text(*observed, rule, status);
}

static const char *shadow_drawdown_verdict(const Measures *measured, double limit)
{
    const double actual = lab_drawdown_from_units(measured->worst.peak_units, measured->worst.equity_units, limit);
    return !isfinite(actual) ? "inconclusive" : gp_drawdown_blocks(actual, limit) ? "blocked" : "passed";
}

static json_object *evaluate_plan(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                               const LabRisk *strategy_risk, GpValidationGate *gate,
                               GpDevelopment *progress, char execution_family[65], bool (*still_connected)(void),
                               enum PlanEvaluation mode, MvgpDrawdownObservation *observation)
{
    const bool scoped = mode == FINAL_HOLDOUT_AND_ROBUSTNESS || mode == OBSERVE_MVGP_SIZING;
    const bool complete_observations = mode == OBSERVE_FULL || mode == OBSERVE_DEVELOPMENT ||
        mode == OBSERVE_ROBUSTNESS || mode == OBSERVE_MVGP_SIZING;
    const bool include_holdout = !complete_observations || mode == OBSERVE_FULL || mode == OBSERVE_MVGP_SIZING;
    *gate = GP_GATE_ERROR;
    *progress = (GpDevelopment){0};
    execution_family[0] = '\0';
    LabRisk base;
    if(!plan || (scoped && !contract->walk_forward && mgen_final_mc_enabled(contract)) ||
       !mgen_candidate_risk(contract, strategy_risk, &base) || lab_plan_external_slots(plan) ||
       lab_plan_orders(plan).builder_execution) return NULL;
    json_object *diagnostics = json_object_new_object();
    if(!diagnostics) return NULL;
    FinalRulePasses passes = {.list = json_object_new_array()};
    if(!passes.list) { json_object_put(diagnostics); return NULL; }
    AnnualPasses annual_passes = {0};
    json_object_object_add(diagnostics, "annual_profit", NULL);
    json_object_object_add(diagnostics, "activity", NULL);
    json_object_object_add(diagnostics, "drawdown_stop", NULL);
    LabDrawdownStop stop = {0};
    const char *rejection_rule = NULL;
    lab_plan_set_drawdown_stop(plan, &stop);
    const char *drawdown_stage = "full_history";
    connected = still_connected;
    connection_checks = 0;
    lab_plan_set_commission_per_side(plan, contract->commission_per_side);
    json_object *report = NULL, *full_json = NULL, *holdout_json = NULL;
    json_object *folds = NULL, *development = NULL, *monte_carlo = NULL, *shadow_results = NULL;
    size_t folds_observed = 0;
    unsigned int positive = 0;
    Evaluation history = {0}, holdout = {0};
    LedgerTrade *ledger = NULL;
    size_t capacity = 0, size = 0;
    const bool check_monte_carlo = mgen_final_mc_enabled(contract) && (include_holdout || contract->walk_forward);
    const bool resize_monte_carlo = check_monte_carlo && !strcmp(contract->engine_id, "mvgp");
    const unsigned int mc_stages = GP_DD_MONTE_CARLO_SHUFFLE | GP_DD_MONTE_CARLO_BLOCKS;
    const unsigned int shadow = observation ? contract->observation_drawdown_stages : 0;
    const bool required_folds = contract->walk_forward && (!contract->explicit_rule_modes || check_monte_carlo ||
        contract->positive_windows > 0 || (contract->drawdown_stages & GP_DD_WALK_FORWARD) || contract->execution_stress);
    LabRisk stressed = base;
    stressed.stress_spread_pct = contract->stress_spread;
    stressed.stress_slippage_points = contract->stress_slippage;
    if(resize_monte_carlo && lab_plan_orders(plan).max_positions != 1) goto error;

    if(mode == OBSERVE_ROBUSTNESS) goto after_holdout;
    if(scoped) goto verify_holdout;

    *gate = GP_GATE_FULL_HISTORY;
    base.max_drawdown_pct = (contract->drawdown_stages & GP_DD_FULL_HISTORY) ? contract->risk.max_drawdown_pct : 0;
    const GpWindow *period = include_holdout ? &market->history : &market->development;
    if(complete_observations) {
        if(!include_holdout)
            base.max_drawdown_pct = (contract->drawdown_stages & GP_DD_DEVELOPMENT) ? contract->risk.max_drawdown_pct : 0;
        if(!evaluate(market, plan, period, base, KEEP_EQUITY | KEEP_TRADES | KEEP_PRE_LIQUIDATION, &history)) goto error;
    } else if(!evaluate_history(contract, market, plan, base, &history, gate, progress, diagnostics, &annual_passes)) goto finish;
    full_json = metric_json(&history.measures, contract->from, period->end);
    if(!add_observed_hash(&history, full_json, false) || !add_observed_hash(&history, full_json, true)) goto error;
    if(complete_observations) {
        if(!trade_family(&history, execution_family) || !add_activity(&history, full_json, base.deposit)) goto error;
        json_text(full_json, "execution_family_sha256", execution_family);
    }
    json_time(full_json, "execution_from", history.execution_at, false);
    *gate = evaluate_profit_policy(contract, &history, full_json, diagnostics, &annual_passes, &passes, &rejection_rule,
                                   complete_observations);
    if(*gate == GP_GATE_ERROR) { json_object_put(full_json); full_json = NULL; goto error; }
    if(shadow & GP_DD_FULL_HISTORY)
        shadow_verdict(&shadow_results, "final.full_history.max_drawdown", shadow_drawdown_verdict(&history.measures, contract->risk.max_drawdown_pct));
    if(!complete_observations && *gate != GP_GATE_PASSED) goto finish;
    if(!include_holdout) goto after_holdout;

verify_holdout:
    rejection_rule = NULL;
    *gate = GP_GATE_HOLDOUT;
    if(!stop.triggered) drawdown_stage = "holdout";
    base.max_drawdown_pct = (contract->drawdown_stages & GP_DD_HOLDOUT) ? contract->risk.max_drawdown_pct : 0;
    const unsigned int holdout_flags = KEEP_TRADES | KEEP_EQUITY | (complete_observations ? KEEP_PRE_LIQUIDATION : 0);
    if(!evaluate(market, plan, &market->holdout, base, holdout_flags, &holdout)) goto error;
    holdout_json = metric_json(&holdout.measures, contract->holdout, contract->to);
    if(!add_observed_hash(&holdout, holdout_json, false)) goto error;
    if(complete_observations && (!add_observed_hash(&holdout, holdout_json, true) || !add_activity(&holdout, holdout_json, base.deposit))) goto error;
    json_time(holdout_json, "execution_from", holdout.execution_at, false);
    if(!complete_observations) json_object_object_add(holdout_json, "trades_ledger", ledger_json(&holdout));
    int64_t holdout_cents;
    if(!holdout_profit(&holdout, &holdout_cents)) { json_object_put(holdout_json); holdout_json = NULL; goto error; }
    json_integer(holdout_json, "net_profit_cents", holdout_cents);
    int holdout_year = contract->historical_years[contract->historical_count - 1] + 1;
    if(observation && contract->observation_holdout_profit_cents >= 0)
        shadow_verdict(&shadow_results, "final.holdout.net_profit",
            gp_annual_profit_passes(holdout_cents, contract->observation_holdout_profit_cents) ? "passed" : "blocked");
    if(contract->holdout_profit_cents >= 0 && rule_blocks(&passes, "holdout.net_profit",
            gp_annual_profit_blocks(holdout_cents, contract->holdout_profit_cents), &rejection_rule)) {
        record_annual_miss(diagnostics, holdout_year, holdout_cents, contract->holdout_profit_cents);
        if(!complete_observations) goto finish;
    }
    if(observation && contract->observation_holdout_min_trades > 0)
        shadow_verdict(&shadow_results, "final.holdout.trades", gp_annual_trades_passes((int64_t)holdout.measures.count,
            contract->observation_holdout_min_trades) ? "passed" : "blocked");
    if(contract->holdout_min_trades > 0 && rule_blocks(&passes, "holdout.trades",
            gp_annual_trades_blocks((int64_t)holdout.measures.count, contract->holdout_min_trades), &rejection_rule)) {
        record_trade_miss(diagnostics, holdout_year, holdout.measures.count, contract->holdout_min_trades, true);
        if(!complete_observations) goto finish;
    }
    if(shadow & GP_DD_HOLDOUT)
        shadow_verdict(&shadow_results, "final.holdout.max_drawdown", shadow_drawdown_verdict(&holdout.measures, contract->risk.max_drawdown_pct));
    if(base.max_drawdown_pct > 0 && rule_blocks(&passes, "holdout.max_drawdown",
            gp_drawdown_blocks(holdout.measures.max_drawdown, contract->risk.max_drawdown_pct), &rejection_rule) && !complete_observations)
        goto finish;

after_holdout:
    rejection_rule = NULL;
    if(!contract->walk_forward) {
        if(check_monte_carlo) {
            for(size_t j = 0; j < history.measures.count; j++) {
                const LabTrade *trade = &history.trades[j].execution;
                if(trade->exit_at >= contract->holdout) break;
                if(size == capacity && !extend((void **)&ledger, &capacity, sizeof(*ledger))) goto error;
                ledger[size++] = history.trades[j];
            }
        }
        goto after_windows;
    }
    *gate = GP_GATE_WALK_FORWARD;
    if(!stop.triggered) drawdown_stage = "walk_forward";
    Measures normal = {.initial = base.deposit, .final = base.deposit, .peak = base.deposit};
    Measures stress = normal;
    base.max_drawdown_pct = (contract->drawdown_stages & GP_DD_WALK_FORWARD) ? contract->risk.max_drawdown_pct : 0;
    stressed.max_drawdown_pct = (contract->drawdown_stages & GP_DD_WALK_FORWARD_STRESS) ? contract->risk.max_drawdown_pct : 0;
    int64_t stress_units = 0;
    const unsigned int required = (unsigned int)contract->positive_windows;
    folds = json_object_new_array_ext((int)contract->fold_count);
    for(size_t i = 0; i < contract->fold_count; i++) {
        if(!complete_observations && positive + contract->fold_count - i < required) {
            rejection_rule = "walk_forward.positive_windows";
            goto finish;
        }
        const GpFold *window = &contract->folds[i];
        if(window->oos_to > contract->holdout || market->oos[i].end > contract->holdout) goto error;
        Evaluation plain = {0}, stressed_fold = {0};
        unsigned int capture = check_monte_carlo ? KEEP_TRADES : 0;
        if(!capture && (shadow & mc_stages) && !observation->ledger_incomplete) capture = TRY_KEEP_TRADES;
        bool measured = evaluate_oos_fold(market, plan, &market->oos[i], base, &normal,
                                          capture, &plain) &&
            (!contract->execution_stress || evaluate_oos_fold(market, plan, &market->oos[i], stressed,
                                                             &stress, SUM_LEDGER, &stressed_fold));
        if(measured) {
            if(contract->execution_stress)
                measured = lab_money_add(&stress_units, stressed_fold.net_units);
            positive += plain.measures.net > 0;
            if(capture == TRY_KEEP_TRADES && !(plain.flags & TRY_KEEP_TRADES)) observation->ledger_incomplete = true;
            for(size_t j = 0; (plain.flags & capture) && j < plain.measures.count; j++) {
                if(size == capacity && !extend((void **)&ledger, &capacity, sizeof(*ledger))) {
                    if(check_monte_carlo) measured = false;
                    else observation->ledger_incomplete = true;
                    break;
                }
                ledger[size++] = plain.trades[j];
            }
        }
        if(measured) {
            json_object *fold = json_object_new_object();
            json_time(fold, "train_from", window->train_from, true);
            json_time(fold, "train_to", window->train_to, true);
            json_time(fold, "oos_to", window->oos_to, true);
            json_number(fold, "return_pct", return_pct(&plain.measures));
            if(contract->execution_stress) {
                json_number(fold, "stress_return_pct", return_pct(&stressed_fold.measures));
                json_number(fold, "stress_net_profit", stressed_fold.measures.net);
                json_number(fold, "stress_max_drawdown_pct", stressed_fold.measures.max_drawdown);
                json_integer(fold, "stress_trades", (int64_t)stressed_fold.measures.count);
            }
            json_number(fold, "max_drawdown_pct", plain.measures.max_drawdown);
            json_integer(fold, "trades", (int64_t)plain.measures.count);
            json_object_array_add(folds, fold);
            folds_observed++;
        }
        dispose(&plain);
        dispose(&stressed_fold);
        if(!measured) {
            if(required_folds || complete_observations || !observation || (connected && !connected())) goto error;
            observation->ledger_incomplete = true;
            observation->reached |= shadow & GP_DD_WALK_FORWARD_STRESS;
            if(contract->observe_stress_profit) observation->reached |= SHADOW_STRESS_PROFIT;
            if(contract->observation_positive_windows > 0)
                shadow_verdict(&shadow_results, "final.walk_forward.positive_windows", "inconclusive");
            if(shadow & GP_DD_WALK_FORWARD)
                shadow_verdict(&shadow_results, "final.walk_forward.aggregate.max_drawdown", "inconclusive");
            goto after_windows;
        }
    }
    if(check_monte_carlo && size != normal.count) goto error;
    if(observation && contract->observation_positive_windows > 0)
        shadow_verdict(&shadow_results, "final.walk_forward.positive_windows",
            gp_positive_windows_passes(positive, contract->observation_positive_windows) ? "passed" : "blocked");
    if(required) rule_blocks(&passes, "walk_forward.positive_windows", gp_positive_windows_blocks(positive, required), &rejection_rule);
    if(!rejection_rule && base.max_drawdown_pct > 0)
        rule_blocks(&passes, "walk_forward.aggregate.max_drawdown",
                    gp_drawdown_blocks(normal.max_drawdown, contract->risk.max_drawdown_pct), &rejection_rule);
    if(!rejection_rule && (shadow & GP_DD_WALK_FORWARD))
        shadow_verdict(&shadow_results, "final.walk_forward.aggregate.max_drawdown", shadow_drawdown_verdict(&normal, contract->risk.max_drawdown_pct));
    if(!rejection_rule && (shadow & GP_DD_WALK_FORWARD_STRESS)) {
        if(contract->execution_stress)
            shadow_verdict(&shadow_results, "final.walk_forward.stress.max_drawdown", shadow_drawdown_verdict(&stress, contract->risk.max_drawdown_pct));
        else observation->reached |= GP_DD_WALK_FORWARD_STRESS;
    }
    if(!rejection_rule && contract->execution_stress && stressed.max_drawdown_pct > 0)
        rule_blocks(&passes, "walk_forward.stress.max_drawdown",
                    gp_drawdown_blocks(stress.max_drawdown, contract->risk.max_drawdown_pct), &rejection_rule);
    int64_t stress_cents = 0;
    if(contract->execution_stress) {
        if(!ledger_reconciles(&stress, stress_units)) goto error;
        stress_cents = lab_money_cents(stress_units);
        if(!rejection_rule && contract->stress_profit_gate)
            rule_blocks(&passes, "walk_forward.stress.net_profit",
                        gp_stress_profit_blocks(stress_cents, contract->stress_minimum_cents), &rejection_rule);
    }
    if(!rejection_rule && observation && contract->observe_stress_profit) {
        if(contract->execution_stress)
            shadow_verdict(&shadow_results, "final.walk_forward.stress.net_profit",
                gp_stress_profit_passes(stress_cents, contract->stress_minimum_cents) ? "passed" : "blocked");
        else observation->reached |= SHADOW_STRESS_PROFIT;
    }
    development = json_object_new_object();
    json_object_object_add(development, "aggregate", metric_json(&normal, contract->folds[0].train_to, contract->holdout));
    if(contract->execution_stress) {
        json_object *scenario = metric_json(&stress, contract->folds[0].train_to, contract->holdout);
        json_integer(scenario, "net_profit_cents", stress_cents);
        json_object_object_add(scenario, "minimum_net_profit_cents", contract->stress_profit_gate
                               ? json_object_new_int64(contract->stress_minimum_cents) : NULL);
        json_number(scenario, "net_change_vs_nominal_usd", stress.net - normal.net);
        json_text(scenario, "economic_status", !contract->stress_profit_gate ? "disabled" :
                  stress_cents >= contract->stress_minimum_cents ? "passed" : "blocked");
        json_text(scenario, "risk_status", stressed.max_drawdown_pct <= 0 ? "disabled" :
                  gp_drawdown_passes(stress.max_drawdown, stressed.max_drawdown_pct) ? "passed" : "blocked");
        json_number(scenario, "spread_increase_pct", contract->stress_spread);
        json_number(scenario, "slippage_points_per_fill", contract->stress_slippage);
        json_object_object_add(development, "stress", scenario);
    }
    json_integer(development, "positive_windows", positive);
    json_object_object_add(development, "qualified", json_object_new_boolean(!rejection_rule));
    json_object_object_add(development, "folds", folds);
    folds = NULL;
    if(rejection_rule && !complete_observations) goto finish;
after_windows:
    rejection_rule = NULL;
    if(shadow & mc_stages) {
        observation->reached |= shadow & GP_DD_MONTE_CARLO_SHUFFLE;
        if(!(contract->drawdown_stages & GP_DD_MONTE_CARLO_SHUFFLE))
            observation->reached |= shadow & GP_DD_MONTE_CARLO_BLOCKS;
    }
    if(check_monte_carlo) {
        *gate = GP_GATE_MONTE_CARLO;
        if(connected && !connected()) goto error;
        if(size == 0) {
            *gate = GP_GATE_INCONCLUSIVE;
            goto finish;
        }
        monte_carlo = monte_carlo_json(contract, ledger, size, resize_monte_carlo ? &base : NULL,
                                      complete_observations, &passes, &rejection_rule);
        if(!monte_carlo || (connected && !connected())) goto error;
        if((shadow & GP_DD_MONTE_CARLO_BLOCKS) &&
           mgen_account_string_is(json_object_object_get(json_object_object_get(monte_carlo, "conditional_precision"),
                                                        "shuffle_status"), "passed"))
            observation->reached |= GP_DD_MONTE_CARLO_BLOCKS;
        if(!strcmp(json_object_get_string(json_object_object_get(monte_carlo, "status")), "precision_inconclusive")) {
            *gate = GP_GATE_INCONCLUSIVE;
            goto finish;
        }
        if(!json_object_get_boolean(json_object_object_get(monte_carlo, "passed")) && !complete_observations) goto finish;
    }
    if(!complete_observations && (!trade_family(scoped ? &holdout : &history, execution_family) ||
        (!scoped && !mt5_mark_receipt(&history,full_json)) ||
        (include_holdout && !mt5_mark_receipt(&holdout,holdout_json)))) goto error;
    *gate = GP_GATE_PASSED;
    goto finish;
error:
    *gate = GP_GATE_ERROR;
finish:
    lab_plan_set_drawdown_stop(plan, NULL);
    connected = NULL;
    if(*gate != GP_GATE_ERROR && stop.triggered) {
        char at[32];
        json_object *detail = json_object_new_object();
        if(detail && gp_format_time(stop.at, false, at)) {
            strcat(at, "Z");
            json_text(detail, "stage", drawdown_stage);
            json_text(detail, "at", at);
            json_number(detail, "drawdown_pct", stop.drawdown_pct);
            json_number(detail, "limit_pct", contract->risk.max_drawdown_pct);
            json_object_object_add(diagnostics, "drawdown_stop", detail);
        } else {
            json_object_put(detail);
            *gate = GP_GATE_ERROR;
        }
    }
    if(complete_observations) {
        report = json_object_new_object();
        json_object_object_add(report, "history", json_object_get(full_json));
        json_object_object_add(report, "holdout", json_object_get(holdout_json));
        json_object_object_add(report, "walk_forward", json_object_get(development));
        json_object_object_add(report, "monte_carlo", json_object_get(monte_carlo));
        json_object_object_add(report, "diagnostics", json_object_get(diagnostics));
    } else if(*gate != GP_GATE_ERROR) {
        for(int i = 0; i < contract->historical_count; i++) {
            char rule[32];
            if(annual_passes.profit[i]) {
                snprintf(rule, sizeof(rule), "annual_profit.%d", contract->historical_years[i]);
                record_rule_pass(&passes, rule);
            }
            if(annual_passes.trades[i]) {
                snprintf(rule, sizeof(rule), "annual_trades.%d", contract->historical_years[i]);
                record_rule_pass(&passes, rule);
            }
        }
        if(passes.failed) *gate = GP_GATE_ERROR;
    }
    if(!complete_observations && *gate != GP_GATE_ERROR) {
        report = verdict_report(contract, *gate, progress, execution_family);
        if(report && json_object_object_add(report, "rule_passes", passes.list) == 0)
            passes.list = NULL;
        else {
            json_object_put(report);
            report = NULL;
        }
        if(report) {
            const bool windows_complete = !contract->walk_forward || folds_observed == contract->fold_count;
            const bool report_folds = contract->walk_forward && (required_folds || windows_complete);
            const bool metrics_complete = (scoped || full_json) && holdout_json && (!required_folds || windows_complete) &&
                                          (!check_monte_carlo || monte_carlo);
            const bool inconclusive = *gate == GP_GATE_INCONCLUSIVE;
            if(scoped) json_text(report, "evaluation_scope", MGEN_FINAL_HOLDOUT_SCOPE);
            if(inconclusive && monte_carlo)
                json_text(report, "error", "The Monte Carlo percentile interval crosses the drawdown limit.");
            const char *execution_status = mgen_account_execution_state(!inconclusive, metrics_complete, monte_carlo != NULL);
            json_text(report, "execution_status", execution_status);
            json_object_object_add(report, "metrics_complete", json_object_new_boolean(metrics_complete));
            json_object *coverage = json_object_new_object();
            json_text(coverage, "full_history", scoped ? "disabled" : full_json ? "observed" : "partial");
            json_text(coverage, "holdout", holdout_json ? "observed" : "unobserved");
            json_text(coverage, "walk_forward", !report_folds ? "disabled" : windows_complete ? "observed" :
                      folds_observed ? "partial" : "unobserved");
            json_text(coverage, "monte_carlo", !check_monte_carlo ? "disabled" : inconclusive ? execution_status :
                      monte_carlo ? "observed" : "unobserved");
            if(report_folds) {
                json_integer(coverage, "folds_observed", (int64_t)folds_observed);
                json_integer(coverage, "folds_planned", (int64_t)contract->fold_count);
                if(folds && folds_observed) json_object_object_add(coverage, "observed_folds", json_object_get(folds));
                if(rejection_rule && !strcmp(rejection_rule, "walk_forward.positive_windows")) {
                    json_object *windows = json_object_new_object();
                    json_integer(windows, "observed", positive);
                    json_integer(windows, "remaining", (int64_t)(contract->fold_count - folds_observed));
                    json_integer(windows, "required", contract->positive_windows);
                    json_object_object_add(coverage, "positive_windows", windows);
                }
            }
            json_object_object_add(report, "stage_observations", coverage);
            char annual_rule[32];
            if(*gate == GP_GATE_ANNUAL_PROFIT || *gate == GP_GATE_ACTIVITY) {
                const bool profit = *gate == GP_GATE_ANNUAL_PROFIT;
                json_object *miss = json_object_object_get(diagnostics, profit ? "annual_profit" : "activity");
                json_object *year = json_object_object_get(miss, "year");
                rejection_rule = NULL;
                if(json_object_is_type(year, json_type_int)) {
                    snprintf(annual_rule, sizeof(annual_rule), "%s.%d",
                             profit ? "annual_profit" : "annual_trades", json_object_get_int(year));
                    rejection_rule = annual_rule;
                }
            }
            const bool rejected = *gate != GP_GATE_PASSED && !inconclusive;
            json_object *reason = rejected && mgen_rejection_rule_valid(rejection_rule)
                ? json_object_new_string(rejection_rule) : NULL;
            const bool reason_encoded = !rejected || (reason && !json_object_object_add(report, "rejection_rule", reason));
            if(!reason_encoded) json_object_put(reason);
            json_object_object_add(report, "diagnostics", json_object_get(diagnostics));
            json_object_object_add(report, "full_history", json_object_get(full_json));
            const bool details = full_json && (mode == FINAL_VERDICT || *gate == GP_GATE_PASSED);
            json_object_object_add(report, "trades", details ? ledger_json(&history) : NULL);
            json_object_object_add(report, "equity_curve", details ? equity_json(&history) : NULL);
            json_object_object_add(report, "holdout", json_object_get(holdout_json));
            json_object_object_add(report, "development", json_object_get(development));
            json_object_object_add(report, "monte_carlo", json_object_get(monte_carlo));
            if(shadow_results) json_object_object_add(report, "shadow_drawdown", json_object_get(shadow_results));
            if(!reason_encoded || !mgen_account_report_valid(report)) {
                json_object_put(report);
                report=NULL;
                *gate=GP_GATE_ERROR;
            }
        } else *gate = GP_GATE_ERROR;
    }
    json_object_put(passes.list);
    json_object_put(diagnostics);
    json_object_put(full_json);
    json_object_put(holdout_json);
    json_object_put(folds);
    json_object_put(development);
    json_object_put(monte_carlo);
    json_object_put(shadow_results);
    if(report && observation && (observation->reached & mc_stages) && !observation->ledger_incomplete) {
        observation->ledger = ledger;
        observation->count = size;
    } else free(ledger);
    dispose(&history);
    dispose(&holdout);
    return report;
}

static _Thread_local struct {
    uint64_t counts[LAB_SIZE_REASONS];
    LabSizingResult last[LAB_SIZE_REASONS];
} sizing_summary;

static void note_size(const LabSizingResult *size)
{
    ++sizing_summary.counts[size->decision];
    sizing_summary.last[size->decision] = *size;
}

static json_object *sizing_report(void)
{
    json_object *reasons = json_object_new_object();
    for(unsigned i = 0; i < LAB_SIZE_REASONS; ++i) {
        if(!sizing_summary.counts[i]) continue;
        const LabSizingResult *s = &sizing_summary.last[i];
        json_object *record = json_object_new_object();
        json_object_object_add(record, "count", json_object_new_uint64(sizing_summary.counts[i]));
        json_time(record, "last_at", s->at, false);
        json_integer(record, "last_side", s->side);
        const char *names[] = {"last_entry", "last_volume", "last_margin_available", "last_risk_budget", "last_entry_fee",
                               "last_initial_stop", "last_loss_at_initial_stop"};
        const double values[] = {s->entry, s->volume, s->margin_available, s->risk_budget, s->entry_fee,
                                 s->initial_stop, s->loss_at_initial_stop};
        if(s->sizing_limit) json_text(record, "last_sizing_limit", s->sizing_limit);
        for(size_t j = 0; j < sizeof(values)/sizeof(values[0]); ++j)
            json_object_object_add(record, names[j], isfinite(values[j]) ? json_object_new_double(values[j]) : NULL);
        json_object_object_add(reasons, lab_sizing_reason((LabSizingDecision)i), record);
    }
    return reasons;
}

static json_object *validate_plan_mode(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                                       const LabRisk *risk, GpValidationGate *gate, GpDevelopment *progress,
                                       char execution_family[65], bool (*still_connected)(void), enum PlanEvaluation mode,
                                       MvgpDrawdownObservation *observation)
{
    memset(&sizing_summary, 0, sizeof(sizing_summary));
    lab_set_sizing_observer(note_size);
    json_object *report = evaluate_plan(contract, market, plan, risk, gate, progress, execution_family, still_connected, mode, observation);
    lab_set_sizing_observer(NULL);
    if(report) json_object_object_add(report, "sizing_decisions", sizing_report());
    return report;
}

json_object *mgen_validate_plan(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                               const LabRisk *risk, GpValidationGate *gate, GpDevelopment *progress,
                               char execution_family[65], bool (*still_connected)(void), bool include_rejected_details)
{
    return validate_plan_mode(contract, market, plan, risk, gate, progress, execution_family, still_connected,
        include_rejected_details ? FINAL_VERDICT : FINAL_VERDICT_SUMMARY, NULL);
}

json_object *mvgp_validate_plan(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                               const LabRisk *risk, GpValidationGate *gate, GpDevelopment *progress,
                               char execution_family[65], bool (*still_connected)(void), MvgpDrawdownObservation *observation)
{
    return validate_plan_mode(contract, market, plan, risk, gate, progress, execution_family, still_connected,
        FINAL_HOLDOUT_AND_ROBUSTNESS, observation);
}

static bool observe_stressed_folds(const GpContract *contract, const GpMarket *market, LabPlan *plan, LabRisk risk,
                                  bool drawdown, Measures *aggregate, int64_t *cents)
{
    risk.max_drawdown_pct = drawdown ? contract->risk.max_drawdown_pct : 0;
    risk.stress_spread_pct = contract->observation_stress_spread_pct;
    risk.stress_slippage_points = contract->observation_stress_slippage_points;
    *aggregate = (Measures){.initial = risk.deposit, .final = risk.deposit, .peak = risk.deposit};
    int64_t net = 0;
    for(size_t i = 0; i < contract->fold_count; i++) {
        Evaluation fold = {0};
        const bool ok = evaluate_oos_fold(market, plan, &market->oos[i], risk, aggregate, SUM_LEDGER, &fold) &&
            lab_money_add(&net, fold.net_units);
        dispose(&fold);
        if(!ok) return false;
    }
    *cents = lab_money_cents(net);
    return ledger_reconciles(aggregate, net) && isfinite(aggregate->max_drawdown);
}

static bool shadow_trade_net(const void *context, size_t index, double equity, double *net)
{
    if(connected && !(++connection_checks % 1024) && !connected()) return false;
    return resampled_trade_net(context, index, equity, net);
}

static bool observe_mc_drawdown(const GpContract *contract, const MvgpDrawdownObservation *observation,
                                const LabRisk *risk, LabDrawdownPercentiles *result)
{
    if(!observation->count || observation->ledger_incomplete || (connected && !connected())) return false;
    char sha[65], seed_text[17];
    int64_t *net = monte_carlo_input(contract, observation->ledger, observation->count, risk, false, sha, seed_text);
    if(!net) return false;
    const unsigned int stages = contract->drawdown_stages | contract->observation_drawdown_stages;
    const MonteCarloLedger source = {observation->ledger, risk, contract->commission_per_side};
    const LabDrawdownReplay replay = {&source, shadow_trade_net};
    const bool ok = lab_monte_carlo_drawdowns(net, observation->count, risk->deposit, contract->mc_runs,
        contract->mc_drawdown_percentile, contract->mc_confidence_pct, strtoull(seed_text, NULL, 16),
        stages & GP_DD_MONTE_CARLO_SHUFFLE, stages & GP_DD_MONTE_CARLO_BLOCKS, contract->mc_block_size,
        contract->risk.max_drawdown_pct, &replay, result);
    free(net);
    return ok;
}

static const char *shadow_quantile_status(const char *status)
{
    return !status || !strcmp(status, "precision_inconclusive") ? "inconclusive" : status;
}

void mvgp_observe_drawdown(const GpContract *contract, const GpMarket *market, LabPlan *plan, const LabRisk *candidate,
                           const MvgpDrawdownObservation *observation, json_object *report, bool (*proceed)(void))
{
    if(!observation->reached) return;
    LabRisk risk;
    if(!mgen_candidate_risk(contract, candidate, &risk)) return;
    json_object *output = json_object_object_get(report, "shadow_drawdown");
    if(!output) {
        output = json_object_new_object();
        if(!output) return;
        if(json_object_object_add(report, "shadow_drawdown", output)) { json_object_put(output); return; }
    }
    connected = proceed;
    connection_checks = 0;
    const bool stress_drawdown = observation->reached & GP_DD_WALK_FORWARD_STRESS;
    if(stress_drawdown || (observation->reached & SHADOW_STRESS_PROFIT)) {
        Measures aggregate;
        int64_t cents;
        const bool measured = observe_stressed_folds(contract, market, plan, risk, stress_drawdown, &aggregate, &cents);
        if(stress_drawdown)
            json_text(output, "final.walk_forward.stress.max_drawdown", measured ?
                shadow_drawdown_verdict(&aggregate, contract->risk.max_drawdown_pct) : "inconclusive");
        if(observation->reached & SHADOW_STRESS_PROFIT)
            json_text(output, "final.walk_forward.stress.net_profit", !measured ? "inconclusive" :
                gp_stress_profit_passes(cents, contract->stress_minimum_cents) ? "passed" : "blocked");
    }
    if(observation->reached & (GP_DD_MONTE_CARLO_SHUFFLE | GP_DD_MONTE_CARLO_BLOCKS)) {
        const double limit = contract->risk.max_drawdown_pct;
        risk.max_drawdown_pct = contract->drawdown_stages & GP_DD_WALK_FORWARD ? limit : 0;
        LabDrawdownPercentiles result = {0};
        const bool measured = lab_plan_orders(plan).max_positions == 1 && observe_mc_drawdown(contract, observation, &risk, &result);
        if(observation->reached & GP_DD_MONTE_CARLO_SHUFFLE)
            json_text(output, "final.monte_carlo.shuffle_drawdown",
                      shadow_quantile_status(measured ?
                          lab_mc_quantile_status(result.shuffle_low, result.shuffle_high, limit) : NULL));
        if(observation->reached & GP_DD_MONTE_CARLO_BLOCKS)
            json_text(output, "final.monte_carlo.block_bootstrap_drawdown",
                      shadow_quantile_status(measured ?
                          lab_mc_block_status(result.blocks_low, result.blocks_high, limit,
                                              contract->mc_block_interval_midpoint, NULL) : NULL));
    }
    connected = NULL;
}

static void observe_rule(json_object *rules, const char *name, const GpFinancialPredicate *predicate,
                         json_object *actual, json_object *threshold, bool passed, const char *missing)
{
    json_object *row = json_object_new_object();
    json_text(row, "status", !actual ? "unknown" : passed ? "passed" : "blocked");
    json_text(row, "operator", predicate->comparison);
    json_text(row, "unit", predicate->unit);
    if(!actual) json_text(row, "reason", missing);
    if(actual) {
        const long double observed = json_object_is_type(actual, json_type_int) ?
            (long double)json_object_get_int64(actual) : json_object_get_double(actual);
        const long double target = json_object_is_type(threshold, json_type_int) ?
            (long double)json_object_get_int64(threshold) : json_object_get_double(threshold);
        const long double margin = predicate->comparison[0] == '<' ? target - observed : observed - target;
        json_number(row, "signed_margin", (double)margin);
        if(target != 0) json_number(row, "margin_over_abs_threshold", (double)(margin / fabsl(target)));
    }
    json_object_object_add(row, "actual", json_object_get(actual));
    json_object_object_add(row, "threshold", threshold);
    json_object_object_add(rules, name, row);
}

static void observe_integer_rule(json_object *rules, const char *name, const GpFinancialPredicate *predicate, int64_t minimum,
                            json_object *actual, const char *reason)
{
    observe_rule(rules, name, predicate, actual, json_object_new_int64(minimum),
                 actual && predicate->integer_passes(json_object_get_int64(actual), minimum), reason);
}

static void observe_drawdown(const GpContract *contract, json_object *rules, unsigned int stage, const char *name,
                             json_object *actual, const char *reason)
{
    if(!(contract->drawdown_stages & stage)) return;
    const double limit = contract->risk.max_drawdown_pct;
    const double measured = actual ? json_object_get_double(actual) : NAN;
    json_object *value = actual ? json_object_new_double(measured) : NULL;
    observe_rule(rules, name, gp_drawdown_predicate(), value, json_object_new_double(limit),
                 actual && gp_drawdown_passes(measured, limit), reason);
    json_object_put(value);
}

static void observe_robustness(const GpContract *contract, json_object *rules, json_object *windows,
                               json_object *mc, GpValidationGate gate, bool include_holdout)
{
    const char *missing = "simulation_incomplete";
    if(contract->walk_forward) {
        if(contract->positive_windows > 0)
            observe_integer_rule(rules, "walk_forward.positive_windows", gp_positive_windows_predicate(), contract->positive_windows,
                            json_object_object_get(windows, "positive_windows"), missing);
        observe_drawdown(contract, rules, GP_DD_WALK_FORWARD, "walk_forward.aggregate.max_drawdown",
            json_object_object_get(json_object_object_get(windows, "aggregate"), "max_drawdown_pct"), missing);
        if(contract->execution_stress && contract->stress_profit_gate)
            observe_integer_rule(rules, "walk_forward.stress.net_profit", gp_stress_profit_predicate(), contract->stress_minimum_cents,
                            json_object_object_get(json_object_object_get(windows, "stress"), "net_profit_cents"), missing);
        if(contract->execution_stress)
            observe_drawdown(contract, rules, GP_DD_WALK_FORWARD_STRESS, "walk_forward.stress.max_drawdown",
                json_object_object_get(json_object_object_get(windows, "stress"), "max_drawdown_pct"), missing);
    }
    if(mgen_final_mc_enabled(contract)) {
        const char *mc_missing = gate == GP_GATE_INCONCLUSIVE && !mc ? "no_closed_development_trades" : missing;
        if(!contract->walk_forward && !include_holdout) {
            mc = NULL;
            mc_missing = "continuous_history_source_excluded";
        }
        const char *names[] = {"monte_carlo.shuffle_drawdown", "monte_carlo.block_bootstrap_drawdown"};
        const char *labels[] = {"shuffle_status", "blocks_status"};
        const char *lower[] = {"shuffle_lower", "blocks_lower"};
        const char *upper[] = {"shuffle_upper", "blocks_upper"};
        const unsigned dd_stages[] = {GP_DD_MONTE_CARLO_SHUFFLE, GP_DD_MONTE_CARLO_BLOCKS};
        json_object *precision = json_object_object_get(mc, "conditional_precision");
        for(size_t i = 0; i < 2; i++) {
            if(!(contract->drawdown_stages & dd_stages[i])) continue;
            const char *status = json_object_get_string(json_object_object_get(precision, labels[i]));
            const bool passed = status && !strcmp(status, "passed");
            const bool blocked = status && !strcmp(status, "blocked");
            const char *bound = i == 1 && contract->mc_block_interval_midpoint ?
                "blocks_decision_pct" : (passed ? upper[i] : lower[i]);
            observe_rule(rules, names[i], gp_drawdown_predicate(),
                         (passed || blocked) ? json_object_object_get(precision, bound) : NULL,
                         json_object_new_double(contract->risk.max_drawdown_pct), passed,
                         status && !strcmp(status, "precision_inconclusive") ? "precision_inconclusive" : mc_missing);
        }
    }
}

json_object *mgen_expected_robustness(const GpContract *contract)
{
    json_object *rules = json_object_new_object();
    if(rules) observe_robustness(contract, rules, NULL, NULL, GP_GATE_ERROR, false);
    return rules;
}

static double worst_development_stress(const GpContract *contract, json_object *windows)
{
    json_object *folds = json_object_object_get(windows, "folds");
    if(!contract->execution_stress || !contract->fold_count ||
       !json_object_is_type(folds, json_type_array) ||
       json_object_array_length(folds) != contract->fold_count) return NAN;
    double worst = INFINITY;
    for(size_t i = 0; i < contract->fold_count; i++) {
        json_object *fold = json_object_array_get_idx(folds, i);
        json_object *value = json_object_object_get(fold, "stress_return_pct");
        if(!json_object_is_type(value, json_type_double) && !json_object_is_type(value, json_type_int))
            return NAN;
        const double net = json_object_get_double(value);
        if(!isfinite(net)) return NAN;
        worst = fmin(worst, net);
    }
    return worst;
}

json_object *mgen_development_robustness_with_stress(const GpContract *contract, const GpMarket *market,
                                                    LabPlan *plan, const LabRisk *risk,
                                                    bool *failed, double *worst_stress_pct)
{
    *failed=false;
    if(worst_stress_pct) *worst_stress_pct = NAN;
    json_object *rules = json_object_new_object();
    if(!rules) return NULL;
    if(!contract->walk_forward) {
        observe_robustness(contract, rules, NULL, NULL, GP_GATE_PASSED, false);
        return rules;
    }
    char family[65];
    GpValidationGate gate;
    GpDevelopment progress;
    json_object *stages = evaluate_plan(contract, market, plan, risk, &gate, &progress, family, NULL, OBSERVE_ROBUSTNESS, NULL);
    *failed=!stages || gate==GP_GATE_ERROR;
    json_object *windows = json_object_object_get(stages, "walk_forward");
    if(worst_stress_pct && !*failed) *worst_stress_pct = worst_development_stress(contract, windows);
    observe_robustness(contract, rules, windows,
                       json_object_object_get(stages, "monte_carlo"), gate, false);
    json_object_put(stages);
    return rules;
}

json_object *mgen_development_robustness(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                                        const LabRisk *risk,bool *failed)
{
    return mgen_development_robustness_with_stress(contract, market, plan, risk, failed, NULL);
}

#ifdef MGEN_FINAL_EXECUTOR
static void observe_years(const GpContract *contract, json_object *rules, const char *prefix, json_object *history,
                          const char *reason)
{
    json_object *profit = json_object_object_get(history, "annual_profit_cents");
    json_object *counts = json_object_object_get(history, "annual_trades");
    for(int i = 0; i < contract->historical_count; i++) {
        char year[16], key[80];
        snprintf(year, sizeof(year), "%d", contract->historical_years[i]);
        if(contract->historical_cents[i] >= 0) {
            snprintf(key, sizeof(key), "%sannual_profit.%s", prefix, year);
            observe_integer_rule(rules, key, gp_annual_profit_predicate(), contract->historical_cents[i], json_object_object_get(profit, year), reason);
        }
        if(contract->historical_min_trades[i] > 0) {
            snprintf(key, sizeof(key), "%sannual_trades.%s", prefix, year);
            observe_integer_rule(rules, key, gp_annual_trades_predicate(), contract->historical_min_trades[i], json_object_object_get(counts, year), reason);
        }
    }
}

static json_object *observe_development(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                                        const LabRisk *candidate, bool *complete)
{
    LabRisk base;
    if(!mgen_candidate_risk(contract, candidate, &base)) return NULL;
    base.max_drawdown_pct = (contract->drawdown_stages & GP_DD_DEVELOPMENT) ? contract->risk.max_drawdown_pct : 0;
    Evaluation development = {0};
    LabDrawdownStop stop = {0};
    if(complete) lab_plan_set_drawdown_stop(plan, &stop);
    const bool measured_development = evaluate(market, plan, &market->development, base,
                                                KEEP_EQUITY | KEEP_TRADES | KEEP_PRE_LIQUIDATION, &development);
    if(complete) lab_plan_set_drawdown_stop(plan, NULL);
    if(!measured_development) return NULL;
    json_object *metrics = metric_json(&development.measures, contract->from, contract->holdout);
    json_object *details = json_object_new_object();
    AnnualPasses years = {0};
    FinalRulePasses passes = {.list = json_object_new_array()};
    const char *rule = NULL;
    GpValidationGate measured = evaluate_profit_policy(contract, &development, metrics, details, &years, &passes, &rule, true);
    char family[65];
    if(measured == GP_GATE_ERROR || !add_observed_hash(&development, metrics, true) ||
       !add_observed_hash(&development, metrics, false) || !trade_family(&development, family) ||
       !add_activity(&development, metrics, base.deposit)) {
        json_object_put(metrics);
        metrics = NULL;
    } else {
        json_text(metrics,"execution_family_sha256",family);
        if(complete) {
            const GpWindow *window = &market->development;
            const LabBar *bars = market->bars + window->offset;
            const int64_t measured_until = stop.triggered ? stop.at : window->end;
            json_object *profit = json_object_object_get(metrics, "annual_profit_cents");
            json_object *counts = json_object_object_get(metrics, "annual_trades");
            size_t through = 0;
            *complete = measured_until >= contract->holdout;
            for(int year = 0; year < contract->historical_count; ++year) {
                const int64_t begin = contract->historical_start[year];
                const int64_t end = contract->historical_start[year + 1];
                const int64_t first_required = contract->first_bar > begin ? contract->first_bar : begin;
                const size_t first = through;
                while(through < window->count && bars[through].time < end) ++through;
                if(through > first && window->start <= first_required && measured_until >= end) continue;
                char key[16];
                snprintf(key, sizeof(key), "%d", contract->historical_years[year]);
                json_object_object_del(profit, key);
                json_object_object_del(counts, key);
                *complete = false;
            }
        }

    }
    json_object_put(passes.list);
    json_object_put(details);
    dispose(&development);
    return metrics;
}

json_object *mgen_diagnose_plan(const GpContract *contract, const GpMarket *market, const void *bytes,
                                size_t size, const LabRisk *candidate, bool include_holdout, bool mvgp_sizing)
{
    struct timespec start, end;
    if(clock_gettime(CLOCK_MONOTONIC, &start) != 0) return NULL;
    char strategy[65], program[65], family[65];
    if(!mgen_final_key(bytes, size, candidate, strategy)) return NULL;
    LabPlan *plan = lab_plan_prepare(bytes, size);
    if(!plan) return NULL;
    GpValidationGate gate;
    GpDevelopment progress;
    const enum PlanEvaluation mode = mvgp_sizing ? OBSERVE_MVGP_SIZING : include_holdout ? OBSERVE_FULL : OBSERVE_DEVELOPMENT;
    json_object *stages = evaluate_plan(contract, market, plan, candidate, &gate, &progress, family, NULL, mode, NULL);
    if(!stages) { lab_plan_free(plan); return NULL; }
    json_object *history = json_object_object_get(stages, "history");
    bool development_complete = false;
    json_object *development = include_holdout ? observe_development(contract, market, plan, candidate,
        mvgp_sizing ? &development_complete : NULL) : json_object_get(history);
    lab_plan_free(plan);
    json_object *reserved = json_object_object_get(stages, "holdout");
    json_object *windows = json_object_object_get(stages, "walk_forward");
    json_object *mc = json_object_object_get(stages, "monte_carlo");
    json_object *rules = json_object_new_object();
    const char *missing = "simulation_incomplete";
    const char *withheld = include_holdout ? missing : "reserved_history_excluded";
    json_object *continuous = include_holdout ? history : NULL;
    observe_years(contract, rules, "development.", development, missing);
    observe_drawdown(contract, rules, GP_DD_DEVELOPMENT, "development.max_drawdown",
                     json_object_object_get(development, "max_drawdown_pct"), missing);
    if(!mvgp_sizing) {
        observe_years(contract, rules, "", continuous, withheld);
        observe_drawdown(contract, rules, GP_DD_FULL_HISTORY, "full_history.max_drawdown",
                         json_object_object_get(continuous, "max_drawdown_pct"), withheld);
    }
    if(contract->holdout_profit_cents >= 0)
        observe_integer_rule(rules, "holdout.net_profit", gp_annual_profit_predicate(), contract->holdout_profit_cents,
                        json_object_object_get(reserved, "net_profit_cents"), withheld);
    if(contract->holdout_min_trades > 0)
        observe_integer_rule(rules, "holdout.trades", gp_annual_trades_predicate(), contract->holdout_min_trades,
                        json_object_object_get(reserved, "trades"), withheld);
    observe_drawdown(contract, rules, GP_DD_HOLDOUT, "holdout.max_drawdown",
                     json_object_object_get(reserved, "max_drawdown_pct"), withheld);
    observe_robustness(contract, rules, windows, mc, gate, include_holdout);
    json_object *report = json_object_new_object();
    json_text(report, "schema", "mgen-diagnostic/1");
    json_text(report, "execution_status", gate == GP_GATE_ERROR || !development ? "technical_error" :
              mgen_account_execution_state(gate != GP_GATE_INCONCLUSIVE, true, mc != NULL));
    json_object_object_add(report, "promotion_eligible", json_object_new_boolean(false));
    json_object_object_add(report, "reserved_observed", json_object_new_boolean(reserved != NULL));
    json_text(report, "scope", mvgp_sizing ? "mvgp_sizing" : include_holdout ? "sealed_full_history" : "development_only");
    json_text(report, "strategy_sha256", strategy);
    gp_sha256(bytes, size, program);
    json_text(report, "program_sha256", program);
    json_text(report, "manifest_digest", contract->experiment_manifest_sha);
    json_text(report, "rules_sha256", contract->rules_sha256);
    json_text(report, "evaluator_binary_sha256", mgen_runtime_binary());
    json_object_object_add(report, "observations", rules);
    if(mvgp_sizing) {
        bool all_passed = gate == GP_GATE_PASSED && development && development_complete && reserved;
        json_object_object_foreach(rules, name, observation) {
            (void)name;
            const char *status = json_object_get_string(json_object_object_get(observation, "status"));
            if(!status || strcmp(status, "passed")) all_passed = false;
        }
        json_object_object_add(report, "all_rules_passed", json_object_new_boolean(all_passed));
        json_object *sizing = json_object_new_object();
        if(candidate->stop_points > 0 || candidate->stop_atr_multiple > 0)
            json_number(sizing, "risk_pct", candidate->risk_pct);
        else
            json_number(sizing, "fixed_lots", contract->fixed_lots_without_stop);
        json_object_object_add(report, "exposure", sizing);
    }
    json_object *evidence = json_object_new_object();
    struct { const char *name; json_object *metrics; } scopes[] = {
        {"development", development}, {"full_history", continuous}, {"holdout", reserved}
    };
    for(size_t i = 0; i < sizeof(scopes)/sizeof(scopes[0]); i++) {
        if(!scopes[i].metrics) continue;
        json_object *record = json_object_new_object();
        const char *const keys[] = {"from", "to", "execution_from", "initial_equity", "final_equity", "trades",
            "max_drawdown_pct", "observed_equity_sha256", "trades_ledger_sha256", "execution_family_sha256",
            "time_grid_execution_family_sha256","time_grid_seconds","activity_metrics"};
        for(size_t j = 0; j < sizeof(keys)/sizeof(keys[0]); j++) {
            json_object *field = json_object_object_get(scopes[i].metrics, keys[j]);
            if(field) json_object_object_add(record, keys[j], json_object_get(field));
        }
        json_object_object_add(evidence, scopes[i].name, record);
    }
    if(mc) json_object_object_add(evidence, "monte_carlo", json_object_get(mc));
    json_object_object_add(report, "stage_evidence", evidence);
    json_object_put(development);
    json_object_put(stages);
    if(clock_gettime(CLOCK_MONOTONIC, &end) != 0) { json_object_put(report); return NULL; }
    json_integer(report, "work_ns", (end.tv_sec - start.tv_sec) * INT64_C(1000000000) + end.tv_nsec - start.tv_nsec);
    return report;
}
#endif
