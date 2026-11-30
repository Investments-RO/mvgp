#define _POSIX_C_SOURCE 200809L
#include "lab.h"
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <time.h>
#ifdef LAB_REPLAY
#include "replay.h"
#endif
#ifdef LAB_PAPER_TRADING_EXECUTOR
#include "paper-engine.h"
#endif

enum { MINUTE = 60, HOUR = 3600, DAY = 86400, WEEK = 604800, MONTH = 2592000 };
enum { EXPERT_EXIT = 3, STOP_EXIT = 4, TARGET_EXIT = 5 };
enum { MAX_DECITICKS = 10000000 };

typedef struct {
    int side, branch;
#ifdef LAB_REPLAY
    uint64_t replay_id;
#endif
    size_t entry_bar;
    int64_t entry_at, order_at;
    uint64_t witness_request;
    double entry, stop, target, volume, entry_fee;
    double entry_equity, initial_stop, risk_budget, loss_at_initial_stop, opening_exit_quote;
    const char *sizing_limit;
    double lower_bid, upper_bid;
    double observed_low, observed_high;
    long double entry_ticks, centilots;
    int32_t entry_deciticks, signed_centilots;
} Position;

typedef struct {
    LabSignal signal;
    size_t placement;
    int64_t order_at;
    uint64_t witness_request;
} Pending;

typedef struct {
    int64_t bar;
    int reason;
    bool stop_event;
} CloseEvent;

typedef struct {
    const LabRisk *risk;
    const LabOrders *orders;
    const LabRunObserver *observer;
    void (*trade)(const LabTrade *);
    Position positions[LAB_MAX_POSITIONS];
    Pending pending[LAB_MAX_POSITIONS];
    size_t open_count, pending_count;
    uint64_t next_witness_request;
#ifdef LAB_REPLAY
    uint64_t next_replay_id;
#endif
    double point, price_scale, spread, fee_per_unit;
    double balance, day_equity, peak, report_peak, drawdown, raw_drawdown;
    int64_t cash_units, peak_units, trough_units;
    LabDrawdownWitness worst;
    bool money_failed;
    double peak_trough, drawdown_floor, day_floor, floor, drawdown_factor, day_factor;
    bool day_halted, drawdown_halted, opening_r_target, daily_range, single_fixed;
    CloseEvent last_close;
} Account;

#ifdef LAB_PAPER_TRADING_EXECUTOR
struct LabPaperEngine {
    Account account;
    size_t next, market_base, length;
    int64_t start, last_source, last_day, last_time;
    double last_bid;
};

size_t lab_paper_engine_size(void)
{
    return sizeof(LabPaperEngine);
}
#endif

static _Thread_local const LabRunObserver *run_observer;
static _Thread_local LabPreLiquidationMark *pre_liquidation_mark;
static _Thread_local int64_t recorded_equity_units;
static _Thread_local LabDrawdownWitness recorded_drawdown;

int64_t lab_recorded_equity_units(void)
{
    return recorded_equity_units;
}

LabDrawdownWitness lab_recorded_drawdown(void)
{
    return recorded_drawdown;
}

static _Thread_local void (*sizing_observer)(const LabSizingResult *);

const char *lab_sizing_reason(LabSizingDecision decision)
{
    static const char *const reasons[LAB_SIZE_REASONS] = {
        "filled", "invalid_signal", "position_capacity", "spread", "equity", "stop", "quote",
        "target", "volume_grid", "initial_margin", "risk_budget"
    };
    return (unsigned)decision < LAB_SIZE_REASONS ? reasons[decision] : NULL;
}

void lab_set_sizing_observer(void (*observer)(const LabSizingResult *))
{
    sizing_observer = observer;
}

const LabRunObserver *lab_set_run_observer(const LabRunObserver *observer)
{
    const LabRunObserver *previous = run_observer;
    run_observer = observer;
    return previous;
}

LabPreLiquidationMark *lab_set_pre_liquidation_mark(LabPreLiquidationMark *mark)
{
    LabPreLiquidationMark *previous = pre_liquidation_mark;
    pre_liquidation_mark = mark;
    return previous;
}

static int64_t day_number(int64_t moment)
{
    return moment / DAY - (moment % DAY < 0);
}

static int64_t bucket_start(int64_t moment, int period)
{
    if(period == MONTH)
    {
        time_t timestamp = (time_t)moment;
        struct tm calendar;
        if(!gmtime_r(&timestamp, &calendar)) return INT64_MIN;
        return (day_number(moment) - (calendar.tm_mday - 1)) * DAY;
    }
    const int64_t offset = period == WEEK ? 3 * DAY : 0;
    int64_t remainder = (moment + offset) % period;
    if(remainder < 0) remainder += period;
    return moment - remainder;
}

static size_t lower_bound(const LabBar *source, size_t count, int64_t moment)
{
    size_t first = 0;
    while(first < count)
    {
        size_t middle = first + (count - first) / 2;
        if(source[middle].time < moment) first = middle + 1;
        else count = middle;
    }
    return first;
}

static bool valid_period(int period)
{
    return period >= MINUTE && period <= MONTH && period % MINUTE == 0;
}

size_t lab_market_capacity(const LabBar *source, size_t count, int period)
{
    const int spacing = period == MONTH ? 28 * DAY : period;
    const size_t capacity = (size_t)((source[count - 1].time - source[0].time) / spacing) + 2;
    return capacity < count ? capacity : count;
}

static bool aggregate_bar(LabBar *bars, size_t capacity, size_t *length, int64_t *boundary,
                          int period, const LabBar *source)
{
    if(source->time >= *boundary) {
        const int64_t bucket = bucket_start(source->time, period);
        if(bucket == INT64_MIN || *length == capacity) return false;
        *boundary = period == MONTH ? bucket_start(bucket + 32 * DAY, MONTH) : bucket + period;
        if(*boundary <= source->time) return false;
        bars[*length] = *source;
        bars[(*length)++].time = bucket;
    } else {
        LabBar *current = &bars[*length - 1];
        if(UINT64_MAX - current->tick_volume < source->tick_volume) return false;
        current->tick_volume += source->tick_volume;
        current->high = fmax(current->high, source->high);
        current->low = fmin(current->low, source->low);
        current->close = source->close;
    }
    return true;
}

bool lab_prepare_market(const LabBar *source, size_t count, int strategy_period, LabMarket *market)
{
    if(!source || !count || !market || !valid_period(strategy_period)) return false;
    size_t capacity = lab_market_capacity(source, count, strategy_period);
    if(capacity > INT_MAX || capacity > SIZE_MAX / sizeof(LabBar) || capacity > SIZE_MAX / sizeof(size_t)) return false;
    LabMarket prepared = { .bars = malloc(capacity * sizeof(LabBar)), .offsets = malloc(capacity * sizeof(size_t)) };
    if(!prepared.bars || !prepared.offsets) {
        free(prepared.bars);
        free(prepared.offsets);
        return false;
    }
    int64_t boundary = INT64_MIN;
    for(size_t i = 0; i < count; i++) {
        size_t previous = prepared.count;
        if(!aggregate_bar(prepared.bars, capacity, &prepared.count, &boundary, strategy_period, &source[i])) {
            free(prepared.bars);
            free(prepared.offsets);
            return false;
        }
        if(prepared.count != previous) prepared.offsets[previous] = i;
    }
    *market = prepared;
    return true;
}

static bool valid_risk(const LabRisk *risk)
{
    const double amounts[] = { risk->deposit, risk->max_lot, risk->fixed_lot, risk->risk_pct, risk->spread_points,
        risk->max_spread_points, risk->stop_points, risk->target_points, risk->stop_atr_multiple,
        risk->target_r_multiple, risk->max_daily_loss_pct, risk->max_drawdown_pct,
        risk->commission_per_unit, risk->stress_spread_pct, risk->stress_slippage_points, risk->fixed_lots_without_stop };
    for(size_t i = 0; i < sizeof(amounts) / sizeof(amounts[0]); i++)
        if(!isfinite(amounts[i]) || amounts[i] < 0) return false;
    return risk->digits >= 0 && risk->digits <= 10 && risk->leverage > 0
        && risk->start_hour >= 0 && risk->start_hour <= 23 && risk->end_hour >= 0 && risk->end_hour <= 24
        && risk->friday_close_hour >= 0 && risk->friday_close_hour <= 23
        && risk->deposit > 0
        && (risk->max_lot >= 0.01 || (risk->max_lot == 0 && risk->fixed_lot == 0))
        && (((risk->stop_points > 0 || risk->stop_atr_multiple > 0) && risk->risk_pct > 0)
            || (risk->stop_points == 0 && risk->stop_atr_multiple == 0 && risk->target_r_multiple == 0 &&
                risk->fixed_lots_without_stop >= 0.01 && risk->risk_pct == 0 &&
                fabs(risk->fixed_lots_without_stop * 100 - round(risk->fixed_lots_without_stop * 100)) <= 1e-8)
#ifdef LAB_REPLAY
            || replay_single_unit
#endif
        );
}

static double loss_floor(double equity, double limit, double factor)
{
    return limit > 0 && equity > 0 ? equity * factor : -DBL_MAX;
}

static double aligned(const Account *account, double price, bool round_up)
{
    double ticks = price / account->point;
    double tolerance = 2 * DBL_EPSILON * fabs(ticks);
    double level = round_up ? ceil(ticks - tolerance) : floor(ticks + tolerance);
    return level / account->price_scale;
}

static double shift_quote(const Account *account, double price, double points)
{
    return (round(price * account->price_scale) + points) / account->price_scale;
}

static double close_quote(const Account *account, int side, double bid)
{
    return bid + (side < 0 ? account->spread : 0);
}

