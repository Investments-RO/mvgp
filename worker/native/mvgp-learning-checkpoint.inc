enum { CHECKPOINT_FITS = 2 + 2 * MVGP_LEARNING_LANE_COUNT };

static const char checkpoint_magic[8] = "MVGPL010";
static const char checkpoint_target[] = "mvgp-proposal-learning/conditions+dev+ptl/1";
static const char checkpoint_magic_v9[8] = "MVGPL009";
static const char checkpoint_magic_v8[8] = "MVGPL008";
static const char positives_magic[8] = "MVGPOS01";
static const char checkpoint_target_v8[] = "mvgp-proposal-learning/dev+ptl/1";

typedef struct {
    char magic[sizeof(checkpoint_magic)], generation[37], evaluation_context[65], target[sizeof(checkpoint_target)];
    uint32_t features, rows, retained_rows;
} CheckpointIdentity;

typedef struct {
    uint64_t device, inode;
    int64_t seconds, nanoseconds;
} CheckpointFile;

typedef struct {
    CheckpointIdentity identity;
    CheckpointFile base;
} PositiveCheckpoint;

typedef struct {
    char magic[sizeof(checkpoint_magic_v8)], generation[37], evaluation_context[65], target[sizeof(checkpoint_target_v8)];
    uint32_t features, rows, retained_rows;
} CheckpointIdentityV8;

typedef struct {
    double promotion_precision, confidence;
    uint32_t samples, cuda, target;
} CheckpointScores;

typedef struct {
    CheckpointScores scores;
    uint32_t folds[FOLD_COUNT];
} CheckpointValidation;

typedef struct {
    uint64_t active, challenger, last_version;
    TrialLane current, last;
    uint32_t last_state;
} CheckpointLane;

typedef struct {
    uint64_t observed, last_trained, versions, measured_version, latest;
    uint32_t fits, training_state, folds[FOLD_COUNT];
    CheckpointValidation measured;
    CheckpointLane lanes[MVGP_LEARNING_LANE_COUNT];
} CheckpointState;

typedef struct {
    uint64_t version;
    uint32_t kind, features, trees, nodes, condition_bytes;
    double base_score;
    CheckpointValidation validation;
} CheckpointFit;

typedef struct {
    uint32_t pairs;
    TrialArm control, guided;
} TrialLaneV8;

typedef struct {
    uint64_t active, challenger, last_version;
    TrialLaneV8 current, last;
    uint32_t last_state;
} CheckpointLaneV8;

typedef struct {
    uint64_t observed, last_trained, versions, measured_version, latest;
    uint32_t fits, training_state, folds[FOLD_COUNT];
    CheckpointValidation measured;
    CheckpointLaneV8 lanes[MVGP_LEARNING_LANE_COUNT];
} CheckpointStateV8;

typedef struct {
    uint64_t version;
    uint32_t trees, nodes;
    double base_score;
    CheckpointValidation validation;
} CheckpointFitV8;

typedef struct {
    double features[MVGP_PREDICTION_BASE_FEATURES];
    uint64_t parent, parent_family, genome, outcomes;
} ObservationV8;

static const char *const saved_training_states[] = {
    NULL, "waiting", "evaluated", "no_selection_lift", "insufficient_independent_sample", "training_failed"
};

static CheckpointValidation checkpoint_validation(Validation validation)
{
    CheckpointValidation result = {.scores = {validation.promotion_precision, validation.confidence,
                                              (uint32_t)validation.samples, validation.cuda, validation.target}};
    for(size_t i = 0; i < FOLD_COUNT; i++) result.folds[i] = (uint32_t)validation.fold_rows[i];
    return result;
}

static bool valid_checkpoint_folds(const uint32_t folds[FOLD_COUNT])
{
    const uint64_t held_out = (uint64_t)folds[FOLD_PROMOTION] + folds[FOLD_CONFIDENCE];
    return held_out <= BUFFER_ROWS + RETAINED_BLOCKS &&
           folds[FOLD_TRAINING] + held_out <= BUFFER_ROWS + RETAINED_POSITIVES + RETAINED_BLOCKS;
}

