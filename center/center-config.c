#define _GNU_SOURCE
#include "center.h"
#include "mgen-archive-wire.h"
#include "mgen-hints-wire.h"
#include "mgen1-json.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

const char *center_text(json_object *object, const char *key)
{
    json_object *field = json_object_object_get(object, key);
    if(!json_object_is_type(field, json_type_string)) return NULL;
    const char *text = json_object_get_string(field);
    return strlen(text) == (size_t)json_object_get_string_len(field) ? text : NULL;
}

bool center_equal(const char *left, const char *right)
{
    return left && right && !strcmp(left, right);
}

bool center_uuid(const char *text)
{
    if(!text || strlen(text) != 36) return false;
    for(size_t i = 0; i < 36; ++i) {
        if(i == 8 || i == 13 || i == 18 || i == 23) {
            if(text[i] != '-') return false;
        } else if(!strchr("0123456789abcdefABCDEF", text[i])) return false;
    }
    return true;
}

bool center_count(json_object *object, const char *key, int64_t *out)
{
    json_object *field = json_object_object_get(object, key);
    if(!json_object_is_type(field, json_type_int) || json_object_get_uint64(field) > INT64_MAX) return false;
    *out = json_object_get_int64(field);
    return *out >= 0;
}

bool center_path(char *output, size_t capacity, const char *root, const char *name)
{
    const int size = snprintf(output, capacity, "%s/%s", root, name);
    return size > 0 && (size_t)size < capacity;
}

static json_object *read_document(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if(fd < 0) return NULL;
    struct stat info;
    json_object *document = NULL;
    if(fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 && info.st_size <= 1024 * 1024) {
        const size_t size = (size_t)info.st_size;
        unsigned char *bytes = malloc(size);
        size_t used = 0;
        while(bytes && used < size) {
            const ssize_t got = read(fd, bytes + used, size - used);
            if(got < 0 && errno == EINTR) continue;
            if(got <= 0) break;
            used += (size_t)got;
        }
        if(used == size) document = mgen1_parse_json_object(bytes, size, 128);
        free(bytes);
    }
    close(fd);
    return document;
}

static bool read_token(const char *path, char key[CENTER_TOKEN_SIZE])
{
    if(!path || path[0] != '/') return false;
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if(fd < 0) return false;
    struct stat file;
    char text[CENTER_TOKEN_SIZE + 1];
    const bool regular = fstat(fd, &file) == 0 && S_ISREG(file.st_mode) &&
        !(file.st_mode & 0037) && (file.st_size == 64 || file.st_size == 65);
    const ssize_t bytes = regular ? read(fd, text, sizeof text) : 0;
    close(fd);
    const bool size = bytes == 64 || (bytes == 65 && text[64] == '\n');
    text[64] = '\0';
    const bool ok = size && mgen_archive_wire_is_hex(text, 64);
    if(ok) memcpy(key, text, CENTER_TOKEN_SIZE);
    OPENSSL_cleanse(text, sizeof text);
    return ok;
}

static bool read_port(json_object *config, const char *name, unsigned standard, uint16_t *port)
{
    json_object *field;
    int64_t value = standard;
    if(json_object_object_get_ex(config, name, &field) &&
       (!center_count(config, name, &value) || value == 0 || value > UINT16_MAX)) return false;
    *port = (uint16_t)value;
    return true;
}

static bool read_workers(CenterConfig *config)
{
    json_object *workers = json_object_object_get(config->config, "workers");
    if(!json_object_is_type(workers, json_type_object) || !json_object_object_length(workers)) return false;
    json_object_object_foreach(workers, name, value) {
        (void)value;
        if(strlen(name) != 1 || name[0] < '1' || name[0] > '4') return false;
        const unsigned worker = (unsigned)(name[0] - '1');
        if(!read_token(center_text(workers, name), config->keys[worker])) return false;
        for(unsigned i = 0; i < CENTER_WORKERS; ++i)
            if(i != worker && !strcmp(config->keys[i], config->keys[worker])) return false;
    }
    return true;
}

static bool read_contract(CenterConfig *config, const char *path)
{
    config->bundle = read_document(path);
    config->contract = json_object_object_get(config->bundle, "contract");
    config->manifest = json_object_object_get(config->contract, "experiment_manifest");
    config->profile = json_object_object_get(config->contract, "profile");
    config->split = json_object_object_get(config->manifest, "split_plan");
    config->generation = center_text(config->contract, "generation");
    config->manifest_id = center_text(config->manifest, "manifest_digest");
    json_object *source = json_object_object_get(config->bundle, "source");
    json_object *final = json_object_object_get(config->contract, "final_validation");
    config->minutes = center_text(source, "file_sha256");
    config->signal = center_text(final, "hourly_sha256");
    if(source) json_object_object_del(source, "path");
    return center_equal(center_text(config->contract, "generator"), "mvgp") &&
        center_uuid(config->generation) && mgen_archive_wire_is_hex(config->manifest_id, 64) &&
        center_equal(center_text(config->manifest, "experiment_id"), config->generation) &&
        center_equal(center_text(config->manifest, "engine_id"), "mvgp") &&
        mgen_archive_wire_is_hex(config->minutes, 64) && mgen_archive_wire_is_hex(config->signal, 64) &&
        center_count(source, "bytes", &config->minute_bytes) && config->minute_bytes > 0;
}

bool center_config_load(CenterConfig *config, const char *path)
{
    *config = (CenterConfig){0};
    config->config = read_document(path);
    const char *listen = center_text(config->config, "listen");
    const char *contract = center_text(config->config, "contract");
    config->market = center_text(config->config, "market_dir");
    config->state = center_text(config->config, "state_dir");
    if(listen && inet_pton(AF_INET, listen, &config->address) == 1 &&
       read_port(config->config, "rpc_port", MGEN_RPC_PORT, &config->rpc_port) &&
       read_port(config->config, "hints_port", HH_WIRE_PORT, &config->hints_port) &&
       config->rpc_port != config->hints_port && contract && contract[0] == '/' &&
       config->market && config->market[0] == '/' && config->state && config->state[0] == '/' &&
       read_workers(config) && read_contract(config, contract)) return true;
    center_config_free(config);
    return false;
}

void center_config_free(CenterConfig *config)
{
    OPENSSL_cleanse(config->keys, sizeof config->keys);
    json_object_put(config->bundle);
    json_object_put(config->config);
}

int center_market_file(const CenterConfig *config, const char *digest, int64_t *size)
{
    if(!center_equal(digest, config->minutes) && !center_equal(digest, config->signal)) return -1;
    char path[PATH_MAX], name[69];
    snprintf(name, sizeof name, "%s.bin", digest);
    if(!center_path(path, sizeof path, config->market, name)) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if(fd < 0) return -1;
    struct stat info;
    if(fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
       (!center_equal(digest, config->minutes) || info.st_size == config->minute_bytes)) {
        *size = info.st_size;
        return fd;
    }
    close(fd);
    return -1;
}
