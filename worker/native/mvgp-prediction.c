#include "mvgp-prediction.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { FIT_LIMIT = 8192, FIT_MINIMUM = 128, VALIDATION_MINIMUM = 64, CLASS_MINIMUM = 8,
       CALIBRATION_POINTS = 16, RELIABILITY_BINS = 10, MODEL_ROUNDS = 32, MODEL_DEPTH = 3,
       MODEL_MAX_NODES = MODEL_ROUNDS * ((1u << (MODEL_DEPTH + 1)) - 1),
       MAX_EXAMPLES = MVGP_PREDICTION_MAX_EXAMPLES, MAX_PACKED_BYTES = 2 * 1024 * 1024 };
enum { FIT_FEATURE_DIRECTION = 8, FIT_FEATURE_ENTRY_KIND = 14, FIT_FEATURE_ENTRY_MODE = 15,
       FIT_DIRECTIONS = 3, FIT_ENTRY_CLASSES = 6,
       FIT_UNKNOWN_STRATUM = FIT_DIRECTIONS * FIT_ENTRY_CLASSES, FIT_STRATA = FIT_UNKNOWN_STRATUM + 1 };

static const uint64_t condition_mask = (UINT64_C(1) << MVGP_CONDITIONS) - 1;

typedef struct {
    double upper, probability;
    uint32_t count, passed;
} CalibrationPoint;

typedef struct {
    MvgpBoostModel *binary, *margin;
    MvgpConditionStats stats;
    CalibrationPoint calibration[CALIBRATION_POINTS];
    unsigned points;
} ConditionHead;

struct MvgpPredictionModel {
    uint64_t active, probability_mask, margin_mask;
    uint64_t selection_scope;
    ConditionHead heads[MVGP_CONDITIONS];
};

typedef struct { double score; unsigned passed; } CalibratedExample;
typedef struct { size_t population, quota, offset, seen; } FitStratum;

static unsigned int fit_stratum(const double *features)
{
    const double direction = features[FIT_FEATURE_DIRECTION];
    const double kind = features[FIT_FEATURE_ENTRY_KIND];
    const double mode = features[FIT_FEATURE_ENTRY_MODE];
    if(direction != 0 && direction != 1 && direction != 2) return FIT_UNKNOWN_STRATUM;

    unsigned int entry_class;
    if(kind == 0) {
        if(mode != 0 && mode != 1 && mode != 2) return FIT_UNKNOWN_STRATUM;
        entry_class = (unsigned int)mode;
    } else {
        if(kind != 1 && kind != 2 && kind != 3) return FIT_UNKNOWN_STRATUM;
        entry_class = (unsigned int)kind + 2u;
    }
    return entry_class * FIT_DIRECTIONS + (unsigned int)direction;
}

static void assign_fit_quotas(FitStratum strata[FIT_STRATA], size_t total, size_t selected)
{
    size_t represented = 0;
    for(size_t i = 0; i < FIT_UNKNOWN_STRATUM; i++) represented += strata[i].population != 0;
    const size_t share = represented ? selected / (2 * represented) : 0;
    size_t reserved = 0;
    for(size_t i = 0; i < FIT_UNKNOWN_STRATUM; i++) {
        FitStratum *stratum = &strata[i];
        stratum->quota = stratum->population < share ? stratum->population : share;
        reserved += stratum->quota;
    }

    const size_t available = total - reserved, remaining = selected - reserved;
    size_t population = 0, apportioned = 0, offset = 0;
    for(size_t i = 0; i < FIT_STRATA; i++) {
        FitStratum *stratum = &strata[i];
        population += stratum->population - stratum->quota;
        const size_t cumulative = population * remaining / available;
        stratum->quota += cumulative - apportioned;
        stratum->offset = offset;
        apportioned = cumulative;
        offset += stratum->quota;
    }
}

static double bounded_margin(double margin)
{
    return fmax(-4.0, fmin(4.0, margin));
}

static bool valid_features(const double *features)
{
    if(!features) return false;
    for(size_t i = 0; i < MVGP_PREDICTION_FEATURES; i++)
        if(!isfinite(features[i]) && !isnan(features[i])) return false;
    return true;
}

static bool valid_example(const MvgpPredictionExample *example)
{
    const MvgpConditionVector *vector = example->conditions;
    if(example->fold >= MVGP_PREDICTION_FOLDS || !vector || !valid_features(example->features) ||
       ((vector->active | vector->known | vector->passed | vector->exact) & ~condition_mask) ||
       (vector->passed & ~vector->known)) return false;
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++)
        if((vector->exact & (UINT64_C(1) << i)) && !isfinite(vector->margin[i])) return false;
    return true;
}

