#define _POSIX_C_SOURCE 200809L
#include "mgen-rule-counters.h"
#include "mgen-rpc-client.h"
#include "mvgp-worker-config.h"
#include "mgen-rpc-ops.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>

enum {
    CALENDAR_YEARS = 10000,
    LOCAL_YEAR_BASE = MGEN_RULE_COUNT,
    LOCAL_TRADE_BASE = LOCAL_YEAR_BASE + CALENDAR_YEARS,
    FINAL_YEAR_BASE = LOCAL_TRADE_BASE + CALENDAR_YEARS,
    FINAL_TRADE_BASE = FINAL_YEAR_BASE + CALENDAR_YEARS,
    RULE_SLOTS = FINAL_TRADE_BASE + CALENDAR_YEARS,
    OUTCOME_BASE = RULE_SLOTS,
    PASS_BASE = 2 * RULE_SLOTS,
    SHADOW_BASE = 3 * RULE_SLOTS,
    SHADOW_OUTCOMES = 3,
    SLOT_COUNT = SHADOW_BASE + RULE_SLOTS * SHADOW_OUTCOMES,
    BATCH_KEYS = 128,
    BATCH_FINALS = 128,
    FINAL_QUEUE = 8192,
    FINAL_PASSES = 64,
    FLUSH_SECONDS = 60,
    RETRY_MAX_SECONDS = 60,
    REQUEST_MS = 3000,
    STOP_MS = 4500,
    REPLY_LIMIT = 2047
};

_Static_assert(RULE_SLOTS <= UINT16_MAX, "Counter rule identifiers must fit in the observation.");

#define MGEN_REASON(key, legacy, label)
#define MGEN_GATE(id, key, label, decision)
#define MGEN_COUNTER(id, key, label, detail, stage)
#define MGEN_ANNUAL(name, key, policy, label, detail) static const char annual_##name[] = key ".";
#include "mgen-counter-catalog.inc"
#undef MGEN_COUNTER
#undef MGEN_ANNUAL

static const char *const names[MGEN_RULE_COUNT] = {
#define MGEN_COUNTER(id, key, label, detail, stage) [id] = key,
#define MGEN_ANNUAL(name, key, policy, label, detail)
#include "mgen-counter-catalog.inc"
#undef MGEN_COUNTER
#undef MGEN_REASON
#undef MGEN_GATE
#undef MGEN_ANNUAL
};

static const char *const shadow_outcomes[SHADOW_OUTCOMES] = {"passed", "blocked", "inconclusive"};

typedef struct {
    char attempt[54];
    char work[65];
    uint16_t terminal;
    uint16_t passed[FINAL_PASSES];
    unsigned pass_count;
} FinalObservation;

typedef struct {
    unsigned slot[BATCH_KEYS];
    uint64_t delta[BATCH_KEYS];
    unsigned size;
    FinalObservation finals[BATCH_FINALS];
    unsigned final_count;
} Batch;

static atomic_uint_fast64_t deltas[SLOT_COUNT];
static atomic_bool enabled;
static atomic_bool final_attempts_supported;
static atomic_int_fast64_t stop_deadline;
static pthread_mutex_t lifecycle = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static pthread_t publisher;
static bool started;
static MgenRpcPeer connection = {.fd = -1};
static uint8_t engine_number;
static char signing_key[2048];
static char stream_id[37];
static char generation_id[37];
static char run_id[37];
static char manifest_id[65];
static FinalObservation pending_finals[FINAL_QUEUE];
static unsigned final_head, final_count;

static void count_slot(unsigned slot)
{
    if (atomic_load_explicit(&enabled, memory_order_relaxed))
        atomic_fetch_add_explicit(&deltas[slot], 1, memory_order_relaxed);
}

void mgen_rule_count(MgenRuleId rule)
{
    if ((unsigned)rule < MGEN_RULE_COUNT) count_slot(OUTCOME_BASE + rule);
}

void mgen_rule_count_generated(uint64_t count)
{
    if (count && atomic_load_explicit(&enabled, memory_order_relaxed))
        atomic_fetch_add_explicit(&deltas[OUTCOME_BASE + MGEN_RULE_GENERATED], count, memory_order_relaxed);
}

void mgen_rule_count_year(unsigned year)
{
    count_slot(OUTCOME_BASE + (year && year < CALENDAR_YEARS ? LOCAL_YEAR_BASE + year : MGEN_RULE_LOCAL_ANNUAL_PROFIT));
}

