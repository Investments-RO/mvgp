#define _GNU_SOURCE
#include "market-archive.h"

#include <fcntl.h>
#include <limits.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { HEADER_BYTES = 200, ROW_BYTES = 48, MINUTE = 60, HOUR = 3600, FIELDS = 6, DIGEST_BYTES = 32 };
static const uint64_t price_scale = UINT64_C(10000000000);

typedef struct { uint64_t time, open, high, low, close, volume; } Bar;
typedef struct {
    FILE *file;
    const char *path;
    char *line;
    size_t capacity, number;
    uint64_t previous;
    bool seen;
} Csv;

typedef struct {
    FILE *file;
    EVP_MD_CTX *hash;
    MarketArchive *archive;
} Writer;

static bool digits(const char *text, size_t size, unsigned *out)
{
    unsigned number = 0;
    for(size_t i = 0; i < size; ++i) {
        if(text[i] < '0' || text[i] > '9') return false;
        number = 10 * number + (unsigned)(text[i] - '0');
    }
    *out = number;
    return true;
}

static bool date_parts(const char *text, size_t size, struct tm *date)
{
    const bool extended = size == 10;
    unsigned year, month, day;
    if((!extended && size != 8) || (extended && (text[4] != '-' || text[7] != '-')) ||
       !digits(text, 4, &year) || !digits(text + (extended ? 5 : 4), 2, &month) ||
       !digits(text + (extended ? 8 : 6), 2, &day) ||
       !year || !month || month > 12 || !day || day > 31) return false;
    *date = (struct tm){.tm_year = (int)year - 1900, .tm_mon = (int)month - 1, .tm_mday = (int)day};
    return true;
}

static bool utc_stamp(struct tm date, time_t *stamp)
{
    struct tm copy = date;
    const time_t value = timegm(&copy);
    if(copy.tm_year != date.tm_year || copy.tm_mon != date.tm_mon || copy.tm_mday != date.tm_mday ||
       copy.tm_hour != date.tm_hour || copy.tm_min != date.tm_min || copy.tm_sec != date.tm_sec) return false;
    *stamp = value;
    return true;
}

bool market_parse_day(const char *text, time_t *day)
{
    struct tm date;
    return text && strlen(text) == 10 && date_parts(text, 10, &date) && utc_stamp(date, day);
}

bool market_format_utc(uint64_t stamp, char text[21])
{
    time_t value = (time_t)stamp;
    struct tm date;
    return value >= 0 && (uint64_t)value == stamp && gmtime_r(&value, &date) &&
        strftime(text, 21, "%Y-%m-%dT%H:%M:%SZ", &date) == 20;
}

static bool time_parts(const char *text, size_t length, unsigned *hour, unsigned *minute, unsigned *second)
{
    size_t size = 0;
    while(size < length && text[size] != '.' && text[size] != ',') ++size;
    if(size < length) {
        if(size + 1 == length) return false;
        for(size_t i = size + 1; i < length; ++i) if(text[i] != '0') return false;
    }
    *minute = *second = 0;
    if(size < 2 || !digits(text, 2, hour)) return false;
    if(size == 2) return true;
    const bool extended = text[2] == ':';
    const size_t minutes_end = extended ? 5 : 4, seconds_end = extended ? 8 : 6;
    if(size != minutes_end && size != seconds_end) return false;
    return digits(text + (extended ? 3 : 2), 2, minute) &&
        (size == minutes_end || ((!extended || text[5] == ':') && digits(text + (extended ? 6 : 4), 2, second)));
}

static bool parse_stamp(const char *text, unsigned period, uint64_t *out)
{
    const size_t size = strlen(text), date_size = size > 4 && text[4] == '-' ? 10 : 8;
    struct tm date;
    if(size < date_size + 4 || !date_parts(text, date_size, &date) ||
       (text[date_size] != 'T' && text[date_size] != ' ' && text[date_size] != 't')) return false;
    const char *clock = text + date_size + 1, *zone = clock;
    while(*zone && *zone != 'Z' && *zone != '+' && *zone != '-') ++zone;
    unsigned hour, minute, second;
    if(!time_parts(clock, (size_t)(zone - clock), &hour, &minute, &second) || hour > 23 || minute > 59 || second > 59)
        return false;
    if(*zone == 'Z') {
        if(zone[1]) return false;
    } else {
        unsigned offset_hour, offset_minute, offset_second;
        if((*zone != '+' && *zone != '-') ||
           !time_parts(zone + 1, strlen(zone + 1), &offset_hour, &offset_minute, &offset_second) ||
           offset_hour || offset_minute || offset_second) return false;
    }
    date.tm_hour = (int)hour;
    date.tm_min = (int)minute;
    date.tm_sec = (int)second;
    time_t stamp;
    if(!utc_stamp(date, &stamp) || stamp < 0 || (uint64_t)stamp % period) return false;
    *out = (uint64_t)stamp;
    return true;
}

