#ifndef MGEN2_H
#define MGEN2_H

#include "market-cache.h"

#include <json-c/json.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

static inline uint64_t mgen_seed_mix(uint64_t value)
{
    value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}

#define MGEN_VALIDATION_POLICY_VERSION "mgen-validation/5"

enum { GP_POPULATION = 256, GP_MAX_FOLDS = 8, GP_DEPTH = 6, GP_TREE_SIZE = (1 << GP_DEPTH) - 1,
       GP_HISTORICAL_YEARS = 16 };
enum { GP_MAX_COHORTS = 8, GP_MAX_OFFSPRING = GP_MAX_COHORTS * GP_POPULATION,
       GP_MAX_MEMBERS = GP_MAX_OFFSPRING + GP_POPULATION };
enum GpExpr { GP_UNUSED, GP_PRICE, GP_VALUE, GP_ADD, GP_SUB, GP_MUL, GP_DIV, GP_MAX, GP_MIN,
    GP_ABS, GP_LAG, GP_DELTA, GP_MEAN };
enum GpRuleKind { GP_FORMULA, GP_EMA, GP_RSI, GP_CHANNEL, GP_TIMED };
enum { GP_ENTRY_BRANCHES = 6, GP_EXIT_BRANCHES = 7, GP_BRANCHES = GP_ENTRY_BRANCHES * GP_EXIT_BRANCHES,
       GP_SEARCH_SCALES = 3 };
enum {
    GP_DD_DEVELOPMENT = 1u << 0, GP_DD_FULL_HISTORY = 1u << 1, GP_DD_HOLDOUT = 1u << 2,
    GP_DD_WALK_FORWARD = 1u << 3, GP_DD_WALK_FORWARD_STRESS = 1u << 4,
    GP_DD_MONTE_CARLO_SHUFFLE = 1u << 5, GP_DD_MONTE_CARLO_BLOCKS = 1u << 6, GP_DD_LIVE = 1u << 7
};

typedef struct { uint16_t op, operand; } GpNode;
typedef struct {
    uint16_t kind, first, second, mode, reverse;
    GpNode tree[GP_TREE_SIZE];
} GpRule;
typedef struct {
    GpRule entry, exit;
    uint16_t direction, filter, stop_period, stop_multiple, target, risk_bp;
} GpGenome;
typedef struct {
    GpGenome genome;
    double profit, drawdown, crowding;
    unsigned int complexity, rank;
    bool scored;
} GpIndividual;
typedef struct { uint64_t state; } GpRandom;
enum GpRandomRole { GP_RNG_DISCOVERY=1, GP_RNG_PARENT, GP_RNG_CROSSOVER, GP_RNG_MUTATION, GP_RNG_PAIR,
                    GP_RNG_ECONOMIC, GP_RNG_FIXED_EXIT, GP_RNG_REPAIR, GP_RNG_REFINEMENT, GP_RNG_HINT,
                    GP_RNG_PROPOSAL_MODEL };

static inline GpRandom gp_draw_stream(uint64_t root,enum GpRandomRole role,uint64_t index)
{
    return (GpRandom){mgen_seed_mix(root ^ mgen_seed_mix((uint64_t)role) ^ mgen_seed_mix(index + UINT64_C(0x9e3779b97f4a7c15)))};
}

static inline uint64_t gp_draw_count(uint64_t start,uint64_t end)
{
    return (end-start)*UINT64_C(0xf1de83e19937733d);
}
typedef struct {
    bool known, activity_known;
    float activity_coverage;
    uint64_t family;
} GpTrainingGates;

typedef struct {
    uint8_t years_passed;
    uint64_t shortfall_cents;
} GpDevelopment;

typedef enum {
#define MGEN_COUNTER(id, key, label, detail, stage)
#define MGEN_REASON(key, legacy, label)
#define MGEN_ANNUAL(name, key, policy, label, detail)
#define MGEN_GATE(id, key, label, decision) id,
#include "mgen-counter-catalog.inc"
#undef MGEN_GATE
#undef MGEN_ANNUAL
#undef MGEN_REASON
#undef MGEN_COUNTER
    GP_GATE_COUNT, GP_GATE_ERROR = 255
} GpValidationGate;

typedef struct { const char *wire, *terminal; } GpGateDefinition;