static bool restore_validation(CheckpointValidation saved, Validation *result)
{
    const CheckpointScores *s = &saved.scores;
    const size_t max_samples = BUFFER_ROWS + (s->target == LEARNING_CONDITIONS ? RETAINED_BLOCKS : 0);
    if(!(s->promotion_precision >= 0 && s->promotion_precision <= 100 && s->confidence >= 0 && s->confidence <= 100) ||
       s->samples > max_samples || s->cuda > 1 || s->target >= LEARNING_TARGET_COUNT ||
       !valid_checkpoint_folds(saved.folds)) return false;
    *result = (Validation){.promotion_precision = s->promotion_precision, .confidence = s->confidence,
                           .samples = s->samples, .cuda = s->cuda != 0, .target = (enum LearningTarget)s->target};
    for(size_t i = 0; i < FOLD_COUNT; i++) result->fold_rows[i] = saved.folds[i];
    return true;
}

static ModelFit *read_checkpoint_fit(FILE *source, const CheckpointFit *saved)
{
    Validation validation;
    if(!saved->version || (saved->kind != 1 && saved->kind != 2) ||
       !restore_validation(saved->validation, &validation) || !validation.samples) return NULL;
    MvgpLearningModel *bundle = calloc(1, sizeof(*bundle));
    if(!bundle) return NULL;
    if(saved->kind == 2) {
        if(validation.target != LEARNING_CONDITIONS || saved->features || saved->trees || saved->nodes || saved->base_score != 0 ||
           !saved->condition_bytes || saved->condition_bytes > 2 * 1024 * 1024) {
            free_learning_model(bundle);
            return NULL;
        }
        void *data = malloc(saved->condition_bytes);
        if(data && fread(data, saved->condition_bytes, 1, source) == 1)
            bundle->conditions = mvgp_prediction_unpack(data, saved->condition_bytes);
        free(data);
        ModelFit *fit = bundle->conditions && mvgp_prediction_scoring_mask(bundle->conditions) ?
            new_fit(bundle, validation, saved->version) : NULL;
        if(!fit) free_learning_model(bundle);
        return fit;
    }
    if(validation.target == LEARNING_CONDITIONS || saved->features != MVGP_PREDICTION_BASE_FEATURES ||
       saved->condition_bytes || !saved->trees ||
       saved->trees > MVGP_BOOST_MAX_ROUNDS || saved->nodes < saved->trees ||
       saved->nodes > saved->trees * ((1u << (MVGP_BOOST_MAX_DEPTH + 1)) - 1) || !isfinite(saved->base_score)) {
        free_learning_model(bundle);
        return NULL;
    }
    MvgpBoostModel *model = calloc(1, sizeof(*model));
    if(!model) { free_learning_model(bundle); return NULL; }
    bundle->legacy = model;
    model->base_score = saved->base_score;
    model->features = saved->features;
    model->trees = saved->trees;
    model->nodes = saved->nodes;
    model->roots = malloc(model->trees * sizeof(*model->roots));
    model->tree = malloc(model->nodes * sizeof(*model->tree));
    bool ok = model->roots && model->tree &&
              fread(model->roots, sizeof(*model->roots), model->trees, source) == model->trees &&
              fread(model->tree, sizeof(*model->tree), model->nodes, source) == model->nodes;
    for(uint32_t i = 0; ok && i < model->trees; i++)
        ok = model->roots[i] < model->nodes && (i ? model->roots[i] > model->roots[i - 1] : model->roots[i] == 0);
    for(uint32_t i = 0; ok && i < model->trees; i++) {
        const uint32_t end = i + 1 < model->trees ? model->roots[i + 1] : model->nodes;
        for(uint32_t j = model->roots[i]; ok && j < end; j++) {
            const MvgpBoostNode *node = &model->tree[j];
            if(node->feature == UINT32_MAX) ok = isfinite(node->value);
            else ok = node->feature < model->features && node->left > j && node->right > node->left &&
                      node->right < end && node->missing_left <= 1 && (isfinite(node->value) || node->value == INFINITY);
        }
    }
    ModelFit *fit = ok ? new_fit(bundle, validation, saved->version) : NULL;
    if(!fit) free_learning_model(bundle);
    return fit;
}

static ModelFit *checkpoint_fit_by_version(ModelFit *const *fits, size_t count, uint64_t version)
{
    for(size_t i = 0; i < count; i++)
        if(fits[i]->version == version) return fits[i];
    return NULL;
}

