#include "lab-monte-carlo.h"
#include "lab-monte-carlo-drawdown.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef MVGP_FINAL_BUILD
#include "mvgp-gpu.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>

enum { VERIFY_GPU_ROUNDS = 64, VERIFY_GPU_SCRATCH_BYTES = 16 * 1024 * 1024 };
static atomic_bool verify_gpu;
static atomic_flag verifying_gpu = ATOMIC_FLAG_INIT;
static uint64_t verified_sets;

void lab_monte_carlo_enable_gpu_verification(void)
{
    atomic_store_explicit(&verify_gpu, true, memory_order_relaxed);
}

static bool begin_gpu_verification(void)
{
    if(!atomic_load_explicit(&verify_gpu, memory_order_relaxed) ||
       atomic_flag_test_and_set_explicit(&verifying_gpu, memory_order_acquire)) return false;
    if(atomic_load_explicit(&verify_gpu, memory_order_relaxed)) return true;
    atomic_flag_clear_explicit(&verifying_gpu, memory_order_release);
    return false;
}

typedef enum { GPU_UNAVAILABLE, GPU_MATCHED, GPU_DIFFERENT } GpuVerification;

static GpuVerification compare_gpu_rounds(const int64_t *net, size_t count, int64_t deposit, const uint64_t *seeds,
                                         size_t rounds, size_t block_size, const LabDrawdownWitness *shuffle, const LabDrawdownWitness *blocks)
{
    LabDrawdownWitness gpu_shuffle[VERIFY_GPU_ROUNDS], gpu_blocks[VERIFY_GPU_ROUNDS];
    if(!mvgp_gpu_drawdown_rounds(net, count, deposit, seeds, rounds, shuffle != NULL, blocks != NULL, block_size,
                                 shuffle ? gpu_shuffle : NULL, blocks ? gpu_blocks : NULL)) return GPU_UNAVAILABLE;
    const size_t bytes = rounds * sizeof(LabDrawdownWitness);
    if((shuffle && memcmp(shuffle, gpu_shuffle, bytes)) || (blocks && memcmp(blocks, gpu_blocks, bytes))) {
        atomic_store_explicit(&verify_gpu, false, memory_order_relaxed);
        fprintf(stderr, "mvGP Monte Carlo GPU verification stopped after a drawdown difference\n");
        return GPU_DIFFERENT;
    }
    return GPU_MATCHED;
}
#endif

static int compare_double(const void *left, const void *right)
{
    const double a = *(const double *)left, b = *(const double *)right;
    return (a > b) - (a < b);
}

static double percentile(const double *sorted, int count, double quantile)
{
    const double index = (count - 1) * quantile;
    const int left = (int)floor(index), right = (int)ceil(index);
    return sorted[left] + (sorted[right] - sorted[left]) * (index - left);
}

const char *lab_monte_carlo_rejection_rule(const LabMonteCarlo *result, double max_dd)
{
    if (!lab_mc_drawdown_passes(result->shuffle_drawdown_p95_pct, max_dd)) return "monte_carlo.shuffle_drawdown_p95_pct";
    if (!lab_mc_drawdown_passes(result->block_bootstrap_drawdown_p95_pct, max_dd)) return "monte_carlo.block_bootstrap_drawdown_p95_pct";
    if (!(result->skipped_trade_profit_p05 > 0)) return "monte_carlo.skipped_trade_profit_p05";
    if (!(result->skipped_trade_cagr_p05_pct > 0)) return "monte_carlo.skipped_trade_cagr_p05_pct";
    if (!(result->skipped_trade_expectancy_p05 > 0)) return "monte_carlo.skipped_trade_expectancy_p05";
    return NULL;
}

static void quantile_ranks(int runs, long double q, long double confidence, int scenarios, int *lower, int *upper)
{
    *lower = 0;
    *upper = runs + 1;
    if(q == 0) { *upper = 1; return; }
    if(q == 1) { *lower = runs; return; }
    const long double tail = (1 - confidence) / (2 * scenarios);
    const long double log_q = logl(q), log_other = log1pl(-q);
    long double mass = runs * log_other, total = 0;
    for(int i = 0; i <= runs; ++i) {
        total += expl(mass);
        if(total > tail) { *lower = i; break; }
        if(i < runs) mass += logl((long double)(runs - i) / (i + 1)) + log_q - log_other;
    }
    mass = runs * log_q;
    total = 0;
    for(int i = runs; i >= 0; --i) {
        total += expl(mass);
        if(total > tail) { *upper = i + 1; break; }
        if(i > 0) mass += logl((long double)i / (runs - i + 1)) + log_other - log_q;
    }
}

