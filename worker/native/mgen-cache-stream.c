#define _GNU_SOURCE
#include "mgen-cache-stream.h"
#include "lz4.h"
#include "xxhash.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { LEGACY_BLOCK_BYTES = 1 << 20, BLOCK_BYTES = 10 << 20, HEADER_BYTES = 24, ACCELERATION = 4 };
static const unsigned char magic[8] = {'M','G','C','L','Z','4','0','1'};
static _Thread_local uint64_t writer_limit;

typedef struct {
    int fd;
    off_t start, cursor, end;
    uint64_t size, processed, max_bytes;
    size_t used, available, block_bytes;
    int error;
    unsigned char *plain, *packed;
    void *compressor;
} CacheStream;

static uint32_t get32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put32(unsigned char *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(n >> (8 * i));
}

static bool read_at(int fd, void *buf, size_t size, off_t at)
{
    unsigned char *p = buf;
    while (size) {
        ssize_t n = pread(fd, p, size, at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (!n) errno = EBADMSG; return false; }
        p += n; at += n; size -= (size_t)n;
    }
    return true;
}

static bool write_at(int fd, const void *buf, size_t size, off_t at)
{
    const unsigned char *p = buf;
    while (size) {
        ssize_t n = pwrite(fd, p, size, at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (!n) errno = EIO; return false; }
        p += n; at += n; size -= (size_t)n;
    }
    return true;
}

static void release_stream(CacheStream *s)
{
    int saved = errno;
    if (s->fd != -1) close(s->fd);
    free(s->compressor);
    free(s->packed);
    free(s->plain);
    free(s);
    errno = saved;
}

static CacheStream *allocate_stream(int fd, size_t block_bytes, bool writing)
{
    CacheStream *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (s->fd < 0) { free(s); return NULL; }
    s->block_bytes = block_bytes;
    s->plain = malloc(block_bytes);
    s->packed = malloc(block_bytes);
    if (writing) s->compressor = malloc((size_t)LZ4_sizeofState());
    if (!s->plain || !s->packed || (writing && !s->compressor)) {
        release_stream(s);
        return NULL;
    }
    return s;
}

static void make_header(unsigned char header[HEADER_BYTES], uint64_t size)
{
    memcpy(header, magic, sizeof(magic));
    put32(header + 8, (uint32_t)size);
    put32(header + 12, (uint32_t)(size >> 32));
    put32(header + 16, BLOCK_BYTES);
    put32(header + 20, XXH32(header, 20, 0));
}

/* Each block stores its byte length and the index-seeded checksum of its
   uncompressed contents. Equal stored and logical lengths denote a raw block. */
static bool emit_block(CacheStream *s, const unsigned char *plain, size_t length)
{
    if (s->processed > (uint64_t)INT64_MAX - length ||
        s->cursor > INT64_MAX - (off_t)length - 8) { errno = EFBIG; return false; }
    int packed = LZ4_compress_fast_extState(s->compressor, (const char *)plain, (char *)s->packed,
        (int)length, (int)length - 1, ACCELERATION);
    size_t stored = packed ? (size_t)packed : length;
    if (s->max_bytes && (uint64_t)s->cursor + 8 + stored > s->max_bytes) { errno = EFBIG; return false; }
    unsigned char header[8];
    put32(header, (uint32_t)stored);
    put32(header + 4, XXH32(plain, length, (uint32_t)(s->processed / BLOCK_BYTES)));
    if (!write_at(s->fd, header, sizeof(header), s->cursor) ||
        !write_at(s->fd, packed ? s->packed : plain, stored, s->cursor + 8)) return false;
    s->cursor += 8 + (off_t)stored;
    s->processed += length;
    return true;
}

