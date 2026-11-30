/* SPDX-License-Identifier: Apache-2.0 */

#include "xgboost-c-api.h"
#include "mvgp-boost.h"

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <json-c/json.h>

enum { MATRIX_HANDLE = 0x58474d31, BOOSTER_HANDLE = 0x58474231 };

typedef struct {
    uint32_t kind;
    size_t rows, features, non_missing;
    double *values, *labels;
    float *label_info;
} DenseMatrix;

typedef struct {
    uint32_t kind;
    size_t features;
    MvgpBoostParams params;
    MvgpBoostModel *model;
} Booster;

typedef struct {
    float *values;
    size_t capacity;
    bst_ulong shape[2];
} Prediction;

static _Thread_local char last_error[256];
static pthread_once_t prediction_once = PTHREAD_ONCE_INIT;
static pthread_key_t prediction_key;
static int prediction_key_status;

static int fail(const char *message)
{
    snprintf(last_error, sizeof(last_error), "%s", message);
    return -1;
}

const char *XGBGetLastError(void)
{
    return last_error;
}

static DenseMatrix *matrix_handle(DMatrixHandle handle)
{
    return handle && *(const uint32_t *)handle == MATRIX_HANDLE ? handle : NULL;
}

static Booster *booster_handle(BoosterHandle handle)
{
    return handle && *(const uint32_t *)handle == BOOSTER_HANDLE ? handle : NULL;
}

int XGDMatrixCreateFromMat(const float *data, bst_ulong nrow, bst_ulong ncol, float missing, DMatrixHandle *out)
{
    if(!out) return fail("DMatrix output is required.");
    *out = NULL;
    if(nrow > MVGP_BOOST_MAX_ROWS || !ncol || ncol > MVGP_BOOST_MAX_FEATURES || (nrow && !data))
        return fail("Unsupported dense DMatrix dimensions.");

    DenseMatrix *matrix = calloc(1, sizeof(*matrix));
    if(!matrix) return fail("Could not allocate DMatrix.");
    matrix->kind = MATRIX_HANDLE;
    matrix->rows = (size_t)nrow;
    matrix->features = (size_t)ncol;
    const size_t elements = matrix->rows * matrix->features;
    if(elements) {
        matrix->values = malloc(elements * sizeof(*matrix->values));
        if(!matrix->values) {
            free(matrix);
            return fail("Could not allocate dense DMatrix values.");
        }
    }
    for(size_t i = 0; i < elements; i++) {
        if(isnan(data[i]) || data[i] == missing) matrix->values[i] = NAN;
        else if(isfinite(data[i])) {
            matrix->values[i] = data[i];
            matrix->non_missing++;
        } else {
            XGDMatrixFree(matrix);
            return fail("DMatrix value is infinite and does not match the missing value.");
        }
    }
    *out = matrix;
    return 0;
}

int XGDMatrixFree(DMatrixHandle handle)
{
    DenseMatrix *matrix = matrix_handle(handle);
    if(!matrix) return fail("Invalid DMatrix handle.");
    free(matrix->values);
    free(matrix->labels);
    free(matrix->label_info);
    free(matrix);
    return 0;
}

int XGDMatrixSetFloatInfo(DMatrixHandle handle, const char *field, const float *array, bst_ulong len)
{
    DenseMatrix *matrix = matrix_handle(handle);
    if(!matrix || !field || strcmp(field, "label"))
        return fail("Only float label metadata is supported for dense DMatrix.");
    if(len != matrix->rows || (len && !array)) return fail("DMatrix label count must match the row count.");

    double *labels = len ? malloc(matrix->rows * sizeof(*labels)) : NULL;
    float *info = len ? malloc(matrix->rows * sizeof(*info)) : NULL;
    if(len && (!labels || !info)) {
        free(labels);
        free(info);
        return fail("Could not allocate DMatrix labels.");
    }
    for(size_t row = 0; row < matrix->rows; row++) {
        if(!isfinite(array[row])) {
            free(labels);
            free(info);
            return fail("DMatrix labels must be finite.");
        }
        labels[row] = array[row];
        info[row] = array[row];
    }
    free(matrix->labels);
    free(matrix->label_info);
    matrix->labels = labels;
    matrix->label_info = info;
    return 0;
}