static int above_limit(const double *sorted, int size, double limit)
{
    int first = 0, last = size;
    while(first < last) {
        const int middle = first + (last - first) / 2;
        if(lab_mc_drawdown_passes(sorted[middle], limit)) first = middle + 1;
        else last = middle;
    }
    return size - first;
}

static bool replay_trade(const LabDrawdownReplay *replay, LabTrialDrawdown *drawdown, size_t index)
{
    double net;
    int64_t units;
    const double equity = (double)drawdown->equity / LEDGER_UNITS_PER_DOLLAR;
    return replay->net_at_equity(replay->context, index, equity, &net) && lab_money_units(net, &units)
        && lab_mc_apply_profit(drawdown, units);
}

static bool simulate(const int64_t *net, size_t count, double deposit, int runs, double quantile, double confidence_pct,
                     uint64_t seed, bool use_shuffle, bool use_blocks, size_t requested_block, double limit,
                     const LabDrawdownReplay *replay, LabDrawdownPercentiles *drawdowns, double years, double skip_pct,
                     LabMonteCarlo *with_omissions, const double *omission_net, const LabSampling *sampling)
{
    const size_t columns = (size_t)use_shuffle + (size_t)use_blocks + (with_omissions ? 3 : 0);
    int64_t deposit_units;
    if (!columns || !net || !drawdowns || !count || count > SIZE_MAX / sizeof(*net)
        || (replay && (!replay->net_at_equity || sampling || with_omissions || count > SIZE_MAX / sizeof(size_t)))
        || !lab_money_units(deposit, &deposit_units) || deposit_units <= 0 || runs < 1 || (size_t)runs > SIZE_MAX / (columns * sizeof(double))
        || !isfinite(quantile) || quantile < 0 || quantile > 1 || !(confidence_pct > 0 && confidence_pct < 100))
        return false;

    void *sample = use_shuffle ? malloc(count * (replay ? sizeof(size_t) : sizeof(*net))) : NULL;
    double *statistics = malloc((size_t)runs * columns * sizeof(*statistics));
    if ((use_shuffle && !sample) || !statistics) {
        free(sample);
        free(statistics);
        return false;
    }

    const size_t block_size = requested_block ? (requested_block < count ? requested_block : count) :
                              count == 1 ? 1 : (size_t)fmax(2.0, round(sqrt((double)count)));
    const double omit_probability = skip_pct / 100;
    double *shuffle = statistics, *bootstrap = shuffle + (use_shuffle ? runs : 0);
    double *profit = bootstrap + (use_blocks ? runs : 0);
    double *cagr = with_omissions ? profit + runs : NULL;
    double *expectancy = with_omissions ? cagr + runs : NULL;
#ifdef MVGP_FINAL_BUILD
    const size_t scratch_rounds = use_shuffle ? (VERIFY_GPU_SCRATCH_BYTES / sizeof(*net)) / count : VERIFY_GPU_ROUNDS;
    const size_t batch_rounds = scratch_rounds < VERIFY_GPU_ROUNDS ? scratch_rounds : VERIFY_GPU_ROUNDS;
    const bool check_gpu = !replay && !sampling && !with_omissions && batch_rounds && begin_gpu_verification();
    GpuVerification verification = GPU_MATCHED;
    uint64_t round_seeds[VERIFY_GPU_ROUNDS];
    LabDrawdownWitness round_shuffle[VERIFY_GPU_ROUNDS], round_blocks[VERIFY_GPU_ROUNDS];
#endif
    bool valid = true;
    for (int round_index = 0; round_index < runs; ++round_index) {
        if (sampling && round_index % 100 == 0 && !sampling->proceed(sampling->context)) {
            valid = false;
            break;
        }
        LabTrialDrawdown shuffled = lab_mc_start(deposit_units);
        LabTrialDrawdown blocked = lab_mc_start(deposit_units);
#ifdef MVGP_FINAL_BUILD
        if(check_gpu && verification == GPU_MATCHED) round_seeds[(size_t)round_index % batch_rounds] = seed;
#endif
        if (use_shuffle) {
            if(replay) {
                size_t *order = sample;
                for(size_t item = 0; item < count; ++item) order[item] = item;
                for(size_t left = count; left > 1; --left) {
                    const size_t other = lab_mc_random_index(&seed, left);
                    const size_t value = order[left - 1];
                    order[left - 1] = order[other];
                    order[other] = value;
                }
                for(size_t item = 0; valid && item < count; ++item) valid = replay_trade(replay, &shuffled, order[item]);
            } else if (sampling) {
                int64_t *profits = memcpy(sample, net, count * sizeof(*net));
                for (size_t left = count; valid && left; --left) {
                    const size_t selected = sampling->index(sampling->context, left);
                    valid = lab_mc_apply_profit(&shuffled, profits[selected]);
                    profits[selected] = profits[left - 1];
                }
            } else {
                valid = lab_mc_shuffle(&shuffled, memcpy(sample, net, count * sizeof(*net)), count, &seed);
            }
        }
        for (size_t index = 0; valid && use_blocks && index < count;) {
            size_t offset = sampling ? sampling->index(sampling->context, count) : lab_mc_random_index(&seed, count);
            const size_t length = block_size < count - index ? block_size : count - index;
            if(replay) {
                for(size_t item = 0; valid && item < length; ++item) {
                    valid = replay_trade(replay, &blocked, offset);
                    if(++offset == count) offset = 0;
                }
            } else valid = lab_mc_apply_block(&blocked, net, count, offset, length);
            index += length;
        }

        if(!valid) break;
        if(use_shuffle) shuffle[round_index] = lab_drawdown_from_units(shuffled.maximum.peak_units, shuffled.maximum.equity_units, limit);
        if(use_blocks) bootstrap[round_index] = lab_drawdown_from_units(blocked.maximum.peak_units, blocked.maximum.equity_units, limit);
        if (!with_omissions) {
#ifdef MVGP_FINAL_BUILD
            if(check_gpu && verification == GPU_MATCHED) {
                const size_t completed = (size_t)round_index % batch_rounds + 1;
                round_shuffle[completed - 1] = shuffled.maximum;
                round_blocks[completed - 1] = blocked.maximum;
                if(completed == batch_rounds || round_index == runs - 1) {
                    verification = compare_gpu_rounds(net, count, deposit_units, round_seeds, completed, block_size,
                        use_shuffle ? round_shuffle : NULL, use_blocks ? round_blocks : NULL);
                }
            }
#endif
            seed += LAB_MC_RANDOM_STEP * (uint64_t)count;
            continue;
        }
        double retained_profit = 0;
        double correction = 0;
        size_t retained = 0;
        for (size_t index = 0; index < count; ++index) {
            const double draw = sampling ? sampling->uniform(sampling->context) : (double)(lab_mc_next_random(&seed) >> 11) * 0x1p-53;
            if (draw >= omit_probability) {
                const double value = omission_net[index], next = retained_profit + value;
                if (sampling)
                    correction += fabs(retained_profit) >= fabs(value) ? (retained_profit - next) + value : (value - next) + retained_profit;
                retained_profit = next;
                ++retained;
            }
        }
        const double mean_profit = retained_profit + correction;
        if (sampling && sampling->compensated_sum) retained_profit = mean_profit;
        profit[round_index] = retained_profit;
        const double final_equity = deposit + retained_profit;
        cagr[round_index] = final_equity > 0 ? (pow(final_equity / deposit, 1 / years) - 1) * 100 : -100;
        expectancy[round_index] = retained ? mean_profit / (double)retained : 0;
        if (!isfinite(final_equity) || !isfinite(cagr[round_index])) {
            valid = false;
            break;
        }
    }
#ifdef MVGP_FINAL_BUILD
    if(check_gpu) {
        if(valid && verification == GPU_MATCHED && (++verified_sets == 1 || verified_sets % 100 == 0))
            fprintf(stderr, "mvGP Monte Carlo GPU verification matched %" PRIu64 " drawdown sets\n", verified_sets);
        atomic_flag_clear_explicit(&verifying_gpu, memory_order_release);
    }
#endif
    free(sample);
    if (!valid) {
        free(statistics);
        return false;
    }

    for (size_t index = 0; index < columns; ++index)
        qsort(statistics + index * (size_t)runs, (size_t)runs, sizeof(*statistics), compare_double);
    int lower = 0, upper = runs + 1;
    if(!with_omissions) quantile_ranks(runs, quantile, (long double)confidence_pct / 100,
                                      (int)use_shuffle + (int)use_blocks, &lower, &upper);
    *drawdowns = (LabDrawdownPercentiles){
        .block_size = block_size,
        .shuffle_pct = use_shuffle ? percentile(shuffle, runs, quantile) : 0,
        .block_bootstrap_pct = use_blocks ? percentile(bootstrap, runs, quantile) : 0,
        .lower_rank = lower, .upper_rank = upper,
        .shuffle_low = use_shuffle && lower > 0 ? shuffle[lower - 1] : NAN,
        .shuffle_high = use_shuffle && upper <= runs ? shuffle[upper - 1] : NAN,
        .blocks_low = use_blocks && lower > 0 ? bootstrap[lower - 1] : NAN,
        .blocks_high = use_blocks && upper <= runs ? bootstrap[upper - 1] : NAN,
        .shuffle_above_limit = use_shuffle && isfinite(limit) ? above_limit(shuffle, runs, limit) : 0,
        .blocks_above_limit = use_blocks && isfinite(limit) ? above_limit(bootstrap, runs, limit) : 0,
    };
    if (with_omissions) {
        with_omissions->skipped_trade_profit_p05 = percentile(profit, runs, .05);
        with_omissions->skipped_trade_cagr_p05_pct = percentile(cagr, runs, .05);
        with_omissions->skipped_trade_expectancy_p05 = percentile(expectancy, runs, .05);
        for (size_t index = 0; index < 21; ++index)
            with_omissions->drawdown_distribution[index] = percentile(bootstrap, runs, (double)index / 20);
    }
    free(statistics);
    return true;
}

