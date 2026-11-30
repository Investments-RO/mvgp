#define _GNU_SOURCE
#include "market-archive.h"
#include "mgen-final-client.h"
#include "mgen1-json.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { DAY = 86400, RULES_LIMIT = 65536 };
static const char method[] = "mvgp.model-guided-variation";
static const char contract_file[] = "contract.json";

typedef struct { const char *name, *value; } Text;

static json_object *field(json_object *object, const char *name, enum json_type type)
{
    json_object *value = NULL;
    return json_object_is_type(object, json_type_object) && json_object_object_get_ex(object, name, &value) &&
        json_object_is_type(value, type) ? value : NULL;
}

static const char *string(json_object *object, const char *name)
{
    json_object *value = field(object, name, json_type_string);
    const char *text = value ? json_object_get_string(value) : NULL;
    return text && strlen(text) == (size_t)json_object_get_string_len(value) ? text : NULL;
}

static bool equals(json_object *object, const char *name, const char *expected)
{
    const char *text = string(object, name);
    return text && !strcmp(text, expected);
}

static bool integer(json_object *object, const char *name, int64_t *number)
{
    json_object *value = field(object, name, json_type_int);
    if(!value) return false;
    *number = json_object_get_int64(value);
    return true;
}

static bool add(json_object *object, const char *name, json_object *value)
{
    if(object && value && json_object_object_add(object, name, value) == 0) return true;
    json_object_put(value);
    return false;
}

static bool texts(json_object *object, const Text *fields)
{
    if(!object) return false;
    for(; fields->name; ++fields) {
        if(!fields->value || !add(object, fields->name, json_object_new_string(fields->value))) return false;
    }
    return true;
}

static json_object *text_object(const Text *fields)
{
    json_object *object = json_object_new_object();
    if(texts(object, fields)) return object;
    json_object_put(object);
    return NULL;
}

static bool add_uint(json_object *object, const char *name, uint64_t number)
{
    return add(object, name, json_object_new_uint64(number));
}

static bool add_ref(json_object *object, const char *name, json_object *value)
{
    return add(object, name, json_object_get(value));
}

static bool canonical_digest(json_object *value, char hash[65])
{
    char *bytes = mgen1_canonical_utf8(value);
    bool valid = bytes && mgen1_sha256(bytes, strlen(bytes), hash);
    free(bytes);
    return valid;
}

static bool manifest_digest(json_object *value, char hash[65])
{
    char *canonical = mgen1_canonical_utf8(value);
    if(!canonical) return false;
    json_object *sorted = mgen1_parse_json_object(canonical, strlen(canonical), 32);
    free(canonical);
    if(!sorted) return false;
    size_t length;
    const char *json = json_object_to_json_string_length(sorted, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE,
                                                        &length);
    bool valid = json && mgen1_sha256(json, length, hash);
    json_object_put(sorted);
    return valid;
}

static json_object *read_policy(const char *path)
{
    FILE *file = fopen(path, "rb");
    if(!file) { perror(path); return NULL; }
    char *input = NULL;
    size_t capacity = 0;
    ssize_t length = getdelim(&input, &capacity, '\0', file);
    json_object *policy = length > 0 && !ferror(file) ? mgen1_parse_json_object(input, (size_t)length, 64) : NULL;
    fclose(file);
    free(input);
    if(!policy) fprintf(stderr, "%s: expected a JSON policy object.\n", path);
    return policy;
}

static bool create_uuid(char output[37])
{
    unsigned char bytes[16];
    if(RAND_bytes(bytes, sizeof bytes) != 1) return false;
    bytes[6] = (bytes[6] & 15) | 64;
    bytes[8] = (bytes[8] & 63) | 128;
    size_t pos = 0;
    const char hex[] = "0123456789abcdef";
    for(size_t i = 0; i < sizeof bytes; ++i) {
        if(i == 4 || i == 6 || i == 8 || i == 10) output[pos++] = '-';
        output[pos++] = hex[bytes[i] >> 4];
        output[pos++] = hex[bytes[i] & 15];
    }
    output[pos] = '\0';
    return true;
}

static bool verify_periods(json_object *rules, int first, int holdout)
{
    json_object *periods = field(rules, "periods", json_type_array);
    int count = holdout - first + 1;
    if(!periods || count < 2 || count > GP_HISTORICAL_YEARS + 1 ||
       json_object_array_length(periods) != (size_t)count) return false;
    uint32_t years = 0;
    for(int i = 0; i < count; ++i) {
        int64_t year;
        if(!integer(json_object_array_get_idx(periods, (size_t)i), "year", &year) || year < first || year > holdout)
            return false;
        uint32_t bit = UINT32_C(1) << (year - first);
        if(years & bit) return false;
        years |= bit;
    }
    return true;
}

