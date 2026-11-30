#define _GNU_SOURCE
#include "center.h"
#include "mgen-archive-wire.h"
#include "mgen-rpc-ops.h"
#include "mgen1-json.h"
#include "mvgp-ptl.h"

#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <time.h>

static const char schema[] =
    "PRAGMA journal_mode=WAL;"
    "PRAGMA synchronous=FULL;"
    "BEGIN IMMEDIATE;"
    "CREATE TABLE IF NOT EXISTS worker_status(worker INTEGER PRIMARY KEY,generation TEXT NOT NULL,"
    "captured INTEGER NOT NULL,body TEXT NOT NULL);"
    "CREATE TABLE IF NOT EXISTS history_access(receipt TEXT PRIMARY KEY,worker INTEGER NOT NULL,"
    "generation TEXT NOT NULL,manifest TEXT NOT NULL,role TEXT NOT NULL,"
    "starts TEXT NOT NULL,ends TEXT NOT NULL,received INTEGER NOT NULL) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS counter_runs(worker INTEGER NOT NULL,generation TEXT NOT NULL,"
    "manifest TEXT NOT NULL,run TEXT NOT NULL,stream TEXT NOT NULL,resolution INTEGER NOT NULL,"
    "receipt TEXT NOT NULL,last_sequence INTEGER NOT NULL DEFAULT 0,"
    "PRIMARY KEY(worker,generation,manifest,run,stream)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS counter_batches(worker INTEGER NOT NULL,generation TEXT NOT NULL,"
    "manifest TEXT NOT NULL,run TEXT NOT NULL,stream TEXT NOT NULL,sequence INTEGER NOT NULL,"
    "digest TEXT NOT NULL,received INTEGER NOT NULL,"
    "PRIMARY KEY(worker,generation,manifest,run,stream,sequence)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS counter_totals(worker INTEGER NOT NULL,generation TEXT NOT NULL,"
    "manifest TEXT NOT NULL,rule TEXT NOT NULL,count INTEGER NOT NULL CHECK(typeof(count)='integer'),"
    "PRIMARY KEY(worker,generation,manifest,rule)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS strategies(generation TEXT NOT NULL,attempt TEXT NOT NULL,"
    "work TEXT NOT NULL,worker INTEGER NOT NULL,manifest TEXT NOT NULL,strategy TEXT NOT NULL,"
    "body TEXT NOT NULL,digest TEXT NOT NULL,received INTEGER NOT NULL,published INTEGER,"
    "PRIMARY KEY(generation,attempt)) WITHOUT ROWID;"
    "CREATE INDEX IF NOT EXISTS strategy_publications ON strategies(generation,strategy,published);"
    "COMMIT;";

static bool sql(sqlite3 *db, const char *query)
{
    return sqlite3_exec(db, query, NULL, NULL, NULL) == SQLITE_OK;
}

static sqlite3_stmt *statement(sqlite3 *db, const char *query, const char *types, ...)
{
    sqlite3_stmt *q = NULL;
    if(sqlite3_prepare_v2(db, query, -1, &q, NULL) != SQLITE_OK) return NULL;
    va_list args;
    va_start(args, types);
    int status = SQLITE_OK;
    for(int i = 0; types[i] && status == SQLITE_OK; ++i) {
        if(types[i] == 's') status = sqlite3_bind_text(q, i + 1, va_arg(args, const char *), -1, SQLITE_TRANSIENT);
        else if(types[i] == 'n') status = sqlite3_bind_int64(q, i + 1, va_arg(args, int64_t));
        else status = SQLITE_MISUSE;
    }
    va_end(args);
    if(status == SQLITE_OK && sqlite3_bind_parameter_count(q) == (int)strlen(types)) return q;
    sqlite3_finalize(q);
    return NULL;
}

static const char *column(sqlite3_stmt *q, int index)
{
    return (const char *)sqlite3_column_text(q, index);
}