static void position_bounds(const Account *account, Position *position)
{
    const bool buy = position->side > 0;
    double stop = buy ? -INFINITY : INFINITY;
    double target = buy ? INFINITY : -INFINITY;
    if(position->stop > 0) stop = buy ? position->stop : shift_quote(account, position->stop, -account->risk->spread_points);
    if(position->target > 0 && !account->opening_r_target)
        target = buy ? position->target : shift_quote(account, position->target, -account->risk->spread_points);
    position->lower_bid = buy ? stop : target;
    position->upper_bid = buy ? target : stop;
}

static double position_profit(const Account *account, const Position *position, double quote)
{
    if(position->signed_centilots && quote >= 0 && quote <= MAX_DECITICKS / 10) {
        const double scaled = quote * 10;
        const int32_t ticks = (int32_t)(scaled + 0.5);
        if(fabs(scaled - ticks) <= 0.375) {
            const int64_t product = (int64_t)(ticks - position->entry_deciticks) * position->signed_centilots;
            if(product < 0) return -(double)((-product + 5) / 10) / 100;
            if(product == 0 && position->side < 0) return -0.0;
            return (double)((product + 5) / 10) / 100;
        }
    }
    if(!account->risk->usd_account)
        return position->side * (quote - position->entry) * position->volume;
    return lab_usd_pnl(position->side, position->entry_ticks, position->centilots, account->price_scale, quote);
}

static double equity_at(const Account *account, double bid)
{
    double equity = account->balance;
    if(!account->open_count) return equity;
    if(account->orders->max_positions == 1) {
        const Position *position = account->positions;
        return equity + position_profit(account, position, close_quote(account, position->side, bid));
    }
    for(size_t i = 0; i < account->orders->max_positions; i++) {
        const Position *position = &account->positions[i];
        if(position->side) equity += position_profit(account, position, close_quote(account, position->side, bid));
    }
    return equity;
}

static bool add_money_profit(int64_t *equity, double profit)
{
    int64_t units;
    return lab_money_units(profit, &units) && lab_money_add(equity, units);
}

static bool equity_money_at(const Account *account, double bid, int64_t *equity)
{
    if(!account->risk->usd_account) return lab_money_units(equity_at(account, bid), equity);
    *equity = account->cash_units;
    if(!account->open_count) return true;
    for(size_t i = 0; i < account->orders->max_positions; i++) {
        const Position *p = &account->positions[i];
        if(!p->side) continue;
        if(!add_money_profit(equity, position_profit(account, p, close_quote(account, p->side, bid)))) return false;
    }
    return true;
}

static void observe_money_units(Account *account, int64_t equity, int64_t at)
{
    if(equity > account->peak_units) account->peak_units = account->trough_units = equity;
    else if(equity < account->trough_units) {
        account->trough_units = equity;
        if(account->risk->usd_account && lab_drawdown_record(&account->worst, account->peak_units, equity))
            account->drawdown = lab_drawdown_from_units(account->peak_units, equity, account->risk->max_drawdown_pct);
    }
    if(account->observer && account->observer->mark_money)
        account->observer->mark_money(account->observer->context, at, equity);
}

static void observe_money(Account *account, double bid, int64_t at)
{
    int64_t equity;
    if(equity_money_at(account, bid, &equity)) observe_money_units(account, equity, at);
    else account->money_failed = true;
}

#if defined(LAB_REPLAY) || defined(MGEN_FINAL_EXECUTOR)
static _Thread_local LabWitnessSink witness_sink;

void lab_set_witness_sink(LabWitnessSink sink)
{
    witness_sink = sink;
}

static void emit_witness(const Account *a, const char *kind, int64_t at, int64_t order_at,
                         int side, double bid, double price, double volume, double stop, double target,
                         double fee, double gross, double financing, const char *reason,
                         uint64_t request, double margin_delta, const LabSizingResult *sizing,
                         double margin_required)
{
    double margin = 0;
    for(size_t i = 0; i < a->orders->max_positions; ++i) {
        const Position *p = &a->positions[i];
        if(p->side) margin += p->entry * p->volume / a->risk->leverage;
    }
    const LabWitnessEvent e = {.kind=kind, .reason=reason, .at=at, .order_at=order_at, .request=request, .side=side,
        .price=price, .volume=volume, .stop=stop, .target=target, .fee=fee, .gross=gross, .financing=financing,
        .balance=a->balance, .equity=equity_at(a,bid), .margin=margin, .margin_delta=margin_delta,
        .margin_required=margin_required, .risk_budget=sizing ? sizing->risk_budget : NAN,
        .loss_at_stop=sizing ? sizing->loss_at_initial_stop : NAN, .sizing_limit=sizing ? sizing->sizing_limit : NULL,
        .day_halted=a->day_halted, .drawdown_halted=a->drawdown_halted};
    witness_sink(&e);
}
#define WITNESS_ENABLED() (witness_sink != NULL)
#define WITNESS(...) do { if(WITNESS_ENABLED()) emit_witness(__VA_ARGS__, NULL, NAN); } while(0)
#define WITNESS_SIZING(...) do { if(WITNESS_ENABLED()) emit_witness(__VA_ARGS__); } while(0)
#else
#define WITNESS_ENABLED() false
#define WITNESS(...) ((void)0)
#define WITNESS_SIZING(...) ((void)0)
#endif

static void observe_daily_equity(Account *account, double equity)
{
    if(equity > account->report_peak) account->report_peak = equity;
    const double drawdown = (account->report_peak - equity) / account->report_peak * 100;
    if(drawdown > account->raw_drawdown) account->raw_drawdown = drawdown;
    if(!account->risk->usd_account) account->drawdown = account->raw_drawdown;
}

static double drawdown_pct(const Account *account, double equity)
{
    return (account->peak - equity) / account->peak * 100;
}

static bool drawdown_exceeded_at(const Account *account, double bid, double equity)
{
    const double limit = account->risk->max_drawdown_pct;
    if(limit <= 0) return false;
    if(!account->risk->usd_account) return drawdown_pct(account, equity) >= limit;
    int64_t units;
    return equity_money_at(account, bid, &units) &&
           lab_drawdown_from_units(account->peak_units, units, limit) > limit;
}

static double account_floor(const Account *account)
{
    const double total = account->drawdown_floor, daily = account->day_floor;
    if(total > daily) return total;
    if(daily > total) return daily;
    return fmax(total, daily);
}

static void observe_equity_with_money(Account *account, double equity, double bid, int64_t moment,
                                      const int64_t *money)
{
    if(money) observe_money_units(account, *money, moment);
    else if(account->risk->usd_account || (account->observer && account->observer->mark_money)) observe_money(account, bid, moment);
    if(account->observer && account->observer->mark) account->observer->mark(account->observer->context, moment, equity);
    double drawdown = 0;
    if(equity > account->peak) {
        account->peak = account->peak_trough = equity;
        account->drawdown_floor = loss_floor(equity, account->risk->max_drawdown_pct, account->drawdown_factor);
        account->floor = account_floor(account);
    } else if(equity < account->peak_trough) {
        account->peak_trough = equity;
        drawdown = drawdown_pct(account, equity);
        if(!account->daily_range && drawdown > account->raw_drawdown) account->raw_drawdown = drawdown;
        if(!account->risk->usd_account) account->drawdown = account->raw_drawdown;
    }
    const double limit = account->risk->max_drawdown_pct;
    if(limit > 0 && !account->drawdown_halted &&
       (account->risk->usd_account ? account->drawdown > limit : drawdown >= limit)) {
        account->drawdown_halted = true;
        LabDrawdownStop *stop = account->orders->drawdown_stop;
        if(stop && !stop->triggered)
            *stop = (LabDrawdownStop){.triggered = true, .at = moment,
                .drawdown_pct = account->risk->usd_account ? account->drawdown : drawdown};
    }
    if(account->daily_range) observe_daily_equity(account, equity);
    if(account->day_equity > 0 && equity <= account->day_floor)
        account->day_halted = true;
}

static void observe_equity(Account *account, double equity, double bid, int64_t moment)
{
    observe_equity_with_money(account, equity, bid, moment, NULL);
}

static double account_fee_per_unit(const LabRisk *risk, double point)
{
    return risk->commission_per_unit
        + (risk->spread_points * risk->stress_spread_pct / 200 + risk->stress_slippage_points) * point;
}

static double fill_fee(const Account *account, double price, double volume)
{
    return lab_fill_fee(account->fee_per_unit, account->orders->commission_per_side, price, volume);
}

static double exit_fill(const Account *account, const Position *position, double bid)
{
    const double quote = close_quote(account, position->side, bid);
    return fmax(account->point, aligned(account, quote, position->side < 0));
}

#ifdef LAB_PAPER_TRADING_EXECUTOR
static double paper_take_profit_limit(int64_t moment)
{
    if(moment < replay_take_profit_from) return 0;
    return moment < replay_lower_take_profit_from ? 1000.0 : 300.0;
}

static bool paper_take_profit_reached(const Account *account, const Position *position, double bid, double limit)
{
    const double fill = exit_fill(account, position, bid);
    const double gross = position_profit(account, position, fill);
    return gross - position->entry_fee - fill_fee(account, fill, position->volume) >= limit;
}

static double paper_take_profit_bid(const Account *account, const Position *position, double from, double to, double limit)
{
    if(paper_take_profit_reached(account, position, from, limit)) return from;
    if(!paper_take_profit_reached(account, position, to, limit)) return NAN;
    while(fabs(to - from) > account->point) {
        const double middle = aligned(account, from + (to - from) * 0.5, false);
        if(middle <= fmin(from, to) || middle >= fmax(from, to)) break;
        if(paper_take_profit_reached(account, position, middle, limit)) to = middle;
        else from = middle;
    }
    return to;
}
#endif

