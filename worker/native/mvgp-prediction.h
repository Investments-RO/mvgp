#ifndef MVGP_PREDICTION_H
#define MVGP_PREDICTION_H

#include "mvgp-boost.h"

enum {
    MVGP_CONDITION_PROFIT_BASE = 0,
    MVGP_CONDITION_TRADES_BASE = 16,
    MVGP_CONDITION_LOCAL_DRAWDOWN = 32,
    MVGP_CONDITION_LOCAL_COUNT = MVGP_CONDITION_LOCAL_DRAWDOWN + 1,
    MVGP_CONDITION_WF_POSITIVE = 33,
    MVGP_CONDITION_WF_DRAWDOWN = 34,
    MVGP_CONDITION_WF_STRESS = 35,
    MVGP_CONDITION_MC_SHUFFLE = 36,
    MVGP_CONDITION_MC_BLOCKS = 37,
    MVGP_CONDITION_HOLDOUT_PROFIT = 38,
    MVGP_CONDITION_HOLDOUT_TRADES = 39,
    MVGP_CONDITION_HOLDOUT_DRAWDOWN = 40,
    MVGP_CONDITIONS = 41,
    MVGP_PREDICTION_BASE_FEATURES = 37,
    MVGP_PREDICTION_MARGIN_OFFSET = 37,
    MVGP_PREDICTION_ACTIVE_OFFSET = 78,
    MVGP_PREDICTION_FEATURES = 119,
    MVGP_PREDICTION_TRAIN = 0,
    MVGP_PREDICTION_CALIBRATION = 1,
    MVGP_PREDICTION_VALIDATION = 2,
    MVGP_PREDICTION_FOLDS = 3,
    MVGP_PREDICTION_MAX_EXAMPLES = 148480
};

#define MVGP_LOCAL_CONDITION_MASK ((UINT64_C(1) << MVGP_CONDITION_LOCAL_COUNT) - 1)

typedef struct {
    uint64_t active, known, passed, exact;
    double margin[MVGP_CONDITIONS];
} MvgpConditionVector;

typedef struct {
    const double *features;
    const MvgpConditionVector *conditions;
    unsigned fold;
} MvgpPredictionExample;

typedef struct {
    uint64_t probability_known, margin_known;
    double probability[MVGP_CONDITIONS], margin[MVGP_CONDITIONS];
} MvgpConditionPrediction;

typedef struct {
    uint32_t known[MVGP_PREDICTION_FOLDS], passed[MVGP_PREDICTION_FOLDS], exact[MVGP_PREDICTION_FOLDS];
    uint32_t binary_fit_rows, margin_fit_rows;
    double brier, baseline_brier, calibration_error;
    double margin_mse, baseline_margin_mse, margin_mae, baseline_margin_mae;
    bool calibrated, margin_validated, binary_cuda, margin_cuda;
} MvgpConditionStats;

typedef struct MvgpPredictionModel MvgpPredictionModel;

/* Folds must already be disjoint by parent family. Unknown outcomes are masked. */
MvgpPredictionModel *mvgp_prediction_train(const MvgpPredictionExample *examples, size_t count,
                                          const MvgpBoostBackend *backend, bool allow_cpu);
void mvgp_prediction_free(MvgpPredictionModel *model);
void mvgp_prediction_predict(const MvgpPredictionModel *model, const double *features,
                             MvgpConditionPrediction *prediction);
/* A larger score means a smaller predicted deficit across selectable conditions. */
double mvgp_prediction_score(const MvgpPredictionModel *model, const double *features, double *blocks_margin);
uint64_t mvgp_prediction_scoring_mask(const MvgpPredictionModel *model);
uint64_t mvgp_prediction_active_mask(const MvgpPredictionModel *model);
const MvgpConditionStats *mvgp_prediction_stats(const MvgpPredictionModel *model, unsigned condition);
size_t mvgp_prediction_bytes(const MvgpPredictionModel *model);
bool mvgp_prediction_pack(const MvgpPredictionModel *model, void *data, size_t size);
MvgpPredictionModel *mvgp_prediction_unpack(const void *data, size_t size);

#endif
