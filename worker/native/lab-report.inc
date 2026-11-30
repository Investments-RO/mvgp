#include <inttypes.h>

enum { MINUTE_SECONDS = 60, HOUR_SECONDS = 3600, DAY_SECONDS = 86400 };
enum { KEEP_EQUITY = 1, KEEP_TRADES = 2, HASH_TRADES = 4, SUM_LEDGER = 8, KEEP_PRE_LIQUIDATION = 16, TRY_KEEP_TRADES = 32 };

static const uint64_t family_seed = UINT64_C(14695981039346656037);

static uint64_t family_word(uint64_t hash, uint64_t word)
{
    return (hash ^ word) * UINT64_C(1099511628211);
}

typedef struct {
    double initial, final, net, peak, max_drawdown;
    double drawdown_limit;
    int64_t peak_units, final_units;
    LabDrawdownWitness worst;
    bool monetary;
    size_t count;
} Measures;

typedef struct MvgpLedgerTrade {
    LabTrade execution;
    int64_t net_units;
} LedgerTrade;

typedef struct {
    Measures measures;
    LabPreLiquidationMark pre_liquidation;
    LabEquity *equity;
    LedgerTrade *trades;
    size_t equity_length, equity_capacity, trade_capacity;
    int64_t execution_at, net_units;
    uint64_t family;
    unsigned int flags;
    bool failed;
} Evaluation;

typedef struct {
    size_t trades;
    int64_t net;
} Activity;

static _Thread_local Evaluation *observed;

#ifndef LAB_REPORT_CUTOFF
#define LAB_REPORT_CUTOFF NULL
#endif

static bool extend(void **address, size_t *capacity, size_t size)
{
    if(*capacity > SIZE_MAX / (2 * size)) return false;
    size_t next = *capacity ? *capacity * 2 : 256;
    void *items = realloc(*address, next * size);
    if(!items) return false;
    *address = items;
    *capacity = next;
    return true;
}

static void equity_point(const LabEquity *point)
{
    Evaluation *result = observed;
    if(!isfinite(point->equity) || !isfinite(point->drawdown) || point->drawdown < 0) result->failed = true;
    if(result->failed) return;

    Measures *m = &result->measures;
    m->final_units = lab_recorded_equity_units();
    if(!result->equity_length) {
        m->initial = m->peak = point->equity;
        m->peak_units = m->final_units;
    }
    m->final = point->equity;
    if(point->equity > m->peak) m->peak = point->equity;
    if(m->monetary) {
        if(m->final_units > m->peak_units) m->peak_units = m->final_units;
        const LabDrawdownWitness within = lab_recorded_drawdown();
        const bool changed = lab_drawdown_record(&m->worst, within.peak_units, within.equity_units);
        if(lab_drawdown_record(&m->worst, m->peak_units, m->final_units) || changed)
            m->max_drawdown = lab_drawdown_from_units(m->worst.peak_units, m->worst.equity_units, m->drawdown_limit);
    } else {
        const double relative = m->peak > 0 ? (m->peak - point->equity) / m->peak * 100 : 0;
        m->max_drawdown = fmax(m->max_drawdown, fmax(relative, point->drawdown));
    }
    if(result->flags & KEEP_EQUITY) {
        if(result->equity_length == result->equity_capacity &&
            !extend((void **)&result->equity, &result->equity_capacity, sizeof(*point))) {
            result->failed = true;
            return;
        }
        result->equity[result->equity_length] = *point;
    }
    result->equity_length++;
}

static void closed_trade(const LabTrade *trade)
{
    Evaluation *result = observed;
    if(!isfinite(trade->entry_price) || !isfinite(trade->exit_price) || !isfinite(trade->net) ||
        trade->entry_at > trade->exit_at) result->failed = true;
    if(result->failed) return;
    Measures *m = &result->measures;
    if(result->flags & HASH_TRADES) {
#ifdef LAB_REPORT_HASH_CLOSE
        LAB_REPORT_HASH_CLOSE(trade);
#endif
        result->family = family_word(result->family, (uint64_t)trade->entry_at);
        result->family = family_word(result->family, (uint64_t)trade->exit_at);
        result->family = family_word(result->family, (uint64_t)trade->side);
    }
    if(result->flags & (KEEP_TRADES | TRY_KEEP_TRADES)) {
        int64_t units;
        if(!isfinite(trade->volume) || trade->volume <= 0 || !isfinite(trade->gross) ||
           !isfinite(trade->entry_fee) || trade->entry_fee < 0 || !isfinite(trade->exit_fee) || trade->exit_fee < 0 ||
           !lab_money_units(trade->net, &units) || (m->count == result->trade_capacity &&
            !extend((void **)&result->trades, &result->trade_capacity, sizeof(*result->trades)))) {
            if(result->flags & KEEP_TRADES) {
                result->failed = true;
                return;
            }
            result->flags &= ~TRY_KEEP_TRADES;
        } else result->trades[m->count] = (LedgerTrade){.execution = *trade, .net_units = units};
    }
    if(result->flags & SUM_LEDGER) {
        int64_t units;
        if(!lab_money_units(trade->net, &units) || !lab_money_add(&result->net_units, units)) {
            result->failed = true;
            return;
        }
    }
    m->net += trade->net;
    m->count++;
}