static bool decimal_digit(uint64_t *value, unsigned digit)
{
    if(*value > (UINT64_MAX - digit) / 10) return false;
    *value = 10 * *value + digit;
    return true;
}

static bool integer(const char *text, uint64_t *value)
{
    if(!*text) return false;
    *value = 0;
    for(; *text; ++text) {
        if(*text < '0' || *text > '9' || !decimal_digit(value, (unsigned)(*text - '0'))) return false;
    }
    return true;
}

static bool price(const char *text, unsigned precision, uint64_t *value)
{
    if(*text == '+') ++text;
    if(*text < '0' || *text > '9') return false;
    uint64_t whole = 0, fraction = 0;
    while(*text >= '0' && *text <= '9') {
        if(!decimal_digit(&whole, (unsigned)(*text++ - '0'))) return false;
    }
    unsigned places = 0;
    if(*text == '.') {
        for(++text; *text >= '0' && *text <= '9'; ++text) {
            if(places < precision) fraction = fraction * 10 + (unsigned)(*text - '0');
            else if(*text != '0') return false;
            if(places < precision) ++places;
        }
    }
    if(*text) return false;
    for(; places < 10; ++places) fraction *= 10;
    if(whole > (UINT64_MAX - fraction) / price_scale) return false;
    *value = whole * price_scale + fraction;
    return *value != 0;
}

static bool csv_fields(char *text, char *fields[FIELDS])
{
    char *src = text, *dst = text;
    for(size_t i = 0; i < FIELDS; ++i) {
        fields[i] = dst;
        if(*src == '"') {
            for(++src;; ++src) {
                if(!*src) return false;
                if(*src == '"') {
                    if(*++src != '"') break;
                }
                *dst++ = *src;
            }
        } else {
            while(*src && *src != ',') *dst++ = *src++;
        }
        if(i + 1 == FIELDS ? *src != '\0' : *src != ',') return false;
        if(*src) ++src;
        *dst++ = '\0';
    }
    return true;
}

static int csv_error(const Csv *csv, const char *message)
{
    fprintf(stderr, "%s:%zu: %s\n", csv->path, csv->number ? csv->number : 1, message);
    return -1;
}

static int csv_line(Csv *csv, EVP_MD_CTX *digest, char *fields[FIELDS])
{
    ssize_t size = getline(&csv->line, &csv->capacity, csv->file);
    if(size < 0) return feof(csv->file) ? 0 : csv_error(csv, "could not read CSV");
    csv->number++;
    if(digest && EVP_DigestUpdate(digest, csv->line, (size_t)size) != 1) return csv_error(csv, "could not hash CSV");
    if(memchr(csv->line, '\0', (size_t)size)) return csv_error(csv, "unexpected NUL byte");
    if(size && csv->line[size - 1] == '\n') --size;
    if(size && csv->line[size - 1] == '\r') --size;
    csv->line[size] = '\0';
    char *text = csv->line;
    if(csv->number == 1 && size >= 3 && !memcmp(text, "\xef\xbb\xbf", 3)) text += 3;
    return csv_fields(text, fields) ? 1 : csv_error(csv, "expected six CSV fields");
}

static bool csv_start(Csv *csv, const char *path, EVP_MD_CTX *digest)
{
    const char *const header[FIELDS] = {"timestamp", "open", "high", "low", "close", "tick_volume"};
    char *fields[FIELDS];
    csv->path = path;
    csv->file = fopen(path, "rb");
    if(!csv->file) { perror(path); return false; }
    int status = csv_line(csv, digest, fields);
    if(status < 0) return false;
    if(status > 0) {
        bool valid = true;
        for(size_t i = 0; i < FIELDS; ++i) if(strcmp(fields[i], header[i])) valid = false;
        if(valid) return true;
    }
    csv_error(csv, "expected header timestamp,open,high,low,close,tick_volume");
    return false;
}

