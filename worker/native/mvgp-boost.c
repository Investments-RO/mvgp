/* SPDX-License-Identifier: Apache-2.0
 * Regression objective and histogram split equations from XGBoost 3.4.2.
 * Copyright XGBoost Contributors.
 */

#include "mvgp-boost.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const MvgpBoostParams *params;
    const MvgpBoostBackend *backend;
    void *device;
    MvgpBoostModel *model;
    size_t rows, features, node_capacity;
    double *cuts, *gradient;
    uint8_t *binned, *cut_counts;
    uint32_t *indices;
    MvgpBoostBin *histogram;
} Trainer;

typedef struct {
    double gain;
    uint32_t feature, bin;
    bool missing_left;
} Split;

static int compare_double(const void *first, const void *second)
{
    const double a = *(const double *)first;
    const double b = *(const double *)second;
    return (a > b) - (a < b);
}

static size_t quantile_cuts(double *observed, size_t count, double *cuts, size_t max_bins)
{
    qsort(observed, count, sizeof(*observed), compare_double);
    size_t used = 0;
    double previous = observed[0];
    for(size_t i = 1; i < max_bins; i++) {
        const double cut = observed[i * count / max_bins];
        if(cut > previous) {
            cuts[used++] = cut;
            previous = cut;
        }
    }
    if(used == max_bins - 1) return used;

    size_t boundaries[MVGP_BOOST_MAX_BINS + 1] = {0};
    size_t distinct = 1, mapped = 0;
    for(size_t i = 1; i < count; i++) {
        if(observed[i] == observed[distinct - 1]) continue;
        if(mapped < used && observed[i] == cuts[mapped]) boundaries[++mapped] = distinct;
        observed[distinct++] = observed[i];
    }
    if(distinct <= max_bins) {
        memcpy(cuts, observed + 1, (distinct - 1) * sizeof(*cuts));
        return distinct - 1;
    }

    boundaries[used + 1] = distinct;
    while(used < max_bins - 1) {
        size_t largest = 0;
        for(size_t i = 1; i <= used; i++)
            if(boundaries[i + 1] - boundaries[i] > boundaries[largest + 1] - boundaries[largest]) largest = i;
        const size_t next = largest + 1;
        const size_t midpoint = boundaries[largest] + (boundaries[next] - boundaries[largest]) / 2;
        memmove(boundaries + next + 1, boundaries + next, (used + 2 - next) * sizeof(*boundaries));
        boundaries[next] = midpoint;
        used++;
    }
    for(size_t i = 0; i < used; i++) cuts[i] = observed[boundaries[i + 1]];
    return used;
}

static uint8_t bin_value(double value, const double *cuts, size_t count)
{
    if(isnan(value)) return UINT8_MAX;
    size_t first = 0;
    while(first < count) {
        const size_t middle = first + (count - first) / 2;
        if(value < cuts[middle]) count = middle;
        else first = middle + 1;
    }
    return (uint8_t)first;
}

static bool quantize(Trainer *trainer, const double *rows)
{
    double *observed = malloc(trainer->rows * sizeof(*observed));
    if(!observed) return false;
    const size_t bins = trainer->params->bins;
    bool valid = true;
    for(size_t feature = 0; feature < trainer->features && valid; feature++) {
        double *cuts = trainer->cuts + feature * bins;
        uint8_t *binned = trainer->binned + feature * trainer->rows;
        size_t count = 0;
        for(size_t row = 0; row < trainer->rows; row++) {
            const double value = rows[row * trainer->features + feature];
            if(isfinite(value)) observed[count++] = value;
            else if(!isnan(value)) valid = false;
        }
        if(!valid) break;
        const size_t used = count ? quantile_cuts(observed, count, cuts, bins) : 0;
        trainer->cut_counts[feature] = (uint8_t)used;
        for(size_t row = 0; row < trainer->rows; row++)
            binned[row] = bin_value(rows[row * trainer->features + feature], cuts, used);
    }
    free(observed);
    return valid;
}

static bool build_histogram(Trainer *trainer, const uint32_t *indices, size_t count)
{
    if(trainer->backend) return trainer->backend->histogram(trainer->device, indices, count, trainer->histogram);

    const size_t bins = trainer->params->bins;
    const size_t stride = bins + 1;
    memset(trainer->histogram, 0, trainer->features * stride * sizeof(*trainer->histogram));
    for(size_t feature = 0; feature < trainer->features; feature++) {
        MvgpBoostBin *histogram = trainer->histogram + feature * stride;
        const uint8_t *binned = trainer->binned + feature * trainer->rows;
        for(size_t i = 0; i < count; i++) {
            const uint32_t row = indices[i];
            const uint8_t bin = binned[row];
            MvgpBoostBin *entry = &histogram[bin == UINT8_MAX ? bins : bin];
            entry->gradient += trainer->gradient[row];
            entry->count++;
        }
    }
    return true;
}

static double fit_score(MvgpBoostBin statistic, double lambda)
{
    return statistic.gradient * (statistic.gradient / ((double)statistic.count + lambda));
}

