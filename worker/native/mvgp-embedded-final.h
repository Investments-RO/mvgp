#ifndef MVGP_EMBEDDED_FINAL_H
#define MVGP_EMBEDDED_FINAL_H

#include "mgen-final-client.h"

typedef enum {
    MVGP_PTL_ORIGIN_UNKNOWN,
    MVGP_PTL_ORIGIN_OUTSIDE,
    MVGP_PTL_ORIGIN_CONTROL,
    MVGP_PTL_ORIGIN_GUIDED,
    MVGP_PTL_ORIGIN_PAIRED_CONTROL,
    MVGP_PTL_ORIGIN_PAIRED_GUIDED,
    MVGP_PTL_ORIGIN_BOTH,
} MvgpPtlOrigin;

bool mvgp_final_start(const GpContract *contract, const GpMarket *market);
bool mvgp_final_validate_embedded(const GpContract *contract, const GpMarket *market,
                                  const void *program, size_t size, const LabRisk *risk,
                                  json_object *source, MgenFinalVerdict *verdict);
bool mvgp_final_publish_embedded(const MgenFinalVerdict *verdict, MvgpPtlOrigin origin, const char *operation);

#endif