static bool observed(const MvgpPredictionExample *example, unsigned condition, bool exact)
{
    const uint64_t mask = exact ? example->conditions->exact : example->conditions->known;
    return (mask & (UINT64_C(1) << condition)) != 0;
}

static unsigned passed(const MvgpPredictionExample *example, unsigned condition)
{
    return (example->conditions->passed & (UINT64_C(1) << condition)) != 0;
}

static uint64_t sample_random(uint64_t *state)
{
    uint64_t value = (*state += UINT64_C(0x9e3779b97f4a7c15));
    value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}

static bool replenish_fit_class(const MvgpPredictionExample *examples, const uint8_t *valid, size_t count,
                                unsigned condition, unsigned label, size_t *sample, size_t used, uint64_t *random)
{
    size_t present[CLASS_MINIMUM], replacements[CLASS_MINIMUM];
    size_t present_count = 0;
    for(size_t i = 0; i < used; i++) {
        if(passed(&examples[sample[i]], condition) != label) continue;
        present[present_count++] = sample[i];
        if(present_count == CLASS_MINIMUM) return true;
    }

    size_t needed = CLASS_MINIMUM - present_count;
    size_t eligible = 0, replacement_count = 0;
    for(size_t i = 0; i < count; i++) {
        const MvgpPredictionExample *example = &examples[i];
        if(!valid[i] || example->fold != MVGP_PREDICTION_TRAIN || !observed(example, condition, false) ||
           passed(example, condition) != label) continue;
        size_t j = 0;
        while(j < present_count && present[j] != i) j++;
        if(j < present_count) continue;
        eligible++;
        const size_t slot = replacement_count < needed ? replacement_count++ : sample_random(random) % eligible;
        if(slot < needed) replacements[slot] = i;
    }
    if(replacement_count != needed) return false;

    size_t other_remaining = used - present_count;
    for(size_t i = 0; i < used && needed; i++) {
        if(passed(&examples[sample[i]], condition) == label) continue;
        if(sample_random(random) % other_remaining < needed) sample[i] = replacements[--needed];
        other_remaining--;
    }
    return needed == 0;
}

static MvgpBoostModel *fit_head(const MvgpPredictionExample *examples, const uint8_t *row_stratum,
                               size_t count, unsigned condition, bool exact, size_t total,
                               const MvgpBoostBackend *backend, bool allow_cpu,
                               double *rows, double *labels, double *mean, uint32_t *fit_rows, bool *cuda)
{
    const size_t selected = total < FIT_LIMIT ? total : FIT_LIMIT;
    if(selected < FIT_MINIMUM) return NULL;
    const bool stratified = selected < total;
    size_t sample[FIT_LIMIT];
    FitStratum strata[FIT_STRATA] = {0};
    size_t eligible = 0, used = 0;
    double sum = 0;
    uint64_t random = UINT64_C(0xe9d8f1473a2c5b61) ^ condition ^ ((uint64_t)exact << 32);
    for(size_t i = 0; i < count; i++) {
        const MvgpPredictionExample *example = &examples[i];
        if(!row_stratum[i] || example->fold != MVGP_PREDICTION_TRAIN || !observed(example, condition, exact)) continue;
        eligible++;
        sum += exact ? bounded_margin(example->conditions->margin[condition]) : passed(example, condition);
        if(stratified) strata[row_stratum[i] - 1].population++;
        else if(used < selected) sample[used++] = i;
    }
    if(eligible != total) return NULL;
    if(stratified) {
        assign_fit_quotas(strata, eligible, selected);
        for(size_t i = 0; i < count; i++) {
            const MvgpPredictionExample *example = &examples[i];
            if(!row_stratum[i] || example->fold != MVGP_PREDICTION_TRAIN || !observed(example, condition, exact)) continue;
            FitStratum *stratum = &strata[row_stratum[i] - 1];
            if(!stratum->quota) continue;
            size_t slot = stratum->seen++;
            if(slot < stratum->quota) used++;
            else slot = sample_random(&random) % stratum->seen;
            if(slot < stratum->quota) sample[stratum->offset + slot] = i;
        }
    }
    if(used != selected) return NULL;
    if(!exact) {
        size_t positive = 0;
        for(size_t i = 0; i < used; i++) positive += passed(&examples[sample[i]], condition);
        if((positive < CLASS_MINIMUM || used - positive < CLASS_MINIMUM) &&
           (!stratified || !replenish_fit_class(examples, row_stratum, count, condition,
                                                      positive < CLASS_MINIMUM, sample, used, &random)))
            return NULL;
    }
    for(size_t slot = 0; slot < used; slot++) {
        const MvgpPredictionExample *example = &examples[sample[slot]];
        memcpy(rows + slot * MVGP_PREDICTION_FEATURES, example->features,
               MVGP_PREDICTION_FEATURES * sizeof(*rows));
        for(unsigned j = MVGP_CONDITION_LOCAL_COUNT; j < MVGP_CONDITIONS; j++) {
            rows[slot * MVGP_PREDICTION_FEATURES + MVGP_PREDICTION_MARGIN_OFFSET + j] = NAN;
            rows[slot * MVGP_PREDICTION_FEATURES + MVGP_PREDICTION_ACTIVE_OFFSET + j] = 0;
        }
        labels[slot] = exact ? bounded_margin(example->conditions->margin[condition]) : passed(example, condition);
    }
    *mean = sum / (double)eligible;
    *fit_rows = (uint32_t)used;
    const MvgpBoostParams params = {.rounds = MODEL_ROUNDS, .depth = MODEL_DEPTH, .bins = 32,
        .min_child = 8, .learning_rate = 0.1, .lambda = 1};
    MvgpBoostModel *model = mvgp_boost_train(rows, labels, used, MVGP_PREDICTION_FEATURES, &params, backend);
    *cuda = model && backend;
    if(!model && backend && allow_cpu)
        model = mvgp_boost_train(rows, labels, used, MVGP_PREDICTION_FEATURES, &params, NULL);
    return model;
}