static ssize_t write_stream(void *cookie, const char *data, size_t length)
{
    CacheStream *s = cookie;
    if (s->error) { errno = s->error; return 0; }
    size_t left = length;
    while (left) {
        if (!s->used && left >= BLOCK_BYTES) {
            if (!emit_block(s, (const unsigned char *)data, BLOCK_BYTES)) break;
            data += BLOCK_BYTES; left -= BLOCK_BYTES;
            continue;
        }
        size_t take = BLOCK_BYTES - s->used;
        if (take > left) take = left;
        memcpy(s->plain + s->used, data, take);
        s->used += take; data += take; left -= take;
        if (s->used == BLOCK_BYTES) {
            if (!emit_block(s, s->plain, s->used)) break;
            s->used = 0;
        }
    }
    if (left || s->used == BLOCK_BYTES) { s->error = errno; return 0; }
    return (ssize_t)length;
}

static int close_writer(void *cookie)
{
    CacheStream *s = cookie;
    bool ok = !s->error;
    if (!ok) errno = s->error;
    if (ok && s->used) ok = emit_block(s, s->plain, s->used);
    if (ok) {
        unsigned char header[HEADER_BYTES];
        make_header(header, s->processed);
        ok = write_at(s->fd, header, sizeof(header), s->start) && lseek(s->fd, s->cursor, SEEK_SET) >= 0;
    }
    release_stream(s);
    return ok ? 0 : -1;
}

FILE *mgen_cache_writer(int fd)
{
    struct stat st;
    off_t start = lseek(fd, 0, SEEK_CUR);
    if (start < 0 || fstat(fd, &st)) return NULL;
    if (!S_ISREG(st.st_mode) || start != st.st_size || start > INT64_MAX - HEADER_BYTES) { errno = EINVAL; return NULL; }
    if (writer_limit && (uint64_t)start + HEADER_BYTES > writer_limit) { errno = EFBIG; return NULL; }
    CacheStream *s = allocate_stream(fd, BLOCK_BYTES, true);
    if (!s) return NULL;
    s->start = start;
    s->cursor = start + HEADER_BYTES;
    s->max_bytes = writer_limit;
    FILE *out = fopencookie(s, "w", (cookie_io_functions_t){.write = write_stream, .close = close_writer});
    if (!out) release_stream(s);
    return out;
}

uint64_t mgen_cache_set_writer_limit(uint64_t max_bytes)
{
    const uint64_t previous = writer_limit;
    writer_limit = max_bytes;
    return previous;
}

static int inspect_header(int fd, off_t start, uint64_t *size, off_t *end)
{
    struct stat st;
    if (fstat(fd, &st)) return -1;
    if (!S_ISREG(st.st_mode) || start < 0 || start > st.st_size) { errno = EINVAL; return -1; }
    *end = st.st_size;
    *size = (uint64_t)(st.st_size - start);
    unsigned char header[HEADER_BYTES];
    if (*size < sizeof(magic)) return 0;
    if (!read_at(fd, header, sizeof(magic), start)) return -1;
    if (memcmp(header, magic, sizeof(magic))) return 0;
    if (*size < HEADER_BYTES) { errno = EBADMSG; return -1; }
    if (!read_at(fd, header + 8, HEADER_BYTES - 8, start + 8)) return -1;
    uint64_t physical = *size - HEADER_BYTES;
    uint64_t logical = get32(header + 8) | ((uint64_t)get32(header + 12) << 32);
    uint32_t block_bytes = get32(header + 16);
    if (block_bytes != BLOCK_BYTES && block_bytes != LEGACY_BLOCK_BYTES) { errno = EBADMSG; return -1; }
    uint64_t blocks = logical / block_bytes + (logical % block_bytes != 0);
    if (get32(header + 20) != XXH32(header, 20, 0) ||
        logical > INT64_MAX || (!logical && physical) || blocks > physical / 9 ||
        (logical && (logical - 1) / 255 >= physical)) { errno = EBADMSG; return -1; }
    *size = logical;
    return (int)block_bytes;
}