static bool continue_evaluation(void)
{
    return !observed->failed;
}

static void dispose(Evaluation *result)
{
    free(result->equity);
    free(result->trades);
    *result = (Evaluation){0};
}

static bool evaluate_cached(const GpMarket *market, LabPlan *plan, const GpWindow *window,
                     LabRisk risk, unsigned int flags, unsigned optimizations, bool (*proceed)(void), Evaluation *result)
{
    /* LabPlan and simulation callbacks belong to the current worker thread. */
    *result = (Evaluation){ .flags = flags, .family = family_seed,
        .measures = {.drawdown_limit = risk.max_drawdown_pct, .monetary = risk.usd_account} };
    if(!window->count) return false;
    result->execution_at = window->first_tick;
    const LabBar *bars = market->bars + window->offset;
    LabCachedMarket *shared = lab_cache_acquire(bars, window->count, market->signal_seconds,
        market->device, market->inode, window->offset * sizeof(*bars));
    if(!shared) return false;
    observed = result;
    int status = lab_plan_run_cached(plan, bars, window->count, market->execution_seconds, market->signal_seconds,
        window->start, window->end, &risk, shared, optimizations, LAB_REPORT_CUTOFF, equity_point, closed_trade, proceed);
    observed = NULL;
    lab_cache_release(shared);
    if(status || result->failed || result->equity_length < 2 || result->measures.initial <= 0) {
        dispose(result);
        return false;
    }
    if(flags & KEEP_EQUITY) result->equity[0].time = result->execution_at;
    return true;
}

static double return_pct(const Measures *m)
{
    return (m->final / m->initial - 1) * 100;
}

static void json_number(json_object *target, const char *key, double value)
{
    json_object_object_add(target, key, json_object_new_double(value));
}

static void json_integer(json_object *target, const char *key, int64_t value)
{
    json_object_object_add(target, key, json_object_new_int64(value));
}

static void json_text(json_object *target, const char *key, const char *value)
{
    json_object_object_add(target, key, json_object_new_string(value));
}

static void json_time(json_object *target, const char *key, int64_t time, bool date)
{
    char buffer[32];
    if(gp_format_time(time, date, buffer)) json_text(target, key, buffer);
}

static json_object *metric_json(const Measures *m, int64_t from, int64_t to)
{
    json_object *output = json_object_new_object();
    json_text(output, "engine", "C");
    json_time(output, "from", from, false);
    json_time(output, "to", to, false);
    json_number(output, "initial_equity", m->initial);
    json_number(output, "final_equity", m->final);
    json_number(output, "net_profit", m->net);
    json_number(output, "return_pct", return_pct(m));
    json_number(output, "max_drawdown_pct", m->max_drawdown);
    json_integer(output, "trades", (int64_t)m->count);
    return output;
}