static int calibration_order(const void *left, const void *right)
{
    const double a = ((const CalibratedExample *)left)->score;
    const double b = ((const CalibratedExample *)right)->score;
    return (a > b) - (a < b);
}

static bool calibrate(ConditionHead *head, CalibratedExample *examples, size_t count)
{
    qsort(examples, count, sizeof(*examples), calibration_order);
    const size_t target = (count + CALIBRATION_POINTS - 1) / CALIBRATION_POINTS;
    for(size_t first = 0; first < count;) {
        size_t end = first;
        unsigned positives = 0;
        do {
            const double score = examples[end].score;
            do { positives += examples[end++].passed; } while(end < count && examples[end].score == score);
        } while(end < count && end - first < target);
        if(head->points >= CALIBRATION_POINTS) return false;
        CalibrationPoint point = {.upper = examples[end - 1].score, .count = (uint32_t)(end - first), .passed = positives};
        point.probability = (point.passed + 1.0) / (point.count + 2.0);
        head->calibration[head->points++] = point;
        while(head->points >= 2) {
            CalibrationPoint *right = &head->calibration[head->points - 1];
            CalibrationPoint *left = &head->calibration[head->points - 2];
            if(left->probability <= right->probability) break;
            left->upper = right->upper;
            left->count += right->count;
            left->passed += right->passed;
            left->probability = (left->passed + 1.0) / (left->count + 2.0);
            head->points--;
        }
        first = end;
    }
    return head->points > 1;
}

static double calibrated_probability(const ConditionHead *head, double score)
{
    if(!head->points || !isfinite(score)) return NAN;
    unsigned slot = 0;
    while(slot + 1 < head->points && score > head->calibration[slot].upper) slot++;
    return head->calibration[slot].probability;
}

