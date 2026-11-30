#define _GNU_SOURCE
#include "mvgp-learning.h"
#include "mgen-cache-stream.h"
#include "mgen2.h"
#include "mvgp-gpu.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

enum { BUFFER_ROWS = 131072, RETAINED_POSITIVES = 1024, RETAINED_BLOCKS = 16384,
       FIRST_BATCH = 8192, NEW_ROWS = 2048, MIN_VALIDATION = 512,
       TRIAL_PAIRS_PER_LANE = 256, CONDITION_FIRST_BATCH = 1024 };
_Static_assert(BUFFER_ROWS + RETAINED_POSITIVES + RETAINED_BLOCKS <= MVGP_PREDICTION_MAX_EXAMPLES,
               "predictor input capacity");
_Static_assert(BUFFER_ROWS + RETAINED_POSITIVES <= MVGP_BOOST_MAX_ROWS, "booster input capacity");
enum LearningFold { FOLD_TRAINING, FOLD_PROMOTION, FOLD_CONFIDENCE, FOLD_COUNT };
enum LearningTarget { LEARNING_PTL, LEARNING_LOCAL, LEARNING_CONDITIONS, LEARNING_TARGET_COUNT };
enum ObservationOutcome { OBS_LOCAL_PASSED = 1, OBS_FINAL_KNOWN = 2, OBS_FINAL_PASSED = 4, OBS_LOCAL_KNOWN = 8 };
enum TrialState { TRIAL_WAITING, TRIAL_COMPARING, TRIAL_PROMOTED, TRIAL_RETAINED, TRIAL_REJECTED };
static const uint64_t train_interval = UINT64_C(300000000000);
static const uint64_t blocks_condition = UINT64_C(1) << MVGP_CONDITION_MC_BLOCKS;

typedef struct {
    MvgpLearningRow row;
    uint64_t genome;
    uint64_t outcomes;
    MvgpConditionVector conditions;
} Observation;

typedef struct {
    MvgpLearningRow row;
    size_t observation;
    uint64_t outcomes;
    MvgpConditionVector conditions;
} LearningSlot;

typedef struct {
    uint64_t reviewed, local_passed, final_reviewed, final_passed;
} Outcomes;

typedef struct {
    uint32_t local_passed, final_passed;
} TrialArm;

typedef struct {
    uint32_t pairs;
    TrialArm control, guided;
    uint32_t progress_compared, control_progress, guided_progress;
} TrialLane;

typedef struct {
    double promotion_precision, confidence;
    size_t samples;
    bool cuda;
    enum LearningTarget target;
    size_t fold_rows[FOLD_COUNT];
    const char *state;
} Validation;

struct MvgpLearningModel {
    MvgpBoostModel *legacy;
    MvgpPredictionModel *conditions;
};

typedef struct {
    MvgpLearningModel *model;
    Validation validation;
    uint64_t version;
    unsigned refs;
} ModelFit;

typedef struct {
    ModelFit *active, *challenger;
    TrialLane current, last;
    uint64_t last_version;
    enum TrialState last_state;
    bool announce;
} LearningLane;

enum BroadStage { BROAD_WAITING, BROAD_CALIBRATING, BROAD_SHADOW, BROAD_COMPARING, BROAD_ACTIVE, BROAD_RETAINED, BROAD_OBSERVED };
enum { BROAD_LOW_SCORES = TRIAL_PAIRS_PER_LANE / 5, BROAD_MAX_STALLED_GENERATIONS = 2048 };

typedef struct {
    uint64_t reviewed, local_passed, final_passed;
} BroadCounts;

typedef struct {
    uint64_t end_ns[2];
    uint32_t local_mask, final_mask;
} BroadPair;

typedef struct {
    uint64_t version, overhead_ns, pending_ns, incomplete, shadow_marked;
    uint32_t calibrated, pairs, no_alternate, identical, stage, stalled_generations;
    uint32_t cutoff_ties, cutoff_take, passive, target;
    double scores[TRIAL_PAIRS_PER_LANE];
    BroadCounts shadow, used, audit;
    BroadPair history[TRIAL_PAIRS_PER_LANE];
} BroadSkip;

typedef struct {
    uint64_t budget_ns;
    BroadCounts arm[2], total[2];
} BroadBudget;

struct MvgpLearning {
    pthread_t trainer;
    pthread_mutex_t lock;
    pthread_cond_t work;
    bool requested, busy, stopping, allow_cpu, dirty, round_changed;
    MvgpLearningModel *pending;
    MvgpPredictionModel *pending_diagnostic;
    ModelFit *latest, *broad_passive;
    ModelFit *diagnostic;
    LearningLane lanes[MVGP_LEARNING_LANE_COUNT];
    BroadSkip broad;
    enum MvgpSkipTag broad_shared;
    Validation pending_validation, measured_validation;
    const char *training_state;
    size_t head, count, retained_head, retained_count, blocks_head, blocks_count;
    uint64_t observed, last_trained, last_requested, versions, measured_version, dropped;
    uint64_t last_checkpoint, pending_observed;
    size_t restored_rows, fold_rows[FOLD_COUNT];
    int condition_years[16];
    size_t condition_year_count;
    bool block_interval_midpoint;
    char checkpoint[PATH_MAX], positive_checkpoint[PATH_MAX], generation[37], evaluation_context[65];
    Outcomes outcomes[2];
    Observation *ring, *retained, *blocks;
    uint64_t block_genomes[RETAINED_BLOCKS];
    size_t slots;
    LearningSlot samples[];
};

static const char *const learning_lane_names[] = {"broad", "medium", "fine"};
static const char *const trial_state_names[] = {"waiting", "comparing", "promoted", "retained", "rejected"};
static const char *const broad_stage_names[] = {"waiting_model", "calibrating", "shadow", "comparing", "active", "retained", "shadow_complete"};

MvgpLearningRow mvgp_learning_expand_legacy_row(const double features[MVGP_PREDICTION_BASE_FEATURES],
                                               uint64_t parent, uint64_t family)
{
    MvgpLearningRow row = {.parent = parent, .parent_family = family};
    memcpy(row.features, features, MVGP_PREDICTION_BASE_FEATURES * sizeof(*features));
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) row.features[MVGP_PREDICTION_MARGIN_OFFSET + i] = NAN;
    return row;
}

static const char *target_name(enum LearningTarget target)
{
    return target == LEARNING_CONDITIONS ? "condition_progress" :
           target == LEARNING_LOCAL ? "local_eligibility" : "ptl_eligibility";
}

static BroadBudget broad_budget(const BroadSkip *broad)
{
    BroadBudget budget = {0};
    if(!broad->pairs) return budget;
    const BroadPair *last = &broad->history[broad->pairs - 1];
    budget.budget_ns = last->end_ns[0] < last->end_ns[1] ? last->end_ns[0] : last->end_ns[1];
    for(unsigned arm = 0; arm < 2; arm++) {
        for(size_t i = 0; i < broad->pairs; i++) {
            budget.total[arm].reviewed++;
            budget.total[arm].local_passed += (broad->history[i].local_mask >> arm) & 1u;
            budget.total[arm].final_passed += (broad->history[i].final_mask >> arm) & 1u;
            if(broad->history[i].end_ns[arm] <= budget.budget_ns) budget.arm[arm] = budget.total[arm];
        }
    }
    return budget;
}

static bool broad_wins(const BroadSkip *broad)
{
    const BroadBudget matched = broad_budget(broad);
    const BroadPair *last = &broad->history[TRIAL_PAIRS_PER_LANE - 1];
    const bool local = broad->target != LEARNING_PTL;
    const uint64_t total_base = local ? matched.total[0].local_passed : matched.total[0].final_passed;
    const uint64_t total_alternate = local ? matched.total[1].local_passed : matched.total[1].final_passed;
    const uint64_t budget_base = local ? matched.arm[0].local_passed : matched.arm[0].final_passed;
    const uint64_t budget_alternate = local ? matched.arm[1].local_passed : matched.arm[1].final_passed;
    return !broad->passive && broad->pairs == TRIAL_PAIRS_PER_LANE && !broad->incomplete && !broad->pending_ns &&
           broad->pairs > broad->no_alternate + broad->identical &&
           last->end_ns[1] <= last->end_ns[0] && total_alternate > total_base && budget_alternate > budget_base;
}

static void broad_stage(MvgpLearning *learning, enum BroadStage stage)
{
    BroadSkip *broad = &learning->broad;
    broad->stage = stage;
    learning->round_changed = learning->dirty = true;
    const BroadBudget matched = broad_budget(broad);
    const double threshold = broad->calibrated == TRIAL_PAIRS_PER_LANE ? broad->scores[BROAD_LOW_SCORES - 1] : NAN;
    fprintf(stderr, "mvGP broad-skip generation=%s context=%s version=%" PRIu64
            " stage=%s passive=%u calibration=%u threshold=%.9g marked=%" PRIu64 " shadow=%" PRIu64 " shadow_local=%" PRIu64
            " shadow_final=%" PRIu64 " pairs=%u no_alternate=%u identical=%u incomplete=%" PRIu64
            " overhead_ns=%" PRIu64 " common_ns=%" PRIu64 " baseline_n=%" PRIu64
            " alternate_n=%" PRIu64 " baseline_final=%" PRIu64 " alternate_final=%" PRIu64
            " baseline_total_ns=%" PRIu64 " alternate_total_ns=%" PRIu64
            " baseline_total_final=%" PRIu64 " alternate_total_final=%" PRIu64 "\n",
            learning->generation, learning->evaluation_context, broad->version, broad_stage_names[stage],
            broad->passive, broad->calibrated, threshold, broad->shadow_marked, broad->shadow.reviewed,
            broad->shadow.local_passed, broad->shadow.final_passed, broad->pairs, broad->no_alternate,
            broad->identical, broad->incomplete, broad->overhead_ns, matched.budget_ns,
            matched.arm[0].reviewed, matched.arm[1].reviewed, matched.arm[0].final_passed, matched.arm[1].final_passed,
            broad->pairs ? broad->history[broad->pairs - 1].end_ns[0] : 0,
            broad->pairs ? broad->history[broad->pairs - 1].end_ns[1] : 0,
            matched.total[0].final_passed, matched.total[1].final_passed);
}