static int csv_bar(Csv *csv, unsigned period, unsigned precision, EVP_MD_CTX *digest, Bar *bar)
{
    char *fields[FIELDS];
    int status = csv_line(csv, digest, fields);
    if(status <= 0) return status;
    if(!parse_stamp(fields[0], period, &bar->time)) return csv_error(csv, "expected a UTC bar-open timestamp aligned to its interval");
    if(csv->seen && bar->time <= csv->previous) return csv_error(csv, "timestamps must be strictly increasing");
    uint64_t *prices[] = {&bar->open, &bar->high, &bar->low, &bar->close};
    for(size_t i = 0; i < 4; ++i) {
        if(!price(fields[i + 1], precision, prices[i])) return csv_error(csv, "price is outside archive range or declared precision");
    }
    if(bar->low > bar->open || bar->open > bar->high || bar->low > bar->close || bar->close > bar->high)
        return csv_error(csv, "inconsistent OHLC values");
    if(!integer(fields[5], &bar->volume)) return csv_error(csv, "expected an unsigned integer tick volume");
    csv->seen = true;
    csv->previous = bar->time;
    return 1;
}

static EVP_MD_CTX *start_hash(void)
{
    EVP_MD_CTX *hash = EVP_MD_CTX_new();
    if(hash && EVP_DigestInit_ex(hash, EVP_sha256(), NULL) == 1) return hash;
    EVP_MD_CTX_free(hash);
    return NULL;
}

static bool end_hash(EVP_MD_CTX *hash, unsigned char digest[DIGEST_BYTES])
{
    unsigned size = 0;
    return EVP_DigestFinal_ex(hash, digest, &size) == 1 && size == DIGEST_BYTES;
}

static void hex_digest(const unsigned char digest[DIGEST_BYTES], char out[65])
{
    const char alphabet[] = "0123456789abcdef";
    for(size_t i = 0; i < DIGEST_BYTES; ++i) {
        out[2 * i] = alphabet[digest[i] >> 4];
        out[2 * i + 1] = alphabet[digest[i] & 15];
    }
    out[64] = '\0';
}

static bool hash_file(FILE *file, char out[65])
{
    EVP_MD_CTX *hash = start_hash();
    unsigned char data[65536], digest[DIGEST_BYTES];
    bool valid = hash && fseeko(file, 0, SEEK_SET) == 0;
    size_t length;
    while(valid && (length = fread(data, 1, sizeof data, file))) valid = EVP_DigestUpdate(hash, data, length) == 1;
    valid = valid && !ferror(file) && end_hash(hash, digest);
    if(valid) hex_digest(digest, out);
    EVP_MD_CTX_free(hash);
    return valid;
}

static void little(unsigned char *out, size_t size, uint64_t value)
{
    for(size_t i = 0; i < size; ++i) {
        out[i] = (unsigned char)value;
        value >>= 8;
    }
}

