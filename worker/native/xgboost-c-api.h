/* SPDX-License-Identifier: Apache-2.0
 * Supported surface of the XGBoost 3.4.2 C API.
 * Copyright 2015-2025 XGBoost Contributors.
 */

#ifndef MVGP_XGBOOST_C_API_H
#define MVGP_XGBOOST_C_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t bst_ulong;
typedef void *DMatrixHandle;
typedef void *BoosterHandle;

const char *XGBGetLastError(void);
int XGDMatrixCreateFromMat(const float *data, bst_ulong nrow, bst_ulong ncol, float missing, DMatrixHandle *out);
int XGDMatrixFree(DMatrixHandle handle);
int XGDMatrixSetFloatInfo(DMatrixHandle handle, const char *field, const float *array, bst_ulong len);
int XGDMatrixGetFloatInfo(const DMatrixHandle handle, const char *field, bst_ulong *out_len, const float **out_dptr);
int XGDMatrixNumRow(DMatrixHandle handle, bst_ulong *out);
int XGDMatrixNumCol(DMatrixHandle handle, bst_ulong *out);
int XGDMatrixNumNonMissing(DMatrixHandle handle, bst_ulong *out);

int XGBoosterCreate(const DMatrixHandle dmats[], bst_ulong len, BoosterHandle *out);
int XGBoosterFree(BoosterHandle handle);
int XGBoosterSetParam(BoosterHandle handle, const char *name, const char *value);
int XGBoosterUpdateOneIter(BoosterHandle handle, int iter, DMatrixHandle dtrain);
int XGBoosterBoostedRounds(BoosterHandle handle, int *out);
int XGBoosterGetNumFeature(BoosterHandle handle, bst_ulong *out);
int XGBoosterPredict(BoosterHandle handle, DMatrixHandle dmat, int option_mask, unsigned ntree_limit, int training,
                     bst_ulong *out_len, const float **out_result);
int XGBoosterPredictFromDMatrix(BoosterHandle handle, DMatrixHandle dmat, const char *config,
                                const bst_ulong **out_shape, bst_ulong *out_dim, const float **out_result);

#ifdef __cplusplus
}
#endif

#endif