static int broad_score_order(const void *left, const void *right)
{
    const double a = *(const double *)left, b = *(const double *)right;
    return (a > b) - (a < b);
}

static void reset_broad_model(MvgpLearning *learning, const ModelFit *fit, bool passive)
{
    learning->broad = (BroadSkip){.version = fit->version, .passive = passive, .target = fit->validation.target};
    broad_stage(learning, BROAD_CALIBRATING);
}

static ModelFit *new_fit(MvgpLearningModel *model, Validation validation, uint64_t version)
{
    ModelFit *fit = malloc(sizeof(*fit));
    if(fit) *fit = (ModelFit){.model = model, .validation = validation, .version = version, .refs = 1};
    return fit;
}

static void free_learning_model(MvgpLearningModel *model)
{
    if(!model) return;
    mvgp_boost_free(model->legacy);
    mvgp_prediction_free(model->conditions);
    free(model);
}

static void release_fit(ModelFit *fit)
{
    if(fit && !--fit->refs) {
        free_learning_model(fit->model);
        free(fit);
    }
}

static void set_fit(ModelFit **slot, ModelFit *fit)
{
    if(fit) fit->refs++;
    release_fit(*slot);
    *slot = fit;
}

static void configure_broad_model(MvgpLearning *learning)
{
    LearningLane *lane = &learning->lanes[MVGP_LEARNING_BROAD];
    if(lane->active) {
        if(learning->broad_passive) {
            if(learning->broad.stage != BROAD_OBSERVED) broad_stage(learning, (enum BroadStage)learning->broad.stage);
            set_fit(&learning->broad_passive, NULL);
        }
        if(learning->broad.passive || learning->broad.version != lane->active->version)
            reset_broad_model(learning, lane->active, false);
    } else if(!learning->broad_passive) {
        ModelFit *ready = lane->challenger ? lane->challenger : learning->latest;
        if(ready) {
            set_fit(&learning->broad_passive, ready);
            reset_broad_model(learning, ready, true);
        }
    }
}

static void merge_conditions(MvgpConditionVector *destination, const MvgpConditionVector *source);

static MvgpConditionVector block_measurement(const MvgpConditionVector *source)
{
    MvgpConditionVector measurement = {.active = source->active & blocks_condition,
        .known = source->known & blocks_condition, .passed = source->passed & blocks_condition,
        .exact = source->exact & blocks_condition};
    measurement.margin[MVGP_CONDITION_MC_BLOCKS] = source->margin[MVGP_CONDITION_MC_BLOCKS];
    return measurement;
}

static void retain_exact_blocks(MvgpLearning *learning, const MvgpLearningRow *row, uint64_t genome,
                                const MvgpConditionVector *conditions)
{
    if(!(conditions->active & conditions->exact & blocks_condition)) return;
    const MvgpConditionVector measurement = block_measurement(conditions);
    for(size_t i = 0; i < learning->blocks_count; i++) {
        if(learning->block_genomes[i] != genome) continue;
        Observation *record = &learning->blocks[i];
        if(measurement.known && !record->conditions.known) {
            record->conditions = measurement;
            learning->dirty = true;
        }
        return;
    }
    learning->blocks[learning->blocks_head] = (Observation){.row = *row, .genome = genome, .conditions = measurement};
    learning->block_genomes[learning->blocks_head] = genome;
    learning->blocks_head = (learning->blocks_head + 1) % RETAINED_BLOCKS;
    if(learning->blocks_count < RETAINED_BLOCKS) learning->blocks_count++;
    learning->dirty = true;
}

#include "mvgp-learning-checkpoint.inc"

typedef struct {
    enum LearningFold fold;
    bool excluded, condition_excluded;
    unsigned targets;
} FoldRow;

typedef struct {
    size_t rows[FOLD_COUNT], passed[FOLD_COUNT];
} LearningCohort;

typedef struct {
    uint64_t genome;
    size_t row;
    bool parent;
} FoldGenome;

