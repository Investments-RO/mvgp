#define _POSIX_C_SOURCE 200809L
#include "mgen-verdict-cache.h"
#include "mgen1-cache-file.h"

#include <openssl/evp.h>
#include <pthread.h>
#include <sys/stat.h>

enum { KEY_BYTES = 32, HEX_BYTES = 64, SHARDS = 256, HEADER_BYTES = 96, BATCH_KEYS = 1024 };
enum SlotState { EMPTY, PENDING, DONE, DELETED };

typedef unsigned char Digest[KEY_BYTES];
typedef struct {
    Digest key;
    unsigned char state;
} Slot;

typedef struct {
    Slot *slots;
    uint32_t *tags;
    size_t capacity, occupied, live;
} Shard;

struct MgenVerdictCache {
    pthread_mutex_t lock;
    char *path;
    char identity[HEX_BYTES + 1];
    uint64_t completed;
    Shard shards[SHARDS];
};

static unsigned nibble(unsigned char c)
{
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    return 16;
}

static bool decode_key(const char *text, Digest key)
{
    if(!text || strnlen(text, HEX_BYTES + 1) != HEX_BYTES) { errno = EINVAL; return false; }
    for(unsigned i = 0; i < KEY_BYTES; i++) {
        unsigned high = nibble((unsigned char)text[2 * i]);
        unsigned low = nibble((unsigned char)text[2 * i + 1]);
        if((high | low) > 15) { errno = EINVAL; return false; }
        key[i] = (unsigned char)(high * 16 + low);
    }
    return true;
}

static size_t find_slot(const Shard *shard, const Digest key)
{
    if(!shard->capacity) return SIZE_MAX;
    size_t hash;
    memcpy(&hash, key + 1, sizeof(hash));
    size_t index = hash & (shard->capacity - 1);
    size_t free_index = SIZE_MAX;
    for(;;) {
        const Slot *slot = &shard->slots[index];
        if(slot->state == EMPTY) return free_index == SIZE_MAX ? index : free_index;
        if(slot->state == DELETED) {
            if(free_index == SIZE_MAX) free_index = index;
        } else if(!memcmp(slot->key, key, KEY_BYTES)) return index;
        index = (index + 1) & (shard->capacity - 1);
    }
}

static bool occupied(const Shard *shard, size_t index)
{
    return index != SIZE_MAX && (shard->slots[index].state == PENDING || shard->slots[index].state == DONE);
}

static bool rehash(Shard *shard)
{
    size_t capacity = shard->capacity;
    if(!capacity) capacity = 16;
    else if(shard->live >= capacity / 2) {
        if(capacity > SIZE_MAX / 2 / sizeof(Slot)) { errno = EOVERFLOW; return false; }
        capacity *= 2;
    }
    Shard next = {.capacity = capacity, .occupied = shard->live, .live = shard->live};
    next.slots = calloc(capacity, sizeof(*next.slots));
    if(!next.slots) return false;
    if(shard->tags) {
        next.tags = calloc(capacity, sizeof(*next.tags));
        if(!next.tags) { free(next.slots); return false; }
    }
    for(size_t i = 0; i < shard->capacity; i++) {
        if(!occupied(shard, i)) continue;
        size_t at = find_slot(&next, shard->slots[i].key);
        next.slots[at] = shard->slots[i];
        if(next.tags) next.tags[at] = shard->tags[i];
    }
    free(shard->slots);
    free(shard->tags);
    *shard = next;
    return true;
}

static size_t ensure_slot(Shard *shard, const Digest key)
{
    size_t index = find_slot(shard, key);
    if(occupied(shard, index)) return index;
    if(!shard->capacity || shard->occupied >= shard->capacity - shard->capacity / 4) {
        if(!rehash(shard)) return SIZE_MAX;
        index = find_slot(shard, key);
    }
    if(shard->slots[index].state == EMPTY) shard->occupied++;
    shard->live++;
    memcpy(shard->slots[index].key, key, KEY_BYTES);
    shard->slots[index].state = PENDING;
    return index;
}

bool mgen_verdict_known(MgenVerdictCache *cache, const char digest[65])
{
    Digest key;
    if(!cache || !decode_key(digest, key)) return false;
    pthread_mutex_lock(&cache->lock);
    const Shard *shard = &cache->shards[key[0]];
    const size_t index = find_slot(shard, key);
    bool known = index != SIZE_MAX && shard->slots[index].state == DONE;
    pthread_mutex_unlock(&cache->lock);
    return known;
}

MgenVerdictClaim mgen_verdict_claim(MgenVerdictCache *cache, const char digest[65])
{
    Digest key;
    if(!cache || !decode_key(digest, key)) return MGEN_VERDICT_ERROR;
    pthread_mutex_lock(&cache->lock);
    Shard *shard = &cache->shards[key[0]];
    size_t index = find_slot(shard, key);
    MgenVerdictClaim result;
    if(occupied(shard, index)) result = shard->slots[index].state == DONE ? MGEN_VERDICT_DONE : MGEN_VERDICT_PENDING;
    else result = ensure_slot(shard, key) != SIZE_MAX ? MGEN_VERDICT_CLAIMED : MGEN_VERDICT_ERROR;
    pthread_mutex_unlock(&cache->lock);
    return result;
}

