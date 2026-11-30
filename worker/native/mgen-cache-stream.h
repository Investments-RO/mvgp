#ifndef MGEN_CACHE_STREAM_H
#define MGEN_CACHE_STREAM_H

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Streams start at the descriptor's current offset and own a duplicate.
   Finalize the writer with fclose before syncing or publishing the original fd. */
FILE *mgen_cache_writer(int fd);
uint64_t mgen_cache_set_writer_limit(uint64_t max_bytes);
FILE *mgen_cache_reader(int fd, uint64_t *logical_size);
FILE *mgen_cache_fopen(const char *path);

/* Returns a seekable, owned descriptor for the whole logical file. */
int mgen_cache_view(int fd);

#ifdef __cplusplus
}
#endif
#endif