static void train_binary(ConditionHead *head, const MvgpPredictionExample *examples, const uint8_t *valid,
                          size_t count, unsigned condition, const MvgpBoostBackend *backend, bool allow_cpu,
                          double *rows, double *labels, CalibratedExample *calibration)
{
    MvgpConditionStats *stats = &head->stats;
    for(unsigned fold = 0; fold < MVGP_PREDICTION_FOLDS; fold++)
        if(stats->known[fold] < (fold == MVGP_PREDICTION_TRAIN ? FIT_MINIMUM : VALIDATION_MINIMUM) ||
           stats->passed[fold] < CLASS_MINIMUM || stats->known[fold] - stats->passed[fold] < CLASS_MINIMUM) return;
    double training_mean;
    bool cuda = false;
    MvgpBoostModel *model = fit_head(examples, valid, count, condition, false, stats->known[0], backend,
                                    allow_cpu, rows, labels, &training_mean, &stats->binary_fit_rows, &cuda);
    if(!model) return;
    size_t used = 0;
    for(size_t i = 0; i < count; i++) {
        const MvgpPredictionExample *example = &examples[i];
        if(!valid[i] || example->fold != MVGP_PREDICTION_CALIBRATION || !observed(example, condition, false)) continue;
        const double score = mvgp_boost_predict(model, example->features);
        if(!isfinite(score)) goto rejected;
        calibration[used++] = (CalibratedExample){score, passed(example, condition)};
    }
    if(!calibrate(head, calibration, used)) goto rejected;
    double squared = 0, baseline_squared = 0;
    double predicted[RELIABILITY_BINS] = {0}, actual[RELIABILITY_BINS] = {0};
    unsigned bin_counts[RELIABILITY_BINS] = {0};
    const double baseline = (double)stats->passed[1] / stats->known[1];
    for(size_t i = 0; i < count; i++) {
        const MvgpPredictionExample *example = &examples[i];
        if(!valid[i] || example->fold != MVGP_PREDICTION_VALIDATION || !observed(example, condition, false)) continue;
        const double probability = calibrated_probability(head, mvgp_boost_predict(model, example->features));
        if(!isfinite(probability)) goto rejected;
        const unsigned label = passed(example, condition);
        const double error = probability - label, baseline_error = baseline - label;
        squared += error * error;
        baseline_squared += baseline_error * baseline_error;
        const unsigned bin = (unsigned)(probability * RELIABILITY_BINS) < RELIABILITY_BINS ?
            (unsigned)(probability * RELIABILITY_BINS) : RELIABILITY_BINS - 1;
        predicted[bin] += probability;
        actual[bin] += label;
        bin_counts[bin]++;
    }
    stats->brier = squared / stats->known[2];
    stats->baseline_brier = baseline_squared / stats->known[2];
    stats->calibration_error = 0;
    for(unsigned i = 0; i < RELIABILITY_BINS; i++)
        if(bin_counts[i]) stats->calibration_error += fabs(predicted[i] - actual[i]) / stats->known[2];
    if(stats->brier < stats->baseline_brier * 0.99 && stats->calibration_error <= 0.15) {
        head->binary = model;
        stats->calibrated = true;
        stats->binary_cuda = cuda;
        return;
    }
rejected:
    mvgp_boost_free(model);
    head->points = 0;
}

static void train_margin(ConditionHead *head, const MvgpPredictionExample *examples, const uint8_t *valid,
                          size_t count, unsigned condition, const MvgpBoostBackend *backend, bool allow_cpu,
                          double *rows, double *labels)
{
    MvgpConditionStats *stats = &head->stats;
    if(stats->exact[0] < FIT_MINIMUM || stats->exact[2] < VALIDATION_MINIMUM) return;
    double baseline;
    bool cuda = false;
    MvgpBoostModel *model = fit_head(examples, valid, count, condition, true, stats->exact[0], backend,
                                    allow_cpu, rows, labels, &baseline, &stats->margin_fit_rows, &cuda);
    if(!model) return;
    double squared = 0, baseline_squared = 0, absolute = 0, baseline_absolute = 0;
    for(size_t i = 0; i < count; i++) {
        const MvgpPredictionExample *example = &examples[i];
        if(!valid[i] || example->fold != MVGP_PREDICTION_VALIDATION || !observed(example, condition, true)) continue;
        const double prediction = mvgp_boost_predict(model, example->features);
        if(!isfinite(prediction)) goto rejected;
        const double actual = bounded_margin(example->conditions->margin[condition]);
        const double error = bounded_margin(prediction) - actual, baseline_error = baseline - actual;
        squared += error * error;
        baseline_squared += baseline_error * baseline_error;
        absolute += fabs(error);
        baseline_absolute += fabs(baseline_error);
    }
    stats->margin_mse = squared / stats->exact[2];
    stats->baseline_margin_mse = baseline_squared / stats->exact[2];
    stats->margin_mae = absolute / stats->exact[2];
    stats->baseline_margin_mae = baseline_absolute / stats->exact[2];
    if(stats->baseline_margin_mse > 1e-12 && stats->margin_mse < stats->baseline_margin_mse * 0.99 &&
       stats->margin_mae < stats->baseline_margin_mae) {
        head->margin = model;
        stats->margin_validated = true;
        stats->margin_cuda = cuda;
        return;
    }
rejected:
    mvgp_boost_free(model);
}

