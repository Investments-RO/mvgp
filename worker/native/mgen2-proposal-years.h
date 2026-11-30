#ifndef MGEN2_PROPOSAL_YEARS_H
#define MGEN2_PROPOSAL_YEARS_H

#include "mgen-gp-economics.h"

#include <float.h>
#include <string.h>
#include <time.h>

typedef struct {
    int year, min_trades;
    size_t first_bar, decision_bars, organic_trades[2], hours;
    int64_t start, end;
    GpPairEvidence evidence[GP_BRANCHES][GP_ECONOMIC_ANCHORS];
} GpProposalYear;

static inline double gp_proposal_year_hours(const GpProposalYear *year)
{
    return (year->end - year->start) / 3600.0;
}

typedef struct GpYearProposalCalibration {
    size_t count;
    const LabMarket *hourly;
    const GpContract *contract;
    GpProposalYear years[GP_HISTORICAL_YEARS];
} GpYearProposalCalibration;

static inline size_t gp_year_hour_at(const LabMarket *hourly, int64_t at)
{
    size_t first = 0, last = hourly->count;
    while(first < last) {
        size_t mid = first + (last - first) / 2;
        if(hourly->bars[mid].time < at) first = mid + 1;
        else last = mid;
    }
    return first;
}

static inline void gp_year_mark(void *context, int64_t at, double equity)
{
    (void)context;
    (void)at;
    (void)equity;
}

static inline void gp_year_finish(void *context, double drawdown)
{
    (void)context;
    (void)drawdown;
    gp_calibrating_organic = false;
}

static inline void gp_year_trade(const LabTrade *trade)
{
    gp_proposal_add_fill(trade, gp_calibrating_organic);
}

static inline bool gp_year_anchor_supports(const GpYearProposalCalibration *calendar, unsigned int branch,
                                           size_t anchor, unsigned int first, unsigned int last)
{
    for(size_t i = 0; i < calendar->count; i++) {
        const unsigned int *trades = calendar->years[i].evidence[branch][anchor].trades;
        if(!trades[first] || !trades[last]) return false;
    }
    return true;
}

static inline bool gp_calibrate_proposal_year(GpProposalYear *year, const GpContract *contract,
                                             const GpMarket *market, const LabMarket *hourly, bool *supported)
{
    const size_t first = gp_year_hour_at(hourly, year->start);
    size_t after = first + year->decision_bars;
    after = after < hourly->count ? hourly->offsets[after] : market->count;
    const size_t offset = hourly->offsets[first - GP_ECONOMIC_WARMUP];
    if(after <= offset || after > market->count || market->bars[after - 1].time >= year->end) return false;
    LabCachedMarket *cache = lab_cache_acquire(market->bars + offset, after - offset, contract->signal_seconds,
        market->device, market->inode, offset * sizeof(LabBar));
    if(!cache) return false;
    const LabRunObserver observer = {.mark = gp_year_mark, .finish = gp_year_finish, .allow_certified_ranges = true};
    lab_set_run_observer(&observer);
    const bool complete = gp_calibrate_proposal_anchors(year->evidence, contract, market->bars + offset,
        after - offset, year->start, year->end, cache, gp_year_trade, supported);
    lab_set_run_observer(NULL);
    lab_cache_release(cache);
    return complete;
}