static enum LearningFold parent_fold(const MvgpLearningRow *row)
{
    uint64_t key = row->parent_family ? row->parent_family : row->parent;
    key = (key ^ (key >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    key = (key ^ (key >> 27)) * UINT64_C(0x94d049bb133111eb);
    const unsigned bucket = (key ^ (key >> 31)) & 7u;
    if(bucket == 6) return FOLD_PROMOTION;
    if(bucket == 7) return FOLD_CONFIDENCE;
    return FOLD_TRAINING;
}

static int compare_genomes(const void *a, const void *b)
{
    const FoldGenome *left = a, *right = b;
    if(left->genome != right->genome) return (left->genome > right->genome) - (left->genome < right->genome);
    return (left->row > right->row) - (left->row < right->row);
}

static void exclude_fold_conflicts(const FoldGenome *keys, size_t count, FoldRow *rows,
                                   size_t end_base, bool conditional)
{
    for(size_t first = 0, end; first < count; first = end) {
        unsigned roles = 0, parent_roles = 0;
        for(end = first; end < count && keys[end].genome == keys[first].genome; end++) {
            const FoldGenome *key = &keys[end];
            if(!conditional && key->row >= end_base) continue;
            const unsigned role = 1u << rows[key->row].fold;
            roles |= role;
            if(key->parent) parent_roles |= role;
        }
        if(!(roles & (roles - 1))) continue;
        const unsigned retained = parent_roles & (parent_roles - 1) ? 0 : parent_roles;
        for(size_t i = first; i < end; i++) {
            FoldRow *row = &rows[keys[i].row];
            if(retained & (1u << row->fold)) continue;
            if(conditional) row->condition_excluded = true;
            else if(keys[i].row < end_base) row->excluded = true;
        }
    }
}

static bool assign_folds(Observation *observed, size_t recent, size_t end_base, size_t count, FoldRow *rows,
                         LearningCohort cohorts[LEARNING_TARGET_COUNT])
{
    FoldGenome *keys = malloc(2 * count * sizeof(*keys));
    if(!keys) return false;
    size_t used = 0;
    for(size_t i = 0; i < count; i++) {
        rows[i] = (FoldRow){.fold = parent_fold(&observed[i].row)};
        if(i >= recent && i < end_base && rows[i].fold != FOLD_TRAINING) {
            rows[i].excluded = true;
            continue;
        }
        keys[used++] = (FoldGenome){.genome = observed[i].row.parent, .row = i, .parent = true};
        keys[used++] = (FoldGenome){.genome = observed[i].genome, .row = i};
    }
    qsort(keys, used, sizeof(*keys), compare_genomes);
    exclude_fold_conflicts(keys, used, rows, end_base, false);
    if(count > end_base) exclude_fold_conflicts(keys, used, rows, end_base, true);
    uint64_t previous[LEARNING_TARGET_COUNT] = {0};
    bool seen[LEARNING_TARGET_COUNT] = {0};
    size_t condition_row = 0;
    for(size_t i = 0; i < used; i++) {
        if(keys[i].parent) continue;
        const size_t index = keys[i].row;
        FoldRow *row = &rows[index];
        const Observation *record = &observed[index];
        const uint64_t outcomes = record->outcomes;
        unsigned available = 0;
        if(index < end_base && !row->excluded) {
            if(outcomes & OBS_FINAL_KNOWN) available |= 1u << LEARNING_PTL;
            if(index < recent && (outcomes & OBS_LOCAL_KNOWN)) available |= 1u << LEARNING_LOCAL;
        }
        const bool condition_excluded = count > end_base ? row->condition_excluded : row->excluded;
        if(!condition_excluded && (record->conditions.known | record->conditions.exact))
            available |= 1u << LEARNING_CONDITIONS;
        for(unsigned target = 0; target < LEARNING_TARGET_COUNT; target++) {
            if(!(available & (1u << target))) continue;
            if(seen[target] && keys[i].genome == previous[target]) {
                if(target == LEARNING_CONDITIONS && row->fold == rows[condition_row].fold) {
                    MvgpConditionVector *current = &observed[condition_row].conditions;
                    const bool retained_positive = index >= recent && index < end_base;
                    const uint64_t allowed = retained_positive ? UINT64_MAX : record->conditions.exact & blocks_condition;
                    const uint64_t new_exact = record->conditions.exact & ~current->exact & allowed;
                    const uint64_t new_known = record->conditions.known & (~current->known | new_exact) & allowed;
                    if(new_exact || new_known) {
                        MvgpConditionVector measurement = record->conditions;
                        measurement.active &= allowed;
                        measurement.known = new_known;
                        measurement.passed &= new_known;
                        measurement.exact = new_exact;
                        merge_conditions(current, &measurement);
                    }
                }
                continue;
            }
            previous[target] = keys[i].genome;
            seen[target] = true;
            if(target == LEARNING_CONDITIONS) condition_row = index;
            row->targets |= 1u << target;
            cohorts[target].rows[row->fold]++;
            cohorts[target].passed[row->fold] += (outcomes & (target == LEARNING_LOCAL ? OBS_LOCAL_PASSED : OBS_FINAL_PASSED)) != 0;
        }
    }
    free(keys);
    return true;
}

typedef struct { double predicted, actual; size_t order; } Ranked;

static int compare_prediction(const void *a, const void *b)
{
    const Ranked *left = a, *right = b;
    if(left->predicted > right->predicted) return -1;
    if(left->predicted < right->predicted) return 1;
    return (left->order > right->order) - (left->order < right->order);
}

static double top_precision(const double *predictions, const double *actual, Ranked *ranked,
                            size_t count, size_t total_passed, bool *selection_lift)
{
    for(size_t i = 0; i < count; i++) {
        if(!isfinite(predictions[i])) return -INFINITY;
        ranked[i] = (Ranked){predictions[i], actual[i], i};
    }
    qsort(ranked, count, sizeof(*ranked), compare_prediction);
    const size_t top = (count + 4) / 5;
    if(selection_lift) {
        const double cutoff = ranked[top - 1].predicted;
        size_t above = 0, tied = 0;
        uint64_t passed_above = 0, passed_tied = 0;
        while(above < count && ranked[above].predicted > cutoff) {
            passed_above += ranked[above].actual == 1;
            above++;
        }
        while(above + tied < count && ranked[above + tied].predicted == cutoff) {
            passed_tied += ranked[above + tied].actual == 1;
            tied++;
        }
        const uint64_t positives = passed_above * tied + passed_tied * (top - above);
        const uint64_t slots = (uint64_t)top * tied;
        *selection_lift = positives * count > slots * total_passed;
        return 100.0 * positives / slots;
    }
    size_t passed = 0;
    for(size_t i = 0; i < top; i++) passed += ranked[i].actual == 1;
    return 100.0 * passed / top;
}

static void predict_boost(const MvgpBoostModel *model, const double *rows, size_t count, size_t stride, double *scores)
{
    if(model && model->features == stride && mvgp_gpu_boost_predict(model, rows, count, scores)) return;
    if(model && model->features && model->features < stride && count >= 128 && mvgp_gpu_boost_backend() &&
       count <= SIZE_MAX / sizeof(double) / model->features) {
        const size_t width = model->features;
        double *packed = malloc(count * width * sizeof(*packed));
        if(packed) {
            for(size_t i = 0; i < count; i++)
                memcpy(packed + i * width, rows + i * stride, width * sizeof(*packed));
            const bool predicted = mvgp_gpu_boost_predict(model, packed, count, scores);
            free(packed);
            if(predicted) return;
        }
    }
    for(size_t i = 0; i < count; i++)
        scores[i] = mvgp_boost_predict(model, rows + i * stride);
}

void mvgp_learning_predict(const MvgpLearningModel *model, const double *rows, size_t count, double *scores)
{
    if(model && model->conditions) {
        for(size_t i = 0; i < count; i++)
            scores[i] = mvgp_prediction_score(model->conditions, rows + i * MVGP_LEARNING_FEATURES, NULL);
    } else {
        predict_boost(model ? model->legacy : NULL, rows, count, MVGP_LEARNING_FEATURES, scores);
    }
}

double mvgp_learning_repair_score(const MvgpLearningModel *model, const double *features, double *blocks_margin)
{
    if(model && model->conditions) return mvgp_prediction_score(model->conditions, features, blocks_margin);
    *blocks_margin = NAN;
    double score;
    mvgp_learning_predict(model, features, 1, &score);
    return score;
}

static bool trainable(const LearningCohort *cohort)
{
    const size_t training = cohort->rows[FOLD_TRAINING], promotion = cohort->rows[FOLD_PROMOTION];
    return training >= FIRST_BATCH / 2 && promotion >= MIN_VALIDATION && cohort->rows[FOLD_CONFIDENCE] >= MIN_VALIDATION &&
           cohort->passed[FOLD_TRAINING] && cohort->passed[FOLD_TRAINING] < training &&
           cohort->passed[FOLD_PROMOTION] && cohort->passed[FOLD_PROMOTION] < promotion;
}

static MvgpBoostModel *train_binary(const Observation *observed, size_t count, const FoldRow *folds,
                                    const LearningCohort *cohort, bool allow_cpu, Validation *result)
{
    double *rows = NULL, *labels = NULL, *scores = NULL;
    Ranked *ranked = NULL;
    MvgpBoostModel *model = NULL;
    memcpy(result->fold_rows, cohort->rows, sizeof(result->fold_rows));
    if(!trainable(cohort)) {
        result->state = "insufficient_independent_sample";
        goto done;
    }
    const size_t training = result->fold_rows[FOLD_TRAINING];
    const size_t promotion = result->fold_rows[FOLD_PROMOTION], confidence = result->fold_rows[FOLD_CONFIDENCE];
    const size_t validation = promotion + confidence, selected = training + validation;
    const size_t features = MVGP_PREDICTION_BASE_FEATURES;
    rows = malloc(selected * features * sizeof(*rows));
    labels = malloc(selected * sizeof(*labels));
    scores = malloc(validation * sizeof(*scores));
    ranked = malloc(validation * sizeof(*ranked));
    if(!rows || !labels || !scores || !ranked) goto done;
    size_t offsets[FOLD_COUNT] = {0, training, training + promotion};
    for(size_t i = 0; i < count; i++) {
        if(!(folds[i].targets & (1u << result->target))) continue;
        const size_t slot = offsets[folds[i].fold]++;
        memcpy(rows + slot * features, observed[i].row.features, features * sizeof(*rows));
        labels[slot] = (observed[i].outcomes & (result->target == LEARNING_LOCAL ? OBS_LOCAL_PASSED : OBS_FINAL_PASSED)) != 0;
    }
    const MvgpBoostBackend *backend = mvgp_gpu_boost_backend();
    if(!backend && !allow_cpu) goto done;
    const MvgpBoostParams params = {.rounds = 64, .depth = 4, .bins = 64, .min_child = 16,
                                    .learning_rate = 0.05, .lambda = 1};
    model = mvgp_boost_train(rows, labels, training, features, &params, backend);
    if(!model && backend && allow_cpu) {
        backend = NULL;
        model = mvgp_boost_train(rows, labels, training, features, &params, NULL);
    }
    if(!model) goto done;
    const double *validation_rows = rows + training * features;
    const double *validation_labels = labels + training;
    predict_boost(model, validation_rows, validation, features, scores);
    bool selection_lift = false;
    const double candidate = top_precision(scores, validation_labels, ranked, promotion, cohort->passed[FOLD_PROMOTION], &selection_lift);
    const double measured = top_precision(scores + promotion, validation_labels + promotion, ranked, confidence, 0, NULL);
    if(isfinite(candidate) && isfinite(measured)) {
        result->promotion_precision = candidate;
        result->confidence = measured;
        result->samples = (confidence + 4) / 5;
        result->cuda = backend != NULL;
        result->state = selection_lift ? "evaluated" : "no_selection_lift";
        if(selection_lift) goto done;
    }
    mvgp_boost_free(model);
    model = NULL;
done:
    free(ranked);
    free(scores);
    free(labels);
    free(rows);
    return model;
}

static MvgpPredictionModel *train_conditions(const Observation *observed, size_t count, const FoldRow *folds, bool allow_cpu)
{
    MvgpPredictionExample *examples = malloc(count * sizeof(*examples));
    if(!examples) return NULL;
    size_t used = 0;
    for(size_t i = 0; i < count; i++) {
        if(!(folds[i].targets & (1u << LEARNING_CONDITIONS))) continue;
        examples[used++] = (MvgpPredictionExample){observed[i].row.features,
                                                  &observed[i].conditions, (unsigned)folds[i].fold};
    }
    MvgpPredictionModel *conditions = used ? mvgp_prediction_train(examples, used, mvgp_gpu_boost_backend(), allow_cpu) : NULL;
    free(examples);
    if(conditions && !mvgp_prediction_scoring_mask(conditions)) {
        mvgp_prediction_free(conditions);
        conditions = NULL;
    }
    return conditions;
}

static MvgpLearningModel *train(Observation *observed, size_t recent, size_t end_base, size_t count,
                                bool allow_cpu, bool has_ptl, Validation *result, MvgpPredictionModel **diagnostic)
{
    FoldRow *folds = malloc(count * sizeof(*folds));
    if(!folds) return NULL;
    MvgpBoostModel *legacy = NULL;
    MvgpPredictionModel *conditions = NULL;
    LearningCohort cohorts[LEARNING_TARGET_COUNT] = {0};
    if(assign_folds(observed, recent, end_base, count, folds, cohorts)) {
        const bool ptl = trainable(&cohorts[LEARNING_PTL]);
        if(ptl || has_ptl) {
            result->target = LEARNING_PTL;
            legacy = train_binary(observed, count, folds, &cohorts[LEARNING_PTL], allow_cpu, result);
        }
        conditions = train_conditions(observed, count, folds, allow_cpu);
        if(legacy || has_ptl) {
            *diagnostic = conditions;
            conditions = NULL;
        } else if(conditions) {
            *result = (Validation){.state = "evaluated", .target = LEARNING_CONDITIONS,
                                   .samples = cohorts[LEARNING_CONDITIONS].rows[FOLD_CONFIDENCE]};
            memcpy(result->fold_rows, cohorts[LEARNING_CONDITIONS].rows, sizeof(result->fold_rows));
        } else if(!ptl) {
            result->target = LEARNING_LOCAL;
            legacy = train_binary(observed, count, folds, &cohorts[LEARNING_LOCAL], allow_cpu, result);
        }
    }
    free(folds);
    if(!conditions && !legacy) return NULL;
    MvgpLearningModel *model = malloc(sizeof(*model));
    if(model) *model = (MvgpLearningModel){.legacy = legacy, .conditions = conditions};
    else {
        mvgp_boost_free(legacy);
        mvgp_prediction_free(conditions);
        result->state = "training_failed";
    }
    return model;
}

static void copy_ring(Observation *copy, const Observation *ring, size_t capacity, size_t head, size_t count)
{
    const size_t start = (head + capacity - count) % capacity;
    const size_t first = capacity - start < count ? capacity - start : count;
    memcpy(copy, ring + start, first * sizeof(*copy));
    memcpy(copy + first, ring, (count - first) * sizeof(*copy));
}

static void *trainer(void *context)
{
    MvgpLearning *learning = context;
    pthread_setname_np(pthread_self(), "mvgp-boost");
    setpriority(PRIO_PROCESS, 0, 5);
    pthread_mutex_lock(&learning->lock);
    while(!learning->stopping) {
        while(!learning->requested && !learning->stopping) pthread_cond_wait(&learning->work, &learning->lock);
        if(learning->stopping) break;
        const size_t recent = learning->count, retained = learning->retained_count;
        const size_t end_base = recent + retained, count = end_base + learning->blocks_count;
        Observation *copy = malloc(count * sizeof(*copy));
        if(copy) {
            copy_ring(copy, learning->ring, BUFFER_ROWS, learning->head, recent);
            memcpy(copy + recent, learning->retained, retained * sizeof(*copy));
            copy_ring(copy + end_base, learning->blocks, RETAINED_BLOCKS, learning->blocks_head, learning->blocks_count);
        }
        const bool allow_cpu = learning->allow_cpu;
        const bool has_ptl = learning->latest && learning->latest->validation.target == LEARNING_PTL;
        const uint64_t observed = learning->observed;
        learning->requested = false;
        pthread_mutex_unlock(&learning->lock);

        Validation validation = {.state = "training_failed"};
        MvgpPredictionModel *diagnostic = NULL;
        MvgpLearningModel *model = copy ? train(copy, recent, end_base, count, allow_cpu, has_ptl, &validation, &diagnostic) : NULL;
        free(copy);

        pthread_mutex_lock(&learning->lock);
        learning->pending = model;
        learning->pending_diagnostic = diagnostic;
        learning->pending_validation = validation;
        learning->pending_observed = observed;
        learning->busy = false;
    }
    pthread_mutex_unlock(&learning->lock);
    return NULL;
}

static bool apply_training_result(MvgpLearning *learning)
{
    const Validation result = learning->pending_validation;
    if(!result.state) return false;
    learning->last_trained = learning->pending_observed;
    learning->pending_validation = (Validation){0};
    learning->training_state = result.state;
    memcpy(learning->fold_rows, result.fold_rows, sizeof(learning->fold_rows));
    if(result.samples) {
        learning->measured_validation = result;
        learning->measured_version = ++learning->versions;
    }
    if(learning->pending && learning->latest && learning->latest->validation.target == LEARNING_PTL &&
       result.target != LEARNING_PTL) {
        free_learning_model(learning->pending);
        learning->pending = NULL;
    }
    if(learning->pending_diagnostic) {
        MvgpPredictionModel *conditions = learning->pending_diagnostic;
        learning->pending_diagnostic = NULL;
        MvgpLearningModel *model = malloc(sizeof(*model));
        if(model) {
            *model = (MvgpLearningModel){.conditions = conditions};
            ModelFit *fit = new_fit(model, (Validation){.target = LEARNING_CONDITIONS}, learning->versions + 1);
            if(fit) {
                learning->versions++;
                release_fit(learning->diagnostic);
                learning->diagnostic = fit;
            } else free_learning_model(model);
        } else mvgp_prediction_free(conditions);
    }
    if(learning->pending) {
        ModelFit *fit = new_fit(learning->pending, result, learning->measured_version);
        if(fit) {
            release_fit(learning->latest);
            learning->latest = fit;
        } else {
            free_learning_model(learning->pending);
            learning->training_state = "training_failed";
        }
        learning->pending = NULL;
    }
    return true;
}

static bool fit_can_replace(const ModelFit *candidate, const ModelFit *active)
{
    if(!active) return true;
    if(candidate->version <= active->version) return false;
    if(candidate->validation.target == LEARNING_PTL) return true;
    if(active->validation.target == LEARNING_PTL) return false;
    return candidate->validation.target == LEARNING_CONDITIONS || active->validation.target == LEARNING_LOCAL;
}

static ModelFit *available_fit(const MvgpLearning *learning, const LearningLane *lane)
{
    ModelFit *latest = learning->latest;
    return latest && latest->version > lane->last_version && fit_can_replace(latest, lane->active) ? latest : NULL;
}

static int compare_condition_progress(const MvgpLearningTrialOutcome *control,
                                      const MvgpLearningTrialOutcome *guided, uint64_t scoring_mask, bool *comparable)
{
    const MvgpConditionVector *a = &control->conditions, *b = &guided->conditions;
    const uint64_t active = a->active & b->active & scoring_mask;
    const uint64_t known = active & a->known & b->known;
    const uint64_t exact = active & a->exact & b->exact;
    *comparable = known || exact;
    const uint64_t improved = known & b->passed & ~a->passed;
    const uint64_t regressed = known & a->passed & ~b->passed;
    if(improved || regressed) return improved && !regressed ? 1 : regressed && !improved ? -1 : 0;
    if(!exact) return 0;
    double worst[2] = {0}, total[2] = {0};
    size_t measured = 0;
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) {
        if(!(exact & (UINT64_C(1) << i)) || !isfinite(a->margin[i]) || !isfinite(b->margin[i])) continue;
        const double margins[2] = {a->margin[i], b->margin[i]};
        for(unsigned arm = 0; arm < 2; arm++) {
            const double deficit = fmin(4.0, fmax(0.0, -margins[arm]));
            worst[arm] = fmax(worst[arm], deficit);
            total[arm] += deficit;
        }
        measured++;
    }
    if(!measured) return 0;
    const double improvement = worst[0] + 0.25 * total[0] / measured -
                               worst[1] - 0.25 * total[1] / measured;
    return improvement > 0.005 ? 1 : improvement < -0.005 ? -1 : 0;
}

static bool condition_trial_improved(const TrialLane *trial)
{
    if(trial->guided.final_passed != trial->control.final_passed)
        return trial->guided.final_passed > trial->control.final_passed;
    const double decisive = trial->control_progress + trial->guided_progress;
    if(decisive < 16 || trial->guided.local_passed < trial->control.local_passed) return false;
    const double z = 1.6448536269514722, rate = trial->guided_progress / decisive;
    const double lower = (rate + z * z / (2 * decisive) -
        z * sqrt(rate * (1 - rate) / decisive + z * z / (4 * decisive * decisive))) / (1 + z * z / decisive);
    return lower > 0.5;
}

static bool finish_trials(MvgpLearning *learning)
{
    bool finished = false;
    BroadSkip *broad = &learning->broad;
    if(broad->stage == BROAD_COMPARING && broad->pairs == TRIAL_PAIRS_PER_LANE) {
        broad_stage(learning, broad_wins(broad) ? BROAD_ACTIVE : BROAD_RETAINED);
        finished = true;
    }
    for(unsigned i = 0; i < MVGP_LEARNING_LANE_COUNT; i++) {
        LearningLane *lane = &learning->lanes[i];
        if(!lane->challenger || lane->current.pairs < TRIAL_PAIRS_PER_LANE) continue;
        const TrialLane result = lane->current;
        const bool improved = lane->challenger->validation.target == LEARNING_CONDITIONS
            ? condition_trial_improved(&result) : lane->challenger->validation.target == LEARNING_LOCAL
            ? result.guided.local_passed > result.control.local_passed
            : result.guided.final_passed > result.control.final_passed;
        if(improved && fit_can_replace(lane->challenger, lane->active)) {
            if(i == MVGP_LEARNING_BROAD && lane->active && broad->version == lane->active->version) {
                const bool gathering = broad->stage <= BROAD_COMPARING ||
                    (broad->stage == BROAD_ACTIVE && broad->used.reviewed + broad->audit.reviewed < TRIAL_PAIRS_PER_LANE);
                if(gathering && broad->stalled_generations < BROAD_MAX_STALLED_GENERATIONS) {
                    broad->stalled_generations++;
                    learning->dirty = true;
                    continue;
                }
                if(gathering && broad->stage <= BROAD_COMPARING) broad_stage(learning, BROAD_RETAINED);
            }
            set_fit(&lane->active, lane->challenger);
            lane->last_state = TRIAL_PROMOTED;
        } else {
            lane->last_state = lane->active ? TRIAL_RETAINED : TRIAL_REJECTED;
        }
        lane->last = result;
        lane->last_version = lane->challenger->version;
        set_fit(&lane->challenger, NULL);
        lane->current = (TrialLane){0};
        lane->announce = true;
        finished = true;
    }
    configure_broad_model(learning);
    return finished;
}

static void free_fits(MvgpLearning *learning)
{
    for(unsigned i = 0; i < MVGP_LEARNING_LANE_COUNT; i++) {
        release_fit(learning->lanes[i].active);
        release_fit(learning->lanes[i].challenger);
    }
    release_fit(learning->latest);
    release_fit(learning->broad_passive);
    release_fit(learning->diagnostic);
    free_learning_model(learning->pending);
    mvgp_prediction_free(learning->pending_diagnostic);
}

static bool save_progress(MvgpLearning *learning)
{
    if(!save_checkpoint(learning)) return false;
    if(unlink(learning->positive_checkpoint) && errno != ENOENT)
        fprintf(stderr, "mvGP could not remove the consolidated proposal outcomes: %s\n", strerror(errno));
    learning->dirty = learning->round_changed = false;
    for(unsigned i = 0; i < MVGP_LEARNING_LANE_COUNT; i++) {
        LearningLane *lane = &learning->lanes[i];
        if(!lane->announce) continue;
        const TrialLane result = lane->last;
        fprintf(stderr, "mvGP proposal generation=%s context=%s lane=%s version=%" PRIu64
                " state=%s pairs=%u local_guided=%u local_control=%u final_guided=%u final_control=%u\n",
                learning->generation, learning->evaluation_context, learning_lane_names[i], lane->last_version,
                trial_state_names[lane->last_state], result.pairs, result.guided.local_passed,
                result.control.local_passed, result.guided.final_passed, result.control.final_passed);
        lane->announce = false;
    }
    return true;
}

MvgpLearning *mvgp_learning_open(size_t slots, const char *path, const char *generation, const char *evaluation_context,
                                 bool block_interval_midpoint)
{
    if(slots > (SIZE_MAX - sizeof(MvgpLearning)) / sizeof(LearningSlot)) return NULL;
    MvgpLearning *learning = calloc(1, sizeof(*learning) + slots * sizeof(LearningSlot));
    if(!learning) return NULL;
    if(strlen(path) >= sizeof(learning->checkpoint) || strlen(generation) >= sizeof(learning->generation) ||
       strlen(evaluation_context) >= sizeof(learning->evaluation_context)) goto release;
    const int path_size = snprintf(learning->positive_checkpoint, sizeof(learning->positive_checkpoint), "%s.positives", path);
    if(path_size < 0 || (size_t)path_size >= sizeof(learning->positive_checkpoint)) goto release;
    strcpy(learning->checkpoint, path);
    strcpy(learning->generation, generation);
    strcpy(learning->evaluation_context, evaluation_context);
    learning->block_interval_midpoint = block_interval_midpoint;
    learning->slots = slots;
    learning->ring = malloc(BUFFER_ROWS * sizeof(*learning->ring));
    learning->retained = malloc(RETAINED_POSITIVES * sizeof(*learning->retained));
    learning->blocks = malloc(RETAINED_BLOCKS * sizeof(*learning->blocks));
    if(!learning->ring || !learning->retained || !learning->blocks || pthread_mutex_init(&learning->lock, NULL)) goto release;
    if(pthread_cond_init(&learning->work, NULL)) goto mutex;
    load_checkpoint(learning);
    load_checkpoint_positives(learning);
    configure_broad_model(learning);
    if(!pthread_create(&learning->trainer, NULL, trainer, learning)) return learning;
    pthread_cond_destroy(&learning->work);
mutex:
    pthread_mutex_destroy(&learning->lock);
release:
    free_fits(learning);
    free(learning->blocks);
    free(learning->retained);
    free(learning->ring);
    free(learning);
    return NULL;
}

void mvgp_learning_close(MvgpLearning *learning, bool save)
{
    if(!learning) return;
    pthread_mutex_lock(&learning->lock);
    learning->stopping = true;
    pthread_cond_signal(&learning->work);
    pthread_mutex_unlock(&learning->lock);
    pthread_join(learning->trainer, NULL);
    if(save) {
        if(apply_training_result(learning)) learning->dirty = true;
        if(finish_trials(learning)) learning->dirty = true;
        if(learning->dirty) save_progress(learning);
    }
    free_fits(learning);
    pthread_cond_destroy(&learning->work);
    pthread_mutex_destroy(&learning->lock);
    free(learning->blocks);
    free(learning->retained);
    free(learning->ring);
    free(learning);
}

void mvgp_learning_boundary(MvgpLearning *learning, uint64_t now, size_t cpu_slots)
{
    if(!learning || pthread_mutex_trylock(&learning->lock)) return;
    const bool trained = apply_training_result(learning);
    const bool decided = finish_trials(learning);
    if(trained || decided) learning->dirty = learning->round_changed = true;
    if(!learning->busy && learning->count >= CONDITION_FIRST_BATCH &&
       learning->observed - learning->last_trained >= (learning->last_trained ? NEW_ROWS : CONDITION_FIRST_BATCH) &&
       (!learning->last_requested || now - learning->last_requested >= train_interval) &&
       (cpu_slots > 1 || mvgp_gpu_boost_backend())) {
        learning->busy = learning->requested = true;
        learning->allow_cpu = cpu_slots > 1;
        learning->last_requested = now;
        learning->training_state = "training";
        pthread_cond_signal(&learning->work);
    }
    pthread_mutex_unlock(&learning->lock);
}

void mvgp_learning_checkpoint(MvgpLearning *learning, uint64_t now)
{
    if(!learning || !learning->dirty) return;
    const uint64_t interval = learning->round_changed ? UINT64_C(5000000000) : UINT64_C(60000000000);
    if(now - learning->last_checkpoint < interval) return;
    learning->last_checkpoint = now;
    save_progress(learning);
}

bool mvgp_learning_checkpoint_outcomes(MvgpLearning *learning)
{
    return !learning || !learning->dirty || save_checkpoint_positives(learning);
}

const MvgpLearningModel *mvgp_learning_model(const MvgpLearning *learning, enum MvgpLearningLane lane)
{
    if(!learning || (unsigned)lane >= MVGP_LEARNING_LANE_COUNT) return NULL;
    const ModelFit *active = learning->lanes[lane].active;
    return active ? active->model : NULL;
}

const MvgpLearningModel *mvgp_learning_challenger(const MvgpLearning *learning, enum MvgpLearningLane lane)
{
    if(!learning || (unsigned)lane >= MVGP_LEARNING_LANE_COUNT) return NULL;
    const LearningLane *trial = &learning->lanes[lane];
    const ModelFit *fit = trial->challenger ? trial->challenger : available_fit(learning, trial);
    return fit && trial->current.pairs < TRIAL_PAIRS_PER_LANE ? fit->model : NULL;
}

bool mvgp_learning_guides(const MvgpLearning *learning, enum MvgpLearningLane lane)
{
    return mvgp_learning_model(learning, lane) != NULL;
}

bool mvgp_learning_trial_lane(const MvgpLearning *learning, enum MvgpLearningLane lane)
{
    return mvgp_learning_challenger(learning, lane) != NULL;
}

const MvgpLearningModel *mvgp_learning_broad_shadow_model(const MvgpLearning *learning)
{
    if(!learning || !learning->broad_passive || learning->broad.stage == BROAD_OBSERVED) return NULL;
    return learning->broad_passive->model;
}

enum MvgpSkipAction mvgp_learning_broad_action(MvgpLearning *learning, double score, uint64_t random)
{
    if(!learning || !isfinite(score)) return MVGP_SKIP_KEEP;
    BroadSkip *broad = &learning->broad;
    if(!broad->version || broad->stage == BROAD_OBSERVED || broad->stage == BROAD_RETAINED) return MVGP_SKIP_KEEP;
    if(broad->stage == BROAD_CALIBRATING) {
        broad->scores[broad->calibrated++] = score;
        broad->stalled_generations = 0;
        learning->dirty = true;
        if(broad->calibrated == TRIAL_PAIRS_PER_LANE) {
            qsort(broad->scores, broad->calibrated, sizeof(*broad->scores), broad_score_order);
            const double cutoff = broad->scores[BROAD_LOW_SCORES - 1];
            unsigned below = 0;
            for(size_t i = 0; i < broad->calibrated; i++) {
                below += broad->scores[i] < cutoff;
                broad->cutoff_ties += broad->scores[i] == cutoff;
            }
            broad->cutoff_take = BROAD_LOW_SCORES - below;
            broad_stage(learning, BROAD_SHADOW);
        }
        return MVGP_SKIP_KEEP;
    }
    const double cutoff = broad->scores[BROAD_LOW_SCORES - 1];
    if(score > cutoff || (score == cutoff && (random >> 32) % broad->cutoff_ties >= broad->cutoff_take))
        return MVGP_SKIP_KEEP;
    if(broad->stage == BROAD_SHADOW) {
        broad->shadow_marked++;
        learning->dirty = true;
        return MVGP_SKIP_SHADOW;
    }
    if(broad->stage == BROAD_COMPARING) {
        if(broad->pairs == TRIAL_PAIRS_PER_LANE) return MVGP_SKIP_KEEP;
        return (random & 7u) ? MVGP_SKIP_COMPARE : MVGP_SKIP_COMPARE_HOLDOUT;
    }
    return (random & 7u) ? MVGP_SKIP_REPLACE : MVGP_SKIP_HOLDOUT;
}

void mvgp_learning_broad_outcome(MvgpLearning *learning, enum MvgpSkipTag tag, MvgpLearningTrialOutcome verdict)
{
    if(!learning || (verdict.final_passed && !verdict.local_passed)) return;
    BroadSkip *broad = &learning->broad;
    if(broad->target == LEARNING_PTL && !verdict.final_known) return;
    if(broad->target != LEARNING_PTL && !verdict.local_known) return;
    BroadCounts *counts;
    if(tag == MVGP_SKIP_MARKED && broad->stage == BROAD_SHADOW) counts = &broad->shadow;
    else if(tag == MVGP_SKIP_USED && broad->stage == BROAD_ACTIVE) counts = &broad->used;
    else if(tag == MVGP_SKIP_AUDIT && broad->stage == BROAD_ACTIVE) counts = &broad->audit;
    else {
        if(broad->stage == BROAD_COMPARING && broad->pairs < TRIAL_PAIRS_PER_LANE) {
            if(tag == MVGP_SKIP_NO_ALTERNATE || tag == MVGP_SKIP_IDENTICAL) learning->broad_shared = tag;
        }
        return;
    }
    counts->reviewed++;
    counts->local_passed += verdict.local_passed;
    counts->final_passed += verdict.final_passed;
    broad->stalled_generations = 0;
    learning->dirty = true;
    if(counts == &broad->shadow && counts->reviewed == TRIAL_PAIRS_PER_LANE)
        broad_stage(learning, broad->passive ? BROAD_OBSERVED : BROAD_COMPARING);
}

void mvgp_learning_broad_incomplete(MvgpLearning *learning)
{
    if(learning && learning->broad.stage == BROAD_COMPARING) {
        learning->broad.incomplete++;
        learning->dirty = true;
    }
}

void mvgp_learning_broad_overhead(MvgpLearning *learning, uint64_t ns)
{
    if(!learning || learning->broad.stage != BROAD_COMPARING) return;
    BroadSkip *broad = &learning->broad;
    if(!ns || ns == UINT64_MAX || ns > UINT64_MAX - broad->overhead_ns || ns > UINT64_MAX - broad->pending_ns) {
        mvgp_learning_broad_incomplete(learning);
        return;
    }
    broad->overhead_ns += ns;
    broad->pending_ns += ns;
    learning->dirty = true;
}

void mvgp_learning_broad_pair(MvgpLearning *learning, MvgpLearningTrialOutcome baseline, uint64_t baseline_cpu_ns,
                              MvgpLearningTrialOutcome alternate, uint64_t alternate_cpu_ns)
{
    if(!learning) return;
    BroadSkip *broad = &learning->broad;
    if(broad->stage != BROAD_COMPARING || broad->pairs == TRIAL_PAIRS_PER_LANE) return;
    const enum MvgpSkipTag shared = learning->broad_shared;
    learning->broad_shared = MVGP_SKIP_UNTAGGED;
    BroadPair pair = {.local_mask = (unsigned)baseline.local_passed | ((unsigned)alternate.local_passed << 1),
                      .final_mask = (unsigned)baseline.final_passed | ((unsigned)alternate.final_passed << 1)};
    const BroadPair *previous = broad->pairs ? &broad->history[broad->pairs - 1] : NULL;
    if(!baseline_cpu_ns || !alternate_cpu_ns || baseline_cpu_ns == UINT64_MAX || alternate_cpu_ns == UINT64_MAX ||
       (pair.final_mask & ~pair.local_mask) ||
       (broad->target == LEARNING_PTL && (!baseline.final_known || !alternate.final_known)) ||
       (broad->target != LEARNING_PTL && (!baseline.local_known || !alternate.local_known)) ||
       __builtin_add_overflow(alternate_cpu_ns, broad->pending_ns, &alternate_cpu_ns) ||
       __builtin_add_overflow(baseline_cpu_ns, previous ? previous->end_ns[0] : 0, &pair.end_ns[0]) ||
       __builtin_add_overflow(alternate_cpu_ns, previous ? previous->end_ns[1] : 0, &pair.end_ns[1])) {
        mvgp_learning_broad_incomplete(learning);
        return;
    }
    broad->pending_ns = 0;
    broad->no_alternate += shared == MVGP_SKIP_NO_ALTERNATE;
    broad->identical += shared == MVGP_SKIP_IDENTICAL;
    broad->history[broad->pairs++] = pair;
    broad->stalled_generations = 0;
    learning->dirty = true;
}

void mvgp_learning_trial_pair(MvgpLearning *learning, enum MvgpLearningLane lane,
                             MvgpLearningTrialOutcome control, MvgpLearningTrialOutcome guided)
{
    if(!mvgp_learning_trial_lane(learning, lane) || (control.final_passed && !control.local_passed) ||
       (guided.final_passed && !guided.local_passed)) return;
    LearningLane *trial = &learning->lanes[lane];
    ModelFit *challenger = trial->challenger ? trial->challenger : available_fit(learning, trial);
    if(challenger->validation.target == LEARNING_PTL && (!control.final_known || !guided.final_known)) return;
    if(challenger->validation.target == LEARNING_LOCAL && (!control.local_known || !guided.local_known)) return;
    bool comparable = false;
    int progress = 0;
    if(challenger->validation.target == LEARNING_CONDITIONS) {
        const uint64_t scoring_mask = mvgp_prediction_scoring_mask(challenger->model->conditions);
        progress = compare_condition_progress(&control, &guided, scoring_mask, &comparable);
        if(!comparable) return;
    }
    if(!trial->challenger) {
        set_fit(&trial->challenger, challenger);
        learning->round_changed = true;
    }
    TrialLane *result = &trial->current;
    result->pairs++;
    const bool local_known = control.local_known && guided.local_known;
    const bool final_known = local_known && control.final_known && guided.final_known;
    result->control.local_passed += local_known && control.local_passed;
    result->control.final_passed += final_known && control.final_passed;
    result->guided.local_passed += local_known && guided.local_passed;
    result->guided.final_passed += final_known && guided.final_passed;
    result->progress_compared += comparable;
    result->control_progress += comparable && progress < 0;
    result->guided_progress += comparable && progress > 0;
    learning->dirty = true;
}

static bool condition_vector_valid(const MvgpConditionVector *value)
{
    const uint64_t all = (UINT64_C(1) << MVGP_CONDITIONS) - 1;
    if(!value || ((value->active | value->known | value->passed | value->exact) & ~all) ||
       (value->passed & ~value->known)) return false;
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++)
        if((value->exact & (UINT64_C(1) << i)) && !isfinite(value->margin[i])) return false;
    return true;
}