static json_object *ledger_json(const Evaluation *evaluation)
{
    json_object *output = json_object_new_array_ext((int)evaluation->measures.count);
    for(size_t i = 0; i < evaluation->measures.count; i++) {
        const LedgerTrade *item = &evaluation->trades[i];
        const LabTrade *trade = &item->execution;
        json_object *row = json_object_new_object();
        json_time(row, "entry_at", trade->entry_at, false);
        json_time(row, "exit_at", trade->exit_at, false);
        json_number(row, "entry_price", trade->entry_price);
        json_number(row, "exit_price", trade->exit_price);
        json_text(row, "side", trade->side > 0 ? "long" : "short");
        json_integer(row, "exit_reason", trade->reason);
        json_number(row, "volume", trade->volume);
        json_number(row, "gross", trade->gross);
        json_number(row, "entry_fee", trade->entry_fee);
        json_number(row, "exit_fee", trade->exit_fee);
        json_number(row, "financing", 0);
        json_number(row, "equity_at_entry", trade->equity_at_entry);
        if(trade->sizing_limit) json_text(row, "sizing_limit", trade->sizing_limit);
        if(trade->initial_stop > 0) {
            json_number(row, "initial_stop", trade->initial_stop);
            json_number(row, "risk_budget", trade->risk_budget);
            json_number(row, "loss_at_initial_stop", trade->loss_at_initial_stop);
        }
        char net[64];
        const uint64_t units = item->net_units < 0 ? 0 - (uint64_t)item->net_units : (uint64_t)item->net_units;
        snprintf(net, sizeof(net), "%s%" PRIu64 ".%08" PRIu64, item->net_units < 0 ? "-" : "",
                 units / LEDGER_UNITS_PER_DOLLAR, units % LEDGER_UNITS_PER_DOLLAR);
        json_object_object_add(row, "net", json_object_new_double_s((double)item->net_units / LEDGER_UNITS_PER_DOLLAR, net));
        json_object_array_add(output, row);
    }
    return output;
}

static void equity_json_point(json_object *array, const LabEquity *point)
{
    json_object *row = json_object_new_object();
    json_time(row, "time", point->time, false);
    json_number(row, "equity", point->equity);
    json_object_array_add(array, row);
}

static json_object *equity_json(const Evaluation *result)
{
    enum { MAX_POINTS = 1200, BUCKETS = (MAX_POINTS - 2) / 2 };
    json_object *output = json_object_new_object(), *points = json_object_new_array_ext(MAX_POINTS);
    json_text(output, "currency", "USD");
    json_text(output, "stage", "full_history");
    json_object_object_add(output, "points", points);
    const size_t count = result->equity_length;
    if(count <= MAX_POINTS) {
        for(size_t i = 0; i < count; i++) equity_json_point(points, &result->equity[i]);
    } else {
        equity_json_point(points, &result->equity[0]);
        for(size_t bucket = 0; bucket < BUCKETS; bucket++) {
            size_t left = 1 + bucket * (count - 2) / BUCKETS;
            size_t right = 1 + (bucket + 1) * (count - 2) / BUCKETS, high = left, low = left;
            for(size_t i = left + 1; i < right; i++) {
                if(result->equity[i].equity < result->equity[low].equity) low = i;
                if(result->equity[i].equity > result->equity[high].equity) high = i;
            }
            equity_json_point(points, &result->equity[low < high ? low : high]);
            if(low != high) equity_json_point(points, &result->equity[low < high ? high : low]);
        }
        equity_json_point(points, &result->equity[count - 1]);
    }
    return output;
}

typedef struct {
    json_object *list;
    bool failed;
} FinalRulePasses;

static void record_rule_pass(FinalRulePasses *passes, const char *rule)
{
    json_object *name = json_object_new_string(rule);
    if(!name || json_object_array_add(passes->list, name) != 0) {
        json_object_put(name);
        passes->failed = true;
    }
}

static bool rule_blocks(FinalRulePasses *passes, const char *rule, bool blocked, const char **rejection_rule)
{
    if(blocked) *rejection_rule = rule;
    else record_rule_pass(passes, rule);
    return blocked;
}

static json_object *quantile_bound(double value)
{
    return isfinite(value) ? json_object_new_double(value) : NULL;
}

typedef struct {
    const LedgerTrade *ledger;
    const LabRisk *risk;
    double commission_per_side;
} MonteCarloLedger;

static bool resampled_trade_net(const void *context, size_t index, double equity, double *net)
{
    const MonteCarloLedger *source = context;
    return lab_replay_trade_at_equity(&source->ledger[index].execution, source->risk,
                                     source->commission_per_side, equity, net, NULL);
}

