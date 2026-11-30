#ifndef STRATEGY_LAB_H
#define STRATEGY_LAB_H

#include <stdbool.h>
#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum { LEDGER_UNITS_PER_DOLLAR = 100000000, LEDGER_UNITS_PER_CENT = 1000000 };
enum { LAB_MAX_CENTILOTS = 100000000 };

#ifdef __CUDACC__
#define LAB_MONEY_INLINE static __host__ __device__ inline
#else
#define LAB_MONEY_INLINE static inline
#endif

LAB_MONEY_INLINE bool lab_money_units(double amount, int64_t *units)
{
    const double scaled = amount * LEDGER_UNITS_PER_DOLLAR;
    if(!isfinite(scaled) || scaled < -0x1p63 || scaled >= 0x1p63) return false;
    *units = (int64_t)llround(scaled);
    return true;
}

static inline int lab_drawdown_compare_limit(uint64_t loss, int64_t peak, double limit)
{
    unsigned __int128 numerator = (unsigned __int128)loss * 100;
    const uint64_t denominator = (uint64_t)peak;
    if(limit == floor(limit)) {
        const unsigned __int128 cap = (unsigned __int128)(uint64_t)limit * denominator;
        return (numerator > cap) - (numerator < cap);
    }

    char decimal[32];
    for(int digits = 0; digits < 17; digits++) {
        snprintf(decimal, sizeof decimal, "%.*e", digits, limit);
        if(strtod(decimal, NULL) == limit) break;
    }
    char *end = decimal;
    uint64_t coefficient = 0;
    int fraction = 0;
    for(; *end != 'e'; end++) {
        if(*end >= '0' && *end <= '9') {
            coefficient = coefficient * 10 + (unsigned)(*end - '0');
            fraction++;
        }
    }
    const int scale = fraction - 1 - atoi(end + 1);
    if(scale <= 0) {
        for(int i = scale; i < 0; i++) coefficient *= 10;
        const unsigned __int128 cap = (unsigned __int128)coefficient * denominator;
        return (numerator > cap) - (numerator < cap);
    }
    const unsigned __int128 cap = (unsigned __int128)coefficient * denominator;
    for(int i = 0; i < scale; i++) {
        if(numerator > cap / 10) return 1;
        numerator *= 10;
    }
    return (numerator > cap) - (numerator < cap);
}

static inline double lab_drawdown_from_units(int64_t peak, int64_t equity, double limit)
{
    if(peak <= 0) return NAN;
    if(equity >= peak) return 0;
    const uint64_t loss = (uint64_t)peak - (uint64_t)equity;
    const double pct = (double)loss / (double)peak * 100;
    if(!(limit > 0 && limit <= 100) || fabs(pct - limit) > 8 * DBL_EPSILON * limit) return pct;
    const int side = lab_drawdown_compare_limit(loss, peak, limit);
    if(!side) return limit;
    if(side > 0 && pct <= limit) return nextafter(limit, INFINITY);
    if(side < 0 && pct >= limit) return nextafter(limit, 0);
    return pct;
}

typedef struct LabDrawdownWitness {
    int64_t peak_units, equity_units;
} LabDrawdownWitness;

LAB_MONEY_INLINE bool lab_drawdown_record(LabDrawdownWitness *maximum, int64_t peak, int64_t equity)
{
    if(peak <= 0 || equity > peak) return false;
    if(maximum->peak_units > 0) {
        const uint64_t loss = (uint64_t)peak - (uint64_t)equity;
        const uint64_t previous = (uint64_t)maximum->peak_units - (uint64_t)maximum->equity_units;
        const uint64_t old_peak = (uint64_t)maximum->peak_units, new_peak = (uint64_t)peak;
#ifdef __CUDA_ARCH__
        const uint64_t high = __umul64hi(loss, old_peak), old_high = __umul64hi(previous, new_peak);
        if(high < old_high || (high == old_high && loss * old_peak <= previous * new_peak)) return false;
#else
        if((unsigned __int128)loss * old_peak <= (unsigned __int128)previous * new_peak) return false;
#endif
    }
    maximum->peak_units = peak;
    maximum->equity_units = equity;
    return true;
}