static inline bool gp_year_proposal_init_slots(GpProposalEconomics *economics, GpYearProposalCalibration *calendar,
                                              const GpContract *contract, const GpMarket *market, unsigned int slots)
{
    *economics = (GpProposalEconomics){0};
    *calendar = (GpYearProposalCalibration){0};
    if(!market || !market->cache || !(contract->commission_per_side > 0 && contract->commission_per_side < 1))
        return false;
    const LabMarket *hourly = lab_cache_market(market->cache);
    calendar->hourly = hourly;
    calendar->contract = contract;
    const size_t budget = GP_ECONOMIC_PREFIX - GP_ECONOMIC_WARMUP;
    for(int i = 0; i < contract->historical_count; i++) {
        const int year = contract->historical_years[i];
        struct tm next = {.tm_year = year + 1 - 1900, .tm_mday = 1};
        const int64_t end = timegm(&next);
        if(end <= contract->from || end > contract->holdout) continue;
        size_t pos = calendar->count++;
        while(pos && calendar->years[pos - 1].year > year) {
            calendar->years[pos].year = calendar->years[pos - 1].year;
            pos--;
        }
        calendar->years[pos].year = year;
        calendar->years[pos].min_trades = contract->historical_min_trades[i];
    }
    if(!calendar->count) return false;
    const size_t first_archive = gp_year_hour_at(hourly, contract->from);
    const size_t warmed = first_archive + GP_ECONOMIC_WARMUP;
    for(size_t i = 0; i < calendar->count; i++) {
        GpProposalYear *year = &calendar->years[i];
        struct tm january = {.tm_year = year->year - 1900, .tm_mday = 1};
        const int64_t begin = timegm(&january);
        january.tm_year++;
        const int64_t end = timegm(&january);
        size_t first = gp_year_hour_at(hourly, begin);
        if(first < warmed) first = warmed;
        const size_t last = gp_year_hour_at(hourly, end - contract->signal_seconds + 1);
        const size_t n = budget / calendar->count + (i < budget % calendar->count);
        if(last < first || last - first < n) {
            economics->insufficient_history = true;
            return false;
        }
        first += (last - first - n) * (2 * i + 1) / (2 * calendar->count);
        year->first_bar = first;
        year->decision_bars = n;
        year->start = hourly->bars[first].time;
        year->end = hourly->bars[first + n - 1].time + contract->signal_seconds;
        year->hours = (size_t)((year->end - year->start) / 3600);
    }
#ifdef MGEN4_CPU
    if(!slots) return false;
    bool completed[GP_HISTORICAL_YEARS], year_supported[GP_HISTORICAL_YEARS] = {false};
    const unsigned int threads = slots < calendar->count ? slots : (unsigned int)calendar->count;
    #pragma omp parallel for num_threads(threads) schedule(static) if(threads > 1)
    for(size_t i = 0; i < calendar->count; i++) {
        completed[i] = gp_calibrate_proposal_year(&calendar->years[i], contract, market, hourly, &year_supported[i]);
    }
#else
    (void)slots;
#endif
    bool supported = false;
    double hours = 0;
    for(size_t i = 0; i < calendar->count; i++) {
        GpProposalYear *year = &calendar->years[i];
#ifdef MGEN4_CPU
        if(!completed[i]) return false;
        supported |= year_supported[i];
#else
        if(!gp_calibrate_proposal_year(year, contract, market, hourly, &supported)) return false;
#endif
        hours += gp_proposal_year_hours(year);
        for(size_t branch = 0; branch < GP_BRANCHES; branch++) {
            for(size_t anchor = 0; anchor < GP_ECONOMIC_ANCHORS; anchor++) {
                const GpPairEvidence *sample = &year->evidence[branch][anchor];
                GpPairEvidence *total = &economics->pairs[branch][anchor];
                total->entry = sample->entry;
                total->exit = sample->exit;
                for(size_t side = 0; side < 2; side++) {
                    total->trades[side] += sample->trades[side];
                    year->organic_trades[side] += sample->trades[side];
                    for(size_t k = 0; k < GP_ECONOMIC_MEASURES; k++)
                        total->fills[side].bps[k] += sample->fills[side].bps[k];
                }
            }
        }
    }
    economics->observed_hours = hours;
    economics->calendar = calendar;
    if(!supported) return false;
#ifdef MGEN_LSTM_ANCHORED
    for(unsigned int branch = 0; branch < GP_BRANCHES; branch++) {
        for(size_t anchor = 0; anchor < GP_ECONOMIC_ANCHORS; anchor++) {
            if(gp_year_anchor_supports(calendar, branch, anchor, 0, 0) ||
               gp_year_anchor_supports(calendar, branch, anchor, 1, 1)) return true;
        }
    }
    return false;
#else
    return true;
#endif
}

#ifndef MGEN4_CPU
static inline bool gp_year_proposal_init(GpProposalEconomics *economics, GpYearProposalCalibration *calendar,
                                        const GpContract *contract, const GpMarket *market)
{
    return gp_year_proposal_init_slots(economics, calendar, contract, market, 1);
}
#endif

typedef struct { double weak, median; } GpYearRank;