static bool valid_checkpoint_counts(TrialLane lane)
{
    return lane.pairs <= TRIAL_PAIRS_PER_LANE && lane.control.final_passed <= lane.control.local_passed &&
           lane.control.local_passed <= lane.pairs && lane.guided.final_passed <= lane.guided.local_passed &&
           lane.guided.local_passed <= lane.pairs && lane.progress_compared <= lane.pairs &&
           lane.control_progress <= lane.progress_compared && lane.guided_progress <= lane.progress_compared &&
           (uint64_t)lane.control_progress + lane.guided_progress <= lane.progress_compared;
}

static bool valid_checkpoint_observation(const Observation *observation, bool retained)
{
    const uint64_t known = OBS_LOCAL_KNOWN;
    const uint64_t settled = known | OBS_LOCAL_PASSED | OBS_FINAL_KNOWN;
    const uint64_t positive = settled | OBS_FINAL_PASSED;
    const uint64_t outcomes = observation->outcomes;
    if(retained ? outcomes != positive :
       (outcomes != 0 && outcomes != (known | OBS_LOCAL_PASSED) && outcomes != (known | OBS_FINAL_KNOWN) &&
        outcomes != settled && outcomes != positive)) return false;
    const MvgpConditionVector *vector = &observation->conditions;
    const uint64_t mask = (UINT64_C(1) << MVGP_CONDITIONS) - 1;
    if(((vector->active | vector->known | vector->passed | vector->exact) & ~mask) ||
       (vector->passed & ~vector->known)) return false;
    for(size_t i = 0; i < MVGP_LEARNING_FEATURES; i++)
        if(!isfinite(observation->row.features[i]) && !isnan(observation->row.features[i])) return false;
    for(unsigned i = 0; i < MVGP_CONDITIONS; i++) {
        const uint64_t bit = UINT64_C(1) << i;
        if((vector->exact & bit) && !isfinite(vector->margin[i])) return false;
        if((vector->known & bit) && !isfinite(vector->margin[i]) && !isnan(vector->margin[i])) return false;
    }
    return true;
}

static bool valid_broad_counts(BroadCounts counts)
{
    return counts.final_passed <= counts.local_passed && counts.local_passed <= counts.reviewed;
}

static bool valid_broad_checkpoint(const BroadSkip *broad, const CheckpointState *saved)
{
    const uint64_t active = saved->lanes[MVGP_LEARNING_BROAD].active;
    if(broad->stage > BROAD_OBSERVED || broad->calibrated > TRIAL_PAIRS_PER_LANE ||
       broad->pairs > TRIAL_PAIRS_PER_LANE || broad->no_alternate > broad->pairs ||
       broad->identical > broad->pairs - broad->no_alternate || broad->pending_ns > broad->overhead_ns ||
       broad->passive > 1 || broad->target >= LEARNING_TARGET_COUNT ||
       broad->version > saved->versions || !valid_broad_counts(broad->shadow) ||
       !valid_broad_counts(broad->used) || !valid_broad_counts(broad->audit) ||
       broad->shadow.reviewed > TRIAL_PAIRS_PER_LANE || broad->shadow.reviewed > broad->shadow_marked) return false;
    if(broad->stage == BROAD_WAITING) return !broad->version && !active && !broad->passive && !broad->pairs;
    if(!broad->version || (broad->passive ? active != 0 : broad->version != active)) return false;
    for(size_t i = 0; i < broad->calibrated; i++) if(!isfinite(broad->scores[i])) return false;
    if(broad->stage == BROAD_CALIBRATING) return broad->calibrated < TRIAL_PAIRS_PER_LANE && !broad->pairs;
    if(broad->calibrated != TRIAL_PAIRS_PER_LANE) return false;
    const double cutoff = broad->scores[BROAD_LOW_SCORES - 1];
    uint32_t below = 0, tied = 0;
    for(size_t i = 0; i < broad->calibrated; i++) {
        if(i && broad->scores[i] < broad->scores[i - 1]) return false;
        below += broad->scores[i] < cutoff;
        tied += broad->scores[i] == cutoff;
    }
    if(broad->cutoff_ties != tied || broad->cutoff_take != BROAD_LOW_SCORES - below) return false;
    if(broad->stage == BROAD_SHADOW) return broad->shadow.reviewed < TRIAL_PAIRS_PER_LANE && !broad->pairs;
    if(broad->shadow.reviewed != TRIAL_PAIRS_PER_LANE) return false;
    if(broad->passive) return broad->stage == BROAD_OBSERVED && !broad->pairs;
    if(broad->stage == BROAD_OBSERVED) return false;
    uint64_t previous[2] = {0, 0};
    for(size_t i = 0; i < broad->pairs; i++) {
        const BroadPair *row = &broad->history[i];
        if(row->local_mask > 3 || (row->final_mask & ~row->local_mask)) return false;
        for(unsigned arm = 0; arm < 2; arm++) {
            if(row->end_ns[arm] <= previous[arm]) return false;
            previous[arm] = row->end_ns[arm];
        }
    }
    if(broad->stage == BROAD_ACTIVE) return broad_wins(broad);
    return broad->stage != BROAD_RETAINED || !broad_wins(broad);
}