static void consider_split(const Trainer *trainer, Split *best, MvgpBoostBin total, double root_score,
                           MvgpBoostBin left, uint32_t feature, uint32_t bin, bool missing_left)
{
    if(left.count > total.count || left.count < trainer->params->min_child ||
       total.count - left.count < trainer->params->min_child) return;
    const MvgpBoostBin right = { .gradient = total.gradient - left.gradient, .count = total.count - left.count };
    const double lambda = trainer->params->lambda;
    const double gain = fit_score(left, lambda) + fit_score(right, lambda) - root_score;
    if(isfinite(gain) && gain > best->gain) *best = (Split){ gain, feature, bin, missing_left };
}

static Split select_split(const Trainer *trainer, MvgpBoostBin total)
{
    Split best = { .feature = UINT32_MAX };
    const size_t bins = trainer->params->bins;
    const double root_score = fit_score(total, trainer->params->lambda);
    for(uint32_t feature = 0; feature < trainer->features; feature++) {
        const MvgpBoostBin *histogram = trainer->histogram + feature * (bins + 1);
        const MvgpBoostBin missing = histogram[bins];
        const uint32_t cuts = trainer->cut_counts[feature];
        MvgpBoostBin known = {0};
        for(uint32_t bin = 0; bin <= cuts; bin++) {
            known.gradient += histogram[bin].gradient;
            known.count += histogram[bin].count;
            consider_split(trainer, &best, total, root_score, known, feature, bin, false);
            if(missing.count && bin < cuts) {
                const MvgpBoostBin left = { .gradient = known.gradient + missing.gradient,
                                           .count = known.count + missing.count };
                consider_split(trainer, &best, total, root_score, left, feature, bin, true);
            }
        }
    }
    return best;
}

static size_t partition(const Trainer *trainer, uint32_t *indices, size_t count, Split split)
{
    const uint8_t *binned = trainer->binned + split.feature * trainer->rows;
    size_t middle = 0;
    for(size_t i = 0; i < count; i++) {
        const uint32_t row = indices[i];
        const uint8_t bin = binned[row];
        if(bin == UINT8_MAX ? split.missing_left : bin <= split.bin) {
            indices[i] = indices[middle];
            indices[middle++] = row;
        }
    }
    return middle;
}

static bool grow_tree(Trainer *trainer, uint32_t *indices, size_t count, uint32_t depth, uint32_t *root)
{
    if(trainer->model->nodes >= trainer->node_capacity) return false;
    *root = trainer->model->nodes++;
    MvgpBoostNode *node = &trainer->model->tree[*root];
    MvgpBoostBin total = { .count = count };
    for(size_t i = 0; i < count; i++) total.gradient += trainer->gradient[indices[i]];
    if(!isfinite(total.gradient)) return false;
    *node = (MvgpBoostNode){ .feature = UINT32_MAX, .value = -trainer->params->learning_rate *
                             (total.gradient / ((double)count + trainer->params->lambda)) };
    if(depth == trainer->params->depth || count / 2 < trainer->params->min_child) return true;
    if(!build_histogram(trainer, indices, count)) return false;
    const Split split = select_split(trainer, total);
    if(split.feature == UINT32_MAX) return true;

    const size_t left_count = partition(trainer, indices, count, split);
    if(left_count < trainer->params->min_child || count - left_count < trainer->params->min_child) return false;
    const double *cuts = trainer->cuts + split.feature * trainer->params->bins;
    *node = (MvgpBoostNode){ .feature = split.feature, .missing_left = split.missing_left,
                            .value = split.bin < trainer->cut_counts[split.feature] ? cuts[split.bin] : INFINITY };
    return grow_tree(trainer, indices, left_count, depth + 1, &node->left) &&
           grow_tree(trainer, indices + left_count, count - left_count, depth + 1, &node->right);
}

static double tree_value(const MvgpBoostModel *model, uint32_t index, const double *row)
{
    const MvgpBoostNode *node = &model->tree[index];
    while(node->feature != UINT32_MAX) {
        const double value = row[node->feature];
        const bool left = isnan(value) ? node->missing_left : value < node->value;
        node = &model->tree[left ? node->left : node->right];
    }
    return node->value;
}

double mvgp_boost_predict(const MvgpBoostModel *model, const double *row)
{
    return model ? mvgp_boost_predict_range(model, row, 0, model->trees) : NAN;
}

double mvgp_boost_predict_range(const MvgpBoostModel *model, const double *row, uint32_t begin, uint32_t end)
{
    if(!model || !row || begin > end || end > model->trees) return NAN;
    double prediction = model->base_score;
    for(uint32_t i = begin; i < end; i++) prediction += tree_value(model, model->roots[i], row);
    return prediction;
}

void mvgp_boost_free(MvgpBoostModel *model)
{
    if(!model) return;
    free(model->roots);
    free(model->tree);
    free(model);
}