int XGDMatrixGetFloatInfo(const DMatrixHandle handle, const char *field, bst_ulong *out_len, const float **out_dptr)
{
    const DenseMatrix *matrix = matrix_handle(handle);
    if(!matrix || !field || strcmp(field, "label") || !out_len || !out_dptr)
        return fail("Invalid dense DMatrix label metadata request.");
    *out_len = matrix->label_info ? matrix->rows : 0;
    *out_dptr = matrix->label_info;
    return 0;
}

int XGDMatrixNumRow(DMatrixHandle handle, bst_ulong *out)
{
    const DenseMatrix *matrix = matrix_handle(handle);
    if(!matrix || !out) return fail("Invalid DMatrix row count request.");
    *out = matrix->rows;
    return 0;
}

int XGDMatrixNumCol(DMatrixHandle handle, bst_ulong *out)
{
    const DenseMatrix *matrix = matrix_handle(handle);
    if(!matrix || !out) return fail("Invalid DMatrix column count request.");
    *out = matrix->features;
    return 0;
}

int XGDMatrixNumNonMissing(DMatrixHandle handle, bst_ulong *out)
{
    const DenseMatrix *matrix = matrix_handle(handle);
    if(!matrix || !out) return fail("Invalid DMatrix non-missing count request.");
    *out = matrix->non_missing;
    return 0;
}

int XGBoosterCreate(const DMatrixHandle dmats[], bst_ulong len, BoosterHandle *out)
{
    if(!out) return fail("Booster output is required.");
    *out = NULL;
    if((len && !dmats) || len > SIZE_MAX / sizeof(*dmats)) return fail("Invalid Booster matrix list.");
    size_t features = 0;
    for(bst_ulong i = 0; i < len; i++) {
        const DenseMatrix *matrix = matrix_handle(dmats[i]);
        if(!matrix || (features && matrix->features != features)) return fail("Inconsistent Booster matrix features.");
        features = matrix->features;
    }
    Booster *booster = calloc(1, sizeof(*booster));
    if(!booster) return fail("Could not allocate Booster.");
    booster->kind = BOOSTER_HANDLE;
    booster->features = features;
    booster->params = (MvgpBoostParams){
        .rounds = 1, .depth = 6, .bins = MVGP_BOOST_MAX_BINS, .min_child = 1,
        .learning_rate = .3, .lambda = 1, .base_score = .5
    };
    *out = booster;
    return 0;
}

int XGBoosterFree(BoosterHandle handle)
{
    Booster *booster = booster_handle(handle);
    if(!booster) return fail("Invalid Booster handle.");
    mvgp_boost_free(booster->model);
    free(booster);
    return 0;
}

static bool parse_number(const char *value, double lower, double upper, double *out)
{
    errno = 0;
    char *end = NULL;
    const double number = strtod(value, &end);
    if(end == value || *end || errno || !isfinite(number) || number < lower || number > upper) return false;
    *out = number;
    return true;
}