static void merge_conditions(MvgpConditionVector *destination, const MvgpConditionVector *source)
{
    destination->active |= source->active;
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) {
        const uint64_t bit = UINT64_C(1) << i;
        if((source->known & bit) && (!(destination->exact & destination->known & bit) || (source->exact & bit))) {
            destination->known |= bit;
            destination->passed = (destination->passed & ~bit) | (source->passed & bit);
        }
        if(source->exact & bit) {
            destination->exact |= bit;
            destination->margin[i] = source->margin[i];
        } else if(!(destination->exact & bit) && (source->known & bit)) {
            destination->margin[i] = source->margin[i];
        }
    }
}

MvgpLearningRow *mvgp_learning_slot(MvgpLearning *learning, size_t slot)
{
    if(!learning || slot >= learning->slots) return NULL;
    LearningSlot *sample = &learning->samples[slot];
    sample->observation = sample->outcomes = 0;
    sample->conditions = (MvgpConditionVector){0};
    return &sample->row;
}

const MvgpLearningRow *mvgp_learning_read_slot(const MvgpLearning *learning, size_t slot)
{
    return learning && slot < learning->slots ? &learning->samples[slot].row : NULL;
}

static bool same_observation(const Observation *record, const LearningSlot *sample, uint64_t genome)
{
    return record && record->genome == genome && record->row.parent == sample->row.parent &&
           record->row.parent_family == sample->row.parent_family &&
           !memcmp(record->row.features, sample->row.features, sizeof(sample->row.features));
}