static inline int64_t lab_money_cents(int64_t units)
{
    const int64_t remainder = units % LEDGER_UNITS_PER_CENT;
    return units / LEDGER_UNITS_PER_CENT
        + (remainder >= LEDGER_UNITS_PER_CENT / 2) - (remainder <= -LEDGER_UNITS_PER_CENT / 2);
}

LAB_MONEY_INLINE bool lab_money_add(int64_t *total, int64_t units)
{
    if((units > 0 && *total > INT64_MAX - units) || (units < 0 && *total < INT64_MIN - units)) return false;
    *total += units;
    return true;
}

#undef LAB_MONEY_INLINE

static inline double lab_usd_pnl(int side, long double entry_ticks, long double centilots, long double scale, double quote)
{
    return (double)(roundl(side * (roundl(quote * scale) - entry_ticks) * centilots / scale) / 100);
}

static inline double lab_fill_fee(double per_unit, double per_side, double price, double volume)
{
    double fee = per_unit * volume;
    if(per_side > 0) fee += price * volume * per_side;
    return fee;
}

typedef struct {
    int64_t time;
    double open, high, low, close;
    uint64_t tick_volume;
} LabBar;

static inline bool lab_minute_low_first(const LabBar *first, const LabBar *bar)
{
    bool opposite = false;
    while(bar > first && bar->close == bar->open) {
        bar--;
        opposite = !opposite;
    }
    return (bar->close >= bar->open) != opposite;
}

typedef struct {
    int side, entry_branch, bars_since_fill, last_close_reason;
    bool has_close_reason, last_stop, reentry_blocked, has_long, has_short;
    double entry_price, unrealized_profit;
} LabContext;

typedef struct {
    int side, branch;
    bool exit;
    double atr;
    int order_type;
    double order_level;
} LabSignal;

typedef struct {
    int digits, leverage, start_hour, end_hour, friday_close_hour;
    bool close_friday, usd_account;
    double deposit, max_lot, fixed_lot, risk_pct, spread_points, max_spread_points;
    double stop_points, target_points, stop_atr_multiple, target_r_multiple;
    double max_daily_loss_pct, max_drawdown_pct, commission_per_unit;
    double stress_spread_pct, stress_slippage_points;
    double fixed_lots_without_stop;
} LabRisk;

typedef struct {
    int64_t time;
    double equity, drawdown;
} LabEquity;

typedef struct {
    int64_t at;
    size_t open_positions;
    double balance, equity;
    bool observed;
} LabPreLiquidationMark;

typedef struct {
    int64_t entry_at, exit_at;
    double entry_price, exit_price, net;
    int reason, side;
    double volume, gross, entry_fee, exit_fee;
    double equity_at_entry, initial_stop, risk_budget, loss_at_initial_stop;
    const char *sizing_limit;
    double opening_exit_quote;
} LabTrade;

typedef struct {
    LabBar *bars;
    size_t *offsets, count;
} LabMarket;

typedef struct {
    const size_t *next_entry;
    const unsigned char *exit;
    int branch;
    bool same_bar_reentry;
} LabBreakout;

enum { LAB_MARKET_ORDER, LAB_LIMIT_ORDER, LAB_STOP_ORDER, LAB_MAX_POSITIONS = 8, LAB_MAX_EXTERNAL = 8 };

typedef struct {
    bool triggered;
    int64_t at;
    double drawdown_pct;
} LabDrawdownStop;

typedef struct {
    size_t max_positions, pending_expiry_bars;
    double trailing_stop_points;
    double commission_per_side;
    bool (*exit_signal)(int side, int branch);
    bool builder_execution, batch_observed_minutes, scan_observed_hour, finish_halted_score, omit_context_profit;
    const uint8_t *extrema_order;
    LabDrawdownStop *drawdown_stop;
} LabOrders;