static TrialLane migrate_trial_v8(TrialLaneV8 trial)
{
    return (TrialLane){.pairs = trial.pairs, .control = trial.control, .guided = trial.guided};
}

static bool read_checkpoint_state(FILE *source, CheckpointState *saved, bool legacy)
{
    if(!legacy) return fread(saved, sizeof(*saved), 1, source) == 1;
    CheckpointStateV8 old;
    if(fread(&old, sizeof(old), 1, source) != 1 || old.measured.scores.target > LEARNING_LOCAL) return false;
    *saved = (CheckpointState){.observed = old.observed, .last_trained = old.last_trained, .versions = old.versions,
                              .measured_version = old.measured_version, .latest = old.latest, .fits = old.fits,
                              .training_state = old.training_state, .measured = old.measured};
    memcpy(saved->folds, old.folds, sizeof(saved->folds));
    for(size_t i = 0; i < MVGP_LEARNING_LANE_COUNT; i++) {
        const CheckpointLaneV8 *from = &old.lanes[i];
        saved->lanes[i] = (CheckpointLane){.active = from->active, .challenger = from->challenger,
            .last_version = from->last_version, .current = migrate_trial_v8(from->current),
            .last = migrate_trial_v8(from->last), .last_state = from->last_state};
    }
    return true;
}

static bool read_checkpoint_fit_header(FILE *source, CheckpointFit *fit, bool legacy)
{
    if(!legacy) return fread(fit, sizeof(*fit), 1, source) == 1;
    CheckpointFitV8 old;
    if(fread(&old, sizeof(old), 1, source) != 1 || old.validation.scores.target > LEARNING_LOCAL) return false;
    *fit = (CheckpointFit){.version = old.version, .kind = 1, .features = MVGP_PREDICTION_BASE_FEATURES,
        .trees = old.trees, .nodes = old.nodes, .base_score = old.base_score, .validation = old.validation};
    return true;
}

static bool read_checkpoint_rows(FILE *source, Observation *rows, size_t count, bool retained, bool legacy)
{
    if(!legacy && fread(rows, sizeof(*rows), count, source) != count) return false;
    for(size_t i = 0; i < count; i++) {
        if(legacy) {
            ObservationV8 old;
            if(fread(&old, sizeof(old), 1, source) != 1 || old.outcomes > (OBS_LOCAL_PASSED | OBS_FINAL_KNOWN | OBS_FINAL_PASSED))
                return false;
            rows[i] = (Observation){.row = mvgp_learning_expand_legacy_row(old.features, old.parent, old.parent_family),
                .genome = old.genome, .outcomes = old.outcomes | OBS_LOCAL_KNOWN};
        }
        if(!valid_checkpoint_observation(&rows[i], retained)) return false;
    }
    return true;
}