static void close_position(Account *account, Position *position, double bid, int64_t moment, int64_t bar, int reason)
{
    observe_equity(account, equity_at(account, bid), bid, moment);
    double fill = exit_fill(account, position, bid);
    double gross = position_profit(account, position, fill);
    const double fee = fill_fee(account, fill, position->volume);
    account->balance += gross - fee;

    const LabTrade closed = { .entry_at = position->entry_at, .exit_at = moment,
        .entry_price = position->entry, .exit_price = fill, .net = gross - position->entry_fee - fee,
        .reason = reason, .side = position->side, .volume = position->volume, .gross = gross,
        .entry_fee = position->entry_fee, .exit_fee = fee, .equity_at_entry = position->entry_equity,
        .initial_stop = position->initial_stop, .risk_budget = position->risk_budget, .loss_at_initial_stop = position->loss_at_initial_stop,
        .sizing_limit = position->sizing_limit, .opening_exit_quote = position->opening_exit_quote };
    if(account->risk->usd_account) {
        int64_t net, entry_fee;
        if(!lab_money_units(closed.net, &net) || !lab_money_units(position->entry_fee, &entry_fee) ||
           !lab_money_add(&account->cash_units, entry_fee) || !lab_money_add(&account->cash_units, net))
            account->money_failed = true;
    }
#ifdef LAB_REPLAY
    replay_exit_side = position->side;
#endif
    account->trade(&closed);
    const int64_t order_at = position->order_at;
    const uint64_t request = position->witness_request;
    const double margin_removed = WITNESS_ENABLED() ? position->entry * position->volume / account->risk->leverage : 0;
    *position = (Position){0};
    account->open_count--;
    WITNESS(account,"close",moment,order_at,closed.side,bid,fill,closed.volume,NAN,NAN,fee,gross,0,
            reason == STOP_EXIT ? "stop" : reason == TARGET_EXIT ? "target" : "expert",
            request,-margin_removed);
    (void)order_at;
    (void)request;
    (void)margin_removed;
    account->last_close = (CloseEvent){ .bar = bar, .reason = reason, .stop_event = reason == STOP_EXIT };
    observe_equity(account, equity_at(account, bid), bid, moment);
}

static void close_all(Account *account, double bid, int64_t moment, int64_t bar)
{
    for(size_t i = 0; i < account->orders->max_positions; i++)
        if(account->positions[i].side) close_position(account, &account->positions[i], bid, moment, bar, EXPERT_EXIT);
    if(account->pending_count) {
        account->pending_count = 0;
        for(size_t i = 0; i < account->orders->max_positions; i++) {
            Pending *pending = &account->pending[i];
            if(pending->signal.side)
                WITNESS(account,"cancel",moment,pending->order_at,pending->signal.side,bid,NAN,NAN,NAN,NAN,NAN,NAN,NAN,"canceled",
                        pending->witness_request,0);
            pending->signal.side = 0;
        }
    }
}

static void set_position_volume(const Account *account, Position *position, double volume)
{
    position->volume = volume;
    if(!account->risk->usd_account) return;
    position->entry_ticks = roundl((long double)position->entry * account->price_scale);
    position->centilots = roundl((long double)volume * 100);
    if(account->risk->digits == 1 && position->entry_ticks >= 0 && position->entry_ticks <= MAX_DECITICKS &&
       position->centilots > 0 && position->centilots <= LAB_MAX_CENTILOTS) {
        position->entry_deciticks = (int32_t)position->entry_ticks;
        position->signed_centilots = position->side * (int32_t)position->centilots;
    } else position->signed_centilots = 0;
}

static double entry_cash(const Account *account, const Position *position, double close_at_open, double fee)
{
    return position->entry * position->volume / account->risk->leverage + fee - position_profit(account, position, close_at_open);
}

static bool fits_at_stop(const Account *account, Position *position, int centilots,
                         double budget, double equity, double used_margin, double close_at_open)
{
    const double volume = centilots / 100.0;
    const double entry_fee = fill_fee(account, position->entry, volume);
    set_position_volume(account, position, volume);
    if(entry_cash(account, position, close_at_open, entry_fee) > equity - used_margin) return false;
    const double exit_fee = fill_fee(account, position->stop, volume);
    const double net = position_profit(account, position, position->stop) - entry_fee - exit_fee;
    return -net <= budget;
}

static double risk_budget_at_entry(const Account *account, double equity)
{
    return floor(equity * (account->risk->risk_pct / 100) * 100) / 100;
}

static double protected_volume(const Account *account, int side, double entry, double stop, double equity, double used_margin,
                               double close_at_open)
{
    const LabRisk *risk = account->risk;
    const double budget = risk_budget_at_entry(account, equity);
    const double max_lots = risk->max_lot > 0 ? fmin(risk->max_lot, LAB_MAX_CENTILOTS / 100.0) : LAB_MAX_CENTILOTS / 100.0;
    int cap = (int)ceil(max_lots * 100);
    if(cap / 100.0 > max_lots) --cap;
    Position position = {.side = side, .entry = entry, .stop = stop};
    if(risk->fixed_lot > 0) {
        if(risk->fixed_lot > max_lots) return 0;
        const double steps = risk->fixed_lot * 100;
        const int fixed = (int)round(steps);
        if(fixed < 1 || fixed > cap || fabs(fixed - steps) > 1e-8) return 0;
        return fits_at_stop(account, &position, fixed, budget, equity, used_margin, close_at_open) ? fixed / 100.0 : 0;
    }

    const double entry_fee = fill_fee(account, entry, 1);
    const double cash_per_lot = entry / risk->leverage + entry_fee + fabs(entry - close_at_open);
    const double by_margin = (equity - used_margin) / cash_per_lot;
    const long double scale = account->price_scale;
    const double distance = risk->usd_account
        ? (double)(fabsl(roundl(entry * scale) - roundl(stop * scale)) / scale)
        : fabs(entry - stop);
    const double loss_per_lot = distance + entry_fee + fill_fee(account, stop, 1);
    const double rounding = risk->usd_account ? 0.005 : 0;
    const double upper = fmin(by_margin, (budget + rounding) / loss_per_lot);
    int high = (int)fmin(cap, fmax(0, floor(upper * 100)));
    int low = 0;
    if(high == 0 || fits_at_stop(account, &position, high, budget, equity, used_margin, close_at_open)) {
        if(high == cap || !fits_at_stop(account, &position, high + 1, budget, equity, used_margin, close_at_open))
            return high / 100.0;
        low = high + 1;
        high = cap;
    } else {
        --high;
        const double lower = fmin(by_margin, (budget - rounding) / loss_per_lot);
        const int estimate = (int)fmin(high, fmax(0, floor(lower * 100)));
        if(estimate > 0 && fits_at_stop(account, &position, estimate, budget, equity, used_margin, close_at_open)) low = estimate;
    }
    while(low < high) {
        const int middle = low + (high - low + 1) / 2;
        if(fits_at_stop(account, &position, middle, budget, equity, used_margin, close_at_open)) low = middle;
        else high = middle - 1;
    }
    return low / 100.0;
}

bool lab_replay_trade_at_equity(const LabTrade *trade, const LabRisk *risk, double commission_per_side,
                                double equity, double *net, double *volume)
{
    if(!trade || !risk || !net || !valid_risk(risk) ||
       !isfinite(equity) || !isfinite(commission_per_side) || commission_per_side < 0 ||
       (trade->side != 1 && trade->side != -1) ||
       !isfinite(trade->entry_price) || trade->entry_price <= 0 ||
       !isfinite(trade->exit_price) || trade->exit_price <= 0 ||
       !isfinite(trade->opening_exit_quote) || trade->opening_exit_quote <= 0 ||
       !isfinite(trade->initial_stop) || trade->initial_stop < 0)
        return false;

    const bool protected = risk->stop_points > 0 || risk->stop_atr_multiple > 0;
    if(protected != (trade->initial_stop > 0) ||
       (protected && trade->side * (trade->opening_exit_quote - trade->initial_stop) <= 0))
        return false;

    *net = 0;
    if(volume) *volume = 0;
    if(equity <= 0) return true;

    const LabOrders orders = {.commission_per_side = commission_per_side};
    const double price_scale = pow(10, risk->digits);
    const Account account = {.risk = risk, .orders = &orders, .price_scale = price_scale,
        .fee_per_unit = account_fee_per_unit(risk, 1 / price_scale)};
    if(!isfinite(account.fee_per_unit) ||
       (protected && !isfinite(risk_budget_at_entry(&account, equity)))) return false;

    Position position = {.side = trade->side, .entry = trade->entry_price, .stop = trade->initial_stop};
    const double lots = protected
        ? protected_volume(&account, position.side, position.entry, position.stop, equity, 0, trade->opening_exit_quote)
        : risk->fixed_lots_without_stop;
    if(!isfinite(lots)) return false;
    if(lots < 0.01 || lots > LAB_MAX_CENTILOTS / 100.0) return true;

    set_position_volume(&account, &position, lots);
    const double entry_fee = fill_fee(&account, position.entry, lots);
    const double cash = entry_cash(&account, &position, trade->opening_exit_quote, entry_fee);
    if(!isfinite(cash)) return false;
    if(cash > equity) return true;

    const double gross = position_profit(&account, &position, trade->exit_price);
    const double exit_fee = fill_fee(&account, trade->exit_price, lots);
    const double realized = gross - entry_fee - exit_fee;
    if(!isfinite(realized)) return false;
    *net = realized;
    if(volume) *volume = lots;
    return true;
}