enum { LAB_HIGH_THEN_LOW = 1, LAB_LOW_THEN_HIGH = 2 };

typedef struct LabCutoff {
    int64_t time;
    bool (*reject)(void);
    bool collapse_flat_equity;
    bool preserve_halted_bars;
    bool skip_observed_ranges;
    const struct LabCutoff *next;
} LabCutoff;

enum { LAB_EARLY_REJECTED = 4 };

typedef struct {
    void *context;
    void (*mark)(void *context, int64_t time, double equity);
    void (*finish)(void *context, double drawdown);
    bool allow_certified_ranges;
    void (*mark_minute)(void *context, int64_t time, double first, double second, double close);
    bool include_liquidation;
    void (*mark_money)(void *context, int64_t time, int64_t equity_units);
    const int64_t *initial_money;
} LabRunObserver;

int64_t lab_recorded_equity_units(void);
LabDrawdownWitness lab_recorded_drawdown(void);

typedef enum {
    LAB_SIZE_FILLED, LAB_SIZE_SIGNAL, LAB_SIZE_POSITION_CAPACITY, LAB_SIZE_SPREAD, LAB_SIZE_EQUITY,
    LAB_SIZE_STOP, LAB_SIZE_QUOTE, LAB_SIZE_TARGET, LAB_SIZE_VOLUME, LAB_SIZE_MARGIN, LAB_SIZE_RISK_BUDGET,
    LAB_SIZE_REASONS
} LabSizingDecision;

typedef struct {
    int64_t at;
    int side;
    LabSizingDecision decision;
    double entry, volume, margin_available, risk_budget, entry_fee;
    double initial_stop, loss_at_initial_stop;
    const char *sizing_limit;
} LabSizingResult;

typedef struct {
    const char *kind, *reason;
    int64_t at, order_at;
    uint64_t request;
    int side;
    double price, volume, stop, target, fee, gross, financing;
    double balance, equity, margin;
    double margin_delta, margin_required, risk_budget, loss_at_stop;
    const char *sizing_limit;
    bool day_halted, drawdown_halted;
} LabWitnessEvent;

typedef void (*LabWitnessSink)(const LabWitnessEvent *);
void lab_set_witness_sink(LabWitnessSink sink);
const char *lab_sizing_reason(LabSizingDecision decision);
void lab_set_sizing_observer(void (*observer)(const LabSizingResult *));
bool lab_replay_trade_at_equity(const LabTrade *trade, const LabRisk *risk, double commission_per_side,
                                double equity, double *net, double *volume);
const LabRunObserver *lab_set_run_observer(const LabRunObserver *observer);
LabPreLiquidationMark *lab_set_pre_liquidation_mark(LabPreLiquidationMark *mark);
size_t lab_graph_warmup(void);
void lab_graph_reset(void);
LabSignal lab_graph_observe(const LabBar *bars, size_t current, LabContext context);

int lab_run(const LabBar *source, size_t count, int source_period, int strategy_period,
            int64_t start, int64_t end, const LabRisk *risk,
            void (*equity)(const LabEquity *), void (*trade)(const LabTrade *), bool (*continue_run)(void));

bool lab_prepare_market(const LabBar *source, size_t count, int strategy_period, LabMarket *market);
size_t lab_market_capacity(const LabBar *source, size_t count, int period);
int lab_run_market(const LabBar *source, size_t count, int source_period, int strategy_period,
                   int64_t start, int64_t end, const LabRisk *risk, const LabMarket *market, const LabBreakout *breakout,
                   const LabOrders *orders,
                   void (*equity)(const LabEquity *), void (*trade)(const LabTrade *), bool (*continue_run)(void));
int lab_run_market_with_cutoff(const LabBar *source, size_t count, int source_period, int strategy_period,
                              int64_t start, int64_t end, const LabRisk *risk, const LabMarket *market,
                              const LabBreakout *breakout, const LabOrders *orders, const LabCutoff *cutoff,
                              void (*equity)(const LabEquity *), void (*trade)(const LabTrade *), bool (*continue_run)(void));

#endif