void mgen_rule_count_trade_year(unsigned year)
{
    if (year && year < CALENDAR_YEARS) count_slot(OUTCOME_BASE + LOCAL_TRADE_BASE + year);
}

void mgen_rule_pass_year(unsigned year)
{
    if (year && year < CALENDAR_YEARS) count_slot(PASS_BASE + LOCAL_YEAR_BASE + year);
}

void mgen_rule_pass_trade_year(unsigned year)
{
    if (year && year < CALENDAR_YEARS) count_slot(PASS_BASE + LOCAL_TRADE_BASE + year);
}

void mgen_rule_pass_drawdown(void)
{
    count_slot(PASS_BASE + MGEN_RULE_LOCAL_MAX_DRAWDOWN);
}

void mgen_rule_count_local_passed(void)
{
    count_slot(OUTCOME_BASE + MGEN_RULE_LOCAL_PASSED);
}

static unsigned annual_rule(const char *text, bool final)
{
    const size_t length = strlen(text);
    bool profit = length == sizeof annual_profit - 1 + 4 && !memcmp(text, annual_profit, sizeof annual_profit - 1);
    bool trades = length == sizeof annual_trades - 1 + 4 && !memcmp(text, annual_trades, sizeof annual_trades - 1);
    if (profit || trades) {
        unsigned year = 0;
        for (size_t i = length - 4; i < length; i++) {
            if (text[i] < '0' || text[i] > '9') return RULE_SLOTS;
            year = year * 10 + (unsigned)(text[i] - '0');
        }
        if (year) return (final ? (profit ? FINAL_YEAR_BASE : FINAL_TRADE_BASE) :
                                  (profit ? LOCAL_YEAR_BASE : LOCAL_TRADE_BASE)) + year;
    }
    return RULE_SLOTS;
}

void mgen_rule_count_shadow(const char *rule, const char *status)
{
    if (!rule || !status || !atomic_load_explicit(&enabled, memory_order_relaxed)) return;
    unsigned outcome = 0;
    while (outcome < SHADOW_OUTCOMES && strcmp(status, shadow_outcomes[outcome])) outcome++;
    if (outcome == SHADOW_OUTCOMES) return;
    unsigned slot = RULE_SLOTS;
    if (!strncmp(rule, "local.", 6)) slot = annual_rule(rule + 6, false);
    else if (!strncmp(rule, "final.", 6)) slot = annual_rule(rule + 6, true);
    if (slot == RULE_SLOTS) {
        for (unsigned i = 0; i < MGEN_RULE_COUNT; ++i) {
            if (!names[i] || strcmp(rule, names[i])) continue;
            slot = i;
            break;
        }
    }
    if (slot != RULE_SLOTS) count_slot(SHADOW_BASE + slot * SHADOW_OUTCOMES + outcome);
}

static unsigned final_rule(json_object *reason)
{
    if (!json_object_is_type(reason, json_type_string)) return MGEN_RULE_FINAL_REJECTED_UNCLASSIFIED;
    const char *text = json_object_get_string(reason);
    const size_t length = json_object_get_string_len(reason);
    if (strlen(text) != length) return MGEN_RULE_FINAL_REJECTED_UNCLASSIFIED;
    const unsigned annual = annual_rule(text, true);
    if (annual != RULE_SLOTS) return annual;
    for (unsigned i = MGEN_RULE_FINAL_FULL_HISTORY_MAX_DRAWDOWN; i < MGEN_RULE_COUNT; i++) {
        if (!names[i] || strncmp(names[i], "final.", sizeof("final.") - 1)) continue;
        const char *code = names[i] + sizeof("final.") - 1;
        if (strlen(code) == length && !memcmp(text, code, length)) return i;
    }
    return MGEN_RULE_FINAL_REJECTED_UNCLASSIFIED;
}

