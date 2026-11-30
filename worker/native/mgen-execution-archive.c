#define _GNU_SOURCE
#include "mgen-execution-archive.h"
#include "executor-ipc.h"
#include "mgen-rpc-client.h"
#include "mvgp-worker-config.h"
#ifdef MVGP_FINAL_BUILD
#include "mvgp-ptl.h"
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

static int directory = -1;
static const char *archive_tokens[MGEN_ENGINE_COUNT];
static MgenRpcPeer archive_sender;
static bool batch_capable[MGEN_ENGINE_COUNT], gzip_capable[MGEN_ENGINE_COUNT];
static bool batch_reported[MGEN_ENGINE_COUNT], gzip_reported[MGEN_ENGINE_COUNT];
static pthread_mutex_t dispatch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dispatch_ready = PTHREAD_COND_INITIALIZER;
static uint64_t revision;
#ifndef MVGP_EMBEDDED_FINAL
volatile sig_atomic_t gp_stopping;
#endif

#ifdef MVGP_FINAL_BUILD
static const bool retained_only = true;
#else
static const bool retained_only = false;
#endif
static const char source_revision[] = MVGP_SOURCE_REVISION;

static json_object *archive_call(MgenRpcPeer *peer, uint8_t operation, size_t engine, const char *data,
                                 size_t size, size_t reply_limit, uint8_t flags, unsigned *status)
{
    size_t reply_size = 0;
    char *text = mgen_rpc_call(peer, operation, (uint8_t)mgen_engine_wire((unsigned)engine), flags, archive_tokens[engine], data, size,
                               reply_limit, 25000, &gp_stopping, &reply_size, status);
    json_object *reply = text && *status >= 200 && *status < 300 && reply_size && !memchr(text, '\0', reply_size)
        ? json_tokener_parse(text) : NULL;
    free(text);
    return reply;
}

static json_object *archive_request(uint8_t operation, size_t engine, json_object *query, size_t limit, unsigned *status)
{
    size_t size = 0;
    const char *text = json_object_to_json_string_length(query, JSON_C_TO_STRING_PLAIN, &size);
    MgenRpcPeer peer = {.address = archive_sender.address, .fd = -1};
    json_object *reply = text ? archive_call(&peer, operation, engine, text, size, limit, 0, status) : NULL;
    mgen_rpc_peer_close(&peer);
    return reply;
}

static const char *attempt_id(json_object *event)
{
    return json_object_get_string(json_object_object_get(event, "attempt_id"));
}

static bool timestamp(json_object *event, const char *field)
{
    struct timespec now;
    struct tm utc;
    char text[40];
    if(clock_gettime(CLOCK_REALTIME, &now) || !gmtime_r(&now.tv_sec, &utc) ||
       strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &utc) != 19) return false;
    snprintf(text + 19, sizeof(text) - 19, ".%06ldZ", now.tv_nsec / 1000);
    json_object *value = json_object_new_string(text);
    return value && json_object_object_add(event, field, value) == 0;
}

static bool digest_text(const char *id)
{
    return id && strlen(id) == 64 && strspn(id, "0123456789abcdef") == 64;
}

