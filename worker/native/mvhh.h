#ifndef MVHH_H
#define MVHH_H

#include <stdbool.h>
#include <stddef.h>

typedef struct MvhhClient MvhhClient;
typedef struct MvhhBatch MvhhBatch;
enum { MVHH_BATCH_SIZE = 128, MVHH_LEASE_SECONDS = 300 };
typedef enum {
    MVHH_UNAVAILABLE = -1, MVHH_BUSY = 0, MVHH_GRANTED = 1, MVHH_COMPLETE = 2
} MvhhDecision;
MvhhClient *mvhh_open(const char *generation, const char *context);
void mvhh_close(MvhhClient *client);
MvhhBatch *mvhh_reserve(MvhhClient *client, char fingerprints[][65], size_t count);
bool mvhh_poll(MvhhBatch *batch, MvhhDecision decisions[MVHH_BATCH_SIZE]);
bool mvhh_wait(MvhhBatch *batch, MvhhDecision decisions[MVHH_BATCH_SIZE], unsigned int timeout_ms);
void mvhh_finish(MvhhBatch *batch, const bool done[MVHH_BATCH_SIZE]);
bool mvhh_failed(MvhhClient *client);

#endif