bool mvgp_learning_restore_slot(MvgpLearning *learning, size_t slot, const MvgpLearningRow *row, uint64_t genome)
{
    MvgpLearningRow *destination = mvgp_learning_slot(learning, slot);
    if(!destination) return false;
    *destination = *row;
    LearningSlot *sample = &learning->samples[slot];
    for(size_t i = 0; i < learning->retained_count; i++)
        if(learning->retained[i].genome == genome) return false;
    for(size_t i = 0; i < learning->count; i++) {
        const size_t index = (learning->head + BUFFER_ROWS - 1 - i) % BUFFER_ROWS;
        const Observation *record = &learning->ring[index];
        if(record->genome != genome) continue;
        if((record->outcomes & (OBS_LOCAL_PASSED | OBS_FINAL_KNOWN)) == (OBS_LOCAL_PASSED | OBS_FINAL_KNOWN)) return false;
        if(!sample->observation && same_observation(record, sample, genome)) {
            sample->observation = index + 1;
            sample->outcomes = record->outcomes;
            sample->conditions = record->conditions;
        }
    }
    return true;
}

static void retain_positive(MvgpLearning *learning, const Observation *observation)
{
    for(size_t i = 0; i < learning->retained_count; i++)
        if(learning->retained[i].genome == observation->genome) {
            merge_conditions(&learning->retained[i].conditions, &observation->conditions);
            return;
        }
    learning->retained[learning->retained_head] = *observation;
    learning->retained_head = (learning->retained_head + 1) % RETAINED_POSITIVES;
    if(learning->retained_count < RETAINED_POSITIVES) learning->retained_count++;
}