static bool enqueue_final(json_object *report, unsigned terminal, json_object *passes)
{
    if (!atomic_load_explicit(&final_attempts_supported, memory_order_relaxed)) return false;
    json_object *work = json_object_object_get(report, "work");
    json_object *attempt = json_object_object_get(work, "attempt_id");
    json_object *id = json_object_object_get(work, "work_id");
    if (!json_object_is_type(attempt, json_type_string) || !json_object_is_type(id, json_type_string)) return false;
    const char *attempt_id = json_object_get_string(attempt), *work_id = json_object_get_string(id);
    size_t length = json_object_get_string_len(attempt);
    if (length < 34 || length >= sizeof ((FinalObservation *)0)->attempt ||
        strspn(attempt_id, "0123456789abcdef") != 32 || attempt_id[32] != '.' ||
        strspn(attempt_id + 33, "0123456789") != length - 33 ||
        (length > 34 && attempt_id[33] == '0') ||
        json_object_get_string_len(id) != 64 || strspn(work_id, "0123456789abcdef") != 64) return false;

    FinalObservation observation = {.terminal = terminal};
    memcpy(observation.attempt, attempt_id, length + 1);
    memcpy(observation.work, work_id, sizeof observation.work);
    if (json_object_is_type(passes, json_type_array)) {
        size_t count = json_object_array_length(passes);
        if (count > FINAL_PASSES) return false;
        for (size_t i = 0; i < count; ++i) {
            unsigned rule = final_rule(json_object_array_get_idx(passes, i));
            if (rule == MGEN_RULE_FINAL_REJECTED_UNCLASSIFIED || rule == terminal) continue;
            unsigned prior = 0;
            while (prior < observation.pass_count && observation.passed[prior] != rule) ++prior;
            if (prior == observation.pass_count) observation.passed[observation.pass_count++] = rule;
        }
    }

    pthread_mutex_lock(&wait_lock);
    bool retained = atomic_load_explicit(&enabled, memory_order_relaxed) && final_count < FINAL_QUEUE;
    if (retained) {
        pending_finals[(final_head + final_count) % FINAL_QUEUE] = observation;
        if (++final_count == BATCH_FINALS) pthread_cond_signal(&wake);
    }
    pthread_mutex_unlock(&wait_lock);
    return retained;
}

void mgen_rule_count_final(json_object *report)
{
    if (!atomic_load_explicit(&enabled, memory_order_relaxed)) return;
    json_object *status = json_object_object_get(report, "status");
    if (!json_object_is_type(status, json_type_string)) return;
    const char *text = json_object_get_string(status);
    const int length = json_object_get_string_len(status);
    unsigned slot;
    if (length == 9 && !memcmp(text, "validated", 9)) slot = MGEN_RULE_FINAL_PASSED;
    else if (length == 12 && !memcmp(text, "inconclusive", 12)) slot = MGEN_RULE_FINAL_INCONCLUSIVE;
    else if (length == 8 && !memcmp(text, "rejected", 8))
        slot = final_rule(json_object_object_get(report, "rejection_rule"));
    else return;
    json_object *shadow = json_object_object_get(report, "shadow_drawdown");
    if (json_object_is_type(shadow, json_type_object)) {
        json_object_object_foreach(shadow, rule, observation) {
            if (json_object_is_type(observation, json_type_string))
                mgen_rule_count_shadow(rule, json_object_get_string(observation));
        }
    }
    json_object *passes = json_object_object_get(report, "rule_passes");
    if (enqueue_final(report, slot, passes)) return;
    if (json_object_is_type(passes, json_type_array)) {
        size_t n = json_object_array_length(passes);
        for (size_t i = 0; i < n; ++i) {
            unsigned passed = final_rule(json_object_array_get_idx(passes, i));
            if (passed != MGEN_RULE_FINAL_REJECTED_UNCLASSIFIED && passed != slot) count_slot(PASS_BASE + passed);
        }
    }
    count_slot(OUTCOME_BASE + slot);
}

static void collect(Batch *batch, unsigned *cursor)
{
    uint64_t checked[2] = {0, 0};
    batch->size = 0;
    for (unsigned visited = 0; visited < SLOT_COUNT && batch->size < BATCH_KEYS - 2; visited++) {
        unsigned slot = *cursor;
        *cursor = (slot + 1) % SLOT_COUNT;
        if (!atomic_load_explicit(&deltas[slot], memory_order_relaxed)) continue;
        uint64_t n = atomic_exchange_explicit(&deltas[slot], 0, memory_order_relaxed);
        if (!n) continue;
        if (slot < PASS_BASE) {
            unsigned rule = slot % RULE_SLOTS;
            if (rule >= FINAL_YEAR_BASE || (rule < MGEN_RULE_COUNT && !strncmp(names[rule], "final.", 6)))
                checked[slot / RULE_SLOTS] += n;
        }
        batch->slot[batch->size] = slot;
        batch->delta[batch->size++] = n;
    }
    for (unsigned i = 0; i < 2; i++) {
        if (!checked[i]) continue;
        batch->slot[batch->size] = i * RULE_SLOTS + MGEN_RULE_FINAL_CHECKED;
        batch->delta[batch->size++] = checked[i];
    }
    pthread_mutex_lock(&wait_lock);
    batch->final_count = final_count < BATCH_FINALS ? final_count : BATCH_FINALS;
    for (unsigned i = 0; i < batch->final_count; ++i)
        batch->finals[i] = pending_finals[(final_head + i) % FINAL_QUEUE];
    final_head = (final_head + batch->final_count) % FINAL_QUEUE;
    final_count -= batch->final_count;
    pthread_mutex_unlock(&wait_lock);
}