static LabSizingDecision try_open_position(Account *account, LabSignal signal, double bid, int64_t moment,
                                           size_t index, int64_t order_at, uint64_t request, LabSizingResult *result)
{
    const LabRisk *risk = account->risk;
    const int side = signal.side;
    if((side != 1 && side != -1) || signal.branch < 0) return LAB_SIZE_SIGNAL;
    if(account->open_count >= account->orders->max_positions) return LAB_SIZE_POSITION_CAPACITY;
    if(risk->max_spread_points > 0 && round(account->spread / account->point) > risk->max_spread_points) return LAB_SIZE_SPREAD;
    const double equity = equity_at(account, bid);
    if(equity <= 0) return LAB_SIZE_EQUITY;

    double distance = risk->stop_atr_multiple > 0 ? signal.atr * risk->stop_atr_multiple : risk->stop_points * account->point;
#ifdef LAB_REPLAY
    const bool protected = !replay_single_unit && (risk->stop_atr_multiple > 0 || risk->stop_points > 0);
#else
    const bool protected = risk->stop_atr_multiple > 0 || risk->stop_points > 0;
#endif
    if(protected && (!isfinite(distance) || distance <= 0)) return LAB_SIZE_STOP;

    const double entry = side > 0 ? shift_quote(account, bid, risk->spread_points) : bid;
    const double stop = protected ? aligned(account, entry - side * distance, side < 0) : 0;
    const double exit_quote = side < 0 ? shift_quote(account, bid, risk->spread_points) : bid;
    result->entry = entry;
    if(!isfinite(entry) || entry <= 0) return LAB_SIZE_QUOTE;
    if(protected && (!isfinite(stop) || stop <= 0 || side * (exit_quote - stop) <= 0)) return LAB_SIZE_STOP;

    const double aligned_distance = protected ? fabs(entry - stop) : 0;
    const double target_distance = risk->target_r_multiple > 0 ? aligned_distance * risk->target_r_multiple
        : risk->target_points * account->point;
    const double target = target_distance > 0 ? aligned(account, entry + side * target_distance, side > 0) : 0;
    if(!isfinite(target) || (target_distance > 0 && (target <= 0 || side * (target - entry) <= 0))) return LAB_SIZE_TARGET;

    double used_margin = 0;
    Position *vacancy = NULL;
    for(size_t i = 0; i < account->orders->max_positions; i++) {
        Position *position = &account->positions[i];
        if(position->side) used_margin += position->entry * position->volume / risk->leverage;
        else if(!vacancy) vacancy = position;
    }
    if(!vacancy) return LAB_SIZE_POSITION_CAPACITY;
    result->margin_available = equity - used_margin;
    if(protected) result->risk_budget = risk_budget_at_entry(account, equity);
    double volume;
#ifdef LAB_REPLAY
    if(replay_single_unit) volume = risk->fixed_lot;
    else
#endif
    if(!protected) volume = risk->fixed_lots_without_stop;
    else volume = protected_volume(account, side, entry, stop, equity, used_margin, exit_quote);
    const double fee = fill_fee(account, entry, volume);
    result->volume = volume;
    result->entry_fee = fee;
    if(!isfinite(volume) || volume > LAB_MAX_CENTILOTS / 100.0) return LAB_SIZE_VOLUME;
    if(volume < 0.01) {
        if(!protected) return LAB_SIZE_VOLUME;
        const double smallest = risk->fixed_lot > 0 ? risk->fixed_lot : 0.01;
        if((risk->max_lot > 0 && smallest > risk->max_lot) ||
           fabs(smallest * 100.0 - round(smallest * 100.0)) > 1e-8) return LAB_SIZE_VOLUME;
        Position trial = {.entry = entry, .side = side};
        set_position_volume(account, &trial, smallest);
        return entry_cash(account, &trial, exit_quote, fill_fee(account, entry, smallest)) > equity - used_margin
            ? LAB_SIZE_MARGIN : LAB_SIZE_RISK_BUDGET;
    }
    Position opening = { .side = side, .branch = signal.branch, .entry_bar = index,
        .entry_at = moment, .order_at = order_at, .witness_request = request,
        .entry = entry, .stop = stop, .target = target, .entry_fee = fee,
        .observed_low = INFINITY, .observed_high = -INFINITY, .opening_exit_quote = exit_quote };
    set_position_volume(account, &opening, volume);
    if(entry_cash(account, &opening, exit_quote, fee) > equity - used_margin) return LAB_SIZE_MARGIN;
    opening.entry_equity = equity;
    if(protected) {
        opening.initial_stop = stop;
        opening.risk_budget = risk_budget_at_entry(account, equity);
        opening.loss_at_initial_stop = fee + fill_fee(account, stop, volume) - position_profit(account, &opening, stop);
    }
    if(sizing_observer || WITNESS_ENABLED()) {
        if(!protected || risk->fixed_lot > 0) opening.sizing_limit = "fixed_lots";
        else {
            const double next = (round(volume * 100) + 1) / 100;
            const double cap = risk->max_lot > 0 ? fmin(risk->max_lot, LAB_MAX_CENTILOTS / 100.0) : LAB_MAX_CENTILOTS / 100.0;
            if(next > cap) opening.sizing_limit = "volume_cap";
            else {
                Position trial = opening;
                set_position_volume(account, &trial, next);
                const double next_fee = fill_fee(account, entry, next);
                const bool margin = entry_cash(account, &trial, exit_quote, next_fee) > equity - used_margin;
                const double loss = next_fee + fill_fee(account, stop, next) - position_profit(account, &trial, stop);
                const bool budget = loss > opening.risk_budget;
                opening.sizing_limit = margin && budget ? "margin_and_risk_budget" : margin ? "initial_margin" :
                                       budget ? "risk_budget" : "unresolved";
            }
        }
        result->sizing_limit = opening.sizing_limit;
        if(protected) {
            result->initial_stop = opening.initial_stop;
            result->loss_at_initial_stop = opening.loss_at_initial_stop;
        }
    }
#ifdef LAB_REPLAY
    opening.replay_id = ++account->next_replay_id;
#endif
    WITNESS_SIZING(account,"sizing",moment,order_at,side,bid,entry,volume,stop,target,NAN,NAN,NAN,"accepted",
                   request,NAN,result,entry * volume / risk->leverage);
    *vacancy = opening;
    position_bounds(account, vacancy);
    account->open_count++;
    account->balance -= fee;
    if(account->risk->usd_account) {
        int64_t debit;
        if(!lab_money_units(-fee, &debit) || !lab_money_add(&account->cash_units, debit)) account->money_failed = true;
    }
    WITNESS(account,"open",moment,order_at,side,bid,entry,volume,stop,target,fee,0,0,"",
            request,entry * volume / risk->leverage);
#ifdef LAB_REPLAY
    replay_fill(moment, side, signal.branch, entry);
#endif
    observe_equity(account, equity_at(account, bid), bid, moment);
    return LAB_SIZE_FILLED;
}

static void open_position(Account *account, LabSignal signal, double bid, int64_t moment, size_t index,
                          int64_t order_at, uint64_t request)
{
    LabSizingResult result = {.at = moment, .side = signal.side, .entry = NAN, .volume = NAN,
                              .margin_available = NAN, .risk_budget = NAN, .entry_fee = NAN,
                              .initial_stop = NAN, .loss_at_initial_stop = NAN};
    result.decision = try_open_position(account, signal, bid, moment, index, order_at, request, &result);
    if(result.decision != LAB_SIZE_FILLED)
        WITNESS_SIZING(account,"sizing",moment,order_at,signal.side,bid,result.entry,result.volume,result.initial_stop,NAN,
                       NAN,NAN,NAN,lab_sizing_reason(result.decision),request,NAN,&result,NAN);
    if(sizing_observer) sizing_observer(&result);
}

static void record_equity(Account *account, int64_t moment, double bid, void (*equity)(const LabEquity *))
{
    if(account->risk->usd_account && !equity_money_at(account, bid, &recorded_equity_units)) account->money_failed = true;
    recorded_drawdown = account->worst;
    const LabEquity item = { .time = moment, .equity = equity_at(account, bid), .drawdown = account->money_failed ? NAN : account->drawdown };
    WITNESS(account,"mark",moment,0,0,bid,NAN,NAN,NAN,NAN,NAN,NAN,NAN,"",0,NAN);
    equity(&item);
}

static bool trading_hours(const LabRisk *risk, int hour)
{
    if(risk->start_hour < risk->end_hour) return hour >= risk->start_hour && hour < risk->end_hour;
    return hour >= risk->start_hour || hour < risk->end_hour;
}

static int clock_hour(int64_t moment, int64_t day)
{
    return (int)((moment - day * DAY) / HOUR);
}

static bool weekend_close(const LabRisk *risk, int64_t day, int hour)
{
    int weekday = (int)((day + 4) % 7);
    if(weekday < 0) weekday += 7;
    return risk->close_friday && (weekday == 0 || weekday == 6 || (weekday == 5 && hour >= risk->friday_close_hour));
}

static void expire_orders(Account *account, size_t index, const LabBar *quote)
{
    (void)quote;
    if(!account->pending_count || !account->orders->pending_expiry_bars) return;
    for(size_t i = 0; i < account->orders->max_positions; i++) {
        Pending *pending = &account->pending[i];
        if(pending->signal.side && index - pending->placement >= account->orders->pending_expiry_bars) {
            WITNESS(account,"cancel",quote->time,pending->order_at,pending->signal.side,quote->open,NAN,NAN,NAN,NAN,NAN,NAN,NAN,"expired",
                    pending->witness_request,0);
            pending->signal.side = 0;
            account->pending_count--;
        }
    }
}