static bool restore_checkpoint(FILE *source, const CheckpointIdentity *identity, MvgpLearning *learning,
                               bool legacy, bool has_blocks)
{
    CheckpointState saved = {0};
    BroadSkip broad = {0};
    ModelFit *fits[CHECKPOINT_FITS] = {0};
    size_t count = 0;
    bool ok = read_checkpoint_state(source, &saved, legacy) && saved.fits <= CHECKPOINT_FITS &&
              fread(&broad, sizeof(broad), 1, source) == 1 &&
              (!legacy || broad.target <= LEARNING_LOCAL) && valid_broad_checkpoint(&broad, &saved);
    while(ok && count < saved.fits) {
        CheckpointFit fit;
        ok = read_checkpoint_fit_header(source, &fit, legacy) && fit.version <= saved.versions &&
             !checkpoint_fit_by_version(fits, count, fit.version) && (fits[count] = read_checkpoint_fit(source, &fit));
        if(ok) count++;
    }
    Validation measured;
    ok = ok && saved.observed >= identity->rows &&
         saved.last_trained <= saved.observed &&
         saved.measured_version <= saved.versions &&
         saved.training_state < sizeof(saved_training_states) / sizeof(saved_training_states[0]) &&
         valid_checkpoint_folds(saved.folds) && restore_validation(saved.measured, &measured);
    ModelFit *latest = checkpoint_fit_by_version(fits, count, saved.latest);
    ok = ok && (!saved.latest || latest);
    ModelFit *broad_fit = checkpoint_fit_by_version(fits, count, broad.version);
    ok = ok && (!broad.version || (broad_fit && broad_fit->validation.target == broad.target));
    ModelFit *passive = broad.passive ? broad_fit : NULL;
    for(size_t i = 0; ok && i < MVGP_LEARNING_LANE_COUNT; i++) {
        const CheckpointLane *lane = &saved.lanes[i];
        const bool completed = lane->last_state == TRIAL_PROMOTED || lane->last_state == TRIAL_RETAINED ||
                               lane->last_state == TRIAL_REJECTED;
        ok = (!lane->active || checkpoint_fit_by_version(fits, count, lane->active)) &&
             (!lane->challenger || checkpoint_fit_by_version(fits, count, lane->challenger)) &&
             (lane->challenger ? lane->challenger > lane->last_version && lane->challenger > lane->active : !lane->current.pairs) &&
             valid_checkpoint_counts(lane->current) && valid_checkpoint_counts(lane->last) &&
             (completed ? lane->last_version && lane->last_version <= saved.versions && lane->last.pairs == TRIAL_PAIRS_PER_LANE
                        : lane->last_state == TRIAL_WAITING && !lane->last_version && !lane->last.pairs);
    }
    if(ok) ok = read_checkpoint_rows(source, learning->ring, identity->rows, false, legacy) &&
                read_checkpoint_rows(source, learning->retained, identity->retained_rows, true, legacy);
    uint32_t blocks_count = 0;
    if(ok && has_blocks) {
        ok = fread(&blocks_count, sizeof(blocks_count), 1, source) == 1 && blocks_count <= RETAINED_BLOCKS &&
             read_checkpoint_rows(source, learning->blocks, blocks_count, false, false);
        for(size_t i = 0; ok && i < blocks_count; i++) {
            const Observation *record = &learning->blocks[i];
            const MvgpConditionVector *conditions = &record->conditions;
            ok = !record->outcomes && conditions->active == blocks_condition && conditions->exact == blocks_condition &&
                 !(conditions->known & ~blocks_condition);
        }
    }
    if(ok) ok = fgetc(source) == EOF && !ferror(source);
    if(ok) {
        learning->broad = broad;
        set_fit(&learning->broad_passive, passive);
        set_fit(&learning->latest, latest);
        for(size_t i = 0; i < MVGP_LEARNING_LANE_COUNT; i++) {
            LearningLane *lane = &learning->lanes[i];
            const CheckpointLane *from = &saved.lanes[i];
            set_fit(&lane->active, checkpoint_fit_by_version(fits, count, from->active));
            set_fit(&lane->challenger, checkpoint_fit_by_version(fits, count, from->challenger));
            lane->current = from->current;
            lane->last = from->last;
            lane->last_state = (enum TrialState)from->last_state;
            lane->last_version = from->last_version;
        }
        learning->training_state = saved_training_states[saved.training_state];
        learning->measured_validation = measured;
        learning->measured_version = saved.measured_version;
        learning->versions = saved.versions;
        learning->observed = saved.observed;
        learning->last_trained = saved.last_trained;
        learning->count = learning->restored_rows = identity->rows;
        learning->head = identity->rows % BUFFER_ROWS;
        learning->retained_count = identity->retained_rows;
        learning->retained_head = identity->retained_rows % RETAINED_POSITIVES;
        learning->blocks_count = blocks_count;
        learning->blocks_head = blocks_count % RETAINED_BLOCKS;
        for(size_t i = 0; i < blocks_count; i++) learning->block_genomes[i] = learning->blocks[i].genome;
        if(!has_blocks) {
            for(size_t i = 0; i < learning->count; i++) {
                const Observation *record = &learning->ring[i];
                retain_exact_blocks(learning, &record->row, record->genome, &record->conditions);
            }
        }
        for(size_t i = 0; i < FOLD_COUNT; i++) learning->fold_rows[i] = saved.folds[i];
        if(legacy) learning->dirty = learning->round_changed = true;
    }
    for(size_t i = 0; i < count; i++) release_fit(fits[i]);
    return ok;
}