static int archive_shard(const char *prefix, const char *id, bool create)
{
    if(!digest_text(id)) { errno = EINVAL; return -1; }
    char shard[20];
    snprintf(shard, sizeof(shard), "%s-%.2s", prefix, id);
    if(create) {
        if(mkdirat(directory, shard, 0700) == 0) {
            if(fsync(directory)) return -1;
        } else if(errno != EEXIST) return -1;
    }
    return openat(directory, shard, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
}

static int reply_shard(const char *id)
{
    return archive_shard("work", id, true);
}

int mgen_archive_claim(const char *id, json_object **cached)
{
    *cached = NULL;
    int shard = reply_shard(id);
    if(shard < 0) return -1;
    char path[132];
    snprintf(path, sizeof(path), "%s.%s", id, mgen_runtime_binary());
    if(flock(shard, LOCK_EX)) { close(shard); return -1; }
    int fd = openat(shard, path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if(fd < 0) {
        if(errno == ENOENT) return shard;
        close(shard); return -1;
    }
    *cached = json_object_from_fd_ex(fd, FINAL_SOURCE_DEPTH + 12);
    close(fd);
    const char *saved = json_object_get_string(json_object_object_get(*cached, "work_id"));
    if(saved && !strcmp(saved, id) && json_object_is_type(json_object_object_get(*cached, "_reply"), json_type_object))
        return shard;
    json_object_put(*cached); *cached = NULL; close(shard); errno = EBADMSG; return -1;
}

static bool has_text(json_object *object, const char *key, const char *expected)
{
    json_object *value = json_object_object_get(object, key);
    return expected && json_object_is_type(value, json_type_string) &&
           (size_t)json_object_get_string_len(value) == strlen(expected) && !strcmp(json_object_get_string(value), expected);
}

static const char *archive_text(json_object *object, const char *key)
{
    json_object *value = json_object_object_get(object, key);
    if(!json_object_is_type(value, json_type_string)) return NULL;
    const char *text = json_object_get_string(value);
    return text && strlen(text) == (size_t)json_object_get_string_len(value) ? text : NULL;
}

static bool economic_key(json_object *identity, char key[65])
{
    static const char *fields[] = {"engine_id", "experiment_id", "manifest_digest", "evaluation_key", "evaluator_binary_sha256"};
    const char *values[sizeof(fields)/sizeof(*fields)];
    for(size_t i = 0; i < sizeof(fields)/sizeof(*fields); i++) {
        values[i] = archive_text(identity, fields[i]);
        if(!values[i]) return false;
    }
    if(mgen_engine_slot(values[0]) < 0 || strlen(values[1]) != 36 ||
       !digest_text(values[2]) || !digest_text(values[3]) || !digest_text(values[4])) return false;
    char input[288];
    int n = snprintf(input, sizeof(input), "mgen-final-origin/1:%s:%s:%s:%s:%s",
                     values[0], values[1], values[2], values[3], values[4]);
    if(n <= 0 || (size_t)n >= sizeof(input)) return false;
    gp_sha256(input, (size_t)n, key);
    return true;
}

static bool reuse_result(json_object *wire, json_object *report, MgenFinalResult *result)
{
    json_object *gate = json_object_object_get(wire, "gate");
    json_object *years = json_object_object_get(wire, "years_passed");
    json_object *shortfall = json_object_object_get(wire, "shortfall_cents");
    if(!json_object_is_type(gate, json_type_int) || !json_object_is_type(years, json_type_int) ||
       !json_object_is_type(shortfall, json_type_int)) return false;
    int64_t g = json_object_get_int64(gate), y = json_object_get_int64(years), s = json_object_get_int64(shortfall);
    const char *family = archive_text(report, "execution_family");
    if(g < 0 || g >= GP_GATE_COUNT || g == GP_GATE_ERROR || y < 0 || y > GP_HISTORICAL_YEARS ||
       s < 0 || (g == GP_GATE_PASSED ? !digest_text(family) : family != NULL)) return false;
    *result = (MgenFinalResult){.gate = (uint32_t)g, .years_passed = (uint32_t)y, .shortfall_cents = (uint64_t)s};
    if(family) memcpy(result->family, family, sizeof(result->family));
    return true;
}

static int lookup_reused_outcome(json_object *locator, json_object **body, MgenFinalResult *result)
{
    *body = NULL;
    const char *engine = archive_text(locator, "engine_id");
    const int slot = mgen_engine_slot(engine);
    if(slot < 0 || !archive_tokens[slot]) return -1;
    const char *requested = archive_text(locator, "work_id"), *origin = archive_text(locator, "origin_work_id");
    const char *origin_attempt = archive_text(locator, "origin_attempt_id"), *evaluation = archive_text(locator, "evaluation_key");
    const char *manifest = archive_text(locator, "manifest_digest"), *binary = archive_text(locator, "evaluator_binary_sha256");
    if(!digest_text(requested) || !digest_text(origin) || !strcmp(origin, requested) || !origin_attempt ||
       !digest_text(evaluation) || !digest_text(manifest) || !digest_text(binary) ||
       strcmp(binary, mgen_runtime_binary())) return -1;

    json_object *query = json_object_new_object();
    if(!query) return -1;
    json_object_object_add(query, "schema", json_object_new_string("mgen-outcome-lookup/1"));
    json_object_object_add(query, "data_role", json_object_new_string("final"));
    json_object_object_add(query, "projection", json_object_new_string("reuse"));
    const char *fields[] = {"engine_id", "experiment_id", "evaluation_key", "manifest_digest", "evaluator_binary_sha256",
                            "origin_work_id", "origin_attempt_id", "worker_binary_sha256", "work_id"};
    for(size_t i = 0; i < sizeof(fields)/sizeof(*fields); i++) {
        json_object *value = json_object_object_get(locator, fields[i]);
        if(!archive_text(locator, fields[i])) { json_object_put(query); return -1; }
        json_object_object_add(query, !strcmp(fields[i], "work_id") ? "request_work_id" : fields[i], json_object_get(value));
    }
    unsigned status = 0;
    json_object *reply = archive_request(MGEN_ARCHIVE_OP_REPLAY, (size_t)slot, query,
                                         MGEN_ARCHIVE_REUSE_REPLY_BYTES, &status);
    json_object_put(query);
    json_object *found = json_object_object_get(reply, "found");
    if(status != 200 || !json_object_is_type(found, json_type_boolean)) { json_object_put(reply); return -1; }
    if(!json_object_get_boolean(found)) { json_object_put(reply); return 0; }
    json_object *outcome = json_object_object_get(reply, "outcome"), *reuse = json_object_object_get(reply, "reuse");
    json_object *report = json_object_object_get(outcome, "report"), *mask = json_object_object_get(outcome, "reusable_learning_mask");
    json_object *report_work = json_object_object_get(report, "work"), *proof = json_object_object_get(report, "provenance");
    if(!has_text(outcome, "schema", "mgen-outcome/1") || !has_text(outcome, "data_role", "final") ||
       !has_text(outcome, "projection", "replay") || !has_text(outcome, "evaluation_key", evaluation) ||
       !has_text(outcome, "origin_work_id", origin) || !json_object_is_type(mask, json_type_array) ||
       json_object_array_length(mask) ||
       !has_text(reuse, "schema", "mgen-final-reuse/1") || !has_text(reuse, "request_work_id", requested) ||
       !has_text(reuse, "origin_work_id", origin) || !has_text(reuse, "origin_attempt_id", origin_attempt) ||
       !has_text(reuse, "evaluation_key", evaluation) || !has_text(reuse, "manifest_digest", manifest) ||
       !has_text(reuse, "evaluator_binary_sha256", binary) ||
       !has_text(report_work, "work_id", origin) || !has_text(report_work, "attempt_id", origin_attempt) ||
       !has_text(proof, "evaluation_key", evaluation) || !has_text(proof, "manifest_digest", manifest) ||
       !has_text(proof, "evaluator_binary_sha256", binary) ||
       !reuse_result(json_object_object_get(locator, "_reply"), report, result)) {
        json_object_put(reply); return -1;
    }
    *body = json_object_new_object();
    if(*body) {
        json_object_object_add(*body, "report", json_object_get(report));
        json_object_object_add(*body, "reuse", json_object_get(reuse));
    }
    json_object_put(reply);
    return *body ? 1 : -1;
}

static bool send_reused_outcome(int fd, const MgenFinalResult *result, json_object *body)
{
    size_t size = 0;
    const char *text = json_object_to_json_string_length(body, JSON_C_TO_STRING_PLAIN, &size);
    return text && size <= INT32_MAX - sizeof(*result) && send_frame(fd, RESPONSE_REUSED, sizeof(*result) + size) &&
           send_all(fd, result, sizeof(*result)) && send_all(fd, text, size);
}

static json_object *recover_indexed_outcome(size_t engine,json_object *cached)
{
    const char *fields[]={"engine_id","experiment_id","evaluation_key","manifest_digest","evaluator_binary_sha256","work_id","attempt_id"};
    json_object *query=json_object_new_object();
    if(!query) return NULL;
    json_object_object_add(query,"schema",json_object_new_string("mgen-outcome-lookup/1"));
    json_object_object_add(query,"data_role",json_object_new_string("final"));
    json_object_object_add(query,"projection",json_object_new_string("replay"));
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);i++) {
        json_object *value=json_object_object_get(cached,fields[i]);
        if(!json_object_is_type(value,json_type_string)) {json_object_put(query);return NULL;}
        json_object_object_add(query,fields[i],json_object_get(value));
    }
    unsigned status=0;
    json_object *reply=archive_request(MGEN_ARCHIVE_OP_REPLAY,engine,query,MGEN_ARCHIVE_REUSE_REPLY_BYTES,&status);
    json_object_put(query);
    json_object *outcome=json_object_object_get(reply,"outcome");
    json_object *report=json_object_object_get(outcome,"report");
    json_object *proof=json_object_object_get(report,"provenance"), *report_work=json_object_object_get(report,"work");
    json_object *mask=json_object_object_get(outcome,"reusable_learning_mask");
    const char *work=json_object_get_string(json_object_object_get(cached,"work_id"));
    const char *local=attempt_id(cached);
    const char *evaluation=json_object_get_string(json_object_object_get(cached,"evaluation_key"));
    json_object *found=json_object_object_get(reply,"found");
    bool bound=status==200 && json_object_is_type(found,json_type_boolean) && json_object_get_boolean(found) &&
        has_text(outcome,"schema","mgen-outcome/1") && has_text(outcome,"data_role","final") &&
        has_text(outcome,"projection","replay") && has_text(outcome,"origin_work_id",work) &&
        has_text(outcome,"evaluation_key",evaluation) && json_object_is_type(mask,json_type_array) &&
        !json_object_array_length(mask) && has_text(report_work,"work_id",work) && has_text(report_work,"attempt_id",local) &&
        has_text(proof,"evaluation_key",evaluation) &&
        has_text(proof,"manifest_digest",json_object_get_string(json_object_object_get(cached,"manifest_digest"))) &&
        has_text(proof,"evaluator_binary_sha256",json_object_get_string(json_object_object_get(cached,"evaluator_binary_sha256")));
    json_object *recovered=bound?json_object_get(report):NULL;
    json_object_put(reply);
    return recovered;
}