static void monte_carlo_measures(json_object *output, const GpContract *contract, const LabDrawdownPercentiles *result,
                                  bool shuffle, bool blocks, bool diagnostic)
{
    const double limit = contract->risk.max_drawdown_pct;
    json_object *precision = json_object_new_object();
    json_object_object_add(output, "conditional_precision", precision);
    json_text(precision, "method", "binomial_order_statistics_bonferroni");
    json_number(precision, "joint_confidence", contract->mc_confidence_pct / 100);
    json_object_object_add(precision, "lower_rank", result->lower_rank ? json_object_new_int(result->lower_rank) : NULL);
    json_object_object_add(precision, "upper_rank", result->upper_rank <= contract->mc_runs ? json_object_new_int(result->upper_rank) : NULL);
    double block_decision = NAN;
    json_text(precision, "shuffle_status", shuffle ? lab_mc_quantile_status(result->shuffle_low, result->shuffle_high, limit) : "disabled");
    json_text(precision, "blocks_status", blocks ? lab_mc_block_status(result->blocks_low, result->blocks_high, limit,
              contract->mc_block_interval_midpoint, &block_decision) : "disabled");
    if(shuffle) {
        json_number(output, "shuffle_drawdown_pct", result->shuffle_pct);
        json_object_object_add(precision, "shuffle_lower", quantile_bound(result->shuffle_low));
        json_object_object_add(precision, "shuffle_upper", quantile_bound(result->shuffle_high));
    }
    if(blocks) {
        json_number(output, "block_bootstrap_drawdown_pct", result->block_bootstrap_pct);
        json_object_object_add(precision, "blocks_lower", quantile_bound(result->blocks_low));
        json_object_object_add(precision, "blocks_upper", quantile_bound(result->blocks_high));
        if(contract->mc_block_interval_midpoint) {
            json_text(precision, "blocks_decision_method", LAB_MC_INTERVAL_MIDPOINT);
            if(isfinite(block_decision)) json_number(precision, "blocks_decision_pct", block_decision);
        }
    }
    if(diagnostic) {
        json_number(output, "drawdown_limit_pct", limit);
        if(shuffle) json_integer(output, "shuffle_above_limit", result->shuffle_above_limit);
        if(blocks) json_integer(output, "blocks_above_limit", result->blocks_above_limit);
    }
}

static int64_t *monte_carlo_input(const GpContract *contract, const LedgerTrade *ledger, size_t count,
                                 const LabRisk *replay_risk, bool diagnostic, char sha[65], char seed_text[17])
{
    if(!count || count > SIZE_MAX / sizeof(int64_t)) return NULL;
    unsigned char *encoded = malloc(count * sizeof(int64_t));
    int64_t *net = malloc(count * sizeof(*net));
    if(!encoded || !net) {
        free(encoded);
        free(net);
        return NULL;
    }
    for(size_t i = 0; i < count; i++) {
        if(replay_risk && diagnostic) {
            const LabTrade *trade = &ledger[i].execution;
            double profit, volume;
            int64_t profit_units;
            if(!lab_replay_trade_at_equity(trade, replay_risk, contract->commission_per_side, trade->equity_at_entry,
                                           &profit, &volume) || volume != trade->volume ||
               !lab_money_units(profit, &profit_units) || profit_units != ledger[i].net_units) {
                free(encoded);
                free(net);
                return NULL;
            }
        }
        uint64_t value = (uint64_t)ledger[i].net_units;
        for(size_t b = 0; b < sizeof(value); b++) {
            encoded[i * sizeof(value) + b] = (unsigned char)(value & 255);
            value >>= 8;
        }
        net[i] = ledger[i].net_units;
    }
    gp_sha256(encoded, count * sizeof(int64_t), sha);
    free(encoded);
    memcpy(seed_text, sha, 16);
    seed_text[16] = '\0';
    return net;
}