static void place_order(Account *account, LabSignal signal, double bid, int64_t moment, size_t index)
{
    if(!signal.side || account->open_count + account->pending_count >= account->orders->max_positions) return;
    const uint64_t request = WITNESS_ENABLED() ? ++account->next_witness_request : 0;
    WITNESS(account,"signal",moment,moment,signal.side,bid,NAN,NAN,NAN,NAN,NAN,NAN,NAN,"",request,NAN);
    WITNESS(account,"order",moment,moment,signal.side,bid,NAN,NAN,NAN,NAN,NAN,NAN,NAN,
            signal.order_type == LAB_MARKET_ORDER ? "market" : signal.order_type == LAB_STOP_ORDER ? "stop" : "limit",request,NAN);
    if(signal.order_type == LAB_MARKET_ORDER) {
        open_position(account, signal, bid, moment, index, moment, request);
        return;
    }
    if(!isfinite(signal.order_level) || signal.order_level <= 0 || signal.order_level == DBL_MAX) return;
    const bool up = (signal.side > 0) == (signal.order_type == LAB_STOP_ORDER);
    signal.order_level = aligned(account, signal.order_level, up);
    Pending *vacancy = NULL;
    for(size_t i = 0; i < account->orders->max_positions; i++) {
        Pending *pending = &account->pending[i];
        if(pending->signal.side && pending->signal.branch == signal.branch) return;
        if(!pending->signal.side && !vacancy) vacancy = pending;
    }
    if(!vacancy || !isfinite(signal.order_level) || signal.order_level <= 0) return;
    *vacancy = (Pending){ signal, index, moment, request };
    WITNESS(account,"pending",moment,moment,signal.side,bid,signal.order_level,NAN,NAN,NAN,NAN,NAN,NAN,"placed",request,0);
    account->pending_count++;
}

enum { POSITION_STOP, POSITION_TARGET, ACCOUNT_FLOOR, PENDING_ORDER, NO_EVENT };

typedef struct {
    int kind;
    double bid, level;
    size_t slot, placement;
} MarketEvent;

static void consider_event(MarketEvent *next, double from, double to, double level, int direction,
                           int kind, size_t slot, size_t placement)
{
    bool reached = direction * (from - level) >= 0;
    if(!reached && direction * (to - level) < 0) return;
    double bid = reached ? from : level;
    double distance = fabs(bid - from), previous = fabs(next->bid - from);
    if(next->kind == NO_EVENT || distance < previous || (distance == previous
        && (kind < next->kind || (kind == PENDING_ORDER && next->kind == kind && placement < next->placement))))
        *next = (MarketEvent){ kind, bid, level, slot, placement };
}

static double first_drawdown_bid(const Account *account, double from, double to)
{
    if(drawdown_exceeded_at(account, from, equity_at(account, from))) return from;
    const double scale = account->price_scale;
    double safe_tick = from < to ? floor(from * scale) : ceil(from * scale);
    double stop_tick = from < to ? ceil(to * scale) : floor(to * scale);
    double stop_bid = to;
    while(fabs(stop_tick - safe_tick) > 1) {
        const double tick = floor(safe_tick * 0.5 + stop_tick * 0.5);
        if(tick == safe_tick || tick == stop_tick) break;
        const double bid = tick / scale;
        if(drawdown_exceeded_at(account, bid, equity_at(account, bid))) {
            stop_tick = tick;
            stop_bid = bid;
        } else safe_tick = tick;
    }
    return stop_bid;
}

static MarketEvent next_event(const Account *account, double from, double to, double final_equity, bool pending_allowed,
                              int64_t moment)
{
    (void)moment;
#ifdef LAB_PAPER_TRADING_EXECUTOR
    const double limit = paper_take_profit_limit(moment);
#endif
    MarketEvent next = { .kind = NO_EVENT };
    for(size_t i = 0; i < account->orders->max_positions; i++) {
        const Position *position = &account->positions[i];
        if(position->side) {
            const double stop_bid = position->side > 0 ? position->lower_bid : position->upper_bid;
            if(position->stop > 0) consider_event(&next, from, to, stop_bid, -position->side, POSITION_STOP, i, 0);
            if(position->target > 0 && !account->opening_r_target)
            {
                const double target_bid = position->side > 0 ? position->upper_bid : position->lower_bid;
                consider_event(&next, from, to, target_bid, position->side, POSITION_TARGET, i, 0);
            }
#ifdef LAB_PAPER_TRADING_EXECUTOR
            if(limit > 0) {
                const double bid = paper_take_profit_bid(account, position, from, to, limit);
                if(isfinite(bid)) consider_event(&next, from, to, bid, to >= from ? 1 : -1, POSITION_TARGET, i, 0);
            }
#endif
        }
        const Pending *pending = &account->pending[i];
        if(pending_allowed && pending->signal.side) {
            const double pending_bid = pending->signal.side > 0
                ? shift_quote(account, pending->signal.order_level, -account->risk->spread_points) : pending->signal.order_level;
            int direction = pending->signal.order_type == LAB_STOP_ORDER ? pending->signal.side : -pending->signal.side;
            consider_event(&next, from, to, pending_bid, direction, PENDING_ORDER, i, pending->placement);
        }
    }
    if(account->open_count) {
        const int direction = to >= from ? 1 : -1;
        if(account->day_halted || account->drawdown_halted) {
            consider_event(&next, from, to, from, direction, ACCOUNT_FLOOR, 0, 0);
        } else {
            if(final_equity <= account->day_floor) {
                const double initial = equity_at(account, from);
                const double bid = initial <= account->day_floor ? from
                    : from + (to - from) * ((initial - account->day_floor) / (initial - final_equity));
                consider_event(&next, from, to, bid, direction, ACCOUNT_FLOOR, 0, 1);
            }
            if(drawdown_exceeded_at(account, to, final_equity)) {
                const double bid = first_drawdown_bid(account, from, to);
                consider_event(&next, from, to, bid, direction, ACCOUNT_FLOOR, 0, 0);
            }
        }
    }
    return next;
}

static void trail_positions(Account *account, double bid, int64_t moment)
{
    (void)moment;
    const double points = account->orders->trailing_stop_points;
    if(!account->open_count || points <= 0) return;
    for(size_t i = 0; i < account->orders->max_positions; i++) {
        Position *position = &account->positions[i];
        if(!position->side) continue;
        double quote = close_quote(account, position->side, bid);
        double stop = aligned(account, quote - position->side * points * account->point, position->side < 0);
        if(stop > 0 && (position->stop == 0 || position->side * (stop - position->stop) > 0) && position->side * (quote - stop) > 0) {
            position->stop = stop;
            WITNESS(account,"protection",moment,position->order_at,position->side,bid,NAN,position->volume,stop,position->target,NAN,NAN,NAN,"effective",
                    position->witness_request,NAN);
            position_bounds(account, position);
        }
    }
}

static void market_path(Account *account, double from, double to, int64_t moment, int64_t bar, size_t index)
{
    if(!account->open_count && !account->pending_count) return;
    if(account->single_fixed && account->open_count && !account->pending_count &&
       !account->day_halted && !account->drawdown_halted) {
        Position *position = account->positions;
#ifdef LAB_PAPER_TRADING_EXECUTOR
        const double limit = paper_take_profit_limit(moment);
#endif
        if(from > position->lower_bid && from < position->upper_bid &&
           to > position->lower_bid && to < position->upper_bid
#ifdef LAB_PAPER_TRADING_EXECUTOR
           && (limit == 0 ||
               (!paper_take_profit_reached(account, position, from, limit) && !paper_take_profit_reached(account, position, to, limit)))
#endif
        ) {
            /* With one fixed position, equity is monotone in bid between the observed extrema. */
            if(to >= position->observed_low && to <= position->observed_high) {
                if(account->observer && !account->observer->allow_certified_ranges) {
                    if(account->observer->mark) account->observer->mark(account->observer->context, moment, equity_at(account, to));
                    if(account->observer->mark_money) observe_money(account, to, moment);
                }
                return;
            }
            const double profit = position_profit(account, position, close_quote(account, position->side, to));
            const double equity = account->balance + profit;
            const bool usd = account->risk->usd_account;
            const double limit = account->risk->max_drawdown_pct;
            int64_t units = account->cash_units;
            if(equity > account->floor && (!usd || add_money_profit(&units, profit)) &&
               (limit <= 0 || (usd ? lab_drawdown_from_units(account->peak_units, units, limit) <= limit :
                                    drawdown_pct(account, equity) < limit))) {
                if(equity > account->peak) {
                    position->observed_low = position->observed_high = to;
                } else {
                    if(to < position->observed_low) position->observed_low = to;
                    if(to > position->observed_high) position->observed_high = to;
                }
                observe_equity_with_money(account, equity, to, moment, usd ? &units : NULL);
                return;
            }
        }
    }
    int64_t day = day_number(moment);
    int hour = clock_hour(moment, day);
    bool allow = account->pending_count && trading_hours(account->risk, hour) && !weekend_close(account->risk, day, hour);
    while(account->open_count || account->pending_count) {
        const double final_equity = account->open_count ? equity_at(account, to) : account->balance;
        MarketEvent event = next_event(account, from, to, final_equity, allow && !account->day_halted && !account->drawdown_halted, moment);
        if(event.kind == NO_EVENT) {
            if(account->open_count) {
                observe_equity(account, final_equity, to, moment);
                trail_positions(account, to, moment);
            }
            break;
        }
        from = event.bid;
        if(event.kind == POSITION_STOP || event.kind == POSITION_TARGET) {
            const double fill_bid = event.kind == POSITION_STOP ? event.bid : event.level;
            close_position(account, &account->positions[event.slot], fill_bid,
                           moment, bar, event.kind == POSITION_TARGET ? TARGET_EXIT : STOP_EXIT);
        } else if(event.kind == PENDING_ORDER) {
            Pending *pending = &account->pending[event.slot];
            LabSignal signal = pending->signal;
            pending->signal.side = 0;
            account->pending_count--;
            open_position(account, signal, from, moment, index, pending->order_at, pending->witness_request);
        } else {
            account->day_halted |= event.placement != 0;
            close_all(account, from, moment, bar);
        }
    }
}

