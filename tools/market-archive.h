#ifndef MVGP_MARKET_ARCHIVE_H
#define MVGP_MARKET_ARCHIVE_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define MVGP_MINUTES_STAGE "m1.bin"
#define MVGP_SIGNAL_STAGE "h1.bin"

typedef struct {
    uint64_t rows, first, last, bytes;
    char sha256[65], payload_sha256[65], source_sha256[65];
} MarketArchive;

bool market_parse_day(const char *text, time_t *day);
bool market_format_utc(uint64_t stamp, char text[21]);
bool market_pack(const char *minutes_path, const char *signal_path, int output_dir,
                 const char dataset[37], unsigned digits, MarketArchive *minutes, MarketArchive *signal);

#endif