static void load_checkpoint(MvgpLearning *learning)
{
    FILE *source = mgen_cache_fopen(learning->checkpoint);
    if(!source) {
        if(errno != ENOENT) fprintf(stderr, "mvGP could not read the proposal learning checkpoint: %s\n", strerror(errno));
        return;
    }
    CheckpointIdentity identity = {0};
    char magic[sizeof(checkpoint_magic)];
    bool ok = fread(magic, sizeof(magic), 1, source) == 1;
    const bool legacy = ok && !memcmp(magic, checkpoint_magic_v8, sizeof(magic));
    const bool current = ok && !memcmp(magic, checkpoint_magic, sizeof(magic));
    const bool prior = ok && !memcmp(magic, checkpoint_magic_v9, sizeof(magic));
    bool target_matches = false;
    if(legacy) {
        CheckpointIdentityV8 old;
        ok = fread((unsigned char *)&old + sizeof(magic), sizeof(old) - sizeof(magic), 1, source) == 1;
        if(ok) {
            identity.rows = old.rows;
            identity.retained_rows = old.retained_rows;
            memcpy(identity.generation, old.generation, sizeof(identity.generation));
            memcpy(identity.evaluation_context, old.evaluation_context, sizeof(identity.evaluation_context));
            target_matches = old.features == MVGP_PREDICTION_BASE_FEATURES &&
                             !memcmp(old.target, checkpoint_target_v8, sizeof(old.target));
        }
    } else if(current || prior) {
        ok = fread((unsigned char *)&identity + sizeof(magic), sizeof(identity) - sizeof(magic), 1, source) == 1;
        target_matches = ok && identity.features == MVGP_LEARNING_FEATURES &&
                         !memcmp(identity.target, checkpoint_target, sizeof(identity.target));
    }
    if(ok && (!target_matches || memcmp(identity.generation, learning->generation, sizeof(identity.generation)) ||
              memcmp(identity.evaluation_context, learning->evaluation_context, sizeof(identity.evaluation_context)))) {
        fclose(source);
        fprintf(stderr, "mvGP proposal learning checkpoint is incompatible with the current evaluation and target\n");
        return;
    }
    if(ok) ok = identity.rows <= BUFFER_ROWS && identity.retained_rows <= RETAINED_POSITIVES &&
                 restore_checkpoint(source, &identity, learning, legacy, current);
    if(fclose(source) || !ok) fprintf(stderr, "mvGP proposal learning checkpoint is invalid\n");
}

static uint64_t register_checkpoint_fit(ModelFit *fits[CHECKPOINT_FITS], uint32_t *count, ModelFit *fit)
{
    if(!fit) return 0;
    if(!checkpoint_fit_by_version(fits, *count, fit->version)) fits[(*count)++] = fit;
    return fit->version;
}

static void append_checkpoint_bytes(unsigned char **next, const void *data, size_t bytes)
{
    memcpy(*next, data, bytes);
    *next += bytes;
}

static void append_checkpoint_rows(unsigned char **next, const Observation *rows, size_t capacity,
                                   size_t head, size_t count)
{
    const size_t start = (head + capacity - count) % capacity;
    const size_t first = capacity - start < count ? capacity - start : count;
    append_checkpoint_bytes(next, rows + start, first * sizeof(*rows));
    append_checkpoint_bytes(next, rows, (count - first) * sizeof(*rows));
}

static bool checkpoint_file(const char *path, CheckpointFile *file)
{
    struct stat status;
    *file = (CheckpointFile){0};
    if(stat(path, &status)) return errno == ENOENT;
    *file = (CheckpointFile){status.st_dev, status.st_ino, status.st_mtim.tv_sec, status.st_mtim.tv_nsec};
    return true;
}