static const char *rule_name(unsigned slot, char annual[32])
{
    if (slot < MGEN_RULE_COUNT) return names[slot];
    bool final = slot >= FINAL_YEAR_BASE;
    unsigned offset = slot - (final ? FINAL_YEAR_BASE : LOCAL_YEAR_BASE);
    bool trades = offset >= CALENDAR_YEARS;
    snprintf(annual, 32, "%s.%s%04u", final ? "final" : "local",
             trades ? annual_trades : annual_profit, offset % CALENDAR_YEARS);
    return annual;
}

static bool append_value(json_object *array, json_object *value)
{
    if (value && json_object_array_add(array, value) == 0) return true;
    json_object_put(value);
    return false;
}

static json_object *final_json(const FinalObservation *observation)
{
    json_object *row = json_object_new_array_ext(4);
    char annual[32];
    if (!row || !append_value(row, json_object_new_string(observation->attempt)) ||
        !append_value(row, json_object_new_string(observation->work)) ||
        !append_value(row, json_object_new_string(rule_name(observation->terminal, annual)))) {
        json_object_put(row);
        return NULL;
    }
    json_object *passes = json_object_new_array_ext((int)observation->pass_count);
    if (!append_value(row, passes)) {
        json_object_put(row);
        return NULL;
    }
    for (unsigned i = 0; i < observation->pass_count; ++i) {
        if (!append_value(passes, json_object_new_string(rule_name(observation->passed[i], annual)))) {
            json_object_put(row);
            return NULL;
        }
    }
    return row;
}

static json_object *batch_json(const Batch *batch, uint64_t sequence)
{
    json_object *counts = json_object_new_object();
    json_object *body = json_object_new_object();
    if (!counts || !body) goto fail;
    for (unsigned i = 0; i < batch->size; i++) {
        unsigned slot = batch->slot[i];
        char annual[32], field[96];
        const char *name;
        if (slot >= SHADOW_BASE) {
            unsigned shadow = slot - SHADOW_BASE;
            snprintf(field, sizeof field, "shadow.%s.%s", shadow_outcomes[shadow % SHADOW_OUTCOMES],
                     rule_name(shadow / SHADOW_OUTCOMES, annual));
            name = field;
        } else {
            unsigned rule = slot % RULE_SLOTS;
            name = rule_name(rule, annual);
            if (slot >= OUTCOME_BASE) {
                bool total = rule == MGEN_RULE_FINAL_CHECKED || rule == MGEN_RULE_FINAL_PASSED ||
                             rule == MGEN_RULE_FINAL_INCONCLUSIVE || rule == MGEN_RULE_LOCAL_PASSED ||
                             rule == MGEN_RULE_LOCAL_DUPLICATE || rule == MGEN_RULE_FINAL_ADMITTED || rule == MGEN_RULE_GENERATED;
                const char *prefix = slot >= PASS_BASE ? "funnel.passed." : total ? "funnel." : "funnel.blocked.";
                snprintf(field, sizeof field, "%s%s", prefix, name);
                name = field;
            }
        }
        json_object *value = json_object_new_uint64(batch->delta[i]);
        if (!value || json_object_object_add(counts, name, value) != 0) {
            json_object_put(value);
            goto fail;
        }
    }
    json_object *run = json_object_new_string(run_id);
    if (!run || json_object_object_add(body, "run_id", run) != 0) {
        json_object_put(run);
        goto fail;
    }
    json_object *manifest = json_object_new_string(manifest_id);
    if (!manifest || json_object_object_add(body, "counter_manifest", manifest) != 0) {
        json_object_put(manifest);
        goto fail;
    }
    json_object *generation = json_object_new_string(generation_id);
    if (!generation || json_object_object_add(body, "generation", generation) != 0) {
        json_object_put(generation);
        goto fail;
    }
    json_object *stream = json_object_new_string(stream_id);
    if (!stream || json_object_object_add(body, "stream_id", stream) != 0) {
        json_object_put(stream);
        goto fail;
    }
    json_object *number = json_object_new_uint64(sequence);
    if (!number || json_object_object_add(body, "sequence", number) != 0) {
        json_object_put(number);
        goto fail;
    }
    if (batch->final_count) {
        json_object *finals = json_object_new_array_ext((int)batch->final_count);
        if (!finals || json_object_object_add(body, "final_attempts", finals) != 0) {
            json_object_put(finals);
            goto fail;
        }
        for (unsigned i = 0; i < batch->final_count; ++i)
            if (!append_value(finals, final_json(&batch->finals[i]))) goto fail;
    }
    if (json_object_object_add(body, "counts", counts) == 0) return body;
fail:
    json_object_put(counts);
    json_object_put(body);
    return NULL;
}