void mgen_verdict_release(MgenVerdictCache *cache, const char digest[65])
{
    Digest key;
    if(!cache || !decode_key(digest, key)) return;
    pthread_mutex_lock(&cache->lock);
    Shard *shard = &cache->shards[key[0]];
    size_t index = find_slot(shard, key);
    if(index != SIZE_MAX && shard->slots[index].state == PENDING) {
        shard->slots[index].state = DELETED;
        shard->live--;
        if(shard->tags) shard->tags[index] = 0;
    }
    pthread_mutex_unlock(&cache->lock);
}

static bool complete(MgenVerdictCache *cache, const Digest key, uint32_t tag)
{
    Shard *shard = &cache->shards[key[0]];
    size_t index = ensure_slot(shard, key);
    if(index == SIZE_MAX) return false;
    if(tag && !shard->tags) {
        shard->tags = calloc(shard->capacity, sizeof(*shard->tags));
        if(!shard->tags) return false;
    }
    if(shard->slots[index].state != DONE) {
        shard->slots[index].state = DONE;
        cache->completed++;
    }
    if(tag) shard->tags[index] = tag;
    return true;
}

bool mgen_verdict_complete_with_tag(MgenVerdictCache *cache, const char digest[65], uint32_t tag)
{
    Digest key;
    if(!cache || !decode_key(digest, key)) return false;
    pthread_mutex_lock(&cache->lock);
    bool ok = complete(cache, key, tag);
    pthread_mutex_unlock(&cache->lock);
    return ok;
}

bool mgen_verdict_complete(MgenVerdictCache *cache, const char digest[65])
{
    return mgen_verdict_complete_with_tag(cache, digest, 0);
}

uint32_t mgen_verdict_tag(MgenVerdictCache *cache, const char digest[65])
{
    Digest key;
    if(!cache || !decode_key(digest, key)) return 0;
    pthread_mutex_lock(&cache->lock);
    const Shard *shard = &cache->shards[key[0]];
    size_t index = find_slot(shard, key);
    uint32_t tag = shard->tags && index != SIZE_MAX && shard->slots[index].state == DONE ? shard->tags[index] : 0;
    pthread_mutex_unlock(&cache->lock);
    return tag;
}

uint64_t mgen_verdict_count(MgenVerdictCache *cache)
{
    if(!cache) return 0;
    pthread_mutex_lock(&cache->lock);
    uint64_t count = cache->completed;
    pthread_mutex_unlock(&cache->lock);
    return count;
}

static void make_header(unsigned char header[HEADER_BYTES], const char *identity, uint64_t count)
{
    memcpy(header, "MGEN3S01", 8);
    memcpy(header + 8, identity, HEX_BYTES);
    memcpy(header + 80, "M3VDSET1", 8);
    uint64_t payload_size = 16 + count * KEY_BYTES;
    for(unsigned i = 0; i < 8; i++) {
        header[72 + i] = (unsigned char)(payload_size >> (8 * i));
        header[88 + i] = (unsigned char)(count >> (8 * i));
    }
}

static bool update(EVP_MD_CTX *hash, const void *bytes, size_t length)
{
    if(EVP_DigestUpdate(hash, bytes, length) == 1) return true;
    errno = EIO;
    return false;
}

static bool checksum(EVP_MD_CTX *hash, char hex[HEX_BYTES])
{
    static const char digits[] = "0123456789abcdef";
    Digest bytes;
    unsigned length;
    if(EVP_DigestFinal_ex(hash, bytes, &length) != 1 || length != sizeof(bytes)) { errno = EIO; return false; }
    for(unsigned i = 0; i < KEY_BYTES; i++) {
        hex[2 * i] = digits[bytes[i] >> 4];
        hex[2 * i + 1] = digits[bytes[i] & 15];
    }
    return true;
}

static bool read_exact(FILE *file, void *bytes, size_t length)
{
    if(fread(bytes, 1, length, file) == length) return true;
    if(!ferror(file)) errno = EBADMSG;
    return false;
}