static void append_observation(MvgpLearning *learning, LearningSlot *sample, uint64_t genome, uint64_t outcomes)
{
    Observation *record = &learning->ring[learning->head];
    if(learning->count == BUFFER_ROWS && (record->outcomes & OBS_FINAL_PASSED)) retain_positive(learning, record);
    sample->observation = learning->head + 1;
    *record = (Observation){sample->row, genome, outcomes, sample->conditions};
    learning->head = (learning->head + 1) % BUFFER_ROWS;
    if(learning->count < BUFFER_ROWS) learning->count++;
    learning->observed++;
    learning->dirty = true;
}

static void update_observation(MvgpLearning *learning, LearningSlot *sample, uint64_t genome, uint64_t outcomes)
{
    Observation *record = sample->observation ? &learning->ring[sample->observation - 1] : NULL;
    if(same_observation(record, sample, genome)) {
        record->outcomes |= outcomes;
        merge_conditions(&record->conditions, &sample->conditions);
        learning->dirty = true;
    } else {
        append_observation(learning, sample, genome, outcomes);
    }
}

void mvgp_learning_local_outcome(MvgpLearning *learning, size_t slot, enum MvgpLearningArm arm,
                                 uint64_t genome, bool local_passed)
{
    if(!learning || slot >= learning->slots || (arm != MVGP_LEARNING_CONTROL && arm != MVGP_LEARNING_GUIDED)) return;
    Outcomes *outcomes = &learning->outcomes[arm - 1];
    outcomes->reviewed++;
    outcomes->local_passed += local_passed;
    LearningSlot *sample = &learning->samples[slot];
    sample->outcomes |= OBS_LOCAL_KNOWN | (local_passed ? OBS_LOCAL_PASSED : OBS_FINAL_KNOWN);
    if(arm != MVGP_LEARNING_CONTROL) return;
    if(pthread_mutex_trylock(&learning->lock)) {
        learning->dropped++;
        return;
    }
    update_observation(learning, sample, genome, sample->outcomes);
    pthread_mutex_unlock(&learning->lock);
}

void mvgp_learning_final_outcome(MvgpLearning *learning, size_t slot, enum MvgpLearningArm arm,
                                 uint64_t genome, bool final_passed)
{
    if(!learning || slot >= learning->slots || arm < MVGP_LEARNING_CONTROL || arm > MVGP_LEARNING_CONDITION_SAMPLE) return;
    if(arm != MVGP_LEARNING_CONDITION_SAMPLE) {
        Outcomes *outcomes = &learning->outcomes[arm - 1];
        outcomes->final_reviewed++;
        outcomes->final_passed += final_passed;
    }
    LearningSlot *sample = &learning->samples[slot];
    sample->outcomes |= OBS_LOCAL_KNOWN | OBS_LOCAL_PASSED | OBS_FINAL_KNOWN | (final_passed ? OBS_FINAL_PASSED : 0);
    if(arm != MVGP_LEARNING_CONTROL && !final_passed) return;
    if(final_passed) pthread_mutex_lock(&learning->lock);
    else if(pthread_mutex_trylock(&learning->lock)) {
        learning->dropped++;
        return;
    }
    if(arm == MVGP_LEARNING_CONTROL) update_observation(learning, sample, genome, sample->outcomes);
    if(final_passed) {
        retain_positive(learning, &(Observation){sample->row, genome, sample->outcomes, sample->conditions});
        learning->dirty = true;
    }
    pthread_mutex_unlock(&learning->lock);
}