static bool verify_windows(json_object *rules, json_object *windows, time_t first, time_t holdout)
{
    size_t count = windows ? json_object_array_length(windows) : 0;
    if(!count || count > GP_MAX_FOLDS) {
        fputs("Supply 1–8 development windows.\n", stderr);
        return false;
    }
    json_object *walk_forward = NULL;
    if(json_object_object_get_ex(rules, "walk_forward", &walk_forward)) {
        int64_t declared;
        if(!integer(walk_forward, "windows", &declared) || declared != (int64_t)count) {
            fputs("rules.walk_forward.windows must equal the number of development windows.\n", stderr);
            return false;
        }
    }
    time_t previous = 0;
    for(size_t i = 0; i < count; ++i) {
        json_object *window = json_object_array_get_idx(windows, i);
        time_t from, boundary, until;
        if(!market_parse_day(string(window, "train_from"), &from) ||
           !market_parse_day(string(window, "train_to"), &boundary) ||
           !market_parse_day(string(window, "oos_to"), &until) ||
           from < first || from >= boundary || boundary >= until || until > holdout || (i && boundary != previous)) {
            fputs("Windows must be ordered, stay in development, and have contiguous OOS intervals.\n", stderr);
            return false;
        }
        previous = until;
    }
    if(previous == holdout) return true;
    fputs("The final oos_to must equal holdout_from.\n", stderr);
    return false;
}

static json_object *build_split(json_object *policy, json_object *rules, const MarketArchive *minutes)
{
    time_t first = (time_t)(minutes->first - minutes->first % DAY);
    time_t last = (time_t)(minutes->last - minutes->last % DAY);
    time_t recent, holdout, through;
    const char *boundary = string(rules, "holdout_from");
    if(!market_parse_day(string(policy, "recent_from"), &recent) ||
       !market_parse_day(boundary, &holdout) || !market_parse_day(string(rules, "through"), &through) ||
       !(first <= recent && recent < holdout && holdout <= through && through <= last)) {
        fputs("Use UTC dates ordered as first data date <= recent_from < holdout_from <= through <= last data date.\n", stderr);
        return NULL;
    }
    struct tm start, hold, end;
    if(!gmtime_r(&first, &start) || !gmtime_r(&holdout, &hold) || !gmtime_r(&through, &end)) return NULL;
    if(hold.tm_mon || hold.tm_mday != 1 || hold.tm_year != end.tm_year) {
        fputs("holdout_from must be January 1 and through must fall in the same year.\n", stderr);
        return NULL;
    }
    if(!verify_periods(rules, start.tm_year + 1900, hold.tm_year + 1900)) {
        fputs("Supply one period for each calendar year, including the holdout year (1–16 development years).\n", stderr);
        return NULL;
    }
    json_object *windows = field(policy, "windows", json_type_array);
    char from[21], until[21];
    if(!verify_windows(rules, windows, first, holdout) || !market_format_utc((uint64_t)first, from) ||
       !market_format_utc((uint64_t)through + DAY, until)) return NULL;
    from[10] = until[10] = '\0';
    json_object *split = text_object((const Text[]){
        {"development_from", from}, {"development_to_exclusive", boundary},
        {"holdout_from", boundary}, {"holdout_to_exclusive", until},
        {"holdout_role", "adaptive_selection"}, {"generator_market_bars", "development_only"}, {0}
    });
    json_object *feedback = json_object_new_array_ext(1), *label = json_object_new_string("net_profit_cents");
    bool appended = feedback && label && json_object_array_add(feedback, label) == 0;
    if(!appended) json_object_put(label);
    bool valid = appended && add_ref(split, "generator_feedback", feedback) && add_ref(split, "windows", windows);
    json_object_put(feedback);
    if(valid) return split;
    json_object_put(split);
    return NULL;
}