bool lab_monte_carlo_drawdowns(const int64_t *net, size_t count, double deposit, int runs,
                               double percentile_pct, double confidence_pct, uint64_t seed, bool shuffle, bool blocks, size_t block_size,
                               double limit_pct, const LabDrawdownReplay *replay,
                               LabDrawdownPercentiles *result)
{
    return simulate(net, count, deposit, runs, percentile_pct / 100, confidence_pct, seed, shuffle, blocks, block_size,
                    limit_pct, replay, result, 0, 0, NULL, NULL, NULL);
}

bool lab_monte_carlo_sampled(const double *net, size_t count, double deposit, double years,
                             int runs, double skip_pct, double max_dd, uint64_t seed,
                             const LabSampling *sampling, LabMonteCarlo *result)
{
    if (!result || !net || count < 2 || count > SIZE_MAX / sizeof(int64_t) || !isfinite(years) || years <= 0 || !isfinite(skip_pct) || skip_pct < 0 ||
        skip_pct > 100 || !isfinite(max_dd) || max_dd < 0) return false;
    int64_t *units = malloc(count * sizeof(*units));
    if(!units) return false;
    for(size_t i = 0; i < count; i++) {
        if(!lab_money_units(net[i], &units[i])) {
            free(units);
            return false;
        }
    }
    LabDrawdownPercentiles drawdowns;
    const bool simulated = simulate(units, count, deposit, runs, .95, 95, seed, true, true, 0, max_dd, NULL, &drawdowns,
                                    years, skip_pct, result, net, sampling);
    free(units);
    if(!simulated) return false;
    result->block_size = drawdowns.block_size;
    result->shuffle_drawdown_p95_pct = drawdowns.shuffle_pct;
    result->block_bootstrap_drawdown_p95_pct = drawdowns.block_bootstrap_pct;
    result->passed = !lab_monte_carlo_rejection_rule(result, max_dd);
    return true;
}

bool lab_monte_carlo(const double *net, size_t count, double deposit, double years,
                     int runs, double skip_pct, double max_dd, uint64_t seed, LabMonteCarlo *result)
{
    return lab_monte_carlo_sampled(net, count, deposit, years, runs, skip_pct, max_dd, seed, NULL, result);
}
