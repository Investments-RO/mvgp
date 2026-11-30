#ifndef MGEN_GP_ECONOMICS_H
#define MGEN_GP_ECONOMICS_H

#include "mgen2.h"

#include <math.h>

enum { GP_ECONOMIC_ANCHORS = GP_SEARCH_SCALES * GP_SEARCH_SCALES,
       GP_ECONOMIC_PREFIX = 3072, GP_ECONOMIC_WARMUP = 1000 };
enum { GP_ECONOMIC_NET, GP_ECONOMIC_FEE, GP_ECONOMIC_MOVE, GP_ECONOMIC_MEASURES };
typedef struct { double bps[GP_ECONOMIC_MEASURES]; } GpProposalMeasures;

typedef struct {
    double period, level, memory;
    unsigned int mode, operators;
} GpRuleLocation;

typedef struct {
    GpRuleLocation entry, exit;
    GpProposalMeasures fills[2];
    unsigned int trades[2];
#ifdef MGEN4_CPU
    GpRandom origin;
#endif
} GpPairEvidence;

typedef struct {
    GpProposalMeasures mean[GP_BRANCHES][GP_ECONOMIC_ANCHORS][2];
    uint8_t count[GP_BRANCHES][GP_ECONOMIC_ANCHORS][2];
} GpProposalFeedback;

typedef struct {
    GpPairEvidence pairs[GP_BRANCHES][GP_ECONOMIC_ANCHORS];
    GpProposalFeedback feedback;
    double observed_hours;
    bool insufficient_history;
    const struct GpYearProposalCalibration *calendar;
} GpProposalEconomics;

static inline GpRuleLocation gp_rule_location(const GpRule *rule)
{
    GpRuleLocation location = {0};
    switch(rule->kind) {
        case GP_EMA:
            location.period = rule->first / 100.0;
            location.level = rule->second / 300.0;
            break;
        case GP_RSI:
            location.mode = rule->mode;
            location.period = rule->first / 50.0;
            location.level = rule->second / 70.0;
            break;
        case GP_CHANNEL: location.period = rule->first / 300.0; break;
        case GP_TIMED: location.period = rule->first / 200.0; break;
        case GP_FORMULA: {
            location.mode = rule->reverse;
            location.period = rule->first / 122.0;
            location.level = rule->second / 800.0;
            unsigned int count = 0;
            for(size_t i = 0; i < GP_TREE_SIZE; i++) {
                const GpNode node = rule->tree[i];
                if(node.op == GP_UNUSED || node.op > GP_MEAN) continue;
                location.operators |= 1u << node.op;
                if(node.op == GP_PRICE && node.operand < 4) location.operators |= 1u << (16 + node.operand);
                if(node.op == GP_LAG || node.op == GP_DELTA || node.op == GP_MEAN) {
                    location.memory += node.operand;
                    count++;
                }
            }
            if(count) location.memory /= 96.0 * count;
            break;
        }
    }
    return location;
}

static inline double gp_rule_distance(GpRuleLocation a, GpRuleLocation b)
{
    const unsigned int ops = a.operators | b.operators;
    const double shape = ops ? (double)__builtin_popcount(a.operators ^ b.operators) / __builtin_popcount(ops) : 0;
    const double period = a.period - b.period, level = a.level - b.level, memory = a.memory - b.memory;
    return period * period + level * level + memory * memory + shape * shape;
}

static inline double gp_pair_distance(const GpPairEvidence *pair, GpRuleLocation entry, GpRuleLocation exit)
{
    if(pair->entry.mode != entry.mode || pair->exit.mode != exit.mode) return INFINITY;
    return gp_rule_distance(entry, pair->entry) + gp_rule_distance(exit, pair->exit);
}

static _Thread_local GpPairEvidence *gp_calibrating_pair;
static _Thread_local double gp_calibrating_rate, gp_calibrating_unit_fee;
static _Thread_local bool gp_calibrating_organic;

static inline double gp_proposal_fill_fee_bps(double entry, double exit_price, double rate)
{
    if(!(entry > 0) || !(exit_price > 0) || !(rate >= 0 && rate < 1)) return NAN;
    return 10000.0 * rate * (1.0 + exit_price / entry);
}

static inline double gp_proposal_fill_move_bps(double entry, double exit_price)
{
    if(!(entry > 0) || !(exit_price > 0)) return NAN;
    return 10000.0 * fabs(exit_price - entry) / entry;
}

static inline double gp_proposal_fill_bps(int side, double entry, double exit_price, double rate, double per_unit)
{
    if((side != 1 && side != -1) || !(entry > 0) || !(exit_price > 0)) return NAN;
    return 10000.0 * (side * (exit_price - entry) - 2.0 * per_unit) / entry -
           gp_proposal_fill_fee_bps(entry, exit_price, rate);
}