MvgpPredictionModel *mvgp_prediction_train(const MvgpPredictionExample *examples, size_t count,
                                          const MvgpBoostBackend *backend, bool allow_cpu)
{
    if(!examples || !count || count > MAX_EXAMPLES || (!backend && !allow_cpu)) return NULL;
    MvgpPredictionModel *model = calloc(1, sizeof(*model));
    uint8_t *valid = calloc(count, sizeof(*valid));
    double *rows = malloc(FIT_LIMIT * MVGP_PREDICTION_FEATURES * sizeof(*rows));
    double *labels = malloc(FIT_LIMIT * sizeof(*labels));
    CalibratedExample *calibration = malloc(count * sizeof(*calibration));
    if(!model || !valid || !rows || !labels || !calibration) goto done;
    model->selection_scope = condition_mask;
    for(size_t i = 0; i < count; i++) {
        if(!valid_example(&examples[i])) continue;
        valid[i] = (uint8_t)(fit_stratum(examples[i].features) + 1u);
        const MvgpConditionVector *vector = examples[i].conditions;
        model->active |= vector->active;
        for(unsigned condition = 0; condition < MVGP_CONDITIONS; condition++) {
            const uint64_t bit = UINT64_C(1) << condition;
            MvgpConditionStats *stats = &model->heads[condition].stats;
            const unsigned fold = examples[i].fold;
            stats->known[fold] += (vector->known & bit) != 0;
            stats->passed[fold] += (vector->passed & bit) != 0;
            stats->exact[fold] += (vector->exact & bit) != 0;
        }
    }
    for(unsigned condition = 0; condition < MVGP_CONDITIONS; condition++) {
        ConditionHead *head = &model->heads[condition];
        head->stats.brier = head->stats.baseline_brier = head->stats.calibration_error = NAN;
        head->stats.margin_mse = head->stats.baseline_margin_mse = NAN;
        head->stats.margin_mae = head->stats.baseline_margin_mae = NAN;
        train_binary(head, examples, valid, count, condition, backend, allow_cpu, rows, labels, calibration);
        train_margin(head, examples, valid, count, condition, backend, allow_cpu, rows, labels);
        if(head->binary) model->probability_mask |= UINT64_C(1) << condition;
        if(head->margin) model->margin_mask |= UINT64_C(1) << condition;
    }
done:
    free(calibration);
    free(labels);
    free(rows);
    free(valid);
    if(model && !(model->probability_mask | model->margin_mask)) {
        mvgp_prediction_free(model);
        model = NULL;
    }
    return model;
}

void mvgp_prediction_free(MvgpPredictionModel *model)
{
    if(!model) return;
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) {
        mvgp_boost_free(model->heads[i].binary);
        mvgp_boost_free(model->heads[i].margin);
    }
    free(model);
}

void mvgp_prediction_predict(const MvgpPredictionModel *model, const double *features,
                             MvgpConditionPrediction *prediction)
{
    if(!prediction) return;
    *prediction = (MvgpConditionPrediction){0};
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) prediction->probability[i] = prediction->margin[i] = NAN;
    if(!model || !valid_features(features)) return;
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) {
        const ConditionHead *head = &model->heads[i];
        const uint64_t bit = UINT64_C(1) << i;
        if(head->binary) {
            const double value = calibrated_probability(head, mvgp_boost_predict(head->binary, features));
            if(isfinite(value)) {
                prediction->probability[i] = value;
                prediction->probability_known |= bit;
            }
        }
        if(head->margin) {
            const double value = mvgp_boost_predict(head->margin, features);
            if(isfinite(value)) {
                prediction->margin[i] = bounded_margin(value);
                prediction->margin_known |= bit;
            }
        }
    }
}

uint64_t mvgp_prediction_scoring_mask(const MvgpPredictionModel *model)
{
    return model ? (model->probability_mask | model->margin_mask) & model->active & model->selection_scope : 0;
}

uint64_t mvgp_prediction_active_mask(const MvgpPredictionModel *model)
{
    return model ? model->active : 0;
}

