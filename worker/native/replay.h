#ifndef STRATEGY_REPLAY_H
#define STRATEGY_REPLAY_H

#include "lab.h"

typedef struct {
    double bid, ask;
    int64_t time;
} ReplayQuote;

extern _Thread_local bool replay_single_unit, replay_forward;
extern _Thread_local bool replay_finishing;
extern _Thread_local int replay_exit_side;
extern _Thread_local ReplayQuote replay_latest_quote;
#ifdef LAB_PAPER_TRADING_EXECUTOR
extern _Thread_local uint32_t replay_take_profit_from, replay_lower_take_profit_from;
void replay_open_commission(double entry_fee);
#endif
double lab_plan_value(unsigned int node, int lag);
void replay_fill(int64_t time, int side, int branch, double price);
void replay_decision(const LabBar *bar, int64_t signal_time, int64_t execution_time,
                     size_t before, size_t after, size_t pending, bool requested, bool restricted);
void replay_equity(int64_t bar, double equity, double peak, double drawdown);
void replay_position(int64_t time, int side, double volume, double entry, double unrealized,
                     uint64_t id, double initial_stop, double fee_per_unit);
void replay_account(double balance, double equity, double drawdown, ReplayQuote quote);
#endif