static inline const GpGateDefinition *gp_gate_definition(GpValidationGate gate)
{
    static const GpGateDefinition gates[GP_GATE_COUNT] = {
#define MGEN_COUNTER(id, key, label, detail, stage)
#define MGEN_REASON(key, legacy, label)
#define MGEN_ANNUAL(name, key, policy, label, detail)
#define MGEN_GATE(id, key, label, decision) [id] = {key, decision},
#include "mgen-counter-catalog.inc"
#undef MGEN_GATE
#undef MGEN_ANNUAL
#undef MGEN_REASON
#undef MGEN_COUNTER
    };
    return (unsigned int)gate < GP_GATE_COUNT ? &gates[gate] : NULL;
}

static inline const char *gp_gate_name(GpValidationGate gate)
{
    const GpGateDefinition *definition=gp_gate_definition(gate);
    return definition?definition->wire:NULL;
}

typedef struct {
    const char *unit, *comparison;
    bool (*integer_passes)(int64_t actual, int64_t threshold);
} GpFinancialPredicate;

#define GP_COMPARE_at_least >=
#define GP_COMPARE_at_most <=
#define GP_BLOCKS_at_least <
#define GP_BLOCKS_at_most >
#define GP_COMPARE_TEXT_at_least ">="
#define GP_COMPARE_TEXT_at_most "<="
#define GP_INTEGER_PREDICATE_int64_t(id) gp_##id##_passes
#define GP_INTEGER_PREDICATE_double(id) NULL
#define MGEN_COUNTER(id, key, label, detail, stage)
#define MGEN_REASON(key, legacy, label)
#define MGEN_ANNUAL(name, key, policy, label, detail)
#define MGEN_GATE(id, key, label, decision)
#define MGEN_PREDICATE(id, field, direction, policy_unit, wire_unit, role, disabled_when, type) \
    static inline bool gp_##id##_passes(type actual, type threshold) \
    { return actual GP_COMPARE_##direction threshold; } \
    static inline bool gp_##id##_blocks(type actual, type threshold) \
    { return actual GP_BLOCKS_##direction threshold; } \
    static inline const GpFinancialPredicate *gp_##id##_predicate(void) \
    { \
        static const GpFinancialPredicate predicate = {wire_unit, GP_COMPARE_TEXT_##direction, GP_INTEGER_PREDICATE_##type(id)}; \
        return &predicate; \
    }
#include "mgen-counter-catalog.inc"
#undef MGEN_PREDICATE
#undef MGEN_GATE
#undef MGEN_ANNUAL
#undef MGEN_REASON
#undef MGEN_COUNTER
#undef GP_INTEGER_PREDICATE_double
#undef GP_INTEGER_PREDICATE_int64_t
#undef GP_COMPARE_TEXT_at_most
#undef GP_COMPARE_TEXT_at_least
#undef GP_BLOCKS_at_most
#undef GP_BLOCKS_at_least
#undef GP_COMPARE_at_most
#undef GP_COMPARE_at_least


typedef struct {
    double profit, drawdown, activity_coverage;
    uint64_t family;
    unsigned int complexity;
    bool attempted, valid;
} GpScoreFold;

typedef struct { uint16_t min_bp, max_bp, reference_bp; } GpRiskDomain;

static inline uint16_t gp_structural_reference(GpRiskDomain domain,uint16_t drawn_bp)
{
    return drawn_bp && domain.reference_bp ? domain.reference_bp : drawn_bp;
}

static inline bool gp_risk_allowed(GpRiskDomain domain,unsigned bp)
{
    return bp>=domain.min_bp && bp<=domain.max_bp;
}

static inline uint16_t gp_exposure_probe(GpRiskDomain domain,uint16_t current,bool higher)
{
    if(!gp_risk_allowed(domain,current) || current==(higher?domain.max_bp:domain.min_bp)) return 0;
    unsigned next=higher?(unsigned)current*2:current/2;
    if(next<domain.min_bp) next=domain.min_bp;
    if(next>domain.max_bp) next=domain.max_bp;
    if(higher?domain.reference_bp>current && domain.reference_bp<next:
              domain.reference_bp<current && domain.reference_bp>next) next=domain.reference_bp;
    return (uint16_t)next;
}

static inline bool gp_json_text_equals(json_object *value, const char *expected)
{
    const size_t length = strlen(expected);
    return json_object_is_type(value, json_type_string) && (size_t)json_object_get_string_len(value) == length &&
           !memcmp(json_object_get_string(value), expected, length);
}

static inline bool gp_read_risk_domain(const json_object *domain,GpRiskDomain *out)
{
    if(!json_object_is_type(domain,json_type_object) || json_object_object_length(domain)!=3) return false;
    const json_object *stop=json_object_object_get(domain,"with_stop");
    if(!json_object_is_type(stop,json_type_object)) return false;
    json_object *reference=NULL;
    bool has_reference=json_object_object_get_ex(stop,"reference_bp",&reference);
    if(json_object_object_length(stop)!=(has_reference ? 5 : 4)) return false;
    const json_object *low=json_object_object_get(stop,"min_bp"),*high=json_object_object_get(stop,"max_bp");
    const json_object *step=json_object_object_get(stop,"step_bp");
    if(!gp_json_text_equals(json_object_object_get(domain, "schema"), "mgen-risk-domain/1") ||
       !gp_json_text_equals(json_object_object_get(stop, "basis"), "equity_at_entry") ||
       !gp_json_text_equals(json_object_object_get(domain, "without_stop"), "fixed_lots") || !json_object_is_type(step,json_type_int) ||
       json_object_get_int64(step)!=1 || !json_object_is_type(low,json_type_int) || !json_object_is_type(high,json_type_int)) return false;
    int64_t first=json_object_get_int64(low),last=json_object_get_int64(high);
    if(first<1 || last<first || last>UINT16_MAX) return false;
    int64_t ref=has_reference ? json_object_get_int64(reference) : 0;
    if(has_reference && (!json_object_is_type(reference,json_type_int) || ref<first || ref>last)) return false;
    *out=(GpRiskDomain){(uint16_t)first,(uint16_t)last,(uint16_t)ref};
    return true;
}

static inline unsigned gp_risk_bucket_count(GpRiskDomain domain)
{
    return sizeof(unsigned) * 8u - (unsigned)__builtin_clz((unsigned)domain.max_bp - domain.min_bp + 1u);
}

typedef struct { int64_t train_from, train_to, oos_to; } GpFold;
typedef struct {
    int64_t from, to, holdout, recent, validation, recent_end, first_bar, last_bar;
    size_t rows, file_bytes;
    int signal_seconds, execution_seconds;
    char generation[37], policy_version[48], policy_digest[65], source_sha[65], file_sha[65], payload_sha[65];
    char dataset_id[37], time_zone[64], symbol[64], rules_sha256[65];
    char source_zone[64], time_transform[40];
    char engine_id[8], hourly_sha[65], experiment_manifest_sha[65], evaluation_context_sha[65];
    size_t fold_count;
    bool walk_forward, execution_stress, stress_profit_gate, observe_stress_profit, explicit_rule_modes;
    int64_t stress_minimum_cents;
    GpRiskDomain risk_domain;
    GpFold folds[GP_MAX_FOLDS];
    int positive_windows, observation_positive_windows, mc_runs;
    size_t mc_block_size;
    bool mc_block_interval_midpoint;
    unsigned int drawdown_stages;
    unsigned int observation_drawdown_stages;
    double observation_stress_spread_pct, observation_stress_slippage_points;
    double fixed_lots_without_stop;
    double mc_drawdown_percentile, mc_confidence_pct, stress_spread, stress_slippage, commission_per_side;
    int historical_years[GP_HISTORICAL_YEARS], historical_min_trades[GP_HISTORICAL_YEARS], historical_count;
    int holdout_min_trades, observation_holdout_min_trades;
    int64_t historical_cents[GP_HISTORICAL_YEARS], historical_start[GP_HISTORICAL_YEARS + 1], holdout_profit_cents;
    int observation_historical_min_trades[GP_HISTORICAL_YEARS];
    int64_t observation_historical_cents[GP_HISTORICAL_YEARS], observation_holdout_profit_cents;
    LabRisk risk;
} GpContract;

typedef struct {
    int64_t cents[GP_HISTORICAL_YEARS],trades[GP_HISTORICAL_YEARS],observed_from,observed_until,drawdown_stop_at;
    uint16_t profit_mask,trade_mask;
    double drawdown;
    bool drawdown_known;
} GpLocalMeasurements;

typedef struct {
    uint16_t profit_active, profit_known, profit_passed;
    uint16_t trades_active, trades_known, trades_passed;
    bool drawdown_active, drawdown_known, drawdown_passed;
} GpLocalConstraints;

GpLocalConstraints gp_local_constraints(const GpContract *contract,const GpLocalMeasurements *values);

static inline bool gp_local_constraints_pass(const GpLocalConstraints *rules)
{
    return rules->profit_active == rules->profit_passed && rules->trades_active == rules->trades_passed &&
        (!rules->drawdown_active || rules->drawdown_passed);
}

static inline bool gp_local_constraints_failed(const GpLocalConstraints *rules)
{
    return (rules->profit_known & ~rules->profit_passed) || (rules->trades_known & ~rules->trades_passed) ||
        (rules->drawdown_known && !rules->drawdown_passed);
}

static inline uint64_t gp_local_passed_bits(const GpLocalConstraints *rules)
{
    return rules->profit_passed | ((uint64_t)rules->trades_passed<<GP_HISTORICAL_YEARS) |
        ((uint64_t)rules->drawdown_passed<<(2*GP_HISTORICAL_YEARS));
}

static inline bool gp_preserves_local_constraints(const GpLocalConstraints *parent,const GpLocalConstraints *child)
{
    return !(gp_local_passed_bits(parent) & ~gp_local_passed_bits(child));
}

json_object *gp_local_rule_vector(const GpContract *contract,const GpLocalMeasurements *values);

static inline const char *gp_signal_timeframe(const GpContract *contract)
{
    return contract->signal_seconds == 60 ? "M1" : "H1";
}

static inline void gp_add_market_fields(json_object *target, const GpContract *contract)
{
    json_object_object_add(target, "symbol", json_object_new_string(contract->symbol));
    json_object_object_add(target, "signal_timeframe", json_object_new_string(gp_signal_timeframe(contract)));
    json_object_object_add(target, "execution_timeframe", json_object_new_string("M1"));
}

static inline const char *gp_signal_calendar(const GpContract *contract)
{
    return contract->signal_seconds == 60 ? "fixed_60s_minute_buckets/1" : "fixed_3600s_hour_buckets/1";
}

typedef struct {
    unsigned char *bytes;
    size_t size;
    LabRisk risk;
} GpFinalPlan;

typedef struct {
    size_t offset, count;
    int64_t start, end, first_tick;
} GpWindow;

typedef struct {
    uint64_t device, inode, bytes;
    int64_t modified_seconds, modified_nanoseconds;
} GpMarketFile;

typedef struct {
    const LabBar *bars;
    size_t count, hourly_rows;
    int signal_seconds, execution_seconds;
    char hourly_payload_sha[65];
    LabCachedMarket *cache;
    dev_t device;
    ino_t inode;
    GpMarketFile execution_file, signal_file;
    GpWindow history, development, holdout, training[GP_MAX_FOLDS], oos[GP_MAX_FOLDS];
} GpMarket;

typedef struct {
    char origin[512];
    char authorization[256];
    const char *archive_resolve, *archive_ca_file;
} GpClient;

bool gp_verify_public_rules(json_object *profile, char rules_sha256[65]);
bool gp_pin_worker_manifest(json_object *job, char digest[65]);

extern volatile sig_atomic_t gp_stopping;
int gp_reset_run(void);
bool gp_client_init(GpClient *client, const char *url, const char *token);
long gp_post(const GpClient *client, const char *path, const char *json, size_t size);
json_object *gp_post_json(const GpClient *client, const char *path, const char *json, size_t size, size_t limit, long *status);
json_object *gp_post_gzip_json(const GpClient *client, const char *path, const char *body, size_t size, size_t limit, long *status);
bool gp_post_accepted(const GpClient *client, const char *path, const char *json, size_t size, long *status);
uint64_t gp_random(GpRandom *random);
unsigned int gp_pick(GpRandom *random, unsigned int size);
void gp_generate(GpRiskDomain domain, GpGenome *genome, GpRandom *random);
bool gp_generate_legacy_hint(GpRiskDomain domain, GpGenome *genome, GpRandom *random, const json_object *hint);
unsigned int gp_genome_branch(const GpGenome *genome);
void gp_generate_branch(GpRiskDomain domain, GpGenome *genome, GpRandom *random, unsigned int branch, unsigned int scale);
typedef enum { GP_GENERATOR_ADAPTIVE, GP_GENERATOR_RANDOM, GP_GENERATOR_HALTON } GpStudyGenerator;
static inline const char *gp_generator_name(GpStudyGenerator mode)
{
    static const char *const names[]={"adaptive","grammar-random","grammar-halton"};
    return names[mode];
}

static inline double gp_design_coordinate(uint64_t seed, uint64_t point, unsigned dimension)
{
    static const unsigned primes[]={2,3,5,7,11,13,17,19,23,29,31,37,41,43,47,53,59,61,67,71,73,79,83,89,97,101,103,107,
        109,113,127,131,137,139,149,151,157,163,167,173,179,181,191,193,197,199,211,223,227,229,233,239,241,251,257,
        263,269,271,277,281,283,293,307,311,313,317,331,337,347,349,353,359,367,373,379,383,389,397,401,409,419,421,
        431,433,439,443,449,457,461,463,467,479,487,491,499,503};
    if(dimension >= sizeof(primes) / sizeof(primes[0])) return NAN;
    unsigned base = primes[dimension];
    double coordinate = 0.0, place = 1.0 / base;
    for(; point; point /= base) {
        coordinate += (point % base) * place;
        place /= base;
    }
    uint64_t shift = mgen_seed_mix(seed ^ mgen_seed_mix(dimension));
    coordinate += (shift >> 11) * (1.0 / 9007199254740992.0);
    return coordinate - (unsigned)coordinate;
}

void gp_generate_design(GpRiskDomain domain, GpGenome *genome,GpStudyGenerator mode,uint64_t seed,uint64_t point);
void gp_generate_branch_scales(GpRiskDomain domain, GpGenome *genome, GpRandom *random, unsigned int branch,
                               unsigned int entry_scale, unsigned int exit_scale);
typedef struct {
    int64_t net_cents[GP_HISTORICAL_YEARS], from, until;
    uint32_t trades[GP_HISTORICAL_YEARS];
    double year_drawdown[GP_HISTORICAL_YEARS], drawdown;
    uint16_t mask, dd_mask;
    bool complete, eligible, costs_known;
    int64_t gross_cents, fee_cents;
    uint64_t runtime_ns, scoring_cpu_ns;
    char ledger_sha256[65];
} GpHintEvidence;
typedef struct { void *digest; bool failed, cost_overflow; int64_t gross_units, fee_units; uint64_t cpu_started_ns, cpu_ns; } GpHintLedger;
void hh_ledger_start(GpHintLedger *ledger);
void hh_ledger_trade(GpHintLedger *ledger,const LabTrade *trade);
void hh_ledger_finish(GpHintLedger *ledger,char sha[65]);

typedef struct {
    uint16_t mask;
    double profit_gap, trades_gap, dd_gap;
    int64_t margin;
    bool used, eligible;
} GpHintPoint;

typedef struct {
    GpHintPoint front[GP_BRANCHES][3][4];
} GpHintBook;

struct MgenHints;
json_object *gp_hint_observations(const GpContract *contract, const GpHintEvidence *e);
bool gp_development_recording(void);
json_object *gp_development_document(const GpContract *contract, const char strategy_sha[65], const GpHintEvidence *observed,
                                     const char *source, const char *decision);
bool gp_record_development(const GpContract *contract, const char strategy_sha[65], const GpHintEvidence *observed,
                           const char *source, const char *decision);
bool gp_hint_read_masked(const GpContract *contract,const json_object *offer,GpHintEvidence *e);
int64_t gp_hint_margin(const GpContract *contract, const GpHintEvidence *e);
void gp_hint_publish(struct MgenHints *hints, GpHintBook *book, const GpContract *contract,
                     const GpGenome *genome, const GpHintEvidence *e, const char *const parent[3]);
bool gp_hint_descriptor(GpGenome *out, const json_object *descriptor);
unsigned gp_hint_capabilities(const json_object *offer);
bool gp_hint_component(GpGenome *local, const json_object *descriptor, bool entry);
bool gp_hint_key(const GpContract *contract, const GpGenome *genome, char digest[65]);
const char *gp_hint_construct(const GpContract *contract, const json_object *offer, const char *mode,
                              GpGenome *genome, GpRandom *random, char digest[65]);
void gp_crossover(GpGenome *child, const GpGenome *left, const GpGenome *right, GpRandom *random);
void gp_mutate(GpRiskDomain domain, GpGenome *genome, GpRandom *random);
void gp_mutate_signal(GpRule *rule, bool entry, GpRandom *random);
void gp_scaled_neighbor(GpRiskDomain domain, GpGenome *genome, uint64_t step, unsigned int scale);
#ifdef MVGP
typedef struct { size_t field; uint16_t before, after; } GpNeighbor;
size_t gp_neighbor_choices(GpRiskDomain domain, const GpGenome *genome, uint64_t step, unsigned int scale,
                           GpNeighbor *choices, size_t capacity);
void gp_apply_neighbor(GpGenome *genome, GpNeighbor choice);
#endif
#ifdef MGEN4_CPU
void gp_scaled_exit_neighbor(GpRule *exit_rule, uint64_t step, unsigned int scale);
#endif
LabPlan *gp_compile(const GpGenome *genome, unsigned int *complexity);
LabPlan *gp_compile_identified(const GpGenome *genome, unsigned int *complexity, const LabRisk *risk, char strategy[65]);
json_object *gp_descriptor(const GpGenome *genome);
typedef void (*GpBatchRunner)(void *pool, void (*work)(void *, size_t), void *context, size_t count);
bool gp_rank_parallel(GpIndividual *items, size_t count, GpBatchRunner run, void *pool);
bool gp_rank(GpIndividual *items, size_t count);
int gp_prefer(const void *left, const void *right);
bool gp_parse_contract(json_object *job, json_object *source, GpContract *contract);
bool gp_frozen_contract(json_object *bundle,GpContract *contract);
bool gp_refit_fold_access(json_object *bundle, json_object *receipt, const GpContract *contract, size_t index);
bool gp_refit_contract(json_object *input, const char *engine, GpContract *contract,bool inner_scorer);
bool gp_refit_selection(const char *output_dir, const char *input_path, const void *plan_bytes,
                        size_t plan_size, const LabRisk *risk, uint64_t iterations, uint64_t evaluated,json_object *markers);
bool gp_load_contract(const char *path, GpContract *contract);
bool gp_parse_worker_contract(json_object *container, GpContract *contract);
bool gp_load_market_with_hourly(const GpContract *contract, const char *minutes, const char *hourly, GpMarket *market);
void gp_close_market(GpMarket *market);
#ifdef MGEN4_CPU
bool gp_cpu_hot_cache(const char *identity, const GpMarket *market, bool final_executor, bool save,
                     const volatile sig_atomic_t *stopping);
#endif
bool gp_hash_file(const char *path, char digest[65]);
void gp_sha256(const void *data, size_t size, char digest[65]);
typedef struct {
    const char *engine, *generation, *context, *strategy, *key_kind;
    const char *event, *operation, *parent, *donor, *selection, *model, *result, *compiler_key;
    json_object *verdict,*hh_descriptor,*observation;
    const char *hh_attempt_id;
    int64_t hh_margin;
    bool hh_eligible;
    uint64_t cycle, trial, attempt, model_step;
} GpLineageEvent;

typedef struct {
    const char *source, *role, *state;
    const char *model, *archive, *reproduction, *validation, *selection_reward;
    int observed_targets;
} LearningAdmission;

static inline bool attach_learning_admission(json_object *receipt,const LearningAdmission *a)
{
    json_object *row=json_object_new_object();
    if(!row) return false;
    const char *const fields[]={"schema","result_type","temporal_role","observation_state","model",
        "parent_archive","reproduction","validation","selection_reward"};
    const char *const values[]={"learning-admission/1",a->source,a->role,a->state,a->model,
        a->archive,a->reproduction,a->validation,a->selection_reward};
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);i++) {
        json_object *value=json_object_new_string(values[i]);
        if(!value || json_object_object_add(row,fields[i],value)!=0) {
            json_object_put(value);json_object_put(row);return false;
        }
    }
    if(a->observed_targets>=0) {
        json_object *count=json_object_new_int(a->observed_targets);
        if(!count || json_object_object_add(row,"effective_model_targets",count)!=0) {
            json_object_put(count);json_object_put(row);return false;
        }
    }
    if(json_object_object_add(receipt,"learning_admission",row)!=0) {json_object_put(row);return false;}
    return true;
}

typedef struct {
    uint64_t generation_ns, inference_ns, training_ns, checkpoint_ns;
} GpPhaseWork;

uint64_t gp_realtime_ns(void);
const char *gp_process_instance(void);
bool gp_append_json_line(const char *path, json_object *row);
void gp_process_cost(json_object *status, const char *engine, const char *generation, const GpPhaseWork *phases);
typedef struct { uint64_t cpu_ns; GpPhaseWork phases; } GpThreadWork;
typedef enum { GP_COST_OPEN, GP_COST_SAMPLE, GP_COST_CLOSE } GpCostEvent;
void gp_aq_job_cost(const char *generation, GpCostEvent event, GpThreadWork *previous, uint64_t cpu_ns,
                    const GpPhaseWork *phases);
bool gp_lineage_enabled(void);
uint64_t gp_lineage_clock(void);
bool gp_lineage_sync(void);
bool gp_lineage_refusal(const GpLineageEvent *event, uint64_t elapsed_ns, uint64_t rng_before, uint64_t rng_after);
uint64_t gp_lineage_write(const GpLineageEvent *event, uint64_t proposal);
bool gp_write_atomic(const char *path, const void *data, size_t size);
bool gp_write_cache_atomic(const char *path, const void *data, size_t size);
GpSeriesSnapshot lab_cache_gp_save_series(const char *path, const char *identity, dev_t device, ino_t inode);
GpSeriesSnapshot lab_cache_gp_load_series(const char *path, const char *identity, const char *legacy_identity,
                                        const LabBar *bars, size_t count, dev_t device, ino_t inode);
GpSeriesSnapshot gp_restore_series(const char *path, const char *identity, const char *legacy_identity,
                                   const LabBar *bars, size_t count, dev_t device, ino_t inode,
                                   const volatile sig_atomic_t *stopping, void (*maintain)(void *), void *context);
GpSeriesSnapshot gp_save_indicator_series(const char *path, const GpMarket *market);
GpSeriesSnapshot gp_restore_indicator_series(const char *path, const GpMarket *market,
    const volatile sig_atomic_t *stopping, void (*maintain)(void *), void *context);
void gp_score_fold(const GpContract *contract, const GpMarket *market, LabPlan *plan, const GpGenome *genome,
                   size_t index, GpScoreFold *fold, void (*observe_trade)(const LabTrade *));
void gp_finish_score(GpIndividual *item, GpTrainingGates *training, const GpScoreFold folds[], size_t count);
json_object *mgen_validate_plan(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                               const LabRisk *strategy_risk, GpValidationGate *gate,
                               GpDevelopment *progress, char execution_family[65], bool (*still_connected)(void),
                               bool include_rejected_details);
json_object *mgen_expected_robustness(const GpContract *contract);
json_object *mgen_development_robustness(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                                        const LabRisk *risk,bool *failed);
json_object *mgen_development_robustness_with_stress(const GpContract *contract, const GpMarket *market,
                                                    LabPlan *plan, const LabRisk *risk,
                                                    bool *failed, double *worst_stress_pct);
bool mgen_write_execution_witness(const GpContract *contract, const GpMarket *market, LabPlan *plan,
                                  const LabRisk *candidate, bool holdout);
json_object *mgen_diagnose_plan(const GpContract *contract, const GpMarket *market, const void *bytes,
                                size_t size, const LabRisk *candidate, bool include_holdout, bool mvgp_sizing);
bool gp_export_plan(const GpGenome *genome, unsigned char **bytes, size_t *length, unsigned int *complexity);
LabRisk gp_strategy_risk(const GpContract *contract, const GpGenome *genome);
bool gp_prepare_final(const GpContract *contract, const GpGenome *genome, GpFinalPlan *plan);
void gp_attach_archive_strategy(json_object *report, const GpGenome *genome, const char *generation);
bool gp_format_time(int64_t value, bool date, char text[32]);
bool gp_fold_dates(json_object *window, GpFold *fold);

#endif