static bool writer_start(Writer *writer, int dir, const char *name, MarketArchive *archive)
{
    int fd = openat(dir, name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if(fd < 0) { perror(name); return false; }
    writer->file = fdopen(fd, "w+b");
    if(!writer->file) { close(fd); perror(name); return false; }
    writer->hash = start_hash();
    writer->archive = archive;
    *archive = (MarketArchive){0};
    const unsigned char header[HEADER_BYTES] = {0};
    return writer->hash && fwrite(header, 1, sizeof header, writer->file) == sizeof header;
}

static bool writer_bar(Writer *writer, const Bar *bar)
{
    unsigned char encoded[ROW_BYTES];
    const uint64_t values[] = {bar->time, bar->open, bar->high, bar->low, bar->close, bar->volume};
    for(size_t i = 0; i < FIELDS; ++i) little(encoded + i * 8, 8, values[i]);
    MarketArchive *a = writer->archive;
    if(a->rows == INT_MAX || fwrite(encoded, 1, sizeof encoded, writer->file) != sizeof encoded ||
       EVP_DigestUpdate(writer->hash, encoded, sizeof encoded) != 1) return false;
    if(!a->rows) a->first = bar->time;
    a->last = bar->time;
    ++a->rows;
    return true;
}

static bool writer_finish(Writer *writer, const char magic[8], const unsigned char source[DIGEST_BYTES],
                          const char dataset[37], unsigned precision)
{
    MarketArchive *a = writer->archive;
    if(a->rows < 3) {
        fputs("Each market archive requires at least three bars.\n", stderr);
        return false;
    }
    unsigned char header[HEADER_BYTES] = {0};
    memcpy(header, magic, 8);
    memcpy(header + 8, source, DIGEST_BYTES);
    if(!end_hash(writer->hash, header + 40)) return false;
    little(header + 72, 8, a->rows);
    little(header + 80, 8, a->first);
    little(header + 88, 8, a->last);
    little(header + 96, 4, precision);
    memcpy(header + 100, dataset, 36);
    memcpy(header + 136, "UTC", 3);
    hex_digest(source, a->source_sha256);
    hex_digest(header + 40, a->payload_sha256);
    a->bytes = HEADER_BYTES + a->rows * ROW_BYTES;
    return fseeko(writer->file, 0, SEEK_SET) == 0 && fwrite(header, 1, sizeof header, writer->file) == sizeof header &&
        fflush(writer->file) == 0 && fsync(fileno(writer->file)) == 0 && hash_file(writer->file, a->sha256);
}

static bool verify_hour(const Csv *csv, int status, const Bar *supplied, const Bar *derived)
{
    if(status < 0) return false;
    if(status && supplied->time == derived->time && supplied->open == derived->open &&
       supplied->high == derived->high && supplied->low == derived->low && supplied->close == derived->close) return true;
    char stamp[21];
    if(market_format_utc(derived->time, stamp)) fprintf(stderr, "%s: H1 OHLC does not match M1 for %s.\n", csv->path, stamp);
    return false;
}

static bool pack_rows(Csv *minutes, Csv *hours, Writer *m1, Writer *h1, unsigned precision, EVP_MD_CTX *source)
{
    Bar minute, supplied, aggregate = {0};
    int status;
    while((status = csv_bar(minutes, MINUTE, precision, source, &minute)) > 0) {
        const uint64_t hour = minute.time - minute.time % HOUR;
        if(m1->archive->rows && aggregate.time != hour) {
            int next = csv_bar(hours, HOUR, precision, NULL, &supplied);
            if(!verify_hour(hours, next, &supplied, &aggregate) || !writer_bar(h1, &supplied)) return false;
        }
        if(!m1->archive->rows || aggregate.time != hour) {
            aggregate = minute;
            aggregate.time = hour;
        } else {
            if(minute.high > aggregate.high) aggregate.high = minute.high;
            if(minute.low < aggregate.low) aggregate.low = minute.low;
            aggregate.close = minute.close;
        }
        if(!writer_bar(m1, &minute)) return false;
    }
    if(status < 0) return false;
    int tail = csv_bar(hours, HOUR, precision, NULL, &supplied);
    if(tail < 0) return false;
    if(m1->archive->rows) {
        const bool complete_hour = m1->archive->last % HOUR == HOUR - MINUTE;
        if((complete_hour || tail) && !verify_hour(hours, tail, &supplied, &aggregate)) return false;
        if(complete_hour && !writer_bar(h1, &supplied)) return false;
    } else if(tail) {
        csv_error(hours, "H1 CSV has no corresponding M1 bars");
        return false;
    }
    status = tail ? csv_bar(hours, HOUR, precision, NULL, &supplied) : 0;
    if(status > 0) csv_error(hours, "H1 CSV contains hours beyond the completed M1 coverage");
    return status == 0;
}

bool market_pack(const char *minutes_path, const char *signal_path, int output_dir,
                 const char dataset[37], unsigned precision, MarketArchive *minutes, MarketArchive *signal)
{
    Csv m1 = {0}, h1 = {0};
    Writer execution = {0}, signals = {0};
    EVP_MD_CTX *source = start_hash();
    unsigned char digest[DIGEST_BYTES];
    bool valid = source && csv_start(&m1, minutes_path, source) && csv_start(&h1, signal_path, NULL) &&
        writer_start(&execution, output_dir, MVGP_MINUTES_STAGE, minutes) &&
        writer_start(&signals, output_dir, MVGP_SIGNAL_STAGE, signal) &&
        pack_rows(&m1, &h1, &execution, &signals, precision, source) && end_hash(source, digest) &&
        writer_finish(&execution, "AQSM1V01", digest, dataset, precision) &&
        writer_finish(&signals, "AQSH1V01", digest, dataset, precision);
    if(execution.file && fclose(execution.file)) valid = false;
    if(signals.file && fclose(signals.file)) valid = false;
    if(m1.file) fclose(m1.file);
    if(h1.file) fclose(h1.file);
    free(m1.line);
    free(h1.line);
    EVP_MD_CTX_free(execution.hash);
    EVP_MD_CTX_free(signals.hash);
    EVP_MD_CTX_free(source);
    return valid;
}