void mvgp_learning_condition_outcome(MvgpLearning *learning, size_t slot, enum MvgpLearningArm arm,
                                     uint64_t genome, const MvgpConditionVector *conditions)
{
    if(!learning || slot >= learning->slots || arm < MVGP_LEARNING_CONTROL || arm > MVGP_LEARNING_CONDITION_SAMPLE ||
       !condition_vector_valid(conditions)) return;
    LearningSlot *sample = &learning->samples[slot];
    const bool control = arm == MVGP_LEARNING_CONTROL;
    if(control || arm == MVGP_LEARNING_CONDITION_SAMPLE) merge_conditions(&sample->conditions, conditions);
    else {
        const uint64_t final = ~MVGP_LOCAL_CONDITION_MASK;
        if(!((conditions->known | conditions->exact) & final)) return;
        MvgpConditionVector measured = *conditions;
        measured.active &= final;
        measured.known &= final;
        measured.passed &= final;
        measured.exact &= final;
        merge_conditions(&sample->conditions, &measured);
    }
    if(!sample->conditions.known && !sample->conditions.exact) return;
    const bool retain = (sample->outcomes & OBS_FINAL_PASSED) != 0;
    const bool retain_blocks = (conditions->active & conditions->exact & blocks_condition) != 0;
    if(retain || retain_blocks) pthread_mutex_lock(&learning->lock);
    else if(pthread_mutex_trylock(&learning->lock)) {
        learning->dropped++;
        return;
    }
    update_observation(learning, sample, genome, control ? sample->outcomes : 0);
    if(retain_blocks) retain_exact_blocks(learning, &sample->row, genome, &sample->conditions);
    if(retain) {
        retain_positive(learning, &(Observation){sample->row, genome, sample->outcomes, sample->conditions});
        learning->dirty = true;
    }
    pthread_mutex_unlock(&learning->lock);
}

void mvgp_learning_condition_years(MvgpLearning *learning, const int *years, size_t count)
{
    if(!learning || !years || count > 16) return;
    learning->condition_year_count = count;
    memcpy(learning->condition_years, years, count * sizeof(*years));
}

static json_object *trial_arm_metrics(TrialArm arm)
{
    json_object *report = json_object_new_object();
    if(!report) return NULL;
    json_object_object_add(report, "local_passed", json_object_new_uint64(arm.local_passed));
    json_object_object_add(report, "final_passed", json_object_new_uint64(arm.final_passed));
    return report;
}

static json_object *trial_counts(const TrialLane *counts)
{
    json_object *report = json_object_new_object();
    if(!report) return NULL;
    json_object_object_add(report, "pairs", json_object_new_uint64(counts->pairs));
    json_object_object_add(report, "control", trial_arm_metrics(counts->control));
    json_object_object_add(report, "guided", trial_arm_metrics(counts->guided));
    json_object_object_add(report, "condition_comparisons", json_object_new_uint64(counts->progress_compared));
    json_object_object_add(report, "control_condition_wins", json_object_new_uint64(counts->control_progress));
    json_object_object_add(report, "guided_condition_wins", json_object_new_uint64(counts->guided_progress));
    return report;
}

static json_object *broad_counts_json(BroadCounts counts)
{
    json_object *report = json_object_new_object();
    if(!report) return NULL;
    json_object_object_add(report, "reviewed", json_object_new_uint64(counts.reviewed));
    json_object_object_add(report, "local_passed", json_object_new_uint64(counts.local_passed));
    json_object_object_add(report, "final_passed", json_object_new_uint64(counts.final_passed));
    return report;
}

static json_object *broad_metrics(const BroadSkip *broad)
{
    json_object *report = json_object_new_object();
    if(!report) return NULL;
    const BroadBudget budget = broad_budget(broad);
    json_object_object_add(report, "stage", json_object_new_string(broad_stage_names[broad->stage]));
    json_object_object_add(report, "version", json_object_new_uint64(broad->version));
    json_object_object_add(report, "target", broad->version ? json_object_new_string(target_name(broad->target)) : NULL);
    json_object_object_add(report, "passive", json_object_new_boolean(broad->passive));
    json_object_object_add(report, "required", json_object_new_uint64(TRIAL_PAIRS_PER_LANE));
    json_object_object_add(report, "calibrated_lots", json_object_new_uint64(broad->calibrated));
    json_object_object_add(report, "threshold", broad->calibrated == TRIAL_PAIRS_PER_LANE ?
                           json_object_new_double(broad->scores[BROAD_LOW_SCORES - 1]) : NULL);
    json_object_object_add(report, "shadow", broad_counts_json(broad->shadow));
    json_object_object_add(report, "shadow_marked", json_object_new_uint64(broad->shadow_marked));
    json_object_object_add(report, "pairs", json_object_new_uint64(broad->pairs));
    json_object_object_add(report, "no_alternate", json_object_new_uint64(broad->no_alternate));
    json_object_object_add(report, "paired_holdouts", json_object_new_uint64(broad->identical));
    json_object_object_add(report, "incomplete", json_object_new_uint64(broad->incomplete));
    json_object_object_add(report, "proposal_overhead_ns", json_object_new_uint64(broad->overhead_ns));
    json_object_object_add(report, "unallocated_overhead_ns", json_object_new_uint64(broad->pending_ns));
    json_object_object_add(report, "common_cpu_ns", json_object_new_uint64(budget.budget_ns));
    for(unsigned arm = 0; arm < 2; arm++) {
        json_object *whole = broad_counts_json(budget.total[arm]);
        if(!whole) continue;
        json_object_object_add(whole, "cpu_ns", json_object_new_uint64(broad->pairs ? broad->history[broad->pairs - 1].end_ns[arm] : 0));
        json_object_object_add(whole, "at_common_budget", broad_counts_json(budget.arm[arm]));
        json_object_object_add(report, arm ? "alternate" : "baseline", whole);
    }
    json_object_object_add(report, "replacements", broad_counts_json(broad->used));
    json_object_object_add(report, "holdouts", broad_counts_json(broad->audit));
    return report;
}

static json_object *trial_metrics(const MvgpLearning *learning)
{
    json_object *report = json_object_new_object();
    json_object *lanes = json_object_new_object();
    if(!report || !lanes) {
        json_object_put(report);
        json_object_put(lanes);
        return NULL;
    }
    json_object_object_add(report, "pairs_required_per_lane", json_object_new_uint64(TRIAL_PAIRS_PER_LANE));
    json_object_object_add(report, "lanes", lanes);
    for(unsigned i = 0; i < MVGP_LEARNING_LANE_COUNT; i++) {
        const LearningLane *lane = &learning->lanes[i];
        const ModelFit *ready = lane->challenger ? NULL : available_fit(learning, lane);
        const enum TrialState state = lane->challenger ? TRIAL_COMPARING : ready ? TRIAL_WAITING : lane->last_state;
        json_object *row = trial_counts(&lane->current);
        if(!row) continue;
        json_object_object_add(lanes, learning_lane_names[i], row);
        if(i == MVGP_LEARNING_BROAD) json_object_object_add(row, "lot_skip", broad_metrics(&learning->broad));
        json_object_object_add(row, "state", json_object_new_string(trial_state_names[state]));
        json_object_object_add(row, "active_version", json_object_new_uint64(lane->active ? lane->active->version : 0));
        json_object_object_add(row, "candidate_version", json_object_new_uint64(lane->challenger ? lane->challenger->version : 0));
        json_object_object_add(row, "ready_version", json_object_new_uint64(ready ? ready->version : 0));
        const ModelFit *target = lane->challenger ? lane->challenger : ready ? ready : lane->active;
        json_object_object_add(row, "target", target ? json_object_new_string(target_name(target->validation.target)) : NULL);
        if(lane->last_version) {
            json_object *last = trial_counts(&lane->last);
            if(last) {
                json_object_object_add(last, "version", json_object_new_uint64(lane->last_version));
                json_object_object_add(last, "state", json_object_new_string(trial_state_names[lane->last_state]));
                json_object_object_add(row, "last_completed", last);
            }
        }
    }
    return report;
}

static const ModelFit *most_recent_active(const MvgpLearning *learning)
{
    const ModelFit *recent = NULL;
    for(unsigned i = 0; i < MVGP_LEARNING_LANE_COUNT; i++) {
        const ModelFit *active = learning->lanes[i].active;
        if(active && (!recent || recent->version < active->version)) recent = active;
    }
    return recent;
}

static void condition_name(const MvgpLearning *learning, unsigned condition, char name[96])
{
    if(condition < MVGP_CONDITION_LOCAL_DRAWDOWN) {
        const unsigned index = condition % 16;
        const int year = index < learning->condition_year_count ? learning->condition_years[index] : 0;
        snprintf(name, 96, "local.annual_%s.%d", condition < 16 ? "profit" : "trades", year ? year : (int)index);
        return;
    }
    static const char *const names[] = {
        "local.max_drawdown", "final.walk_forward.positive_windows", "final.walk_forward.aggregate.max_drawdown",
        "final.walk_forward.stress.max_drawdown", "final.monte_carlo.shuffle_drawdown",
        "final.monte_carlo.block_bootstrap_drawdown", "final.holdout.net_profit", "final.holdout.trades",
        "final.holdout.max_drawdown"
    };
    snprintf(name, 96, "%s", names[condition - MVGP_CONDITION_LOCAL_DRAWDOWN]);
}

static const char *fit_backend(const ModelFit *fit)
{
    if(!fit) return NULL;
    if(!fit->model->conditions) return fit->validation.cuda ? "cuda" : "cpu";
    bool cpu = false, cuda = false;
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) {
        const MvgpConditionStats *stats = mvgp_prediction_stats(fit->model->conditions, i);
        if(stats->calibrated) { cuda |= stats->binary_cuda; cpu |= !stats->binary_cuda; }
        if(stats->margin_validated) { cuda |= stats->margin_cuda; cpu |= !stats->margin_cuda; }
    }
    return cuda ? cpu ? "mixed" : "cuda" : cpu ? "cpu" : NULL;
}