static bool apply(sqlite3_stmt *q)
{
    const bool ok = q && sqlite3_step(q) == SQLITE_DONE;
    sqlite3_finalize(q);
    return ok;
}

static sqlite3 *open_database(const CenterConfig *config, int flags)
{
    char file[PATH_MAX];
    if(!center_path(file, sizeof file, config->state, "center.sqlite3")) return NULL;
    sqlite3 *db = NULL;
    if(sqlite3_open_v2(file, &db, flags | SQLITE_OPEN_NOFOLLOW, NULL) == SQLITE_OK &&
       sqlite3_busy_timeout(db, 5000) == SQLITE_OK) return db;
    sqlite3_close(db);
    return NULL;
}

bool center_store_prepare(const CenterConfig *config)
{
    sqlite3 *db = open_database(config, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    const bool ok = db && sql(db, schema);
    if(db && !ok) fprintf(stderr, "Command center schema: %s\n", sqlite3_errmsg(db));
    sqlite3_close(db);
    return ok;
}

bool center_store_open(CenterStore *store, const CenterConfig *config, bool writable)
{
    store->config = config;
    store->db = open_database(config, writable ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY);
    if(!store->db || (writable && !sql(store->db, "PRAGMA synchronous=FULL"))) {
        center_store_close(store);
        return false;
    }
    return true;
}

void center_store_close(CenterStore *store)
{
    sqlite3_close(store->db);
    store->db = NULL;
}

static bool print_documents(sqlite3_stmt *q)
{
    if(!q) return false;
    bool ok = true;
    int status;
    while((status = sqlite3_step(q)) == SQLITE_ROW) {
        const char *document = column(q, 0);
        if(!document || puts(document) == EOF) {
            ok = false;
            break;
        }
    }
    sqlite3_finalize(q);
    return ok && status == SQLITE_DONE && fflush(stdout) == 0;
}

bool center_store_print(CenterStore *store, const char *view)
{
    const char *generation = store->config->generation;
    if(!strcmp(view, "status"))
        return print_documents(statement(store->db,
            "SELECT body FROM worker_status WHERE generation=? ORDER BY worker", "s", generation));
    if(!strcmp(view, "results"))
        return print_documents(statement(store->db,
            "SELECT r.body FROM strategies AS r WHERE r.generation=? AND r.published IS NOT NULL AND r.attempt=("
            "SELECT s.attempt FROM strategies AS s WHERE s.generation=r.generation AND s.strategy=r.strategy "
            "AND s.published IS NOT NULL ORDER BY s.published,s.attempt LIMIT 1) ORDER BY r.published,r.attempt",
            "s", generation));
    sqlite3_stmt *q = statement(store->db,
        "SELECT worker,rule,count FROM counter_totals WHERE generation=? AND manifest=? ORDER BY worker,rule",
        "ss", generation, store->config->manifest_id);
    if(!q) return false;
    bool ok = true;
    int status;
    while((status = sqlite3_step(q)) == SQLITE_ROW) {
        json_object *row = json_object_new_object();
        if(row) {
            json_object_object_add(row, "worker_id", json_object_new_int(sqlite3_column_int(q, 0)));
            json_object_object_add(row, "rule", json_object_new_string(column(q, 1)));
            json_object_object_add(row, "count", json_object_new_int64(sqlite3_column_int64(q, 2)));
        }
        ok = row && puts(json_object_to_json_string_ext(row, JSON_C_TO_STRING_PLAIN)) != EOF;
        json_object_put(row);
        if(!ok) break;
    }
    sqlite3_finalize(q);
    return ok && status == SQLITE_DONE && fflush(stdout) == 0;
}

static json_object *accepted(bool value)
{
    json_object *reply = json_object_new_object();
    if(reply) json_object_object_add(reply, "accepted", json_object_new_boolean(value));
    return reply;
}

static json_object *failed(unsigned *status, unsigned code, const char *message)
{
    *status = code;
    json_object *reply = json_object_new_object();
    if(reply) json_object_object_add(reply, "message", json_object_new_string(message));
    return reply;
}

static bool digest(json_object *object, char hex[65])
{
    char *document = mgen1_canonical_utf8(object);
    const bool ok = document && mgen_archive_wire_digest(document, strlen(document), hex);
    free(document);
    return ok;
}

static bool parse_time(const char *text, time_t *time)
{
    const size_t size = text ? strlen(text) : 0;
    const bool fractional = size > 20 && size <= 27 && text[19] == '.' && size != 21;
    if((size != 20 && !fractional) || text[size - 1] != 'Z' ||
       (fractional && strspn(text + 20, "0123456789") != size - 21)) return false;
    struct tm tm = {0};
    if(strptime(text, "%Y-%m-%dT%H:%M:%S", &tm) != text + 19) return false;
    char normalized[20];
    *time = timegm(&tm);
    return gmtime_r(time, &tm) && strftime(normalized, sizeof normalized, "%Y-%m-%dT%H:%M:%S", &tm) == 19 &&
        !memcmp(text, normalized, 19);
}

static json_object *save_status(CenterStore *store, unsigned worker, json_object *event, unsigned *status)
{
    const char worker_id[] = {(char)('1' + worker), '\0'};
    const char *generation = center_text(event, "generation");
    const time_t now = time(NULL);
    time_t captured = 0;
    int64_t iteration, evaluated, qualified, queued, threads;
    if(!center_equal(center_text(event, "worker_instance"), worker_id) ||
       !parse_time(center_text(event, "captured_at"), &captured) || captured < now - 60 || captured > now + 10 ||
       !center_count(event, "iteration", &iteration) || !center_count(event, "evaluated", &evaluated) ||
       !center_count(event, "qualified", &qualified) || !center_count(event, "queued", &queued) ||
       !center_count(event, "threads", &threads) || !threads || queued > qualified || qualified > evaluated)
        return failed(status, 422, "Invalid worker status.");
    if(!center_equal(generation, store->config->generation))
        return failed(status, 409, "Worker status is outside the active generation.");
    json_object_object_add(event, "received_at", json_object_new_int64(now));
    const char *body = json_object_to_json_string_ext(event, JSON_C_TO_STRING_PLAIN);
    if(!body || !apply(statement(store->db,
        "INSERT INTO worker_status VALUES(?,?,?,?) ON CONFLICT(worker) DO UPDATE SET generation=excluded.generation,"
        "captured=excluded.captured,body=excluded.body WHERE worker_status.generation<>excluded.generation "
        "OR worker_status.captured<excluded.captured", "nsns", (int64_t)worker + 1, generation,
        (int64_t)captured, body))) return failed(status, 503, "Could not store worker status.");
    return accepted(sqlite3_changes(store->db) == 1);
}

static bool split_time(json_object *split, const char *key, char value[21])
{
    const char *date = center_text(split, key);
    if(!date || strlen(date) != 10) return false;
    snprintf(value, 21, "%sT00:00:00Z", date);
    time_t stamp;
    return parse_time(value, &stamp);
}

static bool history_access(CenterStore *store, unsigned worker, const char *role,
                           const char *from, const char *to, char receipt[65])
{
    const CenterConfig *config = store->config;
    char scope[360];
    const int size = snprintf(scope, sizeof scope, "mvgp-market-access/1:%s:%s:%s:%u:%s:%s:%s",
        config->minutes, config->generation, config->manifest_id, worker + 1, role, from, to);
    return size > 0 && (size_t)size < sizeof scope && mgen_archive_wire_digest(scope, (size_t)size, receipt) &&
        apply(statement(store->db, "INSERT INTO history_access VALUES(?,?,?,?,?,?,?,?) ON CONFLICT DO NOTHING",
        "snsssssn", receipt, (int64_t)worker + 1, config->generation, config->manifest_id, role, from, to, (int64_t)time(NULL)));
}

static json_object *reserve_history(CenterStore *store, unsigned worker, json_object *event, unsigned *status)
{
    const CenterConfig *config = store->config;
    if(!center_equal(center_text(event, "generation"), config->generation) ||
       !center_equal(center_text(event, "manifest_digest"), config->manifest_id))
        return failed(status, 409, "History request is outside the active contract.");
    const char *role = center_text(event, "role");
    const char *from = center_text(event, "from"), *to = center_text(event, "to_exclusive");
    char expected_from[21], expected_to[21], receipt[65];
    if(!center_equal(role, "selection_feedback") ||
       !center_equal(center_text(config->split, "holdout_role"), "adaptive_selection") ||
       !split_time(config->split, "holdout_from", expected_from) ||
       !split_time(config->split, "holdout_to_exclusive", expected_to) ||
       !center_equal(from, expected_from) || !center_equal(to, expected_to))
        return failed(status, 422, "History request does not match the holdout interval.");
    if(!history_access(store, worker, role, from, to, receipt))
        return failed(status, 503, "Could not record holdout access.");
    json_object *reply = accepted(true);
    if(reply) json_object_object_add(reply, "receipt", json_object_new_string(receipt));
    return reply;
}

static bool valid_counters(json_object *counts)
{
    if(json_object_is_type(counts, json_type_array)) return !json_object_array_length(counts);
    if(!json_object_is_type(counts, json_type_object) || json_object_object_length(counts) > 128) return false;
    json_object_object_foreach(counts, rule, value) {
        (void)value;
        const size_t size = strlen(rule);
        int64_t count;
        if(!size || size > 96 || strspn(rule, "abcdefghijklmnopqrstuvwxyz0123456789._-") != size ||
           !center_count(counts, rule, &count) || !count) return false;
    }
    return true;
}

static json_object *counter_receipt(const CenterConfig *config, const char *stream, int64_t sequence, const char *access)
{
    json_object *reply = accepted(true);
    if(reply) {
        json_object_object_add(reply, "generation", json_object_new_string(config->generation));
        json_object_object_add(reply, "stream_id", json_object_new_string(stream));
        json_object_object_add(reply, "sequence", json_object_new_int64(sequence));
        if(access) {
            json_object_object_add(reply, "access_receipt", json_object_new_string(access));
            json_object_object_add(reply, "final_attempts", json_object_new_boolean(false));
        }
    }
    return reply;
}

typedef struct {
    const char *run, *stream, *generation, *manifest;
    int64_t worker, sequence;
} CounterBatch;

static sqlite3_stmt *counter_run(sqlite3 *db, const CounterBatch *batch)
{
    return statement(db, "SELECT resolution,receipt,last_sequence FROM counter_runs WHERE worker=? "
        "AND generation=? AND manifest=? AND run=? AND stream=?", "nssss",
        batch->worker, batch->generation, batch->manifest, batch->run, batch->stream);
}

static json_object *register_training(CenterStore *store, const CounterBatch *batch, json_object *event,
                                     unsigned *status)
{
    const CenterConfig *config = store->config;
    char from[21], to[21], access[65];
    int64_t resolution;
    if(!center_equal(center_text(event, "training_manifest"), config->manifest_id) ||
       !center_count(event, "resolution_seconds", &resolution) || resolution < 1 || resolution > 65535)
        return failed(status, 422, "Invalid counter registration.");
    if(!split_time(config->split, "development_from", from) ||
       !split_time(config->split, "development_to_exclusive", to) ||
       !sql(store->db, "BEGIN IMMEDIATE")) return failed(status, 503, "Training interval unavailable.");
    bool ok = history_access(store, (unsigned)(batch->worker - 1), "training", from, to, access) &&
        apply(statement(store->db, "INSERT INTO counter_runs VALUES(?,?,?,?,?,?,?,0) ON CONFLICT DO NOTHING",
        "nssssns", batch->worker, batch->generation, batch->manifest, batch->run, batch->stream, resolution, access));
    sqlite3_stmt *q = ok ? counter_run(store->db, batch) : NULL;
    const int step = q ? sqlite3_step(q) : SQLITE_ERROR;
    const bool matching = step == SQLITE_ROW && sqlite3_column_int64(q, 0) == resolution &&
        center_equal(column(q, 1), access);
    sqlite3_finalize(q);
    if(matching && sql(store->db, "COMMIT")) return counter_receipt(config, batch->stream, 0, access);
    sql(store->db, "ROLLBACK");
    return failed(status, step == SQLITE_ROW && !matching ? 409 : 503, "Could not register counter stream.");
}

static bool add_totals(CenterStore *store, const CounterBatch *batch, json_object *counts)
{
    if(!json_object_is_type(counts, json_type_object)) return true;
    json_object_object_foreach(counts, rule, value) {
        if(!apply(statement(store->db, "INSERT INTO counter_totals VALUES(?,?,?,?,?) "
            "ON CONFLICT DO UPDATE SET count=count+excluded.count", "nsssn",
            batch->worker, batch->generation, batch->manifest, rule, json_object_get_int64(value)))) return false;
    }
    return true;
}

static json_object *counter_message(CenterStore *store, unsigned worker, json_object *event, unsigned *status)
{
    const CenterConfig *config = store->config;
    CounterBatch batch = {
        .run = center_text(event, "run_id"), .stream = center_text(event, "stream_id"),
        .generation = center_text(event, "generation"), .manifest = center_text(event, "counter_manifest"),
        .worker = (int64_t)worker + 1
    };
    if(!center_equal(batch.generation, config->generation) || !center_equal(batch.manifest, config->manifest_id))
        return failed(status, 409, "Counter stream is outside the active contract.");
    json_object *counts = json_object_object_get(event, "counts");
    if(!center_uuid(batch.run) || !center_uuid(batch.stream) || !center_count(event, "sequence", &batch.sequence) ||
       !valid_counters(counts) || json_object_object_get_ex(event, "final_attempts", NULL))
        return failed(status, 422, "Invalid counter batch.");
    if(!batch.sequence) return register_training(store, &batch, event, status);
    char hash[65];
    if(!digest(event, hash) || !sql(store->db, "BEGIN IMMEDIATE"))
        return failed(status, 503, "Could not start counter transaction.");
    sqlite3_stmt *q = counter_run(store->db, &batch);
    const int step = q ? sqlite3_step(q) : SQLITE_ERROR;
    const int64_t previous = step == SQLITE_ROW ? sqlite3_column_int64(q, 2) : -1;
    sqlite3_finalize(q);
    unsigned code = 503;
    bool ok = false;
    if(step == SQLITE_DONE || (step == SQLITE_ROW && batch.sequence - 1 > previous)) code = 409;
    else if(step == SQLITE_ROW && batch.sequence <= previous) {
        q = statement(store->db, "SELECT digest FROM counter_batches WHERE worker=? AND generation=? "
            "AND manifest=? AND run=? AND stream=? AND sequence=?", "nssssn", batch.worker,
            batch.generation, batch.manifest, batch.run, batch.stream, batch.sequence);
        const int retry = q ? sqlite3_step(q) : SQLITE_ERROR;
        ok = retry == SQLITE_ROW && center_equal(column(q, 0), hash);
        if(retry == SQLITE_DONE || (retry == SQLITE_ROW && !ok)) code = 409;
        sqlite3_finalize(q);
    } else if(step == SQLITE_ROW) {
        ok = apply(statement(store->db, "INSERT INTO counter_batches VALUES(?,?,?,?,?,?,?,?)",
            "nssssnsn", batch.worker, batch.generation, batch.manifest, batch.run, batch.stream,
            batch.sequence, hash, (int64_t)time(NULL))) && add_totals(store, &batch, counts) &&
            apply(statement(store->db, "UPDATE counter_runs SET last_sequence=? WHERE worker=? "
                "AND generation=? AND manifest=? AND run=? AND stream=?", "nnssss", batch.sequence,
                batch.worker, batch.generation, batch.manifest, batch.run, batch.stream));
    }
    if(ok && sql(store->db, "COMMIT")) return counter_receipt(config, batch.stream, batch.sequence, NULL);
    sql(store->db, "ROLLBACK");
    return failed(status, code, code == 409 ? "Counter stream conflict." : "Could not store counter batch.");
}

static bool valid_attempt(const char *value)
{
    const size_t size = value ? strlen(value) : 0;
    return size >= 34 && size <= 53 && value[32] == '.' &&
        strspn(value, "0123456789abcdef") == 32 && strspn(value + 33, "0123456789") == size - 33 &&
        (value[33] != '0' || size == 34);
}

static unsigned char digit(char c)
{
    if(c >= '0' && c <= '9') return (unsigned char)(c - '0');
    if(c >= 'A' && c <= 'F') return (unsigned char)(c - 'A' + 10);
    return (unsigned char)(c - 'a' + 10);
}

static bool executable_identity(json_object *strategy, const char *strategy_sha, const char *evaluation_key)
{
    const char *hex = center_text(strategy, "labp_hex");
    const size_t size = hex ? strlen(hex) : 0;
    const char *context = center_text(strategy, "evaluation_context_id");
    json_object *risk = json_object_object_get(strategy, "risk");
    if(!size || size > 524288 || size % 2 || strspn(hex, "0123456789abcdefABCDEF") != size ||
       !json_object_is_type(risk, json_type_array) || json_object_array_length(risk) != 7 ||
       !mgen_archive_wire_is_hex(context, 64)) return false;
    unsigned char *program = malloc(size / 2);
    if(!program) return false;
    for(size_t i = 0; i < size; i += 2) program[i / 2] = (unsigned char)((digit(hex[i]) << 4) | digit(hex[i+1]));
    unsigned char key[SHA256_DIGEST_LENGTH + 7 * sizeof(uint64_t)];
    const bool hashed = SHA256(program, size/2, key) != NULL;
    free(program);
    if(!hashed) return false;
    for(size_t i = 0; i < 7; i++) {
        json_object *field = json_object_array_get_idx(risk, i);
        if(!json_object_is_type(field, json_type_int) && !json_object_is_type(field, json_type_double)) return false;
        const double number = json_object_get_double(field);
        if(!isfinite(number) || number < 0) return false;
        uint64_t bits = 0;
        _Static_assert(sizeof(double) == sizeof(bits), "LABP risk uses binary64");
        if(number != 0) memcpy(&bits, &number, sizeof(bits));
        for(size_t j = 0; j < sizeof(bits); j++)
            key[SHA256_DIGEST_LENGTH + i*sizeof(bits) + j] = (unsigned char)(bits >> (j*8));
    }
    char hash[65], scope[128];
    if(!mgen_archive_wire_digest(key, sizeof key, hash) || strcmp(hash, strategy_sha)) return false;
    memcpy(scope, context, 64);
    memcpy(scope + 64, strategy_sha, 64);
    return mgen_archive_wire_digest(scope, sizeof scope, hash) && !strcmp(hash, evaluation_key);
}

static bool true_value(json_object *object, const char *name)
{
    json_object *field = json_object_object_get(object, name);
    return json_object_is_type(field, json_type_boolean) && json_object_get_boolean(field);
}

static unsigned record_strategy(CenterStore *store, unsigned worker, json_object *event)
{
    const CenterConfig *config = store->config;
    const char *attempt = center_text(event, "attempt_id"), *work = center_text(event, "work_id");
    const char *strategy_sha = center_text(event, "strategy_sha256"), *evaluation = center_text(event, "evaluation_key");
    const char *generation = center_text(event, "experiment_id"), *manifest = center_text(event, "manifest_digest");
    const char *worker_sha = center_text(event, "worker_binary_sha256");
    const char *revision = center_text(event, "evaluator_revision");
    json_object *strategy = json_object_object_get(event, "strategy");
    if(!center_equal(center_text(event, "engine_id"), "mvgp") ||
       !center_equal(center_text(event, "kind"), "mvgp-strategy/1") ||
       !mvgp_ptl_approved_event(event, center_text(event, "state")) ||
       !true_value(event, "ptl") || !true_value(event, "catalog") ||
       !valid_attempt(attempt) || !mgen_archive_wire_is_hex(work, 64) || !mgen_archive_wire_is_hex(strategy_sha, 64) ||
       !mgen_archive_wire_is_hex(evaluation, 64) || !mgen_archive_wire_is_hex(worker_sha, 64) ||
       (!mgen_archive_wire_is_hex(revision, 40) && !center_equal(revision, "source-archive")) ||
       !mgen_archive_wire_is_hex(center_text(event, "executor_binary_sha256"), 64) ||
       !mgen_archive_wire_is_hex(center_text(event, "execution_family"), 64) ||
       !json_object_is_type(strategy, json_type_object) ||
       !json_object_is_type(json_object_object_get(strategy, "source"), json_type_object)) return 422;
    if(!center_equal(generation, config->generation) || !center_equal(manifest, config->manifest_id)) return 409;
    json_object *market = json_object_object_get(json_object_object_get(config->profile, "rules"), "market");
    if(!center_equal(center_text(event, "symbol"), center_text(market, "symbol")) ||
       !center_equal(center_text(event, "timeframe"), center_text(market, "signal_timeframe")) ||
       !center_equal(center_text(strategy, "evaluation_context_id"), center_text(config->manifest, "evaluation_context_id")) ||
       !center_equal(center_text(strategy, "policy_digest"), center_text(config->profile, "policy_digest")) ||
       !center_equal(center_text(strategy, "rules_sha256"), center_text(config->profile, "rules_sha256")) ||
       !center_equal(center_text(strategy, "dataset_sha256"),
           center_text(json_object_object_get(config->profile, "dataset"), "source_sha256")) ||
       !center_equal(center_text(strategy, "hourly_sha256"), config->signal)) return 409;
    time_t admitted, finished;
    char key[280], checked[65], hash[65];
    const int size = snprintf(key, sizeof key, "mgen-final-work/1:mvgp:%s:%s:%s:%s",
        generation, manifest, evaluation, worker_sha);
    if(!parse_time(center_text(event, "admitted_at"), &admitted) ||
       !parse_time(center_text(event, "finished_at"), &finished) || finished < admitted ||
       !executable_identity(strategy, strategy_sha, evaluation) ||
       size <= 0 || (size_t)size >= sizeof key || !mgen_archive_wire_digest(key, (size_t)size, checked) ||
       strcmp(checked, work)) return 422;
    const char *body = json_object_to_json_string_ext(event, JSON_C_TO_STRING_PLAIN);
    if(!body || !digest(event, hash) || !apply(statement(store->db,
        "INSERT INTO strategies VALUES(?,?,?,?,?,?,?,?,?,NULL) ON CONFLICT DO NOTHING", "sssnssssn",
        generation, attempt, work, (int64_t)worker + 1, manifest, strategy_sha, body, hash, (int64_t)time(NULL)))) return 503;
    if(sqlite3_changes(store->db) == 1) return 200;
    sqlite3_stmt *q = statement(store->db, "SELECT worker,digest FROM strategies WHERE generation=? AND attempt=?",
        "ss", generation, attempt);
    const int step = q ? sqlite3_step(q) : SQLITE_ERROR;
    const bool same = step == SQLITE_ROW && sqlite3_column_int(q, 0) == (int)worker + 1 && center_equal(column(q, 1), hash);
    sqlite3_finalize(q);
    return step != SQLITE_ROW ? 503 : same ? 200 : 409;
}

static json_object *record_ingest(CenterStore *store, unsigned worker, bool compressed, json_object *event, unsigned *status)
{
    if(center_equal(center_text(event, "schema"), "mgen-execution-batch/1")) {
        json_object *events = json_object_object_get(event, "events");
        const size_t count = json_object_is_type(events, json_type_array) ? json_object_array_length(events) : 0;
        if(!count || count > 16) return failed(status, 422, "An execution batch requires one through sixteen events.");
        json_object *reply = json_object_new_object(), *receipts = json_object_new_array_ext((int)count);
        if(!reply || !receipts) {
            json_object_put(reply);
            json_object_put(receipts);
            return NULL;
        }
        json_object_object_add(reply, "schema", json_object_new_string("mgen-execution-batch-receipt/1"));
        json_object_object_add(reply, "receipts", receipts);
        for(size_t i = 0; i < count; ++i) {
            json_object *item = json_object_array_get_idx(events, i), *row = json_object_new_object();
            if(!row) {
                json_object_put(reply);
                return NULL;
            }
            const unsigned code = record_strategy(store, worker, item);
            const char *attempt = center_text(item, "attempt_id"), *state = center_text(item, "state");
            json_object_object_add(row, "attempt_id", attempt && valid_attempt(attempt) ? json_object_new_string(attempt) : NULL);
            json_object_object_add(row, "state", state && strlen(state) <= 16 ? json_object_new_string(state) : NULL);
            json_object_object_add(row, "status", json_object_new_string(code == 200 ? "accepted" : code >= 500 ? "retry" : "invalid"));
            json_object_object_add(row, "code", json_object_new_int((int)code));
            json_object_array_add(receipts, row);
        }
        return reply;
    }
    if(compressed) return failed(status, 422, "A compressed archive request must contain an execution batch.");
    const unsigned code = record_strategy(store, worker, event);
    if(code != 200) return failed(status, code, "Could not accept retained strategy.");
    json_object *reply = accepted(true);
    if(reply) {
        json_object_object_add(reply, "batch_archive", json_object_new_boolean(true));
        json_object_object_add(reply, "batch_archive_gzip", json_object_new_boolean(true));
        json_object_object_add(reply, "attempt_id", json_object_new_string(center_text(event, "attempt_id")));
    }
    return reply;
}

static json_object *publish_strategy(CenterStore *store, unsigned worker, json_object *event, unsigned *status)
{
    const char *generation = center_text(event, "generation"), *attempt = center_text(event, "attempt_id");
    const char *work = center_text(event, "work_id");
    if(!center_equal(center_text(event, "kind"), "mvgp-publication/1") || json_object_object_length(event) != 4 ||
       !valid_attempt(attempt) || !mgen_archive_wire_is_hex(work, 64))
        return failed(status, 422, "Invalid strategy publication identity.");
    if(!center_equal(generation, store->config->generation))
        return failed(status, 422, "Strategy publication is outside the active generation.");
    if(!apply(statement(store->db, "UPDATE strategies SET published=coalesce(published,?) "
        "WHERE generation=? AND attempt=? AND work=? AND worker=?", "nsssn",
        (int64_t)time(NULL), generation, attempt, work, (int64_t)worker + 1)) || !sqlite3_changes(store->db))
        return failed(status, 503, "Retained strategy is not available for publication yet.");
    return accepted(true);
}

json_object *center_store_request(CenterStore *store, unsigned worker, unsigned operation,
    bool compressed, json_object *event, unsigned *status)
{
    if(operation == MGEN_ARCHIVE_OP_INGEST) return record_ingest(store, worker, compressed, event, status);
    if(operation == MGEN_RPC_OP_STATUS) return save_status(store, worker, event, status);
    if(compressed) return failed(status, 422, "This operation requires an uncompressed JSON request.");
    switch(operation) {
    case MGEN_RPC_OP_CONTRACT: return json_object_get(store->config->bundle);
    case MGEN_ARCHIVE_OP_HISTORY_EXPOSURE: return reserve_history(store, worker, event, status);
    case MGEN_RPC_OP_COUNTERS: return counter_message(store, worker, event, status);
    case MGEN_RPC_OP_PUBLICATION: return publish_strategy(store, worker, event, status);
    default: return failed(status, 404, "Unknown command center operation.");
    }
}