double mvgp_prediction_score(const MvgpPredictionModel *model, const double *features, double *blocks_margin)
{
    if(blocks_margin) *blocks_margin = NAN;
    if(!model || !valid_features(features)) return NAN;
    uint64_t available = mvgp_prediction_scoring_mask(model);
    double worst = 0, deficit_sum = 0, surplus_sum = 0, preservation = 0;
    double blocks = NAN;
    bool preceding_known = false, preceding_blocked = false;
    unsigned count = 0;
    while(available) {
        const unsigned i = (unsigned)__builtin_ctzll(available);
        available &= available - 1;
        if(!(features[MVGP_PREDICTION_ACTIVE_OFFSET + i] > 0.5)) continue;
        const ConditionHead *head = &model->heads[i];
        double deficit, surplus = 0;
        bool passes;
        if(head->margin) {
            const double predicted = mvgp_boost_predict(head->margin, features);
            if(!isfinite(predicted)) return NAN;
            const double margin = bounded_margin(predicted);
            passes = !blocks_margin || margin >= -head->stats.margin_mae;
            if(blocks_margin && i == MVGP_CONDITION_MC_BLOCKS) blocks = margin;
            deficit = fmax(0, -margin);
            surplus = fmin(1.0, fmax(0, margin));
            if(head->binary) {
                const double probability = calibrated_probability(head, mvgp_boost_predict(head->binary, features));
                if(!isfinite(probability)) return NAN;
                deficit += 0.25 * (1.0 - probability);
            }
        } else {
            const double probability = calibrated_probability(head, mvgp_boost_predict(head->binary, features));
            if(!isfinite(probability)) return NAN;
            deficit = 1.0 - probability;
            passes = probability >= 0.5;
        }
        if(blocks_margin && i != MVGP_CONDITION_MC_BLOCKS) {
            preceding_known = true;
            preceding_blocked |= !passes;
        }
        if(isfinite(features[MVGP_PREDICTION_MARGIN_OFFSET + i]) &&
           features[MVGP_PREDICTION_MARGIN_OFFSET + i] >= 0) preservation += deficit;
        worst = fmax(worst, deficit);
        deficit_sum += deficit;
        surplus_sum += surplus;
        count++;
    }
    if(blocks_margin && preceding_known && !preceding_blocked) *blocks_margin = blocks;
    return count ? -worst - 0.25 * deficit_sum / count - 0.25 * preservation / count + 0.05 * surplus_sum / count : NAN;
}

const MvgpConditionStats *mvgp_prediction_stats(const MvgpPredictionModel *model, unsigned condition)
{
    return model && condition < MVGP_CONDITIONS ? &model->heads[condition].stats : NULL;
}

typedef struct {
    unsigned char *output;
    const unsigned char *input;
    size_t position, size;
    bool ok;
} Codec;

static void bytes(Codec *codec, void *value, size_t size)
{
    if(!codec->ok || size > codec->size - codec->position) { codec->ok = false; return; }
    if(codec->output) memcpy(codec->output + codec->position, value, size);
    else if(codec->input) memcpy(value, codec->input + codec->position, size);
    codec->position += size;
}

static void integer(Codec *codec, uint64_t *value, unsigned width)
{
    unsigned char encoded[8];
    if(!codec->input) for(unsigned i = 0; i < width; i++) encoded[i] = (unsigned char)(*value >> (8 * i));
    bytes(codec, encoded, width);
    if(codec->input && codec->ok) {
        *value = 0;
        for(unsigned i = 0; i < width; i++) *value |= (uint64_t)encoded[i] << (8 * i);
    }
}

static void u32(Codec *codec, uint32_t *value)
{
    uint64_t integer_value = *value;
    integer(codec, &integer_value, 4);
    if(codec->input) *value = (uint32_t)integer_value;
}

static void number(Codec *codec, double *value)
{
    uint64_t representation = 0;
    if(!codec->input) memcpy(&representation, value, sizeof(representation));
    integer(codec, &representation, 8);
    if(codec->input) memcpy(value, &representation, sizeof(representation));
}