static bool acknowledged(const char *receipt, size_t size, uint64_t sequence)
{
    json_tokener *parser = json_tokener_new();
    if (!parser) return false;
    json_tokener_set_flags(parser, JSON_TOKENER_STRICT);
    json_object *ack = json_tokener_parse_ex(parser, receipt, (int)size);
    json_object *accepted = json_object_object_get(ack, "accepted");
    json_object *generation = json_object_object_get(ack, "generation");
    json_object *stream = json_object_object_get(ack, "stream_id");
    json_object *number = json_object_object_get(ack, "sequence");
    json_object *access = json_object_object_get(ack, "access_receipt");
    json_object *capability = json_object_object_get(ack, "final_attempts");
    bool ok = json_tokener_get_error(parser) == json_tokener_success && json_tokener_get_parse_end(parser) == size &&
        json_object_is_type(accepted, json_type_boolean) && json_object_get_boolean(accepted) &&
        json_object_is_type(generation, json_type_string) && json_object_get_string_len(generation) == 36 &&
        !memcmp(json_object_get_string(generation), generation_id, 36) &&
        json_object_is_type(stream, json_type_string) && json_object_get_string_len(stream) == 36 &&
        !memcmp(json_object_get_string(stream), stream_id, 36) &&
        json_object_is_type(number, json_type_int) && json_object_get_uint64(number) == sequence &&
        (sequence || (json_object_is_type(access, json_type_string) && json_object_get_string_len(access) == 64 &&
                      strspn(json_object_get_string(access), "0123456789abcdef") == 64));
    if (!sequence && ok) atomic_store(&final_attempts_supported,
        json_object_is_type(capability, json_type_boolean) && json_object_get_boolean(capability));
    json_object_put(ack);
    json_tokener_free(parser);
    return ok;
}

static bool send_batch(json_object *body, uint64_t sequence, long timeout)
{
    size_t size = 0, reply_size = 0;
    const char *text = json_object_to_json_string_length(body, JSON_C_TO_STRING_PLAIN, &size);
    unsigned status = 0;
    char *receipt = text ? mgen_rpc_call(&connection, MGEN_RPC_OP_COUNTERS, engine_number, 0, signing_key,
                                         text, size, REPLY_LIMIT, (int)timeout, NULL, &reply_size, &status) : NULL;
    bool ok = receipt && status >= 200 && status < 300 && acknowledged(receipt, reply_size, sequence);
    free(receipt);
    return ok;
}

static int64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void wait_interval(unsigned seconds, bool assembling)
{
    struct timespec next;
    clock_gettime(CLOCK_REALTIME, &next);
    next.tv_sec += seconds;
    pthread_mutex_lock(&wait_lock);
    while (!atomic_load(&stop_deadline) && (!assembling || final_count < BATCH_FINALS) &&
           !pthread_cond_timedwait(&wake, &wait_lock, &next)) {}
    pthread_mutex_unlock(&wait_lock);
}