static json_object *monte_carlo_json(const GpContract *contract, const LedgerTrade *ledger, size_t count,
                                     const LabRisk *replay_risk, bool diagnostic,
                                     FinalRulePasses *passes, const char **rejection_rule)
{
    char sha[65], seed_text[17];
    int64_t *net = monte_carlo_input(contract, ledger, count, replay_risk, diagnostic, sha, seed_text);
    if(!net) return NULL;
    const uint64_t seed = strtoull(seed_text, NULL, 16);
    LabDrawdownPercentiles result = {0};
    const bool shuffle = contract->drawdown_stages & GP_DD_MONTE_CARLO_SHUFFLE;
    const bool blocks = contract->drawdown_stages & GP_DD_MONTE_CARLO_BLOCKS;
    const MonteCarloLedger source = {ledger, replay_risk, contract->commission_per_side};
    const LabDrawdownReplay resize = {&source, resampled_trade_net};
    const LabDrawdownReplay *replay = replay_risk ? &resize : NULL;
    const double limit = contract->risk.max_drawdown_pct;
    const bool simulated = lab_monte_carlo_drawdowns(net, count, contract->risk.deposit, contract->mc_runs,
                                  contract->mc_drawdown_percentile, contract->mc_confidence_pct, seed, shuffle, blocks,
                                  contract->mc_block_size, limit, replay, &result);
    if(!simulated) { free(net); return NULL; }
    const char *shuffle_status = shuffle ? lab_mc_quantile_status(result.shuffle_low, result.shuffle_high, limit) : "disabled";
    const char *block_status = blocks ? lab_mc_block_status(result.blocks_low, result.blocks_high, limit,
        contract->mc_block_interval_midpoint, NULL) : "disabled";
    if(shuffle && strcmp(shuffle_status, "precision_inconclusive"))
        rule_blocks(passes, "monte_carlo.shuffle_drawdown", !strcmp(shuffle_status, "blocked"), rejection_rule);
    if(blocks && !*rejection_rule && strcmp(block_status, "precision_inconclusive"))
        rule_blocks(passes, "monte_carlo.block_bootstrap_drawdown", !strcmp(block_status, "blocked"), rejection_rule);
    const bool uncertain = !*rejection_rule && (!strcmp(shuffle_status, "precision_inconclusive") || !strcmp(block_status, "precision_inconclusive"));
    json_object *output = json_object_new_object();
    if(!output) { free(net); return NULL; }
    if(replay && diagnostic) {
        LabDrawdownPercentiles fixed;
        if(!lab_monte_carlo_drawdowns(net, count, contract->risk.deposit, contract->mc_runs,
                contract->mc_drawdown_percentile, contract->mc_confidence_pct, seed, shuffle, blocks, result.block_size, limit, NULL, &fixed)) {
            free(net); json_object_put(output); return NULL;
        }
        json_object *reference = json_object_new_object();
        monte_carlo_measures(reference, contract, &fixed, shuffle, blocks, true);
        json_object_object_add(output, "fixed_amount_reference", reference);
    }
    if(blocks && diagnostic) {
        json_object *sensitivity = json_object_new_array();
        json_object_object_add(output, "block_sensitivity", sensitivity);
        size_t lengths[] = {result.block_size > 1 ? result.block_size / 2 : 1, result.block_size,
                             result.block_size <= count / 2 ? result.block_size * 2 : count};
        for(size_t i = 0; i < 3; ++i) {
            if(i && lengths[i] == lengths[i - 1]) continue;
            LabDrawdownPercentiles alternative = result;
            if(lengths[i] != result.block_size && !lab_monte_carlo_drawdowns(net, count, contract->risk.deposit, contract->mc_runs,
                    contract->mc_drawdown_percentile, contract->mc_confidence_pct, seed, shuffle, true, lengths[i], limit, replay, &alternative)) {
                free(net); json_object_put(output); return NULL;
            }
            json_object *row = json_object_new_object();
            json_integer(row, "block_size", (int64_t)lengths[i]);
            json_number(row, "drawdown_pct", alternative.block_bootstrap_pct);
            double decision = NAN;
            json_text(row, "status", lab_mc_block_status(alternative.blocks_low, alternative.blocks_high, limit,
                      contract->mc_block_interval_midpoint, &decision));
            if(isfinite(decision)) json_number(row, "decision_pct", decision);
            json_object_object_add(row, "lower", quantile_bound(alternative.blocks_low));
            json_object_object_add(row, "upper", quantile_bound(alternative.blocks_high));
            json_object_array_add(sensitivity, row);
        }
    }
    free(net);
    monte_carlo_measures(output, contract, &result, shuffle, blocks, diagnostic);
    json_text(output, "status", *rejection_rule ? "blocked" : uncertain ? "precision_inconclusive" : "passed");
    json_object_object_add(output, "passed", uncertain ? NULL : json_object_new_boolean(!*rejection_rule));
    json_integer(output, "runs", contract->mc_runs);
    json_text(output, "resampled_quantity", replay ? "closed_trades_resized_at_path_equity" : "closed_trade_net_usd");
    json_integer(output, "source_trades", (int64_t)count);
    json_text(output, "resampling_source", contract->walk_forward ? "walk_forward_oos_development" : "full_history_before_holdout");
    if(blocks) json_integer(output, "block_size", (int64_t)result.block_size);
    json_text(output, "seed", seed_text);
    json_text(output, "source_sha256", sha);
    json_text(output, "source_encoding", "signed-i64le-1e-8-usd");
    json_text(output, "rng", "splitmix64");
    json_text(output, "quantile_method", "linear_interpolation");
    json_number(output, "drawdown_percentile", contract->mc_drawdown_percentile);
    return output;
}