static void code_stats(Codec *codec, MvgpConditionStats *stats)
{
    for(unsigned i = 0; i < MVGP_PREDICTION_FOLDS; i++) {
        u32(codec, &stats->known[i]);
        u32(codec, &stats->passed[i]);
        u32(codec, &stats->exact[i]);
    }
    u32(codec, &stats->binary_fit_rows);
    u32(codec, &stats->margin_fit_rows);
    number(codec, &stats->brier);
    number(codec, &stats->baseline_brier);
    number(codec, &stats->calibration_error);
    number(codec, &stats->margin_mse);
    number(codec, &stats->baseline_margin_mse);
    number(codec, &stats->margin_mae);
    number(codec, &stats->baseline_margin_mae);
    uint32_t flags = stats->calibrated | ((uint32_t)stats->margin_validated << 1) |
                     ((uint32_t)stats->binary_cuda << 2) | ((uint32_t)stats->margin_cuda << 3);
    u32(codec, &flags);
    if(codec->input) {
        if(flags > 15) codec->ok = false;
        stats->calibrated = (flags & 1) != 0;
        stats->margin_validated = (flags & 2) != 0;
        stats->binary_cuda = (flags & 4) != 0;
        stats->margin_cuda = (flags & 8) != 0;
        uint64_t known = 0, exact = 0;
        for(unsigned i = 0; i < MVGP_PREDICTION_FOLDS; i++) {
            if(stats->known[i] > MAX_EXAMPLES || stats->passed[i] > stats->known[i] || stats->exact[i] > MAX_EXAMPLES)
                codec->ok = false;
            if(stats->calibrated && (stats->known[i] < (i ? VALIDATION_MINIMUM : FIT_MINIMUM) ||
               stats->passed[i] < CLASS_MINIMUM || stats->known[i] - stats->passed[i] < CLASS_MINIMUM))
                codec->ok = false;
            known += stats->known[i];
            exact += stats->exact[i];
        }
        if(known > MAX_EXAMPLES || exact > MAX_EXAMPLES || stats->binary_fit_rows > FIT_LIMIT ||
           stats->margin_fit_rows > FIT_LIMIT || stats->binary_fit_rows > stats->known[0] ||
           stats->margin_fit_rows > stats->exact[0] || (stats->binary_cuda && !stats->calibrated) ||
           (stats->margin_cuda && !stats->margin_validated)) codec->ok = false;
        if(stats->calibrated && stats->binary_fit_rows < FIT_MINIMUM) codec->ok = false;
        if(stats->margin_validated && (stats->margin_fit_rows < FIT_MINIMUM ||
           stats->exact[2] < VALIDATION_MINIMUM)) codec->ok = false;
        if(stats->calibrated && (!(stats->brier >= 0 && stats->brier <= 1) ||
           !(stats->baseline_brier > 0 && stats->baseline_brier <= 1) ||
           !(stats->calibration_error >= 0 && stats->calibration_error <= 0.15) ||
           !(stats->brier < stats->baseline_brier * 0.99))) codec->ok = false;
        if(stats->margin_validated && (!(stats->margin_mse >= 0 && stats->margin_mse <= 64) ||
           !(stats->baseline_margin_mse > 1e-12 && stats->baseline_margin_mse <= 64) ||
           !(stats->margin_mae >= 0 && stats->margin_mae <= 8) ||
           !(stats->baseline_margin_mae > 0 && stats->baseline_margin_mae <= 8) ||
           !(stats->margin_mse < stats->baseline_margin_mse * 0.99) ||
           !(stats->margin_mae < stats->baseline_margin_mae))) codec->ok = false;
    }
}

static bool valid_tree(const MvgpBoostModel *model)
{
    if(!model || model->features != MVGP_PREDICTION_FEATURES || !model->trees || model->trees > MODEL_ROUNDS ||
       model->nodes < model->trees || model->nodes > MODEL_MAX_NODES || !isfinite(model->base_score) ||
       !model->roots || !model->tree) return false;
    for(uint32_t t = 0; t < model->trees; t++) {
        const uint32_t first = model->roots[t], end = t + 1 < model->trees ? model->roots[t + 1] : model->nodes;
        if((!t && first) || first >= end || end > model->nodes) return false;
        for(uint32_t i = first; i < end; i++) {
            const MvgpBoostNode *node = &model->tree[i];
            if(node->feature == UINT32_MAX) { if(!isfinite(node->value)) return false; }
            else if(node->feature >= model->features ||
                    (node->feature >= MVGP_PREDICTION_MARGIN_OFFSET + MVGP_CONDITION_LOCAL_COUNT &&
                     node->feature < MVGP_PREDICTION_ACTIVE_OFFSET) ||
                    node->feature >= MVGP_PREDICTION_ACTIVE_OFFSET + MVGP_CONDITION_LOCAL_COUNT ||
                    node->missing_left > 1 || node->left <= i ||
                    node->right <= node->left || node->right >= end ||
                    (!isfinite(node->value) && node->value != INFINITY)) return false;
        }
    }
    return true;
}

static void code_tree(Codec *codec, MvgpBoostModel **pointer)
{
    uint32_t present = *pointer != NULL;
    u32(codec, &present);
    if(present > 1) { codec->ok = false; return; }
    if(!present || !codec->ok) return;
    if(codec->input) {
        *pointer = calloc(1, sizeof(**pointer));
        if(!*pointer) { codec->ok = false; return; }
        (*pointer)->features = MVGP_PREDICTION_FEATURES;
    }
    MvgpBoostModel *model = *pointer;
    u32(codec, &model->trees);
    u32(codec, &model->nodes);
    number(codec, &model->base_score);
    if(!codec->ok || !model->trees || model->trees > MODEL_ROUNDS || model->nodes < model->trees ||
       model->nodes > MODEL_MAX_NODES) { codec->ok = false; return; }
    if(codec->input) {
        model->roots = malloc(model->trees * sizeof(*model->roots));
        model->tree = calloc(model->nodes, sizeof(*model->tree));
        if(!model->roots || !model->tree) { codec->ok = false; return; }
    }
    for(uint32_t i = 0; i < model->trees; i++) u32(codec, &model->roots[i]);
    for(uint32_t i = 0; i < model->nodes; i++) {
        MvgpBoostNode *node = &model->tree[i];
        u32(codec, &node->left);
        u32(codec, &node->right);
        u32(codec, &node->feature);
        u32(codec, &node->missing_left);
        number(codec, &node->value);
    }
    if(codec->ok && !valid_tree(model)) codec->ok = false;
}