static void decision(Account *account, const LabBar *bars, size_t index, const LabBar *source, bool new_bar,
                     const LabBreakout *breakout, size_t market_index, CloseEvent observed_close)
{
#ifndef LAB_REPLAY
    if(account->orders->scan_observed_hour && account->drawdown_halted && !account->open_count && !account->pending_count) return;
#endif
    const int64_t bar = bars[index].time;
    const int64_t day = day_number(source->time);
    const int hour = clock_hour(source->time, day);
    LabSignal signal = {0};
#ifdef LAB_REPLAY
    const size_t opening_positions = account->open_count;
    const int64_t signal_time = index ? bars[index-1].time : 0;
#endif
    if(new_bar)
    {
        const Position *position = NULL;
        bool has_long = false, has_short = false;
        for(size_t i = 0; account->open_count && i < account->orders->max_positions; i++) {
            const Position *item = &account->positions[i];
            if(item->side == 0) continue;
            has_long |= item->side > 0;
            has_short |= item->side < 0;
            if(!position || item->entry_at < position->entry_at) position = item;
        }
        const int side = position ? position->side : 0;
        const LabContext context = { .side = side, .entry_branch = position ? position->branch : -1,
            .bars_since_fill = position ? (int)(index - position->entry_bar) : -1,
            .last_close_reason = observed_close.reason, .has_close_reason = observed_close.reason != 0,
            .last_stop = observed_close.stop_event,
            .reentry_blocked = (side != 0 && account->orders->max_positions == 1) || observed_close.bar == bar,
            .has_long = has_long, .has_short = has_short, .entry_price = position ? position->entry : 0,
            .unrealized_profit = account->orders->omit_context_profit ? 0 : equity_at(account, source->open) - account->balance };
        if(breakout) {
            bool enter = breakout->next_entry[market_index] == market_index
                && (breakout->same_bar_reentry || !context.reentry_blocked);
            signal = (LabSignal){ .side = enter ? 1 : 0, .branch = enter ? breakout->branch : -1,
                .exit = context.side == 1 && breakout->exit[market_index] != 0 };
        } else signal = lab_graph_observe(bars, index, context);
        if(account->last_close.bar == observed_close.bar) account->last_close.stop_event = false;
#ifndef LAB_REPLAY
        if(!account->open_count && !account->pending_count && !signal.side) return;
#endif
    }

    if(weekend_close(account->risk, day, hour) || account->day_halted || account->drawdown_halted)
    {
        close_all(account, source->open, source->time, bar);
#ifdef LAB_REPLAY
        if(new_bar) replay_decision(&bars[index], signal_time, source->time, opening_positions,
            account->open_count, account->pending_count, signal.side != 0, true);
#endif
        return;
    }
    if(!new_bar) return;

    for(size_t i = 0; i < account->orders->max_positions; i++) {
        Position *position = &account->positions[i];
        if(!position->side) continue;
        const double quote = position->side > 0 ? source->open
            : shift_quote(account, source->open, account->risk->spread_points);
        const bool target = account->opening_r_target && position->target > 0
            && position->side * (quote - position->target) >= 0;
        if(target || ((account->orders->exit_signal && !breakout)
            ? account->orders->exit_signal(position->side, position->branch) : signal.exit))
            close_position(account, position, source->open, source->time, bar, target ? TARGET_EXIT : EXPERT_EXIT);
    }
    if(!account->day_halted && !account->drawdown_halted && trading_hours(account->risk, hour)) {
        place_order(account, signal, source->open, source->time, index);
        if(signal.order_type != LAB_MARKET_ORDER && account->pending_count)
            market_path(account, source->open, source->open, source->time, bar, index);
    }
    if(account->day_halted || account->drawdown_halted)
        close_all(account, source->open, source->time, bar);
#ifdef LAB_REPLAY
    replay_decision(&bars[index], signal_time, source->time, opening_positions, account->open_count,
        account->pending_count, signal.side != 0, !trading_hours(account->risk, hour));
#endif
}

static int64_t minute_end(const LabBar *source)
{
    return source->time + (source->tick_volume == 1 ? 30 : 59);
}

static void minute_path(Account *account, const LabBar *first_bar, const LabBar *source, int64_t bar, size_t index)
{
    if(source->tick_volume == 1 || (!account->open_count && !account->pending_count)) return;
    const bool rising = lab_minute_low_first(first_bar, source);
    const double first = rising ? source->low : source->high, second = rising ? source->high : source->low;
    if(account->observer && account->observer->mark_minute && !account->observer->allow_certified_ranges &&
       account->single_fixed && account->open_count &&
       !account->pending_count && !account->day_halted && !account->drawdown_halted) {
        const Position *position = account->positions;
        if(source->low > position->lower_bid && source->high < position->upper_bid &&
           source->low >= position->observed_low && source->high <= position->observed_high &&
           source->open >= source->low && source->open <= source->high &&
           source->close >= source->low && source->close <= source->high) {
            const double first_equity = equity_at(account, first);
            const double second_equity = first == second ? first_equity : equity_at(account, second);
            double close_equity = second_equity;
            if(source->close != second)
                close_equity = source->close == first ? first_equity : equity_at(account, source->close);
            account->observer->mark_minute(account->observer->context, source->time, first_equity, second_equity, close_equity);
            return;
        }
    }
    market_path(account, source->open, first, source->time + 20, bar, index);
    market_path(account, first, second, source->time + 40, bar, index);
    market_path(account, second, source->close, minute_end(source), bar, index);
}

static LabBar execution_open(const LabBar *source, int source_period)
{
    LabBar opening = *source;
    if(source_period == MINUTE && opening.tick_volume == 1) {
        opening.open = source->close;
        opening.time += 30;
    }
    return opening;
}

static size_t market_bucket_end(const LabMarket *market, size_t following, size_t limit)
{
    if(following < market->count && market->offsets[following] < limit) return market->offsets[following];
    return limit;
}

static bool observed_price_range(const Position *position, const LabBar *bar)
{
    return bar->low >= position->observed_low && bar->high <= position->observed_high;
}

static bool certified_price_range(Account *account, const LabBar *bar, uint8_t order)
{
    Position *position = account->positions;
    if(!(bar->low > position->lower_bid && bar->high < position->upper_bid)) return false;
    const double best_bid = position->side > 0 ? bar->high : bar->low;
    const double worst_bid = position->side > 0 ? bar->low : bar->high;
    const double best = account->balance + position_profit(account, position, close_quote(account, position->side, best_bid));
    const bool new_peak = best > account->peak;
    int64_t best_units = 0;
    if(account->risk->usd_account && !equity_money_at(account, best_bid, &best_units)) return false;
    const bool monetary_peak = account->risk->usd_account && best_units > account->peak_units;
    if((new_peak || monetary_peak) && !(order & (position->side > 0 ? LAB_HIGH_THEN_LOW : LAB_LOW_THEN_HIGH))) return false;
    const double worst = account->balance + position_profit(account, position, close_quote(account, position->side, worst_bid));
    if(account->observer && (!isfinite(best) || !isfinite(worst) || (new_peak && worst < 0))) return false;
    if(!(worst > account->floor)) return false;
    const double peak = new_peak ? best : account->peak;
    const double drawdown = (peak - worst) / peak * 100;
    const double limit = account->risk->max_drawdown_pct;
    const bool usd = account->risk->usd_account;
    const int64_t peak_units = monetary_peak ? best_units : account->peak_units;
    int64_t worst_units = 0;
    if(usd && !equity_money_at(account, worst_bid, &worst_units)) return false;
    if(limit > 0 && (usd ? !(lab_drawdown_from_units(peak_units, worst_units, limit) <= limit) : !(drawdown < limit)))
        return false;
    if(new_peak) {
        if(!(worst > loss_floor(peak, limit, account->drawdown_factor))) return false;
        observe_equity_with_money(account, best, best_bid, bar->time, usd ? &best_units : NULL);
        observe_equity_with_money(account, worst, worst_bid, bar->time, usd ? &worst_units : NULL);
        position->observed_low = bar->low;
        position->observed_high = bar->high;
    } else {
        if(monetary_peak) observe_money_units(account, best_units, bar->time);
        if(drawdown > account->raw_drawdown) {
            if(!order) return false;
            observe_equity_with_money(account, worst, worst_bid, bar->time, usd ? &worst_units : NULL);
        } else {
            if(account->observer && account->observer->mark) account->observer->mark(account->observer->context, bar->time, worst);
            if(usd) observe_money_units(account, worst_units, bar->time);
            else if(account->observer && account->observer->mark_money) observe_money(account, worst_bid, bar->time);
        }
        if(bar->low < position->observed_low) position->observed_low = bar->low;
        if(bar->high > position->observed_high) position->observed_high = bar->high;
    }
    return true;
}

