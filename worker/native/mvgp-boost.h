#ifndef MVGP_BOOST_H
#define MVGP_BOOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t left, right, feature, missing_left;
    double value;
} MvgpBoostNode;

typedef struct {
    uint32_t features, trees, nodes;
    double base_score;
    uint32_t *roots;
    MvgpBoostNode *tree;
} MvgpBoostModel;

typedef struct {
    uint32_t rounds, depth, bins, min_child;
    double learning_rate, lambda, base_score;
    bool fixed_base_score;
} MvgpBoostParams;

typedef struct {
    double gradient;
    uint64_t count;
} MvgpBoostBin;

typedef struct {
    void *(*begin)(const uint8_t *bins, size_t rows, size_t features, size_t max_bins);
    bool (*gradients)(void *context, const double *gradient);
    bool (*histogram)(void *context, const uint32_t *rows, size_t count, MvgpBoostBin *bins);
    void (*end)(void *context);
} MvgpBoostBackend;

enum {
    MVGP_BOOST_MAX_ROWS = 262144,
    MVGP_BOOST_MAX_FEATURES = 128,
    MVGP_BOOST_MAX_ROUNDS = 64,
    MVGP_BOOST_MAX_DEPTH = 8,
    MVGP_BOOST_MAX_BINS = 255
};

MvgpBoostModel *mvgp_boost_train(const double *rows, const double *labels, size_t count, size_t features,
                               const MvgpBoostParams *params, const MvgpBoostBackend *backend);
MvgpBoostModel *mvgp_boost_extend(const MvgpBoostModel *previous, const double *rows, const double *labels,
                                size_t count, size_t features, const MvgpBoostParams *params,
                                const MvgpBoostBackend *backend);
double mvgp_boost_predict(const MvgpBoostModel *model, const double *row);
double mvgp_boost_predict_range(const MvgpBoostModel *model, const double *row, uint32_t begin, uint32_t end);
void mvgp_boost_free(MvgpBoostModel *model);

#endif