int XGBoosterSetParam(BoosterHandle handle, const char *name, const char *value)
{
    Booster *booster = booster_handle(handle);
    if(!booster || !name || !value) return fail("Invalid Booster parameter.");
    MvgpBoostParams *params = &booster->params;
    double number;
    if(!strcmp(name, "eta") || !strcmp(name, "learning_rate")) {
        if(parse_number(value, 0, 1, &number)) { params->learning_rate = number; return 0; }
    } else if(!strcmp(name, "lambda") || !strcmp(name, "reg_lambda")) {
        if(parse_number(value, 0, FLT_MAX, &number)) { params->lambda = number; return 0; }
    } else if(!strcmp(name, "min_child_weight")) {
        if(parse_number(value, 0, UINT32_MAX, &number)) {
            params->min_child = (uint32_t)fmax(1, ceil(number));
            return 0;
        }
    } else if(!strcmp(name, "max_depth")) {
        if(parse_number(value, 1, MVGP_BOOST_MAX_DEPTH, &number) && floor(number) == number) {
            params->depth = (uint32_t)number;
            return 0;
        }
    } else if(!strcmp(name, "max_bin")) {
        if(parse_number(value, 2, MVGP_BOOST_MAX_BINS, &number) && floor(number) == number) {
            params->bins = (uint32_t)number;
            return 0;
        }
    } else if(!strcmp(name, "base_score")) {
        if(!booster->model && parse_number(value, -FLT_MAX, FLT_MAX, &number)) {
            params->base_score = number;
            params->fixed_base_score = true;
            return 0;
        }
    } else if(!strcmp(name, "boost_from_average")) {
        if(!booster->model && (!strcmp(value, "0") || !strcmp(value, "1"))) {
            params->fixed_base_score = value[0] == '0';
            return 0;
        }
    } else if((!strcmp(name, "seed") && !strcmp(value, "0")) ||
              (!strcmp(name, "nthread") && !strcmp(value, "1")) ||
              (!strcmp(name, "booster") && !strcmp(value, "gbtree")) ||
              (!strcmp(name, "device") && !strcmp(value, "cpu")) ||
              (!strcmp(name, "objective") && !strcmp(value, "reg:squarederror")) ||
              (!strcmp(name, "tree_method") && (!strcmp(value, "auto") || !strcmp(value, "hist")))) return 0;
    snprintf(last_error, sizeof(last_error), "Unsupported value for Booster parameter %.160s.", name);
    return -1;
}

int XGBoosterUpdateOneIter(BoosterHandle handle, int iter, DMatrixHandle dtrain)
{
    Booster *booster = booster_handle(handle);
    const DenseMatrix *matrix = matrix_handle(dtrain);
    if(!booster || !matrix || iter < 0 || !matrix->labels || !matrix->rows ||
       (booster->features && booster->features != matrix->features))
        return fail("Training requires a matching dense DMatrix with labels.");
    if(booster->model && booster->model->trees == MVGP_BOOST_MAX_ROUNDS)
        return fail("Booster has reached its supported round limit.");
    MvgpBoostModel *candidate = mvgp_boost_extend(booster->model, matrix->values, matrix->labels, matrix->rows,
                                                matrix->features, &booster->params, NULL);
    if(!candidate) return fail("Could not fit a histogram regression tree.");
    mvgp_boost_free(booster->model);
    booster->model = candidate;
    booster->features = matrix->features;
    return 0;
}

int XGBoosterBoostedRounds(BoosterHandle handle, int *out)
{
    const Booster *booster = booster_handle(handle);
    if(!booster || !out) return fail("Invalid Booster round count request.");
    *out = booster->model ? (int)booster->model->trees : 0;
    return 0;
}

int XGBoosterGetNumFeature(BoosterHandle handle, bst_ulong *out)
{
    const Booster *booster = booster_handle(handle);
    if(!booster || !out) return fail("Invalid Booster feature count request.");
    *out = booster->features;
    return 0;
}

static void dispose_prediction(void *value)
{
    Prediction *result = value;
    free(result->values);
    free(result);
}

static void create_prediction_key(void)
{
    prediction_key_status = pthread_key_create(&prediction_key, dispose_prediction);
}

static Prediction *prediction_buffer(size_t rows)
{
    if(pthread_once(&prediction_once, create_prediction_key) || prediction_key_status) return NULL;
    Prediction *result = pthread_getspecific(prediction_key);
    if(!result) {
        result = calloc(1, sizeof(*result));
        if(!result) return NULL;
        if(pthread_setspecific(prediction_key, result)) { free(result); return NULL; }
    }
    if(rows > result->capacity) {
        float *values = realloc(result->values, rows * sizeof(*values));
        if(!values) return NULL;
        result->values = values;
        result->capacity = rows;
    }
    return result;
}