static bool reply_due(int64_t deadline)
{
    return !deadline || (int64_t)time(NULL) < deadline;
}

bool mgen_archive_replay(json_object *cached, int fd, int64_t deadline)
{
    if(has_text(cached, "kind", "mgen-final-reuse-locator/1")) {
        json_object *body = NULL;
        MgenFinalResult result;
        bool ok = lookup_reused_outcome(cached, &body, &result) == 1 && reply_due(deadline) &&
                  send_reused_outcome(fd, &result, body);
        json_object_put(body);
        return ok;
    }
    json_object *wire = json_object_object_get(cached, "_reply"), *report = json_object_object_get(cached, "report");
    MgenFinalResult result = {
        .gate = json_object_get_int(json_object_object_get(wire, "gate")),
        .years_passed = json_object_get_int(json_object_object_get(wire, "years_passed")),
        .shortfall_cents = json_object_get_uint64(json_object_object_get(wire, "shortfall_cents"))
    };
    if(!report) {
        const char *engine = json_object_get_string(json_object_object_get(cached, "engine_id"));
        const int slot = mgen_engine_slot(engine);
        if(slot < 0) return false;
        report=archive_tokens[slot]?recover_indexed_outcome((size_t)slot,cached):NULL;
        if(report) json_object_object_add(cached,"report",report);
    }
    if(!report) {
        const char *engine=json_object_get_string(json_object_object_get(cached,"engine_id"));
        unsigned status = 0;
        const int slot = mgen_engine_slot(engine);
        json_object *remote = slot >= 0 && archive_tokens[slot] ?
            archive_request(MGEN_ARCHIVE_OP_REPLAY, (size_t)slot, cached, MGEN_ARCHIVE_REUSE_REPLY_BYTES, &status) : NULL;
        const char *remote_work = json_object_get_string(json_object_object_get(remote, "work_id"));
        const char *local_work = json_object_get_string(json_object_object_get(cached, "work_id"));
        const char *remote_attempt = remote ? attempt_id(remote) : NULL;
        const char *local_attempt = attempt_id(cached);
        if(remote_work && local_work && !strcmp(remote_work, local_work) && remote_attempt && local_attempt &&
           !strcmp(remote_attempt, local_attempt) && json_object_get_boolean(json_object_object_get(remote, "accepted")))
            report = json_object_get(json_object_object_get(remote, "report"));
        json_object_put(remote);
        if(!json_object_is_type(report, json_type_object)) {
            json_object_put(report);
            fprintf(stderr, "Could not recover acknowledged final work %s, status %u.\n", local_work, status);
            return false;
        }
        json_object_object_add(cached, "report", report);
    }
    const char *family = json_object_get_string(json_object_object_get(report, "execution_family"));
    if(result.gate >= GP_GATE_COUNT || !report || (result.gate == GP_GATE_PASSED && (!family || strlen(family) != 64))) return false;
    if(family) snprintf(result.family, sizeof(result.family), "%s", family);
    size_t size = 0;
    const char *body = json_object_to_json_string_length(report, JSON_C_TO_STRING_PLAIN, &size);
    return body && size <= INT32_MAX - sizeof(result) && reply_due(deadline) &&
           send_frame(fd, RESPONSE_OK, sizeof(result) + size) &&
           send_all(fd, &result, sizeof(result)) && send_all(fd, body, size);
}