static void load_checkpoint_positives(MvgpLearning *learning)
{
    FILE *source = mgen_cache_fopen(learning->positive_checkpoint);
    if(!source) {
        if(errno != ENOENT) fprintf(stderr, "mvGP could not read the proposal outcomes: %s\n", strerror(errno));
        return;
    }
    PositiveCheckpoint saved;
    if(fread(&saved, sizeof(saved), 1, source) != 1) {
        fclose(source);
        fprintf(stderr, "mvGP proposal outcomes checkpoint is invalid\n");
        return;
    }
    CheckpointFile current;
    const CheckpointIdentity *id = &saved.identity;
    if(!checkpoint_file(learning->checkpoint, &current) || memcmp(&saved.base, &current, sizeof(current)) ||
       memcmp(id->generation, learning->generation, sizeof(id->generation)) ||
       memcmp(id->evaluation_context, learning->evaluation_context, sizeof(id->evaluation_context))) {
        fclose(source);
        return;
    }
    const size_t count = id->retained_rows;
    Observation *rows = count && count <= RETAINED_POSITIVES ? malloc(count * sizeof(*rows)) : NULL;
    const bool ok = rows && !memcmp(id->magic, positives_magic, sizeof(id->magic)) &&
                    id->features == MVGP_LEARNING_FEATURES && !id->rows &&
                    !memcmp(id->target, checkpoint_target, sizeof(id->target)) &&
                    read_checkpoint_rows(source, rows, count, true, false) &&
                    fgetc(source) == EOF && !ferror(source);
    if(!fclose(source) && ok) {
        memcpy(learning->retained, rows, count * sizeof(*rows));
        learning->retained_count = count;
        learning->retained_head = count % RETAINED_POSITIVES;
        learning->dirty = true;
    } else fprintf(stderr, "mvGP proposal outcomes checkpoint is invalid\n");
    free(rows);
}

static bool save_checkpoint_positives(const MvgpLearning *learning)
{
    if(!learning->retained_count) return true;
    PositiveCheckpoint saved = {.identity = {.features = MVGP_LEARNING_FEATURES,
                                             .retained_rows = (uint32_t)learning->retained_count}};
    if(!checkpoint_file(learning->checkpoint, &saved.base)) return false;
    memcpy(saved.identity.magic, positives_magic, sizeof(saved.identity.magic));
    memcpy(saved.identity.generation, learning->generation, sizeof(saved.identity.generation));
    memcpy(saved.identity.evaluation_context, learning->evaluation_context, sizeof(saved.identity.evaluation_context));
    memcpy(saved.identity.target, checkpoint_target, sizeof(saved.identity.target));
    const size_t size = sizeof(saved) + learning->retained_count * sizeof(Observation);
    unsigned char *data = malloc(size);
    if(!data) return false;
    unsigned char *next = data;
    append_checkpoint_bytes(&next, &saved, sizeof(saved));
    append_checkpoint_rows(&next, learning->retained, RETAINED_POSITIVES, learning->retained_head, learning->retained_count);
    const bool ok = gp_write_cache_atomic(learning->positive_checkpoint, data, size);
    free(data);
    if(!ok) fprintf(stderr, "mvGP could not write the proposal outcomes checkpoint\n");
    return ok;
}