static Prediction *predict(BoosterHandle handle, DMatrixHandle dmat, uint32_t begin, uint32_t end)
{
    const Booster *booster = booster_handle(handle);
    const DenseMatrix *matrix = matrix_handle(dmat);
    if(!booster || !matrix || (booster->features && booster->features != matrix->features)) {
        fail("Prediction requires a matching dense DMatrix.");
        return NULL;
    }
    const uint32_t trees = booster->model ? booster->model->trees : 0;
    if(!end) end = trees;
    if(begin > end || end > trees) {
        fail("Prediction iteration range exceeds the Booster.");
        return NULL;
    }
    Prediction *result = prediction_buffer(matrix->rows);
    if(!result) {
        fail("Could not allocate prediction buffer.");
        return NULL;
    }
    for(size_t row = 0; row < matrix->rows; row++) {
        const double value = booster->model ?
            mvgp_boost_predict_range(booster->model, matrix->values + row * matrix->features, begin, end) :
            booster->params.base_score;
        if(!isfinite(value) || fabs(value) > FLT_MAX) {
            fail("Prediction is outside the float range.");
            return NULL;
        }
        result->values[row] = (float)value;
    }
    result->shape[0] = matrix->rows;
    result->shape[1] = 1;
    return result;
}

int XGBoosterPredict(BoosterHandle handle, DMatrixHandle dmat, int option_mask, unsigned ntree_limit, int training,
                     bst_ulong *out_len, const float **out_result)
{
    if(!out_len || !out_result || (option_mask != 0 && option_mask != 1) || (training != 0 && training != 1))
        return fail("Only normal and margin predictions are supported.");
    Prediction *result = predict(handle, dmat, 0, ntree_limit);
    if(!result) return -1;
    *out_len = result->shape[0];
    *out_result = result->values;
    return 0;
}

static bool json_uint32(struct json_object *config, const char *key, uint32_t *out)
{
    struct json_object *value;
    if(!json_object_object_get_ex(config, key, &value)) { *out = 0; return true; }
    if(!json_object_is_type(value, json_type_int)) return false;
    const int64_t number = json_object_get_int64(value);
    if(number < 0 || number > UINT32_MAX) return false;
    *out = (uint32_t)number;
    return true;
}

static bool read_json_boolean(struct json_object *config, const char *key, bool *out)
{
    struct json_object *value;
    if(!json_object_object_get_ex(config, key, &value)) { *out = false; return true; }
    if(!json_object_is_type(value, json_type_boolean)) return false;
    *out = json_object_get_boolean(value);
    return true;
}

int XGBoosterPredictFromDMatrix(BoosterHandle handle, DMatrixHandle dmat, const char *config,
                                const bst_ulong **out_shape, bst_ulong *out_dim, const float **out_result)
{
    if(!config || !out_shape || !out_dim || !out_result || strlen(config) >= INT_MAX)
        return fail("Prediction configuration and outputs are required.");
    struct json_tokener *parser = json_tokener_new();
    if(!parser) return fail("Could not allocate prediction configuration parser.");
    json_tokener_set_flags(parser, JSON_TOKENER_STRICT);
    struct json_object *settings = json_tokener_parse_ex(parser, config, (int)strlen(config));
    const bool parsed = json_tokener_get_error(parser) == json_tokener_success;
    json_tokener_free(parser);
    uint32_t type, begin, end;
    bool strict, training;
    const bool valid = parsed && settings && json_object_is_type(settings, json_type_object) &&
                       json_uint32(settings, "type", &type) && type <= 1 &&
                       json_uint32(settings, "iteration_begin", &begin) &&
                       json_uint32(settings, "iteration_end", &end) &&
                       read_json_boolean(settings, "strict_shape", &strict) &&
                       read_json_boolean(settings, "training", &training);
    json_object_put(settings);
    if(!valid) return fail("Unsupported DMatrix prediction configuration.");
    Prediction *result = predict(handle, dmat, begin, end);
    if(!result) return -1;
    *out_shape = result->shape;
    *out_dim = strict ? 2 : 1;
    *out_result = result->values;
    return 0;
}