static bool next_block(CacheStream *s)
{
    size_t length = (s->size - s->processed >= s->block_bytes) ? s->block_bytes : (size_t)(s->size - s->processed);
    unsigned char header[8];
    if (s->end - s->cursor < (off_t)sizeof(header)) { errno = EBADMSG; return false; }
    if (!read_at(s->fd, header, sizeof(header), s->cursor)) return false;
    s->cursor += 8;
    size_t stored = get32(header);
    if (!stored || stored > length || s->end - s->cursor < (off_t)stored) { errno = EBADMSG; return false; }
    if (stored == length) {
        if (!read_at(s->fd, s->plain, length, s->cursor)) return false;
    } else {
        if (!read_at(s->fd, s->packed, stored, s->cursor)) return false;
        int bytes = LZ4_decompress_safe((const char *)s->packed, (char *)s->plain, (int)stored, (int)length);
        if (bytes != (int)length) { errno = EBADMSG; return false; }
    }
    if (XXH32(s->plain, length, (uint32_t)(s->processed / s->block_bytes)) != get32(header + 4)) { errno = EBADMSG; return false; }
    s->cursor += (off_t)stored;
    s->processed += length;
    if (s->processed == s->size && s->cursor != s->end) { errno = EBADMSG; return false; }
    s->available = length;
    s->used = 0;
    return true;
}

static ssize_t read_stream(void *cookie, char *data, size_t length)
{
    CacheStream *s = cookie;
    if (s->error) { errno = s->error; return -1; }
    size_t copied = 0;
    while (copied < length) {
        if (s->used == s->available) {
            if (s->processed == s->size) break;
            if (!next_block(s)) { s->error = errno; return copied ? (ssize_t)copied : -1; }
        }
        size_t take = s->available - s->used;
        if (take > length - copied) take = length - copied;
        memcpy(data + copied, s->plain + s->used, take);
        copied += take; s->used += take;
    }
    return (ssize_t)copied;
}

static int close_reader(void *cookie)
{
    CacheStream *s = cookie;
    int error = s->error;
    release_stream(s);
    if (error) { errno = error; return -1; }
    return 0;
}

FILE *mgen_cache_reader(int fd, uint64_t *logical_size)
{
    off_t start = lseek(fd, 0, SEEK_CUR), end;
    if (start < 0) return NULL;
    uint64_t size;
    int block_bytes = inspect_header(fd, start, &size, &end);
    if (block_bytes < 0) return NULL;
    if (logical_size) *logical_size = size;
    if (!block_bytes) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (copy < 0) return NULL;
        FILE *raw = fdopen(copy, "rb");
        if (!raw) { int saved = errno; close(copy); errno = saved; }
        return raw;
    }
    CacheStream *s = allocate_stream(fd, (size_t)block_bytes, false);
    if (!s) return NULL;
    s->size = size;
    s->end = end;
    s->cursor = start + HEADER_BYTES;
    FILE *in = fopencookie(s, "r", (cookie_io_functions_t){.read = read_stream, .close = close_reader});
    if (!in) release_stream(s);
    return in;
}

FILE *mgen_cache_fopen(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    FILE *f = mgen_cache_reader(fd, NULL);
    int saved = errno;
    close(fd);
    errno = saved;
    return f;
}

int mgen_cache_view(int fd)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    int copy = open(path, O_RDONLY | O_CLOEXEC);
    if (copy < 0) return -1;
    uint64_t size;
    off_t end;
    int block_bytes = inspect_header(copy, 0, &size, &end);
    if (!block_bytes) return copy;
    CacheStream *s = block_bytes > 0 ? allocate_stream(copy, (size_t)block_bytes, false) : NULL;
    int saved = errno;
    close(copy);
    if (!s) { errno = saved; return -1; }
    s->size = size;
    s->end = end;
    s->cursor = HEADER_BYTES;
    int mem = memfd_create("mgen-cache", MFD_CLOEXEC);
    bool ok = mem >= 0;
    while (ok && s->processed < size) {
        off_t at = (off_t)s->processed;
        ok = next_block(s) && write_at(mem, s->plain, s->available, at);
    }
    saved = errno;
    release_stream(s);
    if (!ok) { if (mem >= 0) close(mem); errno = saved; return -1; }
    return mem;
}