static json_object *condition_report(const MvgpLearning *learning, const ModelFit *fit, const double *features)
{
    if(!fit || !fit->model->conditions) return NULL;
    json_object *report = json_object_new_object(), *rules = json_object_new_array();
    if(!report || !rules) { json_object_put(report); json_object_put(rules); return NULL; }
    json_object_object_add(report, "version", json_object_new_uint64(fit->version));
    json_object_object_add(report, "target", json_object_new_string("condition_progress"));
    const char *backend = fit_backend(fit);
    json_object_object_add(report, "training_backend", backend ? json_object_new_string(backend) : NULL);
    json_object_object_add(report, "population", json_object_new_string("observed_for_each_condition"));
    json_object_object_add(report, "rules", rules);
    const MvgpPredictionModel *model = fit->model->conditions;
    const uint64_t scoring = fit == learning->diagnostic ? 0 : mvgp_prediction_scoring_mask(model);
    const uint64_t active = mvgp_prediction_active_mask(model);
    MvgpConditionPrediction prediction = {0};
    if(features) mvgp_prediction_predict(model, features, &prediction);
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) {
        const MvgpConditionStats *stats = mvgp_prediction_stats(model, i);
        if(!stats || !((active & (UINT64_C(1) << i)) || stats->known[0] || stats->known[1] || stats->known[2] ||
                       stats->exact[0] || stats->exact[1] || stats->exact[2])) continue;
        json_object *row = json_object_new_object();
        if(!row) continue;
        char name[96]; condition_name(learning, i, name);
        const uint64_t bit = UINT64_C(1) << i;
        json_object_object_add(row, "rule", json_object_new_string(name));
        json_object_object_add(row, "used_for_selection", json_object_new_boolean((scoring & bit) != 0));
        json_object_object_add(row, "probability_ready", json_object_new_boolean(stats->calibrated));
        json_object_object_add(row, "margin_ready", json_object_new_boolean(stats->margin_validated));
        json_object_object_add(row, "probability_backend", stats->calibrated ?
                               json_object_new_string(stats->binary_cuda ? "cuda" : "cpu") : NULL);
        json_object_object_add(row, "margin_backend", stats->margin_validated ?
                               json_object_new_string(stats->margin_cuda ? "cuda" : "cpu") : NULL);
        json_object_object_add(row, "pass_probability_pct", features && (prediction.probability_known & bit) ?
                               json_object_new_double(100 * prediction.probability[i]) : NULL);
        json_object_object_add(row, "normalized_margin", features && (prediction.margin_known & bit) ?
                               json_object_new_double(prediction.margin[i]) : NULL);
        const char *margin_target = "measured_value";
        if(i == MVGP_CONDITION_MC_SHUFFLE || i == MVGP_CONDITION_MC_BLOCKS)
            margin_target = i == MVGP_CONDITION_MC_BLOCKS && learning->block_interval_midpoint ?
                "interval_midpoint_drawdown" : "upper_confidence_drawdown";
        json_object_object_add(row, "margin_target", json_object_new_string(margin_target));
        json_object_object_add(row, "fit_rows", json_object_new_uint64(stats->binary_fit_rows));
        json_object_object_add(row, "margin_fit_rows", json_object_new_uint64(stats->margin_fit_rows));
        json_object_object_add(row, "calibration_rows", json_object_new_uint64(stats->known[1]));
        json_object_object_add(row, "validation_rows", json_object_new_uint64(stats->known[2]));
        json_object_object_add(row, "validation_passed", json_object_new_uint64(stats->passed[2]));
        json_object_object_add(row, "margin_validation_rows", json_object_new_uint64(stats->exact[2]));
        json_object_object_add(row, "brier", isfinite(stats->brier) ? json_object_new_double(stats->brier) : NULL);
        json_object_object_add(row, "baseline_brier", isfinite(stats->baseline_brier) ?
                               json_object_new_double(stats->baseline_brier) : NULL);
        json_object_object_add(row, "calibration_error", isfinite(stats->calibration_error) ?
                               json_object_new_double(stats->calibration_error) : NULL);
        json_object_object_add(row, "margin_mae", isfinite(stats->margin_mae) ? json_object_new_double(stats->margin_mae) : NULL);
        json_object_object_add(row, "baseline_margin_mae", isfinite(stats->baseline_margin_mae) ?
                               json_object_new_double(stats->baseline_margin_mae) : NULL);
        json_object_array_add(rules, row);
    }
    return report;
}

json_object *mvgp_learning_prediction_report(const MvgpLearning *learning, enum MvgpLearningLane lane,
                                            size_t slot, bool challenger)
{
    if(!learning || (unsigned)lane >= MVGP_LEARNING_LANE_COUNT || slot >= learning->slots) return NULL;
    const LearningLane *selection = &learning->lanes[lane];
    const ModelFit *fit = challenger ? (selection->challenger ? selection->challenger : available_fit(learning, selection)) :
                                      selection->active;
    if(!fit && !challenger && lane == MVGP_LEARNING_BROAD && mvgp_learning_broad_shadow_model(learning))
        fit = learning->broad_passive;
    return condition_report(learning, fit, learning->samples[slot].row.features);
}

static json_object *condition_model_metrics(const MvgpLearning *learning)
{
    const ModelFit *active = most_recent_active(learning);
    const ModelFit *fit = active && active->model->conditions ? active : learning->latest;
    if(!fit || !fit->model->conditions) fit = learning->diagnostic;
    json_object *report = condition_report(learning, fit, NULL);
    if(report) json_object_object_add(report, "source", json_object_new_string(
        fit == active ? "active" : fit == learning->diagnostic ? "diagnostic" : "candidate"));
    return report;
}

json_object *mvgp_learning_metrics(const MvgpLearning *learning)
{
    if(!learning) return NULL;
    json_object *status = json_object_new_object();
    if(!status) return NULL;
    const ModelFit *active = most_recent_active(learning);
    json_object_object_add(status, "model_version", json_object_new_uint64(active ? active->version : 0));
    json_object_object_add(status, "model_target", active ? json_object_new_string(target_name(active->validation.target)) : NULL);
    const char *backend = fit_backend(active);
    json_object_object_add(status, "training_backend", backend ? json_object_new_string(backend) : NULL);
    json_object_object_add(status, "promotion_precision", active && active->validation.target != LEARNING_CONDITIONS ?
                           json_object_new_double(active->validation.promotion_precision) : NULL);
    json_object_object_add(status, "observations", json_object_new_uint64(learning->observed));
    json_object_object_add(status, "buffer_rows", json_object_new_uint64(learning->count));
    json_object_object_add(status, "retained_final_positives", json_object_new_uint64(learning->retained_count));
    json_object_object_add(status, "retained_monte_carlo_blocks", json_object_new_uint64(learning->blocks_count));
    json_object_object_add(status, "buffer_capacity", json_object_new_int(BUFFER_ROWS));
    json_object_object_add(status, "retained_final_capacity", json_object_new_int(RETAINED_POSITIVES));
    json_object_object_add(status, "retained_monte_carlo_capacity", json_object_new_int(RETAINED_BLOCKS));
    json_object_object_add(status, "observation_capacity_bytes",
                           json_object_new_uint64((BUFFER_ROWS + RETAINED_POSITIVES + RETAINED_BLOCKS) * sizeof(Observation) +
                                                  sizeof(learning->block_genomes)));
    json_object_object_add(status, "restored_buffer_rows", json_object_new_uint64(learning->restored_rows));
    json_object_object_add(status, "fit_rows", json_object_new_uint64(learning->fold_rows[FOLD_TRAINING]));
    json_object_object_add(status, "promotion_rows", json_object_new_uint64(learning->fold_rows[FOLD_PROMOTION]));
    json_object_object_add(status, "confidence_rows", json_object_new_uint64(learning->fold_rows[FOLD_CONFIDENCE]));
    json_object_object_add(status, "observations_dropped", json_object_new_uint64(learning->dropped));
    json_object_object_add(status, "live_comparison", trial_metrics(learning));
    json_object_object_add(status, "condition_models", condition_model_metrics(learning));
    for(size_t i = 0; i < 2; i++) {
        const Outcomes *outcomes = &learning->outcomes[i];
        json_object *report = json_object_new_object();
        if(!report) continue;
        json_object_object_add(report, "reviewed", json_object_new_uint64(outcomes->reviewed));
        json_object_object_add(report, "local_passed", json_object_new_uint64(outcomes->local_passed));
        json_object_object_add(report, "final_reviewed", json_object_new_uint64(outcomes->final_reviewed));
        json_object_object_add(report, "final_passed", json_object_new_uint64(outcomes->final_passed));
        json_object_object_add(status, i ? "guided" : "control", report);
    }
    return status;
}

void mvgp_learning_confidence(const MvgpLearning *learning, json_object *packet)
{
    const ModelFit *active = learning ? most_recent_active(learning) : NULL;
    const Validation *validation = learning ? &learning->measured_validation : NULL;
    if(active && active->validation.target == LEARNING_PTL && validation->target == LEARNING_LOCAL)
        validation = &active->validation;
    const bool active_measurement = active && (validation == &active->validation || active->version == learning->measured_version);
    const size_t samples = validation ? validation->samples : 0;
    json_object_object_add(packet, "proposal_confidence",
                           samples && validation->target != LEARNING_CONDITIONS ? json_object_new_double(validation->confidence) : NULL);
    json_object_object_add(packet, "proposal_confidence_samples", json_object_new_uint64(samples));
    if(!learning) return;
    const enum LearningTarget target = samples ? validation->target : active ? active->validation.target : LEARNING_LOCAL;
    json_object_object_add(packet, "proposal_confidence_target", json_object_new_string(target_name(target)));
    const char *state = learning->count < CONDITION_FIRST_BATCH ? "collecting" : learning->training_state;
    json_object_object_add(packet, "proposal_confidence_source",
                           samples ? json_object_new_string(active_measurement ? "active" : "candidate") : NULL);
    json_object_object_add(packet, "proposal_comparison", trial_metrics(learning));
    json_object_object_add(packet, "proposal_conditions", condition_model_metrics(learning));
    json_object_object_add(packet, "proposal_observations", json_object_new_uint64(learning->count));
    json_object_object_add(packet, "proposal_observations_required", json_object_new_uint64(CONDITION_FIRST_BATCH));
    json_object_object_add(packet, "proposal_training_state", json_object_new_string(state ? state : "waiting"));
}