#ifdef LAB_PAPER_TRADING_EXECUTOR
static int run_market_with_cutoff
#else
int lab_run_market_with_cutoff
#endif
                             (const LabBar *source, size_t count, int source_period, int strategy_period,
                              int64_t start, int64_t end, const LabRisk *risk, const LabMarket *market,
                              const LabBreakout *breakout, const LabOrders *orders, const LabCutoff *cutoff,
                              void (*equity)(const LabEquity *), void (*trade)(const LabTrade *), bool (*continue_run)(void)
#ifdef LAB_PAPER_TRADING_EXECUTOR
                              , LabPaperEngine *checkpoint, bool resume
#endif
                             )
{
    if(!source || count < 2 || !risk || !orders || !equity || !trade || !continue_run || !valid_risk(risk)
        || orders->max_positions == 0 || orders->max_positions > LAB_MAX_POSITIONS
        || !isfinite(orders->trailing_stop_points) || orders->trailing_stop_points < 0
        || (source_period != MINUTE && source_period != DAY)
        || (source_period == DAY && strategy_period != DAY)
        || strategy_period < source_period || !valid_period(strategy_period) || (breakout && !market)
        || start >= end || start % source_period != 0 || end % source_period != 0)
        return 1;
    int64_t previous_cutoff = start;
    for(const LabCutoff *step = cutoff; step; step = step->next) {
        if(!step->reject || step->time <= previous_cutoff || step->time >= end || step->time % DAY) return 1;
        previous_cutoff = step->time;
    }

    int64_t trading_start = start;
    if(orders->builder_execution && strategy_period <= DAY) {
        const size_t startup_bars = strategy_period == DAY ? 101 : 100;
        if(!market || market->count <= startup_bars) return 1;
        const int64_t first_day = (day_number(market->bars[startup_bars - 1].time) + 1) * DAY;
        if(trading_start < first_day) trading_start = first_day;
    }
    const size_t begin = lower_bound(source, count, trading_start), finish = lower_bound(source, count, end);
    if(begin >= finish) return 1;

    const bool identity_minutes = market && source_period == MINUTE && strategy_period == MINUTE &&
                                  market->bars == source && market->count == count;
    const size_t warmup = lab_graph_warmup();
    const int64_t first_bucket = bucket_start(source[begin].time, strategy_period);
    if(first_bucket == INT64_MIN) return 1;
    size_t warm_begin, preceding = 0, market_base = 0;
    if(market) {
        size_t first = lower_bound(market->bars, market->count, first_bucket);
        if(first >= market->count || market->bars[first].time != first_bucket) return 1;
        preceding = first < warmup + 2 ? first : warmup + 2;
        market_base = first - preceding;
        warm_begin = market->offsets[market_base];
    } else {
        warm_begin = lower_bound(source, begin + 1, first_bucket);
        while(warm_begin > 0 && preceding < warmup + 2) {
            int64_t before = bucket_start(source[warm_begin - 1].time, strategy_period);
            if(before == INT64_MIN) return 1;
            warm_begin = lower_bound(source, warm_begin, before);
            preceding++;
        }
    }
    const size_t warm_replayed = preceding <= warmup ? (preceding == 0 ? 0 : preceding - 1) : warmup;
    size_t capacity = market ? 0 : lab_market_capacity(source + warm_begin, finish - warm_begin, strategy_period);
    if(capacity > INT_MAX || capacity > SIZE_MAX / sizeof(LabBar)) return 1;
    LabBar *local_bars = market ? NULL : malloc(capacity * sizeof(*local_bars));
    if(!market && !local_bars) return 2;
    const LabBar *bars = market ? market->bars + market_base : local_bars;

    Account account;
    const LabBar *final = &source[finish - 1];
    const int64_t last_observation = source_period == MINUTE ? minute_end(final) : final->time;

    size_t length = 0, loop_begin = warm_begin;
    int64_t next_boundary = INT64_MIN;
    int64_t last_day = INT64_MIN, last_time = start;
    double last_bid;
#ifdef LAB_PAPER_TRADING_EXECUTOR
    if(resume) {
        if(checkpoint->start != start || checkpoint->next <= begin || checkpoint->next > finish ||
           checkpoint->market_base != market_base || !checkpoint->length || checkpoint->length > market->count - market_base ||
           source[checkpoint->next - 1].time != checkpoint->last_source ||
           market->bars[market_base + checkpoint->length - 1].time != bucket_start(checkpoint->last_source, strategy_period))
            return 2;
        account = checkpoint->account;
        account.risk = risk;
        account.orders = orders;
        account.observer = run_observer;
        account.trade = trade;
        length = checkpoint->length;
        loop_begin = checkpoint->next;
        last_day = checkpoint->last_day;
        last_time = checkpoint->last_time;
        last_bid = checkpoint->last_bid;
    } else
#endif
    {
        const double price_scale = pow(10, risk->digits);
        const double point = 1 / price_scale;
        account = (Account){ .risk = risk, .orders = orders, .observer = run_observer, .trade = trade, .point = point,
            .price_scale = price_scale, .spread = risk->spread_points * point, .fee_per_unit = account_fee_per_unit(risk, point),
            .balance = risk->deposit,
            .drawdown_factor = 1 - risk->max_drawdown_pct / 100, .day_factor = 1 - risk->max_daily_loss_pct / 100,
            .peak_trough = risk->deposit,
            .single_fixed = source_period == MINUTE && orders->max_positions == 1 && orders->trailing_stop_points == 0,
            .opening_r_target = orders->builder_execution && risk->stop_atr_multiple > 0 && risk->target_r_multiple > 0,
            .daily_range = orders->builder_execution && source_period == DAY,
            .day_equity = risk->deposit, .peak = risk->deposit, .report_peak = risk->deposit, .last_close.bar = INT64_MIN };
        if(account.observer && account.observer->initial_money) account.cash_units = *account.observer->initial_money;
        else if(risk->usd_account && !lab_money_units(risk->deposit, &account.cash_units)) account.money_failed = true;
        account.peak_units = account.trough_units = account.cash_units;
        if(risk->usd_account) account.worst = (LabDrawdownWitness){account.cash_units, account.cash_units};
        account.drawdown_floor = loss_floor(risk->deposit, risk->max_drawdown_pct, account.drawdown_factor);
        account.day_floor = loss_floor(risk->deposit, risk->max_daily_loss_pct, account.day_factor);
        account.floor = account_floor(&account);
        lab_graph_reset();
        last_bid = execution_open(&source[begin], source_period).open;
        if(!orders->builder_execution) record_equity(&account, start, last_bid, equity);
    }
    size_t next_check = loop_begin;
    const LabContext flat = { .entry_branch = -1, .bars_since_fill = -1 };
    const bool skip_flat_minutes = market && !breakout && source_period == MINUTE && strategy_period == HOUR;
    bool skip_halted_days = cutoff && !cutoff->preserve_halted_bars && market && !orders->builder_execution
        && source_period == MINUTE && strategy_period == HOUR;
#ifndef LAB_REPLAY
    const bool minute_signals = market && !orders->builder_execution && source_period == MINUTE && strategy_period == MINUTE;
    skip_halted_days |= minute_signals;
#endif
    const bool summary_ranges = account.observer && account.observer->allow_certified_ranges;
    const bool skip_observed_ranges = (!account.observer || summary_ranges)
        && (orders->batch_observed_minutes || (cutoff && cutoff->skip_observed_ranges))
        && market && account.single_fixed && !orders->builder_execution && strategy_period == HOUR;
    for(size_t i = loop_begin; i < finish; i++)
    {
        if(i >= next_check) {
            if(account.money_failed || !continue_run()) {
                free(local_bars);
                return 3;
            }
            next_check = i + 4096;
        }
        const LabBar *next = &source[i];
        const size_t previous = length;
        if(identity_minutes) length = i - market_base + 1;
        else if(market) {
            if(market_base + length < market->count && i == market->offsets[market_base + length]) length++;
        } else if(!aggregate_bar(local_bars, capacity, &length, &next_boundary, strategy_period, next)) {
            free(local_bars);
            return 1;
        }
        const bool new_bar = length != previous;
        const size_t index = length - 1;
        if(i < begin)
        {
            if(!breakout && new_bar && index >= preceding - warm_replayed && index < preceding)
                lab_graph_observe(bars, index, flat);
            if(skip_flat_minutes) i = market_bucket_end(market, market_base + length, begin) - 1;
            continue;
        }

        const LabBar opening = execution_open(next, source_period);
        const bool decision_bar = new_bar || i == begin;
        const int64_t day = day_number(opening.time);
        if(day != last_day)
        {
            if(!orders->builder_execution && last_day != INT64_MIN && last_time > start) {
                record_equity(&account, last_time, last_bid, equity);
#ifndef LAB_REPLAY
                if(orders->finish_halted_score && account.drawdown_halted && !account.open_count && !account.pending_count)
                    break;
#endif
            }
            while(cutoff && opening.time >= cutoff->time) {
                const bool rejected = cutoff->reject();
                cutoff = cutoff->next;
                if(rejected) {
                    free(local_bars);
                    return LAB_EARLY_REJECTED;
                }
            }
            account.day_equity = equity_at(&account, opening.open);
            if(account.observer && !account.open_count) {
                if(account.observer->mark) account.observer->mark(account.observer->context, opening.time, account.day_equity);
                if(account.observer->mark_money) observe_money(&account, opening.open, opening.time);
            }
            account.day_floor = loss_floor(account.day_equity, risk->max_daily_loss_pct, account.day_factor);
            account.floor = account_floor(&account);
            if(account.single_fixed && account.open_count) {
                account.positions[0].observed_low = INFINITY;
                account.positions[0].observed_high = -INFINITY;
            }
            account.day_halted = false;
            last_day = day;
        }
        if(skip_halted_days && account.drawdown_halted && !account.open_count && !account.pending_count) {
            const int64_t next_day = (day + 1) * DAY;
            const int64_t resume = cutoff && !cutoff->preserve_halted_bars && cutoff->collapse_flat_equity && cutoff->time > next_day
                ? cutoff->time : next_day;
            i += lower_bound(source + i + 1, finish - i - 1, resume);
            length = identity_minutes && (i + 1 < finish || finish == count)
                ? i + 1 - market_base : lower_bound(market->bars, market->count, resume) - market_base;
            last_time = minute_end(&source[i]);
            last_bid = source[i].close;
            continue;
        }
        const int64_t bucket = bars[index].time;
        if(decision_bar) expire_orders(&account, index, &opening);
        const CloseEvent observed_close = account.last_close;
        market_path(&account, opening.open, opening.open, opening.time, bucket, index);
        if(orders->builder_execution && decision_bar && opening.time < last_observation)
            record_equity(&account, opening.time, opening.open, equity);
        if(decision_bar || account.open_count || account.pending_count)
            decision(&account, bars, index, &opening, decision_bar, breakout, market_base + index, observed_close);

        bool observed_minute = false;
        size_t hour_end = 0;
        if(breakout && account.open_count == 0 && decision_bar && !orders->builder_execution) {
            const size_t following = market_base + index + 1;
            const size_t event = following < market->count ? breakout->next_entry[following] : market->count;
            const size_t target = event < market->count ? market->offsets[event] : finish;
            size_t stop = target < finish ? target : finish;
            if(stop > i + 1) {
                const int64_t tomorrow = (day + 1) * DAY;
                if(source[stop - 1].time >= tomorrow)
                    stop = i + 1 + lower_bound(source + i + 1, stop - i - 1, tomorrow);
                i = stop - 1;
                if(identity_minutes) length = stop - market_base;
                else while(market_base + length < market->count && market->offsets[market_base + length] <= i) length++;
                next = &source[i];
            }
        } else if(skip_flat_minutes && !account.open_count && !account.pending_count) {
            i = market_bucket_end(market, market_base + length, finish) - 1;
            next = &source[i];
        } else if(skip_observed_ranges && account.open_count && !account.pending_count &&
                  !account.day_halted && !account.drawdown_halted
#ifdef LAB_PAPER_TRADING_EXECUTOR
                  && bucket + strategy_period <= replay_take_profit_from
#endif
        ) {
            const Position *position = account.positions;
            hour_end = market_bucket_end(market, market_base + length, finish);
            if(orders->batch_observed_minutes && hour_end > next_check) hour_end = next_check;
            const size_t hour = market_base + index;
            const bool whole_hour = decision_bar && i == market->offsets[hour] &&
                                    hour_end == market_bucket_end(market, hour + 1, count);
            const bool inspect_hour = decision_bar && (!summary_ranges || whole_hour);
            bool skip_hour = inspect_hour && observed_price_range(position, &bars[index]);
            if(inspect_hour && !skip_hour && orders->scan_observed_hour) {
                uint8_t order = orders->extrema_order && whole_hour ? orders->extrema_order[hour] : 0;
                if(!summary_ranges || order) skip_hour = certified_price_range(&account, &bars[index], order);
            }
            if(skip_hour) {
                i = hour_end - 1;
                next = &source[i];
                observed_minute = true;
            } else {
                observed_minute = observed_price_range(position, next);
            }
        }
        if(source_period == MINUTE)
        {
            if(strategy_period == MINUTE && account.single_fixed && account.open_count && !account.pending_count &&
               !account.day_halted && !account.drawdown_halted && (!account.observer || summary_ranges)
#ifdef LAB_PAPER_TRADING_EXECUTOR
               && minute_end(next) < replay_take_profit_from
#endif
            )
                observed_minute = observed_price_range(account.positions, next);
            if(!observed_minute) minute_path(&account, source, next, bucket, index);
            if(orders->batch_observed_minutes && hour_end && account.open_count &&
               !account.day_halted && !account.drawdown_halted) {
                while(i + 1 < hour_end) {
                    while(i + 1 < hour_end && observed_price_range(account.positions, &source[i + 1])) i++;
                    if(i + 1 == hour_end || !orders->scan_observed_hour) break;
                    i++;
                    next = &source[i];
                    const LabBar intrahour = execution_open(next, MINUTE);
                    market_path(&account, intrahour.open, intrahour.open, intrahour.time, bucket, index);
                    minute_path(&account, source, next, bucket, index);
                    if(!account.open_count || account.day_halted || account.drawdown_halted) break;
                }
                next = &source[i];
            }
            last_time = minute_end(next);
            last_bid = next->close;
        }
        else
        {
            if(account.daily_range && account.open_count) {
                observe_daily_equity(&account, equity_at(&account, next->high));
                observe_daily_equity(&account, equity_at(&account, next->low));
                observe_daily_equity(&account, equity_at(&account, next->close));
                if(account.risk->usd_account) {
                    observe_money(&account, next->high, next->time);
                    observe_money(&account, next->low, next->time);
                    observe_money(&account, next->close, next->time);
                }
            }
            last_time = next->time;
            last_bid = next->open;
        }
#ifdef LAB_REPLAY
        if(!replay_forward && i + 1 == market_bucket_end(market, market_base + length, finish))
            replay_equity(bucket, equity_at(&account, last_bid), account.peak, account.drawdown);
#endif
    }

#ifdef LAB_REPLAY
    if(replay_forward) {
        if(account.money_failed) {
            free(local_bars);
            return 1;
        }
#ifdef LAB_PAPER_TRADING_EXECUTOR
        if(checkpoint && (!resume || checkpoint->next != finish)) {
            *checkpoint = (LabPaperEngine){ .account = account, .next = finish, .market_base = market_base,
                .length = length, .start = start, .last_source = final->time, .last_day = last_day,
                .last_time = last_time, .last_bid = last_bid };
            checkpoint->account.risk = NULL;
            checkpoint->account.orders = NULL;
            checkpoint->account.observer = NULL;
            checkpoint->account.trade = NULL;
        }
#endif
        ReplayQuote quote = { .bid = last_bid, .ask = close_quote(&account, -1, last_bid), .time = last_time };
        if(replay_latest_quote.time >= quote.time) quote = replay_latest_quote;
        double marked_equity = account.balance;
        int64_t marked_units = account.cash_units;
        for(size_t i = 0; i < orders->max_positions; i++) {
            const Position *position = &account.positions[i];
            if(!position->side) continue;
            const double unrealized = position_profit(&account, position, position->side > 0 ? quote.bid : quote.ask);
            marked_equity += unrealized;
            if(risk->usd_account) {
                int64_t units;
                if(!lab_money_units(unrealized, &units) || !lab_money_add(&marked_units, units)) {
                    free(local_bars);
                    return 1;
                }
            }
#ifdef LAB_PAPER_TRADING_EXECUTOR
            replay_open_commission(position->entry_fee);
#endif
            replay_position(position->entry_at, position->side, position->volume, position->entry, unrealized,
                            position->replay_id, position->initial_stop, account.fee_per_unit);
        }
        const double marked_drawdown = fmax(account.drawdown, risk->usd_account
            ? lab_drawdown_from_units(account.peak_units, marked_units, risk->max_drawdown_pct)
            : drawdown_pct(&account, marked_equity));
        replay_account(account.balance, marked_equity, marked_drawdown, quote);
        free(local_bars);
        return 0;
    }
    replay_finishing = true;
#endif
    if(account.observer) {
        if(account.observer->finish) account.observer->finish(account.observer->context, account.drawdown);
        if(!account.observer->include_liquidation) account.observer = NULL;
    }
    if(pre_liquidation_mark) {
        *pre_liquidation_mark = (LabPreLiquidationMark){.at = last_time, .open_positions = account.open_count,
            .balance = account.balance, .equity = equity_at(&account, last_bid), .observed = true};
    }
    close_all(&account, last_bid, last_time, bars[length - 1].time);
    record_equity(&account, orders->builder_execution ? last_time : end, last_bid, equity);
    free(local_bars);
    return account.money_failed ? 1 : 0;
}