static void *publish(void *unused)
{
    (void)unused;
    Batch batch = {0};
    unsigned cursor = 0, seconds = FLUSH_SECONDS;
    uint64_t sequence = 1;
    json_object *body = NULL;
    for (;;) {
        if (seconds) wait_interval(seconds, !body && !batch.size && !batch.final_count);
        int64_t deadline = atomic_load(&stop_deadline);
        long timeout = REQUEST_MS;
        if (deadline) {
            int64_t remaining = deadline - now_ms();
            if (remaining <= 0) break;
            if (remaining < timeout) timeout = (long)remaining;
        }
        if (!body) {
            if (!batch.size && !batch.final_count) collect(&batch, &cursor);
            if (!batch.size && !batch.final_count && deadline) break;
            body = batch_json(&batch, sequence);
        }
        if (!body || !send_batch(body, sequence, timeout)) {
            if (deadline) break;
            seconds = RETRY_MAX_SECONDS;
            continue;
        }
        seconds = batch.size >= BATCH_KEYS - 2 || batch.final_count == BATCH_FINALS ? 0 : FLUSH_SECONDS;
        batch.size = batch.final_count = 0;
        json_object_put(body);
        body = NULL;
        sequence++;
    }
    json_object_put(body);
    return NULL;
}

static bool valid_generation(const char *generation)
{
    if (!generation || strlen(generation) != 36) return false;
    for (size_t i = 0; i < 36; i++) {
        char c = generation[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!strchr("0123456789abcdefABCDEF", c)) return false;
    }
    return true;
}

static bool make_stream_id(void)
{
    unsigned char bytes[16];
    size_t used = 0;
    while (used < sizeof bytes) {
        ssize_t n = getrandom(bytes + used, sizeof bytes - used, GRND_NONBLOCK);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        used += (size_t)n;
    }
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    static const char hex[] = "0123456789abcdef";
    size_t at = 0;
    for (unsigned i = 0; i < sizeof bytes; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) stream_id[at++] = '-';
        stream_id[at++] = hex[bytes[i] >> 4];
        stream_id[at++] = hex[bytes[i] & 15];
    }
    stream_id[at] = '\0';
    return true;
}

static bool configure(const char *engine, const char *token)
{
    const int slot = mgen_engine_slot(engine);
    if (slot < 0 ||
        !token || !*token || strlen(token) >= sizeof signing_key || strpbrk(token, "\r\n") ||
        !mgen_rpc_peer_init(&connection, mvgp_worker_config.center_host, mvgp_worker_config.center_port)) return false;
    engine_number = (uint8_t)mgen_engine_wire((unsigned)slot);
    memcpy(signing_key, token, strlen(token) + 1);
    return true;
}

static void close_connection(void)
{
    mgen_rpc_peer_close(&connection);
    OPENSSL_cleanse(signing_key, sizeof signing_key);
}

bool mgen_rule_counters_start(const char *engine, const char *token, const char *generation, const char *manifest)
{
    pthread_mutex_lock(&lifecycle);
    if (!started && valid_generation(generation) && manifest && strlen(manifest) == 64 && make_stream_id() && configure(engine, token)) {
        memcpy(generation_id, generation, sizeof generation_id);
        memcpy(manifest_id, manifest, sizeof manifest_id);
        memcpy(run_id, stream_id, sizeof run_id);
        for (unsigned i = 0; i < SLOT_COUNT; i++) atomic_store_explicit(&deltas[i], 0, memory_order_relaxed);
        pthread_mutex_lock(&wait_lock);
        final_head = final_count = 0;
        pthread_mutex_unlock(&wait_lock);
        atomic_store(&final_attempts_supported, false);
        atomic_store(&stop_deadline, 0);
        json_object *access = batch_json(&(Batch){0}, 0);
        if (access) {
            json_object_object_add(access, "training_manifest", json_object_new_string(manifest));
            json_object_object_add(access, "resolution_seconds", json_object_new_int(FLUSH_SECONDS));
            started = send_batch(access, 0, REQUEST_MS * 5) && pthread_create(&publisher, NULL, publish, NULL) == 0;
            json_object_put(access);
        }
        atomic_store(&enabled, started);
    }
    if (!started) close_connection();
    bool ready = started && generation && manifest && !strcmp(generation_id, generation) && !strcmp(manifest_id, manifest);
    pthread_mutex_unlock(&lifecycle);
    return ready;
}

void mgen_rule_counters_stop(void)
{
    pthread_mutex_lock(&lifecycle);
    if (started) {
        atomic_store(&enabled, false);
        pthread_mutex_lock(&wait_lock);
        atomic_store(&stop_deadline, now_ms() + STOP_MS);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&wait_lock);
        pthread_join(publisher, NULL);
        close_connection();
        started = false;
    }
    pthread_mutex_unlock(&lifecycle);
}