static bool valid_parameters(const MvgpBoostParams *p)
{
    return p && p->rounds && p->rounds <= MVGP_BOOST_MAX_ROUNDS && p->depth <= MVGP_BOOST_MAX_DEPTH &&
           p->bins >= 2 && p->bins <= MVGP_BOOST_MAX_BINS && p->min_child &&
           isfinite(p->learning_rate) && p->learning_rate >= 0 && p->learning_rate <= 1 &&
           isfinite(p->lambda) && p->lambda >= 0 && (!p->fixed_base_score || isfinite(p->base_score));
}

static bool train_trees(Trainer *trainer, const double *rows, const double *labels, double *prediction)
{
    const uint32_t first = trainer->model->trees;
    for(size_t row = 0; row < trainer->rows; row++)
        prediction[row] = mvgp_boost_predict(trainer->model, rows + row * trainer->features);
    for(uint32_t round = first; round < first + trainer->params->rounds; round++) {
        for(size_t row = 0; row < trainer->rows; row++) {
            trainer->indices[row] = (uint32_t)row;
            trainer->gradient[row] = prediction[row] - labels[row];
            if(!isfinite(trainer->gradient[row])) return false;
        }
        if(trainer->backend && !trainer->backend->gradients(trainer->device, trainer->gradient)) return false;
        if(!grow_tree(trainer, trainer->indices, trainer->rows, 0, &trainer->model->roots[round])) return false;
        trainer->model->trees++;
        for(size_t row = 0; row < trainer->rows; row++) {
            prediction[row] += tree_value(trainer->model, trainer->model->roots[round], rows + row * trainer->features);
            if(!isfinite(prediction[row])) return false;
        }
    }
    return true;
}

MvgpBoostModel *mvgp_boost_train(const double *rows, const double *labels, size_t count, size_t features,
                               const MvgpBoostParams *params, const MvgpBoostBackend *backend)
{
    return mvgp_boost_extend(NULL, rows, labels, count, features, params, backend);
}

MvgpBoostModel *mvgp_boost_extend(const MvgpBoostModel *previous, const double *rows, const double *labels,
                                size_t count, size_t features, const MvgpBoostParams *params,
                                const MvgpBoostBackend *backend)
{
    if(!rows || !labels || !count || count > MVGP_BOOST_MAX_ROWS || !features || features > MVGP_BOOST_MAX_FEATURES ||
       !valid_parameters(params) ||
       (backend && (!backend->begin || !backend->gradients || !backend->histogram || !backend->end))) return NULL;
    if(previous && (previous->features != features ||
       previous->trees > MVGP_BOOST_MAX_ROUNDS - params->rounds)) return NULL;

    long double sum = 0;
    for(size_t row = 0; row < count; row++) {
        if(!isfinite(labels[row])) return NULL;
        sum += labels[row];
    }
    MvgpBoostModel *model = calloc(1, sizeof(*model));
    if(!model) return NULL;
    model->features = (uint32_t)features;
    model->base_score = params->fixed_base_score ? params->base_score : (double)(sum / count);
    if(previous) {
        model->base_score = previous->base_score;
        model->trees = previous->trees;
        model->nodes = previous->nodes;
    }

    const size_t node_capacity = model->nodes + params->rounds * ((UINT32_C(1) << (params->depth + 1)) - 1);
    Trainer trainer = { .params = params, .backend = backend, .model = model, .rows = count,
                        .features = features, .node_capacity = node_capacity };
    model->roots = malloc((model->trees + params->rounds) * sizeof(*model->roots));
    model->tree = malloc(node_capacity * sizeof(*model->tree));
    trainer.cuts = malloc(features * params->bins * sizeof(*trainer.cuts));
    trainer.cut_counts = malloc(features * sizeof(*trainer.cut_counts));
    trainer.binned = malloc(count * features * sizeof(*trainer.binned));
    trainer.gradient = malloc(count * sizeof(*trainer.gradient));
    trainer.indices = malloc(count * sizeof(*trainer.indices));
    trainer.histogram = malloc(features * (params->bins + 1) * sizeof(*trainer.histogram));
    double *prediction = malloc(count * sizeof(*prediction));

    bool ok = isfinite(model->base_score) && model->roots && model->tree && trainer.cuts && trainer.cut_counts &&
              trainer.binned && trainer.gradient && trainer.indices && trainer.histogram && prediction &&
              quantize(&trainer, rows);
    if(ok && previous) {
        memcpy(model->roots, previous->roots, previous->trees * sizeof(*model->roots));
        memcpy(model->tree, previous->tree, previous->nodes * sizeof(*model->tree));
    }
    if(ok && backend) {
        trainer.device = backend->begin(trainer.binned, count, features, params->bins);
        ok = trainer.device != NULL;
    }
    if(ok) ok = train_trees(&trainer, rows, labels, prediction);
    if(trainer.device) backend->end(trainer.device);
    free(prediction);
    free(trainer.histogram);
    free(trainer.indices);
    free(trainer.gradient);
    free(trainer.binned);
    free(trainer.cut_counts);
    free(trainer.cuts);
    if(!ok) {
        mvgp_boost_free(model);
        return NULL;
    }
    return model;
}