static void code_model(Codec *codec, MvgpPredictionModel *model)
{
    unsigned char magic[8] = {'M','V','G','P','R','0','0','2'};
    bytes(codec, magic, sizeof(magic));
    const bool legacy = codec->input && !memcmp(magic, "MVGPR001", sizeof(magic));
    if(!legacy && memcmp(magic, "MVGPR002", sizeof(magic))) {
        codec->ok = false;
        return;
    }
    uint32_t features = MVGP_PREDICTION_FEATURES, conditions = MVGP_CONDITIONS;
    u32(codec, &features);
    u32(codec, &conditions);
    integer(codec, &model->active, 8);
    integer(codec, &model->probability_mask, 8);
    integer(codec, &model->margin_mask, 8);
    if(legacy) model->selection_scope = MVGP_LOCAL_CONDITION_MASK;
    else integer(codec, &model->selection_scope, 8);
    if(features != MVGP_PREDICTION_FEATURES || conditions != MVGP_CONDITIONS ||
       ((model->active | model->probability_mask | model->margin_mask | model->selection_scope) & ~condition_mask) ||
       !model->selection_scope ||
       !(model->probability_mask | model->margin_mask)) codec->ok = false;
    for(unsigned i = 0; codec->ok && i < MVGP_CONDITIONS; i++) {
        ConditionHead *head = &model->heads[i];
        const uint64_t bit = UINT64_C(1) << i;
        code_stats(codec, &head->stats);
        uint32_t points = head->points;
        u32(codec, &points);
        if(points > CALIBRATION_POINTS) { codec->ok = false; return; }
        if(codec->input) head->points = points;
        uint64_t calibration_count = 0, calibration_passed = 0;
        for(unsigned j = 0; codec->ok && j < points; j++) {
            CalibrationPoint *point = &head->calibration[j];
            number(codec, &point->upper);
            number(codec, &point->probability);
            u32(codec, &point->count);
            u32(codec, &point->passed);
            if(!isfinite(point->upper) || !(point->probability >= 0 && point->probability <= 1) ||
               !point->count || point->count > MAX_EXAMPLES || point->passed > point->count ||
               fabs(point->probability - (point->passed + 1.0) / (point->count + 2.0)) > 1e-12 ||
               (j && (point->upper <= head->calibration[j - 1].upper ||
                      point->probability < head->calibration[j - 1].probability))) codec->ok = false;
            calibration_count += point->count;
            calibration_passed += point->passed;
        }
        code_tree(codec, &head->binary);
        code_tree(codec, &head->margin);
        if(((model->probability_mask & bit) != 0) != (head->binary != NULL) ||
           ((model->margin_mask & bit) != 0) != (head->margin != NULL) ||
           head->stats.calibrated != (head->binary != NULL) || head->stats.margin_validated != (head->margin != NULL) ||
           (head->binary ? head->points < 2 || calibration_count != head->stats.known[1] ||
                          calibration_passed != head->stats.passed[1] : head->points != 0)) codec->ok = false;
    }
}

size_t mvgp_prediction_bytes(const MvgpPredictionModel *model)
{
    if(!model || sizeof(double) != 8 || DBL_MANT_DIG != 53 || DBL_MAX_EXP != 1024) return 0;
    Codec codec = {.size = MAX_PACKED_BYTES, .ok = true};
    code_model(&codec, (MvgpPredictionModel *)model);
    return codec.ok ? codec.position : 0;
}

bool mvgp_prediction_pack(const MvgpPredictionModel *model, void *data, size_t size)
{
    if(!data || !size || size != mvgp_prediction_bytes(model)) return false;
    Codec codec = {.output = data, .size = size, .ok = true};
    code_model(&codec, (MvgpPredictionModel *)model);
    return codec.ok && codec.position == size;
}

MvgpPredictionModel *mvgp_prediction_unpack(const void *data, size_t size)
{
    if(!data || !size || size > MAX_PACKED_BYTES || sizeof(double) != 8 || DBL_MANT_DIG != 53 || DBL_MAX_EXP != 1024) return NULL;
    MvgpPredictionModel *model = calloc(1, sizeof(*model));
    if(!model) return NULL;
    Codec codec = {.input = data, .size = size, .ok = true};
    code_model(&codec, model);
    if(!codec.ok || codec.position != size) {
        mvgp_prediction_free(model);
        model = NULL;
    }
    return model;
}