#ifdef LAB_PAPER_TRADING_EXECUTOR
int lab_run_market_with_cutoff(const LabBar *source, size_t count, int source_period, int strategy_period,
                              int64_t start, int64_t end, const LabRisk *risk, const LabMarket *market,
                              const LabBreakout *breakout, const LabOrders *orders, const LabCutoff *cutoff,
                              void (*equity)(const LabEquity *), void (*trade)(const LabTrade *), bool (*continue_run)(void))
{
    return run_market_with_cutoff(source, count, source_period, strategy_period, start, end, risk, market, breakout,
                                  orders, cutoff, equity, trade, continue_run, NULL, false);
}

int lab_paper_engine_run(const LabBar *source, size_t count, int strategy_period, int64_t start, int64_t end,
                         const LabRisk *risk, const LabMarket *market, const LabOrders *orders,
                         void (*equity)(const LabEquity *), void (*trade)(const LabTrade *), bool (*continue_run)(void),
                         LabPaperEngine *state, bool resume)
{
    if(!state || !market || !replay_forward) return 1;
    if(!risk || !valid_risk(risk)) return 5;
    return run_market_with_cutoff(source, count, MINUTE, strategy_period, start, end, risk, market, NULL,
                                  orders, NULL, equity, trade, continue_run, state, resume);
}
#endif

int lab_run_market(const LabBar *source, size_t count, int source_period, int strategy_period,
                   int64_t start, int64_t end, const LabRisk *risk, const LabMarket *market, const LabBreakout *breakout,
                   const LabOrders *orders,
                   void (*equity)(const LabEquity *), void (*trade)(const LabTrade *), bool (*continue_run)(void))
{
    return lab_run_market_with_cutoff(source, count, source_period, strategy_period, start, end, risk, market, breakout,
                                     orders, NULL, equity, trade, continue_run);
}

int lab_run(const LabBar *source, size_t count, int source_period, int strategy_period,
            int64_t start, int64_t end, const LabRisk *risk,
            void (*equity)(const LabEquity *), void (*trade)(const LabTrade *), bool (*continue_run)(void))
{
    const LabOrders default_orders = { .max_positions = 1 };
    return lab_run_market(source, count, source_period, strategy_period, start, end, risk, NULL, NULL,
                          &default_orders, equity, trade, continue_run);
}