static bool configure_rules(json_object *rules, const char *symbol)
{
    json_object *execution = field(rules, "execution", json_type_object);
    json_object *stop = field(field(execution, "risk_domain", json_type_object), "with_stop", json_type_object);
    int64_t low, high, reference;
    if(!integer(stop, "min_bp", &low) || !integer(stop, "max_bp", &high) || low < 1 || low > high || high > 65535) {
        fputs("With-stop risk bounds must be integers in [1, 65535].\n", stderr);
        return false;
    }
    if(json_object_object_get_ex(stop, "reference_bp", NULL) &&
       (!integer(stop, "reference_bp", &reference) || reference < low || reference > high)) {
        fputs("reference_bp must lie within the risk bounds.\n", stderr);
        return false;
    }
    if(json_object_get_boolean(json_object_object_get(execution, "require_mt5_parity"))) {
        fputs("The native evaluator requires require_mt5_parity to be false.\n", stderr);
        return false;
    }
    json_object *risk = text_object((const Text[]){
        {"schema", "mgen-risk-domain/1"}, {"without_stop", "fixed_lots"}, {0}
    });
    bool valid = texts(stop, (const Text[]){{"basis", "equity_at_entry"}, {0}}) &&
        add_uint(stop, "step_bp", 1) && add_ref(risk, "with_stop", stop) && add_ref(execution, "risk_domain", risk) &&
        texts(rules, (const Text[]){{"schema", "mgen-rules/2"}, {0}}) &&
        add(rules, "market", text_object((const Text[]){
            {"symbol", symbol}, {"signal_timeframe", "H1"}, {"execution_timeframe", "M1"}, {0}
        }));
    json_object_put(risk);
    return valid;
}

static json_object *build_dataset(const char *dataset, const char *symbol, unsigned precision,
                                  const MarketArchive *minutes, const char *first, const char *last)
{
    json_object *value = text_object((const Text[]){
        {"id", dataset}, {"symbol", symbol}, {"timeframe", "M1"}, {"time_zone", "UTC"},
        {"source_sha256", minutes->source_sha256}, {"starts_at", first}, {"ends_at", last}, {0}
    });
    if(value && add(value, "source_provenance", text_object((const Text[]){{"timezone", "UTC"}, {0}})) &&
       add_uint(value, "digits", precision) && add_uint(value, "rows_count", minutes->rows)) return value;
    json_object_put(value);
    return NULL;
}

static json_object *build_profile(json_object *policy, json_object *rules, json_object *split, json_object *dataset,
                                  char policy_hash[65], char rules_hash[65])
{
    char *rules_json = mgen1_canonical_utf8(rules);
    if(!rules_json) return NULL;
    const size_t length = strlen(rules_json);
    if(length > RULES_LIMIT) {
        fputs("Rules exceed the native 65536-byte limit.\n", stderr);
        free(rules_json);
        return NULL;
    }
    if(!mgen1_sha256(rules_json, length, rules_hash)) { free(rules_json); return NULL; }
    json_object *profile = text_object((const Text[]){
        {"policy_version", MGEN_VALIDATION_POLICY_VERSION}, {"rules_json", rules_json}, {"rules_sha256", rules_hash},
        {"recent_from", string(policy, "recent_from")}, {"holdout_from", string(split, "holdout_from")}, {0}
    });
    free(rules_json);
    if(profile && add_ref(profile, "rules", rules) && add_ref(profile, "account", field(policy, "account", json_type_object)) &&
       add_ref(profile, "simulation_risk", field(policy, "simulation_risk", json_type_object)) &&
       add_ref(profile, "windows", field(split, "windows", json_type_array)) && canonical_digest(profile, policy_hash) &&
       texts(profile, (const Text[]){{"policy_digest", policy_hash}, {0}}) && add_ref(profile, "dataset", dataset)) return profile;
    json_object_put(profile);
    return NULL;
}

static json_object *build_market(const char *dataset, const char *symbol, unsigned precision, const MarketArchive *m1,
                                 const MarketArchive *h1, const char *first, const char *last)
{
    json_object *data = text_object((const Text[]){
        {"schema_version", "mgen-market/2"}, {"symbol", symbol}, {"clock_schema", "market-clock/1"},
        {"source_timezone", "UTC"}, {"canonical_timezone", "UTC"}, {"time_transform", "identity_utc"},
        {"calendar", "fixed_3600s_hour_buckets/1"}, {"missing_bars", "observed_bars_only"},
        {"source_price_basis", "bid"}, {"source_volume_kind", "tick_count"}, {"price_basis", "bid"},
        {"volume_kind", "tick_count"}, {"signal_period", "H1"}, {"execution_period", "M1"},
        {"resampling", "utc-hour-open-left-closed"}, {"signal_available_at", "closed-h1"},
        {"first_m1_open", first}, {"last_m1_open", last}, {"payload_sha256", m1->payload_sha256}, {0}
    });
    char semantic[65];
    if(data && add_uint(data, "price_digits", precision) && add_uint(data, "rows", m1->rows) &&
       manifest_digest(data, semantic) && texts(data, (const Text[]){
           {"semantic_digest", semantic}, {"dataset_id", dataset}, {"source_sha256", m1->source_sha256},
           {"file_sha256", m1->sha256}, {"hourly_sha256", h1->sha256}, {0}
       })) return data;
    json_object_put(data);
    return NULL;
}