static inline GpYearRank gp_order_years(double values[GP_HISTORICAL_YEARS], size_t count)
{
    for(size_t i = 1; i < count; i++) {
        const double value = values[i];
        size_t j = i;
        while(j && values[j - 1] > value) {
            values[j] = values[j - 1];
            j--;
        }
        values[j] = value;
    }
    const double median = (values[(count - 1) / 2] + values[count / 2]) * 0.5;
#ifdef MGEN_LSTM_ANCHORED
    return (GpYearRank){values[0], median};
#else
    return (GpYearRank){count > 1 ? (values[0] + values[1]) * 0.5 : values[0], median};
#endif
}

static inline bool gp_year_proposal_rank(const GpProposalEconomics *economics, const GpGenome *genome,
                                        GpYearRank *net_rank, GpYearRank *gross_rank)
{
    const GpYearProposalCalibration *calendar = economics->calendar;
    const unsigned int branch = gp_genome_branch(genome);
    if(!calendar || !calendar->count || genome->direction > 2 || branch >= GP_BRANCHES) return false;
    const GpRuleLocation entry = gp_rule_location(&genome->entry), exit = gp_rule_location(&genome->exit);
    const unsigned int first = genome->direction == 1, last = genome->direction != 0;
    double net[GP_HISTORICAL_YEARS] = {0}, gross[GP_HISTORICAL_YEARS] = {0};
    double weights = 0;
    for(size_t a = 0; a < GP_ECONOMIC_ANCHORS; a++) {
        const double distance = gp_pair_distance(&economics->pairs[branch][a], entry, exit);
        if(distance > 1.0) continue;
        if(!gp_year_anchor_supports(calendar, branch, a, first, last)) continue;
        const double w = 1.0 / (0.01 + distance);
        weights += w;
        for(size_t i = 0; i < calendar->count; i++) {
            const GpProposalYear *year = &calendar->years[i];
            const GpPairEvidence *pair = &year->evidence[branch][a];
            for(unsigned int side = first; side <= last; side++) {
                const double *bps = pair->fills[side].bps;
                const double hours = gp_proposal_year_hours(year);
                net[i] += w * bps[GP_ECONOMIC_NET] / hours;
                if(gross_rank) gross[i] += w * (bps[GP_ECONOMIC_NET] + bps[GP_ECONOMIC_FEE]) / hours;
            }
        }
    }
    if(!(weights > 0)) return false;
    for(size_t i = 0; i < calendar->count; i++) {
        net[i] /= weights;
        if(gross_rank) gross[i] /= weights;
    }
    *net_rank = gp_order_years(net, calendar->count);
    if(gross_rank) *gross_rank = gp_order_years(gross, calendar->count);
    return true;
}

#ifdef MGEN_LSTM_ANCHORED
static inline bool mgen4_economic_anchor(GpRiskDomain domain, const GpProposalEconomics *economics, unsigned int branch,
                                         unsigned int entry_scale, unsigned int exit_scale,
                                         unsigned int direction, GpGenome *out)
{
    const GpYearProposalCalibration *calendar = economics->calendar;
    if(!calendar || !calendar->count || branch >= GP_BRANCHES || entry_scale >= GP_SEARCH_SCALES ||
       exit_scale >= GP_SEARCH_SCALES || direction > 2) return false;
    const unsigned int anchor = entry_scale * GP_SEARCH_SCALES + exit_scale;
    if(!gp_year_anchor_supports(calendar, branch, anchor, direction == 1, direction != 0)) return false;
    GpRandom origin = calendar->years[0].evidence[branch][anchor].origin;
    gp_draw_proposal_anchor(domain, &origin, branch, anchor, out);
    out->direction = (uint16_t)direction;
    return true;
}

static inline bool mgen4_economic_rank(const GpProposalEconomics *economics, const GpGenome *genome,
                                       GpYearRank *out)
{
    return gp_year_proposal_rank(economics, genome, out, NULL) && isfinite(out->weak) && isfinite(out->median);
}
#endif

static inline int gp_year_order_bps(double first, double second)
{
    const double tolerance = 16 * DBL_EPSILON * fmax(1.0, fmax(fabs(first), fabs(second)));
    const double difference = second - first;
    return (difference > tolerance) - (difference < -tolerance);
}

static inline int gp_year_rank_order(GpYearRank a, GpYearRank b)
{
    const int weak = gp_year_order_bps(a.weak, b.weak);
    return weak ? weak : gp_year_order_bps(a.median, b.median);
}