static bool read_snapshot(FILE *file, EVP_MD_CTX *hash, MgenVerdictCache *cache, uint64_t bytes)
{
    const uint64_t overhead = HEADER_BYTES + HEX_BYTES;
    if(bytes < overhead || (bytes - overhead) % KEY_BYTES) {
        errno = EBADMSG;
        return false;
    }
    const uint64_t count = (bytes - overhead) / KEY_BYTES;
    unsigned char header[HEADER_BYTES], expected[HEADER_BYTES];
    make_header(expected, cache->identity, count);
    if(!read_exact(file, header, sizeof(header))) return false;
    if(memcmp(header, expected, sizeof(header))) { errno = EBADMSG; return false; }
    if(!update(hash, header, sizeof(header))) return false;
    Digest keys[BATCH_KEYS];
    for(uint64_t left = count; left;) {
        size_t batch = left < BATCH_KEYS ? (size_t)left : BATCH_KEYS;
        if(!read_exact(file, keys, batch * KEY_BYTES) || !update(hash, keys, batch * KEY_BYTES)) return false;
        for(size_t i = 0; i < batch; i++) {
            if(!complete(cache, keys[i], 0)) return false;
        }
        left -= batch;
    }
    char stored[HEX_BYTES], actual[HEX_BYTES];
    if(!read_exact(file, stored, HEX_BYTES) || !checksum(hash, actual)) return false;
    if(cache->completed != count || memcmp(stored, actual, HEX_BYTES) || fgetc(file) != EOF) {
        errno = EBADMSG;
        return false;
    }
    return !ferror(file);
}

static bool write_block(FILE *file, EVP_MD_CTX *hash, const void *bytes, size_t length)
{
    return fwrite(bytes, 1, length, file) == length && update(hash, bytes, length);
}

static bool write_snapshot(FILE *file, EVP_MD_CTX *hash, const MgenVerdictCache *cache)
{
    if(cache->completed > (INT64_MAX - HEADER_BYTES - HEX_BYTES) / KEY_BYTES) { errno = EOVERFLOW; return false; }
    unsigned char header[HEADER_BYTES];
    make_header(header, cache->identity, cache->completed);
    if(!write_block(file, hash, header, sizeof(header))) return false;
    Digest keys[BATCH_KEYS];
    size_t batch = 0;
    for(size_t s = 0; s < SHARDS; s++) {
        const Shard *shard = &cache->shards[s];
        for(size_t i = 0; i < shard->capacity; i++) {
            if(shard->slots[i].state != DONE) continue;
            memcpy(keys[batch++], shard->slots[i].key, KEY_BYTES);
            if(batch == BATCH_KEYS) {
                if(!write_block(file, hash, keys, sizeof(keys))) return false;
                batch = 0;
            }
        }
    }
    if(batch && !write_block(file, hash, keys, batch * KEY_BYTES)) return false;
    char hex[HEX_BYTES];
    return checksum(hash, hex) && fwrite(hex, 1, sizeof(hex), file) == sizeof(hex);
}

static bool snapshot(FILE *file, MgenVerdictCache *cache, bool saving, uint64_t bytes)
{
    EVP_MD_CTX *hash = EVP_MD_CTX_new();
    if(!hash) { errno = ENOMEM; return false; }
    bool ok = EVP_DigestInit_ex(hash, EVP_sha256(), NULL) == 1;
    if(ok) ok = saving ? write_snapshot(file, hash, cache) : read_snapshot(file, hash, cache, bytes);
    else errno = EIO;
    EVP_MD_CTX_free(hash);
    return ok;
}

static bool save_stream(FILE *file, void *context)
{
    return snapshot(file, context, true, 0);
}

bool mgen_verdict_save(MgenVerdictCache *cache)
{
    if(!cache) { errno = EINVAL; return false; }
    if(!cache->path) return true;
    pthread_mutex_lock(&cache->lock);
    bool ok = mgen1_cache_write(cache->path, save_stream, cache);
    pthread_mutex_unlock(&cache->lock);
    return ok;
}

static bool load_snapshot(MgenVerdictCache *cache)
{
    int fd = open(cache->path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if(fd < 0) return errno == ENOENT;
    uint64_t bytes = 0;
    FILE *file = mgen_cache_reader(fd, &bytes);
    if(!file) { int error = errno; close(fd); errno = error; return false; }
    bool ok = snapshot(file, cache, false, bytes);
    int error = errno;
    if(fclose(file) && ok) { ok = false; error = errno; }
    close(fd);
    errno = error;
    return ok;
}

MgenVerdictCache *mgen_verdict_open(const char *path, const char *identity)
{
    Digest key;
    if(!decode_key(identity, key)) return NULL;
    if(path && !*path) { errno = EINVAL; return NULL; }
    MgenVerdictCache *cache = calloc(1, sizeof(*cache));
    if(!cache) return NULL;
    int error = pthread_mutex_init(&cache->lock, NULL);
    if(error) { free(cache); errno = error; return NULL; }
    memcpy(cache->identity, identity, sizeof(cache->identity));
    if(path) {
        cache->path = strdup(path);
        if(!cache->path || !load_snapshot(cache)) {
            error = errno;
            mgen_verdict_close(cache);
            errno = error;
            return NULL;
        }
    }
    return cache;
}

void mgen_verdict_close(MgenVerdictCache *cache)
{
    if(!cache) return;
    for(size_t s = 0; s < SHARDS; s++) {
        free(cache->shards[s].slots);
        free(cache->shards[s].tags);
    }
    free(cache->path);
    pthread_mutex_destroy(&cache->lock);
    free(cache);
}
