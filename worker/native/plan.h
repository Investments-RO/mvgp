#ifndef STRATEGY_LAB_PLAN_H
#define STRATEGY_LAB_PLAN_H

#include "lab.h"

typedef struct LabPlan LabPlan;
struct LabCachedMarket;

typedef struct {
    int entry_period, exit_period, branch;
    bool same_bar_reentry;
} LabBreakoutRules;

LabPlan *lab_plan_prepare(const unsigned char *payload, size_t size);
enum { LAB_USE_BREAKOUT=1, LAB_USE_VOLATILITY=2, LAB_USE_GP_CACHE=4, LAB_USE_CLOSE_SMOOTHERS=8,
       LAB_SCAN_OBSERVED_HOUR=16, LAB_FINISH_HALTED_SCORE=32 };
int lab_plan_run_cached(LabPlan *plan, const LabBar *source, size_t count, int source_period, int strategy_period,
                        int64_t start, int64_t end, const LabRisk *risk, struct LabCachedMarket *shared,
                        unsigned optimizations, const LabCutoff *cutoff, void (*equity)(const LabEquity *),
                        void (*trade)(const LabTrade *), bool (*keep_running)(void));
void lab_plan_free(LabPlan *plan);
void lab_plan_activate(LabPlan *plan);
void lab_plan_set_commission_per_side(LabPlan *plan, double rate);
void lab_plan_set_drawdown_stop(LabPlan *plan, LabDrawdownStop *stop);
bool lab_plan_breakout(const LabPlan *plan, LabBreakoutRules *rules);
LabOrders lab_plan_orders(const LabPlan *plan);
unsigned int lab_plan_external_slots(const LabPlan *plan);
void lab_plan_attach(LabPlan *plan, unsigned int slot, const LabMarket *market);
void lab_plan_cache_volatility(LabPlan *plan, struct LabCachedMarket *shared);
void lab_plan_cache_gp_indicators(LabPlan *plan, struct LabCachedMarket *shared);
size_t lab_plan_max_formula_key_bytes(void);
void lab_plan_release_volatility(LabPlan *plan);
void lab_plan_build_volatility(const LabMarket *market, int period, double *values);
void lab_plan_build_atr_sma(const LabMarket *market, int period, double *values);

#endif