static json_object *build_manifest(const char *generation, const MarketArchive *m1, const MarketArchive *h1,
                                   const char *policy, const char *rules, json_object *data,
                                   json_object *risk, json_object *split)
{
    char context_input[256], context[65], hash[65];
    int length = snprintf(context_input, sizeof context_input, "mgen-evaluation-context/1:%s:%s:%s:%s",
                          MGEN_FINAL_EXECUTOR_VERSION, policy, m1->sha256, h1->sha256);
    if(length < 0 || (size_t)length >= sizeof context_input || !mgen1_sha256(context_input, (size_t)length, context))
        return NULL;
    json_object *manifest = text_object((const Text[]){
        {"schema_version", "mgen-experiment/1"}, {"engine_id", "mvgp"}, {"experiment_id", generation},
        {"method_id", method}, {"policy_digest", policy}, {"rules_sha256", rules},
        {"validation_executor", MGEN_FINAL_EXECUTOR_VERSION}, {"evaluation_context_id", context}, {0}
    });
    json_object *selection = text_object((const Text[]){
        {"id", "adaptive-selection-net-profit/1"}, {"refit_inner_feedback", "optional_matured_net_profit"}, {0}
    });
    bool valid = manifest && add(manifest, "research_pipeline", text_object((const Text[]){
        {"schema", "research-pipeline/1"}, {"pipeline_id", "mgen.native"}, {"task_type", "strategy_search"},
        {"method_id", method}, {"stage_id", "search"}, {"protocol_id", MGEN_FINAL_EXECUTOR_VERSION}, {0}
    })) && add_ref(manifest, "data_manifest", data) && add_ref(manifest, "risk_domain", risk) &&
        add_ref(manifest, "split_plan", split) && add_ref(selection, "feedback", field(split, "generator_feedback", json_type_array)) &&
        add_ref(manifest, "selection_policy", selection) && manifest_digest(manifest, hash) &&
        texts(manifest, (const Text[]){{"manifest_digest", hash}, {0}});
    json_object_put(selection);
    if(valid) return manifest;
    json_object_put(manifest);
    return NULL;
}

static json_object *build_contract(json_object *policy, const char *dataset_id, const char *generation,
                                   const char *symbol, unsigned precision, const MarketArchive *m1, const MarketArchive *h1)
{
    json_object *rules = field(policy, "rules", json_type_object);
    char first[21], last[21], policy_hash[65], rules_hash[65];
    if(!configure_rules(rules, symbol) || !market_format_utc(m1->first, first) || !market_format_utc(m1->last, last))
        return NULL;
    json_object *split = build_split(policy, rules, m1);
    json_object *dataset = split ? build_dataset(dataset_id, symbol, precision, m1, first, last) : NULL;
    json_object *profile = dataset ? build_profile(policy, rules, split, dataset, policy_hash, rules_hash) : NULL;
    json_object *data = profile ? build_market(dataset_id, symbol, precision, m1, h1, first, last) : NULL;
    json_object *risk = field(field(rules, "execution", json_type_object), "risk_domain", json_type_object);
    json_object *manifest = data ? build_manifest(generation, m1, h1, policy_hash, rules_hash, data, risk, split) : NULL;
    json_object *source = manifest ? text_object((const Text[]){
        {"file_sha256", m1->sha256}, {"payload_sha256", m1->payload_sha256}, {0}
    }) : NULL;
    json_object *contract = source ? text_object((const Text[]){{"generator", "mvgp"}, {"generation", generation}, {0}}) : NULL;
    json_object *bundle = contract ? json_object_new_object() : NULL;
    const bool valid = bundle && add_uint(source, "bytes", m1->bytes) && add_ref(contract, "profile", profile) &&
        add_ref(contract, "experiment_manifest", manifest) && add(contract, "final_validation", text_object((const Text[]){
            {"hourly_sha256", h1->sha256}, {"executor", MGEN_FINAL_EXECUTOR_VERSION}, {0}
        })) && add_ref(bundle, "source", source) && add_ref(bundle, "contract", contract);
    json_object_put(contract);
    json_object_put(source);
    json_object_put(manifest);
    json_object_put(data);
    json_object_put(profile);
    json_object_put(dataset);
    json_object_put(split);
    if(valid) return bundle;
    json_object_put(bundle);
    return NULL;
}

