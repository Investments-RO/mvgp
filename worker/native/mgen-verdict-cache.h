#ifndef MGEN_VERDICT_CACHE_H
#define MGEN_VERDICT_CACHE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct MgenVerdictCache MgenVerdictCache;

typedef enum {
    MGEN_VERDICT_ERROR = -1,
    MGEN_VERDICT_CLAIMED,
    MGEN_VERDICT_PENDING,
    MGEN_VERDICT_DONE
} MgenVerdictClaim;

MgenVerdictCache *mgen_verdict_open(const char *path, const char *identity);
bool mgen_verdict_known(MgenVerdictCache *cache, const char digest[65]);
MgenVerdictClaim mgen_verdict_claim(MgenVerdictCache *cache, const char digest[65]);
void mgen_verdict_release(MgenVerdictCache *cache, const char digest[65]);
bool mgen_verdict_complete(MgenVerdictCache *cache, const char digest[65]);
bool mgen_verdict_complete_with_tag(MgenVerdictCache *cache, const char digest[65], uint32_t tag);
uint32_t mgen_verdict_tag(MgenVerdictCache *cache, const char digest[65]);
uint64_t mgen_verdict_count(MgenVerdictCache *cache);
bool mgen_verdict_save(MgenVerdictCache *cache);
void mgen_verdict_close(MgenVerdictCache *cache);

#endif
