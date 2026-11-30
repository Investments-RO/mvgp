#define _GNU_SOURCE
#include "mgen2.h"
#include "mgen-engine.h"
#include "mgen-final-client.h"
#include "mgen-cache-stream.h"
#include "mgen-hints-catalog.h"
#include "lab-monte-carlo.h"
#include "mvgp-worker-config.h"

#include <ctype.h>
#include <sched.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <float.h>
#include <sys/utsname.h>
#include <math.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <stddef.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { HEADER_BYTES = 200, ROW_BYTES = 48, MINUTE = 60, HOUR = 3600, DAY = 86400 };
static const size_t default_cache_bytes = (size_t)100 << 30;

static pthread_mutex_t lineage_lock = PTHREAD_MUTEX_INITIALIZER;
static const char *lineage_directory;
static char lineage_replica[65], lineage_file[PATH_MAX];
static char lineage_engine[6], lineage_generation[37];
static uint64_t lineage_sequence, lineage_dropped;
static int lineage_fd = -1;
static off_t lineage_end;
static bool lineage_io_failed;
static bool lineage_sealed;
static bool lineage_directory_synced;
bool gp_lineage_enabled(void)
{
    return false;
}

static off_t lineage_record_boundary(off_t end)
{
    if(end == lineage_end) return end;
    char chunk[4096];
    for(off_t stop=end;stop>0;) {
        size_t size=stop<(off_t)sizeof(chunk) ? (size_t)stop : sizeof(chunk);
        off_t begin=stop-(off_t)size;
        ssize_t used;
        do used=pread(lineage_fd,chunk,size,begin); while(used<0 && errno==EINTR);
        if(used!=(ssize_t)size) {
            if(used>=0) errno=EIO;
            return -1;
        }
        for(size_t i=size;i>0;i--)
            if(chunk[i-1]=='\n') return begin+(off_t)i;
        stop=begin;
    }
    return 0;
}

uint64_t gp_lineage_write(const GpLineageEvent *e, uint64_t proposal)
{
    if(!gp_lineage_enabled()) return 0;
    if(!e->generation || strlen(e->generation) != 36 ||
       strspn(e->generation, "0123456789abcdefABCDEF-") != 36 ||
       mgen_engine_slot(e->engine) < 0) {
        pthread_mutex_lock(&lineage_lock);
        lineage_dropped++;
        pthread_mutex_unlock(&lineage_lock);
        return 0;
    }
    pthread_mutex_lock(&lineage_lock);
    if(lineage_sealed) { pthread_mutex_unlock(&lineage_lock); return 0; }
    uint64_t seq = ++lineage_sequence;
    bool ok = false, locked = false;
    json_object *row = NULL;
    char path[PATH_MAX];
    int len = snprintf(path, sizeof(path), "%s/%s-%s.jsonl", lineage_directory, e->engine, e->generation);
    if(len < 0 || (size_t)len >= sizeof(path)) goto done;
    if(strcmp(path, lineage_file)) {
        if(lineage_fd >= 0) close(lineage_fd);
        lineage_fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        lineage_end = 0;
        lineage_directory_synced = false;
        lineage_file[0] = 0;
        struct stat st;
        if(lineage_fd < 0) goto done;
        if(fstat(lineage_fd, &st) || !S_ISREG(st.st_mode)) { close(lineage_fd); lineage_fd = -1; goto done; }
        memcpy(lineage_file, path, (size_t)len + 1);
        memcpy(lineage_engine,e->engine,sizeof(lineage_engine));
        memcpy(lineage_generation,e->generation,sizeof(lineage_generation));
    }
    row = json_object_new_object();
    if(!row) goto done;
    char event_id[96], proposal_id[96];
    snprintf(event_id, sizeof(event_id), "%s:%llu", lineage_replica, (unsigned long long)seq);
    snprintf(proposal_id, sizeof(proposal_id), "%s:%llu", lineage_replica, (unsigned long long)(proposal ? proposal : seq));
    struct timespec now;
    if(clock_gettime(CLOCK_REALTIME, &now)) goto done;
    const char *const keys[] = {"schema", "event_id", "proposal_id", "replica_id", "engine_id", "generation",
        "evaluation_context_id", "strategy_id", "strategy_key_kind", "event", "operator", "parent_id", "donor_id",
        "selection", "model", "result", "compiler_key","strategy_sha256","evaluation_key","evaluator_attempt_id","work_id"};
    json_object *proof=e->verdict ? json_object_object_get(e->verdict,"provenance") : NULL;
    json_object *work=e->verdict ? json_object_object_get(e->verdict,"work") : NULL;
    const bool linked=proposal || !strcmp(e->event,"proposed") || !strcmp(e->event,"pending_observed");
    const char *const values[] = {"mgen-lineage/1", event_id, linked ? proposal_id : NULL, lineage_replica, e->engine, e->generation,
        e->context, e->strategy, e->key_kind, e->event, e->operation, e->parent, e->donor, e->selection, e->model,
        e->result, e->compiler_key, proof ? json_object_get_string(json_object_object_get(proof,"strategy_sha256")) : NULL,
        proof ? json_object_get_string(json_object_object_get(proof,"evaluation_key")) : NULL,
        work ? json_object_get_string(json_object_object_get(work,"attempt_id")) : NULL,
        work ? json_object_get_string(json_object_object_get(work,"work_id")) : NULL};
    for(size_t i=0; i<sizeof(keys)/sizeof(*keys); ++i)
        if(values[i] && *values[i]) json_object_object_add(row, keys[i], json_object_new_string(values[i]));
    json_object_object_add(row,"unix_ns",json_object_new_uint64((uint64_t)now.tv_sec * 1000000000 + now.tv_nsec));
    json_object_object_add(row, "study_replica_id", json_object_new_string(e->generation));
    json_object_object_add(row, "process_instance_id", json_object_new_string(lineage_replica));
    const uint64_t numbers[] = {seq, e->cycle, e->trial, e->attempt, e->model_step};
    const char *const names[] = {"logical_sequence","cycle","trial","attempt","model_step"};
    for(size_t i=0; i<sizeof(numbers)/sizeof(*numbers); ++i)
        json_object_object_add(row,names[i],json_object_new_uint64(numbers[i]));
    if(e->observation) json_object_object_add(row,"observation",json_object_get(e->observation));
    if(e->hh_attempt_id && *e->hh_attempt_id) json_object_object_add(row,"hint_attempt",json_object_new_string(e->hh_attempt_id));
    if(e->hh_descriptor) {
        json_object_object_add(row,"descriptor",json_object_get(e->hh_descriptor));
        json_object_object_add(row,"margin_cents",json_object_new_int64(e->hh_margin));
        json_object_object_add(row,"eligible",json_object_new_boolean(e->hh_eligible));
    }
    if(flock(lineage_fd, LOCK_EX)) goto done;
    locked = true;
    off_t end=lseek(lineage_fd,0,SEEK_END);
    if(end<0) goto done;
    off_t start=lineage_record_boundary(end);
    if(start<0) goto done;
    if(start!=end) {
        json_object *lost=json_object_new_uint64((uint64_t)(end-start));
        if(!lost || json_object_object_add(row,"recovered_tail_bytes",lost)) {
            json_object_put(lost);
            goto done;
        }
    }
    const char *data=json_object_to_json_string_ext(row,JSON_C_TO_STRING_PLAIN);
    if(!data || (start!=end && ftruncate(lineage_fd,start))) goto done;
    size_t left = strlen(data);
    const size_t length=left;
    while(left) {
        ssize_t n = write(lineage_fd, data, left);
        if(n < 0 && errno == EINTR) continue;
        if(n <= 0) break;
        data += n; left -= (size_t)n;
    }
    ssize_t newline=0;
    if(!left)
        do newline=write(lineage_fd,"\n",1); while(newline<0 && errno==EINTR);
    ok = !left && newline==1;
    if(ok) lineage_end=start+(off_t)length+1;
    else if(ftruncate(lineage_fd,start)) perror("mGen genealogy incomplete record");
    else lineage_end=start;
done:
    if(locked) flock(lineage_fd,LOCK_UN);
    if(!ok && !lineage_io_failed) fprintf(stderr,"mGen genealogy append failed (%s)\n", e->engine);
    if(!ok) lineage_dropped++;
    lineage_io_failed = !ok;
    json_object_put(row);
    pthread_mutex_unlock(&lineage_lock);
    return ok ? seq : 0;
}