static bool write_contract(int dir, json_object *bundle)
{
    char *encoded = mgen1_canonical_utf8(bundle);
    if(!encoded) return false;
    int fd = openat(dir, contract_file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    FILE *file = fd >= 0 ? fdopen(fd, "wb") : NULL;
    bool valid = file && fputs(encoded, file) != EOF && fputc('\n', file) != EOF &&
        fflush(file) == 0 && fsync(fd) == 0;
    if(file) {
        if(fclose(file)) valid = false;
    } else if(fd >= 0) close(fd);
    free(encoded);
    return valid;
}

static bool publish(json_object *policy, const char *minutes, const char *signal, char *output,
                    const char *symbol, unsigned precision)
{
    struct stat existing;
    if(lstat(output, &existing) == 0) {
        fprintf(stderr, "Output already exists: %s\n", output);
        return false;
    }
    if(errno != ENOENT) { perror(output); return false; }
    const char *parent = ".", *slash = strrchr(output, '/');
    size_t size = strlen(parent);
    if(slash) { parent = output; size = (size_t)(slash - output); }
    char *stage = NULL;
    if(asprintf(&stage, "%.*s/.mvgp-inputs.XXXXXXXX", (int)size, parent) < 0) return false;
    if(!mkdtemp(stage)) { perror(stage); free(stage); return false; }
    const int dir = open(stage, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    char dataset[37], generation[37], m1_name[69] = {0}, h1_name[69] = {0};
    MarketArchive m1, h1;
    bool valid = dir >= 0 && create_uuid(dataset) && create_uuid(generation) &&
        market_pack(minutes, signal, dir, dataset, precision, &m1, &h1);
    json_object *bundle = valid ? build_contract(policy, dataset, generation, symbol, precision, &m1, &h1) : NULL;
    if(bundle) {
        snprintf(m1_name, sizeof m1_name, "%s.bin", m1.sha256);
        snprintf(h1_name, sizeof h1_name, "%s.bin", h1.sha256);
        valid = write_contract(dir, bundle) && renameat(dir, MVGP_MINUTES_STAGE, dir, m1_name) == 0 &&
            renameat(dir, MVGP_SIGNAL_STAGE, dir, h1_name) == 0 && fsync(dir) == 0 &&
            renameat2(AT_FDCWD, stage, AT_FDCWD, output, RENAME_NOREPLACE) == 0;
        if(!valid) perror("Publish input directory");
    } else valid = false;
    json_object_put(bundle);
    if(dir >= 0) {
        if(!valid) {
            unlinkat(dir, MVGP_MINUTES_STAGE, 0);
            unlinkat(dir, MVGP_SIGNAL_STAGE, 0);
            if(*m1_name) unlinkat(dir, m1_name, 0);
            if(*h1_name) unlinkat(dir, h1_name, 0);
            unlinkat(dir, contract_file, 0);
        }
        close(dir);
    }
    if(!valid) rmdir(stage);
    free(stage);
    return valid;
}

int main(int argc, char **argv)
{
    if(argc == 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        puts("Usage: mvgp-prepare POLICY MINUTES_CSV SIGNAL_CSV OUTPUT_DIRECTORY");
        return EXIT_SUCCESS;
    }
    if(argc != 5 || !*argv[4]) {
        fputs("Usage: mvgp-prepare POLICY MINUTES_CSV SIGNAL_CSV OUTPUT_DIRECTORY\n", stderr);
        return 2;
    }
    json_object *policy = read_policy(argv[1]);
    if(!policy) return EXIT_FAILURE;
    const char *symbol = string(policy, "symbol");
    int64_t precision;
    bool valid = false;
    if(!symbol || !*symbol || strlen(symbol) > 63) fputs("symbol must be a nonempty string of at most 63 bytes.\n", stderr);
    else if(!integer(policy, "digits", &precision) || precision < 0 || precision > 6)
        fputs("digits must be an integer in [0, 6].\n", stderr);
    else if(!equals(field(policy, "account", json_type_object), "currency", "USD"))
        fputs("The simulator requires a USD account.\n", stderr);
    else if(!field(policy, "simulation_risk", json_type_object))
        fputs("simulation_risk must be a JSON object.\n", stderr);
    else {
        char *output = argv[4];
        size_t size = strlen(output);
        while(size > 1 && output[size - 1] == '/') output[--size] = '\0';
        valid = publish(policy, argv[2], argv[3], output, symbol, (unsigned)precision);
        if(valid) puts(output);
    }
    if(!valid) fputs("mvGP input preparation failed.\n", stderr);
    json_object_put(policy);
    return valid ? EXIT_SUCCESS : EXIT_FAILURE;
}