static bool keep_reply(json_object *event, const char *final)
{
    if(!json_object_object_get(event, "_reply")) return true;
    const char *id = json_object_get_string(json_object_object_get(event, "work_id"));
    const char *binary = json_object_get_string(json_object_object_get(json_object_object_get(event, "attestation"), "evaluator_binary_sha256"));
    if(!binary || strlen(binary) != 64 || strspn(binary, "0123456789abcdef") != 64) return false;
    int shard = reply_shard(id);
    if(shard < 0) return false;
    char path[132];
    snprintf(path, sizeof(path), "%s.%s", id, binary);
    struct stat terminal, cached;
    bool ok = linkat(directory, final, shard, path, 0) == 0;
    if(ok) {
        ok = fstatat(shard, path, &cached, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(cached.st_mode);
    } else if(errno == EEXIST || errno == ENOENT) {
        int fd = openat(shard, path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if(fd >= 0 && fstat(fd, &cached) == 0 && S_ISREG(cached.st_mode)) {
            int found = fstatat(directory, final, &terminal, AT_SYMLINK_NOFOLLOW);
            bool regular = found == 0 && S_ISREG(terminal.st_mode);
            ok = regular && terminal.st_dev == cached.st_dev && terminal.st_ino == cached.st_ino;
            if(!ok && (regular || (found < 0 && errno == ENOENT))) {
                json_object *previous = json_object_from_fd_ex(fd, FINAL_SOURCE_DEPTH + 12);
                const char *stored = previous ? attempt_id(previous) : NULL;
                ok = stored && !strcmp(stored, attempt_id(event));
                json_object_put(previous);
            }
        }
        if(fd >= 0) close(fd);
    }
    ok = ok && fsync(shard) == 0;
    close(shard);
    return ok;
}

static bool replace_at(int dir, const char *destination, json_object *event)
{
    size_t size = 0;
    const char *data = json_object_to_json_string_length(event, JSON_C_TO_STRING_PLAIN, &size);
    char temporary[160];
    int len = snprintf(temporary, sizeof(temporary), "%s.tmp", destination);
    if(!data || len < 0 || (size_t)len >= sizeof(temporary)) return false;
    int fd = openat(dir, temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if(fd < 0) return false;
    size_t offset = 0;
    while(offset < size) {
        ssize_t n = write(fd, data + offset, size - offset);
        if(n < 0 && errno == EINTR) continue;
        if(n <= 0) break;
        offset += (size_t)n;
    }
    bool ok = offset == size && fsync(fd) == 0;
    if(close(fd)) ok = false;
    if(ok) ok = renameat(dir, temporary, dir, destination) == 0 && fsync(dir) == 0;
    if(!ok) unlinkat(dir, temporary, 0);
    return ok;
}

int mgen_archive_try_reuse(const MgenFinalRequest *request, const char *evaluation_key, const char *work_id,
                          const char *worker_binary, int claim, int fd, int64_t deadline)
{
    const char *binary = mgen_runtime_binary();
    if(claim < 0 || !digest_text(evaluation_key) || !digest_text(work_id) ||
       !digest_text(worker_binary) || !digest_text(binary)) return -1;
    json_object *locator = json_object_new_object();
    if(!locator) return -1;
    json_object_object_add(locator, "kind", json_object_new_string("mgen-final-reuse-locator/1"));
    json_object_object_add(locator, "engine_id", json_object_new_string(request->engine_id));
    json_object_object_add(locator, "experiment_id", json_object_new_string(request->generation));
    json_object_object_add(locator, "manifest_digest", json_object_new_string_len(request->manifest, sizeof(request->manifest)));
    json_object_object_add(locator, "evaluation_key", json_object_new_string(evaluation_key));
    json_object_object_add(locator, "evaluator_binary_sha256", json_object_new_string(binary));
    json_object_object_add(locator, "work_id", json_object_new_string(work_id));
    json_object_object_add(locator, "worker_binary_sha256", json_object_new_string(worker_binary));

    int status = -1;
    char key[65], path[132];
    json_object *origin = NULL, *body = NULL;
    if(!economic_key(locator, key)) goto done;
    int shard = archive_shard("economic", key, false);
    if(shard < 0) {
        if(errno == ENOENT) status = 0;
        goto done;
    }
    int indexed = openat(shard, key, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    int open_error = errno;
    close(shard);
    if(indexed < 0) {
        if(open_error == ENOENT) status = 0;
        goto done;
    }
    struct stat details;
    if(fstat(indexed, &details) == 0 && S_ISREG(details.st_mode) && details.st_size > 0 && details.st_size <= 8192)
        origin = json_object_from_fd_ex(indexed, FINAL_SOURCE_DEPTH + 12);
    close(indexed);
    if(!origin || !economic_key(origin, path) || strcmp(path, key)) goto done;
    const char *old_work = archive_text(origin, "work_id");
    const char *old_attempt = archive_text(origin, "attempt_id");
    if(!digest_text(old_work) || !old_attempt || !*old_attempt) goto done;
    if(!strcmp(old_work, work_id)) { status = 0; goto done; }

    json_object_object_add(locator, "origin_work_id", json_object_get(json_object_object_get(origin, "work_id")));
    json_object_object_add(locator, "origin_attempt_id", json_object_get(json_object_object_get(origin, "attempt_id")));
    json_object_object_add(locator, "_reply", json_object_get(json_object_object_get(origin, "_reply")));
    MgenFinalResult result;
    status = lookup_reused_outcome(locator, &body, &result);
    if(status == 1) {
        snprintf(path, sizeof(path), "%s.%s", work_id, binary);
        if(!replace_at(claim, path, locator) || !reply_due(deadline) || !send_reused_outcome(fd, &result, body)) status = -1;
    }
done:
    json_object_put(body);
    json_object_put(origin);
    json_object_put(locator);
    return status;
}

enum { ARCHIVE_BATCH_COUNT = 16, ARCHIVE_BATCH_BYTES = 8 * 1024 * 1024, ARCHIVE_BATCH_RESERVE = 96,
       ARCHIVE_REPLY_BYTES = 16 * 1024 };

static bool persist(json_object *event, const char *suffix)
{
    const char *id = attempt_id(event);
    if(!id || strlen(id) > 63) return false;
    char destination[80];
    snprintf(destination, sizeof(destination), "%s.%s", id, suffix);
    bool ok = replace_at(directory, destination, event);
    if(ok && !strcmp(suffix, "final")) ok = keep_reply(event, destination);
    if(ok) {
        pthread_mutex_lock(&dispatch_lock);
        revision++;
        pthread_cond_signal(&dispatch_ready);
        pthread_mutex_unlock(&dispatch_lock);
    }
    return ok;
}

typedef struct {
    json_object *event;
    char id[64];
    bool terminal, accepted, purge;
} DispatchEntry;

typedef struct {
    DispatchEntry entries[ARCHIVE_BATCH_COUNT];
    size_t count, bytes;
    int engine;
} DispatchBatch;

static int archive_engine(json_object *event)
{
    const char *engine = json_object_get_string(json_object_object_get(event, "engine_id"));
    const int index = mgen_engine_slot(engine);
    return index >= 0 && archive_tokens[index] ? index : -1;
}

char *mgen_archive_gzip_payload(const char *data, size_t size, size_t *compressed_size)
{
    z_stream stream={0};
    if(!size || size>ARCHIVE_BATCH_BYTES ||
       deflateInit2(&stream,Z_BEST_SPEED,Z_DEFLATED,MAX_WBITS+16,8,Z_DEFAULT_STRATEGY)!=Z_OK) return NULL;
    char *compressed=malloc(size);
    if(compressed) {
        stream.next_in=(Bytef *)data;
        stream.avail_in=(uInt)size;
        stream.next_out=(Bytef *)compressed;
        stream.avail_out=(uInt)size;
        if(deflate(&stream,Z_FINISH)==Z_STREAM_END && stream.total_out<size)
            *compressed_size=(size_t)stream.total_out;
        else {
            free(compressed);
            compressed=NULL;
        }
    }
    deflateEnd(&stream);
    return compressed;
}

static void deliver(DispatchBatch *batch)
{
    const bool grouped = batch->count > 1;
    json_object *envelope = NULL;
    json_object *payload = batch->entries[0].event;
    json_object *private_fields[ARCHIVE_BATCH_COUNT] = {0};
    unsigned status = 0;
    for(size_t i = 0; i < batch->count; i++) {
        json_object *event = batch->entries[i].event;
        private_fields[i] = json_object_get(json_object_object_get(event, "_reply"));
        json_object_object_del(event, "_reply");
    }
    if(grouped) {
        envelope = json_object_new_object();
        json_object *events = json_object_new_array_ext((int)batch->count);
        json_object *schema = json_object_new_string("mgen-execution-batch/1");
        bool ready = envelope && schema && events;
        if(ready && json_object_object_add(envelope, "schema", schema) == 0) schema = NULL;
        else ready = false;
        if(ready && json_object_object_add(envelope, "events", events) == 0) events = NULL;
        else ready = false;
        json_object_put(schema);
        json_object_put(events);
        json_object *array = json_object_object_get(envelope, "events");
        for(size_t i = 0; ready && i < batch->count; i++) {
            json_object *event = json_object_get(batch->entries[i].event);
            if(json_object_array_add(array, event) != 0) {
                json_object_put(event);
                ready = false;
            }
        }
        payload = ready ? envelope : NULL;
    }
    size_t size = 0;
    const char *data = payload ? json_object_to_json_string_length(payload, JSON_C_TO_STRING_PLAIN, &size) : NULL;
    size_t compressed_size=0;
    char *compressed=data && grouped && gzip_capable[batch->engine] && !gp_stopping ?
        mgen_archive_gzip_payload(data,size,&compressed_size) : NULL;
    json_object *receipt=NULL;
    if(data && !gp_stopping)
        receipt=archive_call(&archive_sender,MGEN_ARCHIVE_OP_INGEST,(size_t)batch->engine,compressed ? compressed : data,
                             compressed ? compressed_size : size,ARCHIVE_REPLY_BYTES,
                             compressed ? MGEN_ARCHIVE_FLAG_GZIP : 0,&status);
    free(compressed);
    if(grouped) {
        json_object *rows = json_object_object_get(receipt, "receipts");
        if(has_text(receipt, "schema", "mgen-execution-batch-receipt/1") &&
           json_object_is_type(rows, json_type_array) && json_object_array_length(rows) == batch->count) {
            size_t acknowledged = 0;
            for(size_t i = 0; i < batch->count; i++) {
                DispatchEntry *entry = &batch->entries[i];
                json_object *row = json_object_array_get_idx(rows, i);
                const char *state = json_object_get_string(json_object_object_get(entry->event, "state"));
                json_object *code = json_object_object_get(row, "code");
                if(has_text(row, "attempt_id", entry->id) && has_text(row, "state", state)) {
                    entry->accepted = has_text(row, "status", "accepted") && json_object_is_type(code, json_type_int) &&
                                      json_object_get_int(code) >= 200 && json_object_get_int(code) < 300;
                    acknowledged += entry->accepted;
                    if(!entry->accepted)
                        fprintf(stderr, "Execution archive delivery pending for %s, status %d in batch.\n",
                                entry->id, json_object_get_int(code));
                } else fprintf(stderr, "Execution archive batch receipt does not match %s.\n", entry->id);
            }
            if(acknowledged && !batch_reported[batch->engine]) {
                fprintf(stderr, "Execution archive batch acknowledged %zu/%zu events for mgen%d.\n",
                        acknowledged, batch->count, batch->engine + 1);
                batch_reported[batch->engine] = true;
            }
            if(acknowledged && compressed_size && !gzip_reported[batch->engine]) {
                fprintf(stderr,"Execution archive sent %zu bytes (%zu uncompressed) for mgen%d.\n",
                        compressed_size,size,batch->engine+1);
                gzip_reported[batch->engine]=true;
            }
        } else if(!gp_stopping) {
            fprintf(stderr, "Execution archive batch has no valid receipt for %zu events, status %u.\n", batch->count, status);
            if(status==415 && compressed_size) gzip_capable[batch->engine]=false;
            else if(status == 422) batch_capable[batch->engine] = false;
        }
    } else {
        json_object *accepted = json_object_object_get(receipt, "accepted");
        json_object *capable = json_object_object_get(receipt, "batch_archive");
        DispatchEntry *entry = &batch->entries[0];
        entry->accepted = json_object_is_type(accepted, json_type_boolean) && json_object_get_boolean(accepted) &&
                          has_text(receipt, "attempt_id", entry->id);
        if(entry->accepted) {
            json_object *gzip=json_object_object_get(receipt,"batch_archive_gzip");
            batch_capable[batch->engine]=json_object_is_type(capable,json_type_boolean) && json_object_get_boolean(capable);
            gzip_capable[batch->engine]=json_object_is_type(gzip,json_type_boolean) && json_object_get_boolean(gzip);
        }
        else if(!gp_stopping)
            fprintf(stderr, "Execution archive delivery pending for %s, status %u.\n", entry->id, status);
    }
    json_object_put(receipt);
    json_object_put(envelope);
    for(size_t i = 0; i < batch->count; i++)
        if(private_fields[i]) json_object_object_add(batch->entries[i].event, "_reply", private_fields[i]);
}

static bool compact_reply(json_object *event)
{
    if(!json_object_object_get(event, "_reply")) return true;
    const char *id = json_object_get_string(json_object_object_get(event, "work_id"));
    const char *binary = json_object_get_string(json_object_object_get(json_object_object_get(event, "attestation"), "evaluator_binary_sha256"));
    if(!binary || strlen(binary) != 64 || strspn(binary, "0123456789abcdef") != 64) return false;
    int shard = reply_shard(id);
    if(shard < 0) return false;
    char path[132];
    snprintf(path, sizeof(path), "%s.%s", id, binary);
    json_object *locator = json_object_new_object();
    if(!locator) { close(shard); return false; }
    const char *fields[] = {"engine_id", "experiment_id", "attempt_id", "work_id", "manifest_digest", "evaluation_key", "_reply"};
    json_object_object_add(locator,"evaluator_binary_sha256",json_object_new_string(binary));
    for(size_t i = 0; i < sizeof(fields)/sizeof(*fields); ++i)
        json_object_object_add(locator, fields[i], json_object_get(json_object_object_get(event, fields[i])));
    bool ok = replace_at(shard, path, locator);
    char economic[65];
    if(ok && economic_key(locator, economic)) {
        int index = archive_shard("economic", economic, true);
        ok = index >= 0;
        if(ok) {
            ok = (linkat(shard, path, index, economic, 0) == 0 || errno == EEXIST) && fsync(index) == 0;
            close(index);
        }
    }
    json_object_put(locator); close(shard);
    return ok;
}

bool mgen_reserve_history(const MgenFinalRequest *request, const GpContract *contract)
{
    static struct { char manifest[64]; int64_t from, to; bool acknowledged; } reservation[MGEN_ENGINE_COUNT];
    static pthread_mutex_t locks[] = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
                                      PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
                                      PTHREAD_MUTEX_INITIALIZER};
    _Static_assert(sizeof locks / sizeof locks[0] == MGEN_ENGINE_COUNT, "History reservation locks must cover every engine");
    const int i = mgen_engine_slot(request->engine_id);
    if(i < 0 || !archive_tokens[i]) return false;
    pthread_mutex_lock(locks + i);
    bool same = reservation[i].acknowledged && !memcmp(reservation[i].manifest, request->manifest, 64) &&
                reservation[i].from == contract->holdout && reservation[i].to == contract->to;
    if(!same) {
        json_object *message = json_object_new_object();
        char from[32], to[32];
        if(message && gp_format_time(contract->holdout, false, from) && gp_format_time(contract->to, false, to)) {
            strcat(from, "Z"); strcat(to, "Z");
            json_object_object_add(message, "generation", json_object_new_string(request->generation));
            json_object_object_add(message, "from", json_object_new_string(from));
            json_object_object_add(message, "to_exclusive", json_object_new_string(to));
            json_object_object_add(message, "role", json_object_new_string(i==0?"observed":"selection_feedback"));
            json_object_object_add(message, "manifest_digest", json_object_new_string_len(request->manifest, 64));
            unsigned status = 0;
            json_object *reply = archive_request(MGEN_ARCHIVE_OP_HISTORY_EXPOSURE, i, message, ARCHIVE_REPLY_BYTES, &status);
            json_object *accepted = json_object_object_get(reply, "accepted");
            same = json_object_is_type(accepted, json_type_boolean) && json_object_get_boolean(accepted);
            json_object_put(reply);
            if(same) {
                memcpy(reservation[i].manifest, request->manifest, 64);
                reservation[i].from = contract->holdout;
                reservation[i].to = contract->to;
                reservation[i].acknowledged = true;
            } else fprintf(stderr, "History exposure reservation failed for %s, status %u.\n", request->engine_id, status);
        }
        json_object_put(message);
    }
    pthread_mutex_unlock(locks + i);
    return same;
}

static bool interrupted(json_object *event)
{
    json_object *report = json_object_new_object();
    if(!report || !timestamp(event, "finished_at")) { json_object_put(report); return false; }
    json_object_object_add(report, "error", json_object_new_string("Executor restarted before recording a terminal verdict."));
    json_object_object_add(event, "state", json_object_new_string("error"));
    json_object_object_add(event, "report", report);
    json_object_object_add(event, "profit_holdout_cents", NULL);
    return persist(event, "final");
}

static void retry_after(unsigned *backoff)
{
    for(unsigned i = 0; !gp_stopping && i < *backoff; i++) sleep(1);
    if(*backoff < 16) *backoff *= 2;
}

static bool unlink_optional(const char *name)
{
    return unlinkat(directory, name, 0) == 0 || errno == ENOENT;
}

static bool commit_delivery(DispatchBatch *batch)
{
    bool ok = true, changed = false, purge = false;
    for(size_t i = 0; i < batch->count; i++) {
        DispatchEntry *entry = &batch->entries[i];
        if(!entry->accepted) {
            ok = false;
            continue;
        }
        char pending[80], running[80];
        snprintf(pending, sizeof(pending), "%s.pending", entry->id);
        snprintf(running, sizeof(running), "%s.running", entry->id);
        if(entry->terminal) {
            entry->purge = compact_reply(entry->event) && unlink_optional(pending) && unlink_optional(running);
            purge |= entry->purge;
            changed |= entry->purge;
            ok &= entry->purge;
        } else {
            const bool moved = renameat(directory, pending, directory, running) == 0;
            ok &= moved || errno == ENOENT;
            changed |= moved;
        }
    }
    if(!changed) return ok;
    if(fsync(directory)) return false;
    if(purge) {
        for(size_t i = 0; i < batch->count; i++) {
            if(!batch->entries[i].purge) continue;
            char final[80];
            snprintf(final, sizeof(final), "%s.final", batch->entries[i].id);
            ok &= unlink_optional(final);
        }
        if(fsync(directory)) ok = false;
    }
    return ok;
}

static void flush(DispatchBatch *batch, unsigned *backoff, bool *deferred)
{
    if(!batch->count) return;
    if(!gp_stopping) {
        deliver(batch);
        if(commit_delivery(batch)) {
            *backoff = 1;
        } else {
            *deferred = true;
            retry_after(backoff);
        }
    }
    for(size_t i = 0; i < batch->count; i++) json_object_put(batch->entries[i].event);
    batch->count = batch->bytes = 0;
}

static bool scan(bool recovering, unsigned *backoff, bool *deferred)
{
    int copy = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *entries = copy >= 0 ? fdopendir(copy) : NULL;
    if(!entries) { if(copy >= 0) close(copy); return false; }
    DispatchBatch batch = {0};
    bool ok = true;
    while(ok && !gp_stopping) {
        errno = 0;
        struct dirent *entry = readdir(entries);
        if(!entry) { ok = errno == 0; break; }
        const char *name = entry->d_name;
        if(strlen(name) < 36 || strspn(name, "0123456789abcdef") != 32 || name[32] != '.') continue;
        const char *suffix = name + 33 + strspn(name + 33, "0123456789");
        if(suffix == name + 33 || *suffix != '.' || suffix - name > 63) continue;
        char id[64], pending[80], running[80], final[80];
        snprintf(id, sizeof(id), "%.*s", (int)(suffix - name), name);
        snprintf(pending, sizeof(pending), "%s.pending", id);
        snprintf(running, sizeof(running), "%s.running", id);
        snprintf(final, sizeof(final), "%s.final", id);
        const bool is_pending = !strcmp(name, pending), is_running = !strcmp(name, running), is_final = !strcmp(name, final);
        if(recovering && (!strcmp(suffix, ".pending.tmp") || !strcmp(suffix, ".final.tmp"))) {
            ok = unlinkat(directory, name, 0) == 0 || errno == ENOENT;
            continue;
        }
        if(!is_pending && !is_final && !(is_running && recovering)) continue;
        if(recovering && !is_final && !faccessat(directory, final, F_OK, 0)) continue;
        if(!recovering && is_pending && !faccessat(directory, final, F_OK, 0)) continue;
        int fd = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if(fd < 0 && errno == ENOENT) continue;
        json_object *event = fd >= 0 ? json_object_from_fd_ex(fd, FINAL_SOURCE_DEPTH + 8) : NULL;
        if(fd >= 0) close(fd);
        const char *stored_id = event ? attempt_id(event) : NULL;
        ok = stored_id && !strcmp(stored_id, id);
#ifdef MVGP_FINAL_BUILD
        if(ok && is_final && !recovering && !mvgp_ptl_approved_event(event, archive_text(event, "state"))) {
            ok = unlink_optional(final) && fsync(directory) == 0;
            json_object_put(event);
            continue;
        }
#endif
        if(ok && recovering) ok = is_final ? keep_reply(event, final) : interrupted(event);
        if(!recovering && ok) {
            const int engine = archive_engine(event);
            size_t bytes = 0;
            ok = engine >= 0 && json_object_is_type(json_object_object_get(event, "state"), json_type_string) &&
                 json_object_to_json_string_length(event, JSON_C_TO_STRING_PLAIN, &bytes) &&
                 (!is_final || keep_reply(event, final));
            if(ok) {
                const size_t payload_limit = ARCHIVE_BATCH_BYTES - ARCHIVE_BATCH_RESERVE;
                if(batch.count && (engine != batch.engine || bytes >= payload_limit - batch.bytes))
                    flush(&batch, backoff, deferred);
                batch.engine = engine;
                DispatchEntry *entry = &batch.entries[batch.count++];
                *entry = (DispatchEntry){ .event = event, .terminal = is_final };
                memcpy(entry->id, id, strlen(id) + 1);
                event = NULL;
                batch.bytes += bytes + 1;
                if(!batch_capable[engine] || batch.count == ARCHIVE_BATCH_COUNT || batch.bytes >= payload_limit)
                    flush(&batch, backoff, deferred);
            }
        }
        json_object_put(event);
        if(!recovering && !ok) {
            fprintf(stderr, "Execution archive cannot read or prepare %s for delivery.\n", id);
            *deferred = true;
            retry_after(backoff);
            ok = true;
        }
    }
    closedir(entries);
    if(!recovering) flush(&batch, backoff, deferred);
    return ok;
}

static void *dispatch(void *unused)
{
    (void)unused;
    unsigned backoff = 1;
    while(!gp_stopping) {
        pthread_mutex_lock(&dispatch_lock);
        uint64_t before = revision;
        pthread_mutex_unlock(&dispatch_lock);
        bool deferred = false;
        if(!scan(false, &backoff, &deferred)) {
            retry_after(&backoff);
            continue;
        }
        if(deferred) continue;
        backoff = 1;
        pthread_mutex_lock(&dispatch_lock);
        while(!gp_stopping && before == revision) {
            struct timespec deadline = { .tv_sec = time(NULL) + 1 };
            pthread_cond_timedwait(&dispatch_ready, &dispatch_lock, &deadline);
        }
        pthread_mutex_unlock(&dispatch_lock);
    }
    mgen_rpc_peer_close(&archive_sender);
    return NULL;
}

bool mgen_archive_open(void)
{
    const char *path = mvgp_worker_config.outbox;
    if(!mgen_rpc_peer_init(&archive_sender, mvgp_worker_config.center_host, mvgp_worker_config.center_port) ||
       (mkdir(path, 0700) && errno != EEXIST)) return false;
    archive_tokens[MVGP_ENGINE_SLOT] = mvgp_worker_config.token;
    directory = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if(retained_only && directory >= 0) {
        bool valid = mkdirat(directory, "compact-v1", 0700) == 0 ? fsync(directory) == 0 : errno == EEXIST;
        const int retained = valid ? openat(directory, "compact-v1",
            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
        close(directory);
        directory = retained;
    }
    pthread_t thread;
    if(directory < 0 || flock(directory, LOCK_EX | LOCK_NB) != 0 || !scan(true, NULL, NULL)) return false;
    sigset_t signals, previous;
    sigemptyset(&signals);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGUSR1);
    if(pthread_sigmask(SIG_BLOCK, &signals, &previous)) return false;
    bool started = pthread_create(&thread, NULL, dispatch, NULL) == 0;
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return started && pthread_detach(thread) == 0;
}

json_object *mgen_archive_admit(const MgenFinalRequest *request, const GpContract *contract,
                                const char *attempt, const char *strategy_key, const char *evaluation_key,
                                const unsigned char *program, size_t size, const LabRisk *risk, json_object *source,
                                const char *work_id, json_object *attestation)
{
    if(retained_only && mgen_engine_slot(request->engine_id) != MVGP_ENGINE_SLOT) return NULL;
    json_object *strategy = mgen_hint_executable(program, size, risk);
    json_object *event = json_object_new_object();
    if(!strategy || !event || !timestamp(event, "admitted_at")) {
        json_object_put(strategy); json_object_put(event); return NULL;
    }
    json_object_object_add(strategy, "source", json_object_get(source));
    json_object *parameters = json_object_new_object();
    if(!parameters) { json_object_put(strategy); json_object_put(event); return NULL; }
    json_object *domain=json_object_new_object(),*stop=json_object_new_object();
    if(!domain || !stop) {
        json_object_put(domain);json_object_put(stop);json_object_put(parameters);json_object_put(strategy);json_object_put(event);return NULL;
    }
    json_object_object_add(domain,"schema",json_object_new_string("mgen-risk-domain/1"));
    json_object_object_add(domain,"with_stop",stop);
    json_object_object_add(domain,"without_stop",json_object_new_string("fixed_lots"));
    json_object_object_add(stop,"basis",json_object_new_string("equity_at_entry"));
    json_object_object_add(stop,"min_bp",json_object_new_int(contract->risk_domain.min_bp));
    json_object_object_add(stop,"max_bp",json_object_new_int(contract->risk_domain.max_bp));
    json_object_object_add(stop,"step_bp",json_object_new_int(1));
    if(contract->risk_domain.reference_bp)
        json_object_object_add(stop,"reference_bp",json_object_new_int(contract->risk_domain.reference_bp));
    json_object_object_add(parameters,"risk_domain",domain);
    const LabRisk *base = &contract->risk;
    const struct { const char *name; double value; } numbers[] = {
        {"deposit", base->deposit}, {"max_lot", risk->max_lot}, {"fixed_lot", risk->fixed_lot},
        {"risk_pct", risk->risk_pct}, {"spread_points", base->spread_points}, {"max_spread_points", base->max_spread_points},
        {"stop_points", risk->stop_points}, {"target_points", risk->target_points},
        {"stop_atr_multiple", risk->stop_atr_multiple}, {"target_r_multiple", risk->target_r_multiple},
        {"max_daily_loss_pct", base->max_daily_loss_pct}, {"max_drawdown_pct", base->max_drawdown_pct},
        {"commission_per_unit", base->commission_per_unit}, {"commission_per_side", contract->commission_per_side},
        {"stress_spread_pct", contract->stress_spread}, {"stress_slippage_points", contract->stress_slippage},
        {"fixed_lots_without_stop", base->fixed_lots_without_stop}
    };
    for(size_t i = 0; i < sizeof(numbers)/sizeof(*numbers); i++)
        json_object_object_add(parameters, numbers[i].name, json_object_new_double(numbers[i].value));
    json_object_object_add(parameters, "digits", json_object_new_int(base->digits));
    json_object_object_add(parameters, "leverage", json_object_new_int(base->leverage));
    json_object_object_add(parameters, "start_hour", json_object_new_int(base->start_hour));
    json_object_object_add(parameters, "end_hour", json_object_new_int(base->end_hour));
    json_object_object_add(parameters, "friday_close_hour", json_object_new_int(base->friday_close_hour));
    json_object_object_add(parameters, "close_friday", json_object_new_boolean(base->close_friday));
    json_object_object_add(parameters, "usd_account", json_object_new_boolean(base->usd_account));
    json_object_object_add(parameters, "drawdown_stages", json_object_new_int64(contract->drawdown_stages));
    json_object_object_add(strategy, "parameters", parameters);
    json_object_object_add(strategy, "policy_digest", json_object_new_string(contract->policy_digest));
    json_object_object_add(strategy, "rules_sha256", json_object_new_string(contract->rules_sha256));
    json_object_object_add(strategy, "dataset_sha256", json_object_new_string(contract->source_sha));
    json_object_object_add(strategy, "hourly_sha256", json_object_new_string(contract->hourly_sha));
    json_object_object_add(strategy, "evaluation_context_id", json_object_new_string(contract->evaluation_context_sha));
    json_object_object_add(event, "strategy", strategy);
    json_object_object_add(event, "symbol", json_object_new_string(contract->symbol));
    json_object_object_add(event, "timeframe", json_object_new_string(gp_signal_timeframe(contract)));
    json_object_object_add(event, "attempt_id", json_object_new_string(attempt));
    if(work_id) json_object_object_add(event, "work_id", json_object_new_string(work_id));
    if(retained_only) {
        const char *worker = archive_text(attestation, "worker_binary_sha256");
        const char *binary = mgen_runtime_binary();
        if(!work_id || !digest_text(worker) || !digest_text(binary)) { json_object_put(event); return NULL; }
        json_object_object_add(event, "kind", json_object_new_string("mvgp-strategy/1"));
        json_object_object_add(event, "worker_binary_sha256", json_object_new_string(worker));
        json_object_object_add(event, "executor_binary_sha256", json_object_new_string(binary));
        json_object_object_add(event, "evaluator_revision", json_object_new_string(source_revision));
    } else if(attestation) json_object_object_add(event, "attestation", json_object_get(attestation));
    json_object_object_add(event, "engine_id", json_object_new_string(request->engine_id));
    json_object_object_add(event, "experiment_id", json_object_new_string(request->generation));
    json_object_object_add(event, "manifest_digest", json_object_new_string_len(request->manifest, sizeof(request->manifest)));
    json_object_object_add(event, "evaluation_key", json_object_new_string(evaluation_key));
    json_object_object_add(event, "strategy_sha256", json_object_new_string(strategy_key));
    json_object_object_add(event, "required_holdout_cents", json_object_new_int64(contract->holdout_profit_cents));
    if(!retained_only) {
        json_object_object_add(event, "state", json_object_new_string("running"));
        if(!persist(event, "pending")) { json_object_put(event); return NULL; }
    }
    return event;
}

bool mgen_archive_finish(json_object *event, const char *state, json_object *report,
                         json_object *holdout, const char *technical_error, const MgenFinalResult *result)
{
    if(!timestamp(event, "finished_at")) return false;
    if(retained_only) {
        if(technical_error || !result) return false;
        json_object *profit = json_object_object_get(holdout, "net_profit_cents");
        if(json_object_is_type(profit, json_type_int))
            json_object_object_add(event, "profit_holdout_cents", json_object_get(profit));
        if(result->gate == GP_GATE_PASSED)
            json_object_object_add(event, "execution_family", json_object_new_string(result->family));
        json_object_object_add(event, "state", json_object_new_string(state));
        return persist(event, "final");
    }
    json_object *body = report ? json_object_get(report) : json_object_new_object();
    if(!body) return false;
    if(technical_error) json_object_object_add(body, "error", json_object_new_string(technical_error));
    json_object_object_add(event, "report", body);
    if(holdout && !json_object_object_get(body, "holdout"))
        json_object_object_add(event, "archive_holdout", json_object_get(holdout));
    if(!technical_error && result && json_object_object_get(event, "work_id")) {
        json_object *reply = json_object_new_object();
        if(!reply) return false;
        json_object_object_add(reply, "gate", json_object_new_int(result->gate));
        json_object_object_add(reply, "years_passed", json_object_new_int(result->years_passed));
        json_object_object_add(reply, "shortfall_cents", json_object_new_uint64(result->shortfall_cents));
        json_object_object_add(event, "_reply", reply);
    }
    json_object_object_add(event, "profit_holdout_cents", json_object_get(json_object_object_get(holdout, "net_profit_cents")));
    json_object_object_add(event, "state", json_object_new_string(state));
    while(!persist(event, "final")) {
        if(gp_stopping) return false;
        fprintf(stderr, "Execution archive could not persist %s: %s\n", attempt_id(event), strerror(errno));
        sleep(1);
    }
    return true;
}