static inline bool gp_year_proposal_compare(const GpProposalEconomics *economics, const GpGenome *base,
                                            const GpGenome *alternate, int *net_order, int *gross_order)
{
    GpYearRank base_net, base_gross, alt_net, alt_gross;
    if(!gp_year_proposal_rank(economics, base, &base_net, &base_gross) ||
       !gp_year_proposal_rank(economics, alternate, &alt_net, &alt_gross)) return false;
    *net_order = gp_year_rank_order(base_net, alt_net);
    *gross_order = gp_year_rank_order(base_gross, alt_gross);
    if(!*net_order || !*gross_order) {
        GpProposalMeasures a, b;
        if(gp_proposal_estimate(economics, base, &a) && gp_proposal_estimate(economics, alternate, &b)) {
            if(!*net_order) *net_order = gp_year_order_bps(a.bps[GP_ECONOMIC_NET], b.bps[GP_ECONOMIC_NET]);
            if(!*gross_order) *gross_order = gp_year_order_bps(a.bps[GP_ECONOMIC_NET] + a.bps[GP_ECONOMIC_FEE],
                                                               b.bps[GP_ECONOMIC_NET] + b.bps[GP_ECONOMIC_FEE]);
        }
    }
    return true;
}

typedef struct {
    unsigned int supported_years;
    double weakest_coverage, coverage_sum;
} GpEntryOpportunities;

static inline bool gp_entry_opportunities(const GpYearProposalCalibration *calendar, const GpGenome *genome,
                                          GpEntryOpportunities *rank)
{
    unsigned int complexity;
    LabPlan *plan = gp_compile(genome, &complexity);
    if(!plan) return false;
    *rank = (GpEntryOpportunities){.weakest_coverage = 1};
    const LabContext flat = {.entry_branch = -1, .bars_since_fill = -1};
    lab_plan_activate(plan);
    const size_t warmup = lab_graph_warmup();
    for(size_t i = 0; i < calendar->count && !gp_stopping; i++) {
        const GpProposalYear *year = &calendar->years[i];
        const size_t first = year->first_bar;
        const size_t previous = first < warmup + 2 ? first : warmup + 2;
        const LabBar *bars = calendar->hourly->bars + first - previous;
        unsigned int events = 0;
        lab_graph_reset();
        for(size_t j = previous > warmup ? previous - warmup : 1; j < previous + year->decision_bars; j++) {
            const LabSignal signal = lab_graph_observe(bars, j, flat);
            if(!signal.side || j < previous) continue;
            events++;
        }
        const double days_in_year = 365 + (year->year % 4 == 0 && (year->year % 100 != 0 || year->year % 400 == 0));
        const double fraction = (year->end - year->start) / (86400.0 * days_in_year);
        const double events_target = fraction * year->min_trades;
        const double coverage = events_target > 0 ? fmin(1, events / events_target) : 1;
        rank->supported_years += events != 0;
        rank->weakest_coverage = fmin(rank->weakest_coverage, coverage);
        rank->coverage_sum += coverage;
    }
    lab_plan_activate(NULL);
    lab_plan_free(plan);
    return !gp_stopping;
}

static inline bool gp_construct_exit_pair(const GpProposalEconomics *economics, GpGenome *base,
                                          const GpGenome *donor, GpGenome *sibling, bool *fee_decisive)
{
    if(!economics->calendar || !memcmp(&base->exit, &donor->exit, sizeof(base->exit))) return false;
    GpGenome other = *base;
    other.entry = donor->entry;
    other.direction = donor->direction;
    GpEntryOpportunities a, b;
    if(!gp_entry_opportunities(economics->calendar, base, &a) ||
       !gp_entry_opportunities(economics->calendar, &other, &b)) return false;
    if(!a.supported_years && !b.supported_years) return false;
    int selection = (b.supported_years > a.supported_years) - (a.supported_years > b.supported_years);
    if(!selection) selection = gp_year_order_bps(a.weakest_coverage, b.weakest_coverage);
    if(!selection) selection = gp_year_order_bps(a.coverage_sum, b.coverage_sum);
    if(!selection) {
        int gross;
        if(gp_year_proposal_compare(economics, base, &other, &selection, &gross))
            *fee_decisive = selection * gross < 0;
    }
    if(selection > 0) *base = other;
    *sibling = *base;
    sibling->exit = donor->exit;
    return true;
}

#endif