static inline void gp_proposal_add_fill(const LabTrade *trade, bool count_trade)
{
    const unsigned int side = trade->side < 0;
    const double net = gp_proposal_fill_bps(trade->side, trade->entry_price, trade->exit_price,
                                            gp_calibrating_rate, gp_calibrating_unit_fee);
    if(!isfinite(net)) return;
    double *bps = gp_calibrating_pair->fills[side].bps;
    bps[GP_ECONOMIC_NET] += net;
    bps[GP_ECONOMIC_FEE] += gp_proposal_fill_fee_bps(trade->entry_price, trade->exit_price, gp_calibrating_rate);
    bps[GP_ECONOMIC_MOVE] += gp_proposal_fill_move_bps(trade->entry_price, trade->exit_price);
    if(count_trade) gp_calibrating_pair->trades[side]++;
}

static inline void gp_proposal_record_trade(const LabTrade *trade)
{
    gp_proposal_add_fill(trade, true);
}

static inline void gp_proposal_ignore_equity(const LabEquity *equity) { (void)equity; }
static inline bool gp_proposal_continue(void) { return !gp_stopping; }

static inline void gp_draw_proposal_anchor(GpRiskDomain domain, GpRandom *random, unsigned int branch, unsigned int anchor,
                                           GpGenome *genome)
{
    GpGenome donor;
    gp_generate_branch(domain, genome, random, branch, anchor / GP_SEARCH_SCALES);
    gp_generate_branch(domain, &donor, random, branch, anchor % GP_SEARCH_SCALES);
    genome->exit = donor.exit;
    genome->direction = 2;
    genome->filter = 0;
}

static inline bool gp_calibrate_proposal_anchors(GpPairEvidence pairs[GP_BRANCHES][GP_ECONOMIC_ANCHORS],
        const GpContract *contract, const LabBar *bars, size_t count, int64_t start, int64_t end,
        LabCachedMarket *cache, void (*trade)(const LabTrade *), bool *supported)
{
    GpRandom random = {UINT64_C(0xe29871475f1e30af)};
    gp_calibrating_rate = contract->commission_per_side;
    gp_calibrating_unit_fee = contract->risk.commission_per_unit;
    for(unsigned int branch = 0; branch < GP_BRANCHES; branch++) {
        for(unsigned int i = 0; i < GP_ECONOMIC_ANCHORS; i++) {
            if(gp_stopping) return false;
            GpPairEvidence *pair = &pairs[branch][i];
#ifdef MGEN4_CPU
            pair->origin = random;
#endif
            GpGenome genome;
            gp_draw_proposal_anchor(contract->risk_domain, &random, branch, i, &genome);
            pair->entry = gp_rule_location(&genome.entry);
            pair->exit = gp_rule_location(&genome.exit);
            unsigned int complexity;
            LabPlan *plan = gp_compile(&genome, &complexity);
            if(!plan) continue;
            lab_plan_set_commission_per_side(plan, contract->commission_per_side);
            LabRisk risk = gp_strategy_risk(contract, &genome);
            if(!(contract->drawdown_stages & GP_DD_DEVELOPMENT)) risk.max_drawdown_pct = 0;
            gp_calibrating_pair = pair;
            gp_calibrating_organic = true;
            const int result = lab_plan_run_cached(plan, bars, count, contract->execution_seconds, contract->signal_seconds, start, end, &risk, cache,
                LAB_USE_GP_CACHE | LAB_USE_CLOSE_SMOOTHERS | LAB_SCAN_OBSERVED_HOUR | LAB_FINISH_HALTED_SCORE,
                NULL, gp_proposal_ignore_equity, trade, gp_proposal_continue);
            gp_calibrating_pair = NULL;
            lab_plan_free(plan);
            if(result) return false;
            *supported |= pair->trades[0] || pair->trades[1];
        }
    }
    return true;
}

static inline bool gp_proposal_economics_init(GpProposalEconomics *economics, const GpContract *contract,
                                               const GpMarket *market)
{
    *economics = (GpProposalEconomics){0};
    if(contract->commission_per_side == 0) return false;
    if(!market || !market->cache || !isfinite(contract->commission_per_side) ||
       contract->commission_per_side < 0 || contract->commission_per_side >= 1) return false;
    const LabMarket *hourly = lab_cache_market(market->cache);
    const GpFold *fold = &contract->folds[0];
    const int64_t limit = fold->train_to < contract->holdout ? fold->train_to : contract->holdout;
    if(limit <= fold->train_from) return false;
    size_t first = 0;
    while(first < hourly->count && hourly->bars[first].time < fold->train_from) first++;
    size_t hours = 0;
    while(hours < GP_ECONOMIC_PREFIX && hours < hourly->count - first &&
          hourly->bars[first + hours].time <= limit - contract->signal_seconds) hours++;
    if(hours <= GP_ECONOMIC_WARMUP) {
        economics->insufficient_history = true;
        return false;
    }

    const int64_t start = hourly->bars[first + GP_ECONOMIC_WARMUP].time;
    const int64_t end = hourly->bars[first + hours - 1].time + contract->signal_seconds;
    const size_t offset = hourly->offsets[first];
    const size_t after = first + hours < hourly->count ? hourly->offsets[first + hours] : market->count;
    if(after <= offset || after > market->count || market->bars[after - 1].time >= end) return false;
    LabCachedMarket *prefix = lab_cache_acquire(market->bars + offset, after - offset, contract->signal_seconds,
        market->device, market->inode, offset * sizeof(LabBar));
    if(!prefix) return false;

    bool supported = false;
    const bool complete = gp_calibrate_proposal_anchors(economics->pairs, contract, market->bars + offset,
        after - offset, start, end, prefix, gp_proposal_record_trade, &supported);
    if(complete) economics->observed_hours = (end - start) / 3600.0;
    lab_cache_release(prefix);
    return complete && supported;
}

