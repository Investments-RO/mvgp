#ifndef LAB_MONTE_CARLO_H
#define LAB_MONTE_CARLO_H

#include "lab.h"

static inline bool lab_mc_drawdown_passes(double actual, double limit)
{
    return actual <= limit;
}

static inline bool lab_mc_drawdown_blocks(double actual, double limit)
{
    return actual > limit;
}

#define LAB_MC_INTERVAL_MIDPOINT "interval_midpoint"

static inline const char *lab_mc_quantile_status(double low, double high, double limit)
{
    if(isfinite(low) && lab_mc_drawdown_blocks(low, limit)) return "blocked";
    if(isfinite(high) && lab_mc_drawdown_passes(high, limit)) return "passed";
    return "precision_inconclusive";
}

static inline const char *lab_mc_block_status(double low, double high, double limit, bool midpoint, double *decision_pct)
{
    if(decision_pct) *decision_pct = NAN;
    if(!midpoint) return lab_mc_quantile_status(low, high, limit);
    if(!isfinite(low) || !isfinite(high) || low < 0 || high < low) return "precision_inconclusive";
    const double value = low / 2 + high / 2;
    if(decision_pct) *decision_pct = value;
    if(lab_mc_drawdown_passes(value, limit)) return "passed";
    if(lab_mc_drawdown_blocks(value, limit)) return "blocked";
    return "precision_inconclusive";
}

typedef struct {
    bool passed;
    size_t block_size;
    double shuffle_drawdown_p95_pct;
    double block_bootstrap_drawdown_p95_pct;
    double skipped_trade_profit_p05;
    double skipped_trade_cagr_p05_pct;
    double skipped_trade_expectancy_p05;
    double drawdown_distribution[21];
} LabMonteCarlo;

typedef struct {
    size_t block_size;
    double shuffle_pct;
    double block_bootstrap_pct;
    double shuffle_low, shuffle_high, blocks_low, blocks_high;
    int lower_rank, upper_rank;
    int shuffle_above_limit, blocks_above_limit;
} LabDrawdownPercentiles;

typedef struct {
    const void *context;
    bool (*net_at_equity)(const void *context, size_t index, double equity, double *net);
} LabDrawdownReplay;

bool lab_monte_carlo_drawdowns(const int64_t *net, size_t count, double deposit, int runs,
                               double percentile_pct, double confidence_pct, uint64_t seed, bool shuffle, bool blocks, size_t block_size,
                               double limit_pct, const LabDrawdownReplay *replay,
                               LabDrawdownPercentiles *result);

#ifdef MVGP_FINAL_BUILD
void lab_monte_carlo_enable_gpu_verification(void);
#endif

const char *lab_monte_carlo_rejection_rule(const LabMonteCarlo *result, double max_dd);

typedef struct {
    void *context;
    size_t (*index)(void *, size_t);
    double (*uniform)(void *);
    bool (*proceed)(void *);
    bool compensated_sum;
} LabSampling;

bool lab_monte_carlo_sampled(const double *net, size_t count, double deposit, double years,
                             int runs, double skip_pct, double max_dd, uint64_t seed,
                             const LabSampling *sampling, LabMonteCarlo *result);

bool lab_monte_carlo(const double *net, size_t count, double deposit, double years,
                    int runs, double skip_pct, double max_dd, uint64_t seed,
                    LabMonteCarlo *result);

#endif
