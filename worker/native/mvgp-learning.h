#ifndef MVGP_LEARNING_H
#define MVGP_LEARNING_H

#include <json-c/json.h>
#include "mvgp-boost.h"
#include "mvgp-prediction.h"

enum { MVGP_LEARNING_FEATURES = MVGP_PREDICTION_FEATURES };
enum MvgpLearningArm { MVGP_LEARNING_NONE, MVGP_LEARNING_CONTROL, MVGP_LEARNING_GUIDED, MVGP_LEARNING_CONDITION_SAMPLE };
enum MvgpLearningLane { MVGP_LEARNING_BROAD, MVGP_LEARNING_MEDIUM, MVGP_LEARNING_FINE, MVGP_LEARNING_LANE_COUNT };
enum MvgpSkipAction { MVGP_SKIP_KEEP, MVGP_SKIP_SHADOW, MVGP_SKIP_COMPARE, MVGP_SKIP_COMPARE_HOLDOUT,
                      MVGP_SKIP_REPLACE, MVGP_SKIP_HOLDOUT };
enum MvgpSkipTag { MVGP_SKIP_UNTAGGED, MVGP_SKIP_MARKED, MVGP_SKIP_BASELINE, MVGP_SKIP_ALTERNATE,
                   MVGP_SKIP_USED, MVGP_SKIP_AUDIT, MVGP_SKIP_NO_ALTERNATE, MVGP_SKIP_IDENTICAL };

typedef struct {
    bool local_passed, final_passed, final_known, local_known;
    MvgpConditionVector conditions;
} MvgpLearningTrialOutcome;

typedef struct {
    double features[MVGP_LEARNING_FEATURES];
    uint64_t parent, parent_family;
} MvgpLearningRow;

typedef struct MvgpLearning MvgpLearning;
typedef struct MvgpLearningModel MvgpLearningModel;

MvgpLearning *mvgp_learning_open(size_t slots, const char *path, const char *generation, const char *evaluation_context,
                                 bool block_interval_midpoint);
void mvgp_learning_close(MvgpLearning *learning, bool save);
void mvgp_learning_boundary(MvgpLearning *learning, uint64_t now, size_t cpu_slots);
void mvgp_learning_checkpoint(MvgpLearning *learning, uint64_t now);
bool mvgp_learning_checkpoint_outcomes(MvgpLearning *learning);
const MvgpLearningModel *mvgp_learning_model(const MvgpLearning *learning, enum MvgpLearningLane lane);
const MvgpLearningModel *mvgp_learning_challenger(const MvgpLearning *learning, enum MvgpLearningLane lane);
const MvgpLearningModel *mvgp_learning_broad_shadow_model(const MvgpLearning *learning);
void mvgp_learning_predict(const MvgpLearningModel *model, const double *rows, size_t count, double *scores);
double mvgp_learning_repair_score(const MvgpLearningModel *model, const double *features, double *blocks_margin);
bool mvgp_learning_guides(const MvgpLearning *learning, enum MvgpLearningLane lane);
bool mvgp_learning_trial_lane(const MvgpLearning *learning, enum MvgpLearningLane lane);
void mvgp_learning_trial_pair(MvgpLearning *learning, enum MvgpLearningLane lane,
                             MvgpLearningTrialOutcome control, MvgpLearningTrialOutcome guided);
enum MvgpSkipAction mvgp_learning_broad_action(MvgpLearning *learning, double score, uint64_t random);
void mvgp_learning_broad_outcome(MvgpLearning *learning, enum MvgpSkipTag tag, MvgpLearningTrialOutcome verdict);
void mvgp_learning_broad_pair(MvgpLearning *learning, MvgpLearningTrialOutcome baseline, uint64_t baseline_cpu_ns,
                              MvgpLearningTrialOutcome alternate, uint64_t alternate_cpu_ns);
void mvgp_learning_broad_overhead(MvgpLearning *learning, uint64_t ns);
void mvgp_learning_broad_incomplete(MvgpLearning *learning);
MvgpLearningRow mvgp_learning_expand_legacy_row(const double features[MVGP_PREDICTION_BASE_FEATURES],
                                               uint64_t parent, uint64_t family);
MvgpLearningRow *mvgp_learning_slot(MvgpLearning *learning, size_t slot);
const MvgpLearningRow *mvgp_learning_read_slot(const MvgpLearning *learning, size_t slot);
bool mvgp_learning_restore_slot(MvgpLearning *learning, size_t slot, const MvgpLearningRow *row, uint64_t genome);
void mvgp_learning_local_outcome(MvgpLearning *learning, size_t slot, enum MvgpLearningArm arm,
                                 uint64_t genome, bool local_passed);
void mvgp_learning_final_outcome(MvgpLearning *learning, size_t slot, enum MvgpLearningArm arm,
                                 uint64_t genome, bool final_passed);
void mvgp_learning_condition_outcome(MvgpLearning *learning, size_t slot, enum MvgpLearningArm arm,
                                     uint64_t genome, const MvgpConditionVector *conditions);
void mvgp_learning_condition_years(MvgpLearning *learning, const int *years, size_t count);
json_object *mvgp_learning_prediction_report(const MvgpLearning *learning, enum MvgpLearningLane lane,
                                            size_t slot, bool challenger);
json_object *mvgp_learning_metrics(const MvgpLearning *learning);
void mvgp_learning_confidence(const MvgpLearning *learning, json_object *packet);

#endif