static inline void gp_proposal_observe(GpProposalEconomics *economics, const GpGenome *genome, int side,
                                       double net_bps_per_hour, double fee_bps_per_hour, double absolute_move_bps_per_hour)
{
    if(!economics->observed_hours || (side != 1 && side != -1) || !isfinite(net_bps_per_hour) ||
       !isfinite(fee_bps_per_hour) || fee_bps_per_hour < 0 ||
       !isfinite(absolute_move_bps_per_hour) || absolute_move_bps_per_hour < 0) return;
    const unsigned int branch = gp_genome_branch(genome);
    if(branch >= GP_BRANCHES) return;
    const GpRuleLocation entry = gp_rule_location(&genome->entry), exit = gp_rule_location(&genome->exit);
    size_t closest = GP_ECONOMIC_ANCHORS;
    double nearest = 1.0;
    for(size_t i = 0; i < GP_ECONOMIC_ANCHORS; i++) {
        GpPairEvidence *pair = &economics->pairs[branch][i];
        const double distance = gp_pair_distance(pair, entry, exit);
        if(distance <= nearest) {
            closest = i;
            nearest = distance;
        }
    }
    if(closest == GP_ECONOMIC_ANCHORS) return;
    const unsigned int direction = side < 0;
    uint8_t *count = &economics->feedback.count[branch][closest][direction];
    if(*count < 32) ++*count;
    double *mean = economics->feedback.mean[branch][closest][direction].bps;
    const double sample[] = {net_bps_per_hour, fee_bps_per_hour, absolute_move_bps_per_hour};
    for(size_t k = 0; k < GP_ECONOMIC_MEASURES; k++) mean[k] += (sample[k] - mean[k]) / *count;
}

static inline bool gp_proposal_estimate(const GpProposalEconomics *economics, const GpGenome *genome,
                                        GpProposalMeasures *estimate)
{
    if(!economics->observed_hours || genome->direction > 2) return false;
    const unsigned int branch = gp_genome_branch(genome);
    if(branch >= GP_BRANCHES) return false;
    const GpRuleLocation entry = gp_rule_location(&genome->entry), exit = gp_rule_location(&genome->exit);
    GpProposalMeasures weighted = {0};
    double weights = 0;
    const unsigned int first = genome->direction == 1, last = genome->direction != 0;
    for(size_t i = 0; i < GP_ECONOMIC_ANCHORS; i++) {
        const GpPairEvidence *pair = &economics->pairs[branch][i];
        const double distance = gp_pair_distance(pair, entry, exit);
        if(distance > 1.0) continue;
        GpProposalMeasures combined = {0};
        unsigned int side = first;
        for(; side <= last; side++) {
            const unsigned int prior = pair->trades[side] != 0;
            const unsigned int updates = economics->feedback.count[branch][i][side];
            if(!prior && !updates) break;
            for(size_t k = 0; k < GP_ECONOMIC_MEASURES; k++) {
                const double base = prior ? pair->fills[side].bps[k] / economics->observed_hours : 0;
                const double learned = economics->feedback.mean[branch][i][side].bps[k];
                combined.bps[k] += (base + updates * learned) / (prior + updates);
            }
        }
        if(side <= last) continue;
        const double weight = 1.0 / (0.01 + distance);
        for(size_t k = 0; k < GP_ECONOMIC_MEASURES; k++) weighted.bps[k] += weight * combined.bps[k];
        weights += weight;
    }
    if(!weights) return false;
    for(size_t k = 0; k < GP_ECONOMIC_MEASURES; k++) estimate->bps[k] = weighted.bps[k] / weights;
    return true;
}

static inline double gp_proposal_merit(const GpProposalEconomics *economics, const GpGenome *genome)
{
    GpProposalMeasures estimate;
    return gp_proposal_estimate(economics, genome, &estimate) ? estimate.bps[GP_ECONOMIC_NET] : NAN;
}

#endif
