#ifndef MGEN_EXECUTION_ARCHIVE_H
#define MGEN_EXECUTION_ARCHIVE_H

#include "mgen-final-client.h"

char *mgen_archive_gzip_payload(const char *data, size_t size, size_t *compressed_size);
bool mgen_archive_open(void);
bool mgen_reserve_history(const MgenFinalRequest *request, const GpContract *contract);
int mgen_archive_claim(const char *id, json_object **cached);
bool mgen_archive_replay(json_object *cached, int fd, int64_t deadline);
int mgen_archive_try_reuse(const MgenFinalRequest *request, const char *evaluation_key, const char *work_id,
                          const char *worker_binary, int claim, int fd, int64_t deadline);
json_object *mgen_archive_admit(const MgenFinalRequest *request, const GpContract *contract,
                                const char *attempt, const char *strategy_key, const char *evaluation_key,
                                const unsigned char *program, size_t size, const LabRisk *risk, json_object *source,
                                const char *work_id, json_object *attestation);
bool mgen_archive_finish(json_object *event, const char *state, json_object *report,
                         json_object *holdout, const char *technical_error, const MgenFinalResult *result);
#endif
