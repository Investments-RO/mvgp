#ifndef LAB_PAPER_ENGINE_H
#define LAB_PAPER_ENGINE_H

#include "lab.h"

typedef struct LabPaperEngine LabPaperEngine;

size_t lab_paper_engine_size(void);
int lab_paper_engine_run(const LabBar *source, size_t count, int strategy_period, int64_t start, int64_t end,
                         const LabRisk *risk, const LabMarket *market, const LabOrders *orders,
                         void (*equity)(const LabEquity *), void (*trade)(const LabTrade *), bool (*continue_run)(void),
                         LabPaperEngine *state, bool resume);

#endif