static bool lineage_flush_locked(void)
{
    if(lineage_fd<0 || lineage_io_failed || lineage_dropped) return false;
    int status;
    do status=fdatasync(lineage_fd); while(status && errno==EINTR);
    if(status) return false;
    if(lineage_directory_synced) return true;
    int dir=open(lineage_directory,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(dir<0) return false;
    do status=fsync(dir); while(status && errno==EINTR);
    close(dir);
    lineage_directory_synced=status==0;
    return lineage_directory_synced;
}

bool gp_lineage_sync(void)
{
    pthread_mutex_lock(&lineage_lock);
    bool ok=lineage_flush_locked();
    pthread_mutex_unlock(&lineage_lock);
    return ok;
}

GpLocalConstraints gp_local_constraints(const GpContract *c,const GpLocalMeasurements *v)
{
    GpLocalConstraints rules={0};
    const int64_t first=c->first_bar>c->from ? c->first_bar : c->from;
    const bool window=v && v->observed_until>0 && v->observed_until>=v->observed_from && v->observed_until<=c->holdout;
    rules.drawdown_active=(c->drawdown_stages&GP_DD_DEVELOPMENT) && c->risk.max_drawdown_pct>0;
    if(rules.drawdown_active && window && isfinite(v->drawdown) && v->drawdown>=0) {
        const bool exceeded=gp_drawdown_blocks(v->drawdown,c->risk.max_drawdown_pct);
        rules.drawdown_known=exceeded || (v->drawdown_known && v->observed_from<=first);
        rules.drawdown_passed=rules.drawdown_known && !exceeded;
    }
    for(int i=0;i<c->historical_count;i++) {
        const uint16_t bit=(uint16_t)(1u<<i);
        if(c->historical_cents[i]>=0) rules.profit_active|=bit;
        if(c->historical_min_trades[i]>0) rules.trades_active|=bit;
        const int64_t required=c->historical_start[i]>first ? c->historical_start[i] : first;
        const int64_t end=c->historical_start[i+1]<c->holdout ? c->historical_start[i+1] : c->holdout;
        if(!window || required>=end || v->observed_from>required || v->observed_until<end) continue;
        if((rules.profit_active & v->profit_mask) & bit) {
            rules.profit_known|=bit;
            if(gp_annual_profit_passes(v->cents[i],c->historical_cents[i])) rules.profit_passed|=bit;
        }
        if(((rules.trades_active & v->trade_mask) & bit) && v->trades[i]>=0) {
            rules.trades_known|=bit;
            if(gp_annual_trades_passes(v->trades[i],c->historical_min_trades[i])) rules.trades_passed|=bit;
        }
    }
    return rules;
}

static bool local_rule(json_object *values,json_object *evaluated,json_object *passed,json_object *windows,
                       const char *rule,json_object *actual,bool accepted,int64_t from,int64_t until,
                       int64_t observed_until,int64_t stop_at,bool prefix_decisive)
{
    json_object *window=json_object_new_object();
    if(!window) {json_object_put(actual);return false;}
    const bool observed=actual!=NULL;
    const char *state=!observed ? "unobserved" : !observed_until ? "unbound" :
        stop_at ? "absorbing_stop" : observed_until<until ? "observed_prefix" : "closed";
    const int64_t maturity=!observed || !observed_until ? 0 : stop_at ? stop_at :
        observed_until>=until ? until : prefix_decisive && !accepted ? observed_until : 0;
    json_object_object_add(window,"from",json_object_new_int64(from));
    json_object_object_add(window,"until_exclusive",json_object_new_int64(until));
    json_object_object_add(window,"state",json_object_new_string(state));
    json_object_object_add(window,"matures_at_utc",maturity ? json_object_new_int64(maturity) : NULL);
    json_object_object_add(windows,rule,window);
    json_object_object_add(values,rule,actual);
    if(actual) {
        json_object_array_add(evaluated,json_object_new_string(rule));
        if(accepted) json_object_array_add(passed,json_object_new_string(rule));
    }
    return true;
}

json_object *gp_local_rule_vector(const GpContract *c,const GpLocalMeasurements *v)
{
    json_object *out=json_object_new_object(),*values=json_object_new_object();
    json_object *evaluated=json_object_new_array(),*passed=json_object_new_array(),*windows=json_object_new_object();
    if(!out || !values || !evaluated || !passed || !windows) {
        json_object_put(out);json_object_put(values);json_object_put(evaluated);json_object_put(passed);json_object_put(windows);return NULL;
    }
    const int64_t observed_until=v ? v->observed_until : 0;
    const int64_t stop_at=v && v->drawdown_stop_at>0 && v->drawdown_stop_at<=observed_until ? v->drawdown_stop_at : 0;
    const int64_t start=c->from;
    const GpLocalConstraints rules=gp_local_constraints(c,v);
    json_object_object_add(out,"schema",json_object_new_string("mgen-local-observation/1"));
    json_object_object_add(out,"data_role",json_object_new_string("development"));
    json_object_object_add(out,"scope_from",json_object_new_int64(start));
    json_object_object_add(out,"first_required_bar",json_object_new_int64(c->first_bar>start ? c->first_bar : start));
    json_object_object_add(out,"scope_through_exclusive",json_object_new_int64(c->holdout));
    json_object_object_add(out,"observed_from",v && observed_until>0 ? json_object_new_int64(v->observed_from) : NULL);
    json_object_object_add(out,"observed_until",observed_until ? json_object_new_int64(observed_until) : NULL);
    json_object_object_add(out,"evaluated_rule_mask",evaluated);
    json_object_object_add(out,"passed_rule_mask",passed);
    json_object_object_add(out,"measured_values",values);
    json_object_object_add(out,"label_windows",windows);
    const bool full=v && observed_until==c->holdout && v->observed_from<=(c->first_bar>start ? c->first_bar : start);
    const char *decision=gp_local_constraints_failed(&rules) ? "blocked" :
        full && gp_local_constraints_pass(&rules) ? "passed" : "unobserved";
    json_object_object_add(out,"decision",json_object_new_string(decision));
    if(rules.drawdown_active)
        if(!local_rule(values,evaluated,passed,windows,"local.max_drawdown",
            rules.drawdown_known ? json_object_new_double(v->drawdown) : NULL,
            rules.drawdown_passed,start,c->holdout,observed_until,stop_at,true)) goto fail;
    for(int i=0;i<c->historical_count;i++) {
        char id[52];
        const uint16_t bit=(uint16_t)(1u<<i);
        const int64_t from=c->historical_start[i]>start ? c->historical_start[i] : start;
        const int64_t until=c->historical_start[i+1]<c->holdout ? c->historical_start[i+1] : c->holdout;
        if(rules.profit_active & bit) {
            snprintf(id,sizeof id,"local.annual_profit.%d",c->historical_years[i]);
            if(!local_rule(values,evaluated,passed,windows,id,
                (rules.profit_known & bit) ? json_object_new_int64(v->cents[i]) : NULL,
                (rules.profit_passed & bit) != 0,from,until,observed_until,0,false)) goto fail;
        }
        if(rules.trades_active & bit) {
            snprintf(id,sizeof id,"local.annual_trades.%d",c->historical_years[i]);
            if(!local_rule(values,evaluated,passed,windows,id,
                (rules.trades_known & bit) ? json_object_new_int64(v->trades[i]) : NULL,
                (rules.trades_passed & bit) != 0,from,until,observed_until,0,false)) goto fail;
        }
    }
    return out;
fail:
    json_object_put(out);
    return NULL;
}

uint64_t gp_lineage_clock(void)
{
    struct timespec t;
    return clock_gettime(CLOCK_MONOTONIC,&t) ? 0 : (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

bool gp_lineage_refusal(const GpLineageEvent *event,uint64_t elapsed_ns,uint64_t rng_before,uint64_t rng_after)
{
    json_object *observation=event->observation ? json_object_get(event->observation) : json_object_new_object();
    if(!observation) return false;
    json_object_object_add(observation,"elapsed_wall_ns",json_object_new_uint64(elapsed_ns));
    if(!json_object_object_get_ex(observation,"proposal_probability",NULL))
        json_object_object_add(observation,"proposal_probability",NULL);
    json_object_object_add(observation,"evaluated_rule_mask",json_object_new_array());
    json_object_object_add(observation,"passed_rule_mask",json_object_new_array());
    json_object_object_add(observation,"measured_values",json_object_new_object());
    if(!json_object_object_get_ex(observation,"probability_state",NULL))
        json_object_object_add(observation,"probability_state",json_object_new_string("unavailable_conditional_search"));
    json_object_object_add(observation,"rng_state_before",json_object_new_uint64(rng_before));
    json_object_object_add(observation,"rng_state_after",json_object_new_uint64(rng_after));
    if(event->strategy && *event->strategy) json_object_object_add(observation,"candidate_key",json_object_new_string(event->strategy));
    GpLineageEvent row=*event;
    row.event="no_proposal";
    row.strategy=NULL;
    row.observation=observation;
    bool ok=gp_lineage_write(&row,0)!=0;
    json_object_put(observation);
    return ok;
}

static json_object *lineage_coverage(const char *generation)
{
    json_object *evidence = json_object_new_object();
    if(!evidence) return NULL;
    bool enabled = gp_lineage_enabled();
    pthread_mutex_lock(&lineage_lock);
    json_object_object_add(evidence, "study_replica_id", generation ? json_object_new_string(generation) : NULL);
    json_object_object_add(evidence, "enabled", json_object_new_boolean(enabled));
    json_object_object_add(evidence, "process_instance_id", enabled ? json_object_new_string(lineage_replica) : NULL);
    json_object_object_add(evidence, "last_sequence", json_object_new_uint64(lineage_sequence));
    json_object_object_add(evidence, "dropped", json_object_new_uint64(lineage_dropped));
    pthread_mutex_unlock(&lineage_lock);
    return evidence;
}

static pthread_once_t cost_once = PTHREAD_ONCE_INIT;
static char cost_process[128];
static uint64_t cost_start_ns, cost_last_sample;
static const char *cost_journal;

static void cost_identity(void)
{
    char statline[4096], boot[40];
    FILE *file = fopen("/proc/sys/kernel/random/boot_id", "r");
    if(!file) return;
    bool ok = fscanf(file, "%36[0-9a-f-]", boot) == 1 && strlen(boot) == 36;
    fclose(file);
    if(!ok || !(file = fopen("/proc/self/stat", "r"))) return;
    ok = fgets(statline, sizeof(statline), file) != NULL;
    fclose(file);
    char *cursor = ok ? strrchr(statline, ')') : NULL;
    if(!cursor) return;
    char *state = NULL, *field = strtok_r(cursor + 1, " ", &state);
    for(int i=3; i<22 && field; i++) field = strtok_r(NULL, " ", &state);
    long ticks = sysconf(_SC_CLK_TCK);
    if(!field || ticks <= 0) return;
    uint64_t start = strtoull(field, NULL, 10);
    cost_start_ns = start / ticks * UINT64_C(1000000000) + start % ticks * UINT64_C(1000000000) / ticks;
    snprintf(cost_process, sizeof(cost_process), "%s:%ld:%llu", boot, (long)getpid(), (unsigned long long)start);
    cost_journal = mvgp_worker_config.cost_log;
}

static uint64_t process_clock_ns(clockid_t clock)
{
    struct timespec stamp;
    return clock_gettime(clock, &stamp) ? 0 : (uint64_t)stamp.tv_sec * UINT64_C(1000000000) + stamp.tv_nsec;
}

uint64_t gp_realtime_ns(void)
{
    return process_clock_ns(CLOCK_REALTIME);
}

const char *gp_process_instance(void)
{
    pthread_once(&cost_once, cost_identity);
    return *cost_process ? cost_process : NULL;
}

bool gp_append_json_line(const char *path, json_object *row)
{
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if(fd < 0) { perror("mGen process cost journal"); return false; }
    bool ok = false;
    struct stat st;
    if(fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && flock(fd, LOCK_EX) == 0) {
        off_t before = lseek(fd, 0, SEEK_END);
        const char *data = json_object_to_json_string_ext(row, JSON_C_TO_STRING_PLAIN);
        size_t len = data ? strlen(data) : 0;
        if(before >= 0 && len) {
            if(write(fd, data, len) == (ssize_t)len && write(fd, "\n", 1) == 1) ok = true;
            else if(ftruncate(fd, before)) perror("mGen incomplete cost checkpoint");
        }
        flock(fd, LOCK_UN);
    }
    close(fd);
    return ok;
}

static bool append_cost(json_object *row)
{
    return gp_append_json_line(cost_journal, row);
}

static void add_cost_phases(json_object *row, const GpPhaseWork *phases)
{
    if(phases) {
        json_object_object_add(row, "generation_wall_ns", json_object_new_uint64(phases->generation_ns));
        json_object_object_add(row, "inference_wall_ns", json_object_new_uint64(phases->inference_ns));
        json_object_object_add(row, "training_wall_ns", json_object_new_uint64(phases->training_ns));
        json_object_object_add(row, "checkpoint_wall_ns", json_object_new_uint64(phases->checkpoint_ns));
    }
}

void gp_process_cost(json_object *status, const char *engine, const char *generation, const GpPhaseWork *phases)
{
    pthread_once(&cost_once, cost_identity);
    if(!*cost_process) return;
    uint64_t clock = process_clock_ns(CLOCK_BOOTTIME), cpu = process_clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    uint64_t at = process_clock_ns(CLOCK_REALTIME);
    if(!at || clock < cost_start_ns || !cpu) return;
    json_object *row = json_object_new_object();
    if(!row) return;
    json_object_object_add(row, "schema", json_object_new_string("mgen-process-cost/1"));
    json_object_object_add(row, "engine", json_object_new_string(engine));
    json_object_object_add(row, "generation", json_object_new_string(generation));
    json_object_object_add(row, "process", json_object_new_string(cost_process));
    json_object_object_add(row, "lineage", lineage_coverage(generation));
    json_object_object_add(row, "unix_ns", json_object_new_uint64(at));
    json_object_object_add(row, "uptime_ns", json_object_new_uint64(clock - cost_start_ns));
    json_object_object_add(row, "cpu_ns", json_object_new_uint64(cpu));
    FILE *io = fopen("/proc/self/io", "r");
    if(io) {
        char key[32]; unsigned long long value;
        while(fscanf(io, "%31s %llu", key, &value) == 2) {
            if(!strcmp(key, "read_bytes:")) json_object_object_add(row, "read_bytes", json_object_new_uint64(value));
            if(!strcmp(key, "write_bytes:")) json_object_object_add(row, "write_bytes", json_object_new_uint64(value));
        }
        fclose(io);
    }
    add_cost_phases(row, phases);
    if(!strcmp(engine, "mgen2") || !strcmp(engine, "mvgp")) {
        json_object_object_del(row, "training_wall_ns");
        json_object_object_del(row, "inference_wall_ns");
    }
    json_object_object_add(status, "process_cost", row);
    if(cost_journal && *cost_journal && (!cost_last_sample || clock-cost_last_sample >= UINT64_C(60000000000)) &&
       append_cost(row)) cost_last_sample = clock;
}

typedef struct AqCostScope {
    struct AqCostScope *next;
    char generation[37];
    uint64_t opened, last;
    size_t jobs;
    GpThreadWork sum;
} AqCostScope;

void gp_aq_job_cost(const char *generation, GpCostEvent event, GpThreadWork *previous, uint64_t cpu_ns,
                    const GpPhaseWork *phases)
{
    static pthread_mutex_t cost_lock=PTHREAD_MUTEX_INITIALIZER;
    static AqCostScope *scopes;
    pthread_once(&cost_once, cost_identity);
    if(!cost_journal || !*cost_journal || !*cost_process || !generation || strlen(generation)!=36) return;
    pthread_mutex_lock(&cost_lock);
    uint64_t clock=process_clock_ns(CLOCK_MONOTONIC), at=process_clock_ns(CLOCK_REALTIME);
    if(!clock || !at) { pthread_mutex_unlock(&cost_lock); return; }
    AqCostScope **link=&scopes;
    while(*link && strcmp((*link)->generation,generation)) link=&(*link)->next;
    AqCostScope *s=*link;
    if(!s && event==GP_COST_OPEN && (s=calloc(1,sizeof(*s)))) {
        memcpy(s->generation,generation,37);
        s->opened=clock;
        *link=s;
    }
    if(!s) goto done;
    if(event==GP_COST_OPEN) s->jobs++;
    s->sum.cpu_ns+=cpu_ns-previous->cpu_ns;
    s->sum.phases.generation_ns+=phases->generation_ns-previous->phases.generation_ns;
    s->sum.phases.training_ns+=phases->training_ns-previous->phases.training_ns;
    s->sum.phases.inference_ns+=phases->inference_ns-previous->phases.inference_ns;
    s->sum.phases.checkpoint_ns+=phases->checkpoint_ns-previous->phases.checkpoint_ns;
    *previous=(GpThreadWork){.cpu_ns=cpu_ns,.phases=*phases};
    if(event==GP_COST_CLOSE && s->jobs) s->jobs--;
    if(!s->last || !s->jobs || clock-s->last>=UINT64_C(60000000000)) {
        char id[192];
        snprintf(id,sizeof(id),"%s:%llu",cost_process,(unsigned long long)s->opened);
        json_object *row=json_object_new_object();
        if(row) {
            json_object_object_add(row,"schema",json_object_new_string("mgen-process-cost/1"));
            json_object_object_add(row,"engine",json_object_new_string("mgen1"));
            json_object_object_add(row,"generation",json_object_new_string(generation));
            json_object_object_add(row,"role",json_object_new_string("gpu_search_threads"));
            json_object_object_add(row,"process",json_object_new_string(id));
            json_object_object_add(row,"unix_ns",json_object_new_uint64(at));
            json_object_object_add(row,"uptime_ns",json_object_new_uint64(clock-s->opened));
            json_object_object_add(row,"cpu_ns",json_object_new_uint64(s->sum.cpu_ns));
            add_cost_phases(row,&s->sum.phases);
            if(append_cost(row)) s->last=clock;
            json_object_put(row);
        }
    }
    if(!s->jobs) { *link=s->next; free(s); }
done:
    pthread_mutex_unlock(&cost_lock);
}

bool gp_format_time(int64_t value, bool date, char text[32])
{
    time_t seconds = (time_t)value;
    struct tm time;
    return gmtime_r(&seconds, &time) && strftime(text, 32, date ? "%Y-%m-%d" : "%Y-%m-%dT%H:%M:%S", &time);
}

static json_object *member(json_object *object, const char *name)
{
    json_object *value = NULL;
    if(object) json_object_object_get_ex(object, name, &value);
    return value;
}

static bool text_field(json_object *object, const char *name, char *target, size_t capacity)
{
    json_object *value = member(object, name);
    if(!json_object_is_type(value, json_type_string)) return false;
    const char *text = json_object_get_string(value);
    size_t length = strlen(text);
    if(!length || length >= capacity || length != (size_t)json_object_get_string_len(value)) return false;
    memcpy(target, text, length + 1);
    return true;
}

static double metric(json_object *object, const char *name)
{
    json_object *value = member(object, name);
    return json_object_is_type(value, json_type_double) || json_object_is_type(value, json_type_int)
        ? json_object_get_double(value) : NAN;
}

static int limited_int(json_object *object, const char *name, int minimum, int maximum)
{
    json_object *field = member(object, name);
    if(!json_object_is_type(field, json_type_int)) return -1;
    const int64_t value = json_object_get_int64(field);
    return value >= minimum && value <= maximum ? (int)value : -1;
}

static double optional_metric(json_object *object, const char *name)
{
    json_object *value;
    return json_object_object_get_ex(object, name, &value) ? metric(object, name) : 0;
}

static int optional_int(json_object *object, const char *name, int minimum, int maximum)
{
    json_object *value;
    return json_object_object_get_ex(object, name, &value) ? limited_int(object, name, minimum, maximum) : 0;
}

static bool hex_digest(const char *text)
{
    return strlen(text) == 64 && strspn(text, "0123456789abcdef") == 64;
}

static bool uuid(const char *text)
{
    if(strlen(text) != 36) return false;
    for(size_t i = 0; i < 36; ++i) {
        const bool separator = i == 8 || i == 13 || i == 18 || i == 23;
        if(separator ? text[i] != '-' : !strchr("0123456789abcdef", text[i])) return false;
    }
    return true;
}

static int64_t date_field(json_object *object, const char *name, bool clock)
{
    char text[64], reference[32];
    if(!text_field(object, name, text, sizeof(text))) return -1;
    const size_t length = strlen(text);
    if(clock ? (length != 19 && !(length == 20 && text[19] == 'Z')) : length != 10) return -1;
    if(strlen(text) > 10 && text[10] == ' ') text[10] = 'T';
    struct tm result = {0};
    const char *end = strptime(text, clock ? "%Y-%m-%dT%H:%M:%S" : "%Y-%m-%d", &result);
    if(!end || (*end && strcmp(end, "Z"))) return -1;
    const time_t seconds = timegm(&result);
    if(seconds < 0 || !gp_format_time(seconds, !clock, reference) ||
        strncmp(reference, text, clock ? 19 : 10) != 0) return -1;
    return seconds;
}

bool gp_fold_dates(json_object *window, GpFold *fold)
{
    if(!json_object_is_type(window, json_type_object)) return false;
    *fold = (GpFold){
        .train_from = date_field(window, "train_from", false),
        .train_to = date_field(window, "train_to", false),
        .oos_to = date_field(window, "oos_to", false),
    };
    return fold->train_from >= 0 && fold->train_from < fold->train_to && fold->train_to < fold->oos_to;
}

static bool verify_rules(json_object *profile, char rules_sha256[65])
{
    char digest[65], schema[32];
    json_object *raw = member(profile, "rules_json"), *rules = member(profile, "rules");
    if(!json_object_is_type(raw, json_type_string) ||
       !text_field(profile, "rules_sha256", rules_sha256, 65) ||
       !hex_digest(rules_sha256) || !text_field(rules, "schema", schema, sizeof(schema)) ||
       strcmp(schema, "mgen-rules/2")) return false;
    const char *bytes = json_object_get_string(raw);
    const size_t size = (size_t)json_object_get_string_len(raw);
    if(!size || size > 65536 || strlen(bytes) != size) return false;
    gp_sha256(bytes, size, digest);
    if(strcmp(digest, rules_sha256)) return false;
    json_object *decoded = json_tokener_parse(bytes);
    bool match = decoded && json_object_equal(decoded, rules);
    json_object_put(decoded);
    if(!match) fprintf(stderr, "Public mGen rules do not match the installed contract (%s).\n", digest);
    return match;
}

bool gp_verify_public_rules(json_object *profile, char rules_sha256[65])
{
    return verify_rules(profile, rules_sha256);
}

static bool read_drawdown_stages(json_object *list, unsigned int *mask)
{
    static const struct { const char *name; unsigned int bit; } stages[] = {
        {"development", GP_DD_DEVELOPMENT}, {"full_history", GP_DD_FULL_HISTORY},
        {"holdout", GP_DD_HOLDOUT}, {"walk_forward", GP_DD_WALK_FORWARD},
        {"walk_forward_stress", GP_DD_WALK_FORWARD_STRESS},
        {"monte_carlo_shuffle", GP_DD_MONTE_CARLO_SHUFFLE},
        {"monte_carlo_blocks", GP_DD_MONTE_CARLO_BLOCKS}, {"live", GP_DD_LIVE}
    };
    *mask = 0;
    if(!json_object_is_type(list, json_type_array)) return false;
    for(size_t i = 0; i < json_object_array_length(list); i++) {
        json_object *item = json_object_array_get_idx(list, i);
        if(!json_object_is_type(item, json_type_string)) return false;
        unsigned int bit = 0;
        for(size_t j = 0; j < sizeof(stages)/sizeof(stages[0]); j++) {
            if(!strcmp(json_object_get_string(item), stages[j].name)) { bit = stages[j].bit; break; }
        }
        if(!bit || (*mask & bit)) return false;
        *mask |= bit;
    }
    return true;
}

static bool read_drawdown_observation(json_object *rules, GpContract *contract)
{
    json_object *config;
    if(!json_object_object_get_ex(rules, "drawdown_observation", &config)) return true;
    unsigned int mask = 0;
    const unsigned int mc = GP_DD_MONTE_CARLO_SHUFFLE | GP_DD_MONTE_CARLO_BLOCKS;
    if(!json_object_is_type(config, json_type_object) || !read_drawdown_stages(member(config, "stages"), &mask)
        || (mask & ~(GP_DD_WALK_FORWARD_STRESS | mc))
        || (mask && (!member(rules, "max_drawdown_pct") || !member(rules, "walk_forward")))
        || ((mask & mc) && !member(rules, "monte_carlo"))) return false;
    json_object *costs;
    const bool has_costs = json_object_object_get_ex(config, "execution_stress", &costs);
    if(has_costs != ((mask & GP_DD_WALK_FORWARD_STRESS) != 0) ||
       json_object_object_length(config) != 1 + (int)has_costs) return false;
    if(has_costs) {
        if(!json_object_is_type(costs, json_type_object) || json_object_object_length(costs) != 2) return false;
        const double spread = metric(costs, "spread_pct"), slippage = metric(costs, "slippage_points");
        if(!isfinite(spread) || spread < 0 || !isfinite(slippage) || slippage < 0) return false;
        contract->observation_stress_spread_pct = spread;
        contract->observation_stress_slippage_points = slippage;
    }
    contract->observation_drawdown_stages = mask & ~contract->drawdown_stages;
    return true;
}

typedef struct {
    json_object *document;
    size_t known;
    bool valid;
} RuleModes;

enum RuleMode { RULE_DISABLED, RULE_ENABLED, RULE_OBSERVE };

static enum RuleMode rule_mode(RuleModes *modes, const char *name)
{
    json_object *mode = NULL;
    if(!json_object_object_get_ex(modes->document, name, &mode)) return RULE_DISABLED;
    modes->known++;
    if(gp_json_text_equals(mode, "enabled")) return RULE_ENABLED;
    if(gp_json_text_equals(mode, "observe")) return RULE_OBSERVE;
    if(!gp_json_text_equals(mode, "disabled")) modes->valid = false;
    return RULE_DISABLED;
}

static bool set_profit_mode(RuleModes *modes, const char *name, int64_t *amount, int64_t *observed)
{
    const enum RuleMode mode = rule_mode(modes, name);
    if(mode != RULE_DISABLED && *amount < 0) return false;
    if(mode == RULE_OBSERVE) *observed = *amount;
    if(mode != RULE_ENABLED) *amount = -1;
    return true;
}

static bool set_count_mode(RuleModes *modes, const char *name, int *amount, int *observed)
{
    const enum RuleMode mode = rule_mode(modes, name);
    if(mode != RULE_DISABLED && *amount <= 0) return false;
    if(mode == RULE_OBSERVE) *observed = *amount;
    if(mode != RULE_ENABLED) *amount = 0;
    return true;
}

static bool read_rule_modes(json_object *document, GpContract *contract)
{
    RuleModes modes = {.document = document, .valid = true};
    static const struct { const char *name; unsigned int stage; } drawdown[] = {
        {"local.max_drawdown", GP_DD_DEVELOPMENT},
        {"final.holdout.max_drawdown", GP_DD_HOLDOUT}, {"final.walk_forward.aggregate.max_drawdown", GP_DD_WALK_FORWARD},
        {"final.walk_forward.stress.max_drawdown", GP_DD_WALK_FORWARD_STRESS},
        {"final.monte_carlo.shuffle_drawdown", GP_DD_MONTE_CARLO_SHUFFLE},
        {"final.monte_carlo.block_bootstrap_drawdown", GP_DD_MONTE_CARLO_BLOCKS}, {"live.max_drawdown", GP_DD_LIVE}
    };
    for(size_t i = 0; i < sizeof(drawdown)/sizeof(drawdown[0]); i++) {
        const enum RuleMode mode = rule_mode(&modes, drawdown[i].name);
        if(mode == RULE_OBSERVE && drawdown[i].stage == GP_DD_LIVE) return false;
        if(mode == RULE_ENABLED) contract->drawdown_stages |= drawdown[i].stage;
        if(mode == RULE_OBSERVE) contract->observation_drawdown_stages |= drawdown[i].stage;
    }
    const unsigned int stages = contract->drawdown_stages | contract->observation_drawdown_stages;
    const unsigned int monte_carlo = GP_DD_MONTE_CARLO_SHUFFLE | GP_DD_MONTE_CARLO_BLOCKS;
    if((stages && contract->risk.max_drawdown_pct <= 0) || ((stages & monte_carlo) && !contract->mc_runs)) return false;
    for(int i = 0; i < contract->historical_count; i++) {
        char key[48];
        snprintf(key, sizeof key, "local.annual_profit.%d", contract->historical_years[i]);
        if(!set_profit_mode(&modes, key, &contract->historical_cents[i], &contract->observation_historical_cents[i])) return false;
        snprintf(key, sizeof key, "local.annual_trades.%d", contract->historical_years[i]);
        if(!set_count_mode(&modes, key, &contract->historical_min_trades[i], &contract->observation_historical_min_trades[i])) return false;
    }
    if(!set_profit_mode(&modes, "final.holdout.net_profit", &contract->holdout_profit_cents,
                        &contract->observation_holdout_profit_cents) ||
       !set_count_mode(&modes, "final.holdout.trades", &contract->holdout_min_trades,
                       &contract->observation_holdout_min_trades) ||
       !set_count_mode(&modes, "final.walk_forward.positive_windows", &contract->positive_windows,
                       &contract->observation_positive_windows)) return false;
    const enum RuleMode stress_profit = rule_mode(&modes, "final.walk_forward.stress.net_profit");
    if(stress_profit != RULE_DISABLED && !contract->stress_profit_gate) return false;
    contract->stress_profit_gate = stress_profit == RULE_ENABLED;
    contract->observe_stress_profit = stress_profit == RULE_OBSERVE;
    const bool wants_stress = (stages & GP_DD_WALK_FORWARD_STRESS) || stress_profit != RULE_DISABLED;
    const bool wants_folds = wants_stress || (stages & (GP_DD_WALK_FORWARD | monte_carlo)) ||
                            contract->positive_windows || contract->observation_positive_windows;
    if((wants_stress && !contract->execution_stress) || (wants_folds && !contract->walk_forward)) return false;
    contract->walk_forward = wants_folds;
    contract->execution_stress = (contract->drawdown_stages & GP_DD_WALK_FORWARD_STRESS) || contract->stress_profit_gate;
    contract->observation_stress_spread_pct = contract->stress_spread;
    contract->observation_stress_slippage_points = contract->stress_slippage;
    return modes.valid && modes.known == (size_t)json_object_object_length(document);
}

static int compare_keys(const void *left, const void *right)
{
    return strcmp(*(const char *const *)left, *(const char *const *)right);
}

static json_object *canonical_manifest(json_object *value, const char *exclude, unsigned depth)
{
    if(!value || depth > 16) return NULL;
    if(json_object_is_type(value, json_type_string) || json_object_is_type(value, json_type_int) ||
       json_object_is_type(value, json_type_boolean)) return json_object_get(value);
    if(json_object_is_type(value, json_type_array)) {
        json_object *list = json_object_new_array();
        if(!list) return NULL;
        for(size_t i = 0; i < json_object_array_length(value); i++) {
            json_object *item = canonical_manifest(json_object_array_get_idx(value, i), NULL, depth + 1);
            if(!item || json_object_array_add(list, item)) {
                json_object_put(item);
                json_object_put(list);
                return NULL;
            }
        }
        return list;
    }
    if(!json_object_is_type(value, json_type_object)) return NULL;
    size_t count = 0, capacity = (size_t)json_object_object_length(value);
    const char **keys = calloc(capacity ? capacity : 1, sizeof(*keys));
    if(!keys) return NULL;
    json_object_object_foreach(value, key, child) {
        (void)child;
        if(!exclude || strcmp(key, exclude)) keys[count++] = key;
    }
    qsort(keys, count, sizeof(*keys), compare_keys);
    json_object *sorted = json_object_new_object();
    for(size_t i = 0; sorted && i < count; ++i) {
        json_object *item = canonical_manifest(member(value, keys[i]), NULL, depth + 1);
        if(!item || json_object_object_add(sorted, keys[i], item)) {
            json_object_put(item);
            json_object_put(sorted);
            sorted = NULL;
        }
    }
    free(keys);
    return sorted;
}

static bool manifest_digest_matches(json_object *value, const char *name, char digest[65])
{
    char expected[65];
    if(!text_field(value, name, expected, sizeof(expected)) || !hex_digest(expected)) return false;
    json_object *sorted = canonical_manifest(value, name, 0);
    if(!sorted) return false;
    if(!strcmp(name, "semantic_digest")) {
        json_object_object_del(sorted, "dataset_id");
        json_object_object_del(sorted, "source_sha256");
        json_object_object_del(sorted, "file_sha256");
        json_object_object_del(sorted, "hourly_sha256");
    }
    size_t length;
    const char *json = json_object_to_json_string_length(sorted, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE, &length);
    if(json) gp_sha256(json, length, digest);
    bool valid = json && !strcmp(expected, digest);
    json_object_put(sorted);
    return valid;
}

static bool equal_text(json_object *object, const char *name, const char *expected)
{
    return gp_json_text_equals(member(object, name), expected);
}

static pthread_mutex_t manifest_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { char digest[65]; char *json, *runtime; } manifests[MGEN_ENGINE_COUNT];

bool mgen_attested_manifest(json_object *manifest, const char *expected, const char *engine,
                            const char *generation, const char *context)
{
    char digest[65];
    return equal_text(manifest, "engine_id", engine) && equal_text(manifest, "experiment_id", generation) &&
           equal_text(manifest, "evaluation_context_id", context) &&
           manifest_digest_matches(manifest, "manifest_digest", digest) && !memcmp(digest, expected, 64);
}

static bool remember_manifest(const GpContract *c, json_object *manifest)
{
    int slot = mgen_engine_slot(c->engine_id);
    if(slot < 0) return false;
    const char *json = json_object_to_json_string_ext(manifest, JSON_C_TO_STRING_PLAIN);
    if(!json) return false;
    pthread_mutex_lock(&manifest_lock);
    bool ok = !strcmp(manifests[slot].digest, c->experiment_manifest_sha);
    if(!ok) {
        char *copy = strdup(json);
        if(copy) {
            free(manifests[slot].runtime);
            manifests[slot].runtime = NULL;
            free(manifests[slot].json);
            manifests[slot].json = copy;
            memcpy(manifests[slot].digest, c->experiment_manifest_sha, sizeof(manifests[slot].digest));
            ok = true;
        }
    }
    pthread_mutex_unlock(&manifest_lock);
    return ok;
}

json_object *mgen_pinned_manifest(const GpContract *c)
{
    int slot = mgen_engine_slot(c->engine_id);
    if(slot < 0) return NULL;
    pthread_mutex_lock(&manifest_lock);
    json_object *m = !strcmp(manifests[slot].digest, c->experiment_manifest_sha) && manifests[slot].json
                     ? json_tokener_parse(manifests[slot].json) : NULL;
    pthread_mutex_unlock(&manifest_lock);
    return m;
}

bool mgen_pin_search_profile(const GpContract *c, json_object *profile)
{
    const int i = mgen_engine_slot(c->engine_id);
    if(!profile || i < 0) return false;
    const char *encoded = json_object_to_json_string_ext(profile, JSON_C_TO_STRING_PLAIN);
    char *copy = encoded ? strdup(encoded) : NULL;
    if(!copy) return false;
    pthread_mutex_lock(&manifest_lock);
    bool ok = !strcmp(manifests[i].digest, c->experiment_manifest_sha);
    if(ok) {
        free(manifests[i].runtime);
        manifests[i].runtime = copy;
    }
    pthread_mutex_unlock(&manifest_lock);
    if(!ok) free(copy);
    return ok;
}

json_object *mgen_search_profile(const GpContract *c)
{
    const int i = mgen_engine_slot(c->engine_id);
    if(i < 0) return NULL;
    pthread_mutex_lock(&manifest_lock);
    json_object *result = !strcmp(manifests[i].digest, c->experiment_manifest_sha) && manifests[i].runtime
        ? json_tokener_parse(manifests[i].runtime) : NULL;
    pthread_mutex_unlock(&manifest_lock);
    return result;
}

json_object *mgen_build_profile(void)
{
    struct utsname machine;
    cpu_set_t affinity;
    pthread_once(&cost_once, cost_identity);
    json_object *p = json_object_new_object();
    if(!p) return NULL;
    json_object_object_add(p, "binary_sha256", json_object_new_string(mgen_runtime_binary()));
    json_object_object_add(p, "lineage", lineage_coverage(NULL));
    json_object_object_add(p, "process_instance_id", *cost_process ? json_object_new_string(cost_process) : NULL);
    json_object_object_add(p, "affinity_cpus", !sched_getaffinity(0, sizeof(affinity), &affinity) ?
                           json_object_new_int(CPU_COUNT(&affinity)) : NULL);
    json_object_object_add(p, "deadline_unix", NULL);
    json_object_object_add(p, "compiler", json_object_new_string(__VERSION__));
    json_object_object_add(p, "architecture", uname(&machine) ? NULL : json_object_new_string(machine.machine));
    json_object_object_add(p, "float_mantissa_bits", json_object_new_int(FLT_MANT_DIG));
    json_object_object_add(p, "double_mantissa_bits", json_object_new_int(DBL_MANT_DIG));
    json_object_object_add(p, "float_eval_method", json_object_new_int(FLT_EVAL_METHOD));
#ifdef __FAST_MATH__
    json_object_object_add(p, "fast_math", json_object_new_boolean(true));
#else
    json_object_object_add(p, "fast_math", json_object_new_boolean(false));
#endif
    return p;
}

static bool read_experiment(json_object *job, GpContract *c,bool frozen)
{
    json_object *profile = member(job, "profile"), *validation = member(job, "final_validation");
    json_object *m = member(job, "experiment_manifest"), *data = member(m, "data_manifest"), *split = member(m, "split_plan");
    json_object *pipeline = member(m, "research_pipeline");
    json_object *method_id=member(m, "method_id");
    const char *method = json_object_is_type(method_id, json_type_string)?json_object_get_string(method_id):NULL;
    if((!frozen || pipeline) && (!method || !*method || !json_object_is_type(pipeline, json_type_object) ||
       json_object_object_length(pipeline) != 6 || !equal_text(pipeline, "schema", "research-pipeline/1") ||
       !equal_text(pipeline, "pipeline_id", "mgen.native") || !equal_text(pipeline, "task_type", "strategy_search") ||
       !equal_text(pipeline, "method_id", method) || !equal_text(pipeline, "stage_id", "search") ||
       !equal_text(pipeline, "protocol_id", MGEN_FINAL_EXECUTOR_VERSION))) return false;
    char data_digest[65], context[384];
    json_object *market = member(member(profile, "rules"), "market");
    const bool minute_signal = equal_text(data, "signal_period", "M1");
    c->signal_seconds = minute_signal ? MINUTE : HOUR;
    c->execution_seconds = MINUTE;
    if((market && (!equal_text(market, "symbol", c->symbol) ||
                   !equal_text(market, "signal_timeframe", gp_signal_timeframe(c)) ||
                   !equal_text(market, "execution_timeframe", "M1"))) ||
       (minute_signal && !market) ||
       ((market || member(data, "execution_period")) && !equal_text(data, "execution_period", "M1")) ||
       !equal_text(data, "resampling", minute_signal ? "identity-minute" : "utc-hour-open-left-closed")) return false;
    const bool clock_v1 = equal_text(data, "clock_schema", "market-clock/1");
    const char *zone = json_object_get_string(member(member(member(profile, "dataset"), "source_provenance"), "timezone"));
    const char *expected_zone = clock_v1 ? (zone ? zone : "unverified") : c->time_zone;
    const char *transform = clock_v1 ? (zone ? (!strcmp(zone, "UTC") ? "identity_utc" : "iana_wall_clock_to_utc") : "unverified_wall_clock")
                                     : (!strcmp(c->time_zone, "UTC") ? "identity_utc" : "source_wall_clock_on_utc_axis");
    bool aq=equal_text(job,"generator","mgen1");
    json_object *selection=member(m,"selection_policy"), *feedback=member(split,"generator_feedback");
    bool previous=frozen && !selection;
    json_object *domain = NULL, *manifest_domain = NULL;
    bool has_domain = json_object_object_get_ex(member(member(profile, "rules"), "execution"), "risk_domain", &domain);
    if(has_domain != json_object_object_get_ex(m, "risk_domain", &manifest_domain) ||
       (has_domain && (!domain || !manifest_domain || !json_object_equal(domain, manifest_domain)))) return false;
    bool feedback_valid=json_object_is_type(feedback,json_type_array) && json_object_array_length(feedback)>0 &&
        (previous ? json_object_array_length(feedback)==1 && json_object_is_type(json_object_array_get_idx(feedback,0),json_type_string) &&
         !strcmp(json_object_get_string(json_object_array_get_idx(feedback,0)),"net_profit_cents") :
         equal_text(selection,"id",aq?"aq-development-markers/2":"adaptive-selection-net-profit/1") &&
         equal_text(selection,"refit_inner_feedback",aq?"unsupported":"optional_matured_net_profit") &&
         json_object_equal(feedback,member(selection,"feedback")));
    if(!text_field(job, "generator", c->engine_id, sizeof(c->engine_id)) ||
       mgen_engine_slot(c->engine_id) < 0 ||
       !text_field(validation, "hourly_sha256", c->hourly_sha, sizeof(c->hourly_sha)) || !hex_digest(c->hourly_sha) ||
       !equal_text(validation, "executor", MGEN_FINAL_EXECUTOR_VERSION) || !equal_text(m, "schema_version", "mgen-experiment/1") ||
       !equal_text(m, "engine_id", c->engine_id) || !equal_text(m, "experiment_id", c->generation) ||
       !equal_text(m, "policy_digest", c->policy_digest) || !equal_text(m, "rules_sha256", c->rules_sha256) ||
       !equal_text(m, "validation_executor", MGEN_FINAL_EXECUTOR_VERSION) ||
       !equal_text(data, "schema_version", "mgen-market/2") || !equal_text(data, "dataset_id", c->dataset_id) || !equal_text(data, "symbol", c->symbol) ||
       !equal_text(data, "source_sha256", c->source_sha) || !equal_text(data, "file_sha256", c->file_sha) ||
       !equal_text(data, "payload_sha256", c->payload_sha) || !equal_text(data, "hourly_sha256", c->hourly_sha) ||
       !text_field(data, "source_timezone", c->source_zone, sizeof c->source_zone) || strcmp(c->source_zone, expected_zone) ||
       !equal_text(data, "canonical_timezone", "UTC") || !text_field(data, "time_transform", c->time_transform, sizeof c->time_transform) ||
       strcmp(c->time_transform, transform) ||
       !equal_text(data, "calendar", gp_signal_calendar(c)) || !equal_text(data, "missing_bars", "observed_bars_only") ||
       (!equal_text(data, "source_price_basis", "unverified") && !equal_text(data, "source_price_basis", "bid")) ||
       (!equal_text(data, "source_volume_kind", "unverified") && !equal_text(data, "source_volume_kind", "tick_count")) ||
       !equal_text(data, "price_basis", "bid") || !equal_text(data, "volume_kind", "tick_count") ||
       !equal_text(data, "signal_period", gp_signal_timeframe(c)) ||
       !equal_text(data, "signal_available_at", minute_signal ? "closed-m1" : "closed-h1") ||
       (minute_signal && strcmp(c->file_sha, c->hourly_sha)) ||
       limited_int(data, "price_digits", 0, 6) != c->risk.digits || limited_int(data, "rows", 0, INT_MAX) != (int)c->rows ||
       date_field(data, "first_m1_open", true) != c->first_bar || date_field(data, "last_m1_open", true) != c->last_bar ||
       date_field(split, "development_from", false) != c->from || date_field(split, "development_to_exclusive", false) != c->holdout ||
       date_field(split, "holdout_from", false) != c->holdout || date_field(split, "holdout_to_exclusive", false) != c->to ||
       !equal_text(split,"holdout_role",aq && !previous?"evaluation_only":"adaptive_selection") ||
       !equal_text(split,"generator_market_bars","development_only") || !feedback_valid ||
       !json_object_equal(member(split, "windows"), member(profile, "windows")) ||
       !manifest_digest_matches(data, "semantic_digest", data_digest) ||
       !manifest_digest_matches(m, "manifest_digest", c->experiment_manifest_sha)) return false;
    const char *semantics = json_object_get_string(member(m, "evaluator_semantics_sha256"));
    if(semantics && !hex_digest(semantics)) return false;
    int n = semantics ? snprintf(context, sizeof(context), "mgen-evaluation-context/2:%s:%s:%s:%s:%s",
                    MGEN_FINAL_EXECUTOR_VERSION, c->policy_digest, c->file_sha, c->hourly_sha, semantics)
        : snprintf(context, sizeof(context), "mgen-evaluation-context/1:%s:%s:%s:%s",
                    MGEN_FINAL_EXECUTOR_VERSION, c->policy_digest, c->file_sha, c->hourly_sha);
    if(n < 0 || (size_t)n >= sizeof(context)) return false;
    gp_sha256(context, (size_t)n, c->evaluation_context_sha);
    return equal_text(m, "evaluation_context_id", c->evaluation_context_sha) && remember_manifest(c, m);
}

bool gp_pin_worker_manifest(json_object *job, char digest[65])
{
    json_object *manifest = member(job, "experiment_manifest"), *profile = member(job, "profile");
    char engine[8], generation[37], policy[65], rules[65];
    return text_field(job, "generator", engine, sizeof(engine)) && text_field(job, "generation", generation, sizeof(generation)) &&
        text_field(profile, "policy_digest", policy, sizeof(policy)) && text_field(profile, "rules_sha256", rules, sizeof(rules)) &&
        equal_text(profile, "policy_version", MGEN_VALIDATION_POLICY_VERSION) && equal_text(manifest, "schema_version", "mgen-experiment/1") &&
        equal_text(manifest, "experiment_id", generation) && equal_text(manifest, "engine_id", engine) &&
        equal_text(manifest, "rules_sha256", rules) && equal_text(manifest, "policy_digest", policy) &&
        equal_text(manifest, "validation_executor", MGEN_FINAL_EXECUTOR_VERSION) && manifest_digest_matches(manifest, "manifest_digest", digest);
}

static bool parse_contract(json_object *job, json_object *source, GpContract *contract, bool check_origin)
{
    json_object *profile = member(job, "profile"), *dataset = member(profile, "dataset");
    json_object *account = member(profile, "account"), *risk = member(profile, "simulation_risk");
    json_object *rules = member(profile, "rules"), *periods = member(rules, "periods");
    json_object *stress = member(rules, "execution_stress"), *mc = member(rules, "monte_carlo");
    json_object *windows = member(profile, "windows"), *wf = member(rules, "walk_forward");
    json_object *closed = member(risk, "close_friday");
    json_object *execution = member(rules, "execution");
    json_object *optional, *modes = NULL;
    const bool explicit_modes = json_object_object_get_ex(rules, "rule_modes", &modes);
    char timeframe[8], currency[8];
    *contract = (GpContract){0};
    contract->explicit_rule_modes = explicit_modes;
    contract->observation_holdout_profit_cents = -1;
    for(int i = 0; i < GP_HISTORICAL_YEARS; i++) contract->observation_historical_cents[i] = -1;
    bool valid = text_field(job, "generation", contract->generation, sizeof(contract->generation)) &&
        uuid(contract->generation) &&
        text_field(profile, "policy_version", contract->policy_version, sizeof(contract->policy_version)) &&
        strcmp(contract->policy_version, MGEN_VALIDATION_POLICY_VERSION) == 0 &&
        text_field(profile, "policy_digest", contract->policy_digest, sizeof(contract->policy_digest)) &&
        hex_digest(contract->policy_digest) &&
        text_field(dataset, "id", contract->dataset_id, sizeof(contract->dataset_id)) && uuid(contract->dataset_id) &&
        text_field(dataset, "symbol", contract->symbol, sizeof(contract->symbol)) &&
        text_field(dataset, "timeframe", timeframe, sizeof(timeframe)) && strcmp(timeframe, "M1") == 0 &&
        text_field(dataset, "time_zone", contract->time_zone, sizeof(contract->time_zone)) &&
        text_field(dataset, "source_sha256", contract->source_sha, sizeof(contract->source_sha)) &&
        hex_digest(contract->source_sha) &&
        text_field(source, "file_sha256", contract->file_sha, sizeof(contract->file_sha)) &&
        hex_digest(contract->file_sha) &&
        text_field(source, "payload_sha256", contract->payload_sha, sizeof(contract->payload_sha)) &&
        hex_digest(contract->payload_sha) &&
        text_field(account, "currency", currency, sizeof(currency)) && strcmp(currency, "USD") == 0 &&
        json_object_is_type(closed, json_type_boolean) && json_object_is_type(windows, json_type_array) &&
        json_object_is_type(periods, json_type_array) &&
        verify_rules(profile, contract->rules_sha256) && json_object_is_type(execution, json_type_object) &&
        (explicit_modes ? json_object_is_type(modes, json_type_object) &&
            !json_object_object_get_ex(rules, "drawdown_stages", NULL) && !json_object_object_get_ex(rules, "drawdown_observation", NULL) :
            (!json_object_object_get_ex(rules, "drawdown_stages", &optional) ||
                read_drawdown_stages(optional, &contract->drawdown_stages)) && read_drawdown_observation(rules, contract)) &&
        (!json_object_object_get_ex(rules, "walk_forward", &optional) || json_object_is_type(wf, json_type_object)) &&
        (!json_object_object_get_ex(rules, "execution_stress", &optional) || json_object_is_type(stress, json_type_object)) &&
        (!json_object_object_get_ex(rules, "monte_carlo", &optional) || json_object_is_type(mc, json_type_object)) &&
        (!json_object_object_get_ex(execution, "require_mt5_parity", &optional) || json_object_is_type(optional, json_type_boolean));
    if(!valid) goto finish;

    json_object *domain = NULL;
    if(!json_object_object_get_ex(execution, "risk_domain", &domain) && !check_origin)
        contract->risk_domain = (GpRiskDomain){.min_bp = 1, .max_bp = UINT16_MAX};
    else if(!gp_read_risk_domain(domain, &contract->risk_domain)) return false;
    if(!member(rules, "max_drawdown_pct")) contract->drawdown_stages = 0;
    contract->walk_forward = wf != NULL;
    contract->execution_stress = stress != NULL;
    contract->stress_profit_gate = false;
    if(stress && json_object_object_get_ex(stress, "minimum_net_profit_cents", &optional)) {
        if(!json_object_is_type(optional, json_type_int)) {
            valid = false;
            goto finish;
        }
        contract->stress_profit_gate = true;
        contract->stress_minimum_cents = json_object_get_int64(optional);
    }
    contract->fold_count = json_object_array_length(windows);
    if(!contract->fold_count || contract->fold_count > GP_MAX_FOLDS ||
       (wf && (!json_object_is_type(wf, json_type_object) ||
               limited_int(wf, "windows", 1, GP_MAX_FOLDS) != (int)contract->fold_count ||
               !(metric(wf, "training_fraction") > 0 && metric(wf, "training_fraction") < 1)))) {
        valid = false;
        goto finish;
    }
    contract->commission_per_side = optional_metric(rules, "commission_per_side");
    contract->fixed_lots_without_stop = metric(execution, "fixed_lots_without_stop");

    contract->risk = (LabRisk){
        .digits = limited_int(dataset, "digits", 0, 6), .leverage = limited_int(account, "leverage", 1, 10000),
        .deposit = metric(account, "deposit"), .usd_account = true,
        .start_hour = limited_int(risk, "start_hour", 0, 23), .end_hour = limited_int(risk, "end_hour", 1, 24),
        .close_friday = json_object_get_boolean(closed),
        .friday_close_hour = limited_int(risk, "friday_close_hour", 0, 23),
        .max_lot = metric(risk, "max_lot"), .risk_pct = metric(risk, "max_risk_pct"),
        .spread_points = optional_metric(execution, "spread_points"), .max_spread_points = optional_metric(rules, "max_spread_points"),
        .fixed_lots_without_stop = contract->fixed_lots_without_stop,
        .commission_per_unit = metric(risk, "commission_per_unit"),
        .max_daily_loss_pct = optional_metric(rules, "max_daily_loss_pct"),
        .max_drawdown_pct = optional_metric(rules, "max_drawdown_pct"),
    };
    LabRisk *base = &contract->risk;
    contract->stress_spread = stress ? metric(stress, "spread_pct") : 0;
    contract->stress_slippage = stress ? metric(stress, "slippage_points") : 0;
    contract->positive_windows = optional_int(rules, "minimum_positive_windows", 0, (int)contract->fold_count);
    contract->mc_runs = mc ? limited_int(mc, "runs", 1, 100000) : 0;
    contract->mc_drawdown_percentile = mc ? metric(mc, "drawdown_percentile") : 0;
    contract->mc_confidence_pct = explicit_modes ? 0 : 95;
    if(mc && json_object_object_get_ex(mc, "confidence_pct", NULL)) {
        contract->mc_confidence_pct = metric(mc, "confidence_pct");
        if(!(contract->mc_confidence_pct > 0 && contract->mc_confidence_pct < 100)) return false;
    }
    if(mc && json_object_object_get_ex(mc, "block_size", NULL)) {
        if(!gp_json_text_equals(member(mc, "block_size"), "sqrt_trades")) {
            const int block_size = limited_int(mc, "block_size", 1, INT_MAX);
            if(block_size < 1) return false;
            contract->mc_block_size = (size_t)block_size;
        }
    }
    if(mc && json_object_object_get_ex(mc, "block_bootstrap_decision", &optional)) {
        if(!gp_json_text_equals(optional, LAB_MC_INTERVAL_MIDPOINT)) return false;
        contract->mc_block_interval_midpoint = true;
    }
    contract->first_bar = date_field(dataset, "starts_at", true);
    contract->last_bar = date_field(dataset, "ends_at", true);
    contract->from = contract->first_bar - contract->first_bar % DAY;
    contract->to = date_field(rules, "through", false) + DAY;
    contract->recent = date_field(profile, "recent_from", false);
    contract->holdout = date_field(rules, "holdout_from", false);
    contract->validation = contract->holdout;
    contract->recent_end = contract->to;
    const int row_count = limited_int(dataset, "rows_count", 3, INT_MAX / ROW_BYTES);
    const int file_bytes = limited_int(source, "bytes", HEADER_BYTES + 3 * ROW_BYTES, INT_MAX);
    valid = row_count >= 3 && file_bytes >= HEADER_BYTES && (size_t)file_bytes == HEADER_BYTES + (size_t)row_count * ROW_BYTES &&
        contract->from > 0 && contract->first_bar >= contract->from && contract->last_bar >= contract->first_bar &&
        contract->to <= contract->last_bar - contract->last_bar % DAY + DAY && contract->from < contract->holdout &&
        contract->holdout == date_field(profile, "holdout_from", false) &&
        contract->from <= contract->recent && contract->recent < contract->validation &&
        contract->validation < contract->recent_end && contract->positive_windows >= 0 &&
        (wf || !contract->positive_windows) &&
        isfinite(contract->commission_per_side) && contract->commission_per_side >= 0 &&
        contract->commission_per_side < 1 &&
        base->digits >= 0 && base->leverage > 0 && isfinite(base->deposit) && base->deposit > 0 &&
        base->start_hour >= 0 && base->end_hour > base->start_hour && base->friday_close_hour >= 0 &&
        isfinite(base->max_lot) && base->max_lot >= 0 && isfinite(base->risk_pct) && base->risk_pct >= 0 &&
        isfinite(base->fixed_lots_without_stop) && base->fixed_lots_without_stop >= 0.01 &&
        base->fixed_lots_without_stop <= LAB_MAX_CENTILOTS / 100.0 &&
        fabs(base->fixed_lots_without_stop * 100 - round(base->fixed_lots_without_stop * 100)) < 1e-8 &&
        isfinite(base->spread_points) && base->spread_points >= 0 && isfinite(base->max_spread_points) &&
        (!member(rules, "max_spread_points") || limited_int(rules, "max_spread_points", 1, INT_MAX) > 0) &&
        isfinite(base->commission_per_unit) && base->commission_per_unit >= 0 &&
        isfinite(base->max_daily_loss_pct) && (!member(rules, "max_daily_loss_pct") || base->max_daily_loss_pct > 0) &&
        base->max_daily_loss_pct <= 100 &&
        isfinite(base->max_drawdown_pct) && (!member(rules, "max_drawdown_pct") || base->max_drawdown_pct > 0) &&
        base->max_drawdown_pct <= 100 &&
        isfinite(contract->stress_spread) && contract->stress_spread >= 0 &&
        isfinite(contract->stress_slippage) && contract->stress_slippage >= 0 &&
        (!mc || (contract->mc_runs >= 1 && isfinite(contract->mc_drawdown_percentile) &&
                 contract->mc_drawdown_percentile > 0 && contract->mc_drawdown_percentile <= 100));
    if(!valid) goto finish;
    if(!base->max_drawdown_pct) contract->mc_runs = 0;
    contract->rows = (size_t)row_count;
    contract->file_bytes = (size_t)file_bytes;
    for(size_t i = 0; i < contract->fold_count; i++) {
        json_object *window = json_object_array_get_idx(windows, i);
        GpFold *fold = &contract->folds[i];
        if(!gp_fold_dates(window, fold) || fold->train_from < contract->from || fold->oos_to > contract->holdout ||
            (i > 0 && fold->train_to != contract->folds[i - 1].oos_to)) {
            valid = false;
            goto finish;
        }
    }
    if(contract->folds[contract->fold_count - 1].oos_to != contract->holdout) {
        valid = false;
        goto finish;
    }
    char first_date[32], holdout_date[32], through_date[32];
    if(!gp_format_time(contract->from, true, first_date) || !gp_format_time(contract->holdout, true, holdout_date) ||
       strcmp(holdout_date + 4, "-01-01") || !gp_format_time(contract->to - DAY, true, through_date) ||
       strncmp(holdout_date, through_date, 4)) return false;
    const int first_year = atoi(first_date), last_year = atoi(holdout_date);
    const int count = last_year - first_year;
    if(count < 1 || count > GP_HISTORICAL_YEARS || json_object_array_length(periods) != (size_t)count + 1) return false;
    uint32_t seen_periods = 0;
    for(int i = 0; i <= count; i++) {
        json_object *period = json_object_array_get_idx(periods, i);
        const int year = limited_int(period, "year", first_year, last_year);
        if(year < first_year || (seen_periods & (UINT32_C(1) << (year - first_year)))) return false;
        const int slot = year - first_year;
        seen_periods |= UINT32_C(1) << slot;
        json_object *amount = NULL;
        bool has_amount = json_object_object_get_ex(period, "profit_cents", &amount);
        struct tm january = {.tm_year = year - 1900, .tm_mday = 1};
        contract->historical_start[slot] = timegm(&january);
        const int trades = optional_int(period, "min_trades", 0, INT_MAX);
        const int64_t target = amount ? json_object_get_int64(amount) : -1;
        if(trades < 0 ||
           (has_amount && (!json_object_is_type(amount, json_type_int) || target < 0 ||
                       json_object_get_uint64(amount) > INT64_MAX))) return false;
        if(slot == count) {
            contract->holdout_profit_cents = target;
            contract->holdout_min_trades = trades;
        } else {
            contract->historical_years[slot] = year;
            contract->historical_cents[slot] = target;
            contract->historical_min_trades[slot] = trades;
        }
    }
    contract->historical_count = count;
    if(explicit_modes && !read_rule_modes(modes, contract)) return false;
    if(explicit_modes && ((contract->drawdown_stages | contract->observation_drawdown_stages) &
                         (GP_DD_MONTE_CARLO_SHUFFLE | GP_DD_MONTE_CARLO_BLOCKS)) &&
       (!contract->mc_confidence_pct || !json_object_object_get_ex(mc, "block_size", NULL))) return false;
    valid = read_experiment(job,contract,!check_origin) && mgen_runtime_binary();
    if(valid) fprintf(stderr, "mgen-contract engine=%s generation=%s manifest=%s evaluation_context=%s binary=%s compiler=%s\n",
                      contract->engine_id, contract->generation, contract->experiment_manifest_sha,
                      contract->evaluation_context_sha, mgen_runtime_binary(), __VERSION__);
finish:
    return valid;
}

bool gp_parse_contract(json_object *job, json_object *source, GpContract *contract)
{
    return parse_contract(job, source, contract, true);
}

bool gp_frozen_contract(json_object *bundle,GpContract *c)
{
    return bundle && parse_contract(member(bundle,"contract"),member(bundle,"source"),c,false);
}

static bool refit_access(json_object *row,const char *public_key,const GpContract *contract,const char *role,int64_t begin,int64_t end)
{
    char start[32],stop[32],data[384],hash[65];
    const char *market=json_object_get_string(member(row,"market_key"));
    if(!row || !json_object_is_type(member(row,"accepted"),json_type_boolean) || !json_object_get_boolean(member(row,"accepted")) ||
       !market || !hex_digest(market) || !equal_text(row,"role",role) || !equal_text(row,"actor",contract->engine_id) ||
       !equal_text(row,"generation",contract->generation) || !equal_text(row,"manifest_digest",contract->experiment_manifest_sha) ||
       !gp_format_time(begin,false,start) || !gp_format_time(end,false,stop)) return false;
    strcat(start,"Z");strcat(stop,"Z");
    if(!equal_text(row,"from",start) || !equal_text(row,"to_exclusive",stop)) return false;
    start[10]=stop[10]=' ';start[19]=stop[19]=0;
    int n;
    if(json_object_object_get_ex(row,"revision_manifest_digest",NULL)) {
        if(!equal_text(row,"revision_manifest_digest",contract->experiment_manifest_sha)) return false;
        n=snprintf(data,sizeof data,"mgen-market-access/2:%s:%s:%s:%s:%s:%s:%s",contract->experiment_manifest_sha,
                   market,contract->engine_id,contract->generation,role,start,stop);
    } else {
        n=snprintf(data,sizeof data,"%s:%s:%s:%s:%s:%s",market,contract->engine_id,contract->generation,role,start,stop);
    }
    if(n<0 || (size_t)n>=sizeof data) return false;
    gp_sha256(data,(size_t)n,hash);
    const char *sig=json_object_get_string(member(row,"signature"));
    if(!equal_text(row,"receipt",hash) || !public_key || !hex_digest(public_key) ||
       !sig || strlen(sig)!=128 || strspn(sig,"0123456789abcdef")!=128) return false;
    long key_len=0,sig_len=0;
    unsigned char *key=OPENSSL_hexstr2buf(public_key,&key_len),*signature=OPENSSL_hexstr2buf(sig,&sig_len);
    EVP_PKEY *pkey=key && key_len==32?EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519,NULL,key,32):NULL;
    EVP_MD_CTX *ctx=EVP_MD_CTX_new();
    n=snprintf(data,sizeof data,"mgen-refit-access/1:%s:%s",contract->experiment_manifest_sha,hash);
    bool verified=ctx && pkey && signature && sig_len==64 && n>0 && (size_t)n<sizeof data &&
        EVP_DigestVerifyInit(ctx,NULL,NULL,NULL,pkey)==1 &&
        EVP_DigestVerify(ctx,signature,64,(unsigned char *)data,(size_t)n)==1;
    EVP_MD_CTX_free(ctx);EVP_PKEY_free(pkey);OPENSSL_free(signature);OPENSSL_free(key);
    return verified;
}

static const char *refit_access_key(json_object *bundle)
{
    return json_object_get_string(member(member(member(bundle,"contract"),"experiment_manifest"),"refit_access_ed25519"));
}

bool gp_refit_fold_access(json_object *bundle, json_object *receipt, const GpContract *contract, size_t index)
{
    if(index >= contract->fold_count) return false;
    const GpFold *fold = &contract->folds[index];
    return fold->oos_to <= contract->holdout && refit_access(receipt, refit_access_key(bundle), contract,
                                                            "development_oos", fold->train_from, fold->oos_to);
}

static bool refit_boundary_value(json_object *boundary, const char *field, int64_t expected, bool enabled)
{
    json_object *value = NULL;
    return json_object_object_get_ex(boundary, field, &value) &&
        (enabled ? json_object_is_type(value, json_type_int) && json_object_get_int64(value) == expected
                 : value == NULL);
}

static bool refit_label_boundary(json_object *input, json_object *bundle, const GpFold *fold,
                                int64_t begin, int64_t inner)
{
    json_object *manifest = member(member(bundle, "contract"), "experiment_manifest");
    json_object *availability = member(member(manifest, "split_plan"), "label_availability");
    json_object *boundary = member(input, "label_boundary");
    const char *schema = "mgen-refit-label-boundary/1";
    if(!member(availability, "refit_information_contract")) return boundary == NULL;
    const bool inner_scoring = inner < fold->train_to;
    return equal_text(availability, "refit_information_contract", schema) &&
        json_object_is_type(boundary, json_type_object) && equal_text(boundary, "schema", schema) &&
        refit_boundary_value(boundary, "fit_from_utc", begin, true) &&
        refit_boundary_value(boundary, "fit_through_exclusive_utc", inner, true) &&
        refit_boundary_value(boundary, "label_information_through_exclusive_utc", inner, true) &&
        refit_boundary_value(boundary, "inner_warmup_from_utc", begin, inner_scoring) &&
        refit_boundary_value(boundary, "inner_score_from_utc", inner, inner_scoring) &&
        refit_boundary_value(boundary, "inner_score_through_exclusive_utc", fold->train_to, inner_scoring) &&
        refit_boundary_value(boundary, "outer_warmup_from_utc", fold->train_from, true) &&
        refit_boundary_value(boundary, "outer_score_from_utc", fold->train_to, true) &&
        refit_boundary_value(boundary, "outer_score_through_exclusive_utc", fold->oos_to, true) &&
        refit_boundary_value(boundary, "embargo_seconds", 0, true) &&
        equal_text(boundary, "fit_labels", "bounded_by_clipped_market") &&
        equal_text(boundary, "scoring_positions", "flat_at_each_scoring_boundary") &&
        equal_text(boundary, "embargo_basis", "sealed_fit_inputs_and_independent_scoring_positions");
}

bool gp_refit_contract(json_object *input, const char *engine, GpContract *c,bool inner_scorer)
{
    json_object *bundle = member(input, "contract_export");
    if(!equal_text(input, "schema", "mgen-refit-input/1") || !equal_text(input, "engine_id", engine) ||
       !gp_frozen_contract(bundle,c) || strcmp(c->engine_id, engine)) return false;
    int index = limited_int(input, "fold", 0, (int)c->fold_count - 1);
    json_object *inputs = member(input, "inputs"), *m1 = member(inputs, "M1");
    const char *signal_period = gp_signal_timeframe(c);
    if((c->signal_seconds == MINUTE || member(inputs, "signal_period")) && !equal_text(inputs, "signal_period", signal_period))
        return false;
    json_object *signal = member(inputs, signal_period);
    int count = limited_int(m1, "rows", 3, INT_MAX / ROW_BYTES);
    const int64_t begin = date_field(input, "train_from", false);
    if(index < 0 || count < 3 || (begin != c->from && begin != c->folds[index].train_from) ||
       date_field(input, "train_to_exclusive", false) != c->folds[index].train_to ||
       !text_field(m1, "sha256", c->file_sha, sizeof(c->file_sha)) || !hex_digest(c->file_sha) ||
       !text_field(m1, "payload_sha256", c->payload_sha, sizeof(c->payload_sha)) || !hex_digest(c->payload_sha) ||
       !text_field(signal, "sha256", c->hourly_sha, sizeof(c->hourly_sha)) || !hex_digest(c->hourly_sha)) return false;
    json_object *receipts=member(input,"central_access"),*selection=member(input,"selection_from_utc");
    const char *public_key=refit_access_key(bundle);
    const int64_t end=c->folds[index].train_to;
    const bool has_inner=member(input,"proposal_to_exclusive")!=NULL;
    const int64_t inner=inner_scorer?json_object_get_int64(selection):has_inner?date_field(input,"proposal_to_exclusive",false):end;
    if(!equal_text(input,"selection_policy",!strcmp(engine,"mgen1")?"aq-development-markers/2":"adaptive-selection-net-profit/1") ||
       (inner_scorer?(!json_object_is_type(selection,json_type_int) || has_inner || inner>=end):selection!=NULL) ||
       inner<=begin || inner>end || (!strcmp(engine,"mgen1") && inner!=end) ||
       !refit_label_boundary(input,bundle,&c->folds[index],begin,inner) ||
       !refit_access(member(receipts,"training"),public_key,c,"training",begin,inner) ||
       (inner<end && !refit_access(member(receipts,"selection_feedback"),public_key,c,"selection_feedback",inner,end))) return false;
    c->rows = (size_t)count;
    c->file_bytes = HEADER_BYTES + c->rows * ROW_BYTES;
    c->holdout = c->to = c->folds[index].train_to;
    if(member(input, "proposal_to_exclusive")) {
        int64_t cutoff=date_field(input,"proposal_to_exclusive",false);
        if(cutoff<=begin || cutoff>=c->to) return false;
        c->holdout=c->to=cutoff;
    }
    if(begin > c->from) {
        int drop=0;
        while(drop<c->historical_count && c->historical_start[drop]<begin) drop++;
        c->historical_count-=drop;
        const size_t remain=(size_t)c->historical_count;
        memmove(c->historical_start,c->historical_start+drop,(remain+1)*sizeof(*c->historical_start));
        memmove(c->historical_years,c->historical_years+drop,remain*sizeof(*c->historical_years));
        memmove(c->historical_cents,c->historical_cents+drop,remain*sizeof(*c->historical_cents));
        memmove(c->historical_min_trades,c->historical_min_trades+drop,remain*sizeof(*c->historical_min_trades));
        c->folds[0]=c->folds[index];
        index=0;
        c->from=begin;
    }
    c->recent = c->from;
    c->recent_end = c->validation = c->to;
    c->first_bar = json_object_get_int64(member(m1, "first_utc"));
    c->last_bar = json_object_get_int64(member(m1, "last_utc"));
    if(c->first_bar < c->from || c->last_bar <= c->first_bar || c->last_bar >= c->holdout) return false;
    c->fold_count = (size_t)index + 1;
    size_t kept=0;
    for(size_t i=0;i<c->fold_count;i++) {
        GpFold fold=c->folds[i];
        if(fold.train_from>=c->to) continue;
        if(fold.train_to>c->to) fold.train_to=c->to;
        if(fold.oos_to>c->to) fold.oos_to=c->to;
        c->folds[kept++]=fold;
    }
    if(!kept) return false;
    c->fold_count=kept;
    while(c->historical_count > 0 && c->historical_start[c->historical_count] > c->holdout) c->historical_count--;
    return true;
}

bool gp_parse_worker_contract(json_object *container, GpContract *contract)
{
    json_object *job = member(container, "contract");
    return gp_parse_contract(job, member(container, "source"), contract) &&
        !strcmp(contract->engine_id, "mvgp");
}

bool gp_refit_selection(const char *directory, const char *input, const void *plan, size_t size,
                        const LabRisk *risk, uint64_t iterations, uint64_t evaluated,json_object *markers)
{
    char path[PATH_MAX], input_sha[65], candidate_sha[65];
    if((plan == NULL) != (risk == NULL) || (plan == NULL) != (size == 0) ||
       !gp_hash_file(input, input_sha) || !mgen_runtime_binary()) return false;
    if(plan) {
        double fields[] = {risk->max_lot, risk->fixed_lot, risk->risk_pct, risk->stop_points,
                           risk->target_points, risk->stop_atr_multiple, risk->target_r_multiple};
        int n = snprintf(path, sizeof(path), "%s/candidate.bin", directory);
        if(size > SIZE_MAX - sizeof(fields) || n < 0 || (size_t)n >= sizeof(path)) return false;
        unsigned char *bytes = malloc(sizeof(fields) + size);
        if(!bytes) return false;
        memcpy(bytes, fields, sizeof(fields));
        memcpy(bytes + sizeof(fields), plan, size);
        gp_sha256(bytes, sizeof(fields) + size, candidate_sha);
        bool ok = gp_write_atomic(path, bytes, sizeof(fields) + size);
        free(bytes);
        if(!ok) return false;
    }
    json_object *result = json_object_new_object();
    if(!result) return false;
    json_object_object_add(result, "schema", json_object_new_string("mgen-refit-selection/1"));
    json_object_object_add(result, "status", json_object_new_string(plan ? "selected" : "no_candidate"));
    json_object_object_add(result, "input_sha256", json_object_new_string(input_sha));
    json_object_object_add(result, "fit_binary_sha256", json_object_new_string(mgen_runtime_binary()));
    json_object_object_add(result, "iterations", json_object_new_uint64(iterations));
    json_object_object_add(result, "evaluated", json_object_new_uint64(evaluated));
    if(markers) json_object_object_add(result,"winner_markers",json_object_get(markers));
    if(plan) json_object_object_add(result, "candidate_sha256", json_object_new_string(candidate_sha));
    int n = snprintf(path, sizeof(path), "%s/selection.json", directory);
    size_t length = 0;
    const char *json = json_object_to_json_string_length(result, JSON_C_TO_STRING_PLAIN, &length);
    bool ok = json && n > 0 && (size_t)n < sizeof(path) && gp_write_atomic(path, json, length);
    json_object_put(result);
    return ok;
}

bool gp_load_contract(const char *path, GpContract *contract)
{
    json_object *container = json_object_from_file(path);
    bool valid = gp_parse_worker_contract(container, contract);
    json_object_put(container);
    return valid;
}

static void to_hex(const unsigned char digest[32], char text[65])
{
    static const char alphabet[] = "0123456789abcdef";
    for(unsigned int i = 0; i < 32; i++) {
        text[2 * i] = alphabet[digest[i] >> 4];
        text[2 * i + 1] = alphabet[digest[i] & 15];
    }
    text[64] = '\0';
}

void gp_sha256(const void *data, size_t size, char digest[65])
{
    unsigned char raw[32];
    SHA256(data, size, raw);
    to_hex(raw, digest);
}

bool gp_hash_file(const char *path, char digest[65])
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if(fd < 0) return false;
    struct stat info;
    if(fstat(fd, &info) != 0 || info.st_size <= 0 || (uintmax_t)info.st_size > SIZE_MAX) {
        close(fd);
        return false;
    }
    void *data = mmap(NULL, (size_t)info.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if(data == MAP_FAILED) return false;
    gp_sha256(data, (size_t)info.st_size, digest);
    munmap(data, (size_t)info.st_size);
    return true;
}

static char binary_sha[65];
static pthread_once_t binary_once = PTHREAD_ONCE_INIT;

static void identify_binary(void)
{
    gp_hash_file("/proc/self/exe", binary_sha);
}

const char *mgen_runtime_binary(void)
{
    pthread_once(&binary_once, identify_binary);
    return binary_sha[0] ? binary_sha : NULL;
}

bool mgen_final_key(const void *plan_bytes, size_t plan_size, const LabRisk *risk, char digest[65])
{
    if(!plan_bytes || !plan_size || !risk || !digest) return false;
    double values[] = {risk->max_lot, risk->fixed_lot, risk->risk_pct, risk->stop_points,
                       risk->target_points, risk->stop_atr_multiple, risk->target_r_multiple};
    _Static_assert(sizeof(values) == offsetof(MgenFinalRequest, protocol_version) - offsetof(MgenFinalRequest, max_lot),
                   "The strategy key must include every execution parameter");
    return mgen_executable_key(plan_bytes, plan_size, values, digest);
}

void mgen_evaluation_key(const GpContract *contract, const char strategy_sha[65], char digest[65])
{
    if(!mgen_context_evaluation_key(contract->evaluation_context_sha, strategy_sha, digest)) digest[0] = 0;
}

void mgen_work_id(const char *engine, const char *generation, const char *manifest,
                  const char *evaluation_key, const char *worker_binary, char digest[65])
{
    char bytes[280];
    int n = snprintf(bytes, sizeof(bytes), "mgen-final-work/1:%.5s:%.36s:%.64s:%.64s:%.64s",
                     engine, generation, manifest, evaluation_key, worker_binary);
    gp_sha256(bytes, (size_t)n, digest);
}

static uint64_t little(const unsigned char *bytes, unsigned int length)
{
    uint64_t value = 0;
    for(unsigned int i = 0; i < length; i++) value |= (uint64_t)bytes[i] << (8 * i);
    return value;
}

static bool decode_bar(const unsigned char *row, int period, LabBar *bar)
{
    const uint64_t moment = little(row, 8), opening = little(row + 8, 8), high = little(row + 16, 8);
    const uint64_t low = little(row + 24, 8), close_price = little(row + 32, 8);
    if(moment > INT64_MAX || moment % (unsigned int)period || !low || low > opening || low > close_price ||
       high < opening || high < close_price) return false;
    *bar = (LabBar){(int64_t)moment, opening / 1e10, high / 1e10, low / 1e10, close_price / 1e10, little(row + 40, 8)};
    return true;
}

static GpMarketFile market_file(const struct stat *info)
{
    return (GpMarketFile){
        .device = info->st_dev, .inode = info->st_ino, .bytes = info->st_size,
        .modified_seconds = info->st_mtim.tv_sec, .modified_nanoseconds = info->st_mtim.tv_nsec,
    };
}

static int open_hourly_archive(const GpContract *contract, const char *path, size_t *bytes, size_t *rows,
                              GpMarketFile *source_file)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if(fd < 0) return -1;
    struct stat info;
    unsigned char header[HEADER_BYTES];
    char source[65];
    if(fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < HEADER_BYTES ||
       (uintmax_t)info.st_size > SIZE_MAX || pread(fd, header, sizeof(header), 0) != sizeof(header)) {
        close(fd);
        return -1;
    }
    to_hex(header + 8, source);
    uint64_t count = little(header + 72, 8), last = little(header + 88, 8);
    uint64_t from = (uint64_t)(contract->first_bar - contract->first_bar % HOUR);
    uint64_t last_hour = (uint64_t)(contract->last_bar - contract->last_bar % HOUR);
    if(memcmp(header, "AQSH1V01", 8) != 0 ||
       strcmp(source, contract->source_sha) != 0 || !count || count > contract->rows ||
       ((uintmax_t)info.st_size - HEADER_BYTES) % ROW_BYTES ||
       count != ((uintmax_t)info.st_size - HEADER_BYTES) / ROW_BYTES || little(header + 80, 8) != from ||
       last < from || last > last_hour || last % HOUR ||
       little(header + 96, 4) != (uint64_t)contract->risk.digits ||
       memcmp(header + 100, contract->dataset_id, 36) != 0 ||
       strncmp((const char *)header + 136, contract->time_zone, 64) != 0) {
        close(fd);
        return -1;
    }
    *bytes = (size_t)info.st_size;
    *rows = (size_t)count;
    *source_file = market_file(&info);
    return fd;
}

static const unsigned char *map_hourly_archive(const GpContract *contract, const char *path, size_t *bytes,
                                              size_t *count, GpMarketFile *source_file)
{
    int fd = open_hourly_archive(contract, path, bytes, count, source_file);
    if(fd < 0) return NULL;
    const unsigned char *file = mmap(NULL, *bytes, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if(file == MAP_FAILED) return NULL;
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(file + HEADER_BYTES, *bytes - HEADER_BYTES, digest);
    if(memcmp(digest, file + 40, sizeof(digest)) == 0) {
        char full[65];
        gp_sha256(file, *bytes, full);
        if(!strcmp(full, contract->hourly_sha)) return file;
    }
    munmap((void *)file, *bytes);
    return NULL;
}

static size_t load_hourly_market(const GpContract *contract, const char *path, const LabBar *minutes,
                                 dev_t device, ino_t inode, char payload[65], GpMarketFile *source_file)
{
    size_t bytes, count;
    const unsigned char *file = map_hourly_archive(contract, path, &bytes, &count, source_file);
    if(!file) return 0;
    to_hex(file + 40, payload);
    const unsigned char *rows = file + HEADER_BYTES;
    LabMarket prepared = {0};
    bool valid = lab_prepare_market(minutes, contract->rows, HOUR, &prepared);
    if(valid) {
        const bool partial_last_hour = contract->last_bar % HOUR < HOUR - MINUTE;
        valid = prepared.count == count || (partial_last_hour && prepared.count == count + 1);
    }
    for(size_t i = 0; valid && i < count; i++) {
        LabBar input;
        LabBar *derived = &prepared.bars[i];
        valid = decode_bar(rows + i * ROW_BYTES, HOUR, &input) &&
            input.time == derived->time && input.open == derived->open && input.high == derived->high &&
            input.low == derived->low && input.close == derived->close;
        if(valid) *derived = input;
    }
    if(valid) valid = (uint64_t)prepared.bars[count - 1].time == little(file + 88, 8) &&
        lab_cache_set_signal_market(prepared, contract->rows, HOUR, device, inode);
    munmap((void *)file, bytes);
    if(valid) return count;
    free(prepared.bars);
    free(prepared.offsets);
    return 0;
}

static size_t first_at(const GpMarket *market, int64_t time)
{
    size_t first = 0, end = market->count;
    while(first < end) {
        size_t middle = first + (end - first) / 2;
        if(market->bars[middle].time < time) first = middle + 1;
        else end = middle;
    }
    return first;
}

static int64_t first_tick(const LabBar *bar)
{
    return bar->time + (bar->tick_volume == 1 ? 30 : 0);
}

static GpWindow window_for(const GpMarket *market, int64_t earliest, int64_t history_from, int64_t from, int64_t to)
{
    const int64_t execution = from < earliest ? earliest : from;
    const size_t start = first_at(market, history_from), end = first_at(market, to);
    if(execution >= to || start >= end || end - start < 3) return (GpWindow){0};
    const int64_t minute = execution / 60 * 60;
    const size_t first = first_at(market, minute);
    if(first >= end) return (GpWindow){0};
    return (GpWindow){ .offset = start, .count = end - start, .start = minute, .end = to,
        .first_tick = first_tick(&market->bars[first]) };
}

static void prepare_windows(GpMarket *market, const GpContract *contract)
{
    const int64_t earliest = first_tick(market->bars);
    market->history = window_for(market, earliest, contract->from, contract->from, contract->to);
    market->development = window_for(market, earliest, contract->from, contract->from, contract->holdout);
    market->holdout = window_for(market, earliest, contract->from, contract->holdout, contract->to);
    for(size_t i = 0; i < contract->fold_count; i++) {
        const GpFold *fold = &contract->folds[i];
        market->training[i] = window_for(market, earliest, fold->train_from, fold->train_from, fold->train_to);
        market->oos[i] = window_for(market, earliest, fold->train_from, fold->train_to, fold->oos_to);
    }
}

bool gp_load_market_with_hourly(const GpContract *contract, const char *source, const char *hourly, GpMarket *market)
{
    if(contract->signal_seconds == MINUTE) hourly = source;
    if(!hourly) return false;
    int fd = open(source, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if(fd < 0) return false;
    struct stat info;
    if(fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || (uintmax_t)info.st_size != contract->file_bytes) {
        close(fd);
        return false;
    }
    const unsigned char *file = mmap(NULL, contract->file_bytes, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if(file == MAP_FAILED) return false;
    char digest[65], payload[65], source_hash[65];
    const unsigned char *rows = file + HEADER_BYTES;
    gp_sha256(file, contract->file_bytes, digest);
    gp_sha256(rows, contract->file_bytes - HEADER_BYTES, payload);
    to_hex(file + 8, source_hash);
    bool valid = strcmp(digest, contract->file_sha) == 0 && strcmp(payload, contract->payload_sha) == 0 &&
        strcmp(source_hash, contract->source_sha) == 0 && memcmp(file, "AQSM1V01", 8) == 0 &&
        little(file + 72, 8) == contract->rows && little(file + 80, 8) == (uint64_t)contract->first_bar &&
        little(file + 88, 8) == (uint64_t)contract->last_bar && little(file + 96, 4) == (uint64_t)contract->risk.digits &&
        memcmp(file + 100, contract->dataset_id, 36) == 0 &&
        strncmp((const char *)file + 136, contract->time_zone, 64) == 0;
    if(valid) {
        to_hex(file + 40, digest);
        valid = strcmp(digest, payload) == 0;
    }
    const size_t size = contract->rows * sizeof(LabBar);
    LabBar *bars = valid ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
    if(bars == MAP_FAILED) {
        munmap((void *)file, contract->file_bytes);
        return false;
    }
    for(size_t i = 0; i < contract->rows; i++) {
        if(!decode_bar(rows + i * ROW_BYTES, MINUTE, &bars[i]) || (i && bars[i].time <= bars[i - 1].time)) {
            valid = false;
            break;
        }
    }
    munmap((void *)file, contract->file_bytes);
    if(!valid || bars[0].time != contract->first_bar || bars[contract->rows - 1].time != contract->last_bar ||
        mprotect(bars, size, PROT_READ) != 0) {
        munmap(bars, size);
        return false;
    }
    lab_cache_set_limit(default_cache_bytes);
    char hourly_payload[65];
    size_t hourly_rows = 0;
    GpMarketFile execution_file = market_file(&info);
    GpMarketFile signal_file = execution_file;
    if(contract->signal_seconds == MINUTE) {
        size_t *offsets = malloc(contract->rows * sizeof(*offsets));
        if(offsets) {
            for(size_t i = 0; i < contract->rows; i++) offsets[i] = i;
        }
        LabMarket verified = {.bars = bars, .count = contract->rows, .offsets = offsets};
        if(!strcmp(contract->hourly_sha, contract->file_sha) &&
           lab_cache_set_signal_market(verified, contract->rows, MINUTE, info.st_dev, info.st_ino)) {
            memcpy(hourly_payload, payload, sizeof(hourly_payload));
            hourly_rows = contract->rows;
        } else free(offsets);
    } else {
        hourly_rows = load_hourly_market(contract, hourly, bars, info.st_dev, info.st_ino, hourly_payload, &signal_file);
    }
    if(!hourly_rows) {
        fprintf(stderr, "%s signal archive failed integrity or minute coverage verification: %s\n", gp_signal_timeframe(contract), hourly);
        munmap(bars, size);
        return false;
    }
    LabCachedMarket *cache = lab_cache_acquire(bars, contract->rows, contract->signal_seconds, info.st_dev, info.st_ino, 0);
    if(!cache) {
        lab_cache_clear();
        munmap(bars, size);
        return false;
    }
    *market = (GpMarket){ .bars = bars, .count = contract->rows, .cache = cache,
        .device = info.st_dev, .inode = info.st_ino, .hourly_rows = hourly_rows,
        .execution_file = execution_file, .signal_file = signal_file,
        .signal_seconds = contract->signal_seconds, .execution_seconds = contract->execution_seconds };
    memcpy(market->hourly_payload_sha, hourly_payload, sizeof(hourly_payload));
    prepare_windows(market, contract);
    return true;
}

void gp_close_market(GpMarket *market)
{
    if(market->cache) lab_cache_release(market->cache);
    lab_cache_clear();
    if(market->bars) munmap((void *)market->bars, market->count * sizeof(*market->bars));
    *market = (GpMarket){0};
}

static bool sync_file(int fd, bool data_only)
{
    int result;
    do { result = data_only ? fdatasync(fd) : fsync(fd); } while(result < 0 && errno == EINTR);
    return result == 0;
}

static bool publish_temporary(const char *path, char *temporary)
{
    char *slash = strrchr(temporary, '/');
    if(slash) *slash = '\0';
    int parent = open(slash ? (*temporary ? temporary : "/") : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if(slash) *slash = '/';
    if(parent < 0) return false;
    bool success = rename(temporary, path) == 0 && sync_file(parent, false);
    close(parent);
    return success;
}

static bool write_atomic(const char *path, const void *data, size_t size, bool compressed)
{
    char temporary[PATH_MAX];
    int length = snprintf(temporary, sizeof(temporary), "%s.XXXXXX", path);
    if(length < 0 || (size_t)length >= sizeof(temporary)) return false;
    int fd = mkstemp(temporary);
    if(fd < 0) return false;
    const unsigned char *cursor = data;
    bool success = true;
    if(compressed) {
        FILE *output=mgen_cache_writer(fd);
        if(!output) success=false;
        else {
            success=fwrite(data,1,size,output)==size;
            if(fclose(output)) success=false;
        }
    }
    while(!compressed && size) {
        ssize_t written = write(fd, cursor, size);
        if(written < 0 && errno == EINTR) continue;
        if(written <= 0) {
            success = false;
            break;
        }
        cursor += written;
        size -= (size_t)written;
    }
    if(success) success = sync_file(fd, false);
    if(close(fd) != 0) success = false;
    if(success) success = publish_temporary(path, temporary);
    if(!success) unlink(temporary);
    return success;
}

bool gp_write_atomic(const char *path, const void *data, size_t size)
{
    return write_atomic(path,data,size,false);
}

bool gp_write_cache_atomic(const char *path, const void *data, size_t size)
{
    return write_atomic(path,data,size,true);
}

typedef struct {
    char version[8], digest[65], identity[65];
} SeriesSnapshotHeader;

typedef struct {
    char version[8];
    uint32_t execution_seconds, signal_seconds;
    GpMarketFile execution, signal;
} IndicatorSnapshotHeader;

static IndicatorSnapshotHeader indicator_header(const GpMarket *market)
{
    return (IndicatorSnapshotHeader){
        .version = {'M', 'V', 'G', 'P', 'Z', '0', '0', '1'},
        .execution_seconds = market->execution_seconds, .signal_seconds = market->signal_seconds,
        .execution = market->execution_file, .signal = market->signal_file,
    };
}

typedef struct {
    FILE *file;
    EVP_MD_CTX *digest;
} SeriesWriter;

static EVP_MD_CTX *snapshot_digest(const char identity[65])
{
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if(!ctx) { errno = ENOMEM; return NULL; }
    if(EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1 && EVP_DigestUpdate(ctx, identity, 65) == 1)
        return ctx;
    EVP_MD_CTX_free(ctx);
    errno = EIO;
    return NULL;
}

static bool finish_digest(EVP_MD_CTX *ctx, char digest[65])
{
    unsigned char raw[32];
    unsigned int size = 0;
    if(EVP_DigestFinal_ex(ctx, raw, &size) != 1 || size != sizeof(raw)) { errno = EIO; return false; }
    to_hex(raw, digest);
    return true;
}

static bool write_series_part(const void *data, size_t bytes, void *context)
{
    SeriesWriter *writer = context;
    if(!bytes) return true;
    if(fwrite(data, 1, bytes, writer->file) != bytes) return false;
    if(writer->digest && EVP_DigestUpdate(writer->digest, data, bytes) != 1) { errno = EIO; return false; }
    return true;
}


static GpSeriesSnapshot save_series_file(const char *path,const char *identity,dev_t device,ino_t inode,bool hot,
                                        const GpMarket *market)
{
    char temporary[PATH_MAX];
    int length=snprintf(temporary,sizeof temporary,"%s.XXXXXX",path);
    if(length<0 || (size_t)length>=sizeof temporary) return (GpSeriesSnapshot){.error=ENAMETOOLONG};
    int fd=mkstemp(temporary);
    if(fd<0) return (GpSeriesSnapshot){.error=errno};
    SeriesSnapshotHeader header={0};
    IndicatorSnapshotHeader indicators;
    const void *prefix = &header;
    size_t prefix_size = sizeof header;
    GpSeriesSnapshot snapshot={0};
    SeriesWriter writer={0};
    if(market) {
        indicators = indicator_header(market);
        prefix = &indicators;
        prefix_size = sizeof indicators;
    } else {
        memcpy(header.version,hot?"MGEN4Z04":"MGEN2Z03",sizeof header.version);
        memcpy(header.identity,identity,sizeof header.identity);
        if(!(writer.digest=snapshot_digest(identity))) snapshot.error=errno?errno:EIO;
    }
    if(!snapshot.error &&
       (write(fd,prefix,prefix_size)!=(ssize_t)prefix_size || !(writer.file=mgen_cache_writer(fd))))
        snapshot.error=errno?errno:EIO;
    if(!snapshot.error) {
            snapshot=lab_cache_write_gp_series(write_series_part,&writer,prefix_size,device,inode);
    }
    if(writer.file && fclose(writer.file) && !snapshot.error) snapshot.error=errno?errno:EIO;
    const bool publish=!hot || snapshot.entries>0;
    if(!snapshot.error && publish) {
        if(writer.digest &&
           (!finish_digest(writer.digest,header.digest) || pwrite(fd,&header,sizeof header,0)!=(ssize_t)sizeof header))
            snapshot.error=errno?errno:EIO;
        if(!snapshot.error && !sync_file(fd,false)) snapshot.error=errno?errno:EIO;
    }
    EVP_MD_CTX_free(writer.digest);
    if(close(fd) && !snapshot.error) snapshot.error=errno;
    if(!snapshot.error && publish && !publish_temporary(path,temporary)) snapshot.error=errno?errno:EIO;
    if(snapshot.error || !publish) unlink(temporary);
    if(snapshot.error) snapshot.entries=snapshot.bytes=0;
    return snapshot;
}

GpSeriesSnapshot lab_cache_gp_save_series(const char *path,const char *identity,dev_t device,ino_t inode)
{
    return save_series_file(path,identity,device,inode,false,NULL);
}

GpSeriesSnapshot gp_save_indicator_series(const char *path,const GpMarket *market)
{
    return save_series_file(path,NULL,market->device,market->inode,false,market);
}

typedef struct {
    FILE *file;
    LabSeriesMapping *mapping;
    size_t position;
    EVP_MD_CTX *digest;
    const char *expected_digest;
    const volatile sig_atomic_t *stopping;
    void (*maintain)(void *);
    void *maintain_context;
    size_t since_maintenance;
} SeriesInput;

static LabSeriesMapping *map_series_snapshot(int fd, size_t bytes)
{
    LabSeriesMapping *mapping = malloc(sizeof(*mapping));
    if(!mapping) return NULL;
    void *base = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE, fd, 0);
    if(base == MAP_FAILED) {
        int error = errno;
        free(mapping);
        errno = error;
        return NULL;
    }
    *mapping = (LabSeriesMapping){.base = base, .size = bytes, .refs = 1};
    (void)madvise(base, bytes, MADV_SEQUENTIAL);
    return mapping;
}

static bool read_series_part(void *context, void *target, size_t size)
{
    SeriesInput *input = context;
    unsigned char *cursor = target;
    if(input->mapping && size > input->mapping->size - input->position) { errno = EBADMSG; return false; }
    while(size) {
        if(input->stopping && *input->stopping) { errno = ECANCELED; return false; }
        const size_t bytes = size < (1u << 20) ? size : (1u << 20);
        const unsigned char *data = cursor;
        if(input->mapping) {
            data = (const unsigned char *)input->mapping->base + input->position;
            if(cursor) memcpy(cursor, data, bytes);
            input->position += bytes;
        } else if(fread(cursor, 1, bytes, input->file) != bytes) {
            if(input->stopping && *input->stopping) errno = ECANCELED;
            else if(!ferror(input->file)) errno = EBADMSG;
            return false;
        }
        if(input->digest && EVP_DigestUpdate(input->digest, data, bytes) != 1) { errno = EIO; return false; }
        if(input->maintain) {
            input->since_maintenance += bytes;
            if(input->since_maintenance >= (128u << 20)) {
                input->maintain(input->maintain_context);
                input->since_maintenance = 0;
            }
        }
        if(cursor) cursor += bytes;
        size -= bytes;
    }
    return true;
}

static bool borrow_series_part(void *context, size_t bytes, void **values)
{
    SeriesInput *input = context;
    if(input->position % _Alignof(double)) { errno = EBADMSG; return false; }
    void *begin = (unsigned char *)input->mapping->base + input->position;
    if(!read_series_part(context, NULL, bytes)) return false;
    *values = begin;
    return true;
}

static int verify_series_input(void *context)
{
    SeriesInput *input = context;
    char digest[65];
    if(input->stopping && *input->stopping) return ECANCELED;
    if(input->mapping) {
        if(input->position != input->mapping->size) return EBADMSG;
    } else {
        if(fgetc(input->file) != EOF) return EBADMSG;
        if(ferror(input->file)) return errno ? errno : EIO;
        FILE *file=input->file;
        input->file=NULL;
        if(fclose(file)!=0) return errno?errno:EIO;
    }
    if(!input->digest) return 0;
    if(!finish_digest(input->digest, digest)) return errno;
    return memcmp(digest, input->expected_digest, sizeof(digest)) == 0 ? 0 : EBADMSG;
}

static GpSeriesSnapshot restore_series_fd(int fd, const char *identity, const char *legacy_identity,
                                         const LabBar *bars, size_t count, dev_t device, ino_t inode,
                                         const volatile sig_atomic_t *stopping, void (*maintain)(void *), void *context,
                                         const GpMarket *market)
{
    if(fd < 0) return (GpSeriesSnapshot){ .error = errno };
    GpSeriesSnapshot snapshot = {0};
    LabSeriesMapping *mapping = NULL;
    SeriesInput input={0};
    struct stat info;
    SeriesSnapshotHeader header;
    if(fstat(fd,&info)!=0) {snapshot.error=errno;goto done;}
    if(!S_ISREG(info.st_mode)) { snapshot.error=EBADMSG; goto done; }
    unsigned int version;
    bool compressed;
    size_t prefix_size;
    if(market) {
        const IndicatorSnapshotHeader expected = indicator_header(market);
        IndicatorSnapshotHeader saved;
        prefix_size=sizeof saved;
        if(info.st_size<(off_t)prefix_size ||
           pread(fd,&saved,prefix_size,0)!=(ssize_t)prefix_size) {snapshot.error=EBADMSG;goto done;}
        if(memcmp(&saved,&expected,prefix_size)) {snapshot.error=ESTALE;goto done;}
        compressed=true;
        version=3;
    } else {
        prefix_size=sizeof header;
        if(info.st_size<(off_t)prefix_size ||
           pread(fd,&header,prefix_size,0)!=(ssize_t)prefix_size) {snapshot.error=EBADMSG;goto done;}
        compressed=!memcmp(header.version,"MGEN2Z03",8);
        if(compressed || !memcmp(header.version,"MGEN2S03",8)) version=3;
        else if(!memcmp(header.version,"MGEN2S02",8)) version=2;
        else if(!memcmp(header.version,"MGEN2S01",8)) version=1;
        else {snapshot.error=EBADMSG;goto done;}
        const char *expected = version == 1 ? legacy_identity : identity;
        if(!expected || memcmp(header.identity, expected, sizeof(header.identity)) != 0) { snapshot.error = ESTALE; goto done; }
        input.digest=snapshot_digest(header.identity);
        if(!input.digest) {snapshot.error=errno;goto done;}
        input.expected_digest=header.digest;
    }
    uint64_t payload=(uint64_t)info.st_size-prefix_size;
    if(compressed) {
        if(lseek(fd,(off_t)prefix_size,SEEK_SET)<0 || !(input.file=mgen_cache_reader(fd,&payload))) {
            snapshot.error=errno?errno:EBADMSG;goto done;
        }
    } else if(version>=3) {
        if((uintmax_t)info.st_size>SIZE_MAX) {snapshot.error=EOVERFLOW;goto done;}
        mapping=map_series_snapshot(fd,(size_t)info.st_size);
        if(!mapping) {snapshot.error=errno;goto done;}
    } else {
        int copy=dup(fd);
        if(copy<0) {snapshot.error=errno;goto done;}
        input.file=fdopen(copy,"rb");
        if(!input.file) {snapshot.error=errno;close(copy);goto done;}
        if(fseeko(input.file,(off_t)prefix_size,SEEK_SET)) {snapshot.error=errno;goto done;}
    }
    if(!payload) {snapshot.error=EBADMSG;goto done;}
    (void)posix_fadvise(fd,0,0,POSIX_FADV_SEQUENTIAL);
    input.mapping=mapping;
    input.position=prefix_size;
    input.stopping=stopping;
    input.maintain=maintain;
    input.maintain_context=context;
    if(maintain) maintain(context);
    LabSeriesReader reader = {.remaining = payload, .offset = prefix_size, .context = &input, .read = read_series_part,
                              .verify = verify_series_input, .mapping = mapping, .borrow = mapping ? borrow_series_part : NULL};
    snapshot = lab_cache_read_gp_series(&reader, version, bars, count, device, inode);
done:
    EVP_MD_CTX_free(input.digest);
    if(mapping) {
        (void)madvise(mapping->base, mapping->size, MADV_NORMAL);
        (void)posix_fadvise(fd, 0, 0, POSIX_FADV_NORMAL);
        lab_series_mapping_release(mapping);
    } else {
        (void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    }
    if(input.file) fclose(input.file);
    close(fd);
    return snapshot;
}

GpSeriesSnapshot gp_restore_series(const char *path, const char *identity, const char *legacy_identity,
                                   const LabBar *bars, size_t count, dev_t device, ino_t inode,
                                   const volatile sig_atomic_t *stopping, void (*maintain)(void *), void *context)
{
    if(stopping && *stopping) return (GpSeriesSnapshot){ .error = ECANCELED };
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    return restore_series_fd(fd, identity, legacy_identity, bars, count, device, inode, stopping, maintain, context, NULL);
}

GpSeriesSnapshot gp_restore_indicator_series(const char *path,const GpMarket *market,
    const volatile sig_atomic_t *stopping,void (*maintain)(void *),void *context)
{
    if(stopping && *stopping) return (GpSeriesSnapshot){.error=ECANCELED};
    int fd=open(path,O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    return restore_series_fd(fd,NULL,NULL,market->bars,market->count,market->device,market->inode,
                             stopping,maintain,context,market);
}

GpSeriesSnapshot lab_cache_gp_load_series(const char *path, const char *identity, const char *legacy_identity,
                                          const LabBar *bars, size_t count, dev_t device, ino_t inode)
{
    return gp_restore_series(path, identity, legacy_identity, bars, count, device, inode, NULL, NULL, NULL);
}

