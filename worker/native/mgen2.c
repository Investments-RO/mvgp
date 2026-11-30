#define _GNU_SOURCE
#include "mgen-final-client.h"
#include "mgen-cache-stream.h"
#include "mgen-gp-economics.h"
#include "mgen2-proposal-years.h"
#include "mgen-rejection-stats.h"
#include "mgen-rpc-worker.h"
#include "mgen-rule-counters.h"
#include "mgen-hints.h"
#include "mgen-hints-catalog.h"
#include "mgen-verdict-cache.h"
#include "mgen2-cpu.h"
#include "mgen2-discovery.h"
#include "mgen-engine.h"
#include "mvgp-embedded-final.h"
#include "mvgp-gpu.h"
#include "mvgp-learning.h"
#include "mvgp-search-neighbors.h"
#include "mvgp-worker-config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char engine_id[] = "mvgp";
static const char engine_name[] = "mvGP";
static const char *worker_instance;
static const char *host_config_path;
static size_t host_indicator_limit, host_snapshot_limit;
static unsigned int host_compute_limit;
static atomic_bool host_config_reload_requested = false;

_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "mvGP requires a lock-free reload flag");

static bool read_host_cache_limit(const json_object *config, const char *key, size_t *limit)
{
    json_object *value;
    if(!json_object_object_get_ex(config, key, &value)) return true;
    if(!json_object_is_type(value, json_type_int) || json_object_get_int64(value) <= 0) return false;
    const uint64_t bytes = json_object_get_uint64(value);
    if(bytes > SIZE_MAX) return false;
    *limit = (size_t)bytes;
    return true;
}

static bool read_host_config(size_t *indicator_limit, size_t *snapshot_limit, unsigned int *compute_limit)
{
    *indicator_limit = 0;
    *snapshot_limit = 0;
    *compute_limit = 0;
    const char *path = host_config_path;
    json_object *config = json_object_from_file(path);
    size_t percent = 0;
    const bool valid = json_object_is_type(config, json_type_object) &&
        read_host_cache_limit(config, "indicator_cache_max_bytes", indicator_limit) &&
        read_host_cache_limit(config, "indicator_cache_snapshot_logical_max_bytes", snapshot_limit) &&
        read_host_cache_limit(config, "compute_limit_pct", &percent) && percent <= 100;
    json_object_put(config);
    if(!valid) fprintf(stderr, "mvGP cannot read its host configuration: %s\n", path);
    else *compute_limit = (unsigned int)percent;
    return valid;
}

static void apply_host_gpu_limit(unsigned int percent)
{
    if(percent == host_compute_limit) return;
    mvgp_gpu_set_compute_limit(percent ? percent : 100);
    host_compute_limit = percent;
}

static void request_host_config_reload(int signal)
{
    (void)signal;
    atomic_store_explicit(&host_config_reload_requested, true, memory_order_relaxed);
}

static bool reload_host_config(void)
{
    if(!atomic_load_explicit(&host_config_reload_requested, memory_order_relaxed) ||
       !atomic_exchange_explicit(&host_config_reload_requested, false, memory_order_relaxed)) return false;
    size_t indicator_limit, snapshot_limit;
    unsigned int compute_limit;
    if(!read_host_config(&indicator_limit, &snapshot_limit, &compute_limit)) return false;
    apply_host_gpu_limit(compute_limit);
    if(indicator_limit != host_indicator_limit) {
        lab_cache_set_host_indicator_limit(indicator_limit);
        host_indicator_limit = indicator_limit;
    }
    if(snapshot_limit != host_snapshot_limit) {
        lab_cache_set_host_snapshot_limit(snapshot_limit);
        host_snapshot_limit = snapshot_limit;
    }
    fprintf(stderr, "mvGP reloaded host configuration, indicator_cache_max_bytes=%zu "
            "indicator_cache_snapshot_logical_max_bytes=%zu compute_limit_pct=%u\n",
            host_indicator_limit, host_snapshot_limit, host_compute_limit);
    return true;
}

enum { CACHE_SLOTS = 262144, CACHE_WAYS = 4, MAX_RETRY = 20 };
enum { ACTIVITY_PARENTS = 8, COMPLEMENTARY_CHILDREN = 16, LOCAL_CHILDREN = 8 };
enum { ANNUAL_CHILDREN = 8, ANNUAL_DONORS = 8 };
enum { CPUS_PER_COHORT = 8 };
enum { BRANCH_WITNESSES = 3, BRANCH_TICKETS = 4, WIDE_SCALES = (1u << GP_SEARCH_SCALES) - 1 };
enum { SEARCH_ORDINARY, SEARCH_BROAD, SEARCH_MEDIUM, SEARCH_FINE };
enum { HINT_STRIDE = HH_EXPOSURE_STRIDE, HINT_PAIRS = (GP_MAX_OFFSPRING+HINT_STRIDE-1)/HINT_STRIDE };
enum ProposalChoice { PROPOSAL_UNIFORM, PROPOSAL_UNSUPPORTED, PROPOSAL_ORIGINAL, PROPOSAL_ALTERNATE,
                      PROPOSAL_CONSTRUCTED };
enum { ARM_OTHER, ARM_GUIDED, ARM_EXPLORE, ARM_COUNT };
enum { COMPARISON_BUDGET = 65536 };

typedef struct {
    char digest[2 * COMPARISON_BUDGET][65];
    uint8_t stages[2 * COMPARISON_BUDGET];
    unsigned int distinct, annual, reviewed, passed;
    uint64_t draws;
} ProposalIdentities;

typedef struct {
    uint64_t evaluated, sampled, full_calendar, annual_profit, annual_activity, final_reviewed, final_passed;
} ProposalOutcome;

enum { REPAIR_NONE, REPAIR_PROFIT, REPAIR_TRADES, REPAIR_DRAWDOWN };
typedef struct { uint8_t kind, year; } RepairTarget;
typedef struct CalendarJob CalendarJob;
typedef enum {
    CALENDAR_ERROR_NONE, CALENDAR_ERROR_PLAN, CALENDAR_ERROR_PLAN_RISK, CALENDAR_ERROR_SIMULATION,
    CALENDAR_ERROR_EQUITY, CALENDAR_ERROR_DRAWDOWN, CALENDAR_ERROR_TRADE_WINDOW, CALENDAR_ERROR_TRADE_AMOUNT,
    CALENDAR_ERROR_TRADE_OVERFLOW, CALENDAR_ERROR_MARGIN_OVERFLOW, CALENDAR_ERROR_UNFINISHED,
    CALENDAR_ERROR_COUNT
} CalendarError;

typedef struct {
    uint64_t reason[CALENDAR_ERROR_COUNT];
    uint64_t engine_status[LAB_EARLY_REJECTED + 1], other_engine_status;
    int last_engine_status;
    bool ran_engine;
} CalendarErrors;

enum { MODEL_ALTERNATIVES = 4 };
enum RewardRepairKind { REWARD_REPAIR_NONE, REWARD_REPAIR_RISK, REWARD_REPAIR_STRUCTURE };
enum RewardCompoundRepair {
    REWARD_COMPOUND_NONE, REWARD_COMPOUND_PROTECTION, REWARD_COMPOUND_EXIT_PERIODS, REWARD_COMPOUND_CROSS_EXIT,
    REWARD_COMPOUND_ENTRY_PERIODS, REWARD_COMPOUND_DIRECTION_CROSSOVER, REWARD_COMPOUND_EXIT_PROTECTION
};
enum DirectionTrial { DIRECTION_NONE, DIRECTION_ISOLATION, DIRECTION_CROSSOVER, DIRECTION_TRIAL_COUNT };
enum ApprovedEntryArm { APPROVED_ENTRY_NONE, APPROVED_ENTRY_CONTROL, APPROVED_ENTRY_GUIDED, APPROVED_ENTRY_ARM_COUNT };
typedef struct { char name[64]; } PtlOperator;
typedef struct {
    uint64_t shortlists[2][MODEL_ALTERNATIVES], two_pair_shortlists, pairs_selected;
    uint64_t proposed, compared, changed, local_evaluated, local_passed, final_enqueued, final_evaluated;
    uint64_t holdout_passed, blocks_measured, blocks_passed, ptl_approved, ptl_queued;
} ApprovedEntryResults;

typedef struct {
    uint64_t proposed, local_evaluated, local_passed, final[GP_GATE_COUNT], ptl_queued;
    uint64_t holdout_profit, holdout_trades, holdout_drawdown;
    uint64_t holdout_profit_samples;
    int64_t best_holdout_rejected_profit_cents;
} EntryClassResults;

static const char entry_class_crossover[] = "approved_entry_class_crossover";
static const char measured_parent_operation[] = "holdout_measured_parent_repair";
static const char entry_class_profit_repair[] = "holdout_entry_class_profit_risk_repair";
static const char holdout_drawdown_operation[] = "holdout_drawdown_risk_repair";
static const char holdout_structure_operation[] = "holdout_drawdown_exit_repair";
static const char holdout_bounded_exit_operation[] = "holdout_bounded_exit_repair";
static const char holdout_entry_timing_operation[] = "holdout_drawdown_entry_timing_repair";
static const char holdout_profit_exit_operation[] = "holdout_profit_exit_repair";
static const char reciprocal_exit_operation[] = "monte_carlo_reciprocal_exit_repair";
static const char direction_isolation[] = "approved_entry_direction_isolation";
static const char direction_crossover[] = "approved_entry_direction_crossover";

static enum DirectionTrial direction_trial(const char *operation)
{
    if(operation == direction_isolation) return DIRECTION_ISOLATION;
    if(operation == direction_crossover) return DIRECTION_CROSSOVER;
    return DIRECTION_NONE;
}

typedef struct {
    uint8_t arm;
    uint64_t lineage_proposal;
    CalendarJob *prefix;
    bool sample, annual_pair, hh_calendar_import;
    uint16_t sibling_group;
    bool blocked, branch_observed;
    char approved_execution_family[65];
    bool redundant_execution_family, entry_class_crossed;
    enum DirectionTrial direction;
    enum MvgpLearningArm model_arm;
    MvgpPtlOrigin ptl_origin;
    PtlOperator ptl_operator;
    size_t model_slot;
    uint16_t model_pair, model_parent, model_reward_parent;
    uint8_t model_lane, model_scale;
    bool model_shared, model_observed;
    enum RewardCompoundRepair model_compound_repair;
    enum RewardRepairKind model_reward_repair;
    enum ApprovedEntryArm approved_entry_arm;
    GpNeighbor model_repair_change;
    MvgpLearningTrialOutcome model_trial;
    enum MvgpSkipTag skip_tag;
    uint64_t skip_cpu_ns;
    const char *validation;
    uint16_t repair_parent;
    RepairTarget target;
} OutcomeLabel;

typedef struct {
    double best;
    uint64_t evidence[BRANCH_WITNESSES], entry_keys[BRANCH_WITNESSES];
    uint32_t stale;
    uint8_t evidence_count, seen_scales;
} BranchSearch;

typedef void (*Work)(void *, size_t);
typedef enum { WORK_COMPUTE, WORK_MARKET } WorkPlacement;
typedef struct {
    Work work;
    void *context;
    size_t count, limit;
    WorkPlacement placement;
} WorkBatch;

enum { LOCAL_CORE, REMOTE_CORE, LOCAL_SMT, REMOTE_SMT, NUMA_GROUPS };
typedef struct {
    pthread_cond_t ready;
    size_t workers, active;
} NumaGroup;

typedef struct {
    double baseline, core_rate, smt_rate;
    size_t budget;
    unsigned int batches;
    bool use_smt;
} NumaScoring;

typedef struct {
    size_t capacity, limit;
    size_t cores, local_cores, remote_cores;
    bool numa;
    double available, own, external;
    bool measured;
    unsigned int gpu_nodes;
    bool gpu_probed;
    uint64_t cpu_samples, gpu_probes;
} CpuStatus;

typedef struct Pool {
    pthread_mutex_t mutex;
    pthread_cond_t available, complete;
    pthread_t *threads, monitor;
    MvgpCpuTopology topology;
    NumaGroup groups[NUMA_GROUPS];
    struct NumaWorker *numa_workers;
    size_t group_conditions;
    size_t capacity, active, next, count, remaining, first_remaining;
    size_t first_next, tail_next;
    bool interleave;
    CpuStatus cpu;
    void (*heartbeat)(void *, CpuStatus);
    void *heartbeat_context;
    WorkBatch first, tail;
    bool stopping, monitoring;
} Pool;

typedef struct NumaWorker {
    Pool *pool;
    unsigned int group;
} NumaWorker;

typedef struct {
    uint64_t iteration, evaluated, qualified;
    GpRandom random;
    size_t count;
    GpIndividual current[GP_POPULATION];
    uint64_t search_generation;
    BranchSearch branches[GP_BRANCHES];
    GpProposalFeedback proposal_feedback;
    uint64_t first_batch_compared, first_batch_changed;
    char parent_execution_families[GP_POPULATION][65];
    uint8_t parent_ptl_origins[GP_POPULATION];
    PtlOperator parent_ptl_operators[GP_POPULATION];
} Evolution;

typedef struct {
    char magic[8], identity[65], content_sha[65];
    Evolution state;
} Checkpoint;

enum { CALENDAR_UNKNOWN, CALENDAR_DRAWDOWN_EXCEEDED, CALENDAR_DRAWDOWN_OK };

typedef struct {
    int64_t margin_cents[GP_HISTORICAL_YEARS];
    uint16_t mask;
} CalendarMargins;

typedef struct {
    double max_drawdown;
    int64_t measured_until;
    uint32_t trades[GP_HISTORICAL_YEARS];
    bool known;
    uint32_t entry_signature;
} CalendarDetail;

_Static_assert(sizeof(CalendarDetail) == offsetof(CalendarDetail, known) + sizeof(uint64_t),
               "The entry signature must fit the previous score layout");

typedef struct CalendarWindow {
    int64_t ends[GP_HISTORICAL_YEARS];
    int64_t profit_target[GP_HISTORICAL_YEARS];
    int min_trades[GP_HISTORICAL_YEARS];
    size_t years, bars;
    uint16_t available_years;
    int first_year;
    LabCachedMarket *cache;
} CalendarWindow;

_Static_assert(GP_HISTORICAL_YEARS <= 16, "Calendar year mask capacity");

enum { REVIEW_NEW = 0, REVIEW_DONE = 1, REVIEW_LOCAL_PASSED = 2 };
_Static_assert(sizeof(bool) == sizeof(uint8_t), "Keep the on-disk review state one byte");

typedef struct {
    GpIndividual candidate;
    uint64_t hash, last_used;
    uint8_t review_state;
    bool has_floor;
    uint8_t development_years_passed;
    uint8_t calendar_state;
    float minimum_profit_rate;
    GpTrainingGates training;
    uint64_t development_shortfall_cents;
    int64_t worst_calendar_cents;
    CalendarMargins annual;
    CalendarDetail calendar_detail;
} EvaluationCache;

typedef struct {
    char magic[8], checksum[65], identity[65];
    uint64_t iteration;
    EvaluationCache entries[CACHE_SLOTS];
} ScoreSnapshot;

typedef struct {
    const char *input, *output;
    uint64_t seed, generations;
    EvaluationCache best;
    bool selected;
} FoldRefit;

enum { REWARD_PARENTS = 32, HOLDOUT_REPAIR_PARENT_SLOT = REWARD_PARENTS + 1,
       HOLDOUT_ENTRY_REPAIR_BASE = REWARD_PARENTS + 3,
       HOLDOUT_DRAWDOWN_ENTRY_BASE = HOLDOUT_ENTRY_REPAIR_BASE + GP_ENTRY_BRANCHES,
       HOLDOUT_STRUCTURE_ENTRY_BASE = HOLDOUT_DRAWDOWN_ENTRY_BASE + GP_ENTRY_BRANCHES };

typedef struct {
    int64_t margin;
    bool known, eligible;
} HintFamilyBaseline;

typedef struct {
    GpGenome genome;
    int64_t cents;
    char key[65];
} RewardParent;

typedef struct {
    unsigned int count;
    RewardParent parents[REWARD_PARENTS];
    double blocks_drawdown[REWARD_PARENTS];
    uint64_t families[REWARD_PARENTS];
    double development_profit_ratio[REWARD_PARENTS];
    char execution_families[REWARD_PARENTS][65];
    RewardParent holdout_repair;
    uint32_t entry_signatures[REWARD_PARENTS];
} RewardParents;

typedef struct {
    RewardParent parent;
    EvaluationCache local_score;
    uint64_t family;
    char stopped_at[21];
    double drawdown;
    uint16_t floor_bp, cap_bp;
} HoldoutDrawdownRepair;

typedef struct {
    uint64_t reviewed, passed_holdout, reached_blocks, approved;
} HoldoutRepairResults;

typedef struct {
    uint64_t proposed, local_evaluated, local_passed, ptl_queued;
    uint64_t development_drawdown, development_profit, development_trades;
    HoldoutRepairResults final;
} DirectionRepairResults;

typedef struct {
    uint32_t members[REWARD_PARENTS];
    unsigned int count;
} RewardGroups;

enum { REWARD_SIGNAL_BARS = 512, REWARD_SIGNAL_CACHE = 2 * REWARD_PARENTS };

typedef struct {
    GpGenome entry;
    uint64_t signals[REWARD_SIGNAL_BARS / 32];
    bool ready;
} RewardEntrySample;

typedef struct {
    RewardEntrySample rows[REWARD_SIGNAL_CACHE];
    unsigned int next, measured, groups;
    unsigned int holdout_novel_entries, holdout_novel_times;
} RewardEntrySamples;

typedef struct {
    LabMemoryPressure memory;
    RewardParents rewards;
    RewardEntrySamples reward_entries;
    HoldoutDrawdownRepair holdout_drawdown_repairs[GP_ENTRY_BRANCHES];
    HoldoutDrawdownRepair holdout_structure_repairs[GP_ENTRY_BRANCHES];
    unsigned int restored_holdout_parents;
    bool holdout_parents_dirty;
    uint64_t reward_holdout_drawdown_risk_repairs;
    HoldoutRepairResults holdout_profit_results, holdout_drawdown_results;
    HoldoutRepairResults holdout_bounded_exit_results;
    uint64_t holdout_bounded_exit_proposed, holdout_bounded_exit_local;
    HoldoutRepairResults entry_drawdown_results[GP_ENTRY_BRANCHES];
    HoldoutRepairResults entry_structure_results[GP_ENTRY_BRANCHES];
    HoldoutRepairResults entry_timing_results[GP_ENTRY_BRANCHES];
    uint64_t entry_timing_proposed[GP_ENTRY_BRANCHES], entry_timing_local_passed[GP_ENTRY_BRANCHES];
    uint64_t measured_parent_proposed, measured_parent_local, measured_parent_reviewed, measured_parent_approved;
    uint64_t holdout_bootstrap_proposed;
    uint64_t alternative_entry_parents_retained[GP_ENTRY_BRANCHES];
    DirectionRepairResults direction_repairs[DIRECTION_TRIAL_COUNT - 1][2];
    uint64_t entry_drawdown_retained[GP_ENTRY_BRANCHES], entry_drawdown_conflicts[GP_ENTRY_BRANCHES];
    uint64_t entry_structure_retained[GP_ENTRY_BRANCHES];
    RewardParent entry_profit_repairs[GP_ENTRY_BRANCHES];
    uint64_t entry_profit_retained[GP_ENTRY_BRANCHES];
    ApprovedEntryResults approved_entry_results[APPROVED_ENTRY_ARM_COUNT];
    EntryClassResults entry_classes[GP_ENTRY_BRANCHES][2];
    unsigned int entry_class_donor_count[GP_ENTRY_BRANCHES];
    uint64_t reward_entry_period_pairs;
    char reward_path[PATH_MAX];
    uint64_t reward_children, reward_risk_repairs, reward_structural_repairs, reward_entry_repairs;
    uint64_t reward_upward_risk_repairs, reward_holdout_risk_repairs;
    uint64_t reward_protection_repairs, reward_exit_period_repairs, reward_cross_exit_repairs;
    uint64_t reward_channel_exit_repairs, reward_reciprocal_exit_repairs;
    uint64_t reward_exit_mutations_described;
    uint64_t reward_alternative_entry_children;
    uint64_t reward_structure_model_compared, reward_structure_model_changed;
    uint64_t reward_structure_blocks_ranked, reward_structure_blocks_changed;
    uint64_t reward_structure_local_passed, reward_structure_local_incomplete, reward_structure_duplicate;
    uint64_t reward_repair_reviewed, reward_repair_mc, reward_repair_passed;
    uint64_t reward_structural_reviewed, reward_structural_mc, reward_structural_passed;
    uint64_t reward_repair_drawdown, reward_repair_profit[GP_HISTORICAL_YEARS], reward_repair_trades[GP_HISTORICAL_YEARS];
    double reward_repair_best_blocks;
    CpuStatus cpu;
    MgenHints hints;
    GpHintBook hh_book;
    bool live_hints, hh_best_known, hh_best_eligible;
    int64_t hh_best_margin;
    uint64_t hint_pairs, guided_eligible, local_eligible;
    uint64_t clock, used, restored, hits, misses, evictions, training_replays_saved;
    uint64_t parent_families, largest_parent_family, immigrants, cross_family, score_tasks, score_folds;
    uint64_t execution_family_parents_excluded;
    size_t robust_families, robust_promotions;
    uint64_t local_neighbors, annual_shortfalls_measured;
    uint64_t calendar_scores_computed, calendar_scores_reused, calendar_score_errors, calendar_prefix_replays_saved;
    CalendarErrors calendar_errors;
    uint64_t final_skipped_known, final_skipped_pending;
    uint64_t final_admitted, final_pruned_annual, final_pruned_drawdown;
    unsigned int calendar_parents_last, calendar_drawdown_rejected_last;
    unsigned int calendar_years;
    int calendar_first_year, calendar_last_year;
    int64_t best_parent_worst_year_cents;
    uint64_t mutated_children, complementary_children;
    uint64_t annual_pair_compared, annual_pair_children, annual_pair_profiled, annual_pair_passed;
    ProposalOutcome outcomes[ARM_COUNT];
    ProposalIdentities *identities;
    EvaluationCache *score_entries;
    char (*plan_keys)[65];
    uint64_t outcome_start;
    double cpu_start;
    uint64_t first_accepted_ns, construction_compared, construction_promoted, repair_promoted;
    uint64_t annual_profile_errors;
    uint8_t cache_arm[CACHE_SLOTS], parent_arm[GP_POPULATION];
    bool has_closest;
    CalendarMargins closest;
    int64_t closest_targets[GP_HISTORICAL_YEARS];
    char closest_digest[65];
    uint64_t search_children[4], medium_promotions, fine_promotions, branch_reopens;
    uint8_t broad_turn[GP_BRANCHES];
    uint16_t proposed_scale_pairs[GP_BRANCHES];
    uint64_t search_generation;
    unsigned int broad_branches, medium_branches, fine_branches, sampled_scales;
    unsigned int dominant_entry, dominant_branch, population_size, occupied_branches;
    size_t cohorts_last, offspring_last;
    unsigned int planned_focus, focused_children_last, focused_branches_last, peak_branch_focus;
    unsigned int local_entry_rules, complementary_entry_rules;
    MgenRejectionStats final_stats;
    uint64_t additional_reviews, additional_passed;
    GpDiscovery *discovery;
    FoldRefit *refit;
    MgenVerdictCache *verdict_cache;
    double breed_ms, score_ms, rank_ms, validate_ms, calendar_ms, final_wait_ms;
    double scoring_commission_per_side;
    double proposal_commission;
    uint64_t final_pruned_trades;
    const char *rules_sha256, *generation;
    const GpContract *contract;
    bool explicit_seed;
    GpStudyGenerator study_generator;
    uint64_t search_seed;
    uint64_t proposals[PROPOSAL_CONSTRUCTED + 1], fee_decisive, first_batch_compared, first_batch_changed;
    GpProposalEconomics *economics;
    json_object *persistence;
    NumaScoring numa_scoring;
    MvgpLearning *learning;
    uint64_t hh_family_scored[GP_BRANCHES][3], hh_family_shared[GP_BRANCHES][3];
    HintFamilyBaseline hh_family_baselines[GP_BRANCHES][3];
    uint64_t hh_family_representatives;
    unsigned int hh_large_families;
} Metrics;

static DirectionRepairResults *direction_result(Metrics *metrics, enum DirectionTrial trial, uint16_t side)
{
    return trial >= DIRECTION_ISOLATION && trial < DIRECTION_TRIAL_COUNT && side < 2 ?
        &metrics->direction_repairs[trial - DIRECTION_ISOLATION][side] : NULL;
}

static GpPhaseWork genetic_work;

typedef struct {
    const GpContract *contract;
    const GpMarket *market;
    GpIndividual *items;
    OutcomeLabel *labels;
    const CalendarWindow *calendar;
    EvaluationCache *scores;
    const Metrics *metrics;
    const Evolution *model_parents;
    size_t indices[GP_MAX_MEMBERS];
    MgenFinalVerdict verdicts[GP_MAX_MEMBERS];
    json_object *rejection_diagnostics[GP_MAX_MEMBERS];
    GpFinalPlan plans[GP_MAX_MEMBERS];
    char final_keys[GP_MAX_MEMBERS][65];
    GpTrainingGates training[GP_MAX_MEMBERS];
    float minimum_profit_rate[GP_MAX_OFFSPRING];
} Batch;

static bool large_hint_family(const Metrics *metrics, const GpGenome *genome)
{
    return metrics->hh_family_scored[gp_genome_branch(genome)][genome->direction] >= GP_POPULATION;
}

typedef struct {
    atomic_uint next, completed;
    atomic_uint_fast64_t skip_fold_ns;
    atomic_bool skip_clock_error;
    GpScoreFold folds[GP_MAX_FOLDS];
} ScoreJob;

typedef struct {
    Batch *batch;
    size_t first, count;
    double *scoring_commission_sample;
    GpDiscovery *discovery;
    atomic_size_t tasks;
    ScoreJob jobs[GP_MAX_OFFSPRING];
} ScoreQueue;

typedef struct { uint8_t branch, category, lane, turn; } SearchTicket;

typedef struct {
    uint16_t parent, donor;
    const char *operation, *hint_donor, *reward_parent;
    uint16_t reward_parent_slot;
    enum RewardRepairKind reward_repair;
    enum RewardCompoundRepair compound_repair;
    enum ApprovedEntryArm approved_entry_arm;
    uint8_t approved_entry_shortlist_size, approved_entry_pair_count;
    GpNeighbor repair_change;
    bool repair_model_compared, repair_model_selected, repair_model_control, repair_model_changed,
        repair_blocks_ranked, repair_blocks_changed, alternative_entry_parent;
} GpAncestry;

enum { GP_BREED_STREAMS = 5 };
typedef struct {
    uint64_t root,elapsed,cpu_ns,ends[GP_BREED_STREAMS],pair_root,pair_end,design_index;
    double donor_probability;
    char hh_attempt_id[37];
    unsigned int wave,retry,slot,pair_slot,variants;
    bool enabled,has_pair,design,shared_build,hint,cpu_measured,halton;
} GpDrawTrace;

typedef struct {
    unsigned int parent, donors[ANNUAL_DONORS], count;
    RepairTarget target;
} AnnualMating;

typedef struct {
    GpNeighbor choice;
    MvgpLearningRow row;
    uint64_t parent_random_end;
    unsigned int parent;
    unsigned int category;
    enum MvgpLearningArm arm;
    enum MvgpSkipTag skip_tag;
    uint64_t skip_cpu_ns;
    uint16_t trial_peer;
    bool ready, trial, trial_secondary;
} ModelNeighbor;

typedef struct {
    const Evolution *state;
    const RewardParents *rewards;
    const GpProposalEconomics *economics;
    const CalendarWindow *calendar;
    const GpContract *contract;
    unsigned int family[GP_POPULATION], members[GP_POPULATION], offsets[GP_POPULATION + 1];
    unsigned int families, adaptive_slots, attempt, wave, cohort_count;
    unsigned int annual_parents[LOCAL_CHILDREN], annual_count;
    AnnualMating matings[ANNUAL_CHILDREN];
    unsigned int mating_count, mating_slots, first_slot;
    unsigned int branch_parents[GP_BRANCHES][BRANCH_WITNESSES], parent_count[GP_BRANCHES];
    uint64_t branch_families[GP_BRANCHES][BRANCH_WITNESSES];
    int64_t merit[GP_BRANCHES][BRANCH_WITNESSES];
    const EvaluationCache *scores[GP_POPULATION];
    SearchTicket tickets[BRANCH_TICKETS * GP_BRANCHES];
    SearchTicket scheduled[GP_POPULATION];
    uint8_t category[GP_POPULATION], scale[GP_POPULATION], proposal[GP_POPULATION], generated[GP_POPULATION];
    GpAncestry ancestry[GP_POPULATION];
    uint16_t repair_parent[GP_POPULATION];
    RepairTarget targets[GP_POPULATION];
    unsigned int activity_parents[GP_POPULATION], activity_count, complementary_slots;
    float activity[GP_POPULATION];
    bool cross_family[GP_POPULATION], mutated[GP_POPULATION];
    bool fee_decisive[GP_POPULATION];
    unsigned int constructor_slot, partner_slot;
    bool sibling_ready;
    GpGenome sibling;
    ModelNeighbor *planned_neighbors;
    EvaluationCache *score_cache;
    MgenVerdictCache *verdict_cache;
    const MvgpLearningModel *reward_model;
    const HoldoutDrawdownRepair *holdout_drawdown_repairs;
    const HoldoutDrawdownRepair *holdout_structure_repairs;
    const RewardParent *entry_profit_repairs;
    unsigned int approved_entry_classes;
    unsigned int holdout_novel_entries;
    RewardGroups reward_groups;
    uint32_t reward_entry_alternatives;
    unsigned int entry_class_donors[3][GP_ENTRY_BRANCHES][MODEL_ALTERNATIVES];
    unsigned int entry_class_count[3][GP_ENTRY_BRANCHES];
    unsigned int reward_exit_alternate;
    bool approved_execution_family, reward_exit_leading, reward_exit_crossable;
    bool trace;
    GpDrawTrace draws[GP_POPULATION];
    uint64_t seeds[GP_POPULATION];
    GpGenome offspring[GP_POPULATION];
} Breeding;

volatile sig_atomic_t gp_stopping;

static void stop(int signal)
{
    (void)signal;
    gp_stopping = 1;
}

static bool dispatch_first(const Pool *pool)
{
    const bool tail_turn = pool->interleave && pool->cpu.limit > 1 &&
        pool->next % 4 == 1 && pool->tail_next < pool->tail.count;
    return pool->first_next < pool->first.count && !tail_turn;
}

static bool work_available(const Pool *pool)
{
    size_t limit = pool->cpu.limit;
    if(pool->first.limit && limit > pool->first.limit) limit = pool->first.limit;
    if(!limit && gp_stopping) limit = 1;
    return pool->next < pool->count && pool->active < limit;
}

static unsigned int preferred_group(const Pool *pool, bool first)
{
    static const unsigned int order[][NUMA_GROUPS] = {
        [WORK_COMPUTE] = {REMOTE_CORE, LOCAL_CORE, REMOTE_SMT, LOCAL_SMT},
        [WORK_MARKET] = {LOCAL_CORE, REMOTE_CORE, LOCAL_SMT, REMOTE_SMT},
    };
    const WorkPlacement placement = first ? pool->first.placement : pool->tail.placement;
    for(size_t i = 0; i < NUMA_GROUPS; i++) {
        const unsigned int index = order[placement][i];
        if(pool->groups[index].active < pool->groups[index].workers) return index;
    }
    return NUMA_GROUPS;
}

static void wake_workers(Pool *pool)
{
    if(pool->topology.asymmetric) {
        if(work_available(pool)) {
            const unsigned int group = preferred_group(pool, dispatch_first(pool));
            if(group < NUMA_GROUPS) pthread_cond_signal(&pool->groups[group].ready);
        }
        return;
    }
    pthread_cond_broadcast(&pool->available);
}

static void *monitor_cpu(void *context)
{
    Pool *pool = context;
    Mgen2CpuBudget budget = {0};
    pthread_setname_np(pthread_self(), "mvgp-capacity");
    for(;;) {
        const size_t limit = mgen2_cpu_limit(&budget, pool->capacity);
        pthread_mutex_lock(&pool->mutex);
        const size_t previous = pool->cpu.limit;
        pool->cpu = (CpuStatus){.capacity = pool->capacity, .limit = limit, .available = budget.available,
                                .cores = pool->cpu.cores, .numa = pool->topology.asymmetric,
                                .local_cores = pool->topology.local_cores, .remote_cores = pool->topology.remote_cores,
                                .own = budget.own, .external = budget.external, .measured = budget.measured,
                                .gpu_nodes = budget.gpu_nodes, .gpu_probed = budget.gpu_probed,
                                .cpu_samples = budget.cpu_samples, .gpu_probes = budget.gpu_probes};
        bool stopping = pool->stopping;
        if(limit > previous || gp_stopping) wake_workers(pool);
        pthread_cond_signal(&pool->complete);
        pthread_mutex_unlock(&pool->mutex);
        if(stopping) break;
        const struct timespec interval = {.tv_sec = 1};
        clock_nanosleep(CLOCK_MONOTONIC, 0, &interval, NULL);
    }
    mgen2_cpu_close(&budget);
    return NULL;
}

static CpuStatus cpu_status(Pool *pool)
{
    pthread_mutex_lock(&pool->mutex);
    CpuStatus status = pool->cpu;
    pthread_mutex_unlock(&pool->mutex);
    return status;
}

static void *run_worker(Pool *pool, unsigned int group)
{
    pthread_cond_t *ready = &pool->available;
    NumaGroup *lane = pool->topology.asymmetric ? &pool->groups[group] : NULL;
    if(lane) ready = &lane->ready;
    pthread_mutex_lock(&pool->mutex);
    while(!pool->stopping) {
        const bool first = dispatch_first(pool);
        if(!work_available(pool)
           || (lane && preferred_group(pool, first) != group)
        ) {
            pthread_cond_wait(ready, &pool->mutex);
            continue;
        }
        pool->active++;
        pool->next++;
        const WorkBatch batch = first ? pool->first : pool->tail;
        const size_t offset = first ? pool->first_next++ : pool->tail_next++;
        if(lane) {
            lane->active++;
            wake_workers(pool);
        }
        pthread_mutex_unlock(&pool->mutex);
        batch.work(batch.context, offset);
        pthread_mutex_lock(&pool->mutex);
        pool->active--;
        if(lane) {
            lane->active--;
            wake_workers(pool);
        }
        const bool first_done = first && --pool->first_remaining == 0;
        if(--pool->remaining == 0 || first_done) pthread_cond_signal(&pool->complete);
    }
    pthread_mutex_unlock(&pool->mutex);
    return NULL;
}

static void *work_loop(void *context)
{
    return run_worker(context, 0);
}

static void *numa_work_loop(void *context)
{
    NumaWorker *worker = context;
    return run_worker(worker->pool, worker->group);
}

static bool prepare_numa_pool(Pool *pool)
{
    if(!pool->topology.asymmetric) return true;
    pool->numa_workers = calloc(pool->topology.count, sizeof(*pool->numa_workers));
    if(!pool->numa_workers) return false;
    for(; pool->group_conditions < NUMA_GROUPS; pool->group_conditions++)
        if(pthread_cond_init(&pool->groups[pool->group_conditions].ready, NULL) != 0) return false;
    for(size_t i = 0; i < pool->topology.count; i++) {
        const MvgpCpu *cpu = &pool->topology.cpus[i];
        const unsigned int group = cpu->primary ? (cpu->memory_local ? LOCAL_CORE : REMOTE_CORE)
                                               : (cpu->memory_local ? LOCAL_SMT : REMOTE_SMT);
        pool->groups[group].workers++;
        pool->numa_workers[i] = (NumaWorker){pool, group};
    }
    return true;
}

static void destroy_pool(Pool *pool)
{
    pthread_mutex_lock(&pool->mutex);
    pool->stopping = true;
    pthread_cond_broadcast(&pool->available);
    for(size_t i = 0; i < pool->group_conditions; i++) pthread_cond_broadcast(&pool->groups[i].ready);
    pthread_mutex_unlock(&pool->mutex);
    if(pool->monitoring) pthread_join(pool->monitor, NULL);
    for(size_t i = 0; i < pool->capacity; i++) pthread_join(pool->threads[i], NULL);
    free(pool->threads);
    for(size_t i = 0; i < pool->group_conditions; i++) pthread_cond_destroy(&pool->groups[i].ready);
    free(pool->numa_workers);
    mvgp_cpu_topology_close(&pool->topology);
    pthread_cond_destroy(&pool->available);
    pthread_cond_destroy(&pool->complete);
    pthread_mutex_destroy(&pool->mutex);
}

static bool create_pool(Pool *pool, size_t fixed)
{
    if(pthread_mutex_init(&pool->mutex, NULL) != 0) return false;
    if(pthread_cond_init(&pool->available, NULL) != 0) {
        pthread_mutex_destroy(&pool->mutex);
        return false;
    }
    if(pthread_cond_init(&pool->complete, NULL) != 0) {
        pthread_cond_destroy(&pool->available);
        pthread_mutex_destroy(&pool->mutex);
        return false;
    }
    if(!fixed && (!mvgp_cpu_topology_read(&pool->topology) || !prepare_numa_pool(pool))) {
        destroy_pool(pool);
        return false;
    }
    pool->cpu.cores = pool->topology.cores;
    const size_t cpus = fixed ? fixed : pool->topology.count;
    pool->cpu.capacity = cpus;
    pool->cpu.limit = fixed;
    pool->threads = calloc(cpus, sizeof(*pool->threads));
    if(pool->threads) {
        while(pool->capacity < cpus) {
            const size_t i = pool->capacity;
            int status;
            if(pool->topology.asymmetric)
                status = mvgp_cpu_start(&pool->threads[i], &pool->topology.cpus[i], numa_work_loop, &pool->numa_workers[i]);
            else
                status = pthread_create(&pool->threads[i], NULL, work_loop, pool);
            if(status != 0) break;
            pool->capacity++;
        }
    }
    if(fixed && pool->capacity == cpus) return true;
    if(!fixed && cpus && pool->capacity == cpus && pthread_create(&pool->monitor, NULL, monitor_cpu, pool) == 0) {
        pool->monitoring = true;
        return true;
    }
    destroy_pool(pool);
    return false;
}

static void wait_for_work(Pool *pool)
{
    pthread_cond_wait(&pool->complete, &pool->mutex);
    if(pool->heartbeat && !gp_stopping) {
        const CpuStatus cpu = pool->cpu;
        pthread_mutex_unlock(&pool->mutex);
        pool->heartbeat(pool->heartbeat_context, cpu);
        pthread_mutex_lock(&pool->mutex);
    }
}

static void run_first_with_tail(Pool *pool, WorkBatch first, WorkBatch tail, bool interleave)
{
    if(!first.count && !tail.count) return;
    pthread_mutex_lock(&pool->mutex);
    pool->first = first;
    pool->tail = tail;
    pool->first_remaining = first.count;
    pool->next = 0;
    pool->first_next = pool->tail_next = 0;
    pool->interleave = interleave;
    pool->count = pool->remaining = first.count + tail.count;
    wake_workers(pool);
    while(pool->first_remaining) wait_for_work(pool);
    pthread_mutex_unlock(&pool->mutex);
}

static void wait_for_tail(Pool *pool)
{
    pthread_mutex_lock(&pool->mutex);
    while(pool->remaining) wait_for_work(pool);
    pthread_mutex_unlock(&pool->mutex);
}

static void run_placed_batch(Pool *pool, Work work, void *context, size_t count, WorkPlacement placement)
{
    run_first_with_tail(pool, (WorkBatch){.work = work, .context = context, .count = count, .placement = placement},
                        (WorkBatch){0}, false);
}

static void run_batch(void *pool, Work work, void *context, size_t count)
{
    run_placed_batch(pool, work, context, count, WORK_COMPUTE);
}

static uint64_t bytes_key(const void *data, size_t size)
{
    const unsigned char *bytes = data;
    uint64_t hash = UINT64_C(14695981039346656037);
    for(size_t i = 0; i < size; i++) hash = (hash ^ bytes[i]) * UINT64_C(1099511628211);
    return hash;
}

static bool same_genome(const GpGenome *a, const GpGenome *b)
{
    return memcmp(a, b, sizeof(*a)) == 0;
}

static bool reward_better(int64_t cents, double drawdown, double development_ratio, bool approved,
                          int64_t other_cents, double other_drawdown, double other_development_ratio, bool other_approved,
                          const GpContract *contract)
{
    if(approved != other_approved) return approved;
    if(!drawdown || !other_drawdown)
        return drawdown != other_drawdown ? drawdown > other_drawdown : cents > other_cents;
    const double limit = contract->risk.max_drawdown_pct;
    const double scale = fmin(1, limit / drawdown);
    const double other_scale = fmin(1, limit / other_drawdown);
    const long double profit_at_limit = (long double)cents * scale;
    const long double other_profit_at_limit = (long double)other_cents * other_scale;
    const int64_t target = contract->holdout_profit_cents;
    if(target > 0) {
        const long double holdout_ratio = profit_at_limit / target;
        const long double other_holdout_ratio = other_profit_at_limit / target;
        const long double margin = development_ratio > 0 ? fminl(holdout_ratio, development_ratio * scale) : holdout_ratio;
        const long double other_margin = other_development_ratio > 0 ?
            fminl(other_holdout_ratio, other_development_ratio * other_scale) : other_holdout_ratio;
        if(!approved && limit > 0) {
            const long double deficit = fmaxl(0, (long double)drawdown / limit - 1) + fmaxl(0, 1 - margin);
            const long double other_deficit = fmaxl(0, (long double)other_drawdown / limit - 1) +
                fmaxl(0, 1 - other_margin);
            if(deficit != other_deficit) return deficit < other_deficit;
        }
        const bool plausible = margin >= 1;
        const bool other_plausible = other_margin >= 1;
        if(plausible != other_plausible) return plausible;
        if(plausible && drawdown != other_drawdown) return drawdown < other_drawdown;
        if(margin != other_margin) return margin > other_margin;
    }
    return profit_at_limit != other_profit_at_limit ? profit_at_limit > other_profit_at_limit : drawdown < other_drawdown;
}

static bool reward_beats_slot(const RewardParents *book, unsigned int slot, int64_t cents, double drawdown,
                              double development_ratio, bool approved, const GpContract *contract)
{
    return reward_better(cents, drawdown, development_ratio, approved, book->parents[slot].cents,
                         book->blocks_drawdown[slot], book->development_profit_ratio[slot],
                         book->execution_families[slot][0] != '\0', contract);
}

static bool reward_matches_outcome(const RewardParents *book, unsigned int slot, int64_t cents, double drawdown)
{
    return !book->execution_families[slot][0] && book->blocks_drawdown[slot] == drawdown &&
           book->parents[slot].cents == cents;
}

static RewardGroups group_reward_outcomes(const RewardParents *book)
{
    RewardGroups groups = {0};
    for(unsigned int i = 0; i < book->count; i++) {
        unsigned int group = groups.count;
        const double drawdown = book->blocks_drawdown[i];
        if(!book->execution_families[i][0] && drawdown > 0) {
            for(unsigned int j = 0; j < groups.count; j++) {
                const unsigned int first = (unsigned int)__builtin_ctz(groups.members[j]);
                if(reward_matches_outcome(book, first, book->parents[i].cents, drawdown)) {
                    group = j;
                    break;
                }
            }
        }
        groups.members[group] |= UINT32_C(1) << i;
        if(group == groups.count) groups.count++;
    }
    return groups;
}

static bool same_entry(const GpGenome *a, const GpGenome *b);
static unsigned int entry_class(const GpGenome *genome);

static uint32_t reward_entry_members(const RewardParents *book, const GpGenome *genome)
{
    uint32_t members = 0;
    for(unsigned int i = 0; i < book->count; i++) {
        if(same_entry(genome, &book->parents[i].genome)) members |= UINT32_C(1) << i;
    }
    return members;
}

static uint32_t repeated_reward_entries(const RewardParents *book, uint32_t members)
{
    uint32_t representatives = 0, repeated = 0;
    for(; members; members &= members - 1u) {
        const unsigned int slot = (unsigned int)__builtin_ctz(members);
        const uint32_t bit = UINT32_C(1) << slot;
        const uint32_t signature = book->entry_signatures[slot];
        for(uint32_t earlier = representatives; earlier; earlier &= earlier - 1u) {
            const unsigned int previous = (unsigned int)__builtin_ctz(earlier);
            if(signature != book->entry_signatures[previous]) continue;
            if(!signature && !same_entry(&book->parents[slot].genome, &book->parents[previous].genome)) continue;
            repeated |= bit;
            break;
        }
        representatives |= bit & ~repeated;
    }
    return repeated;
}

static uint32_t reward_entry_representatives(const RewardParents *book)
{
    uint32_t remaining = book->count ? UINT32_MAX >> (REWARD_PARENTS - book->count) : 0;
    uint32_t representatives = 0;
    while(remaining) {
        const unsigned int slot = (unsigned int)__builtin_ctz(remaining);
        representatives |= UINT32_C(1) << slot;
        remaining &= ~reward_entry_members(book, &book->parents[slot].genome);
    }
    return representatives;
}


static bool rank_reward_parent(RewardParents *book, const GpGenome *genome, int64_t cents,
                               uint64_t family, double drawdown, double development_ratio,
                               const char *execution_family, uint32_t entry_signature, const GpContract *contract)
{
    uint32_t duplicates = 0;
    const bool approved = execution_family && execution_family[0];
    for(unsigned int i = 0; i < book->count; i++) {
        const RewardParent *other = &book->parents[i];
        const double other_drawdown = book->blocks_drawdown[i];
        const bool other_approved = book->execution_families[i][0] != '\0';
        const bool same_family = family && book->families[i] == family;
        const bool same_execution = approved && !strcmp(book->execution_families[i], execution_family);
        const bool same_formula = same_genome(genome, &other->genome);
        if(!same_formula && !same_execution &&
           !(drawdown && other_drawdown && !(approved && other_approved) &&
             (same_family || !memcmp(genome, &other->genome, offsetof(GpGenome, risk_bp))))) continue;
        if(!reward_beats_slot(book, i, cents, drawdown, development_ratio, approved, contract)) return false;
        duplicates |= UINT32_C(1) << i;
    }
    const uint32_t entry_members = reward_entry_members(book, genome) & ~duplicates;
    const bool entry_at_capacity = __builtin_popcount(entry_members) >= REWARD_PARENTS / 2;
    uint32_t replaceable = entry_at_capacity ? entry_members : 0;
    bool must_improve = entry_at_capacity;
    if(!duplicates && approved && book->count == REWARD_PARENTS &&
       book->execution_families[REWARD_PARENTS - 1][0]) {
        const unsigned int kind = entry_class(genome);
        uint32_t classes[GP_ENTRY_BRANCHES] = {0}, protected_slots = 0;
        for(unsigned int i = 0; i < book->count; i++)
            classes[entry_class(&book->parents[i].genome)] |= UINT32_C(1) << i;
        for(unsigned int i = 0; i < GP_ENTRY_BRANCHES; i++)
            if(i != kind && !(classes[i] & (classes[i] - 1u))) protected_slots |= classes[i];
        const uint32_t repeated = !entry_members ? ~reward_entry_representatives(book) & ~protected_slots : 0;
        if(!classes[kind]) {
            replaceable = ~protected_slots;
            must_improve = false;
        } else if(repeated) {
            replaceable = repeated;
            must_improve = false;
        } else if(!replaceable && (protected_slots & (UINT32_C(1) << (REWARD_PARENTS - 1)))) {
            replaceable = ~protected_slots;
            must_improve = true;
        }
    }
    if(!duplicates && !approved && drawdown > 0 && book->count == REWARD_PARENTS) {
        const RewardGroups groups = group_reward_outcomes(book);
        uint32_t same_outcome = 0, redundant = 0;
        for(unsigned int i = 0; i < groups.count; i++) {
            const uint32_t members = groups.members[i];
            const unsigned int first = (unsigned int)__builtin_ctz(members);
            if(reward_matches_outcome(book, first, cents, drawdown)) {
                same_outcome = members;
                break;
            }
            if(members & (members - 1)) redundant |= members;
        }
        if(same_outcome) {
            replaceable = entry_at_capacity ? entry_members & same_outcome : same_outcome;
            if(!replaceable) return false;
            must_improve = true;
        } else if(!entry_at_capacity) {
            replaceable = redundant;
        }
    }
    if(replaceable) {
        const unsigned int weakest = (unsigned int)(sizeof(unsigned int) * CHAR_BIT - 1u) -
            (unsigned int)__builtin_clz(replaceable);
        if(must_improve && !reward_beats_slot(book, weakest, cents, drawdown, development_ratio, approved, contract))
            return false;
        duplicates |= UINT32_C(1) << weakest;
    }
    if(duplicates) {
        unsigned int kept = 0;
        for(unsigned int i = 0; i < book->count; i++) {
            if(duplicates & (UINT32_C(1) << i)) continue;
            book->parents[kept] = book->parents[i];
            book->blocks_drawdown[kept] = book->blocks_drawdown[i];
            book->families[kept] = book->families[i];
            book->development_profit_ratio[kept] = book->development_profit_ratio[i];
            book->entry_signatures[kept] = book->entry_signatures[i];
            memmove(book->execution_families[kept], book->execution_families[i],
                    sizeof(*book->execution_families));
            kept++;
        }
        book->count = kept;
    }
    unsigned int slot = 0;
    while(slot < book->count &&
          !reward_beats_slot(book, slot, cents, drawdown, development_ratio, approved, contract))
        slot++;
    if(slot == REWARD_PARENTS) return false;
    const unsigned int end = book->count < REWARD_PARENTS ? book->count++ : REWARD_PARENTS - 1;
    memmove(&book->parents[slot + 1], &book->parents[slot], (end - slot) * sizeof(RewardParent));
    memmove(&book->blocks_drawdown[slot + 1], &book->blocks_drawdown[slot], (end - slot) * sizeof(*book->blocks_drawdown));
    memmove(&book->families[slot + 1], &book->families[slot], (end - slot) * sizeof(*book->families));
    memmove(&book->development_profit_ratio[slot + 1], &book->development_profit_ratio[slot],
            (end - slot) * sizeof(*book->development_profit_ratio));
    memmove(&book->entry_signatures[slot + 1], &book->entry_signatures[slot],
            (end - slot) * sizeof(*book->entry_signatures));
    memmove(&book->execution_families[slot + 1], &book->execution_families[slot],
            (end - slot) * sizeof(*book->execution_families));
    RewardParent *entry = &book->parents[slot];
    entry->genome = *genome;
    entry->cents = cents;
    book->blocks_drawdown[slot] = drawdown;
    book->families[slot] = family;
    book->development_profit_ratio[slot] = development_ratio;
    book->entry_signatures[slot] = entry_signature;
    memset(book->execution_families[slot], 0, sizeof(*book->execution_families));
    if(execution_family) memcpy(book->execution_families[slot], execution_family, sizeof(*book->execution_families));
    gp_sha256(genome, sizeof(*genome), entry->key);
    return true;
}

static bool reward_parents_file(const char *path, RewardParents *book, bool save)
{
    struct { char digest[65]; RewardParents book; } file = {0};
    if(save) {
        file.book = *book;
        gp_sha256(&file.book, sizeof(file.book), file.digest);
        return gp_write_cache_atomic(path, &file, sizeof(file));
    }
    FILE *input=mgen_cache_fopen(path);
    if(!input) return errno == ENOENT;
    const size_t header = sizeof(file) - sizeof(file.book);
    const size_t legacy_size = header + offsetof(RewardParents, blocks_drawdown);
    const size_t blocks_size = header + offsetof(RewardParents, families);
    const size_t family_size = header + offsetof(RewardParents, development_profit_ratio);
    const size_t development_size = header + offsetof(RewardParents, execution_families);
    const size_t execution_size = header + offsetof(RewardParents, holdout_repair);
    const size_t repair_size = header + offsetof(RewardParents, entry_signatures);
    const size_t read = fread(&file, 1, sizeof(file), input);
    bool ok = (read == sizeof(file) || read == repair_size || read == execution_size || read == development_size || read == family_size ||
               read == blocks_size || read == legacy_size) &&
              fgetc(input) == EOF && !ferror(input);
    if(fclose(input)) ok=false;
    char digest[65];
    if(!ok || file.book.count > REWARD_PARENTS) return false;
    gp_sha256(&file.book, read - header, digest);
    if(memcmp(file.digest, digest, sizeof(digest))) return false;
    for(unsigned int i = 0; i < file.book.count; i++) {
        const char *family = file.book.execution_families[i];
        if(!isfinite(file.book.blocks_drawdown[i]) || file.book.blocks_drawdown[i] < 0 ||
           !isfinite(file.book.development_profit_ratio[i]) || file.book.development_profit_ratio[i] < 0 ||
           family[64] || (family[0] && strspn(family, "0123456789abcdef") != 64)) return false;
    }
    const RewardParent *repair = &file.book.holdout_repair;
    if(repair->cents < 0 || (repair->cents && (repair->key[64] ||
       strspn(repair->key, "0123456789abcdef") != 64))) return false;
    *book = file.book;
    return true;
}

static unsigned int reward_tournament(const RewardParents *book, unsigned int exclude, GpRandom *random)
{
    const unsigned int available = book->count - (exclude < book->count);
    unsigned int a = gp_pick(random, available);
    unsigned int b = available > 1 ? gp_pick(random, available - 1) : a;
    if(available > 1 && b >= a) b++;
    if(a >= exclude) a++;
    if(b >= exclude) b++;
    return a < b ? a : b;
}

static EvaluationCache *score_entry_hashed(EvaluationCache *cache, const GpIndividual *item, uint64_t hash,
                                           Metrics *metrics, bool insert)
{
    EvaluationCache *set = &cache[(hash % (CACHE_SLOTS / CACHE_WAYS)) * CACHE_WAYS];
    EvaluationCache *oldest = set;
    for(size_t i = 0; i < CACHE_WAYS; i++) {
        EvaluationCache *entry = &set[i];
        if(entry->last_used && entry->hash == hash && same_genome(&entry->candidate.genome, &item->genome)) {
            if(metrics) entry->last_used = ++metrics->clock;
            return entry;
        }
        if(entry->last_used < oldest->last_used) oldest = entry;
    }
    if(!insert) return NULL;
    if(oldest->last_used) metrics->evictions++;
    else metrics->used++;
    metrics->cache_arm[oldest - cache] = ARM_OTHER;
    metrics->plan_keys[oldest - cache][0] = '\0';
    *oldest = (EvaluationCache){ .candidate = *item, .hash = hash, .last_used = ++metrics->clock };
    return oldest;
}

static EvaluationCache *score_entry(EvaluationCache *cache, const GpIndividual *item, Metrics *metrics, bool insert)
{
    return score_entry_hashed(cache, item, bytes_key(&item->genome, sizeof(item->genome)), metrics, insert);
}

static void seed_parent_execution_family(Evolution *state, const GpGenome *genome, const char family[65])
{
    for(size_t i = 0; i < state->count; i++) {
        if(state->parent_execution_families[i][0] || !same_genome(&state->current[i].genome, genome)) continue;
        memcpy(state->parent_execution_families[i], family, sizeof(state->parent_execution_families[i]));
        return;
    }
}

static void restore_reward_families(RewardParents *book, EvaluationCache *cache, const GpContract *contract)
{
    RewardParents restored = {.holdout_repair = book->holdout_repair};
    for(unsigned int i = 0; i < book->count; i++) {
        const RewardParent *parent = &book->parents[i];
        uint64_t family = book->families[i];
        if(!family) {
            const GpIndividual item = {.genome = parent->genome};
            const EvaluationCache *score = score_entry(cache, &item, NULL, false);
            if(score) family = score->training.family;
        }
        rank_reward_parent(&restored, &parent->genome, parent->cents, family, book->blocks_drawdown[i],
                           book->development_profit_ratio[i],
                           book->execution_families[i][0] ? book->execution_families[i] : NULL,
                           book->entry_signatures[i], contract);
    }
    *book = restored;
}

static EvaluationCache *store_score(EvaluationCache *cache, const GpIndividual *item, GpTrainingGates training,
                                    Metrics *metrics)
{
    EvaluationCache *entry = score_entry(cache, item, metrics, true);
    if(training.known) {
        if(item->scored && !entry->candidate.scored) entry->candidate=*item;
        if(entry->calendar_state != CALENDAR_UNKNOWN) {
            training.activity_known = true;
            training.activity_coverage = entry->training.activity_coverage;
        }
        entry->training = training;
    }
    return entry;
}

static bool already_listed(const GpIndividual *items, size_t count, const GpGenome *genome)
{
    for(size_t i = 0; i < count; i++) {
        if(same_genome(&items[i].genome, genome)) return true;
    }
    return false;
}

enum { REPLACE_ENTRY = 1u, REPLACE_EXIT = 2u };

static unsigned int activity_rule_changes(const GpGenome *parent, const GpGenome *donor)
{
    unsigned int changes = 0;
    if(memcmp(&parent->entry, &donor->entry, sizeof(parent->entry))) changes |= REPLACE_ENTRY;
    if(memcmp(&parent->exit, &donor->exit, sizeof(parent->exit))) changes |= REPLACE_EXIT;
    return changes;
}

static bool complements_parent(const Breeding *batch, unsigned int parent, unsigned int donor)
{
    return batch->family[donor] != batch->family[parent] && batch->activity[donor] > batch->activity[parent] &&
           activity_rule_changes(&batch->state->current[parent].genome, &batch->state->current[donor].genome);
}

static bool same_entry(const GpGenome *a, const GpGenome *b)
{
    return a->direction == b->direction && a->filter == b->filter &&
           memcmp(&a->entry, &b->entry, sizeof(a->entry)) == 0;
}

static const RewardEntrySample *find_reward_entry(const RewardEntrySamples *samples, const GpGenome *genome)
{
    for(unsigned int i = 0; i < REWARD_SIGNAL_CACHE; i++) {
        const RewardEntrySample *sample = &samples->rows[i];
        if(sample->ready && same_entry(genome, &sample->entry)) return sample;
    }
    return NULL;
}

static bool sample_reward_entry(RewardEntrySample *sample, const GpGenome *genome, const LabMarket *market)
{
    const GpGenome entry = {.entry = genome->entry, .direction = genome->direction, .filter = genome->filter,
                            .exit = {.kind = GP_TIMED, .first = 1}};
    unsigned int complexity;
    LabPlan *plan = gp_compile(&entry, &complexity);
    if(!plan) return false;
    lab_plan_activate(plan);
    const size_t warmup = lab_graph_warmup();
    const bool enough = warmup <= market->count - REWARD_SIGNAL_BARS;
    if(enough) {
        const size_t first = market->count - REWARD_SIGNAL_BARS;
        const LabBar *bars = market->bars + first - warmup;
        const LabContext flat = {.entry_branch = -1, .bars_since_fill = -1};
        *sample = (RewardEntrySample){.entry = entry, .ready = true};
        lab_graph_reset();
        for(size_t i = 0; i < warmup + REWARD_SIGNAL_BARS; i++) {
            const LabSignal signal = lab_graph_observe(bars, i, flat);
            if(i < warmup || !signal.side) continue;
            const size_t slot = i - warmup;
            sample->signals[slot / 32] |= (uint64_t)(signal.side > 0 ? 1u : 2u) << (2u * (slot % 32));
        }
    }
    lab_plan_activate(NULL);
    lab_plan_free(plan);
    return enough;
}

static bool remember_reward_entry(RewardEntrySamples *samples, const GpGenome *genome, const LabMarket *market)
{
    if(find_reward_entry(samples, genome)) return false;
    if(sample_reward_entry(&samples->rows[samples->next], genome, market))
        samples->next = (samples->next + 1) % REWARD_SIGNAL_CACHE;
    return true;
}

static unsigned int count_new_entry_starts(const RewardEntrySample *row, const uint64_t *approved)
{
    uint64_t previous = 0;
    unsigned int count = 0;
    for(size_t i = 0; i < REWARD_SIGNAL_BARS / 32; i++) {
        const uint64_t signal = row->signals[i];
        const uint64_t starts = signal & ~((signal << 2) | previous);
        count += (unsigned int)__builtin_popcountll(starts & ~approved[i]);
        previous = signal >> 62;
    }
    return count;
}

static RewardGroups group_reward_entries(RewardEntrySamples *samples, const RewardParents *book,
                                         const HoldoutDrawdownRepair *holdout, const LabMarket *market,
                                         uint64_t generation, unsigned int approved_classes)
{
    const RewardEntrySample *rows[REWARD_PARENTS] = {0};
    bool sampled = false;
    if(market && market->count >= REWARD_SIGNAL_BARS) {
        if(approved_classes && generation % 4u == 0) {
            for(unsigned int i = 0; i < GP_ENTRY_BRANCHES; i++) {
                const unsigned int kind = (generation / 4u + i) % GP_ENTRY_BRANCHES;
                if((approved_classes & (1u << kind)) || holdout[kind].parent.cents <= 0) continue;
                if((sampled = remember_reward_entry(samples, &holdout[kind].parent.genome, market))) break;
            }
        }
        for(unsigned int i = 0; !sampled && i < book->count; i++) {
            const unsigned int slot = (generation + i) % book->count;
            sampled = remember_reward_entry(samples, &book->parents[slot].genome, market);
        }
    }
    RewardGroups groups = {0};
    samples->measured = 0;
    samples->holdout_novel_entries = 0;
    samples->holdout_novel_times = 0;
    uint64_t approved[REWARD_SIGNAL_BARS / 32] = {0};
    bool approved_complete = approved_classes != 0;
    for(unsigned int i = 0; i < book->count; i++) {
        const GpGenome *genome = &book->parents[i].genome;
        const RewardEntrySample *row = find_reward_entry(samples, genome);
        rows[i] = row;
        samples->measured += row != NULL;
        if(book->execution_families[i][0]) {
            if(!row) approved_complete = false;
            else for(size_t word = 0; word < REWARD_SIGNAL_BARS / 32; word++) approved[word] |= row->signals[word];
        }
        unsigned int group = 0;
        for(; group < groups.count; group++) {
            const unsigned int first = (unsigned int)__builtin_ctz(groups.members[group]);
            if(same_entry(genome, &book->parents[first].genome) ||
               (row && rows[first] && !memcmp(row->signals, rows[first]->signals, sizeof(row->signals)))) break;
        }
        groups.members[group] |= UINT32_C(1) << i;
        if(group == groups.count) groups.count++;
    }
    if(approved_complete) {
        for(unsigned int kind = 0; kind < GP_ENTRY_BRANCHES; kind++) {
            if((approved_classes & (1u << kind)) || holdout[kind].parent.cents <= 0) continue;
            const RewardEntrySample *row = find_reward_entry(samples, &holdout[kind].parent.genome);
            const unsigned int count = row ? count_new_entry_starts(row, approved) : 0;
            if(!count || count < samples->holdout_novel_times) continue;
            if(count > samples->holdout_novel_times) {
                samples->holdout_novel_times = count;
                samples->holdout_novel_entries = 0;
            }
            samples->holdout_novel_entries |= 1u << kind;
        }
    }
    samples->groups = groups.count;
    return groups;
}

typedef struct {
    unsigned int index;
    int64_t worst_calendar_cents;
    float activity;
} DevelopmentParent;

static int prefer_parent(const void *left, const void *right)
{
    const DevelopmentParent *a = left, *b = right;
    if(a->worst_calendar_cents != b->worst_calendar_cents)
        return a->worst_calendar_cents > b->worst_calendar_cents ? -1 : 1;
    if(a->activity != b->activity) return a->activity > b->activity ? -1 : 1;
    return (a->index > b->index) - (a->index < b->index);
}

static bool new_parent_entry(const GpIndividual *items, unsigned int index,
                             const unsigned int *parents, unsigned int count)
{
    for(unsigned int i = 0; i < count; i++)
        if(same_entry(&items[index].genome, &items[parents[i]].genome)) return false;
    return true;
}

static double development_drawdown_limit(const GpContract *contract)
{
    return contract->drawdown_stages & GP_DD_DEVELOPMENT ? contract->risk.max_drawdown_pct : 0;
}

static double target_profit_rate(const GpContract *contract)
{
    double rate = 0;
    for(int y = 0; y < contract->historical_count; y++) {
        int year = contract->historical_years[y];
        int days = 365 + (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
        rate = fmax(rate, contract->historical_cents[y] / (100.0 * days * 86400));
    }
    return rate;
}

static double training_margin(double floor, const GpTrainingGates *training, double drawdown,
                              double rate, double max_drawdown)
{
    double coverage = rate > 0 ? fmin(1, floor / rate) : 1;
    if(training->activity_known) coverage = fmin(coverage, training->activity_coverage);
    return max_drawdown > 0 ? coverage - drawdown / max_drawdown : coverage;
}

static unsigned int branch_phase(const BranchSearch *branch)
{
    if(branch->seen_scales != WIDE_SCALES || branch->evidence_count < 2) return SEARCH_BROAD;
    return branch->evidence_count == BRANCH_WITNESSES ? SEARCH_FINE : SEARCH_MEDIUM;
}

static void add_training_parent(Breeding *batch, unsigned int index, uint64_t family, int64_t worst_calendar_cents)
{
    const GpGenome *genome = &batch->state->current[index].genome;
    unsigned int branch = gp_genome_branch(genome), n = batch->parent_count[branch];
    unsigned int slot = n, worst = 0;
    for(unsigned int i = 0; i < n; i++) {
        const GpGenome *other = &batch->state->current[batch->branch_parents[branch][i]].genome;
        if(batch->branch_families[branch][i] == family || same_entry(genome, other)) {
            if(slot != n) return;
            slot = i;
        }
        if(batch->merit[branch][i] < batch->merit[branch][worst]) worst = i;
    }
    if(slot == BRANCH_WITNESSES) slot = worst;
    if(slot < n && worst_calendar_cents <= batch->merit[branch][slot]) return;
    if(slot == n) batch->parent_count[branch]++;
    batch->branch_parents[branch][slot] = index;
    batch->branch_families[branch][slot] = family;
    batch->merit[branch][slot] = worst_calendar_cents;
}

typedef struct {
    unsigned int index, missing;
    uint16_t deficits;
    int64_t weakest, repair_headroom;
    float activity;
    RepairTarget target;
} AnnualParent;

static int64_t repair_margin(const EvaluationCache *entry, RepairTarget target, const CalendarWindow *window)
{
    const unsigned int year = target.year;
    if(target.kind == REPAIR_PROFIT) return entry->annual.margin_cents[year];
    return (int64_t)entry->calendar_detail.trades[year] - window->min_trades[year];
}

static int repair_order(const EvaluationCache *a, const EvaluationCache *b, RepairTarget target,
                        const CalendarWindow *window)
{
    if(target.kind == REPAIR_DRAWDOWN) {
        const bool first = a->calendar_state == CALENDAR_DRAWDOWN_OK, second = b->calendar_state == CALENDAR_DRAWDOWN_OK;
        if(first != second) return first ? -1 : 1;
        if(!first && a->calendar_detail.measured_until != b->calendar_detail.measured_until)
            return a->calendar_detail.measured_until > b->calendar_detail.measured_until ? -1 : 1;
        return (a->calendar_detail.max_drawdown > b->calendar_detail.max_drawdown) -
               (a->calendar_detail.max_drawdown < b->calendar_detail.max_drawdown);
    }
    if(target.kind == REPAIR_NONE || target.year >= window->years) return 0;
    const int64_t first = repair_margin(a, target, window), second = repair_margin(b, target, window);
    return (second > first) - (second < first);
}

static GpLocalMeasurements calendar_measurements(const GpContract *contract,const CalendarWindow *calendar,
                                                  const EvaluationCache *entry,int64_t observed_from);

#include "mvgp-condition-inputs.inc"

static bool repair_improves(const EvaluationCache *child, const EvaluationCache *parent, RepairTarget target,
                            const CalendarWindow *window,const GpContract *contract,int64_t observed_from)
{
    if(!child || !parent || !child->calendar_detail.known || !parent->calendar_detail.known ||
       target.kind == REPAIR_NONE) return false;
    if(target.kind != REPAIR_DRAWDOWN && (target.year >= window->years ||
       !(parent->annual.mask & (1u << target.year)))) return false;
    const GpLocalMeasurements parent_values=calendar_measurements(contract,window,parent,observed_from);
    const GpLocalMeasurements child_values=calendar_measurements(contract,window,child,observed_from);
    const GpLocalConstraints a=gp_local_constraints(contract,&parent_values), b=gp_local_constraints(contract,&child_values);
    if((a.profit_known & ~b.profit_known) || (a.trades_known & ~b.trades_known) ||
       !gp_preserves_local_constraints(&a,&b)) return false;
    if(target.kind!=REPAIR_DRAWDOWN) {
        const int year=window->first_year+(int)target.year-contract->historical_years[0];
        if(year<0 || year>=contract->historical_count) return false;
        const unsigned mask=target.kind==REPAIR_PROFIT ? a.profit_known & b.profit_known : a.trades_known & b.trades_known;
        if(!(mask&(1u<<year))) return false;
    }
    return repair_order(child, parent, target, window) < 0;
}

static int prefer_annual_parent(const void *left, const void *right)
{
    const AnnualParent *a = left, *b = right;
    if(a->missing != b->missing) return a->missing < b->missing ? -1 : 1;
    if(a->repair_headroom != b->repair_headroom) return a->repair_headroom > b->repair_headroom ? -1 : 1;
    if(!a->missing && a->activity != b->activity) return a->activity > b->activity ? -1 : 1;
    if(a->weakest != b->weakest) return a->weakest > b->weakest ? -1 : 1;
    if(a->activity != b->activity) return a->activity > b->activity ? -1 : 1;
    return (a->index > b->index) - (a->index < b->index);
}

static bool add_annual_mating(Breeding *batch, const AnnualParent *anchor,
                              const AnnualParent *parents, unsigned int count, Metrics *metrics)
{
    const GpIndividual *items = batch->state->current;
    const unsigned int parent = anchor->index;
    const GpGenome *genome = &items[parent].genome;
    for(unsigned int i = 0; i < batch->mating_count; i++) {
        const unsigned int used = batch->matings[i].parent;
        if(batch->family[parent] == batch->family[used] || same_entry(genome, &items[used].genome)) return false;
    }
    AnnualMating *pair = &batch->matings[batch->mating_count];
    if(anchor->target.kind == REPAIR_DRAWDOWN) {
        *pair = (AnnualMating){.parent = parent, .target = anchor->target};
        batch->mating_count++;
        return true;
    }
    AnnualParent choices[GP_POPULATION];
    unsigned int found = 0;
    for(unsigned int i = 0; i < count; i++) {
        const AnnualParent *other = &parents[i];
        const unsigned int donor = other->index;
        const GpGenome *source = &items[donor].genome;
        if(batch->family[donor] == batch->family[parent] || source->direction != genome->direction ||
           activity_rule_changes(genome, source) != (REPLACE_ENTRY | REPLACE_EXIT)) continue;
        metrics->annual_pair_compared++;
        if(batch->scores[donor]->calendar_state != CALENDAR_DRAWDOWN_OK || (anchor->deficits & other->deficits)) continue;
        AnnualParent choice = *other;
        choice.repair_headroom = repair_margin(batch->scores[donor], anchor->target, batch->calendar);
        if(choice.repair_headroom < 0) continue;
        choices[found++] = choice;
    }
    if(!found) return false;
    qsort(choices, found, sizeof(*choices), prefer_annual_parent);
    pair->parent = parent;
    pair->target = anchor->target;
    for(unsigned int i = 0; i < found && pair->count < ANNUAL_DONORS; i++) {
        const unsigned int donor = choices[i].index;
        unsigned int j = 0;
        while(j < pair->count && batch->family[pair->donors[j]] != batch->family[donor]) j++;
        if(j == pair->count) pair->donors[pair->count++] = donor;
    }
    batch->mating_count++;
    return true;
}

static void group_annual_matings(Breeding *batch, Metrics *metrics)
{
    AnnualParent parents[GP_POPULATION];
    unsigned int count = 0;
    const uint16_t required = (uint16_t)((1u << metrics->calendar_years) - 1u);
    for(unsigned int i = 0; i < batch->state->count; i++) {
        const EvaluationCache *entry = batch->scores[i];
        if(!entry || !entry->calendar_detail.known || !entry->training.family ||
           (entry->calendar_state == CALENDAR_DRAWDOWN_OK && entry->annual.mask != required)) continue;
        AnnualParent candidate = {.index = i, .weakest = INT64_MAX, .activity = entry->training.activity_coverage};
        double activity_floor = 1;
        RepairTarget activity = {0};
        for(unsigned int y = 0; y < metrics->calendar_years; y++) {
            if(!(entry->annual.mask & (1u << y))) continue;
            const int64_t margin = entry->annual.margin_cents[y];
            if(margin < candidate.weakest) {
                candidate.weakest = margin;
                if(margin < 0) candidate.target = (RepairTarget){REPAIR_PROFIT, y};
            }
            if(margin < 0) {
                candidate.deficits |= (uint16_t)(1u << y);
                candidate.missing++;
            }
            if(batch->calendar->min_trades[y] > 0) {
                const double trades = (double)entry->calendar_detail.trades[y] / batch->calendar->min_trades[y];
                if(trades < activity_floor) {
                    activity_floor = trades;
                    activity = (RepairTarget){REPAIR_TRADES, y};
                }
            }
        }
        if(entry->calendar_state == CALENDAR_DRAWDOWN_EXCEEDED) {
            candidate.target = (RepairTarget){REPAIR_DRAWDOWN, 0};
            candidate.missing += (unsigned int)__builtin_popcount(required & ~entry->annual.mask);
            candidate.repair_headroom = entry->calendar_detail.measured_until;
        }
        else if(!candidate.missing) candidate.target = activity;
        if(candidate.target.kind == REPAIR_DRAWDOWN || candidate.missing < metrics->calendar_years) parents[count++] = candidate;
    }
    qsort(parents, count, sizeof(*parents), prefer_annual_parent);
    unsigned int next[REPAIR_DRAWDOWN + 1] = {0};
    bool added;
    do {
        added = false;
        for(unsigned int kind = REPAIR_PROFIT; kind <= REPAIR_DRAWDOWN && batch->mating_count < ANNUAL_CHILDREN; kind++) {
            while(next[kind] < count) {
                const AnnualParent *candidate = &parents[next[kind]++];
                if(candidate->target.kind == kind && add_annual_mating(batch, candidate, parents, count, metrics)) {
                    added = true;
                    break;
                }
            }
        }
    } while(added && batch->mating_count < ANNUAL_CHILDREN);
}

static void group_parents(Breeding *batch, EvaluationCache *cache, Metrics *metrics)
{
    const GpIndividual *items = batch->state->current;
    unsigned int first[GP_POPULATION], sizes[GP_POPULATION] = {0};
    uint64_t signatures[GP_POPULATION];
    DevelopmentParent development[GP_POPULATION];
    unsigned int development_count = 0;
    float most_activity = 0;
    for(unsigned int i = 0; i < batch->state->count; i++) {
        const EvaluationCache *entry = score_entry(cache, &items[i], NULL, false);
        batch->scores[i] = entry;
        uint64_t signature = entry ? entry->training.family : 0;
        unsigned int family = 0;
        for(; family < batch->families; family++) {
            if(signature != signatures[family]) continue;
            const GpGenome *a = &items[i].genome, *b = &items[first[family]].genome;
            if(signature || (a->direction == b->direction && a->filter == b->filter
                && memcmp(&a->entry, &b->entry, sizeof(a->entry)) == 0)) break;
        }
        if(family == batch->families) {
            signatures[family] = signature;
            first[family] = i;
            batch->families++;
        }
        batch->family[i] = family;
        sizes[family]++;
        if(!signature || !entry->training.activity_known) continue;
        batch->activity[i] = entry->training.activity_coverage;
        if(entry->calendar_state != CALENDAR_DRAWDOWN_EXCEEDED && entry->has_floor) {
            batch->activity_parents[batch->activity_count++] = i;
            if(batch->activity[i] > most_activity) most_activity = batch->activity[i];
            if(entry->calendar_state == CALENDAR_DRAWDOWN_OK)
                add_training_parent(batch, i, signature, entry->worst_calendar_cents);
        }
        if(entry->calendar_state == CALENDAR_DRAWDOWN_OK)
            development[development_count++] = (DevelopmentParent){i, entry->worst_calendar_cents, batch->activity[i]};
    }
    qsort(development, development_count, sizeof(*development), prefer_parent);
    for(unsigned int i = 0; i < development_count; i++) {
        unsigned int parent = development[i].index;
        if(batch->annual_count == LOCAL_CHILDREN) break;
        if(batch->activity[parent] >= most_activity ||
           !new_parent_entry(items, parent, batch->annual_parents, batch->annual_count)) continue;
        for(unsigned int j = 0; j < batch->activity_count; j++) {
            unsigned int donor = batch->activity_parents[j];
            if(complements_parent(batch, parent, donor)) {
                batch->annual_parents[batch->annual_count++] = parent;
                break;
            }
        }
    }
    group_annual_matings(batch, metrics);
    metrics->parent_families = batch->families;
    metrics->largest_parent_family = 0;
    for(unsigned int f = 0; f < batch->families; f++) {
        batch->offsets[f + 1] = batch->offsets[f] + sizes[f];
        if(sizes[f] > metrics->largest_parent_family) metrics->largest_parent_family = sizes[f];
        first[f] = batch->offsets[f];
    }
    for(unsigned int i = 0; i < batch->state->count; i++)
        batch->members[first[batch->family[i]]++] = i;
}

static unsigned int sample_parent(const Breeding *batch, unsigned int exclude, GpRandom *random)
{
    bool skip = exclude < batch->families && batch->families > 1;
    unsigned int family = gp_pick(random, batch->families - skip);
    if(skip && family >= exclude) family++;
    unsigned int start = batch->offsets[family], size = batch->offsets[family + 1] - start;
    return batch->members[start + gp_pick(random, size)];
}

static int calendar_order(const EvaluationCache *a, const EvaluationCache *b)
{
    const uint8_t left = a ? a->calendar_state : CALENDAR_UNKNOWN;
    const uint8_t right = b ? b->calendar_state : CALENDAR_UNKNOWN;
    if(left != right) {
        if(left == CALENDAR_DRAWDOWN_EXCEEDED || right == CALENDAR_DRAWDOWN_EXCEEDED)
            return left == CALENDAR_DRAWDOWN_EXCEEDED ? 1 : -1;
        return left == CALENDAR_DRAWDOWN_OK ? -1 : 1;
    }
    if(left == CALENDAR_DRAWDOWN_OK && a->worst_calendar_cents != b->worst_calendar_cents)
        return a->worst_calendar_cents > b->worst_calendar_cents ? -1 : 1;
    return 0;
}

static bool calendar_complete(const EvaluationCache *entry, const CalendarWindow *window);

static unsigned int entry_class(const GpGenome *genome)
{
    return gp_genome_branch(genome) / GP_EXIT_BRANCHES;
}

static unsigned int approved_entry_classes(const RewardParents *book)
{
    unsigned int classes = 0;
    for(unsigned int i = 0; i < book->count; i++) {
        if(book->execution_families[i][0]) classes |= 1u << entry_class(&book->parents[i].genome);
    }
    return classes;
}

static bool level_entry(const GpRule *entry)
{
    return (entry->kind == GP_FORMULA && entry->mode < 2) ||
           (entry->kind == GP_RSI && entry->mode != 0) || entry->kind == GP_CHANNEL;
}

static int entry_donor_order(const Breeding *batch, unsigned int left, unsigned int right)
{
    const int order = calendar_order(batch->scores[left], batch->scores[right]);
    return order ? order : gp_prefer(&batch->state->current[left], &batch->state->current[right]);
}

static void prepare_entry_class_donors(Breeding *batch, Metrics *metrics)
{
    memset(metrics->entry_class_donor_count, 0, sizeof(metrics->entry_class_donor_count));
    if(!batch->approved_execution_family) return;
    const GpIndividual *items = batch->state->current;
    for(unsigned int index = 0; index < batch->state->count; index++) {
        const GpGenome *genome = &items[index].genome;
        const EvaluationCache *score = batch->scores[index];
        if(!level_entry(&genome->entry) || !score || !score->has_floor || !score->training.activity_known ||
           !calendar_complete(score, batch->calendar)) continue;
        const unsigned int kind = entry_class(genome);
        unsigned int *members = batch->entry_class_donors[genome->direction][kind];
        unsigned int *count = &batch->entry_class_count[genome->direction][kind];
        unsigned int same = 0;
        while(same < *count && !same_entry(genome, &items[members[same]].genome)) same++;
        if(same < *count) {
            if(entry_donor_order(batch, index, members[same]) >= 0) continue;
            (*count)--;
            memmove(members + same, members + same + 1, (*count - same) * sizeof(*members));
        }
        unsigned int slot = 0;
        while(slot < *count && entry_donor_order(batch, index, members[slot]) >= 0) slot++;
        if(slot == MODEL_ALTERNATIVES) continue;
        if(*count < MODEL_ALTERNATIVES) (*count)++;
        memmove(members + slot + 1, members + slot, (*count - slot - 1) * sizeof(*members));
        members[slot] = index;
    }
    for(unsigned int direction = 0; direction < 3; direction++)
        for(unsigned int kind = 0; kind < GP_ENTRY_BRANCHES; kind++)
            metrics->entry_class_donor_count[kind] += batch->entry_class_count[direction][kind];
}

static unsigned int tournament(const Breeding *batch, unsigned int exclude, GpRandom *random)
{
    unsigned int one = sample_parent(batch, exclude, random), two = sample_parent(batch, exclude, random);
    const EvaluationCache *a = batch->scores[one], *b = batch->scores[two];
    const int order = calendar_order(a, b);
    if(order) return order < 0 ? one : two;
    return gp_prefer(&batch->state->current[one], &batch->state->current[two]) <= 0 ? one : two;
}

static unsigned int cross_activity(const Breeding *batch, unsigned int parent, GpGenome *child, GpRandom *random)
{
    unsigned int donors[GP_POPULATION], count = 0;
    for(unsigned int i = 0; i < batch->activity_count; i++) {
        unsigned int donor = batch->activity_parents[i];
        if(complements_parent(batch, parent, donor)) donors[count++] = donor;
    }
    const unsigned int donor=donors[gp_pick(random, count)];
    const GpGenome *source = &batch->state->current[donor].genome;
    *child = batch->state->current[parent].genome;
    const unsigned int changes = activity_rule_changes(child, source);
    if((changes & REPLACE_ENTRY) && (!(changes & REPLACE_EXIT) || gp_pick(random, 2)))
        child->entry = source->entry;
    else child->exit = source->exit;
    return donor;
}

static void allocate_tickets(Breeding *batch, Metrics *metrics)
{
    uint8_t wide[GP_BRANCHES] = {0}, focus[GP_BRANCHES] = {0};
    const Evolution *state = batch->state;
    const unsigned int budget = BRANCH_TICKETS * GP_BRANCHES;
    unsigned int next = 0;
    metrics->planned_focus = 0;
    if(!state->search_generation) return;
    for(unsigned int round = 0; round < BRANCH_TICKETS && next < budget / 2; round++) {
        for(unsigned int i = 0; i < GP_BRANCHES && next < budget / 2; i++) {
            unsigned int branch = (state->search_generation + i) % GP_BRANCHES;
            unsigned int phase = branch_phase(&state->branches[branch]);
            unsigned int retained = batch->parent_count[branch];
            if(phase == SEARCH_BROAD || !retained || (round && retained < 2)) continue;
            batch->tickets[next++] = (SearchTicket){branch, SEARCH_MEDIUM, focus[branch]++};
            if(phase == SEARCH_FINE && next < budget / 2)
                batch->tickets[next++] = (SearchTicket){branch, SEARCH_FINE, focus[branch]++};
        }
    }
    metrics->planned_focus = next;
    for(unsigned int i = 0; next < budget; i++) {
        unsigned int branch = (state->search_generation + i) % GP_BRANCHES;
        batch->tickets[next++] = (SearchTicket){branch, SEARCH_BROAD, wide[branch]++};
    }
}

static enum ProposalChoice choose_proposal(const GpProposalEconomics *economics, GpGenome *base,
                                          const GpGenome *alternate, bool *fee_decisive)
{
    if(base->direction != alternate->direction || base->filter != alternate->filter ||
       base->stop_period != alternate->stop_period || base->stop_multiple != alternate->stop_multiple ||
       base->target != alternate->target || base->risk_bp != alternate->risk_bp ||
       !activity_rule_changes(base, alternate)) return PROPOSAL_UNIFORM;
    int net_order, gross_order;
    if(!gp_year_proposal_compare(economics, base, alternate, &net_order, &gross_order)) return PROPOSAL_UNSUPPORTED;
    *fee_decisive = net_order * gross_order < 0;
    if(net_order <= 0) return PROPOSAL_ORIGINAL;
    *base = *alternate;
    return PROPOSAL_ALTERNATE;
}

static void schedule_search(Breeding *batch, Metrics *metrics)
{
    const Evolution *state = batch->state;
    const uint64_t round = state->search_generation * batch->cohort_count + batch->wave + batch->attempt;
    for(unsigned int i = 0; i < batch->adaptive_slots; i++) {
        SearchTicket ticket = {(round + i) % GP_BRANCHES, SEARCH_BROAD, i / GP_BRANCHES, 0};
        if(state->search_generation && state->count && !batch->attempt) ticket = batch->tickets[i];
        if(ticket.category == SEARCH_BROAD) {
            ticket.turn = metrics->broad_turn[ticket.branch];
            metrics->broad_turn[ticket.branch] = (ticket.turn + 1u) % (4 * GP_SEARCH_SCALES * GP_SEARCH_SCALES);
        }
        batch->scheduled[i] = ticket;
    }
    batch->sibling_ready = false;
    batch->constructor_slot = batch->partner_slot = GP_POPULATION;
    if(batch->attempt || !batch->economics || !batch->economics->calendar) return;
    for(unsigned int i = 0; i < batch->adaptive_slots; i++) {
        const unsigned int slot = (round * 17u + i) % batch->adaptive_slots;
        const SearchTicket ticket = batch->scheduled[slot];
        if(ticket.category != SEARCH_BROAD || !(ticket.turn & 1u)) continue;
        if(batch->constructor_slot == GP_POPULATION) batch->constructor_slot = slot;
        else {
            batch->partner_slot = slot;
            if(slot < batch->constructor_slot) {
                batch->partner_slot = batch->constructor_slot;
                batch->constructor_slot = slot;
            }
            return;
        }
    }
    batch->constructor_slot = GP_POPULATION;
}

static void repair_drawdown(GpRiskDomain domain,GpGenome *genome, unsigned int sibling, double observed, double limit)
{
    if(!sibling && genome->risk_bp > domain.min_bp) {
        const double ratio = fmin(0.95, fmax(0.5, limit / observed));
        genome->risk_bp = (uint16_t)fmax(domain.min_bp, floor(genome->risk_bp * ratio));
    } else {
        int multiple = genome->stop_multiple;
        const int step = multiple < 2 || multiple > 40 ? 0 : (multiple < 12 ? 1 : multiple / 8);
        if(!sibling) multiple = multiple - step >= 2 ? multiple - step : multiple + 2 * step;
        else multiple = multiple + step <= 40 ? multiple + step : multiple - 2 * step;
        genome->stop_multiple = (uint16_t)multiple;
    }
}

static const struct { enum GpRandomRole role; const char *name; } breed_roles[GP_BREED_STREAMS]={
    {GP_RNG_PARENT,"parent_selection"},{GP_RNG_DISCOVERY,"discovery"},{GP_RNG_CROSSOVER,"crossover"},
    {GP_RNG_MUTATION,"mutation"},{GP_RNG_ECONOMIC,"economic_alternative"}
};

static bool reward_slot(const Breeding *batch, size_t index)
{
    return batch->rewards->count && (index + batch->wave + batch->attempt) % 2 == 0;
}

enum { REWARD_RISK_PROBES = 6, REWARD_UPWARD_RISK_PROBES = 2 };

static bool reward_trial_known(const GpContract *contract, EvaluationCache *scores,
                               MgenVerdictCache *verdicts, const GpIndividual *candidate)
{
    if(score_entry(scores, candidate, NULL, false)) return true;
    char key[65];
    return verdicts && gp_hint_key(contract, &candidate->genome, key) && mgen_verdict_known(verdicts, key);
}

static bool reward_repair_known(const Breeding *batch, const GpIndividual *candidate)
{
    return reward_trial_known(batch->contract, batch->score_cache,
                              batch->approved_execution_family ? NULL : batch->verdict_cache, candidate);
}

static bool next_holdout_risk(const GpContract *contract, const GpGenome *genome, int64_t cents,
                              GpIndividual *variant)
{
    const GpRiskDomain domain = contract->risk_domain;
    const int64_t target = contract->holdout_profit_cents;
    if(cents <= 0 || cents >= target || !genome->stop_multiple || !gp_risk_allowed(domain, genome->risk_bp))
        return false;
    const __int128 scaled = (__int128)genome->risk_bp * target;
    const __int128 next = (scaled + cents - 1) / cents;
    if(next <= genome->risk_bp || next > domain.max_bp) return false;
    *variant = (GpIndividual){.genome = *genome};
    variant->genome.risk_bp = (uint16_t)next;
    return true;
}

static bool holdout_drawdown_variant(const GpContract *contract, EvaluationCache *scores, MgenVerdictCache *verdicts,
                                     const HoldoutDrawdownRepair *repair, GpIndividual *variant)
{
    if(!repair->cap_bp) return false;
    const uint16_t middle = (uint16_t)(repair->floor_bp + (repair->cap_bp - repair->floor_bp) / 2u);
    const uint16_t risks[] = {middle, repair->floor_bp, repair->cap_bp};
    for(size_t i = 0; i < sizeof(risks) / sizeof(*risks); i++) {
        if(i && risks[i] == middle) continue;
        *variant = (GpIndividual){.genome = repair->parent.genome};
        variant->genome.risk_bp = risks[i];
        if(!reward_trial_known(contract, scores, verdicts, variant)) return true;
    }
    return false;
}

static bool entry_profit_repair_slot(unsigned int slot)
{
    return slot >= HOLDOUT_ENTRY_REPAIR_BASE && slot < HOLDOUT_ENTRY_REPAIR_BASE + GP_ENTRY_BRANCHES;
}

static bool entry_drawdown_repair_slot(unsigned int slot)
{
    return slot >= HOLDOUT_DRAWDOWN_ENTRY_BASE && slot < HOLDOUT_DRAWDOWN_ENTRY_BASE + GP_ENTRY_BRANCHES;
}

static bool entry_structure_repair_slot(unsigned int slot)
{
    return slot >= HOLDOUT_STRUCTURE_ENTRY_BASE && slot < HOLDOUT_STRUCTURE_ENTRY_BASE + GP_ENTRY_BRANCHES;
}

static const RewardParent *choose_holdout_drawdown_repair(const Breeding *batch, unsigned int first, unsigned int excluded,
                                                         GpIndividual *variant, unsigned int *slot)
{
    for(unsigned int step = 0; step < GP_ENTRY_BRANCHES; step++) {
        const unsigned int kind = (first + step) % GP_ENTRY_BRANCHES;
        const HoldoutDrawdownRepair *repair = &batch->holdout_drawdown_repairs[kind];
        if((excluded & (1u << kind)) ||
           !holdout_drawdown_variant(batch->contract, batch->score_cache, batch->verdict_cache, repair, variant)) continue;
        *slot = HOLDOUT_DRAWDOWN_ENTRY_BASE + kind;
        return &repair->parent;
    }
    return NULL;
}

static bool propose_holdout_risk_repair(const Breeding *batch, GpGenome *genome, GpAncestry *ancestry)
{
    const RewardParent *parent = NULL;
    const char *operation = "holdout_profit_risk_repair";
    unsigned int slot = HOLDOUT_REPAIR_PARENT_SLOT;
    const uint64_t turn = batch->state->search_generation + batch->wave;
    const unsigned int first = turn % GP_ENTRY_BRANCHES;
    GpIndividual variant;
    if(batch->approved_execution_family && !(turn & 1u))
        parent = choose_holdout_drawdown_repair(batch, first, batch->approved_entry_classes, &variant, &slot);
    if(!batch->approved_execution_family) {
        const RewardParent *repair = &batch->rewards->holdout_repair;
        if(next_holdout_risk(batch->contract, &repair->genome, repair->cents, &variant) &&
           !reward_repair_known(batch, &variant)) parent = repair;
    } else if(!parent) {
        for(unsigned int step = 0; step < GP_ENTRY_BRANCHES; step++) {
            const unsigned int kind = (first + step) % GP_ENTRY_BRANCHES;
            const RewardParent *repair = &batch->entry_profit_repairs[kind];
            if((batch->approved_entry_classes & (1u << kind)) ||
               !next_holdout_risk(batch->contract, &repair->genome, repair->cents, &variant) ||
               reward_trial_known(batch->contract, batch->score_cache, batch->verdict_cache, &variant)) continue;
            parent = repair;
            operation = entry_class_profit_repair;
            slot = HOLDOUT_ENTRY_REPAIR_BASE + kind;
            break;
        }
    }
    if(!parent) {
        parent = choose_holdout_drawdown_repair(batch, first, batch->approved_entry_classes, &variant, &slot);
        if(!parent && batch->approved_entry_classes)
            parent = choose_holdout_drawdown_repair(batch, first, 0, &variant, &slot);
    }
    if(!parent) return false;
    if(entry_drawdown_repair_slot(slot)) operation = holdout_drawdown_operation;
    *genome = variant.genome;
    *ancestry = (GpAncestry){.operation = operation, .reward_parent = parent->key,
        .reward_parent_slot = (uint16_t)slot, .reward_repair = REWARD_REPAIR_RISK,
        .repair_change = {offsetof(GpGenome, risk_bp), parent->genome.risk_bp, genome->risk_bp}};
    return true;
}

static bool reward_risk_probes(const Breeding *batch, unsigned int parent, bool use_parent_profit_floor,
                               uint16_t probes[REWARD_RISK_PROBES])
{
    const RewardParent *source = &batch->rewards->parents[parent];
    const double limit = batch->contract->risk.max_drawdown_pct;
    const double drawdown = batch->rewards->blocks_drawdown[parent];
    const GpRiskDomain domain = batch->contract->risk_domain;
    if(!(batch->contract->drawdown_stages & GP_DD_MONTE_CARLO_BLOCKS) || limit <= 0 || drawdown <= limit ||
       !source->genome.stop_multiple || source->genome.risk_bp <= domain.min_bp) return false;
    const double target = source->genome.risk_bp * (limit / drawdown);
    double minimum = domain.min_bp;
    if(use_parent_profit_floor) {
        const double development_ratio = batch->rewards->development_profit_ratio[parent];
        if(development_ratio > 0) minimum = fmax(minimum, ceil(source->genome.risk_bp / development_ratio));
        if(batch->contract->holdout_profit_cents > 0 && source->cents > 0)
            minimum = fmax(minimum, ceil(source->genome.risk_bp *
                                        ((double)batch->contract->holdout_profit_cents / source->cents)));
    }
    const uint16_t maximum = (uint16_t)(source->genome.risk_bp - 1);
    const double suggested = fmin(minimum, maximum);
    const double risk_probes[REWARD_RISK_PROBES] = {
        fmax(suggested, floor(target)), fmax(suggested, ceil(target)),
        fmax(suggested, floor(target * 0.9)), fmax(suggested, floor(target * 1.1)),
        maximum, maximum > domain.min_bp ? maximum - 1 : domain.min_bp
    };
    for(size_t i = 0; i < REWARD_RISK_PROBES; i++)
        probes[i] = (uint16_t)fmax(domain.min_bp, fmin(maximum, risk_probes[i]));
    return true;
}

static bool reward_risk_repair(const Breeding *batch, unsigned int parent, unsigned int turn, GpGenome *genome,
                               GpNeighbor *change)
{
    uint16_t probes[REWARD_RISK_PROBES];
    if(!reward_risk_probes(batch, parent, true, probes)) return false;
    const RewardParent *source = &batch->rewards->parents[parent];
    *genome = source->genome;
    const unsigned int upward = batch->approved_execution_family ? 0 : REWARD_UPWARD_RISK_PROBES;
    for(unsigned int i = 0; i < REWARD_RISK_PROBES + upward; i++) {
        const unsigned int risk = i < REWARD_RISK_PROBES ? probes[(i + turn) % REWARD_RISK_PROBES] :
            source->genome.risk_bp + i - REWARD_RISK_PROBES + 1u;
        if(risk > batch->contract->risk_domain.max_bp) break;
        genome->risk_bp = (uint16_t)risk;
        if(reward_repair_known(batch, &(GpIndividual){.genome = *genome})) continue;
        *change = (GpNeighbor){offsetof(GpGenome, risk_bp), source->genome.risk_bp, genome->risk_bp};
        return true;
    }
    return false;
}


static bool ordinary_crossover(GpRandom *random)
{
    return gp_pick(random, 10) < 7;
}

static unsigned int neighbor_parent(const Breeding *batch, SearchTicket ticket, uint64_t *step)
{
    const unsigned int count = batch->parent_count[ticket.branch];
    const uint64_t turn = (batch->state->search_generation + ticket.lane) * batch->cohort_count + batch->wave;
    *step = turn / count;
    return batch->branch_parents[ticket.branch][turn % count];
}

static double neighbor_margin(const EvaluationCache *entry, double target, double drawdown)
{
    if(!entry || !entry->candidate.scored || !entry->has_floor || !entry->training.known ||
       !entry->training.family || !isfinite(entry->minimum_profit_rate)) return NAN;
    return training_margin(entry->minimum_profit_rate, &entry->training, entry->candidate.drawdown, target, drawdown);
}

static MvgpLearningRow model_row(const GpContract *contract, const CalendarWindow *calendar, const GpGenome *genome,
                                  const EvaluationCache *entry, const GpNeighbor *choice, unsigned int scale,
                                  uint64_t parent, uint64_t family, double margin)
{
    const size_t exit_offset = offsetof(GpGenome, exit);
    const size_t field = choice ? choice->field : SIZE_MAX;
    const unsigned int role = field < exit_offset ? 0 : field < exit_offset + sizeof(GpRule) ? 1 : 2;
    double op = NAN, depth = NAN, parent_op = NAN, sibling_op = NAN, left_op = NAN, right_op = NAN;
    if(role < 2) {
        const GpRule *rule = role ? &genome->exit : &genome->entry;
        const size_t rule_field = field - (role ? exit_offset : 0);
        if(rule_field >= offsetof(GpRule, tree)) {
            const size_t node = (rule_field - offsetof(GpRule, tree)) / sizeof(GpNode);
            const size_t left = 2 * node + 1;
            op = rule->tree[node].op;
            depth = 0;
            for(size_t level = node + 1; level > 1; level >>= 1) depth++;
            if(node) {
                parent_op = rule->tree[(node - 1) / 2].op;
                sibling_op = rule->tree[((node - 1) ^ 1u) + 1].op;
            }
            if(left + 1 < GP_TREE_SIZE) {
                left_op = rule->tree[left].op;
                right_op = rule->tree[left + 1].op;
            }
        }
    }
    MvgpLearningRow row = {.parent = parent, .parent_family = family, .features = {
        margin, entry && entry->has_floor ? entry->minimum_profit_rate : NAN,
        entry && entry->training.activity_known ? entry->training.activity_coverage : NAN,
        entry ? entry->candidate.drawdown : NAN, entry ? entry->candidate.profit : NAN,
        entry ? entry->candidate.complexity : NAN,
        entry && entry->annual.mask ? (double)entry->worst_calendar_cents : NAN,
        entry && entry->calendar_detail.known ? entry->calendar_detail.max_drawdown : NAN,
        genome->direction, genome->filter, genome->stop_period, genome->stop_multiple, genome->target, genome->risk_bp,
        genome->entry.kind, genome->entry.mode, genome->entry.first, genome->entry.second, genome->entry.reverse,
        genome->exit.kind, genome->exit.mode, genome->exit.first, genome->exit.second, genome->exit.reverse,
        genome->entry.tree[0].op, genome->exit.tree[0].op, choice ? (double)field : NAN,
        choice ? choice->before : NAN, choice ? choice->after : NAN, scale,
        choice ? (double)role : NAN, op, depth, parent_op, sibling_op, left_op, right_op
    }};
    MvgpConditionVector conditions = model_condition_schema(contract);
    if(entry) {
        const int64_t from = contract->from > contract->first_bar ? contract->from : contract->first_bar;
        const GpLocalMeasurements measured = calendar_measurements(contract, calendar, entry, from);
        conditions = model_local_conditions(contract, &measured);
    }
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) {
        const uint64_t bit = UINT64_C(1) << i;
        row.features[MVGP_PREDICTION_MARGIN_OFFSET + i] = conditions.known & bit ? conditions.margin[i] : NAN;
        row.features[MVGP_PREDICTION_ACTIVE_OFFSET + i] = (conditions.active & bit) != 0;
    }
    return row;
}

static MvgpLearningRow neighbor_row(const Breeding *batch, const EvaluationCache *entry, GpNeighbor choice, unsigned int scale,
                                    uint64_t parent, double margin)
{
    return model_row(batch->contract, batch->calendar, &entry->candidate.genome, entry,
                     &choice, scale, parent, entry->training.family, margin);
}

enum { MODEL_BROAD_STRIDE = 4, MODEL_CONTROL_STRIDE = 4,
       MODEL_TRIAL_STRIDE = 8, MODEL_TRIALS_PER_LANE = 2, MODEL_NEIGHBOR_LOOKUP = 4096 };

static unsigned int pick_reward_member(uint32_t members, GpRandom *random)
{
    for(unsigned int skip = gp_pick(random, (unsigned int)__builtin_popcount(members)); skip; skip--)
        members &= members - 1u;
    return (unsigned int)__builtin_ctz(members);
}

static unsigned int pick_reward_group(const RewardGroups *groups, uint32_t allowed, bool tournament, GpRandom *random)
{
    uint32_t eligible[REWARD_PARENTS];
    unsigned int count = 0;
    for(unsigned int i = 0; i < groups->count; i++) {
        const uint32_t members = groups->members[i] & allowed;
        if(members) eligible[count++] = members;
    }
    uint32_t chosen = eligible[gp_pick(random, count)];
    if(tournament && count > 1) {
        const uint32_t other = eligible[gp_pick(random, count)];
        if(__builtin_ctz(other) < __builtin_ctz(chosen)) chosen = other;
    }
    return pick_reward_member(chosen, random);
}

static unsigned int reward_group_tournament(const Breeding *batch, unsigned int exclude, GpRandom *random)
{
    if(batch->reward_groups.count == batch->rewards->count)
        return reward_tournament(batch->rewards, exclude, random);
    uint32_t allowed = UINT32_MAX >> (REWARD_PARENTS - batch->rewards->count);
    if(exclude < batch->rewards->count) {
        const uint32_t bit = UINT32_C(1) << exclude;
        allowed &= ~bit;
        if(batch->reward_groups.count > 1) {
            for(unsigned int i = 0; i < batch->reward_groups.count; i++) {
                const uint32_t members = batch->reward_groups.members[i];
                if(members & bit) { allowed &= ~members; break; }
            }
        }
    }
    return pick_reward_group(&batch->reward_groups, allowed, true, random);
}

static unsigned int reward_parent_choice(const Breeding *batch, size_t index, GpRandom *random)
{
    const uint32_t choices = batch->reward_entry_alternatives;
    if(!choices || (batch->seeds[index] >> 48) % MODEL_CONTROL_STRIDE != 0)
        return reward_group_tournament(batch, batch->rewards->count, random);
    return pick_reward_member(choices, random);
}

static MvgpLearningRow reward_repair_row(const GpContract *contract, const CalendarWindow *calendar,
                                        const RewardParent *source, uint64_t family, EvaluationCache *cache,
                                        const EvaluationCache *measured,
                                        const GpNeighbor *change, unsigned int scale,
                                        const GpGenome *candidate, bool describe_candidate)
{
    GpIndividual parent = {.genome = source->genome};
    const EvaluationCache *score = measured ? measured : score_entry(cache, &parent, NULL, false);
    const uint64_t parent_key = bytes_key(&parent.genome, sizeof(parent.genome));
    if(!family && score) family = score->training.family;
    if(!measured && score && !score->candidate.scored) score = NULL;
    if(change && change->field != offsetof(GpGenome, risk_bp))
        parent.genome.risk_bp = candidate->risk_bp;
    const bool use_parent = change && !describe_candidate && change->field != offsetof(GpGenome, direction);
    return model_row(contract, calendar, use_parent ? &parent.genome : candidate,
                     score, change, scale, parent_key, family, NAN);
}

typedef struct {
    double best_score, best_blocks_margin, best_blocks_score;
    size_t best, best_blocks, compared, baseline;
    bool distinct;
} RewardStructureRanking;

static void rank_reward_structure_source(const Breeding *batch, const RewardParent *source, uint64_t family,
                                         const EvaluationCache *measured,
                                         unsigned int scale, const GpGenome *candidate, const GpNeighbor *change,
                                         bool describe_candidate, size_t index, RewardStructureRanking *ranking)
{
    const MvgpLearningRow row = reward_repair_row(batch->contract, batch->calendar,
        source, family, batch->score_cache, measured, change, scale, candidate, describe_candidate);
    double blocks_margin;
    const double score = mvgp_learning_repair_score(batch->reward_model, row.features, &blocks_margin);
    if(!isfinite(score)) return;
    if(ranking->compared && score != ranking->best_score) ranking->distinct = true;
    ranking->compared++;
    if(score > ranking->best_score || (score == ranking->best_score && index == ranking->baseline)) {
        ranking->best_score = score;
        ranking->best = index;
    }
    if(isfinite(blocks_margin) && (blocks_margin > ranking->best_blocks_margin ||
       (blocks_margin == ranking->best_blocks_margin && score > ranking->best_blocks_score))) {
        ranking->best_blocks_margin = blocks_margin;
        ranking->best_blocks_score = score;
        ranking->best_blocks = index;
    }
}

static void rank_reward_structure_choice(const Breeding *batch, unsigned int parent, unsigned int scale,
                                         const GpGenome *candidate, const GpNeighbor *change, bool describe_candidate, size_t index,
                                         RewardStructureRanking *ranking)
{
    rank_reward_structure_source(batch, &batch->rewards->parents[parent], batch->rewards->families[parent],
                                 NULL, scale, candidate, change, describe_candidate, index, ranking);
}

static size_t reward_structure_winner(const RewardStructureRanking *ranking, GpAncestry *ancestry,
                                      bool prefer_blocks)
{
    ancestry->repair_model_compared = ranking->compared > 1;
    const size_t general = ranking->distinct ? ranking->best : ranking->baseline;
    ancestry->repair_blocks_ranked = prefer_blocks && ancestry->repair_model_compared &&
        isfinite(ranking->best_blocks_margin);
    const size_t winner = ancestry->repair_blocks_ranked ? ranking->best_blocks : general;
    ancestry->repair_model_selected = ancestry->repair_model_compared &&
        (ranking->distinct || ancestry->repair_blocks_ranked);
    ancestry->repair_blocks_changed = winner != general;
    ancestry->repair_model_changed = winner != ranking->baseline;
    return winner;
}

static bool propose_entry_class_crossover(const Breeding *batch, unsigned int parent, uint16_t direction,
                                          GpRandom *random, GpGenome *genome, GpAncestry *ancestry);

static bool propose_direction_isolation(const Breeding *batch, uint64_t probe, GpRandom *random,
                                       GpGenome *genome, GpAncestry *ancestry)
{
    const RewardParents *book = batch->rewards;
    const uint16_t side = probe % 2u;
    const unsigned int first = (probe / 2u) % book->count;
    if((probe / 2u) & 1u) {
        unsigned int attempted = 0;
        for(unsigned int i = 0; i < book->count && attempted < MODEL_ALTERNATIVES; i++) {
            const unsigned int parent = (first + i) % book->count;
            if(book->parents[parent].genome.direction != 2 || !book->execution_families[parent][0]) continue;
            attempted++;
            if(!propose_entry_class_crossover(batch, parent, side, random, genome, ancestry)) continue;
            ancestry->reward_parent = book->parents[parent].key;
            ancestry->reward_parent_slot = (uint16_t)(parent + 1);
            ancestry->reward_repair = REWARD_REPAIR_STRUCTURE;
            ancestry->compound_repair = REWARD_COMPOUND_DIRECTION_CROSSOVER;
            return true;
        }
    }
    const GpNeighbor change = {offsetof(GpGenome, direction), 2, side};
    GpGenome candidates[MODEL_ALTERNATIVES];
    unsigned int parents[MODEL_ALTERNATIVES];
    size_t used = 0;
    for(unsigned int i = 0; i < book->count && used < MODEL_ALTERNATIVES; i++) {
        const unsigned int parent = (first + i) % book->count;
        const GpGenome *base = &book->parents[parent].genome;
        if(base->direction != 2 || !book->execution_families[parent][0]) continue;
        GpIndividual candidate = {.genome = *base};
        candidate.genome.direction = side;
        if(reward_trial_known(batch->contract, batch->score_cache, batch->verdict_cache, &candidate)) continue;
        candidates[used] = candidate.genome;
        parents[used++] = parent;
    }
    if(!used) return false;
    const bool compare = batch->reward_model && used > 1;
    const bool guide = compare && gp_pick(random, MODEL_CONTROL_STRIDE) != 0;
    RewardStructureRanking ranking = {.best_score = -INFINITY, .best_blocks_margin = -INFINITY};
    for(size_t i = 0; guide && i < used; i++)
        rank_reward_structure_choice(batch, parents[i], 0, &candidates[i], &change, false, i, &ranking);
    *ancestry = (GpAncestry){.operation = direction_isolation, .reward_repair = REWARD_REPAIR_STRUCTURE,
        .repair_change = change, .repair_model_control = compare && !guide};
    const size_t winner = reward_structure_winner(&ranking, ancestry, false);
    const unsigned int parent = parents[winner];
    ancestry->reward_parent = book->parents[parent].key;
    ancestry->reward_parent_slot = (uint16_t)(parent + 1);
    *genome = candidates[winner];
    return true;
}

static bool propose_entry_class_crossover(const Breeding *batch, unsigned int parent, uint16_t direction,
                                          GpRandom *random, GpGenome *genome, GpAncestry *ancestry)
{
    if(!batch->rewards->execution_families[parent][0]) return false;
    const GpGenome *source = &batch->rewards->parents[parent].genome;
    const unsigned int own_class = entry_class(source);
    const unsigned int first = gp_pick(random, GP_ENTRY_BRANCHES);
    unsigned int scanned[GP_ENTRY_BRANCHES] = {0}, offsets[GP_ENTRY_BRANCHES] = {0};
    for(unsigned int kind = 0; kind < GP_ENTRY_BRANCHES; kind++) {
        const unsigned int count = batch->entry_class_count[direction][kind];
        if(kind == own_class) scanned[kind] = count;
        else if(count) offsets[kind] = gp_pick(random, count);
    }
    GpGenome fresh[MODEL_ALTERNATIVES];
    unsigned int donors[MODEL_ALTERNATIVES];
    size_t used = 0;
    while(used < MODEL_ALTERNATIVES) {
        const size_t before = used;
        for(unsigned int step = 0; step < GP_ENTRY_BRANCHES && used < MODEL_ALTERNATIVES; step++) {
            const unsigned int kind = (first + step) % GP_ENTRY_BRANCHES;
            const unsigned int count = batch->entry_class_count[direction][kind];
            const unsigned int *members = batch->entry_class_donors[direction][kind];
            while(scanned[kind] < count) {
                const unsigned int donor = members[(offsets[kind] + scanned[kind]++) % count];
                const GpGenome *replacement = &batch->state->current[donor].genome;
                GpIndividual candidate = {.genome = *source};
                candidate.genome.direction = direction;
                candidate.genome.entry = replacement->entry;
                candidate.genome.filter = replacement->filter;
                if(reward_trial_known(batch->contract, batch->score_cache, batch->verdict_cache, &candidate)) continue;
                donors[used] = donor;
                fresh[used++] = candidate.genome;
                break;
            }
        }
        if(used == before) break;
    }
    if(!used) return false;
    const bool compare = batch->reward_model && used > 1;
    const bool guide = compare && gp_pick(random, MODEL_CONTROL_STRIDE) != 0;
    RewardStructureRanking ranking = {.best_score = -INFINITY, .best_blocks_margin = -INFINITY,
                                      .baseline = gp_pick(random, (unsigned int)used)};
    for(size_t i = 0; guide && i < used; i++)
        rank_reward_structure_choice(batch, parent, 0, &fresh[i], NULL, false, i, &ranking);
    const size_t winner = reward_structure_winner(&ranking, ancestry, false);
    *genome = fresh[winner];
    ancestry->operation = direction == source->direction ? entry_class_crossover : direction_crossover;
    ancestry->donor = (uint16_t)(donors[winner] + 1);
    ancestry->repair_model_control = compare && !guide;
    return true;
}

static size_t fresh_reward_protection_choices(const Breeding *batch, const GpGenome *base, uint64_t step,
                                              GpGenome *fresh, size_t capacity, MgenVerdictCache *verdicts)
{
    GpProtectionNeighbor choices[MODEL_ALTERNATIVES];
    const size_t count = gp_robust_protection_choices(base, step, choices, MODEL_ALTERNATIVES);
    size_t used = 0;
    for(size_t i = 0; i < count && used < capacity; i++) {
        GpIndividual candidate = {.genome = *base};
        candidate.genome.stop_multiple = choices[i].stop_multiple;
        candidate.genome.target = choices[i].target;
        if(reward_trial_known(batch->contract, batch->score_cache, verdicts, &candidate)) continue;
        fresh[used++] = candidate.genome;
    }
    return used;
}

static void prepare_reward_exit_sweep(Breeding *batch)
{
    const double limit = batch->contract->risk.max_drawdown_pct;
    if(!(batch->contract->drawdown_stages & GP_DD_MONTE_CARLO_BLOCKS) || limit <= 0) return;
    const RewardParents *book = batch->rewards;
    const GpRule *leading_exit = &book->parents[0].genome.exit;
    batch->reward_exit_leading = gp_exit_period_pairs_supported(leading_exit) && book->blocks_drawdown[0] > limit;
    unsigned int best = 0;
    for(unsigned int slot = 1; slot < book->count; slot++) {
        const GpRule *exit = &book->parents[slot].genome.exit;
        if(!gp_exit_period_pairs_supported(exit) || !(book->blocks_drawdown[slot] > limit)) continue;
        const bool different_exit = memcmp(exit, leading_exit, sizeof(*exit)) != 0;
        const bool different_entry = (batch->reward_entry_alternatives & (UINT32_C(1) << slot)) != 0;
        const unsigned int rank = 2u * different_exit + different_entry;
        if(rank <= best) continue;
        best = rank;
        batch->reward_exit_alternate = slot;
        batch->reward_exit_crossable = different_exit && batch->reward_exit_leading;
        if(best == 3) break;
    }
}

static size_t fresh_reward_exit_period_choices(const Breeding *batch, const GpGenome *base, uint64_t step,
                                               unsigned int scale, GpGenome *fresh, GpNeighbor *changes, size_t capacity,
                                               MgenVerdictCache *verdicts)
{
    GpExitPeriodPair choices[MODEL_ALTERNATIVES];
    const size_t count = gp_robust_exit_period_pairs(base, step, scale, choices, MODEL_ALTERNATIVES);
    const size_t tree_start = offsetof(GpGenome, exit) + offsetof(GpRule, tree);
    const size_t tree_end = offsetof(GpGenome, exit) + sizeof(GpRule);
    size_t used = 0;
    for(size_t i = 0; i < count && used < capacity; i++) {
        GpIndividual candidate = {.genome = *base};
        gp_apply_neighbor(&candidate.genome, choices[i].first);
        gp_apply_neighbor(&candidate.genome, choices[i].second);
        if(reward_trial_known(batch->contract, batch->score_cache, verdicts, &candidate)) continue;
        const size_t first = choices[i].first.field, second = choices[i].second.field;
        const bool first_in_tree = first >= tree_start && first < tree_end;
        const bool second_in_tree = second >= tree_start && second < tree_end;
        changes[used] = first_in_tree && !second_in_tree ? choices[i].first : choices[i].second;
        fresh[used++] = candidate.genome;
    }
    return used;
}

typedef struct { GpNeighbor change, second; uint16_t risk_bp; } RewardStructureChoice;

static void apply_reward_structure(GpGenome *genome, const RewardStructureChoice *choice)
{
    genome->risk_bp = choice->risk_bp;
    gp_apply_neighbor(genome, choice->change);
    if(choice->second.before != choice->second.after) gp_apply_neighbor(genome, choice->second);
}

static size_t fresh_reward_structure_choices(const Breeding *batch, const GpGenome *base,
                                             const GpNeighbor *choices, size_t count,
                                             MgenVerdictCache *verdicts, RewardStructureChoice *fresh,
                                             size_t capacity)
{
    size_t used = 0;
    for(size_t i = 0; i < count && used < capacity; i++) {
        GpIndividual candidate = {.genome = *base};
        gp_apply_neighbor(&candidate.genome, choices[i]);
        if(reward_trial_known(batch->contract, batch->score_cache, verdicts, &candidate)) continue;
        fresh[used++] = (RewardStructureChoice){.change = choices[i], .risk_bp = base->risk_bp};
    }
    return used;
}

static bool propose_holdout_structure_repair(const Breeding *batch, uint64_t seed, unsigned int scale,
                                             bool measured_parent, GpRandom *random, GpGenome *genome, GpAncestry *ancestry)
{
    const uint64_t turn = batch->state->search_generation + batch->wave;
    const bool entry_timing = !measured_parent && ((turn / 2u) & 1u) != 0;
    const bool try_bounded_exit = !measured_parent && !entry_timing && ((turn / 4u) & 1u) != 0;
    const uint64_t sweep = measured_parent ? turn : entry_timing ? turn / 4u : turn / 8u;
    const unsigned int first = sweep % GP_ENTRY_BRANCHES;
    const unsigned int novel = measured_parent && (turn & 1u) ? batch->holdout_novel_entries : 0;
    const unsigned int choices = novel ? GP_ENTRY_BRANCHES * 2u : GP_ENTRY_BRANCHES;
    for(unsigned int offset = 0; offset < choices; offset++) {
        const unsigned int kind = (first + offset) % GP_ENTRY_BRANCHES;
        if(novel && ((novel & (1u << kind)) != 0) != (offset < GP_ENTRY_BRANCHES)) continue;
        const HoldoutDrawdownRepair *sizing = &batch->holdout_drawdown_repairs[kind];
        const bool bounded_exit = try_bounded_exit && sizing->cap_bp;
        const HoldoutDrawdownRepair *repair = bounded_exit ? sizing : &batch->holdout_structure_repairs[kind];
        if((batch->approved_entry_classes & (1u << kind)) || !repair->parent.key[0] ||
           (measured_parent && repair->parent.cents <= 0)) continue;
        const GpGenome *base = &repair->parent.genome;
        GpGenome sized;
        if(bounded_exit) {
            const unsigned int width = sizing->cap_bp - sizing->floor_bp + 1u;
            sized = *base;
            sized.risk_bp = (uint16_t)(sizing->floor_bp + (seed >> 40) % width);
            base = &sized;
        }
        GpGenome candidates[MODEL_ALTERNATIVES];
        GpNeighbor changes[MODEL_ALTERNATIVES] = {0};
        enum RewardCompoundRepair compounds[MODEL_ALTERNATIVES] = {0};
        size_t used = 0;
        if(!entry_timing && fresh_reward_protection_choices(batch, base, seed, &candidates[used], 1, batch->verdict_cache))
            compounds[used++] = REWARD_COMPOUND_PROTECTION;
        if(!entry_timing && fresh_reward_exit_period_choices(batch, base, seed >> 20, scale, &candidates[used],
                                                            &changes[used], 1, batch->verdict_cache)) {
            const GpGenome *exit_variant = &candidates[used];
            compounds[used++] = REWARD_COMPOUND_EXIT_PERIODS;
            if((measured_parent || bounded_exit) && fresh_reward_protection_choices(batch, exit_variant, seed >> 32,
                                                                                   &candidates[used], 1, batch->verdict_cache)) {
                changes[used] = changes[used - 1];
                compounds[used++] = REWARD_COMPOUND_EXIT_PROTECTION;
            }
        }
        GpNeighbor neighbors[12];
        const size_t count = gp_robust_neighbor_choices(base, seed >> 8, scale, entry_timing, neighbors,
                                                        sizeof(neighbors) / sizeof(*neighbors));
        RewardStructureChoice singles[MODEL_ALTERNATIVES];
        const size_t available = fresh_reward_structure_choices(batch, base, neighbors, count, batch->verdict_cache,
                                                                 singles, MODEL_ALTERNATIVES - used);
        for(size_t i = 0; i < available; i++) {
            GpGenome candidate = *base;
            apply_reward_structure(&candidate, &singles[i]);
            size_t j = 0;
            while(j < used && !same_genome(&candidate, &candidates[j])) j++;
            if(j != used) continue;
            candidates[used] = candidate;
            changes[used++] = singles[i].change;
        }
        if(!used) continue;
        const bool compare = batch->reward_model && used > 1;
        const bool guide = compare && gp_pick(random, MODEL_CONTROL_STRIDE) != 0;
        RewardStructureRanking ranking = {.best_score = -INFINITY, .best_blocks_margin = -INFINITY,
                                           .baseline = gp_pick(random, (unsigned int)used)};
        for(size_t i = 0; guide && i < used; i++)
            rank_reward_structure_source(batch, &repair->parent, repair->family, &repair->local_score, scale, &candidates[i],
                                         changes[i].before != changes[i].after ? &changes[i] : NULL,
                                         compounds[i] != REWARD_COMPOUND_NONE, i, &ranking);
        const char *operation = measured_parent ? measured_parent_operation : bounded_exit ? holdout_bounded_exit_operation :
            entry_timing ? holdout_entry_timing_operation :
            repair->parent.cents > 0 ? holdout_profit_exit_operation : holdout_structure_operation;
        const unsigned int parent_slot = bounded_exit ? HOLDOUT_DRAWDOWN_ENTRY_BASE : HOLDOUT_STRUCTURE_ENTRY_BASE;
        *ancestry = (GpAncestry){.operation = operation,
                                .reward_parent = repair->parent.key,
                                .reward_parent_slot = (uint16_t)(parent_slot + kind),
                                .reward_repair = REWARD_REPAIR_STRUCTURE};
        const size_t winner = reward_structure_winner(&ranking, ancestry, false);
        ancestry->compound_repair = compounds[winner];
        ancestry->repair_change = changes[winner];
        ancestry->repair_model_control = compare && !guide;
        *genome = candidates[winner];
        return true;
    }
    return false;
}

static size_t fresh_reward_entry_pairs(const Breeding *batch, const GpGenome *base, uint64_t step,
                                       const GpNeighbor *primary, size_t count, RewardStructureChoice *choices,
                                       size_t capacity)
{
    if(count > MODEL_ALTERNATIVES) count = MODEL_ALTERNATIVES;
    size_t used = 0;
    char first_key[65];
    for(size_t i = 0; i < count && used < capacity; i++) {
        GpGenome intermediate = *base;
        gp_apply_neighbor(&intermediate, primary[i]);
        GpNeighbor fine[MODEL_ALTERNATIVES];
        const size_t fine_count = gp_robust_neighbor_choices(&intermediate, (step >> 16) + i, 0,
                                                              true, fine, MODEL_ALTERNATIVES);
        for(size_t j = 0; j < fine_count; j++) {
            if(fine[j].field == primary[i].field) continue;
            GpIndividual candidate = {.genome = intermediate};
            gp_apply_neighbor(&candidate.genome, fine[j]);
            char key[65];
            if(score_entry(batch->score_cache, &candidate, NULL, false) ||
               !gp_hint_key(batch->contract, &candidate.genome, key) ||
               (used && !memcmp(first_key, key, sizeof key)) ||
               mgen_verdict_known(batch->verdict_cache, key)) continue;
            if(!used) memcpy(first_key, key, sizeof key);
            choices[used++] = (RewardStructureChoice){.change = primary[i], .second = fine[j], .risk_bp = base->risk_bp};
            break;
        }
    }
    return used;
}

static bool reward_structure_at_risk(const Breeding *batch, unsigned int parent, uint64_t step, unsigned int scale,
                                     uint16_t risk_bp, uint16_t compare_risk_bp, bool entry_only,
                                     GpGenome *genome, GpAncestry *ancestry)
{
    GpGenome base = batch->rewards->parents[parent].genome;
    base.risk_bp = risk_bp;
    const bool entry_trial = entry_only && batch->reward_model;
    bool guide = !entry_only && batch->reward_model && step % MODEL_CONTROL_STRIDE;
    if(!entry_only && !batch->approved_execution_family && (step >> 40) % MODEL_CONTROL_STRIDE == 0) {
        GpGenome fresh[MODEL_ALTERNATIVES];
        GpNeighbor changes[MODEL_ALTERNATIVES] = {0};
        const size_t capacity = guide ? MODEL_ALTERNATIVES : 1;
        const bool periods = (step >> 44) & 1u;
        MgenVerdictCache *verdicts = batch->approved_execution_family ? NULL : batch->verdict_cache;
        const size_t count = periods ? fresh_reward_exit_period_choices(batch, &base, step, scale, fresh, changes, capacity, verdicts) :
                                       fresh_reward_protection_choices(batch, &base, step, fresh, capacity, verdicts);
        if(count) {
            RewardStructureRanking ranking = {.best_score = -INFINITY, .best_blocks_margin = -INFINITY};
            for(size_t i = 0; count > 1 && i < count; i++)
                rank_reward_structure_choice(batch, parent, scale, &fresh[i], periods ? &changes[i] : NULL, periods, i, &ranking);
            const size_t winner = reward_structure_winner(&ranking, ancestry, true);
            *genome = fresh[winner];
            ancestry->compound_repair = periods ? REWARD_COMPOUND_EXIT_PERIODS : REWARD_COMPOUND_PROTECTION;
            ancestry->repair_change = changes[winner];
            ancestry->repair_model_control = batch->reward_model && !guide;
            return true;
        }
    }
    const uint64_t shortlist_step = entry_trial ? step & UINT32_MAX : step;
    GpNeighbor neighbors[12];
    const bool adjust_entry = entry_only ||
        (!batch->approved_execution_family && (step >> 32) % MODEL_CONTROL_STRIDE == 0);
    const size_t neighbors_count = gp_robust_neighbor_choices(&base, shortlist_step, scale, adjust_entry,
                                                              neighbors, sizeof(neighbors) / sizeof(neighbors[0]));
    MgenVerdictCache *verdicts = entry_only || !batch->approved_execution_family ? batch->verdict_cache : NULL;
    RewardStructureChoice choices[MODEL_ALTERNATIVES];
    const size_t capacity = entry_trial || guide ? MODEL_ALTERNATIVES : 1;
    const bool reserve_pair = entry_only && scale && (entry_trial || (step >> 24) % MODEL_CONTROL_STRIDE == 0);
    size_t count = fresh_reward_structure_choices(batch, &base, neighbors, neighbors_count,
                                                  verdicts, choices, capacity);
    size_t pair_count = 0;
    if(entry_only && (reserve_pair || !count)) {
        RewardStructureChoice pairs[2];
        pair_count = fresh_reward_entry_pairs(batch, &base, shortlist_step, neighbors, neighbors_count,
                                              pairs, entry_trial && !count ? 2 : 1);
        if(count > capacity - pair_count) count = capacity - pair_count;
        memcpy(choices + count, pairs, pair_count * sizeof(*pairs));
        count += pair_count;
    }
    if(!count) return false;
    if(guide && compare_risk_bp && compare_risk_bp != risk_bp) {
        GpGenome alternate = base;
        alternate.risk_bp = compare_risk_bp;
        RewardStructureChoice alternatives[MODEL_ALTERNATIVES - 1];
        const size_t reserved = count < MODEL_ALTERNATIVES / 2 ? count : MODEL_ALTERNATIVES / 2;
        const size_t added = fresh_reward_structure_choices(batch, &alternate, neighbors, neighbors_count,
                                                           verdicts, alternatives, MODEL_ALTERNATIVES - reserved);
        if(added) {
            if(count > MODEL_ALTERNATIVES - added) count = MODEL_ALTERNATIVES - added;
            memcpy(choices + count, alternatives, added * sizeof(*alternatives));
            count += added;
        }
    }
    RewardStructureRanking ranking = {.best_score = -INFINITY, .best_blocks_margin = -INFINITY};
    if(entry_trial) {
        GpRandom random = gp_draw_stream(step >> 34, GP_RNG_PROPOSAL_MODEL, 0);
        guide = gp_pick(&random, MODEL_CONTROL_STRIDE) != 0;
        ranking.baseline = gp_pick(&random, (unsigned int)count);
        ancestry->approved_entry_arm = guide ? APPROVED_ENTRY_GUIDED : APPROVED_ENTRY_CONTROL;
        ancestry->approved_entry_shortlist_size = (uint8_t)count;
        ancestry->approved_entry_pair_count = (uint8_t)pair_count;
    }
    for(size_t i = 0; guide && count > 1 && i < count; i++) {
        const RewardStructureChoice choice = choices[i];
        GpGenome candidate = base;
        apply_reward_structure(&candidate, &choice);
        const bool entry_pair = choice.second.before != choice.second.after;
        rank_reward_structure_choice(batch, parent, scale, &candidate, &choice.change, entry_pair, i, &ranking);
    }
    const RewardStructureChoice chosen = choices[reward_structure_winner(&ranking, ancestry, !entry_only)];
    ancestry->repair_model_control = batch->reward_model && !guide;
    if(chosen.second.before != chosen.second.after)
        ancestry->compound_repair = REWARD_COMPOUND_ENTRY_PERIODS;
    ancestry->repair_change = chosen.change;
    *genome = base;
    apply_reward_structure(genome, &chosen);
    return true;
}

static bool reward_structural_repair(const Breeding *batch, unsigned int parent, uint64_t step, unsigned int scale,
                                     GpGenome *genome, GpAncestry *ancestry)
{
    const uint16_t original_risk = batch->rewards->parents[parent].genome.risk_bp;
    if(batch->rewards->execution_families[parent][0]) {
        if((step >> 32) % MODEL_CONTROL_STRIDE != 0) return false;
        return reward_structure_at_risk(batch, parent, step, scale, original_risk, 0, true, genome, ancestry);
    }
    const double limit = batch->contract->risk.max_drawdown_pct;
    if(!(batch->contract->drawdown_stages & GP_DD_MONTE_CARLO_BLOCKS) || limit <= 0 ||
       batch->rewards->blocks_drawdown[parent] <= limit) return false;
    uint16_t probes[REWARD_RISK_PROBES];
    if(batch->approved_execution_family || !reward_risk_probes(batch, parent, false, probes))
        return reward_structure_at_risk(batch, parent, step, scale, original_risk, 0, false, genome, ancestry);
    const uint16_t reduced_risk = probes[(step >> 8) % REWARD_RISK_PROBES];
    const bool reduced_first = (step / MODEL_CONTROL_STRIDE) % 2 != 0;
    const uint16_t first = reduced_first ? reduced_risk : original_risk;
    const uint16_t second = reduced_first ? original_risk : reduced_risk;
    return reward_structure_at_risk(batch, parent, step, scale, first, second, false, genome, ancestry) ||
           reward_structure_at_risk(batch, parent, step, scale, second, 0, false, genome, ancestry);
}

_Static_assert(SEARCH_MEDIUM == SEARCH_BROAD + MVGP_LEARNING_MEDIUM &&
               SEARCH_FINE == SEARCH_BROAD + MVGP_LEARNING_FINE &&
               GP_MAX_MEMBERS < UINT16_MAX, "Model trial indices must fit in their fields.");
_Static_assert(MODEL_NEIGHBOR_LOOKUP > GP_MAX_MEMBERS + GP_POPULATION,
               "model neighbor lookup capacity");
typedef struct {
    const GpGenome *parent;
    GpNeighbor choice;
    uint64_t hash;
    bool variant;
} ModelVariant;

typedef struct {
    GpNeighbor choices[MODEL_ALTERNATIVES];
    uint64_t hashes[MODEL_ALTERNATIVES], parent_key;
    size_t first, count;
    unsigned int scale;
    bool control;
} ModelAlternatives;

typedef struct {
    size_t slots[MODEL_BROAD_STRIDE];
    bool control;
} ModelBroadGroup;

typedef struct { size_t slot, choice; } ModelPick;

static uint64_t construction_cpu_clock(void);

static ModelVariant *model_variant_slot(ModelVariant *variants, const GpGenome *genome, uint64_t hash)
{
    size_t index = hash % MODEL_NEIGHBOR_LOOKUP;
    while(variants[index].parent) {
        const ModelVariant *known = &variants[index];
        if(known->hash == hash) {
            GpGenome candidate = *known->parent;
            if(known->variant) gp_apply_neighbor(&candidate, known->choice);
            if(same_genome(genome, &candidate)) break;
        }
        index = (index + 1) % MODEL_NEIGHBOR_LOOKUP;
    }
    return &variants[index];
}

static void fresh_model_choices(ModelAlternatives *candidate, const Breeding *batch, unsigned int parent,
                                const GpNeighbor *choices, size_t possible, unsigned int scale,
                                EvaluationCache *cache, ModelVariant *variants, const GpGenome *exclude,
                                uint64_t excluded_hash)
{
    const GpGenome *genome = &batch->state->current[parent].genome;
    candidate->scale = scale;
    candidate->parent_key = bytes_key(genome, sizeof(*genome));
    for(size_t j = 0; j < possible; j++) {
        GpIndividual variant = {.genome = *genome};
        gp_apply_neighbor(&variant.genome, choices[j]);
        const uint64_t hash = bytes_key(&variant.genome, sizeof(variant.genome));
        if((exclude && hash == excluded_hash && same_genome(exclude, &variant.genome)) ||
           model_variant_slot(variants, &variant.genome, hash)->parent ||
           score_entry_hashed(cache, &variant, hash, NULL, false))
            continue;
        candidate->hashes[candidate->count] = hash;
        candidate->choices[candidate->count++] = choices[j];
    }
}

static size_t schedule_broad_neighbors(const Breeding *batch, size_t last, const double *margins,
                                       unsigned int *broad_parents, bool *broad_control,
                                       ModelBroadGroup *groups, bool model, uint64_t seed)
{
    unsigned int parents[GP_BRANCHES];
    for(size_t i = 0; i < GP_BRANCHES; i++) parents[i] = GP_POPULATION;
    for(unsigned int i = 0; i < batch->state->count; i++) {
        if(!isfinite(margins[i])) continue;
        const unsigned int branch = gp_genome_branch(&batch->state->current[i].genome);
        if(parents[branch] == GP_POPULATION || margins[i] > margins[parents[branch]]) parents[branch] = i;
    }
    size_t slots = 0, count = 0;
    for(size_t i = batch->first_slot; i < last && i < batch->adaptive_slots; i++) {
        const SearchTicket ticket = batch->scheduled[i];
        if(ticket.category != SEARCH_BROAD || !(ticket.turn & 1u) ||
           i == batch->constructor_slot || i == batch->partner_slot) continue;
        ModelBroadGroup *group = &groups[count];
        group->slots[slots++] = i;
        if(slots != MODEL_BROAD_STRIDE) continue;
        GpRandom random = gp_draw_stream(seed, GP_RNG_PROPOSAL_MODEL, (UINT64_C(1) << 62) | count / MODEL_CONTROL_STRIDE);
        group->control = !model || count % MODEL_CONTROL_STRIDE == gp_pick(&random, MODEL_CONTROL_STRIDE);
        for(size_t j = 0; j < MODEL_BROAD_STRIDE; j++) {
            const size_t slot = group->slots[j];
            broad_parents[slot] = parents[batch->scheduled[slot].branch];
            broad_control[slot] = group->control;
        }
        count++;
        slots = 0;
    }
    return count;
}

static size_t pick_model_sibling(const ModelAlternatives *candidate, const GpGenome *genome,
                                 ModelVariant *variants, const double *scores, GpRandom *random, bool control,
                                 bool *competitive)
{
    size_t choices[MODEL_ALTERNATIVES], count = 0, best = SIZE_MAX;
    for(size_t j = 0; j < candidate->count; j++) {
        GpGenome variant = *genome;
        gp_apply_neighbor(&variant, candidate->choices[j]);
        if(model_variant_slot(variants, &variant, candidate->hashes[j])->parent) continue;
        if(!control) {
            const double score = scores[candidate->first + j];
            if(!isfinite(score)) continue;
            if(best == SIZE_MAX || score > scores[candidate->first + best]) best = j;
        }
        choices[count++] = j;
    }
    if(competitive) *competitive = count > 1;
    if(!count) return SIZE_MAX;
    return control ? choices[gp_pick(random, (unsigned int)count)] : best;
}

static ModelPick pick_model_group(const Breeding *batch, const ModelBroadGroup *group, const ModelAlternatives *pending,
                                  ModelVariant *variants, const double *scores, GpRandom *random, bool control)
{
    ModelPick best = {.slot = SIZE_MAX, .choice = SIZE_MAX};
    size_t qualified = 0;
    double best_score = -INFINITY;
    for(size_t j = 0; j < MODEL_BROAD_STRIDE; j++) {
        const size_t slot = group->slots[j];
        const ModelAlternatives *candidate = &pending[slot];
        if(!candidate->count) continue;
        const unsigned int parent = batch->planned_neighbors[slot].parent;
        const size_t choice = pick_model_sibling(candidate, &batch->state->current[parent].genome,
                                                 variants, scores, random, control, NULL);
        if(choice == SIZE_MAX) continue;
        if(control) {
            if(gp_pick(random, (unsigned int)++qualified)) continue;
        } else {
            const double score = scores[candidate->first + choice];
            if(score <= best_score) continue;
            best_score = score;
        }
        best = (ModelPick){slot, choice};
    }
    return best;
}

static bool broad_scores_complete(const ModelBroadGroup *group, const ModelAlternatives *pending, const double *scores)
{
    for(size_t j = 0; j < MODEL_BROAD_STRIDE; j++) {
        const ModelAlternatives *candidate = &pending[group->slots[j]];
        for(size_t k = 0; k < candidate->count; k++)
            if(!isfinite(scores[candidate->first + k])) return false;
    }
    return true;
}

static void plan_model_neighbor(Breeding *batch, size_t index, const ModelAlternatives *candidate, ModelPick pick,
                                ModelVariant *variants, const double *margins, enum MvgpLearningArm arm)
{
    ModelNeighbor *planned = &batch->planned_neighbors[index];
    const ModelNeighbor *source = &batch->planned_neighbors[pick.slot];
    const unsigned int parent = source->parent;
    const unsigned int category = pick.slot >= batch->adaptive_slots ? SEARCH_ORDINARY : batch->scheduled[pick.slot].category;
    const GpGenome *genome = &batch->state->current[parent].genome;
    *planned = (ModelNeighbor){.choice = candidate->choices[pick.choice], .parent = parent,
        .parent_random_end = category == SEARCH_ORDINARY ? source->parent_random_end : 0,
        .ready = true, .arm = arm, .category = category};
    if(arm != MVGP_LEARNING_NONE)
        planned->row = neighbor_row(batch, batch->scores[parent], planned->choice, candidate->scale,
                                    candidate->parent_key, margins[parent]);
    GpGenome variant = *genome;
    gp_apply_neighbor(&variant, planned->choice);
    const uint64_t hash = candidate->hashes[pick.choice];
    *model_variant_slot(variants, &variant, hash) =
        (ModelVariant){.parent = genome, .choice = planned->choice, .hash = hash, .variant = true};
}

static bool same_model_pick(const Breeding *batch, const ModelAlternatives *pending, ModelPick control, ModelPick guided)
{
    if(control.slot == guided.slot && control.choice == guided.choice) return true;
    const ModelAlternatives *left = &pending[control.slot], *right = &pending[guided.slot];
    if(left->hashes[control.choice] != right->hashes[guided.choice]) return false;
    GpGenome first = batch->state->current[batch->planned_neighbors[control.slot].parent].genome;
    GpGenome second = batch->state->current[batch->planned_neighbors[guided.slot].parent].genome;
    gp_apply_neighbor(&first, left->choices[control.choice]);
    gp_apply_neighbor(&second, right->choices[guided.choice]);
    return same_genome(&first, &second);
}

static bool plan_model_trial(Breeding *batch, const ModelAlternatives *pending, ModelPick control, ModelPick guided,
                             ModelVariant *variants, const double *margins, size_t ordinary_start, size_t *reserve)
{
    if(control.choice == SIZE_MAX || guided.choice == SIZE_MAX) return false;
    const bool shared = same_model_pick(batch, pending, control, guided);
    if(!shared && *reserve <= ordinary_start) return false;
    plan_model_neighbor(batch, control.slot, &pending[control.slot], control, variants, margins, MVGP_LEARNING_CONTROL);
    ModelNeighbor *primary = &batch->planned_neighbors[control.slot];
    primary->trial = true;
    if(!shared) {
        const size_t peer = --*reserve;
        plan_model_neighbor(batch, peer, &pending[guided.slot], guided, variants, margins, MVGP_LEARNING_GUIDED);
        primary->trial_peer = (uint16_t)(peer + 1);
        batch->planned_neighbors[peer].trial = true;
        batch->planned_neighbors[peer].trial_secondary = true;
    }
    return true;
}

static bool select_model_trial(uint64_t seed, size_t index, unsigned int used)
{
    if(used >= MODEL_TRIALS_PER_LANE) return false;
    GpRandom random = gp_draw_stream(seed, GP_RNG_PROPOSAL_MODEL, (UINT64_C(1) << 60) | index);
    return gp_pick(&random, MODEL_TRIAL_STRIDE) == 0;
}

static bool plan_broad_redraw(Breeding *batch, const ModelBroadGroup *group, const unsigned int *parents,
                              const ModelAlternatives *pending, ModelPick incumbent, size_t destination,
                              GpRandom *random, EvaluationCache *cache, ModelVariant *variants,
                              const double *margins, const MvgpLearningModel *model)
{
    const ModelAlternatives *original = &pending[incumbent.slot];
    GpGenome exclude = batch->state->current[parents[incumbent.slot]].genome;
    gp_apply_neighbor(&exclude, original->choices[incumbent.choice]);
    ModelAlternatives winner = {0};
    ModelPick best = {.slot = SIZE_MAX};
    double best_score = -INFINITY;
    for(size_t i = 0; i < MODEL_BROAD_STRIDE; i++) {
        const size_t slot = group->slots[i];
        const unsigned int parent = parents[slot];
        if(parent == GP_POPULATION || !isfinite(margins[parent])) continue;
        const GpGenome *genome = &batch->state->current[parent].genome;
        const uint64_t step = gp_random(random);
        const unsigned int scale = gp_pick(random, 2);
        GpNeighbor choices[MODEL_ALTERNATIVES];
        const size_t possible = gp_neighbor_choices(batch->contract->risk_domain, genome, step, scale,
                                                   choices, MODEL_ALTERNATIVES);
        if(possible < 2) continue;
        ModelAlternatives candidate = {0};
        fresh_model_choices(&candidate, batch, parent, choices, possible, scale, cache, variants,
                            &exclude, original->hashes[incumbent.choice]);
        for(size_t j = 0; j < candidate.count; j++) {
            const MvgpLearningRow row = neighbor_row(batch, batch->scores[parent], candidate.choices[j], scale,
                                                     candidate.parent_key, margins[parent]);
            double score;
            mvgp_learning_predict(model, row.features, 1, &score);
            if(!isfinite(score)) return false;
            if(score <= best_score) continue;
            best_score = score;
            best = (ModelPick){slot, j};
            winner = candidate;
        }
    }
    if(best.slot == SIZE_MAX) return false;
    batch->planned_neighbors[best.slot].parent = parents[best.slot];
    plan_model_neighbor(batch, destination, &winner, best, variants, margins, MVGP_LEARNING_GUIDED);
    return true;
}

static void prepare_model_neighbors(Breeding *batch, size_t last, const GpIndividual *items, size_t item_count,
                                    EvaluationCache *cache, MvgpLearning *learning)
{
    for(size_t i = batch->first_slot; i < last; i++) batch->planned_neighbors[i].ready = false;
    if(!batch->state->count) return;
    ModelAlternatives pending[GP_POPULATION] = {0};
    double rows[GP_POPULATION * MODEL_ALTERNATIVES * MVGP_LEARNING_FEATURES];
    double scores[GP_POPULATION * MODEL_ALTERNATIVES], trial_scores[GP_POPULATION * MODEL_ALTERNATIVES];
    bool guides[MVGP_LEARNING_LANE_COUNT], trials[MVGP_LEARNING_LANE_COUNT];
    unsigned int used[MVGP_LEARNING_LANE_COUNT] = {0};
    for(unsigned int lane = 0; lane < MVGP_LEARNING_LANE_COUNT; lane++) {
        guides[lane] = mvgp_learning_guides(learning, lane);
        trials[lane] = !batch->attempt && mvgp_learning_trial_lane(learning, lane);
    }
    const MvgpLearningModel *broad_shadow = guides[MVGP_LEARNING_BROAD] ? NULL : mvgp_learning_broad_shadow_model(learning);
    const double target = target_profit_rate(batch->contract);
    const double drawdown = development_drawdown_limit(batch->contract);
    double margins[GP_POPULATION];
    for(size_t i = 0; i < batch->state->count; i++) margins[i] = neighbor_margin(batch->scores[i], target, drawdown);
    const uint64_t group_seed = batch->seeds[batch->first_slot];
    unsigned int broad_parents[GP_POPULATION];
    bool broad_control[GP_POPULATION] = {0};
    ModelBroadGroup groups[GP_POPULATION / MODEL_BROAD_STRIDE];
    for(size_t i = batch->first_slot; i < last; i++) broad_parents[i] = GP_POPULATION;
    const size_t group_count = batch->attempt ? 0 :
        schedule_broad_neighbors(batch, last, margins, broad_parents, broad_control, groups,
                                 guides[MVGP_LEARNING_BROAD], group_seed);
    const size_t ordinary_start = batch->adaptive_slots + batch->complementary_slots + batch->mating_slots;
    size_t reserve = last;
    size_t eligible = 0, ordinary_slots = 0;
    ModelVariant variants[MODEL_NEIGHBOR_LOOKUP] = {0};
    for(size_t i = 0; i < item_count; i++) {
        const GpGenome *genome = &items[i].genome;
        const uint64_t hash = bytes_key(genome, sizeof(*genome));
        *model_variant_slot(variants, genome, hash) = (ModelVariant){.parent = genome, .hash = hash};
    }
    for(size_t i = batch->first_slot; i < last; i++) {
        ModelNeighbor *planned = &batch->planned_neighbors[i];
        const bool ordinary = i >= batch->adaptive_slots;
        const unsigned int category = ordinary ? SEARCH_ORDINARY : batch->scheduled[i].category;
        const bool broad = category == SEARCH_BROAD;
        const unsigned int lane = ordinary ? MVGP_LEARNING_BROAD : category - SEARCH_BROAD;
        const bool trial = !ordinary && trials[lane];
        uint64_t step;
        unsigned int parent, scale;
        GpRandom random = gp_draw_stream(batch->seeds[i], GP_RNG_PROPOSAL_MODEL, UINT64_MAX);
        if(ordinary) {
            if(batch->attempt || i < ordinary_start || reward_slot(batch, i)) continue;
            const size_t ordinal = ordinary_slots++;
            GpRandom group = gp_draw_stream(group_seed, GP_RNG_PROPOSAL_MODEL,
                                           (UINT64_C(1) << 63) | ordinal / MODEL_CONTROL_STRIDE);
            if(ordinal % MODEL_CONTROL_STRIDE != gp_pick(&group, MODEL_CONTROL_STRIDE)) continue;
            GpRandom parent_random = gp_draw_stream(batch->seeds[i], GP_RNG_PARENT, 0);
            if(ordinary_crossover(&parent_random)) continue;
            parent = tournament(batch, batch->families, &parent_random);
            planned->parent_random_end = parent_random.state;
            step = gp_random(&random);
            scale = gp_pick(&random, 2);
        } else if(broad) {
            parent = broad_parents[i];
            if(parent == GP_POPULATION) continue;
            step = gp_random(&random);
            scale = gp_pick(&random, 2);
        } else {
            const SearchTicket ticket = batch->scheduled[i];
            if(ticket.category != SEARCH_MEDIUM && ticket.category != SEARCH_FINE) continue;
            parent = neighbor_parent(batch, ticket, &step);
            scale = ticket.category == SEARCH_FINE ? 0 : 1;
        }
        const EvaluationCache *observation = batch->scores[parent];
        const double margin = margins[parent];
        if(!isfinite(margin)) continue;
        const GpGenome *genome = &batch->state->current[parent].genome;
        ModelAlternatives *candidate = &pending[i];
        GpNeighbor choices[MODEL_ALTERNATIVES];
        const size_t possible = gp_neighbor_choices(batch->contract->risk_domain, genome, step, scale,
                                                     choices, MODEL_ALTERNATIVES);
        if(possible < 2) continue;
        bool control = ordinary || (broad && broad_control[i]);
        if(!ordinary && !broad) {
            const size_t ordinal = eligible++;
            GpRandom group = gp_draw_stream(group_seed, GP_RNG_PROPOSAL_MODEL, ordinal / MODEL_CONTROL_STRIDE);
            control = ordinal % MODEL_CONTROL_STRIDE == gp_pick(&group, MODEL_CONTROL_STRIDE);
        }
        if(!control && !guides[lane] && !trial) continue;
        fresh_model_choices(candidate, batch, parent, choices, possible, scale, cache, variants, NULL, 0);
        if(!candidate->count) continue;
        if(!broad && candidate->count == 1) control = true;
        planned->parent = parent;
        candidate->control = control;
    }
    size_t rows_used = 0;
    for(unsigned int lane = 0; lane < MVGP_LEARNING_LANE_COUNT; lane++) {
        const bool shadow = lane == MVGP_LEARNING_BROAD && broad_shadow;
        if(!guides[lane] && !trials[lane] && !shadow) continue;
        const size_t first = rows_used;
        for(size_t i = batch->first_slot; i < last && i < batch->adaptive_slots; i++) {
            ModelAlternatives *candidate = &pending[i];
            if(batch->scheduled[i].category != SEARCH_BROAD + lane || !candidate->count ||
               (candidate->control && !trials[lane] && !shadow)) continue;
            const unsigned int parent = batch->planned_neighbors[i].parent;
            candidate->first = rows_used;
            for(size_t j = 0; j < candidate->count; j++) {
                const MvgpLearningRow row = neighbor_row(batch, batch->scores[parent], candidate->choices[j],
                                                         candidate->scale, candidate->parent_key, margins[parent]);
                memcpy(rows + rows_used++ * MVGP_LEARNING_FEATURES, row.features, sizeof(row.features));
            }
        }
        if(rows_used == first) continue;
        const double *features = rows + first * MVGP_LEARNING_FEATURES;
        const MvgpLearningModel *model = shadow ? broad_shadow : mvgp_learning_model(learning, lane);
        if(model) mvgp_learning_predict(model, features, rows_used - first, scores + first);
        if(trials[lane]) {
            const MvgpLearningModel *challenger = mvgp_learning_challenger(learning, lane);
            if(challenger == model)
                memcpy(trial_scores + first, scores + first, (rows_used - first) * sizeof(double));
            else mvgp_learning_predict(challenger, features, rows_used - first, trial_scores + first);
        }
    }
    size_t deployed_redraws = 0;
    for(size_t g = 0; g < group_count; g++) {
        const ModelBroadGroup *group = &groups[g];
        GpRandom random = gp_draw_stream(group_seed, GP_RNG_PROPOSAL_MODEL, (UINT64_C(1) << 61) | g);
        const unsigned int lane = MVGP_LEARNING_BROAD;
        if(trials[lane] && select_model_trial(group_seed, g, used[lane])) {
            GpRandom control_random = random;
            const ModelPick control = pick_model_group(batch, group, pending, variants, NULL, &control_random, true);
            const ModelPick guided = pick_model_group(batch, group, pending, variants, trial_scores, NULL, false);
            if(plan_model_trial(batch, pending, control, guided, variants, margins, ordinary_start, &reserve)) {
                used[lane]++;
                continue;
            }
        }
        const ModelPick pick = pick_model_group(batch, group, pending, variants, scores, &random, group->control);
        if(pick.choice == SIZE_MAX) continue;
        enum MvgpSkipAction action = MVGP_SKIP_KEEP;
        if(reserve > ordinary_start + deployed_redraws && (!group->control || broad_shadow) &&
           broad_scores_complete(group, pending, scores)) {
            const ModelPick best = group->control ?
                pick_model_group(batch, group, pending, variants, scores, NULL, false) : pick;
            if(best.choice != SIZE_MAX) {
                const double score = scores[pending[best.slot].first + best.choice];
                const enum MvgpSkipAction next = mvgp_learning_broad_action(learning, score, gp_random(&random));
                if(!group->control || next == MVGP_SKIP_SHADOW) action = next;
            }
        }
        enum MvgpSkipTag tag = MVGP_SKIP_UNTAGGED;
        if(action == MVGP_SKIP_SHADOW) tag = MVGP_SKIP_MARKED;
        if(action == MVGP_SKIP_HOLDOUT) tag = MVGP_SKIP_AUDIT;
        if(action == MVGP_SKIP_COMPARE_HOLDOUT) tag = MVGP_SKIP_IDENTICAL;
        if(action == MVGP_SKIP_REPLACE || action == MVGP_SKIP_COMPARE) {
            const size_t destination = action == MVGP_SKIP_REPLACE ? pick.slot : reserve - 1;
            const uint64_t started = action == MVGP_SKIP_COMPARE ? construction_cpu_clock() : 0;
            const bool redrawn = plan_broad_redraw(batch, group, broad_parents, pending, pick, destination,
                                                   &random, cache, variants, margins, mvgp_learning_model(learning, lane));
            if(action == MVGP_SKIP_COMPARE) {
                const uint64_t ended = construction_cpu_clock();
                mvgp_learning_broad_overhead(learning, started && ended > started ? ended - started : UINT64_MAX);
            }
            if(redrawn) {
                ModelNeighbor *alternate = &batch->planned_neighbors[destination];
                if(action == MVGP_SKIP_REPLACE) {
                    deployed_redraws++;
                    alternate->skip_tag = MVGP_SKIP_USED;
                    continue;
                }
                reserve--;
                alternate->skip_tag = MVGP_SKIP_ALTERNATE;
                alternate->trial = alternate->trial_secondary = true;
                tag = MVGP_SKIP_BASELINE;
            } else if(action == MVGP_SKIP_COMPARE) tag = MVGP_SKIP_NO_ALTERNATE;
        }
        plan_model_neighbor(batch, pick.slot, &pending[pick.slot], pick, variants, margins,
                            group->control ? MVGP_LEARNING_CONTROL : MVGP_LEARNING_GUIDED);
        ModelNeighbor *primary = &batch->planned_neighbors[pick.slot];
        primary->skip_tag = tag;
        if(tag == MVGP_SKIP_BASELINE) {
            primary->trial = true;
            primary->trial_peer = (uint16_t)(reserve + 1);
        }
    }
    for(size_t i = batch->first_slot; i < reserve; i++) {
        const ModelAlternatives *candidate = &pending[i];
        if(!candidate->count || broad_parents[i] != GP_POPULATION) continue;
        const bool ordinary = i >= batch->adaptive_slots;
        const unsigned int lane = ordinary ? MVGP_LEARNING_BROAD : batch->scheduled[i].category - SEARCH_BROAD;
        const unsigned int parent = batch->planned_neighbors[i].parent;
        const GpGenome *genome = &batch->state->current[parent].genome;
        GpRandom random = gp_draw_stream(batch->seeds[i], GP_RNG_PROPOSAL_MODEL, UINT64_MAX - 1u);
        if(!ordinary && trials[lane] && candidate->count > 1 &&
           select_model_trial(group_seed, i + GP_POPULATION, used[lane])) {
            GpRandom control_random = random;
            bool competitive;
            const size_t control = pick_model_sibling(candidate, genome, variants, NULL, &control_random, true, &competitive);
            const size_t guided = pick_model_sibling(candidate, genome, variants, trial_scores, NULL, false, NULL);
            if(competitive && plan_model_trial(batch, pending, (ModelPick){i, control}, (ModelPick){i, guided},
                                                variants, margins, ordinary_start, &reserve)) {
                used[lane]++;
                continue;
            }
        }
        if(!candidate->control && !guides[lane]) continue;
        bool competitive;
        const size_t choice = pick_model_sibling(candidate, genome, variants, scores, &random, candidate->control, &competitive);
        if(choice != SIZE_MAX)
            plan_model_neighbor(batch, i, candidate, (ModelPick){i, choice}, variants, margins,
                                !competitive ? MVGP_LEARNING_NONE :
                                    candidate->control ? MVGP_LEARNING_CONTROL : MVGP_LEARNING_GUIDED);
    }
}

static void breed_genome(Breeding *batch,size_t index,GpRandom streams[GP_BREED_STREAMS])
{
    const Evolution *state = batch->state;
    GpGenome *genome = &batch->offspring[index];
    GpGenome alternate;
    const size_t lane = index < batch->adaptive_slots ? index / GP_BRANCHES : index;
    const unsigned int mating_start = batch->adaptive_slots + batch->complementary_slots;
    const bool annual_pair = index >= mating_start && index < mating_start + batch->mating_slots;
    bool guided = batch->economics && (annual_pair || (lane + state->search_generation + batch->wave + batch->attempt) % 2);
    GpRandom *random=&streams[0];
    batch->proposal[index] = PROPOSAL_UNIFORM;
    batch->generated[index] = 1;
    batch->fee_decisive[index] = false;
    batch->cross_family[index] = false;
    batch->mutated[index] = false;
    batch->category[index] = SEARCH_ORDINARY;
    GpAncestry *ancestry=&batch->ancestry[index];
    *ancestry=(GpAncestry){.operation="discovery"};
    uint16_t alternate_donor=0;
    batch->scale[index] = 0;
    const ModelNeighbor *planned = batch->planned_neighbors ? &batch->planned_neighbors[index] : NULL;
    if(planned && planned->ready) {
        const unsigned int category = planned->category;
        const bool ordinary = category == SEARCH_ORDINARY;
        batch->category[index] = category;
        batch->mutated[index] = ordinary || category == SEARCH_BROAD;
        if(ordinary) random->state = planned->parent_random_end;
        *ancestry = (GpAncestry){.parent = planned->parent + 1,
            .operation = ordinary ? "mutation_neighbor" : category == SEARCH_BROAD ? "broad_neighbor" :
                         category == SEARCH_FINE ? "fine_neighbor" : "medium_neighbor"};
        *genome = state->current[planned->parent].genome;
        gp_apply_neighbor(genome, planned->choice);
        return;
    }
    if(index < batch->adaptive_slots) {
        const SearchTicket ticket = batch->scheduled[index];
        const unsigned int branch = ticket.branch;
        unsigned int category = ticket.category;
        batch->category[index] = category;
        if(category == SEARCH_BROAD) {
            const unsigned int cell = ticket.turn / 2u;
            const unsigned int entry_scale = cell % GP_SEARCH_SCALES;
            const unsigned int exit_scale = (1u + entry_scale + cell / GP_SEARCH_SCALES) % GP_SEARCH_SCALES;
            guided = batch->economics && (ticket.turn & 1u);
            gp_generate_branch_scales(batch->contract->risk_domain, genome, &streams[1], branch, entry_scale, exit_scale);
            if(guided) {
                GpGenome second;
                gp_generate_branch_scales(batch->contract->risk_domain, &second, &streams[4], branch, entry_scale, exit_scale);
                genome->risk_bp=gp_structural_reference(batch->contract->risk_domain,genome->risk_bp);
                second.risk_bp=gp_structural_reference(batch->contract->risk_domain,second.risk_bp);
                if(index == batch->constructor_slot &&
                   gp_construct_exit_pair(batch->economics, genome, &second, &batch->sibling, &batch->fee_decisive[index])) {
                    batch->sibling_ready = true;
                    batch->generated[index]++;
                    ancestry->operation="constructed_exit";
                    batch->scale[index] = entry_scale + GP_SEARCH_SCALES * exit_scale;
                    batch->proposal[index] = PROPOSAL_CONSTRUCTED;
                    return;
                }
                alternate = *genome;
                if(cell % 2u == 0) alternate.entry = second.entry;
                else alternate.exit = second.exit;
            }
            batch->scale[index] = entry_scale + GP_SEARCH_SCALES * exit_scale;
        } else {
            uint64_t step;
            unsigned int parent = neighbor_parent(batch, ticket, &step);
            *ancestry=(GpAncestry){.parent=parent+1,.operation=category==SEARCH_FINE ? "fine_neighbor" : "medium_neighbor"};
            *genome = state->current[parent].genome;
            gp_scaled_neighbor(batch->contract->risk_domain, genome, step, category == SEARCH_FINE ? 0 : 1);
            if(guided) {
                alternate = state->current[parent].genome;
                gp_scaled_neighbor(batch->contract->risk_domain, &alternate, step + 1, category == SEARCH_FINE ? 0 : 1);
            }
        }
    } else if(index < batch->adaptive_slots + batch->complementary_slots) {
        size_t slot = index - batch->adaptive_slots;
        unsigned int parent = batch->annual_parents[(state->iteration + batch->wave + slot) % batch->annual_count];
        *ancestry=(GpAncestry){.parent=parent+1,.donor=cross_activity(batch,parent,genome,&streams[2])+1,.operation="activity_crossover"};
        if(guided) alternate_donor=cross_activity(batch,parent,&alternate,&streams[4])+1;
        batch->cross_family[index] = true;
    } else if(annual_pair) {
        const size_t slot = index - mating_start;
        const size_t pair_index = state->iteration + batch->wave * (ANNUAL_CHILDREN / 2) + batch->attempt + slot / 2;
        const AnnualMating *pair = &batch->matings[pair_index % batch->mating_count];
        *genome = state->current[pair->parent].genome;
        batch->repair_parent[index] = (uint16_t)pair->parent;
        *ancestry=(GpAncestry){.parent=pair->parent+1,.operation="drawdown_repair"};
        batch->targets[index] = pair->target;
        if(pair->target.kind == REPAIR_DRAWDOWN) {
            repair_drawdown(batch->contract->risk_domain,genome, slot & 1u, batch->scores[pair->parent]->calendar_detail.max_drawdown,
                            development_drawdown_limit(batch->contract));
            batch->mutated[index] = true;
        } else {
            const size_t pair_slot=mating_start+(slot&~(size_t)1);
            const uint64_t pair_root=batch->seeds[pair_slot];
            GpRandom pair_random=gp_draw_stream(pair_root,GP_RNG_PAIR,0);
            const unsigned int donor = pair->donors[gp_pick(&pair_random, pair->count)];
            if(batch->trace) {
                batch->draws[index].has_pair=true;
                batch->draws[index].pair_slot=(unsigned int)pair_slot;
                batch->draws[index].pair_root=pair_root;
                batch->draws[index].pair_end=pair_random.state;
            }
            ancestry->donor=donor+1;
            ancestry->operation=slot&1u ? "exit_recombination" : "entry_recombination";
            const GpGenome *source = &state->current[donor].genome;
            if(slot & 1u) genome->exit = source->exit;
            else genome->entry = source->entry;
            batch->cross_family[index] = true;
        }
        return;
    } else if(reward_slot(batch, index)) {
        const RewardParents *book = batch->rewards;
        enum { LEADING_EXIT_STRIDE = 16, LEADING_EXIT_SLOTS = GP_POPULATION / (2 * LEADING_EXIT_STRIDE),
               LEADING_EXIT_PRIME_ROTATION = 257 };
        _Static_assert(LEADING_EXIT_PRIME_ROTATION > 2 * GP_TREE_SIZE, "exit rotation must exceed period step counts");
        const unsigned int turn = (unsigned int)((index + batch->wave + batch->attempt) / 2);
        if(index <= mating_start + batch->mating_slots + 1) {
            enum { DIRECTION_ISOLATION_STRIDE = 5 };
            const uint64_t repair_turn = state->search_generation + batch->wave;
            const bool isolated = batch->approved_execution_family && repair_turn % DIRECTION_ISOLATION_STRIDE == 0 &&
                propose_direction_isolation(batch, repair_turn / DIRECTION_ISOLATION_STRIDE, &streams[3], genome, ancestry);
            const unsigned int scale = (repair_turn / (4u * GP_ENTRY_BRANCHES)) % GP_SEARCH_SCALES;
            const bool structural = !isolated && batch->approved_execution_family && !(repair_turn & 1u) &&
                propose_holdout_structure_repair(batch, batch->seeds[index], scale, false, &streams[3], genome, ancestry);
            if(isolated || structural || propose_holdout_risk_repair(batch, genome, ancestry)) {
                batch->scale[index] = structural ? (uint8_t)scale : 0;
                batch->mutated[index] = true;
                batch->cross_family[index] = ancestry->operation == direction_crossover;
                return;
            }
        }
        const unsigned int alternate = batch->reward_exit_alternate;
        if(turn % LEADING_EXIT_STRIDE == 0 && (batch->reward_exit_leading || alternate)) {
            const bool both = batch->reward_exit_leading && alternate;
            const uint64_t generation = batch->state->search_generation;
            const unsigned int focused = !batch->reward_exit_leading || (both && (generation & 1u)) ? alternate : 0;
            const uint64_t focused_generation = both ? generation / 2u : generation;
            const RewardParent *source = &book->parents[focused];
            const bool can_cross = batch->reward_exit_crossable;
            const bool crossed = can_cross && (focused_generation & 1u);
            const uint64_t sweep = can_cross ? focused_generation / 2u : focused_generation;
            const uint64_t offset = (uint64_t)batch->wave * LEADING_EXIT_SLOTS + turn / LEADING_EXIT_STRIDE;
            const uint64_t step = sweep * LEADING_EXIT_PRIME_ROTATION + offset;
            GpIndividual base = {.genome = source->genome};
            if(crossed) base.genome.exit = book->parents[focused ? 0 : alternate].genome.exit;
            const bool new_cross = crossed && !reward_repair_known(batch, &base);
            if(new_cross) *genome = base.genome;
            GpNeighbor change = {0};
            if(new_cross || fresh_reward_exit_period_choices(batch, &base.genome, step, 0, genome, &change, 1, batch->verdict_cache)) {
                const char *operation = crossed ? (focused ? "monte_carlo_cross_exit_repair" : reciprocal_exit_operation) :
                    focused ? "monte_carlo_alternate_exit_repair" : "monte_carlo_leading_exit_repair";
                *ancestry = (GpAncestry){.operation = operation,
                    .reward_parent = source->key, .reward_parent_slot = (uint16_t)(focused + 1u),
                    .reward_repair = REWARD_REPAIR_STRUCTURE,
                    .compound_repair = crossed ? REWARD_COMPOUND_CROSS_EXIT : REWARD_COMPOUND_EXIT_PERIODS,
                    .repair_change = change,
                    .alternative_entry_parent = (batch->reward_entry_alternatives & (UINT32_C(1) << focused)) != 0};
                batch->scale[index] = 0;
                batch->mutated[index] = true;
                return;
            }
        }
        const size_t reward_start = mating_start + batch->mating_slots;
        if(!batch->wave && !batch->attempt &&
           (index == reward_start + 2 || index == reward_start + 3)) {
            const unsigned int scale = (state->search_generation / GP_ENTRY_BRANCHES) % GP_SEARCH_SCALES;
            const bool measured_parent = batch->approved_execution_family || (state->search_generation & 1u) != 0;
            if(propose_holdout_structure_repair(batch, batch->seeds[index], scale, measured_parent,
                                                &streams[3], genome, ancestry)) {
                batch->scale[index] = (uint8_t)scale;
                batch->mutated[index] = true;
                return;
            }
        }
        const unsigned int parent = reward_parent_choice(batch, index, random);
        ancestry->alternative_entry_parent = (batch->reward_entry_alternatives & (UINT32_C(1) << parent)) != 0;
        ancestry->reward_parent = book->parents[parent].key;
        ancestry->reward_parent_slot = (uint16_t)(parent + 1);
        const unsigned int cadence = batch->approved_execution_family ? 4 : 2;
        if(turn % cadence == 0) {
            const bool structure_first = (turn / cadence + batch->state->search_generation) % 2 == 0;
            const unsigned int scales = batch->approved_execution_family ? 2u : GP_SEARCH_SCALES;
            const unsigned int scale = (turn / cadence + batch->wave) % scales;
            const uint64_t step = batch->seeds[index];
            if(structure_first && reward_structural_repair(batch, parent, step, scale, genome, ancestry))
                ancestry->reward_repair = REWARD_REPAIR_STRUCTURE;
            else if(reward_risk_repair(batch, parent, turn / cadence, genome, &ancestry->repair_change))
                ancestry->reward_repair = REWARD_REPAIR_RISK;
            else if(!structure_first && reward_structural_repair(batch, parent, step, scale, genome, ancestry))
                ancestry->reward_repair = REWARD_REPAIR_STRUCTURE;
            if(ancestry->reward_repair != REWARD_REPAIR_NONE) {
                if(ancestry->reward_repair == REWARD_REPAIR_RISK)
                    ancestry->operation = "monte_carlo_risk_repair";
                else if(book->execution_families[parent][0])
                    ancestry->operation = ancestry->compound_repair == REWARD_COMPOUND_ENTRY_PERIODS ?
                        "approved_entry_period_pair" : "approved_entry_neighbor";
                else
                    ancestry->operation = "monte_carlo_structure_repair";
                batch->scale[index] = ancestry->reward_repair == REWARD_REPAIR_RISK ? 0 : (uint8_t)scale;
                batch->mutated[index] = true;
                return;
            }
        }
        if(book->count > 1 && gp_pick(random, 2)) {
            if(!batch->attempt && turn % MODEL_CONTROL_STRIDE == 1 &&
               propose_entry_class_crossover(batch, parent, book->parents[parent].genome.direction,
                                             &streams[2], genome, ancestry)) {
                batch->cross_family[index] = true;
                return;
            }
            const unsigned int donor = reward_group_tournament(batch, parent, random);
            gp_crossover(genome, &book->parents[parent].genome, &book->parents[donor].genome, &streams[2]);
            ancestry->hint_donor = book->parents[donor].key;
            ancestry->operation = "profit_crossover";
            batch->cross_family[index] = gp_genome_branch(&book->parents[parent].genome) != gp_genome_branch(&book->parents[donor].genome);
        } else {
            *genome = book->parents[parent].genome;
            gp_mutate(batch->contract->risk_domain, genome, &streams[3]);
            ancestry->operation = "profit_mutation";
            batch->mutated[index] = true;
        }
        return;
    } else if(ordinary_crossover(random)) {
        unsigned int one = tournament(batch, batch->families, random);
        unsigned int two = tournament(batch, batch->family[one], random);
        *ancestry=(GpAncestry){.parent=one+1,.donor=two+1,.operation="crossover"};
        batch->cross_family[index] = batch->family[one] != batch->family[two];
        gp_crossover(genome, &state->current[one].genome, &state->current[two].genome, &streams[2]);
        if(guided) {
            const GpGenome *left = &state->current[one].genome, *right = &state->current[two].genome;
            alternate = *genome;
            const unsigned int inherited = activity_rule_changes(left, genome);
            const bool take_exit = (inherited & REPLACE_ENTRY) || (!inherited && gp_pick(&streams[4], 2));
            if(take_exit) alternate.exit = right->exit;
            else alternate.entry = right->entry;
        }
    } else {
        unsigned int parent = tournament(batch, batch->families, random);
        *ancestry=(GpAncestry){.parent=parent+1,.operation="mutation"};
        *genome = state->current[parent].genome;
        gp_mutate(batch->contract->risk_domain, genome, &streams[3]);
        if(guided) {
            alternate = *genome;
            const bool entry = gp_pick(&streams[4], 2) != 0;
            GpRule *rule = entry ? &alternate.entry : &alternate.exit;
            *rule = entry ? state->current[parent].genome.entry : state->current[parent].genome.exit;
            gp_mutate_signal(rule, entry, &streams[4]);
        }
        batch->mutated[index] = true;
    }
    if(guided) {
        batch->generated[index]++;
        batch->proposal[index] = choose_proposal(batch->economics, genome, &alternate, &batch->fee_decisive[index]);
        if(alternate_donor && batch->proposal[index]==PROPOSAL_ALTERNATE) ancestry->donor=alternate_donor;
        if(batch->category[index] == SEARCH_BROAD && batch->proposal[index] == PROPOSAL_UNIFORM)
            batch->proposal[index] = PROPOSAL_UNSUPPORTED;
    }
}

static uint64_t construction_cpu_clock(void)
{
    struct timespec t;
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t) ? 0 : (uint64_t)t.tv_sec*UINT64_C(1000000000)+t.tv_nsec;
}

static void construction_elapsed(GpDrawTrace *draw,uint64_t start,uint64_t cpu_start)
{
    const uint64_t stop=gp_lineage_clock(),cpu_stop=construction_cpu_clock();
    draw->elapsed=start && stop>=start ? stop-start : 0;
    draw->cpu_measured=cpu_start && cpu_stop>=cpu_start;
    if(draw->cpu_measured) draw->cpu_ns=cpu_stop-cpu_start;
}

static void breed(void *context,size_t relative)
{
    Breeding *batch=context;
    size_t i=batch->first_slot+relative;
    ModelNeighbor *planned = batch->planned_neighbors ? &batch->planned_neighbors[i] : NULL;
    const enum MvgpSkipTag tag = planned && planned->ready ? planned->skip_tag : MVGP_SKIP_UNTAGGED;
    const bool metered = tag == MVGP_SKIP_BASELINE || tag == MVGP_SKIP_ALTERNATE ||
                         tag == MVGP_SKIP_IDENTICAL || tag == MVGP_SKIP_NO_ALTERNATE;
    const uint64_t skip_start = metered ? construction_cpu_clock() : 0;
    GpRandom streams[GP_BREED_STREAMS];
    for(unsigned r=0;r<GP_BREED_STREAMS;r++) streams[r]=gp_draw_stream(batch->seeds[i],breed_roles[r].role,0);
    GpDrawTrace *draw=&batch->draws[i];
    if(batch->trace) *draw=(GpDrawTrace){.root=batch->seeds[i],.wave=batch->wave,
        .retry=batch->attempt,.slot=(unsigned int)i,.enabled=true};
    const uint64_t start=batch->trace ? gp_lineage_clock() : 0;
    const uint64_t cpu_start=batch->trace ? construction_cpu_clock() : 0;
    breed_genome(batch,i,streams);
    if(metered) {
        const uint64_t stop = construction_cpu_clock();
        planned->skip_cpu_ns = skip_start && stop > skip_start ? stop - skip_start : UINT64_MAX;
    }
    if(batch->trace) {
        construction_elapsed(draw,start,cpu_start);
        draw->variants=batch->generated[i];
        for(unsigned r=0;r<GP_BREED_STREAMS;r++) draw->ends[r]=streams[r].state;
    }
}

static json_object *draw_observation(const GpDrawTrace *draw)
{
    json_object *obs=json_object_new_object();
    if(!obs) return NULL;
    json_object_object_add(obs,"rng_root",json_object_new_uint64(draw->root));
    json_object_object_add(obs,"logical_wave",json_object_new_int((int)draw->wave));
    json_object_object_add(obs,"logical_retry",json_object_new_int((int)draw->retry));
    json_object_object_add(obs,"logical_slot",json_object_new_int((int)draw->slot));
    json_object_object_add(obs,"variants_built",json_object_new_int((int)draw->variants));
    json_object_object_add(obs,"shared_construction",json_object_new_boolean(draw->shared_build));
    json_object_object_add(obs,"construction_scope",json_object_new_string(draw->hint ? "hint" : draw->design ? "design" : "adaptive_slot"));
    json_object_object_add(obs,"construction_cpu_ns",draw->cpu_measured ? json_object_new_uint64(draw->cpu_ns) : NULL);
    json_object_object_add(obs,"proposal_probability",draw->halton ? json_object_new_double(1) : NULL);
    json_object_object_add(obs,"probability_state",json_object_new_string(draw->halton ?
                           "deterministic_design_point" : "unavailable_conditional_search"));
    if(draw->design) {
        json_object_object_add(obs,"design_index",json_object_new_uint64(draw->design_index));
        return obs;
    }
    if(draw->hint) {
        json_object_object_add(obs,"rng_substream",json_object_new_string("hint_adapter"));
        json_object_object_add(obs,"rng_words",json_object_new_uint64(gp_draw_count(draw->root,draw->ends[0])));
        if(draw->donor_probability>0 && draw->donor_probability<=1)
            json_object_object_add(obs,"donor_selection_probability",json_object_new_double(draw->donor_probability));
        return obs;
    }
    json_object *streams=json_object_new_object(),*words=json_object_new_array_ext(GP_BREED_STREAMS);
    if(!streams || !words) {json_object_put(streams);json_object_put(words);json_object_put(obs);return NULL;}
    json_object_object_add(obs,"rng_substreams",streams);
    json_object_object_add(obs,"rng_words_by_role",words);
    for(unsigned int r=0;r<GP_BREED_STREAMS+(unsigned int)draw->has_pair;r++) {
        const bool pair=r==GP_BREED_STREAMS;
        const enum GpRandomRole role=pair ? GP_RNG_PAIR : breed_roles[r].role;
        const uint64_t root=pair ? draw->pair_root : draw->root;
        const uint64_t start=gp_draw_stream(root,role,0).state, end=pair ? draw->pair_end : draw->ends[r];
        const uint64_t count=gp_draw_count(start,end);
        json_object *stream=json_object_new_object();
        if(!stream) {json_object_put(obs);return NULL;}
        json_object_object_add(stream,"role_id",json_object_new_int(role));
        json_object_object_add(stream,"root",json_object_new_uint64(root));
        json_object_object_add(stream,"stream_index",json_object_new_int(0));
        json_object_object_add(stream,"state_before",json_object_new_uint64(start));
        json_object_object_add(stream,"state_after",json_object_new_uint64(end));
        json_object_object_add(stream,"words",json_object_new_uint64(count));
        json_object_object_add(stream,"logical_owner_slot",json_object_new_int((int)(pair ? draw->pair_slot : draw->slot)));
        json_object_object_add(stream,"shared",json_object_new_boolean(draw->shared_build || (pair && draw->slot!=draw->pair_slot)));
        json_object_object_add(streams,pair ? "pair_donor" : breed_roles[r].name,stream);
        if(!pair) json_object_array_add(words,json_object_new_uint64(count));
    }
    return obs;
}

static void refused_draw(const GpContract *contract,const Evolution *state,const GpGenome *genome,
                         const char *operation,const char *reason,GpDrawTrace draw)
{
    if(!draw.enabled) return;
    char key[65];
    gp_sha256(genome,sizeof(*genome),key);
    const uint64_t before=draw.design ? draw.design_index : draw.hint ? draw.root : gp_draw_stream(draw.root,GP_RNG_PARENT,0).state;
    GpLineageEvent event={.engine=contract->engine_id,.generation=contract->generation,.context=contract->evaluation_context_sha,
        .operation=operation,.result=reason,.strategy=key,.cycle=state->search_generation,
        .trial=draw.slot,.attempt=draw.retry+1,.observation=draw_observation(&draw)};
    if(event.observation) gp_lineage_refusal(&event,draw.elapsed,before,draw.design ? draw.design_index+1 : draw.ends[0]);
    json_object_put(event.observation);
}

static void breed_refused(const Breeding *batch,size_t i,const char *reason)
{
    if(!batch->trace) return;
    GpDrawTrace draw=batch->draws[i];
    refused_draw(batch->contract,batch->state,&batch->offspring[i],batch->ancestry[i].operation,reason,draw);
    if(i==batch->constructor_slot && batch->sibling_ready) {
        draw.shared_build=true;draw.elapsed=0;draw.cpu_ns=0;draw.cpu_measured=true;draw.variants=0;
        refused_draw(batch->contract,batch->state,&batch->sibling,"constructed_exit_sibling","constructor_refused",draw);
    }
}

typedef struct {
    uint8_t category, scale, proposal, wave;
    GpAncestry ancestry;
    uint64_t lineage_proposal;
    GpDrawTrace draw;
    bool fee_decisive, annual_pair;
    uint16_t sibling_group;
    uint16_t repair_parent;
    RepairTarget target;
    enum MvgpLearningArm model_arm;
    enum MvgpSkipTag skip_tag;
    uint64_t skip_cpu_ns;
    uint16_t model_pair;
    bool model_shared;
    json_object *model_prediction;
} SearchSample;

static MvgpPtlOrigin proposal_ptl_origin(const SearchSample *sample)
{
    const bool paired = sample->model_pair && sample->skip_tag == MVGP_SKIP_UNTAGGED;
    if(paired && sample->model_shared) return MVGP_PTL_ORIGIN_BOTH;
    if(sample->model_arm == MVGP_LEARNING_CONTROL)
        return paired ? MVGP_PTL_ORIGIN_PAIRED_CONTROL : MVGP_PTL_ORIGIN_CONTROL;
    if(sample->model_arm == MVGP_LEARNING_GUIDED)
        return paired ? MVGP_PTL_ORIGIN_PAIRED_GUIDED : MVGP_PTL_ORIGIN_GUIDED;
    if(sample->ancestry.repair_model_control) return MVGP_PTL_ORIGIN_CONTROL;
    return sample->ancestry.repair_model_selected ? MVGP_PTL_ORIGIN_GUIDED : MVGP_PTL_ORIGIN_OUTSIDE;
}

static bool protected_sample(SearchSample sample)
{
    if(sample.model_pair || sample.skip_tag != MVGP_SKIP_UNTAGGED || sample.ancestry.operation == entry_class_crossover ||
       sample.ancestry.operation == measured_parent_operation ||
       direction_trial(sample.ancestry.operation) != DIRECTION_NONE ||
       entry_profit_repair_slot(sample.ancestry.reward_parent_slot) ||
       entry_drawdown_repair_slot(sample.ancestry.reward_parent_slot) ||
       entry_structure_repair_slot(sample.ancestry.reward_parent_slot))
        return true;
    return sample.sibling_group != 0;
}

static bool broad_scale_sample(SearchSample sample)
{
    if(sample.model_arm != MVGP_LEARNING_NONE) return false;
    return sample.category == SEARCH_BROAD;
}

static uint64_t genetic_lineage(const GpContract *contract,const Evolution *state,const GpGenome *genome,
                                const SearchSample *sample,uint64_t proposal,size_t trial,const char *event,const char *result)
{
    char key[65],parent[65],donor[65];
    gp_sha256(genome,sizeof(*genome),key);
    GpLineageEvent e={.engine=engine_id,.generation=contract->generation,.context=contract->evaluation_context_sha,
        .event=event,.key_kind="gp_genome_sha256",.strategy=key,.cycle=state->search_generation,
        .trial=trial,.attempt=1,.result=result};
    if(sample) {
        GpAncestry a=sample->ancestry;
        e.operation=a.operation;
        e.hh_attempt_id=sample->draw.hh_attempt_id;
        if(a.hint_donor) e.donor=a.hint_donor;
        if(a.reward_parent) e.parent=a.reward_parent;
        e.selection=
            a.reward_repair != REWARD_REPAIR_NONE ? "monte_carlo_drawdown" :
            a.reward_parent ? "holdout_net_profit" : sample->proposal==PROPOSAL_ALTERNATE ? "economic_alternate" :
            sample->proposal==PROPOSAL_ORIGINAL ? "economic_original" :
            sample->proposal==PROPOSAL_CONSTRUCTED ? "constructed" :
            sample->proposal==PROPOSAL_UNSUPPORTED ? "unsupported" : "uniform";
        if(a.parent && a.parent<=state->count) {
            gp_sha256(&state->current[a.parent-1].genome,sizeof(*genome),parent);
            e.parent=parent;
        }
        if(a.donor && a.donor<=state->count) {
            gp_sha256(&state->current[a.donor-1].genome,sizeof(*genome),donor);
            e.donor=donor;
        }
    }
    if(!sample || !sample->draw.enabled || strcmp(event,"proposed")) return gp_lineage_write(&e,proposal);
    const GpDrawTrace *draw=&sample->draw;
    json_object *observation=draw_observation(draw);
    if(!observation) return 0;
    json_object_object_add(observation,"elapsed_wall_ns",json_object_new_uint64(draw->elapsed));
    json_object_object_add(observation,"rng_state_before",json_object_new_uint64(draw->design ?
        draw->design_index : draw->hint ? draw->root : gp_draw_stream(draw->root,GP_RNG_PARENT,0).state));
    json_object_object_add(observation,"rng_state_after",json_object_new_uint64(draw->design ? draw->design_index+1 : draw->ends[0]));
    if(sample->model_prediction)
        json_object_object_add(observation, "condition_prediction", json_object_get(sample->model_prediction));
    e.observation=observation;
    uint64_t id=gp_lineage_write(&e,proposal);
    json_object_put(observation);
    return id;
}

typedef struct {
    size_t count, local[HINT_PAIRS], guided[HINT_PAIRS];
    HhAttempt attempts[HINT_PAIRS];
    char ids[HINT_PAIRS][65];
    GpHintEvidence imported[HINT_PAIRS];
    bool raw_replay[HINT_PAIRS];
} HintPairs;

static unsigned int broad_arm(SearchSample sample)
{
    if(!broad_scale_sample(sample) || sample.proposal == PROPOSAL_UNSUPPORTED) return ARM_OTHER;
    return sample.proposal == PROPOSAL_UNIFORM ? ARM_EXPLORE : ARM_GUIDED;
}

static const char *cached_proposal_key(Metrics *metrics, const GpContract *contract,
                                       const EvaluationCache *entry, char temporary[65])
{
    EvaluationCache *resident = score_entry(metrics->score_entries, &entry->candidate, NULL, false);
    char *digest = resident ? metrics->plan_keys[resident - metrics->score_entries] : temporary;
    if((!resident || !digest[0]) && !gp_hint_key(contract, &entry->candidate.genome, digest)) return NULL;
    return digest;
}

static unsigned int cohort_slot(const ProposalIdentities *sample, const char *digest)
{
    unsigned int slot = bytes_key(digest, 16) % (2 * COMPARISON_BUDGET);
    while(sample->digest[slot][0] && strcmp(sample->digest[slot], digest))
        slot = (slot + 1) % (2 * COMPARISON_BUDGET);
    return slot;
}

enum { COHORT_ANNUAL = 1, COHORT_REVIEWED = 2, COHORT_PASSED = 4 };

static void cohort_observe(Metrics *metrics, const char *digest, unsigned int flags)
{
    for(unsigned int a = 0; a < ARM_COUNT - 1; a++) {
        ProposalIdentities *sample = &metrics->identities[a];
        const unsigned int slot = cohort_slot(sample, digest);
        if(!sample->digest[slot][0]) continue;
        unsigned int fresh = flags & ~sample->stages[slot];
        sample->annual += !!(fresh & COHORT_ANNUAL);
        sample->reviewed += !!(fresh & COHORT_REVIEWED);
        sample->passed += !!(fresh & COHORT_PASSED);
        sample->stages[slot] |= flags;
    }
}

static void observe_annual_candidate(Metrics *metrics, const Batch *batch, const EvaluationCache *entry)
{
    char key[65];
    const char *digest = cached_proposal_key(metrics, batch->contract, entry, key);
    if(!digest || !gp_discovery_annual(metrics->discovery, digest)) {
        metrics->annual_profile_errors++;
        return;
    }
    cohort_observe(metrics, digest, COHORT_ANNUAL);
}

static void count_proposal(Metrics *metrics, const GpContract *contract, unsigned int arm, const EvaluationCache *entry)
{
    ProposalOutcome *outcome = &metrics->outcomes[arm];
    outcome->evaluated++;
    ProposalIdentities *sample = &metrics->identities[arm - ARM_GUIDED];
    if(sample->distinct == COMPARISON_BUDGET) return;
    sample->draws++;
    char key[65];
    const char *digest = cached_proposal_key(metrics, contract, entry, key);
    if(!digest) { metrics->annual_profile_errors++; return; }
    unsigned int slot = cohort_slot(sample, digest);
    if(sample->digest[slot][0]) return;
    const ProposalIdentities *other = &metrics->identities[arm == ARM_GUIDED ? 1 : 0];
    const unsigned int other_slot = cohort_slot(other, digest);
    if(!other->digest[other_slot][0] && mgen_verdict_known(metrics->verdict_cache, digest)) return;
    memcpy(sample->digest[slot], digest, 65);
    sample->distinct++;
    if(other->digest[other_slot][0]) cohort_observe(metrics, digest, other->stages[other_slot]);
}

static void match_broad_samples(const GpIndividual *items, const SearchSample *samples, OutcomeLabel *labels,
                                const size_t *indices, size_t scored, uint64_t iteration, size_t cohorts)
{
    enum { CELLS = GP_BRANCHES * GP_SEARCH_SCALES * GP_SEARCH_SCALES };
    uint16_t candidates[GP_MAX_COHORTS][CELLS][2] = {0};
    for(size_t j = 0; j < scored; j++) {
        size_t i = indices[(j + iteration % scored) % scored];
        const unsigned int arm = labels[i].arm;
        if(arm == ARM_OTHER) continue;
        const unsigned int cell = samples[i].scale * GP_BRANCHES + gp_genome_branch(&items[i].genome);
        uint16_t *candidate = &candidates[samples[i].wave][cell][arm - ARM_GUIDED];
        if(!*candidate) *candidate = (uint16_t)(i + 1);
    }
    for(size_t wave = 0; wave < cohorts; wave++) {
        for(size_t j = 0; j < CELLS; j++) {
            const uint16_t *pair = candidates[wave][(iteration + wave + j) % CELLS];
            if(!pair[0] || !pair[1]) continue;
            labels[pair[0] - 1].sample = labels[pair[1] - 1].sample = true;
            break;
        }
    }
}

static int prefer_rank_index(const void *left, const void *right, void *context)
{
    const GpIndividual *items = context;
    return gp_prefer(&items[*(const uint16_t *)left], &items[*(const uint16_t *)right]);
}

static void sort_ranked(GpIndividual *items, OutcomeLabel *labels, size_t count)
{
    uint16_t order[GP_MAX_MEMBERS];
    for(size_t i = 0; i < count; i++) order[i] = (uint16_t)i;
    qsort_r(order, count, sizeof(*order), prefer_rank_index, items);
    for(size_t i = 0; i < count; i++) {
        if(order[i] == i) continue;
        GpIndividual item = items[i];
        OutcomeLabel label = labels[i];
        size_t next = i;
        while(order[next] != i) {
            size_t src = order[next];
            items[next] = items[src];
            labels[next] = labels[src];
            order[next] = (uint16_t)next;
            next = src;
        }
        items[next] = item;
        labels[next] = label;
        order[next] = (uint16_t)next;
    }
}

static uint64_t monotonic_ns(void);

static void append_trial_choice(const Breeding *batch, Metrics *metrics, GpIndividual *items, SearchSample *samples,
                                size_t *count, size_t slot, uint16_t pair, bool shared)
{
    const ModelNeighbor *plan = &batch->planned_neighbors[slot];
    const size_t i = (*count)++;
    items[i] = (GpIndividual){.genome = batch->offspring[slot]};
    samples[i] = (SearchSample){.category = batch->category[slot], .scale = batch->scale[slot],
        .proposal = batch->proposal[slot], .wave = (uint8_t)batch->wave, .ancestry = batch->ancestry[slot],
        .draw = batch->trace ? batch->draws[slot] : (GpDrawTrace){0}, .model_arm = plan->arm,
        .model_pair = pair, .model_shared = shared, .skip_tag = plan->skip_tag, .skip_cpu_ns = plan->skip_cpu_ns};
    *mvgp_learning_slot(metrics->learning, i) = plan->row;
    metrics->immigrants += plan->category == SEARCH_BROAD;
    metrics->local_neighbors += plan->category == SEARCH_MEDIUM || plan->category == SEARCH_FINE;
    metrics->mutated_children += batch->mutated[slot];
}

enum { SPAWN_GENOME_SLOTS = 4096 };
_Static_assert(SPAWN_GENOME_SLOTS > (unsigned int)GP_MAX_MEMBERS && GP_MAX_MEMBERS < UINT16_MAX,
               "Spawn genome index must hold every candidate.");

typedef struct {
    size_t indexed;
    uint64_t hashes[GP_MAX_MEMBERS];
    uint16_t slots[SPAWN_GENOME_SLOTS];
} SpawnGenomes;

static size_t spawn_genome_slot(const SpawnGenomes *index, const GpIndividual *items,
                                const GpGenome *genome, uint64_t hash)
{
    size_t slot = hash % SPAWN_GENOME_SLOTS;
    while(index->slots[slot]) {
        const size_t position = index->slots[slot] - 1u;
        if(index->hashes[position] == hash && same_genome(&items[position].genome, genome)) break;
        slot = (slot + 1u) % SPAWN_GENOME_SLOTS;
    }
    return slot;
}

static bool spawn_contains_genome(SpawnGenomes *index, const GpIndividual *items, size_t count,
                                  const GpGenome *genome)
{
    while(index->indexed < count) {
        const size_t position = index->indexed++;
        const GpGenome *accepted = &items[position].genome;
        const uint64_t hash = bytes_key(accepted, sizeof(*accepted));
        index->hashes[position] = hash;
        index->slots[spawn_genome_slot(index, items, accepted, hash)] = (uint16_t)(position + 1u);
    }
    const uint64_t hash = bytes_key(genome, sizeof(*genome));
    return index->slots[spawn_genome_slot(index, items, genome, hash)] != 0;
}

static size_t spawn(Pool *pool, Evolution *state, GpIndividual *items, EvaluationCache *cache, Metrics *metrics,
                    const GpContract *contract, const CalendarWindow *calendar, SearchSample *samples, unsigned int cohort_count)
{
    size_t count = state->count;
    memcpy(items, state->current, count * sizeof(*items));
    SpawnGenomes genomes = {0};
    if(metrics->study_generator!=GP_GENERATOR_ADAPTIVE) {
        size_t target=count+cohort_count*GP_POPULATION;
        uint64_t draws=0;
        const bool trace=gp_lineage_enabled();
        const char *operation=gp_generator_name(metrics->study_generator);
        while(count<target && !gp_stopping) {
            GpGenome genome;
            const uint64_t index=state->random.state++;
            GpDrawTrace draw={.root=metrics->search_seed,.design_index=index,.design=true,.enabled=trace,.variants=1,
                .halton=metrics->study_generator==GP_GENERATOR_HALTON,
                .wave=(unsigned int)((count-state->count)/GP_POPULATION),.slot=(unsigned int)((count-state->count)%GP_POPULATION)};
            const uint64_t started=trace ? gp_lineage_clock() : 0;
            const uint64_t cpu_started=trace ? construction_cpu_clock() : 0;
            gp_generate_design(contract->risk_domain, &genome,metrics->study_generator,metrics->search_seed,index);
            if(trace) construction_elapsed(&draw,started,cpu_started);
            draws++;
            if(spawn_contains_genome(&genomes, items, count, &genome)) {
                refused_draw(contract,state,&genome,operation,"duplicate_in_batch",draw);
                continue;
            }
            items[count]=(GpIndividual){.genome=genome};
            samples[count]=(SearchSample){.category=SEARCH_ORDINARY,.proposal=PROPOSAL_UNIFORM,
                .wave=(count-state->count)/GP_POPULATION,.ancestry={.operation=operation},.draw=draw};
            count++;
        }
        mgen_rule_count_generated(draws);
        return count;
    }
    const bool trace=gp_lineage_enabled();
    const uint64_t setup_started=trace ? construction_cpu_clock() : 0;
    Breeding batch = { .state = state, .rewards = &metrics->rewards, .cohort_count = cohort_count, .economics = metrics->economics,
                       .calendar = calendar, .contract = contract };
    batch.planned_neighbors = metrics->learning ? calloc(GP_POPULATION, sizeof(*batch.planned_neighbors)) : NULL;
    batch.score_cache = cache;
    batch.verdict_cache = metrics->verdict_cache;
    batch.holdout_drawdown_repairs = metrics->holdout_drawdown_repairs;
    batch.holdout_structure_repairs = metrics->holdout_structure_repairs;
    batch.entry_profit_repairs = metrics->entry_profit_repairs;
    batch.approved_entry_classes = approved_entry_classes(batch.rewards);
    batch.approved_execution_family = batch.approved_entry_classes != 0;
    batch.reward_model = mvgp_learning_model(metrics->learning, MVGP_LEARNING_BROAD);
    if(batch.rewards->count) {
        const RewardGroups entries = group_reward_entries(&metrics->reward_entries, batch.rewards,
            batch.holdout_structure_repairs, lab_cache_market(calendar->cache), state->search_generation,
            batch.approved_entry_classes);
        batch.holdout_novel_entries = metrics->reward_entries.holdout_novel_entries;
        batch.reward_groups = entries.count < batch.rewards->count ? entries : group_reward_outcomes(batch.rewards);
        for(unsigned int i = 1; i < entries.count; i++)
            batch.reward_entry_alternatives |= UINT32_C(1) << __builtin_ctz(entries.members[i]);
        if(!batch.approved_execution_family) prepare_reward_exit_sweep(&batch);
    } else {
        metrics->reward_entries.measured = metrics->reward_entries.groups = 0;
        metrics->reward_entries.holdout_novel_entries = metrics->reward_entries.holdout_novel_times = 0;
    }
    group_parents(&batch, cache, metrics);
    prepare_entry_class_donors(&batch, metrics);
    allocate_tickets(&batch, metrics);
    metrics->planned_focus *= cohort_count;
    unsigned int local_parents[GP_BRANCHES * BRANCH_WITNESSES];
    metrics->local_entry_rules = 0;
    for(unsigned int i = 0; i < GP_BRANCHES; i++) {
        if(branch_phase(&state->branches[i]) == SEARCH_BROAD) continue;
        for(unsigned int j = 0; j < batch.parent_count[i]; j++) {
            unsigned int index = batch.branch_parents[i][j];
            if(new_parent_entry(state->current, index, local_parents, metrics->local_entry_rules))
                local_parents[metrics->local_entry_rules++] = index;
        }
    }
    metrics->complementary_entry_rules = batch.annual_count;
    metrics->immigrants = metrics->cross_family = 0;
    batch.adaptive_slots = state->search_generation && state->count ? BRANCH_TICKETS * GP_BRANCHES : GP_POPULATION;
    batch.trace=trace;
    for(batch.wave = 0; batch.wave < cohort_count; batch.wave++) {
        const size_t target = count + GP_POPULATION;
        const uint64_t wave_started=trace ? gp_lineage_clock() : 0;
        uint64_t wave_slots_cpu=0,wave_control_cpu=0;
        unsigned wave_slots=0,wave_measured_slots=0;
        bool wave_control_measured=true;
        unsigned int complementary = 0, annual = 0;
        for(batch.attempt = 0; count < target && batch.attempt < 16; batch.attempt++) {
            const uint64_t cpu_started=trace ? (!batch.wave && !batch.attempt ? setup_started : construction_cpu_clock()) : 0;
            const uint64_t retry_started=trace ? gp_lineage_clock() : 0;
            batch.complementary_slots = batch.annual_count ? COMPLEMENTARY_CHILDREN - LOCAL_CHILDREN - complementary : 0;
            batch.mating_slots = batch.mating_count && batch.adaptive_slots < GP_POPULATION ? ANNUAL_CHILDREN - annual : 0;
            const unsigned int mating_start = batch.adaptive_slots + batch.complementary_slots;
            const bool mating_only = batch.attempt < 3 && batch.mating_slots && target - count <= batch.mating_slots;
            batch.first_slot = mating_only ? mating_start : 0;
            const size_t last = mating_only ? mating_start + batch.mating_slots : GP_POPULATION;
            for(size_t i = batch.first_slot; i < last; i++) batch.seeds[i] = gp_random(&state->random);
            if(batch.first_slot == 0) schedule_search(&batch, metrics);
            if(batch.planned_neighbors)
                prepare_model_neighbors(&batch, last, items, count, cache, metrics->learning);
            run_batch(pool, breed, &batch, last - batch.first_slot);
            uint64_t generated = 0;
            for(size_t i = batch.first_slot; i < last; i++) {
                generated += batch.generated[i];
                const GpAncestry *ancestry = &batch.ancestry[i];
                if(ancestry->approved_entry_arm != APPROVED_ENTRY_NONE) {
                    ApprovedEntryResults *results = &metrics->approved_entry_results[ancestry->approved_entry_arm];
                    results->shortlists[ancestry->approved_entry_pair_count != 0][ancestry->approved_entry_shortlist_size - 1]++;
                    results->two_pair_shortlists += ancestry->approved_entry_pair_count == 2;
                    results->pairs_selected += ancestry->compound_repair == REWARD_COMPOUND_ENTRY_PERIODS;
                }
            }
            mgen_rule_count_generated(generated);
            bool used_partner = false;
            size_t i=batch.first_slot;
            for(; i < last && count < target; i++) {
                if(used_partner && i == batch.partner_slot) {breed_refused(&batch,i,"sibling_reallocated_slot");continue;}
                const ModelNeighbor *model_plan = batch.planned_neighbors ? &batch.planned_neighbors[i] : NULL;
                if(model_plan && model_plan->ready && model_plan->trial) {
                    if(model_plan->trial_secondary) continue;
                    const bool shared = !model_plan->trial_peer;
                    const size_t peer = shared ? i : model_plan->trial_peer - 1u;
                    const size_t reserved = batch.attempt < 3 && batch.mating_slots ? ANNUAL_CHILDREN - annual : 0;
                    const char *reason = target - count < reserved + (shared ? 1u : 2u) ? "pair_capacity" :
                        spawn_contains_genome(&genomes, items, count, &batch.offspring[i]) ||
                        (!shared && spawn_contains_genome(&genomes, items, count, &batch.offspring[peer])) ?
                        "pair_duplicate" : NULL;
                    if(reason) {
                        breed_refused(&batch, i, reason);
                        if(!shared) breed_refused(&batch, peer, reason);
                        continue;
                    }
                    const uint16_t pair = (uint16_t)(count + 1);
                    append_trial_choice(&batch, metrics, items, samples, &count, i, pair, shared);
                    if(!shared) append_trial_choice(&batch, metrics, items, samples, &count, peer, pair, false);
                    continue;
                }
                const bool paired = i >= mating_start && i < mating_start + batch.mating_slots;
                if(!paired && batch.attempt < 3 && batch.mating_slots && target - count <= ANNUAL_CHILDREN - annual) {
                    breed_refused(&batch,i,"slot_reserved_for_pair");continue;
                }
                if(paired && (i - mating_start) % 2 == 0) {
                    const GpGenome *first = &batch.offspring[i], *second = &batch.offspring[i + 1];
                    if(target - count < 2 || same_genome(first, second) ||
                       spawn_contains_genome(&genomes, items, count, first) ||
                       spawn_contains_genome(&genomes, items, count, second) ||
                       score_entry(cache, &(GpIndividual){.genome = *first}, NULL, false) ||
                       score_entry(cache, &(GpIndividual){.genome = *second}, NULL, false)) {
                        const char *reason=target-count<2 ? "pair_capacity" : "pair_duplicate";
                        breed_refused(&batch,i,reason);breed_refused(&batch,i+1,reason);
                        i++;
                        continue;
                    }
                }
                const GpGenome *genome = &batch.offspring[i];
                if(!paired && spawn_contains_genome(&genomes, items, count, genome)) {
                    breed_refused(&batch,i,"duplicate_in_batch");
                    continue;
                }
                unsigned int kind = batch.category[i];
                items[count] = (GpIndividual){ .genome = *genome };
                bool needs_new_score = kind != SEARCH_ORDINARY;
                if(batch.ancestry[i].reward_repair != REWARD_REPAIR_NONE ||
                   (batch.planned_neighbors && batch.planned_neighbors[i].ready))
                    needs_new_score = true;
                if(!paired && needs_new_score && score_entry(cache, &items[count], NULL, false)) {
                    breed_refused(&batch,i,"cached_score");continue;
                }
                samples[count] = (SearchSample){.category = kind, .scale = batch.scale[i], .proposal = batch.proposal[i],
                    .ancestry=batch.ancestry[i],.draw=batch.trace ? batch.draws[i] : (GpDrawTrace){0},
                    .wave = (uint8_t)batch.wave, .fee_decisive = batch.fee_decisive[i], .annual_pair = paired};
                if(batch.planned_neighbors && batch.planned_neighbors[i].ready &&
                   batch.planned_neighbors[i].arm != MVGP_LEARNING_NONE) {
                    samples[count].model_arm = batch.planned_neighbors[i].arm;
                    samples[count].skip_tag = batch.planned_neighbors[i].skip_tag;
                    samples[count].skip_cpu_ns = batch.planned_neighbors[i].skip_cpu_ns;
                    *mvgp_learning_slot(metrics->learning, count) = batch.planned_neighbors[i].row;
                }
                if(paired) {
                    samples[count].sibling_group = (uint16_t)(GP_MAX_MEMBERS + 1 + (batch.wave * 16 + batch.attempt) *
                                                            (ANNUAL_CHILDREN / 2) + (i - mating_start) / 2);
                    samples[count].repair_parent = batch.repair_parent[i];
                    samples[count].target = batch.targets[i];
                }
                if(batch.attempt == 0 && i == batch.constructor_slot && batch.sibling_ready) {
                    const size_t reserved = batch.mating_slots ? ANNUAL_CHILDREN - annual : 0;
                    GpIndividual sibling = {.genome = batch.sibling};
                    const char *reason=target-count<reserved+2 ? "sibling_capacity" :
                        spawn_contains_genome(&genomes, items, count, &sibling.genome) ? "sibling_duplicate" :
                        score_entry(cache,&sibling,NULL,false) ? "sibling_cached_score" : NULL;
                    GpDrawTrace draw=samples[count].draw;
                    draw.shared_build=true;draw.elapsed=0;draw.cpu_ns=0;draw.cpu_measured=true;draw.variants=0;
                    if(!reason) {
                        samples[count].sibling_group = (uint16_t)(batch.wave + 1);
                        samples[count + 1] = samples[count];
                        samples[count + 1].draw = draw;
                        samples[count + 1].ancestry.operation = "constructed_exit_sibling";
                        samples[count + 1].fee_decisive = false;
                        items[++count] = sibling;
                        used_partner = true;
                        metrics->immigrants++;
                    } else refused_draw(contract,state,&sibling.genome,"constructed_exit_sibling",reason,draw);
                }
                annual += paired;
                count++;
                metrics->immigrants += kind == SEARCH_BROAD;
                metrics->local_neighbors += kind == SEARCH_MEDIUM || kind == SEARCH_FINE;
                complementary += i >= batch.adaptive_slots && i < batch.adaptive_slots + batch.complementary_slots;
                metrics->cross_family += batch.cross_family[i];
                metrics->mutated_children += batch.mutated[i];
            }
            if(batch.trace) for(;i<last;i++) {
                const ModelNeighbor *model_plan = batch.planned_neighbors ? &batch.planned_neighbors[i] : NULL;
                if(model_plan && model_plan->ready && model_plan->trial) {
                    if(model_plan->trial_secondary) continue;
                    if(model_plan->trial_peer) breed_refused(&batch, model_plan->trial_peer - 1u, "batch_capacity");
                }
                breed_refused(&batch,i,"batch_capacity");
            }
            if(batch.trace) {
                const uint64_t cpu_stop=construction_cpu_clock(),retry_end=gp_lineage_clock();
                const bool control_measured=cpu_started && cpu_stop>=cpu_started;
                const uint64_t control_cpu=control_measured ? cpu_stop-cpu_started : 0;
                uint64_t slots_cpu=0;
                unsigned measured=0;
                for(size_t slot=batch.first_slot;slot<last;slot++) if(batch.draws[slot].cpu_measured) {
                    slots_cpu+=batch.draws[slot].cpu_ns;
                    measured++;
                }
                wave_slots_cpu+=slots_cpu;
                wave_slots+=(unsigned)(last-batch.first_slot);
                wave_measured_slots+=measured;
                wave_control_cpu+=control_cpu;
                wave_control_measured&=control_measured;
                json_object *work=json_object_new_object();
                if(work) {
                    json_object_object_add(work,"logical_wave",json_object_new_int((int)batch.wave));
                    json_object_object_add(work,"logical_retry",json_object_new_int((int)batch.attempt));
                    json_object_object_add(work,"first_slot",json_object_new_uint64(batch.first_slot));
                    json_object_object_add(work,"slot_count",json_object_new_uint64(last-batch.first_slot));
                    json_object_object_add(work,"measured_slots",json_object_new_int(measured));
                    json_object_object_add(work,"slot_cpu_ns",json_object_new_uint64(slots_cpu));
                    json_object_object_add(work,"control_cpu_ns",control_measured ? json_object_new_uint64(control_cpu) : NULL);
                    json_object_object_add(work,"batch_elapsed_wall_ns",retry_started && retry_end>=retry_started ?
                                           json_object_new_uint64(retry_end-retry_started) : NULL);
                    GpLineageEvent event={.engine=contract->engine_id,.generation=contract->generation,
                        .context=contract->evaluation_context_sha,.event="proposal_work",.operation="breed_batch",
                        .cycle=state->search_generation,.trial=batch.wave,.attempt=batch.attempt+1,.observation=work};
                    gp_lineage_write(&event,0);
                    json_object_put(work);
                }
            }
        }
        if(batch.trace && count<target && batch.attempt==16) {
            json_object *observation=json_object_new_object();
            if(observation) {
                json_object_object_add(observation,"logical_wave",json_object_new_int((int)batch.wave));
                json_object_object_add(observation,"missing_proposals",json_object_new_uint64(target-count));
                json_object_object_add(observation,"cost_attribution",json_object_new_string("summary_already_charged"));
                json_object_object_add(observation,"construction_cpu_ns",wave_control_measured && wave_measured_slots==wave_slots ?
                                       json_object_new_uint64(wave_slots_cpu+wave_control_cpu) : NULL);
                json_object_object_add(observation,"observed_construction_cpu_ns",json_object_new_uint64(wave_slots_cpu+wave_control_cpu));
                GpLineageEvent event={.engine=contract->engine_id,.generation=contract->generation,.context=contract->evaluation_context_sha,
                    .operation="breed_batch",.result="retry_budget_exhausted",.cycle=state->search_generation,
                    .trial=batch.wave,.attempt=batch.attempt,.observation=observation};
                const uint64_t end=gp_lineage_clock();
                gp_lineage_refusal(&event,wave_started && end>=wave_started ? end-wave_started : 0,state->random.state,state->random.state);
                json_object_put(observation);
            }
        }
        metrics->complementary_children += complementary;
        metrics->annual_pair_children += annual;
    }
    free(batch.planned_neighbors);
    return count;
}

static bool replay_hh_donor(const GpContract *contract,const GpMarket *market,const CalendarWindow *window,
                            Metrics *metrics,const json_object *offer,const HhAttempt *attempt,GpHintEvidence *evidence);

static bool exact_calendar_offer(const GpContract *contract,const GpMarket *market,const CalendarWindow *window,
                                 const json_object *offer,const char *native_id,const GpHintEvidence *evidence)
{
    json_object *witness=json_object_object_get(offer,"reuse_exact_witness");
    const char *context=json_object_get_string(json_object_object_get(offer,"context"));
    const json_object *outcome=json_object_object_get(offer,"development_outcome");
    const char *key=json_object_get_string(json_object_object_get(outcome,"evaluation_key"));
    char expected[65];
    if(!json_object_is_type(witness,json_type_boolean) || !json_object_get_boolean(witness) ||
       !context || strcmp(context,contract->evaluation_context_sha) || !key ||
       !mgen_context_evaluation_key(contract->evaluation_context_sha,native_id,expected) || strcmp(expected,key) ||
       !evidence->complete || !evidence->ledger_sha256[0] || evidence->from!=market->history.start ||
       evidence->until!=contract->holdout || window->years!=(size_t)contract->historical_count ||
       window->ends[window->years-1]!=evidence->until ||
       window->available_years!=(1u<<window->years)-1u || evidence->mask!=window->available_years) return false;
    const double limit=development_drawdown_limit(contract);
    if(limit>0 && !gp_drawdown_passes(evidence->drawdown,limit)) return false;
    for(int j=0;j<contract->historical_count;j++) {
        const int y=contract->historical_years[j]-window->first_year;
        int64_t margin;
        if(y<0 || (size_t)y>=window->years || (window->profit_target[y]>=0 &&
           __builtin_sub_overflow(evidence->net_cents[j],window->profit_target[y],&margin))) return false;
    }
    return true;
}

static bool native_hint_family_ready(void *context, unsigned family)
{
    const Batch *batch=context;
    if(!family || family>GP_BRANCHES*3) return false;
    family--;
    return batch->metrics->hh_family_scored[family/3][family%3]>=GP_POPULATION;
}

static bool beats_hint_family(const HintFamilyBaseline *baseline, bool eligible, int64_t margin)
{
    if(!baseline->known) return true;
    return eligible != baseline->eligible ? eligible : margin > baseline->margin;
}

static bool native_hint_better_than_family(void *context, unsigned family, bool eligible, int64_t margin)
{
    const Batch *batch = context;
    if(!family || family > GP_BRANCHES * 3) return false;
    family--;
    return beats_hint_family(&batch->metrics->hh_family_baselines[family / 3][family % 3], eligible, margin);
}

static unsigned native_hint_modes(void *context,const json_object *offer,unsigned *family)
{
    const Batch *batch=context;
    const char *donor=json_object_get_string(json_object_object_get(offer,"strategy_id"));
    GpGenome genome;
    char id[65];
    if(!donor || !gp_hint_descriptor(&genome,json_object_object_get(offer,"strategy"))) return 0;
    *family=gp_genome_branch(&genome)*3+genome.direction+1;
    if(!native_hint_family_ready(context,*family)) return 0;
    if(!gp_hint_key(batch->contract,&genome,id) || strcmp(id,donor)) return 0;
    const GpIndividual item={.genome=genome};
    const EvaluationCache *known=score_entry(batch->scores,&item,NULL,false);
    if(known && known->calendar_detail.known) return HH_VARIATION;
    GpHintEvidence evidence;
    bool reusable=gp_hint_read_masked(batch->contract,offer,&evidence) &&
        exact_calendar_offer(batch->contract,batch->market,batch->calendar,offer,id,&evidence);
    return HH_VARIATION | (reusable ? HH_REUSE : 0);
}

static const HhGatedAdapter native_hint_adapter={.capabilities = native_hint_modes,
    .family_ready = native_hint_family_ready, .better_than_family = native_hint_better_than_family};

static void guide_legacy_exploration(Evolution *state, GpIndividual *items, size_t count, SearchSample *samples,
                                     EvaluationCache *cache, Metrics *metrics, HintPairs *pairs, const GpContract *contract)
{
    unsigned broad = 0;
    size_t local = 0;
    for(size_t i = state->count; i < count; i++) {
        if(samples[i].category != SEARCH_BROAD || protected_sample(samples[i])) continue;
        broad++;
        if(broad % HINT_STRIDE == HINT_STRIDE - 1) local = i;
        if(broad % HINT_STRIDE) continue;
        hh_refresh(&metrics->hints);
        const json_object *hint = hh_next(&metrics->hints);
        if(!hint) continue;
        GpIndividual candidate = {0};
        GpDrawTrace draw={.root=state->random.state,.hint=true,.enabled=samples[i].draw.enabled,
            .wave=samples[i].draw.wave,.retry=samples[i].draw.retry,.slot=samples[i].draw.slot};
        const uint64_t started=draw.enabled ? gp_lineage_clock() : 0;
        const uint64_t cpu_started=draw.enabled ? construction_cpu_clock() : 0;
        const bool built=gp_generate_legacy_hint(contract->risk_domain,&candidate.genome,&state->random,hint);
        const char *reason=!built ? "incompatible" :
            already_listed(items,count,&candidate.genome) ? "duplicate_in_batch" :
            score_entry(cache,&candidate,NULL,false) ? "cached_score" : NULL;
        if(draw.enabled) {
            construction_elapsed(&draw,started,cpu_started);
            draw.ends[0]=state->random.state;draw.variants=built;
        }
        if(reason) {refused_draw(contract,state,&candidate.genome,"legacy_hint",reason,draw);continue;}
        refused_draw(contract,state,&items[i].genome,samples[i].ancestry.operation,"replaced_by_hint",samples[i].draw);
        items[i] = candidate;
        samples[i] = (SearchSample){.category = SEARCH_ORDINARY, .ancestry.operation = "legacy_hint",.draw=draw};
        metrics->immigrants--;
        pairs->local[pairs->count] = local;
        pairs->guided[pairs->count++] = i;
        hh_pair_started(&metrics->hints);
    }
}

static void guide_exploration(Evolution *state, GpIndividual *items, size_t count, SearchSample *samples,
                              EvaluationCache *cache, Metrics *metrics, HintPairs *pairs,
                              Batch *batch)
{
    const GpContract *contract=batch->contract;
    const GpMarket *market=batch->market;
    const CalendarWindow *window=batch->calendar;
    if(metrics->study_generator!=GP_GENERATOR_ADAPTIVE) return;
    if(!metrics->live_hints || !metrics->hh_large_families) return;
    if(hh_legacy(&metrics->hints)) {
        guide_legacy_exploration(state, items, count, samples, cache, metrics, pairs, contract);
        return;
    }
    size_t offspring=count-state->count;
    if(!hh_exposure(&metrics->hints,(unsigned)offspring)) return;
    const unsigned due = 1;
    for(unsigned ticket=0;ticket<due;ticket++) {
        size_t start=state->count+offspring*ticket/due,end=state->count+offspring*(ticket+1)/due;
        size_t local=start;
        while(local<end && protected_sample(samples[local])) local++;
        size_t i=local+1;
        while(i<end && protected_sample(samples[i])) i++;
        if(i>=end) {hh_slot_unavailable(&metrics->hints);continue;}
        hh_refresh(&metrics->hints);
        hh_search_phase(&metrics->hints,samples[i].category!=SEARCH_BROAD);
        const json_object *offer=hh_next_for_gated_adapter(&metrics->hints,batch,&native_hint_adapter);
        if(!offer) continue;
        const char *mode=json_object_get_string(json_object_object_get(offer,"selector_mode"));
        size_t n=pairs->count;
        HhAttempt *attempt=&pairs->attempts[n];
        if(!mode || !hh_begin(&metrics->hints,offer,mode,attempt)) continue;
        char *id=pairs->ids[n];
        id[0]=0;
        GpIndividual candidate=items[i];
        GpRandom migration={.state=attempt->variation_seed};
        GpDrawTrace draw={.root=migration.state,.hint=true,.enabled=samples[i].draw.enabled,
            .donor_probability=json_object_get_double(json_object_object_get(offer,"propensity")),
            .wave=samples[i].draw.wave,.retry=samples[i].draw.retry,.slot=samples[i].draw.slot};
        memcpy(draw.hh_attempt_id,attempt->attempt_id,sizeof draw.hh_attempt_id);
        const uint64_t started=draw.enabled ? gp_lineage_clock() : 0;
        const uint64_t cpu_started=draw.enabled ? construction_cpu_clock() : 0;
        const char *reason=gp_hint_construct(contract,offer,mode,&candidate.genome,&migration,id);
        if(!reason && !large_hint_family(metrics, &candidate.genome)) reason = "small_family";
        if(draw.enabled) {
            construction_elapsed(&draw,started,cpu_started);
            draw.ends[0]=migration.state;draw.variants=reason==NULL;
        }
        if(reason && !strcmp(mode,"exact") && !strcmp(reason,"incompatible")) {
            refused_draw(contract,state,&candidate.genome,mode,reason,draw);
            if(replay_hh_donor(contract,market,window,metrics,offer,attempt,&pairs->imported[n])) {
                memcpy(id,attempt->donor_id,65);
                pairs->raw_replay[n]=true;
                pairs->local[n]=local;
                pairs->guided[n]=i;
                pairs->count++;
                hh_pair_started(&metrics->hints);
            }
            continue;
        }
        if(!reason && !strcmp(mode,"reuse") &&
           (!gp_hint_read_masked(contract,offer,&pairs->imported[n]) || (metrics->live_hints &&
            !exact_calendar_offer(contract,market,window,offer,id,&pairs->imported[n])))) reason="incompatible_label";
        if(!reason) {
            const EvaluationCache *known=score_entry(cache,&candidate,NULL,false);
            bool needs_calendar=metrics->live_hints && !strcmp(mode,"reuse") && known && !known->calendar_detail.known;
            if(already_listed(items,count,&candidate.genome) || (known && !needs_calendar)) reason="duplicate";
        }
        if(reason) {
            refused_draw(contract,state,&candidate.genome,mode,reason,draw);
            hh_finish(&metrics->hints,attempt,id[0]?id:NULL,reason,INT64_MIN,false);
            hh_prepare_for_gated_adapter(&metrics->hints,batch,&native_hint_adapter);
            continue;
        }
        if(!strcmp(mode,"component")) gp_hint_key(contract,&items[i].genome,attempt->local_parent);
        if(samples[i].category==SEARCH_BROAD && metrics->immigrants) metrics->immigrants--;
        refused_draw(contract,state,&items[i].genome,samples[i].ancestry.operation,"replaced_by_hint",samples[i].draw);
        items[i]=(GpIndividual){.genome=candidate.genome};
        samples[i]=(SearchSample){.category=SEARCH_ORDINARY,.draw=draw};
        samples[i].ancestry.operation=attempt->mode;
        samples[i].ancestry.hint_donor=attempt->donor_id;
        pairs->local[n]=local;
        pairs->guided[n]=i;
        pairs->count++;
        hh_pair_started(&metrics->hints);
    }
}
static void score_calendar_prefix(const Batch *batch, LabPlan *plan, const GpGenome *genome, GpScoreFold *fold, CalendarJob *prefix);

static bool skip_comparison(const OutcomeLabel *label)
{
    return label->skip_tag == MVGP_SKIP_BASELINE || label->skip_tag == MVGP_SKIP_ALTERNATE ||
           label->skip_tag == MVGP_SKIP_IDENTICAL || label->skip_tag == MVGP_SKIP_NO_ALTERNATE;
}

static uint64_t skip_elapsed(uint64_t started)
{
    const uint64_t ended = construction_cpu_clock();
    return started && ended >= started ? ended - started : UINT64_MAX;
}

static void add_skip_work(OutcomeLabel *label, uint64_t elapsed)
{
    if(elapsed > UINT64_MAX - label->skip_cpu_ns) label->skip_cpu_ns = UINT64_MAX;
    else label->skip_cpu_ns += elapsed;
}

static size_t score_candidate(ScoreQueue *queue, size_t offset)
{
    ScoreJob *job = &queue->jobs[offset];
    const size_t count = queue->batch->contract->fold_count;
    if(atomic_load_explicit(&job->next, memory_order_relaxed) >= count) return 0;
    unsigned int index = atomic_fetch_add_explicit(&job->next, 1, memory_order_relaxed);
    if(index >= count) return 0;
    Batch *batch = queue->batch;
    const size_t candidate = batch->indices[queue->first + offset];
    const bool metered = skip_comparison(&batch->labels[candidate]);
    const uint64_t started = metered ? construction_cpu_clock() : 0;
    const GpGenome *genome = &batch->items[candidate].genome;
    unsigned int complexity = 0;
    LabPlan *plan = gp_compile(genome, &complexity);
    do {
        GpScoreFold *fold = &job->folds[index];
        fold->complexity = complexity;
        if(plan) {
            CalendarJob *prefix = batch->labels[candidate].prefix;
            if(!index && prefix) score_calendar_prefix(batch, plan, genome, fold, prefix);
            else gp_score_fold(batch->contract, batch->market, plan, genome, index, fold, NULL);
        }
        if(!fold->valid) {
            atomic_store_explicit(&job->next, (unsigned int)count, memory_order_relaxed);
            break;
        }
        if(atomic_fetch_add_explicit(&job->completed, 1, memory_order_relaxed) + 1 == count)
            gp_discovery_scored(queue->discovery);
        if(queue->scoring_commission_sample && offset == 0 && index == 0)
            *queue->scoring_commission_sample = lab_plan_orders(plan).commission_per_side;
        index = atomic_fetch_add_explicit(&job->next, 1, memory_order_relaxed);
    } while(index < count);
    lab_plan_free(plan);
    if(metered) {
        const uint64_t elapsed = skip_elapsed(started);
        if(elapsed == UINT64_MAX) atomic_store_explicit(&job->skip_clock_error, true, memory_order_relaxed);
        else atomic_fetch_add_explicit(&job->skip_fold_ns, elapsed, memory_order_relaxed);
    }
    return 1;
}

static void score_primary(void *context, size_t offset)
{
    ScoreQueue *queue = context;
    atomic_fetch_add_explicit(&queue->tasks, score_candidate(queue, offset), memory_order_relaxed);
}

static void score_tail(void *context, size_t lane)
{
    ScoreQueue *queue = context;
    size_t tasks = 0;
    size_t offset = lane % queue->count;
    for(size_t i = 0; i < queue->count; i++) {
        tasks += score_candidate(queue, offset);
        if(++offset == queue->count) offset = 0;
    }
    atomic_fetch_add_explicit(&queue->tasks, tasks, memory_order_relaxed);
}

typedef struct {
    size_t budget, limit;
    uint64_t started;
    bool sample, smt;
} NumaScoreBatch;

static NumaScoreBatch numa_score_start(Pool *pool, Metrics *metrics, size_t count)
{
    NumaScoreBatch batch = {0};
    const size_t cores = pool->topology.cores;
    if(!pool->topology.asymmetric || !cores || cores == pool->topology.count) return batch;

    NumaScoring *score = &metrics->numa_scoring;
    batch.budget = cpu_status(pool).limit;
    if(batch.budget > cores && count >= 2 * batch.budget) {
        if(score->budget != batch.budget) {
            score->baseline = 0;
            score->batches = 0;
            score->budget = batch.budget;
        }
        if(score->batches) score->batches--;
        else batch.sample = true;
    }
    batch.smt = batch.sample ? score->baseline > 0 : score->use_smt;
    batch.limit = batch.smt ? 0 : cores;
    if(batch.sample) batch.started = monotonic_ns();
    return batch;
}

static void numa_score_finish(Pool *pool, Metrics *metrics, NumaScoreBatch batch, uint64_t folds)
{
    if(!batch.sample || gp_stopping || batch.budget != cpu_status(pool).limit || folds < batch.budget) return;
    const uint64_t elapsed = monotonic_ns() - batch.started;
    if(elapsed < UINT64_C(100000000)) return;

    NumaScoring *score = &metrics->numa_scoring;
    const double rate = (double)folds * 1e9 / elapsed;
    if(batch.smt) {
        score->smt_rate = rate;
        score->use_smt = rate > score->baseline * 1.05;
        score->baseline = 0;
        score->batches = 16;
    } else score->baseline = score->core_rate = rate;
}

static void score_batch(Pool *pool, Batch *batch, size_t first, size_t count, Metrics *metrics)
{
    if(!count) return;
    double sampled_rate = NAN;
    ScoreQueue queue = { .batch = batch, .first = first, .count = count, .discovery = metrics->discovery };
    if(isnan(metrics->scoring_commission_per_side)) queue.scoring_commission_sample = &sampled_rate;
    const size_t folds = count * batch->contract->fold_count;
    WorkBatch primary = {.work = score_primary, .context = &queue, .count = count, .placement = WORK_MARKET};
    const WorkBatch tail = {.work = score_tail, .context = &queue, .placement = WORK_MARKET,
                            .count = folds < pool->capacity ? folds : pool->capacity};
    const uint64_t previous_folds = metrics->score_folds;
    const NumaScoreBatch numa_batch = numa_score_start(pool, metrics, count);
    primary.limit = numa_batch.limit;
    run_first_with_tail(pool, primary, tail, false);
    wait_for_tail(pool);
    if(isfinite(sampled_rate)) metrics->scoring_commission_per_side = sampled_rate;
    metrics->score_tasks += atomic_load_explicit(&queue.tasks, memory_order_relaxed);
    for(size_t i = 0; i < count; i++) {
        const GpScoreFold *results = queue.jobs[i].folds;
        const size_t position = first + i;
        OutcomeLabel *label = &batch->labels[batch->indices[position]];
        const bool metered = skip_comparison(label);
        const uint64_t started = metered ? construction_cpu_clock() : 0;
        gp_finish_score(&batch->items[batch->indices[position]], &batch->training[position], results, batch->contract->fold_count);
        double floor = INFINITY;
        for(size_t j = 0; j < batch->contract->fold_count; j++) {
            metrics->score_folds += results[j].attempted;
            const GpFold *window = &batch->contract->folds[j];
            const double rate = results[j].profit / (window->train_to - window->train_from);
            if(rate < floor) floor = rate;
        }
        batch->minimum_profit_rate[position] = (float)floor;
        if(metered) {
            add_skip_work(label, atomic_load_explicit(&queue.jobs[i].skip_fold_ns, memory_order_relaxed));
            add_skip_work(label, atomic_load_explicit(&queue.jobs[i].skip_clock_error, memory_order_relaxed) ?
                          UINT64_MAX : skip_elapsed(started));
        }
    }
    numa_score_finish(pool, metrics, numa_batch, metrics->score_folds - previous_folds);
}

static void validate_item(void *context, size_t offset)
{
    Batch *batch = context;
    const size_t index = batch->indices[offset];
    unsigned int delay = 1;
    MgenFinalVerdict *verdict = &batch->verdicts[index];
    const GpFinalPlan *plan = &batch->plans[offset];
    verdict->gate = GP_GATE_ERROR;
    while(!gp_stopping) {
        json_object *source = gp_descriptor(&batch->items[index].genome);
        bool received = mvgp_final_validate_embedded(batch->contract, batch->market, plan->bytes, plan->size,
                                                     &plan->risk, source, verdict);
        json_object_put(source);
        if(received) {
            OutcomeLabel *label = batch->labels ? &batch->labels[index] : NULL;
            if(label && (unsigned)verdict->gate < GP_GATE_COUNT &&
               (label->model_arm != MVGP_LEARNING_NONE || label->model_observed || verdict->selection_measured ||
                label->approved_entry_arm != APPROVED_ENTRY_NONE)) {
                const MvgpConditionVector conditions = model_final_conditions(batch->contract, verdict->report);
                model_conditions_merge(&label->model_trial.conditions, &conditions);
            }
            if(verdict->gate != GP_GATE_PASSED) {
                batch->rejection_diagnostics[offset] = json_object_get(json_object_object_get(verdict->report, "diagnostics"));
                json_object_object_foreach(verdict->report, key, value) {
                    (void)value;
                    if(strcmp(key, "status") && strcmp(key, "rejection_rule") && strcmp(key, "rule_passes") &&
                       strcmp(key, "shadow_drawdown") && strcmp(key, "ptl_eligible") && strcmp(key, "ptl_rule_revision") &&
                       strcmp(key, "outcome_reuse") &&
                       strcmp(key, "work") && (!gp_lineage_enabled() || strcmp(key, "provenance")))
                        json_object_object_del(verdict->report, key);
                }
            }
            return;
        }
        if(offset == 0 && delay == 1 && !gp_stopping)
            fprintf(stderr, "mGen 2 is waiting for a final executor verdict; the pending candidates will be retried.\n");
        for(unsigned int step = 0; !gp_stopping && step < delay; step++) sleep(1);
        if(delay < 8) delay *= 2;
    }
}

typedef struct {
    unsigned int trades;
    double net_bps, fee_bps, absolute_move_bps;
} ProposalFills;

typedef struct {
    const CalendarWindow *window;
    int64_t units[GP_HISTORICAL_YEARS];
    int trades[GP_HISTORICAL_YEARS];
    LabDrawdownStop stop;
    double max_drawdown, drawdown_limit;
    int64_t equity_peak_units;
    double rate, per_unit;
    ProposalFills fills[2];
    GpHintLedger ledger;
    size_t year;
    uint64_t entry_mix, entry_count;
    CalendarError error;
    bool bars_finished;
} CalendarScore;

static _Thread_local CalendarScore *calendar_score;

static bool prepare_calendar_window(const GpMarket *market, const GpContract *contract, CalendarWindow *window)
{
    *window = (CalendarWindow){0};
    const time_t from = (time_t)contract->from;
    struct tm first;
    if(!gmtime_r(&from, &first)) return false;
    window->first_year = first.tm_year + 1900;
    for(int i = 0; i < contract->historical_count; i++) {
        const int year = contract->historical_years[i];
        const int index = year - window->first_year;
        if(index < 0 || index >= GP_HISTORICAL_YEARS) return false;
        struct tm january = {.tm_year = year + 1 - 1900, .tm_mday = 1};
        const int64_t end = timegm(&january);
        if(end <= contract->from) return false;
        if(end <= contract->holdout) {
            window->ends[index] = end;
            window->profit_target[index] = contract->historical_cents[i];
            window->min_trades[index] = contract->historical_min_trades[i];
            window->years++;
        }
    }
    if(!window->years) return false;
    for(size_t i = 0; i < window->years; i++)
        if(!window->ends[i]) return false;
    const int64_t end = window->ends[window->years - 1];
    if(market->history.start >= end) return false;
    const LabBar *bars = market->bars + market->history.offset;
    for(size_t i = 0; i < window->years; i++) {
        const size_t begin = window->bars;
        const int64_t period_from = i ? window->ends[i - 1] : contract->from;
        const int64_t first_required_bar = contract->first_bar > period_from ? contract->first_bar : period_from;
        size_t high = market->history.count;
        while(window->bars < high) {
            const size_t middle = window->bars + (high - window->bars) / 2;
            if(bars[middle].time < window->ends[i]) window->bars = middle + 1;
            else high = middle;
        }
        if(window->bars > begin && market->history.start <= first_required_bar &&
           bars[window->bars - 1].time >= market->history.start)
            window->available_years |= (uint16_t)(1u << i);
    }
    if(window->bars < 3) return false;
    window->cache = lab_cache_acquire(bars, window->bars, contract->signal_seconds, market->device, market->inode,
                                      market->history.offset * sizeof(*bars));
    return window->cache != NULL;
}

static void calendar_mark(void *context, int64_t at, double equity)
{
    (void)at;
    CalendarScore *score = context;
    if(!isfinite(equity) && !score->error) score->error = CALENDAR_ERROR_EQUITY;
}

static void calendar_finish(void *context, double drawdown)
{
    CalendarScore *score = context;
    score->bars_finished = true;
    if(!isfinite(drawdown)) {
        if(!score->error) score->error = CALENDAR_ERROR_DRAWDOWN;
    } else if(drawdown > score->max_drawdown) score->max_drawdown = drawdown;
}

static void calendar_equity(const LabEquity *equity)
{
    CalendarScore *score = calendar_score;
    if(!isfinite(equity->equity) || !isfinite(equity->drawdown) || equity->drawdown < 0) {
        if(!score->error) score->error = CALENDAR_ERROR_EQUITY;
        return;
    }
    const int64_t equity_units = lab_recorded_equity_units();
    if(equity_units > score->equity_peak_units) score->equity_peak_units = equity_units;
    const double relative = score->equity_peak_units > 0
        ? lab_drawdown_from_units(score->equity_peak_units, equity_units, score->drawdown_limit) : 0;
    if(!isfinite(relative)) {
        if(!score->error) score->error = CALENDAR_ERROR_DRAWDOWN;
        return;
    }
    score->max_drawdown = fmax(score->max_drawdown, fmax(relative, equity->drawdown));
}

static void calendar_trade(const LabTrade *trade)
{
    CalendarScore *score = calendar_score;
    if(score->error) return;
    while(score->year < score->window->years && trade->exit_at >= score->window->ends[score->year])
        score->year++;
    if(score->year == score->window->years) {
        score->error = CALENDAR_ERROR_TRADE_WINDOW;
        return;
    }
    int64_t units;
    if(!lab_money_units(trade->net, &units) || !lab_money_add(&score->units[score->year], units)) {
        score->error = isfinite(trade->net) ? CALENDAR_ERROR_TRADE_OVERFLOW : CALENDAR_ERROR_TRADE_AMOUNT;
        return;
    }
    score->trades[score->year]++;
    score->entry_mix += mgen_seed_mix(((uint64_t)trade->entry_at << 1) | (trade->side < 0));
    score->entry_count++;
    hh_ledger_trade(&score->ledger,trade);
    if(score->rate > 0 && trade->entry_price > 0 && trade->exit_price > 0) {
        ProposalFills *fills = &score->fills[trade->side < 0];
        fills->trades++;
        fills->net_bps += gp_proposal_fill_bps(trade->side, trade->entry_price, trade->exit_price,
                                               score->rate, score->per_unit);
        fills->fee_bps += gp_proposal_fill_fee_bps(trade->entry_price, trade->exit_price, score->rate);
        fills->absolute_move_bps += gp_proposal_fill_move_bps(trade->entry_price, trade->exit_price);
    }
}

static bool continue_calendar(void)
{
    return !gp_stopping && !calendar_score->error;
}

struct CalendarJob {
    size_t index;
    int64_t cents;
    CalendarMargins annual;
    CalendarDetail detail;
    float activity_coverage;
    CalendarError error;
    int engine_status;
    bool ran_engine;
    bool measured, drawdown_ok, hint_eligible;
    ProposalFills fills[2];
    double hours;
    GpHintEvidence hh;
    char strategy[65];
    bool imported, shared_prefix, cached_control;
};


static bool finish_calendar_score(const GpMarket *market, const GpContract *contract, CalendarScore *score,
                                  CalendarJob *job, uint64_t started, bool simulated)
{
    const CalendarWindow *window = score->window;
    const int64_t end = window->ends[window->years - 1];
    const double limit = development_drawdown_limit(contract);
    hh_ledger_finish(&score->ledger,job->hh.ledger_sha256);
    if(gp_stopping) return false;
    if(score->error) job->error = score->error;
    else if(!simulated) job->error = CALENDAR_ERROR_SIMULATION;
    else if(!score->bars_finished) job->error = CALENDAR_ERROR_UNFINISHED;
    if(job->error) return false;
    const int64_t measured_until = score->stop.triggered ? score->stop.at : end;
    int64_t worst = INT64_MAX;
    double coverage = 1;
    job->drawdown_ok = limit <= 0 || gp_drawdown_passes(score->max_drawdown,limit);
    job->detail.max_drawdown = score->max_drawdown;
    job->detail.measured_until = measured_until;
    job->detail.known = true;
    job->hours = (end - market->history.start) / 3600.0;
    memcpy(job->fills, score->fills, sizeof(job->fills));
    bool eligible = end == contract->holdout && window->years == (size_t)contract->historical_count && job->drawdown_ok;
    for(size_t i = 0; i < window->years; i++) {
        const uint16_t bit = (uint16_t)(1u << i);
        if(!(window->available_years & bit) || window->ends[i] > measured_until) {
            eligible = false;
            continue;
        }
        const int64_t cents = lab_money_cents(score->units[i]);
        job->detail.trades[i] = (uint32_t)score->trades[i];
        if(window->profit_target[i] >= 0 &&
           __builtin_sub_overflow(cents, window->profit_target[i], &job->annual.margin_cents[i])) {
            job->error = CALENDAR_ERROR_MARGIN_OVERFLOW;
            return false;
        }
        job->annual.mask |= bit;
        if(cents < worst) worst = cents;
        if(window->min_trades[i] > 0)
            coverage = fmin(coverage, (double)score->trades[i] / window->min_trades[i]);
        if((window->profit_target[i] >= 0 && gp_annual_profit_blocks(cents,window->profit_target[i])) ||
           gp_annual_trades_blocks(score->trades[i],window->min_trades[i])) eligible = false;

    }
    job->cents = job->annual.mask ? worst : INT64_MIN;
    job->activity_coverage = job->annual.mask ? (float)coverage : 0;

    GpHintEvidence *hh=&job->hh;
    hh->from=market->history.start;
    hh->until=measured_until;
    hh->drawdown=score->max_drawdown;
    for(int j=0;j<contract->historical_count;j++) {
        int i=contract->historical_years[j]-window->first_year;
        if(i<0 || (size_t)i>=window->years || !(job->annual.mask & (1u<<i)) || window->ends[i]>hh->until) continue;
        hh->mask|=(uint16_t)(1u<<j);
        hh->net_cents[j]=lab_money_cents(score->units[i]);
        hh->trades[j]=job->detail.trades[i];
    }
    hh->complete=hh->until==contract->holdout && hh->mask==(1u<<contract->historical_count)-1u;
    if(hh->complete && score->entry_count) {
        const uint32_t signature = (uint32_t)mgen_seed_mix(score->entry_mix ^ mgen_seed_mix(score->entry_count));
        job->detail.entry_signature = signature ? signature : 1;
    }
    hh->eligible=job->hint_eligible=eligible && hh->complete;
    job->hh.scoring_cpu_ns=score->ledger.cpu_ns;
    job->hh.costs_known=!score->ledger.cost_overflow;
    if(job->hh.costs_known) {
        job->hh.gross_cents=lab_money_cents(score->ledger.gross_units);
        job->hh.fee_cents=lab_money_cents(score->ledger.fee_units);
    }
    hh->runtime_ns=monotonic_ns()-started;
    return true;
}

static void score_calendar_prefix(const Batch *batch, LabPlan *plan, const GpGenome *genome, GpScoreFold *fold, CalendarJob *prefix)
{
    const CalendarWindow *window = batch->calendar;
    const GpMarket *market = batch->market;
    const GpWindow *first = &market->training[0];
    const uint64_t started = monotonic_ns();
    CalendarScore score = {.window = window, .drawdown_limit = development_drawdown_limit(batch->contract),
                           .rate = batch->contract->commission_per_side, .per_unit = batch->contract->risk.commission_per_unit};
    const LabRunObserver observer = {.context = &score, .mark = calendar_mark, .finish = calendar_finish,
                                     .allow_certified_ranges = true};
    lab_plan_set_drawdown_stop(plan, &score.stop);
    hh_ledger_start(&score.ledger);
    calendar_score = &score;
    lab_set_run_observer(&observer);
    gp_score_fold(batch->contract, market, plan, genome, 0, fold, calendar_trade);
    lab_set_run_observer(NULL);
    calendar_score = NULL;
    lab_plan_set_drawdown_stop(plan, NULL);
    const int64_t last_day = market->bars[first->offset + first->count - 1].time / 86400;
    const bool stopped_early = fold->valid && score.stop.triggered && score.stop.at / 86400 < last_day;
    if(stopped_early) score.max_drawdown = fmax(score.max_drawdown, fold->drawdown);
    prefix->measured = finish_calendar_score(market, batch->contract, &score, prefix, started, stopped_early);
    prefix->shared_prefix = prefix->measured;
}

static bool score_calendar_parent(const GpMarket *market, const GpContract *contract, const CalendarWindow *window,
                                  const GpIndividual *individual, CalendarJob *job,const GpFinalPlan *artifact)
{
    if(gp_stopping) return false;
    const int64_t end = window->ends[window->years - 1];
    unsigned int complexity;
    uint64_t started=monotonic_ns();
    LabRisk risk=contract->risk;
    if(artifact) {
        if(!mgen_candidate_risk(contract,&artifact->risk,&risk)) {
            job->error = CALENDAR_ERROR_PLAN_RISK;
            return false;
        }
    } else risk=gp_strategy_risk(contract,&individual->genome);
    LabPlan *plan=artifact ? lab_plan_prepare(artifact->bytes,artifact->size) :
        gp_compile_identified(&individual->genome,&complexity,&risk,gp_development_recording()?job->strategy:NULL);
    if(!plan) {
        job->error = CALENDAR_ERROR_PLAN;
        return false;
    }
    risk.max_drawdown_pct = development_drawdown_limit(contract);
    lab_plan_set_commission_per_side(plan, contract->commission_per_side);
    CalendarScore score = {.window = window, .drawdown_limit = risk.max_drawdown_pct, .rate = contract->commission_per_side,
                           .per_unit = risk.commission_per_unit};
    lab_plan_set_drawdown_stop(plan, &score.stop);
    const LabRunObserver observer = {.context = &score, .mark = calendar_mark, .finish = calendar_finish,
                                     .allow_certified_ranges = true};
    hh_ledger_start(&score.ledger);
    calendar_score = &score;
    lab_set_run_observer(&observer);
    job->ran_engine = true;
    job->engine_status = lab_plan_run_cached(plan, market->bars + market->history.offset, window->bars,
                                           contract->execution_seconds, contract->signal_seconds, market->history.start, end, &risk, window->cache,
                                           LAB_USE_GP_CACHE | LAB_USE_CLOSE_SMOOTHERS | LAB_SCAN_OBSERVED_HOUR |
                                           LAB_FINISH_HALTED_SCORE, NULL, calendar_equity, calendar_trade, continue_calendar);
    lab_set_run_observer(NULL);
    calendar_score = NULL;
    lab_plan_free(plan);
    return finish_calendar_score(market, contract, &score, job, started, job->engine_status == 0);
}

typedef struct {
    size_t index;
    double profit, margin;
    EvaluationCache *entry;
} ReviewChoice;

typedef struct {
    const Batch *batch;
    const CalendarWindow *window;
    CalendarJob *pending;
} CalendarJobs;

static void measure_calendar(void *context, size_t index)
{
    CalendarJobs *jobs = context;
    CalendarJob *job = &jobs->pending[index];
    if(job->measured) return;
    const CalendarJob *prefix = jobs->batch->labels[job->index].prefix;
    if(prefix && prefix->measured) {
        const size_t index_in_batch = job->index;
        *job = *prefix;
        job->index = index_in_batch;
        return;
    }
    OutcomeLabel *label = &jobs->batch->labels[job->index];
    const bool metered = skip_comparison(label);
    const uint64_t started = metered ? construction_cpu_clock() : 0;
    job->measured = score_calendar_parent(jobs->batch->market, jobs->batch->contract, jobs->window,
                                          &jobs->batch->items[job->index], job,NULL);
    if(metered) add_skip_work(label, skip_elapsed(started));
}

static bool replay_hh_donor(const GpContract *contract,const GpMarket *market,const CalendarWindow *window,
                            Metrics *metrics,const json_object *offer,const HhAttempt *attempt,GpHintEvidence *evidence)
{
    GpFinalPlan donor;
    if(!mgen_hint_decode(json_object_object_get(offer,"executable"),attempt->donor_id,&donor)) {
        hh_finish(&metrics->hints,attempt,NULL,"incompatible",INT64_MIN,false);
        return false;
    }
    CalendarJob job={0};
    bool ok=score_calendar_parent(market,contract,window,NULL,&job,&donor);
    free(donor.bytes);
    if(!ok) {
        hh_finish(&metrics->hints,attempt,attempt->donor_id,"unknown",INT64_MIN,false);
        return false;
    }
    *evidence=job.hh;
    metrics->calendar_scores_computed++;
    return true;
}

static void offer_development(Metrics *metrics, const GpContract *contract, const GpGenome *genome, const CalendarJob *job, const HhAttempt *attempt)
{
    if(metrics->economics && job->drawdown_ok && job->hours > 0) {
        for(unsigned int side = 0; side < 2; side++) {
            const ProposalFills *fills = &job->fills[side];
            if(!fills->trades) continue;
            gp_proposal_observe(metrics->economics, genome, side ? -1 : 1,
                                fills->net_bps / job->hours, fills->fee_bps / job->hours,
                                fills->absolute_move_bps / job->hours);
        }
    }
    if(!metrics->live_hints || attempt || !job->hh.mask) return;
    const unsigned int branch = gp_genome_branch(genome), direction = genome->direction;
    const uint64_t measured = ++metrics->hh_family_scored[branch][direction];
    if(measured == GP_POPULATION) metrics->hh_large_families++;
    uint64_t *last = &metrics->hh_family_shared[branch][direction];
    if(!job->hh.eligible || !isfinite(job->hh.drawdown) || measured - *last < GP_POPULATION) return;
    *last = measured;
    metrics->hh_family_representatives++;
    gp_hint_publish(&metrics->hints, &metrics->hh_book, contract, genome, &job->hh, NULL);
}

static void count_calendar_observations(const GpContract *contract, const GpHintEvidence *evidence)
{
    if(contract->observation_drawdown_stages & GP_DD_DEVELOPMENT) {
        const bool blocked = gp_drawdown_blocks(evidence->drawdown, contract->risk.max_drawdown_pct);
        mgen_rule_count_shadow("local.max_drawdown", blocked ? "blocked" : evidence->complete ? "passed" : "inconclusive");
    }
    for(int i = 0; i < contract->historical_count; i++) {
        const bool measured = (evidence->mask & (1u << i)) != 0;
        char rule[48];
        if(contract->observation_historical_cents[i] >= 0) {
            snprintf(rule, sizeof(rule), "local.annual_profit.%d", contract->historical_years[i]);
            mgen_rule_count_shadow(rule, !measured ? "inconclusive" :
                gp_annual_profit_blocks(evidence->net_cents[i], contract->observation_historical_cents[i]) ? "blocked" : "passed");
        }
        if(contract->observation_historical_min_trades[i] > 0) {
            snprintf(rule, sizeof(rule), "local.annual_trades.%d", contract->historical_years[i]);
            mgen_rule_count_shadow(rule, !measured ? "inconclusive" :
                gp_annual_trades_blocks(evidence->trades[i], contract->observation_historical_min_trades[i]) ? "blocked" : "passed");
        }
    }
}

static void record_calendar_score(EvaluationCache *entry, const CalendarJob *job)
{
    entry->calendar_state = job->drawdown_ok ? CALENDAR_DRAWDOWN_OK : CALENDAR_DRAWDOWN_EXCEEDED;
    entry->worst_calendar_cents = job->cents;
    entry->annual = job->annual;
    entry->calendar_detail = job->detail;
    entry->training.activity_known = job->annual.mask != 0;
    entry->training.activity_coverage = job->activity_coverage;
}

static void observe_hint_baseline(Metrics *metrics,const CalendarWindow *window,const EvaluationCache *entry,bool guided)
{
    if(!large_hint_family(metrics, &entry->candidate.genome)) return;
    if(!metrics->live_hints || !entry->calendar_detail.known || entry->calendar_state!=CALENDAR_DRAWDOWN_OK ||
       entry->calendar_detail.measured_until!=metrics->contract->holdout ||
       window->years!=(size_t)metrics->contract->historical_count || entry->annual.mask!=(1u<<window->years)-1u) return;
    bool eligible=true;
    int64_t margin=INT64_MAX;
    for(size_t i=0;i<window->years;i++) {
        if(window->profit_target[i]>=0) {
            if(entry->annual.margin_cents[i]<margin) margin=entry->annual.margin_cents[i];
            int64_t net;
            if(__builtin_add_overflow(entry->annual.margin_cents[i],window->profit_target[i],&net)) return;
            if(gp_annual_profit_blocks(net,window->profit_target[i])) eligible=false;
        }
        if(gp_annual_trades_blocks(entry->calendar_detail.trades[i],window->min_trades[i])) eligible=false;
    }
    if(margin==INT64_MAX || margin==INT64_MIN) return;
    const GpGenome *genome = &entry->candidate.genome;
    HintFamilyBaseline *baseline = &metrics->hh_family_baselines[gp_genome_branch(genome)][genome->direction];
    if(beats_hint_family(baseline, eligible, margin))
        *baseline = (HintFamilyBaseline){.margin = margin, .known = true, .eligible = eligible};
    if(metrics->hh_best_known && (eligible!=metrics->hh_best_eligible ? !eligible : margin<=metrics->hh_best_margin)) return;
    if(guided && metrics->hh_best_known) hh_search_gain(&metrics->hints,false,true);
    metrics->hh_best_known=true;
    metrics->hh_best_eligible=eligible;
    metrics->hh_best_margin=margin;
    hh_search_baseline(&metrics->hints,eligible,margin);
}

static void calendar_outcome(Metrics *metrics, const Batch *batch, const CalendarWindow *window,
                             const EvaluationCache *entry, OutcomeLabel label)
{
    const uint16_t full = (uint16_t)((1u << window->years) - 1u);
    if(entry->annual.mask != full) return;
    int64_t worst = INT64_MAX, previous = INT64_MAX;
    for(size_t i = 0; i < window->years; i++) {
        if(entry->annual.margin_cents[i] < worst) worst = entry->annual.margin_cents[i];
        if(metrics->closest.margin_cents[i] < previous) previous = metrics->closest.margin_cents[i];
    }
    if(label.sample) {
        ProposalOutcome *arm = &metrics->outcomes[label.arm];
        arm->full_calendar++;
        arm->annual_profit += worst >= 0;
        arm->annual_activity += worst >= 0 && entry->training.activity_known && entry->training.activity_coverage >= 1;
    }
    if(entry->calendar_state != CALENDAR_DRAWDOWN_OK) return;
    if(worst >= 0) observe_annual_candidate(metrics, batch, entry);
    if(label.annual_pair) {
        metrics->annual_pair_profiled++;
        metrics->annual_pair_passed += worst >= 0;
    }
    if(!metrics->has_closest || worst > previous) {
        metrics->has_closest = true;
        metrics->closest = entry->annual;
        memcpy(metrics->closest_targets, window->profit_target, sizeof(metrics->closest_targets));
        gp_sha256(&entry->candidate.genome, sizeof(entry->candidate.genome), metrics->closest_digest);
    }
}

static bool record_calendar_evidence(const GpContract *contract, const GpGenome *genome, const char *strategy,
                                     const GpHintEvidence *observed, const char *source)
{
    GpLocalMeasurements values={.observed_from=observed->from,.observed_until=observed->until,
        .profit_mask=observed->mask,.trade_mask=observed->mask,.drawdown=observed->drawdown,
        .drawdown_known=observed->complete};
    for(int year=0;year<contract->historical_count;year++) if(observed->mask&(1u<<year)) {
        values.cents[year]=observed->net_cents[year];
        values.trades[year]=observed->trades[year];
    }
    const GpLocalConstraints rules=gp_local_constraints(contract,&values);
    const bool blocked=gp_local_constraints_failed(&rules);
    const bool passed=observed->complete && gp_local_constraints_pass(&rules);
    if(observed->from==observed->until && !blocked) return true;
    char key[65]={0};
    if(!strategy) {
        if(!gp_hint_key(contract,genome,key)) key[0]=0;
        strategy=key;
    }
    const char *decision=strcmp(source,"label_import") ? (blocked?"blocked":passed?"passed":"unobserved") : "unobserved";
    return gp_record_development(contract,strategy,observed,source,decision);
}

static void cached_calendar_evidence(const Batch *batch, const CalendarWindow *window, const EvaluationCache *entry,
                                     GpHintEvidence *evidence)
{
    const GpContract *contract=batch->contract;
    *evidence=(GpHintEvidence){.from=batch->market->history.start,.until=entry->calendar_detail.measured_until,
                              .drawdown=entry->calendar_detail.known ? entry->calendar_detail.max_drawdown : NAN};
    for(int year=0;year<contract->historical_count;year++) {
        int index=contract->historical_years[year]-window->first_year;
        if(index<0 || (size_t)index>=window->years || !(entry->annual.mask&(1u<<index)) ||
           window->ends[index]>evidence->until || window->profit_target[index]<0 ||
           __builtin_add_overflow(entry->annual.margin_cents[index],window->profit_target[index],&evidence->net_cents[year])) continue;
        evidence->trades[year]=entry->calendar_detail.trades[index];
        evidence->mask|=(uint16_t)(1u<<year);
    }
    evidence->complete=evidence->until==contract->holdout && evidence->mask==(1u<<contract->historical_count)-1u;
}

static bool calendar_complete(const EvaluationCache *entry, const CalendarWindow *window)
{
    return entry->calendar_state == CALENDAR_DRAWDOWN_OK && entry->calendar_detail.known &&
           entry->annual.mask == (1u << window->years) - 1u;
}

static void reuse_hint_control(const Batch *batch,const CalendarWindow *window,EvaluationCache *cache,CalendarJob *job)
{
    const CalendarJob *prefix=batch->labels[job->index].prefix;
    if(prefix && prefix->measured) return;
    const EvaluationCache *entry=score_entry(cache,&batch->items[job->index],NULL,false);
    if(!entry || !calendar_complete(entry,window)) return;
    GpHintEvidence evidence;
    cached_calendar_evidence(batch,window,entry,&evidence);
    if(!evidence.complete) return;
    const GpLocalMeasurements values=calendar_measurements(batch->contract,window,entry,batch->market->history.start);
    const GpLocalConstraints rules=gp_local_constraints(batch->contract,&values);
    evidence.eligible=gp_local_constraints_pass(&rules);
    job->hh=evidence;
    job->hint_eligible=evidence.eligible;
    job->measured=job->cached_control=true;
}

static bool measure_hint_pairs(Pool *pool, const Batch *batch, const CalendarWindow *window,
                               EvaluationCache *cache, const HintPairs *pairs, Metrics *metrics, bool record_outcomes)
{
    if(!pairs->count) return true;
    const bool legacy = hh_legacy(&metrics->hints);
    CalendarJob pending[2*(GP_MAX_OFFSPRING/HINT_STRIDE+1)]={0};
    CalendarJobs jobs = {.batch = batch, .window = window, .pending=pending};
    for(size_t i = 0; i < pairs->count; i++) {
        jobs.pending[2 * i].index = pairs->local[i];
        if(metrics->live_hints) reuse_hint_control(batch,window,cache,&jobs.pending[2*i]);
        CalendarJob *guided=&jobs.pending[2*i+1];
        guided->index=pairs->guided[i];
        if(pairs->raw_replay[i] || !strcmp(pairs->attempts[i].mode,"reuse")) {
            guided->imported=guided->measured=true;
            guided->hh=pairs->imported[i];
            guided->hint_eligible=guided->hh.eligible;
        }
    }
    run_placed_batch(pool, measure_calendar, &jobs, 2 * pairs->count, WORK_MARKET);
    for(size_t i = 0; i < 2 * pairs->count; i++) {
        CalendarJob *job = &jobs.pending[i];
        if(!job->measured) {
            if(i%2 && !legacy) hh_finish(&metrics->hints,&pairs->attempts[i/2],pairs->ids[i/2],"unknown",INT64_MIN,false);
            continue;
        }
        const GpIndividual *item = &batch->items[job->index];
        const bool raw=(i%2) && pairs->raw_replay[i/2];
        const char *outcome="evaluated";
        if(job->cached_control) {
            outcome="cached";
            metrics->calendar_scores_reused++;
        } else if(job->imported && !raw) {
            EvaluationCache *entry=store_score(cache,item,(GpTrainingGates){0},metrics);
            outcome="duplicate";
            const CalendarJob *prefix=batch->labels[job->index].prefix;
            if(metrics->live_hints && prefix && prefix->measured) outcome="incompatible_label";
            else if(entry->calendar_state==CALENDAR_UNKNOWN || (metrics->live_hints && !entry->calendar_detail.known)) {
                CalendarMargins annual={0};
                bool usable=true;
                int64_t weakest=INT64_MAX;
                double coverage=1;
                for(int j=0;j<batch->contract->historical_count;j++) {
                    if(!(job->hh.mask&(1u<<j))) continue;
                    int t=batch->contract->historical_years[j]-window->first_year;
                    if(t<0 || (size_t)t>=window->years) { usable=false; break; }
                    if(window->profit_target[t]>=0 &&
                       __builtin_sub_overflow(job->hh.net_cents[j],window->profit_target[t],&annual.margin_cents[t])) { usable=false; break; }
                    if(job->hh.net_cents[j]<weakest) weakest=job->hh.net_cents[j];
                    annual.mask|=(uint16_t)(1u<<t);
                    job->detail.trades[t]=job->hh.trades[j];
                    if(window->min_trades[t]>0)
                        coverage=fmin(coverage,(double)job->hh.trades[j]/window->min_trades[t]);
                }
                if(usable) {
                    entry->annual=annual;
                    outcome="cached";
                    if(metrics->live_hints) {
                        job->cents=weakest;
                        job->annual=annual;
                        job->activity_coverage=(float)coverage;
                        job->detail.known=true;
                        job->detail.measured_until=job->hh.until;
                        job->detail.max_drawdown=job->hh.drawdown;
                        job->drawdown_ok=true;
                        record_calendar_score(entry,job);
                        batch->labels[job->index].hh_calendar_import=true;
                    } else if(job->hh.complete) {
                        entry->worst_calendar_cents=weakest;
                        double dd=development_drawdown_limit(batch->contract);
                        entry->calendar_state = dd > 0 && gp_drawdown_blocks(job->hh.drawdown, dd)
                            ? CALENDAR_DRAWDOWN_EXCEEDED : CALENDAR_DRAWDOWN_OK;
                        entry->calendar_detail.known=false;
                    }
                } else outcome="incompatible_label";
            }
        } else if(!raw) {
            EvaluationCache *entry=store_score(cache,item,(GpTrainingGates){0},metrics);
            record_calendar_score(entry,job);
            count_calendar_observations(batch->contract, &job->hh);
            observe_hint_baseline(metrics,window,entry,(i%2) && !legacy &&
                                  !strcmp(pairs->attempts[i/2].mode,"variation"));
            metrics->calendar_prefix_replays_saved += job->shared_prefix;
            metrics->calendar_scores_computed++;
            calendar_outcome(metrics,batch,window,entry,(OutcomeLabel){0});
            offer_development(metrics,batch->contract,&item->genome,job,i%2 && !legacy ? &pairs->attempts[i/2] : NULL);
        }
        const bool label=job->imported && !raw;
        const char *strategy=job->strategy[0] ? job->strategy : NULL;
        if(i%2 && !legacy) strategy=pairs->ids[i/2];
        if(metrics->live_hints && label && !strcmp(outcome,"incompatible_label")) {
            hh_finish(&metrics->hints,&pairs->attempts[i/2],strategy,outcome,INT64_MIN,false);
            continue;
        }
        if(record_outcomes && (!label || !strcmp(outcome,"cached")) &&
           !record_calendar_evidence(batch->contract,&item->genome,strategy,&job->hh,
                                     label ? "label_import" : job->cached_control ? "exact_reuse" : "exact_new")) return false;
        if(i%2 && !legacy) {
            json_object *obs=gp_hint_observations(batch->contract,&job->hh);
            if(obs && job->imported && !metrics->live_hints) {
                LearningAdmission a={.source=raw ? "canonical_replay" : "donor_reuse",.role="development",
                    .state=job->hh.complete ? "complete_development" : "partial_development",
                    .model=!strcmp(outcome,"cached") ? "calendar_prior_cached" : "no_model_update",
                    .archive="not_applicable",.reproduction="not_applicable",.validation="not_requested",
                    .selection_reward="not_a_selection_result",.observed_targets=-1};
                attach_learning_admission(obs,&a);
            }
            if(jobs.pending[i-1].measured && jobs.pending[i-1].hh.scoring_cpu_ns)
                json_object_object_add(obs,"control_cpu_ns",json_object_new_uint64(jobs.pending[i-1].hh.scoring_cpu_ns));
            hh_finish_observed(&metrics->hints,&pairs->attempts[i/2],pairs->ids[i/2],outcome,
                gp_hint_margin(batch->contract,&job->hh),job->hint_eligible,obs);
            json_object_put(obs);
        }
        if(i % 2 && jobs.pending[i - 1].measured && (!job->imported || raw || job->hh.complete)) {
            hh_pair_finished(&metrics->hints,job->hint_eligible,jobs.pending[i-1].hint_eligible);
            metrics->hint_pairs++;
            metrics->local_eligible += jobs.pending[i - 1].hint_eligible;
            metrics->guided_eligible += job->hint_eligible;
        }
    }
    return true;
}

static bool queue_final(Batch *batch, size_t index, EvaluationCache *entry, Metrics *metrics, size_t *jobs)
{
    GpFinalPlan plan = {0};
    char digest[65];
    if(!gp_prepare_final(batch->contract, &batch->items[index].genome, &plan)) return false;
    if(!mgen_final_key(plan.bytes, plan.size, &plan.risk, digest)) {
        free(plan.bytes);
        return false;
    }
    int claim = mgen_verdict_claim(metrics->verdict_cache, digest);
    if(claim != MGEN_VERDICT_CLAIMED) {
        free(plan.bytes);
        if(entry && entry->review_state == REVIEW_NEW && (claim == MGEN_VERDICT_DONE || claim == MGEN_VERDICT_PENDING))
            mgen_rule_count(MGEN_RULE_LOCAL_DUPLICATE);
        if(claim == MGEN_VERDICT_DONE) {
            if(entry) entry->review_state = REVIEW_DONE;
            metrics->final_skipped_known++;
            return true;
        }
        if(claim == MGEN_VERDICT_PENDING) {
            metrics->final_skipped_pending++;
            return true;
        }
        return false;
    }
    size_t slot = (*jobs)++;
    batch->indices[slot] = index;
    batch->training[slot] = entry ? entry->training : (GpTrainingGates){0};
    batch->plans[slot] = plan;
    memcpy(batch->final_keys[slot], digest, sizeof(digest));
    return true;
}

static void clear_final_jobs(Batch *batch, size_t jobs, MgenVerdictCache *cache)
{
    for(size_t i = 0; i < jobs; i++) {
        free(batch->plans[i].bytes);
        json_object_put(batch->verdicts[batch->indices[i]].report);
        json_object_put(batch->verdicts[batch->indices[i]].publication_event);
        json_object_put(batch->rejection_diagnostics[i]);
        if(batch->final_keys[i][0]) mgen_verdict_release(cache, batch->final_keys[i]);
    }
}

static GpLocalMeasurements calendar_measurements(const GpContract *contract,const CalendarWindow *calendar,
                                                  const EvaluationCache *entry,int64_t observed_from)
{
    const bool exceeded=entry->calendar_state==CALENDAR_DRAWDOWN_EXCEEDED;
    GpLocalMeasurements values={.observed_from=observed_from,.observed_until=entry->calendar_detail.measured_until,
        .drawdown_stop_at=exceeded?entry->calendar_detail.measured_until:0,
        .drawdown=entry->calendar_detail.max_drawdown,.drawdown_known=exceeded || calendar_complete(entry,calendar)};
    for(int j=0;j<contract->historical_count;j++) {
        const int i=contract->historical_years[j]-calendar->first_year;
        if(i<0 || (size_t)i>=calendar->years || !(entry->annual.mask&(1u<<i))) continue;
        if(calendar->profit_target[i]>=0 &&
           !__builtin_add_overflow(entry->annual.margin_cents[i],calendar->profit_target[i],&values.cents[j]))
            values.profit_mask|=1u<<j;
        if(entry->calendar_detail.known) {
            values.trades[j]=entry->calendar_detail.trades[i];
            values.trade_mask|=1u<<j;
        }
    }
    return values;
}

static void record_model_local(Metrics *metrics, const EvaluationCache *score, OutcomeLabel *label, bool passed)
{
    if(!label) return;
    const GpGenome *genome = &score->candidate.genome;
    EntryClassResults *entry = &metrics->entry_classes[entry_class(genome)][label->entry_class_crossed];
    entry->local_evaluated++;
    entry->local_passed += passed;
    if(passed && !strcmp(label->ptl_operator.name, measured_parent_operation)) metrics->measured_parent_local++;
    if(passed && !strcmp(label->ptl_operator.name, holdout_bounded_exit_operation)) metrics->holdout_bounded_exit_local++;
    DirectionRepairResults *result = direction_result(metrics, label->direction, genome->direction);
    if(result) {
        result->local_evaluated++;
        result->local_passed += passed;
    }
    if(label->approved_entry_arm != APPROVED_ENTRY_NONE) {
        ApprovedEntryResults *result = &metrics->approved_entry_results[label->approved_entry_arm];
        result->local_evaluated++;
        result->local_passed += passed;
    }
    if(label->model_arm != MVGP_LEARNING_NONE)
        mvgp_learning_local_outcome(metrics->learning, label->model_slot, label->model_arm, score->hash, passed);
    if(label->model_pair || label->skip_tag != MVGP_SKIP_UNTAGGED) {
        label->model_observed = true;
        label->model_trial.local_passed = passed;
        label->model_trial.local_known = true;
        label->model_trial.final_known = !passed;
    }
}

static void record_model_conditions(Metrics *metrics, uint64_t candidate_key, OutcomeLabel *label,
                                     const MvgpConditionVector *conditions)
{
    if(!label) return;
    model_conditions_merge(&label->model_trial.conditions, conditions);
    if(conditions->known || conditions->exact) label->model_observed = true;
    if(label->model_arm != MVGP_LEARNING_NONE)
        mvgp_learning_condition_outcome(metrics->learning, label->model_slot, label->model_arm, candidate_key, conditions);
}

static void prepare_condition_sample(const Batch *batch, Metrics *metrics, size_t index,
                                     const EvaluationCache *candidate, OutcomeLabel *label)
{
    if(!metrics->learning || !label || label->model_arm != MVGP_LEARNING_NONE) return;
    MvgpLearningRow *row = mvgp_learning_slot(metrics->learning, label->model_slot);
    if(!row) return;
    const GpGenome *genome = &batch->items[index].genome;
    const GpGenome *parent_genome = genome;
    const EvaluationCache *parent_score = NULL;
    const bool describe_candidate = label->model_compound_repair != REWARD_COMPOUND_NONE;
    const GpNeighbor *change = label->model_reward_repair != REWARD_REPAIR_NONE &&
        label->model_repair_change.before != label->model_repair_change.after ? &label->model_repair_change : NULL;
    uint64_t family = candidate->training.family;
    if(label->model_parent && label->model_parent <= batch->model_parents->count) {
        const GpIndividual *parent = &batch->model_parents->current[label->model_parent - 1];
        parent_genome = &parent->genome;
        parent_score = score_entry(batch->scores, parent, NULL, false);
        family = parent_score ? parent_score->training.family : 0;
    } else if(entry_drawdown_repair_slot(label->model_reward_parent) || entry_structure_repair_slot(label->model_reward_parent)) {
        const unsigned int slot = label->model_reward_parent;
        const HoldoutDrawdownRepair *repair = entry_structure_repair_slot(slot) ?
            &metrics->holdout_structure_repairs[slot - HOLDOUT_STRUCTURE_ENTRY_BASE] :
            &metrics->holdout_drawdown_repairs[slot - HOLDOUT_DRAWDOWN_ENTRY_BASE];
        *row = reward_repair_row(batch->contract, batch->calendar, &repair->parent, repair->family,
                                 batch->scores, &repair->local_score, change, label->model_scale, genome, describe_candidate);
        label->model_arm = MVGP_LEARNING_CONDITION_SAMPLE;
        return;
    } else if(label->model_reward_parent && (label->model_reward_parent <= metrics->rewards.count ||
              label->model_reward_parent == HOLDOUT_REPAIR_PARENT_SLOT ||
              entry_profit_repair_slot(label->model_reward_parent))) {
        const unsigned int slot = label->model_reward_parent - 1;
        const bool holdout = slot >= REWARD_PARENTS;
        const RewardParent *source = &metrics->rewards.holdout_repair;
        if(!holdout) source = &metrics->rewards.parents[slot];
        else if(entry_profit_repair_slot(label->model_reward_parent))
            source = &metrics->entry_profit_repairs[label->model_reward_parent - HOLDOUT_ENTRY_REPAIR_BASE];
        *row = reward_repair_row(batch->contract, batch->calendar, source,
                                 holdout ? family : metrics->rewards.families[slot],
                                  batch->scores, NULL, change, label->model_scale, genome, describe_candidate);
        label->model_arm = MVGP_LEARNING_CONDITION_SAMPLE;
        return;
    }
    if(parent_score && !parent_score->candidate.scored) parent_score = NULL;
    *row = model_row(batch->contract, batch->calendar, change && !describe_candidate ? parent_genome : genome, parent_score, change,
                      label->model_scale, bytes_key(parent_genome, sizeof(*parent_genome)), family, NAN);
    label->model_arm = MVGP_LEARNING_CONDITION_SAMPLE;
}

static void record_broad_lots(Batch *batch, MvgpLearning *learning, size_t count)
{
    uint16_t order[GP_MAX_MEMBERS][2] = {0};
    for(size_t i = 0; i < count; i++) {
        const OutcomeLabel *label = &batch->labels[i];
        if(label->skip_tag == MVGP_SKIP_UNTAGGED) continue;
        if(!skip_comparison(label)) {
            if(label->model_observed) mvgp_learning_broad_outcome(learning, label->skip_tag, label->model_trial);
            continue;
        }
        const size_t original = label->model_pair ? label->model_pair - 1u : label->model_slot;
        order[original][label->skip_tag == MVGP_SKIP_ALTERNATE] = (uint16_t)(i + 1);
    }
    for(size_t i = 0; i < count; i++) {
        if(!order[i][0] && !order[i][1]) continue;
        const OutcomeLabel *first = order[i][0] ? &batch->labels[order[i][0] - 1] : NULL;
        const OutcomeLabel *other = order[i][1] ? &batch->labels[order[i][1] - 1] : NULL;
        if(!first || !first->model_observed || (first->skip_tag == MVGP_SKIP_BASELINE && !other) ||
           (other && !other->model_observed)) {
            mvgp_learning_broad_incomplete(learning);
            continue;
        }
        MvgpLearningTrialOutcome baseline = first->model_trial;
        MvgpLearningTrialOutcome alternate = other ? other->model_trial : baseline;
        if(!other) mvgp_learning_broad_outcome(learning, first->skip_tag, baseline);
        mvgp_learning_broad_pair(learning, baseline, first->skip_cpu_ns,
                                 alternate, other ? other->skip_cpu_ns : first->skip_cpu_ns);
    }
}

static void record_model_trials(Batch *batch, Metrics *metrics, size_t count, size_t jobs)
{
    uint16_t paired[GP_MAX_MEMBERS][2] = {0};
    for(size_t i = 0; i < jobs; i++) {
        const size_t index = batch->indices[i];
        OutcomeLabel *label = &batch->labels[index];
        const MgenFinalVerdict *verdict = &batch->verdicts[index];
        if(label->model_observed && !verdict->reused && (unsigned)verdict->gate < GP_GATE_COUNT &&
           verdict->gate != GP_GATE_INCONCLUSIVE) {
            label->model_trial.final_known = true;
            label->model_trial.final_passed = verdict->gate == GP_GATE_PASSED;
        }
    }
    record_broad_lots(batch, metrics->learning, count);
    for(size_t i = 0; i < count; i++) {
        const OutcomeLabel *label = &batch->labels[i];
        if(!label->model_pair || !label->model_observed || label->skip_tag != MVGP_SKIP_UNTAGGED) continue;
        paired[label->model_pair - 1][label->model_arm - 1] = (uint16_t)(i + 1);
    }
    for(size_t i = 0; i < count; i++) {
        const size_t control_at = paired[i][MVGP_LEARNING_CONTROL - 1];
        const size_t guided_at = paired[i][MVGP_LEARNING_GUIDED - 1];
        if(!control_at) continue;
        const OutcomeLabel *left = &batch->labels[control_at - 1];
        MvgpLearningTrialOutcome control = left->model_trial;
        if(left->model_shared) {
            mvgp_learning_trial_pair(metrics->learning, left->model_lane, control, control);
            continue;
        }
        if(!guided_at) continue;
        const OutcomeLabel *right = &batch->labels[guided_at - 1];
        if(left->model_lane != right->model_lane) continue;
        MvgpLearningTrialOutcome guided = right->model_trial;
        mvgp_learning_trial_pair(metrics->learning, left->model_lane, control, guided);
    }
}

static bool admit_calendar_item(Batch *batch, size_t index, EvaluationCache *entry, const CalendarWindow *calendar,
                                Metrics *metrics, size_t *jobs)
{
    OutcomeLabel *label=batch->labels ? &batch->labels[index] : NULL;
    if(entry->review_state == REVIEW_DONE) {
        if(label) label->validation="already_reviewed";
        return true;
    }
    const GpContract *c=batch->contract;
    const GpLocalMeasurements values=calendar_measurements(c,calendar,entry,batch->market->history.start);
    const GpLocalConstraints rules=gp_local_constraints(c,&values);
    const bool fresh = entry->review_state == REVIEW_NEW;
    const MvgpConditionVector conditions = model_local_conditions(c, &values);
    const bool structural_repair = fresh && label && label->model_reward_repair == REWARD_REPAIR_STRUCTURE;
    DirectionRepairResults *direction = fresh && label ?
        direction_result(metrics, label->direction, batch->items[index].genome.direction) : NULL;
    if(fresh && label && (label->model_reward_repair != REWARD_REPAIR_NONE || label->entry_class_crossed))
        prepare_condition_sample(batch, metrics, index, entry, label);
    if(label && label->lineage_proposal && entry->review_state==REVIEW_NEW) {
        char key[65];gp_sha256(&batch->items[index].genome,sizeof(GpGenome),key);
        json_object *vector=gp_local_rule_vector(c,&values);
        GpLineageEvent row={.engine=c->engine_id,.generation=c->generation,.context=c->evaluation_context_sha,
            .event="local_rule_vector",.strategy=key,.key_kind="gp_genome_sha256",.observation=vector};
        bool logged=vector && gp_lineage_write(&row,batch->labels[index].lineage_proposal);
        json_object_put(vector);
        if(!logged) return false;
    }
    if(rules.drawdown_known && !rules.drawdown_passed) {
        if(label) label->validation="development_drawdown";
        if(fresh) {
            if(label && label->model_reward_repair != REWARD_REPAIR_NONE) metrics->reward_repair_drawdown++;
            if(direction) direction->development_drawdown++;
            record_model_local(metrics, entry, label, false);
            record_model_conditions(metrics, entry->hash, label, &conditions);
        }
        entry->review_state = REVIEW_DONE;
        metrics->final_pruned_drawdown++;
        mgen_rule_count(MGEN_RULE_LOCAL_MAX_DRAWDOWN);
        return true;
    }
    if(!calendar_complete(entry,calendar) || rules.profit_known!=rules.profit_active ||
       rules.trades_known!=rules.trades_active || (rules.drawdown_active && !rules.drawdown_known)) {
        if(label) label->validation="development_incomplete";
        metrics->reward_structure_local_incomplete += structural_repair;
        if(fresh) record_model_conditions(metrics, entry->hash, label, &conditions);
        return true;
    }
    const unsigned profit_blocked=rules.profit_known & ~rules.profit_passed;
    const unsigned trades_blocked=rules.trades_known & ~rules.trades_passed;
    const int profit_miss=profit_blocked ? __builtin_ctz(profit_blocked) : c->historical_count;
    const int trade_miss=trades_blocked ? __builtin_ctz(trades_blocked) : c->historical_count;
    const bool passed = gp_local_constraints_pass(&rules);
    if(fresh) {
        if(direction) {
            direction->development_profit += profit_blocked != 0;
            direction->development_trades += !profit_blocked && trades_blocked;
        }
        if(label && label->model_reward_repair != REWARD_REPAIR_NONE) {
            if(profit_blocked) metrics->reward_repair_profit[profit_miss]++;
            else if(trades_blocked) metrics->reward_repair_trades[trade_miss]++;
        }
        record_model_local(metrics, entry, label, passed);
        record_model_conditions(metrics, entry->hash, label, &conditions);
    }
    if(passed) {
        if(fresh && label && entry_structure_repair_slot(label->model_reward_parent) &&
           !strcmp(label->ptl_operator.name, holdout_entry_timing_operation))
            metrics->entry_timing_local_passed[entry_class(&batch->items[index].genome)]++;
        if(metrics->refit) {
            if(label) label->validation="refit";
            FoldRefit *fit = metrics->refit;
            int order = fit->selected ? calendar_order(entry, &fit->best) : -1;
            if(order < 0 || (!order && gp_prefer(&batch->items[index], &fit->best.candidate) < 0)) {
                fit->best = *entry;
                fit->best.candidate = batch->items[index];
                fit->selected = true;
            }
            entry->review_state = REVIEW_DONE;
            return true;
        }
        size_t before=*jobs;
        if(!queue_final(batch, index, entry, metrics, jobs)) return false;
        if(structural_repair) {
            metrics->reward_structure_local_passed++;
            metrics->reward_structure_duplicate += *jobs == before;
        }
        if(*jobs>before) {
            if(label && label->approved_entry_arm != APPROVED_ENTRY_NONE)
                metrics->approved_entry_results[label->approved_entry_arm].final_enqueued++;
            prepare_condition_sample(batch, metrics, index, entry, label);
        }
        if(label) label->validation=*jobs>before ? "enqueued" : "duplicate";
        if(entry->review_state != REVIEW_DONE) entry->review_state = REVIEW_LOCAL_PASSED;
        if(fresh) mgen_rule_count_local_passed();
    } else {
        if(label) label->validation=profit_blocked ? "development_profit" : "development_trades";
        entry->review_state=REVIEW_DONE;
    }
    if(!fresh) return true;
    if(rules.drawdown_passed) mgen_rule_pass_drawdown();
    for(int y=0;y<profit_miss;y++)
        if(rules.profit_passed&(1u<<y)) mgen_rule_pass_year((unsigned)c->historical_years[y]);
    if(profit_blocked) {
        metrics->final_pruned_annual++;
        mgen_rule_count_year((unsigned)c->historical_years[profit_miss]);
        return true;
    }
    for(int y=0;y<trade_miss;y++)
        if(rules.trades_passed&(1u<<y)) mgen_rule_pass_trade_year((unsigned)c->historical_years[y]);
    if(trades_blocked) {
        metrics->final_pruned_trades++;
        mgen_rule_count_trade_year((unsigned)c->historical_years[trade_miss]);
    }
    return true;
}

static bool score_parents(Pool *pool, Batch *batch, const CalendarWindow *window, EvaluationCache *cache,
                          size_t count, OutcomeLabel *labels, Metrics *metrics, size_t *final_jobs, bool record_outcomes)
{
    static CalendarJob pending[GP_MAX_MEMBERS];
    memset(pending,0,count*sizeof(*pending));
    CalendarJobs jobs = {.batch = batch, .window = window, .pending=pending};
    size_t queued = 0;
    for(size_t i = 0; i < count; i++) {
        if(labels[i].sample) metrics->outcomes[labels[i].arm].sampled++;
        EvaluationCache *entry = score_entry(cache, &batch->items[i], NULL, false);
        if(entry && entry->calendar_detail.known &&
           (entry->calendar_state == CALENDAR_DRAWDOWN_EXCEEDED || calendar_complete(entry, window))) {
            const bool metered = skip_comparison(&labels[i]);
            const uint64_t started = metered ? construction_cpu_clock() : 0;
            if(record_outcomes && !labels[i].hh_calendar_import) {
                GpHintEvidence evidence;
                cached_calendar_evidence(batch,window,entry,&evidence);
                if(!record_calendar_evidence(batch->contract,&batch->items[i].genome,NULL,&evidence,"exact_reuse")) return false;
            }
            metrics->calendar_scores_reused++;
            if(labels[i].hh_calendar_import && !(labels[i].prefix && labels[i].prefix->measured))
                hh_search_gain(&metrics->hints,true,false);
            calendar_outcome(metrics, batch, window, entry, labels[i]);
            if(!admit_calendar_item(batch, i, entry, window, metrics, final_jobs)) return false;
            if(metered) add_skip_work(&labels[i], skip_elapsed(started));
        } else jobs.pending[queued++].index = i;
    }
    run_placed_batch(pool, measure_calendar, &jobs, queued, WORK_MARKET);
    for(size_t i = 0; i < queued; i++) {
        const CalendarJob *job = &jobs.pending[i];
        if(!job->measured) {
            if(!gp_stopping) {
                CalendarErrors *errors = &metrics->calendar_errors;
                metrics->calendar_score_errors++;
                errors->reason[job->error]++;
                if(job->ran_engine) {
                    errors->ran_engine = true;
                    errors->last_engine_status = job->engine_status;
                    if((unsigned int)job->engine_status <= LAB_EARLY_REJECTED)
                        errors->engine_status[job->engine_status]++;
                    else errors->other_engine_status++;
                }
            }
            continue;
        }
        const GpIndividual *item = &batch->items[job->index];
        OutcomeLabel *label = &labels[job->index];
        const bool metered = skip_comparison(label);
        const uint64_t started = metered ? construction_cpu_clock() : 0;
        EvaluationCache *entry = score_entry(cache, item, NULL, false);
        if(!entry) {
            entry = store_score(cache, item, (GpTrainingGates){0}, metrics);
            metrics->cache_arm[entry - cache] = labels[job->index].arm;
        }
        record_calendar_score(entry, job);
        count_calendar_observations(batch->contract, &job->hh);
        observe_hint_baseline(metrics,window,entry,false);
        if(record_outcomes && !record_calendar_evidence(batch->contract,&item->genome,job->strategy[0]?job->strategy:NULL,&job->hh,"exact_new")) return false;
        metrics->calendar_prefix_replays_saved += job->shared_prefix;
        metrics->calendar_scores_computed++;
        calendar_outcome(metrics, batch, window, entry, labels[job->index]);
        offer_development(metrics,batch->contract,&item->genome,job,NULL);
        if(!admit_calendar_item(batch, job->index, entry, window, metrics, final_jobs)) return false;
        if(metered) add_skip_work(label, skip_elapsed(started));
    }
    return true;
}

static int prefer_review(const void *left, const void *right)
{
    const ReviewChoice *a = left, *b = right;
    if(a->entry->has_floor != b->entry->has_floor) return a->entry->has_floor ? -1 : 1;
    if(a->margin != b->margin) return a->margin > b->margin ? -1 : 1;
    if(a->profit != b->profit) return a->profit > b->profit ? -1 : 1;
    return (a->index > b->index) - (a->index < b->index);
}

static int prefer_calendar(const void *left, const void *right)
{
    const ReviewChoice *a = left, *b = right;
    const int order = calendar_order(a->entry, b->entry);
    return order ? order : prefer_review(a, b);
}

static int prefer_activity(const void *left, const void *right)
{
    const ReviewChoice *a = left, *b = right;
    float first = a->entry->training.activity_coverage, second = b->entry->training.activity_coverage;
    if(first != second) return first > second ? -1 : 1;
    return prefer_review(a, b);
}

static size_t rank_training(Batch *batch, EvaluationCache *cache, size_t count, ReviewChoice *choices)
{
    const GpContract *contract = batch->contract;
    const double target_rate = target_profit_rate(contract);
    size_t eligible = 0;
    for(size_t i = 0; i < count; i++) {
        const GpIndividual *item = &batch->items[i];
        if(!item->scored) continue;
        EvaluationCache *entry = score_entry(cache, item, NULL, false);
        if(!entry || !entry->training.known) continue;
        const double margin = entry->has_floor ? training_margin(entry->minimum_profit_rate, &entry->training,
            item->drawdown, target_rate, development_drawdown_limit(contract)) : 0;
        choices[eligible++] = (ReviewChoice){i, item->profit, margin, entry};
    }
    qsort(choices, eligible, sizeof(*choices), prefer_review);
    return eligible;
}

static bool parent_eligible(const OutcomeLabel *label)
{
    if(label->redundant_execution_family) return false;
    return !label->blocked;
}

static size_t retain_parent_choices(const OutcomeLabel *labels, ReviewChoice *choices, size_t count)
{
    size_t kept = 0;
    for(size_t i = 0; i < count; i++) {
        if(parent_eligible(&labels[choices[i].index])) choices[kept++] = choices[i];
    }
    return kept;
}

static size_t keep_robust_families(const ReviewChoice *choices, size_t eligible, size_t survivors,
                                   size_t kept, size_t limit, const EvaluationCache **families, bool distinct_branches,
                                   bool *selected, Metrics *metrics)
{
    for(size_t i = 0; i < eligible && kept < limit; i++) {
        const EvaluationCache *entry = choices[i].entry;
        if(entry->calendar_state == CALENDAR_DRAWDOWN_EXCEEDED || !entry->has_floor) continue;
        const uint64_t family = entry->training.family;
        if(!family) continue;
        size_t j = 0;
        const unsigned int branch = gp_genome_branch(&entry->candidate.genome);
        while(j < kept && families[j]->training.family != family &&
              (!distinct_branches || gp_genome_branch(&families[j]->candidate.genome) != branch)) j++;
        if(j != kept) continue;
        families[kept++] = entry;
        selected[choices[i].index] = true;
        if(choices[i].index >= survivors) metrics->robust_promotions++;
    }
    return kept;
}

static void fill_pareto(const ReviewChoice *choices, size_t eligible, const GpIndividual *items,
                        size_t count, size_t robust, size_t survivors, EvaluationCache *cache,
                        const OutcomeLabel *labels, bool *selected)
{
    uint16_t tail[GP_POPULATION];
    size_t tail_count = 0, next = 0, kept = robust;
    const size_t protected = robust + (survivors - robust + 1) / 2;
    for(; next < count && kept < survivors; next++) {
        if(selected[next] || !parent_eligible(&labels[next])) continue;
        const EvaluationCache *entry = score_entry(cache, &items[next], NULL, false);
        if(entry && entry->calendar_state == CALENDAR_DRAWDOWN_EXCEEDED) continue;
        selected[next] = true;
        if(kept >= protected) tail[tail_count++] = (uint16_t)next;
        kept++;
    }
    for(size_t i = 0; i < count && kept < survivors; i++) {
        if(selected[i] || !parent_eligible(&labels[i])) continue;
        selected[i] = true;
        kept++;
    }
    bool alternative[GP_MAX_MEMBERS] = {0};
    bool has_alternative = false;
    for(size_t i = 0; i < eligible; i++) {
        size_t index = choices[i].index;
        const EvaluationCache *entry = choices[i].entry;
        if(!selected[index] && entry->calendar_state != CALENDAR_DRAWDOWN_EXCEEDED &&
           entry->training.activity_known && entry->has_floor) {
            alternative[index] = true;
            has_alternative = true;
        }
    }
    if(!has_alternative || !tail_count) return;

    uint8_t group[GP_MAX_MEMBERS];
    unsigned int population[GP_ENTRY_BRANCHES] = {0};
    for(size_t i = 0; i < count; i++) {
        group[i] = gp_genome_branch(&items[i].genome) / GP_EXIT_BRANCHES;
        population[group[i]] += selected[i];
    }
    const size_t cap = (survivors + 3) / 4;
    while(tail_count) {
        size_t original = tail[--tail_count];
        if(population[group[original]] <= cap) continue;
        while(next < count && (!alternative[next] || population[group[next]] >= cap)) next++;
        if(next == count) break;
        selected[original] = false;
        population[group[original]]--;
        selected[next] = true;
        population[group[next]]++;
        next++;
    }
}

static size_t keep_alternative_entry_parent(const ReviewChoice *active, size_t count, size_t survivors,
                                            const Batch *batch, const EvaluationCache **families,
                                            bool *selected, Metrics *metrics)
{
    const unsigned int covered = approved_entry_classes(&metrics->rewards);
    if(!covered || covered == (1u << GP_ENTRY_BRANCHES) - 1u) return 0;
    const ReviewChoice *best[GP_ENTRY_BRANCHES] = {0};
    double profit_headroom[GP_ENTRY_BRANCHES] = {0};
    for(size_t i = 0; i < count; i++) {
        const EvaluationCache *entry = active[i].entry;
        const unsigned int kind = entry_class(&entry->candidate.genome);
        if((covered & (1u << kind)) || !entry->training.family || !calendar_complete(entry, batch->calendar)) continue;
        const GpLocalMeasurements values = calendar_measurements(batch->contract, batch->calendar, entry,
                                                                  batch->market->history.start);
        const GpLocalConstraints rules = gp_local_constraints(batch->contract, &values);
        if(!gp_local_constraints_pass(&rules)) continue;
        double margin = INFINITY;
        for(int year = 0; year < batch->contract->historical_count; year++) {
            const int64_t target = batch->contract->historical_cents[year];
            if(target > 0) margin = fmin(margin, (double)values.cents[year] / target);
        }
        if(best[kind] && margin <= profit_headroom[kind]) continue;
        best[kind] = &active[i];
        profit_headroom[kind] = margin;
    }
    for(unsigned int offset = 0; offset < GP_ENTRY_BRANCHES; offset++) {
        const unsigned int kind = (metrics->search_generation + offset) % GP_ENTRY_BRANCHES;
        if(!best[kind]) continue;
        families[0] = best[kind]->entry;
        selected[best[kind]->index] = true;
        metrics->alternative_entry_parents_retained[kind]++;
        metrics->robust_promotions += best[kind]->index >= survivors;
        return 1;
    }
    return 0;
}

static void select_parents(ReviewChoice *choices, size_t eligible, size_t count, size_t survivors, const Batch *batch,
                           EvaluationCache *cache, const OutcomeLabel *labels, bool selected[GP_MAX_MEMBERS], Metrics *metrics)
{
    const EvaluationCache *families[GP_POPULATION / 4];
    size_t limit = survivors / 4;
    size_t training_limit = (limit + 1) / 2;
    ReviewChoice active[GP_MAX_MEMBERS];
    size_t active_count = 0;
    for(size_t i = 0; i < eligible; i++) {
        const EvaluationCache *entry = choices[i].entry;
        if(entry->calendar_state == CALENDAR_DRAWDOWN_OK && entry->has_floor)
            active[active_count++] = choices[i];
    }
    qsort(active, active_count, sizeof(*active), prefer_activity);
    metrics->robust_promotions = 0;
    const size_t active_limit = training_limit < ACTIVITY_PARENTS ? training_limit : ACTIVITY_PARENTS;
    size_t robust = 0;
    if(active_limit)
        robust = keep_alternative_entry_parent(active, active_count, survivors, batch, families, selected, metrics);
    robust = keep_robust_families(active, active_count, survivors, robust, active_limit,
                                  families, true, selected, metrics);
    robust = keep_robust_families(active, active_count, survivors, robust, active_limit,
                                  families, false, selected, metrics);
    qsort(choices, eligible, sizeof(*choices), prefer_calendar);
    robust = keep_robust_families(choices, eligible, survivors, robust, training_limit,
                                  families, true, selected, metrics);
    robust = keep_robust_families(choices, eligible, survivors, robust, training_limit,
                                  families, false, selected, metrics);
    robust = keep_robust_families(choices, eligible, survivors, robust, limit, families, false, selected, metrics);
    metrics->robust_families = robust;
    fill_pareto(choices, eligible, batch->items, count, robust, survivors, cache, labels, selected);
    metrics->calendar_parents_last = metrics->calendar_drawdown_rejected_last = 0;
    for(size_t i = 0; i < count; i++) {
        if(!selected[i]) continue;
        const EvaluationCache *entry = score_entry(cache, &batch->items[i], NULL, false);
        if(!entry || entry->calendar_state == CALENDAR_UNKNOWN) continue;
        if(entry->calendar_state == CALENDAR_DRAWDOWN_EXCEEDED) metrics->calendar_drawdown_rejected_last++;
        else if(metrics->calendar_parents_last == metrics->calendar_drawdown_rejected_last ||
                entry->worst_calendar_cents > metrics->best_parent_worst_year_cents)
            metrics->best_parent_worst_year_cents = entry->worst_calendar_cents;
        metrics->calendar_parents_last++;
    }
}

static bool scoped_path(char path[PATH_MAX], const char *root, const char *leaf)
{
    int length = snprintf(path, PATH_MAX, "%s/%s", root, leaf);
    return length > 0 && length < PATH_MAX;
}

static bool identity_for(char digest[65], const GpContract *contract, bool explicit_seed, uint64_t seed,GpStudyGenerator generator)
{
    char epoch[384];
    int size = snprintf(epoch, sizeof(epoch), "mvgp-search-cache/1/%s/%s/%s", contract->generation,
        contract->evaluation_context_sha, worker_instance);
    if(size <= 0 || (size_t)size >= sizeof(epoch)) return false;
    if(explicit_seed) {
        int suffix = snprintf(epoch + size, sizeof(epoch) - (size_t)size, "/seed/%" PRIu64, seed);
        if(suffix < 0 || (size_t)suffix >= sizeof(epoch) - (size_t)size) return false;
        size += suffix;
    }
    if(generator!=GP_GENERATOR_ADAPTIVE) {
        int suffix=snprintf(epoch+size,sizeof(epoch)-(size_t)size,"/%s",gp_generator_name(generator));
        if(suffix<0 || (size_t)suffix>=sizeof(epoch)-(size_t)size) return false;
        size+=suffix;
    }
    gp_sha256(epoch, (size_t)size, digest);
    return true;
}

static bool valid_stored_operator(const PtlOperator *operation, uint32_t origin)
{
    if(!operation->name[0]) return true;
    return origin != MVGP_PTL_ORIGIN_UNKNOWN && memchr(operation->name, 0, sizeof(operation->name)) &&
        operation->name[0] >= 'a' && operation->name[0] <= 'z' &&
        operation->name[strspn(operation->name, "abcdefghijklmnopqrstuvwxyz0123456789_-")] == 0;
}

static bool load_state(const char *path, const char *identity, uint64_t initial_seed, Evolution *state)
{
    FILE *source=mgen_cache_fopen(path);
    if(!source && errno == ENOENT) {
        *state = (Evolution){ .random = { .state = initial_seed } };
        return true;
    }
    if(!source) return false;
    Checkpoint checkpoint = {0};
    const bool header_read = fread(&checkpoint, offsetof(Checkpoint, state), 1, source) == 1;
    const bool legacy = memcmp(checkpoint.magic, "MGEN2C01", 8) == 0;
    const bool previous = memcmp(checkpoint.magic, "MGEN2C02", 8) == 0;
    bool current = memcmp(checkpoint.magic, "MGEN2C03", 8) == 0;
    size_t state_size = sizeof(Evolution);
    _Static_assert(offsetof(Evolution, parent_ptl_origins) % _Alignof(Evolution) == 0,
                   "mvGP checkpoint v4 size must include its original padding");
    _Static_assert(offsetof(Evolution, parent_ptl_operators) % _Alignof(Evolution) == 0,
                   "mvGP checkpoint v5 size must include its original padding");
    if(current) state_size = offsetof(Evolution, parent_execution_families);
    else if((current = memcmp(checkpoint.magic, "MGEN2C04", 8) == 0))
        state_size = offsetof(Evolution, parent_ptl_origins);
    else if((current = memcmp(checkpoint.magic, "MGEN2C05", 8) == 0))
        state_size = offsetof(Evolution, parent_ptl_operators);
    else current = memcmp(checkpoint.magic, "MGEN2C06", 8) == 0;
    if(legacy) state_size = offsetof(Evolution, search_generation);
    else if(previous) state_size = offsetof(Evolution, proposal_feedback);
    bool complete = header_read &&
        (legacy || previous || current) &&
        fread(&checkpoint.state, state_size, 1, source) == 1 && fgetc(source) == EOF && !ferror(source);
    if(fclose(source)) complete=false;
    char digest[65];
    if(!complete || memcmp(checkpoint.identity, identity, sizeof(checkpoint.identity)) != 0 ||
        checkpoint.state.count == 0 || checkpoint.state.count > GP_POPULATION)
        return false;
    gp_sha256(&checkpoint.state, state_size, digest);
    if(memcmp(digest, checkpoint.content_sha, sizeof(digest)) != 0) return false;
    if(state_size >= offsetof(Evolution, parent_ptl_origins)) {
        const char empty_family[65] = {0};
        for(size_t i = 0; i < GP_POPULATION; i++) {
            const char *family = checkpoint.state.parent_execution_families[i];
            const uint8_t origin = checkpoint.state.parent_ptl_origins[i];
            if(origin > MVGP_PTL_ORIGIN_BOTH || (origin && i >= checkpoint.state.count) ||
               !valid_stored_operator(&checkpoint.state.parent_ptl_operators[i], origin)) return false;
            if(!memcmp(family, empty_family, sizeof(empty_family))) continue;
            if(i >= checkpoint.state.count || family[64] || strspn(family, "0123456789abcdef") != 64)
                return false;
        }
    }
    *state = checkpoint.state;
    return true;
}

static bool save_state(const char *path, const char *identity, const Evolution *state)
{
    Checkpoint checkpoint = { .magic = "MGEN2C06", .state = *state };
    memcpy(checkpoint.identity, identity, sizeof(checkpoint.identity));
    gp_sha256(&checkpoint.state, sizeof(checkpoint.state), checkpoint.content_sha);
    return gp_write_cache_atomic(path, &checkpoint, sizeof(checkpoint));
}

static void score_snapshot_digest(const ScoreSnapshot *snapshot, size_t size, char digest[65])
{
    const size_t start = offsetof(ScoreSnapshot, identity);
    gp_sha256((const unsigned char *)snapshot + start, size - start, digest);
}

static int load_score_snapshot(const char *path, const char *identity, uint64_t iteration,
                               ScoreSnapshot *snapshot, Metrics *metrics)
{
    FILE *source=mgen_cache_fopen(path);
    if(!source) return errno;
    const size_t header = offsetof(ScoreSnapshot, entries);
    int error = 0;
    if(fread(snapshot, header, 1, source) != 1) error = EBADMSG;
    else if(memcmp(snapshot->magic, "M2SCOREC", sizeof(snapshot->magic)) ||
            memcmp(snapshot->identity, identity, sizeof(snapshot->identity))) error = ESTALE;
    else if(snapshot->iteration > iteration || fread(snapshot->entries, sizeof(snapshot->entries), 1, source) != 1 ||
            fgetc(source) != EOF) error = EBADMSG;
    if(ferror(source)) error = EIO;
    if(fclose(source) && !error) error = errno;
    if(!error) {
        char digest[65];
        score_snapshot_digest(snapshot, sizeof(*snapshot), digest);
        if(memcmp(digest, snapshot->checksum, sizeof(digest))) error = EBADMSG;
    }
    if(error) {
        memset(snapshot, 0, sizeof(*snapshot));
        return error;
    }
    for(size_t i = 0; i < CACHE_SLOTS; i++) {
        snapshot->entries[i].calendar_detail.entry_signature = 0;
        uint64_t used = snapshot->entries[i].last_used;
        if(used) metrics->used++;
        if(used > metrics->clock) metrics->clock = used;
    }
    metrics->restored = metrics->used;
    return 0;
}

static bool save_score_snapshot(const char *path, const char *identity, uint64_t iteration, ScoreSnapshot *snapshot)
{
    memcpy(snapshot->magic, "M2SCOREC", sizeof(snapshot->magic));
    memcpy(snapshot->identity, identity, sizeof(snapshot->identity));
    snapshot->iteration = iteration;
    score_snapshot_digest(snapshot, sizeof(*snapshot), snapshot->checksum);
    bool saved = gp_write_cache_atomic(path, snapshot, sizeof(*snapshot));
    if(!saved) fprintf(stderr, "mGen 2 could not save the evaluation cache\n");
    return saved;
}

static bool legacy_cache_identity(const char *path, const GpContract *contract, GpStudyGenerator generator,
                                  char identity[65])
{
    json_object *packet = json_object_from_file(path);
    json_object *epoch = json_object_object_get(packet, "epoch");
    json_object *seed = json_object_object_get(packet, "search_seed_explicit");
    const char *value = json_object_get_string(epoch);
    const bool compatible = json_object_is_type(epoch, json_type_string) && json_object_get_string_len(epoch) > 64 &&
        strspn(value, "0123456789abcdef") == 64 && value[64] == '/' &&
        gp_json_text_equals(json_object_object_get(packet, "generator"), "mvgp") &&
        gp_json_text_equals(json_object_object_get(packet, "generation"), contract->generation) &&
        gp_json_text_equals(json_object_object_get(packet, "manifest_digest"), contract->experiment_manifest_sha) &&
        gp_json_text_equals(json_object_object_get(packet, "rules_sha256"), contract->rules_sha256) &&
        gp_json_text_equals(json_object_object_get(packet, "worker_instance"), worker_instance) &&
        gp_json_text_equals(json_object_object_get(packet, "study_generator"), gp_generator_name(generator)) &&
        json_object_is_type(seed, json_type_boolean) && !json_object_get_boolean(seed);
    if(compatible) {
        memcpy(identity, value, 64);
        identity[64] = '\0';
    }
    json_object_put(packet);
    return compatible;
}

static bool resolve_cache_identity(const char *directory, const char *metrics_path,
                                   const GpContract *contract, GpStudyGenerator generator, char identity[65])
{
    char name[80], scope[PATH_MAX], checkpoint[PATH_MAX], prior[65];
    snprintf(name, sizeof(name), "%s.scope", identity);
    if(!scoped_path(scope, directory, name)) return false;
    FILE *source = mgen_cache_fopen(scope);
    if(source) {
        const bool read = fread(prior, sizeof(prior), 1, source) == 1 && fgetc(source) == EOF && !ferror(source);
        const int closed = fclose(source);
        if(!read || closed || prior[64] || strspn(prior, "0123456789abcdef") != 64) return false;
        memcpy(identity, prior, sizeof(prior));
        return true;
    }
    if(errno != ENOENT) return false;
    snprintf(name, sizeof(name), "%s.state", identity);
    if(!scoped_path(checkpoint, directory, name)) return false;
    struct stat info;
    if(lstat(checkpoint, &info) == 0) return true;
    if(errno != ENOENT) return false;
    if(!legacy_cache_identity(metrics_path, contract, generator, prior) || !strcmp(prior, identity)) return true;
    snprintf(name, sizeof(name), "%s.state", prior);
    if(!scoped_path(checkpoint, directory, name)) return false;
    Evolution state;
    if(!load_state(checkpoint, prior, 0, &state) || !state.count) return true;
    if(!gp_write_atomic(scope, prior, sizeof(prior))) return false;
    memcpy(identity, prior, sizeof(prior));
    return true;
}

static pthread_mutex_t report_files = PTHREAD_MUTEX_INITIALIZER;

static json_object *publication_reference(json_object *report)
{
    if(!json_object_is_type(report, json_type_object)) return NULL;
    json_object *kind = json_object_object_get(report, "kind");
    if(json_object_is_type(kind, json_type_string) &&
       !strcmp(json_object_get_string(kind), "mvgp-publication/1")) return json_object_get(report);
    json_object *work = json_object_object_get(report, "work");
    json_object *generation = json_object_object_get(report, "generation");
    json_object *attempt = json_object_object_get(work, "attempt_id");
    json_object *id = json_object_object_get(work, "work_id");
    if(!json_object_is_type(generation, json_type_string) || !json_object_is_type(attempt, json_type_string) ||
       !json_object_is_type(id, json_type_string)) return NULL;
    json_object *reference = json_object_new_object();
    if(reference) {
        json_object_object_add(reference, "kind", json_object_new_string("mvgp-publication/1"));
        json_object_object_add(reference, "generation", json_object_get(generation));
        json_object_object_add(reference, "attempt_id", json_object_get(attempt));
        json_object_object_add(reference, "work_id", json_object_get(id));
    }
    return reference;
}

static bool queue_report(const char *outbox, const GpGenome *genome, json_object *report)
{
    char hash[65], name[70], path[PATH_MAX];
    gp_sha256(genome, sizeof(*genome), hash);
    snprintf(name, sizeof(name), "%s.json", hash);
    if(!scoped_path(path, outbox, name)) return false;
    json_object *document = publication_reference(report);
    const char *data = document ? json_object_to_json_string_ext(document, JSON_C_TO_STRING_PLAIN) : NULL;
    pthread_mutex_lock(&report_files);
    const bool saved = data && gp_write_atomic(path, data, strlen(data));
    pthread_mutex_unlock(&report_files);
    json_object_put(document);
    return saved;
}

static bool report_name(const char *name)
{
    return strlen(name) == 69 && strcmp(name + 64, ".json") == 0 && strspn(name, "0123456789abcdef") == 64;
}

static size_t outbox_count(const char *outbox)
{
    DIR *directory = opendir(outbox);
    if(!directory) return 0;
    size_t count = 0;
    struct dirent *entry;
    while((entry = readdir(directory))) count += report_name(entry->d_name);
    closedir(directory);
    return count;
}

static bool retire_report(const char *file, const char *name, const struct stat *opened, bool accepted)
{
    bool retired = true;
    struct stat current;
    pthread_mutex_lock(&report_files);
    if(lstat(file, &current) == 0 && opened->st_dev == current.st_dev && opened->st_ino == current.st_ino) {
        if(accepted) retired = unlink(file) == 0;
        else {
            char rejected[PATH_MAX];
            const int length = snprintf(rejected, sizeof(rejected), "%s.rejected", file);
            fprintf(stderr, "%s report rejected by archive: %s\n", engine_name, name);
            retired = length >= 0 && (size_t)length < sizeof(rejected) && rename(file, rejected) == 0;
        }
    }
    pthread_mutex_unlock(&report_files);
    return retired;
}

static void deliver_reports(const MgenWorkerRpc *client, const char *outbox, const atomic_bool *closing)
{
    DIR *directory = opendir(outbox);
    if(!directory) return;
    struct dirent *entry;
    size_t sent = 0;
    while(!gp_stopping && (!closing || !atomic_load(closing)) && sent < MAX_RETRY && (entry = readdir(directory))) {
        char file[PATH_MAX];
        if(!report_name(entry->d_name) || !scoped_path(file, outbox, entry->d_name)) continue;
        const int fd = open(file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if(fd < 0) continue;
        struct stat opened;
        json_object *report = fstat(fd, &opened) == 0 && S_ISREG(opened.st_mode) ? json_object_from_fd(fd) : NULL;
        json_object *reference = publication_reference(report);
        json_object_put(report);
        report = reference;
        const char *data = report ? json_object_to_json_string_ext(report, JSON_C_TO_STRING_PLAIN) : NULL;
        if(!data) {
            json_object_put(report);
            close(fd);
            continue;
        }
        long status = 0;
        const bool accepted = mgen_worker_rpc_accepted(client, MGEN_RPC_OP_PUBLICATION, data, strlen(data), &status);
        json_object_put(report);
        sent++;
        const bool complete = accepted || status == 422;
        const bool retired = complete && retire_report(file, entry->d_name, &opened, accepted);
        close(fd);
        if(!complete && !gp_stopping)
            fprintf(stderr, "%s archive submission will retry (HTTP %ld)\n", engine_name, status);
        if(!retired) break;
    }
    closedir(directory);
}


static json_object *hint_snapshot(Metrics *metrics)
{
    return hh_stats(&metrics->hints, metrics->hint_pairs, metrics->guided_eligible,
                    metrics->hint_pairs, metrics->local_eligible);
}

static json_object *status_packet(const GpContract *contract, const Evolution *state,
                                  size_t threads, const char *outbox, Metrics *metrics)
{
    char utc[32];
    if(!gp_format_time(time(NULL), false, utc)) return NULL;
    strcat(utc, "Z");
    json_object *packet = json_object_new_object();
    if(!packet) return NULL;
    json_object_object_add(packet, "generation", json_object_new_string(contract->generation));
    json_object_object_add(packet, "worker_instance", json_object_new_string(worker_instance));
    json_object_object_add(packet, "cpu_slots", json_object_new_uint64(metrics->cpu.limit));
    json_object_object_add(packet, "ram_headroom_bytes", json_object_new_uint64(lab_cache_resource_headroom()));
    const MvgpGpuStatus gpu = mvgp_gpu_status();
    json_object_object_add(packet, "gpu_slots", json_object_new_int(gpu.slots));
    json_object_object_add(packet, "gpu_series", json_object_new_uint64(gpu.series));
    mvgp_learning_confidence(metrics->learning, packet);
    json_object_object_add(packet, "coordinator_wait_ms", json_object_new_int(0));
    json_object_object_add(packet, "hh_large_families", json_object_new_uint64(metrics->hh_large_families));
    json_object_object_add(packet, "hh_family_representatives", json_object_new_uint64(metrics->hh_family_representatives));
    json_object_object_add(packet, "iteration", json_object_new_uint64(state->iteration));
    json_object_object_add(packet, "evaluated", json_object_new_uint64(gp_discovery_total(metrics->discovery)));
    json_object_object_add(packet, "qualified", json_object_new_uint64(state->qualified));
    json_object_object_add(packet, "queued", json_object_new_uint64(outbox_count(outbox)));
    json_object_object_add(packet, "threads", json_object_new_uint64(threads));
    json_object_object_add(packet, "captured_at", json_object_new_string(utc));
    json_object_object_add(packet, "hints_hub", hint_snapshot(metrics));
    return packet;
}

typedef struct {
    const MgenWorkerRpc *client;
    const char *outbox;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    atomic_bool closing;
    char *status;
} MvgpReporter;

static void *reporter_loop(void *context)
{
    MvgpReporter *reporter = context;
    while(!gp_stopping && !atomic_load(&reporter->closing)) {
        pthread_mutex_lock(&reporter->lock);
        char *status = reporter->status;
        reporter->status = NULL;
        pthread_mutex_unlock(&reporter->lock);
        if(status) {
            if(!atomic_load(&reporter->closing))
                mgen_worker_rpc_post(reporter->client, MGEN_RPC_OP_STATUS, status, strlen(status));
            free(status);
        }
        deliver_reports(reporter->client, reporter->outbox, &reporter->closing);

        pthread_mutex_lock(&reporter->lock);
        if(!reporter->status && !gp_stopping && !atomic_load(&reporter->closing)) {
            struct timespec until;
            if(clock_gettime(CLOCK_REALTIME, &until) == 0) {
                until.tv_sec += 2;
                pthread_cond_timedwait(&reporter->wake, &reporter->lock, &until);
            }
        }
        pthread_mutex_unlock(&reporter->lock);
    }
    return NULL;
}

static MvgpReporter *mvgp_reporter_open(const MgenWorkerRpc *client, const char *outbox)
{
    MvgpReporter *reporter = calloc(1, sizeof(*reporter));
    if(!reporter) return NULL;
    reporter->client = client;
    reporter->outbox = outbox;
    atomic_init(&reporter->closing, false);
    if(pthread_mutex_init(&reporter->lock, NULL) == 0) {
        if(pthread_cond_init(&reporter->wake, NULL) == 0) {
            if(pthread_create(&reporter->thread, NULL, reporter_loop, reporter) == 0) return reporter;
            pthread_cond_destroy(&reporter->wake);
        }
        pthread_mutex_destroy(&reporter->lock);
    }
    free(reporter);
    return NULL;
}

static void mvgp_reporter_close(MvgpReporter *reporter)
{
    if(!reporter) return;
    atomic_store(&reporter->closing, true);
    pthread_mutex_lock(&reporter->lock);
    pthread_cond_signal(&reporter->wake);
    pthread_mutex_unlock(&reporter->lock);
    pthread_join(reporter->thread, NULL);
    free(reporter->status);
    pthread_cond_destroy(&reporter->wake);
    pthread_mutex_destroy(&reporter->lock);
    free(reporter);
}

static void mvgp_reporter_status(MvgpReporter *reporter, json_object *packet)
{
    const char *json = packet ? json_object_to_json_string_ext(packet, JSON_C_TO_STRING_PLAIN) : NULL;
    char *status = json && reporter ? strdup(json) : NULL;
    json_object_put(packet);
    if(!status) return;
    pthread_mutex_lock(&reporter->lock);
    free(reporter->status);
    reporter->status = status;
    pthread_cond_signal(&reporter->wake);
    pthread_mutex_unlock(&reporter->lock);
}

static uint64_t monotonic_ns(void)
{
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static double search_cpu_seconds(void)
{
    struct timespec used;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &used);
    return (double)used.tv_sec + used.tv_nsec / 1e9;
}

static json_object *cache_operation(const char *state, GpSeriesSnapshot series, int score_error,
                                    uint64_t scores, uint64_t started)
{
    json_object *op = json_object_new_object();
    if(!op) return NULL;
    char error[256];
    if(!state) {
        if(!series.error && !score_error)
            state = series.read_entries > series.entries || series.read_bytes > series.bytes ? "partial" : "complete";
        else if(series.error == ENOENT && score_error == ENOENT) state = "missing";
        else if(series.error == ESTALE && score_error == ESTALE) state = "incompatible";
        else state = "error";
        if(strcmp(state, "error") == 0) {
            snprintf(error, sizeof(error), "series: %s, scores: %s",
                     series.error ? strerror(series.error) : "ok", score_error ? strerror(score_error) : "ok");
            json_object_object_add(op, "error", json_object_new_string(error));
        }
    }
    json_object_object_add(op, "state", json_object_new_string(state));
    json_object_object_add(op, "series", json_object_new_uint64(series.entries));
    json_object_object_add(op, "bytes", json_object_new_uint64(series.bytes));
    if(series.read_entries) {
        json_object_object_add(op, "read_series", json_object_new_uint64(series.read_entries));
        json_object_object_add(op, "read_bytes", json_object_new_uint64(series.read_bytes));
    }
    json_object_object_add(op, "scores", json_object_new_uint64(scores));
    json_object_object_add(op, "duration_ms", json_object_new_double(started ? (monotonic_ns() - started) / 1e6 : 0));
    return op;
}

static json_object *previous_save(const char *path, const char *identity)
{
    json_object *packet = json_object_from_file(path), *epoch, *persistence, *prior, *state, *save = NULL;
    if(packet && json_object_object_get_ex(packet, "epoch", &epoch) && json_object_is_type(epoch, json_type_string) &&
       json_object_get_string_len(epoch) > 64 && strncmp(json_object_get_string(epoch), identity, 64) == 0 &&
       json_object_get_string(epoch)[64] == '/' && json_object_object_get_ex(packet, "persistence", &persistence) &&
       json_object_object_get_ex(persistence, "save", &prior) && json_object_object_get_ex(prior, "state", &state) &&
       json_object_is_type(state, json_type_string)) {
        if(strcmp(json_object_get_string(state), "in_progress") == 0) {
            save = cache_operation("error", (GpSeriesSnapshot){0}, 0, 0, 0);
            json_object_object_add(save, "error", json_object_new_string("Previous save did not report completion"));
        } else save = json_object_get(prior);
    }
    json_object_put(packet);
    return save ? save : cache_operation("missing", (GpSeriesSnapshot){0}, 0, 0, 0);
}

static bool fatal_cache_read(int error)
{
    return error && error != ENOENT && error != ESTALE && error != EBADMSG;
}

static GpSeriesSnapshot restore_host_indicators(const char *path, const GpMarket *market)
{
    struct stat saved;
    if(host_indicator_limit && !gp_stopping && lstat(path, &saved) == 0 && S_ISREG(saved.st_mode) &&
       (uintmax_t)saved.st_size > host_indicator_limit) {
        if(unlink(path) && errno != ENOENT) return (GpSeriesSnapshot){.error = errno};
        fprintf(stderr, "mvGP discarded the oversized indicator cache (%" PRIuMAX " bytes, limit %zu)\n",
                (uintmax_t)saved.st_size, host_indicator_limit);
        return (GpSeriesSnapshot){.error = ENOENT};
    }
    return gp_restore_indicator_series(path, market, &gp_stopping, NULL, NULL);
}


static json_object *series_metrics(LabSeriesCacheStats stats)
{
    json_object *series = json_object_new_object();
    if(series) {
        json_object_object_add(series, "hits", json_object_new_uint64(stats.hits));
        json_object_object_add(series, "slice_hits", json_object_new_uint64(stats.slice_hits));
        json_object_object_add(series, "builds", json_object_new_uint64(stats.builds));
        json_object_object_add(series, "bytes", json_object_new_uint64(stats.bytes));
        json_object_object_add(series, "waits", json_object_new_uint64(stats.waits));
        json_object_object_add(series, "evictions", json_object_new_uint64(stats.evictions));
        json_object_object_add(series, "restored", json_object_new_uint64(stats.restored));
    }
    return series;
}

static json_object *annual_pairing_metrics(const Metrics *metrics)
{
    json_object *pairing = json_object_new_object(), *closest = NULL;
    json_object_object_add(pairing, "compared", json_object_new_uint64(metrics->annual_pair_compared));
    json_object_object_add(pairing, "children", json_object_new_uint64(metrics->annual_pair_children));
    json_object_object_add(pairing, "profiled", json_object_new_uint64(metrics->annual_pair_profiled));
    json_object_object_add(pairing, "annual_profit", json_object_new_uint64(metrics->annual_pair_passed));
    if(metrics->has_closest) {
        closest = json_object_new_object();
        json_object *years = json_object_new_array(), *net = json_object_new_array(), *targets = json_object_new_array();
        for(unsigned int i = 0; i < metrics->calendar_years; i++) {
            json_object_array_add(years, json_object_new_int(metrics->calendar_first_year + (int)i));
            json_object_array_add(net, json_object_new_int64(metrics->closest_targets[i] + metrics->closest.margin_cents[i]));
            json_object_array_add(targets, json_object_new_int64(metrics->closest_targets[i]));
        }
        json_object_object_add(closest, "genome_sha256", json_object_new_string(metrics->closest_digest));
        json_object_object_add(closest, "years", years);
        json_object_object_add(closest, "net_cents", net);
        json_object_object_add(closest, "target_cents", targets);
    }
    json_object_object_add(pairing, "closest", closest);
    return pairing;
}

static json_object *proposal_outcomes(const Metrics *metrics)
{
    json_object *outcomes = json_object_new_object();
    uint64_t elapsed = metrics->outcome_start ? (monotonic_ns() - metrics->outcome_start) / UINT64_C(1000000000) : 0;
    json_object_object_add(outcomes, "elapsed_seconds", json_object_new_uint64(elapsed));
    json_object_object_add(outcomes, "worker_cpu_seconds", json_object_new_double(metrics->outcome_start ?
        search_cpu_seconds() - metrics->cpu_start : 0));
    json_object_object_add(outcomes, "first_accepted_seconds", metrics->first_accepted_ns ?
        json_object_new_uint64((metrics->first_accepted_ns - metrics->outcome_start) / UINT64_C(1000000000)) : NULL);
    json_object_object_add(outcomes, "pairs_compared", json_object_new_uint64(metrics->construction_compared));
    json_object_object_add(outcomes, "exit_winners", json_object_new_uint64(metrics->construction_promoted));
    json_object_object_add(outcomes, "repairs_improved", json_object_new_uint64(metrics->repair_promoted));
    for(unsigned int arm = ARM_GUIDED; arm <= ARM_EXPLORE; arm++) {
        const ProposalOutcome *o = &metrics->outcomes[arm];
        json_object *row = json_object_new_object();
        json_object_object_add(row, "fresh_evaluated", json_object_new_uint64(o->evaluated));
        const ProposalIdentities *sample = &metrics->identities[arm - ARM_GUIDED];
        json_object_object_add(row, "sample_evaluated", json_object_new_uint64(sample->draws));
        json_object_object_add(row, "sample_distinct", json_object_new_uint64(sample->distinct));
        json_object_object_add(row, "cohort_annual", json_object_new_uint64(sample->annual));
        json_object_object_add(row, "cohort_reviewed", json_object_new_uint64(sample->reviewed));
        json_object_object_add(row, "cohort_passed", json_object_new_uint64(sample->passed));
        json_object_object_add(row, "matched", json_object_new_uint64(o->sampled));
        json_object_object_add(row, "full_calendar", json_object_new_uint64(o->full_calendar));
        json_object_object_add(row, "annual_profit", json_object_new_uint64(o->annual_profit));
        json_object_object_add(row, "annual_profit_and_activity", json_object_new_uint64(o->annual_activity));
        json_object_object_add(row, "final_reviewed", json_object_new_uint64(o->final_reviewed));
        json_object_object_add(row, "final_passed", json_object_new_uint64(o->final_passed));
        json_object_object_add(outcomes, arm == ARM_GUIDED ? "guided" : "exploration", row);
    }
    return outcomes;
}

static json_object *calendar_error_metrics(const CalendarErrors *errors)
{
    static const char *const reasons[CALENDAR_ERROR_COUNT] = {
        [CALENDAR_ERROR_NONE] = "unclassified",
        [CALENDAR_ERROR_PLAN] = "plan",
        [CALENDAR_ERROR_PLAN_RISK] = "plan_risk",
        [CALENDAR_ERROR_SIMULATION] = "simulation",
        [CALENDAR_ERROR_EQUITY] = "accounting_equity",
        [CALENDAR_ERROR_DRAWDOWN] = "accounting_drawdown",
        [CALENDAR_ERROR_TRADE_WINDOW] = "trade_outside_calendar",
        [CALENDAR_ERROR_TRADE_AMOUNT] = "trade_invalid_amount",
        [CALENDAR_ERROR_TRADE_OVERFLOW] = "trade_money_overflow",
        [CALENDAR_ERROR_MARGIN_OVERFLOW] = "annual_margin_overflow",
        [CALENDAR_ERROR_UNFINISHED] = "missing_finish_callback",
    };
    json_object *report = json_object_new_object();
    json_object *counts = json_object_new_object();
    json_object *statuses = json_object_new_object();
    if(!report || !counts || !statuses) {
        json_object_put(report);
        json_object_put(counts);
        json_object_put(statuses);
        return NULL;
    }
    for(size_t i = 0; i < CALENDAR_ERROR_COUNT; i++) {
        if(errors->reason[i]) json_object_object_add(counts, reasons[i], json_object_new_uint64(errors->reason[i]));
    }
    for(unsigned int i = 0; i <= LAB_EARLY_REJECTED; i++) {
        if(!errors->engine_status[i]) continue;
        char code[16];
        snprintf(code, sizeof(code), "%u", i);
        json_object_object_add(statuses, code, json_object_new_uint64(errors->engine_status[i]));
    }
    if(errors->other_engine_status)
        json_object_object_add(statuses, "other", json_object_new_uint64(errors->other_engine_status));
    json_object_object_add(report, "reasons", counts);
    json_object_object_add(report, "engine_return_codes", statuses);
    if(errors->ran_engine)
        json_object_object_add(report, "last_engine_return_code", json_object_new_int(errors->last_engine_status));
    return report;
}

static json_object *entry_class_results(const EntryClassResults *results)
{
    json_object *row = json_object_new_object();
    if(!row) return NULL;
    json_object_object_add(row, "proposed", json_object_new_uint64(results->proposed));
    json_object_object_add(row, "local_evaluated", json_object_new_uint64(results->local_evaluated));
    json_object_object_add(row, "local_passed", json_object_new_uint64(results->local_passed));
    json_object_object_add(row, "ptl_queued", json_object_new_uint64(results->ptl_queued));
    json_object_object_add(row, "holdout_profit", json_object_new_uint64(results->holdout_profit));
    json_object_object_add(row, "holdout_trades", json_object_new_uint64(results->holdout_trades));
    json_object_object_add(row, "holdout_drawdown", json_object_new_uint64(results->holdout_drawdown));
    json_object_object_add(row, "holdout_profit_samples", json_object_new_uint64(results->holdout_profit_samples));
    if(results->holdout_profit_samples)
        json_object_object_add(row, "best_holdout_rejected_profit_cents",
                               json_object_new_int64(results->best_holdout_rejected_profit_cents));
    json_object *gates = json_object_new_object();
    if(gates) {
        for(unsigned int gate = 0; gate < GP_GATE_COUNT; gate++)
            json_object_object_add(gates, gp_gate_name((GpValidationGate)gate),
                                   json_object_new_uint64(results->final[gate]));
        json_object_object_add(row, "final", gates);
    }
    return row;
}

static void add_holdout_repair_counts(json_object *row, const HoldoutRepairResults *results)
{
    json_object_object_add(row, "reviewed", json_object_new_uint64(results->reviewed));
    json_object_object_add(row, "passed_holdout", json_object_new_uint64(results->passed_holdout));
    json_object_object_add(row, "reached_blocks", json_object_new_uint64(results->reached_blocks));
    json_object_object_add(row, "approved", json_object_new_uint64(results->approved));
}

static json_object *direction_metrics(const DirectionRepairResults sides[2])
{
    json_object *directions = json_object_new_object();
    if(!directions) return NULL;
    const char *names[] = {"long", "short"};
    for(size_t side = 0; side < sizeof(names) / sizeof(*names); side++) {
        const DirectionRepairResults *result = &sides[side];
        json_object *row = json_object_new_object();
        if(!row) continue;
        json_object_object_add(row, "proposed", json_object_new_uint64(result->proposed));
        json_object_object_add(row, "local_evaluated", json_object_new_uint64(result->local_evaluated));
        json_object_object_add(row, "local_passed", json_object_new_uint64(result->local_passed));
        json_object_object_add(row, "development_drawdown", json_object_new_uint64(result->development_drawdown));
        json_object_object_add(row, "development_profit", json_object_new_uint64(result->development_profit));
        json_object_object_add(row, "development_trades", json_object_new_uint64(result->development_trades));
        json_object_object_add(row, "ptl_queued", json_object_new_uint64(result->ptl_queued));
        add_holdout_repair_counts(row, &result->final);
        json_object_object_add(directions, names[side], row);
    }
    return directions;
}

static json_object *entry_class_metrics(const Metrics *metrics)
{
    static const char *const names[GP_ENTRY_BRANCHES] = {
        "formula_threshold", "formula_level", "formula_cross", "ema", "rsi", "channel"
    };
    json_object *classes = json_object_new_object();
    if(!classes) return NULL;
    for(unsigned int kind = 0; kind < GP_ENTRY_BRANCHES; kind++) {
        json_object *row = json_object_new_object();
        if(!row) continue;
        json_object_object_add(row, "measured_donors", json_object_new_int((int)metrics->entry_class_donor_count[kind]));
        json_object_object_add(row, "alternative_parents_retained",
                               json_object_new_uint64(metrics->alternative_entry_parents_retained[kind]));
        json_object_object_add(row, "profit_repair_retained", json_object_new_uint64(metrics->entry_profit_retained[kind]));
        if(metrics->entry_profit_repairs[kind].cents > 0)
            json_object_object_add(row, "profit_repair_witness_cents",
                                   json_object_new_int64(metrics->entry_profit_repairs[kind].cents));
        json_object *down = json_object_new_object();
        if(down) {
            const HoldoutDrawdownRepair *repair = &metrics->holdout_drawdown_repairs[kind];
            json_object_object_add(down, "retained", json_object_new_uint64(metrics->entry_drawdown_retained[kind]));
            json_object_object_add(down, "empty_projected_interval",
                                   json_object_new_uint64(metrics->entry_drawdown_conflicts[kind]));
            if(repair->cap_bp) {
                json_object_object_add(down, "floor_bp", json_object_new_int(repair->floor_bp));
                json_object_object_add(down, "cap_bp", json_object_new_int(repair->cap_bp));
            }
            add_holdout_repair_counts(down, &metrics->entry_drawdown_results[kind]);
            json_object_object_add(row, "drawdown_repair", down);
        }
        json_object *structure = json_object_new_object();
        if(structure) {
            const HoldoutDrawdownRepair *repair = &metrics->holdout_structure_repairs[kind];
            json_object_object_add(structure, "retained", json_object_new_uint64(metrics->entry_structure_retained[kind]));
            if(repair->parent.cents > 0)
                json_object_object_add(structure, "complete_holdout_profit_cents", json_object_new_int64(repair->parent.cents));
            add_holdout_repair_counts(structure, &metrics->entry_structure_results[kind]);
            json_object_object_add(row, "exit_repair", structure);
        }
        json_object *timing = json_object_new_object();
        if(timing) {
            json_object_object_add(timing, "proposed", json_object_new_uint64(metrics->entry_timing_proposed[kind]));
            json_object_object_add(timing, "local_passed", json_object_new_uint64(metrics->entry_timing_local_passed[kind]));
            add_holdout_repair_counts(timing, &metrics->entry_timing_results[kind]);
            json_object_object_add(row, "entry_timing_repair", timing);
        }
        json_object_object_add(row, "ordinary", entry_class_results(&metrics->entry_classes[kind][0]));
        json_object_object_add(row, "entry_crossover", entry_class_results(&metrics->entry_classes[kind][1]));
        json_object_object_add(classes, names[kind], row);
    }
    return classes;
}

static void publish_metrics(const char *path, const char *epoch, Metrics *metrics)
{
    char utc[32];
    if(!gp_format_time(time(NULL), false, utc)) return;
    strcat(utc, "Z");
    json_object *packet = json_object_new_object();
    json_object *cache = json_object_new_object();
    json_object *stages = json_object_new_object();
    if(!packet || !cache || !stages) {
        json_object_put(packet);
        json_object_put(cache);
        json_object_put(stages);
        return;
    }
    json_object_object_add(packet, "captured_at", json_object_new_string(utc));
    gp_add_market_fields(packet, metrics->contract);
    json_object_object_add(packet, "rules_sha256", json_object_new_string(metrics->rules_sha256));
    json_object_object_add(packet, "manifest_digest", json_object_new_string(metrics->contract->experiment_manifest_sha));
    json_object_object_add(packet, "epoch", json_object_new_string(epoch));
    json_object_object_add(packet, "generator", json_object_new_string(engine_id));
    json_object_object_add(packet, "generation", json_object_new_string(metrics->generation));
    if(metrics->learning) json_object_object_add(packet, "proposal_model", mvgp_learning_metrics(metrics->learning));
    mvgp_learning_confidence(metrics->learning, packet);
    json_object_object_add(packet, "worker_instance", json_object_new_string(worker_instance));
    json_object_object_add(packet, "coordinator_wait_ms", json_object_new_int(0));
    json_object_object_add(packet, "hh_large_families", json_object_new_uint64(metrics->hh_large_families));
    json_object_object_add(packet, "hh_family_representatives", json_object_new_uint64(metrics->hh_family_representatives));
    json_object_object_add(packet, "search_seed", json_object_new_uint64(metrics->search_seed));
    gp_process_cost(packet, engine_id, metrics->generation, &genetic_work);
    json_object_object_add(packet, "search_seed_explicit", json_object_new_boolean(metrics->explicit_seed));
    json_object_object_add(packet,"study_generator",json_object_new_string(gp_generator_name(metrics->study_generator)));
    if(metrics->hints.exchange || hh_legacy(&metrics->hints)) json_object_object_add(packet, "hints_hub", hint_snapshot(metrics));
    json_object_object_add(packet, "final_diagnostics", mgen_rejection_summary(&metrics->final_stats));
    json_object_object_add(packet, "persistence", json_object_get(metrics->persistence));
    json_object *cpu = json_object_new_object();
    json_object_object_add(cpu, "pool_capacity", json_object_new_uint64(metrics->cpu.capacity));
    json_object_object_add(cpu, "logical_threads", json_object_new_uint64(metrics->cpu.capacity));
    json_object_object_add(cpu, "physical_cores", metrics->cpu.cores ? json_object_new_uint64(metrics->cpu.cores) : NULL);
    if(metrics->cpu.numa) {
        json_object *numa = json_object_new_object();
        const NumaScoring *score = &metrics->numa_scoring;
        json_object_object_add(numa, "local_cores", json_object_new_uint64(metrics->cpu.local_cores));
        json_object_object_add(numa, "remote_cores", json_object_new_uint64(metrics->cpu.remote_cores));
        json_object_object_add(numa, "scoring_smt", json_object_new_boolean(score->use_smt));
        json_object_object_add(numa, "physical_folds_per_second", score->core_rate ? json_object_new_double(score->core_rate) : NULL);
        json_object_object_add(numa, "smt_folds_per_second", score->smt_rate ? json_object_new_double(score->smt_rate) : NULL);
        json_object_object_add(cpu, "numa", numa);
    }
    json_object_object_add(cpu, "limit", json_object_new_uint64(metrics->cpu.limit));
    json_object_object_add(cpu, "measured", json_object_new_boolean(metrics->cpu.measured));
    json_object_object_add(cpu, "sample_interval_seconds", json_object_new_int(2));
    json_object_object_add(cpu, "samples", json_object_new_uint64(metrics->cpu.cpu_samples));
    if(metrics->cpu.measured) {
        json_object_object_add(cpu, "available", json_object_new_double(metrics->cpu.available));
        json_object_object_add(cpu, "own", json_object_new_double(metrics->cpu.own));
        json_object_object_add(cpu, "external", json_object_new_double(metrics->cpu.external));
    }
    json_object_object_add(packet, "cpu", cpu);
    json_object *gpu = json_object_new_object();
    const MvgpGpuStatus accelerator = mvgp_gpu_status();
    json_object_object_add(gpu, "backend", json_object_new_string(accelerator.devices ? "cuda" : "cpu_only"));
    json_object_object_add(gpu, "compute_devices", json_object_new_int(accelerator.devices));
    json_object_object_add(gpu, "compute_limit_pct", accelerator.devices ?
                           json_object_new_int((int)mvgp_gpu_compute_limit()) : NULL);
    json_object_object_add(gpu, "work_slots", json_object_new_int(accelerator.slots));
    json_object_object_add(gpu, "compute_utilization_pct", accelerator.devices ? json_object_new_int(accelerator.utilization) : NULL);
    json_object_object_add(gpu, "free_memory_bytes", accelerator.devices ? json_object_new_uint64(accelerator.free_bytes) : NULL);
    json_object_object_add(gpu, "probes", json_object_new_int(accelerator.probes));
    json_object_object_add(gpu, "series", json_object_new_uint64(accelerator.series));
    json_object_object_add(gpu, "bars", json_object_new_uint64(accelerator.bars));
    json_object_object_add(packet, "gpu", gpu);
    json_object *discovery = gp_discovery_metrics(metrics->discovery);
    if(discovery) {
        json_object *guidance = json_object_new_object();
        json_object *windows = json_object_new_array();
        const GpYearProposalCalibration *calendar = metrics->economics ? metrics->economics->calendar : NULL;
        for(size_t i = 0; calendar && i < calendar->count; i++) {
            const GpProposalYear *year = &calendar->years[i];
            json_object *w = json_object_new_object();
            json_object_object_add(w, "year", json_object_new_int(year->year));
            json_object_object_add(w, "start", json_object_new_int64(year->start));
            json_object_object_add(w, "end_exclusive", json_object_new_int64(year->end));
            json_object_object_add(w, "decision_bars", json_object_new_uint64(year->decision_bars));
            json_object_object_add(w, "long_trades", json_object_new_uint64(year->organic_trades[0]));
            json_object_object_add(w, "short_trades", json_object_new_uint64(year->organic_trades[1]));
            json_object_object_add(w, "hours", json_object_new_double(gp_proposal_year_hours(year)));
            json_object_array_add(windows, w);
        }
        json_object_object_add(guidance, "calibration_windows", windows);
        unsigned int pairs = 0;
        for(size_t i = 0; i < GP_BRANCHES; i++) pairs += __builtin_popcount(metrics->proposed_scale_pairs[i]);
        json_object_object_add(guidance, "scale_pairs_evaluated", json_object_new_uint64(pairs));
        json_object_object_add(guidance, "scale_pairs_possible", json_object_new_uint64(GP_BRANCHES * GP_SEARCH_SCALES * GP_SEARCH_SCALES));
        json_object_object_add(discovery, "proposal_outcomes", proposal_outcomes(metrics));
        json_object_object_add(discovery, "annual_profile_key_errors", json_object_new_uint64(metrics->annual_profile_errors));
        json_object_object_add(discovery, "final_admitted", json_object_new_uint64(metrics->final_admitted));
        json_object_object_add(discovery, "final_pruned_trades", json_object_new_uint64(metrics->final_pruned_trades));
        json_object_object_add(discovery, "final_pruned_annual", json_object_new_uint64(metrics->final_pruned_annual));
        json_object_object_add(discovery, "final_pruned_drawdown", json_object_new_uint64(metrics->final_pruned_drawdown));
        json_object_object_add(discovery, "annual_pairing", annual_pairing_metrics(metrics));
        json_object_object_add(guidance, "commission_per_side", json_object_new_double(metrics->proposal_commission));
        json_object_object_add(guidance, "calibration_hours",
                               json_object_new_double(metrics->economics ? metrics->economics->observed_hours : 0));
        json_object_object_add(guidance, "compared", json_object_new_uint64(metrics->proposals[PROPOSAL_ORIGINAL] +
                                                                          metrics->proposals[PROPOSAL_ALTERNATE]));
        json_object_object_add(guidance, "changed", json_object_new_uint64(metrics->proposals[PROPOSAL_ALTERNATE]));
        json_object_object_add(guidance, "fee_decisive", json_object_new_uint64(metrics->fee_decisive));
        json_object_object_add(guidance, "uniform", json_object_new_uint64(metrics->proposals[PROPOSAL_UNIFORM]));
        json_object_object_add(guidance, "unsupported", json_object_new_uint64(metrics->proposals[PROPOSAL_UNSUPPORTED]));
        json_object_object_add(guidance, "first_batch_compared", json_object_new_uint64(metrics->first_batch_compared));
        json_object_object_add(guidance, "first_batch_changed", json_object_new_uint64(metrics->first_batch_changed));
        json_object_object_add(discovery, "proposal_guidance", guidance);
        if(!metrics->refit) {
            json_object_object_add(discovery, "holdout_reward_parents", json_object_new_uint64(metrics->rewards.count));
            json_object_object_add(discovery, "reward_outcome_groups",
                                   json_object_new_int(group_reward_outcomes(&metrics->rewards).count));
            json_object_object_add(discovery, "holdout_reward_children", json_object_new_uint64(metrics->reward_children));
            json_object *measured = json_object_new_object();
            json_object_object_add(measured, "restored_parents", json_object_new_int((int)metrics->restored_holdout_parents));
            json_object_object_add(measured, "preferred_entry_classes",
                                   json_object_new_int(__builtin_popcount(metrics->reward_entries.holdout_novel_entries)));
            json_object_object_add(measured, "uncovered_entry_starts",
                                   json_object_new_int((int)metrics->reward_entries.holdout_novel_times));
            json_object_object_add(measured, "proposed", json_object_new_uint64(metrics->measured_parent_proposed));
            json_object_object_add(measured, "proposed_before_first_approval",
                                   json_object_new_uint64(metrics->holdout_bootstrap_proposed));
            json_object_object_add(measured, "local_passed", json_object_new_uint64(metrics->measured_parent_local));
            json_object_object_add(measured, "reviewed", json_object_new_uint64(metrics->measured_parent_reviewed));
            json_object_object_add(measured, "approved", json_object_new_uint64(metrics->measured_parent_approved));
            json_object_object_add(discovery, "reward_measured_parent", measured);
            if(metrics->rewards.count) {
                int64_t best_reward = metrics->rewards.parents[0].cents;
                unsigned int robustness_parents = 0, execution_families = 0;
                uint32_t observed_entries = 0;
                double best_drawdown = INFINITY;
                for(unsigned int i = 0; i < metrics->rewards.count; i++) {
                    if(metrics->rewards.parents[i].cents > best_reward) best_reward = metrics->rewards.parents[i].cents;
                    execution_families += metrics->rewards.execution_families[i][0] != '\0';
                    if(metrics->rewards.entry_signatures[i]) observed_entries |= UINT32_C(1) << i;
                    const double measured = metrics->rewards.blocks_drawdown[i];
                    if(measured > 0) {
                        robustness_parents++;
                        if(measured < best_drawdown) best_drawdown = measured;
                    }
                }
                json_object_object_add(discovery, "best_holdout_reward_cents", json_object_new_int64(best_reward));
                json_object_object_add(discovery, "reward_robustness_parents", json_object_new_int(robustness_parents));
                json_object_object_add(discovery, "reward_approved_execution_families", json_object_new_int(execution_families));
                const uint32_t repeated = repeated_reward_entries(&metrics->rewards, observed_entries);
                json_object_object_add(discovery, "reward_observed_entry_parents",
                                       json_object_new_int(__builtin_popcount(observed_entries)));
                json_object_object_add(discovery, "reward_observed_entry_behaviors",
                                       json_object_new_int(__builtin_popcount(observed_entries & ~repeated)));
                json_object_object_add(discovery, "reward_sampled_entry_parents",
                                       json_object_new_int(metrics->reward_entries.measured));
                json_object_object_add(discovery, "reward_entry_groups",
                                       json_object_new_int(metrics->reward_entries.groups));
                json_object_object_add(discovery, "reward_leading_entry_parents",
                                       json_object_new_int(__builtin_popcount(reward_entry_members(&metrics->rewards,
                                                          &metrics->rewards.parents[0].genome))));
                if(robustness_parents)
                    json_object_object_add(discovery, metrics->contract->mc_block_interval_midpoint ?
                        "reward_best_blocks_decision_pct" : "reward_best_blocks_upper_pct", json_object_new_double(best_drawdown));
            }
            json_object_object_add(discovery, "reward_risk_repairs", json_object_new_uint64(metrics->reward_risk_repairs));
            json_object_object_add(discovery, "reward_upward_risk_repairs",
                                   json_object_new_uint64(metrics->reward_upward_risk_repairs));
            json_object_object_add(discovery, "reward_holdout_risk_repairs",
                                   json_object_new_uint64(metrics->reward_holdout_risk_repairs));
            json_object_object_add(discovery, "reward_holdout_drawdown_risk_repairs",
                                   json_object_new_uint64(metrics->reward_holdout_drawdown_risk_repairs));
            const struct { const char *name; const HoldoutRepairResults *results; } holdout_repairs[] = {
                {"reward_holdout_profit_results", &metrics->holdout_profit_results},
                {"reward_holdout_drawdown_results", &metrics->holdout_drawdown_results}
            };
            for(size_t i = 0; i < sizeof(holdout_repairs) / sizeof(holdout_repairs[0]); i++) {
                json_object *outcomes = json_object_new_object();
                if(!outcomes) continue;
                const HoldoutRepairResults *results = holdout_repairs[i].results;
                add_holdout_repair_counts(outcomes, results);
                json_object_object_add(discovery, holdout_repairs[i].name, outcomes);
            }
            json_object *bounded_exit = json_object_new_object();
            if(bounded_exit) {
                json_object_object_add(bounded_exit, "proposed", json_object_new_uint64(metrics->holdout_bounded_exit_proposed));
                json_object_object_add(bounded_exit, "local_passed", json_object_new_uint64(metrics->holdout_bounded_exit_local));
                add_holdout_repair_counts(bounded_exit, &metrics->holdout_bounded_exit_results);
                json_object_object_add(discovery, "reward_holdout_bounded_exit_results", bounded_exit);
            }
            json_object_object_add(discovery, "reward_structural_repairs", json_object_new_uint64(metrics->reward_structural_repairs));
            json_object_object_add(discovery, "reward_entry_repairs", json_object_new_uint64(metrics->reward_entry_repairs));
            json_object_object_add(discovery, "reward_entry_period_pairs", json_object_new_uint64(metrics->reward_entry_period_pairs));
            json_object *entry_results = json_object_new_object();
            if(entry_results) {
                for(enum ApprovedEntryArm arm = APPROVED_ENTRY_CONTROL; arm < APPROVED_ENTRY_ARM_COUNT; arm++) {
                    const ApprovedEntryResults *results = &metrics->approved_entry_results[arm];
                    json_object *row = json_object_new_object();
                    if(!row) continue;
                    json_object *shortlists = json_object_new_object();
                    if(shortlists) {
                        for(unsigned int size = 1; size <= MODEL_ALTERNATIVES; size++) {
                            char key[16];
                            snprintf(key, sizeof key, "%u", size);
                            json_object *sizes = json_object_new_object();
                            if(!sizes) continue;
                            json_object_object_add(sizes, "without_pair", json_object_new_uint64(results->shortlists[0][size - 1]));
                            json_object_object_add(sizes, "with_pair", json_object_new_uint64(results->shortlists[1][size - 1]));
                            json_object_object_add(shortlists, key, sizes);
                        }
                        json_object_object_add(row, "shortlists", shortlists);
                    }
                    json_object_object_add(row, "two_pair_shortlists", json_object_new_uint64(results->two_pair_shortlists));
                    json_object_object_add(row, "pairs_selected", json_object_new_uint64(results->pairs_selected));
                    json_object_object_add(row, "proposed", json_object_new_uint64(results->proposed));
                    json_object_object_add(row, "compared", json_object_new_uint64(results->compared));
                    json_object_object_add(row, "changed", json_object_new_uint64(results->changed));
                    json_object_object_add(row, "local_evaluated", json_object_new_uint64(results->local_evaluated));
                    json_object_object_add(row, "local_passed", json_object_new_uint64(results->local_passed));
                    json_object_object_add(row, "final_enqueued", json_object_new_uint64(results->final_enqueued));
                    json_object_object_add(row, "final_evaluated", json_object_new_uint64(results->final_evaluated));
                    json_object_object_add(row, "holdout_passed", json_object_new_uint64(results->holdout_passed));
                    json_object_object_add(row, "blocks_measured", json_object_new_uint64(results->blocks_measured));
                    json_object_object_add(row, "blocks_passed", json_object_new_uint64(results->blocks_passed));
                    json_object_object_add(row, "ptl_approved", json_object_new_uint64(results->ptl_approved));
                    json_object_object_add(row, "ptl_queued", json_object_new_uint64(results->ptl_queued));
                    json_object_object_add(entry_results, arm == APPROVED_ENTRY_CONTROL ? "control" : "guided", row);
                }
                json_object_object_add(discovery, "approved_entry_neighbors", entry_results);
            }
            json_object_object_add(discovery, "reward_protection_repairs",
                                   json_object_new_uint64(metrics->reward_protection_repairs));
            json_object_object_add(discovery, "reward_exit_period_repairs",
                                   json_object_new_uint64(metrics->reward_exit_period_repairs));
            json_object_object_add(discovery, "reward_exit_mutations_described",
                                   json_object_new_uint64(metrics->reward_exit_mutations_described));
            json_object_object_add(discovery, "reward_cross_exit_repairs",
                                   json_object_new_uint64(metrics->reward_cross_exit_repairs));
            json_object_object_add(discovery, "reward_channel_exit_repairs",
                                   json_object_new_uint64(metrics->reward_channel_exit_repairs));
            json_object_object_add(discovery, "reward_reciprocal_exit_repairs",
                                   json_object_new_uint64(metrics->reward_reciprocal_exit_repairs));
            json_object_object_add(discovery, "reward_alternative_entry_children",
                                   json_object_new_uint64(metrics->reward_alternative_entry_children));
            json_object_object_add(discovery, "reward_structure_model_compared",
                                   json_object_new_uint64(metrics->reward_structure_model_compared));
            json_object_object_add(discovery, "reward_structure_model_changed",
                                   json_object_new_uint64(metrics->reward_structure_model_changed));
            json_object_object_add(discovery, "reward_structure_blocks_ranked",
                                   json_object_new_uint64(metrics->reward_structure_blocks_ranked));
            json_object_object_add(discovery, "reward_structure_blocks_changed",
                                   json_object_new_uint64(metrics->reward_structure_blocks_changed));
            json_object_object_add(discovery, "reward_structure_local_passed",
                                   json_object_new_uint64(metrics->reward_structure_local_passed));
            json_object_object_add(discovery, "reward_structure_local_incomplete",
                                   json_object_new_uint64(metrics->reward_structure_local_incomplete));
            json_object_object_add(discovery, "reward_structure_duplicate",
                                   json_object_new_uint64(metrics->reward_structure_duplicate));
            json_object_object_add(discovery, "reward_repair_reviewed", json_object_new_uint64(metrics->reward_repair_reviewed));
            json_object_object_add(discovery, "reward_repair_mc", json_object_new_uint64(metrics->reward_repair_mc));
            json_object_object_add(discovery, "reward_repair_passed", json_object_new_uint64(metrics->reward_repair_passed));
            json_object_object_add(discovery, "reward_structural_reviewed", json_object_new_uint64(metrics->reward_structural_reviewed));
            json_object_object_add(discovery, "reward_structural_mc", json_object_new_uint64(metrics->reward_structural_mc));
            json_object_object_add(discovery, "reward_structural_passed", json_object_new_uint64(metrics->reward_structural_passed));
            json_object *repair_blocks = json_object_new_object();
            if(repair_blocks) {
                json_object_object_add(repair_blocks, "drawdown", json_object_new_uint64(metrics->reward_repair_drawdown));
                for(int i = 0; i < metrics->contract->historical_count; i++) {
                    char rule[32];
                    const int year = metrics->contract->historical_years[i];
                    if(metrics->reward_repair_profit[i]) {
                        snprintf(rule, sizeof(rule), "profit_%d", year);
                        json_object_object_add(repair_blocks, rule, json_object_new_uint64(metrics->reward_repair_profit[i]));
                    }
                    if(metrics->reward_repair_trades[i]) {
                        snprintf(rule, sizeof(rule), "trades_%d", year);
                        json_object_object_add(repair_blocks, rule, json_object_new_uint64(metrics->reward_repair_trades[i]));
                    }
                }
                json_object_object_add(discovery, "reward_repair_local_blocks", repair_blocks);
            }
            if(metrics->reward_repair_mc)
                json_object_object_add(discovery, "reward_repair_best_blocks_pct", json_object_new_double(metrics->reward_repair_best_blocks));
        }
        if(metrics->verdict_cache)
            json_object_object_add(discovery, "verdict_cache_entries", json_object_new_uint64(mgen_verdict_count(metrics->verdict_cache)));
        if(isfinite(metrics->scoring_commission_per_side))
            json_object_object_add(discovery, "scoring_commission_per_side", json_object_new_double(metrics->scoring_commission_per_side));
        json_object_object_add(discovery, "parent_families", json_object_new_uint64(metrics->parent_families));
        json_object_object_add(discovery, "largest_parent_family", json_object_new_uint64(metrics->largest_parent_family));
        json_object_object_add(discovery, "execution_family_parents_excluded",
                               json_object_new_uint64(metrics->execution_family_parents_excluded));
        json_object_object_add(discovery, "entry_classes", entry_class_metrics(metrics));
        json_object_object_add(discovery, "direction_repairs", direction_metrics(metrics->direction_repairs[0]));
        json_object_object_add(discovery, "direction_entry_crossovers", direction_metrics(metrics->direction_repairs[1]));
        json_object_object_add(discovery, "robust_families", json_object_new_uint64(metrics->robust_families));
        json_object_object_add(discovery, "robust_promotions", json_object_new_uint64(metrics->robust_promotions));
        json_object_object_add(discovery, "local_neighbors", json_object_new_uint64(metrics->local_neighbors));
        json_object_object_add(discovery, "search_generation", json_object_new_uint64(metrics->search_generation));
        json_object_object_add(discovery, "broad_children", json_object_new_uint64(metrics->search_children[SEARCH_BROAD]));
        json_object_object_add(discovery, "medium_children", json_object_new_uint64(metrics->search_children[SEARCH_MEDIUM]));
        json_object_object_add(discovery, "fine_children", json_object_new_uint64(metrics->search_children[SEARCH_FINE]));
        json_object_object_add(discovery, "broad_branches", json_object_new_uint64(metrics->broad_branches));
        json_object_object_add(discovery, "medium_branches", json_object_new_uint64(metrics->medium_branches));
        json_object_object_add(discovery, "fine_branches", json_object_new_uint64(metrics->fine_branches));
        json_object_object_add(discovery, "medium_promotions", json_object_new_uint64(metrics->medium_promotions));
        json_object_object_add(discovery, "fine_promotions", json_object_new_uint64(metrics->fine_promotions));
        json_object_object_add(discovery, "branch_reopens", json_object_new_uint64(metrics->branch_reopens));
        json_object_object_add(discovery, "sampled_branch_scales", json_object_new_uint64(metrics->sampled_scales));
        json_object_object_add(discovery, "population_size", json_object_new_uint64(metrics->population_size));
        json_object_object_add(discovery, "offspring_last", json_object_new_uint64(metrics->offspring_last));
        json_object_object_add(discovery, "cohorts_last", json_object_new_uint64(metrics->cohorts_last));
        json_object_object_add(discovery, "occupied_branches", json_object_new_uint64(metrics->occupied_branches));
        json_object_object_add(discovery, "dominant_entry_count", json_object_new_uint64(metrics->dominant_entry));
        json_object_object_add(discovery, "dominant_branch_count", json_object_new_uint64(metrics->dominant_branch));
        json_object_object_add(discovery, "planned_focus_last", json_object_new_uint64(metrics->planned_focus));
        json_object_object_add(discovery, "focused_children_last", json_object_new_uint64(metrics->focused_children_last));
        json_object_object_add(discovery, "focused_branches_last", json_object_new_uint64(metrics->focused_branches_last));
        json_object_object_add(discovery, "peak_branch_focus", json_object_new_uint64(metrics->peak_branch_focus));
        json_object_object_add(discovery, "mutated_children", json_object_new_uint64(metrics->mutated_children));
        json_object_object_add(discovery, "complementary_children", json_object_new_uint64(metrics->complementary_children));
        json_object_object_add(discovery, "local_entry_rules", json_object_new_uint64(metrics->local_entry_rules));
        json_object_object_add(discovery, "complementary_entry_rules", json_object_new_uint64(metrics->complementary_entry_rules));
        json_object_object_add(discovery, "annual_shortfalls_measured", json_object_new_uint64(metrics->annual_shortfalls_measured));
        json_object_object_add(discovery, "calendar_scores_computed", json_object_new_uint64(metrics->calendar_scores_computed));
        if(metrics->calendar_years) {
            json_object_object_add(discovery, "calendar_years", json_object_new_int(metrics->calendar_years));
            json_object_object_add(discovery, "calendar_first_year", json_object_new_int(metrics->calendar_first_year));
            json_object_object_add(discovery, "calendar_last_year", json_object_new_int(metrics->calendar_last_year));
        }
        json_object_object_add(discovery, "calendar_scores_reused", json_object_new_uint64(metrics->calendar_scores_reused));
        json_object_object_add(discovery, "calendar_prefix_replays_saved", json_object_new_uint64(metrics->calendar_prefix_replays_saved));
        json_object_object_add(discovery, "calendar_score_errors", json_object_new_uint64(metrics->calendar_score_errors));
        if(metrics->calendar_score_errors)
            json_object_object_add(discovery, "calendar_score_error_details", calendar_error_metrics(&metrics->calendar_errors));
        json_object_object_add(discovery, "final_skipped_known", json_object_new_uint64(metrics->final_skipped_known));
        json_object_object_add(discovery, "final_skipped_pending", json_object_new_uint64(metrics->final_skipped_pending));
        json_object_object_add(discovery, "calendar_parents_last", json_object_new_int(metrics->calendar_parents_last));
        json_object_object_add(discovery, "calendar_drawdown_rejected_last", json_object_new_int(metrics->calendar_drawdown_rejected_last));
        if(metrics->calendar_parents_last > metrics->calendar_drawdown_rejected_last)
            json_object_object_add(discovery, "best_parent_worst_year_cents", json_object_new_int64(metrics->best_parent_worst_year_cents));
        json_object_object_add(discovery, "immigrants", json_object_new_uint64(metrics->immigrants));
        json_object_object_add(discovery, "cross_family", json_object_new_uint64(metrics->cross_family));
        json_object_object_add(discovery, "score_tasks", json_object_new_uint64(metrics->score_tasks));
        json_object_object_add(discovery, "score_folds", json_object_new_uint64(metrics->score_folds));
        json_object *validation = mgen_first_gate_counts(&metrics->final_stats);
        const uint64_t *gates = metrics->final_stats.gates;
        uint64_t activity_passed = gates[GP_GATE_HOLDOUT] + gates[GP_GATE_WALK_FORWARD] +
            gates[GP_GATE_MONTE_CARLO] + gates[GP_GATE_PASSED];
        json_object_object_add(validation, "activity_passed", json_object_new_uint64(activity_passed));
        json_object_object_add(validation, "additional", json_object_new_uint64(metrics->additional_reviews));
        json_object_object_add(validation, "additional_passed", json_object_new_uint64(metrics->additional_passed));
        json_object_object_add(discovery, "validation", validation);
    }
    json_object_object_add(packet, "discovery", discovery);
    json_object_object_add(cache, "capacity", json_object_new_int(CACHE_SLOTS));
    json_object_object_add(cache, "bytes", json_object_new_uint64((uint64_t)CACHE_SLOTS * sizeof(EvaluationCache)));
    json_object_object_add(cache, "used", json_object_new_uint64(metrics->used));
    json_object_object_add(cache, "hits", json_object_new_uint64(metrics->hits));
    json_object_object_add(cache, "misses", json_object_new_uint64(metrics->misses));
    json_object_object_add(cache, "evictions", json_object_new_uint64(metrics->evictions));
    json_object_object_add(cache, "training_replays_saved", json_object_new_uint64(metrics->training_replays_saved));
    json_object_object_add(cache, "restored", json_object_new_uint64(metrics->restored));
    json_object_object_add(packet, "cache", cache);
    const LabGpCacheStats gp_cache = lab_cache_gp_stats();
    json_object *indicators = json_object_new_object();
    if(indicators) {
        json_object_object_add(indicators, "atr", series_metrics(gp_cache.atr));
        json_object_object_add(indicators, "channel", series_metrics(gp_cache.channel));
        json_object_object_add(indicators, "formula", series_metrics(gp_cache.formula));
        json_object_object_add(indicators, "subexpression", series_metrics(gp_cache.subexpression));
        json_object_object_add(indicators, "used_bytes", json_object_new_uint64(gp_cache.used_bytes));
        json_object_object_add(indicators, "budget_bytes", json_object_new_uint64(gp_cache.budget_bytes));
        lab_read_host_memory(&metrics->memory);
        lab_read_group_memory(&metrics->memory);
        json_object_object_add(indicators, "headroom_bytes", json_object_new_uint64(lab_cache_resource_headroom()));
        json_object_object_add(indicators, "host_config_limit_bytes", host_indicator_limit ? json_object_new_uint64(host_indicator_limit) : NULL);
        json_object_object_add(indicators, "snapshot_config_logical_limit_bytes",
                               host_snapshot_limit ? json_object_new_uint64(host_snapshot_limit) : NULL);
        if(metrics->memory.host_total) {
            json_object_object_add(indicators, "host_total_bytes", json_object_new_uint64(metrics->memory.host_total));
            json_object_object_add(indicators, "host_available_bytes", json_object_new_uint64(metrics->memory.host_available));
            json_object_object_add(indicators, "host_trigger_bytes", json_object_new_uint64(metrics->memory.host_trigger));
            json_object_object_add(indicators, "host_target_bytes", json_object_new_uint64(metrics->memory.host_target));
        }
        if(metrics->memory.limit || metrics->memory.host_total) {
            json_object_object_add(indicators, "effective_budget_bytes", json_object_new_uint64(gp_cache.effective_budget_bytes));
            if(metrics->memory.working)
                json_object_object_add(indicators, "working_set_bytes", json_object_new_uint64(metrics->memory.working));
            if(metrics->memory.limit)
                json_object_object_add(indicators, "memory_limit_bytes", json_object_new_uint64(metrics->memory.limit));
            json_object_object_add(indicators, "pressure_trims", json_object_new_uint64(metrics->memory.trims));
            json_object_object_add(indicators, "pressure_evictions", json_object_new_uint64(gp_cache.pressure_evictions));
            json_object_object_add(indicators, "pressure_evicted_bytes", json_object_new_uint64(gp_cache.pressure_evicted_bytes));
        }
        json_object_object_add(packet, "indicator_cache", indicators);
    }
    json_object_object_add(stages, "breed", json_object_new_double(metrics->breed_ms));
    json_object_object_add(stages, "score", json_object_new_double(metrics->score_ms));
    json_object_object_add(stages, "rank", json_object_new_double(metrics->rank_ms));
    json_object_object_add(stages, "validate", json_object_new_double(metrics->validate_ms));
    json_object_object_add(stages, "calendar", json_object_new_double(metrics->calendar_ms));
    json_object_object_add(stages, "final_wait", json_object_new_double(metrics->final_wait_ms));
    json_object_object_add(packet, "stages_ms", stages);
    const char *data = json_object_to_json_string_ext(packet, JSON_C_TO_STRING_PLAIN);
    if(data && !gp_write_atomic(path, data, strlen(data))) fprintf(stderr, "mGen 2 could not write cache metrics\n");
    json_object_put(packet);
}

typedef struct {
    uint64_t children[4], medium_promotions, fine_promotions, reopens;
    unsigned int focused[GP_BRANCHES];
} SearchChanges;

static void observe_branch(BranchSearch *branch, const GpIndividual *item, const GpTrainingGates *training,
                           double floor, double target, const GpContract *contract, SearchSample sample,
                           SearchChanges *changes)
{
    const unsigned int before = branch_phase(branch);
    bool improved = false;
    changes->children[sample.category]++;
    if(!item->scored || !training->known) return;
    if(broad_scale_sample(sample)) branch->seen_scales |= 1u << (sample.scale % GP_SEARCH_SCALES);
    if(training->activity_known && training->family) {
        double margin = training_margin(floor, training, item->drawdown, target, development_drawdown_limit(contract));
        if(margin > 0 && (!branch->best || margin >= branch->best + 1.0 / GP_POPULATION)) {
            branch->best = margin;
            improved = true;
        }
        unsigned int n = branch->evidence_count;
        if(margin > 0 && margin >= branch->best / 2 && n < BRANCH_WITNESSES &&
           (n < 2 || sample.category == SEARCH_MEDIUM)) {
            const GpGenome *genome = &item->genome;
            const uint64_t rule = bytes_key(&genome->entry, sizeof(genome->entry));
            const uint64_t entry = mgen_seed_mix(rule ^ ((uint64_t)genome->filter << 8) ^ genome->direction);
            unsigned int i = 0;
            for(; i < n; i++) {
                if(branch->evidence[i] == training->family) {
                    if(branch->entry_keys[i] == rule) branch->entry_keys[i] = entry;
                    break;
                }
                if(branch->entry_keys[i] == entry || branch->entry_keys[i] == rule) break;
            }
            if(i == n) {
                branch->entry_keys[n] = entry;
                branch->evidence[n] = training->family;
                branch->evidence_count++;
                improved = true;
            }
        }
    }
    if(improved) branch->stale = 0;
    else if(branch->best > 0 && ++branch->stale >= GP_POPULATION * contract->fold_count) {
        *branch = (BranchSearch){0};
        changes->reopens += before > SEARCH_BROAD;
    }
    unsigned int after = branch_phase(branch);
    changes->medium_promotions += before < SEARCH_MEDIUM && after >= SEARCH_MEDIUM;
    changes->fine_promotions += before < SEARCH_FINE && after >= SEARCH_FINE;
}

static void search_metrics(Metrics *metrics, const Evolution *state, const SearchChanges *changes)
{
    unsigned int entries[GP_ENTRY_BRANCHES] = {0}, branches[GP_BRANCHES] = {0}, phases[4] = {0};
    for(unsigned int i = 0; i < 4; i++) metrics->search_children[i] += changes->children[i];
    metrics->medium_promotions += changes->medium_promotions;
    metrics->fine_promotions += changes->fine_promotions;
    metrics->branch_reopens += changes->reopens;
    metrics->population_size = state->count;
    metrics->search_generation = state->search_generation;
    metrics->focused_children_last = changes->children[SEARCH_MEDIUM] + changes->children[SEARCH_FINE];
    metrics->focused_branches_last = metrics->peak_branch_focus = 0;
    metrics->dominant_entry = metrics->dominant_branch = metrics->occupied_branches = metrics->sampled_scales = 0;
    for(size_t i = 0; i < state->count; i++) {
        unsigned int branch = gp_genome_branch(&state->current[i].genome);
        unsigned int entry = branch / GP_EXIT_BRANCHES;
        if(++entries[entry] > metrics->dominant_entry) metrics->dominant_entry = entries[entry];
        if(++branches[branch] > metrics->dominant_branch) metrics->dominant_branch = branches[branch];
    }
    for(unsigned int i = 0; i < GP_BRANCHES; i++) {
        metrics->occupied_branches += branches[i] != 0;
        metrics->focused_branches_last += changes->focused[i] != 0;
        if(changes->focused[i] > metrics->peak_branch_focus) metrics->peak_branch_focus = changes->focused[i];
        metrics->sampled_scales += __builtin_popcount(state->branches[i].seen_scales);
        phases[branch_phase(&state->branches[i])]++;
    }
    metrics->broad_branches = phases[SEARCH_BROAD];
    metrics->medium_branches = phases[SEARCH_MEDIUM];
    metrics->fine_branches = phases[SEARCH_FINE];
}

enum GenerationResult { GENERATION_FAILED, GENERATION_COMPLETE, GENERATION_INTERRUPTED };

typedef struct {
    const char *path, *epoch, *outbox;
    MvgpReporter *reporter;
    const Evolution *state;
    Metrics *metrics;
    uint64_t last, web;
} SearchHeartbeat;

static void search_heartbeat(void *context, CpuStatus cpu)
{
    SearchHeartbeat *status = context;
    if(reload_host_config()) status->last = 0;
    const uint64_t now = monotonic_ns();
    if(now - status->last >= UINT64_C(5000000000)) {
        status->metrics->cpu = cpu;
        publish_metrics(status->path, status->epoch, status->metrics);
        status->last = now;
    }
    if(now - status->web >= UINT64_C(20000000000)) {
        if(status->reporter)
            mvgp_reporter_status(status->reporter, status_packet(status->metrics->contract, status->state,
                                                                 cpu.capacity, status->outbox, status->metrics));
        status->web = now;
    }
}

static int compare_construction(const EvaluationCache *left, const EvaluationCache *right,
                                const CalendarWindow *window, RepairTarget target)
{
    if(target.kind != REPAIR_NONE) {
        const int order = repair_order(left, right, target, window);
        if(order) return order;
    }
    unsigned int passed[2] = {0};
    int64_t worst[2] = {INT64_MAX, INT64_MAX};
    const EvaluationCache *entries[] = {left, right};
    for(size_t side = 0; side < 2; side++) {
        for(size_t y = 0; y < window->years; y++) {
            if(!(entries[side]->annual.mask & (1u << y))) continue;
            const int64_t margin = entries[side]->annual.margin_cents[y];
            passed[side] += margin >= 0;
            if(margin < worst[side]) worst[side] = margin;
        }
    }
    if(passed[0] != passed[1]) return passed[0] > passed[1] ? -1 : 1;
    if(worst[0] != worst[1]) return worst[0] > worst[1] ? -1 : 1;
    if(left->training.activity_coverage != right->training.activity_coverage)
        return left->training.activity_coverage > right->training.activity_coverage ? -1 : 1;
    return gp_prefer(&left->candidate, &right->candidate);
}

static void select_construction_siblings(const Batch *batch, const Evolution *state, const CalendarWindow *window,
                                         EvaluationCache *cache, OutcomeLabel *labels, size_t count, Metrics *metrics)
{
    enum { GROUP_LIMIT = GP_MAX_MEMBERS + GP_MAX_COHORTS * 16 * (ANNUAL_CHILDREN / 2) + 1 };
    uint16_t first[GROUP_LIMIT] = {0};
    const unsigned int full = (1u << window->years) - 1u;
    for(size_t i = 0; i < count; i++) {
        unsigned int group = labels[i].sibling_group;
        if(!group) continue;
        labels[i].blocked = true;
        if(group >= GROUP_LIMIT) continue;
        if(!first[group]) {
            first[group] = (uint16_t)(i + 1);
            continue;
        }
        size_t prior = first[group] - 1, winner = SIZE_MAX;
        const size_t indices[] = {prior, i};
        const EvaluationCache *scores[] = {score_entry(cache, &batch->items[prior], NULL, false),
                                            score_entry(cache, &batch->items[i], NULL, false)};
        if(!scores[0] || !scores[1] || !scores[0]->calendar_detail.known || !scores[1]->calendar_detail.known) continue;
        const RepairTarget target = labels[i].target;
        const EvaluationCache *parent = NULL;
        if(target.kind != REPAIR_NONE && labels[i].repair_parent < state->count)
            parent = score_entry(cache, &state->current[labels[i].repair_parent], NULL, false);
        metrics->construction_compared++;
        for(size_t side = 0; side < 2; side++) {
            const EvaluationCache *entry = scores[side];
            bool eligible = target.kind != REPAIR_NONE ? repair_improves(entry,parent,target,window,batch->contract,
                                                                       batch->market->history.start) :
                entry->calendar_state == CALENDAR_DRAWDOWN_OK && entry->annual.mask == full;
            if(eligible && (winner == SIZE_MAX || compare_construction(entry, scores[winner], window, target) < 0))
                winner = side;
        }
        if(winner == SIZE_MAX) continue;
        labels[indices[winner]].blocked = false;
        if(target.kind == REPAIR_NONE) metrics->construction_promoted++;
        else metrics->repair_promoted++;
    }
}

typedef struct {
    char checksum[65];
    GpIndividual items[];
} PendingReviews;

static const char pending_model_magic[8] = "MVGPRV05";
static const char pending_origin_magic[8] = "MVGPRV04";
static const char pending_previous_model_magic[8] = "MVGPRV03";
static const char pending_legacy_model_magic[8] = "MVGPRV02";

typedef struct {
    MvgpLearningRow row;
    MvgpConditionVector conditions;
    uint32_t arm, slot;
} PendingModelLearningRow;

typedef struct {
    PendingModelLearningRow learning;
    uint32_t ptl_origin;
} PendingModelOriginRow;

typedef struct {
    PendingModelOriginRow source;
    PtlOperator ptl_operator;
} PendingModelRow;

typedef struct {
    double features[MVGP_PREDICTION_BASE_FEATURES];
    uint64_t parent, parent_family;
    uint32_t arm, slot;
} PendingLegacyModelRow;

typedef struct {
    char magic[sizeof(pending_model_magic)], checksum[65];
    uint32_t count;
    GpIndividual items[];
} PendingModelReviews;

static bool save_pending_model_reviews(const char *path, const Batch *batch, size_t jobs, const MvgpLearning *learning)
{
    const size_t header = offsetof(PendingModelReviews, items);
    const size_t bytes = jobs * (sizeof(GpIndividual) + sizeof(PendingModelRow));
    PendingModelReviews *pending = calloc(1, header + bytes);
    if(!pending) return false;
    memcpy(pending->magic, pending_model_magic, sizeof(pending->magic));
    pending->count = (uint32_t)jobs;
    unsigned char *rows = (unsigned char *)(pending->items + jobs);
    bool ok = true;
    for(size_t i = 0; ok && i < jobs; i++) {
        const size_t index = batch->indices[i];
        pending->items[i] = batch->items[index];
        const OutcomeLabel *label = &batch->labels[index];
        PendingModelRow stored = {.source.ptl_origin = label->ptl_origin, .ptl_operator = label->ptl_operator};
        if(learning && label->model_arm != MVGP_LEARNING_NONE) {
            const MvgpLearningRow *row = mvgp_learning_read_slot(learning, label->model_slot);
            if(!row) {
                ok = false;
                break;
            }
            stored.source.learning = (PendingModelLearningRow){.row = *row, .conditions = label->model_trial.conditions,
                .arm = label->model_arm, .slot = (uint32_t)label->model_slot};
        }
        memcpy(rows + i * sizeof(stored), &stored, sizeof(stored));
    }
    if(ok) {
        gp_sha256(pending->items, bytes, pending->checksum);
        ok = gp_write_atomic(path, pending, header + bytes);
    }
    free(pending);
    return ok;
}

static bool save_pending_reviews(const char *path, const Batch *batch, size_t jobs, const Metrics *metrics)
{
    if(batch->labels)
        return save_pending_model_reviews(path, batch, jobs, metrics->learning);
    size_t bytes = jobs * sizeof(GpIndividual);
    PendingReviews *pending = malloc(offsetof(PendingReviews, items) + bytes);
    if(!pending) return false;
    memset(pending, 0, offsetof(PendingReviews, items));
    for(size_t i = 0; i < jobs; i++) pending->items[i] = batch->items[batch->indices[i]];
    gp_sha256(pending->items, bytes, pending->checksum);
    bool ok = gp_write_atomic(path, pending, offsetof(PendingReviews, items) + bytes);
    free(pending);
    return ok;
}

typedef struct {
    EvaluationCache development;
    int64_t profit_cents;
} MeasuredHoldoutParent;

typedef struct {
    char format[8];
    MeasuredHoldoutParent parents[GP_ENTRY_BRANCHES];
} HoldoutParentSnapshot;

static const char holdout_parent_format[8] = "MVHOLD1";

static void restore_holdout_parents(const char *path, Metrics *metrics, const GpContract *contract,
                                    const CalendarWindow *calendar, const GpMarket *market)
{
    FILE *input = mgen_cache_fopen(path);
    if(!input) {
        if(errno != ENOENT) fprintf(stderr, "mvGP could not open the measured holdout parents\n");
        return;
    }
    HoldoutParentSnapshot snapshot;
    const bool read = fread(&snapshot, sizeof(snapshot), 1, input) == 1 &&
                      fgetc(input) == EOF && !ferror(input);
    if(fclose(input) || !read || memcmp(snapshot.format, holdout_parent_format, sizeof(snapshot.format))) {
        fprintf(stderr, "mvGP discarded an unreadable measured holdout parent snapshot\n");
        return;
    }
    for(unsigned int kind = 0; kind < GP_ENTRY_BRANCHES; kind++) {
        const MeasuredHoldoutParent *saved = &snapshot.parents[kind];
        const EvaluationCache *development = &saved->development;
        const GpGenome *genome = &development->candidate.genome;
        if(saved->profit_cents <= 0 || saved->profit_cents >= contract->holdout_profit_cents ||
           entry_class(genome) != kind || !calendar_complete(development, calendar) ||
           development->calendar_detail.measured_until != contract->holdout ||
           !isfinite(development->calendar_detail.max_drawdown) || development->calendar_detail.max_drawdown < 0)
            continue;
        const GpLocalMeasurements values = calendar_measurements(contract, calendar, development, market->history.start);
        const GpLocalConstraints rules = gp_local_constraints(contract, &values);
        if(!gp_local_constraints_pass(&rules)) continue;
        HoldoutDrawdownRepair *parent = &metrics->holdout_structure_repairs[kind];
        *parent = (HoldoutDrawdownRepair){.parent = {.genome = *genome, .cents = saved->profit_cents},
                                        .local_score = *development, .family = development->training.family};
        gp_sha256(genome, sizeof(*genome), parent->parent.key);
        metrics->restored_holdout_parents++;
    }
}

static void save_holdout_parents(const char *path, Metrics *metrics)
{
    if(!metrics->holdout_parents_dirty || !path[0]) return;
    HoldoutParentSnapshot snapshot = {0};
    memcpy(snapshot.format, holdout_parent_format, sizeof(snapshot.format));
    for(unsigned int kind = 0; kind < GP_ENTRY_BRANCHES; kind++) {
        const HoldoutDrawdownRepair *parent = &metrics->holdout_structure_repairs[kind];
        if(parent->parent.cents > 0)
            snapshot.parents[kind] = (MeasuredHoldoutParent){.development = parent->local_score,
                                                            .profit_cents = parent->parent.cents};
    }
    if(gp_write_cache_atomic(path, &snapshot, sizeof(snapshot))) metrics->holdout_parents_dirty = false;
    else fprintf(stderr, "mvGP could not save the measured holdout parents\n");
}

static void retain_holdout_drawdown_repair(const Batch *batch, Metrics *metrics, EvaluationCache *scores,
                                          const GpIndividual *source, const json_object *stop,
                                          unsigned int covered)
{
    const GpContract *contract = batch->contract;
    const GpRiskDomain domain = contract->risk_domain;
    const uint16_t original = source->genome.risk_bp;
    const double limit = contract->risk.max_drawdown_pct;
    const unsigned int kind = entry_class(&source->genome);
    const unsigned int bit = 1u << kind;
    HoldoutDrawdownRepair *repair = &metrics->holdout_drawdown_repairs[kind];
    if(!batch->calendar || !(contract->drawdown_stages & GP_DD_HOLDOUT) || !(limit > 0)) return;
    const bool can_size = source->genome.stop_multiple && gp_risk_allowed(domain, original) && original > domain.min_bp;
    const bool can_repair_exit = !(covered & bit);
    if(!can_size && !can_repair_exit) return;

    json_object *date = json_object_object_get(stop, "at");
    if(!json_object_is_type(date, json_type_string) || json_object_get_string_len(date) != 20) return;
    const char *at = json_object_get_string(date);
    const int order = repair->cap_bp ? strcmp(at, repair->stopped_at) : 1;
    long double reported, observed;
    if(!model_json_number(stop, "limit_pct", &reported) || reported != limit ||
       !model_json_number(stop, "drawdown_pct", &observed) || gp_drawdown_passes((double)observed, limit)) return;
    HoldoutDrawdownRepair *structure = &metrics->holdout_structure_repairs[kind];
    const int exit_order = structure->parent.key[0] ? strcmp(at, structure->stopped_at) : 1;
    const bool keep_exit = can_repair_exit && structure->parent.cents == 0 &&
        (exit_order > 0 || (!exit_order && observed < structure->drawdown));
    GpIndividual variant;
    const bool keep_size = can_size && ((order > 0 || (!order && observed < repair->drawdown)) ||
        !holdout_drawdown_variant(contract, scores, metrics->verdict_cache, repair, &variant));
    if(!keep_exit && !keep_size) return;
    char start[32], end[32];
    if(!gp_format_time(contract->holdout, false, start) || !gp_format_time(contract->to, false, end) ||
       strcmp(at, start) < 0 || strcmp(at, end) >= 0) return;

    const EvaluationCache *entry = score_entry(scores, source, NULL, false);
    if(!entry || !calendar_complete(entry, batch->calendar)) return;
    const GpLocalMeasurements values = calendar_measurements(contract, batch->calendar, entry, batch->market->history.start);
    const GpLocalConstraints rules = gp_local_constraints(contract, &values);
    if(!gp_local_constraints_pass(&rules)) return;
    HoldoutDrawdownRepair candidate = {.parent.genome = source->genome, .local_score = *entry, .family = entry->training.family,
                                      .drawdown = (double)observed};
    memcpy(candidate.stopped_at, at, sizeof(candidate.stopped_at));
    if(keep_exit) {
        gp_sha256(&source->genome, sizeof(source->genome), candidate.parent.key);
        *structure = candidate;
        metrics->entry_structure_retained[kind]++;
    }
    if(!keep_size) return;
    uint16_t floor = domain.min_bp;
    for(int i = 0; i < contract->historical_count; i++) {
        const int64_t target = contract->historical_cents[i];
        if(target <= 0) continue;
        const int64_t profit = values.cents[i];
        if(!(values.profit_mask & (1u << i)) || profit < target) return;
        const __int128 scaled = (__int128)original * target;
        const uint16_t required = (uint16_t)((scaled + profit - 1) / profit);
        if(required > floor) floor = required;
    }
    if(floor >= original || !gp_drawdown_passes((double)(observed * floor / original), limit)) {
        metrics->entry_drawdown_conflicts[kind]++;
        return;
    }
    unsigned int lower = floor, upper = original - 1u;
    while(lower < upper) {
        const unsigned int middle = lower + (upper - lower + 1) / 2;
        if(gp_drawdown_passes((double)(observed * middle / original), limit)) lower = middle;
        else upper = middle - 1u;
    }
    candidate.floor_bp = floor;
    candidate.cap_bp = (uint16_t)lower;
    if(!holdout_drawdown_variant(contract, scores, metrics->verdict_cache, &candidate, &variant)) return;
    if(!keep_exit) gp_sha256(&source->genome, sizeof(source->genome), candidate.parent.key);
    *repair = candidate;
    metrics->entry_drawdown_retained[kind]++;
}

static bool exact_holdout_profit_miss(const GpContract *contract, int64_t cents, const MvgpConditionVector *conditions)
{
    const uint64_t profit = UINT64_C(1) << MVGP_CONDITION_HOLDOUT_PROFIT;
    const uint64_t other = conditions->active & ((UINT64_C(1) << MVGP_CONDITION_HOLDOUT_TRADES) |
                                                (UINT64_C(1) << MVGP_CONDITION_HOLDOUT_DRAWDOWN));
    return cents > 0 && cents < contract->holdout_profit_cents &&
        (conditions->active & conditions->exact & profit) && !(conditions->passed & profit) &&
        (conditions->exact & conditions->passed & other) == other;
}

static bool retain_holdout_repair(const GpContract *contract, Metrics *metrics, EvaluationCache *scores,
                                  const GpGenome *genome, int64_t cents, const MvgpConditionVector *conditions,
                                  RewardParent *repair)
{
    if(!exact_holdout_profit_miss(contract, cents, conditions)) return false;
    GpIndividual variant;
    if(!next_holdout_risk(contract, genome, cents, &variant)) return false;
    const unsigned drawdown = MVGP_CONDITION_HOLDOUT_DRAWDOWN;
    if(conditions->active & (UINT64_C(1) << drawdown)) {
        const double limit = contract->risk.max_drawdown_pct;
        const double observed = fmax(0, limit - conditions->margin[drawdown] * fmax(1, limit));
        const double projected = observed * variant.genome.risk_bp / genome->risk_bp;
        if(!gp_drawdown_passes(projected, limit)) return false;
    }
    if(repair->cents >= cents) {
        GpIndividual retained;
        if(next_holdout_risk(contract, &repair->genome, repair->cents, &retained) &&
           !reward_trial_known(contract, scores, metrics->verdict_cache, &retained)) return false;
    }
    if(reward_trial_known(contract, scores, metrics->verdict_cache, &variant)) return false;
    *repair = (RewardParent){.genome = *genome, .cents = cents};
    gp_sha256(genome, sizeof(*genome), repair->key);
    return true;
}

static bool process_reviews(Pool *pool, Batch *batch, size_t jobs, const char *pending_path,
                            const char *outbox, Evolution *state, EvaluationCache *cache, Metrics *metrics,
                            OutcomeLabel *labels, size_t pareto_end, bool resumed)
{
    bool model_positive = false;
    run_batch(pool, validate_item, batch, jobs);
    for(size_t i = 0; i < jobs; i++) {
        if(batch->verdicts[batch->indices[i]].gate == GP_GATE_ERROR) return false;
    }
    bool reward_changed[GP_MAX_MEMBERS]={0};
    if(!metrics->refit) {
        bool changed = false;
        unsigned int covered = approved_entry_classes(&metrics->rewards);
        for(size_t i = 0; i < jobs; i++) {
            const size_t index = batch->indices[i];
            const MgenFinalVerdict *verdict = &batch->verdicts[index];
            const char *execution_family = NULL;
            if(verdict->gate == GP_GATE_PASSED) {
                json_object *family = json_object_object_get(verdict->report, "execution_family");
                if(json_object_is_type(family, json_type_string) && json_object_get_string_len(family) == 64) {
                    const char *value = json_object_get_string(family);
                    if(strspn(value, "0123456789abcdef") == 64) execution_family = value;
                }
            }
            if(execution_family) {
                covered |= 1u << entry_class(&batch->items[index].genome);
                if(labels)
                    memcpy(labels[index].approved_execution_family, execution_family,
                           sizeof(labels[index].approved_execution_family));
                if(resumed) seed_parent_execution_family(state, &batch->items[index].genome, execution_family);
            }
            const json_object *stop = json_object_object_get(batch->rejection_diagnostics[i], "drawdown_stop");
            if(model_json_is(stop, "stage", "holdout")) {
                if(verdict->gate == GP_GATE_HOLDOUT && !verdict->reused)
                    retain_holdout_drawdown_repair(batch, metrics, cache, &batch->items[index], stop, covered);
                continue;
            }
            if(verdict->selection_measured) {
                if(labels && !verdict->reused && verdict->gate == GP_GATE_HOLDOUT) {
                    const GpGenome *genome = &batch->items[index].genome;
                    const unsigned int kind = entry_class(genome);
                    if(!(covered & (1u << kind))) {
                        const int64_t cents = verdict->selection_reward_cents;
                        const MvgpConditionVector *conditions = &labels[index].model_trial.conditions;
                        HoldoutDrawdownRepair *structure = &metrics->holdout_structure_repairs[kind];
                        if(cents > structure->parent.cents &&
                           exact_holdout_profit_miss(batch->contract, cents, conditions)) {
                            const EvaluationCache *local = score_entry(cache, &batch->items[index], NULL, false);
                            if(local && batch->calendar && calendar_complete(local, batch->calendar)) {
                                *structure = (HoldoutDrawdownRepair){.parent = {.genome = *genome, .cents = cents},
                                                                   .local_score = *local, .family = local->training.family};
                                gp_sha256(genome, sizeof(*genome), structure->parent.key);
                                metrics->entry_structure_retained[kind]++;
                                metrics->holdout_parents_dirty = true;
                            }
                        }
                        RewardParent *repair = covered ? &metrics->entry_profit_repairs[kind] : &metrics->rewards.holdout_repair;
                        const bool retained = retain_holdout_repair(batch->contract, metrics, cache, genome, cents, conditions, repair);
                        if(covered) metrics->entry_profit_retained[kind] += retained;
                        else changed |= retained;
                    }
                }
                double drawdown = 0, development_ratio = 0;
                const double limit = batch->contract->risk.max_drawdown_pct;
                if(labels && limit > 0 && (batch->contract->drawdown_stages & GP_DD_MONTE_CARLO_BLOCKS)) {
                    const MvgpConditionVector *conditions = &labels[index].model_trial.conditions;
                    const unsigned condition = MVGP_CONDITION_MC_BLOCKS;
                    if(conditions->exact & (UINT64_C(1) << condition)) {
                        drawdown = fmax(0, limit - conditions->margin[condition] * fmax(1, limit));
                        double least_profit = INFINITY;
                        for(int year = 0; year < batch->contract->historical_count; year++) {
                            if(batch->contract->historical_cents[year] <= 0) continue;
                            const unsigned profit = MVGP_CONDITION_PROFIT_BASE + year;
                            if(!(conditions->exact & (UINT64_C(1) << profit))) {
                                least_profit = INFINITY;
                                break;
                            }
                            least_profit = fmin(least_profit, 1 + conditions->margin[profit]);
                        }
                        if(isfinite(least_profit) && least_profit > 0) development_ratio = least_profit;
                        if(labels[index].model_reward_repair != REWARD_REPAIR_NONE) {
                            metrics->reward_repair_mc++;
                            metrics->reward_structural_mc += labels[index].model_reward_repair == REWARD_REPAIR_STRUCTURE;
                            if(metrics->reward_repair_mc == 1 || drawdown < metrics->reward_repair_best_blocks)
                                metrics->reward_repair_best_blocks = drawdown;
                        }
                    }
                }
                const EvaluationCache *score = score_entry(cache, &batch->items[index], NULL, false);
                reward_changed[i]=rank_reward_parent(&metrics->rewards, &batch->items[index].genome,
                                                     verdict->selection_reward_cents, batch->training[i].family,
                                                     drawdown, development_ratio, execution_family,
                                                     score ? score->calendar_detail.entry_signature : 0, batch->contract);
                changed|=reward_changed[i];
            }
        }
        if(changed && !reward_parents_file(metrics->reward_path, &metrics->rewards, true)) return false;
    }
    bool good = true;
    char keys[GP_MAX_MEMBERS][65];
    size_t qualified = 0;
    for(size_t i = 0; i < jobs; i++) {
        const GpIndividual *candidate = &batch->items[batch->indices[i]];
        const MgenFinalVerdict *verdict = &batch->verdicts[batch->indices[i]];
        if(!verdict->reused) {
            metrics->final_admitted++;
            mgen_rejection_record(&metrics->final_stats, verdict->gate, batch->rejection_diagnostics[i]);
            metrics->additional_reviews += labels && batch->indices[i] >= pareto_end;
        }
        const OutcomeLabel *label = labels ? &labels[batch->indices[i]] : NULL;
        if(label && !verdict->reused && !strcmp(label->ptl_operator.name, measured_parent_operation)) {
            metrics->measured_parent_reviewed++;
            metrics->measured_parent_approved += verdict->gate == GP_GATE_PASSED;
        }
        DirectionRepairResults *direction = label ? direction_result(metrics, label->direction, candidate->genome.direction) : NULL;
        EntryClassResults *class_results = &metrics->entry_classes[entry_class(&candidate->genome)]
            [label && label->entry_class_crossed];
        if(!verdict->reused && (unsigned int)verdict->gate < GP_GATE_COUNT) {
            class_results->final[verdict->gate]++;
            if(verdict->gate == GP_GATE_HOLDOUT) {
                const json_object *stop = json_object_object_get(batch->rejection_diagnostics[i], "drawdown_stop");
                if(label && verdict->selection_measured &&
                   (label->model_trial.conditions.exact & (UINT64_C(1) << MVGP_CONDITION_HOLDOUT_PROFIT))) {
                    if(!class_results->holdout_profit_samples ||
                       verdict->selection_reward_cents > class_results->best_holdout_rejected_profit_cents)
                        class_results->best_holdout_rejected_profit_cents = verdict->selection_reward_cents;
                    class_results->holdout_profit_samples++;
                }
                if(model_json_is(stop, "stage", "holdout") ||
                   model_json_is(verdict->report, "rejection_rule", "holdout.max_drawdown")) class_results->holdout_drawdown++;
                else if(model_json_is(verdict->report, "rejection_rule", "holdout.net_profit")) class_results->holdout_profit++;
                else if(model_json_is(verdict->report, "rejection_rule", "holdout.trades")) class_results->holdout_trades++;
            }
        }
        if(label && label->model_reward_repair != REWARD_REPAIR_NONE && !verdict->reused) {
            metrics->reward_repair_reviewed++;
            metrics->reward_repair_passed += verdict->gate == GP_GATE_PASSED;
            const bool profit_repair = label->model_reward_parent == HOLDOUT_REPAIR_PARENT_SLOT ||
                                       entry_profit_repair_slot(label->model_reward_parent);
            const bool drawdown_repair = entry_drawdown_repair_slot(label->model_reward_parent);
            const bool bounded_exit = drawdown_repair && !strcmp(label->ptl_operator.name, holdout_bounded_exit_operation);
            const bool structure_repair = entry_structure_repair_slot(label->model_reward_parent);
            const bool entry_timing = structure_repair && !strcmp(label->ptl_operator.name, holdout_entry_timing_operation);
            HoldoutRepairResults *structure_results = entry_timing ? metrics->entry_timing_results : metrics->entry_structure_results;
            HoldoutRepairResults *holdout = direction ? &direction->final : profit_repair ? &metrics->holdout_profit_results :
                bounded_exit ? &metrics->holdout_bounded_exit_results :
                drawdown_repair ? &metrics->holdout_drawdown_results : structure_repair ?
                &structure_results[label->model_reward_parent - HOLDOUT_STRUCTURE_ENTRY_BASE] : NULL;
            if(holdout) {
                const MvgpConditionVector *conditions = &label->model_trial.conditions;
                const uint64_t holdout_mask = conditions->active & ((UINT64_C(1) << MVGP_CONDITION_HOLDOUT_PROFIT) |
                    (UINT64_C(1) << MVGP_CONDITION_HOLDOUT_TRADES) | (UINT64_C(1) << MVGP_CONDITION_HOLDOUT_DRAWDOWN));
                const bool passed = holdout_mask && (conditions->exact & conditions->passed & holdout_mask) == holdout_mask;
                const bool blocks = (conditions->exact >> MVGP_CONDITION_MC_BLOCKS) & 1u;
                const bool approved = verdict->gate == GP_GATE_PASSED;
                holdout->reviewed++;
                holdout->passed_holdout += passed;
                holdout->reached_blocks += blocks;
                holdout->approved += approved;
                if(drawdown_repair && !bounded_exit) {
                    HoldoutRepairResults *entry = &metrics->entry_drawdown_results
                        [label->model_reward_parent - HOLDOUT_DRAWDOWN_ENTRY_BASE];
                    entry->reviewed++;
                    entry->passed_holdout += passed;
                    entry->reached_blocks += blocks;
                    entry->approved += approved;
                }
            }
            if(label->model_reward_repair == REWARD_REPAIR_STRUCTURE) {
                metrics->reward_structural_reviewed++;
                metrics->reward_structural_passed += verdict->gate == GP_GATE_PASSED;
            }
        }
        if(label && label->model_arm != MVGP_LEARNING_NONE && (!verdict->reused || resumed) &&
           (unsigned)verdict->gate < GP_GATE_COUNT && verdict->gate != GP_GATE_INCONCLUSIVE) {
            mvgp_learning_final_outcome(metrics->learning, label->model_slot, label->model_arm,
                                        bytes_key(&candidate->genome, sizeof(candidate->genome)),
                                        verdict->gate == GP_GATE_PASSED);
            model_positive |= verdict->gate == GP_GATE_PASSED;
        }
        if(label && label->model_arm != MVGP_LEARNING_NONE && (!verdict->reused || resumed) &&
           (unsigned)verdict->gate < GP_GATE_COUNT) {
            mvgp_learning_condition_outcome(metrics->learning, label->model_slot, label->model_arm,
                                            bytes_key(&candidate->genome, sizeof(candidate->genome)), &label->model_trial.conditions);
        }
        json_object *publication = json_object_object_get(verdict->report, "publication_eligible");
        const bool publish = verdict->gate == GP_GATE_PASSED &&
                             json_object_is_type(publication, json_type_boolean) && json_object_get_boolean(publication);
        ApprovedEntryResults *entry_result = NULL;
        if(label && label->approved_entry_arm != APPROVED_ENTRY_NONE && !verdict->reused) {
            entry_result = &metrics->approved_entry_results[label->approved_entry_arm];
            const MvgpConditionVector *observed = &label->model_trial.conditions;
            const uint64_t holdout = observed->active & ((UINT64_C(1) << MVGP_CONDITION_HOLDOUT_PROFIT) |
                (UINT64_C(1) << MVGP_CONDITION_HOLDOUT_TRADES) | (UINT64_C(1) << MVGP_CONDITION_HOLDOUT_DRAWDOWN));
            const uint64_t blocks = UINT64_C(1) << MVGP_CONDITION_MC_BLOCKS;
            entry_result->final_evaluated++;
            entry_result->holdout_passed += holdout && (observed->exact & observed->passed & holdout) == holdout;
            entry_result->blocks_measured += (observed->exact & blocks) != 0;
            entry_result->blocks_passed += (observed->exact & observed->passed & blocks) != 0;
            entry_result->ptl_approved += publish;
        }
        if(publish) {
            gp_attach_archive_strategy(verdict->report, &candidate->genome, batch->contract->generation);
            if(good && gp_ledger_key(verdict->report, keys[qualified]) &&
               mvgp_final_publish_embedded(verdict, label ? label->ptl_origin : MVGP_PTL_ORIGIN_UNKNOWN,
                                           label ? label->ptl_operator.name : NULL) &&
               queue_report(outbox, &candidate->genome, verdict->report)) {
                state->qualified++;
                qualified++;
                if(entry_result) entry_result->ptl_queued++;
                if(!verdict->reused) class_results->ptl_queued++;
                if(direction && !verdict->reused) direction->ptl_queued++;
                if(!verdict->reused && labels && batch->indices[i] >= pareto_end) metrics->additional_passed++;
            } else {
                good = false;
                continue;
            }
        }
        if(!mgen_verdict_complete(metrics->verdict_cache, batch->final_keys[i])) {
            good = false;
            continue;
        }
        if(gp_lineage_enabled()) {
            char key[65];
            gp_sha256(&candidate->genome, sizeof(candidate->genome), key);
            GpLineageEvent event = {.engine=engine_id, .generation=batch->contract->generation,
                .context=batch->contract->evaluation_context_sha, .event="verdict_consumed",
                .key_kind="gp_genome_sha256", .strategy=key, .verdict=verdict->report,
                .result=gp_gate_name(verdict->gate)};
            LearningAdmission a={.source=verdict->reused ? "final_reuse" : "final_verdict",.role="evaluation",.state="terminal",
                .model="not_applicable",.archive="not_applicable",.reproduction="not_applicable",
                .validation=verdict->gate==GP_GATE_PASSED ? "passed" : "blocked",
                .selection_reward=reward_changed[i] ? "reward_archive_updated" :
                    !metrics->refit && verdict->selection_measured ? "measured_no_change" : "unavailable",
                .observed_targets=-1};
            event.observation=json_object_new_object();
            bool logged=event.observation && attach_learning_admission(event.observation,&a) &&
                gp_lineage_write(&event,labels ? labels[batch->indices[i]].lineage_proposal : 0);
            json_object_put(event.observation);
            if(!logged) good=false;
        }
        if(!verdict->reused) {
            mgen_rule_count_final(verdict->report);
            cohort_observe(metrics, batch->final_keys[i], COHORT_REVIEWED |
                           (verdict->gate == GP_GATE_PASSED ? COHORT_PASSED : 0));
            if(verdict->gate == GP_GATE_PASSED && !metrics->first_accepted_ns)
                metrics->first_accepted_ns = monotonic_ns();
        }
        batch->final_keys[i][0] = '\0';
        const uint8_t arm = labels ? labels[batch->indices[i]].arm : ARM_OTHER;
        if(!verdict->reused && arm != ARM_OTHER) {
            metrics->outcomes[arm].final_reviewed++;
            metrics->outcomes[arm].final_passed += verdict->gate == GP_GATE_PASSED;
        }
        EvaluationCache *entry = store_score(cache, candidate, batch->training[i], metrics);
        metrics->cache_arm[entry - cache] = arm;
        entry->review_state = REVIEW_DONE;
        GpDevelopment development = verdict->progress;
        entry->development_years_passed = development.years_passed;
        entry->development_shortfall_cents = development.shortfall_cents;
        metrics->annual_shortfalls_measured += !verdict->reused && development.shortfall_cents != 0;
    }
    if(!good || !gp_discovery_qualified(metrics->discovery, keys, qualified)) return false;
    if(model_positive && !mvgp_learning_checkpoint_outcomes(metrics->learning)) return false;
    return unlink(pending_path) == 0;
}

typedef struct { const char *family; size_t position; } ApprovedParent;

static int compare_approved_parents(const void *left, const void *right)
{
    const ApprovedParent *a = left, *b = right;
    const int order = strcmp(a->family, b->family);
    return order ? order : (a->position > b->position) - (a->position < b->position);
}

static size_t mark_redundant_execution_families(OutcomeLabel *labels, size_t count)
{
    ApprovedParent approved[GP_MAX_MEMBERS];
    size_t used = 0;
    for(size_t i = 0; i < count; i++) {
        if(!labels[i].blocked && labels[i].approved_execution_family[0])
            approved[used++] = (ApprovedParent){labels[i].approved_execution_family, i};
    }
    qsort(approved, used, sizeof(*approved), compare_approved_parents);
    size_t excluded = 0;
    for(size_t i = 1; i < used; i++) {
        if(!strcmp(approved[i-1].family, approved[i].family)) {
            labels[approved[i].position].redundant_execution_family = true;
            excluded++;
        }
    }
    return excluded;
}

static bool resume_reviews(Pool *pool, const GpContract *contract, const GpMarket *market, const char *path,
                           const char *outbox, Evolution *state, EvaluationCache *cache, Metrics *metrics)
{
    FILE *file = fopen(path, "rb");
    if(!file) return errno == ENOENT;
    struct stat st;
    const off_t header = (off_t)offsetof(PendingReviews, items);
    const off_t maximum = (off_t)offsetof(PendingModelReviews, items) +
                          (off_t)GP_MAX_MEMBERS * (off_t)(sizeof(GpIndividual) + sizeof(PendingModelRow));
    bool ok = fstat(fileno(file), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > header &&
              st.st_size <= maximum;
    PendingReviews *pending = ok ? malloc((size_t)st.st_size) : NULL;
    ok = pending && fread(pending, (size_t)st.st_size, 1, file) == 1 && fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if(!ok) { free(pending); return false; }
    size_t bytes = (size_t)(st.st_size - header), count = bytes / sizeof(GpIndividual), jobs = 0;
    GpIndividual *items = pending->items;
    const char *checksum = pending->checksum;
    OutcomeLabel *labels = NULL;
    const bool with_operator = !memcmp(pending, pending_model_magic, sizeof(pending_model_magic));
    const bool with_origin = with_operator || !memcmp(pending, pending_origin_magic, sizeof(pending_origin_magic));
    const bool previous_model = !memcmp(pending, pending_previous_model_magic, sizeof(pending_previous_model_magic));
    const bool legacy_model = !memcmp(pending, pending_legacy_model_magic, sizeof(pending_legacy_model_magic));
    const size_t row_size = with_operator ? sizeof(PendingModelRow) : with_origin ? sizeof(PendingModelOriginRow) :
                            previous_model ? sizeof(PendingModelLearningRow) : sizeof(PendingLegacyModelRow);
    if(with_origin || previous_model || legacy_model) {
        const size_t model_header = offsetof(PendingModelReviews, items);
        if((size_t)st.st_size < model_header) { free(pending); return false; }
        PendingModelReviews *model = (PendingModelReviews *)pending;
        bytes = (size_t)st.st_size - model_header;
        count = model->count;
        ok = count && count <= GP_MAX_MEMBERS && bytes == count * (sizeof(GpIndividual) + row_size);
        items = model->items;
        checksum = model->checksum;
    } else
        ok = count && count <= GP_MAX_MEMBERS && bytes == count * sizeof(GpIndividual);
    char digest[65];
    if(ok) {
        gp_sha256(items, bytes, digest);
        ok = memcmp(checksum, digest, sizeof(digest)) == 0;
    }
    if(ok && (with_origin || ((previous_model || legacy_model) && metrics->learning))) {
        labels = calloc(count, sizeof(*labels));
        ok = labels != NULL;
        bool slots[GP_MAX_MEMBERS] = {0};
        const unsigned char *rows = (const unsigned char *)(items + count);
        for(size_t i = 0; ok && i < count; i++) {
            PendingModelLearningRow stored = {0};
            const unsigned char *row = rows + i * row_size;
            if(with_origin) {
                PendingModelRow entry = {0};
                memcpy(&entry, row, row_size);
                if(entry.source.ptl_origin > MVGP_PTL_ORIGIN_BOTH ||
                   !valid_stored_operator(&entry.ptl_operator, entry.source.ptl_origin)) {
                    ok = false;
                    break;
                }
                labels[i].ptl_origin = entry.source.ptl_origin;
                labels[i].ptl_operator = entry.ptl_operator;
                const bool direction_crossed = !strcmp(entry.ptl_operator.name, direction_crossover);
                const bool bounded_exit = !strcmp(entry.ptl_operator.name, holdout_bounded_exit_operation);
                labels[i].entry_class_crossed = direction_crossed || !strcmp(entry.ptl_operator.name, entry_class_crossover);
                if(!strcmp(entry.ptl_operator.name, entry_class_profit_repair)) {
                    labels[i].model_reward_parent = HOLDOUT_ENTRY_REPAIR_BASE + entry_class(&items[i].genome);
                    labels[i].model_reward_repair = REWARD_REPAIR_RISK;
                } else if(bounded_exit || !strcmp(entry.ptl_operator.name, holdout_drawdown_operation)) {
                    labels[i].model_reward_parent = HOLDOUT_DRAWDOWN_ENTRY_BASE + entry_class(&items[i].genome);
                    labels[i].model_reward_repair = bounded_exit ? REWARD_REPAIR_STRUCTURE : REWARD_REPAIR_RISK;
                } else if(!strcmp(entry.ptl_operator.name, holdout_structure_operation) ||
                          !strcmp(entry.ptl_operator.name, holdout_profit_exit_operation) ||
                          !strcmp(entry.ptl_operator.name, measured_parent_operation) ||
                          !strcmp(entry.ptl_operator.name, holdout_entry_timing_operation)) {
                    labels[i].model_reward_parent = HOLDOUT_STRUCTURE_ENTRY_BASE + entry_class(&items[i].genome);
                    labels[i].model_reward_repair = REWARD_REPAIR_STRUCTURE;
                } else if(direction_crossed || !strcmp(entry.ptl_operator.name, direction_isolation)) {
                    ok = items[i].genome.direction < 2;
                    labels[i].direction = direction_crossed ? DIRECTION_CROSSOVER : DIRECTION_ISOLATION;
                    labels[i].model_reward_repair = REWARD_REPAIR_STRUCTURE;
                }
                if(!ok) break;
                stored = entry.source.learning;
            } else if(previous_model) memcpy(&stored, row, sizeof(stored));
            else {
                PendingLegacyModelRow legacy;
                memcpy(&legacy, row, sizeof(legacy));
                stored.row = mvgp_learning_expand_legacy_row(legacy.features, legacy.parent, legacy.parent_family);
                stored.arm = legacy.arm;
                stored.slot = legacy.slot;
            }
            if(!metrics->learning || stored.arm == MVGP_LEARNING_NONE) continue;
            const uint64_t condition_mask = (UINT64_C(1) << MVGP_CONDITIONS) - 1;
            ok = stored.arm <= MVGP_LEARNING_CONDITION_SAMPLE && stored.slot < GP_MAX_MEMBERS && !slots[stored.slot] &&
                 !(stored.conditions.active & ~condition_mask) && !(stored.conditions.known & ~condition_mask) &&
                 !(stored.conditions.passed & ~stored.conditions.known) &&
                 !(stored.conditions.exact & ~condition_mask);
            for(unsigned j = 0; ok && j < MVGP_CONDITIONS; j++)
                if((stored.conditions.exact & (UINT64_C(1) << j)) && !isfinite(stored.conditions.margin[j])) ok = false;
            if(!ok) break;
            slots[stored.slot] = true;
            if(mvgp_learning_restore_slot(metrics->learning, stored.slot, &stored.row,
                                          bytes_key(&items[i].genome, sizeof(items[i].genome)))) {
                labels[i].model_slot = stored.slot;
                labels[i].model_arm = stored.arm;
                labels[i].model_trial.conditions = stored.conditions;
                labels[i].model_trial.local_known = labels[i].model_trial.local_passed = true;
                mvgp_learning_condition_outcome(metrics->learning, stored.slot, stored.arm,
                                                bytes_key(&items[i].genome, sizeof(items[i].genome)), &stored.conditions);
            }
        }
    }
    Batch batch = {.contract = contract, .market = market, .items = items, .labels = labels};
    for(size_t i = 0; ok && i < count; i++) {
        EvaluationCache *entry = score_entry(cache, &batch.items[i], NULL, false);
        ok = queue_final(&batch, i, entry, metrics, &jobs);
    }
    if(ok) ok = process_reviews(pool, &batch, jobs, path, outbox, state, cache, metrics, labels, count, true);
    clear_final_jobs(&batch, jobs, metrics->verdict_cache);
    free(labels);
    free(pending);
    return ok;
}

static enum GenerationResult generation(Pool *pool, Evolution *state, EvaluationCache *cache,
                       const GpContract *contract, const GpMarket *market, const CalendarWindow *calendar,
                       const char *outbox, const char *pending_path, Metrics *metrics)
{
    GpIndividual items[GP_MAX_MEMBERS];
    const GpRandom prior_random = state->random;
    const uint64_t start = monotonic_ns();
    SearchSample samples[GP_MAX_MEMBERS] = {0};
    OutcomeLabel *labels = calloc(GP_MAX_MEMBERS, sizeof(*labels));
    if(!labels) return GENERATION_FAILED;
    for(size_t i = 0; i < state->count; i++) {
        labels[i].arm = metrics->parent_arm[i];
        labels[i].model_slot = i;
        labels[i].ptl_origin = state->parent_ptl_origins[i];
        labels[i].ptl_operator = state->parent_ptl_operators[i];
        memcpy(labels[i].approved_execution_family, state->parent_execution_families[i],
               sizeof(labels[i].approved_execution_family));
    }
    if(!metrics->outcome_start) {
        metrics->outcome_start = start;
        metrics->cpu_start = search_cpu_seconds();
    }
    pthread_mutex_lock(&pool->mutex);
    while(!pool->cpu.limit && !gp_stopping) wait_for_work(pool);
    metrics->cpu = pool->cpu;
    pthread_mutex_unlock(&pool->mutex);
    if(gp_stopping) {
        free(labels);
        return GENERATION_INTERRUPTED;
    }
    const size_t admitted = metrics->cpu.limit;
    mvgp_learning_boundary(metrics->learning, start, admitted);
    const size_t requested_cohorts = (admitted + CPUS_PER_COHORT - 1) / CPUS_PER_COHORT;
    const size_t cohorts = requested_cohorts < GP_MAX_COHORTS ? requested_cohorts : GP_MAX_COHORTS;
    const uint64_t propose_start=monotonic_ns();
    Batch batch = { .contract = contract, .market = market, .items = items, .calendar = calendar, .labels = labels, .scores=cache };
    batch.metrics = metrics;
    batch.model_parents = state;
    if(metrics->live_hints && metrics->hh_large_families) {
        gp_hint_retry(&metrics->hints,&metrics->hh_book);
        hh_prepare_for_gated_adapter(&metrics->hints,&batch,&native_hint_adapter);
    }
    size_t count = spawn(pool, state, items, cache, metrics, contract, calendar, samples, cohorts);
    metrics->cohorts_last = cohorts;
    metrics->offspring_last = count - state->count;
    HintPairs hint_pairs = {0};
    guide_exploration(state, items, count, samples, cache, metrics, &hint_pairs,&batch);
    genetic_work.generation_ns += monotonic_ns()-propose_start;
    bool trace=gp_lineage_enabled();
    bool record_outcomes=trace;
    const bool bootstrap = !approved_entry_classes(&metrics->rewards);
    for(size_t i = state->count; i < count; i++) {
        if(samples[i].ancestry.reward_parent) metrics->reward_children++;
        metrics->reward_alternative_entry_children += samples[i].ancestry.alternative_entry_parent;
        const enum DirectionTrial trial = direction_trial(samples[i].ancestry.operation);
        const bool crossed = trial == DIRECTION_CROSSOVER || samples[i].ancestry.operation == entry_class_crossover;
        metrics->entry_classes[entry_class(&items[i].genome)][crossed].proposed++;
        if(samples[i].ancestry.operation == holdout_entry_timing_operation)
            metrics->entry_timing_proposed[entry_class(&items[i].genome)]++;
        metrics->measured_parent_proposed += samples[i].ancestry.operation == measured_parent_operation;
        metrics->holdout_bounded_exit_proposed += samples[i].ancestry.operation == holdout_bounded_exit_operation;
        DirectionRepairResults *direction = direction_result(metrics, trial, items[i].genome.direction);
        if(direction) direction->proposed++;
        const enum ApprovedEntryArm entry_arm = samples[i].ancestry.approved_entry_arm;
        if(entry_arm != APPROVED_ENTRY_NONE) {
            ApprovedEntryResults *results = &metrics->approved_entry_results[entry_arm];
            results->proposed++;
            results->compared += samples[i].ancestry.repair_model_compared;
            results->changed += samples[i].ancestry.repair_model_changed;
        }
        if(samples[i].ancestry.reward_repair == REWARD_REPAIR_RISK) {
            metrics->reward_risk_repairs++;
            const GpNeighbor *change = &samples[i].ancestry.repair_change;
            metrics->reward_upward_risk_repairs += change->after > change->before;
            metrics->reward_holdout_risk_repairs += samples[i].ancestry.reward_parent_slot == HOLDOUT_REPAIR_PARENT_SLOT ||
                entry_profit_repair_slot(samples[i].ancestry.reward_parent_slot);
            metrics->reward_holdout_drawdown_risk_repairs += entry_drawdown_repair_slot(samples[i].ancestry.reward_parent_slot);
        } else if(samples[i].ancestry.reward_repair == REWARD_REPAIR_STRUCTURE) {
            metrics->reward_structural_repairs++;
            const unsigned int parent_slot = samples[i].ancestry.reward_parent_slot;
            metrics->holdout_bootstrap_proposed += bootstrap &&
                (entry_drawdown_repair_slot(parent_slot) || entry_structure_repair_slot(parent_slot));
            const enum RewardCompoundRepair compound = samples[i].ancestry.compound_repair;
            const GpNeighbor *change = &samples[i].ancestry.repair_change;
            metrics->reward_exit_mutations_described += change->before != change->after &&
                (compound == REWARD_COMPOUND_EXIT_PERIODS || compound == REWARD_COMPOUND_EXIT_PROTECTION ||
                 compound == REWARD_COMPOUND_CROSS_EXIT);
            metrics->reward_protection_repairs += compound == REWARD_COMPOUND_PROTECTION || compound == REWARD_COMPOUND_EXIT_PROTECTION;
            metrics->reward_exit_period_repairs += compound == REWARD_COMPOUND_EXIT_PERIODS || compound == REWARD_COMPOUND_EXIT_PROTECTION;
            metrics->reward_cross_exit_repairs += compound == REWARD_COMPOUND_CROSS_EXIT;
            metrics->reward_channel_exit_repairs += items[i].genome.exit.kind == GP_CHANNEL &&
                (compound == REWARD_COMPOUND_EXIT_PERIODS || compound == REWARD_COMPOUND_EXIT_PROTECTION ||
                 compound == REWARD_COMPOUND_CROSS_EXIT);
            metrics->reward_reciprocal_exit_repairs += samples[i].ancestry.operation == reciprocal_exit_operation;
            metrics->reward_entry_period_pairs += compound == REWARD_COMPOUND_ENTRY_PERIODS;
            metrics->reward_entry_repairs += compound == REWARD_COMPOUND_ENTRY_PERIODS ||
                (compound == REWARD_COMPOUND_NONE &&
                 samples[i].ancestry.repair_change.field < offsetof(GpGenome, exit));
        }
        metrics->reward_structure_model_compared += samples[i].ancestry.repair_model_compared;
        metrics->reward_structure_model_changed += samples[i].ancestry.repair_model_changed;
        metrics->reward_structure_blocks_ranked += samples[i].ancestry.repair_blocks_ranked;
        metrics->reward_structure_blocks_changed += samples[i].ancestry.repair_blocks_changed;
        if(trace) {
            if(samples[i].model_arm != MVGP_LEARNING_NONE && samples[i].category >= SEARCH_BROAD &&
               samples[i].category <= SEARCH_FINE)
                samples[i].model_prediction = mvgp_learning_prediction_report(metrics->learning,
                    (enum MvgpLearningLane)(samples[i].category - SEARCH_BROAD), i,
                    samples[i].model_pair && samples[i].skip_tag == MVGP_SKIP_UNTAGGED);
            samples[i].lineage_proposal=genetic_lineage(contract,state,&items[i].genome,&samples[i],0,i,"proposed",NULL);
            labels[i].lineage_proposal=samples[i].lineage_proposal;
            json_object_put(samples[i].model_prediction);
            samples[i].model_prediction = NULL;
        }
        const unsigned int choice = samples[i].proposal;
        metrics->proposals[choice]++;
        metrics->fee_decisive += samples[i].fee_decisive;
        if(!state->search_generation) {
            metrics->first_batch_compared += choice == PROPOSAL_ORIGINAL || choice == PROPOSAL_ALTERNATE;
            metrics->first_batch_changed += choice == PROPOSAL_ALTERNATE;
        }
    }
    const uint64_t bred = monotonic_ns();
    static CalendarJob prefix_results[GP_MAX_OFFSPRING];
    const GpWindow *first = &market->training[0];
    const bool shared_prefix = calendar->years > 0 && contract->signal_seconds == 60 && contract->execution_seconds == 60 &&
                               development_drawdown_limit(contract) > 0 && first->count >= 3 &&
                               first->start == market->history.start && first->offset == market->history.offset &&
                               first->count <= calendar->bars && first->end <= calendar->ends[calendar->years - 1];
    size_t jobs = 0;
    for(size_t i = state->count; i < count; i++) {
        labels[i].annual_pair = samples[i].annual_pair;
        labels[i].model_arm = samples[i].model_arm;
        labels[i].ptl_origin = proposal_ptl_origin(&samples[i]);
        const char *operation = samples[i].ancestry.operation;
        const size_t length = operation ? strnlen(operation, sizeof(labels[i].ptl_operator.name)) : 0;
        if(!length || length == sizeof(labels[i].ptl_operator.name)) {
            state->random = prior_random;
            free(labels);
            return GENERATION_FAILED;
        }
        memcpy(labels[i].ptl_operator.name, operation, length + 1);
        labels[i].direction = direction_trial(operation);
        labels[i].entry_class_crossed = labels[i].direction == DIRECTION_CROSSOVER || operation == entry_class_crossover;
        labels[i].model_slot = i;
        labels[i].model_parent = samples[i].ancestry.parent;
        labels[i].model_reward_parent = samples[i].ancestry.reward_parent_slot;
        labels[i].model_reward_repair = samples[i].ancestry.reward_repair;
        labels[i].approved_entry_arm = samples[i].ancestry.approved_entry_arm;
        labels[i].model_compound_repair = samples[i].ancestry.compound_repair;
        labels[i].model_repair_change = samples[i].ancestry.repair_change;
        labels[i].model_scale = samples[i].scale;
        labels[i].model_pair = samples[i].model_pair;
        labels[i].model_shared = samples[i].model_shared;
        labels[i].skip_tag = samples[i].skip_tag;
        labels[i].skip_cpu_ns = samples[i].skip_cpu_ns;
        if(samples[i].model_pair) labels[i].model_lane = samples[i].category - SEARCH_BROAD;
        labels[i].sibling_group = samples[i].sibling_group;
        labels[i].repair_parent = samples[i].repair_parent;
        labels[i].target = samples[i].target;
        EvaluationCache *entry = score_entry(cache, &items[i], metrics, false);
        if(entry && entry->candidate.scored) {
            items[i] = entry->candidate;
            if(samples[i].lineage_proposal)
                genetic_lineage(contract,state,&items[i].genome,NULL,samples[i].lineage_proposal,i,"score_reused",NULL);
            labels[i].arm = metrics->cache_arm[entry - cache];
            metrics->hits++;
        } else {
            if(shared_prefix) {
                prefix_results[jobs] = (CalendarJob){0};
                labels[i].prefix = &prefix_results[jobs];
            }
            batch.indices[jobs++] = i;
            metrics->misses++;
        }
    }
    score_batch(pool, &batch, 0, jobs, metrics);
    if(gp_stopping) {
        state->random = prior_random;
        free(labels);
        return GENERATION_INTERRUPTED;
    }
    BranchSearch branches[GP_BRANCHES];
    memcpy(branches, state->branches, sizeof(branches));
    const double target = target_profit_rate(contract);
    SearchChanges changes = {0};
    for(size_t i = 0; i < jobs; i++) {
        size_t index = batch.indices[i];
        unsigned int branch = gp_genome_branch(&items[index].genome);
        if(broad_scale_sample(samples[index]))
            metrics->proposed_scale_pairs[branch] |= (uint16_t)(1u << samples[index].scale);
        if(samples[index].category == SEARCH_MEDIUM || samples[index].category == SEARCH_FINE) changes.focused[branch]++;
        labels[index].branch_observed=items[index].scored && batch.training[i].known;
        observe_branch(&branches[branch], &items[index], &batch.training[i], batch.minimum_profit_rate[i],
                       target, contract, samples[index], &changes);
        if(samples[index].lineage_proposal)
            genetic_lineage(contract,state,&items[index].genome,NULL,samples[index].lineage_proposal,index,
                            "development_consumed",items[index].scored ? "scored" : "unscored");
        EvaluationCache *entry = store_score(cache, &items[index], batch.training[i], metrics);
        if(items[index].scored) {
            labels[index].arm = broad_arm(samples[index]);
            if(labels[index].arm != ARM_OTHER) count_proposal(metrics, contract, labels[index].arm, entry);
        }
        metrics->cache_arm[entry - cache] = labels[index].arm;
        if(batch.training[i].known) {
            entry->minimum_profit_rate = batch.minimum_profit_rate[i];
            entry->has_floor = true;
        }
    }
    match_broad_samples(items, samples, labels, batch.indices, jobs, state->iteration, cohorts);
    if(!measure_hint_pairs(pool, &batch, calendar, cache, &hint_pairs, metrics, record_outcomes)) {
        jobs=0;
        goto incomplete;
    }
    const uint64_t scored = monotonic_ns();
    if(!gp_rank_parallel(items, count, run_batch, pool)) {
        state->random = prior_random;
        free(labels);
        return GENERATION_FAILED;
    }
    sort_ranked(items, labels, count);
    const uint64_t ranked = monotonic_ns();

    size_t survivors = count < GP_POPULATION ? count : GP_POPULATION;
    ReviewChoice choices[GP_MAX_MEMBERS];
    bool selected[GP_MAX_MEMBERS] = {0};
    size_t pareto_end = 0;
    while(pareto_end < survivors && items[pareto_end].rank == 0) pareto_end++;
    jobs = 0;
    const uint64_t calendar_start = monotonic_ns();
    if(!score_parents(pool, &batch, calendar, cache, count, labels, metrics, &jobs, record_outcomes)) goto incomplete;
    const uint64_t calendar_end = monotonic_ns();
    if(jobs) {
        if(!save_pending_reviews(pending_path, &batch, jobs, metrics)) goto incomplete;
        for(size_t i = 0; i < jobs; i++) mgen_rule_count(MGEN_RULE_FINAL_ADMITTED);
        if(!process_reviews(pool, &batch, jobs, pending_path, outbox, state, cache, metrics, labels, pareto_end, false))
            goto incomplete;
    }
    metrics->calendar_ms = (calendar_end - calendar_start) / 1e6;
    metrics->final_wait_ms = (monotonic_ns() - calendar_end) / 1e6;
    if(gp_stopping) goto incomplete;
    for(size_t i=0;i<count;i++) {
        if(items[i].scored) continue;
        const EvaluationCache *entry=score_entry(cache,&items[i],NULL,false);
        if(!entry || !entry->calendar_detail.known) labels[i].blocked=true;
    }
    select_construction_siblings(&batch, state, calendar, cache, labels, count, metrics);
    const size_t excluded_execution_parents = mark_redundant_execution_families(labels, count);
    size_t eligible = retain_parent_choices(labels, choices, rank_training(&batch, cache, count, choices));
    size_t available_parents = 0;
    for(size_t i = 0; i < count; i++) available_parents += parent_eligible(&labels[i]);
    if(survivors > available_parents) survivors = available_parents;
    select_parents(choices, eligible, count, survivors, &batch, cache, labels, selected, metrics);
    for(size_t i=0;trace && i<count;i++) {
        if(!labels[i].lineage_proposal) continue;
        const EvaluationCache *entry=score_entry(cache,&items[i],NULL,false);
        bool local_calendar=entry && entry->calendar_detail.known;
        const char *evidence=local_calendar ? (calendar_complete(entry,calendar) ? "complete_development" : "partial_development") :
            items[i].scored ? "observed_folds" : "unknown";
        const char *kept=selected[i] ? "retained" : (items[i].scored || local_calendar ? "not_retained" : "unmeasured");
        LearningAdmission a={.source="genetic_candidate",.role=metrics->refit ? "inner_development" : "development",
            .state=evidence,.model=labels[i].branch_observed ? "branch_statistics_updated" : "no_branch_update",
            .archive=kept,.reproduction=kept,.validation=labels[i].validation ? labels[i].validation : "incomplete_development",
            .selection_reward="not_a_selection_result",.observed_targets=-1};
        char key[65];
        gp_sha256(&items[i].genome,sizeof items[i].genome,key);
        json_object *receipt=json_object_new_object();
        GpLineageEvent row={.engine=engine_id,.generation=contract->generation,.context=contract->evaluation_context_sha,
            .strategy=key,.key_kind="gp_genome_sha256",.event="learning_admission",.observation=receipt,
            .cycle=state->search_generation,.trial=i,.attempt=1};
        bool logged=receipt && attach_learning_admission(receipt,&a) && gp_lineage_write(&row,labels[i].lineage_proposal);
        json_object_put(receipt);
        if(!logged) goto incomplete;
    }
    if(metrics->learning) record_model_trials(&batch, metrics, count, jobs);
    clear_final_jobs(&batch, jobs, metrics->verdict_cache);
    size_t kept = 0;
    for(size_t i = 0; i < count; i++) {
        if(selected[i]) {
            if(labels[i].lineage_proposal)
                genetic_lineage(contract,state,&items[i].genome,NULL,labels[i].lineage_proposal,i,"parent_selected",NULL);
            metrics->parent_arm[kept] = labels[i].arm;
            memcpy(state->parent_execution_families[kept], labels[i].approved_execution_family,
                   sizeof(state->parent_execution_families[kept]));
            state->parent_ptl_origins[kept] = labels[i].ptl_origin;
            state->parent_ptl_operators[kept] = labels[i].ptl_operator;
            state->current[kept++] = items[i];
        }
    }
    if(kept < GP_POPULATION) {
        memset(state->parent_execution_families + kept, 0,
               (GP_POPULATION - kept) * sizeof(*state->parent_execution_families));
        memset(state->parent_ptl_origins + kept, 0,
               (GP_POPULATION - kept) * sizeof(*state->parent_ptl_origins));
        memset(state->parent_ptl_operators + kept, 0,
               (GP_POPULATION - kept) * sizeof(*state->parent_ptl_operators));
    }
    metrics->execution_family_parents_excluded += excluded_execution_parents;
    state->count = kept;
    memcpy(state->branches, branches, sizeof(branches));
    if(metrics->economics) state->proposal_feedback = metrics->economics->feedback;
    state->first_batch_compared = metrics->first_batch_compared;
    state->first_batch_changed = metrics->first_batch_changed;
    state->search_generation++;
    search_metrics(metrics, state, &changes);
    state->evaluated = gp_discovery_total(metrics->discovery);
    state->iteration++;
    metrics->breed_ms = (bred - start) / 1e6;
    metrics->score_ms = (scored - bred) / 1e6;
    metrics->rank_ms = (ranked - scored) / 1e6;
    metrics->validate_ms = (monotonic_ns() - ranked) / 1e6;
    free(labels);
    return GENERATION_COMPLETE;

incomplete:
    wait_for_tail(pool);
    clear_final_jobs(&batch, jobs, metrics->verdict_cache);
    state->random = prior_random;
    free(labels);
    return gp_stopping ? GENERATION_INTERRUPTED : GENERATION_FAILED;
}

enum { EPOCH_FAILED, EPOCH_DONE };

static MgenVerdictCache *open_verdict_cache(const char *directory, const char *identity, const char *hourly_sha)
{
    char scope[160], digest[65], name[80], path[PATH_MAX];
    int length = snprintf(scope, sizeof(scope), "%s/%s/%d", identity, hourly_sha, MGEN_FINAL_PROTOCOL);
    if(length < 0 || (size_t)length >= sizeof(scope)) return NULL;
    gp_sha256(scope, (size_t)length, digest);
    snprintf(name, sizeof(name), "%s.verdicts", digest);
    if(!scoped_path(path, directory, name)) {
        fprintf(stderr, "mGen 2 verdict cache path is too long: %s/%s\n", directory, name);
        return NULL;
    }
    MgenVerdictCache *cache = mgen_verdict_open(path, digest);
    if(!cache) fprintf(stderr, "mGen 2 could not open verdict cache %s: %s\n", path, strerror(errno));
    return cache;
}

static int run_epoch(Pool *pool, const MgenWorkerRpc *client, const char *hourly, const char *directory,
                     const GpContract *contract, const GpMarket *market, FoldRefit *refit)
{
    char identity[65], checkpoint[PATH_MAX], outbox[PATH_MAX], metrics_path[PATH_MAX], cache_path[PATH_MAX];
    char series_path[PATH_MAX], filename[90];
    bool explicit_seed = refit != NULL;
    uint64_t seed = refit ? refit->seed : 0;
    const GpStudyGenerator generator = GP_GENERATOR_ADAPTIVE;
    if(!identity_for(identity, contract, explicit_seed, seed, generator)) return EPOCH_FAILED;
    if(!scoped_path(metrics_path, directory, "metrics.json") || !scoped_path(cache_path, directory, "evaluation-cache.bin"))
        return EPOCH_FAILED;
    if(!explicit_seed && !resolve_cache_identity(directory, metrics_path, contract, generator, identity)) {
        fprintf(stderr, "mvGP could not resolve its search cache scope\n");
        return EPOCH_FAILED;
    }
    {
        char hex[17] = {0};
        memcpy(hex, identity, 16);
        seed = strtoull(hex, NULL, 16);
    }
    snprintf(filename, sizeof(filename), "%s.state", identity);
    if(!scoped_path(checkpoint, directory, filename) || !scoped_path(outbox, directory, identity) ||
        !scoped_path(series_path, directory, "indicator-series.bin") ||
        (mkdir(outbox, 0700) != 0 && errno != EEXIST)) return EPOCH_FAILED;

    Evolution state;
    if(!load_state(checkpoint, identity, seed, &state)) {
        fprintf(stderr, "mGen 2 checkpoint is invalid for this contract\n");
        return EPOCH_FAILED;
    }
    if(!refit) {
        json_object *run = json_object_new_object();
        json_object *parameter_sources = json_object_new_object();
        if(!run || !parameter_sources) {
            json_object_put(run);
            json_object_put(parameter_sources);
            return EPOCH_FAILED;
        }
        json_object_object_add(parameter_sources, "search_seed", json_object_new_string("evaluation_identity"));
        json_object_object_add(parameter_sources, "study_generator", json_object_new_string("compiled_method"));
        json_object_object_add(run, "parameter_sources", parameter_sources);
        json_object_object_add(run, "algorithm", json_object_new_string("genetic-programming"));
        json_object_object_add(run,"study_generator",json_object_new_string(gp_generator_name(generator)));
        json_object_object_add(run, "population", json_object_new_int(GP_POPULATION));
        json_object_object_add(run, "scales", json_object_new_int(GP_SEARCH_SCALES));
        json_object_object_add(run, "branches", json_object_new_int(GP_BRANCHES));
        json_object_object_add(run, "search_seed", json_object_new_uint64(seed));
        json_object_object_add(run, "search_seed_explicit", json_object_new_boolean(explicit_seed));
        json_object_object_add(run, "initial_iteration", json_object_new_uint64(state.iteration));
        json_object_object_add(run, "initial_parents", json_object_new_uint64(state.count));
        char state_hash[65];
        gp_sha256(&state, sizeof(state), state_hash);
        json_object_object_add(run, "initial_search_state_schema", json_object_new_string("native-evolution-checkpoint/1"));
        json_object_object_add(run, "initial_search_state_sha256", json_object_new_string(state_hash));
        json_object_object_add(run, "pareto", json_object_new_string("scored-first;net:max,drawdown:min,complexity:min;one-strict"));
        json_object_object_add(run, "tournament", json_object_new_string("calendar-dd:pass,unknown,fail;weakest-net-desc-when-pass;pareto-rank-asc;crowding-desc;genome-bytes-asc"));
        json_object_object_add(run, "repair", json_object_new_string("preserve-observed-years-and-passed-constraints;improve-target"));
        json_object_object_add(run, "selection_reward", json_object_new_string("net-cents;two-parent-tournament;separate-book"));
        json_object_object_add(run, "reward_parent_capacity", json_object_new_int(REWARD_PARENTS));
        json_object_object_add(run, "branch_witnesses", json_object_new_int(BRANCH_WITNESSES));
        json_object_object_add(run, "branch_tickets", json_object_new_int(BRANCH_TICKETS));
        json_object_object_add(run, "annual_children_per_cohort", json_object_new_int(ANNUAL_CHILDREN));
        json_object_object_add(run, "local_children_per_cohort", json_object_new_int(LOCAL_CHILDREN));
        json_object_object_add(run, "complementary_children_per_cohort", json_object_new_int(COMPLEMENTARY_CHILDREN));
        bool pinned = mgen_pin_search_profile(contract, run);
        json_object_put(run);
        if(!pinned) return EPOCH_FAILED;
    }
    ScoreSnapshot *snapshot = calloc(1, sizeof(*snapshot));
    if(!snapshot) return EPOCH_FAILED;
    GpProposalEconomics economics;
    static GpYearProposalCalibration year_calibration;
    static ProposalIdentities identities[ARM_COUNT - 1];
    static char plan_keys[CACHE_SLOTS][65];
    memset(plan_keys, 0, sizeof(plan_keys));
    memset(identities, 0, sizeof(identities));
    Metrics metrics = {.generation = contract->generation, .explicit_seed = explicit_seed, .search_seed = seed,.study_generator=generator,
                       .refit = refit, .contract = contract, .rules_sha256 = contract->rules_sha256, .cpu = cpu_status(pool), .scoring_commission_per_side = NAN, .identities = identities,
                       .plan_keys = plan_keys, .score_entries = snapshot->entries,
                       .proposal_commission = contract->commission_per_side,
                       .first_batch_compared = state.first_batch_compared, .first_batch_changed = state.first_batch_changed,
                       .persistence = json_object_new_object()};
    lab_locate_memory_group(&metrics.memory, false);
    lab_read_host_memory(&metrics.memory);
    if(!metrics.persistence) { free(snapshot); return EPOCH_FAILED; }
    metrics.discovery = gp_discovery_open(state.evaluated);
    if(!metrics.discovery) { json_object_put(metrics.persistence); free(snapshot); return EPOCH_FAILED; }
    char metrics_epoch[112];
    snprintf(metrics_epoch, sizeof(metrics_epoch), "%s/%ld/%" PRIu64, identity, (long)getpid(), monotonic_ns());
    json_object_object_add(metrics.persistence, "save", previous_save(metrics_path, identity));
    json_object_object_add(metrics.persistence, "restore", cache_operation("in_progress", (GpSeriesSnapshot){0}, 0, 0, 0));
    publish_metrics(metrics_path, metrics_epoch, &metrics);
    const uint64_t restore_start = monotonic_ns();
    int score_error = load_score_snapshot(cache_path, identity, state.iteration, snapshot, &metrics);
    GpSeriesSnapshot series = restore_host_indicators(series_path, market);
    const bool interrupted = series.error == ECANCELED && gp_stopping;
    const char *restore_state = interrupted ? "interrupted" : NULL;
    if(host_indicator_limit && series.error == ENOENT && !score_error) restore_state = "partial";
    json_object_object_add(metrics.persistence, "restore", cache_operation(restore_state,
                           series, score_error, metrics.restored, restore_start));
    publish_metrics(metrics_path, metrics_epoch, &metrics);
    if(interrupted || fatal_cache_read(series.error) || fatal_cache_read(score_error)) {
        if(!interrupted)
            fprintf(stderr, "mGen 2 could not read the cache: series=%d scores=%d\n", series.error, score_error);
        gp_discovery_close(metrics.discovery);
        json_object_put(metrics.persistence);
        free(snapshot);
        return interrupted ? EPOCH_DONE : EPOCH_FAILED;
    }
    EvaluationCache *cache = snapshot->entries;
    if(contract->commission_per_side > 0) {
        const bool supported = gp_year_proposal_init(&economics, &year_calibration, contract, market);
        if(!supported && !economics.observed_hours && !economics.insufficient_history) {
            if(!gp_stopping) fprintf(stderr, "mGen 2 could not calibrate proposals on the development market\n");
            gp_discovery_close(metrics.discovery);
            json_object_put(metrics.persistence);
            free(snapshot);
            return gp_stopping ? EPOCH_DONE : EPOCH_FAILED;
        }
        if(economics.observed_hours) {
            economics.feedback = state.proposal_feedback;
            metrics.economics = &economics;
        }
    }
    CalendarWindow calendar;
    if(!prepare_calendar_window(market, contract, &calendar)) {
        fprintf(stderr, "mGen 2 could not prepare the closed development years for parent selection\n");
        gp_discovery_close(metrics.discovery);
        json_object_put(metrics.persistence);
        free(snapshot);
        return EPOCH_FAILED;
    }
    metrics.calendar_years = (unsigned int)calendar.years;
    metrics.calendar_first_year = calendar.first_year;
    metrics.calendar_last_year = calendar.first_year + (int)calendar.years - 1;
    for(unsigned int branch = 0; branch < GP_BRANCHES; branch++)
        metrics.broad_turn[branch] = 2 * ((state.search_generation + branch) % (GP_SEARCH_SCALES * GP_SEARCH_SCALES));
    const char *hourly_sha = contract->hourly_sha;
    metrics.verdict_cache = open_verdict_cache(directory, identity, hourly_sha);
    if(!metrics.verdict_cache) {
        lab_cache_release(calendar.cache);
        gp_discovery_close(metrics.discovery);
        json_object_put(metrics.persistence);
        free(snapshot);
        return EPOCH_FAILED;
    }
    for(size_t i = 0; i < state.count; i++) store_score(cache, &state.current[i], (GpTrainingGates){0}, &metrics);
    const bool legacy_requested = false;
    const bool hints_opened = hh_open(&metrics.hints, directory, contract->generation, contract->policy_digest,
                                     contract->file_sha, hourly_sha, engine_id, contract->evaluation_context_sha,
                                     contract->signal_seconds, &gp_stopping);
    const bool legacy_ready = !legacy_requested || (hints_opened && hh_legacy(&metrics.hints));
    MvgpReporter *reporter = refit ? NULL : mvgp_reporter_open(client, outbox);
    const bool evidence_ready = refit || reporter;
    if(!legacy_ready) fprintf(stderr, "mGen2 could not open the legacy HintsHub client\n");
    metrics.live_hints=hh_live_search(&metrics.hints);
    if(metrics.live_hints && metrics.restored)
        for(size_t i=0;i<CACHE_SLOTS;i++) if(cache[i].last_used) observe_hint_baseline(&metrics,&calendar,&cache[i],false);

    fprintf(stdout, "%s generation %s, %zu CPUs, %zu M1 execution rows, %zu verified %s signal rows (%s)\n",
        engine_name, contract->generation, pool->capacity, market->count, market->hourly_rows, gp_signal_timeframe(contract), hourly);
    fflush(stdout);
    char pending_path[PATH_MAX];
    snprintf(filename, sizeof(filename), "holdout-reward-%s.bin", hourly_sha);
    const bool review_ready = legacy_ready && evidence_ready && (refit || (scoped_path(metrics.reward_path, outbox, filename) &&
                              reward_parents_file(metrics.reward_path, &metrics.rewards, false))) &&
        scoped_path(pending_path, outbox, "review.pending");
    char holdout_parent_path[PATH_MAX] = {0};
    if(review_ready && !refit) {
        for(size_t i = 0; i < metrics.rewards.count; i++) {
            if(metrics.rewards.execution_families[i][0])
                seed_parent_execution_family(&state, &metrics.rewards.parents[i].genome,
                                             metrics.rewards.execution_families[i]);
        }
        restore_reward_families(&metrics.rewards, cache, contract);
        snprintf(filename, sizeof(filename), "holdout-repair-%s.bin", hourly_sha);
        if(scoped_path(holdout_parent_path, outbox, filename))
            restore_holdout_parents(holdout_parent_path, &metrics, contract, &calendar, market);
        else holdout_parent_path[0] = '\0';
    }
    if(review_ready && !refit && generator == GP_GENERATOR_ADAPTIVE) {
        char learning_checkpoint[PATH_MAX];
        if(scoped_path(learning_checkpoint, directory, "proposal-learning-local.bin"))
            metrics.learning = mvgp_learning_open(GP_MAX_MEMBERS, learning_checkpoint, contract->generation,
                                                  contract->evaluation_context_sha, contract->mc_block_interval_midpoint);
        if(!metrics.learning) fprintf(stderr, "mvGP could not start proposal model training\n");
        else mvgp_learning_condition_years(metrics.learning, contract->historical_years,
                                            (size_t)contract->historical_count);
    }
    const bool resumed = review_ready && resume_reviews(pool, contract, market, pending_path, outbox, &state, cache, &metrics);
    if(legacy_ready && !resumed && !gp_stopping) fprintf(stderr, "mGen 2 could not resume its final review queue\n");
    int result = resumed || gp_stopping ? EPOCH_DONE : EPOCH_FAILED;
    uint64_t saved_iteration = state.iteration;
    uint64_t last_checkpoint = 0;
    SearchHeartbeat heartbeat = {.path = metrics_path, .epoch = metrics_epoch, .outbox = outbox,
        .reporter = reporter,
        .state = &state, .metrics = &metrics};
    pool->heartbeat = search_heartbeat;
    pool->heartbeat_context = &heartbeat;
    while(resumed && !gp_stopping && (!refit || state.iteration < refit->generations)) {
        if(gp_stopping) break;
        search_heartbeat(&heartbeat, cpu_status(pool));
        if(gp_stopping) break;
        const uint64_t previous_qualified = state.qualified;
        enum GenerationResult generated = generation(pool, &state, cache, contract, market, &calendar, outbox, pending_path, &metrics);
        if(generated != GENERATION_COMPLETE) {
            result = generated == GENERATION_INTERRUPTED ? EPOCH_DONE : EPOCH_FAILED;
            break;
        }
        const uint64_t now_ns = monotonic_ns();
        if(!refit && (now_ns - last_checkpoint >= UINT64_C(5000000000) || state.qualified != previous_qualified)) {
            uint64_t save_at=monotonic_ns();
            bool saved=save_state(checkpoint, identity, &state);
            genetic_work.checkpoint_ns+=monotonic_ns()-save_at;
            if(!saved) {
                result = EPOCH_FAILED;
                break;
            }
            if(metrics.holdout_parents_dirty) save_holdout_parents(holdout_parent_path, &metrics);
            mvgp_learning_checkpoint(metrics.learning, now_ns);
            saved_iteration = state.iteration;
            last_checkpoint = now_ns;
        }
        if(state.iteration == 1) heartbeat.last = 0;
        search_heartbeat(&heartbeat, cpu_status(pool));
    }
    pool->heartbeat = NULL;
    pool->heartbeat_context = NULL;
    lab_cache_release(calendar.cache);
    if(refit && !hh_legacy_healthy(&metrics.hints)) result = EPOCH_FAILED;
    gp_hint_clear_pending(&metrics.hints);
    hh_close(&metrics.hints);
    if(refit && result == EPOCH_DONE) {
        GpFinalPlan candidate = {0};
        bool ok = state.iteration == refit->generations && (!refit->selected ||
            gp_prepare_final(contract, &refit->best.candidate.genome, &candidate));
        if(ok) ok = gp_refit_selection(refit->output, refit->input, candidate.bytes, candidate.size,
                                       candidate.bytes ? &candidate.risk : NULL, state.iteration, state.evaluated,NULL);
        free(candidate.bytes);
        if(!ok) result = EPOCH_FAILED;
    }
    const bool resetting = refit != NULL;
    if(!resetting && result != EPOCH_FAILED && state.iteration != saved_iteration && !save_state(checkpoint, identity, &state))
        result = EPOCH_FAILED;
    mvgp_reporter_close(reporter);
    if(!resetting && result == EPOCH_DONE && gp_stopping) {
        save_holdout_parents(holdout_parent_path, &metrics);
        const uint64_t save_start = monotonic_ns();
        json_object_object_add(metrics.persistence, "save", cache_operation("in_progress", (GpSeriesSnapshot){0}, 0, 0, 0));
        publish_metrics(metrics_path, metrics_epoch, &metrics);
        if(!mgen_verdict_save(metrics.verdict_cache)) {
            fprintf(stderr, "mGen 2 could not save the verdict cache: %s\n", strerror(errno));
            result = EPOCH_FAILED;
        }
        score_error = save_score_snapshot(cache_path, identity, state.iteration, snapshot) ? 0 : EIO;
        const uint64_t previous_limit = mgen_cache_set_writer_limit(host_indicator_limit);
        series = gp_save_indicator_series(series_path, market);
        mgen_cache_set_writer_limit(previous_limit);
        const bool limited_save = (host_indicator_limit || host_snapshot_limit) && series.error == EFBIG;
        json_object_object_add(metrics.persistence, "save", cache_operation(limited_save && !score_error ? "limited" : NULL, series, score_error,
                               score_error ? 0 : metrics.used, save_start));
        publish_metrics(metrics_path, metrics_epoch, &metrics);
        if(score_error || (series.error && !limited_save)) {
            fprintf(stderr, "mGen 2 could not save the cache: series=%d scores=%d\n", series.error, score_error);
            result = EPOCH_FAILED;
        }
    }
    mgen_verdict_close(metrics.verdict_cache);
    mvgp_learning_close(metrics.learning, !resetting && result != EPOCH_FAILED);
    mgen_rejection_close(&metrics.final_stats);
    gp_discovery_close(metrics.discovery);
    json_object_put(metrics.persistence);
    free(snapshot);
    return result;
}

static bool number_value(json_object *object, double *target)
{
    if(!json_object_is_type(object, json_type_int) && !json_object_is_type(object, json_type_double))
        return false;
    *target = json_object_get_double(object);
    return isfinite(*target);
}

static int pareto(void)
{
    json_object *values = json_object_from_fd(STDIN_FILENO);
    size_t count = json_object_is_type(values, json_type_array) ? json_object_array_length(values) : 0;
    if(!count || count > 2 * GP_POPULATION) {
        json_object_put(values);
        return EXIT_FAILURE;
    }
    GpIndividual items[2 * GP_POPULATION] = {0};
    for(size_t i = 0; i < count; i++) {
        json_object *triple = json_object_array_get_idx(values, i);
        double nodes;
        if(!json_object_is_type(triple, json_type_array) || json_object_array_length(triple) != 3 ||
            !number_value(json_object_array_get_idx(triple, 0), &items[i].profit) ||
            !number_value(json_object_array_get_idx(triple, 1), &items[i].drawdown) ||
            !number_value(json_object_array_get_idx(triple, 2), &nodes) ||
            nodes < 0 || nodes > UINT_MAX || trunc(nodes) != nodes) {
            json_object_put(values);
            return EXIT_FAILURE;
        }
        items[i].complexity = (unsigned int)nodes;
        items[i].scored = true;
    }
    json_object_put(values);
    if(!gp_rank(items, count)) return EXIT_FAILURE;
    json_object *ranks = json_object_new_array_ext((int)count);
    for(size_t i = 0; i < count; i++) json_object_array_add(ranks, json_object_new_int((int)items[i].rank));
    puts(json_object_to_json_string_ext(ranks, JSON_C_TO_STRING_PLAIN));
    json_object_put(ranks);
    return EXIT_SUCCESS;
}

static int refit_fold(const char *input, const char *minutes, const char *hourly, const char *output)
{
    json_object *job = json_object_from_file(input);
    GpContract contract;
    json_object *seed = json_object_object_get(job, "seed"), *steps = json_object_object_get(job, "generations");
    json_object *threads = json_object_object_get(job, "threads");
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    bool valid = job && gp_refit_contract(job, "mgen2", &contract,false) && json_object_is_type(seed, json_type_int) &&
        json_object_get_int64(seed) >= 0 && json_object_is_type(steps, json_type_int) && json_object_get_int64(steps) > 0 &&
        json_object_is_type(threads, json_type_int) && json_object_get_int64(threads) > 0 && json_object_get_int64(threads) <= cpus;
    FoldRefit fit = {.input = input, .output = output, .seed = json_object_get_uint64(seed),
                     .generations = json_object_get_uint64(steps)};
    size_t fixed = json_object_get_uint64(threads);
    json_object_put(job);
    char work[PATH_MAX];
    if(!valid || !scoped_path(work, output, "search-state") || mkdir(work, 0700)) return EXIT_FAILURE;
    if(!contract.historical_count) {
        fprintf(stderr, "No contractual development year has closed on this prefix.\n");
        return gp_refit_selection(output, input, NULL, 0, NULL, 0, 0,NULL) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    GpMarket market = {0};
    Pool pool = {0};
    if(!gp_load_market_with_hourly(&contract, minutes, hourly, &market)) return EXIT_FAILURE;
    int status = EPOCH_FAILED;
    if(create_pool(&pool, fixed)) {
        status = run_epoch(&pool, NULL, contract.signal_seconds == 60 ? minutes : hourly, work, &contract, &market, &fit);
        destroy_pool(&pool);
    }
    gp_close_market(&market);
    return status == EPOCH_DONE ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(int argc, char **argv)
{
    if(argc != 6) {
        fprintf(stderr, "Usage: %s CONTRACT EXECUTION_ARCHIVE SIGNAL_ARCHIVE STATE_DIRECTORY WORKER_CONFIG\n", engine_id);
        return EXIT_FAILURE;
    }
    MgenWorkerRpc client;
    host_config_path = argv[5];
    if(!mvgp_worker_config_load(host_config_path, argv[4])) return EXIT_FAILURE;
    const char *token = mvgp_worker_config.token;
    worker_instance = mvgp_worker_config.worker_id;
    const unsigned engine = MVGP_WIRE_ENGINE;
    const struct sigaction reload = {.sa_handler = request_host_config_reload, .sa_flags = SA_RESTART};
    if(sigaction(SIGHUP, &reload, NULL) < 0) {
        perror("mvGP could not install the reload handler");
        return EXIT_FAILURE;
    }
    unsigned int compute_limit;
    if(!read_host_config(&host_indicator_limit, &host_snapshot_limit, &compute_limit)) return EXIT_FAILURE;
    apply_host_gpu_limit(compute_limit);
    if(host_compute_limit) fprintf(stderr, "mvGP host compute_limit_pct=%u\n", host_compute_limit);
    lab_cache_set_host_indicator_limit(host_indicator_limit);
    lab_cache_set_host_snapshot_limit(host_snapshot_limit);
    char lock_path[PATH_MAX];
    if(!mgen_worker_rpc_init(&client, engine, token) ||
       !scoped_path(lock_path, argv[4], "worker.lock")) {
        fprintf(stderr, "%s service configuration is invalid\n", engine_name);
        return EXIT_FAILURE;
    }
    umask(077);
    int lock = open(lock_path, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if(lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "mGen 2 state already has a writer or cannot be opened\n");
        if(lock >= 0) close(lock);
        return EXIT_FAILURE;
    }
    const struct sigaction action = {.sa_handler = stop, .sa_flags = SA_RESTART};
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    if(!mvgp_gpu_start(false)) {
        close(lock);
        return EXIT_FAILURE;
    }
    Pool pool = {0};
    if(!create_pool(&pool, 0)) {
        fprintf(stderr, "%s could not start the CPU worker pool\n", engine_name);
        mvgp_gpu_stop();
        close(lock);
        return EXIT_FAILURE;
    }

    const char *manifest = argv[1], *archive = argv[2], *hourly = argv[3];
    GpContract contract;
    GpMarket market = {0};
    int state = EPOCH_FAILED;
    if(!gp_load_contract(manifest, &contract) || strcmp(contract.engine_id, engine_id)) {
        fprintf(stderr, "%s cannot load the installed strategy contract\n", engine_name);
    } else if(!mgen_rule_counters_start(engine_id, token, contract.generation, contract.experiment_manifest_sha)) {
        fprintf(stderr, "%s could not authorize development history\n", engine_name);
    } else {
        if(gp_load_market_with_hourly(&contract, archive, hourly, &market)) {
            if(!lab_cache_start_cpu_budget(false)) fprintf(stderr, "mvGP could not measure the RAM budget\n");
            else if(!mvgp_final_start(&contract, &market)) fprintf(stderr, "mvGP could not start embedded final validation\n");
            else
                state = run_epoch(&pool, &client, contract.signal_seconds == 60 ? archive : hourly, argv[4], &contract, &market, NULL);
            gp_close_market(&market);
        } else {
            fprintf(stderr, "%s cannot load the verified price archive\n", engine_name);
        }
        mgen_rule_counters_stop();
    }
    destroy_pool(&pool);
    mvgp_gpu_stop();
    close(lock);
    return state == EPOCH_FAILED ? EXIT_FAILURE : EXIT_SUCCESS;
}