static bool save_checkpoint(const MvgpLearning *learning)
{
    CheckpointIdentity identity = {.features = MVGP_LEARNING_FEATURES, .rows = (uint32_t)learning->count,
                                   .retained_rows = (uint32_t)learning->retained_count};
    memcpy(identity.magic, checkpoint_magic, sizeof(identity.magic));
    memcpy(identity.generation, learning->generation, sizeof(identity.generation));
    memcpy(identity.evaluation_context, learning->evaluation_context, sizeof(identity.evaluation_context));
    memcpy(identity.target, checkpoint_target, sizeof(identity.target));
    CheckpointState saved = {.observed = learning->observed, .last_trained = learning->last_trained,
                             .versions = learning->versions, .measured_version = learning->measured_version,
                             .measured = checkpoint_validation(learning->measured_validation)};
    for(size_t i = 1; learning->training_state && i < sizeof(saved_training_states) / sizeof(saved_training_states[0]); i++)
        if(!strcmp(learning->training_state, saved_training_states[i])) saved.training_state = (uint32_t)i;
    for(size_t i = 0; i < FOLD_COUNT; i++) saved.folds[i] = (uint32_t)learning->fold_rows[i];
    ModelFit *fits[CHECKPOINT_FITS] = {0};
    saved.latest = register_checkpoint_fit(fits, &saved.fits, learning->latest);
    register_checkpoint_fit(fits, &saved.fits, learning->broad_passive);
    for(size_t i = 0; i < MVGP_LEARNING_LANE_COUNT; i++) {
        const LearningLane *lane = &learning->lanes[i];
        CheckpointLane *to = &saved.lanes[i];
        to->active = register_checkpoint_fit(fits, &saved.fits, lane->active);
        to->challenger = register_checkpoint_fit(fits, &saved.fits, lane->challenger);
        to->current = lane->current;
        to->last = lane->last;
        to->last_version = lane->last_version;
        to->last_state = (uint32_t)lane->last_state;
    }
    const uint32_t blocks_count = (uint32_t)learning->blocks_count;
    size_t bytes = sizeof(identity) + sizeof(saved) + sizeof(learning->broad) + sizeof(blocks_count) +
                   (learning->count + learning->retained_count + blocks_count) * sizeof(Observation);
    for(size_t i = 0; i < saved.fits; i++) {
        const MvgpLearningModel *bundle = fits[i]->model;
        if(!bundle || (bundle->legacy != NULL) == (bundle->conditions != NULL)) return false;
        if(bundle->conditions) {
            const size_t condition_bytes = mvgp_prediction_bytes(bundle->conditions);
            if(!condition_bytes || condition_bytes > 2 * 1024 * 1024 ||
               fits[i]->validation.target != LEARNING_CONDITIONS) return false;
            bytes += sizeof(CheckpointFit) + condition_bytes;
        } else {
            const MvgpBoostModel *model = bundle->legacy;
            if(fits[i]->validation.target == LEARNING_CONDITIONS || model->features != MVGP_PREDICTION_BASE_FEATURES) return false;
            bytes += sizeof(CheckpointFit) + model->trees * sizeof(*model->roots) + model->nodes * sizeof(*model->tree);
        }
    }
    unsigned char *data = malloc(bytes);
    if(!data) return false;
    unsigned char *next = data;
    append_checkpoint_bytes(&next, &identity, sizeof(identity));
    append_checkpoint_bytes(&next, &saved, sizeof(saved));
    append_checkpoint_bytes(&next, &learning->broad, sizeof(learning->broad));
    for(size_t i = 0; i < saved.fits; i++) {
        const ModelFit *fit = fits[i];
        const MvgpLearningModel *bundle = fit->model;
        CheckpointFit record = {.version = fit->version, .validation = checkpoint_validation(fit->validation)};
        if(bundle->conditions) {
            record.kind = 2;
            record.condition_bytes = (uint32_t)mvgp_prediction_bytes(bundle->conditions);
            append_checkpoint_bytes(&next, &record, sizeof(record));
            if(!mvgp_prediction_pack(bundle->conditions, next, record.condition_bytes)) { free(data); return false; }
            next += record.condition_bytes;
        } else {
            const MvgpBoostModel *model = bundle->legacy;
            record.kind = 1;
            record.features = model->features;
            record.trees = model->trees;
            record.nodes = model->nodes;
            record.base_score = model->base_score;
            append_checkpoint_bytes(&next, &record, sizeof(record));
            append_checkpoint_bytes(&next, model->roots, model->trees * sizeof(*model->roots));
            append_checkpoint_bytes(&next, model->tree, model->nodes * sizeof(*model->tree));
        }
    }
    append_checkpoint_rows(&next, learning->ring, BUFFER_ROWS, learning->head, learning->count);
    append_checkpoint_rows(&next, learning->retained, RETAINED_POSITIVES, learning->retained_head, learning->retained_count);
    append_checkpoint_bytes(&next, &blocks_count, sizeof(blocks_count));
    append_checkpoint_rows(&next, learning->blocks, RETAINED_BLOCKS, learning->blocks_head, blocks_count);
    const bool ok = gp_write_cache_atomic(learning->checkpoint, data, bytes);
    free(data);
    if(!ok) fprintf(stderr, "mvGP could not write the proposal learning checkpoint\n");
    return ok;
}
