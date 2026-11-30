#define _POSIX_C_SOURCE 200809L
#include "mvgp-worker-config.h"
#include "mgen-archive-wire.h"
#include "mgen-hints-wire.h"

#include <fcntl.h>
#include <json-c/json.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

MvgpWorkerConfig mvgp_worker_config;

static const char *config_text(json_object *object, const char *name)
{
    json_object *value = json_object_object_get(object, name);
    if(!json_object_is_type(value, json_type_string)) return NULL;
    const char *text = json_object_get_string(value);
    return text && strlen(text) == (size_t)json_object_get_string_len(value) ? text : NULL;
}

static bool config_port(json_object *object, const char *name, uint16_t *port)
{
    json_object *value;
    if(!json_object_object_get_ex(object, name, &value)) return true;
    if(!json_object_is_type(value, json_type_int)) return false;
    const int64_t number = json_object_get_int64(value);
    if(number < 1 || number > UINT16_MAX) return false;
    *port = (uint16_t)number;
    return true;
}

static bool read_token(const char *path, char token[65])
{
    if(!path || *path != '/') return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if(fd < 0) return false;
    struct stat info;
    bool ok = !fstat(fd, &info) && S_ISREG(info.st_mode) && !(info.st_mode & 037) &&
        (!(info.st_mode & 040) || info.st_uid == 0) &&
        (info.st_size == 64 || info.st_size == 65);
    char bytes[66] = {0};
    FILE *file = ok ? fdopen(fd, "r") : NULL;
    if(file) {
        const size_t size = fread(bytes, 1, sizeof bytes, file);
        ok = !ferror(file) && (size == 64 || (size == 65 && bytes[64] == '\n'));
        fclose(file);
    } else {
        close(fd);
        ok = false;
    }
    bytes[64] = '\0';
    if(ok) ok = mgen_archive_wire_is_hex(bytes, 64);
    if(ok) memcpy(token, bytes, sizeof mvgp_worker_config.token);
    OPENSSL_cleanse(bytes, sizeof bytes);
    return ok;
}

static bool config_paths(MvgpWorkerConfig *config, const char *state_directory)
{
    if(!state_directory) return true;
    if(*state_directory != '/') return false;
    const int nd = snprintf(config->outbox, sizeof config->outbox, "%s/executions", state_directory);
    const int nl = snprintf(config->cost_log, sizeof config->cost_log, "%s/generation-cost.jsonl", state_directory);
    return nd > 0 && (size_t)nd < sizeof config->outbox && nl > 0 && (size_t)nl < sizeof config->cost_log;
}

bool mvgp_worker_config_load(const char *path, const char *state_directory)
{
    MvgpWorkerConfig config = {.center_port = MGEN_RPC_PORT, .hints_port = HH_WIRE_PORT};
    json_object *object = json_object_from_file(path);
    const char *host = config_text(object, "center_host");
    const char *worker = config_text(object, "worker_id");
    struct in_addr ip;
    bool ok = json_object_is_type(object, json_type_object) &&
        host && inet_pton(AF_INET, host, &ip) == 1 &&
        hh_mvgp_slot(worker) >= 0 &&
        config_port(object, "center_port", &config.center_port) &&
        config_port(object, "hints_port", &config.hints_port) &&
        config_paths(&config, state_directory) &&
        read_token(config_text(object, "token_file"), config.token);
    if(ok) {
        strcpy(config.center_host, host);
        strcpy(config.worker_id, worker);
        mvgp_worker_config = config;
    } else {
        fprintf(stderr, "Invalid mvGP worker configuration: %s\n", path);
    }
    OPENSSL_cleanse(config.token, sizeof config.token);
    json_object_put(object);
    return ok;
}
